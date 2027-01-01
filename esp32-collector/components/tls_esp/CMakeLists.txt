idf_component_register(
    SRCS "tls_esp.c" "tls_esp_config.c"
    INCLUDE_DIRS "include"
    # heap_diag：task-34 的**分配归因**工具（诊断镜像专用，未开宏时空实现）。
    # 放在 components 而非 main：tls_esp 是组件，**不能**依赖 main ⇒ 否则循环依赖。
    # R4.4：link_tcp/tls_io/tls_link_adapt 头文件已并入 device_link；本组件保持
    # 独立安全边界（TLS1.3 PSK 编译期护栏/探针），仅依赖 device_link 的契约头。
    REQUIRES device_link tls_guard esp-tls mbedtls heap_diag
)