# drover-router: Drover's Discord voice fix for OpenWrt routers.
#
#   make            build for this machine (build/drover-router)
#   make test       simulated home network test (needs root, iproute2, nft)
#   make cross      static router binaries in bin/ (needs zig: pip install ziglang==0.17.1,
#                   then make cross ZIG="python3 -m ziglang")

CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wformat=2 -Wshadow
ZIG ?= zig
ZIGFLAGS = -Os -s -Wall -Wextra
SRC = src/drover-router.c

# Oldest CPU of each family, so one binary covers every router of that family.
ARCHES = mipsel mips arm aarch64 x86_64
TARGET_mipsel = mipsel-linux-musleabi -mcpu=mips32
TARGET_mips = mips-linux-musleabi -mcpu=mips32
TARGET_arm = arm-linux-musleabi -mcpu=mpcorenovfp
TARGET_aarch64 = aarch64-linux-musl
TARGET_x86_64 = x86_64-linux-musl

all: build/drover-router

build/drover-router: $(SRC)
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRC)

cross: $(ARCHES:%=bin/drover-router-%)

bin/drover-router-%: $(SRC)
	mkdir -p bin
	$(ZIG) cc -target $(TARGET_$*) $(ZIGFLAGS) -o $@ $(SRC)

test: build/drover-router
	python3 tests/router_test.py build/drover-router

clean:
	rm -rf build

.PHONY: all cross test clean
