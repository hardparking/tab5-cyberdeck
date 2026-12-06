/*
 * MESH: UI for the Meshtastic BLE client (ported behavior reference:
 * Tab5-Meshtastic's main/ui/ui_shell.cpp). This file owns only the screen —
 * state (app_state.h), the saved-device store (settings.h) and the BLE
 * transport (ble_transport.h) are someone else's module; this file just
 * reads and commands them.
 *
 * Three views reachable by nav button or key '1'/'2'/'3':
 *   NODES  scrolling list of heard mesh nodes
 *   CHAT   the primary-channel broadcast log + composer
 *   RADIO  device manager -> discovery -> PIN entry (onboarding)
 *
 * A single 500 ms lv_timer (created in mesh_ui_start, deleted in
 * mesh_ui_exit) is the only app_state -> UI channel: it redraws the status
 * strip every tick, rebuilds the node list only when its generation counter
 * changes, appends newly-arrived chat messages, and drives the RADIO view's
 * live bits (PIN auto-popup, manager status line, discovery refresh).
 */

#include "mesh_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_state.h"
#include "ble_transport.h"
#include "settings.h"

#include "deck_attr.h"
#include "deck_hal.h"
#include "deck_icons.h"
#include "deck_input.h"
#include "deck_theme.h"
#include "deck_widgets.h"

namespace {

const char *TAG = "mesh_ui";

enum { VIEW_NODES = 0, VIEW_CHAT = 1, VIEW_RADIO = 2 };
enum { RADIO_MANAGER = 0, RADIO_DISCO = 1, RADIO_PIN = 2 };

struct MeshUiState {
    lv_obj_t *root     = nullptr;
    lv_obj_t *body     = nullptr;
    lv_obj_t *nav_btn[3] = {nullptr, nullptr, nullptr};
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

    const char *sn = (n->has_user && n->short_name[0]) ? n->short_name : "?";
    lv_obj_t   *badge = deck_label(row, g_font.mono_m, n->has_user ? g_pal.text : g_pal.dim, sn);
    lv_obj_set_width(badge, 56);

    lv_obj_t *name = deck_label(row, g_font.mono_m, g_pal.text, n->has_user ? n->long_name : "(unknown node)");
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
    app_snapshot_t snap;
    app_state_snapshot(&snap);
    if (snap.state != CONN_READY) return; /* belt-and-suspenders: button is also disabled */
    const char *t = lv_textarea_get_text(s_ui.chat_input);
    if (!t || !t[0]) return;
    ble_transport_send_text(t); /* transmits and local-echoes into the log */
    lv_textarea_set_text(s_ui.chat_input, "");
}

void ta_ready_cb(lv_event_t *) { do_send(); }
void send_clicked_cb(lv_event_t *) { do_send(); }

void update_send_enabled(const app_snapshot_t *snap)
{
    bool ready = (snap->state == CONN_READY);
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

void rebuild_manager(void)
{
    if (!s_ui.radio_root) return;
    s_ui.radio_sub = RADIO_MANAGER;
    lv_obj_clean(s_ui.radio_root);
    s_ui.mgr_status_lbl = nullptr;

    s_ui.saved_n = settings_get_saved(s_saved_buf, SETTINGS_MAX_SAVED);
    saved_device_t active;
    bool           have_active = settings_get_active(&active);

    lv_obj_t *col = col_box(s_ui.radio_root);
    lv_obj_set_height(col, LV_PCT(100));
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
        for (int i = 0; i < 3; i++) {
            if (!s_ui.nav_btn[i]) continue;
            if (i == VIEW_RADIO) lv_obj_add_state(s_ui.nav_btn[i], LV_STATE_CHECKED);
            else lv_obj_remove_state(s_ui.nav_btn[i], LV_STATE_CHECKED);
        }
        if (s_ui.body) {
            lv_obj_clean(s_ui.body);
            s_ui.nodes_list = s_ui.nodes_count_lbl = nullptr;
            s_ui.chat_list = s_ui.chat_input = s_ui.chat_send_btn = s_ui.chat_kb = nullptr;
            s_ui.radio_root = s_ui.mgr_status_lbl = s_ui.pin_ta = s_ui.pin_kb = nullptr;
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
    if (s_ui.radio_sub == RADIO_MANAGER && s_ui.mgr_status_lbl) {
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

/* ---- top-level view switch ---- */

void highlight_nav(int v)
{
    for (int i = 0; i < 3; i++) {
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
}

void set_view(int v)
{
    if (v < 0 || v > 2 || !s_ui.body) return;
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
    static const char *kNavText[3] = {"NODES", "CHAT", "RADIO"};
    for (int i = 0; i < 3; i++) {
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
