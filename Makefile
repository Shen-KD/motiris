# motiris - Iris as a mote. Zero-dependency C11 build.
#
# Component layout (each compiles into a static archive, then linked):
#   src/core/    agent loop, config, transports      -> libmotiris_core.a
#   src/tools/   built-in tool bundles               -> libmotiris_tools.a
#   src/harness/ repl, gateway, cron, plugins, mcp, optional TTS -> harness.a
#   src/vendor/  vendored cJSON (MIT)                - linked directly
#   deps/        linenoise (line editing), libcurl headers
CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE
.DEFAULT_GOAL := motiris
# include paths live in CPPFLAGS so overriding CFLAGS (e.g. -Werror in CI)
# never drops the vendored headers
CPPFLAGS ?= -Iinclude -Isrc/vendor -Ideps/libcurl/include -Ideps/linenoise
# build metadata for --version (survives CFLAGS overrides in CI)
MOTIRIS_SHA := $(shell git rev-parse --short HEAD 2>/dev/null || echo dev)
MOTIRIS_DT  := $(shell date -u +%Y%m%d)
MOTIRIS_VERSION := $(shell git describe --tags --abbrev=0 2>/dev/null || echo 0.1.0)
CPPFLAGS += -DMOTIRIS_SHA=\"$(MOTIRIS_SHA)\" -DMOTIRIS_DT=\"$(MOTIRIS_DT)\" \
            -DMOTIRIS_VERSION=\"$(MOTIRIS_VERSION)\"
LDFLAGS ?= -Wl,-l:libcurl.so.4
THREAD_FLAGS = -pthread
PREFIX  ?= /usr/local

