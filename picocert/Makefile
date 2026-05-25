# picocert — pure-C self-signed Ed25519 cert generator.
# Re-uses metalserver/userspace/crypto/{ed25519,sha512} (sibling
# monorepo, plain C, no third-party deps).

BIN_DIR ?= $(CURDIR)/../bin
MS      := $(CURDIR)/../../metalserver/userspace/crypto

CFLAGS  := -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
INCLUDES := -I$(MS)

.PHONY: all clean test
all: $(BIN_DIR)/picocert

obj:
	mkdir -p obj

obj/picocert.o: src/picocert.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

obj/ed25519.o: $(MS)/ed25519.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

obj/sha512.o: $(MS)/sha512.c | obj
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $@ $<

$(BIN_DIR)/picocert: obj/picocert.o obj/ed25519.o obj/sha512.o
	mkdir -p $(BIN_DIR)
	$(CC) -o $@ $^

clean:
	rm -rf obj $(BIN_DIR)/picocert

test:
