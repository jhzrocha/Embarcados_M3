idf_component_register(
    SRCS
        "hello_world_main.c"
        "htmlCreator.c"
    INCLUDE_DIRS
        "."
    REQUIRES           
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        driver
        esp_adc
        esp32-owb
        esp32-ds18b20
)
        