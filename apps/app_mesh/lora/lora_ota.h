/*
 * lora_ota: the Meshtastic over-the-air format, for the built-in LoRa radio
 * (M5Stack Module13.2 LoRa-1262 on the M-Bus).
 *
 * Pure C, no FreeRTOS/ESP-IDF/LVGL: radio presets and US frequency slots,
 * the 16-byte packet header, channel PSK expansion and hash, and the AES-CTR
 * payload cipher (mbedTLS). Compiled into the simulator's mesh_ota_test too.
 *
 * Every rule here is taken from meshtastic/firmware (develop, 2026-12):
 *   presets           src/mesh/MeshRadio.h modemPresetToParams()
 *   preset names      src/DisplayFormatters.cpp getModemPresetDisplayName()
 *   slots, frequency  src/mesh/RadioInterface.cpp (US: 902-928 MHz, no padding)
 *   header, flags     src/mesh/RadioInterface.h PacketHeader, PACKET_FLAGS_*
 *   PSK, channel hash src/mesh/Channels.cpp / Channels.h defaultpsk
 *   nonce, cipher     src/mesh/CryptoEngine.cpp initNonce(), encryptAESCtr()
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- radio presets (values are meshtastic_Config_LoRaConfig_ModemPreset) ---- */

typedef struct {
    uint8_t     id;      /* protobuf enum value                       */
    const char *name;    /* display name, also the default channel name */
    float       bw_khz;
    uint8_t     sf;
    uint8_t     cr;      /* 5..8 = 4/5..4/8                            */
} lora_preset_t;

/* The presets Meshtastic allows in the US (PROFILE_STD), in menu order. */
const lora_preset_t *lora_preset_at(int index);   /* NULL past the end */
int                  lora_preset_count(void);
const lora_preset_t *lora_preset_by_id(uint8_t id); /* NULL if unknown */

#define LORA_PRESET_LONG_FAST   0
#define LORA_PRESET_MEDIUM_SLOW 3

/* Meshtastic's LoRa sync word and preamble (RadioLibInterface.h, RadioInterface.h). */
#define LORA_SYNC_WORD      0x2B
#define LORA_PREAMBLE_LEN   16
#define LORA_MAX_FRAME      255

/* ---- US frequency slots (1-based, like Meshtastic's channel_num) ---- */

uint32_t lora_us_slot_count(const lora_preset_t *p);
/* The slot a blank/0 channel_num resolves to: djb2(channel name) % count + 1.
 * An empty name means the preset name, as on a stock node. */
uint32_t lora_us_default_slot(const lora_preset_t *p, const char *channel_name);
/* Centre frequency in MHz for a 1-based slot. */
double   lora_us_freq_mhz(const lora_preset_t *p, uint32_t slot);

/* ---- channel key and hash ---- */

#define LORA_KEY_MAX 32

/* Expand a channel PSK as stored in a Channel (0, 1, 16 or 32 bytes; 1 byte is
 * an index into the default key). out_len = 0 means no encryption. Returns
 * false if psk_len is not something Meshtastic accepts. */
bool    lora_expand_psk(const uint8_t *psk, size_t psk_len, uint8_t out[LORA_KEY_MAX], size_t *out_len);

/* xor(name) ^ xor(expanded key). name must already be the effective name (the
 * preset name when the channel's own name is blank). */
uint8_t lora_channel_hash(const char *name, const uint8_t *key, size_t key_len);

/* Standard base64 decode (Meshtastic shows PSKs as base64, e.g. "AQ=="). Returns
 * the decoded length, or -1 on bad input / overflow. */
int     lora_base64_decode(const char *in, uint8_t *out, size_t cap);
/* Encode into out (NUL-terminated). Returns length, or -1 if cap is too small. */
int     lora_base64_encode(const uint8_t *in, size_t len, char *out, size_t cap);

/* ---- packet header ---- */

#define LORA_HDR_LEN        16
#define LORA_BROADCAST      0xFFFFFFFFu
#define LORA_FLAG_HOP_LIMIT 0x07
#define LORA_FLAG_WANT_ACK  0x08
#define LORA_FLAG_VIA_MQTT  0x10
#define LORA_FLAG_HOP_START 0xE0
#define LORA_HOP_START_SHIFT 5

typedef struct {
    uint32_t to;
    uint32_t from;
    uint32_t id;
    uint8_t  flags;
    uint8_t  channel;    /* channel hash */
    uint8_t  next_hop;
    uint8_t  relay_node;
} lora_hdr_t;

bool lora_hdr_parse(const uint8_t *buf, size_t len, lora_hdr_t *out);
void lora_hdr_write(const lora_hdr_t *h, uint8_t out[LORA_HDR_LEN]);

static inline int lora_hdr_hop_limit(const lora_hdr_t *h) { return h->flags & LORA_FLAG_HOP_LIMIT; }
static inline int lora_hdr_hop_start(const lora_hdr_t *h) { return (h->flags & LORA_FLAG_HOP_START) >> LORA_HOP_START_SHIFT; }

/* ---- payload cipher ---- */

/* AES-CTR in place (encrypt == decrypt), nonce = id | 0 | from | counter.
 * key_len 16 or 32; 0 leaves the bytes alone (an unencrypted channel). Returns
 * false on a bad key length or a crypto failure. */
bool lora_crypt(const uint8_t *key, size_t key_len, uint32_t from, uint32_t id, uint8_t *bytes, size_t len);

#ifdef __cplusplus
}
#endif
