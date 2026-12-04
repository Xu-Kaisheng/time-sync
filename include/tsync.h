/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file tsync.h
 * @brief 主从时间同步对外接口（单例模块，不含硬件和无线收发）。
 *
 * 固定流程（所有平台相同，由 slave 发起）：
 *
 *   1. slave 请求        tsync_slave_encode_tx_payload 生成「请求(seq)」，应用发出
 *   2. master 应答       应用把收到的包交给 tsync_master_decode_rx_payload；
 *                        master 回 ACK，硬件锁存 ACK 的发送时刻，交给 tsync_master_set_tx_timestamp
 *   3. slave 收到应答    硬件锁存同一个 ACK 的接收时刻，交给 tsync_slave_set_rx_timestamp
 *   4. slave 请求取回    tsync_slave_encode_tx_payload 生成「取回(seq)」，应用发出
 *   5. master 发回时刻   tsync_master_decode_rx_payload 核对 seq 后写出「补报(seq, 第 2 步的发送时刻)」，
 *                        应用发回；slave 把它交给 tsync_slave_decode_rx_payload，库配对、拟合、更新状态
 *
 * 一次观测是同一个 ACK 在 master 上的发送时刻和在 slave 上的接收时刻。
 *
 * 库负责：三种消息的生成、解析和区分，seq 配对，请求与取回的节奏和超时，
 *         判断哪一个 ACK 的时间戳有效，硬件计数展开成 64 位 tick，拟合，状态机，时间换算。
 * 应用负责：硬件锁存时间戳，三个回调（读计数、开关中断），
 *           给 tsync 包分配一个类型码并在收发时转交，无线收发本身；
 *           开机调用一次 tsync_init_module，主循环里周期调用 tsync_feed_tick_ms。
 */
#ifndef TSYNC_H
#define TSYNC_H

#include <stdbool.h>
#include <stdint.h>

/* ---------- 返回值：非负表示成功，负数表示错误 ---------- */
#define TSYNC_OK            (0)
#define TSYNC_WARMING       (1)   /**< 观测已接受，模型仍在预热，没有新发布 */
#define TSYNC_PUBLISHED     (2)   /**< 观测已接受，并发布了新模型 */
#define TSYNC_NOT_DUE       (3)   /**< 现在没有要发送的内容 */
#define TSYNC_IGNORED       (4)   /**< 输入与当前流程无关，已忽略（例如取回包的 ACK 时间戳） */
#define TSYNC_E_PARAM       (-1)  /**< 参数非法、空指针、缓冲区太小或消息格式错误 */
#define TSYNC_E_STATE       (-2)  /**< 未初始化、角色不符，或模型尚未生效 */
#define TSYNC_E_ORDER       (-3)  /**< 观测的本地 tick 不单调，拒收 */
#define TSYNC_E_OUTLIER     (-4)  /**< 观测偏离当前模型的预测太远，拒收 */
#define TSYNC_E_RANGE       (-5)  /**< 换算点离模型锚点太远，超出定点运算范围 */
#define TSYNC_E_LATE        (-7)  /**< 这次请求的往返时间偏长，ACK 的时间戳不可信，本次对时已放弃 */
#define TSYNC_E_SEQUENCE    (-6)  /**< seq 与记录不符，或缺少对应的时间戳，丢弃 */

/* ---------- 消息（小端）。第 1 字节是库内部的消息种类，应用不需要解析 ---------- */
#define TSYNC_KIND_REQUEST  (1U)   /**< slave → master：kind(1) + seq(2) */
#define TSYNC_KIND_POLL     (2U)   /**< slave → master：kind(1) + seq(2) */
#define TSYNC_KIND_FOLLOWUP (3U)   /**< master → slave：kind(1) + seq(2) + master TX tick(8) */
#define TSYNC_MESSAGE_MAX_SIZE (11U) /**< 最长消息的字节数，应用按它预留缓冲区 */

/* ---------- 编译期参数 ---------- */
#ifndef TSYNC_MASTER_PEERS
#define TSYNC_MASTER_PEERS        (8U)    /**< master 能同时服务的 slave 数，peer 取 0..N-1 */
#endif
#ifndef TSYNC_REQUEST_TIMEOUT_MS
#define TSYNC_REQUEST_TIMEOUT_MS  (500U)  /**< 一次对时从请求到补报的最长时间，超时后重新请求 */
#endif
#ifndef TSYNC_OUTLIER_RESET_COUNT
#define TSYNC_OUTLIER_RESET_COUNT (8U)    /**< slave：连续拒收这么多次观测后，丢弃模型重新预热 */
#endif
#ifndef TSYNC_ROUND_TRIP_HISTORY
#define TSYNC_ROUND_TRIP_HISTORY  (15U)   /**< slave：往返时间筛选用最近这么多次往返的中位数作基准，2..31 */
#endif
#ifndef TSYNC_LATE_ACK_NS
#define TSYNC_LATE_ACK_NS         (300U)  /**< slave：往返时间比基准长出这么多就放弃本次对时 */
#endif
#ifndef TSYNC_POLL_INTERVAL_MS
#define TSYNC_POLL_INTERVAL_MS    (20U)   /**< 还没拿到补报时，重发取回的间隔 */
#endif

typedef enum {
    TSYNC_ROLE_MASTER = 0,  /**< 本机就是共同时间轴 */
    TSYNC_ROLE_SLAVE  = 1
} tsync_role_t;

typedef enum {
    TSYNC_STATE_WARMUP = 0, /**< 还没有可用模型；LOST 或连续拒收之后也会回到这里 */
    TSYNC_STATE_LOCKED = 1, /**< 模型新鲜，误差预算在门限内 */
    TSYNC_STATE_HOLD   = 2, /**< 一段时间没有新观测，沿用最近的模型 */
    TSYNC_STATE_LOST   = 3  /**< 太久没有观测，或误差预算超出门限 */
} tsync_state_t;

/** @brief 读硬件计数器的当前值。线程和 ISR 中都会被调用。 */
typedef uint32_t (*tsync_read_fn_t)(void);

/**
 * @brief 进入临界区，返回进入前的中断状态。
 *
 * 必须屏蔽所有会调用本模块 ISR 安全函数的中断，包括无线协议栈的高优先级回调，并且可以嵌套。
 */
typedef uint32_t (*tsync_lock_fn_t)(void);

/** @brief 退出临界区，恢复 lock 返回的中断状态。 */
typedef void (*tsync_unlock_fn_t)(uint32_t key);

typedef struct {
    tsync_role_t      role;
    uint32_t          tick_hz;          /**< 计数器频率，与应用配置定时器时用的值相同，不得为 0 */
    uint8_t           counter_bits;     /**< 计数器位数，8..32 */
    uint16_t          sequence_seed;    /**< slave：seq 初值，应用每次初始化传入随机数，防止重启后与旧记录同号 */
    uint32_t          warmup_period_ms; /**< slave：预热阶段两次对时的间隔 */
    uint32_t          sync_period_ms;   /**< slave：锁定后两次对时的间隔 */
    tsync_read_fn_t   read_count;       /**< 不得为 NULL */
    tsync_lock_fn_t   lock_irq;         /**< 与 unlock_irq 同时为 NULL，表示调用者保证只在单一上下文中使用本模块 */
    tsync_unlock_fn_t unlock_irq;
} tsync_config_t;

/** @brief 诊断与遥测用快照。master 的 state 恒为 LOCKED，其余字段为 0。 */
typedef struct {
    tsync_state_t state;
    uint16_t      version;           /**< 每发布一次模型加 1 */
    uint16_t      observation_count; /**< 窗口中的观测数 */
    uint32_t      rejected_count;    /**< 累计拒收的观测数 */
    uint32_t      late_count;        /**< 累计因往返时间偏长而放弃的对时次数 */
    uint32_t      rms_ns;            /**< 拟合残差 RMS */
    uint64_t      age_ns;            /**< 现在距模型锚点的时长 */
    uint32_t      error_ns;          /**< 按 age 估计的误差预算 */
    int32_t       skew_ppb;          /**< 仅供诊断：主机频率相对本机的偏差 */
} tsync_status_t;

/*
 * 应用只需要做两件事，其余由库自己识别和恢复，不需要通知库：
 *   1. 开机调用一次 tsync_init_module。
 *   2. 在主循环里周期调用 tsync_feed_tick_ms，传入距上一次调用过了多少毫秒（用系统时钟量）。
 *
 * 库本身只有一个会回卷的硬件计数器，长时间没被调用时，单靠它数不出回卷了几圈，会把很久以前的模型
 * 误当成新的。tsync_feed_tick_ms 让库有了一个不回卷的毫秒时间：库内部累加出一个全局毫秒时间戳，
 * 并记下最后一次时间对齐（观测被接受）时的毫秒时间戳。每次调用时比较两者：
 * 相差超过 5 s，slave 就丢弃模型（状态 LOST），重新预热，不会再用过期的模型给出错误的公用时间。
 *
 * 其余情况的处理：
 * - 通信中短暂掉帧：沿用现有模型（HOLD），掉的那一轮超时后自动重新请求。
 * - 断链：slave 的模型太久没有新观测（或误差预算超限）时进入 LOST，库丢弃模型和窗口，
 *   链路恢复后从下一次观测起重新预热。
 * - 主机重启或更换主机：slave 连续 TSYNC_OUTLIER_RESET_COUNT 次观测被拒收
 *   （TSYNC_E_ORDER / TSYNC_E_OUTLIER）时，库丢弃模型和窗口，回到 WARMUP。
 * - master 不需要恢复：新的「请求」会覆盖该 peer 的旧记录，seq 不符的「取回」返回 TSYNC_E_SEQUENCE。
 */

