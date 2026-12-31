/*
 * lora_names: see lora_names.h.
 */
#include "lora_names.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FILE_MAGIC 0x314E4D44u /* "DMN1" */

typedef struct {
    uint32_t magic;
    uint32_t entry_size;
    uint32_t n;
} file_hdr_t;

/* ---- names ---- */

const lora_name_t *lora_names_get(const lora_names_t *t, uint32_t num)
{
    for (uint32_t i = 0; i < t->n; i++)
        if (t->e[i].num == num) return &t->e[i];
    return NULL;
}

bool lora_names_put(lora_names_t *t, uint32_t num, const char *long_name, const char *short_name)
{
    if (num == 0 || long_name == NULL || long_name[0] == '\0') return false;

    lora_name_t in = {.num = num};
    snprintf(in.long_name, sizeof(in.long_name), "%s", long_name);
    snprintf(in.short_name, sizeof(in.short_name), "%s", short_name ? short_name : "");
    in.order = ++t->order;

    lora_name_t *e = (lora_name_t *)lora_names_get(t, num);
    if (e) {
        bool same = strcmp(e->long_name, in.long_name) == 0 && strcmp(e->short_name, in.short_name) == 0;
        *e        = in;
        return !same;
    }
    if (t->n < LORA_NAMES_MAX) {
        e = &t->e[t->n++];
    } else {
        e = &t->e[0];
        for (uint32_t i = 1; i < t->n; i++)
            if (t->e[i].order < e->order) e = &t->e[i];
    }
    *e = in;
    return true;
}

bool lora_names_load(lora_names_t *t, const char *path)
{
    memset(t, 0, sizeof(*t));
    FILE *f = fopen(path, "rb");
    if (f == NULL) return false;
    file_hdr_t h;
    bool ok = fread(&h, sizeof(h), 1, f) == 1 && h.magic == FILE_MAGIC && h.entry_size == sizeof(lora_name_t) &&
              h.n <= LORA_NAMES_MAX && fread(t->e, sizeof(lora_name_t), h.n, f) == h.n;
    fclose(f);
    if (!ok) {
        memset(t, 0, sizeof(*t));
        return false;
    }
    t->n = h.n;
    for (uint32_t i = 0; i < t->n; i++) {
        lora_name_t *e = &t->e[i];
        e->long_name[sizeof(e->long_name) - 1]   = '\0';
        e->short_name[sizeof(e->short_name) - 1] = '\0';
        if (e->order > t->order) t->order = e->order;
    }
    return true;
}

bool lora_names_save(const lora_names_t *t, const char *path)
{
    char tmp[128];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp)) return false;
    FILE *f = fopen(tmp, "wb");
    if (f == NULL) return false;
    const file_hdr_t h = {FILE_MAGIC, sizeof(lora_name_t), t->n};
    bool ok = fwrite(&h, sizeof(h), 1, f) == 1 && fwrite(t->e, sizeof(lora_name_t), t->n, f) == t->n;
    ok      = (fclose(f) == 0) && ok;
    if (!ok) {
        unlink(tmp);
        return false;
    }
    unlink(path); /* FAT rename() will not replace an existing file */
    return rename(tmp, path) == 0;
}

/* ---- asking ---- */

static lora_ask_node_t *ask_find(lora_ask_t *a, uint32_t num)
{
    for (uint32_t i = 0; i < a->n; i++)
        if (a->e[i].num == num) return &a->e[i];
    return NULL;
}

void lora_ask_heard(lora_ask_t *a, uint32_t num, int hops, int64_t now_us)
{
    lora_ask_node_t *e = ask_find(a, num);
    if (e == NULL) {
        if (num == 0 || a->n >= LORA_ASK_MAX) return;
        e  = &a->e[a->n++];
        *e = (lora_ask_node_t){.num = num};
    }
    e->hops     = (uint8_t)hops;
    e->heard_us = now_us;
}

void lora_ask_named(lora_ask_t *a, uint32_t num)
{
    lora_ask_node_t *e = ask_find(a, num);
    if (e) *e = a->e[--a->n];
}

uint32_t lora_ask_next(const lora_ask_t *a, int64_t now_us, int *hops)
{
    if (a->asked && now_us - a->last_us < LORA_ASK_GAP_US) return 0;
    const lora_ask_node_t *best = NULL;
    for (uint32_t i = 0; i < a->n; i++) {
        const lora_ask_node_t *e = &a->e[i];
        if (e->tries >= LORA_ASK_TRIES || now_us - e->heard_us > LORA_ASK_FRESH_US) continue;
        if (e->tries && now_us - e->asked_us < LORA_ASK_RETRY_US) continue;
        bool better = !best                     ? true
                      : e->tries != best->tries ? e->tries < best->tries
                      : e->hops != best->hops   ? e->hops < best->hops
                                                : e->heard_us > best->heard_us;
        if (better) best = e;
    }
    if (!best) return 0;
    *hops = best->hops;
    return best->num;
}

void lora_ask_sent(lora_ask_t *a, uint32_t num, int64_t now_us)
{
    a->asked   = true;
    a->last_us = now_us;
    lora_ask_node_t *e = ask_find(a, num);
    if (!e) return;
    e->tries++;
    e->asked_us = now_us;
}
