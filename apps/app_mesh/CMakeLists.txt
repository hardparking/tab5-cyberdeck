idf_component_register(
    SRCS "app_mesh.cpp" "mesh_backend.cpp" "mesh_ui.cpp"
         "mesh/mesh_proto.cpp" "state/app_state.cpp" "state/settings.cpp" "ble/ble_transport.cpp"
         "lora/lora_ota.c" "lora/lora_names.c" "lora/lora_power.cpp" "lora/lora_radio.cpp" "lora/lora_transport.cpp"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "." "mesh" "state" "ble" "lora"
    REQUIRES deck_core
    PRIV_REQUIRES deck_ui deck_hal deck_net bt espressif__esp_hosted esp_driver_sdmmc esp_driver_gpio esp_driver_spi
                  esp_timer mbedtls meshtastic_protos lvgl__lvgl m5stack__m5ioe1 jgromes__radiolib
)

# GCC's -Wstringop-truncation is a false positive on the strncpy()-then-
# manual-NUL idiom used throughout the ported source (copy_str() helpers,
# the saved-device name copies): it can't see the NUL write that follows.
# Same kind of spurious warning meshtastic_protos silences for its own
# generated code; this doesn't touch any ported logic.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=stringop-truncation)
