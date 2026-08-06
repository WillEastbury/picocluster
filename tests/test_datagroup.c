/*
 * test_datagroup.c — unit tests for the data-group assignment card codec
 * (datagroup.{c,h}) and the capsule "kind" TLV round-trip (capsule.{c,h}).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "capsule.h"
#include "datagroup.h"

static void test_datagroup_roundtrip(void) {
    datagroup_t d = {0};
    d.flags = DATAGROUP_FLAG_ASSIGNED;
    d.epoch = 7;
    strcpy(d.group, "db");
    strcpy(d.primary_node, "node-a");
    strcpy(d.primary_host, "127.0.0.1");
    d.primary_port = 18080;
    strcpy(d.repl_prefix, "/repl/");
    d.num_followers = 2;
    strcpy(d.followers[0].node_id, "node-b");
    strcpy(d.followers[0].host, "127.0.0.2");
    strcpy(d.followers[1].node_id, "node-c");
    strcpy(d.followers[1].host, "127.0.0.3");
    assert(datagroup_validate(&d) == NULL);

    uint8_t buf[512]; size_t len = 0;
    assert(datagroup_encode(&d, buf, sizeof buf, &len) == 0);

    datagroup_t o;
    assert(datagroup_decode(buf, len, &o) == 0);
    assert(o.flags == d.flags);
    assert(o.epoch == 7);
    assert(strcmp(o.group, "db") == 0);
    assert(strcmp(o.primary_node, "node-a") == 0);
    assert(strcmp(o.primary_host, "127.0.0.1") == 0);
    assert(o.primary_port == 18080);
    assert(strcmp(o.repl_prefix, "/repl/") == 0);
    assert(o.num_followers == 2);
    assert(datagroup_is_primary(&o, "node-a"));
    assert(!datagroup_is_primary(&o, "node-b"));
    assert(datagroup_is_follower(&o, "node-b"));
    assert(datagroup_is_follower(&o, "node-c"));
    assert(!datagroup_is_follower(&o, "node-a"));

    /* Card id is stable and matches the capsule id derivation. */
    assert(datagroup_card_id("db") == capsule_card_id("db"));
    assert(datagroup_card_id("db") != 0);
}

static void test_datagroup_validation(void) {
    datagroup_t d = {0};
    d.flags = DATAGROUP_FLAG_ASSIGNED;
    d.epoch = 1;
    strcpy(d.group, "db");
    strcpy(d.primary_node, "node-a");
    strcpy(d.primary_host, "127.0.0.1");
    d.primary_port = 8080;
    strcpy(d.repl_prefix, "/repl/");

    assert(datagroup_validate(&d) == NULL);

    /* Zero port rejected. */
    datagroup_t bad = d; bad.primary_port = 0;
    assert(datagroup_validate(&bad) != NULL);

    /* Prefix must start with '/'. */
    bad = d; strcpy(bad.repl_prefix, "repl");
    assert(datagroup_validate(&bad) != NULL);

    /* A follower duplicating the primary is rejected. */
    bad = d; bad.num_followers = 1;
    strcpy(bad.followers[0].node_id, "node-a");
    strcpy(bad.followers[0].host, "127.0.0.9");
    assert(datagroup_validate(&bad) != NULL);

    /* Truncated buffer fails to decode. */
    uint8_t buf[512]; size_t len = 0;
    assert(datagroup_encode(&d, buf, sizeof buf, &len) == 0);
    datagroup_t o;
    assert(datagroup_decode(buf, len - 1, &o) != 0);
    /* Corrupt magic fails. */
    uint8_t bad_magic[512]; memcpy(bad_magic, buf, len); bad_magic[0] ^= 0xFF;
    assert(datagroup_decode(bad_magic, len, &o) != 0);
}

static void test_capsule_kind(void) {
    capsule_t c = {0};
    c.flags = CAPSULE_FLAG_ENABLED;
    c.kind = CAPSULE_KIND_PICOWEB;
    c.uid = 12000; c.gid = 12000;
    strcpy(c.name, "db");
    strcpy(c.wwwroot, "/srv/www");
    strcpy(c.exec, "/usr/local/bin/picoweb");
    strcpy(c.volume, "/var/lib/db/%NODE%");
    c.num_listeners = 1;
    c.listeners[0].proto = CAPSULE_PROTO_HTTP;
    c.listeners[0].port = 18080;
    strcpy(c.listeners[0].host, "db.local");
    assert(capsule_validate(&c) == NULL);

    uint8_t buf[4096]; size_t len = 0;
    assert(capsule_encode(&c, buf, sizeof buf, &len) == 0);

    capsule_t o;
    assert(capsule_decode(buf, len, &o) == 0);
    assert(o.kind == CAPSULE_KIND_PICOWEB);
    assert(strcmp(o.volume, "/var/lib/db/%NODE%") == 0);

    /* A generic capsule (kind unset) round-trips with kind 0. */
    capsule_t g = c;
    g.kind = CAPSULE_KIND_GENERIC;
    assert(capsule_encode(&g, buf, sizeof buf, &len) == 0);
    assert(capsule_decode(buf, len, &o) == 0);
    assert(o.kind == CAPSULE_KIND_GENERIC);

    /* Out-of-range kind is rejected by validation. */
    capsule_t bad = c; bad.kind = 42;
    assert(capsule_validate(&bad) != NULL);
}

int main(void) {
    test_datagroup_roundtrip();
    test_datagroup_validation();
    test_capsule_kind();
    printf("datagroup tests: OK\n");
    return 0;
}
