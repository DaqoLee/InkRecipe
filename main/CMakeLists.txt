idf_component_register(
    SRCS "main.c"
         "audio_board.c"
         "wifi_sta.c"
         "asr_client.c"
         "llm_client.c"
         "tts_client.c"
         "sd_photo.c"
         "music_rec.c"
         "geo_loc.c"
         "wake_word.c"
         "app_cfg.c"
         "web_admin.c"
         "epd_text.c"
         "display_content.c"
         "sd_log.c"
         "dish_lib.c"
         "power_mgr.c"
         "battery.c"
         "epd/epd_driver.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi
             esp_netif
             esp_event
             nvs_flash
             esp_driver_i2s
             esp_driver_gpio
             esp_adc
             esp_driver_spi
             esp_driver_sdmmc
             sdmmc
             fatfs
             esp_timer
             esp_http_client
             esp_http_server
             esp_ringbuf
             lwip
             mbedtls
             json
             app_update
             esp_app_format
             espressif__qrcode
    EMBED_FILES "web/index.html" "fonts/wenkai_sub.ttf"
                "fonts/ebgaramond_sub.ttf" "fonts/ebgaramondb_sub.ttf" "fonts/ebgaramondi_sub.ttf"
)