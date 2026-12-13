/*
 * Tab5-Meshtastic v2 — persistent settings (PRD §6.1 FR-1.4/1.5).
 *
 * NVS-backed storage for the selected radio: the active device (auto-connect
 * target) plus the list of saved devices. The NimBLE bond store keeps the
 * pairing keys separately; this keeps the address / PIN / friendly name so we
 * can reconnect (and re-bond) without re-entering anything.
 *
 * Plain C API over its own NVS namespace; safe to call from any task (NVS is
 * internally locked). Writes only happen on actual change to spare flash.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_state.h"   /* saved_device_t */

#ifdef __cplusplus
extern "C" {
#endif

#define SETTINGS_MAX_SAVED 8

void settings_init(void);

/* Active (auto-connect) device. Returns false if none is set. */
bool settings_get_active(saved_device_t* out);

/* Set the active device and upsert it into the saved list. No-op write if it
 * already matches what's stored. */
void settings_set_active(const saved_device_t* dev);

/* Copy the saved devices into out[0..max). Returns the count. */
uint32_t settings_get_saved(saved_device_t* out, uint32_t max);

/* True if this address is in the saved list. If pin_out != NULL and found, the
 * saved PIN is copied there (>= 8 bytes). */
bool settings_is_saved(const uint8_t addr[6], char* pin_out);

/* Remove a device from the saved list; clears the active device if it matches. */
void settings_forget(const uint8_t addr[6]);

/* ---- radio source + the built-in LoRa node (M-Bus LoRa-1262) ---- */

typedef enum { MESH_SRC_BLE = 0, MESH_SRC_LORA = 1 } mesh_source_t;

#define MESH_LORA_CFG_VERSION 1

typedef struct {
    uint8_t  version;        /* MESH_LORA_CFG_VERSION; anything else = defaults */
    uint8_t  source;         /* mesh_source_t                                 */
    uint8_t  preset;         /* meshtastic ModemPreset id (lora_ota.h)        */
    uint8_t  hop_limit;      /* 1..7                                          */
    uint16_t slot;           /* US frequency slot, 0 = from the channel name  */
    uint8_t  tx_enabled;     /* 0 until the user turns transmit on            */
    int8_t   tx_power;       /* dBm, SX1262 max 22                            */
    char     channel[12];    /* primary channel name, "" = the preset name    */
    uint8_t  psk[32];
    uint8_t  psk_len;        /* 1 = default-key index (AQ== is {1})           */
    char     long_name[40];  /* "" = derived from the node number             */
    char     short_name[5];
    int8_t   pin_nss;        /* last GPIOs the probe found, -1 = unknown      */
    int8_t   pin_busy;
} mesh_lora_cfg_t;

/* The defaults: NYC Mesh MS48 (MediumSlow, slot 48 = 913.875 MHz, key AQ==,
 * hop limit 7), transmit off, Bluetooth as the source. */
void settings_lora_defaults(mesh_lora_cfg_t* out);
void settings_get_lora(mesh_lora_cfg_t* out);
void settings_set_lora(const mesh_lora_cfg_t* cfg);

#ifdef __cplusplus
}
#endif
