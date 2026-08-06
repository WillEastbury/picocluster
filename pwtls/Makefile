# libpwtls.a — picoproxy's TLS 1.3 server engine, built from
# picoweb/userspace/{tls,crypto} sources. Zero third-party deps.
#
# Output: $(LIB_DIR)/libpwtls.a
# Headers used by callers live under picoweb/userspace/{tls,crypto,iov.h}.

LIB_DIR ?= $(CURDIR)/../lib
PICOWEB_DIR ?= $(if $(wildcard $(CURDIR)/../../picoweb/userspace),$(CURDIR)/../../picoweb,$(CURDIR)/../../metalserver)
MS      ?= $(PICOWEB_DIR)/userspace
TLS_SRC := $(MS)/tls
CRY_SRC := $(MS)/crypto

CFLAGS  ?= -O2 -g -Wall -Wextra -Wshadow -Wpedantic -std=c11 \
           -D_GNU_SOURCE -fno-strict-aliasing -fstack-protector-strong
# Loosen warnings (picoweb code is vetted there with its own flags).
PWTLS_CFLAGS := $(CFLAGS) -Wno-pedantic -Wno-shadow -Wno-unused-parameter \
                -Wno-unused-function -Wno-implicit-fallthrough -Wno-sign-compare
INCLUDES := -I$(MS) -I$(TLS_SRC) -I$(CRY_SRC)

TLS_C := $(TLS_SRC)/engine.c $(TLS_SRC)/handshake.c $(TLS_SRC)/cert.c \
         $(TLS_SRC)/record.c $(TLS_SRC)/keysched.c $(TLS_SRC)/pem.c \
         $(TLS_SRC)/ticket_store.c $(TLS_SRC)/engine_pool.c

UNAME_M := $(shell uname -m)

CRY_C := $(CRY_SRC)/ed25519.c $(CRY_SRC)/sha512.c $(CRY_SRC)/sha256.c \
         $(CRY_SRC)/hkdf.c $(CRY_SRC)/hmac.c $(CRY_SRC)/x25519.c \
         $(CRY_SRC)/chacha20.c $(CRY_SRC)/chacha20_poly1305.c \
         $(CRY_SRC)/poly1305.c $(CRY_SRC)/util.c $(CRY_SRC)/pool.c \
         $(CRY_SRC)/pw_cpuid.c $(CRY_SRC)/ecdsa.c $(CRY_SRC)/p256.c \
         $(CRY_SRC)/rsa.c $(CRY_SRC)/aes.c $(CRY_SRC)/aes_gcm.c

ifeq ($(filter x86_64 i386 i686,$(UNAME_M)),$(UNAME_M))
CRY_C += $(CRY_SRC)/sha256_shani.c $(CRY_SRC)/chacha20_sse2.c
endif
ifeq ($(UNAME_M),aarch64)
CRY_C += $(CRY_SRC)/sha256_armv8.c
endif

SRC := $(TLS_C) $(CRY_C)
OBJ := $(patsubst %.c,obj/%.o,$(notdir $(SRC)))

VPATH := $(TLS_SRC) $(CRY_SRC)

.PHONY: all clean test
all: $(LIB_DIR)/libpwtls.a

obj:
	mkdir -p obj

obj/%.o: %.c | obj
	$(CC) $(PWTLS_CFLAGS) $(INCLUDES) -c -o $@ $<

# Per-file CFLAGS for SIMD/HW-accelerated backends. Metalserver builds
# these with target-specific intrinsics.
obj/sha256_shani.o: sha256_shani.c | obj
	$(CC) $(PWTLS_CFLAGS) $(INCLUDES) -msha -msse4.1 -c -o $@ $<

obj/chacha20_sse2.o: chacha20_sse2.c | obj
	$(CC) $(PWTLS_CFLAGS) $(INCLUDES) -msse2 -c -o $@ $<

$(LIB_DIR)/libpwtls.a: $(OBJ)
	mkdir -p $(LIB_DIR)
	$(AR) rcs $@ $(OBJ)

clean:
	rm -rf obj $(LIB_DIR)/libpwtls.a

test:
	@:
