# ble_service — BLE 本地管理（R4.3 合并 ble_mgr/ble_proto/ble_auth/device_provisioning）

本组件是 BLE 栈中**唯一**直接依赖 NimBLE 的部分：`ble_service.c`（原 `ble_mgr.c`，
保留 `ble_mgr_*` API 兼容）做 NimBLE 胶水，`ble_worker.c` 做命令队列/任务；
协议/鉴权/配网纯逻辑文件（`ble_proto.c`、`ble_auth*.c`、`device_provisioning.c`）
与纯逻辑 TX 固定池（`tx_pool.c`）保留在组件内，可宿主编译并有 host tests
（`host_tests/ble_proto_tests.c`、`ble_auth_tests.c`、`ble_auth_key_store_tests.c`、
`device_provisioning_tests.c`）。

## GATT 服务（固定 UUID）

| UUID | 属性 | 用途 |
|---|---|---|
| `e0a00001-7b5a-4c4e-9a00-000000000001` | Service | EHome 本地管理服务 |
| `e0a00002-7b5a-4c4e-9a00-000000000002` | Read | 静态描述 "EHome BLE local management v1" |
| `e0a00003-7b5a-4c4e-9a00-000000000003` | Write（带响应） | 管理命令请求（分片） |
| `e0a00004-7b5a-4c4e-9a00-000000000004` | Notify | 响应/事件（按 MTU 分片） |
| `e0a00005-7b5a-4c4e-9a00-000000000005` | WriteNoRsp + Notify | 批量数据通道（首期与 RX 共用同一分片协议；响应仍走 0004） |

- 广播名：`EHome-<node_id>`（主广播 flags + 名字；扫描响应带 128 位服务 UUID）。
- 广播间隔：默认 **100~150 ms**（`CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS/MAX_MS`，
  连接可靠性优化 2026-12-17）；连接建立后 controller 自动停止广播，
  断开/连接失败立即恢复（`BLE_GAP_EVENT_DISCONNECT` / `CONNECT status!=0`）。
  无按键、PIN、二维码、SMP 配对。
- ATT MTU：首选 256（`CONFIG_EHOME_BLE_MGR_PREFERRED_MTU`）；若启用
  `CONFIG_BT_NIMBLE_GATT_CLIENT`（依赖 `ROLE_CENTRAL`；固件不发起 Central
  连接/扫描），连接建立后主动调用 `ble_gattc_exchange_mtu()` 请求 256；失败保持 23。
  Notify 每片 ≤ MTU-3，使用 `ble_proto_frag_iter_*` 统一分片；MTU 23（20 B 载荷）也可工作。
- 未订阅 Notify 时响应会被丢弃并打日志（App 必须先写 CCCD 订阅 0004）。

## 线程模型（连接可靠性优化）

- `ble_service.c`（原 `ble_mgr.c`）：GATT 写回调只 `memcpy` + 非阻塞入队 `ble_worker`，立即返回，让
  ATT Write Response 先发出；不调用 `ble_proto_*`。
- `ble_worker.c`：独立任务（栈 8192、队列 4，均可 Kconfig 配置；栈已为配网 PSA/NVS 路径提高），单 FIFO 顺序处理
  `FRAGMENT` / `CONNECT` / `DISCONNECT` / `RESET`；所有 `ble_proto_*` 运行时调用只在
  此任务。事件与响应帧携带连接代号（generation），丢弃旧连接的分片/响应。
- 响应 TX（R4.3 固定槽池，替代每响应 malloc/free）：init 时一次性 `heap_caps_malloc`
  内部堆分配 `CONFIG_EHOME_BLE_TX_POOL_SLOTS` 个槽（默认 3，约 3.1 KB；不进入 .bss），
  每槽 = generation(4B)+conn_handle(2B)+len(2B)+BLE_PROTO_MAX_TX(1024B)=1032 B；init
  失败路径释放，成功 init 后常驻至复位（无独立 deinit 接口）。worker 的 emit 从池取空槽拷贝完整响应帧，TX 队列只存槽索引，用
  `ble_npl_event` 投递到 NimBLE host 事件队列（`ble_hs_evq_get()`）；host 任务在写响应
  之后按 MTU 分片 `ble_gatts_notify_custom()`。`ENOMEM`/`EBUSY` 时保留未发分片（槽不释放），
  用 `ble_npl_callout` 20 ms 后重试（最多 50 次）；完成/失败/断连/复位/未订阅时归还槽位并
  记日志；池满丢弃新响应（计数 full_drops + 日志，不阻塞）；eventq 不可用时在入队前丢弃，
  不会滞留槽位。
- 日志标签：`ble_mgr`（连接/广播/MTU/TX/丢弃原因）、`ble_worker`（命令开始/结束与耗时、
  队列满、陈旧事件丢弃）。

## 总开关与 Kconfig 来源

BLE 本地管理由 `CONFIG_EHOME_BLE_ENABLED`（`main/Kconfig.projbuild`，依赖 `BT_NIMBLE_ENABLED`）控制；各 profile 由 `build_firmware.sh` 追加对应片段：c6-* → `config/ble/esp32c6.defaults`，s3-*（无 PSRAM）→ `config/ble/esp32s3.defaults`，s3p-* → `config/ble/esp32s3psram.defaults`；`EHOME_BLE=0` 关闭时本组件注册为空组件、不编译/不链接；`EHOME_BLE=1` 显式开启。

BLE/NimBLE Kconfig 的单一来源是上述片段，不在本 README 重复维护：
- c6-*：`BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL`、NimBLE MSYS/ACL/EVT/GATT_MAX_PROCS 收缩、关闭 SMP/BLE5/DTM；
- s3-*（无 PSRAM）：`BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL`、`BT_CTRL_BLE_MAX_ACT=2`、关闭 scan/DTM/SMP/BLE5；
- s3p-*：`BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`（NimBLE host 放 PSRAM）、`BT_CTRL_BLE_MAX_ACT=2`、关闭 scan/DTM/SMP/BLE5；
- 公共：`BT_ENABLED=y`、`BT_NIMBLE_ENABLED=y`、`BT_CONTROLLER_ENABLED=y`、Peripheral + Broadcaster + GATT server、连接后 MTU exchange 所需的 `ROLE_CENTRAL` + `GATT_CLIENT`、`MAX_CONNECTIONS=1`、`MAX_CCCDS=1`、`ATT_PREFERRED_MTU=256`、`HOST_TASK_STACK_SIZE=4096`；鉴权不使用 SMP，故不设 `MAX_BONDS`；
- 所有档位均未启用 `BT_CTRL_RUN_IN_FLASH_ONLY`/`SPI_FLASH_AUTO_SUSPEND`，使用标准 controller（s3-* 按方案 A 保留 controller 在 IRAM，保障 BLE OTA 与 Flash 写并发）。

本组件自己的 Kconfig（默认值即可，无需手改）：

- `CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS` = 100
- `CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS` = 150
- `CONFIG_EHOME_BLE_MGR_PREFERRED_MTU` = 256
- `CONFIG_EHOME_BLE_MGR_DEVICE_NAME_PREFIX` = "EHome-"
- `CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE` = 8192
- `CONFIG_EHOME_BLE_MGR_WORKER_QUEUE_DEPTH` = 4
- `CONFIG_EHOME_BLE_MGR_WORKER_PRIORITY` = 5
- `CONFIG_EHOME_BLE_TX_POOL_SLOTS` = 3（范围 2–8；TX 队列深度与槽数一致）

未开启 `CONFIG_EHOME_BLE_ENABLED` 时本组件是空组件，不编译/不链接；总开关打开但 NimBLE 外设/广播/GATT server 角色未启用时仍可编译，但 `ble_mgr_init()` 返回 `ESP_ERR_NOT_SUPPORTED`（stub 分支），不会静默假装可用。

## 集成顺序（main.c）

1. `nvs_flash_init()` 成功（NimBLE controller/PHY 校准依赖 NVS 可用）；
2. `app_state_init()`（拿到 `node_id`）；
3. 可选：`wifi_mgr_init()` / `device_link_wiring_init()`（ops 回调只在 BLE 连接后
   才会被调用，但先初始化好可避免回调返回 `invalid_state`）；
4. 构造 `ble_mgr_config_t`，调用 `ble_mgr_init(&cfg)`（不启动 host 任务）；
5. `ble_mgr_start()`（启动 NimBLE host 任务；sync 后自动开始广播）。

`main/CMakeLists.txt` 在 `CONFIG_EHOME_BLE_ENABLED=y` 时接入 `ble_service`/`ble_ota`（以及 ops 用到的 `link_cfg`、`wifi_mgr` 等）依赖，当前仓库已完成接线；关闭时 `main.c` 的 BLE 段与对应组件都不编译。

### 鉴权密钥 provider

`cfg.key_provider` 每次从加密 NVS（命名空间 `ble_auth` / key `key`，
24 B 单 blob，见 `ble_auth_key_store.c` 的 `ble_auth_key_load/store/clear`）读取 16 字节
ble_auth_key（由蓝牙配网 PROVISION 写入，必须与后端该设备的 BLE auth key 一致）；
未配置/非法时 `has_key_out=false`，BLE 鉴权 fail-closed：

```c
/* main.c 的 provider：每次从加密 NVS 读取；未配置 => has_key_out=false */
if (ble_auth_key_load(s_key) != ESP_OK) {
    *has_key_out = false;
    return ESP_OK;
}
memcpy(key_out, s_key, BLE_AUTH_KEY_LEN);
*has_key_out = true;
return ESP_OK;
```

（`ble_auth.h` 约定 `has_key_out=false` ⇒ 拒绝握手，不静默放行；设备未配置
ble_auth_key 时 BLE 会回 `no_key`，且 `device_unprovisioned` 回调为 true，
协议层仅开放待配网白名单 GET_INFO/WIFI_SCAN/PROVISION/PROV_KEY_EXCHANGE。）

也可注入外部创建的 `ble_auth_t *auth`（替换 `ble_auth_simple` 实现时使用）；
此时 `key_provider` 被忽略，本组件不释放外部 auth。

## ble_proto_ops_t 绑定建议（集成交付）

`ops.ctx` 放集成方句柄（例如 `app_state_t *`）。所有回调运行在 NimBLE host 任务，
**不得长时间阻塞**。

| 回调 | 建议实现 |
|---|---|
| `wifi_scan` | `esp_wifi_scan_start()` + `esp_wifi_scan_get_ap_records()`（wifi_mgr 目前没有 scan 接口，需在集成侧/ wifi_mgr 补；最多 12 个 AP） |
| `wifi_set` | `wifi_mgr_save_credentials(ssid, password)` 成功后触发重连（`wifi_mgr_stop()/start()` 或既有重连路径）；返回 false ⇒ `ESP_FAIL` |
| `link_cfg_get` | `link_cfg_load(&c)`；`out->source = link_cfg_get_source()`；拷贝 host/port |
| `link_cfg_set` | 先 `link_cfg_save(&c)`（内部校验 host/port）；再 `device_link_apply_cfg(&c)`；`*applied` 反映 apply 是否被接受（`device_link_apply_cfg` 只登记待应用，异步重连） |
| `info_get` | node_id=`app_state_get()->node_id`；hw_model=`get_model_name()`；fw_version=`get_firmware_version()`；uptime=`app_state_uptime_sec_now()`；wifi_state=`wifi_mgr_get_state()`；link_state 由 `device_link_wiring_state_name()` 映射；nvs_free_entries=`nvs_get_stats()` 的 `available_entries` |
| `status_get` | `esp_get_free_heap_size()` / `esp_get_minimum_free_heap_size()`；last_error 取应用最近错误码；wifi_rssi=`wifi_mgr_get_rssi_dbm()`；link_connected 由链路状态映射 |
| `reboot` | **异步延迟**触发（如 `esp_timer`/任务 200~500 ms 后 `esp_restart()`），不得同步阻塞或立即重启 |
| `factory_reset` | **异步延迟**触发 `factory_reset_trigger()`（该函数自身还会 `vTaskDelay(2s)` 后重启）；不得在回调内同步调用，否则响应发不出去 |

## 构建/测试

- Host：`cmake -S host_tests -B /tmp/eh-host && cmake --build /tmp/eh-host -j && ctest --test-dir /tmp/eh-host -R 'ble_'`
  （`ble_auth_tests`、`ble_proto_tests`（含 `tx_pool.c` 取还/满/并发/断开用例）、`ble_auth_key_store_tests`、`device_provisioning_tests`；NimBLE 胶水 `ble_service.c`/`ble_worker.c` 不在 host 构建内）。
- IDF：本组件随固件构建；`ble_auth_esp.c` 使用 Mbed TLS 4.x 私有 SHA-256，需在
  include 前定义 `MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS`（已处理）。
