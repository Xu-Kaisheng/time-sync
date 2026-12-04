/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file tsync_model.c
 * @brief 观测窗口、直线拟合和定点换算的实现。不含锁和硬件。
 *
 * 拟合用 double，只出现在 tsync_model_add_observation 中（线程上下文）；
 * 换算和误差预算全部用整数，可以在中断里调用。
 */
#include "tsync_model.h"

#include <math.h>
#include <stddef.h>

/* 坏点门限：|实测 - 预测| > max(GATE_FLOOR, GATE_RMS_FACTOR·rms) + 漂移余量 就拒收 */
#define GATE_FLOOR_NS        (8000U)
#define GATE_RMS_FACTOR      (6U)
#define GATE_DRIFT_DIVISOR   (10000U)     /* 漂移余量 100 µs/s，即距上次观测的 tick 数 / 10000 */

/* 发布门限：窗口内最大残差超过 max(WORST_FLOOR, WORST_RMS_FACTOR·rms) 就不发布 */
#define WORST_FLOOR_NS       (4000.0)
#define WORST_RMS_FACTOR     (4.0)

/* 误差预算公式中的常数，见 tsync_model_get_error_ns */
#define ERROR_BASE_NS        (1000U)
#define ERROR_RMS_FLOOR_NS   (500U)
#define ERROR_MAX_AGE_S      (1000U)      /* 超过它直接报最大值，避免中间量溢出 */

#define RANGE_TICK           (2147483648LL)          /* 2^31：定点换算允许的最大 |Δ| */
#define Q16_ONE              (65536.0)
#define Q40_ONE              (1099511627776.0)
#define SIGMA_Q40_MAX        (4294967296LL)          /* 2^32：误差预算里对 σ 的钳位 */

/** @brief 两个 tick 的有符号差 a - b。 */
static int64_t tick_diff(uint64_t a, uint64_t b)
{
    return (int64_t)(a - b);
}

/** @brief ns → tick。先换成 µs 再乘，避免 64 位溢出。 */
static uint64_t ns_to_tick(uint32_t tick_hz, uint64_t ns)
{
    return ((ns / 1000U) * (uint64_t)tick_hz) / 1000000U;
}

/** @brief 有符号数四舍五入右移。不对负数直接做移位。 */
static int64_t shift_round(int64_t value, uint32_t bits)
{
    const uint64_t half = (uint64_t)1U << (bits - 1U);
    int64_t result;

    if (value >= 0) {
        result = (int64_t)(((uint64_t)value + half) >> bits);
    } else {
        result = -(int64_t)(((uint64_t)(-value) + half) >> bits);
    }
    return result;
}

/** @brief 整数平方根（向下取整）。 */
static uint32_t square_root(uint32_t value)
{
    uint32_t root = 0U;
    uint32_t bit = (uint32_t)1U << 30U;
    uint32_t rest = value;

    while (bit > rest) {
        bit >>= 2U;
    }
    while (bit != 0U) {
        if (rest >= (root + bit)) {
            rest -= root + bit;
            root = (root >> 1U) + bit;
        } else {
            root >>= 1U;
        }
        bit >>= 2U;
    }
    return root;
}

int32_t tsync_model_init_window(tsync_model_window_t *window, uint32_t tick_hz)
{
    int32_t result = TSYNC_E_PARAM;

    if ((window != NULL) && (tick_hz != 0U)) {
        window->tick_hz = tick_hz;
        window->min_span_tick = ns_to_tick(tick_hz, TSYNC_MODEL_MIN_SPAN_NS);
        window->gap_tick = ns_to_tick(tick_hz, TSYNC_MODEL_GAP_NS);
        tsync_model_reset_window(window);
        result = TSYNC_OK;
    }
    return result;
}

void tsync_model_reset_window(tsync_model_window_t *window)
{
    if (window != NULL) {
        window->line.valid = false;
        window->line.version = 0U;
        window->line.rms_ns = 0U;
        window->last_local_tick = 0U;
        window->rejected_count = 0U;
        window->count = 0U;
        window->next = 0U;
    }
}

/** @brief 用当前模型检查新观测是否离预测太远。 */
static bool is_outlier(const tsync_model_window_t *window, uint64_t local_tick,
                       uint64_t master_tick, uint64_t gap_tick)
{
    bool outlier = true;
    uint64_t predicted = 0U;

    if (tsync_model_get_master_tick(&window->line, local_tick, &predicted) == TSYNC_OK) {
        const uint64_t floor_tick = ns_to_tick(window->tick_hz, GATE_FLOOR_NS);
        const uint64_t rms_tick = ns_to_tick(window->tick_hz,
                                             (uint64_t)window->line.rms_ns * GATE_RMS_FACTOR);
        const uint64_t limit = ((rms_tick > floor_tick) ? rms_tick : floor_tick)
                             + (gap_tick / GATE_DRIFT_DIVISOR);
        const int64_t error = tick_diff(master_tick, predicted);
        const uint64_t magnitude = (error >= 0) ? (uint64_t)error : (uint64_t)(-error);

        outlier = (magnitude > limit);
    }
    return outlier;
}

