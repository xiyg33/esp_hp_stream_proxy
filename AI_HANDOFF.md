# ESP HP Stream Proxy - AI 接管手册

## 1. 接管范围

当前项目：

```text
D:\extracurricular\ESP32-code\esp_hp_stream_proxy
```

这是一个独立的 ESP-IDF 6.0.1 项目。不要覆盖或反向修改旧项目：

```text
D:\extracurricular\ESP32-code\esp_hp_print_proxy
```

用户负责后续构建、烧录、串口日志采集和实机调试。修改代码后应说明修改内容和需要用户验证的项目，但不要主动烧录或开展硬件调试。

## 2. 产品目标与硬边界

目标数据路径：

```text
Windows HP PCL6 驱动
    -> RAW TCP 9100
    -> ESP32-S3 固定 1 MiB PSRAM 流水线
    -> USB Printer Class Bulk OUT
    -> HP LaserJet Pro MFP M226dw
```

硬边界：

- ESP32 不解析 Word、PPT、PDF 或打印版式。
- ESP32 不生成、修改或注入 PJL/PCL/PS/PDF 数据。
- 打印流不写入 Flash，也不完整保存在 RAM。
- 任务不支持断电恢复、续传、重试或多任务队列。
- 同时只处理一个 RAW 9100 TCP 连接，后续连接立即关闭。
- USB Bulk IN 数据不解析，收到后直接丢弃。
- TCP FIN 且此前所有数据成功送入 USB Bulk OUT，才算任务完成。
- 完成仅表示 USB 已接收数据，不代表纸张已经物理输出。

## 3. 当前硬件与配置

- 芯片/模组：ESP32-S3-WROOM-1-N16R2
- Flash：16 MB，DIO 80 MHz
- PSRAM：2 MB Quad PSRAM，80 MHz
- CPU：固定 240 MHz，关闭动态电源管理
- SoftAP：
  - SSID：`ESP-HP Printer`
  - 密码：`303030303`
  - 地址：`192.168.4.1`
  - 最多客户端：5
- RAW 打印端口：TCP `9100`
- USB Host：
  - GPIO19：D-
  - GPIO20：D+
  - 外部带保护和限流的 5 V VBUS
  - ESP32、打印机和 VBUS 电源共地

分区表只包含 NVS、PHY 和 4 MiB Factory App。没有 FATFS、wear levelling 或打印任务存储分区。

## 4. 关键文件

| 文件 | 职责 |
| --- | --- |
| `main/main.c` | 初始化 NVS、SoftAP、流式代理、网页；延迟 10 秒启动 USB Host |
| `main/app_config.h` | AP、TCP、PSRAM 流水线、USB 分块和超时常量 |
| `main/stream_proxy.c/.h` | TCP accept、接收、PSRAM 消息流水线、USB sender、取消与状态 |
| `main/usb_printer.c/.h` | USB Host、Printer Class 枚举、端点声明、Bulk OUT、状态查询和 Soft Reset |
| `main/print_stream_validator.c/.h` | 仅拒绝误发到 9100 的 HTTP/IPP 和 TLS 前缀 |
| `main/web_server.c/.h` | `/`、`/api/status`、任务取消 API |
| `main/index.html` | 中文管理页 |
| `main/app_runtime.c/.h` | 启动计数、重启原因、运行时间、堆和 USB 启动模式 |
| `sdkconfig.defaults` | ESP32-S3、Flash、PSRAM、CPU、lwIP 和 USB Host 默认配置 |
| `partitions.csv` | 无任务存储分区的分区表 |
| `README.md` | 简要工程说明 |
| `USER_MANUAL.md` | 面向最终用户的产品使用说明书 |

## 5. 任务与流水线架构

`stream_proxy.c` 创建三个长期任务，均固定在 Core 1：

| 任务 | 优先级 | 职责 |
| --- | ---: | --- |
| `stream_accept` | 5 | 监听 TCP 9100，只允许一个活动连接 |
| `stream_rx` | 7 | 执行 `recv()`、前缀检查、产生 DATA/EOF/ABORT |
| `stream_usb` | 6 | 独占打印流 USB 输出，消费有序消息 |

固定 PSRAM 缓冲：

- `16` 个块
- 每块 `64 KiB`
- 总容量 `1 MiB`
- 块只在启动时分配，不随任务大小增长
- 每块 payload 前后各有 16 字节保护字
- 内部 RAM 描述符保存任务号、序号、流偏移、长度、CRC32 和所有者
- 所有权只能按 `free → receiving → queued → sending → free` 转换

