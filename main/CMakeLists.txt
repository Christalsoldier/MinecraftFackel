idf_component_register(SRCS "main.c" "wifi_config.c" "minecraft_query.c"
                    PRIV_REQUIRES esp_driver_ledc esp_driver_gpio esp_wifi esp_http_server nvs_flash esp_netif spiffs
                    INCLUDE_DIRS ".")

spiffs_create_partition_image(storage ../data FLASH_IN_PROJECT)
