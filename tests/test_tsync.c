/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file test_tsync.c
 * @brief 主机端仿真测试：一个进程里同时跑一份 master 和一份 slave，用两块虚拟时钟验证对时。
 *
 * 两块时钟都是 16 MHz、32 位计数器；slave 相对 master 有固定频差和随机初相，
 * 时间戳带 ±1 tick 抖动。master 的计数器在仿真开始后不久回卷，slave 在约 250 s 处回卷。
 */
#include <stdio.h>
#include <stdlib.h>

#include "tsync.h"

/* 两份改了前缀的 tsync.c，见 unit_master.c / unit_slave.c */
int32_t m_init_module(const tsync_config_t *config);
int32_t m_feed_tick_ms(uint32_t interval_ms);
int32_t m_get_common_tick(uint32_t event_count, uint64_t *common_tick);
int32_t m_get_local_tick(uint64_t common_tick, uint64_t *local_tick);
int32_t m_get_status(tsync_status_t *status);
int32_t m_slave_encode_tx_payload(uint8_t *payload, uint32_t size, uint32_t *length);
int32_t m_master_decode_rx_payload(uint8_t peer, const uint8_t *payload, uint32_t size,
                                   uint8_t *reply, uint32_t reply_size, uint32_t *reply_length);
int32_t m_master_set_tx_timestamp(uint8_t peer, uint32_t capture_count);
int32_t s_init_module(const tsync_config_t *config);
int32_t s_feed_tick_ms(uint32_t interval_ms);
int32_t s_get_common_tick(uint32_t event_count, uint64_t *common_tick);
int32_t s_get_local_tick(uint64_t common_tick, uint64_t *local_tick);
int32_t s_get_status(tsync_status_t *status);
int32_t s_slave_encode_tx_payload(uint8_t *payload, uint32_t size, uint32_t *length);
int32_t s_slave_set_tx_timestamp(uint32_t capture_count);
int32_t s_slave_set_rx_timestamp(uint32_t capture_count);
int32_t s_slave_decode_rx_payload(const uint8_t *payload, uint32_t size);
int32_t s_master_set_tx_timestamp(uint8_t peer, uint32_t capture_count);

#define TICK_HZ      (16000000U)
#define SKEW_PPM     (23)                 /* slave 比 master 快 23 ppm */
#define STEP_NS      (1000000ULL)         /* 应用主循环 1 ms 一次 */

static uint64_t now_ns;                   /* 仿真的真实时间 */
static uint64_t master_base = 0xFFF00000ULL;
static uint64_t slave_base = 0x12345678ULL;
static uint32_t random_state = 12345U;
static int failures;
static uint32_t late_percent;              /* 这么多比例的 ACK 接收时间戳晚报 8 tick（500 ns） */
static bool filter_enabled;               /* 应用是否把请求的发送时刻交给库 */
static uint32_t late_state = 777U;

#define CHECK(cond) do { if (!(cond)) { ++failures; printf("  FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static uint64_t master_tick_at(uint64_t ns) { return ((ns * 16U) / 1000U) + master_base; }
static uint64_t slave_tick_at(uint64_t ns)
{
    const uint64_t base = (ns * 16U) / 1000U;
    return base + ((base * (uint64_t)SKEW_PPM) / 1000000U) + slave_base;
}
static uint32_t master_read(void) { return (uint32_t)master_tick_at(now_ns); }
static uint32_t slave_read(void) { return (uint32_t)slave_tick_at(now_ns); }

static int32_t jitter(void)               /* -1、0、+1 tick */
{
    random_state = (random_state * 1664525U) + 1013904223U;
    return (int32_t)((random_state >> 16U) % 3U) - 1;
}

static uint64_t hook_ns;                  /* 上一次调用 tsync_feed_tick_ms 的时刻 */

/** @brief 应用主循环里的那一次调用：把距上次过了多少毫秒告诉两端的库。 */
static void update_both(void)
{
    const uint64_t interval = (now_ns - hook_ns) / 1000000U;
    const uint32_t interval_ms = (interval < UINT32_MAX) ? (uint32_t)interval : UINT32_MAX;

    hook_ns += interval * 1000000U;                        /* 不足 1 ms 的零头留到下一次 */
    (void)m_feed_tick_ms(interval_ms);
    (void)s_feed_tick_ms(interval_ms);
}

static tsync_state_t slave_state(void)
{
    tsync_status_t status;

    (void)s_get_status(&status);
    return status.state;
}

/** @brief 现在这一刻，slave 换算出的公用时间与 master 的真值相差多少 tick。 */
static int64_t common_error(int32_t *rc)
{
    uint64_t truth = 0U;
    uint64_t value = 0U;

    (void)m_get_common_tick(master_read(), &truth);
    *rc = s_get_common_tick(slave_read(), &value);
    return (int64_t)(value - truth);
}

/**
 * @brief 仿真 duration_ms 毫秒。link 为假时无线不通：包发不出去，也就没有 ACK。
 * @return 这段时间里 |误差| 的最大值（只统计 LOCKED 且换算成功的时刻）。
 */
static int64_t run(uint32_t duration_ms, bool link)
{
    int64_t worst = 0;
    uint32_t i;

    for (i = 0U; i < duration_ms; ++i) {
        uint8_t tx[TSYNC_MESSAGE_MAX_SIZE];
        uint8_t reply[TSYNC_MESSAGE_MAX_SIZE];
        uint32_t tx_length = 0U;
        uint32_t reply_length = 0U;

        update_both();
        if ((s_slave_encode_tx_payload(tx, sizeof(tx), &tx_length) == TSYNC_OK) && link) {
            const uint64_t ack_ns = now_ns + 150000U;      /* ACK 的 ADDRESS 时刻 */
            const uint32_t master_capture = (uint32_t)master_tick_at(ack_ns);
            uint32_t slave_capture = (uint32_t)((int64_t)slave_tick_at(ack_ns) + jitter());

            if (filter_enabled) {
                (void)s_slave_set_tx_timestamp((uint32_t)slave_tick_at(now_ns));
            }
            if (late_percent != 0U) {
                late_state = (late_state * 1664525U) + 1013904223U;
                if (((late_state >> 16U) % 100U) < late_percent) {
                    slave_capture += 8U;
                }
            }

            (void)m_master_decode_rx_payload(0U, tx, tx_length, reply, sizeof(reply), &reply_length);
            now_ns = ack_ns + 50000U;                      /* 回调在 ACK 之后才运行 */
            (void)m_master_set_tx_timestamp(0U, master_capture);
            (void)s_slave_set_rx_timestamp(slave_capture);
            if (reply_length > 0U) {
                (void)s_slave_decode_rx_payload(reply, reply_length);
            }
        }
        now_ns += STEP_NS;

        if (slave_state() == TSYNC_STATE_LOCKED) {
            int32_t rc = 0;
            const int64_t error = common_error(&rc);

            if (rc == TSYNC_OK) {
                const int64_t magnitude = (error >= 0) ? error : -error;

                if (magnitude > worst) {
                    worst = magnitude;
                }
            }
        }
    }
    return worst;
}

static void init_both(void)
{
    tsync_config_t config = { 0 };

    config.role = TSYNC_ROLE_MASTER;
    config.tick_hz = TICK_HZ;
    config.counter_bits = 32U;
    config.read_count = master_read;
    CHECK(m_init_module(&config) == TSYNC_OK);

    config.role = TSYNC_ROLE_SLAVE;
    config.sequence_seed = 0xFFF0U;                        /* 顺带覆盖 seq 回卷 */
    config.warmup_period_ms = 40U;
    config.sync_period_ms = 100U;
    config.read_count = slave_read;
    CHECK(s_init_module(&config) == TSYNC_OK);
}

int main(void)
{
    tsync_status_t status;
    int64_t worst;
    int32_t rc = 0;
    uint64_t value = 0U;
    uint8_t buffer[TSYNC_MESSAGE_MAX_SIZE];
    uint32_t length = 0U;

    printf("1. 参数检查与未初始化\n");
    CHECK(s_get_status(&status) == TSYNC_E_STATE);
    CHECK(s_feed_tick_ms(1U) == TSYNC_E_STATE);
    CHECK(s_init_module(NULL) == TSYNC_E_PARAM);
    {
        tsync_config_t bad = { 0 };

        bad.role = TSYNC_ROLE_SLAVE;
        bad.tick_hz = TICK_HZ;
        bad.counter_bits = 32U;
        bad.read_count = slave_read;
        CHECK(s_init_module(&bad) == TSYNC_E_PARAM);       /* slave 的周期为 0 */
        bad.warmup_period_ms = 40U;
        bad.sync_period_ms = 100U;
        bad.counter_bits = 7U;
        CHECK(s_init_module(&bad) == TSYNC_E_PARAM);
    }

    printf("2. 预热到锁定\n");
    init_both();
    CHECK(slave_state() == TSYNC_STATE_WARMUP);
    CHECK(s_get_common_tick(slave_read(), &value) == TSYNC_E_STATE);
    CHECK(m_slave_encode_tx_payload(buffer, sizeof(buffer), &length) == TSYNC_E_STATE);  /* 角色不符 */
    CHECK(s_master_set_tx_timestamp(0U, 0U) == TSYNC_E_STATE);
    (void)run(2000U, true);
    CHECK(slave_state() == TSYNC_STATE_WARMUP);            /* 64 点 × 40 ms = 2.56 s，还没攒够 */
    (void)run(2000U, true);
    CHECK(slave_state() == TSYNC_STATE_LOCKED);
    (void)s_get_status(&status);
    printf("  version=%u points=%u rms=%u ns skew=%d ppb error=%u ns rejected=%u\n",
           (unsigned)status.version, (unsigned)status.observation_count, (unsigned)status.rms_ns,
           (int)status.skew_ppb, (unsigned)status.error_ns, (unsigned)status.rejected_count);
    CHECK(status.observation_count == 64U);
    CHECK((status.skew_ppb > -(SKEW_PPM * 1000) - 300) && (status.skew_ppb < -(SKEW_PPM * 1000) + 300));
    CHECK(status.rejected_count == 0U);

    printf("3. 换算精度与反向换算\n");
    worst = run(20000U, true);
    printf("  20 s 内公用时间最大误差 %lld tick（%.1f ns）\n", (long long)worst, (double)worst * 62.5);
    CHECK(worst <= 4);
    {
        uint64_t common = 0U;
        uint64_t local = 0U;
        const uint32_t count = slave_read();

        CHECK(s_get_common_tick(count, &common) == TSYNC_OK);
        CHECK(s_get_local_tick(common, &local) == TSYNC_OK);
        CHECK(((uint32_t)local - count + 1U) <= 2U);       /* 往返后低 32 位差不超过 1 tick */
        CHECK(s_get_local_tick(common + 16000000U, &local) == TSYNC_OK);   /* 1 s 之后 */
        CHECK(((uint32_t)local - (count + 16000368U) + 2U) <= 4U);         /* 16e6 × (1 + 23 ppm) */
        CHECK(s_get_local_tick(common + ((uint64_t)1U << 32U), &local) == TSYNC_E_RANGE);
    }

    printf("4. 两端计数器回卷（共运行到约 300 s）\n");
    worst = run(276000U, true);
    printf("  276 s 内最大误差 %lld tick，now=%.0f s\n", (long long)worst, (double)now_ns / 1e9);
    CHECK(worst <= 4);
    CHECK(slave_state() == TSYNC_STATE_LOCKED);
    CHECK((slave_tick_at(now_ns) >> 32U) != (slave_base >> 32U));          /* slave 确实回卷过 */

    printf("5. 断链：HOLD → LOST → 重新锁定\n");
    (void)run(300U, false);
    CHECK(slave_state() == TSYNC_STATE_HOLD);
    worst = 0;
    (void)common_error(&rc);
    CHECK(rc == TSYNC_OK);                                 /* HOLD 期间仍可换算 */
    (void)run(5500U, false);
    CHECK(slave_state() == TSYNC_STATE_LOST);
    CHECK(s_get_common_tick(slave_read(), &value) == TSYNC_E_STATE);
    (void)run(1000U, true);
    CHECK(slave_state() == TSYNC_STATE_WARMUP);            /* 有观测被接受后离开 LOST */
    (void)run(4000U, true);
    CHECK(slave_state() == TSYNC_STATE_LOCKED);
    worst = run(5000U, true);
    printf("  重新锁定后最大误差 %lld tick\n", (long long)worst);
    CHECK(worst <= 4);

    printf("6. 主机重启：连续拒收后自动重新预热\n");
    {
        tsync_config_t config = { 0 };
        uint32_t rejected_before;

        (void)s_get_status(&status);
        rejected_before = status.rejected_count;
        master_base += 0x5000000000ULL;                    /* 主机时间轴跳变 */
        config.role = TSYNC_ROLE_MASTER;
        config.tick_hz = TICK_HZ;
        config.counter_bits = 32U;
        config.read_count = master_read;
        CHECK(m_init_module(&config) == TSYNC_OK);
        (void)run(700U, true);
        CHECK(slave_state() != TSYNC_STATE_WARMUP);        /* 还没到 8 次，旧模型仍在 */
        (void)run(400U, true);
        CHECK(slave_state() == TSYNC_STATE_WARMUP);
        (void)s_get_status(&status);
        CHECK(status.rejected_count == (rejected_before + TSYNC_OUTLIER_RESET_COUNT));
        (void)run(4000U, true);
        CHECK(slave_state() == TSYNC_STATE_LOCKED);
        worst = run(5000U, true);
        printf("  重启后最大误差 %lld tick\n", (long long)worst);
        CHECK(worst <= 4);
    }

    printf("7. seq 配对与无关输入\n");
    {
        uint8_t request[3] = { TSYNC_KIND_REQUEST, 0x34U, 0x12U };
        uint8_t poll[3] = { TSYNC_KIND_POLL, 0x34U, 0x12U };
        uint8_t reply[TSYNC_MESSAGE_MAX_SIZE];

        CHECK(m_master_decode_rx_payload(1U, poll, 3U, reply, sizeof(reply), &length) == TSYNC_E_SEQUENCE);
        CHECK(m_master_decode_rx_payload(1U, request, 3U, reply, sizeof(reply), &length) == TSYNC_OK);
        CHECK(length == 0U);
        CHECK(m_master_decode_rx_payload(1U, poll, 3U, reply, sizeof(reply), &length) == TSYNC_E_SEQUENCE); /* 还没有发送时刻 */
        CHECK(m_master_set_tx_timestamp(1U, master_read()) == TSYNC_OK);
        CHECK(m_master_set_tx_timestamp(1U, master_read()) == TSYNC_IGNORED);
        CHECK(m_master_decode_rx_payload(1U, poll, 3U, reply, 4U, &length) == TSYNC_E_PARAM);              /* 缓冲区太小 */
        CHECK(m_master_decode_rx_payload(1U, poll, 3U, reply, sizeof(reply), &length) == TSYNC_OK);
        CHECK((length == 11U) && (reply[0] == TSYNC_KIND_FOLLOWUP) && (reply[1] == 0x34U) && (reply[2] == 0x12U));
        CHECK(m_master_decode_rx_payload(1U, poll, 3U, reply, sizeof(reply), &length) == TSYNC_OK);        /* 重复取回得到同一份 */
        poll[1] = 0x35U;
        CHECK(m_master_decode_rx_payload(1U, poll, 3U, reply, sizeof(reply), &length) == TSYNC_E_SEQUENCE);
        CHECK(m_master_decode_rx_payload(TSYNC_MASTER_PEERS, request, 3U, reply, sizeof(reply), &length) == TSYNC_E_PARAM);
        CHECK(s_slave_decode_rx_payload(reply, 11U) == TSYNC_E_SEQUENCE);   /* 不是当前这一轮的补报 */
        CHECK(s_slave_decode_rx_payload(reply, 10U) == TSYNC_E_PARAM);
    }

    printf("8. 请求超时后重新请求\n");
    {
        uint32_t requests = 0U;
        uint32_t i;

        for (i = 0U; i < 1200U; ++i) {                     /* 无线不通 1.2 s */
            if (s_slave_encode_tx_payload(buffer, sizeof(buffer), &length) == TSYNC_OK) {
                CHECK(buffer[0] == TSYNC_KIND_REQUEST);
                ++requests;
            }
            now_ns += STEP_NS;
        }
        printf("  1.2 s 内发出 %u 次请求\n", (unsigned)requests);
        CHECK((requests >= 2U) && (requests <= 4U));
    }

    printf("9. 长时间没有调用：模型立即作废，不会给出错误的时间\n");
    {
        uint64_t idle_ns;
        uint32_t rejected_before;

        (void)run(5000U, true);
        CHECK(slave_state() == TSYNC_STATE_LOCKED);
        (void)s_get_status(&status);
        rejected_before = status.rejected_count;
        /* 停 2 圈再多 1 s：只看计数器的话像是只过了 1 s，模型看起来还没过期 */
        idle_ns = ((((uint64_t)1U << 33U) * 1000U) / 16U) + 1000000000ULL;
        now_ns += idle_ns;
        update_both();
        CHECK(slave_state() == TSYNC_STATE_LOST);
        CHECK(s_get_common_tick(slave_read(), &value) == TSYNC_E_STATE);
        (void)run(4000U, true);
        CHECK(slave_state() == TSYNC_STATE_LOCKED);
        worst = run(5000U, true);
        (void)s_get_status(&status);
        printf("  停用 %.0f s 后重新锁定，最大误差 %lld tick，新增拒收 %u 次\n",
               (double)idle_ns / 1e9, (long long)worst, (unsigned)(status.rejected_count - rejected_before));
        CHECK(worst <= 4);
        CHECK(status.rejected_count == rejected_before);   /* 模型已经丢了，不需要靠拒收来发现 */
    }

    printf("10. 定时器停过\n");
    {
        (void)run(1000U, true);
        CHECK(slave_state() == TSYNC_STATE_LOCKED);

        /* 停 6 s：超过 5 s，喂时间时立即作废 */
        slave_base -= 96000000U;
        now_ns += 6000000000ULL;
        update_both();
        CHECK(slave_state() == TSYNC_STATE_LOST);
        CHECK(s_get_common_tick(slave_read(), &value) == TSYNC_E_STATE);
        (void)run(4500U, true);
        CHECK(slave_state() == TSYNC_STATE_LOCKED);

        /* 停 2 s：不到 5 s，靠连续拒收发现 */
        slave_base -= 32000000U;
        now_ns += 2000000000ULL;
        update_both();
        CHECK(slave_state() != TSYNC_STATE_WARMUP);
        (void)run(1200U, true);
        CHECK(slave_state() == TSYNC_STATE_WARMUP);
        (void)run(4500U, true);
        CHECK(slave_state() == TSYNC_STATE_LOCKED);
        worst = run(5000U, true);
        printf("  停表后重新锁定，最大误差 %lld tick\n", (long long)worst);
        CHECK(worst <= 4);
    }

    printf("11. 往返时间筛选：晚报的 ACK 不进入模型\n");
    {
        uint32_t rms_without;
        uint32_t late_before;

        /* 6% 的 ACK 晚报 500 ns，应用不给发送时刻：筛选不起作用，残差变大 */
        late_percent = 6U;
        (void)run(20000U, true);
        (void)s_get_status(&status);
        rms_without = status.rms_ns;
        CHECK(status.late_count == 0U);

        /* 应用给出发送时刻：晚报的那几次被放弃 */
        filter_enabled = true;
        late_before = status.late_count;
        (void)run(20000U, true);
        (void)s_get_status(&status);
        printf("  不筛选 rms %u ns；筛选后 rms %u ns，放弃 %u 次\n",
               (unsigned)rms_without, (unsigned)status.rms_ns, (unsigned)(status.late_count - late_before));
        CHECK(slave_state() == TSYNC_STATE_LOCKED);
        CHECK((status.late_count - late_before) >= 5U);
        CHECK(status.rms_ns < rms_without);
        CHECK(status.rms_ns <= 60U);

        /* 没有晚报时不误杀 */
        late_percent = 0U;
        late_before = status.late_count;
        (void)run(10000U, true);
        (void)s_get_status(&status);
        CHECK(status.late_count == late_before);
        filter_enabled = false;
    }

    printf(failures == 0 ? "\n全部通过\n" : "\n有 %d 项失败\n", failures);
    return (failures == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
