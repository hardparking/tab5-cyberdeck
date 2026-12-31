/*
 * lora_transport — see lora_transport.h.
 *
 * Threads: a long-lived "lora_node" task owns start/stop/retune and a 1 s
 * housekeeping tick (connection chip, NodeInfo beacons, asking for and saving
 * names, remembering the probed pins). Frames arrive on the radio's own task through on_rx(). Text
 * is sent from the LVGL task. One mutex guards the channel/identity state and
 * the counters; nothing slow happens under it.
 */
#include "lora_transport.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "deck_attr.h"
#include "deck_hal.h"

#include "app_state.h"
#include "lora_names.h"
#include "lora_ota.h"
#include "mesh_proto.h"
#include "settings.h"

namespace {

const char *TAG = "lora_node";

constexpr int64_t NODEINFO_FIRST_US = 15LL * 1000000;        /* after the radio is up      */
constexpr int64_t NODEINFO_EVERY_US = 19LL * 3600 * 1000000; /* what nyme.sh asks for (stock: 3 h) */
constexpr int64_t NAMES_SAVE_US     = 5LL * 60 * 1000000;    /* batch new names, spare flash */
constexpr int     SEEN_N            = 128;

struct Seen {
    uint32_t from, id;
};

SemaphoreHandle_t s_mtx  = nullptr;
TaskHandle_t      s_task = nullptr;

/* requests to the node task */
volatile bool s_want    = false;
volatile bool s_reapply = false;

/* channel + identity (under s_mtx) */
mesh_lora_cfg_t      s_cfg;
const lora_preset_t *s_preset = nullptr;
uint8_t              s_key[LORA_KEY_MAX];
size_t               s_key_len = 0;
uint8_t              s_hash    = 0;
uint32_t             s_slot    = 0;
double               s_freq    = 0;
char                 s_chan[16];
char                 s_long[40];
char                 s_short[5];
uint32_t             s_my      = 0;
bool                 s_running = false;
int64_t              s_next_nodeinfo = 0;

Seen     s_seen[SEEN_N];
uint32_t s_seen_pos = 0;

/* names (under s_mtx; s_names_copy belongs to the node task) */
DECK_PSRAM_BSS lora_names_t s_names;
DECK_PSRAM_BSS lora_names_t s_names_copy;
DECK_PSRAM_BSS lora_ask_t   s_ask;
int64_t                     s_names_save_at = 0; /* 0 = nothing to save */

lora_transport_info_t s_info; /* counters only; the rest is filled on read */

inline void lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
inline void unlock() { xSemaphoreGive(s_mtx); }

uint32_t derive_node_num(void)
{
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    /* NodeDB.cpp: (mac[2] << 24) | (mac[3] << 16) | (mac[4] << 8) | mac[5] */
    uint32_t n = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5];
    if (n < 4 || n == LORA_BROADCAST) n ^= 0x5A5A0000u; /* reserved numbers */
    return n;
}

/* Rebuild the derived channel state from s_cfg. Caller holds the lock. */
void derive_locked(void)
{
    s_preset = lora_preset_by_id(s_cfg.preset);
    if (!s_preset) s_preset = lora_preset_by_id(LORA_PRESET_MEDIUM_SLOW);

    snprintf(s_chan, sizeof(s_chan), "%s", s_cfg.channel[0] ? s_cfg.channel : s_preset->name);
    uint32_t n = lora_us_slot_count(s_preset);
    s_slot     = (s_cfg.slot > 0 && s_cfg.slot <= n) ? s_cfg.slot : lora_us_default_slot(s_preset, s_cfg.channel);
    s_freq     = lora_us_freq_mhz(s_preset, s_slot);

    if (!lora_expand_psk(s_cfg.psk, s_cfg.psk_len, s_key, &s_key_len)) {
        ESP_LOGW(TAG, "bad PSK length %u; using the default key", s_cfg.psk_len);
        const uint8_t one = 1;
        lora_expand_psk(&one, 1, s_key, &s_key_len);
    }
    s_hash = lora_channel_hash(s_chan, s_key, s_key_len);

    char tail[5];
    snprintf(tail, sizeof(tail), "%04lx", (unsigned long)(s_my & 0xFFFF));
    if (s_cfg.long_name[0]) snprintf(s_long, sizeof(s_long), "%s", s_cfg.long_name);
    else snprintf(s_long, sizeof(s_long), "DECK//OS %s", tail);
    if (s_cfg.short_name[0]) snprintf(s_short, sizeof(s_short), "%s", s_cfg.short_name);
    else snprintf(s_short, sizeof(s_short), "%s", tail);
}

lora_cfg_t radio_cfg_locked(void)
{
    lora_cfg_t r;
    r.freq_mhz  = s_freq;
    r.bw_khz    = s_preset->bw_khz;
    r.sf        = s_preset->sf;
    r.cr        = s_preset->cr;
    r.power_dbm = s_cfg.tx_power;
    r.hint_nss  = s_cfg.pin_nss;
    r.hint_busy = s_cfg.pin_busy;
    return r;
}

bool seen_before_locked(uint32_t from, uint32_t id)
{
    for (const Seen &s : s_seen)
        if (s.from == from && s.id == id) return true;
    s_seen[s_seen_pos] = {from, id};
    s_seen_pos         = (s_seen_pos + 1) % SEEN_N;
    return false;
}

/* ---- names on storage (node task) ---- */

bool names_path(char *out, size_t n)
{
    const char *root = hal_storage_root();
    if (!root) return false;
    snprintf(out, n, "%s/mesh_names.dat", root);
    return true;
}

/* Before the radio starts, so on_rx() is not running yet. */
void names_load(void)
{
    char path[96];
    if (s_names.n || !names_path(path, sizeof(path))) return;
    lora_names_load(&s_names_copy, path);
    lock();
    s_names = s_names_copy;
    unlock();
    ESP_LOGI(TAG, "%lu node names remembered", (unsigned long)s_names_copy.n);
}

void names_save(void)
{
    lock();
    bool dirty      = s_names_save_at != 0;
    s_names_save_at = 0;
    if (dirty) s_names_copy = s_names;
    unlock();
    char path[96];
    if (dirty && names_path(path, sizeof(path)) && !lora_names_save(&s_names_copy, path))
        ESP_LOGW(TAG, "could not save node names to %s", path);
}

/* ---- receive (radio task) ---- */

void on_rx(const uint8_t *frame, size_t len, float rssi, float snr)
{
    lora_hdr_t h;
    if (!lora_hdr_parse(frame, len, &h)) return;

    lock();
    uint32_t my = s_my;
    if (h.from == my || h.from == 0) { unlock(); return; }
    if (seen_before_locked(h.from, h.id)) {
        s_info.duplicates++;
        unlock();
        return;
    }
    bool    ours = (h.channel == s_hash);
    uint8_t key[LORA_KEY_MAX];
    size_t  key_len = s_key_len;
    memcpy(key, s_key, sizeof(key));
    if (!ours) s_info.other_channel++;
    unlock();

    int  hs         = lora_hdr_hop_start(&h);
    int  hl         = lora_hdr_hop_limit(&h);
    bool hops_valid = hs != 0 && hs >= hl;
    int  hops       = hops_valid ? hs - hl : 0;
    int64_t now     = esp_timer_get_time();
    (void)rssi;

    bool named = false, readable = false;
    if (ours) {
        uint8_t payload[LORA_MAX_FRAME];
        size_t  n = len - LORA_HDR_LEN;
        memcpy(payload, frame + LORA_HDR_LEN, n);
        mesh_event_t ev;
        int          port = 0;
        bool decoded = lora_crypt(key, key_len, h.from, h.id, payload, n) &&
                       mesh_decode_data(payload, n, h.from, &ev, &port);
        lock();
        if (decoded) s_info.decoded++;
        else s_info.undecodable++;
        unlock();

        readable = decoded;
        if (decoded) {
            ESP_LOGI(TAG, "!%08lx -> %s port %d hops %d snr %.1f", (unsigned long)h.from,
                     h.to == LORA_BROADCAST ? "all" : "one", port, hops_valid ? hops : -1, snr);
            switch (ev.kind) {
            case MESH_EV_NODE_INFO:
                app_state_upsert_node(h.from, ev.u.node.long_name, ev.u.node.short_name, snr, hops, hops_valid, true,
                                      now);
                named = true;
                lock();
                if (lora_names_put(&s_names, h.from, ev.u.node.long_name, ev.u.node.short_name) && !s_names_save_at)
                    s_names_save_at = now + NAMES_SAVE_US;
                lora_ask_named(&s_ask, h.from);
                unlock();
                break;
            case MESH_EV_TEXT:
                if (h.to == LORA_BROADCAST) {
                    app_state_add_message(h.from, ev.u.text.text, false, now);
                } else if (h.to == my) {
                    char dm[sizeof(ev.u.text.text) + 8];
                    snprintf(dm, sizeof(dm), "[DM] %s", ev.u.text.text);
                    app_state_add_message(h.from, dm, false, now);
                }
                break;
            case MESH_EV_POSITION:
                if (ev.u.position.pos.has_loc) app_state_set_node_position(h.from, &ev.u.position.pos, now);
                break;
            case MESH_EV_TELEMETRY:
                app_state_set_node_metrics(h.from, &ev.u.telemetry.metrics, now);
                break;
            default:
                break;
            }
        }
    }
    /* Every sender we hear is a node in range of the mesh, whatever channel. */
    if (named) return;
    lora_name_t known = {};
    lock();
    if (const lora_name_t *e = lora_names_get(&s_names, h.from)) known = *e;
    /* Only ask nodes that can read us, and not ones bridged in over MQTT. */
    else if (readable && !(h.flags & LORA_FLAG_VIA_MQTT))
        lora_ask_heard(&s_ask, h.from, hops_valid ? hops : 7, now);
    unlock();
    app_state_upsert_node(h.from, known.long_name, known.short_name, snr, hops, hops_valid, known.num != 0, now);
}

/* ---- transmit ---- */

bool send_data_locked(const uint8_t *data, size_t n, uint32_t to = LORA_BROADCAST, uint8_t max_hops = 7)
{
    uint8_t frame[LORA_MAX_FRAME];
    if (n == 0 || n > sizeof(frame) - LORA_HDR_LEN) return false;
    uint32_t id;
    do id = esp_random(); while (id == 0);

    uint8_t    hop = s_cfg.hop_limit >= 1 && s_cfg.hop_limit <= 7 ? s_cfg.hop_limit : 3;
    lora_hdr_t h   = {};
    if (hop > max_hops) hop = max_hops;
    h.to           = to;
    h.from         = s_my;
    h.id           = id;
    h.flags        = (uint8_t)(hop | (hop << LORA_HOP_START_SHIFT));
    h.channel      = s_hash;
    h.next_hop     = 0;
    h.relay_node   = (uint8_t)(s_my & 0xFF);
    lora_hdr_write(&h, frame);
    memcpy(frame + LORA_HDR_LEN, data, n);
    if (!lora_crypt(s_key, s_key_len, s_my, id, frame + LORA_HDR_LEN, n)) return false;
    seen_before_locked(s_my, id);
    return lora_radio_send(frame, LORA_HDR_LEN + n);
}

bool can_send_locked(void)
{
    if (!s_running || !s_cfg.tx_enabled) return false;
    lora_status_t st;
    lora_radio_status(&st);
    return st.state == LORA_ST_READY;
}

void send_nodeinfo_locked(void)
{
    uint8_t data[LORA_MAX_FRAME];
    size_t  n = mesh_encode_data_user(s_my, s_long, s_short, false, data, sizeof(data) - LORA_HDR_LEN);
    if (n && send_data_locked(data, n)) {
        s_info.sent_nodeinfo++;
        ESP_LOGI(TAG, "NodeInfo sent: %s (%s)", s_long, s_short);
    }
}

/* Ask one unnamed node for its name, as stock firmware does: send it our
 * NodeInfo with want_response. lora_names decides who and how rarely. */
void ask_name_locked(int64_t now)
{
    int      hops = 0;
    uint32_t to   = lora_ask_next(&s_ask, now, &hops);
    if (!to) return;
    uint8_t data[LORA_MAX_FRAME];
    size_t  n = mesh_encode_data_user(s_my, s_long, s_short, true, data, sizeof(data) - LORA_HDR_LEN);
    /* one hop to spare, no more: relays repeat every hop we allow */
    if (n && send_data_locked(data, n, to, (uint8_t)(hops + 1))) {
        s_info.sent_asks++;
        ESP_LOGI(TAG, "asked !%08lx for its name (%d hops)", (unsigned long)to, hops);
    }
    lora_ask_sent(&s_ask, to, now);
}

/* ---- the node task ---- */

void publish_conn(const lora_status_t &st)
{
    char stage[24];
    switch (st.state) {
    case LORA_ST_READY:
        snprintf(stage, sizeof(stage), "LORA %.3f", st.freq_mhz);
        app_state_set_conn(CONN_READY, stage);
        break;
    case LORA_ST_POWERING: app_state_set_conn(CONN_CONNECTING, "LORA POWER-UP"); break;
    case LORA_ST_PROBING: app_state_set_conn(CONN_CONNECTING, "LORA PROBE"); break;
    case LORA_ST_NO_MODULE: app_state_set_conn(CONN_ERROR, "NO LORA MODULE"); break;
    case LORA_ST_FAULT: app_state_set_conn(CONN_ERROR, "LORA FAULT"); break;
    default: app_state_set_conn(CONN_DISCONNECTED, "LORA OFF"); break;
    }
}

void tick(void)
{
    lora_status_t st;
    lora_radio_status(&st);
    publish_conn(st);

    lock();
    /* remember where the probe found the radio, so the next start tries it first */
    if (st.pin_nss >= 0 && (st.pin_nss != s_cfg.pin_nss || st.pin_busy != s_cfg.pin_busy)) {
        s_cfg.pin_nss  = st.pin_nss;
        s_cfg.pin_busy = st.pin_busy;
        mesh_lora_cfg_t copy = s_cfg;
        unlock();
        mesh_lora_cfg_t saved;
        settings_get_lora(&saved);
        saved.pin_nss  = copy.pin_nss;
        saved.pin_busy = copy.pin_busy;
        settings_set_lora(&saved);
        lock();
    }
    int64_t now = esp_timer_get_time();
    if (st.state == LORA_ST_READY && s_cfg.tx_enabled && s_next_nodeinfo && now >= s_next_nodeinfo) {
        send_nodeinfo_locked();
        s_next_nodeinfo = now + NODEINFO_EVERY_US;
    } else if (st.state == LORA_ST_READY && s_cfg.tx_enabled) {
        ask_name_locked(now);
    }
    bool save = s_names_save_at && now >= s_names_save_at;
    unlock();
    if (save) names_save();
}

void node_task(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));

        if (s_reapply) {
            s_reapply = false;
            lock();
            bool was_tx = s_cfg.tx_enabled;
            settings_get_lora(&s_cfg);
            derive_locked();
            lora_cfg_t rc = radio_cfg_locked();
            if (s_cfg.tx_enabled && (!was_tx || s_next_nodeinfo == 0))
                s_next_nodeinfo = esp_timer_get_time() + 3000000; /* announce soon after enabling */
            bool running = s_running;
            unlock();
            app_state_set_myinfo(s_my, s_long, s_short);
            if (running) lora_radio_configure(&rc);
        }

        if (s_want && !s_running) {
            lock();
            settings_get_lora(&s_cfg);
            derive_locked();
            lora_cfg_t rc   = radio_cfg_locked();
            s_running       = true;
            s_next_nodeinfo = esp_timer_get_time() + NODEINFO_FIRST_US;
            unlock();
            app_state_set_myinfo(s_my, s_long, s_short);
            ESP_LOGI(TAG, "node !%08lx \"%s\": %s slot %lu (%.3f MHz), channel \"%s\" hash 0x%02x", (unsigned long)s_my,
                     s_long, s_preset->name, (unsigned long)s_slot, s_freq, s_chan, s_hash);
            names_load();
            lora_radio_start(&rc, on_rx);
        } else if (!s_want && s_running) {
            lora_radio_stop();
            names_save();
            lock();
            s_running = false;
            unlock();
            /* Switched to Bluetooth: that transport owns the chip now. */
            mesh_lora_cfg_t c;
            settings_get_lora(&c);
            if (c.source == MESH_SRC_LORA) app_state_set_conn(CONN_DISCONNECTED, "LORA OFF");
        }

        if (s_running) tick();
    }
}

void ensure_task(void)
{
    if (s_task) return;
    s_mtx = xSemaphoreCreateMutex();
    s_my  = derive_node_num();
    memset(&s_info, 0, sizeof(s_info));
    settings_get_lora(&s_cfg);
    derive_locked();
    xTaskCreate(node_task, "lora_node", 6144, nullptr, 4, &s_task);
}

}  // namespace

void lora_transport_start(void)
{
    ensure_task();
    s_want = true;
    xTaskNotifyGive(s_task);
}

void lora_transport_stop(void)
{
    if (!s_task) return;
    s_want = false;
    xTaskNotifyGive(s_task);
}

void lora_transport_apply(void)
{
    if (!s_task) return;
    s_reapply = true;
    xTaskNotifyGive(s_task);
}

bool lora_transport_can_send(void)
{
    if (!s_task) return false;
    lock();
    bool ok = can_send_locked();
    unlock();
    return ok;
}

bool lora_transport_send_text(const char *text)
{
    if (!s_task || !text || !text[0]) return false;
    uint8_t data[LORA_MAX_FRAME];
    size_t  n = mesh_encode_data_text(text, data, sizeof(data) - LORA_HDR_LEN);
    lock();
    bool ok = n && can_send_locked() && send_data_locked(data, n);
    if (ok) s_info.sent_text++;
    uint32_t my = s_my;
    unlock();
    if (ok) app_state_add_message(my, text, true, esp_timer_get_time());
    else ESP_LOGW(TAG, "text not sent (transmit off, radio not ready, or queue full)");
    return ok;
}

uint32_t lora_transport_node_num(void)
{
    ensure_task();
    return s_my;
}

void lora_transport_info(lora_transport_info_t *out)
{
    ensure_task();
    lock();
    *out = s_info;
    out->my_num     = s_my;
    out->slot       = s_slot;
    out->hash       = s_hash;
    out->tx_enabled = s_cfg.tx_enabled;
    snprintf(out->channel, sizeof(out->channel), "%s", s_chan);
    snprintf(out->preset, sizeof(out->preset), "%s", s_preset ? s_preset->name : "?");
    unlock();
    lora_radio_status(&out->radio);
}
