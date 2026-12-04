idf_component_register(
    SRCS "app_net.c" "net_frame.c" "net_wifi.c" "net_net.c"
    INCLUDE_DIRS "."
    REQUIRES deck_core deck_ui deck_hal deck_net
)
