# ble_mgr — BLE 本地管理传输层（方案 v0.2 §6.2/§6.3）

本组件是 BLE 栈中**唯一**直接依赖 NimBLE 的部分；协议/鉴权分别在
`components/ble_proto` 与 `components/ble_auth`（均可宿主编译、有 host tests）。
`ble_mgr` 只做 NimBLE 胶水，因此**不参与 host_tests**（依赖 NimBLE 头与
esp_timer/esp_log）；其可判定逻辑（分片、鉴权门控、命令分发、响应分片工具）
已被 `host_tests/ble_proto_tests.c` 与 `host_tests/ble_auth_tests.c` 覆盖。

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

- `ble_mgr.c`：GATT 写回调只 `memcpy` + 非阻塞入队 `ble_worker`，立即返回，让
  ATT Write Response 先发出；不调用 `ble_proto_*`。
- `ble_worker.c`：独立任务（栈 4096、队列 4，均可 Kconfig 配置），单 FIFO 顺序处理
  `FRAGMENT` / `CONNECT` / `DISCONNECT` / `RESET`；所有 `ble_proto_*` 运行时调用只在
  此任务。事件与响应帧携带连接代号（generation），丢弃旧连接的分片/响应。
- 响应 TX：worker 的 emit 把完整响应帧拷入 TX 队列（深度 4），用 `ble_npl_event`
  投递到 NimBLE host 事件队列（`ble_hs_evq_get()`）；host 任务在写响应之后按 MTU
  分片 `ble_gatts_notify_custom()`。`ENOMEM`/`EBUSY` 时保留未发分片，用
  `ble_npl_callout` 20 ms 后重试（最多 50 次）；断连/代号变化/未订阅立即丢弃并记日志。
- 日志标签：`ble_mgr`（连接/广播/MTU/TX/丢弃原因）、`ble_worker`（命令开始/结束与耗时、
  队列满、陈旧事件丢弃）。

## 总开关与 Kconfig 来源

BLE 本地管理由 `CONFIG_EHOME_BLE_ENABLED`（`main/Kconfig.projbuild`，依赖 `BT_NIMBLE_ENABLED`）控制；c6-*/s3p-* profile 由 `build_firmware.sh` 追加 `config/ble/esp32c6.defaults`（c6-*）或 `config/ble/esp32s3psram.defaults`（s3p-*），`EHOME_BLE=0` 关闭时本组件注册为空组件、不编译/不链接；`EHOME_BLE=1` 显式开启；s3-* 无 BLE 片段（`EHOME_BLE=1` 报错）。

BLE/NimBLE Kconfig 的单一来源是上述片段，不在本 README 重复维护：
- c6-*：`BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL`、NimBLE MSYS/ACL/EVT/GATT_MAX_PROCS 收缩、关闭 SMP/BLE5/DTM；
- s3p-*：`BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`（NimBLE host 放 PSRAM）、`BT_CTRL_BLE_MAX_ACT=2`、关闭 scan/DTM/SMP/BLE5；
- 公共：`BT_ENABLED=y`、`BT_NIMBLE_ENABLED=y`、`BT_CONTROLLER_ENABLED=y`、Peripheral + Broadcaster + GATT server、连接后 MTU exchange 所需的 `ROLE_CENTRAL` + `GATT_CLIENT`、`MAX_CONNECTIONS=1`、`MAX_CCCDS=1`、`ATT_PREFERRED_MTU=256`、`HOST_TASK_STACK_SIZE=4096`；鉴权不使用 SMP，故不设 `MAX_BONDS`；
- 未启用实验性 `BT_CTRL_RUN_IN_FLASH_ONLY`，使用标准 controller。

本组件自己的 Kconfig（默认值即可，无需手改）：

- `CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS` = 100
- `CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS` = 150
- `CONFIG_EHOME_BLE_MGR_PREFERRED_MTU` = 256
- `CONFIG_EHOME_BLE_MGR_DEVICE_NAME_PREFIX` = "EHome-"
- `CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE` = 4096
- `CONFIG_EHOME_BLE_MGR_WORKER_QUEUE_DEPTH` = 4
- `CONFIG_EHOME_BLE_MGR_WORKER_PRIORITY` = 5
- `CONFIG_EHOME_BLE_MGR_TX_QUEUE_DEPTH` = 4

未开启 `CONFIG_EHOME_BLE_ENABLED` 时本组件是空组件，不编译/不链接；总开关打开但 NimBLE 外设/广播/GATT server 角色未启用时仍可编译，但 `ble_mgr_init()` 返回 `ESP_ERR_NOT_SUPPORTED`（stub 分支），不会静默假装可用。

## 集成顺序（main.c）

1. `nvs_flash_init()` 成功（NimBLE controller/PHY 校准依赖 NVS 可用）；
2. `app_state_init()`（拿到 `node_id`）；
3. `cert_store_init()`（key provider 要读 `ble_auth_key`）；
4. 可选：`wifi_mgr_init()` / `device_link_wiring_init()`（ops 回调只在 BLE 连接后
   才会被调用，但先初始化好可避免回调返回 `invalid_state`）；
