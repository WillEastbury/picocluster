# picocluster top-level Makefile
#
# Builds:
#   bin/picowald         (Linux picowal daemon)
#   bin/picoproxy        (SNI/Host + TLS offload proxy)
#   bin/picohost         (supervisor + control plane)
#   bin/picopod          (store-only zip rootfs runner, built from ../picopod)
#   bin/picoctl          (CLI)
#   lib/libpicowal.a     (picowald's in-process KV engine + the
#                         picowal_client_* Unix-domain state API client
#                         used by picohost/picoproxy and picoweb's hook)
#
# Convention: each component has its own Makefile that honours
# the standard CC/CFLAGS/LDFLAGS/PREFIX/DESTDIR knobs.

PREFIX     ?= /usr/local
DESTDIR    ?=

BIN_DIR    := $(CURDIR)/bin
LIB_DIR    := $(CURDIR)/lib
PICOPOD_DIR ?= $(CURDIR)/../picopod

COMPONENTS := picowald picoproxy picohost picoctl picocert pwtls

.PHONY: all clean test install $(COMPONENTS) picopod dirs lib

all: dirs lib $(COMPONENTS) picopod

dirs:
	@mkdir -p $(BIN_DIR) $(LIB_DIR)

# libpicowal.a is built by picowald's Makefile (same sources, -DPICOWAL_LIB).
# libpwtls.a is built by pwtls (metalserver TLS + crypto sources).
lib: dirs
	$(MAKE) -C picowald lib LIB_DIR=$(LIB_DIR)
	$(MAKE) -C pwtls   LIB_DIR=$(LIB_DIR)

picowald: dirs
	$(MAKE) -C picowald BIN_DIR=$(BIN_DIR)

picoproxy: dirs lib
	$(MAKE) -C picoproxy BIN_DIR=$(BIN_DIR) LIB_DIR=$(LIB_DIR)

picohost: dirs lib
	$(MAKE) -C picohost BIN_DIR=$(BIN_DIR) LIB_DIR=$(LIB_DIR)

picoctl: dirs
	$(MAKE) -C picoctl BIN_DIR=$(BIN_DIR)

picocert: dirs
	$(MAKE) -C picocert BIN_DIR=$(BIN_DIR)

picopod: dirs
	@if [ ! -d "$(PICOPOD_DIR)" ]; then \
		echo "missing picopod sibling repo: $(PICOPOD_DIR)"; \
		echo "clone https://github.com/WillEastbury/picopod.git next to picocluster"; \
		exit 1; \
	fi
	$(MAKE) -C $(PICOPOD_DIR) BIN_DIR=$(BIN_DIR)

test:
	@for c in $(COMPONENTS); do $(MAKE) -C $$c test || exit 1; done
	$(MAKE) -C $(PICOPOD_DIR) test

clean:
	@for c in $(COMPONENTS); do $(MAKE) -C $$c clean; done
	@if [ -d "$(PICOPOD_DIR)" ]; then $(MAKE) -C $(PICOPOD_DIR) clean BIN_DIR=$(BIN_DIR); fi
	rm -rf $(BIN_DIR) $(LIB_DIR)

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -d $(DESTDIR)$(PREFIX)/lib
	install -m 0755 $(BIN_DIR)/picowald  $(DESTDIR)$(PREFIX)/bin/picowald
	install -m 0755 $(BIN_DIR)/picoproxy $(DESTDIR)$(PREFIX)/bin/picoproxy
	install -m 0755 $(BIN_DIR)/picohost  $(DESTDIR)$(PREFIX)/bin/picohost
	install -m 0755 $(BIN_DIR)/picoctl   $(DESTDIR)$(PREFIX)/bin/picoctl
	install -m 0755 $(BIN_DIR)/picopod   $(DESTDIR)$(PREFIX)/bin/picopod
	install -m 0644 $(LIB_DIR)/libpicowal.a $(DESTDIR)$(PREFIX)/lib/libpicowal.a
