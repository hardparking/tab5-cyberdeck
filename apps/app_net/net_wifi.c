/*
 * NET TOOLS > NETWORKS: every access point the deck's own Wi-Fi can see,
 * one row per BSSID; open one for its details.
 *
 * Split out of SENTINEL's WI-FI screens when the radio-board suite was
 * removed: CHANNELS, BEST CHANNEL, DRONES and CAPTURE all needed the board
 * and are gone with it. This screen never did (it fell back to the deck's
 * own active scan without the board); it keeps doing that, always.
 */
#include "net_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck_attr.h"
#include "deck_hal.h"
#include "deck_icons.h"
#include "deck_net.h"
#include "deck_theme.h"

#define ROWS_MAX  48
#define RESCAN_MS 30000

/* One access point. */
typedef struct {
    char     ssid[33], mac[18], sec[12];
    uint8_t  ch;
    int8_t   rssi;
    bool     open, weak, twin; /* twin: the same name exists with the opposite kind of security */
    bool     mine;             /* marked as the user's own: never flagged */
} ap_t;

static struct {
    lv_timer_t *timer;
    /* NETWORKS */
    sn_list_t list;
    lv_obj_t *summary;
    ap_t      ap[ROWS_MAX];
    int       n;
    int       shown[ROWS_MAX], shown_n; /* the rows listed: all, or only the flagged */
    bool      flagged_only;
    char      sel_mac[18];
    bool      detail, scanning;
    uint32_t  scanned_at;
    lv_obj_t *state, *v[6];
} s_wf DECK_PSRAM_BSS;

/* The networks marked as the user's own: up to eight addresses, oldest
 * first, kept in settings as "wifi_mine". Loaded when NETWORKS opens. */
#define MINE_MAX 8
static struct {
    uint8_t addr[MINE_MAX][6];
    int     n;
    bool    loaded;
} s_mine;

static bool mac_parse(const char *text, uint8_t out[6])
{
    unsigned b[6];
    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return false;
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)b[i];
    return true;
}

static void mine_load(void)
{
    if (s_mine.loaded) return;
    size_t len = sizeof(s_mine.addr);
    s_mine.n   = hal_cfg_get_blob("wifi_mine", s_mine.addr, &len) && len % 6 == 0 && len <= sizeof(s_mine.addr) ? (int)(len / 6) : 0;
    s_mine.loaded = true;
}

static int mine_find(const char *mac)
{
    uint8_t a[6];
    if (!mac_parse(mac, a)) return -1;
    for (int i = 0; i < s_mine.n; i++)
        if (memcmp(s_mine.addr[i], a, 6) == 0) return i;
    return -1;
}

static void mine_set(const char *mac, bool mine)
{
    uint8_t a[6];
    int     i = mine_find(mac);
    if (!mac_parse(mac, a) || (i >= 0) == mine) return;
    if (mine) {
        if (s_mine.n == MINE_MAX) { /* the oldest goes */
            memmove(s_mine.addr[0], s_mine.addr[1], sizeof(s_mine.addr[0]) * (MINE_MAX - 1));
            s_mine.n--;
        }
        memcpy(s_mine.addr[s_mine.n++], a, 6);
    } else {
        memmove(s_mine.addr[i], s_mine.addr[i + 1], sizeof(s_mine.addr[0]) * (size_t)(s_mine.n - 1 - i));
        s_mine.n--;
    }
    hal_cfg_set_blob("wifi_mine", s_mine.n ? s_mine.addr : NULL, (size_t)s_mine.n * 6);
}

static void net_render(void);

static void tick(lv_timer_t *t)
{
    (void)t;
    net_render();
}

static void net_list_build(void);

