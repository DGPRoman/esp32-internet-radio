idf_component_register(
    SRCS "main.c" "encoder.c" "player.c" "audio_out.c" "net.c" "cmds.c" "lcd.c" "ui.c" "fonts.c" "portal.c" "stations.c" "clock.c" "theme.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "../web/stations.html" "../web/catalog.js" "../web/location.html" "../web/colors.html"
    PRIV_REQUIRES esp_lcd esp_driver_spi esp_driver_ledc esp_driver_gpio esp_driver_pcnt esp_driver_i2s esp_timer esp_wifi
                  esp_netif esp_event nvs_flash esp_http_client mbedtls console esp_http_server lwip)