/**
 * @brief 对满窗口做最小二乘直线拟合，合格就写入 window->line。
 *
 * 以最新观测为锚点：x = local - x0，y = (master - y0) - x。
 * 斜率是两块表的相对频差，截距是对锚点的微调（tick）。先去均值再求和，长时间运行不丢精度。
 */
static int32_t fit_window(tsync_model_window_t *window, const tsync_model_observation_t *anchor)
{
    const double points = (double)TSYNC_MODEL_POINTS;
    const double ns_per_tick = 1.0e9 / (double)window->tick_hz;
    double mean_x = 0.0;
    double mean_y = 0.0;
    double sum_xx = 0.0;
    double sum_xy = 0.0;
    double sum_error = 0.0;
    double worst = 0.0;
    int32_t result = TSYNC_WARMING;
    uint32_t i;

    for (i = 0U; i < TSYNC_MODEL_POINTS; ++i) {
        const tsync_model_observation_t *sample = &window->observations[i];
        const double x = (double)tick_diff(sample->local_tick, anchor->local_tick);

        mean_x += x;
        mean_y += (double)tick_diff(sample->master_tick, anchor->master_tick) - x;
    }
    mean_x /= points;
    mean_y /= points;

    for (i = 0U; i < TSYNC_MODEL_POINTS; ++i) {
        const tsync_model_observation_t *sample = &window->observations[i];
        const double x = (double)tick_diff(sample->local_tick, anchor->local_tick);
        const double y = (double)tick_diff(sample->master_tick, anchor->master_tick) - x;

        sum_xx += (x - mean_x) * (x - mean_x);
        sum_xy += (x - mean_x) * (y - mean_y);
    }

    if (sum_xx > 0.0) {
        const double skew = sum_xy / sum_xx;
        const double offset = mean_y - (skew * mean_x);
        double rms_ns;

        for (i = 0U; i < TSYNC_MODEL_POINTS; ++i) {
            const tsync_model_observation_t *sample = &window->observations[i];
            const double x = (double)tick_diff(sample->local_tick, anchor->local_tick);
            const double y = (double)tick_diff(sample->master_tick, anchor->master_tick) - x;
            const double error = y - (offset + (skew * x));

            sum_error += error * error;
            worst = fmax(worst, fabs(error));
        }
        rms_ns = sqrt(sum_error / points) * ns_per_tick;

        if ((fabs(skew) * 1.0e9 <= (double)TSYNC_MODEL_MAX_SKEW_PPB) &&
            (rms_ns <= (double)TSYNC_MODEL_MAX_RMS_NS) &&
            ((worst * ns_per_tick) <= fmax(WORST_FLOOR_NS, WORST_RMS_FACTOR * rms_ns))) {
            const double sigma = sqrt(sum_error / ((points - 2.0) * sum_xx));
            tsync_model_line_t *line = &window->line;

            line->anchor = *anchor;
            line->offset_q16 = (int64_t)llround(offset * Q16_ONE);
            line->skew_q40 = (int64_t)llround(skew * Q40_ONE);
            line->inverse_skew_q40 = (int64_t)llround(((1.0 / (1.0 + skew)) - 1.0) * Q40_ONE);
            line->skew_sigma_q40 = (int64_t)ceil(sigma * Q40_ONE);
            line->rms_ns = (uint32_t)llround(rms_ns);
            line->version = (uint16_t)(line->version + 1U);
            line->valid = true;
            result = TSYNC_PUBLISHED;
        }
    }
    return result;
}

int32_t tsync_model_add_observation(tsync_model_window_t *window,
                                    uint64_t local_tick, uint64_t master_tick)
{
    int32_t result = TSYNC_WARMING;

    if (window == NULL) {
        result = TSYNC_E_PARAM;
    } else if ((window->count != 0U) && (local_tick <= window->last_local_tick)) {
        ++window->rejected_count;
        result = TSYNC_E_ORDER;
    } else {
        const uint64_t gap_tick = (window->count != 0U) ? (local_tick - window->last_local_tick) : 0U;

        if (window->line.valid && is_outlier(window, local_tick, master_tick, gap_tick)) {
            ++window->rejected_count;
            result = TSYNC_E_OUTLIER;
        } else {
            const tsync_model_observation_t anchor = { local_tick, master_tick };

            /* 断档太久：旧观测不再代表现在的频差，重新攒窗口；已发布的模型留给调用者决定去留。 */
            if (gap_tick > window->gap_tick) {
                window->count = 0U;
                window->next = 0U;
            }
            window->last_local_tick = local_tick;
            window->observations[window->next] = anchor;
            window->next = (uint16_t)((window->next + 1U) % TSYNC_MODEL_POINTS);
            if (window->count < TSYNC_MODEL_POINTS) {
                ++window->count;
            }
            /* 窗口满时 next 指向最老的观测。跨度太短的突发不足以估计频差。 */
            if ((window->count == TSYNC_MODEL_POINTS) &&
                ((local_tick - window->observations[window->next].local_tick) >= window->min_span_tick)) {
                result = fit_window(window, &anchor);
            }
        }
    }
    return result;
}

