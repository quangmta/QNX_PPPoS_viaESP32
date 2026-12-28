idf_component_register(
    SRCS
        "main.c"
        "wifi_manager.c"
        "pppos_bridge.c"
        "nat_portmap.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        lwip
        driver
)
