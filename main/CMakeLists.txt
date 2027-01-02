idf_component_register(
    SRCS main.c port_esp.c audio.c wifi.c address.c web.c setup_serial.c
    INCLUDE_DIRS .
    PRIV_REQUIRES core nvs_flash esp_wifi esp_event esp_netif esp_http_server app_update esp_app_format bootloader_support
                  esp_driver_i2s esp_driver_gpio esp_driver_uart esp_driver_usb_serial_jtag esp_timer esp_psram lwip pthread)
