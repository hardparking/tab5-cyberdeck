/*
 * MESH: UI for the Meshtastic BLE client (ported behavior reference:
 * Tab5-Meshtastic's main/ui/ui_shell.cpp). This file owns only the screen —
 * state (app_state.h), the saved-device store (settings.h) and the BLE
 * transport (ble_transport.h) are someone else's module; this file just
 * reads and commands them.
 *
 * Four views reachable by nav button or key '1'/'2'/'3'/'4':
 *   NODES  scrolling list of heard mesh nodes
 *   CHAT   the primary-channel broadcast log + composer
 *   RADIO  device manager -> discovery -> PIN entry (onboarding)
 *   GPS    a pannable (no background map) scatter of dots for my own
 *          position and every other node that has reported one, each
 *          labeled with its short name and distance from me
 *
 * A single 500 ms lv_timer (created in mesh_ui_start, deleted in
 * mesh_ui_exit) is the only app_state -> UI channel: it redraws the status
 * strip every tick, rebuilds the node list only when its generation counter
 * changes, appends newly-arrived chat messages, and drives the RADIO view's
 * live bits (PIN auto-popup, manager status line, discovery refresh).
 */

#include "mesh_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_state.h"
#include "ble_transport.h"
#include "lora_ota.h"
#include "lora_transport.h"
#include "mesh_backend.h"
#include "settings.h"

#include "deck_attr.h"
#include "deck_hal.h"
#include "deck_icons.h"
#include "deck_input.h"
#include "deck_theme.h"
#include "deck_widgets.h"

namespace {

const char *TAG = "mesh_ui";

enum { VIEW_NODES = 0, VIEW_CHAT = 1, VIEW_RADIO = 2, VIEW_GPS = 3 };
enum { RADIO_MANAGER = 0, RADIO_DISCO = 1, RADIO_PIN = 2 };
#define MESH_UI_VIEW_COUNT 4

struct MeshUiState {
    lv_obj_t *root     = nullptr;
    lv_obj_t *body     = nullptr;
    lv_obj_t *nav_btn[MESH_UI_VIEW_COUNT] = {nullptr, nullptr, nullptr, nullptr};
    int       view     = VIEW_NODES;

    /* status strip */
    lv_obj_t *conn_chip    = nullptr;
    lv_obj_t *conn_lbl     = nullptr;
    lv_obj_t *my_long_lbl  = nullptr;
    lv_obj_t *my_id_lbl    = nullptr;
    lv_obj_t *count_row    = nullptr;

    /* NODES */
    node_rec_t *nodes_buf      = nullptr; /* heap_caps_malloc'd, SPIRAM */
    lv_obj_t   *nodes_list     = nullptr;
    lv_obj_t   *nodes_count_lbl = nullptr;
    uint32_t    last_node_gen  = 0xFFFFFFFFu;

    /* CHAT */
    lv_obj_t *chat_list     = nullptr;
    lv_obj_t *chat_input    = nullptr;
    lv_obj_t *chat_send_btn = nullptr;
    lv_obj_t *chat_kb       = nullptr;
    uint32_t  msg_seen      = 0;

    /* RADIO */
    lv_obj_t *radio_root     = nullptr;
    lv_obj_t *mgr_status_lbl = nullptr;
    lv_obj_t *pin_ta         = nullptr;
    lv_obj_t *pin_kb         = nullptr;
    int       radio_sub      = RADIO_MANAGER;
    char      pin_name[32]   = {};
    uint32_t  saved_n        = 0;
    uint32_t  scan_n         = 0;
    uint32_t  last_scan_gen  = 0xFFFFFFFFu;

    /* RADIO > BUILT-IN LORA panel (lora_transport) */
    lv_obj_t       *lora_state_lbl  = nullptr;
    lv_obj_t       *lora_chan_lbl   = nullptr;
    lv_obj_t       *lora_node_lbl   = nullptr;
    lv_obj_t       *lora_rx_lbl     = nullptr;
    lv_obj_t       *lora_tx_lbl     = nullptr;
    lv_obj_t       *lora_preset_lbl = nullptr;
    lv_obj_t       *lora_slot_lbl   = nullptr;
    lv_obj_t       *lora_hops_lbl   = nullptr;
    lv_obj_t       *lora_txsw_lbl   = nullptr;
    lv_obj_t       *lora_msg_lbl    = nullptr;
    lv_obj_t       *lora_chan_ta    = nullptr;
    lv_obj_t       *lora_key_ta     = nullptr;
    lv_obj_t       *lora_long_ta    = nullptr;
    lv_obj_t       *lora_short_ta   = nullptr;
    lv_obj_t       *lora_kb         = nullptr;
    mesh_lora_cfg_t lora_edit       = {};   /* working copy until APPLY */

    /* GPS: no background map -- a plain pannable scatter of node dots,
     * labeled with name + distance, relative to gps_center_lat/lon. */
    lv_obj_t *gps_root = nullptr;
    lv_obj_t *gps_mark = nullptr;          /* viewport-sized draw+touch surface */
    double    gps_center_lat = 0, gps_center_lon = 0;
    double    gps_px_per_deg = 0;          /* auto-fit scale, set once by gps_init_center */
    uint32_t  gps_node_n = 0;              /* nodes_buf entries valid for marker drawing */
    uint32_t  gps_my_num = 0;
    bool      gps_centered_once = false;

    lv_timer_t *timer = nullptr;
};
MeshUiState s_ui;

/* Scratch copies for rebuilds — file-static so they never land on a task
 * stack. The node list can be large (APP_MAX_NODES), so it is the one the
 * task explicitly asks to be heap_caps_malloc'd in PSRAM; the rest are small
 * enough to sit in BSS (the message log is large-ish too, so it gets the
 * PSRAM placement attribute the rest of this codebase uses for that). */
scan_result_t  s_scan_buf[APP_MAX_SCAN];
saved_device_t s_saved_buf[SETTINGS_MAX_SAVED];
msg_rec_t      s_msg_buf[APP_MAX_MSGS] DECK_PSRAM_BSS;

/* ---- forward decls (views reference each other) ---- */
void set_view(int v);
void radio_show(int sub);
void rebuild_manager(void);
void rebuild_discovery(void);
void build_pin(void);
void rebuild_nodes(void);
void append_messages(void);
void update_send_enabled(const app_snapshot_t *snap);
void radio_refresh(const app_snapshot_t *snap);

/* ---- small layout helpers ---- */

lv_obj_t *row_box(lv_obj_t *parent, int32_t h)
{
    lv_obj_t *o = deck_box(parent);
    lv_obj_set_width(o, LV_PCT(100));
    lv_obj_set_height(o, h);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return o;
}

lv_obj_t *col_box(lv_obj_t *parent)
{
    lv_obj_t *o = deck_box(parent);
    lv_obj_set_width(o, LV_PCT(100));
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    return o;
}

void hairline_bottom(lv_obj_t *o)
{
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, g_pal.line, 0);
    lv_obj_set_style_border_side(o, LV_BORDER_SIDE_BOTTOM, 0);
}

/* Relative last-heard age (no synced wall clock on the radio side). */
void fmt_age(int64_t age_us, char *out, size_t cap)
{
    long long s = age_us / 1000000;
    if (s < 0) s = 0;
    if (s < 10) snprintf(out, cap, "now");
    else if (s < 60) snprintf(out, cap, "%llds", s);
    else if (s < 3600) snprintf(out, cap, "%lldm", s / 60);
    else if (s < 86400) snprintf(out, cap, "%lldh", s / 3600);
    else snprintf(out, cap, "%lldd", s / 86400);
}

void fmt_addr(const uint8_t a[6], char *out, size_t cap)
{
    snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", a[5], a[4], a[3], a[2], a[1], a[0]);
}

lv_color_t signal_color(float snr)
{
    if (snr >= -12) return g_pal.ok;
    if (snr >= -17) return g_pal.warn;
    return g_pal.danger;
}

/* True while the focused widget in the app's input group is a text field —
 * used to let digits/letters reach it instead of being eaten as the '1'/'2'/
 * '3' view shortcuts (PIN entry types the very same digits). */
bool editing_focused(void)
{
    lv_group_t *g = deck_input_group();
    lv_obj_t   *f = g ? lv_group_get_focused(g) : nullptr;
    return f && lv_obj_check_type(f, &lv_textarea_class);
}

/* ---- status strip (always visible, independent of the active view) ---- */

void update_status_strip(const app_snapshot_t *snap)
{
    if (s_ui.conn_lbl) {
        lv_label_set_text(s_ui.conn_lbl, snap->stage[0] ? snap->stage : "BOOT");
        lv_color_t c = (snap->state == CONN_ERROR) ? g_pal.danger
                       : conn_is_linked(snap->state) ? g_pal.ok
                                                      : g_pal.warn;
        lv_obj_set_style_text_color(s_ui.conn_lbl, c, 0);
        if (s_ui.conn_chip) deck_panel_set_outline(s_ui.conn_chip, c);
    }
    if (s_ui.my_long_lbl) lv_label_set_text(s_ui.my_long_lbl, snap->my_long[0] ? snap->my_long : "No device");
    if (s_ui.my_id_lbl) {
        char id[24];
        if (snap->my_num) snprintf(id, sizeof(id), "!%08lx", (unsigned long)snap->my_num);
        else snprintf(id, sizeof(id), "not connected");
        lv_label_set_text(s_ui.my_id_lbl, id);
    }
    if (s_ui.count_row) {
        char cnt[16];
        snprintf(cnt, sizeof(cnt), "%lu", (unsigned long)snap->node_count);
        deck_icon_text_set(s_ui.count_row, nullptr, cnt, g_pal.dim);
    }
}

/* ---- NODES ---- */

