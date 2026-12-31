/*
 * Unit tests for apps/app_mesh/lora/lora_names.c: names survive a restart, and
 * asking for the missing ones stays within its airtime limits.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lora_names.h"

static int fails = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            fails++;                                                        \
        }                                                                   \
    } while (0)

#define SEC 1000000LL

static lora_names_t t, u;
static lora_ask_t   a;

static void test_names(void)
{
    memset(&t, 0, sizeof(t));
    CHECK(lora_names_get(&t, 7) == NULL);
    CHECK(lora_names_put(&t, 7, "Rooftop Relay", "ROOF"));
    CHECK(!lora_names_put(&t, 7, "Rooftop Relay", "ROOF")); /* nothing new: no write */
    CHECK(lora_names_put(&t, 7, "Rooftop Two", "ROOF"));
    CHECK(!lora_names_put(&t, 8, "", "X"));                 /* an empty name is no name */
    CHECK(t.n == 1 && strcmp(lora_names_get(&t, 7)->long_name, "Rooftop Two") == 0);

    char l[24];
    for (uint32_t i = 100; t.n < LORA_NAMES_MAX; i++) {
        snprintf(l, sizeof(l), "node %u", (unsigned)i);
        lora_names_put(&t, i, l, "n");
    }
    lora_names_put(&t, 7, "Rooftop Two", "ROOF"); /* announced again: now the newest */
    CHECK(lora_names_put(&t, 9999, "late", "l"));
    CHECK(t.n == LORA_NAMES_MAX);
    CHECK(lora_names_get(&t, 9999) && lora_names_get(&t, 7) && !lora_names_get(&t, 100));
}

static void test_file(const char *path)
{
    CHECK(lora_names_save(&t, path));
    CHECK(lora_names_save(&t, path)); /* replaces the old file */
    CHECK(lora_names_load(&u, path));
    CHECK(u.n == t.n && u.order == t.order && memcmp(u.e, t.e, sizeof(t.e)) == 0);

    CHECK(truncate(path, 500) == 0);
    CHECK(!lora_names_load(&u, path) && u.n == 0);
    FILE *f = fopen(path, "wb");
    fputs("not a name table at all", f);
    fclose(f);
    CHECK(!lora_names_load(&u, path) && u.n == 0);
    unlink(path);
    CHECK(!lora_names_load(&u, path) && u.n == 0);
}

static void test_ask(void)
{
    int     hops = -1;
    int64_t now  = 1000 * SEC;
    memset(&a, 0, sizeof(a));
    CHECK(lora_ask_next(&a, now, &hops) == 0);

    lora_ask_heard(&a, 1, 3, now);
    lora_ask_heard(&a, 2, 0, now);
    lora_ask_heard(&a, 3, 0, now + SEC);
    now += 2 * SEC;
    CHECK(lora_ask_next(&a, now, &hops) == 3 && hops == 0); /* nearest, then latest */
    lora_ask_sent(&a, 3, now);
    CHECK(lora_ask_next(&a, now + LORA_ASK_GAP_US - 1, &hops) == 0);
    now += LORA_ASK_GAP_US;
    CHECK(lora_ask_next(&a, now, &hops) == 2);
    lora_ask_named(&a, 2);
    CHECK(lora_ask_next(&a, now, &hops) == 1 && hops == 3);
    CHECK(lora_ask_next(&a, now + LORA_ASK_FRESH_US, &hops) == 0); /* gone quiet */
}

/* Two busy days: 40 nodes that never answer, heard all the time. */
static void test_ask_budget(void)
{
    memset(&a, 0, sizeof(a));
    int     hops, asks = 0, one = 0;
    int64_t last = -1;
    for (int64_t s = 0; s < 48 * 3600; s++) {
        int64_t now = s * SEC;
        if (s % 60 == 0)
            for (uint32_t i = 1; i <= 40; i++) lora_ask_heard(&a, i, (int)(i % 4), now);
        uint32_t num = lora_ask_next(&a, now, &hops);
        if (!num) continue;
        CHECK(last < 0 || now - last >= LORA_ASK_GAP_US);
        last = now;
        asks++;
        if (num == 5) one++;
        if (asks <= 40) CHECK(a.e[num - 1].tries == 0); /* everyone once before anyone twice */
        lora_ask_sent(&a, num, now);
    }
    CHECK(one == LORA_ASK_TRIES);
    CHECK(asks == 40 * LORA_ASK_TRIES);
}

int main(void)
{
    test_names();
    test_file("lora_names_test.dat");
    test_ask();
    test_ask_budget();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("lora_names_test: all passed\n");
    return 0;
}
