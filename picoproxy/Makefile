# picoproxy — passthrough + TLS offload build.
#
# Links libpicowal.a for picowal_client_* — the Unix-domain state API
# client used to build the routing table from picowald cards (picoproxy
# never opens state.db itself) — and libpwtls.a (TLS 1.3 server engine
# from picoweb/userspace).

BIN_DIR ?= $(CURDIR)/../bin
LIB_DIR ?= $(CURDIR)/../lib
ROOT    := $(CURDIR)/..
PICOWEB_DIR ?= $(if $(wildcard $(CURDIR)/../../picoweb/userspace),$(CURDIR)/../../picoweb,$(CURDIR)/../../metalserver)
MS      ?= $(PICOWEB_DIR)/userspace

CFLAGS  := -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
INCLUDES := -I$(ROOT)/picowald/include -I$(ROOT)/picohost/include \
            -I$(MS) -I$(MS)/tls -I$(MS)/crypto

.PHONY: all clean test
all: $(BIN_DIR)/picoproxy

obj:
	mkdir -p obj

obj/main.o: src/main.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

obj/tls_offload.o: src/tls_offload.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

obj/capsule.o: $(ROOT)/picohost/src/capsule.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

obj/placement.o: $(ROOT)/picohost/src/placement.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

obj/node_identity.o: $(ROOT)/picohost/src/node_identity.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

OBJ := obj/main.o obj/tls_offload.o obj/capsule.o obj/placement.o obj/node_identity.o

$(BIN_DIR)/picoproxy: $(OBJ) $(LIB_DIR)/libpicowal.a $(LIB_DIR)/libpwtls.a
	mkdir -p $(BIN_DIR)
	$(CC) -o $@ $(OBJ) $(LIB_DIR)/libpicowal.a $(LIB_DIR)/libpwtls.a -pthread

clean:
	rm -rf obj $(BIN_DIR)/picoproxy

test:
