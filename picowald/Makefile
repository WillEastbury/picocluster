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

# Sources that go into both the daemon and the library.
COMMON_SRC := \
	src/card.c \
	src/kv_file.c \
	src/picowal_api.c

# Daemon-only sources.
DAEMON_SRC := \
	src/main.c \
	src/udp_wal.c \
	src/admin_http.c \
	src/modes.c \
	$(COMMON_SRC)

# Library-only sources (none yet — the API talks directly to kv_file).
LIB_SRC := $(COMMON_SRC)

DAEMON_OBJ := $(DAEMON_SRC:%.c=$(OBJ_DIR)/%.o)
LIB_OBJ    := $(LIB_SRC:%.c=$(LIBOBJ_DIR)/%.o)

BIN := $(BIN_DIR)/picowald
LIB := $(LIB_DIR)/libpicowal.a

.PHONY: all lib clean test

all: $(BIN)

lib: $(LIB)

$(BIN): $(DAEMON_OBJ) | $(BIN_DIR)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(LIB): $(LIB_OBJ) | $(LIB_DIR)
	$(AR) rcs $@ $^

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(LIBOBJ_DIR)/%.o: %.c | $(LIBOBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DPICOWAL_LIB -Iinclude -c $< -o $@

$(OBJ_DIR) $(LIBOBJ_DIR) $(BIN_DIR) $(LIB_DIR):
	@mkdir -p $@

test: $(BIN)
	@echo "(picowald tests run via tests/ at top level)"

clean:
	rm -rf $(OBJ_DIR) $(LIBOBJ_DIR) $(BIN) $(LIB)
