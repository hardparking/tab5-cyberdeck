/*
 * Tab5-Meshtastic v2 — persistent settings implementation.
 *
 * Ported to DECK//OS: keeps the same in-memory cache loaded at init and
 * written through on change, but stores through deck_hal's settings blobs
 * (hal_cfg_get_blob/hal_cfg_set_blob) instead of talking to NVS directly —
 * deck_hal is the only layer allowed to touch the board's storage. Two keys:
 * "mesh_saved" (the saved_device_t array, n = size/sizeof(saved_device_t))
 * and "mesh_active" (one saved_device_t; absent/erased means none). A size
 * mismatch on read is treated as absent rather than trusted partially.
 */

#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "deck_hal.h"

namespace {

const char* TAG = "settings";
const char* KEY_SAVED  = "mesh_saved";
const char* KEY_ACTIVE = "mesh_active";
const char* KEY_LORA   = "mesh_lora";

bool           s_inited    = false;
saved_device_t s_saved[SETTINGS_MAX_SAVED];
uint32_t       s_saved_n   = 0;
saved_device_t s_active;
bool           s_active_ok = false;
mesh_lora_cfg_t s_lora;

bool addr_eq(const uint8_t a[6], const uint8_t b[6]) { return memcmp(a, b, 6) == 0; }

void persist(void)
{
    hal_cfg_set_blob(KEY_SAVED, s_saved, s_saved_n * sizeof(saved_device_t));
    if (s_active_ok) hal_cfg_set_blob(KEY_ACTIVE, &s_active, sizeof(s_active));
    else             hal_cfg_set_blob(KEY_ACTIVE, NULL, 0);   /* erase */
}

}  // namespace

void settings_init(void)
{
    if (s_inited) return;
    s_inited = true;

    size_t len = 0;
    if (hal_cfg_get_blob(KEY_SAVED, NULL, &len) && len > 0) {
        if (len % sizeof(saved_device_t) == 0 && (len / sizeof(saved_device_t)) <= SETTINGS_MAX_SAVED) {
            size_t cap = len;
            if (hal_cfg_get_blob(KEY_SAVED, s_saved, &cap) && cap == len) {
                s_saved_n = (uint32_t)(len / sizeof(saved_device_t));
            }
        } else {
            ESP_LOGW(TAG, "mesh_saved size mismatch (%u bytes); ignoring", (unsigned)len);
        }
    }

    len = sizeof(s_active);
    if (hal_cfg_get_blob(KEY_ACTIVE, &s_active, &len) && len == sizeof(s_active)) {
        s_active_ok = true;
    } else {
        s_active_ok = false;
    }

    len = sizeof(s_lora);
    if (!(hal_cfg_get_blob(KEY_LORA, &s_lora, &len) && len == sizeof(s_lora) &&
          s_lora.version == MESH_LORA_CFG_VERSION)) {
        settings_lora_defaults(&s_lora);
    }

    ESP_LOGI(TAG, "loaded: %lu saved, active=%s",
             (unsigned long)s_saved_n, s_active_ok ? s_active.name : "(none)");
}

bool settings_get_active(saved_device_t* out)
{
    if (!s_active_ok) return false;
    *out = s_active;
    return true;
}

void settings_set_active(const saved_device_t* dev)
{
    if (s_active_ok && memcmp(&s_active, dev, sizeof(*dev)) == 0) return;  /* unchanged */

    s_active    = *dev;
    s_active_ok = true;

    /* upsert into the saved list */
    for (uint32_t i = 0; i < s_saved_n; i++) {
        if (addr_eq(s_saved[i].addr, dev->addr)) { s_saved[i] = *dev; persist(); return; }
    }
    if (s_saved_n < SETTINGS_MAX_SAVED) s_saved[s_saved_n++] = *dev;
    persist();
}

uint32_t settings_get_saved(saved_device_t* out, uint32_t max)
{
    uint32_t n = s_saved_n < max ? s_saved_n : max;
    memcpy(out, s_saved, n * sizeof(saved_device_t));
    return n;
}

bool settings_is_saved(const uint8_t addr[6], char* pin_out)
{
    for (uint32_t i = 0; i < s_saved_n; i++) {
        if (addr_eq(s_saved[i].addr, addr)) {
            if (pin_out) strcpy(pin_out, s_saved[i].pin);
            return true;
        }
    }
    return false;
}

void settings_forget(const uint8_t addr[6])
{
    for (uint32_t i = 0; i < s_saved_n; i++) {
        if (addr_eq(s_saved[i].addr, addr)) {
            for (uint32_t j = i; j + 1 < s_saved_n; j++) s_saved[j] = s_saved[j + 1];
            s_saved_n--;
            break;
        }
    }
    if (s_active_ok && addr_eq(s_active.addr, addr)) s_active_ok = false;
    persist();
}

void settings_lora_defaults(mesh_lora_cfg_t* out)
{
    memset(out, 0, sizeof(*out));
    out->version    = MESH_LORA_CFG_VERSION;
    out->source     = MESH_SRC_BLE;
    out->preset     = 3;   /* MEDIUM_SLOW */
    out->hop_limit  = 7;
    out->slot       = 48;
    out->tx_enabled = 0;
    out->tx_power   = 22;
    out->psk[0]     = 1;   /* AQ== */
    out->psk_len    = 1;
    out->pin_nss    = -1;
    out->pin_busy   = -1;
}

void settings_get_lora(mesh_lora_cfg_t* out)
{
    if (!s_inited) settings_init();
    *out = s_lora;
}

void settings_set_lora(const mesh_lora_cfg_t* cfg)
{
    if (!s_inited) settings_init();
    if (memcmp(&s_lora, cfg, sizeof(s_lora)) == 0) return;
    s_lora         = *cfg;
    s_lora.version = MESH_LORA_CFG_VERSION;
    hal_cfg_set_blob(KEY_LORA, &s_lora, sizeof(s_lora));
}