/* ======================= 通用 ======================= */

/**
 * @brief 初始化模块，清空全部状态。
 * @return TSYNC_OK；config 或 read_count 为空、tick_hz 为 0、counter_bits 越界、
 *         slave 的周期为 0，或锁回调只给了一个时，返回 TSYNC_E_PARAM。
 * @note 仅限线程上下文；开机时在其他函数之前调用一次，之后不需要再调用。
 *       重复调用的效果是全部重来；master 重复调用会让共同时间轴重新开始，所有 slave 都要重新对时。
 */
int32_t tsync_init_module(const tsync_config_t *config);

/**
 * @brief 喂给库一段经过的时间（毫秒）。应用在主循环里周期调用。
 *
 * 库把它累加成一个全局毫秒时间戳，与最后一次时间对齐的时刻比较，超过 5 s 就丢弃模型重新预热。
 * 调用间隔没有严格要求，几毫秒到几秒都可以；休眠醒来后照常调用，把休眠的时长算进去即可。
 * 不足 1 ms 的零头留到下一次再算，不要每次都舍掉。
 * @param interval_ms 距上一次调用本函数经过的毫秒数，用与硬件计数器无关的时钟测量（系统运行时间、RTC）。
 *                    精度要求很低，差几十毫秒没有影响。
 * @return TSYNC_OK；未初始化返回 TSYNC_E_STATE。
 * @note 仅限线程上下文，并且不能与另外两个仅限线程的函数互相抢占。
 */
int32_t tsync_feed_tick_ms(uint32_t interval_ms);

/**
 * @brief 把本地捕获的计数值换算成公用时间戳（共同 tick，即主机 tick）。
 *
 * 例如给 IMU DRDY 的捕获值打时间戳，各从机的样本就能按同一条时间轴对齐。
 * 取当前的公用时间时，传入 read_count 的结果。
 * @param event_count 已经发生的事件的计数值：硬件捕获寄存器的值，或刚读到的计数。
 *                    距现在必须小于 2^(counter_bits-1) 个 tick，所以要在事件后及时换算，不能先存计数、过后再换。
 * @return TSYNC_OK；未初始化或模型尚未生效时返回 TSYNC_E_STATE，*common_tick 不变；
 *         离模型锚点太远返回 TSYNC_E_RANGE。master 只做展开，不做换算。
 * @note 线程和 ISR 都可调用；纯整数运算。
 */
int32_t tsync_get_common_tick(uint32_t event_count, uint64_t *common_tick);

/**
 * @brief 获得公用时间戳对应的本地时间戳（本地 tick）。
 *
 * 例如要在公用时刻 T 启动采样或翻转引脚：把结果的低 counter_bits 位写进本地定时器的比较寄存器。
 * @param common_tick 公用时间轴上的时刻（共同 tick）。
 * @return TSYNC_OK；未初始化或模型尚未生效时返回 TSYNC_E_STATE，*local_tick 不变；
 *         离模型锚点太远返回 TSYNC_E_RANGE。master 为恒等映射。
 * @note 线程和 ISR 都可调用；纯整数运算。
 */
int32_t tsync_get_local_tick(uint64_t common_tick, uint64_t *local_tick);

/**
 * @brief 取当前状态快照。
 * @note 线程和 ISR 都可调用。
 */
int32_t tsync_get_status(tsync_status_t *status);

/* ======================= slave ======================= */

/**
 * @brief 编码下一条要发给 master 的消息。应用周期调用，返回 TSYNC_OK 就把 payload 发出去。
 *
 * 库不做无线发送：本函数只把消息写进 payload，真正发送由应用完成。
 *
 * 库自己决定发什么、什么时候发：
 * - 到了对时时间：生成「请求」（新的 seq）。
 * - 请求的 ACK 时间戳已经送入、补报还没到：生成「取回」，每隔 TSYNC_POLL_INTERVAL_MS 重发。
 * - 超过 TSYNC_REQUEST_TIMEOUT_MS 仍未完成：放弃本次，下次调用重新请求。
 * @param payload 写入消息的位置（应用包头之后），至少 TSYNC_MESSAGE_MAX_SIZE 字节。
 * @param length  输出实际写入的字节数。
 * @return TSYNC_OK 表示已写入，应用应立即发送；TSYNC_NOT_DUE 表示现在不用发。
 * @note 仅限线程上下文。
 */
int32_t tsync_slave_encode_tx_payload(uint8_t *payload, uint32_t size, uint32_t *length);