5. 构造 `ble_mgr_config_t`，调用 `ble_mgr_init(&cfg)`（不启动 host 任务）；
6. `ble_mgr_start()`（启动 NimBLE host 任务；sync 后自动开始广播）。

`main/CMakeLists.txt` 在 `CONFIG_EHOME_BLE_ENABLED=y` 时接入 `ble_mgr`/`ble_ota`（以及 ops 用到的 `cert_store`、`link_cfg`、`wifi_mgr` 等）依赖，当前仓库已完成接线；关闭时 `main.c` 的 BLE 段与对应组件都不编译。

### 鉴权密钥 provider

`cfg.key_provider` 必须绑定 cert_store（每次握手都会调用，不缓存，证书/密钥轮换
即时生效）：

```c
static esp_err_t ble_key_provider(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN],
                                  bool *has_key_out)
{
    (void)ctx;
    cert_bundle_t b;
    memset(&b, 0, sizeof b);
    esp_err_t err = cert_store_load(&b, NULL);
    if (err != ESP_OK) {
        *has_key_out = false;
        return err;
    }
    bool has = b.has_ble_auth_key;
    if (has) {
        memcpy(key_out, b.ble_auth_key, BLE_AUTH_KEY_LEN);
    }
    cert_store_bundle_free(&b);
    *has_key_out = has;
    return ESP_OK;
}
```

（`ble_auth.h` 约定 `has_key_out=false` ⇒ 拒绝握手，不静默放行；设备未完成
证书/密钥下发时 BLE 会回 `no_key`。）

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
| `info_get` | node_id=`app_state_get()->node_id`；hw_model=`get_model_name()`；fw_version=`get_firmware_version()`；uptime=`app_state_uptime_sec_now()`；wifi_state=`wifi_mgr_get_state()`；link_state 由 `device_link_wiring_state_name()` 映射；cert slot/epoch=`cert_store_status_get()`；nvs_free_entries=`nvs_get_stats()` 的 `available_entries` |
| `status_get` | `esp_get_free_heap_size()` / `esp_get_minimum_free_heap_size()`；last_error 取应用最近错误码；wifi_rssi=`wifi_mgr_get_rssi_dbm()`；link_connected 由链路状态映射 |
| `cert_begin` / `cert_write` / `cert_commit` | 见下 |
| `reboot` | **异步延迟**触发（如 `esp_timer`/任务 200~500 ms 后 `esp_restart()`），不得同步阻塞或立即重启 |
| `factory_reset` | **异步延迟**触发 `factory_reset_trigger()`（该函数自身还会 `vTaskDelay(2s)` 后重启）；不得在回调内同步调用，否则响应发不出去 |

### 证书流（CERT_BEGIN/DATA/COMMIT）

`ble_proto` 只把 `offset + data` 透传给 `cert_write`，不做整包缓存。
当前 `cert_store` 提供 `cert_store_stage_ble_stream(slot, stream, len)`（需要完整
字节流）与 `cert_store_verify/activate/discard`：

1. `cert_begin`：记录 total_len/sha256/slot_hint，分配（或复用）最多
   `BLE_PROTO_MAX_CERT_LEN`(16 KB) 的堆缓冲（内部 RAM 紧张时可用 PSRAM）；
2. `cert_write`：校验 offset 连续并拷入缓冲（`ble_proto` 已校验单块 ≤512 B 与
   `offset+len ≤ 16384`）；
3. `cert_commit`：对非激活槽调用 `cert_store_stage_ble_stream(slot, buf, total_len)`
   → `cert_store_verify(slot)` → `cert_store_load_slot(slot, &bundle)` →
   `device_link_try_connect_with(&bundle)`（阻塞 TLS 试连，注意 host 任务栈只有
   4096 B：建议在独立任务/工作队列里执行并回传结果，或确认栈余量）→ 成功则
   `cert_store_activate(slot)`，失败 `cert_store_discard(slot)`；
   返回 `active_slot/epoch`。
4. `cert_status`：`cert_store_status_get()` 映射为 `ble_cert_status_t`。

> 若 `cert_store` 后续提供流式 stage 接口，直接把 `cert_begin/write` 接到它即可，
> 本组件与协议层无需改动。

## 构建/测试

- Host：`cmake -S host_tests -B /tmp/eh-host && cmake --build /tmp/eh-host -j && ctest --test-dir /tmp/eh-host -R 'ble_'`
  （`ble_auth_tests`、`ble_proto_tests`；`ble_mgr` 不在 host 构建内）。
- IDF：本组件随固件构建；`ble_auth_esp.c` 使用 Mbed TLS 4.x 私有 SHA-256，需在
  include 前定义 `MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS`（已处理）。
