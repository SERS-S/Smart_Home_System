if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/include/secrets.h")
    message(FATAL_ERROR
        "Create Devices/Common/components/include/secrets.h from secrets.h.example and fill in Wi-Fi/MQTT settings.")
endif()

idf_component_register(
    SRCS
        "wifi_manager/wifi_manager.c"
        "mqtt_manager/mqtt_manager.c"
        "button/button.c"
        "control/control.c"
        "control/button_gestures.c"
        "time_sync/time_sync.c"
        "publish_connection/publish_connection.c"
        "info/info.c"
        "epaper_display/epaper_display.c"

    INCLUDE_DIRS
        "include"
        "wifi_manager/include"
        "mqtt_manager/include"
        "button/include"
        "control/include"
        "time_sync/include"
        "publish_connection/include"
        "info/include"
        "epaper_display/include"

    REQUIRES
        esp_adc
        esp_wifi
        esp_event
        esp_netif
        esp_driver_gpio
        wpa_supplicant
        mqtt
        freertos
        cjson
        esp_driver_spi
)
