CXX      := g++
# Ubuntu 20.04 ships g++-9 which uses -std=c++2a; newer toolchains accept -std=c++20.
CXXSTD   := $(shell $(CXX) -std=c++20 -E -x c++ /dev/null > /dev/null 2>&1 && echo -std=c++20 || echo -std=c++2a)
WARN     := -Wall -Wextra -Wpedantic -Wshadow
OPT      := -O2 -march=native -DNDEBUG
DBG      := -O0 -g3 -fsanitize=address,undefined
INC      := -Iinclude
LIBS     := -lrt -pthread

# Sanitizer presets — used by `make test-asan / test-ubsan / test-tsan`.
# ASan and TSan are mutually exclusive; UBSan composes with either.
SAN_ASAN  := -O1 -g3 -fsanitize=address  -fno-omit-frame-pointer
SAN_UBSAN := -O1 -g3 -fsanitize=undefined -fno-omit-frame-pointer
SAN_TSAN  := -O1 -g3 -fsanitize=thread    -fno-omit-frame-pointer

SRC      := src/main.cpp
LOB_SRC  := src/lobster_run.cpp
TEST_SRC := tests/test_book.cpp tests/test_features.cpp tests/test_allocator.cpp tests/test_concurrent.cpp

BIN_DIR     := build
BIN         := $(BIN_DIR)/mm
LOB_BIN     := $(BIN_DIR)/lobster_run
TEST_BIN    := $(BIN_DIR)/run_tests
TEST_ASAN   := $(BIN_DIR)/run_tests_asan
TEST_UBSAN  := $(BIN_DIR)/run_tests_ubsan
TEST_TSAN   := $(BIN_DIR)/run_tests_tsan
ARENA_SRC   := tests/test_arena_only.cpp
ARENA_BIN   := $(BIN_DIR)/test_arena_only

.PHONY: all clean run test test-asan test-ubsan test-tsan test-all debug lobster test-arena

all: $(BIN) $(LOB_BIN)

lobster: $(LOB_BIN)

$(LOB_BIN): $(LOB_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $< -o $@ $(LIBS)

$(BIN): $(SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $< -o $@ $(LIBS)

$(TEST_BIN): $(TEST_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $(TEST_SRC) -o $@ $(LIBS)

$(TEST_ASAN): $(TEST_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(SAN_ASAN) $(INC) $(TEST_SRC) -o $@ $(LIBS)

$(TEST_UBSAN): $(TEST_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(SAN_UBSAN) $(INC) $(TEST_SRC) -o $@ $(LIBS)

# TSan requires libtsan_preinit.o which isn't shipped with stock g++-9 on
# Ubuntu 20.04.  Detect and emit a friendly message instead of failing.
TSAN_AVAILABLE := $(shell echo 'int main(){}' | $(CXX) -fsanitize=thread -x c++ - -o /tmp/.tsan_probe 2>/dev/null && echo 1 || echo 0)

$(TEST_TSAN): $(TEST_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
ifeq ($(TSAN_AVAILABLE),1)
	$(CXX) $(CXXSTD) $(WARN) $(SAN_TSAN) $(INC) $(TEST_SRC) -o $@ $(LIBS)
else
	@echo "TSan unavailable on this toolchain (libtsan_preinit.o missing). Install libtsan-dev or use clang." \
	  | tee $@.skipped
	@echo '#!/bin/sh' > $@
	@echo 'echo "[tsan] skipped — toolchain has no libtsan_preinit.o"' >> $@
	@chmod +x $@
endif

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

debug: clean | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(DBG) $(INC) $(SRC) -o $(BIN) $(LIBS)

run: $(BIN)
	./$(BIN)

test: $(TEST_BIN)
	./$(TEST_BIN)

test-asan: $(TEST_ASAN)
	timeout 60 env ASAN_OPTIONS=detect_leaks=0:abort_on_error=0 ./$(TEST_ASAN)

test-ubsan: $(TEST_UBSAN)
	timeout 60 env UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$(TEST_UBSAN)

test-tsan: $(TEST_TSAN)
	timeout 60 env TSAN_OPTIONS=halt_on_error=1 ./$(TEST_TSAN)

# All three sanitizers in sequence; CI-friendly target.
test-all: test test-asan test-ubsan test-tsan

$(ARENA_BIN): $(ARENA_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $< -o $@ $(LIBS)

test-arena: $(ARENA_BIN)
	./$(ARENA_BIN) && echo "Arena test passed" && echo "exit=0"

clean:
	rm -rf $(BIN_DIR)
