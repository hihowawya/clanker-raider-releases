UNAME := $(shell uname -s)
CFLAGS ?= -O2 -Wall -Wextra

ifeq ($(UNAME),Darwin)
LIB := build/libdrover.dylib
ARCHS ?= -arch arm64 -arch x86_64
$(LIB): src/drover.c | build
	clang $(CFLAGS) $(ARCHS) -mmacosx-version-min=11.0 -dynamiclib -o $@ $< \
		-Wl,-U,_sendmsg_x -Wl,-U,'_close$$NOCANCEL'
	codesign --force --sign - $@
else
LIB := build/libdrover.so
$(LIB): src/drover.c | build
	$(CC) $(CFLAGS) -shared -fPIC -o $@ $< -ldl -lpthread
endif

.PHONY: all test package clean
all: $(LIB)

build:
	mkdir -p build

build/tclient: tests/tclient.c | build
	$(CC) -O1 -Wall -o $@ $<

test: $(LIB) build/tclient
	python3 tests/run_tests.py $(LIB) build/tclient

# The folder users download: library, installer, docs.
package: $(LIB)
	rm -rf build/Drover build/Drover-macOS.zip
	mkdir -p build/Drover
	cp $(LIB) "Install Drover.command" "Drover Diagnostics.command" drover-launch README.md build/Drover/
	chmod +x "build/Drover/Install Drover.command" "build/Drover/Drover Diagnostics.command" build/Drover/drover-launch
	cd build && zip -qry Drover-macOS.zip Drover

clean:
	rm -rf build
