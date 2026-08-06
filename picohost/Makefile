# picohost — supervisor + Unix-socket control plane
#
# Links against libpicowal.a (built by picowald's Makefile) for
# picowal_client_* — the Unix-domain state API client. picohost never
# opens state.db itself; picowald is the sole owner/writer.
#
# Also links libpwtls.a (built by ../pwtls) for hmac_sha256() —
# membership-gossip packet authentication reuses metalserver's
# in-tree SHA-256/HMAC rather than adding a crypto dependency. The
# crypto headers (hmac.h/sha256.h) live in the picoweb/metalserver
# sibling checkout, same discovery rule as pwtls/Makefile.

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
LDFLAGS ?=
LDLIBS  ?= -pthread

BIN_DIR ?= $(CURDIR)/../bin
LIB_DIR ?= $(CURDIR)/../lib
OBJ_DIR := obj

PICOWEB_DIR ?= $(if $(wildcard $(CURDIR)/../../picoweb/userspace),$(CURDIR)/../../picoweb,$(CURDIR)/../../metalserver)
CRY_SRC := $(PICOWEB_DIR)/userspace/crypto

SRC := \
	src/main.c \
	src/capsule.c \
	src/cluster_bootstrap.c \
	src/cluster_link.c \
	src/control.c \
	src/datagroup_reconcile.c \
	src/dns_registration.c \
	src/dns_resolve.c \
	src/gossip.c \
	src/node_identity.c \
	src/placement.c \
	src/supervisor.c

OBJ := $(SRC:%.c=$(OBJ_DIR)/%.o)
BIN := $(BIN_DIR)/picohost

# Pick up the public picowal API header from picowald/include, and
# the pwtls crypto headers (hmac.h/sha256.h) for gossip.c.
INCLUDES := -Iinclude -I../picowald/include -I$(CRY_SRC)

.PHONY: all clean test
all: $(BIN)

$(BIN): $(OBJ) $(LIB_DIR)/libpicowal.a $(LIB_DIR)/libpwtls.a | $(BIN_DIR)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LIB_DIR)/libpicowal.a $(LIB_DIR)/libpwtls.a $(LDLIBS)

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ_DIR) $(BIN_DIR):
	@mkdir -p $@

$(OBJ_DIR)/test_placement: ../tests/test_placement.c src/placement.c src/node_identity.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

$(OBJ_DIR)/test_datagroup: ../tests/test_datagroup.c src/capsule.c $(LIB_DIR)/libpicowal.a | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ ../tests/test_datagroup.c src/capsule.c $(LIB_DIR)/libpicowal.a

$(OBJ_DIR)/test_gossip: ../tests/test_gossip.c src/gossip.c src/dns_registration.c | $(OBJ_DIR) $(LIB_DIR)/libpwtls.a
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^ $(LIB_DIR)/libpwtls.a $(LDLIBS)

test: $(OBJ_DIR)/test_placement $(OBJ_DIR)/test_datagroup $(OBJ_DIR)/test_gossip
	$(OBJ_DIR)/test_placement
	$(OBJ_DIR)/test_datagroup
	$(OBJ_DIR)/test_gossip

clean:
	rm -rf $(OBJ_DIR) $(BIN)
