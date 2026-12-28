CXX ?= g++
CXXFLAGS ?= -O3 -DNDEBUG -flto=auto -fstack-protector-strong -D_FORTIFY_SOURCE=2
CPPFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -D_FILE_OFFSET_BITS=64
LDLIBS += -l:libsqlite3.so.0 -lcrypto -pthread
PREFIX ?= $(HOME)/.local
SOURCES := $(wildcard src/*.cpp)
HEADERS := $(wildcard src/*.hpp)

flashdu: client/front.cpp src/live.hpp flashdu-core
	$(CXX) $(CPPFLAGS) -Os -fno-exceptions -fno-rtti -static -s -D_FORTIFY_SOURCE=2 -fstack-protector-strong client/front.cpp -o $@

flashdu-core: $(SOURCES) $(HEADERS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) -o $@ $(LDLIBS)

install: flashdu
	install -Dm755 flashdu-core "$(DESTDIR)$(PREFIX)/bin/flashdu-core"
	install -Dm755 flashdu "$(DESTDIR)$(PREFIX)/bin/flashdu"

test: flashdu
	python3 tests/integration.py
	python3 tests/churn.py
	python3 tests/overflow.py
	python3 tests/live.py
	python3 tests/startup.py
	python3 tests/kernel.py
	python3 tests/storage.py
	python3 tests/timeline.py
	python3 tests/intelligence.py
	python3 tests/observable.py
	python3 tests/governance.py

bench: flashdu
	python3 bench/bench.py

clean:
	rm -f flashdu flashdu-core

.PHONY: install clean test bench
