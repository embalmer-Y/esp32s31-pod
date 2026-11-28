# credstore [L2 服务]: 凭据加密存储(EPSCV2 认证加密容器 + 设备信任区 + PSA 密码学端口)
# 每条凭据以加密容器落 NVS; 明文只在读取缓冲里短暂存在
idf_component_register(
    SRCS "src/credstore.c" "src/store_crypt.c" "src/trust.c" "src/crypt_port_mbedtls.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES nvs_flash mbedtls
)
