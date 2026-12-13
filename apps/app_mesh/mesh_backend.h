/*
 * mesh_backend: picks the radio MESH talks through -- a Meshtastic radio over
 * Bluetooth (ble_transport) or the built-in M-Bus LoRa-1262 acting as its own
 * node (lora_transport) -- per the saved source setting. Only one runs at a
 * time; both publish into the same app_state.
 *
 * For Bluetooth it gates NimBLE/BLE bring-up on the C6's Wi-Fi link being
 * resolved (deck_net's net_state()), since both Wi-Fi and Bluetooth share
 * one esp-hosted/SDIO transport to the ESP32-C6 — bringing up NimBLE before
 * the C6 answers can abort the whole firmware via an ESP_ERROR_CHECK deep in
 * esp-hosted's BT init path. This is the only file that does that gating.
 */
#pragma once

#include <stdbool.h>

#include "settings.h"   /* mesh_source_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Idempotent; never blocks the LVGL task (the C6 wait + NimBLE bring-up run
 * on their own task). Safe to call more than once. */
void mesh_backend_enable(void);

/* Drops the link (if up); keeps NimBLE running once started. Safe to call
 * before any enable. */
void mesh_backend_disable(void);

mesh_source_t mesh_backend_source(void);

/* Save the source and switch to it now (if the app is enabled). The node list
 * is cleared: each source has its own view of the mesh. */
void mesh_backend_set_source(mesh_source_t src);

/* The active transport is up and allowed to send. */
bool mesh_backend_can_send(void);

/* Broadcast text on the primary channel through the active transport. */
void mesh_backend_send_text(const char* text);

#ifdef __cplusplus
}
#endif
