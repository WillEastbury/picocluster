/*
 * datagroup_reconcile.c — see datagroup_reconcile.h.
 *
 * One background thread. Every RECONCILE_MS it asks the local picowald
 * (via the cluster link) whether this node is the Raft leader with
 * quorum; only then does it act. Acting means, for each clustered
 * picoweb capsule, computing the desired data-group assignment from the
 * placement targets ∩ gossip-alive members and committing it through the
 * state API (which routes the write through Raft). Non-leaders and a
 * leader that has lost quorum do nothing, so exactly one node ever
 * writes assignments and quorum loss freezes them.
 *
 * The primary is co-located with the Raft leader: the fence check
 * (picowald) is answered locally and requires the asking node to BE the
 * quorum-backed leader, so a writable primary must be that leader. The
 * reconciler runs on the leader, so it assigns the leader (itself) as
 * primary whenever the leader is a live placement target — which is the
 * normal case, since clustered picoweb volumes are placed on control
 * nodes. This keeps fencing forwarding-free and sound: a partitioned
 * ex-primary is, by definition, no longer the leader.
 */

#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "picowald.h"
#include "picowal_client.h"
#include "picohost.h"
#include "capsule.h"
#include "placement.h"
#include "datagroup.h"
#include "gossip.h"
#include "cluster_link.h"
#include "datagroup_reconcile.h"

#define RECONCILE_MS 1000

static pthread_t          g_thread;
static int                g_stopfd[2] = {-1, -1};
static volatile int       g_running = 0;
static picowal_client_t  *g_state;
static char               g_node_id[PLACEMENT_NODE_MAX + 1];

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/* A placement target counts as available only if gossip currently sees
 * it ALIVE (self is always alive). Never returns true for a suspect or
 * dead node. */
static bool node_alive(const picohost_gossip_member_view_t *members, int mcount,
                       const char *node_id) {
    for (int i = 0; i < mcount; i++) {
        if (strcmp(members[i].node_id, node_id) != 0) continue;
        if (members[i].is_self) return true;
        return members[i].state == GOSSIP_PEER_ALIVE;
    }
    return false;
}

/* picoweb's listening port for a capsule: the first listener's port,
 * else 8080. Same on every node (shared card). */
static uint16_t capsule_port(const capsule_t *c) {
    if (c->num_listeners > 0 && c->listeners[0].port) return c->listeners[0].port;
    return 8080;
}

/* Read a capsule's placement card. Returns true (and fills *p) only if a
 * valid placement with >=1 target exists for this capsule. */
static bool load_placement(uint32_t card_id, const char *name, placement_t *p) {
    uint8_t buf[4096]; uint32_t got = 0;
    if (picowal_client_get(g_state, PICOHOST_PACK_PLACEMENTS, card_id,
                           buf, sizeof buf, &got) != PICOWAL_API_OK)
        return false;
    if (placement_decode(buf, got, p) != 0) return false;
    if (strcmp(p->capsule, name) != 0) return false;
    return p->num_targets > 0;
}

/* Insertion-sort an array of node-id string pointers, ascending. */
static void sort_ids(const char **ids, int n) {
    for (int i = 1; i < n; i++) {
        const char *key = ids[i];
        int j = i - 1;
        while (j >= 0 && strcmp(ids[j], key) > 0) { ids[j + 1] = ids[j]; j--; }
        ids[j + 1] = key;
    }
}

/* Copy a placement host into a bounded data-group address field. Returns
 * false if it does not fit (clustered picoweb members must use a
 * numeric-ish address <= DATAGROUP_ADDR_MAX, matching gossip). */
static bool set_addr(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) return false;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return true;
}

/* Compute the desired assignment for one clustered picoweb capsule and
 * commit it if it differs from what is already committed. */
static void reconcile_capsule(const capsule_t *c,
                              const picohost_gossip_member_view_t *members, int mcount) {
    uint32_t cid = capsule_card_id(c->name);

    placement_t p;
    if (!load_placement(cid, c->name, &p)) return;   /* not clustered */

    /* Alive placement targets whose host fits the data-group address
     * field (deterministic order). */
    const placement_target_t *alive[PLACEMENT_TARGETS_MAX];
    const char *alive_ids[PLACEMENT_TARGETS_MAX];
    int nalive = 0;
    for (uint8_t i = 0; i < p.num_targets; i++) {
        if (strlen(p.targets[i].host) > DATAGROUP_ADDR_MAX) continue;
        if (node_alive(members, mcount, p.targets[i].node_id)) {
            alive[nalive] = &p.targets[i];
            alive_ids[nalive] = p.targets[i].node_id;
            nalive++;
        }
    }
    if (nalive == 0) return;   /* no live/representable target: freeze */

    /* Current committed assignment (raw bytes kept for change detection). */
    uint8_t curbuf[512]; uint32_t curlen = 0;
    datagroup_t cur;
    bool have_cur = picowal_client_get(g_state, PICO_PACK_DATAGROUPS, cid,
                                       curbuf, sizeof curbuf, &curlen) == PICOWAL_API_OK &&
                    datagroup_decode(curbuf, curlen, &cur) == 0 &&
                    strcmp(cur.group, c->name) == 0;

    bool cur_primary_alive = have_cur && node_alive(members, mcount, cur.primary_node);
    bool leader_is_placed = false;
    for (int j = 0; j < nalive; j++)
        if (strcmp(alive_ids[j], g_node_id) == 0) { leader_is_placed = true; break; }

    const char *primary;
    if (cur_primary_alive && strcmp(cur.primary_node, g_node_id) == 0) {
        primary = cur.primary_node;          /* stable, still leader-co-located */
    } else if (leader_is_placed) {
        primary = g_node_id;                 /* leader becomes primary (fenceable) */
    } else {
        const char *ids[PLACEMENT_TARGETS_MAX];
        for (int i = 0; i < nalive; i++) ids[i] = alive_ids[i];
        sort_ids(ids, nalive);
        primary = ids[0];                    /* fallback: smallest live target */
    }

    /* Build the desired assignment. */
    datagroup_t d;
    memset(&d, 0, sizeof d);
    d.flags = DATAGROUP_FLAG_ASSIGNED;
    snprintf(d.group, sizeof d.group, "%s", c->name);
    snprintf(d.primary_node, sizeof d.primary_node, "%s", primary);
    for (int i = 0; i < nalive; i++)
        if (strcmp(alive[i]->node_id, primary) == 0)
            (void)set_addr(d.primary_host, sizeof d.primary_host, alive[i]->host);
    d.primary_port = capsule_port(c);
    snprintf(d.repl_prefix, sizeof d.repl_prefix, "%s", "/repl/");

    /* Followers = live placed nodes except the primary, sorted. */
    const char *fids[PLACEMENT_TARGETS_MAX];
    int nf = 0;
    for (int i = 0; i < nalive; i++)
        if (strcmp(alive_ids[i], primary) != 0) fids[nf++] = alive_ids[i];
    sort_ids(fids, nf);
    for (int i = 0; i < nf && d.num_followers < DATAGROUP_FOLLOWERS_MAX; i++) {
        for (int j = 0; j < nalive; j++) {
            if (strcmp(alive[j]->node_id, fids[i]) == 0) {
                snprintf(d.followers[d.num_followers].node_id,
                         sizeof d.followers[d.num_followers].node_id, "%s", alive[j]->node_id);
                (void)set_addr(d.followers[d.num_followers].host,
                               sizeof d.followers[d.num_followers].host, alive[j]->host);
                d.num_followers++;
                break;
            }
        }
    }

    /* Epoch: bump only when the primary node changes (per spec). */
    bool primary_changed = !have_cur || strcmp(primary, cur.primary_node) != 0;
    d.epoch = !have_cur ? 1u : (primary_changed ? cur.epoch + 1u : cur.epoch);

    if (!d.primary_host[0]) return;   /* placement lacked a host for primary */

    uint8_t newbuf[512]; size_t newlen = 0;
    if (datagroup_encode(&d, newbuf, sizeof newbuf, &newlen) != 0) return;

    /* Only commit when something actually changed. */
    if (have_cur && curlen == newlen && memcmp(curbuf, newbuf, newlen) == 0)
        return;

    picowal_leader_hint_t hint;
    picowal_api_status_t st = picowal_client_put_ex(g_state, PICO_PACK_DATAGROUPS, cid,
                                                    newbuf, (uint32_t)newlen, &hint);
    if (st == PICOWAL_API_OK) {
        fprintf(stderr, "picohost: data-group '%s' epoch=%llu primary=%s (%s:%u) followers=%u\n",
                d.group, (unsigned long long)d.epoch, d.primary_node, d.primary_host,
                d.primary_port, d.num_followers);
    } else if (!hint.not_leader && !hint.no_quorum) {
        fprintf(stderr, "picohost: failed to commit data-group '%s' (status=%d)\n",
                d.group, (int)st);
    }
}

