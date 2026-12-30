# ESP32-WROOM-32 自维护固件说明

> 状态：**Novice-PG fork 自维护**，不属于 radxa 官方固件，也不进入官方发布。
> 适用板型：`esp32_devkitc/esp32/procpu`（ESP32-WROOM-32 DevKitC）；
> 另有独立的 `esp32s3-display` 串口屏镜像（N16R8），见下文。
> 固件版本：`1.2.1`（与 radxa 上游对齐，见下文“如何分辨”）。
> 分支：`fork/self-maintained`。

## 为什么单独维护

radxa 上游 1.2.0 把 WROOM-32 的 UART 接收环压到 4,096 B、BLE 队列压到 4、
WS 缓冲压到 1,024 B 以节省 SRAM。本分支在 1.2.1 代码基础上把其中两项恢复到
上游缩减前的大小（WS 环保持上游值），版本号与上游一致，烧录页可以把自维护包
和官方 1.2.1 放在同一条发布线上。其余配置跟随上游。诊断日志、吞吐余量、
内部堆余量都不属于这个标准，因此不加大。串口参数跨重启保存（`LINKR_BLE_BRIDGE_PERSIST_UART_CONFIG`）最初由本分支
提出；上游已合并该功能，并改为**所有板型默认开启**，因此它不再是本分支的
差异项。本分支另行为自己的烧录页维护 S3 台架和串口屏镜像。

其他板型（C3 / C5 / X1.0）不在这个分支的改动范围内，仍然跟随上游配置。

## 与官方 WROOM 构建的差别

| 配置 | 上游 WROOM 配置（1.2.1） | 本分支 | DRAM0 变化 | 用户能感知到什么 |
|---|---|---:|---:|---|
| `LINKR_BLE_BRIDGE_PEER_TX_QUEUE_DEPTH` | 4 | **8** | +1,920 B | BLE 终端每个 peer 的突发窗口约 0.7 s → 1.4 s；手机 / Windows 主机短暂停顿时少丢一段输出 |
| `LINKR_BLE_BRIDGE_WS_BRIDGE_CLIENT_BUFFER_SIZE` | 1,024 | 1,024 | 0 B | 保持上游值；分支曾加到 2,048，但上游 1.2.1 之后的 BLE 恢复 / 看门狗代码占用大量 DRAM0，只能让出这 2,048 B |
| `LINKR_BLE_BRIDGE_UART_RX_BUFFER_SIZE` | 4,096 | **8,192** | +4,096 B | 调度或 BLE/WS 短暂阻塞时，UART 环能多吸收约 355 ms 的串口输入，少丢一段正在传输的数据 |

合计占用 **6,016 B**。2026-12-30 合并上游 `baf6bb0` 后的本地链接（Zephyr 4.5）
结果为 `dram0_0_seg` 已用 **139,508 / 140,452 B**，**剩余 944 B**；
`dram1_0_seg` 为 94,952 / 95,232 B（剩余 280 B）。符号大小与预算一致：
`peer_storage` 3,840 B、`ws_tx_bufs` 2,048 B（两个客户端各 1,024 B）。

### 1. BLE 输出队列 4 → 8

`src/ble_peers.c` 为每个 BLE 连接维护一个有界 `k_msgq`，`linkr_ble_feed()`
以 `K_NO_WAIT` 入队；队列满时丢最旧的一片并累加 `peer dropped`，不会断开连接。
BLE 是整条链路最慢的一段（实测可靠模式约 1.0–1.4 KiB/s），所以它也是突发时
最先丢字节的地方。深度 4 → 8 把“一次 `ls` / 一段 agent 输出”的容忍窗口翻倍；
持续输出快于 BLE 时仍然会丢，这是既有策略，不靠加缓冲改变。

### 2. WebSocket 每客户端 TX 环保持 1,024

`src/ws_bridge.c` 的 `ws_tx_bufs[]` 是丢最旧字节的环形缓冲。本分支曾把每个
客户端从上游的 1,024 B 加到 2,048 B（多留约 89 ms 输出）。上游 1.2.1 之后
加入的 BLE 恢复 / 看门狗代码缩小了 WROOM 的 DRAM0 余量；三项加大缓冲同时保留
会溢出 1,112 B，所以这里回到上游值：BLE 突发窗口和 UART 接收环更贴近串口
控制台的实际丢包点，WS 渲染停顿则让位。它仍然是丢最旧字节的环，不会让休眠
数秒的标签页“不丢”。

