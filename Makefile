CC      ?= gcc
CFLAGS  := -std=c11 -O2 -Wall -Wextra -Werror -pthread -Iinclude -Isrc
LDFLAGS := -pthread

ifeq ($(USE_SBRK),1)
CFLAGS += -DMYALLOC_USE_SBRK
endif

ifeq ($(USE_MIMALLOC),1)
CFLAGS  += -DUSE_MIMALLOC
LDFLAGS += -lmimalloc
endif

ifeq ($(OS),Windows_NT)
EXE := .exe
else
EXE :=
endif

BUILD_DIR := build
CORE_SRCS := src/os_platform.c src/allocator.c
SO_SRCS   := $(CORE_SRCS) src/interpose.c

.PHONY: all lib test bench bench-quant preload-test clean

all: $(BUILD_DIR) lib $(BUILD_DIR)/test_unit$(EXE) $(BUILD_DIR)/test_multithread$(EXE) $(BUILD_DIR)/bench_alloc$(EXE) $(BUILD_DIR)/bench_quant$(EXE)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

ifeq ($(OS),Windows_NT)
lib:
	@echo "Skipping libmyalloc.so (LD_PRELOAD shared library targets Linux/POSIX)"
else
lib: $(BUILD_DIR)/libmyalloc.so

$(BUILD_DIR)/libmyalloc.so: $(SO_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden $(SO_SRCS) -o $@ $(LDFLAGS)
endif

$(BUILD_DIR)/test_unit$(EXE): $(CORE_SRCS) tests/test_unit.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CORE_SRCS) tests/test_unit.c -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_multithread$(EXE): $(CORE_SRCS) tests/test_multithread.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CORE_SRCS) tests/test_multithread.c -o $@ $(LDFLAGS)

$(BUILD_DIR)/bench_alloc$(EXE): $(CORE_SRCS) bench/bench_alloc.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CORE_SRCS) bench/bench_alloc.c -o $@ $(LDFLAGS)

$(BUILD_DIR)/bench_quant$(EXE): $(CORE_SRCS) bench/bench_quant.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CORE_SRCS) bench/bench_quant.c -o $@ $(LDFLAGS)

test: $(BUILD_DIR)/test_unit$(EXE) $(BUILD_DIR)/test_multithread$(EXE)
	./$(BUILD_DIR)/test_unit$(EXE)
	./$(BUILD_DIR)/test_multithread$(EXE)

bench: $(BUILD_DIR)/bench_alloc$(EXE)
	./$(BUILD_DIR)/bench_alloc$(EXE)

bench-quant: $(BUILD_DIR)/bench_quant$(EXE)
	./$(BUILD_DIR)/bench_quant$(EXE)

preload-test: $(BUILD_DIR)/libmyalloc.so
	bash scripts/test_linux_preload.sh

clean:
	rm -rf $(BUILD_DIR)
