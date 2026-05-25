/*
 * test_kv_file.c — smoke test for picowal_open / put / get / delete /
 * list / create_random and slot-size persistence.
 *
 * Build:  cc -O2 -Iinclude tests/test_kv_file.c lib/libpicowal.a -o test_kv_file
 * Run:    ./test_kv_file
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "picowald.h"

#define DB "/tmp/picowald-test.db"

static void must_ok(picowal_api_status_t s, const char *what) {
    if (s != PICOWAL_API_OK) {
        fprintf(stderr, "FAIL: %s -> %d (errno=%d %s)\n",
                what, s, errno, strerror(errno));
        exit(1);
    }
}

int main(void) {
    unlink(DB);
    picowal_t *h = picowal_open(DB);
    if (!h) { perror("open"); return 1; }
    printf("opened %s slot_size=%u max_value=%u\n",
           DB, picowal_slot_size(h), picowal_max_value(h));

    /* Put a card. */
    const char *msg = "hello picowald";
    must_ok(picowal_put(h, 5, 42, msg, (uint32_t)strlen(msg)), "put 5/42");

    /* Get it back. */
    char buf[256];
    uint32_t n = 0;
    must_ok(picowal_get(h, 5, 42, buf, sizeof buf, &n), "get 5/42");
    assert(n == strlen(msg));
    assert(memcmp(buf, msg, n) == 0);
    printf("get 5/42 -> %u bytes ok\n", n);

    /* Overwrite. */
    must_ok(picowal_put(h, 5, 42, "world", 5), "overwrite 5/42");
    must_ok(picowal_get(h, 5, 42, buf, sizeof buf, &n), "get 5/42 v2");
    assert(n == 5);
    assert(memcmp(buf, "world", 5) == 0);
    printf("overwrite ok\n");

    /* List. */
    for (int i = 0; i < 10; i++) {
        char body[16];
        snprintf(body, sizeof body, "row-%d", i);
        must_ok(picowal_put(h, 5, 100 + i, body, (uint32_t)strlen(body)),
                "list-put");
    }
    uint32_t cards[64];
    uint32_t total = picowal_list(h, 5, cards, 64);
    printf("list pack 5 -> %u cards\n", total);
    assert(total == 11);

    /* Delete. */
    must_ok(picowal_delete(h, 5, 42), "delete 5/42");
    assert(!picowal_exists(h, 5, 42));
    picowal_api_status_t s = picowal_get(h, 5, 42, buf, sizeof buf, &n);
    assert(s == PICOWAL_API_NOT_FOUND);
    printf("delete ok\n");

    /* create_random. */
    uint32_t rc = 0;
    must_ok(picowal_create_random(h, 7, "rand", 4, &rc), "create_random");
    printf("create_random -> 7/%u\n", rc);
    assert(picowal_exists(h, 7, rc));

    /* Close + reopen + verify persistence. */
    picowal_close(h);
    h = picowal_open(DB);
    assert(h);
    must_ok(picowal_get(h, 5, 109, buf, sizeof buf, &n), "reopen get 5/109");
    assert(n == 5);
    assert(memcmp(buf, "row-9", 5) == 0);
    assert(!picowal_exists(h, 5, 42));  /* deleted card stays deleted */
    printf("reopen persistence ok\n");

    picowal_close(h);
    printf("ALL OK\n");
    return 0;
}