### 3. UART 接收环 4,096 → 8,192

`uart_to_ble_thread()` 从 UART 环取数据后按 BLE/WS 的节奏 fan-out。上游 1.2.0
把环减半以省 SRAM；恢复到 8,192 B 后，调度停顿或 BLE/WS 短暂阻塞时能多吸收
约 355 ms 的串口输入，避免把正在传输的一段输出从中间截断。它不改变持续丢包
的上限——输出长期快于 BLE 仍然会丢——只是把突发容忍窗口拉回上游缩减前。

### 4. 串口参数跨重启保存（已并入上游）

本分支原先只在 WROOM 开发板打开 `LINKR_BLE_BRIDGE_PERSIST_UART_CONFIG`。
PR #43 合并后，上游又用 PR #50 把该选项改为所有板型默认开启
（`default y`），并调整了启动恢复、失败回退和测试；本分支现在直接跟随上游
实现，不再维护自己的差异。`@u=` 设置的波特率、数据位、校验、停止位和流控
会保存在 settings 分区，`@u default` 或恢复出厂会清除。该功能只占代码空间，
不改变上面 6,016 B 的 WROOM 缓冲预算。

### 补充：`ZVFS_POLL_MAX` 已由上游修复

Zephyr 4.5 的 HTTP 服务器固定这样轮询（`http_server_core.c`）：

```c
#define HTTP_SERVER_SOCK_COUNT \
    (1 + HTTP_SERVER_SOCKETS_PER_SERVICE * HTTP_SERVER_MAX_SERVICES + \
     HTTP_SERVER_MAX_CLIENTS + HTTP3_SERVER_MAX_STREAMS)   /* = 4 */
...
zsock_poll(ctx->fds, ARRAY_SIZE(ctx->fds), -1);
```

而 `zvfs_poll_internal()` 的事件表只有 `CONFIG_ZVFS_POLL_MAX` 格，每个带
`POLLIN` 的 fd 占一格：

- stop eventfd：1
- 监听 socket：1
- 每个**尚未完成 WebSocket 升级**的客户端：1

本构建 `HTTP_SERVER_MAX_CLIENTS=2`，两个客户端同时握手就需要 4 格，而默认只有
3 格。第 4 个 `POLL_PREPARE` 返回 `-ENOMEM`（errno 12，不是堆内存不足），
`http_server_run()` 走 `closing:`，关闭监听器和所有未升级连接，然后
`sleep(1000 ms)` 再重新初始化。已经升级完成的 WS 会话在
`http_server_release_client()` 时已从 poll 表移除，不会被这次重启关掉；受影响的
是**握手中的连接**和这 1 秒内的新连接。

默认 `CONFIG_NET_HTTP_SERVER_LOG_LEVEL=0`，所以 `poll failed` 和
`Re-starting server` 都不会出现在日志里，表现成“偶尔连不上，再试就好”。
`ZVFS_POLL_MAX=5` 给 eventfd + 监听 + 2 客户端留 1 格余量。

这不是缓冲放大，但同样属于“花配置空间换体验”，而且 C3 / C5 也有同样的
风险。上游已在 `7c4922ac` 用相同的顶层 `Kconfig` 默认值（按
`LINKR_BLE_BRIDGE_WS_BRIDGE` 生效）修复，并加了编译期断言；本分支直接使用
上游定义，不再维护重复条目。

## 跟随上游

`fork/self-maintained` 始终以 radxa `main` 为基础：上游发版或调整配置后，先
`git merge upstream/main` 吸收，再只保留本文列出的两项 WROOM 缓冲改动和自维护 S3 镜像；串口参数保存已由上游统一提供。
上游已经自己
修好的项（例如 `ZVFS_POLL_MAX`）直接删掉 fork 的重复实现，不另立版本号。
每次对齐后重新跑 `Build and test`，确认产物里的 `firmware.config` 仍包含：

```text
CONFIG_LINKR_BLE_BRIDGE_UART_RX_BUFFER_SIZE=8192
CONFIG_LINKR_BLE_BRIDGE_PEER_TX_QUEUE_DEPTH=8
CONFIG_LINKR_BLE_BRIDGE_WS_BRIDGE_CLIENT_BUFFER_SIZE=1024
CONFIG_LINKR_BLE_BRIDGE_PERSIST_UART_CONFIG=y
CONFIG_ZVFS_POLL_MAX=5
```

