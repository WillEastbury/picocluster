# picokube — supervisor + Unix-socket control plane
#
# Links against libpicowal.a (built by picowald's Makefile) for the
# in-process authoritative path against state.db.

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
LDFLAGS ?=
LDLIBS  ?= -pthread

BIN_DIR ?= $(CURDIR)/../bin
LIB_DIR ?= $(CURDIR)/../lib
OBJ_DIR := obj

SRC := \
	src/main.c \
	src/capsule.c \
	src/control.c \
	src/supervisor.c

OBJ := $(SRC:%.c=$(OBJ_DIR)/%.o)
BIN := $(BIN_DIR)/picokube

# Pick up the public picowal API header from picowald/include.
INCLUDES := -Iinclude -I../picowald/include

.PHONY: all clean test
all: $(BIN)

$(BIN): $(OBJ) $(LIB_DIR)/libpicowal.a | $(BIN_DIR)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LIB_DIR)/libpicowal.a $(LDLIBS)

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ_DIR) $(BIN_DIR):
	@mkdir -p $@

test: $(BIN)
	@echo "(picokube tests run via tests/ at top level)"

clean:
	rm -rf $(OBJ_DIR) $(BIN)
