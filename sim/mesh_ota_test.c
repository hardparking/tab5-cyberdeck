/*
 * Unit tests for apps/app_mesh/lora/lora_ota.c: the Meshtastic over-the-air
 * rules the built-in LoRa radio depends on. Expected values come from outside
 * this code: channel hash 0x18 is what the Fire heard on NYC MS48
 * (2026-12-12, "ch 18"), slot 20 / 906.875 MHz is stock LongFast in the US,
 * LongTurbo's default slot 14 is nyme.sh's "LT14", and the AES-CTR vector
 * was produced with `openssl enc -aes-128-ctr`.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "lora_ota.h"

static int fails = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            fails++;                                                   \
        }                                                              \
    } while (0)

static const uint8_t DEFAULT_PSK[16] = {0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
                                        0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01};

static void test_presets_and_slots(void)
{
    const lora_preset_t *ms = lora_preset_by_id(LORA_PRESET_MEDIUM_SLOW);
    const lora_preset_t *lf = lora_preset_by_id(LORA_PRESET_LONG_FAST);
    const lora_preset_t *lt = lora_preset_by_id(9);
    CHECK(ms && strcmp(ms->name, "MediumSlow") == 0 && ms->sf == 10 && ms->cr == 5 && ms->bw_khz == 250.0f);
    CHECK(lf && strcmp(lf->name, "LongFast") == 0 && lf->sf == 11);
    CHECK(lt && strcmp(lt->name, "LongTurbo") == 0 && lt->bw_khz == 500.0f && lt->cr == 8);
    CHECK(lora_preset_by_id(2) == NULL); /* VERY_LONG_SLOW: deprecated, not offered */
    CHECK(lora_preset_count() == 9);

    CHECK(lora_us_slot_count(ms) == 104);
    CHECK(lora_us_slot_count(lt) == 52);
    CHECK(fabs(lora_us_freq_mhz(ms, 48) - 913.875) < 1e-9);   /* NYC MS48 */
    CHECK(lora_us_default_slot(lf, "") == 20);
    CHECK(fabs(lora_us_freq_mhz(lf, 20) - 906.875) < 1e-9);   /* stock LongFast */
    CHECK(lora_us_default_slot(lt, NULL) == 14);              /* nyme.sh LT14 */
    CHECK(lora_us_default_slot(ms, "MediumSlow") == lora_us_default_slot(ms, ""));
}

static void test_keys_and_hash(void)
{
    uint8_t key[LORA_KEY_MAX];
    size_t  n;
    const uint8_t one = 1, two = 2, zero = 0;
    CHECK(lora_expand_psk(&one, 1, key, &n) && n == 16 && memcmp(key, DEFAULT_PSK, 16) == 0);
    CHECK(lora_expand_psk(&two, 1, key, &n) && n == 16 && key[15] == 0x02 && memcmp(key, DEFAULT_PSK, 15) == 0);
    CHECK(lora_expand_psk(&zero, 1, key, &n) && n == 0);
    CHECK(lora_expand_psk(NULL, 0, key, &n) && n == 0);
    uint8_t k32[32];
    for (int i = 0; i < 32; i++) k32[i] = (uint8_t)i;
    CHECK(lora_expand_psk(k32, 32, key, &n) && n == 32 && memcmp(key, k32, 32) == 0);
    CHECK(lora_expand_psk(k32, 5, key, &n) && n == 16 && key[4] == 4 && key[5] == 0); /* zero-padded */

    lora_expand_psk(&one, 1, key, &n);
    CHECK(lora_channel_hash("MediumSlow", key, n) == 0x18);
    CHECK(lora_channel_hash("LongFast", key, n) == 0x08);
}

static void test_base64(void)
{
    uint8_t out[40];
    char    s[64];
    CHECK(lora_base64_decode("AQ==", out, sizeof(out)) == 1 && out[0] == 1);
    CHECK(lora_base64_decode("", out, sizeof(out)) == 0);
    CHECK(lora_base64_decode("A!==", out, sizeof(out)) == -1);
    CHECK(lora_base64_encode(DEFAULT_PSK, 1, s, sizeof(s)) == 4 && strcmp(s, "1A==") == 0);
    uint8_t k[32];
    for (int i = 0; i < 32; i++) k[i] = (uint8_t)(i * 7 + 3);
    CHECK(lora_base64_encode(k, 32, s, sizeof(s)) == 44);
    CHECK(lora_base64_decode(s, out, sizeof(out)) == 32 && memcmp(out, k, 32) == 0);
    CHECK(lora_base64_encode(k, 32, s, 10) == -1);
}

static void test_header(void)
{
    const uint8_t wire[16] = {0xff, 0xff, 0xff, 0xff, 0xe1, 0xf8, 0x5e, 0x36,
                              0x47, 0xe6, 0x4a, 0xee, 0x65, 0x18, 0x00, 0xe1};
    lora_hdr_t h;
    CHECK(!lora_hdr_parse(wire, 15, &h));
    CHECK(lora_hdr_parse(wire, 16, &h));
    CHECK(h.to == LORA_BROADCAST && h.from == 0x365ef8e1 && h.id == 0xee4ae647);
    CHECK(h.channel == 0x18 && h.relay_node == 0xe1);
    CHECK(lora_hdr_hop_limit(&h) == 5 && lora_hdr_hop_start(&h) == 3); /* 0x65 = 011 0 0 101 */
    uint8_t back[16];
    lora_hdr_write(&h, back);
    CHECK(memcmp(back, wire, 16) == 0);
}

static void test_cipher(void)
{
    const char    *pt  = "hello mesh, this is a longer test string spanning blocks";
    const uint8_t  ct[] = {0xcb, 0xc6, 0x57, 0xfd, 0xe9, 0x54, 0x04, 0x5b, 0xda, 0xbc, 0xbc, 0x22, 0x23, 0xa2,
                           0x9a, 0xf9, 0xda, 0x69, 0xff, 0xc5, 0xd9, 0x66, 0x03, 0xd7, 0x4c, 0x0e, 0xdb, 0x66,
                           0x71, 0x72, 0x75, 0xad, 0x1a, 0x6f, 0x72, 0x5e, 0x1f, 0xd7, 0xd9, 0xca, 0xa2, 0x82,
                           0x12, 0x61, 0x58, 0x6d, 0x48, 0x5d, 0x80, 0xa1, 0x42, 0xc0, 0x99, 0x6b, 0x73, 0xe1};
    size_t   n = strlen(pt);
    uint8_t  buf[64];
    CHECK(n == sizeof(ct));
    memcpy(buf, pt, n);
    CHECK(lora_crypt(DEFAULT_PSK, 16, 0xdeadbeef, 0x12345678, buf, n));
    CHECK(memcmp(buf, ct, n) == 0);
    CHECK(lora_crypt(DEFAULT_PSK, 16, 0xdeadbeef, 0x12345678, buf, n)); /* CTR: same op decrypts */
    CHECK(memcmp(buf, pt, n) == 0);
    CHECK(!lora_crypt(DEFAULT_PSK, 15, 1, 1, buf, n));
    memcpy(buf, pt, n);
    CHECK(lora_crypt(DEFAULT_PSK, 0, 1, 1, buf, n) && memcmp(buf, pt, n) == 0); /* no key = plaintext */
}

int main(void)
{
    test_presets_and_slots();
    test_keys_and_hash();
    test_base64();
    test_header();
    test_cipher();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("mesh_ota_test: all passed\n");
    return 0;
}