int32_t tsync_model_get_master_tick(const tsync_model_line_t *line,
                                    uint64_t local_tick, uint64_t *master_tick)
{
    int32_t result = TSYNC_E_STATE;

    if ((line == NULL) || (master_tick == NULL)) {
        result = TSYNC_E_PARAM;
    } else if (line->valid) {
        const int64_t delta = tick_diff(local_tick, line->anchor.local_tick);

        if ((delta >= RANGE_TICK) || (delta <= -RANGE_TICK)) {
            result = TSYNC_E_RANGE;
        } else {
            /* Δ·skew 是 Q40，先四舍五入到 Q16 与截距相加，最后只取整一次。 */
            const int64_t correction_q16 = shift_round(delta * line->skew_q40, 24U) + line->offset_q16;
            const int64_t step = delta + shift_round(correction_q16, 16U);

            *master_tick = line->anchor.master_tick + (uint64_t)step;
            result = TSYNC_OK;
        }
    }
    return result;
}

int32_t tsync_model_get_local_tick(const tsync_model_line_t *line,
                                   uint64_t master_tick, uint64_t *local_tick)
{
    int32_t result = TSYNC_E_STATE;

    if ((line == NULL) || (local_tick == NULL)) {
        result = TSYNC_E_PARAM;
    } else if (line->valid) {
        const int64_t delta = tick_diff(master_tick, line->anchor.master_tick);

        if ((delta >= RANGE_TICK) || (delta <= -RANGE_TICK)) {
            result = TSYNC_E_RANGE;
        } else {
            /* (Δ - offset)·(1 + inv)，其中 inv = 1/(1+skew) - 1。整数部分 Δ 直接相加，其余在 Q16 里合并。 */
            const int64_t correction_q16 = shift_round(delta * line->inverse_skew_q40, 24U)
                                         - line->offset_q16
                                         - shift_round(line->offset_q16 * line->inverse_skew_q40, 40U);
            const int64_t step = delta + shift_round(correction_q16, 16U);

            *local_tick = line->anchor.local_tick + (uint64_t)step;
            result = TSYNC_OK;
        }
    }
    return result;
}

int32_t tsync_model_get_error_ns(const tsync_model_line_t *line, uint32_t tick_hz,
                                 uint64_t age_tick, uint32_t *error_ns)
{
    int32_t result = TSYNC_E_STATE;

    if ((line == NULL) || (error_ns == NULL) || (tick_hz == 0U)) {
        result = TSYNC_E_PARAM;
    } else if (!line->valid) {
        *error_ns = UINT32_MAX;
    } else if (age_tick >= ((uint64_t)tick_hz * ERROR_MAX_AGE_S)) {
        *error_ns = UINT32_MAX;
        result = TSYNC_OK;
    } else {
        const uint64_t age_us = (age_tick * 1000000U) / tick_hz;                 /* < 2^30 */
        const uint64_t age_ms = age_us / 1000U;
        const uint64_t rms = (line->rms_ns > ERROR_RMS_FLOOR_NS) ? line->rms_ns : ERROR_RMS_FLOOR_NS;
        const int64_t sigma_q40 = (line->skew_sigma_q40 < SIGMA_Q40_MAX) ? line->skew_sigma_q40 : SIGMA_Q40_MAX;
        /* σ·age：Q40 × µs，分两次右移 20 位，中间乘 1000 换成 ns，不会溢出 */
        const uint64_t drift_ns = ((((uint64_t)sigma_q40 * age_us) >> 20U) * 1000U) >> 20U;
        const uint64_t total = (uint64_t)ERROR_BASE_NS
                             + ((2U * rms) / square_root(TSYNC_MODEL_POINTS))
                             + (2U * drift_ns)
                             + ((age_ms * age_ms) / 10000U);                    /* 100·age_s² ns */

        *error_ns = (total < UINT32_MAX) ? (uint32_t)total : UINT32_MAX;
        result = TSYNC_OK;
    }
    return result;
}
