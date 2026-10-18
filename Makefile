# dxhost build.
#
#   make            -> build/x86_64/dxhost (Rosetta backend, feasibility check)
#   make run        -> build and run Human Revolution natively (dxcpu), 3D at 2x with 1080p HUD
#   make run-rosetta -> run Human Revolution with the Rosetta backend

HR_APP ?= games/hr/Deus Ex Human Revolution - Directors Cut.app

CC := clang
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Isrc/host
# EXCLUDE: space-separated source paths to leave out (e.g. files under construction)
EXCLUDE ?=
HOST_SRCS := $(filter-out $(EXCLUDE),$(wildcard src/host/*.c) $(wildcard src/host/api/*.c) $(wildcard src/host/api/*.m) \
	$(wildcard src/host/mtl/*.c) $(wildcard src/host/mgl/*.c) $(wildcard src/host/mgl/*.m))
HOST_HDRS = $(wildcard src/host/*.h) $(wildcard src/host/api/*.h) $(wildcard src/host/mtl/*.h) $(wildcard src/host/mgl/*.h)
# The Metal renderer is written with ARC.
OBJC_ARC = $(if $(findstring /mgl/,$@),-fobjc-arc,-fno-objc-arc)

ROSETTA_DIR ?= build/x86_64
ROSETTA_SRCS := $(filter-out src/host/cpu_unicorn.c src/host/cpu_dxcpu.c,$(HOST_SRCS))
ROSETTA_OBJS := $(patsubst src/%,$(ROSETTA_DIR)/%.o,$(ROSETTA_SRCS)) $(ROSETTA_DIR)/host/cpu_rosetta_x86_64.S.o
ROSETTA_FLAGS := -arch x86_64 -DCPU_BACKEND_ROSETTA
# Small __PAGEZERO and a high image base keep the low 4 GB free for the guest.
ROSETTA_LDFLAGS := -arch x86_64 -Wl,-no_pie -Wl,-pagezero_size,0x1000 -Wl,-image_base,0x200000000 \
	-Wl,-segaddr,__GUEST,0x4000 -Wl,-segprot,__GUEST,rwx,rwx \
	-framework CoreFoundation -framework Foundation -framework AppKit -framework OpenGL \
	-framework Carbon -framework IOKit -framework CoreAudio -framework AudioToolbox -framework OpenAL \
	-framework GameKit -framework StoreKit -framework AVFoundation -framework ScriptingBridge -lffi -framework Metal -framework QuartzCore -framework Vision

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
	-framework Metal -framework QuartzCore -framework Vision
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

# offline: play without the Steam client (make run STEAM=online uses it)
STEAM ?= offline

run: native-dxcpu
	DXH_STEAM=$(STEAM) DXH_RENDER_SCALE=$(RENDER_SCALE) $(DXCPU_DIR)/dxhost "$(HR_APP)"

# Metal renderer (docs/METAL.md, in development); render scale is not supported there yet.
# Turns off the game's own prewarm shader logging (its PrewarmShaderLogDisabled
# preference): it checks the log files thousands of times while an area streams in,
# a large part of the stutter at that moment. Set it back to 0 in the preferences
# to log again.
HR_PREFS ?= $(HOME)/Library/Application Support/Feral Interactive/Deus Ex Human Revolution - Directors Cut/Preferences Data
run-metal: native-dxcpu
	@[ ! -f "$(HR_PREFS)" ] || { sed -i.bak 's/"PrewarmShaderLogDisabled" type="integer">0/"PrewarmShaderLogDisabled" type="integer">1/' "$(HR_PREFS)" && rm -f "$(HR_PREFS).bak"; }
	DXH_METAL=1 DXH_STEAM=$(STEAM) $(DXCPU_DIR)/dxhost "$(HR_APP)"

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

clean:
	rm -rf build

.PHONY: all native native-dxcpu run run-metal metal-precompile run-rosetta clean arb2msl-tools
