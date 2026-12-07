idf_component_register(
    SRCS "main.cpp" "board.cpp" "display.cpp" "grokbot_player.cpp" "mic.cpp" "xiaozhi.cpp" "settings.cpp" "font_cn.c" "afe.cpp"
    INCLUDE_DIRS "."
    EMBED_FILES "grokbot.atlas"
    REQUIRES M5GFX esp_codec_dev espressif__cjson esp-sr
    PRIV_REQUIRES driver esp_driver_i2c esp_driver_gpio esp_timer esp_http_client esp_netif nvs_flash esp_wifi esp_ringbuf
)