队列：

- `s_free_blocks`：可供 receiver 使用的 PSRAM 块索引
- `s_stream_queue`：严格有序的 `DATA`、`EOF`、`ABORT`
- `s_session_queue`：accept 向 receiver 提交活动连接
- `s_terminal_queue`：sender 向 receiver 返回最终完成/中止结果

消息必须保持同一队列顺序。不要为 EOF 或 ABORT 添加绕过 DATA 的优先通道。

## 6. 正常任务流程

1. `stream_accept` 接受第一个 TCP 9100 连接，分配递增 `job_id`。
2. 其他并发连接被立即关闭，`rejected_connections` 增加。
3. `stream_rx` 获取一个空闲 PSRAM 块，在该块内持续 `recv()`。
4. 首批字节经过 `print_stream_probe()`：
   - HTTP/IPP 前缀：拒绝
   - TLS 前缀：拒绝
   - 其他数据：按原样通过
5. receiver 检查保护字、计算 CRC32，再将 `DATA` 放入 `s_stream_queue`。
6. `stream_usb` 核对所有权、任务号、序号、偏移、长度、保护字和 CRC32。
7. sender 在首个作业字节前等待打印机 Ready，然后把每块拆为 4 KiB Bulk OUT。
8. 每次 4 KiB 发送前重新检查打印机 Ready。
9. 块发送完成后归还到 `s_free_blocks`。
10. receiver 收到 TCP FIN 后，将 `EOF` 排在所有先前 DATA 后面。
11. sender 仅在序号连续、块池清空且 TCP/USB 字节相等时返回完成事件。
12. receiver 关闭 socket，清理活动状态，允许下一个连接。

PSRAM 块耗尽时，receiver 阻塞等待空闲块，不继续调用 `recv()`。TCP 窗口自然收缩，向 Windows 施加背压。

## 7. 中止流程与不变量

中止来源：

- 用户调用取消 API
- TCP 接收错误或 RST
- 空连接持续 30 秒
- 已有数据但连续 5 分钟未收到数据和 FIN
- HTTP/IPP 或 TLS 数据误发到 RAW 9100
- USB Bulk OUT 失败或超时

中止时：

1. `request_abort()` 设置原子中止标志并关闭活动 socket。
2. receiver 不再接收数据，向同一个流队列追加 `ABORT`。
3. sender 继续消费并归还已排队的 DATA 块，但不再发送。
4. USB 首次失败由 USB 客户端立即恢复并 Soft Reset；其他中止在 sender
   消费到 ABORT 后、且已发送数据时执行一次 Soft Reset。
5. sender 返回 terminal 事件。
6. receiver 清理活动会话，回到等待下一连接。

任何修改必须维持以下不变量：

- 每个取得的 PSRAM 块最终必须且只能归还一次。
- 块状态转换必须经过统一所有权检查，禁止直接改写 owner。
- DATA、EOF、ABORT 的相对顺序不能被破坏。
- USB 打印流操作只由 `stream_usb` 发起。
- 取消接口只能请求中止，不能直接执行 USB 输出或 Soft Reset。
- 背压等待不计入 TCP 网络空闲超时。
- 任务中止后必须允许下一个 TCP 连接进入。
- 不得增加打印流 Flash 落盘路径。
- 完成任务前必须满足 `tcp_bytes_received == usb_bytes_sent`。

## 8. USB Printer Host 逻辑

USB Host 在系统启动约 10 秒后初始化，避免阻塞 AP、HTTP 和 TCP 9100 启动。

支持：

- USB Printer Class：`0x07`
- Subclass：`0x01`
- Protocol `0x01`：单向打印机
- Protocol `0x02`：双向打印机

不支持：

- Protocol `0x03`：IEEE 1284.4
- USB Hub

枚举时查找 Bulk OUT 和可选 Bulk IN。Bulk IN 会持续提交接收传输，但数据直接丢弃。

Printer Class 请求：

- `GET_DEVICE_ID`
- `GET_PORT_STATUS`
- `SOFT_RESET`

端口状态解释：

- Bit 3：无错误
- Bit 4：打印机已选择
- Bit 5：缺纸

只有 `supported && printer_not_error && printer_selected && !paper_empty` 时，`ready=true`。

USB 命令通过固定队列和复用信号量提交，避免每 4 KiB 发送都动态分配内存。不要恢复每块 `calloc/free` 或创建/删除信号量的旧实现。

