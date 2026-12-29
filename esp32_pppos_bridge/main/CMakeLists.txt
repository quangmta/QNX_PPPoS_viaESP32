# Older ESP-IDF 5.x releases bundle UART in the driver component.
if(EXISTS "$ENV{IDF_PATH}/components/esp_driver_uart/CMakeLists.txt")
    set(uart_component esp_driver_uart)
else()
    set(uart_component driver)
endif()

idf_component_register(
    SRCS
        "main.c"
        "wifi_manager.c"
        "pppos_bridge.c"
        "nat_portmap.c"
        "scp_relay.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        lwip
    PRIV_REQUIRES
        ${uart_component}
)
