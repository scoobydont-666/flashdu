CXX ?= g++
CXXFLAGS ?= -O3 -DNDEBUG -flto=auto -fstack-protector-strong -D_FORTIFY_SOURCE=2
CPPFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -D_FILE_OFFSET_BITS=64
CPPFLAGS += -DFLASHDU_VERSION='"$(shell cat VERSION)"'
LDLIBS += -l:libsqlite3.so.0 -lcrypto -pthread
PREFIX ?= $(HOME)/.local
SOURCES := $(wildcard src/*.cpp)
HEADERS := $(wildcard src/*.hpp)
SANITIZE = -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -no-pie
SUITES = integration churn overflow live startup kernel storage timeline intelligence observable governance multifs_and_regressions identity benchmark

flashdu: client/front.cpp src/live.hpp flashdu-core
	$(CXX) $(CPPFLAGS) -Os -fno-exceptions -fno-rtti -static -s -D_FORTIFY_SOURCE=2 -fstack-protector-strong client/front.cpp -o $@

flashdu-core: $(SOURCES) $(HEADERS) VERSION Makefile
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) -o $@ $(LDLIBS)

install: flashdu
	install -Dm755 flashdu-core "$(DESTDIR)$(PREFIX)/bin/flashdu-core"
	install -Dm755 flashdu "$(DESTDIR)$(PREFIX)/bin/flashdu"

test: flashdu
	@$(MAKE) --no-print-directory run-tests

run-tests:
	@set -e; for suite in $(SUITES); do echo "Testing $$suite"; python3 tests/$$suite.py; done

build/sanitized/flashdu-core: $(SOURCES) $(HEADERS) VERSION Makefile
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(SANITIZE) $(SOURCES) $(LDFLAGS) -o $@ $(LDLIBS)

build/sanitized/flashdu: client/front.cpp src/live.hpp build/sanitized/flashdu-core
	$(CXX) $(CPPFLAGS) $(SANITIZE) -fno-exceptions -fno-rtti client/front.cpp -o $@

test-asan: build/sanitized/flashdu
	ASAN_OPTIONS=$${ASAN_OPTIONS:-detect_leaks=1:halt_on_error=1} \
	UBSAN_OPTIONS=$${UBSAN_OPTIONS:-halt_on_error=1} FLASHDU="$(CURDIR)/$<" $(MAKE) --no-print-directory run-tests

fuzz: flashdu
	python3 tests/fuzz.py --seeds 50

bench: flashdu
	python3 bench/bench.py

clean:
	rm -f flashdu flashdu-core build/sanitized/flashdu build/sanitized/flashdu-core

.PHONY: install clean test run-tests test-asan bench fuzz
