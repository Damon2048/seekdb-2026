CXX ?= g++
CXXFLAGS ?= -std=c++20 -O3 -DNDEBUG -Wall -Wextra -Wpedantic -static-libstdc++ -static-libgcc
SOURCES := src/minivectordb/main.cpp src/minivectordb/sql.cpp src/minivectordb/codec.cpp src/minivectordb/storage.cpp src/minivectordb/engine.cpp
HEADERS := $(wildcard src/minivectordb/*.hpp)

.PHONY: all clean test debug
all: build/minivectordb
build/minivectordb: $(SOURCES) $(HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) $(SOURCES) -o $@
debug: build/minivectordb-debug
build/minivectordb-debug: $(SOURCES) $(HEADERS)
	mkdir -p build
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -Wpedantic $(SOURCES) -o $@
build/parser-test: tests/parser_test.cpp src/minivectordb/sql.cpp src/minivectordb/codec.cpp $(HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) -UNDEBUG -Isrc tests/parser_test.cpp src/minivectordb/sql.cpp src/minivectordb/codec.cpp -o $@
build/storage-test: tests/storage_unit.cpp src/minivectordb/storage.cpp $(HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) -UNDEBUG -Isrc tests/storage_unit.cpp src/minivectordb/storage.cpp -o $@
test: all build/parser-test build/storage-test
	./build/parser-test
	./build/storage-test
	python3 tests/engine_regression.py --binary $(CURDIR)/build/minivectordb
	python3 tests/regression.py --binary $(CURDIR)/build/minivectordb
clean:
	rm -f build/minivectordb build/minivectordb-debug build/parser-test build/storage-test
