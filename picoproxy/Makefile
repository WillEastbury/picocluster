# picoproxy — passthrough + TLS offload build.
#
# Links libpicowal.a (routing table from picowald cards) and
# libpwtls.a  (TLS 1.3 server engine from metalserver/userspace).

BIN_DIR ?= $(CURDIR)/../bin
LIB_DIR ?= $(CURDIR)/../lib
ROOT    := $(CURDIR)/..
MS      := $(CURDIR)/../../metalserver/userspace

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

OBJ := obj/main.o obj/tls_offload.o obj/capsule.o

$(BIN_DIR)/picoproxy: $(OBJ) $(LIB_DIR)/libpicowal.a $(LIB_DIR)/libpwtls.a
	mkdir -p $(BIN_DIR)
	$(CC) -o $@ $(OBJ) $(LIB_DIR)/libpicowal.a $(LIB_DIR)/libpwtls.a -pthread

clean:
	rm -rf obj $(BIN_DIR)/picoproxy

test:
