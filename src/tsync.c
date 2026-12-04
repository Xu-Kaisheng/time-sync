/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file tsync.c
 * @brief 主从时间同步的实现：消息、seq 配对、对时调度、计数展开、状态机、时间换算。
 *
 * 上下文约定：
 * - 观测窗口 window 只在线程里访问（tsync_feed_tick_ms、tsync_slave_encode_tx_payload、
 *   tsync_slave_decode_rx_payload），不加锁；这三个函数不能互相抢占。
 * - 其余状态可能被中断访问，读写都在 lock_irq / unlock_irq 之间完成。
 * - 耗时的拟合在锁外进行；拟合结果在锁内整体拷贝到 line，读者不会拿到新旧混合的参数。
 */
#include "tsync.h"
#include "tsync_model.h"

#include <stddef.h>

/* 内部门限，可在编译选项中覆盖 */
#ifndef TSYNC_HOLD_PERIODS
#define TSYNC_HOLD_PERIODS    (2U)      /**< 超过这么多个 sync_period 没有新观测，状态变为 HOLD */
#endif
#ifndef TSYNC_LOST_ERROR_NS
#define TSYNC_LOST_ERROR_NS   (10000U)  /**< 误差预算达到它，状态变为 LOST */
#endif

/** 距最后一次时间对齐超过它，tsync_feed_tick_ms 就丢弃模型；与模型的断档门限相同 */
#define LOST_TIMEOUT_MS ((uint32_t)(TSYNC_MODEL_GAP_NS / 1000000ULL))

#define REQUEST_SIZE   (3U)
#define FOLLOWUP_SIZE  (11U)

/** @brief slave 一次对时进行到哪一步。 */
typedef enum {
    PHASE_IDLE          = 0,  /**< 等待下一次对时 */
    PHASE_WAIT_ACK      = 1,  /**< 请求已交给应用，等 ACK 的接收时刻 */
    PHASE_WAIT_FOLLOWUP = 2   /**< 接收时刻已记录，等补报 */
} slave_phase_t;

/** @brief master 为每个 slave 保留的一条记录。 */
typedef struct {
    uint64_t tx_tick;     /**< 请求的 ACK 的发送时刻 */
    uint16_t sequence;
    bool     armed;       /**< 刚收到请求，下一次 ACK 的发送时刻有效 */
    bool     complete;    /**< tx_tick 已记录，可以回补报 */
} master_peer_t;

static struct {
    tsync_config_t config;
    bool     ready;

    /* 计数展开：now_tick 的低 counter_bits 位始终等于硬件计数 */
    uint32_t count_mask;
    uint32_t last_count;
    uint64_t now_tick;

    /* 应用喂进来的毫秒时间，与硬件计数器无关 */
    uint32_t now_ms;              /**< 全局毫秒时间戳，由 tsync_feed_tick_ms 累加 */
    uint32_t sync_ms;             /**< 最后一次时间对齐（观测被接受）时的 now_ms */

    /* slave：对时调度 */
    slave_phase_t phase;
    uint16_t sequence;
    uint64_t request_tick;        /**< 本次请求生成的时刻 */
    uint64_t poll_tick;           /**< 上一次生成取回的时刻 */
    uint64_t next_request_tick;   /**< 下一次对时的时刻 */
    uint64_t rx_tick;             /**< 请求的 ACK 的接收时刻 */
    bool     poll_sent;
    uint64_t warmup_period_tick;
    uint64_t sync_period_tick;
    uint64_t timeout_tick;
    uint64_t poll_interval_tick;
    uint64_t hold_tick;

    /* slave：往返时间筛选 */
    uint32_t tx_count;            /**< 本次请求的发送时刻（硬件计数） */
    bool     tx_valid;
    uint32_t trips[TSYNC_ROUND_TRIP_HISTORY];  /**< 最近的往返时间，环形 */
    uint8_t  trip_count;
    uint8_t  trip_next;
    uint32_t late_count;

    /* slave：模型 */
    tsync_model_window_t window;  /**< 仅线程访问 */
    tsync_model_line_t   line;    /**< 已发布的模型，锁内读写 */
    uint32_t rejected_count;
    uint16_t observation_count;
    uint8_t  reject_run;          /**< 连续拒收的次数 */
    bool     lost;                /**< 因 LOST 丢弃过模型，直到下一次观测被接受 */

    /* master */
    master_peer_t peers[TSYNC_MASTER_PEERS];
} m;

/* ------------------------------------------------------------------ */
/* 锁、计数展开、小工具                                                 */
/* ------------------------------------------------------------------ */

static uint32_t lock_state(void)
{
    return (m.config.lock_irq != NULL) ? m.config.lock_irq() : 0U;
}

static void unlock_state(uint32_t key)
{
    if (m.config.unlock_irq != NULL) {
        m.config.unlock_irq(key);
    }
}

/** @brief 读一次计数器并推进 64 位时间轴。必须在锁内调用。 */
static uint64_t read_now(void)
{
    const uint32_t count = m.config.read_count() & m.count_mask;

    m.now_tick += (uint64_t)((count - m.last_count) & m.count_mask);
    m.last_count = count;
    return m.now_tick;
}

/** @brief 把刚发生的事件的硬件计数展开成 64 位 tick。必须在锁内调用。 */
static uint64_t read_event(uint32_t event_count)
{
    const uint64_t now = read_now();
    const uint32_t age = (m.last_count - (event_count & m.count_mask)) & m.count_mask;

    return now - (uint64_t)age;
}

static uint64_t ms_to_tick(uint32_t ms)
{
    return ((uint64_t)ms * (uint64_t)m.config.tick_hz) / 1000U;
}

static void write_u16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value & 0xFFU);
    data[1] = (uint8_t)((value >> 8U) & 0xFFU);
}

static uint16_t read_u16(const uint8_t *data)
{
    return (uint16_t)((uint16_t)data[0] | ((uint16_t)data[1] << 8U));
}

static void write_u64(uint8_t *data, uint64_t value)
{
    uint32_t i;

    for (i = 0U; i < 8U; ++i) {
        data[i] = (uint8_t)((value >> (8U * i)) & 0xFFU);
    }
}

static uint64_t read_u64(const uint8_t *data)
{
    uint64_t value = 0U;
    uint32_t i;

    for (i = 0U; i < 8U; ++i) {
        value |= (uint64_t)data[i] << (8U * i);
    }
    return value;
}

static bool is_ready(tsync_role_t role)
{
    return m.ready && (m.config.role == role);
}

/* ------------------------------------------------------------------ */
/* slave：往返时间筛选                                                  */
/* ------------------------------------------------------------------ */

/**
 * @brief 记下一次往返时间，并判断它是否偏长。必须在锁内调用。
 * @return 历史未满时一律为假；否则比历史中位数长出 TSYNC_LATE_ACK_NS 以上为真。
 */
static bool slave_check_trip(uint32_t trip)
{
    bool late = false;

    if (m.trip_count == TSYNC_ROUND_TRIP_HISTORY) {
        uint32_t sorted[TSYNC_ROUND_TRIP_HISTORY];
        uint32_t i;
        uint32_t median;

        /* 插入排序：个数很少，在中断里也只花几微秒 */
        for (i = 0U; i < TSYNC_ROUND_TRIP_HISTORY; ++i) {
            const uint32_t value = m.trips[i];
            uint32_t j = i;

            while ((j > 0U) && (sorted[j - 1U] > value)) {
                sorted[j] = sorted[j - 1U];
                --j;
            }
            sorted[j] = value;
        }
        median = sorted[TSYNC_ROUND_TRIP_HISTORY / 2U];
        if (trip > median) {
            late = (((uint64_t)(trip - median) * 1000000000U) >
                    ((uint64_t)TSYNC_LATE_ACK_NS * (uint64_t)m.config.tick_hz));
        }
    } else {
        ++m.trip_count;
    }
    /* 偏长的往返也记入历史：链路延迟真的变了时，基准会跟着移过去 */
    m.trips[m.trip_next] = trip;
    m.trip_next = (uint8_t)((m.trip_next + 1U) % TSYNC_ROUND_TRIP_HISTORY);
    return late;
}

/* ------------------------------------------------------------------ */
/* slave：状态                                                         */
/* ------------------------------------------------------------------ */

/**
 * @brief 按已发布的模型和现在的时刻判断状态。必须在锁内调用。
 * @param age_tick 输出现在距模型锚点的 tick 数，模型无效时为 0。
 * @param error_ns 输出误差预算，模型无效时为 UINT32_MAX。
 */
static tsync_state_t slave_state(uint64_t now, uint64_t *age_tick, uint32_t *error_ns)
{
    tsync_state_t state;

    *age_tick = 0U;
    *error_ns = UINT32_MAX;
    if (!m.line.valid) {
        state = m.lost ? TSYNC_STATE_LOST : TSYNC_STATE_WARMUP;
    } else {
        *age_tick = now - m.line.anchor.local_tick;
        (void)tsync_model_get_error_ns(&m.line, m.config.tick_hz, *age_tick, error_ns);
        if ((*age_tick > m.window.gap_tick) || (*error_ns >= TSYNC_LOST_ERROR_NS)) {
            state = TSYNC_STATE_LOST;
        } else if (*age_tick > m.hold_tick) {
            state = TSYNC_STATE_HOLD;
        } else {
            state = TSYNC_STATE_LOCKED;
        }
    }
    return state;
}

/** @brief 丢弃模型和窗口，回到预热；累计拒收数和模型版本号接着往下计。只能在线程里调用。 */
static void slave_drop_model(bool lost)
{
    const uint32_t rejected = m.window.rejected_count;
    const uint16_t version = m.window.line.version;
    uint32_t key;

    tsync_model_reset_window(&m.window);
    m.window.rejected_count = rejected;
    m.window.line.version = version;
    key = lock_state();
    m.line = m.window.line;
    m.observation_count = 0U;
    m.reject_run = 0U;
    m.lost = lost;
    unlock_state(key);
}

/* ------------------------------------------------------------------ */
/* 通用                                                                */
/* ------------------------------------------------------------------ */

int32_t tsync_init_module(const tsync_config_t *config)
{
    int32_t result = TSYNC_E_PARAM;

    if ((config != NULL) && (config->read_count != NULL) && (config->tick_hz != 0U) &&
        (config->counter_bits >= 8U) && (config->counter_bits <= 32U) &&
        ((config->lock_irq == NULL) == (config->unlock_irq == NULL)) &&
        ((config->role == TSYNC_ROLE_MASTER) ||
         ((config->role == TSYNC_ROLE_SLAVE) &&
          (config->warmup_period_ms != 0U) && (config->sync_period_ms != 0U)))) {
        uint32_t i;

        m.ready = false;
        m.config = *config;
        m.count_mask = (config->counter_bits == 32U) ? 0xFFFFFFFFU
                                                    : (((uint32_t)1U << config->counter_bits) - 1U);
        m.last_count = config->read_count() & m.count_mask;
        m.now_tick = m.last_count;
        m.now_ms = 0U;
        m.sync_ms = 0U;

        m.phase = PHASE_IDLE;
        m.sequence = config->sequence_seed;
        m.request_tick = 0U;
        m.poll_tick = 0U;
        m.next_request_tick = 0U;
        m.rx_tick = 0U;
        m.poll_sent = false;
        m.tx_count = 0U;
        m.tx_valid = false;
        for (i = 0U; i < TSYNC_ROUND_TRIP_HISTORY; ++i) {
            m.trips[i] = 0U;
        }
        m.trip_count = 0U;
        m.trip_next = 0U;
        m.late_count = 0U;
        m.warmup_period_tick = ms_to_tick(config->warmup_period_ms);
        m.sync_period_tick = ms_to_tick(config->sync_period_ms);
        m.timeout_tick = ms_to_tick(TSYNC_REQUEST_TIMEOUT_MS);
        m.poll_interval_tick = ms_to_tick(TSYNC_POLL_INTERVAL_MS);
        m.hold_tick = m.sync_period_tick * TSYNC_HOLD_PERIODS;

        (void)tsync_model_init_window(&m.window, config->tick_hz);
        m.line = m.window.line;
        m.rejected_count = 0U;
        m.observation_count = 0U;
        m.reject_run = 0U;
        m.lost = false;

        for (i = 0U; i < TSYNC_MASTER_PEERS; ++i) {
            m.peers[i].tx_tick = 0U;
            m.peers[i].sequence = 0U;
            m.peers[i].armed = false;
            m.peers[i].complete = false;
        }
        m.ready = true;
        result = TSYNC_OK;
    }
    return result;
}

int32_t tsync_feed_tick_ms(uint32_t interval_ms)
{
    int32_t result = TSYNC_E_STATE;

    if (m.ready) {
        bool drop = false;
        const uint32_t key = lock_state();
        const uint64_t now = read_now();

        m.now_ms += interval_ms;
        /* 距最后一次时间对齐太久：模型不再可信。无符号减法，now_ms 回卷也成立。 */
        if ((m.config.role == TSYNC_ROLE_SLAVE) && m.line.valid &&
            ((m.now_ms - m.sync_ms) > LOST_TIMEOUT_MS)) {
            m.line.valid = false;
            m.phase = PHASE_IDLE;          /* 进行中的对时也作废，马上重新请求 */
            m.next_request_tick = now;
            drop = true;
        }
        unlock_state(key);

        if (drop) {
            slave_drop_model(true);
        }
        result = TSYNC_OK;
    }
    return result;
}

int32_t tsync_get_common_tick(uint32_t event_count, uint64_t *common_tick)
{
    int32_t result = TSYNC_E_STATE;

    if (common_tick == NULL) {
        result = TSYNC_E_PARAM;
    } else if (m.ready) {
        const uint32_t key = lock_state();
        const uint64_t local = read_event(event_count);
        const tsync_model_line_t line = m.line;

        unlock_state(key);
        if (m.config.role == TSYNC_ROLE_MASTER) {
            *common_tick = local;
            result = TSYNC_OK;
        } else {
            uint64_t value = 0U;

            result = tsync_model_get_master_tick(&line, local, &value);
            if (result == TSYNC_OK) {
                *common_tick = value;
            }
        }
    } else {
        /* 未初始化 */
    }
    return result;
}

int32_t tsync_get_local_tick(uint64_t common_tick, uint64_t *local_tick)
{
    int32_t result = TSYNC_E_STATE;

    if (local_tick == NULL) {
        result = TSYNC_E_PARAM;
    } else if (m.ready) {
        const uint32_t key = lock_state();
        const tsync_model_line_t line = m.line;

        (void)read_now();
        unlock_state(key);
        if (m.config.role == TSYNC_ROLE_MASTER) {
            *local_tick = common_tick;
            result = TSYNC_OK;
        } else {
            uint64_t value = 0U;

            result = tsync_model_get_local_tick(&line, common_tick, &value);
            if (result == TSYNC_OK) {
                *local_tick = value;
            }
        }
    } else {
        /* 未初始化 */
    }
    return result;
}

int32_t tsync_get_status(tsync_status_t *status)
{
    int32_t result = TSYNC_E_STATE;

    if (status == NULL) {
        result = TSYNC_E_PARAM;
    } else if (m.ready) {
        const uint32_t key = lock_state();
        const uint64_t now = read_now();

        status->state = TSYNC_STATE_LOCKED;
        status->version = 0U;
        status->observation_count = 0U;
        status->rejected_count = 0U;
        status->late_count = 0U;
        status->rms_ns = 0U;
        status->age_ns = 0U;
        status->error_ns = 0U;
        status->skew_ppb = 0;
        if (m.config.role == TSYNC_ROLE_SLAVE) {
            uint64_t age_tick = 0U;
            uint32_t error_ns = 0U;

            status->state = slave_state(now, &age_tick, &error_ns);
            status->version = m.line.version;
            status->observation_count = m.observation_count;
            status->rejected_count = m.rejected_count;
            status->late_count = m.late_count;
            status->error_ns = error_ns;
            if (m.line.valid) {
                const uint64_t second = age_tick / m.config.tick_hz;
                const uint64_t rest = age_tick % m.config.tick_hz;
                const int64_t skew = m.line.skew_q40;
                const uint64_t magnitude = (skew >= 0) ? (uint64_t)skew : (uint64_t)(-skew);
                /* |skew| ≤ 200 ppm，Q40 下 < 2^28；乘 1e9 不会溢出 */
                const int32_t ppb = (int32_t)((magnitude * 1000000000U) >> 40U);

                status->rms_ns = m.line.rms_ns;
                status->age_ns = (second * 1000000000U) + ((rest * 1000000000U) / m.config.tick_hz);
                status->skew_ppb = (skew >= 0) ? ppb : -ppb;
            }
        }
        unlock_state(key);
        result = TSYNC_OK;
    } else {
        /* 未初始化 */
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* slave                                                               */
/* ------------------------------------------------------------------ */

int32_t tsync_slave_encode_tx_payload(uint8_t *payload, uint32_t size, uint32_t *length)
{
    int32_t result = TSYNC_NOT_DUE;

    if ((payload == NULL) || (length == NULL) || (size < REQUEST_SIZE)) {
        result = TSYNC_E_PARAM;
    } else if (!is_ready(TSYNC_ROLE_SLAVE)) {
        result = TSYNC_E_STATE;
    } else {
        uint64_t age_tick = 0U;
        uint32_t error_ns = 0U;
        uint8_t kind = 0U;
        uint16_t sequence = 0U;
        bool drop;
        const uint32_t key = lock_state();
        const uint64_t now = read_now();

        /* 模型已经过期：先在锁内让它失效，窗口留到锁外清空 */
        drop = m.line.valid && (slave_state(now, &age_tick, &error_ns) == TSYNC_STATE_LOST);
        if (drop) {
            m.line.valid = false;
        }

        /* 本次对时超时：放弃，立即重新请求 */
        if ((m.phase != PHASE_IDLE) && ((now - m.request_tick) > m.timeout_tick)) {
            m.phase = PHASE_IDLE;
            m.next_request_tick = now;
        }

        if (m.phase == PHASE_IDLE) {
            if (now >= m.next_request_tick) {
                m.sequence = (uint16_t)(m.sequence + 1U);
                m.phase = PHASE_WAIT_ACK;
                m.request_tick = now;
                m.poll_sent = false;
                m.tx_valid = false;
                kind = TSYNC_KIND_REQUEST;
            }
        } else if (m.phase == PHASE_WAIT_FOLLOWUP) {
            if ((!m.poll_sent) || ((now - m.poll_tick) >= m.poll_interval_tick)) {
                m.poll_sent = true;
                m.poll_tick = now;
                kind = TSYNC_KIND_POLL;
            }
        } else {
            /* PHASE_WAIT_ACK：请求已经交给应用，等它被确认 */
        }
        sequence = m.sequence;
        unlock_state(key);

        if (drop) {
            slave_drop_model(true);
        }
        if (kind != 0U) {
            payload[0] = kind;
            write_u16(&payload[1], sequence);
            *length = REQUEST_SIZE;
            result = TSYNC_OK;
        }
    }
    return result;
}

int32_t tsync_slave_set_tx_timestamp(uint32_t capture_count)
{
    int32_t result = TSYNC_IGNORED;

    if (!is_ready(TSYNC_ROLE_SLAVE)) {
        result = TSYNC_E_STATE;
    } else {
        const uint32_t key = lock_state();

        (void)read_now();
        if (m.phase == PHASE_WAIT_ACK) {
            m.tx_count = capture_count & m.count_mask;
            m.tx_valid = true;
            result = TSYNC_OK;
        }
        unlock_state(key);
    }
    return result;
}

int32_t tsync_slave_set_rx_timestamp(uint32_t capture_count)
{
    int32_t result = TSYNC_IGNORED;

    if (!is_ready(TSYNC_ROLE_SLAVE)) {
        result = TSYNC_E_STATE;
    } else {
        const uint32_t key = lock_state();
        const uint64_t tick = read_event(capture_count);

        if (m.phase == PHASE_WAIT_ACK) {
            bool late = false;

            if (m.tx_valid) {
                late = slave_check_trip((capture_count - m.tx_count) & m.count_mask);
                m.tx_valid = false;
            }
            if (late) {
                /* 这个 ACK 的时间戳不可信：不取回，等下一个对时周期 */
                ++m.late_count;
                m.phase = PHASE_IDLE;
                m.next_request_tick = m.request_tick
                                    + (m.line.valid ? m.sync_period_tick : m.warmup_period_tick);
                result = TSYNC_E_LATE;
            } else {
                m.rx_tick = tick;
                m.phase = PHASE_WAIT_FOLLOWUP;
                result = TSYNC_OK;
            }
        }
        unlock_state(key);
    }
    return result;
}

int32_t tsync_slave_decode_rx_payload(const uint8_t *payload, uint32_t size)
{
    int32_t result;

    if ((payload == NULL) || (size != FOLLOWUP_SIZE) || (payload[0] != TSYNC_KIND_FOLLOWUP)) {
        result = TSYNC_E_PARAM;
    } else if (!is_ready(TSYNC_ROLE_SLAVE)) {
        result = TSYNC_E_STATE;
    } else {
        const uint16_t sequence = read_u16(&payload[1]);
        const uint64_t master_tick = read_u64(&payload[3]);
        uint64_t local_tick = 0U;
        uint64_t request_tick = 0U;
        bool matched = false;
        uint32_t key = lock_state();

        (void)read_now();
        if ((m.phase == PHASE_WAIT_FOLLOWUP) && (sequence == m.sequence)) {
            matched = true;
            local_tick = m.rx_tick;
            request_tick = m.request_tick;
            m.phase = PHASE_IDLE;
        }
        unlock_state(key);

        if (!matched) {
            result = TSYNC_E_SEQUENCE;
        } else {
            bool reset = false;

            result = tsync_model_add_observation(&m.window, local_tick, master_tick);

            key = lock_state();
            m.rejected_count = m.window.rejected_count;
            m.observation_count = m.window.count;
            if (result >= 0) {
                m.sync_ms = m.now_ms;
                m.reject_run = 0U;
                m.lost = false;
                if (result == TSYNC_PUBLISHED) {
                    m.line = m.window.line;
                }
            } else {
                ++m.reject_run;
                reset = (m.reject_run >= TSYNC_OUTLIER_RESET_COUNT);
            }
            m.next_request_tick = request_tick
                                + (m.line.valid ? m.sync_period_tick : m.warmup_period_tick);
            unlock_state(key);

            /* 连续拒收：主机的时间轴变了，旧模型不再成立 */
            if (reset) {
                slave_drop_model(false);
                key = lock_state();
                m.next_request_tick = request_tick + m.warmup_period_tick;
                unlock_state(key);
            }
        }
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* master                                                              */
/* ------------------------------------------------------------------ */

int32_t tsync_master_decode_rx_payload(uint8_t peer, const uint8_t *payload, uint32_t size,
                                       uint8_t *reply, uint32_t reply_size, uint32_t *reply_length)
{
    int32_t result = TSYNC_E_PARAM;

    if (reply_length != NULL) {
        *reply_length = 0U;
    }
    if ((payload == NULL) || (reply_length == NULL) || (peer >= TSYNC_MASTER_PEERS) ||
        (size != REQUEST_SIZE)) {
        /* 参数错误 */
    } else if (!is_ready(TSYNC_ROLE_MASTER)) {
        result = TSYNC_E_STATE;
    } else {
        const uint16_t sequence = read_u16(&payload[1]);
        master_peer_t *record = &m.peers[peer];
        const uint32_t key = lock_state();

        (void)read_now();
        if (payload[0] == TSYNC_KIND_REQUEST) {
            /* 新请求或请求重发：覆盖旧记录，等随后的 ACK 发送时刻 */
            record->sequence = sequence;
            record->armed = true;
            record->complete = false;
            result = TSYNC_OK;
        } else if (payload[0] == TSYNC_KIND_POLL) {
            if ((!record->complete) || (record->sequence != sequence)) {
                result = TSYNC_E_SEQUENCE;
            } else if ((reply != NULL) && (reply_size >= FOLLOWUP_SIZE)) {
                reply[0] = TSYNC_KIND_FOLLOWUP;
                write_u16(&reply[1], sequence);
                write_u64(&reply[3], record->tx_tick);
                *reply_length = FOLLOWUP_SIZE;
                result = TSYNC_OK;
            } else {
                /* 回复缓冲区不够 */
            }
        } else {
            /* 未知的消息种类 */
        }
        unlock_state(key);
    }
    return result;
}

int32_t tsync_master_set_tx_timestamp(uint8_t peer, uint32_t capture_count)
{
    int32_t result = TSYNC_IGNORED;

    if (peer >= TSYNC_MASTER_PEERS) {
        result = TSYNC_E_PARAM;
    } else if (!is_ready(TSYNC_ROLE_MASTER)) {
        result = TSYNC_E_STATE;
    } else {
        master_peer_t *record = &m.peers[peer];
        const uint32_t key = lock_state();
        const uint64_t tick = read_event(capture_count);

        if (record->armed) {
            record->tx_tick = tick;
            record->armed = false;
            record->complete = true;
            result = TSYNC_OK;
        }
        unlock_state(key);
    }
    return result;
}
