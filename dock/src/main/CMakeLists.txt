idf_component_register(
    SRCS "main.cpp" "squire_home.c" "bluetooth_view.c" "dock_ble.c" "dock_sessions.c" "dock_voice.c" "threads_app.c" "threads_brookesia.cpp"
    PRIV_REQUIRES brookesia_core brookesia_app_squareline_demo bt nvs_flash esp_hw_support esp_timer heap esp_partition esp_driver_gpio
                  waveshare__esp32_s3_touch_amoled_2_16
)

esptool_py_flash_to_partition(flash "dock_font" "${CMAKE_CURRENT_SOURCE_DIR}/assets/dock_cjk32.bin")
