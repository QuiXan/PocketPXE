# PocketPXE - static musl multi-architecture PXE/iPXE boot server
#
#   make dist                 build all four Linux targets
#   make TARGETS="arm64" dist build only selected targets
#   make check                run the host-side smoke tests (x86_64 binary)
#   make clean                remove build/ and dist/

TARGETS ?= x86_64 x86 armhf arm64
DIST_DIR := dist
BUILD_DIR := build

.PHONY: all dist check clean

all: dist

dist: $(addprefix $(DIST_DIR)/pocketpxe-linux-,$(TARGETS))

$(DIST_DIR)/pocketpxe-linux-%:
	sh scripts/build.sh $*

check: $(DIST_DIR)/pocketpxe-linux-x86_64
	sh scripts/smoke-test.sh $(DIST_DIR)/pocketpxe-linux-x86_64

clean:
	rm -rf $(BUILD_DIR) $(DIST_DIR)
