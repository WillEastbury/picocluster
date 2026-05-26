# picopod - tiny zip-rootfs runner

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
LDFLAGS ?=
LDLIBS  ?=

BIN_DIR ?= $(CURDIR)/../bin
OBJ_DIR := obj
BIN     := $(BIN_DIR)/picopod
SRC     := src/main.c
OBJ     := $(SRC:%.c=$(OBJ_DIR)/%.o)

.PHONY: all clean test
all: $(BIN)

$(BIN): $(OBJ) | $(BIN_DIR)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR) $(BIN_DIR):
	@mkdir -p $@

test: $(BIN)
	@:

clean:
	rm -rf $(OBJ_DIR) $(BIN)
