SHELL := /bin/sh
PROTOCOL := protocol
include $(PROTOCOL)/flags.mk
EXIM_SOURCE_ROOT ?= .tools
# Reuse explicitly installed local C development tools, never install during builds.
export PATH := $(CURDIR)/.tools/venv/bin:$(CURDIR)/.tools/bin:$(PATH)
# make always defines CC, so ?= would keep its cc.
ifeq ($(origin CC),default)
CC := gcc
endif
EXIM_VERSION ?= 4.100.2
EXIM_VERSIONS := 4.100.2 4.100.3
EXIM_TARGETS := $(addprefix exim-,$(EXIM_VERSIONS))
.PHONY: all build $(EXIM_TARGETS) patch-apply
all: build
build:
	python3 scripts/build-exim.py --version $(EXIM_VERSION) --cc $(CC) --source-root $(EXIM_SOURCE_ROOT)
$(EXIM_TARGETS): exim-%:
	$(MAKE) build EXIM_VERSION=$*
patch-apply:
	@set -e; for version in $(EXIM_VERSIONS); do \
	  python3 scripts/build-exim.py --version $$version --patch-only --source-root $(EXIM_SOURCE_ROOT); \
	done
CPPFLAGS := -Isrc -I$(PROTOCOL)/include -I$(PROTOCOL)/c/include
CFLAGS ?= -O2 -g
override CFLAGS += -std=c11 $(WARNINGS)
PROTOCOL_C := $(PROTOCOL)/c/src/codec.c $(PROTOCOL)/c/src/validation.c
SERVICE_C := src/service.c src/event_socket.c
.PHONY: test unit FORCE integration test-vectors format fmt format-check lint check check-all test-sanitize
# This small test binary is rebuilt so compiler/flag/header changes cannot reuse it.
FORCE:
build/test-event-socket: tests/unit/test_event_socket.c src/event_socket.c src/event_socket.h $(PROTOCOL_C) FORCE
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) src/event_socket.c $(PROTOCOL_C) $< -o $@
build/test-service: tests/unit/test_service.c $(SERVICE_C) src/service.h src/event_socket.h $(PROTOCOL_C) FORCE
	mkdir -p build
	$(CC) -D_GNU_SOURCE=1 $(CPPFLAGS) $(CFLAGS) $(SERVICE_C) $(PROTOCOL_C) $< -o $@
unit: build/test-event-socket build/test-service
	./build/test-event-socket
	./build/test-service
test: unit test-vectors test-build
test-vectors:
	$(MAKE) -C $(PROTOCOL) test-vectors
integration: build
	python3 tests/integration/minimal.py --version $(EXIM_VERSION) --cc $(CC)
format fmt:
	clang-format -i src/*.c src/*.h src/compat/*.h tests/unit/*.c
format-check:
	clang-format --dry-run --Werror src/*.c src/*.h src/compat/*.h tests/unit/*.c
lint:
	python3 $(PROTOCOL)/tools/check-content.py
	clang-tidy src/event_socket.c src/service.c tests/unit/*.c -- -D_GNU_SOURCE=1 $(CPPFLAGS) -std=c11
	cppcheck --enable=warning,style,performance,portability --error-exitcode=1 --std=c11 --suppress=missingIncludeSystem -D_GNU_SOURCE=1 $(CPPFLAGS) src/event_socket.c src/service.c tests/unit/*.c
check: format-check lint test patch-apply check-protocol
check-all: check
	$(MAKE) test-compilers
.PHONY: test-compilers
test-compilers:
	@set -e; for cc in gcc clang; do \
	  $(MAKE) unit CC=$$cc CFLAGS='-O2 -g -Werror'; \
	  for version in $(EXIM_VERSIONS); do \
	    $(MAKE) integration CC=$$cc EXIM_VERSION=$$version; \
	  done; \
	done
test-sanitize:
	mkdir -p build
	clang $(CPPFLAGS) $(SANITIZE) src/event_socket.c $(PROTOCOL_C) tests/unit/test_event_socket.c -o build/test-sanitize
	./build/test-sanitize
	clang -D_GNU_SOURCE=1 $(CPPFLAGS) $(SANITIZE) $(SERVICE_C) $(PROTOCOL_C) tests/unit/test_service.c -o build/test-sanitize-service
	./build/test-sanitize-service

.PHONY: check-protocol fetch-sources
check-protocol:
	$(MAKE) -C $(PROTOCOL) check
# Explicit setup; ordinary build/test/check never download sources or tools.
fetch-sources:
	@set -e; for version in $(EXIM_VERSIONS); do \
	  python3 scripts/fetch-exim.py --source-root $(EXIM_SOURCE_ROOT) --version $$version; \
	done

.PHONY: test-build
test-build:
	python3 -m unittest discover -s tests/build -v

.PHONY: test-tls tls-openssl tls-gnutls
test-tls: tls-openssl tls-gnutls
tls-openssl tls-gnutls: tls-%:
	python3 scripts/build-exim.py --version $(EXIM_VERSION) --cc gcc --source-root $(EXIM_SOURCE_ROOT) --tls $*
	python3 tests/integration/tls.py $(EXIM_VERSION)-gcc-$*
