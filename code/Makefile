CXX      := g++
# Ubuntu 20.04 ships g++-9 which uses -std=c++2a; newer toolchains accept -std=c++20.
CXXSTD   := $(shell $(CXX) -std=c++20 -E -x c++ /dev/null > /dev/null 2>&1 && echo -std=c++20 || echo -std=c++2a)
WARN     := -Wall -Wextra -Wpedantic -Wshadow
OPT      := -O2 -march=native -DNDEBUG
DBG      := -O0 -g3 -fsanitize=address,undefined
INC      := -Iinclude
LIBS     := -lrt -pthread

SRC      := src/main.cpp
LOB_SRC  := src/lobster_run.cpp
TEST_SRC := tests/test_book.cpp tests/test_features.cpp tests/test_allocator.cpp

BIN_DIR  := build
BIN      := $(BIN_DIR)/mm
LOB_BIN  := $(BIN_DIR)/lobster_run
TEST_BIN := $(BIN_DIR)/run_tests

.PHONY: all clean run test debug lobster

all: $(BIN) $(LOB_BIN)

lobster: $(LOB_BIN)

$(LOB_BIN): $(LOB_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $< -o $@ $(LIBS)


$(BIN): $(SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $< -o $@ $(LIBS)

$(TEST_BIN): $(TEST_SRC) $(wildcard include/*.hpp) | $(BIN_DIR)
	$(CXX) $(CXXSTD) $(WARN) $(OPT) $(INC) $(TEST_SRC) -o $@ $(LIBS)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

debug: CXXFLAGS_OVERRIDE := $(DBG)
debug: clean
	$(CXX) $(CXXSTD) $(WARN) $(DBG) $(INC) $(SRC) -o $(BIN) $(LIBS)

run: $(BIN)
	./$(BIN)

test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BIN_DIR)
