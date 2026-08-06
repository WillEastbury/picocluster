/*
 * test_raft.c — unit tests for picowald raft internals that the e2e
 * suite cannot cheaply reach:
 *
 *   1. Complete snapshot card enumeration — the snapshot WRITE path must
 *      never silently truncate a pack above the per-pack batch cap, and
 *      snapshot INSTALL must fully clear stale cards (drain, no cap
 *      truncation) and reload every snapshot card. Exercised with a low
 *      injectable cap (g_snap_pack_cap) so a handful of cards proves the
 *      >cap boundary instead of needing 8193.
 *
 *   2. Leader step-down timing — a freshly elected leader must not step
 *      down before its first heartbeats can land; step-down only after an
 *      election-timeout-scale loss of a voter majority.
 *
 *   3. persist_meta fault handling — a term/vote metadata write that does
 *      not reach disk must never result in a granted vote or an adopted
 *      term/candidacy; the node reverts and enters a degraded follower
 *      state.
 *
 * It #includes raft.c directly so it can drive the file-static engine
 * functions and inspect globals without starting any worker threads.
 *
 * Build:  cc -Iinclude -I<crypto> tests/test_raft.c lib/libpicowal.a \
 *            lib/libpwtls.a -pthread -o test_raft
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "raft.c"   /* whole engine; no main() in there */

static void rm_rf(const char *path) {
    char cmd[700];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", path);
    int rc = system(cmd);
    (void)rc;
}

static int count_cb(uint16_t pack, uint32_t card, void *ctx) {
    (void)pack; (void)card;
    (*(uint32_t *)ctx)++;
    return 0;
}

/* ---- 1. Snapshot enumeration: no truncation on write; full clear on
 *         install; every card reloaded — all with a deliberately tiny
 *         per-pack cap. --------------------------------------------- */
