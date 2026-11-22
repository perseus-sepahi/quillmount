# Quillmount - top level build.
#
#   make            build the engine (build/quillmount)
#   make vendor     unpack and build libntfs-3g + ntfsprogs
#   make test       run the end-to-end test-suite against a scratch image
#   make app        build dist/Quillmount.app

NTFS3G   := vendor/ntfs-3g
LIBNTFS  := $(NTFS3G)/libntfs-3g/.libs/libntfs-3g.a
BUILD    := build
CC       := clang
CFLAGS   := -O2 -g -arch arm64 -mmacosx-version-min=13.0 -Wall -Wextra -Wno-unused-parameter \
            -I$(NTFS3G)/include/ntfs-3g -I$(NTFS3G) -DHAVE_CONFIG_H
LDFLAGS  := -arch arm64 -mmacosx-version-min=13.0 \
            -framework CoreFoundation -framework DiskArbitration -framework IOKit
SRCS     := engine/main.c engine/nfs3.c engine/qvol.c engine/qio.c engine/da.c
OBJS     := $(SRCS:engine/%.c=$(BUILD)/obj/%.o)

all: $(BUILD)/quillmount

$(BUILD)/obj/%.o: engine/%.c $(wildcard engine/*.h) | $(LIBNTFS)
	@mkdir -p $(BUILD)/obj
	$(CC) $(CFLAGS) -c -o "$@" "$<"

$(BUILD)/quillmount: $(OBJS) $(LIBNTFS)
	$(CC) -o "$@" $(OBJS) "$(LIBNTFS)" $(LDFLAGS)
	codesign -s - -f "$@" 2>/dev/null || true

vendor $(LIBNTFS):
	./scripts/build-vendor.sh

test: $(BUILD)/quillmount
	./tests/run.sh

app: $(BUILD)/quillmount
	./scripts/build-app.sh

clean:
	rm -rf $(BUILD)/obj $(BUILD)/quillmount

.PHONY: all vendor test app clean

release:
	./scripts/release.sh

.PHONY: release
