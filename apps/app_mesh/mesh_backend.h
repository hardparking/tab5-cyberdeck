/*
 * mesh_backend: gates NimBLE/BLE bring-up on the C6's Wi-Fi link being
 * resolved (deck_net's net_state()), since both Wi-Fi and Bluetooth share
 * one esp-hosted/SDIO transport to the ESP32-C6 — bringing up NimBLE before
 * the C6 answers can abort the whole firmware via an ESP_ERROR_CHECK deep in
 * esp-hosted's BT init path. This is the only file that does that gating.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Idempotent; never blocks the LVGL task (the C6 wait + NimBLE bring-up run
 * on their own task). Safe to call more than once. */
void mesh_backend_enable(void);

/* Drops the link (if up); keeps NimBLE running once started. Safe to call
 * before any enable. */
void mesh_backend_disable(void);

#ifdef __cplusplus
}
#endif
