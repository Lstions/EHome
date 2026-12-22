# ESP32固件架构

> **状态**: 已实现（S3/C6 双目标、聚合根 + 依赖注入、事件驱动总线；固件身份块、硬件档位与统一流式校验已落地；host_tests 覆盖身份/档位/Hello/BLE OTA）
> **版本**: v2.8
> **日期**: 2026-12-22
> **关联**: [多总线事件驱动架构.md](多总线事件驱动架构.md) | [DMA资源管理设计.md](DMA资源管理设计.md) | [节点.md](节点.md) | [固件OTA.md](固件OTA.md) | [GPIO与PWM外设控制.md](GPIO与PWM外设控制.md)

## 1. 架构总览

```
main/                    # 启动 + 应用外壳
├── main.c               # 启动、任务创建、状态心跳任务(1s, STATUS_REPORT_PERIOD_MS)
├── app_state.c          # 聚合根 app_state_t + 启动身份(node_id 从 eFuse MAC 派生)
├── app_callbacks.c      # Wi-Fi/MQTT 生命周期 + 配置事务编排
└── hello_handshake.c    # Hello nonce 状态机（连接握手 supervisor）

components/              # 组件（依赖无环；以下为与本架构相关的核心组件）
├── frame/               # 二进制帧编解码（与 Go 共用语义头文件概念）
├── ehome_mqtt/          # MQTT topic/订阅/恢复（client_id=node_id, keepalive 30s）
├── msg_handler/         # 消息路由与字段定义（含 hello_builder，Hello 字段 1–13 共用编码）
├── config_mgr/          # 配置解析 + 双缓冲并发保护 + 事务化应用
├── scheduler/           # 定时采集（interval_ms 调度 + 队列分发）
├── bus_manager/         # 总线生命周期 + 控制器租约（lease policy）
├── bus_worker/          # 事件驱动 RX + 执行 + 背压
├── bus_dma/             # DMA 资源池（三级分配 + ref_count）
├── hw_profile/          # 硬件资源表（S3/C6 双硬件表）+ ResourceReport
├── sync_manager/        # 周期 sync（10min）+ 同步元数据持久化
├── ota/                 # OTA 下载/校验/回滚（A/B 分区）
├── board_profile/       # 编译期硬件档位 + 运行时 Flash/PSRAM 探测
├── fw_identity/         # 72 字节 EHOMEID1 身份块解析/扫描 + 统一流式镜像校验
├── ble_proto/           # BLE 本地管理 TLV 命令（GET_INFO 字段等）
├── ble_ota/             # BLE 本地固件升级传输与校验（调用 fw_identity）
├── log_stream/          # 日志流 Log V2（有界 ring）
├── gpio_ctrl/           # GPIO 直控状态机
├── pwm_ctrl/            # LEDC 定时器/通道管理
├── periph_owner/        # 外设资源所有权（引脚冲突防）
├── wifi_mgr/            # Wi-Fi 生命周期（凭据 NVS + SoftAP 配网引导）
└── uart0_boot/          # UART0 启动日志与调试
```

## 2. 核心设计模式

| 模式 | 落点 |
|------|------|
| 聚合根模式 | app_state_t：全局状态单一持有，组件间通过注入访问 |
| 依赖注入（DIP） | 组件经接口注入，不互相 include 实现 |
| 策略模式 | DMA 分配策略（不同硬件表差异收敛为数据） |
| 模板方法 | 多芯片硬件表（hw_tables S3/C6） |
| 事件驱动 | 总线 RX 事件 + 报告队列（v2.7） |

## 3. 总线数据链路（完整链路）

```
scheduler（interval_ms）
  → sample queue（per bus，有界）
  → bus_worker（lease 申请 → 事务执行 → lease 释放）
      ├─ TX: 命令帧（模板字节）经 DMA/TX 引擎发出
      ├─ RX: 事件驱动接收（UART 空闲检测分帧 / I2C 定长 / SPI 事务）
      └─ 结果 → report queue → report_task（三档池）
  → DataReport(0x03) → MQTT up
```

- CMD_WRITE（写命令）/ CMD_SAMPLE（采样）两类命令语义不同：写命令须 ACK 配对（request_id），采样按 interval 周期。
- 透明管道设计（v2.5+）：命令字节原样收发（raw_data），业务解析全在中心端。
- 背压：队列满丢弃 + skipped/rejected 计数（runtime_perf 上报）。

