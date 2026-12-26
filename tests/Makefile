# Host tests, under ASan/UBSan: IntelBTCoreRust against the C++ it replaced (core_diff; the IBT_RUST_NO code of
# src/driver, see gen_reference.py), and the firmware driver against a simulated controller (driver_sim). Needs cargo
# (rustup), clang++ on PATH and zlib.
#   make -C tests                 make -C tests CASES=1000000
CXX ?= clang++
CASES ?= 200000
# alignment: the C++ reads TLV values through unaligned uint32_t pointers (fine on x86)
SAN = -fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined
CXXFLAGS = -std=c++17 -g -O1 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-label $(SAN)
# driver_sim: src/driver as it is, on stubs of the kernel headers it includes (stubs/kernel_stub.h)
DRV = ../src/driver
# BtAcpi.cpp looks for the ACPI tables in the IORegistry: driver_sim.cpp has its own ibtCopyAcpiPackage()
DRV_SRC = $(filter-out $(DRV)/IntelBluetoothFirmware.cpp $(DRV)/BtAcpi.cpp,$(wildcard $(DRV)/*.cpp))
STUB_HEADERS = IOKit/IOLib.h IOKit/IOTypes.h IOKit/IOService.h IOKit/IOLocks.h IOKit/usb/USB.h \
               IOKit/usb/IOUSBHostDevice.h IOKit/usb/IOUSBHostInterface.h libkern/OSKextLib.h libkern/libkern.h \
               libkern/c++/OSObject.h libkern/c++/OSData.h libkern/c++/OSArray.h libkern/c++/OSNumber.h \
               pexpert/pexpert.h
# FW_DIRS=../fw:../fw-gen2-linux: the driver with the firmwares of make GEN2_LINUX=1
FW_DIRS ?= ../fw
SIM_FW = 'ibt-0041-0041.*' 'ibt-0291-0291.*' 'ibt-19-0-4.*' 'ibt-19-16-4.*' 'ibt-20-1-3.*' 'ibt-12-16.*' 'ibt-hw-37.8.*'
SIM_FLAGS = -std=gnu++17 -g -O1 -Wall -Wno-sign-compare -Wno-unused-variable -Wno-unused-label -Wno-overloaded-virtual $(SAN) \
            -Ibuild/stubs -Istubs -I$(DRV)
RUST_SRC = $(wildcard ../IntelBTCoreRust/src/*.rs)

all: test

build/ibt_core.o: $(RUST_SRC) ../IntelBTCoreRust/build-object.sh
	mkdir -p build
	cd ../IntelBTCoreRust && OUT=$(abspath $@) ./build-object.sh

build/reference.inc: gen_reference.py $(wildcard ../src/driver/*.cpp ../src/driver/*.h ../src/driver/*.hpp)
	mkdir -p build
	python3 -I gen_reference.py $@

build/core_diff: core_diff.cpp build/reference.inc build/ibt_core.o ../src/driver/ibt_core.h
	$(CXX) $(CXXFLAGS) -Ibuild -I../src/driver core_diff.cpp build/ibt_core.o -o $@

build/stubs/.done: stubs/kernel_stub.h Makefile
	for h in $(STUB_HEADERS); do mkdir -p build/stubs/$$(dirname $$h) && echo '#include "kernel_stub.h"' > build/stubs/$$h || exit 1; done
	echo '#include <zlib.h>' > build/stubs/libkern/zlib.h
	touch $@

build/FwBinary.cpp: ../scripts/gen_fw.py Makefile $(wildcard ../fw/* ../fw-gen2-linux/*)
	mkdir -p build
	python3 -I ../scripts/gen_fw.py $(FW_DIRS) $@ $(SIM_FW)

SIM_DEPS = driver_sim.cpp build/FwBinary.cpp build/stubs/.done $(wildcard $(DRV)/*.cpp $(DRV)/*.h $(DRV)/*.hpp)

# once with the Rust parsers and once with the C++ of RUST=0
build/driver_sim: $(SIM_DEPS) build/ibt_core.o
	$(CXX) $(SIM_FLAGS) driver_sim.cpp build/FwBinary.cpp $(DRV_SRC) build/ibt_core.o -lz -o $@

build/driver_sim_cpp: $(SIM_DEPS)
	$(CXX) $(SIM_FLAGS) -DIBT_RUST_NO driver_sim.cpp build/FwBinary.cpp $(DRV_SRC) -lz -o $@

build/plugin.inc: gen_plugin.py ../src/IntelBTUnified.cpp
	mkdir -p build
	python3 -I gen_plugin.py $@

build/plugin_test: plugin_test.cpp build/plugin.inc $(DRV)/HostDefaults.h
	$(CXX) -std=gnu++17 -g -O1 -Wall -Wno-unused -Wno-unknown-pragmas $(SAN) -Ibuild -I$(DRV) plugin_test.cpp -o $@ -pthread

test: build/core_diff build/driver_sim build/driver_sim_cpp build/plugin_test
	python3 -I check_a2dp_test.py
	./build/plugin_test
	./build/driver_sim
	./build/driver_sim_cpp
	cd ../IntelBTCoreRust && cargo test --lib
	CASES=$(CASES) ./build/core_diff

clean:
	rm -rf build

.PHONY: all test clean
.DELETE_ON_ERROR:
