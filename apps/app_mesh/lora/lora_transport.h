/*
 * lora_transport: the deck as its own Meshtastic node, over the built-in
 * LoRa-1262 (lora_radio). The BLE transport's counterpart: it PUBLISHES into
 * app_state (identity, connection chip, nodes, messages, positions, metrics)
 * and never touches LVGL.
 *
 * Scope: one primary channel (preset + slot + name + PSK from settings),
 * receive everything on it, send broadcast text, announce our NodeInfo, ask
 * nodes that have not said their name for it (lora_names, sparingly). Role
 * CLIENT_MUTE: it never relays anyone else's packets. No PKI, so direct
 * messages from current firmware (encrypted to a public key) are not readable.
 * Transmit stays off until the user turns it on (antenna first).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lora_radio.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lora_status_t radio;
    uint32_t my_num;
    char     channel[16];      /* effective channel name                   */
    char     preset[16];       /* preset display name                      */
    uint32_t slot;             /* effective slot                           */
    uint8_t  hash;             /* channel hash we accept                   */
    bool     tx_enabled;
    uint32_t decoded;          /* frames on our channel that decrypted     */
    uint32_t other_channel;    /* frames carrying another channel hash     */
    uint32_t undecodable;      /* our hash, but the bytes did not decode   */
    uint32_t duplicates;       /* rebroadcasts of frames already seen      */
    uint32_t sent_text;
    uint32_t sent_nodeinfo;
    uint32_t sent_asks;        /* NodeInfo sent to one node to get its name */
} lora_transport_info_t;

/* Load settings, power the module and start listening. Idempotent. */
void lora_transport_start(void);
/* Power the module down; keeps app_state as is. */
void lora_transport_stop(void);
/* Settings changed (channel, preset, names, transmit...): apply them. */
void lora_transport_apply(void);

/* Ready and allowed to transmit. */
bool lora_transport_can_send(void);
/* Broadcast text on the primary channel and echo it into the log. */
bool lora_transport_send_text(const char* text);

/* This node's number (from the eFuse MAC, as Meshtastic derives it). */
uint32_t lora_transport_node_num(void);

void lora_transport_info(lora_transport_info_t* out);

#ifdef __cplusplus
}
#endif