static void test_snapshot_enumeration(void) {
    char dir[] = "/tmp/pk-raft-snap-XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char dbpath[600];
    snprintf(g_dir, sizeof g_dir, "%s", dir);
    snprintf(g_meta_path, sizeof g_meta_path, "%s/meta", dir);
    snprintf(g_log_path,  sizeof g_log_path,  "%s/log",  dir);
    snprintf(g_snap_path, sizeof g_snap_path, "%s/snapshot", dir);
    snprintf(dbpath, sizeof dbpath, "%s/state.db", dir);

    g_sm = picowal_open(dbpath);
    assert(g_sm != NULL);

    /* Single-voter config so take_snapshot's captured membership decodes. */
    memset(&g_config, 0, sizeof g_config);
    memset(&g_snapshot_config, 0, sizeof g_snapshot_config);
    snprintf(g_node_id, sizeof g_node_id, "node-a");
    g_config.count = 1;
    g_config.m[0].role = CFG_VOTER;
    snprintf(g_config.m[0].node_id, sizeof g_config.m[0].node_id, "node-a");

    g_current_term = 1;
    g_snapshot_index = 0; g_snapshot_term = 0;
    g_commit_index = 0; g_applied_index = 0; g_log_count = 0;
    g_config_index = 0;

    /* A tiny cap forces the install/clear drain loop to iterate — and
     * makes N (=10) sit well above the cap so the write path is proven
     * capless too. */
    const uint32_t N = 10;
    g_snap_pack_cap = 3;

    for (uint32_t i = 0; i < N; i++) {
        char v[32];
        int vn = snprintf(v, sizeof v, "card-%u", i);
        assert(picowal_put(g_sm, 1, 100 + i, v, (uint32_t)vn) == PICOWAL_API_OK);
    }

    /* The enumeration hazard, made explicit: picowal_list() reports the
     * TRUE total but only fills up to the cap, so the old snapshot code
     * (which processed min(total, cap)) dropped every card past the cap.
     * picowal_foreach() — what the write path now uses — must visit them
     * all. cap=3 vs N=10 proves this without needing 8193 cards. */
    uint32_t filled[3];
    assert(picowal_list(g_sm, 1, filled, 3) == N);   /* true count, only 3 filled */
    uint32_t seen = 0;
    assert(picowal_foreach(g_sm, 1, count_cb, &seen) == 0);
    assert(seen == N);                               /* every card visited */

    /* A second pack, also present in the snapshot. */
    for (uint32_t i = 0; i < 4; i++) {
        char v[32];
        int vn = snprintf(v, sizeof v, "p2-%u", i);
        assert(picowal_put(g_sm, 2, 200 + i, v, (uint32_t)vn) == PICOWAL_API_OK);
    }

    /* One committed log entry so take_snapshot has something to compact. */
    uint64_t idx = 0;
    assert(append_entry_locked(RAFT_ENT_NOOP, 1, 0, 0, NULL, 0, &idx) == 0);
    assert(idx == 1);
    g_commit_index = 1; g_applied_index = 1;

    assert(take_snapshot_locked() == 0);
    assert(g_snapshot_index == 1);
    assert(g_log_count == 0);            /* log compacted */

    /* Diverge the state machine as a lagging follower would: add many
     * stale cards (more than the cap), drop a real one, corrupt another. */
    for (uint32_t i = 0; i < 8; i++)
        assert(picowal_put(g_sm, 1, 500 + i, "stale", 5) == PICOWAL_API_OK);
    assert(picowal_put(g_sm, 3, 42, "orphan-pack", 11) == PICOWAL_API_OK);
    assert(picowal_delete(g_sm, 1, 100) == PICOWAL_API_OK);
    assert(picowal_put(g_sm, 1, 101, "corrupted", 9) == PICOWAL_API_OK);

    /* Install the snapshot we just wrote. */
    uint64_t si = 0, stm = 0;
    assert(install_snapshot_file_locked(g_snap_path, &si, &stm) == 0);
    assert(si == 1 && stm == 1);

    /* Stale cards must be gone (full clear, no cap truncation). */
    for (uint32_t i = 0; i < 8; i++)
        assert(!picowal_exists(g_sm, 1, 500 + i));
    assert(!picowal_exists(g_sm, 3, 42));

    /* Every snapshot card restored with its correct value (no >cap
     * truncation on write or reload). */
    for (uint32_t i = 0; i < N; i++) {
        char v[32], want[32]; uint32_t vn = 0;
        int wn = snprintf(want, sizeof want, "card-%u", i);
        assert(picowal_get(g_sm, 1, 100 + i, v, sizeof v, &vn) == PICOWAL_API_OK);
        assert(vn == (uint32_t)wn && memcmp(v, want, vn) == 0);
    }
    for (uint32_t i = 0; i < 4; i++) {
        char v[32], want[32]; uint32_t vn = 0;
        int wn = snprintf(want, sizeof want, "p2-%u", i);
        assert(picowal_get(g_sm, 2, 200 + i, v, sizeof v, &vn) == PICOWAL_API_OK);
        assert(vn == (uint32_t)wn && memcmp(v, want, vn) == 0);
    }
    /* Exact counts: no missing, no extra. */
    assert(picowal_list(g_sm, 1, NULL, 0) == N);
    assert(picowal_list(g_sm, 2, NULL, 0) == 4);
    assert(picowal_list(g_sm, 3, NULL, 0) == 0);

    picowal_close(g_sm);
    g_sm = NULL;
    g_snap_pack_cap = RAFT_SNAP_MAX_CARDS_PER_PACK;
    rm_rf(dir);
    printf("test_snapshot_enumeration: OK (cap=3, %u cards round-tripped)\n", N);
}

/* ---- 2. Leader step-down timing. ---------------------------------- */
static void test_leader_stepdown_timing(void) {
    memset(&g_config, 0, sizeof g_config);
    memset(g_peers, 0, sizeof g_peers);
    snprintf(g_node_id, sizeof g_node_id, "node-a");

    g_config.count = 3;
    const char *ids[3] = { "node-a", "node-b", "node-c" };
    for (int i = 0; i < 3; i++) {
        g_config.m[i].role = CFG_VOTER;
        snprintf(g_config.m[i].node_id, sizeof g_config.m[i].node_id, "%s", ids[i]);
    }
    g_peers[0].used = true; snprintf(g_peers[0].node_id, sizeof g_peers[0].node_id, "node-b");
    g_peers[1].used = true; snprintf(g_peers[1].node_id, sizeof g_peers[1].node_id, "node-c");
    g_peers[0].last_ok_ms = 0;   /* never heard from since election */
    g_peers[1].last_ok_ms = 0;

    g_role = RAFT_ROLE_LEADER;
    g_elect_timeout_ms = 1000;

    uint64_t t0 = mono_ms();
    g_last_majority_ms = t0;      /* as become_leader_locked() seeds it */

    /* Freshly elected, no peer contact yet: must NOT step down early. */
    assert(leader_lost_majority_locked(t0 + 40)  == false);   /* one tick */
    assert(leader_lost_majority_locked(t0 + 250) == false);   /* one heartbeat */
    assert(leader_lost_majority_locked(t0 + 999) == false);   /* just under */

    /* A full election timeout with still no majority: step down. */
    assert(leader_lost_majority_locked(t0 + 1000) == true);
    assert(leader_lost_majority_locked(t0 + 5000) == true);

    /* A heartbeat lands (node-b fresh => self+b = majority of 3): stay
     * leader and refresh the last-majority stamp. */
    g_peers[0].last_ok_ms = mono_ms();
    uint64_t t1 = mono_ms();
    assert(leader_lost_majority_locked(t1 + 40) == false);
    assert(g_last_majority_ms >= t1);          /* refreshed */

    /* Lose the peer again: the grace window restarts from the refresh. */
    uint64_t base = g_last_majority_ms;
    g_peers[0].last_ok_ms = 0;
    assert(leader_lost_majority_locked(base + 999)  == false);
    assert(leader_lost_majority_locked(base + 1000) == true);

    printf("test_leader_stepdown_timing: OK\n");
}

