# Host tests of IntelBTCoreRust against the C++ it replaced (the IBT_RUST_NO code of src/driver, see
# gen_reference.py), under ASan/UBSan. Needs cargo (rustup) and clang++ on PATH.
#   make -C tests                 make -C tests CASES=1000000
CXX ?= clang++
CASES ?= 200000
# alignment: the C++ reads TLV values through unaligned uint32_t pointers (fine on x86)
SAN = -fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined
CXXFLAGS = -std=c++17 -g -O1 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-label $(SAN)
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

test: build/core_diff
	cd ../IntelBTCoreRust && cargo test --lib
	CASES=$(CASES) ./build/core_diff

clean:
	rm -rf build

.PHONY: all test clean