/* A bounded copy the compiler can see the bound of. */
static void copy(char *dst, size_t n, const char *src)
{
    size_t len = strnlen(src, n - 1);
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void aps_pull(void)
{
    static net_bss_t bss[ROWS_MAX];
    if (s_wf.scanning && net_scan_done()) {
        s_wf.scanning   = false;
        s_wf.scanned_at = lv_tick_get();
        s_wf.n          = (int)net_scan_bss(bss, ROWS_MAX);
        for (int i = 0; i < s_wf.n; i++) {
            ap_t *a = &s_wf.ap[i];
            memset(a, 0, sizeof(*a));
            copy(a->ssid, sizeof(a->ssid), bss[i].ssid);
            snprintf(a->mac, sizeof(a->mac), "%02X:%02X:%02X:%02X:%02X:%02X", bss[i].bssid[0], bss[i].bssid[1], bss[i].bssid[2], bss[i].bssid[3],
                     bss[i].bssid[4], bss[i].bssid[5]);
            copy(a->sec, sizeof(a->sec), bss[i].auth);
            a->ch = bss[i].channel, a->rssi = bss[i].rssi;
            a->open = !strcmp(bss[i].auth, "OPEN"), a->weak = !strcmp(bss[i].auth, "WEP") || !strcmp(bss[i].auth, "WPA");
        }
    } else if (!s_wf.scanning && (s_wf.scanned_at == 0 || lv_tick_elaps(s_wf.scanned_at) >= RESCAN_MS)) {
        s_wf.scanning = net_scan_start();
    }
    for (int i = 0; i < s_wf.n; i++) {
        ap_t *a = &s_wf.ap[i];
        a->twin = false;
        a->mine = mine_find(a->mac) >= 0;
        if (!a->ssid[0]) continue;
        for (int k = 0; k < s_wf.n; k++)
            if (k != i && !strcmp(s_wf.ap[k].ssid, a->ssid) && s_wf.ap[k].open != a->open) a->twin = true;
    }
}

/* An open copy of a protected name is the likely impostor; anything open or old is weak. */
static sn_level_t ap_level(const ap_t *a)
{
    if (a->mine) return SN_NOTE;
    return a->twin && a->open ? SN_ALERT : (a->twin || a->open || a->weak) ? SN_WARNING : SN_NOTE;
}

/* Which rows the list shows, in the order of the table. */
static void shown_update(void)
{
    s_wf.shown_n = 0;
    for (int i = 0; i < s_wf.n; i++)
        if (!s_wf.flagged_only || ap_level(&s_wf.ap[i]) != SN_NOTE) s_wf.shown[s_wf.shown_n++] = i;
}

static int ap_selected(void)
{
    for (int i = 0; i < s_wf.n; i++)
        if (!strcmp(s_wf.ap[i].mac, s_wf.sel_mac)) return i;
    return -1;
}

static void net_detail_render(void)
{
    int i = ap_selected();
    if (i < 0) {
        sn_set(s_wf.state, g_pal.label, "NO LONGER HEARD");
        for (int k = 0; k < 5; k++) sn_set(s_wf.v[k], g_pal.label, " ");
        return;
    }
    const ap_t *a = &s_wf.ap[i];
    sn_set(s_wf.state, lv_color_white(), "%s", a->ssid[0] ? a->ssid : "(HIDDEN NAME)");
    if (a->mine) sn_set(s_wf.v[0], g_pal.ok, "Marked as yours: never flagged.");
    else if (a->twin && a->open) sn_set(s_wf.v[0], g_pal.danger, "!! This name is protected on another access point and open here. This one may be an impostor.");
    else if (a->twin) sn_set(s_wf.v[0], g_pal.warn, "! An open copy of this name is nearby. Devices may join that one instead.");
    else if (a->open) sn_set(s_wf.v[0], g_pal.warn, "! Open: anyone nearby can read what is not encrypted some other way.");
    else if (a->weak) sn_set(s_wf.v[0], g_pal.warn, "! %s is old and can be broken.", a->sec);
    else sn_set(s_wf.v[0], g_pal.ok, "Nothing unusual about it.");
    sn_set(s_wf.v[1], g_pal.text, "SIGNAL    %d dBm (%s)", a->rssi, a->rssi >= -55 ? "STRONG" : a->rssi >= -70 ? "GOOD" : a->rssi >= -80 ? "WEAK" : "VERY WEAK");
    sn_set(s_wf.v[2], g_pal.text, "CHANNEL   %u (%u MHZ)", a->ch, a->ch <= 14 ? 2407u + 5u * a->ch : 5000u + 5u * a->ch);
    sn_set(s_wf.v[3], g_pal.text, "SECURITY  %s", a->sec);
    sn_set(s_wf.v[4], g_pal.text, "ADDRESS   %s", a->mac);
    sn_set(s_wf.v[5], g_pal.label, "From the deck's own Wi-Fi scan.");
}

static void net_mine(void);
static void net_filter(void);

static void net_list_render(void)
{
    shown_update();
    int sel = -1, k = ap_selected();
    for (int i = 0; i < s_wf.shown_n && sel < 0; i++)
        if (s_wf.shown[i] == k) sel = i;
    if (sel < 0) sel = s_wf.list.sel;
    sn_list_set(&s_wf.list, s_wf.shown_n, sel, s_wf.flagged_only ? "NOTHING FLAGGED" : s_wf.scanning ? "SCANNING..." : "NO NETWORKS FOUND");
    if (s_wf.shown_n) snprintf(s_wf.sel_mac, sizeof(s_wf.sel_mac), "%s", s_wf.ap[s_wf.shown[s_wf.list.sel]].mac);
    int open = 0, weak = 0, twins = 0, flagged = 0;
    for (int i = 0; i < s_wf.n; i++) {
        const ap_t *a = &s_wf.ap[i];
        if (a->open) open++;
        if (a->weak) weak++;
        if (a->twin && a->open) twins++;
        if (ap_level(a) != SN_NOTE) flagged++;
    }
    for (int r = 0; r < SN_LIST_ROWS; r++) {
        int row = sn_list_item(&s_wf.list, r);
        if (row < 0) continue;
        const ap_t *a   = &s_wf.ap[s_wf.shown[row]];
        sn_level_t  lvl = ap_level(a);
        sn_set(sn_list_text(&s_wf.list, r), a->mine ? g_pal.ok : lvl == SN_NOTE ? g_pal.text : sn_level_color(lvl), "%-4s %4d dBm   CH %-3u  %-6s  %s",
               a->mine ? "MINE" : sn_level_mark(lvl), a->rssi, a->ch, a->sec, a->ssid[0] ? a->ssid : "(hidden)");
    }
    if (s_wf.flagged_only) sn_set(s_wf.summary, flagged ? g_pal.warn : g_pal.label, "%d FLAGGED OF %d.   %d OPEN, %d WITH OLD SECURITY.", flagged, s_wf.n, open, weak);
    else if (twins) sn_set(s_wf.summary, g_pal.danger, "!! %d POSSIBLE IMPOSTOR%s.   %d OPEN, %d WITH OLD SECURITY, OF %d.", twins, twins == 1 ? "" : "S", open, weak, s_wf.n);
    else sn_set(s_wf.summary, g_pal.label, "%d NETWORKS, STRONGEST FIRST.   %d OPEN, %d WITH OLD SECURITY.", s_wf.n, open, weak);
    sn_action_label(net_filter, s_wf.flagged_only ? "SHOW: FLAGGED" : "SHOW: ALL");
    int c = ap_selected();
    sn_action_label(net_mine, c >= 0 && s_wf.ap[c].mine ? "NOT MINE" : "MINE");
    sn_action_enable(net_mine, c >= 0);
}

static void net_render(void)
{
    aps_pull();
    if (s_wf.detail) net_detail_render();
    else net_list_render();
}

static void net_open(int index)
{
    if (index < 0 || index >= s_wf.shown_n) return;
    snprintf(s_wf.sel_mac, sizeof(s_wf.sel_mac), "%s", s_wf.ap[s_wf.shown[index]].mac);
    s_wf.detail    = true;
    lv_obj_t *body = sn_body_reset();
    memset(&s_wf.list, 0, sizeof(s_wf.list));
    s_wf.state = sn_state(body);
    s_wf.v[0]  = sn_value(body);
    sn_heading(body, "DETAILS");
    for (int i = 1; i < 5; i++) s_wf.v[i] = sn_value(body);
    s_wf.v[5] = sn_note(body);
    net_detail_render();
}

static void net_rescan(void) { s_wf.scanned_at = 0; }

static void net_filter(void)
{
    s_wf.flagged_only = !s_wf.flagged_only;
    net_list_render();
}

static void net_mine(void)
{
    int c = ap_selected();
    if (c < 0) return;
    mine_set(s_wf.ap[c].mac, !s_wf.ap[c].mine);
    net_render();
}

static void net_list_build(void)
{
    lv_obj_t *body = sn_body_reset();
    s_wf.detail    = false;
    s_wf.state     = NULL;
    s_wf.summary   = sn_note(body);
    lv_label_set_long_mode(s_wf.summary, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(s_wf.summary, lv_font_get_line_height(g_font.mono_m));
    sn_list_build(&s_wf.list, body, net_open);
    sn_action(HID_LETTER('F'), "F", "SHOW: ALL", net_filter);
    sn_action(HID_LETTER('M'), "M", "MINE", net_mine);
    sn_action(HID_LETTER('R'), "R", "SCAN AGAIN", net_rescan);
    sn_help("Every access point in range, strongest first. Press Enter or tap a row for its details.\n\n"
            "!  means weak: open, or WEP or WPA, which can be broken.\n"
            "!! means the same name is protected on one access point and open on another. The open one may be an impostor "
            "set up to catch devices that remember the name.\n\n"
            "F shows only the flagged ones. M marks the chosen network as yours, and it is never flagged again (up to eight; "
            "the deck remembers them). R scans again right away.\n\n"
            "The deck's own Wi-Fi scans actively (it sends probe requests), so a network that answers nothing to probes "
            "may still not appear.");
    net_list_render();
}

static void net_build(lv_obj_t *body)
{
    (void)body;
    memset(&s_wf, 0, sizeof(s_wf));
    mine_load();
    aps_pull();
    net_list_build();
    s_wf.timer = lv_timer_create(tick, 500, NULL);
}

static void net_destroy(void)
{
    if (s_wf.timer) lv_timer_delete(s_wf.timer);
    s_wf.timer = NULL;
    memset(&s_wf.list, 0, sizeof(s_wf.list));
}

static bool net_back(void)
{
    if (!s_wf.detail) return false;
    net_list_build();
    return true;
}

static bool net_key(const deck_key_t *k)
{
    if (s_wf.detail) return false;
    if (!sn_list_key(&s_wf.list, k)) return false;
    if (!s_wf.detail && s_wf.shown_n) {
        snprintf(s_wf.sel_mac, sizeof(s_wf.sel_mac), "%s", s_wf.ap[s_wf.shown[s_wf.list.sel]].mac);
        net_list_render();
    }
    return true;
}

const sn_screen_t sn_networks_screen = {
    .name    = "NETWORKS",
    .purpose = "The networks in range. Open one to see if it can be trusted.",
    .quote   = "Speak, friend, and enter.", /* The Fellowship of the Ring */
    .icon    = ICON_WIFI,
    .build   = net_build,
    .destroy = net_destroy,
    .key     = net_key,
    .back    = net_back,
};
