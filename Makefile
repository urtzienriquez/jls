CC ?= cc
PREFIX ?= $(HOME)/.local

CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -pthread
CPPFLAGS += -Ivendor/tree-sitter-julia -DJLS_JULIA_DIR='"$(abspath julia)"'
LDLIBS += -ltree-sitter -pthread

SRC := $(filter-out src/dump.c,$(wildcard src/*.c))
OBJ := $(SRC:src/%.c=build/%.o) build/ts_parser.o build/ts_scanner.o

build/jls: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

build/%.o: src/%.c $(wildcard src/*.h) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

build/jworker.o build/index.o: $(wildcard julia/*.jl) # (built in)

# the Julia grammar (vendored, generated code: no warnings)
build/ts_parser.o: vendor/tree-sitter-julia/parser.c | build
	$(CC) -O2 -std=gnu11 -Ivendor/tree-sitter-julia -w -c -o $@ $<
build/ts_scanner.o: vendor/tree-sitter-julia/scanner.c | build
	$(CC) -O2 -std=gnu11 -Ivendor/tree-sitter-julia -w -c -o $@ $<

# a debugging tool: the analysis of a file
build/dump: src/dump.c $(filter-out build/main.o,$(OBJ))
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

build:
	mkdir -p build

# for clangd
compile_flags.txt:
	printf '%s\n' -std=gnu11 -Wall -Wextra -Ivendor/tree-sitter-julia '-DJLS_JULIA_DIR="$(abspath julia)"' > $@

install: build/jls
	install -Dm755 build/jls $(PREFIX)/bin/jls

test: build/jls
	python3 tests/run.py

clean:
	rm -rf build

.PHONY: install test clean compile_flags.txt
