SHELL := /bin/sh
PROTOCOL_ROOT ?= ../exim-observer-protocol
EXIM_SOURCE_ROOT ?= $(PROTOCOL_ROOT)/.tools
# Reuse explicitly installed local C development tools, never install during builds.
export PATH := $(abspath $(PROTOCOL_ROOT))/.tools/venv/bin:$(abspath $(PROTOCOL_ROOT))/.tools/bin:$(PATH)
CC ?= gcc
EXIM_VERSION ?= 4.100.2
EXIM_VERSIONS := 4.100.2 4.100.3
EXIM_TARGETS := $(addprefix exim-,$(EXIM_VERSIONS))
WARNINGS := -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -Wconversion -Wsign-conversion -Wundef -Wcast-qual -Wwrite-strings -Wstrict-prototypes -Wmissing-prototypes -Werror=implicit-function-declaration
.PHONY: all build $(EXIM_TARGETS) patch-apply
all: build
build: check-protocol
	python3 scripts/build-exim.py --version $(EXIM_VERSION) --cc $(if $(filter default,$(origin CC)),gcc,$(CC)) --source-root $(EXIM_SOURCE_ROOT) --protocol-root $(PROTOCOL_ROOT)
$(EXIM_TARGETS): exim-%:
	$(MAKE) build EXIM_VERSION=$*
patch-apply:
	@set -e; for version in $(EXIM_VERSIONS); do \
	  python3 scripts/build-exim.py --version $$version --patch-only --source-root $(EXIM_SOURCE_ROOT); \
	done
CPPFLAGS := -Isrc -I$(PROTOCOL_ROOT)/include -I$(PROTOCOL_ROOT)/c/include
CFLAGS ?= -O2 -g
override CFLAGS += -std=c11 $(WARNINGS)
PROTOCOL_C := $(PROTOCOL_ROOT)/c/src/codec.c $(PROTOCOL_ROOT)/c/src/validation.c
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
test-vectors: check-protocol
	$(MAKE) -C $(PROTOCOL_ROOT) test-vectors
integration: build
	PROTOCOL_ROOT=$(PROTOCOL_ROOT) python3 tests/integration/minimal.py --version $(EXIM_VERSION) --cc $(if $(filter default,$(origin CC)),gcc,$(CC))
format fmt:
	clang-format -i src/*.c src/*.h src/compat/*.h tests/unit/*.c
format-check:
	clang-format --dry-run --Werror src/*.c src/*.h src/compat/*.h tests/unit/*.c
lint:
	python3 $(PROTOCOL_ROOT)/tools/check-content.py
	clang-tidy src/event_socket.c src/service.c tests/unit/*.c -- -D_GNU_SOURCE=1 $(CPPFLAGS) -std=c11
	cppcheck --enable=warning,style,performance,portability --error-exitcode=1 --std=c11 --suppress=missingIncludeSystem -D_GNU_SOURCE=1 $(CPPFLAGS) src/event_socket.c src/service.c tests/unit/*.c
check: check-protocol format-check lint test patch-apply
check-all: check
	$(MAKE) test-compilers
.PHONY: test-compilers
test-compilers: check-protocol
	@set -e; for cc in gcc clang; do \
	  $(MAKE) unit CC=$$cc CFLAGS='-O2 -g -Werror'; \
	  for version in $(EXIM_VERSIONS); do \
	    $(MAKE) integration CC=$$cc EXIM_VERSION=$$version; \
	  done; \
	done
test-sanitize:
	mkdir -p build
	clang $(CPPFLAGS) -std=c11 $(WARNINGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer src/event_socket.c $(PROTOCOL_C) tests/unit/test_event_socket.c -o build/test-sanitize
	./build/test-sanitize
	clang -D_GNU_SOURCE=1 $(CPPFLAGS) -std=c11 $(WARNINGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer $(SERVICE_C) $(PROTOCOL_C) tests/unit/test_service.c -o build/test-sanitize-service
	./build/test-sanitize-service

.PHONY: check-protocol fetch-sources
check-protocol:
	python3 scripts/check-protocol.py $(PROTOCOL_ROOT)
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
tls-openssl tls-gnutls: tls-%: check-protocol
	python3 scripts/build-exim.py --version $(EXIM_VERSION) --cc gcc --source-root $(EXIM_SOURCE_ROOT) --protocol-root $(PROTOCOL_ROOT) --tls $*
	PROTOCOL_ROOT=$(PROTOCOL_ROOT) python3 tests/integration/tls.py $(EXIM_VERSION)-gcc-$*

.PHONY: pin
# Accept the reviewed protocol commit checked out beside this repository.
pin:
	python3 $(PROTOCOL_ROOT)/tools/pin-siblings.py