## 明确不加大

| 项 | 原因 |
|---|---|
| `LOG_BUFFER_SIZE` 1,024 → 8,192 | 只影响诊断日志，不影响用户看到的串口内容 |
| `HEAP_MEM_POOL_SIZE` 52,000 → 更大 | 内部余量，没有直接体验收益 |
| WiFi / net_buf / net_pkt 池 | 吞吐和抗丢包余量，不是用户可见功能的改变 |
| 线程栈（system workqueue 等） | 在 DRAM1，且剩余仅 280 B；属于内部安全余量 |
| 第三个 WS 客户端 | 需要额外 3,072 B DRAM1 线程栈，当前放不下 |

## 如何分辨这是自维护固件

- 版本号跟随上游，当前是 `1.2.1`，便于客户端和发布流程继续工作。
- 烧录页 <https://novice-pg.github.io/linkr-bee/flash.html> 有两个 WROOM-32
  条目：官方 `esp32-wroom-32`，以及带 `Novice-PG 自维护` 标注的
  `esp32-wroom-32-self`，选择后状态栏会说明差异。
- 同一页面另有 `esp32s3-display`（ESP32-S3 N16R8 串口屏，自维护）条目；
  标准的 `esp32s3-default` / `esp32s3-n16r8` 也由本分支构建并 staged，
  因为官方 release 目前只包含 6 个成品板镜像。
- `firmware.json` 里的 `git_commit` 指向本分支的提交，而不是 radxa 的 tag。
- 官方固件仍然从 <https://github.com/radxa/linkr-bee/releases> 获取；
  官方 WROOM 构建不带上述两项缓冲改动。

## 更新烧录页

烧录页现在由 `fork/self-maintained` 自己部署：GitHub Pages 环境只允许这个
分支，main 的页面文件保持与 radxa 一致，但 main 不在允许部署的分支列表里。
页面从本分支的**最近一次成功 Build and test 运行**里取 WROOM、
`esp32s3-default`、`esp32s3-n16r8` 和 `esp32s3-display` 串口屏产物，同时
下载 main/官方 release 的固件包，合成一个同时列出官方镜像和自维护镜像的
页面。这些改动不会进入官方 release 资产，也不会覆盖官方 ZIP。
旧的 `fork/web-flasher` 分支已不再参与 Pages 部署，保留仅作历史参考。

1. 推送本分支。
2. 在 Actions 里对 `fork/self-maintained` 手动运行一次 `Build and test`，
   等相关的 firmware job 成功。
3. 烧录页会在下一次部署时自动出现/刷新 `esp32-wroom-32-self` 条目；也可以
   手动运行 `Deploy the web terminal to GitHub Pages`。

Actions artifact 默认保留 30 天；过期后重新运行一次构建即可。页面上的
`firmware.json.git_commit` 是固件对应的提交，不一定是分支文档的最新提交。

## 构建与验证

CI 使用 Zephyr v4.5.0、Zephyr SDK 1.0.1（与上游构建矩阵一致）：

```sh
west build -b esp32_devkitc/esp32/procpu .
```

提交前检查：

1. 链接后 `dram0_0_seg` 空闲应为 **944 B**；`peer_storage` 应为 3,840 B，
   `ws_tx_bufs` 应为 2,048 B（两个客户端各 1,024 B）。2026-12-30 合并上游
   `baf6bb0` 后已本地核对。
2. UART 环为 8,192 B、BLE peer 队列为 8、WS TX 环保持 1,024 B/客户端；任一值被上游
   合并覆盖都应先修正再发布。
3. BLE 连接下跑一段突发输出，对比 `@i?` 的 `peer dropped`。
4. 同时打开两个 WS 连接（或一个握手 + 一个预连接），确认 HTTP 服务不再整段
   重启；把 `CONFIG_NET_HTTP_SERVER_LOG_LEVEL` 临时设为 3 可以看到
   `poll failed (-12)` 在修复前出现、修复后消失。
5. `CONFIG_LINKR_BLE_BRIDGE_PERSIST_UART_CONFIG=y`，并且 `@u=1500000,8,n,1,n`
   之后复位仍报 1500000；`@u default` 后复位回到 115200。

