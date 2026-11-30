idf_component_register(
    SRCS "main.c" "encoder.c" "player.c" "audio_out.c" "net.c" "cmds.c" "lcd.c" "ui.c" "fonts.c" "battery.c" "ota.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_lcd esp_driver_spi esp_driver_ledc esp_driver_gpio esp_driver_pcnt esp_driver_i2s esp_adc esp_timer esp_wifi
                  esp_netif esp_event nvs_flash esp_http_client mbedtls console
                  esp_http_server app_update esp_app_format)