USB 写入返回 ESP 错误、transfer 状态、请求/实际字节数和恢复结果。活动
任务每 100 ms 查询一次端口状态，并在普通 Bulk OUT 真正提交前再次检查
Ready。已经发送过作业字节后，只要 Ready 丢失就立即中止，不能等待卡纸
恢复后续传。

首次 Bulk OUT 失败由 USB 客户端任务立即 halt/flush/clear 端点并尝试一次
Printer Soft Reset。任何部分作业中止还必须发送
`UEL + @PJL RESET + UEL` 清除 HP 打印语言状态。清理失败时保留
`printer_recovery_required`。异常中止随后关闭 USB 根端口 500 ms 并重新
枚举，避免 UEL 被截断的 PCL XL 二进制块吞掉。下一任务必须等待重新枚举、
打印机 Ready 并再次成功清理，不能把新任务接到残缺
PCL/PCLXL/PS/PDF 流后面。

## 9. 状态机与接口

常见 `stream_state`：

- `idle`：没有活动任务
- `receiving`：正在接收 TCP 数据
- `streaming`：打印机 Ready，正在发送 USB
- `waiting_printer`：等待打印机连接或恢复 Ready
- `backpressure`：PSRAM 已满，暂停 TCP 接收
- `draining`：已收到 TCP FIN，等待 USB 排空
- `completed`：发送完成，正在结束会话
- `aborting`：任务正在中止

HTTP 接口：

- `GET /`：管理页面
- `GET /api/status`：运行、流式任务、PSRAM、Wi-Fi 和 USB 状态
- `POST /api/jobs/cancel?id=<active_job_id>`：取消当前活动任务

状态 API 由内存快照组成，不应进行文件系统查询或阻塞式 USB 操作。

诊断字段包括四种块所有权计数、CRC/保护字/序号/所有权错误、历史最小堆、
TCP/USB 最终字节核对，以及最近失败任务的首个故障位置、块序号、CRC、
USB transfer 状态和 Soft Reset 结果。首个故障在任务结束后继续保留，
直到下一次失败覆盖或设备重启。

## 10. 已知限制与风险

- 纯流式模式没有任务重试。USB 中断后，当前任务直接失败。
- 任务部分发送后中止，打印机可能已经输出部分页面。
- 打印机暂停或断开时会无限等待；PSRAM 满后 Windows 侧发送被背压。
- Windows 打印后台可能自行超时、暂停队列或保留任务。
- 任务完成不表示每张纸已经完成物理输出。
- 当前仅支持单台直连 USB Printer Class 打印机，不支持 Hub。
- Device ID 仅保留可打印 ASCII，并折叠空格。
- 用户尚未要求在本项目中实现 IPP、LPR、mDNS、SNMP 或打印机发现。

## 11. 修改原则

- 优先修改本项目，不修改旧 Flash 队列项目。
- 不引入 FATFS、wear levelling、spool manager 或文件任务队列。
- 不在 Wi-Fi 事件回调中执行网络、USB 或复杂业务逻辑。
- 不把整个打印任务保存在 RAM。
- 不让 HTTP 任务直接操作 USB 输出。
- 不解析或重写打印流。
- 不把 5 分钟 idle 超时当作成功提交。
- 不因 Wi-Fi 客户端断开而主动中止已经开始的 USB 输出；只有 TCP 连接本身错误、用户取消或 USB 错误才中止任务。

## 12. 后续修改后的检查清单

用户负责执行构建和实机调试。提交代码修改时，至少提示用户检查：

1. AP、网页和 TCP 9100 可正常启动。
2. 未连接打印机时，接收数据填满 1 MiB 后进入背压且不崩溃。
3. 打印机 Ready 时，TCP 接收和 USB 发送同时增长。
4. TCP FIN 后进入 draining，USB 排空后回到 idle。
5. USB 失败、TCP RST 和取消后，全部 PSRAM 块可被下一任务复用。
6. 第二个并发连接被拒绝，当前任务不受影响。
7. 长任务期间堆内存不会随任务大小持续下降。
8. 原始打印数据未被注入 PJL、HTTP 头或其他内容。

## 13. 当前协作约定

- 用户明确要求：调试任务由用户完成，AI 只修改代码和文档。
- 当前代码修改后的最新构建和实机结果需由用户提供。
- 遇到问题时，应根据用户提供的串口日志、网页状态和复现步骤继续修改代码。
