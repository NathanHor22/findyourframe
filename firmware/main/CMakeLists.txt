idf_component_register(
    SRCS "main.c" "app.c" "fyf_ui.c" "audio_player.c" "ai_worker.c" "photo_store.c"
    INCLUDE_DIRS "."
    EMBED_FILES
        "voice/nice_1.pcm" "voice/nice_2.pcm" "voice/nice_3.pcm" "voice/nice_4.pcm" "voice/nice_5.pcm"
        "voice/thinking.pcm" "voice/retry.pcm" "voice/sos.pcm" "voice/hello.pcm" "voice/careful.pcm"
        "voice/quest_plants.pcm" "voice/quest_home.pcm" "voice/quest_food.pcm" "voice/person.pcm"
        "voice/great.pcm" "voice/tryagain.pcm" "voice/goodtry.pcm" "voice/noheard.pcm"
        "voice/great_ms.pcm" "voice/great_zh.pcm"
        "fonts/nunito-800.ttf" "fonts/nunito-700.ttf" "fonts/cjk-700.ttf"
        "demo/knife.jpg"
    PRIV_REQUIRES esp_iris esp_mosaico_app_recovery app_config mbedtls nvs_flash log
        esp_driver_ppa esp_driver_gpio esp_lcd esp_mm esp_timer fatfs wear_levelling vfs
        esp_wifi esp_netif esp_event esp_http_client esp-tls)
