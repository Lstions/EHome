# Merged BLE service component (R4.3):
#   ble_service.c          - original ble_mgr.c GATT/advertising/NimBLE/TX pool wiring
#   ble_worker.c           - worker queue/command processing (stack 8 KB default)
#   ble_proto.c            - pure protocol logic (frame/ble_auth only; host-testable)
#   ble_auth*.c            - auth abstract/HMAC/HKDF/NVS + IDF/PSA providers
#   device_provisioning.c  - pure provisioning TLV/validation/apply ordering
#   tx_pool.c              - pure fixed TX response pool (host-testable)
# include/ keeps the legacy public header names (ble_mgr.h/ble_proto.h/ble_auth.h/
# device_provisioning.h) plus ble_service.h/tx_pool.h for API compatibility.
#
# CONFIG_EHOME_BLE_ENABLED=n keeps an empty header-only component so main and the
# build graph stay unchanged when BLE is compiled out.
if(CONFIG_EHOME_BLE_ENABLED)
    set(_ehome_ble_service_srcs
        "ble_service.c"
        "ble_worker.c"
        "ble_proto.c"
        "ble_auth.c"
        "ble_auth_simple.c"
        "ble_auth_session.c"
        "ble_auth_key.c"
        "ble_auth_key_store.c"
        "ble_auth_esp.c"
        "ble_auth_prov_esp.c"
        "device_provisioning.c"
        "tx_pool.c")
    set(_ehome_ble_service_inc "include")
else()
    set(_ehome_ble_service_srcs "")
    set(_ehome_ble_service_inc "")
endif()
idf_component_register(SRCS ${_ehome_ble_service_srcs}
                       INCLUDE_DIRS ${_ehome_ble_service_inc}
                       REQUIRES bt frame link_cfg mbedtls esp_hw_support esp_timer
                       PRIV_REQUIRES nvs_flash)

get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()