/* Craft a RequestVote body: [term(8)][lastidx(8)][lastterm(8)][id(64)]. */
static void make_vote_body(uint8_t *body, uint64_t term, uint64_t lidx,
                           uint64_t lterm, const char *cand) {
    memset(body, 0, 88);
    wire_wr64(body, term);
    wire_wr64(body + 8, lidx);
    wire_wr64(body + 16, lterm);
    snprintf((char *)(body + 24), RAFT_NODE_ID_MAX + 1, "%s", cand);
}

/* ---- 3. persist_meta fault handling. ------------------------------ */
static void test_persist_fault_handling(void) {
    /* Point the meta path into a directory that does not exist so every
     * persist_meta_locked() call fails with the store otherwise healthy. */
    snprintf(g_meta_path, sizeof g_meta_path,
             "/tmp/pk-raft-nodir-%d/meta", (int)getpid());
    assert(persist_meta_locked() != 0);   /* fault injection is live */

    memset(g_peers, 0, sizeof g_peers);
    snprintf(g_node_id, sizeof g_node_id, "node-a");
    g_log_count = 0; g_snapshot_index = 0; g_snapshot_term = 0;

    uint8_t body[88], resp[64]; uint8_t rtype = 0;

    /* (a) Vote grant whose persist fails: must NOT grant, must revert the
     *     recorded vote, and must degrade. */
    g_degraded = false; g_role = RAFT_ROLE_FOLLOWER;
    g_current_term = 5; g_voted_for[0] = '\0';
    make_vote_body(body, 5, 0, 0, "node-cand");
    assert(handle_vote(false, body, sizeof body, resp, &rtype) == 9);
    assert(resp[8] == 0);                 /* not granted */
    assert(g_degraded == true);
    assert(g_voted_for[0] == '\0');       /* reverted */
    assert(g_current_term == 5);

    /* (b) Higher-term step-down whose persist fails: term must NOT be
     *     adopted (rolled back), no grant, degraded. */
    g_degraded = false; g_role = RAFT_ROLE_FOLLOWER;
    g_current_term = 5; g_voted_for[0] = '\0';
    make_vote_body(body, 7, 0, 0, "node-cand");
    assert(handle_vote(false, body, sizeof body, resp, &rtype) == 9);
    assert(resp[8] == 0);
    assert(g_current_term == 5);          /* term 7 not adopted */
    assert(g_degraded == true);

    /* (c) Candidacy whose persist fails: no term bump, stay follower,
     *     degraded. */
    g_degraded = false; g_role = RAFT_ROLE_FOLLOWER;
    g_current_term = 5; g_voted_for[0] = '\0';
    assert(become_candidate_locked() == -1);
    assert(g_current_term == 5);          /* reverted */
    assert(g_role == RAFT_ROLE_FOLLOWER);
    assert(g_voted_for[0] == '\0');
    assert(g_degraded == true);

    /* (d) Happy path: with a writable meta path the same vote is granted
     *     and durably recorded (no degradation). */
    char dir[] = "/tmp/pk-raft-meta-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    snprintf(g_meta_path, sizeof g_meta_path, "%s/meta", dir);
    g_degraded = false; g_role = RAFT_ROLE_FOLLOWER;
    g_current_term = 5; g_voted_for[0] = '\0'; g_meta_seq = 0;
    make_vote_body(body, 5, 0, 0, "node-cand");
    assert(handle_vote(false, body, sizeof body, resp, &rtype) == 9);
    assert(resp[8] == 1);                 /* granted */
    assert(!g_degraded);
    assert(strcmp(g_voted_for, "node-cand") == 0);
    rm_rf(dir);

    printf("test_persist_fault_handling: OK\n");
}

int main(void) {
    test_snapshot_enumeration();
    test_leader_stepdown_timing();
    test_persist_fault_handling();
    printf("ALL OK\n");
    return 0;
}