## ESP32-S3 串口屏镜像（独立条目）

S3 台架本身属于 fork 维护的额外板型，串口屏也不并进官方 S3 镜像，而是作为
独立构建 `esp32s3-display`（N16R8 + 128x160 ST7735S）从本分支的绿色构建
产物提供给烧录页。官方 release 目前不包含 S3 台架，因此标准的
`esp32s3-default` / `esp32s3-n16r8` 也由本分支一起构建并 staged；它们不带
屏幕支持，N16R8 版本带 8 MB PSRAM。

接线（V1.4，避开 strapping、USB/JTAG、UART0/1、RGB 和 N16R8 的 PSRAM）：

| 屏幕 | S3 | 说明 |
| --- | --- | --- |
| SCL | GPIO12 | SPI2 SCLK |
| SDA | GPIO11 | SPI2 MOSI（只写） |
| CS | GPIO10 | 普通 GPIO 片选 |
| DC/A0 | GPIO9 | 命令/数据 |
| RST | GPIO8 | 复位，低有效 |
| VDD / BL | 3.3 V | 背光常亮，不占 GPIO |
| GND | GND | 共地 |

屏幕按横屏 160x128 使用，6x8 字符格，共 26 列 × 16 行：顶部 1 行状态
（速率、WiFi、BLE 连接数、UART 活动 `*`），下面 15 行镜像目标串口。
日志从顶部开始向下填，超过 15 行后向上滚动；ANSI 颜色和光标控制被剥离，
`ESC[2J`/`ESC[3J`（`clear`）会清空日志区并回到顶部，`ESC[K` 清除行尾，
非 ASCII 字节显示为 `?`。屏幕只是只读旁路：独立线程按脏行刷新，慢屏或
未接屏都不会阻塞 BLE、WiFi 或 WebSocket。

构建：

```sh
west build -b esp32s3_devkitc/esp32s3/procpu . -- \
  -DEXTRA_CONF_FILE="boards/esp32s3_devkitc_esp32s3_procpu_n16r8.conf;boards/esp32s3_devkitc_esp32s3_procpu_display.conf" \
  -DEXTRA_DTC_OVERLAY_FILE="boards/esp32s3_devkitc_esp32s3_procpu_n16r8.overlay;boards/esp32s3_devkitc_esp32s3_procpu_display.overlay"
```

内存：显示缓冲和文本环放在 PSRAM（`LINKR_EXT_RAM_BSS`），N16R8 链接后
`dram0_0_seg` 约 381 KiB / 390 KiB（空闲约 8.6 KiB）；UART 喂入环留在
DRAM，因为它在 `irq_lock()` 内复制。

## English summary

This branch carries Novice-PG's self-maintained ESP32-WROOM-32 firmware. It
tracks radxa's `1.2.1` version and is based on upstream `main`, but it differs
from the upstream configuration in two buffers: the UART RX ring is
8,192 B instead of 4,096, and the BLE peer TX queue is 8 chunks instead of 4.
The per-client WebSocket TX ring stays at the upstream 1,024 B: upstream's
post-1.2.1 BLE recovery and watchdog work grew DRAM0, and keeping all three
enlarged buffers overflowed by 1,112 B, so this ring yields. `ZVFS_POLL_MAX`
is 5, matching upstream 1.2.1, which adopted the same default and added a
build-time assertion; the fork relies on that upstream definition instead of
carrying its own. Total
added DRAM0 over the upstream configuration is 6,016 B; the link after
merging upstream `baf6bb0` (Zephyr 4.5) uses 139,508 of 140,452 B and leaves
944 B free. UART settings persistence
(`CONFIG_LINKR_BLE_BRIDGE_PERSIST_UART_CONFIG`) is now upstream's default on
every board after upstream absorbed PR #43 and extended it; it adds flash
only, no static RAM, and is no longer a fork-only difference.
The log buffer, the system heap, WiFi/network pools and thread stacks are
deliberately not enlarged: their benefit is diagnostics, throughput or
internal headroom, not a better console.
Other firmware board configs are unchanged and still follow upstream; the branch additionally builds the self-maintained S3 display image for its flasher page. Official firmware:
<https://github.com/radxa/linkr-bee/releases>.
