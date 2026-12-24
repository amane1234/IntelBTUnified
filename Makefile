# Compila IntelBTUnified.kext solo con las Command Line Tools (sin Xcode).
#   make deps      clona MacKernelSDK y Lilu (versiones fijadas)
#   make           compila build/IntelBTUnified.kext (todos los firmwares)
#   make FW="ibt-XXXX-*"  incluye solo los firmwares que coincidan con los patrones
#   make GEN2_LINUX=1     9260/9560/AX200/AX201 con el firmware de linux-firmware (fw-gen2-linux/, ver README)
#   make DEBUG=1   build de depuracion (DBGLOG activo)
#   make RUST=0    sin Rust: usa el C++ original en lugar de IntelBTCoreRust (ver src/driver/ibt_core.h)
#   make dist      genera dist/IntelBTUnified-<version>.zip con todos los firmwares (para GitHub Releases)

NAME       := IntelBTUnified
VERSION    := 1.3.1
BUNDLE_ID  := local.$(NAME)
FW         ?= *
RUST       ?= 1
GEN2_LINUX ?= 0
FW_DIRS    := fw$(if $(filter 1,$(GEN2_LINUX)),:fw-gen2-linux)

MKSDK_REF  := 3f750085caa17ec3a7880f11c11bf4f48cd6a164
LILU_REF   := 0515f40b7f2a096adc85e832a4c6104fbd07f936
MKSDK      := deps/MacKernelSDK
LILU       := deps/Lilu

BUILD      := build
KEXT       := $(BUILD)/$(NAME).kext
CC         := xcrun clang
CXX        := xcrun clang++
MINOS      := 12.0

ifneq ($(filter-out 0,$(DEBUG)),)
OPT := -O0 -g -DDEBUG=1
else
OPT := -Os -DNDEBUG
endif

COMMON := -target x86_64-apple-macos$(MINOS) -arch x86_64 -mkernel -fno-builtin -fno-common \
          -fno-stack-protector -fapple-kext -fvisibility=hidden -nostdinc \
          -D_FORTIFY_SOURCE=0 -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
          -DPRODUCT_NAME=$(NAME) -DMODULE_VERSION=$(VERSION) \
          -Wall -Wno-unused-function -Wno-deprecated-declarations $(OPT) \
          -I$(MKSDK)/Headers -I$(LILU) -I$(LILU)/Lilu -I$(BUILD) -Isrc/driver \
          -isysroot $(shell xcrun --sdk macosx --show-sdk-path)
ifeq ($(RUST),0)
COMMON   += -DIBT_RUST_NO
endif
CFLAGS   := $(COMMON) -std=gnu11
CXXFLAGS := $(COMMON) -std=gnu++17 -fno-rtti -fno-exceptions -fno-sized-deallocation -nostdinc++

