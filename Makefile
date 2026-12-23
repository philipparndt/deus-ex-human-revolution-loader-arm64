# dxhost build.
#
#   make            -> build/x86_64/dxhost (Rosetta backend, feasibility check)
#   make run        -> build and start the launcher (launcher/, all games)
#   make run-hr     -> build and run Human Revolution natively (dxcpu, Metal renderer)
#   make run-gl     -> the same with Apple's OpenGL, 3D at 2x with 1080p HUD
#   make run-rosetta -> run Human Revolution with the Rosetta backend

HR_APP ?= games/hr/Deus Ex Human Revolution - Directors Cut.app

CC := clang
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Isrc/host
# EXCLUDE: space-separated source paths to leave out (e.g. files under construction)
EXCLUDE ?=
HOST_SRCS := $(filter-out $(EXCLUDE),$(wildcard src/host/*.c) $(wildcard src/host/api/*.c) $(wildcard src/host/api/*.m) \
	$(wildcard src/host/win/*.c) $(wildcard src/host/win/*.m) \
	$(wildcard src/host/mtl/*.c) $(wildcard src/host/mgl/*.c) $(wildcard src/host/mgl/*.m))
HOST_HDRS = $(wildcard src/host/*.h) $(wildcard src/host/api/*.h) $(wildcard src/host/win/*.h) $(wildcard src/host/mtl/*.h) $(wildcard src/host/mgl/*.h)
# The Metal renderer is written with ARC.
OBJC_ARC = $(if $(findstring /mgl/,$@)$(findstring d3d8_mtl,$@),-fobjc-arc,-fno-objc-arc)

ROSETTA_DIR ?= build/x86_64
ROSETTA_SRCS := $(filter-out src/host/cpu_unicorn.c src/host/cpu_dxcpu.c,$(HOST_SRCS))
ROSETTA_OBJS := $(patsubst src/%,$(ROSETTA_DIR)/%.o,$(ROSETTA_SRCS)) $(ROSETTA_DIR)/host/cpu_rosetta_x86_64.S.o
ROSETTA_FLAGS := -arch x86_64 -DCPU_BACKEND_ROSETTA
# Small __PAGEZERO and a high image base keep the low 4 GB free for the guest.
ROSETTA_LDFLAGS := -arch x86_64 -Wl,-no_pie -Wl,-pagezero_size,0x1000 -Wl,-image_base,0x200000000 \
	-Wl,-segaddr,__GUEST,0x4000 -Wl,-segprot,__GUEST,rwx,rwx \
	-framework CoreFoundation -framework Foundation -framework AppKit -framework OpenGL \
	-framework Carbon -framework IOKit -framework CoreAudio -framework AudioToolbox -framework OpenAL \
	-framework GameKit -framework StoreKit -framework AVFoundation -framework ScriptingBridge -lffi -framework Metal -framework QuartzCore -framework Vision -framework ImageIO -framework UniformTypeIdentifiers

GUEST_LIBS := $(ROSETTA_DIR)/guest/libstdc++-i386.a $(ROSETTA_DIR)/guest/libunwind-i386.a \
	$(ROSETTA_DIR)/guest/libfast-i386.o

# Guest-side fast paths for hot libc functions (no host crossing)
GUEST_FAST_CFLAGS := -target i386-apple-macosx10.8 -O2 -ffreestanding -fno-builtin -fno-stack-protector
%/guest/libfast-i386.o: src/guest/libfast/fast.c
	@mkdir -p $(dir $@)
	clang $(GUEST_FAST_CFLAGS) -c $< -o $@

all: $(ROSETTA_DIR)/dxhost $(GUEST_LIBS)

src/guest/libstdcxx/build/libstdc++-i386.a:
	$(MAKE) -C src/guest/libstdcxx

src/guest/libunwind/build/libunwind-i386.a:
	$(MAKE) -C src/guest/libunwind

$(ROSETTA_DIR)/guest/%.a: src/guest/libstdcxx/build/%.a
	@mkdir -p $(dir $@)
	cp $< $@

$(ROSETTA_DIR)/guest/libunwind-i386.a: src/guest/libunwind/build/libunwind-i386.a
	@mkdir -p $(dir $@)
	cp $< $@

$(ROSETTA_DIR)/dxhost: $(ROSETTA_OBJS)
	$(CC) $(ROSETTA_LDFLAGS) $^ -o $@

$(ROSETTA_DIR)/%.c.o: src/%.c $(wildcard src/host/*.h) $(wildcard src/host/api/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(ROSETTA_FLAGS) $(CFLAGS) -c $< -o $@

$(ROSETTA_DIR)/%.m.o: src/%.m $(wildcard src/host/*.h) $(wildcard src/host/api/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(ROSETTA_FLAGS) $(CFLAGS) -fno-objc-arc -Wno-deprecated-declarations -c $< -o $@

$(ROSETTA_DIR)/%.S.o: src/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ROSETTA_FLAGS) -c $< -o $@

# --- native arm64 (Unicorn backend) -----------------------------------------
NATIVE_DIR ?= build/arm64
UNICORN ?= /opt/homebrew/opt/unicorn
NATIVE_SRCS := $(filter-out src/host/cpu_rosetta.c src/host/cpu_dxcpu.c,$(HOST_SRCS))
NATIVE_OBJS := $(patsubst src/%,$(NATIVE_DIR)/%.o,$(NATIVE_SRCS))
NATIVE_FLAGS := -arch arm64 -DCPU_BACKEND_UNICORN -I$(UNICORN)/include
NATIVE_LDFLAGS := -arch arm64 -L$(UNICORN)/lib -lunicorn -Wl,-rpath,$(UNICORN)/lib \
	-framework CoreFoundation -framework Foundation -framework AppKit -framework OpenGL \
	-framework Carbon -framework IOKit -framework CoreAudio -framework AudioToolbox -framework OpenAL \
	-framework GameKit -framework StoreKit -framework AVFoundation -framework ScriptingBridge -lffi \
	-framework Metal -framework QuartzCore -framework Vision -framework ImageIO -framework UniformTypeIdentifiers
NATIVE_GUEST_LIBS := $(NATIVE_DIR)/guest/libstdc++-i386.a $(NATIVE_DIR)/guest/libunwind-i386.a \
	$(NATIVE_DIR)/guest/libfast-i386.o

native: $(NATIVE_DIR)/dxhost $(NATIVE_GUEST_LIBS)

$(NATIVE_DIR)/dxhost: $(NATIVE_OBJS)
	$(CC) $(NATIVE_LDFLAGS) $^ -o $@

$(NATIVE_DIR)/%.c.o: src/%.c $(wildcard src/host/*.h) $(wildcard src/host/api/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(NATIVE_FLAGS) $(CFLAGS) -c $< -o $@

$(NATIVE_DIR)/%.m.o: src/%.m $(wildcard src/host/*.h) $(wildcard src/host/api/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(NATIVE_FLAGS) $(CFLAGS) -fno-objc-arc -Wno-deprecated-declarations -c $< -o $@

$(NATIVE_DIR)/guest/libstdc++-i386.a: src/guest/libstdcxx/build/libstdc++-i386.a
	@mkdir -p $(dir $@)
	cp $< $@

$(NATIVE_DIR)/guest/libunwind-i386.a: src/guest/libunwind/build/libunwind-i386.a
	@mkdir -p $(dir $@)
	cp $< $@

# --- native arm64 (dxcpu backend: our own interpreter/JIT) -------------------
DXCPU_DIR ?= build/arm64-dxcpu
DXCPU_LIB := src/cpu/target/release/libdxcpu.a
DXCPU_SRCS := $(filter-out src/host/cpu_rosetta.c src/host/cpu_unicorn.c,$(HOST_SRCS))
DXCPU_OBJS := $(patsubst src/%,$(DXCPU_DIR)/%.o,$(DXCPU_SRCS))
DXCPU_FLAGS := -arch arm64 -DCPU_BACKEND_DXCPU

native-dxcpu: $(DXCPU_DIR)/dxhost $(DXCPU_DIR)/guest/libstdc++-i386.a $(DXCPU_DIR)/guest/libunwind-i386.a \
	$(DXCPU_DIR)/guest/libfast-i386.o

$(DXCPU_LIB): $(wildcard src/cpu/src/*.rs) src/cpu/Cargo.toml
	cd src/cpu && cargo build --release

$(DXCPU_DIR)/dxhost: $(DXCPU_OBJS) $(DXCPU_LIB)
	$(CC) $(filter-out -lunicorn -Wl$(comma)-rpath$(comma)$(UNICORN)/lib -L$(UNICORN)/lib,$(NATIVE_LDFLAGS)) $^ -o $@

$(DXCPU_DIR)/%.c.o: src/%.c $(HOST_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(DXCPU_FLAGS) $(CFLAGS) -c $< -o $@

$(DXCPU_DIR)/%.m.o: src/%.m $(HOST_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(DXCPU_FLAGS) $(CFLAGS) $(OBJC_ARC) -Wno-deprecated-declarations -c $< -o $@

$(DXCPU_DIR)/guest/%.a: src/guest/libstdcxx/build/%.a
	@mkdir -p $(dir $@)
	cp $< $@

$(DXCPU_DIR)/guest/libunwind-i386.a: src/guest/libunwind/build/libunwind-i386.a
	@mkdir -p $(dir $@)
	cp $< $@

comma := ,

# Render scale: keep the in-game resolution at 1920x1080; the 3D image is
# rendered at RENDER_SCALE times that, the HUD keeps its 1080p layout.
RENDER_SCALE ?= 2

# offline: play without the Steam client (make run-hr STEAM=online uses it)
STEAM ?= offline

# Metal renderer (default, docs/METAL.md); render scale is not supported there yet.
# Turns off the game's own prewarm shader logging (its PrewarmShaderLogDisabled
# preference): it checks the log files thousands of times while an area streams in,
# a large part of the stutter at that moment. Set it back to 0 in the preferences
# to log again.
HR_PREFS ?= $(HOME)/Library/Application Support/Feral Interactive/Deus Ex Human Revolution - Directors Cut/Preferences Data
run-hr run-metal: native-dxcpu
	@[ ! -f "$(HR_PREFS)" ] || { sed -i.bak 's/"PrewarmShaderLogDisabled" type="integer">0/"PrewarmShaderLogDisabled" type="integer">1/' "$(HR_PREFS)" && rm -f "$(HR_PREFS).bak"; }
	DXH_STEAM=$(STEAM) $(DXCPU_DIR)/dxhost "$(HR_APP)"

# Apple's OpenGL with the render scale.
run-gl: native-dxcpu
	DXH_METAL=0 DXH_STEAM=$(STEAM) DXH_RENDER_SCALE=$(RENDER_SCALE) $(DXCPU_DIR)/dxhost "$(HR_APP)"

# Compile every shader program the Metal renderer has seen in earlier runs (and the
# *.txt program dumps in METAL_DUMPS, e.g. a DXH_METAL_DUMP directory) into its cache,
# so first visits to an area draw at once. Builds .metallib files if the offline
# Metal compiler is installed (xcodebuild -downloadComponent MetalToolchain).
METAL_DUMPS ?=
metal-precompile: native-dxcpu
	$(DXCPU_DIR)/dxhost --metal-precompile $(METAL_DUMPS)

run-rosetta: $(ROSETTA_DIR)/dxhost
	$(ROSETTA_DIR)/dxhost "$(HR_APP)"

# ARB program -> MSL translator tests (docs/METAL.md); input: a DXH_GLPROG_STATS=<dir> dump
ARB2MSL_FLAGS := -std=gnu11 -O1 -g -Wall -Wno-unused-parameter -Wno-deprecated-declarations -fobjc-arc \
	-framework Foundation -framework Metal -framework OpenGL
arb2msl-tools: build/tools/arb2msl-test build/tools/arb2msl-render
build/tools/arb2msl-%: tools/arb2msl/%_test.m src/host/mtl/arb2msl.c src/host/mtl/arb2msl.h
	@mkdir -p $(dir $@)
	$(CC) $(ARB2MSL_FLAGS) src/host/mtl/arb2msl.c $< -o $@
build/tools/arb2msl-test: tools/arb2msl/compile_test.m src/host/mtl/arb2msl.c src/host/mtl/arb2msl.h
	@mkdir -p $(dir $@)
	$(CC) $(ARB2MSL_FLAGS) src/host/mtl/arb2msl.c $< -o $@

# --- 64-bit guests (Mankind Divided): dxcpu x86_64 core, no Rosetta ---------------------
#   make md        -> build/arm64-x64/dxhost64 + guest libc++ (build/guest64/lib)
#   make run-md    -> start Mankind Divided
MD_APP ?= games/md/Deus Ex Mankind Divided.app
X64_DIR := build/arm64-x64
X64_SRCS := $(wildcard src/host64/*.c)
X64_OBJS := $(patsubst src/%,$(X64_DIR)/%.o,$(X64_SRCS)) $(X64_DIR)/host64/asm.S.o
X64_LDFLAGS := -framework CoreFoundation -framework Foundation -framework CoreVideo -framework CoreGraphics -framework OpenGL -framework IOSurface -lffi -lobjc

md: $(X64_DIR)/dxhost64 build/guest64/lib/libc++.1.dylib

build/guest64/lib/libc++.1.dylib:
	tools/build_guest_libcxx64.sh

$(X64_DIR)/dxhost64: $(X64_OBJS) $(DXCPU_LIB) tools/debug.entitlements
	$(CC) $(X64_LDFLAGS) $(X64_OBJS) $(DXCPU_LIB) -o $@
	codesign --force -s - --entitlements tools/debug.entitlements $@ # lldb can attach to a hung game

$(X64_DIR)/host64/%.c.o: src/host64/%.c src/host64/x64.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -c $< -o $@

$(X64_DIR)/host64/asm.S.o: src/host64/asm.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

run-md: md
	$(X64_DIR)/dxhost64 "$(MD_APP)"

clean:
	rm -rf build

.PHONY: all native native-dxcpu run run-hr run-metal run-gl metal-precompile run-rosetta clean arb2msl-tools

# --- Launcher (launcher/, SwiftUI app) ---------------------------------------
#   make launcher            -> build/launcher/DeusExLauncher.app
#   make run / run-launcher  -> build and start it (HR itself: make run-hr)
#   make launcher-dry-run    -> print detection and the start/download commands
LAUNCHER_APP := build/launcher/DeusExLauncher.app
LAUNCHER_BIN := $(LAUNCHER_APP)/Contents/MacOS/DeusExLauncher
LAUNCHER_SRCS := $(wildcard launcher/Sources/DeusExLauncher/*.swift) launcher/Package.swift launcher/Info.plist

launcher: $(LAUNCHER_BIN)

$(LAUNCHER_BIN): $(LAUNCHER_SRCS)
	swift build -c release --package-path launcher --scratch-path build/launcher/swift
	@mkdir -p $(LAUNCHER_APP)/Contents/MacOS
	cp launcher/Info.plist $(LAUNCHER_APP)/Contents/Info.plist
	cp build/launcher/swift/release/DeusExLauncher $@
	codesign --force -s - $(LAUNCHER_APP)

run run-launcher: launcher
	DXL_REPO="$(CURDIR)" "$(LAUNCHER_BIN)"

launcher-dry-run: launcher
	DXL_REPO="$(CURDIR)" "$(LAUNCHER_BIN)" --dry-run

.PHONY: launcher run-launcher launcher-dry-run
