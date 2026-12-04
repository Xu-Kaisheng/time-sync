/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/* 把 tsync.c 编译成带 s_ 前缀的一份。 */
#include "rename.h"
#define tsync_init_module               s_init_module
#define tsync_feed_tick_ms               s_feed_tick_ms
#define tsync_get_common_tick           s_get_common_tick
#define tsync_get_local_tick            s_get_local_tick
#define tsync_get_status                s_get_status
#define tsync_slave_encode_tx_payload   s_slave_encode_tx_payload
#define tsync_slave_set_tx_timestamp    s_slave_set_tx_timestamp
#define tsync_slave_set_rx_timestamp    s_slave_set_rx_timestamp
#define tsync_slave_decode_rx_payload   s_slave_decode_rx_payload
#define tsync_master_decode_rx_payload  s_master_decode_rx_payload
#define tsync_master_set_tx_timestamp   s_master_set_tx_timestamp
#include "../src/tsync.c"
