/*
 * Tab5-Meshtastic v2 — BLE transport + sync engine (PRD §5 bottom layer).
 *
 * NimBLE central over the C6 (esp-hosted). Owns scan → bond → GATT discovery →
 * MTU → the poll/drain sync engine with read-timeout recovery and a self-
 * healing connection state machine. Decodes via mesh_proto and PUBLISHES into
 * app_state; it never touches LVGL.
 *
 * M1 connects to a fixed test radio (PRD §4 reference node). Runtime device
 * selection lands in M5.
 *
 * Ordering: the board must be powered (wlan_power) and esp_hosted_init() +
 * nimble_port_init() must have succeeded before ble_transport_start().
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Configure the NimBLE host (security/MTU/bond store), then start the host task
 * and begin scanning on sync. Call once from app_main after nimble_port_init(). */
void ble_transport_start(void);

/* False until ble_transport_start() has run. Every onboarding command below
 * is a no-op (rather than touching NimBLE, which would crash on a NULL
 * npl_funcs) until this is true -- the UI can call them from the moment its
 * buttons exist, which is well before the backend's own (up to ~30s) C6
 * bring-up gate opens. */
bool ble_transport_is_up(void);

/* Narrow UI→BLE command: send a broadcast text message on the primary channel.
 * Safe to call from the LVGL task (NimBLE GATT writes are thread-safe). No-op if
 * not connected. */
void ble_transport_send_text(const char* text);

/* ---- onboarding / device-picker commands (PRD §6.1) ---- */

/* Start a discovery scan: report Meshtastic adverts into app_state's scan list
 * (does not connect). */
void ble_transport_scan(void);

/* Stop an open-ended discovery scan (e.g. the user backed out of Discovery
 * without picking a device) and fall back to seeking the saved target, if
 * any -- otherwise go idle. Without this, backing out left the scan running
 * forever and broke auto-reconnect for the active device. */
void ble_transport_scan_stop(void);

/* Connect to a specific device and bond. Pass pin = 0 to be prompted for the
 * passkey when the radio requests it (works for both fixed and random PIN); pass
 * a known PIN to inject it automatically. On a clean sync the device is
 * persisted as active. Switches away from any current connection. */
void ble_transport_connect(const uint8_t addr[6], uint32_t pin);

/* Supply the passkey the radio is displaying (in response to CONN_ENTER_PIN). */
void ble_transport_submit_pin(uint32_t pin);

/* Abort an in-progress pairing/connection (e.g. PIN entry cancelled). */
void ble_transport_cancel(void);

/* Forget a saved device: drop its bond and remove it from settings. If it is
 * the active device, disconnect. */
void ble_transport_forget(const uint8_t addr[6]);

/* ---- enable/disable (deck app lifecycle) ---- */

/* Stop scanning/connecting and drop any live link, but keep the target (the
 * saved active device) intact so ble_transport_resume() can pick back up.
 * Safe to call whether or not a link is up. */
void ble_transport_suspend(void);

/* Reload the active target from settings and resume scanning/connecting if
 * the BLE host is synced and a target exists. */
void ble_transport_resume(void);

#ifdef __cplusplus
}
#endif