/* Delete assignments whose capsule is gone, no longer picoweb-kind,
 * disabled, or no longer has both a volume and a placement. */
static void gc_orphans(void) {
    uint32_t ids[512]; uint32_t n = 0;
    if (picowal_client_list(g_state, PICO_PACK_DATAGROUPS, ids, 512, &n) != PICOWAL_API_OK)
        return;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t buf[512]; uint32_t got = 0;
        if (picowal_client_get(g_state, PICO_PACK_DATAGROUPS, ids[i],
                               buf, sizeof buf, &got) != PICOWAL_API_OK)
            continue;
        datagroup_t d;
        if (datagroup_decode(buf, got, &d) != 0) continue;

        uint32_t cid = datagroup_card_id(d.group);
        bool keep = false;
        uint8_t cbuf[4096]; uint32_t clen = 0;
        if (picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, cid,
                               cbuf, sizeof cbuf, &clen) == PICOWAL_API_OK) {
            capsule_t c;
            if (capsule_decode(cbuf, clen, &c) == 0 &&
                strcmp(c.name, d.group) == 0 &&
                c.kind == CAPSULE_KIND_PICOWEB &&
                (c.flags & CAPSULE_FLAG_ENABLED) && c.volume[0]) {
                placement_t p;
                keep = load_placement(cid, c.name, &p);
            }
        }
        if (!keep) {
            picowal_leader_hint_t hint;
            picowal_client_delete_ex(g_state, PICO_PACK_DATAGROUPS, ids[i], &hint);
        }
    }
}

static void reconcile_once(void) {
    picohost_cluster_status_t cs;
    if (picohost_cluster_link_status(&cs) != 0) return;      /* clustering off / unreachable */
    if (!cs.enabled || cs.role != 3 /*leader*/ || !cs.have_quorum) return; /* freeze */

    picohost_gossip_member_view_t members[GOSSIP_MAX_MEMBERS];
    int mcount = 0;
    char owner[GOSSIP_NODE_ID_MAX + 1];
    if (picohost_gossip_snapshot(members, GOSSIP_MAX_MEMBERS, &mcount, owner) != 0)
        return;   /* no liveness view: freeze */

    uint32_t ids[512]; uint32_t n = 0;
    if (picowal_client_list(g_state, PICOHOST_PACK_CAPSULES, ids, 512, &n) != PICOWAL_API_OK)
        return;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t buf[4096]; uint32_t got = 0;
        if (picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, ids[i],
                               buf, sizeof buf, &got) != PICOWAL_API_OK)
            continue;
        capsule_t c;
        if (capsule_decode(buf, got, &c) != 0) continue;
        if (c.kind != CAPSULE_KIND_PICOWEB) continue;
        if (!(c.flags & CAPSULE_FLAG_ENABLED)) continue;
        if (!c.volume[0]) continue;
        reconcile_capsule(&c, members, mcount);
    }
    gc_orphans();
}

static void *reconcile_thread(void *arg) {
    (void)arg;
    struct pollfd pfd = { .fd = g_stopfd[0], .events = POLLIN };
    while (g_running) {
        reconcile_once();
        int r = poll(&pfd, 1, RECONCILE_MS);
        if (r > 0 && (pfd.revents & POLLIN)) break;
    }
    return NULL;
}

int picohost_datagroup_reconcile_start(picowal_client_t *state, const char *node_id) {
    if (g_running) { errno = EALREADY; return -1; }
    if (!state || !node_id || !node_id[0]) { errno = EINVAL; return -1; }
    g_state = state;
    snprintf(g_node_id, sizeof g_node_id, "%s", node_id);
    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) return -1;
    g_running = 1;
    if (pthread_create(&g_thread, NULL, reconcile_thread, NULL) != 0) {
        int e = errno; g_running = 0;
        close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1;
        errno = e; return -1;
    }
    return 0;
}

void picohost_datagroup_reconcile_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
}
