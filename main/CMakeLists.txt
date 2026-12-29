idf_component_register(SRCS "main.c" "market.c" INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif esp_http_client mbedtls nvs_flash json protocomm
             wifi_provisioning bootloader_support)
