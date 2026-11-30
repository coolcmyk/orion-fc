idf_component_register(SRCS "main.cpp" "esc_pwm_rmt.c" "loop_timer.c" "ota.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES espfc_core wifi_bridge msp_tcp esp_driver_rmt esp_driver_gptimer
                       PRIV_REQUIRES app_update bootloader_support esp_http_server mbedtls nvs_flash)
