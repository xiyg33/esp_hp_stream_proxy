idf_component_register(
    SRCS
        "main.c"
        "app_runtime.c"
        "stream_proxy.c"
        "print_stream_validator.c"
        "usb_printer.c"
        "web_server.c"
    INCLUDE_DIRS "."
    EMBED_FILES "index.html"
    PRIV_REQUIRES
        usb
        esp_wifi
        esp_http_server
        esp_netif
        esp_timer
        esp_hw_support
        nvs_flash
)
