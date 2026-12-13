idf_component_register(
    SRCS "pod_ui_i18n.c" "pod_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl pod_storage pod_audio pod_dac2 pod_sideload pod_font pod_display esp_lcd espressif__esp_lcd_co5300 esp_adc esp_driver_gpio mbedtls
)