int cmp_nodes_desc(const void *a, const void *b)
{
    const node_rec_t *x = (const node_rec_t *)a;
    const node_rec_t *y = (const node_rec_t *)b;
    if (x->last_heard_us < y->last_heard_us) return 1;
    if (x->last_heard_us > y->last_heard_us) return -1;
    return 0;
}

/* One row, kept to a handful of objects since this list can run large. */
void add_node_row(lv_obj_t *parent, const node_rec_t *n, int64_t now_us)
{
    lv_obj_t *row = row_box(parent, 48);
    hairline_bottom(row);
    lv_obj_set_style_pad_hor(row, 10, 0);
    lv_obj_set_style_pad_column(row, 10, 0);

    /* Heard, but its name has not arrived yet (nodes send it only every few
     * hours): show Meshtastic's default name for it, dimmed. */
    char def_long[24], def_short[8];
    mesh_default_names(n->num, def_long, sizeof(def_long), def_short, sizeof(def_short));
    lv_color_t  name_c = n->has_user ? g_pal.text : g_pal.dim;
    const char *sn     = (n->has_user && n->short_name[0]) ? n->short_name : def_short;
    lv_obj_t   *badge  = deck_label(row, g_font.mono_m, name_c, sn);
    lv_obj_set_width(badge, 56);

    lv_obj_t *name = deck_label(row, g_font.mono_m, name_c, (n->has_user && n->long_name[0]) ? n->long_name : def_long);
    lv_obj_set_flex_grow(name, 1);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

    char id[20];
    snprintf(id, sizeof(id), "!%08lx", (unsigned long)n->num);
    char hop[16];
    if (!n->hops_valid) snprintf(hop, sizeof(hop), "?");
    else if (n->hops == 0) snprintf(hop, sizeof(hop), "DIRECT");
    else snprintf(hop, sizeof(hop), "%d HOPS", n->hops);
    char age[12];
    fmt_age(now_us - n->last_heard_us, age, sizeof(age));

    char meta[72];
    snprintf(meta, sizeof(meta), "%s  %.0fdB  %s  %s", id, (double)n->snr, hop, age);
    lv_obj_t *meta_l = deck_label(row, g_font.mono_s, signal_color(n->snr), meta);
    lv_obj_set_width(meta_l, 300);
    lv_obj_set_style_text_align(meta_l, LV_TEXT_ALIGN_RIGHT, 0);
}

void rebuild_nodes(void)
{
    if (!s_ui.nodes_list || !s_ui.nodes_buf) return;
    uint32_t n = app_state_copy_nodes(s_ui.nodes_buf, APP_MAX_NODES);
    qsort(s_ui.nodes_buf, n, sizeof(node_rec_t), cmp_nodes_desc);

    int32_t scroll_y = lv_obj_get_scroll_y(s_ui.nodes_list);
    lv_obj_clean(s_ui.nodes_list);
    int64_t now = esp_timer_get_time();
    for (uint32_t i = 0; i < n; i++) add_node_row(s_ui.nodes_list, &s_ui.nodes_buf[i], now);
    lv_obj_scroll_to_y(s_ui.nodes_list, scroll_y, LV_ANIM_OFF);

    if (s_ui.nodes_count_lbl) lv_label_set_text_fmt(s_ui.nodes_count_lbl, "%lu HEARD", (unsigned long)n);
}

void build_nodes_view(lv_obj_t *parent)
{
    lv_obj_t *col = col_box(parent);
    lv_obj_set_height(col, LV_PCT(100));

    lv_obj_t *hdr = row_box(col, 44);
    deck_label(hdr, g_font.disp_s, g_pal.accent, "MESH NODES");
    lv_obj_t *spacer = deck_box(hdr);
    lv_obj_set_flex_grow(spacer, 1);
    s_ui.nodes_count_lbl = deck_label(hdr, g_font.mono_s, g_pal.dim, "0 HEARD");

    lv_obj_t *list = deck_box(col);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    /* lv_obj_hit_test() bails out immediately without CLICKABLE, regardless of
     * SCROLLABLE -- deck_box()/deck_panel() strip both, so touch can never
     * register on this container (let alone drag-scroll it) without this. */
    lv_obj_add_flag(list, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    s_ui.nodes_list = list;
}

/* ---- CHAT ---- */

void sender_name(uint32_t num, char *out, size_t cap)
{
    node_rec_t n;
    if (app_state_get_node(num, &n) && n.has_user && n.short_name[0]) snprintf(out, cap, "%s", n.short_name);
    else snprintf(out, cap, "!%04lx", (unsigned long)(num & 0xffff));
}

void add_bubble(lv_obj_t *parent, const msg_rec_t *m)
{
    lv_obj_t *row = deck_box(parent);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, m->is_self ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);

    lv_obj_t *col = deck_box(row);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, m->is_self ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          m->is_self ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(col, 2, 0);

    if (!m->is_self) {
        char who[16];
        sender_name(m->from, who, sizeof(who));
        deck_label(col, g_font.mono_s, g_pal.dim, who);
    }

    lv_obj_t *bub = deck_panel(col, DECK_CUT_BR, 8);
    /* deck_panel (lv_obj_create) defaults to LV_DPI_DEF x LV_DPI_DEF (a fixed
     * ~130x130px box, not content-sized) unless told otherwise -- hug the
     * label instead, or every bubble clips to that fixed box regardless of
     * how short or long the message actually is. */
    lv_obj_set_size(bub, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    if (m->is_self) deck_panel_set_fill(bub, g_pal.accent);
    lv_obj_set_style_pad_hor(bub, 12, 0);
    lv_obj_set_style_pad_ver(bub, 8, 0);
    lv_obj_t *txt = deck_label(bub, g_font.mono_m, m->is_self ? g_pal.bg : g_pal.text, m->text);
    if (strlen(m->text) > 28) {
        lv_obj_set_width(txt, 520);
        lv_label_set_long_mode(txt, LV_LABEL_LONG_MODE_WRAP);
    }
}

/* Append only newly-arrived messages and scroll to the newest — no whole-log
 * rebuild on the steady-state path. No-ops while the CHAT view is not built
 * (chat_list is null); msg_seen then simply lags until it is rebuilt. */
void append_messages(void)
{
    if (!s_ui.chat_list) return;
    if (app_state_msg_total() == s_ui.msg_seen) return;   /* cheap pre-check; not load-bearing */

    /* total comes from the SAME locked snapshot as the copy below, so a
     * message appended between a separate "has anything changed" check and
     * the copy can no longer cause one to be skipped or drawn twice. */
    uint32_t total;
    uint32_t n         = app_state_copy_messages(s_msg_buf, APP_MAX_MSGS, &total);
    uint32_t new_count = total - s_ui.msg_seen;
    if (new_count > n) {
        lv_obj_clean(s_ui.chat_list);
        for (uint32_t i = 0; i < n; i++) add_bubble(s_ui.chat_list, &s_msg_buf[i]);
    } else {
        for (uint32_t i = n - new_count; i < n; i++) add_bubble(s_ui.chat_list, &s_msg_buf[i]);
    }
    s_ui.msg_seen = total;

    uint32_t cnt = lv_obj_get_child_count(s_ui.chat_list);
    if (cnt) lv_obj_scroll_to_view(lv_obj_get_child(s_ui.chat_list, cnt - 1), LV_ANIM_OFF);
}

void do_send(void)
{
    if (!s_ui.chat_input) return;
    if (!mesh_backend_can_send()) return; /* belt-and-suspenders: button is also disabled */
    const char *t = lv_textarea_get_text(s_ui.chat_input);
    if (!t || !t[0]) return;
    mesh_backend_send_text(t); /* transmits and local-echoes into the log */
    lv_textarea_set_text(s_ui.chat_input, "");
}

void ta_ready_cb(lv_event_t *) { do_send(); }
void send_clicked_cb(lv_event_t *) { do_send(); }

void update_send_enabled(const app_snapshot_t *snap)
{
    (void)snap;
    bool ready = mesh_backend_can_send();
    if (s_ui.chat_send_btn) {
        if (ready) lv_obj_remove_state(s_ui.chat_send_btn, LV_STATE_DISABLED);
        else lv_obj_add_state(s_ui.chat_send_btn, LV_STATE_DISABLED);
    }
}

void build_chat_view(lv_obj_t *parent)
{
    lv_obj_t *col = col_box(parent);
    lv_obj_set_height(col, LV_PCT(100));
    deck_section(col, "PRIMARY CHANNEL");

    lv_obj_t *list = deck_box(col);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(list, 10, 0);
    lv_obj_set_style_pad_ver(list, 8, 0);
    /* lv_obj_hit_test() bails out immediately without CLICKABLE, regardless of
     * SCROLLABLE -- deck_box()/deck_panel() strip both, so touch can never
     * register on this container (let alone drag-scroll it) without this. */
    lv_obj_add_flag(list, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    s_ui.chat_list = list;

    lv_obj_t *comp = row_box(col, 56);
    lv_obj_set_style_pad_column(comp, 10, 0);

    lv_obj_t *ta = lv_textarea_create(comp);
    lv_obj_set_flex_grow(ta, 1);
    lv_obj_set_height(ta, 48);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, 200);
    lv_textarea_set_placeholder_text(ta, "Message the mesh...");
    lv_obj_set_style_text_font(ta, g_font.mono_m, 0);
    lv_obj_set_style_text_color(ta, g_pal.text, 0);
    lv_obj_set_style_bg_color(ta, g_pal.panel, 0);
    lv_obj_set_style_border_color(ta, g_pal.line, 0);
    lv_group_add_obj(deck_input_group(), ta);
    lv_obj_add_event_cb(ta, ta_ready_cb, LV_EVENT_READY, nullptr);
    s_ui.chat_input = ta;

    lv_obj_t *send = deck_button(comp, "SEND", g_font.mono_m);
    lv_obj_add_event_cb(send, send_clicked_cb, LV_EVENT_CLICKED, nullptr);
    s_ui.chat_send_btn = send;

    /* Touch-only (no physical keyboard attached): an on-screen one. */
    if (!hal_kbd_present()) {
        lv_obj_t *kb = lv_keyboard_create(col);
        lv_obj_set_size(kb, LV_PCT(100), LV_PCT(38));
        lv_keyboard_set_textarea(kb, ta);
        lv_group_remove_obj(kb);
        lv_obj_add_event_cb(kb, ta_ready_cb, LV_EVENT_READY, nullptr);
        s_ui.chat_kb = kb;
    }

    s_ui.msg_seen = 0;
    append_messages();
    app_snapshot_t snap;
    app_state_snapshot(&snap);
    update_send_enabled(&snap);
}

/* ---- RADIO: device manager / discovery / PIN entry ---- */

void forget_lora_widgets(void)
{
    s_ui.lora_state_lbl = s_ui.lora_chan_lbl = s_ui.lora_node_lbl = s_ui.lora_rx_lbl = s_ui.lora_tx_lbl = nullptr;
    s_ui.lora_preset_lbl = s_ui.lora_slot_lbl = s_ui.lora_hops_lbl = s_ui.lora_txsw_lbl = s_ui.lora_msg_lbl = nullptr;
    s_ui.lora_chan_ta = s_ui.lora_key_ta = s_ui.lora_long_ta = s_ui.lora_short_ta = s_ui.lora_kb = nullptr;
}

void mgr_connect_clicked(lv_event_t *e)
{
    uint32_t i = (uint32_t)(intptr_t)lv_event_get_user_data(e);
    if (i < s_ui.saved_n) {
        snprintf(s_ui.pin_name, sizeof(s_ui.pin_name), "%s", s_saved_buf[i].name);
        ble_transport_connect(s_saved_buf[i].addr, (uint32_t)atoi(s_saved_buf[i].pin));
    }
}

void mgr_forget_clicked(lv_event_t *e)
{
    uint32_t i = (uint32_t)(intptr_t)lv_event_get_user_data(e);
    if (i < s_ui.saved_n) ble_transport_forget(s_saved_buf[i].addr);
    rebuild_manager();
}

void scan_clicked(lv_event_t *)
{
    ble_transport_scan();
    radio_show(RADIO_DISCO);
}


/* ---- RADIO > source switch + BUILT-IN LORA panel ---- */

void source_clicked(lv_event_t *e)
{
    mesh_source_t src = (mesh_source_t)(intptr_t)lv_event_get_user_data(e);
    if (src == mesh_backend_source()) return;
    mesh_backend_set_source(src);
    s_ui.last_node_gen = 0xFFFFFFFFu;
    rebuild_manager();
}

void source_switch(lv_obj_t *col)
{
    lv_obj_t *row = row_box(col, 60);
    lv_obj_set_style_pad_column(row, 10, 0);
    deck_label(row, g_font.mono_s, g_pal.label, "SOURCE");
    mesh_source_t cur = mesh_backend_source();
    static const char *kText[2] = {"BLUETOOTH", "BUILT-IN LORA"};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = deck_button(row, kText[i], g_font.mono_s);
        if ((int)cur == i) lv_obj_add_state(b, LV_STATE_CHECKED);
        lv_obj_add_event_cb(b, source_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

const char *lora_state_text(lora_state_t st)
{
    switch (st) {
        case LORA_ST_POWERING: return "POWERING UP";
        case LORA_ST_PROBING: return "FINDING PINS";
        case LORA_ST_READY: return "LISTENING";
        case LORA_ST_NO_MODULE: return "NO MODULE";
        case LORA_ST_FAULT: return "FAULT";
        default: return "OFF";
    }
}

/* Live bits of the panel; called on build and from the 500 ms timer. */
void lora_refresh(void)
{
    if (!s_ui.lora_state_lbl) return;
    lora_transport_info_t in;
    lora_transport_info(&in);
    const lora_status_t &r = in.radio;
    char line[160];

    snprintf(line, sizeof(line), "%s  %s", lora_state_text(r.state), r.detail);
    lv_label_set_text(s_ui.lora_state_lbl, line);
    lv_obj_set_style_text_color(s_ui.lora_state_lbl,
                                r.state == LORA_ST_READY                                    ? g_pal.ok
                                : (r.state == LORA_ST_NO_MODULE || r.state == LORA_ST_FAULT) ? g_pal.danger
                                                                                             : g_pal.warn,
                                0);

    const lora_preset_t *p = lora_preset_by_id((uint8_t)s_ui.lora_edit.preset);
    double mhz = p ? lora_us_freq_mhz(p, in.slot) : 0;
    snprintf(line, sizeof(line), "%s  ch \"%s\"  slot %lu  %.3f MHz  hash %02X", in.preset, in.channel,
             (unsigned long)in.slot, r.freq_mhz ? r.freq_mhz : mhz, in.hash);
    lv_label_set_text(s_ui.lora_chan_lbl, line);

    char pins[40];
    if (r.pin_nss >= 0) {
        if (r.pin_busy >= 0) snprintf(pins, sizeof(pins), "NSS G%d BUSY G%d", r.pin_nss, r.pin_busy);
        else snprintf(pins, sizeof(pins), "NSS G%d BUSY none", r.pin_nss);
    } else {
        snprintf(pins, sizeof(pins), "pins not found yet");
    }
    snprintf(line, sizeof(line), "node !%08lx   %s", (unsigned long)in.my_num, pins);
    lv_label_set_text(s_ui.lora_node_lbl, line);

    char last[48] = "";
    if (r.last_rx_us) {
        char age[12];
        fmt_age(esp_timer_get_time() - r.last_rx_us, age, sizeof(age));
        snprintf(last, sizeof(last), "  last %.0f dBm / %.1f dB %s", r.last_rssi, r.last_snr, age);
    }
    snprintf(line, sizeof(line), "RX %lu  ok %lu  other ch %lu  bad %lu  dup %lu  noise %.0f dBm%s",
             (unsigned long)r.rx_frames, (unsigned long)in.decoded, (unsigned long)in.other_channel,
             (unsigned long)(r.rx_errors + in.undecodable), (unsigned long)in.duplicates, r.noise_dbm, last);
    lv_label_set_text(s_ui.lora_rx_lbl, line);

    snprintf(line, sizeof(line), "TX %s  text %lu  nodeinfo %lu  name asks %lu  failed %lu", in.tx_enabled ? "on" : "off",
             (unsigned long)in.sent_text, (unsigned long)in.sent_nodeinfo, (unsigned long)in.sent_asks,
             (unsigned long)r.tx_errors);
    lv_label_set_text(s_ui.lora_tx_lbl, line);
}

/* Labels that mirror the working copy (lora_edit). */
void lora_edit_labels(void)
{
    const mesh_lora_cfg_t &c = s_ui.lora_edit;
    const lora_preset_t   *p = lora_preset_by_id(c.preset);
    if (s_ui.lora_preset_lbl) lv_label_set_text(s_ui.lora_preset_lbl, p ? p->name : "?");
    if (s_ui.lora_slot_lbl && p) {
        char t[40];
        uint32_t def = lora_us_default_slot(p, c.channel);
        uint32_t slot = c.slot ? c.slot : def;
        if (c.slot) snprintf(t, sizeof(t), "%lu  %.3f MHz", (unsigned long)slot, lora_us_freq_mhz(p, slot));
        else snprintf(t, sizeof(t), "AUTO %lu  %.3f MHz", (unsigned long)def, lora_us_freq_mhz(p, def));
        lv_label_set_text(s_ui.lora_slot_lbl, t);
    }
    if (s_ui.lora_hops_lbl) {
        char t[8];
        snprintf(t, sizeof(t), "%u", c.hop_limit);
        lv_label_set_text(s_ui.lora_hops_lbl, t);
    }
    if (s_ui.lora_txsw_lbl) {
        lv_label_set_text(s_ui.lora_txsw_lbl, c.tx_enabled ? "TRANSMIT: ON" : "TRANSMIT: OFF");
        lv_obj_set_style_text_color(s_ui.lora_txsw_lbl, c.tx_enabled ? g_pal.ok : g_pal.text, 0);
    }
}

void lora_preset_step(lv_event_t *e)
{
    int dir = (int)(intptr_t)lv_event_get_user_data(e);
    int n = lora_preset_count(), cur = 0;
    for (int i = 0; i < n; i++)
        if (lora_preset_at(i)->id == s_ui.lora_edit.preset) cur = i;
    cur = (cur + dir + n) % n;
    s_ui.lora_edit.preset = lora_preset_at(cur)->id;
    const lora_preset_t *p = lora_preset_at(cur);
    if (s_ui.lora_edit.slot > lora_us_slot_count(p)) s_ui.lora_edit.slot = 0;
    lora_edit_labels();
}

void lora_slot_step(lv_event_t *e)
{
    int dir = (int)(intptr_t)lv_event_get_user_data(e);
    const lora_preset_t *p = lora_preset_by_id(s_ui.lora_edit.preset);
    int max = p ? (int)lora_us_slot_count(p) : 104;
    int v = (int)s_ui.lora_edit.slot + dir; /* 0 = AUTO, below 1 */
    if (v < 0) v = max;
    if (v > max) v = 0;
    s_ui.lora_edit.slot = (uint16_t)v;
    lora_edit_labels();
}

void lora_hops_step(lv_event_t *e)
{
    int dir = (int)(intptr_t)lv_event_get_user_data(e);
    int v = s_ui.lora_edit.hop_limit + dir;
    if (v < 1) v = 1;
    if (v > 7) v = 7;
    s_ui.lora_edit.hop_limit = (uint8_t)v;
    lora_edit_labels();
}

/* Transmit is a safety switch (antenna!), so it takes effect at once. */
void lora_tx_toggle(lv_event_t *)
{
    mesh_lora_cfg_t saved;
    settings_get_lora(&saved);
    saved.tx_enabled         = saved.tx_enabled ? 0 : 1;
    s_ui.lora_edit.tx_enabled = saved.tx_enabled;
    settings_set_lora(&saved);
    lora_transport_apply();
    lora_edit_labels();
}

void lora_msg(lv_color_t c, const char *text)
{
    if (!s_ui.lora_msg_lbl) return;
    lv_label_set_text(s_ui.lora_msg_lbl, text);
    lv_obj_set_style_text_color(s_ui.lora_msg_lbl, c, 0);
}

void lora_apply_clicked(lv_event_t *)
{
    mesh_lora_cfg_t c = s_ui.lora_edit;

    const char *key = lv_textarea_get_text(s_ui.lora_key_ta);
    uint8_t     psk[33];
    int         n = lora_base64_decode(key ? key : "", psk, sizeof(psk));
    if (n < 0 || !(n == 0 || n == 1 || n == 16 || n == 32)) {
        lora_msg(g_pal.danger, "KEY must be base64 of 1, 16 or 32 bytes (AQ== is the default)");
        return;
    }
    memset(c.psk, 0, sizeof(c.psk));
    memcpy(c.psk, psk, (size_t)n);
    c.psk_len = (uint8_t)n;

    snprintf(c.channel, sizeof(c.channel), "%s", lv_textarea_get_text(s_ui.lora_chan_ta));
    snprintf(c.long_name, sizeof(c.long_name), "%s", lv_textarea_get_text(s_ui.lora_long_ta));
    snprintf(c.short_name, sizeof(c.short_name), "%s", lv_textarea_get_text(s_ui.lora_short_ta));

    /* Fields the panel does not edit come from what is saved now. */
    mesh_lora_cfg_t saved;
    settings_get_lora(&saved);
    c.source     = saved.source;
    c.tx_enabled = saved.tx_enabled;
    c.pin_nss    = saved.pin_nss;
    c.pin_busy   = saved.pin_busy;
    settings_set_lora(&c);
    s_ui.lora_edit = c;
    lora_transport_apply();
    lora_edit_labels();
    lora_msg(g_pal.ok, "Applied.");
}

void lora_fill_fields(void)
{
    const mesh_lora_cfg_t &c = s_ui.lora_edit;
    char b64[48] = "";
    lora_base64_encode(c.psk, c.psk_len, b64, sizeof(b64));
    lv_textarea_set_text(s_ui.lora_chan_ta, c.channel);
    lv_textarea_set_text(s_ui.lora_key_ta, b64);
    lv_textarea_set_text(s_ui.lora_long_ta, c.long_name);
    lv_textarea_set_text(s_ui.lora_short_ta, c.short_name);
    lora_edit_labels();
}

void lora_defaults_clicked(lv_event_t *)
{
    mesh_lora_cfg_t d;
    settings_lora_defaults(&d);
    d.tx_enabled  = s_ui.lora_edit.tx_enabled;
    memcpy(d.long_name, s_ui.lora_edit.long_name, sizeof(d.long_name));
    memcpy(d.short_name, s_ui.lora_edit.short_name, sizeof(d.short_name));
    s_ui.lora_edit = d;
    lora_fill_fields();
    lora_msg(g_pal.label, "NYC MS48 values filled in. APPLY to use them.");
}

void lora_ta_focused(lv_event_t *e)
{
    if (s_ui.lora_kb) {
        lv_keyboard_set_textarea(s_ui.lora_kb, lv_event_get_target_obj(e));
        lv_obj_remove_flag(s_ui.lora_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

void lora_kb_done(lv_event_t *)
{
    if (s_ui.lora_kb) lv_obj_add_flag(s_ui.lora_kb, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *lora_field(lv_obj_t *parent, const char *caption, const char *hint, int max, int32_t width)
{
    lv_obj_t *row = row_box(parent, 56);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_t *cap = deck_label(row, g_font.mono_s, g_pal.label, caption);
    lv_obj_set_width(cap, 150);
    lv_obj_t *ta = lv_textarea_create(row);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_placeholder_text(ta, hint);
    lv_textarea_set_max_length(ta, (uint32_t)max);
    lv_obj_set_width(ta, width);
    lv_obj_set_height(ta, 48);
    lv_obj_set_style_text_font(ta, g_font.mono_m, 0);
    lv_obj_set_style_text_color(ta, g_pal.text, 0);
    lv_obj_set_style_bg_color(ta, g_pal.panel, 0);
    lv_obj_set_style_border_color(ta, g_pal.line, 0);
    lv_group_add_obj(deck_input_group(), ta);
    lv_obj_add_event_cb(ta, lora_ta_focused, LV_EVENT_FOCUSED, nullptr);
    return ta;
}

/* A caption, a [<] value [>] stepper. Returns the value label. */
lv_obj_t *lora_stepper(lv_obj_t *parent, const char *caption, lv_event_cb_t cb, const char *dec, const char *inc)
{
    lv_obj_t *row = row_box(parent, 60);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_t *cap = deck_label(row, g_font.mono_s, g_pal.label, caption);
    lv_obj_set_width(cap, 150);
    lv_obj_t *minus = deck_button(row, dec, g_font.mono_m);
    lv_obj_add_event_cb(minus, cb, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_t *val = deck_label(row, g_font.mono_m, g_pal.text, "");
    lv_obj_set_width(val, 260);
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *plus = deck_button(row, inc, g_font.mono_m);
    lv_obj_add_event_cb(plus, cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    return val;
}

lv_obj_t *wrap_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t c)
{
    lv_obj_t *l = deck_label(parent, font, c, "");
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    return l;
}

void build_lora_panel(lv_obj_t *col)
{
    settings_get_lora(&s_ui.lora_edit);

    lv_obj_t *scroll = deck_box(col);
    lv_obj_set_width(scroll, LV_PCT(100));
    lv_obj_set_flex_grow(scroll, 1);
    lv_obj_set_flex_flow(scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(scroll, 6, 0);
    /* see the chat list: deck_box() strips CLICKABLE, which touch scrolling needs */
    lv_obj_add_flag(scroll, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);

    deck_section(scroll, "BUILT-IN LORA  (M-BUS LORA-1262)");
    s_ui.lora_state_lbl = wrap_label(scroll, g_font.mono_m, g_pal.warn);
    s_ui.lora_chan_lbl  = wrap_label(scroll, g_font.mono_s, g_pal.text);
    s_ui.lora_node_lbl  = wrap_label(scroll, g_font.mono_s, g_pal.dim);
    s_ui.lora_rx_lbl    = wrap_label(scroll, g_font.mono_s, g_pal.dim);
    s_ui.lora_tx_lbl    = wrap_label(scroll, g_font.mono_s, g_pal.dim);

    lv_obj_t *txrow = row_box(scroll, 64);
    lv_obj_set_style_pad_column(txrow, 12, 0);
    lv_obj_t *txb = deck_button(txrow, "TRANSMIT: OFF", g_font.mono_m);
    lv_obj_add_event_cb(txb, lora_tx_toggle, LV_EVENT_CLICKED, nullptr);
    s_ui.lora_txsw_lbl = lv_obj_get_child(txb, 0);
    lv_obj_t *warn = deck_label(txrow, g_font.mono_s, g_pal.warn, "Screw the antenna on before transmitting.");
    lv_obj_set_flex_grow(warn, 1);
    lv_label_set_long_mode(warn, LV_LABEL_LONG_MODE_WRAP);

    deck_section(scroll, "CHANNEL");
    s_ui.lora_preset_lbl = lora_stepper(scroll, "PRESET", lora_preset_step, "<", ">");
    s_ui.lora_slot_lbl   = lora_stepper(scroll, "SLOT", lora_slot_step, "-", "+");
    s_ui.lora_chan_ta    = lora_field(scroll, "NAME", "blank = preset name", 11, 300);
    s_ui.lora_key_ta     = lora_field(scroll, "KEY", "base64, AQ== = default", 44, 560);
    s_ui.lora_hops_lbl   = lora_stepper(scroll, "HOP LIMIT", lora_hops_step, "-", "+");

    deck_section(scroll, "THIS NODE");
    s_ui.lora_long_ta  = lora_field(scroll, "LONG NAME", "blank = DECK//OS xxxx", 39, 420);
    s_ui.lora_short_ta = lora_field(scroll, "SHORT NAME", "4 chars", 4, 140);

    lv_obj_t *btns = row_box(scroll, 72);
    lv_obj_set_style_pad_column(btns, 12, 0);
    lv_obj_t *apply = deck_button(btns, "APPLY", g_font.disp_s);
    lv_obj_add_event_cb(apply, lora_apply_clicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *defs = deck_button(btns, "MS48 DEFAULTS", g_font.mono_s);
    lv_obj_add_event_cb(defs, lora_defaults_clicked, LV_EVENT_CLICKED, nullptr);
    s_ui.lora_msg_lbl = wrap_label(scroll, g_font.mono_s, g_pal.label);
    lora_msg(g_pal.label, "Receives everything on this channel. Role CLIENT_MUTE: never relays.");

    /* Touch-only (no keyboard attached): an on-screen one, shown for whichever field has focus. */
    if (!hal_kbd_present()) {
        lv_obj_t *kb = lv_keyboard_create(col);
        lv_obj_set_size(kb, LV_PCT(100), LV_PCT(40));
        lv_group_remove_obj(kb);
        lv_obj_add_flag(kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(kb, lora_kb_done, LV_EVENT_READY, nullptr);
        lv_obj_add_event_cb(kb, lora_kb_done, LV_EVENT_CANCEL, nullptr);
        s_ui.lora_kb = kb;
    }

    lora_fill_fields();
    lora_refresh();
}

void rebuild_manager(void)
{
    if (!s_ui.radio_root) return;
    s_ui.radio_sub = RADIO_MANAGER;
    lv_obj_clean(s_ui.radio_root);
    s_ui.mgr_status_lbl = nullptr;
    forget_lora_widgets();

    s_ui.saved_n = settings_get_saved(s_saved_buf, SETTINGS_MAX_SAVED);
    saved_device_t active;
    bool           have_active = settings_get_active(&active);

    lv_obj_t *col = col_box(s_ui.radio_root);
    lv_obj_set_height(col, LV_PCT(100));
    source_switch(col);
    if (mesh_backend_source() == MESH_SRC_LORA) {
        build_lora_panel(col);
        return;
    }
    deck_section(col, "SAVED RADIOS");
    s_ui.mgr_status_lbl = deck_label(col, g_font.mono_s, g_pal.dim, "");

    if (s_ui.saved_n == 0) {
        lv_obj_t *msg = deck_label(col, g_font.mono_m, g_pal.dim, "No saved radios. Tap SCAN FOR DEVICES below.");
        lv_obj_set_width(msg, LV_PCT(100));
        lv_label_set_long_mode(msg, LV_LABEL_LONG_MODE_WRAP);
    } else {
        lv_obj_t *list = deck_box(col);
        lv_obj_set_width(list, LV_PCT(100));
        lv_obj_set_flex_grow(list, 1);
        lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
        /* lv_obj_hit_test() bails out immediately without CLICKABLE, regardless of
     * SCROLLABLE -- deck_box()/deck_panel() strip both, so touch can never
     * register on this container (let alone drag-scroll it) without this. */
    lv_obj_add_flag(list, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
        lv_obj_set_scroll_dir(list, LV_DIR_VER);
        for (uint32_t i = 0; i < s_ui.saved_n; i++) {
            bool is_active = have_active && memcmp(active.addr, s_saved_buf[i].addr, 6) == 0;

            lv_obj_t *row = row_box(list, 64);
            hairline_bottom(row);
            lv_obj_set_style_pad_column(row, 10, 0);

            lv_obj_t *rc = deck_box(row);
            lv_obj_set_flex_grow(rc, 1);
            lv_obj_set_flex_flow(rc, LV_FLEX_FLOW_COLUMN);
            deck_label(rc, g_font.mono_m, g_pal.text, s_saved_buf[i].name[0] ? s_saved_buf[i].name : "Meshtastic");
            char addr[20];
            fmt_addr(s_saved_buf[i].addr, addr, sizeof(addr));
            deck_label(rc, g_font.mono_s, g_pal.dim, addr);

            if (is_active) {
                deck_chip(row, "ACTIVE", g_pal.ok);
            } else {
                lv_obj_t *cb = deck_button(row, "CONNECT", g_font.mono_s);
                lv_obj_add_event_cb(cb, mgr_connect_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            }
            lv_obj_t *fb = deck_button(row, "FORGET", g_font.mono_s);
            lv_obj_add_event_cb(fb, mgr_forget_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        }
    }

    lv_obj_t *foot = row_box(col, 72);
    lv_obj_set_flex_align(foot, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *scan_btn = deck_button(foot, "SCAN FOR DEVICES", g_font.disp_s);
    lv_obj_add_event_cb(scan_btn, scan_clicked, LV_EVENT_CLICKED, nullptr);
}

void disco_row_clicked(lv_event_t *e)
{
    uint32_t i = (uint32_t)(intptr_t)lv_event_get_user_data(e);
    if (i >= s_ui.scan_n) return;
    snprintf(s_ui.pin_name, sizeof(s_ui.pin_name), "%s", s_scan_buf[i].name);

    char pin[8];
    if (s_scan_buf[i].saved && settings_is_saved(s_scan_buf[i].addr, pin))
        ble_transport_connect(s_scan_buf[i].addr, (uint32_t)atoi(pin));
    else
        ble_transport_connect(s_scan_buf[i].addr, 0); /* prompt when the radio asks */
    radio_show(RADIO_MANAGER);                          /* PIN keypad appears via CONN_ENTER_PIN if needed */
}

void disco_back_clicked(lv_event_t *)
{
    ble_transport_scan_stop();   /* else the scan runs forever and auto-reconnect is dead until reboot */
    radio_show(RADIO_MANAGER);
}
void disco_rescan_clicked(lv_event_t *)
{
    ble_transport_scan();
    rebuild_discovery();
}

void rebuild_discovery(void)
{
    if (!s_ui.radio_root) return;
    s_ui.radio_sub = RADIO_DISCO;
    lv_obj_clean(s_ui.radio_root);
    s_ui.mgr_status_lbl = nullptr;
    forget_lora_widgets();

    s_ui.scan_n         = app_state_copy_scan(s_scan_buf, APP_MAX_SCAN);
    s_ui.last_scan_gen   = app_state_scan_gen();

    lv_obj_t *col = col_box(s_ui.radio_root);
    lv_obj_set_height(col, LV_PCT(100));

    lv_obj_t *hdr = row_box(col, 48);
    lv_obj_set_style_pad_column(hdr, 10, 0);
    lv_obj_t *back = deck_button(hdr, "BACK", g_font.mono_s);
    lv_obj_add_event_cb(back, disco_back_clicked, LV_EVENT_CLICKED, nullptr);
    deck_label(hdr, g_font.disp_s, g_pal.accent, "DISCOVER");
    lv_obj_t *spacer = deck_box(hdr);
    lv_obj_set_flex_grow(spacer, 1);
    lv_obj_t *rescan = deck_button(hdr, "RESCAN", g_font.mono_s);
    lv_obj_add_event_cb(rescan, disco_rescan_clicked, LV_EVENT_CLICKED, nullptr);

    if (s_ui.scan_n == 0) {
        deck_label(col, g_font.mono_m, g_pal.dim, "Scanning for Meshtastic radios...");
        return;
    }

    lv_obj_t *list = deck_box(col);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    /* lv_obj_hit_test() bails out immediately without CLICKABLE, regardless of
     * SCROLLABLE -- deck_box()/deck_panel() strip both, so touch can never
     * register on this container (let alone drag-scroll it) without this. */
    lv_obj_add_flag(list, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    for (uint32_t i = 0; i < s_ui.scan_n; i++) {
        lv_obj_t *row = row_box(list, 60);
        hairline_bottom(row);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, disco_row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *rc = deck_box(row);
        lv_obj_set_flex_grow(rc, 1);
        lv_obj_set_flex_flow(rc, LV_FLEX_FLOW_COLUMN);
        deck_label(rc, g_font.mono_m, g_pal.text, s_scan_buf[i].name[0] ? s_scan_buf[i].name : "Meshtastic");
        char addr[20];
        fmt_addr(s_scan_buf[i].addr, addr, sizeof(addr));
        deck_label(rc, g_font.mono_s, g_pal.dim, addr);

        if (s_scan_buf[i].saved) deck_chip(row, "PAIRED", g_pal.ok);

        char rssi[12];
        snprintf(rssi, sizeof(rssi), "%d", s_scan_buf[i].rssi);
        deck_label(row, g_font.mono_s, g_pal.dim, rssi);
    }
}

void submit_pin(void)
{
    if (!s_ui.pin_ta) return;
    const char *t = lv_textarea_get_text(s_ui.pin_ta);
    if (t && t[0]) ble_transport_submit_pin((uint32_t)atoi(t));
}

void pin_ready_cb(lv_event_t *) { submit_pin(); }
void pin_connect_clicked(lv_event_t *) { submit_pin(); }
void pin_cancel_clicked(lv_event_t *)
{
    ble_transport_cancel();
    radio_show(RADIO_MANAGER);
}

void build_pin(void)
{
    if (!s_ui.radio_root) return;
    s_ui.radio_sub = RADIO_PIN;
    lv_obj_clean(s_ui.radio_root);
    s_ui.mgr_status_lbl = nullptr;
    forget_lora_widgets();

    lv_obj_t *col = col_box(s_ui.radio_root);
    lv_obj_set_height(col, LV_PCT(100));
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 14, 0);

    char title[48];
    snprintf(title, sizeof(title), "PAIR %s", s_ui.pin_name[0] ? s_ui.pin_name : "RADIO");
    deck_label(col, g_font.disp_s, g_pal.text, title);
    deck_label(col, g_font.mono_s, g_pal.dim, "Code shown on your radio (or 123456 if unset)");

    lv_obj_t *ta = lv_textarea_create(col);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_accepted_chars(ta, "0123456789");
    lv_textarea_set_max_length(ta, 6);
    lv_obj_set_width(ta, 240);
    lv_obj_set_style_text_font(ta, g_font.disp_m, 0);
    lv_obj_set_style_text_align(ta, LV_TEXT_ALIGN_CENTER, 0);
    lv_group_add_obj(deck_input_group(), ta);
    lv_obj_add_event_cb(ta, pin_ready_cb, LV_EVENT_READY, nullptr);
    s_ui.pin_ta = ta;

    lv_obj_t *kb = lv_keyboard_create(col);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_NUMBER);
    lv_obj_set_size(kb, LV_PCT(90), 260);
    lv_keyboard_set_textarea(kb, ta);
    lv_group_remove_obj(kb);
    lv_obj_add_event_cb(kb, pin_ready_cb, LV_EVENT_READY, nullptr);
    s_ui.pin_kb = kb;

    lv_obj_t *btns = row_box(col, 56);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 16, 0);
    lv_obj_t *cancel = deck_button(btns, "CANCEL", g_font.mono_m);
    lv_obj_add_event_cb(cancel, pin_cancel_clicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *connect = deck_button(btns, "CONNECT", g_font.mono_m);
    lv_obj_add_event_cb(connect, pin_connect_clicked, LV_EVENT_CLICKED, nullptr);

    lv_group_focus_obj(ta);
}

void radio_show(int sub)
{
    switch (sub) {
        case RADIO_DISCO: rebuild_discovery(); break;
        case RADIO_PIN: build_pin(); break;
        default: rebuild_manager(); break;
    }
}

void ensure_radio_root(void)
{
    lv_obj_t *rr = deck_box(s_ui.body);
    lv_obj_set_size(rr, LV_PCT(100), LV_PCT(100));
    s_ui.radio_root = rr;
}

/* The radio drives PIN entry: pop the keypad up whenever it asks
 * (CONN_ENTER_PIN), from any view, and leave it once pairing advances. */
void radio_refresh(const app_snapshot_t *snap)
{
    bool in_pin = (s_ui.view == VIEW_RADIO && s_ui.radio_sub == RADIO_PIN);
    if (snap->state == CONN_ENTER_PIN && !in_pin) {
        s_ui.view = VIEW_RADIO;
        for (int i = 0; i < MESH_UI_VIEW_COUNT; i++) {
            if (!s_ui.nav_btn[i]) continue;
            if (i == VIEW_RADIO) lv_obj_add_state(s_ui.nav_btn[i], LV_STATE_CHECKED);
            else lv_obj_remove_state(s_ui.nav_btn[i], LV_STATE_CHECKED);
        }
        if (s_ui.body) {
            lv_obj_clean(s_ui.body);
            s_ui.nodes_list = s_ui.nodes_count_lbl = nullptr;
            s_ui.chat_list = s_ui.chat_input = s_ui.chat_send_btn = s_ui.chat_kb = nullptr;
            s_ui.radio_root = s_ui.mgr_status_lbl = s_ui.pin_ta = s_ui.pin_kb = nullptr;
            forget_lora_widgets();
            s_ui.gps_root = s_ui.gps_mark = nullptr;
            s_ui.gps_centered_once = false;
            ensure_radio_root();
            build_pin();
        }
        return;
    }
    if (snap->state != CONN_ENTER_PIN && in_pin) {
        radio_show(RADIO_MANAGER);
        return;
    }

    if (s_ui.view != VIEW_RADIO) return;
    if (s_ui.radio_sub == RADIO_MANAGER && s_ui.lora_state_lbl) {
        lora_refresh();
    } else if (s_ui.radio_sub == RADIO_MANAGER && s_ui.mgr_status_lbl) {
        char line[64];
        if (snap->state == CONN_READY) snprintf(line, sizeof(line), "CONNECTED: %s", snap->my_long);
        else if (snap->state == CONN_NO_DEVICE) snprintf(line, sizeof(line), "NO DEVICE");
        else snprintf(line, sizeof(line), "%s", snap->stage);
        lv_label_set_text(s_ui.mgr_status_lbl, line);
    } else if (s_ui.radio_sub == RADIO_DISCO) {
        uint32_t gen = app_state_scan_gen();
        if (gen != s_ui.last_scan_gen) rebuild_discovery();
    }
}

/* ---- GPS ---- */
/* No background map: a blank, pannable scatter of mesh node positions
 * relative to your own, each labeled with its short name and distance.
 * Plain equirectangular-ish projection (longitude scaled by cos(center
 * latitude) so it isn't squashed east-west) -- there's no tile/zoom concept
 * to carry, so this intentionally doesn't use real-world map math. */

void draw_dot(lv_layer_t *layer, int32_t cx, int32_t cy)
{
    int32_t r = 5;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color      = g_pal.ok;
    d.bg_opa        = LV_OPA_COVER;
    d.radius        = LV_RADIUS_CIRCLE;
    d.border_width  = 1;
    d.border_color  = g_pal.bg;
    d.border_opa    = LV_OPA_COVER;
    lv_area_t a     = {cx - r, cy - r, cx + r, cy + r};
    lv_draw_rect(layer, &d, &a);
}

/* My own position: a scope/reticle (two concentric rings, a center dot, and
 * four crosshair ticks) instead of a plain dot, so "where I am" reads
 * instantly among a cluster of plain node dots. */
/* is_estimate: warn-colored instead of accent-colored, so an approximated
 * position (see gps_resolve_self) is never visually confused with a real
 * GPS fix. */
void draw_target(lv_layer_t *layer, int32_t cx, int32_t cy, bool is_estimate)
{
    lv_color_t col = is_estimate ? g_pal.warn : g_pal.accent;

    lv_draw_rect_dsc_t ring;
    lv_draw_rect_dsc_init(&ring);
    ring.bg_opa        = LV_OPA_TRANSP;
    ring.radius        = LV_RADIUS_CIRCLE;
    ring.border_color  = col;
    ring.border_opa    = LV_OPA_COVER;
    ring.border_width  = 2;

    lv_area_t outer = {cx - 15, cy - 15, cx + 15, cy + 15};
    lv_draw_rect(layer, &ring, &outer);
    lv_area_t inner = {cx - 9, cy - 9, cx + 9, cy + 9};
    lv_draw_rect(layer, &ring, &inner);

    lv_draw_rect_dsc_t dot;
    lv_draw_rect_dsc_init(&dot);
    dot.bg_color = col;
    dot.bg_opa   = LV_OPA_COVER;
    dot.radius   = LV_RADIUS_CIRCLE;
    lv_area_t center = {cx - 3, cy - 3, cx + 3, cy + 3};
    lv_draw_rect(layer, &dot, &center);

    lv_draw_line_dsc_t ln;
    lv_draw_line_dsc_init(&ln);
    ln.color = col;
    ln.width = 2;
    ln.opa   = LV_OPA_COVER;
    const int32_t ticks[4][4] = {
        {0, -19, 0, -26}, {0, 19, 0, 26}, {-19, 0, -26, 0}, {19, 0, 26, 0},
    };
    for (int i = 0; i < 4; i++) {
        ln.p1.x = cx + ticks[i][0]; ln.p1.y = cy + ticks[i][1];
        ln.p2.x = cx + ticks[i][2]; ln.p2.y = cy + ticks[i][3];
        lv_draw_line(layer, &ln);
    }
}

/* Great-circle distance in miles (haversine). */
double gps_distance_miles(double lat1, double lon1, double lat2, double lon2)
{
    const double R_MI = 3958.8;
    double rlat1 = lat1 * M_PI / 180.0, rlat2 = lat2 * M_PI / 180.0;
    double dlat  = rlat2 - rlat1;
    double dlon  = (lon2 - lon1) * M_PI / 180.0;
    double a     = sin(dlat / 2) * sin(dlat / 2) + cos(rlat1) * cos(rlat2) * sin(dlon / 2) * sin(dlon / 2);
    return R_MI * 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
}

/* "Where am I": my own node's real GPS fix if the radio has one, else an
 * estimate averaged from whichever nodes with a position are currently the
 * *closest available* by hop count. Ideally that's hops==0 (heard
 * directly), but a direct neighbor isn't always in the node DB at any given
 * moment -- rather than require exactly 0 and fail whenever that's briefly
 * empty, find the minimum hop count actually present among positioned nodes
 * and average that nearest tier. Nodes with no valid hop count are excluded
 * from that tier (unknown distance, don't dilute a "nearby" estimate with
 * them) unless NO node has valid hop info at all, in which case hop-based
 * filtering is impossible and every positioned node is used as a last
 * resort. *out_is_estimate tells the caller which case this was. Returns
 * false if neither a fix nor any position is available at all. */
bool gps_resolve_self(const node_rec_t *nodes, uint32_t n, uint32_t my_num,
                       double *out_lat, double *out_lon, bool *out_is_estimate)
{
    for (uint32_t i = 0; i < n; i++) {
        const node_rec_t *r = &nodes[i];
        if (r->num == my_num && r->has_position && r->position.has_loc) {
            *out_lat         = r->position.lat_i * 1e-7;
            *out_lon         = r->position.lon_i * 1e-7;
            *out_is_estimate = false;
            return true;
        }
    }

    int min_hops = -1;
    for (uint32_t i = 0; i < n; i++) {
        const node_rec_t *r = &nodes[i];
        if (!r->has_position || !r->position.has_loc || !r->hops_valid) continue;
        if (min_hops < 0 || r->hops < min_hops) min_hops = r->hops;
    }

    double   sum_lat = 0, sum_lon = 0;
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < n; i++) {
        const node_rec_t *r = &nodes[i];
        if (!r->has_position || !r->position.has_loc) continue;
        if (min_hops >= 0 && (!r->hops_valid || r->hops != min_hops)) continue; /* keep only the nearest known tier */
        sum_lat += r->position.lat_i * 1e-7;
        sum_lon += r->position.lon_i * 1e-7;
        cnt++;
    }
    if (cnt == 0) return false;
    *out_lat         = sum_lat / cnt;
    *out_lon         = sum_lon / cnt;
    *out_is_estimate = true;
    return true;
}

/* Marker overlay: projects every known position (self + other nodes) to
 * screen pixels around gps_center_lat/lon and draws a dot plus a
 * name+distance label, same draw-event shape as deck_panel's panel_event.
 * nodes_buf/gps_node_n/gps_my_num are refreshed once per tick by refresh_cb
 * (position updates don't bump app_state_nodes_gen()). */
void gps_draw_event(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_DRAW_MAIN) return;
    if (!s_ui.nodes_buf || s_ui.gps_px_per_deg <= 0) return;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t   *obj   = lv_event_get_target_obj(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int32_t vw = lv_area_get_width(&a);
    int32_t vh = lv_area_get_height(&a);
    double  cos_lat = cos(s_ui.gps_center_lat * M_PI / 180.0);

    bool   has_self = false, self_is_estimate = false;
    double self_lat = 0, self_lon = 0;
    has_self = gps_resolve_self(s_ui.nodes_buf, s_ui.gps_node_n, s_ui.gps_my_num,
                                 &self_lat, &self_lon, &self_is_estimate);

    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.font  = g_font.mono_s;
    ld.color = g_pal.text;

    /* "Me" is drawn once, separately -- it's either my own node's real fix
     * or a synthesized estimate that isn't any particular node's position,
     * so it doesn't fit the per-node loop below. */
    if (has_self) {
        double  dlat = self_lat - s_ui.gps_center_lat;
        double  dlon = (self_lon - s_ui.gps_center_lon) * cos_lat;
        int32_t sx   = vw / 2 + (int32_t)lround(dlon * s_ui.gps_px_per_deg);
        int32_t sy   = vh / 2 - (int32_t)lround(dlat * s_ui.gps_px_per_deg);
        /* Left bound is wider than the right: the label only extends
         * rightward from the dot (offset 29, up to 150 wide), so a dot just
         * off the left edge can still have most of its label on-screen. */
        if (sx >= -190 && sx <= vw + 60 && sy >= -40 && sy <= vh + 40) {
            draw_target(layer, a.x1 + sx, a.y1 + sy, self_is_estimate);
            char label[48];
            snprintf(label, sizeof(label), "%s", self_is_estimate ? "YOU (~est)" : "YOU");
            lv_area_t ta = {a.x1 + sx + 29, a.y1 + sy - 8, a.x1 + sx + 179, a.y1 + sy + 10};
            ld.text = label;
            lv_draw_label(layer, &ld, &ta);
        }
    }

    for (uint32_t i = 0; i < s_ui.gps_node_n; i++) {
        const node_rec_t *n = &s_ui.nodes_buf[i];
        if (n->num == s_ui.gps_my_num) continue; /* drawn above if it had a real fix */
        /* has_position only means "this NodeInfo included a Position
         * submessage" -- Meshtastic sends one with lat_i=lon_i=0 before a
         * GPS fix. has_loc is the actual "these coordinates are real" flag. */
        if (!n->has_position || !n->position.has_loc) continue;
        double lat = n->position.lat_i * 1e-7;
        double lon = n->position.lon_i * 1e-7;

        double dlat = lat - s_ui.gps_center_lat;
        double dlon = (lon - s_ui.gps_center_lon) * cos_lat;
        int32_t sx  = vw / 2 + (int32_t)lround(dlon * s_ui.gps_px_per_deg);
        int32_t sy  = vh / 2 - (int32_t)lround(dlat * s_ui.gps_px_per_deg);
        /* Left bound wider than the right -- see the "YOU" marker's comment
         * above; same reasoning for the name+distance label here. */
        if (sx < -170 || sx > vw + 60 || sy < -40 || sy > vh + 40) continue;

        draw_dot(layer, a.x1 + sx, a.y1 + sy);

        char def_long[24], def_short[8];
        mesh_default_names(n->num, def_long, sizeof(def_long), def_short, sizeof(def_short));
        const char *name = (n->has_user && n->short_name[0]) ? n->short_name : def_short;
        char label[48];
        if (has_self)
            /* A ~ prefix when "me" is itself an estimate: the distance is
             * only as good as that guess, and it can jump as the nearest
             * hop tier changes tick to tick -- don't show it as precise. */
            snprintf(label, sizeof(label), "%s %s%.1fmi", name, self_is_estimate ? "~" : "",
                     gps_distance_miles(self_lat, self_lon, lat, lon));
        else          snprintf(label, sizeof(label), "%s", name);
        lv_area_t ta = {a.x1 + sx + 9, a.y1 + sy - 8, a.x1 + sx + 159, a.y1 + sy + 10};
        ld.text = label;
        lv_draw_label(layer, &ld, &ta);
    }
}

/* Live 1:1 drag: convert the pixel delta straight to a lat/lon delta at the
 * current scale and redraw. No grid/tiles to reposition, so there's nothing
 * to rebuild -- just move the projection's reference point. */
void gps_press_event(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_PRESSING || s_ui.gps_px_per_deg <= 0) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t v;
    lv_indev_get_vect(indev, &v);
    if (v.x == 0 && v.y == 0) return;

    double cos_lat = cos(s_ui.gps_center_lat * M_PI / 180.0);
    if (cos_lat < 0.01) cos_lat = 0.01; /* guard division below for the lon update this tick */
    s_ui.gps_center_lon -= (double)v.x / s_ui.gps_px_per_deg / cos_lat;
    s_ui.gps_center_lat += (double)v.y / s_ui.gps_px_per_deg;
    /* Clamp well short of the poles: past ~85 deg, cos(lat) in the NEXT
     * tick's longitude scaling (and in gps_draw_event's projection) heads
     * to 0 or negative, which would make horizontal pan run away and
     * silently mirror east/west instead of just stopping. */
    if (s_ui.gps_center_lat > 85.0) s_ui.gps_center_lat = 85.0;
    if (s_ui.gps_center_lat < -85.0) s_ui.gps_center_lat = -85.0;
    if (s_ui.gps_mark) lv_obj_invalidate(s_ui.gps_mark);
}

/* Initial center + scale: gps_resolve_self's real-fix-or-nearby-estimate,
 * else the centroid of every node that has reported a position (a
 * whole-mesh view when nothing closer is known), else left unresolved. The
 * scale is auto-fit so every known position lands within ~42% of the
 * viewport's shorter dimension, capped at a sane local-mesh radius so one
 * far-off outlier (e.g. an MQTT-bridged node continents away) can't
 * collapse the whole view down to overlapping dots -- refined by panning
 * either way. Reuses nodes_buf (the same PSRAM scratch buffer NODES uses;
 * the two views are mutually exclusive).
 *
 * gps_centered_once only latches once a center was actually resolvable
 * (either tier, or at least one positioned node for the centroid); called
 * again by refresh_cb every tick until then, so a GPS tab opened before any
 * position has arrived (e.g. mid-sync) catches up instead of sitting
 * stuck on whatever it guessed the one time it ran. */
void gps_init_center(void)
{
    if (s_ui.gps_centered_once || !s_ui.nodes_buf || !s_ui.gps_root) return;

    app_snapshot_t snap;
    app_state_snapshot(&snap);
    uint32_t n = app_state_copy_nodes(s_ui.nodes_buf, APP_MAX_NODES);
    s_ui.gps_node_n = n;
    s_ui.gps_my_num = snap.my_num;

    double lat, lon;
    bool   is_estimate;
    bool   resolved = gps_resolve_self(s_ui.nodes_buf, n, snap.my_num, &lat, &lon, &is_estimate);
    uint32_t cnt = 0;
    if (!resolved) {
        double   sum_lat = 0, sum_lon = 0;
        for (uint32_t i = 0; i < n; i++) {
            const node_rec_t *r = &s_ui.nodes_buf[i];
            if (!r->has_position || !r->position.has_loc) continue;
            sum_lat += r->position.lat_i * 1e-7;
            sum_lon += r->position.lon_i * 1e-7;
            cnt++;
        }
        if (cnt == 0) return; /* nothing to center on yet; retry next tick */
        lat = sum_lat / cnt;
        lon = sum_lon / cnt;
        ESP_LOGI(TAG, "gps: centering on centroid of %lu positioned nodes (no self fix/estimate yet)",
                 (unsigned long)cnt);
    } else {
        ESP_LOGI(TAG, "gps: self %s at lat=%.5f lon=%.5f", is_estimate ? "ESTIMATE" : "FIX", lat, lon);
    }
    s_ui.gps_centered_once = true;
    s_ui.gps_center_lat    = lat;
    s_ui.gps_center_lon    = lon;

    double cos_lat   = cos(lat * M_PI / 180.0);
    double max_delta = 0.01; /* floor: avoids an absurd zoom when points coincide */
    for (uint32_t i = 0; i < n; i++) {
        const node_rec_t *r = &s_ui.nodes_buf[i];
        if (!r->has_position || !r->position.has_loc) continue;
        double dlat = fabs(r->position.lat_i * 1e-7 - lat);
        double dlon = fabs(r->position.lon_i * 1e-7 - lon) * cos_lat;
        if (dlat > max_delta) max_delta = dlat;
        if (dlon > max_delta) max_delta = dlon;
    }
    const double kMaxLocalDelta = 0.5; /* ~35-55 miles depending on latitude */
    if (max_delta > kMaxLocalDelta) max_delta = kMaxLocalDelta;

    lv_obj_update_layout(s_ui.gps_root); /* just created this tick; width/height aren't resolved yet otherwise */
    int32_t vw = lv_obj_get_width(s_ui.gps_root);
    int32_t vh = lv_obj_get_height(s_ui.gps_root);
    if (vw <= 0) vw = 1280;
    if (vh <= 0) vh = 600;
    double px_per_deg = ((double)(vw < vh ? vw : vh) * 0.42) / max_delta;
    if (px_per_deg < 50.0) px_per_deg = 50.0;
    if (px_per_deg > 200000.0) px_per_deg = 200000.0;
    s_ui.gps_px_per_deg = px_per_deg;
}

/* Scale gps_px_per_deg in place around whatever's currently centered --
 * there's no tile grid to rebuild anymore, just a redraw. */
void gps_zoom_in_clicked(lv_event_t *)
{
    if (s_ui.gps_px_per_deg <= 0) return;
    s_ui.gps_px_per_deg *= 1.3;
    if (s_ui.gps_px_per_deg > 200000.0) s_ui.gps_px_per_deg = 200000.0;
    if (s_ui.gps_mark) lv_obj_invalidate(s_ui.gps_mark);
}

void gps_zoom_out_clicked(lv_event_t *)
{
    if (s_ui.gps_px_per_deg <= 0) return;
    s_ui.gps_px_per_deg /= 1.3;
    if (s_ui.gps_px_per_deg < 10.0) s_ui.gps_px_per_deg = 10.0;
    if (s_ui.gps_mark) lv_obj_invalidate(s_ui.gps_mark);
}

void build_gps_view(lv_obj_t *parent)
{
    lv_obj_t *root = deck_box(parent);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    s_ui.gps_root = root;

    /* Single draw+touch surface: no background to render, so there's
     * nothing else under it. CLICKABLE (not SCROLLABLE) -- panning is
     * hand-rolled in gps_press_event, not LVGL's scroll engine. */
    lv_obj_t *mark = deck_box(root);
    lv_obj_set_size(mark, LV_PCT(100), LV_PCT(100));
    lv_obj_add_flag(mark, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(mark, gps_draw_event, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(mark, gps_press_event, LV_EVENT_PRESSING, nullptr);
    s_ui.gps_mark = mark;

    lv_obj_t *zoom_col = deck_box(root);
    lv_obj_set_flex_flow(zoom_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(zoom_col, 8, 0);
    lv_obj_align(zoom_col, LV_ALIGN_BOTTOM_RIGHT, -8, -8);
    lv_obj_t *zin = deck_button(zoom_col, "+", g_font.disp_s);
    lv_obj_add_event_cb(zin, gps_zoom_in_clicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *zout = deck_button(zoom_col, "-", g_font.disp_s);
    lv_obj_add_event_cb(zout, gps_zoom_out_clicked, LV_EVENT_CLICKED, nullptr);

    gps_init_center();
}

/* ---- top-level view switch ---- */

void highlight_nav(int v)
{
    for (int i = 0; i < MESH_UI_VIEW_COUNT; i++) {
        if (!s_ui.nav_btn[i]) continue;
        if (i == v) lv_obj_add_state(s_ui.nav_btn[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(s_ui.nav_btn[i], LV_STATE_CHECKED);
    }
}

void clear_body_children(void)
{
    if (!s_ui.body) return;
    lv_obj_clean(s_ui.body);
    s_ui.nodes_list = s_ui.nodes_count_lbl = nullptr;
    s_ui.chat_list = s_ui.chat_input = s_ui.chat_send_btn = s_ui.chat_kb = nullptr;
    s_ui.radio_root = s_ui.mgr_status_lbl = s_ui.pin_ta = s_ui.pin_kb = nullptr;
    forget_lora_widgets();
    s_ui.gps_root = s_ui.gps_mark = nullptr;
    s_ui.gps_centered_once = false;
}

void set_view(int v)
{
    if (v < 0 || v > VIEW_GPS || !s_ui.body) return;
    /* Leaving Discovery by switching tabs (not just the RADIO back button)
     * must not leave the open-ended scan running behind the new view. */
    if (s_ui.view == VIEW_RADIO && s_ui.radio_sub == RADIO_DISCO) ble_transport_scan_stop();
    s_ui.view = v;
    highlight_nav(v);
    clear_body_children();
    switch (v) {
        case VIEW_NODES:
            build_nodes_view(s_ui.body);
            rebuild_nodes();
            s_ui.last_node_gen = app_state_nodes_gen();
            break;
        case VIEW_CHAT: build_chat_view(s_ui.body); break;
        case VIEW_RADIO:
            ensure_radio_root();
            rebuild_manager();
            break;
        case VIEW_GPS: build_gps_view(s_ui.body); break;
        default: break;
    }
}

void nav_clicked_cb(lv_event_t *e) { set_view((int)(intptr_t)lv_event_get_user_data(e)); }

/* ---- refresh timer: the only app_state -> UI channel ---- */

void refresh_cb(lv_timer_t *)
{
    app_snapshot_t snap;
    app_state_snapshot(&snap);
    update_status_strip(&snap);

    if (s_ui.view == VIEW_NODES && s_ui.nodes_list) {
        uint32_t gen = app_state_nodes_gen();
        if (gen != s_ui.last_node_gen) {
            rebuild_nodes();
            s_ui.last_node_gen = gen;
        }
    }

    append_messages();
    if (s_ui.view == VIEW_CHAT) update_send_enabled(&snap);

    if (s_ui.view == VIEW_GPS && s_ui.gps_mark && s_ui.nodes_buf) {
        gps_init_center(); /* no-op once centered; retries if opened before any position arrived */
        /* Position updates don't bump app_state_nodes_gen(), so just re-copy
         * unconditionally every tick (cheap: <=APP_MAX_NODES node_rec_t). */
        s_ui.gps_node_n = app_state_copy_nodes(s_ui.nodes_buf, APP_MAX_NODES);
        s_ui.gps_my_num = snap.my_num;
        lv_obj_invalidate(s_ui.gps_mark);
    }

    radio_refresh(&snap);
}

} // namespace

/* ---- public API (mesh_ui.h contract) ---- */

void mesh_ui_start(lv_obj_t *parent)
{
    s_ui = MeshUiState{};
    s_ui.last_node_gen = 0xFFFFFFFFu;
    s_ui.last_scan_gen = 0xFFFFFFFFu;

    s_ui.nodes_buf = (node_rec_t *)heap_caps_malloc(sizeof(node_rec_t) * APP_MAX_NODES, MALLOC_CAP_SPIRAM);
    if (!s_ui.nodes_buf) ESP_LOGE(TAG, "node scratch buffer alloc failed (%u bytes)",
                                   (unsigned)(sizeof(node_rec_t) * APP_MAX_NODES));

    lv_obj_t *root = deck_box(parent);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    s_ui.root = root;

    /* status strip */
    lv_obj_t *sb = row_box(root, 64);
    hairline_bottom(sb);
    lv_obj_set_style_pad_hor(sb, 16, 0);
    lv_obj_set_style_pad_column(sb, 14, 0);

    lv_obj_t *chip = deck_panel(sb, DECK_CUT_BR, 6);
    lv_obj_set_size(chip, LV_SIZE_CONTENT, LV_SIZE_CONTENT); /* see add_bubble()'s comment */
    lv_obj_set_style_pad_hor(chip, 10, 0);
    lv_obj_set_style_pad_ver(chip, 4, 0);
    s_ui.conn_chip = chip;
    s_ui.conn_lbl  = deck_label(chip, g_font.mono_s, g_pal.warn, "BOOT");

    lv_obj_t *idcol = deck_box(sb);
    lv_obj_set_flex_flow(idcol, LV_FLEX_FLOW_COLUMN);
    s_ui.my_long_lbl = deck_label(idcol, g_font.mono_m, g_pal.text, "No device");
    s_ui.my_id_lbl   = deck_label(idcol, g_font.mono_s, g_pal.dim, "not connected");

    lv_obj_t *spacer = deck_box(sb);
    lv_obj_set_flex_grow(spacer, 1);

    s_ui.count_row = deck_icon_text(sb, ICON_LAN, "0", g_font.mono_m, g_pal.dim);

    /* nav row */
    lv_obj_t *nav = row_box(root, 56);
    lv_obj_set_style_pad_hor(nav, 16, 0);
    lv_obj_set_style_pad_column(nav, 10, 0);
    static const char *kNavText[MESH_UI_VIEW_COUNT] = {"NODES", "CHAT", "RADIO", "GPS"};
    for (int i = 0; i < MESH_UI_VIEW_COUNT; i++) {
        lv_obj_t *b = deck_button(nav, kNavText[i], g_font.disp_s);
        lv_obj_add_event_cb(b, nav_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_ui.nav_btn[i] = b;
    }

    /* body: cleared and rebuilt on every view switch */
    lv_obj_t *body = deck_box(root);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    s_ui.body = body;

    set_view(VIEW_NODES);

    s_ui.timer = lv_timer_create(refresh_cb, 500, nullptr);
    ESP_LOGI(TAG, "mesh UI built");
}

void mesh_ui_exit(void)
{
    if (s_ui.timer) {
        lv_timer_delete(s_ui.timer);
        s_ui.timer = nullptr;
    }
}

void mesh_ui_stop(void)
{
    if (s_ui.nodes_buf) heap_caps_free(s_ui.nodes_buf);
    s_ui = MeshUiState{};
}

bool mesh_ui_key(const deck_key_t *k)
{
    if (!s_ui.root || !k) return false;
    if (k->mods & (DECK_MOD_CTRL | DECK_MOD_ALT)) return false;
    if (editing_focused()) return false; /* let text fields (PIN / chat) take it */
    /* deck_input.h only names HID_1, HID_9 and HID_0 individually; '2' and '3'
     * sit at HID_1 + 1 / + 2 in the same contiguous top-row run. */
    switch (k->code) {
        case HID_1: set_view(VIEW_NODES); return true;
        case HID_1 + 1: set_view(VIEW_CHAT); return true;
        case HID_1 + 2: set_view(VIEW_RADIO); return true;
        case HID_1 + 3: set_view(VIEW_GPS); return true;
        default: return false;
    }
}

bool mesh_ui_back(void)
{
    if (!s_ui.root) return false;
    if (s_ui.view == VIEW_RADIO) {
        if (s_ui.radio_sub == RADIO_PIN) {
            ble_transport_cancel();
            radio_show(RADIO_MANAGER);
            return true;
        }
        if (s_ui.radio_sub == RADIO_DISCO) {
            radio_show(RADIO_MANAGER);
            return true;
        }
        return false; /* at the manager's top level: let the shell leave the app */
    }
    return false;
}
