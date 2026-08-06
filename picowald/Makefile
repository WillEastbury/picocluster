# picowald — Linux picowal daemon
#
# Two build outputs from a single source tree:
#   bin/picowald        — daemon binary
#   lib/libpicowal.a    — same sources with -DPICOWAL_LIB, no main(),
#                         exposes picowal_open() + picowal_api_*
#
# Honours BIN_DIR / LIB_DIR overrides from the top-level Makefile.

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
LDFLAGS ?=
LDLIBS  ?= -pthread

BIN_DIR ?= $(CURDIR)/../bin
LIB_DIR ?= $(CURDIR)/../lib
OBJ_DIR := obj
LIBOBJ_DIR := obj-lib

# The daemon links libpwtls.a for hmac_sha256() — control-plane
# replication (raft.c) authenticates every packet with the same
# in-tree HMAC-SHA256 gossip uses. Crypto headers live in the
# picoweb/metalserver sibling checkout (same discovery rule as pwtls).
PICOWEB_DIR ?= $(if $(wildcard $(CURDIR)/../../picoweb/userspace),$(CURDIR)/../../picoweb,$(CURDIR)/../../metalserver)
CRY_SRC := $(PICOWEB_DIR)/userspace/crypto

# Sources that go into both the daemon and the library.
# datagroup.c (data-group assignment card codec) is shared: the daemon's
# fence check reads assignments, and picohost/picoproxy (linking
# libpicowal.a) write/read them.
COMMON_SRC := \
	src/card.c \
	src/datagroup.c \
	src/kv_file.c \
	src/picowal_api.c

# Daemon-only sources.
DAEMON_SRC := \
	src/main.c \
	src/udp_wal.c \
	src/admin_http.c \
	src/state_api.c \
	src/raft.c \
	src/raft_ctrl.c \
	src/fence_api.c \
	src/modes.c \
	$(COMMON_SRC)

# Library-only sources: picowal_client.c is the reusable client for
# picowald's Unix-domain state API (see include/picowal_client.h) —
# used by picohost and picoproxy so they never open state.db directly.
LIB_SRC := $(COMMON_SRC) src/picowal_client.c

DAEMON_OBJ := $(DAEMON_SRC:%.c=$(OBJ_DIR)/%.o)
LIB_OBJ    := $(LIB_SRC:%.c=$(LIBOBJ_DIR)/%.o)

BIN := $(BIN_DIR)/picowald
LIB := $(LIB_DIR)/libpicowal.a

# Daemon objects also need the crypto headers (hmac.h/sha256.h).
DAEMON_INCLUDES := -Iinclude -I$(CRY_SRC)

.PHONY: all lib clean test

all: $(BIN)

lib: $(LIB)

$(BIN): $(DAEMON_OBJ) $(LIB_DIR)/libpwtls.a | $(BIN_DIR)
	$(CC) $(LDFLAGS) -o $@ $(DAEMON_OBJ) $(LIB_DIR)/libpwtls.a $(LDLIBS)

$(LIB): $(LIB_OBJ) | $(LIB_DIR)
	$(AR) rcs $@ $^

# Build libpwtls.a on demand for standalone `make -C picowald`; the
# top-level Makefile builds it up front for a full tree build.
$(LIB_DIR)/libpwtls.a:
	$(MAKE) -C ../pwtls LIB_DIR=$(LIB_DIR)

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DAEMON_INCLUDES) -c $< -o $@

$(LIBOBJ_DIR)/%.o: %.c | $(LIBOBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DPICOWAL_LIB -Iinclude -c $< -o $@

$(OBJ_DIR) $(LIBOBJ_DIR) $(BIN_DIR) $(LIB_DIR):
	@mkdir -p $@

TEST_SOCK := /tmp/picowald-make-test.sock
TEST_DATA := $(OBJ_DIR)/test-state.db

$(OBJ_DIR)/test_state_api: ../tests/test_state_api.c $(LIB) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -Iinclude -o $@ ../tests/test_state_api.c $(LIB)

# test_raft.c #includes src/raft.c directly to drive the file-static
# replication engine (snapshot enumeration, leader step-down timing,
# persist_meta fault handling) without starting worker threads. It links
# the library-mode picowal (for the state machine) and libpwtls (HMAC).
$(OBJ_DIR)/test_raft: ../tests/test_raft.c $(LIB) $(LIB_DIR)/libpwtls.a | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(DAEMON_INCLUDES) -Isrc -o $@ ../tests/test_raft.c \
	    $(LIB) $(LIB_DIR)/libpwtls.a $(LDLIBS)

# Self-contained: brings up a scratch picowald instance, round-trips
# the state API against it (client happy-path, malformed requests,
# missing-card behaviour), then tears the daemon down by tracked PID.
# The socket must live outside the repo tree: AF_UNIX bind() fails
# with ENOTSUP on Windows-mounted (drvfs/9p) paths under WSL.
test: $(BIN) $(OBJ_DIR)/test_state_api $(OBJ_DIR)/test_raft
	$(OBJ_DIR)/test_raft
	@rm -f $(TEST_SOCK) $(TEST_DATA)
	@( $(BIN) --data $(TEST_DATA) --sock $(TEST_SOCK) & \
	   PID=$$!; \
	   trap 'kill $$PID 2>/dev/null; wait $$PID 2>/dev/null' EXIT; \
	   for i in 1 2 3 4 5 6 7 8 9 10; do \
	       [ -S $(TEST_SOCK) ] && break; sleep 0.3; \
	   done; \
	   $(OBJ_DIR)/test_state_api $(TEST_SOCK) )
	@rm -f $(TEST_SOCK) $(TEST_DATA)

clean:
	rm -rf $(OBJ_DIR) $(LIBOBJ_DIR) $(BIN) $(LIB)