LILU_SRC := plugin_start.cpp
DRV_SRC  := $(wildcard src/driver/*.cpp)
OBJS     := $(BUILD)/obj/IntelBTUnified.o $(BUILD)/obj/plugin_start.o $(BUILD)/obj/FwBinary.o \
            $(BUILD)/obj/kmod_info.o \
            $(patsubst src/driver/%.cpp,$(BUILD)/obj/%.o,$(DRV_SRC))
ifneq ($(RUST),0)
OBJS     += $(BUILD)/obj/ibt_core.o
endif

.PHONY: all deps clean dist FORCE
# A generator or a check that fails half way must not leave a file that the next make takes for good
.DELETE_ON_ERROR:
all: $(KEXT)

# Las opciones de la ultima compilacion: el fichero solo cambia cuando cambian ellas, y entonces se rehace todo lo
# que depende de ellas (antes se quedaban los objetos o los firmwares de la compilacion anterior).
CONFIG   := $(BUILD)/config.stamp
OPTIONS  := VERSION=$(VERSION) FW=$(FW) RUST=$(RUST) DEBUG=$(DEBUG) GEN2_LINUX=$(GEN2_LINUX)
$(CONFIG): FORCE
	@mkdir -p $(BUILD)
	@echo '$(OPTIONS)' | cmp -s - $@ 2>/dev/null || echo '$(OPTIONS)' > $@
$(filter-out $(BUILD)/obj/ibt_core.o,$(OBJS)): $(CONFIG)
$(BUILD)/$(NAME): $(CONFIG)

deps:
	mkdir -p deps
	[ -d $(MKSDK) ] || git clone https://github.com/acidanthera/MacKernelSDK $(MKSDK)
	git -C $(MKSDK) checkout -q $(MKSDK_REF) || { git -C $(MKSDK) fetch -q origin && git -C $(MKSDK) checkout -q $(MKSDK_REF); }
	[ -d $(LILU) ] || git clone https://github.com/acidanthera/Lilu $(LILU)
	git -C $(LILU) checkout -q $(LILU_REF) || { git -C $(LILU) fetch -q origin && git -C $(LILU) checkout -q $(LILU_REF); }

$(BUILD)/Devices.h: devices.txt scripts/gen_devices.py
	@mkdir -p $(BUILD)
	python3 -I scripts/gen_devices.py $< $@

$(BUILD)/FwBinary.cpp: $(wildcard fw/* fw-gen2-linux/*) scripts/gen_fw.py $(CONFIG)
	@mkdir -p $(BUILD)
	python3 -I scripts/gen_fw.py $(FW_DIRS) $@ $(foreach p,$(FW),'$(p)')

$(BUILD)/Info.plist: devices.txt scripts/gen_plist.py scripts/gen_devices.py Makefile
	@mkdir -p $(BUILD)
	python3 -I scripts/gen_plist.py devices.txt $@ $(VERSION)

$(BUILD)/kmod_info.c: scripts/kmod_info.c.in Makefile
	@mkdir -p $(BUILD)
	sed -e 's/@MODULE_START@/$(NAME)_kern_start/g' -e 's/@MODULE_STOP@/$(NAME)_kern_stop/g' \
	    -e 's/@BUNDLE_ID@/$(BUNDLE_ID)/g' -e 's/@VERSION@/$(VERSION)/g' $< > $@

$(BUILD)/obj/IntelBTUnified.o: src/IntelBTUnified.cpp src/driver/HostDefaults.h $(BUILD)/Devices.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/plugin_start.o: $(LILU)/Lilu/Library/plugin_start.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/FwBinary.o: $(BUILD)/FwBinary.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/%.o: src/driver/%.cpp $(BUILD)/Devices.h $(wildcard src/driver/*.h src/driver/*.hpp)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@
# El parser de datos del controlador y de los firmwares, en Rust (IntelBTCoreRust). Necesita cargo (rustup) y el
# target x86_64-apple-darwin, que se instala con rustup si falta.
$(BUILD)/obj/ibt_core.o: $(wildcard IntelBTCoreRust/src/*.rs) IntelBTCoreRust/Cargo.toml IntelBTCoreRust/build-object.sh
	@mkdir -p $(@D)
	@command -v cargo >/dev/null || { echo "error: cargo no encontrado: instala Rust (https://rustup.rs) o usa make RUST=0"; exit 1; }
	@! command -v rustup >/dev/null || rustup target list --installed | grep -qx x86_64-apple-darwin || rustup target add x86_64-apple-darwin
	cd IntelBTCoreRust && OUT=$(abspath $@) TARGET=x86_64-apple-darwin ./build-object.sh
$(BUILD)/obj/kmod_info.o: $(BUILD)/kmod_info.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/$(NAME): $(OBJS)
	$(CXX) -target x86_64-apple-macos$(MINOS) -arch x86_64 -nostdlib -Xlinker -kext -Xlinker -no_data_const \
	  -isysroot $(shell xcrun --sdk macosx --show-sdk-path) \
	  $(OBJS) -L$(MKSDK)/Library/x86_64 -L$(MKSDK)/Library/universal -lkmodc++ -lkmod -o $@

$(KEXT): $(BUILD)/$(NAME) $(BUILD)/Info.plist
	rm -rf $@
	mkdir -p $@/Contents/MacOS
	cp $(BUILD)/$(NAME) $@/Contents/MacOS/$(NAME)
	cp $(BUILD)/Info.plist $@/Contents/Info.plist
	@echo "OK: $@"

# Un paquete con todos los firmwares (~11 MB).
dist:
	rm -rf dist && mkdir -p dist
	$(MAKE) clean && $(MAKE) FW='*'
	cd $(BUILD) && zip -qry ../dist/$(NAME)-$(VERSION).zip $(NAME).kext
	$(MAKE) clean
	@ls -la dist

clean:
	rm -rf $(BUILD)
