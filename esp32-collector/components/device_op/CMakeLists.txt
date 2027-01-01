idf_component_register(
    SRCS "device_op.c"
    INCLUDE_DIRS "include"
    # op3 完整恢复出厂直接复用 factory_reset_namespaces.h 的 FACTORY_RESET_NAMESPACES
    # 单一来源（factory_reset 不依赖 device_op，无环）。
    REQUIRES factory_reset
)