/**
 * @brief 设置一个包的发送时刻（硬件捕获的计数值）。可选：调用了它，库才做往返时间筛选。
 *
 * 少数 ACK 的接收时间戳会晚报（nRF54L15 上约半个比特）：接收机要等地址解码完成才给出事件，
 * 解码用时随信号质量变化，所以晚报的比例会随信号强度变化。这些 ACK 的往返时间
 * （ACK 接收时刻 − 请求发送时刻）比正常的长，只用本机的两个时间戳就能认出来。
 * 库保留最近 TSYNC_ROUND_TRIP_HISTORY 次往返，往返时间比它们的中位数长出 TSYNC_LATE_ACK_NS 以上时，
 * 放弃本次对时（不再取回），到下一个对时周期重新请求。历史未满时一律放行。
 *
 * 接口约定：tsync_slave_encode_tx_payload 给出的包发出后、它的 ACK 到达前调用，不区分请求还是取回；
 * 库只采用请求的发送时刻，其余返回 TSYNC_IGNORED。重传时每次发送都调用，库保留最后一次。
 * 时间戳与接收时刻用同一个定时器、取包的同一位置（nRF 为 ADDRESS 事件）。
 * @return TSYNC_OK / TSYNC_IGNORED。
 * @note 线程和 ISR 都可调用，只记录不计算。
 */
int32_t tsync_slave_set_tx_timestamp(uint32_t capture_count);

/**
 * @brief 设置一个 ACK 的接收时刻（硬件捕获的计数值）。重复调用时库保留有效的那一次。
 *
 * 接口约定：tsync_slave_encode_tx_payload 给出的包被 master 确认后调用，不区分请求还是取回；
 * 库只采用请求的 ACK，其余返回 TSYNC_IGNORED。发送失败时不要调用。
 * 时间戳必须由硬件在 ACK 的固定位置锁存（nRF 为 ADDRESS 事件），并且和 master 端取同一位置。
 * @return TSYNC_OK / TSYNC_IGNORED；往返时间偏长、本次对时已放弃时返回 TSYNC_E_LATE。
 * @note 线程和 ISR 都可调用。做往返时间筛选时会对最近几次往返排序取中位数，其余只记录。
 */
int32_t tsync_slave_set_rx_timestamp(uint32_t capture_count);

/**
 * @brief 解码 master 发来的 tsync 消息（补报）：应用收到后原样交给库。库核对 seq，配对成功后加入观测并拟合。
 * @return TSYNC_WARMING / TSYNC_PUBLISHED；seq 不符或缺少接收时刻返回 TSYNC_E_SEQUENCE；
 *         拒收原因见 TSYNC_E_ORDER、TSYNC_E_OUTLIER。
 * @note 仅限线程上下文：内部遍历观测窗口做拟合，耗时较长。
 */
int32_t tsync_slave_decode_rx_payload(const uint8_t *payload, uint32_t size);

/* ======================= master ======================= */

/**
 * @brief 解码某个 slave 发来的 tsync 消息：应用收到后原样交给库，并取得需要回复的内容。
 *
 * - 收到「请求」：记下 seq，等待随后的 ACK 发送时刻。没有回复。
 * - 收到「取回」：seq 与记录一致且发送时刻已有，则把「补报」写入 reply。
 *   补报一直保留到该 peer 发来新请求，重复取回会得到同一份补报。
 * @param peer         0..TSYNC_MASTER_PEERS-1，由应用从包头中的节点号映射。
 * @param reply        写入回复的位置（应用包头之后），至少 TSYNC_MESSAGE_MAX_SIZE 字节。
 * @param reply_length 输出回复的字节数；为 0 表示没有回复。
 * @return TSYNC_OK；取回的 seq 不符或发送时刻还没有，返回 TSYNC_E_SEQUENCE，reply_length 为 0。
 * @note 线程和 ISR 都可调用，只记录不计算。
 */
int32_t tsync_master_decode_rx_payload(uint8_t peer, const uint8_t *payload, uint32_t size,
                                       uint8_t *reply, uint32_t reply_size, uint32_t *reply_length);

/**
 * @brief 设置发给某个 peer 的 ACK 的发送时刻（硬件捕获的计数值）。
 *
 * 接口约定：每次给该 peer 发完 ACK 都可以调用；库只采用紧跟在「请求」之后的那一次，
 * 其余返回 TSYNC_IGNORED。请求重传时库保留最后一次。锁存位置与 slave 端相同。
 * @return TSYNC_OK / TSYNC_IGNORED。
 * @note 线程和 ISR 都可调用，只记录不计算。
 */
int32_t tsync_master_set_tx_timestamp(uint8_t peer, uint32_t capture_count);

#endif /* TSYNC_H */