FILE_TOOLS ?= 1
SHELL_TOOLS ?= 1
MEMORY_TOOLS ?= 1
PERSISTENCE ?= 1
VISION_TOOLS ?= 0
TTS_TOOLS ?= 0
ifeq ($(SHELL_TOOLS),0)
CPPFLAGS += -DMOTIRIS_NO_SHELL=1
endif
CORE_SRC    = $(wildcard src/core/*.c)
TOOLS_ALL   = $(wildcard src/tools/*.c)
ifeq ($(VISION_TOOLS),0)
TOOLS_AVAILABLE = $(filter-out src/tools/visiontools.c,$(TOOLS_ALL))
else
TOOLS_AVAILABLE = $(TOOLS_ALL)
CPPFLAGS += -DMOTIRIS_VISION_TOOLS=1
endif
ifeq ($(FILE_TOOLS),0)
TOOLS_SRC   = $(filter-out src/tools/filetools.c,$(TOOLS_AVAILABLE))
else
TOOLS_SRC   = $(filter-out src/tools/filetools_nofs.c,$(TOOLS_AVAILABLE))
endif
ifeq ($(MEMORY_TOOLS),0)
TOOLS_SRC := $(filter-out src/tools/memorytools.c src/tools/memorytools_nofs.c,$(TOOLS_SRC)) \
	src/tools/memorytools_nofs.c
else
TOOLS_SRC := $(filter-out src/tools/memorytools_nofs.c,$(TOOLS_SRC))
endif
HARNESS_ALL = $(wildcard src/harness/*.c)
HARNESS_SRC = $(filter-out src/harness/checkpoints_nofs.c,$(HARNESS_ALL))
ifeq ($(PERSISTENCE),0)
HARNESS_SRC := $(filter-out src/harness/checkpoints.c,$(HARNESS_SRC)) \
	src/harness/checkpoints_nofs.c
CPPFLAGS += -DMOTIRIS_NO_PERSISTENCE=1
endif
ifeq ($(TTS_TOOLS),0)
HARNESS_SRC := $(filter-out src/harness/tts.c,$(HARNESS_SRC))
else
CPPFLAGS += -DMOTIRIS_TTS_TOOLS=1
endif
CORE_OBJ    = $(CORE_SRC:.c=.o)
TOOLS_OBJ   = $(TOOLS_SRC:.c=.o)
HARNESS_OBJ = $(HARNESS_SRC:.c=.o)
HDR = include/motiris.h

%.o: %.c $(HDR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(THREAD_FLAGS) -c $< -o $@

src/harness/repl.o src/harness/tts.o: src/harness/tts.h
src/tools/browser.o src/tools/subagent.o src/tools/childproc.o: \
	src/tools/childproc.h
# Full-CLI request/history/transport code is I/O-bound; compact host objects
# remain a build choice, not a CI gate. The strict probe stays -O2.
src/core/agent.o src/core/transport.o src/core/checkpoint.o \
	src/tools/filetools.o src/tools/memorytools.o: override CFLAGS += -Os
# C snapshot and host memory-file code have no exception unwinding; omit
# size-only unwind tables in the full CLI. Runtime RAM is measured by tests.
src/core/checkpoint.o src/tools/memorytools.o: override CFLAGS += \
	-fno-unwind-tables -fno-asynchronous-unwind-tables
# The host CLI/harness is I/O-bound and outside the agent/tool hot path.
# Optimize it for size without imposing a binary-size CI limit.
$(HARNESS_OBJ) src/main.o: override CFLAGS += -Os

libmotiris_core.a: $(CORE_OBJ)
	rm -f $@ && ar rcs $@ $^

libmotiris_tools.a: $(TOOLS_OBJ)
	rm -f $@ && ar rcs $@ $^

libmotiris_harness.a: $(HARNESS_OBJ)
	rm -f $@ && ar rcs $@ $^

motiris: libmotiris_core.a libmotiris_tools.a libmotiris_harness.a \
		src/main.o src/compat.o src/vendor/cJSON.o deps/linenoise/linenoise.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ src/main.o src/compat.o src/vendor/cJSON.o \
		deps/linenoise/linenoise.o \
		-Wl,--start-group libmotiris_core.a libmotiris_tools.a \
		libmotiris_harness.a -Wl,--end-group \
		$(LDFLAGS) $(THREAD_FLAGS) -ldl -Wl,--export-dynamic
	-strip $@

examples/hello_plugin.so: examples/hello_plugin.c include/motiris.h
	$(CC) $(CFLAGS) -fPIC -shared -Iinclude -Isrc/vendor -o $@ $<

plugins/context_compaction/context_compaction.so: plugins/context_compaction/context_compaction.c include/motiris.h
	$(CC) $(CFLAGS) -fPIC -shared -Iinclude -Isrc/vendor -o $@ $<

plugins: examples/hello_plugin.so plugins/context_compaction/context_compaction.so

test: motiris plugins
	sh tests/smoke.sh

# cJSON custom-hook ownership, print/copy OOM and shell-tree cleanup.
test-json-allocator:
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) -ffunction-sections -fdata-sections \
		-DHARNESS_HOOKS_GATEWAY tests/json_harness_hooks.c \
		src/vendor/cJSON.c src/core/json.c -Wl,--gc-sections -Wl,--wrap=free \
		$(LDFLAGS) -o build/json-harness-hooks-gateway
	$(CC) $(CFLAGS) $(CPPFLAGS) -ffunction-sections -fdata-sections \
		-DHARNESS_HOOKS_SESSION tests/json_harness_hooks.c \
		src/vendor/cJSON.c src/core/json.c -Wl,--gc-sections -Wl,--wrap=free \
		$(LDFLAGS) -o build/json-harness-hooks-session
	$(CC) $(CFLAGS) $(CPPFLAGS) -ffunction-sections -fdata-sections \
		-DHARNESS_HOOKS_MCP tests/json_harness_hooks.c \
		src/vendor/cJSON.c src/core/json.c -Wl,--gc-sections -Wl,--wrap=free \
		$(LDFLAGS) -o build/json-harness-hooks-mcp
	./build/json-harness-hooks-gateway
	./build/json-harness-hooks-session
	./build/json-harness-hooks-mcp
	$(CC) $(CFLAGS) $(CPPFLAGS) -o build/shell-json-unit \
		tests/shell_json_unit.c src/vendor/cJSON.c src/core/json.c $(LDFLAGS)
	./build/shell-json-unit
	$(MAKE) test-core-nofs NOFS_DIR=build/nofs-json-oom \
		NOFS_CFLAGS='$(NOFS_CFLAGS) -DMOTIRIS_TEST_MALLOC_WRAP' \
		CC='$(CC) -Wl,--wrap=malloc'

test-shell: motiris
	python3 tests/shell.py

test-provider-retry: motiris
	python3 tests/provider_retry.py

test-browser-subagent: motiris
	python3 tests/browser_subagent.py

WEBTOOLS_TEST_CFLAGS ?= -O1 -g -std=c11 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE
WEBTOOLS_TEST_LDFLAGS ?= -Wl,-l:libcurl.so.4

# Direct parser regression, including malformed/truncated DDG responses.
test-webtools-parser:
	@mkdir -p build
	$(CC) $(WEBTOOLS_TEST_CFLAGS) $(CPPFLAGS) \
		tests/webtools_parser.c src/vendor/cJSON.c src/core/json.c \
		$(WEBTOOLS_TEST_LDFLAGS) -o build/webtools-parser
	build/webtools-parser

# Direct file handler validation, bounds and atomic-write fault injection.
test-filetools: motiris
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) -o build/filetools-unit \
		tests/filetools_unit.c src/vendor/cJSON.c src/core/json.c $(LDFLAGS)
	./build/filetools-unit

# Host memory file fault injection plus model-driven integration coverage.
test-memory: motiris
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) -o build/memory-unit \
		tests/memory_unit.c src/vendor/cJSON.c src/core/json.c $(LDFLAGS)
	./build/memory-unit
	python3 tests/memory.py

# Direct core string-setter API regression: self-assignment and alias
# safety, fixed-capacity truncation, transactional OOM semantics (#81).
test-core-api: motiris
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) -o build/core-api-unit \
		tests/core_api_unit.c src/vendor/cJSON.o libmotiris_core.a \
		$(LDFLAGS) $(THREAD_FLAGS)
	build/core-api-unit

build/alloc_fail.so: tests/alloc_fail.c
	@mkdir -p build
	$(CC) $(CFLAGS) -shared -fPIC -o $@ $< -ldl

# Allocation fault-injection sweep: one failed allocation per process
# round must keep the constructor/setter/error contracts intact (#81).
test-setters-oom: test-core-api build/alloc_fail.so
	sh tests/setters_oom.sh

# Optional host-backed vision tool; clean rebuild isolates its compile flag.
test-vision:
	$(MAKE) clean
	$(MAKE) VISION_TOOLS=1 motiris
	sh tests/vision.sh

# Optional host-only external TTS adapter; fake engine, no audio device.
test-tts:
	$(MAKE) clean
	$(MAKE) TTS_TOOLS=1 motiris
	sh tests/tts.sh

# Core-only portability probe: strict C11, no POSIX/file I/O/libcurl.
# The small test adapter supplies only tool/schema registries and invokes echo.
NOFS_DIR      = build/nofs
NOFS_CFLAGS   ?= -O2 -std=c11 -Wall -Wextra -Werror
NOFS_CPPFLAGS = -Iinclude -Isrc/vendor -DMOTIRIS_NO_FILESYSTEM
NOFS_CORE_OBJ = $(patsubst src/core/%.c,$(NOFS_DIR)/%.o,$(CORE_SRC))

$(NOFS_DIR)/%.o: src/core/%.c $(HDR)
	@mkdir -p $(NOFS_DIR)
	$(CC) $(NOFS_CFLAGS) $(NOFS_CPPFLAGS) -c $< -o $@

$(NOFS_DIR)/cJSON.o: src/vendor/cJSON.c src/vendor/cJSON.h
	@mkdir -p $(NOFS_DIR)
	$(CC) $(NOFS_CFLAGS) $(NOFS_CPPFLAGS) -c $< -o $@

$(NOFS_DIR)/core_nofs.o: tests/core_nofs.c $(HDR)
	@mkdir -p $(NOFS_DIR)
	$(CC) $(NOFS_CFLAGS) $(NOFS_CPPFLAGS) -c $< -o $@

$(NOFS_DIR)/core-nofs-test: $(NOFS_CORE_OBJ) $(NOFS_DIR)/cJSON.o \
		$(NOFS_DIR)/core_nofs.o
	$(CC) $(NOFS_CFLAGS) -o $@ $^

test-core-nofs: $(NOFS_DIR)/core-nofs-test
	$<

# Full host CLI with the POSIX file backend replaced by bounded stubs and
# the optional shell subprocess backend compiled out.
test-nofs: test-core-nofs
	$(MAKE) clean
	$(MAKE) FILE_TOOLS=0 SHELL_TOOLS=0 MEMORY_TOOLS=0 motiris
	sh tests/nofs.sh

# Full host CLI without the optional stdio/atomic-rename checkpoint backend.
# Explicit file operations fail closed; REPL/gateway stay memory-only.
test-persistence:
	$(MAKE) clean
	$(MAKE) PERSISTENCE=0 motiris
	sh tests/persistence.sh

# run the full smoke suite inside a throwaway container: isolated HOME,
# ports and processes (no orphan mocks on the host)
test-docker:
	docker build -q -t motiris-test -f Dockerfile.test .
	docker run --rm -u $(shell id -u):$(shell id -g) \
		-v $(CURDIR):/app -w /app -e HOME=/tmp/home \
		motiris-test bash -c 'mkdir -p /tmp/home && make clean && make && sh tests/smoke.sh'

clean:
	rm -f motiris *.a build/memory-unit build/filetools-unit build/webtools-parser \
		build/core-api-unit build/alloc_fail.so build/repl_drop_async_wake.so \
		examples/hello_plugin.so plugins/context_compaction/context_compaction.so
	rm -rf build/nofs
	find src deps -name '*.o' -delete

install: motiris
	install -m 0755 motiris $(PREFIX)/bin/motiris

.PHONY: test test-shell test-browser-subagent test-filetools test-memory \
	test-webtools-parser test-vision test-tts test-core-nofs test-nofs \
	test-persistence test-docker clean install plugins
