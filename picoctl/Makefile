# picoctl — CLI for picohost control plane
#
# Re-uses picohost's capsule.c for encode/decode so the wire format
# is defined in exactly one place.

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
LDFLAGS ?=
LDLIBS  ?=

BIN_DIR ?= $(CURDIR)/../bin
OBJ_DIR := obj

SRC := src/main.c ../picohost/src/capsule.c ../picohost/src/placement.c
OBJ := \
	$(OBJ_DIR)/src/main.o \
	$(OBJ_DIR)/picohost/capsule.o \
	$(OBJ_DIR)/picohost/placement.o

BIN := $(BIN_DIR)/picoctl

INCLUDES := -I../picohost/include

.PHONY: all clean test
all: $(BIN)

$(BIN): $(OBJ) | $(BIN_DIR)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(OBJ_DIR)/src/main.o: src/main.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ_DIR)/picohost/capsule.o: ../picohost/src/capsule.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ_DIR)/picohost/placement.o: ../picohost/src/placement.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(OBJ_DIR) $(BIN_DIR):
	@mkdir -p $@

test: $(BIN)
	@echo "(picoctl tests run via tests/ at top level)"

clean:
	rm -rf $(OBJ_DIR) $(BIN)
