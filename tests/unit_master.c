/*
 * Copyright (c) 2026 Xu Kaisheng
 * SPDX-License-Identifier: Apache-2.0
 */

/* 把 tsync.c 编译成带 m_ 前缀的一份，和 slave 那份在同一个进程里各自持有状态。 */
#include "rename.h"
#define tsync_init_module               m_init_module
#define tsync_feed_tick_ms               m_feed_tick_ms
#define tsync_get_common_tick           m_get_common_tick
#define tsync_get_local_tick            m_get_local_tick
#define tsync_get_status                m_get_status
#define tsync_slave_encode_tx_payload   m_slave_encode_tx_payload
#define tsync_slave_set_tx_timestamp    m_slave_set_tx_timestamp
#define tsync_slave_set_rx_timestamp    m_slave_set_rx_timestamp
#define tsync_slave_decode_rx_payload   m_slave_decode_rx_payload
#define tsync_master_decode_rx_payload  m_master_decode_rx_payload
#define tsync_master_set_tx_timestamp   m_master_set_tx_timestamp
#include "../src/tsync.c"
