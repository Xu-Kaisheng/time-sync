/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file tsync_model.h
 * @brief 内部模块：观测窗口、直线拟合和定点换算。不含锁和硬件，可在主机上单独测试。
 *
 * 模型（以最新观测 (x0, y0) 为锚点）：
 *   master = y0 + Δ + (Δ·skew_q40 >> 40) + offset   其中 Δ = local - x0
 *   local  = x0 + Δ' + (Δ'·inverse_skew_q40 >> 40)   其中 Δ' = master - y0 - offset
 * 反向使用单独存储的 inverse_skew_q40 = (1/(1+skew) - 1)·2^40，避免运行时做除法。
 * 定点范围：|Δ| < 2^31 tick，|skew| ≤ 200 ppm（Q40 下 < 2^28），乘积 < 2^59，int64 不会溢出。
 * 拟合内部用 double，只在 tsync_model_add_observation 中出现；换算全部用整数。
 */
#ifndef TSYNC_MODEL_H
#define TSYNC_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include "tsync.h"  /* 复用 TSYNC_* 返回值 */

/* 门限默认值，可在编译选项中覆盖。时长单位为 ns，初始化时按 tick_hz 换算成 tick。 */
#ifndef TSYNC_MODEL_POINTS
#define TSYNC_MODEL_POINTS          (64U)           /**< 窗口点数，决定数组大小 */
#endif
#ifndef TSYNC_MODEL_MIN_SPAN_NS
#define TSYNC_MODEL_MIN_SPAN_NS     (2400000000ULL) /**< 满窗口的最短时间跨度 */
#endif
#ifndef TSYNC_MODEL_GAP_NS
#define TSYNC_MODEL_GAP_NS          (5000000000ULL) /**< 超过它没有观测就重新预热 */
#endif
#ifndef TSYNC_MODEL_MAX_SKEW_PPB
#define TSYNC_MODEL_MAX_SKEW_PPB    (200000)        /**< |skew| 上限 */
#endif
#ifndef TSYNC_MODEL_MAX_RMS_NS
#define TSYNC_MODEL_MAX_RMS_NS      (3000U)         /**< 拟合 RMS 上限 */
#endif

typedef struct {
    uint64_t local_tick;
    uint64_t master_tick;
} tsync_model_observation_t;

/** @brief 一次拟合的结果。发布时整体拷贝，读者不会拿到新旧参数混合的版本。 */
typedef struct {
    tsync_model_observation_t anchor;
    int64_t  offset_q16;        /**< 相对锚点的截距，tick，Q16 */
    int64_t  skew_q40;          /**< 正向频差，Q40 */
    int64_t  inverse_skew_q40;  /**< 反向频差，Q40 */
    int64_t  skew_sigma_q40;    /**< 频差标准误差，Q40，用于误差预算 */
    uint32_t rms_ns;
    uint16_t version;
    bool     valid;
} tsync_model_line_t;

/** @brief 观测窗口。字段只能由本模块访问。 */
typedef struct {
    tsync_model_observation_t observations[TSYNC_MODEL_POINTS];
    tsync_model_line_t line;           /**< 最近一次通过检查的拟合 */
    uint64_t last_local_tick;
    uint64_t min_span_tick;            /**< 由 tick_hz 换算出的门限 */
    uint64_t gap_tick;
    uint32_t tick_hz;
    uint32_t rejected_count;
    uint16_t count;
    uint16_t next;                     /**< 窗口满时指向最老的观测 */
} tsync_model_window_t;

/** @brief 记录 tick_hz，换算门限，并清空窗口。tick_hz 为 0 时返回负数。 */
int32_t tsync_model_init_window(tsync_model_window_t *window, uint32_t tick_hz);

/** @brief 清空观测和拟合，保留 tick_hz 和门限。 */
void tsync_model_reset_window(tsync_model_window_t *window);

/**
 * @brief 加入一对观测，满足条件时重新拟合。
 * @return TSYNC_WARMING / TSYNC_PUBLISHED / TSYNC_E_ORDER / TSYNC_E_OUTLIER。
 *         返回 PUBLISHED 时 window->line 已更新，由调用者负责加锁发布。
 */
int32_t tsync_model_add_observation(tsync_model_window_t *window,
                                    uint64_t local_tick, uint64_t master_tick);

/** @brief 正向换算，纯整数。line 无效返回 TSYNC_E_STATE，超出定点范围返回 TSYNC_E_RANGE。 */
int32_t tsync_model_get_master_tick(const tsync_model_line_t *line,
                                    uint64_t local_tick, uint64_t *master_tick);

/** @brief 反向换算，纯整数。返回值同上。 */
int32_t tsync_model_get_local_tick(const tsync_model_line_t *line,
                                   uint64_t master_tick, uint64_t *local_tick);

/**
 * @brief 按模型年龄估计误差预算（ns）。
 *   error = 1000 + 2·max(rms, 500)/√N + 2·σ_skew·age + 100·age_s²
 */
int32_t tsync_model_get_error_ns(const tsync_model_line_t *line, uint32_t tick_hz,
                                 uint64_t age_tick, uint32_t *error_ns);

#endif /* TSYNC_MODEL_H */
