# SPDX-License-Identifier: GPL-3.0-only
# MtkBtGraft, an owned client of Graft. Build on a Mac with Xcode or its
# Command Line Tools: `make` writes build/MtkBtGraft.kext (x86-64).
NAME      = MtkBtGraft
CLIENT_ID = local.MtkBtGraft
VERSION   = 0.1.0
SDK       = $(shell xcrun --sdk macosx --show-sdk-path)
ARCH      = -arch x86_64
BUILD     = build
KEXT      = $(BUILD)/$(NAME).kext
BINARY    = $(KEXT)/Contents/MacOS/$(NAME)
KERNEL    = $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
CXXFLAGS  = $(ARCH) -isysroot $(SDK) -mmacosx-version-min=12.0 \
    -mkernel -nostdinc -isystem $(KERNEL) -DKERNEL -std=c++17 \
    -fapple-kext -fno-rtti -fno-exceptions -fno-stack-protector \
    -fno-builtin -mno-red-zone -Os -Wall -Wextra -Werror -Igraft-sdk/include

.PHONY: all clean
all: $(BINARY)

$(BUILD)/obj/MtkBtGraft.o: src/MtkBtGraft.cpp src/MtkBtIds.hpp graft-sdk/include/graft/Graft.h Makefile
	@mkdir -p $(@D)
	xcrun --sdk macosx clang++ $(CXXFLAGS) -c $< -o $@

# Graft's start glue: declares the kmod and calls graft_client_initialize().
$(BUILD)/obj/Start.o: graft-sdk/Start.cpp Makefile
	@mkdir -p $(@D)
	xcrun --sdk macosx clang++ $(CXXFLAGS) \
	    -DGRAFT_CLIENT_ID=$(CLIENT_ID) -DGRAFT_CLIENT_VERSION='"$(VERSION)"' -c $< -o $@

$(BINARY): $(BUILD)/obj/MtkBtGraft.o $(BUILD)/obj/Start.o src/Info.plist
	@mkdir -p $(@D)
	xcrun --sdk macosx ld $(ARCH) -kext -undefined dynamic_lookup $(filter %.o,$^) -o $@
	cp src/Info.plist $(KEXT)/Contents/Info.plist
	plutil -lint $(KEXT)/Contents/Info.plist

clean:
	rm -rf $(BUILD)
