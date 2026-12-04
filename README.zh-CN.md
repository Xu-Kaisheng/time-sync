<h1 align="center">tsync</h1>

<p align="center">
  <b>面向无线 MCU 的主从时间同步库。</b><br>
  不碰硬件，不做无线收发：换芯片、换协议都是同一份源码。
</p>

<p align="center">
  <a href="https://github.com/Xu-Kaisheng/time-sync/actions/workflows/test.yml"><img alt="host tests" src="https://github.com/Xu-Kaisheng/time-sync/actions/workflows/test.yml/badge.svg"></a>
  <a href="LICENSE"><img alt="license" src="https://img.shields.io/badge/license-Apache--2.0-blue"></a>
  <img alt="language" src="https://img.shields.io/badge/language-C99-00599C?logo=c&logoColor=white">
  <img alt="public API" src="https://img.shields.io/badge/public%20API-11%20functions-6fe3d0">
  <img alt="dependencies" src="https://img.shields.io/badge/dependencies-none-brightgreen">
  <img alt="heap" src="https://img.shields.io/badge/heap-not%20used-brightgreen">
  <img alt="platform" src="https://img.shields.io/badge/platform-nRF54L15%20%7C%20Telink%20(planned)-8fa6c8">
  <img alt="hardware" src="https://img.shields.io/badge/hardware-first%20run%20on%20nRF54L15-yellow">
</p>

<p align="center">
  <a href="README.md">English</a> · 简体中文 · <a href="https://xu-kaisheng.github.io/time-sync/">可视化介绍</a>
</p>

---

`tsync` 把从机的本地时钟映射到主机的时钟上，让每块板子都能在同一条公用时间轴上给事件打时间戳、
安排动作。应用只需要交出**硬件锁存的时间戳**；消息、配对、拟合、状态机和时间换算都由库完成。

