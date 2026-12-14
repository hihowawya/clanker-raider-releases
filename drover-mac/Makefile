UNAME := $(shell uname -s)
CFLAGS ?= -O2 -Wall -Wextra
.DEFAULT_GOAL := all

ifeq ($(UNAME),Darwin)
LIB := build/libdrover.dylib
RELAY := build/drover-relay
ARCHS ?= -arch arm64 -arch x86_64
$(RELAY): src/drover-relay.c | build
	clang $(CFLAGS) $(ARCHS) -mmacosx-version-min=11.0 -o $@ $<
	codesign --force --sign - $@
$(LIB): src/drover.c | build
	clang $(CFLAGS) $(ARCHS) -mmacosx-version-min=11.0 -dynamiclib -o $@ $< \
		-Wl,-U,_sendmsg_x -Wl,-U,'_close$$NOCANCEL'
	codesign --force --sign - $@
else
LIB := build/libdrover.so
RELAY := build/drover-relay
$(RELAY): src/drover-relay.c | build
	$(CC) $(CFLAGS) -o $@ $<
$(LIB): src/drover.c | build
	$(CC) $(CFLAGS) -shared -fPIC -o $@ $< -ldl -lpthread
endif

.PHONY: all test package clean
all: $(LIB) $(RELAY)

build:
	mkdir -p build

build/tclient: tests/tclient.c | build
	$(CC) -O1 -Wall -o $@ $<

test: $(LIB) $(RELAY) build/tclient
	python3 tests/run_tests.py $(LIB) build/tclient
	python3 tests/relay_test.py $(RELAY)

# The folder users download: library, installer, docs.
package: $(LIB) $(RELAY)
	rm -rf build/Drover build/Drover-macOS.zip
	mkdir -p build/Drover
	cp $(LIB) $(RELAY) "Install Drover.command" "Drover Diagnostics.command" drover-launch drover-relay-setup.sh README.md build/Drover/
	chmod +x "build/Drover/Install Drover.command" "build/Drover/Drover Diagnostics.command" build/Drover/drover-launch \
		build/Drover/drover-relay build/Drover/drover-relay-setup.sh
	cd build && zip -qry Drover-macOS.zip Drover

clean:
	rm -rf build
