# app_kv [L2 服务]: NVS 键值存储(普通设置的读写只从这里走; 写完读回核对)
idf_component_register(
    SRCS "app_kv.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES nvs_flash
)