> [!NOTE]
> **现状。** 库通过了主机端仿真测试（`make test`），并于 2026-12-04 在三块 nRF54L15 上通过 ESB 首次运行：
> 两台从机均锁定，开启往返时间筛选后 150 s 内拟合 RMS 中位数为 56、51 ns；
> 逻辑分析仪量两路共同秒引脚，边沿差中位数 85 ns（最大 170 ns，60 对边沿）。
> 采集条件见[可视化介绍](https://xu-kaisheng.github.io/time-sync/)。

## 特点

- **与硬件无关。** 库不读写寄存器，也不收发无线包，只需要三个回调：读计数、关中断、开中断。
- **小。** 对外 11 个函数；三种消息分别是 3 B、3 B、11 B；不用堆，不建线程，没有自己的定时器。
- **整数接口。** 时间点是 `uint64_t` tick，时长是 ns。换算用定点数，可以在中断里调用；只有拟合用 `double`，在线程里进行。
- **自己恢复。** 掉帧、断链、主机重启、休眠、长时间停用，都由库自己识别和处理，应用不需要通知库。
- **可以在电脑上测。** 整个主从交互在一个进程里跑，对着两块仿真时钟验证。

仿真条件下（两个 16 MHz、32 位计数器，相差 23 ppm，时间戳带 ±1 tick 抖动），从机换算出的公用时间
与主机相差不超过 **1 tick（62.5 ns）**。这是仿真结果，不代表真实硬件上的无线抖动。

## 工作原理

一次对时分五步，始终由从机发起。第 2、3 步是同一个应答包的两端；第 4、5 步把主机记下的时刻取回来。

```mermaid
sequenceDiagram
    participant S as 从机
    participant M as 主机
    S->>M: 1. 请求 (seq)
    M-->>S: ACK
    Note right of M: 2. 硬件锁存 ACK 的发送时刻 T2
    Note left of S: 3. 硬件锁存 ACK 的接收时刻 T3
    S->>M: 4. 取回 (seq)
    M->>S: 5. 补报 (seq, T2)
    Note left of S: 配对 (T3, T2) → 拟合 → 换算
```

每一对 `(T3, T2)` 是一次观测。从机对最近 64 次观测拟合一条直线，用它做双向换算。

```mermaid
stateDiagram-v2
    direction LR
    [*] --> WARMUP
    WARMUP --> LOCKED: 满 64 点且拟合合格
    LOCKED --> HOLD: 一段时间没有新观测
    HOLD --> LOCKED: 收到新观测
    HOLD --> LOST: 太久 / 误差超限
    LOST --> WARMUP: 下一次观测被接受
```

## 快速上手

编译 `src/tsync.c` 和 `src/tsync_model.c`，包含路径加上 `include/`，代码里包含 `tsync.h`。
`app_` 开头的函数和 `APP_TYPE_TSYNC` 由应用自己实现。

**从机**

```c
#include "tsync.h"

/* 开机：调用一次 */
static const tsync_config_t config = {
    .role             = TSYNC_ROLE_SLAVE,
    .tick_hz          = 16000000U,              /* 硬件计数器的频率 */
    .counter_bits     = 32U,
    .sequence_seed    = 0x1234U,                /* 实际使用时传随机数 */
    .warmup_period_ms = 40U,
    .sync_period_ms   = 1000U,
    .read_count       = app_read_count,
    .lock_irq         = app_lock_irq,
    .unlock_irq       = app_unlock_irq,
};
(void)tsync_init_module(&config);

/* 主循环 */
for (;;) {
    uint8_t  packet[1U + TSYNC_MESSAGE_MAX_SIZE] = { APP_TYPE_TSYNC };
    uint32_t length;

    (void)tsync_feed_tick_ms(app_elapsed_ms());  /* 距上一次调用过了多少毫秒 */

    if (tsync_slave_encode_tx_payload(&packet[1], TSYNC_MESSAGE_MAX_SIZE, &length) == TSYNC_OK) {
        app_radio_send(packet, 1U + length);
    }
}

/* 无线回调：上面那个包发出去了（可选，调用后库才做往返时间筛选） */
(void)tsync_slave_set_tx_timestamp(app_read_capture());

/* 无线回调：上面那个包被确认了 */
(void)tsync_slave_set_rx_timestamp(app_read_capture());

/* 无线回调：收到类型码为 APP_TYPE_TSYNC 的包 */
(void)tsync_slave_decode_rx_payload(&rx[1], rx_length - 1U);
```

**主机**

```c
/* 开机调用一次 tsync_init_module；主循环里调用 tsync_feed_tick_ms(app_elapsed_ms()) */

/* 无线回调：收到某个从机发来的、类型码为 APP_TYPE_TSYNC 的包 */
uint8_t  reply[1U + TSYNC_MESSAGE_MAX_SIZE] = { APP_TYPE_TSYNC };
uint32_t reply_length = 0U;

(void)tsync_master_decode_rx_payload(peer, &rx[1], rx_length - 1U,
                                     &reply[1], TSYNC_MESSAGE_MAX_SIZE, &reply_length);
if (reply_length > 0U) {
    app_send_reply(peer, reply, 1U + reply_length);
}

/* 无线回调：发给该从机的 ACK 发完了 */
(void)tsync_master_set_tx_timestamp(peer, app_read_capture());
```

**使用公用时间（主从都一样）**

```c
uint64_t common;
uint64_t local;

/* 打时间戳：硬件捕获的计数值 → 公用时间戳 */
if (tsync_get_common_tick(app_read_drdy_capture(), &common) == TSYNC_OK) { /* ... */ }

/* 安排动作：公用时刻 T → 本地比较寄存器的值 */
if (tsync_get_local_tick(T, &local) == TSYNC_OK) {
    app_set_compare((uint32_t)local);
}
```

在 nRF54L15 上怎样用硬件锁存时间戳（TIMER + DPPI），连线图和 `nrfx` 代码见
可视化介绍的[「时间戳采集」一节](https://xu-kaisheng.github.io/time-sync/#stamp)。

## 接口

| 函数 | 用途 | 线程 | ISR |
|---|---|:---:|:---:|
| `tsync_init_module` | 开机初始化一次 | ✓ | ✗ |
| `tsync_feed_tick_ms` | 喂给库距上一次调用经过的毫秒数 | ✓ | ✗ |
| `tsync_get_common_tick` | 把本地捕获的计数值换算成公用时间戳 | ✓ | ✓ |
| `tsync_get_local_tick` | 获得公用时间戳对应的本地时间戳 | ✓ | ✓ |
| `tsync_get_status` | 状态快照：状态、模型版本、RMS、年龄、误差预算 | ✓ | ✓ |
| `tsync_slave_encode_tx_payload` | 编码下一条要发给主机的消息，由应用发出 | ✓ | ✗ |
| `tsync_slave_set_tx_timestamp` | 设置一个包的发送时刻；可选，调用后库才做往返时间筛选 | ✓ | ✓ |
| `tsync_slave_set_rx_timestamp` | 设置一个 ACK 的接收时刻 | ✓ | ✓ |
| `tsync_slave_decode_rx_payload` | 解码主机发来的消息，然后配对、拟合 | ✓ | ✗ |
| `tsync_master_decode_rx_payload` | 解码从机发来的消息，并给出回复 | ✓ | ✓ |
| `tsync_master_set_tx_timestamp` | 设置一个 ACK 的发送时刻 | ✓ | ✓ |

可以在中断里调用的函数只做记录或整数运算；共享数据由锁回调保护。开机之后那三个只能在线程里调用的函数不能互相抢占。
参数和返回值见 [`include/tsync.h`](include/tsync.h)。

## 应用要做什么

1. **开机调用一次 `tsync_init_module`。**
2. **在主循环里周期调用 `tsync_feed_tick_ms`**，传入距上一次调用过了多少毫秒。用任何与硬件计数器无关的时钟来量都行（系统运行时间、RTC），精度几乎没有要求。
3. **用硬件锁存时间戳**，把捕获到的值传给库。
4. **给 tsync 分配一个类型码**，放在库的消息前面；收到这个类型码的包就原样交给库。
5. **把库编码好的消息发出去。** 无线收发、重传、TDMA、入网仍然属于应用。

其余都是库的事，包括恢复：

| 情况 | 库怎么处理 | 应用 |
|---|---|---|
| 短暂掉帧 | 沿用现有模型（`HOLD`）；掉的那一轮超时后重新请求 | 不用管 |
| 断链 | 5 s 没有观测就丢弃模型（`LOST`）；链路恢复后重新预热 | 不用管 |
| 主机重启或更换主机 | 连续 `TSYNC_OUTLIER_RESET_COUNT`（默认 8）次观测被拒收后，丢弃模型重新预热 | 不用管 |
| 长时间没有调用库（休眠、任务停过） | `tsync_feed_tick_ms` 发现距最后一次时间对齐已经超过 5 s，立即丢弃模型，不会给出过期的时间 | 不用管 |
| 定时器停过 | 超过 5 s：同上。不到 5 s：之后的观测会被拒收，连续 8 次后重建模型 | 不用管 |

之所以需要 `tsync_feed_tick_ms`：只靠一个会回卷的计数器，没人调用的时候数不出它回卷了几圈，
很久以前的模型会被误当成新的。库把喂进来的间隔累加成一个不会回卷的毫秒时间戳，记下最后一次时间对齐时的值，
每次调用时比较两者。

## 消息格式

小端。第 1 字节是库内部的消息种类，应用不需要解析。

| 消息 | 方向 | 字节数 | 内容 |
|---|---|:---:|---|
| 请求 | 从机 → 主机 | 3 | `kind = 1`、`seq`（uint16） |
| 取回 | 从机 → 主机 | 3 | `kind = 2`、`seq`（uint16） |
| 补报 | 主机 → 从机 | 11 | `kind = 3`、`seq`（uint16）、主机发送时刻（uint64 tick） |

主机只在收到「取回」时才回复，不会占用其他指令的应答通道。在 ESB 上，回复要在包到达之前预装，
所以补报可能要到后面的 ACK 才带回；库会每隔 `TSYNC_POLL_INTERVAL_MS` 重发「取回」，直到拿到补报或本轮超时。

## 编译与测试

```sh
make test
```

用主机编译器编译 `tests/test_tsync.c`，在一个进程里跑一份主机和一份从机。覆盖：预热与锁定、
双向换算精度、两端计数器回卷、断链、主机重启、长时间停用、定时器停过、seq 配对和超时。

## 目录

```
time-sync/
├── include/
│   └── tsync.h          对外接口，应用只包含它
├── src/
│   ├── tsync.c          消息、seq 配对、对时调度、计数展开、状态机
│   ├── tsync_model.h    内部：观测窗口、拟合、定点换算
│   └── tsync_model.c
├── tests/
│   └── test_tsync.c     主机端仿真
├── docs/
│   └── index.html       可视化介绍（单文件，离线可用，中英文）
└── Makefile             make test
```

依赖只能单向：`tsync.c → tsync_model.h → tsync.h`。库里不包含任何平台头文件（nrfx、Zephyr 等），
也没有平台移植文件：定时器和硬件捕获由应用自己配置。

## 约定

- 模块名与文件名一致：`tsync_model.h` 中的符号都以 `tsync_model_` 开头。
- 函数为 `模块_动词_名词`；只属于一方的函数为 `模块_master_动词_名词` 或 `模块_slave_动词_名词`；类型为 `模块_名词_t`；宏和枚举值为 `模块大写_名词`。
- 动词只用固定的几个：

| 动词 | 含义 |
|---|---|
| `init` | 一次性初始化，检查配置 |
| `feed` | 周期调用，喂给库一段经过的时间 |
| `encode` | 把一条待发消息编码进缓冲区，由应用发出 |
| `decode` | 解码应用收到的消息并处理 |
| `get` | 计算或读取状态，返回结果 |
| `set` | 写入一个值，例如硬件锁存的时间戳 |
| `reset` / `add` | 仅内部模块使用：清空状态 / 送入一条数据 |

- 接口只用整数：时间点为 `uint64_t` tick，硬件计数为 `uint32_t`，时长与误差为 ns。tick 频率就是应用定时器的频率，同一个值填入 `tsync_config_t.tick_hz`。频差在内部用 Q40 定点数表示，不出现在接口中；`tsync_status_t.skew_ppb` 仅用于诊断。

## 已知限制

- **板测只做过一次。** 一次 60 s 的两路引脚逻辑分析仪采集，一次 150 s 的拟合残差记录。主从固定偏差、断链和主机重启还没有用本库在板上测过。
- **主从固定偏差不补偿。** 拟合只能看到两块时钟之间有一个常数差，分不清其中有多少来自链路和收发路径。在本库的前身（ESB 固件）上，nRF54L15 实测两台从机分别比主机晚 12.259、12.368 µs，从机间均值 109 ns（2026-11-11，28 组边沿）。同型号从机的偏移相同，相互抵消；混用不同芯片，或需要主从绝对对齐时，必须另行标定。
- **往返时间筛选需要发送时刻。** 少数应答的接收时间戳会晚约半个比特。应用把每个包的发送时刻也交给库（`tsync_slave_set_tx_timestamp`）时，库会放弃这些对时；不调用就不筛选。晚报来自接收机本身：无线模块要等地址解码完成才给出 `ADDRESS` 事件，按 Nordic 的说法，这个事件与空中比特之间没有固定关系，取决于信号质量（[DevZone 讨论](https://devzone.nordicsemi.com/f/nordic-q-a/83778/undocumented-tx---rx-radio-delay/570863)，针对 nRF52840）。所以被放弃的比例会随信号强度变化：本库首次板测为 15–18%，此前另一套环境为 2.5–5.9%。比例与 RSSI 的对应关系我们自己还没有测过。
- **主机超过一圈计数没有被调用**（32 位、16 MHz 时为 268 s）时，它的公用时间轴会跳变。从机把这当成主机重启，重新对时。
- **`sync_period_ms` 必须明显小于 5 s**，否则还没到下一次对时，模型就已经被判为 `LOST`。
- **两端计数器的标称频率必须相同。** 补报里传的是主机的 tick，拟合最多接受 200 ppm 的频差。
- 头文件注释目前只有中文。

## 文档

- [可视化介绍](https://xu-kaisheng.github.io/time-sync/)（`docs/index.html`）：可交互的架构分层图、五步对时流程、硬件时间戳采集、函数参考、接入示例和实测结果。单文件，离线可用，右上角切换中英文。
- [`include/tsync.h`](include/tsync.h)：最终依据。任何文档与头文件不一致时，以头文件为准。

接口变更时，头文件、两份 README 和 `docs/index.html` 要一起更新。

## 许可证

[Apache-2.0](LICENSE)。允许商用、修改和闭源集成；使用时保留许可证文本和版权声明。

Copyright (c) 2026 Xu Kaisheng
