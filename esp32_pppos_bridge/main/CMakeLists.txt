# ESP-IDF resolves component dependencies before Kconfig is available.
if(EXISTS "$ENV{IDF_PATH}/components/esp_driver_spi/CMakeLists.txt")
    set(bus_components esp_driver_spi esp_driver_gpio esp_driver_uart)
else()
    set(bus_components driver)
endif()

idf_component_register(
    SRCS
        "main.c"
        "wifi_manager.c"
        "pppos_bridge.c"
        "nat_portmap.c"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../../shared"
    REQUIRES
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        lwip
    PRIV_REQUIRES
        ${bus_components}
)