## 4. 启动与会话流程

```
上电 → NVS 读凭据 → Wi-Fi STA（失败→SoftAP+HTTP 配网页）
  → MQTT connect（client_id=node_id）
  → 订阅 nodes/{id}/down(QoS0) + control(QoS1)
  → Hello(0x01, 新 nonce) → HelloAck(0x12 同 nonce) → 握手完成
  → ResourceReport(0x19)
  → [等待 ConfigManifest 或周期 sync]
  → StatusReport 1s 心跳循环
```

- 重连：指数退避，3 次后销毁重建客户端；订阅 ACK 超时同样重建。
- 握手 nonce：每次发送（含超时重试）生成新非零 nonce；错误/过期 nonce 的 HelloAck 不得完成握手。
- BOOT 键长按 5s：清 NVS 重启（S3 GPIO0 / C6 GPIO9）。
- 硬件档位与运行身份：`board_profile` 在启动时读取编译期档位并探测实际 Flash（`esp_flash_get_size`）与 PSRAM（启用时 `heap_caps_get_total_size(MALLOC_CAP_SPIRAM)`）；Hello 由 `msg_handler` 的共用 `hello_builder` 附加可选字段 10–13（`hw_profile`/`flash_mb`/`psram`/`elf_sha256`，整组出现或整组省略），2.x 与 3.0 两条 Hello 路径共用；3.0 本地缓冲 256 B（最坏字段组合 200 B，2.x 为 384 B），任一字段写不下则不发布整条 Hello 并记录错误。
- 运行时 Flash/PSRAM 与编译档位不一致时仍如实上报，设备侧所有 OTA 入口拒绝升级；`variant`/`get_model_name()` 仅继续服务旧字段，档位判定统一读 `board_profile`。

## 5. 配置应用（事务化）

ConfigManifest(0x04) 应用顺序及失败语义见 [同步机制.md](同步机制.md) §4。容量上限：16 模板 / 8 通道 / 每通道 5 边缘设备 / 每设备 3 命令 / 8 DMA / 12 GPIO / 8 PWM。

## 6. OTA（组件 ota/）

- HTTPS 下载（Mozilla CRT bundle / 内网自签）+ SHA256 校验 + A/B 分区。
- 进度 OtaProg 持续上报；完成 mark-valid 30s；失败自动回滚；并发 supersede。
- 详见 [固件OTA.md](固件OTA.md)。
- 固件身份：镜像内嵌 72 字节 `EHOMEID1` 身份块，构建期生成为组件只读数组并做最终 `.bin` 门禁；服务端上传与 BLE 预检使用同一格式。
- 统一校验：HTTP 与 BLE 共用 `fw_identity` 的 `fw_validate_image()` 流式校验；HTTP/BLE 升级顺序统一为 `esp_ota_end` → 校验 → 中止检查 → 设置启动分区，确定性失败不重试；旧镜像仅 HTTP 允许无身份块。BLE 允许同版本/降级但 UI 显式确认；错误码与真实版本见 [固件OTA.md](固件OTA.md) §3.4、§3.5。

### 6.1 身份块与构建门禁

- 固定 72 字节小端布局：`EHOMEID1`(8) + 格式版本 1(1) + 标志 0(1) + `chip_id`(2) + Flash MB(2) + PSRAM(1) + 保留 0(1) + `profile` ASCII NUL 补齐(16) + `version` ASCII NUL 补齐(32) + 保留全 0(4) + 前 68 字节 CRC-32 IEEE(4)。
- `tools/gen_fw_identity.py` 在构建目录生成 `generated/fw_identity_block.c`（`ehome_fw_identity_block[72]`），由 CMake 作为 GENERATED 源加入 `fw_identity`；裸 `idf.py build` 生成 `profile=unknown` 的合法占位块，只有 `build_firmware.sh <profile>` 按档位目录注入 `EHOME_HW_PROFILE` 的发布构建才可打包/上传。
- 最终 `.bin` 门禁扫描到恰好一个合法身份块且与 profile/sdkconfig/镜像头一致；`pack_firmware.py` 与服务端上传再次校验；禁止构建后写入或改写 `.bin` 身份块。格式与黄金向量在 `protocol/firmware-identity/`。

### 6.2 统一流式校验

- `fw_validate_image()` 为纯解析/校验组件，不依赖 HTTP/BLE/`board_profile`/RTOS 任务；调用方通过 `fw_expected_t` 传入编译档位、目录事实、槽容量、运行时 Flash/PSRAM、期望版本、整镜像 SHA-256、期望大小与 legacy 开关。
- 一次遍历完成镜像头/app descriptor 解析、SHA-256、身份块扫描与各项比对，不整镜像入内存；复用 HTTP `s_ota_io_buf` 与 BLE `ota_local` 的 512 B 缓冲，不新增静态大缓冲、不在栈上分配大于 1 KB 数组。
- 结果映射为 BLE `OTA_LOCAL_ERR_*`/`BLE_OTA_ERR_*`（12–18 等）与 HTTP OtaProg 失败原因；`ota_local_finish()` 只校验不切换启动分区，`ble_ota_finish_checked()` 在状态锁内检查中止标志与校验结果后才设置启动分区。

## 7. 测试架构

| 层 | 方式 | 规模 |
|----|------|------|
| unit（组件内 static 函数） | host tests 直接 .c 包含模式（含 FreeRTOS stub 基础设施） | ~6000 行 |
| 集成 | 固件双目标构建（S3+C6）为强制门禁 | 每发布必须 |
| 实机 | C6 专机（SN-3001 UART1 控制闭环）；S3 交叉构建 | 部分（见技术债） |
| 身份/档位/校验 | host tests 覆盖 fw_identity（CRC/跨块扫描/诱饵/多块/截断/非法 NUL）、board_profile、hello_builder 最长组合与编码失败、ble_ota 校验/中止状态机；Go/Python/C/TypeScript 共用黄金向量 | 每发布执行 |

host test 基础设施：FreeRTOS task API 补全（xTaskCreatePinnedToCore/eTaskGetState 等）、file-static 变量重置、可控 esp_timer_get_time、stub 队列、ASAN。

## 8. 已知限制与债务

- S3 实机 heap/stack/满载数据未收集（脚本交叉构建仅编译验证）。
- IDF v6.0 vprintf hook 在 C6 crash——固件锁定 IDF v5.x，升级需重设计日志捕获入口。
- RAM 槽位（V2 命令去重）at-most-once，掉电即清（无 NVS）——设计选择，重启后 boot_id 变化自然失效。
- 旧镜像兼容：HTTP 允许无身份块 legacy 镜像（仍校验镜像头芯片/Flash、项目、版本、大小、SHA-256），BLE 恒拒绝缺身份块；无身份块无法校验 PSRAM 位，依赖服务端闸门。
- 硬件档位不一致：运行时 Flash/PSRAM 与编译档位不一致时如实上报并拒绝所有 OTA 入口，需现场重刷正确档位。
- 本期不做固件签名、通过 OTA 修改 bootloader/分区表、自动升级策略；裸 `idf.py build` 的 `unknown` 占位块只允许编译检查，不可打包/上传。

## 9. 代码定位

| 关注点 | 主要实现 |
|--------|---------|
| 启动/任务/心跳 | main/main.c（status_task 1s，宏 STATUS_REPORT_PERIOD_MS） |
| 身份 | main/app_state.c |
| MQTT 生命周期 | components/ehome_mqtt/ehome_mqtt.c（topic 537-546） |
| 帧 | components/frame/frame_codec.h |
| 消息路由 | components/msg_handler/ |
| 配置事务 | components/config_mgr/（双缓冲） |
| 采集执行 | scheduler/ bus_manager/ bus_worker/ bus_dma/ |
| 资源上报 | components/hw_profile/ |
| 硬件档位与运行时探测 | components/board_profile/ |
| 身份块与统一流式校验 | components/fw_identity/ |
| Hello 字段 10–13 | components/msg_handler/hello_builder.*、handler_hello.c、main/device_link_wiring.c |
| BLE 本地管理/升级 | components/ble_proto/、components/ble_ota/ |
| OTA/日志/外设 | ota/ log_stream/ gpio_ctrl/ pwm_ctrl/ |
