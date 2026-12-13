/*
 * lora_ota — see lora_ota.h. Pure C; the only dependency is mbedTLS's AES.
 */
#include "lora_ota.h"

#include <math.h>
#include <string.h>

#include "mbedtls/aes.h"

/* ---- presets ---- */

static const lora_preset_t k_presets[] = {
    {0, "LongFast", 250.0f, 11, 5},
    {9, "LongTurbo", 500.0f, 11, 8},
    {7, "LongMod", 125.0f, 11, 8},
    {1, "LongSlow", 125.0f, 12, 8},
    {3, "MediumSlow", 250.0f, 10, 5},
    {4, "MediumFast", 250.0f, 9, 5},
    {5, "ShortSlow", 250.0f, 8, 5},
    {6, "ShortFast", 250.0f, 7, 5},
    {8, "ShortTurbo", 500.0f, 7, 5},
};
#define N_PRESETS ((int)(sizeof(k_presets) / sizeof(k_presets[0])))

const lora_preset_t *lora_preset_at(int index)
{
    return (index >= 0 && index < N_PRESETS) ? &k_presets[index] : NULL;
}

int lora_preset_count(void) { return N_PRESETS; }

const lora_preset_t *lora_preset_by_id(uint8_t id)
{
    for (int i = 0; i < N_PRESETS; i++)
        if (k_presets[i].id == id) return &k_presets[i];
    return NULL;
}

/* ---- US slots ---- */

#define US_START_MHZ 902.0
#define US_END_MHZ   928.0

uint32_t lora_us_slot_count(const lora_preset_t *p)
{
    if (!p) return 0;
    /* RadioInterface::frequencySlotCount with spacing = padding = 0 */
    return (uint32_t)lround((US_END_MHZ - US_START_MHZ) / (p->bw_khz / 1000.0));
}

static uint32_t djb2(const char *s)
{
    uint32_t h = 5381;
    for (; *s; s++) h = ((h << 5) + h) + (unsigned char)*s;
    return h;
}

uint32_t lora_us_default_slot(const lora_preset_t *p, const char *channel_name)
{
    uint32_t n = lora_us_slot_count(p);
    if (!n) return 1;
    const char *name = (channel_name && channel_name[0]) ? channel_name : p->name;
    return djb2(name) % n + 1;
}

double lora_us_freq_mhz(const lora_preset_t *p, uint32_t slot)
{
    if (!p || slot == 0) return 0;
    double bw_mhz = p->bw_khz / 1000.0;
    return US_START_MHZ + bw_mhz / 2.0 + (double)(slot - 1) * bw_mhz;
}

/* ---- keys ---- */

static const uint8_t k_default_psk[16] = {0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
                                          0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01};

bool lora_expand_psk(const uint8_t *psk, size_t psk_len, uint8_t out[LORA_KEY_MAX], size_t *out_len)
{
    memset(out, 0, LORA_KEY_MAX);
    *out_len = 0;
    if (psk_len == 0) return true; /* no encryption */
    if (psk_len == 1) {
        if (psk[0] == 0) return true; /* index 0 = encryption off */
        memcpy(out, k_default_psk, sizeof(k_default_psk));
        out[15] = (uint8_t)(out[15] + psk[0] - 1);
        *out_len = 16;
        return true;
    }
    if (psk_len > LORA_KEY_MAX) return false;
    /* Channels.cpp pads a short key with zeros up to 16 or 32 */
    memcpy(out, psk, psk_len);
    *out_len = psk_len <= 16 ? 16 : 32;
    return true;
}

static uint8_t xor_bytes(const uint8_t *p, size_t n)
{
    uint8_t h = 0;
    for (size_t i = 0; i < n; i++) h ^= p[i];
    return h;
}

uint8_t lora_channel_hash(const char *name, const uint8_t *key, size_t key_len)
{
    return xor_bytes((const uint8_t *)name, strlen(name)) ^ xor_bytes(key, key_len);
}

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

int lora_base64_decode(const char *in, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; *in; in++) {
        char c = *in;
        if (c == '=' ) break;
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        int v = b64_val(c);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)n;
}

int lora_base64_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2) / 3) * 4 + 1;
    if (cap < need) return -1;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 63] : '=';
    }
    out[o] = 0;
    return (int)o;
}

/* ---- header (little-endian on the wire) ---- */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void     wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

bool lora_hdr_parse(const uint8_t *buf, size_t len, lora_hdr_t *out)
{
    if (len < LORA_HDR_LEN) return false;
    out->to         = rd32(buf);
    out->from       = rd32(buf + 4);
    out->id         = rd32(buf + 8);
    out->flags      = buf[12];
    out->channel    = buf[13];
    out->next_hop   = buf[14];
    out->relay_node = buf[15];
    return true;
}

void lora_hdr_write(const lora_hdr_t *h, uint8_t out[LORA_HDR_LEN])
{
    wr32(out, h->to);
    wr32(out + 4, h->from);
    wr32(out + 8, h->id);
    out[12] = h->flags;
    out[13] = h->channel;
    out[14] = h->next_hop;
    out[15] = h->relay_node;
}

/* ---- cipher ---- */

bool lora_crypt(const uint8_t *key, size_t key_len, uint32_t from, uint32_t id, uint8_t *bytes, size_t len)
{
    if (key_len == 0) return true;
    if (key_len != 16 && key_len != 32) return false;

    /* CryptoEngine::initNonce: packetId (LE u32) | extraNonce (0) | fromNode (LE u32) | counter.
     * Meshtastic's CTR counts in the last 4 bytes (setCounterSize(4)); mbedTLS
     * counts across all 16, which is identical for any frame under 2^32 blocks. */
    uint8_t nonce[16] = {0};
    wr32(nonce, id);
    wr32(nonce + 8, from);
    uint8_t stream[16] = {0};
    size_t  off = 0;

    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    bool ok = mbedtls_aes_setkey_enc(&ctx, key, (unsigned)(key_len * 8)) == 0 &&
              mbedtls_aes_crypt_ctr(&ctx, len, &off, nonce, stream, bytes, bytes) == 0;
    mbedtls_aes_free(&ctx);
    return ok;
}
