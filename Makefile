# hola-cc-runtime — GPL-3.0-or-later runtime for hola-cc compiled programs.
#
# Builds the two runtime libraries and the Hola ADK they link against.
# This tree contains NO compiler: see README.md.
#
#   make adk          build hola_core ADK -> build/adk/{include,lib}
#   make              build libholart.a + libholart_agent.a + libcjson.a + libgc.a
#   make test         build an example and run the e2e mock tests
#   make dist         hola-cc-runtime-<version>-linux-x86_64.tar.gz
#   make install PREFIX=... / uninstall
#
# Requires: C11 compiler, flex/bison not needed here, libcurl+sqlite3 dev
# headers, clang+LLVM for compiling example .hl programs (via hola-cc).
CC       ?= cc
CLANG    ?= clang
CFLAGS   ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
HOLA_ADK_DIR ?=
BUILD    := build
VERSION  := $(shell cat VERSION 2>/dev/null || echo 0.1.0)
PREFIX   ?= $(HOME)/.local
DIST_NAME := hola-cc-runtime-$(VERSION)-linux-x86_64
DIST_DIR  := dist/$(DIST_NAME)
RT_DIR   := $(abspath $(BUILD))
ADK_DIR  := $(RT_DIR)/adk
LOCAL_ADK := $(ADK_DIR)/lib/libhola.a

GC_CFLAGS := -O2 -fPIC -Ithird_party/bdwgc/include -DALL_INTERIOR_POINTERS -DENABLE_DISCLAIM -DGC_ATOMIC_UNCOLLECTABLE -DGC_GCJ_SUPPORT -DJAVA_FINALIZATION -DNO_EXECUTE_PERMISSION -DUSE_MMAP -DUSE_MUNMAP
GC_SRCS := alloc reclaim allchblk misc mach_dep os_dep mark mark_rts headers blacklst finalize new_hblk dbg_mlc malloc typd_mlc ptr_chck gcj_mlc dyn_load backgraph checksums obj_map specific fnlz_mlc mallocx gc_dlopen thread_local_alloc
GC_OBJS := $(addprefix $(BUILD)/gc/,$(addsuffix .o,$(GC_SRCS)))
RT_CFLAGS := -O2 -g -fPIC -Wall -Wextra -Wno-unused-parameter -Iruntime -Ithird_party/cjson -Ithird_party/bdwgc/include

.PHONY: all clean adk test dist install uninstall FORCE

ALL := $(BUILD)/libholart.a $(BUILD)/libcjson.a $(BUILD)/libgc.a $(BUILD)/libholart_agent.a

all: $(ALL)

$(BUILD):
	mkdir -p $(BUILD)

# ---- Hola ADK (from hola_core/ in this tree) --------------------------
adk: $(LOCAL_ADK)

$(LOCAL_ADK): hola_core/Makefile hola_core/include/hola/*.h hola_core/src/*.c hola_core/third_party/cJSON.c plugins/coder_tools/plugin.c plugins/git/plugin.c | $(BUILD)
	bash scripts/build-adk.sh "$(ADK_DIR)"

$(BUILD)/rt_core.o: runtime/rt_core.c runtime/hl_rt.h runtime/chacha20.h | $(BUILD)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(BUILD)/rt_main.o: runtime/rt_main.c runtime/hl_rt.h | $(BUILD)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(BUILD)/libholart.a: $(BUILD)/rt_core.o $(BUILD)/rt_main.o
	ar rcs $@ $^

$(BUILD)/gc:
	@test -f third_party/bdwgc/alloc.c || { echo "third_party/bdwgc is missing"; exit 1; }
	mkdir -p $(BUILD)/gc

$(BUILD)/gc/%.o: third_party/bdwgc/%.c | $(BUILD)/gc
	$(CC) $(GC_CFLAGS) -c $< -o $@

$(BUILD)/libgc.a: $(GC_OBJS)
	ar rcs $@ $^

$(BUILD)/cJSON.o: third_party/cjson/cJSON.c | $(BUILD)
	$(CC) -O2 -fPIC -c $< -o $@

$(BUILD)/libcjson.a: $(BUILD)/cJSON.o
	ar rcs $@ $^

$(BUILD)/rt_agent.o: runtime/rt_agent.c runtime/hl_rt.h $(LOCAL_ADK) | $(BUILD)
	$(CC) $(RT_CFLAGS) -I$(ADK_DIR)/include -c $< -o $@

$(BUILD)/libholart_agent.a: $(BUILD)/rt_agent.o
	ar rcs $@ $^

# ---- tests ------------------------------------------------------------
test: all
	@echo "== runtime libraries built:"
	ar t $(BUILD)/libholart.a
	ar t $(BUILD)/libholart_agent.a
	ar t $(ADK_DIR)/lib/libhola.a | head -5
	@echo "== example builds with holacc against this runtime (needs hola-cc on PATH or HOLACC=):"
	@if command -v $${HOLACC:-holacc} >/dev/null 2>&1; then \
		HOLACC=$${HOLACC:-holacc} HOLA_ADK_DIR="$(ADK_DIR)" bash tests/run_example.sh; \
	else echo "(holacc not found; skipping example build)"; fi

# ---- distribution -----------------------------------------------------
#   <prefix>/lib/holacc/       libholart.a libholart_agent.a libcjson.a libgc.a
#   <prefix>/lib/hola-adk/     the Hola ADK (headers, libhola.a, libhola_tools.a)
#   <prefix>/share/hola-cc-runtime/  README, LICENSE, NOTICE, VERSION, examples
dist: all
	rm -rf $(DIST_DIR)
	$(MAKE) --no-print-directory install PREFIX=$(abspath $(DIST_DIR))
	cp scripts/install.sh $(DIST_DIR)/install.sh
	cp VERSION LICENSE NOTICE README.md $(DIST_DIR)/
	tar -C dist -czf dist/$(DIST_NAME).tar.gz $(DIST_NAME)
	@echo dist/$(DIST_NAME).tar.gz

install: all
	mkdir -p $(PREFIX)/lib/holacc $(PREFIX)/lib/hola-adk $(PREFIX)/share/hola-cc-runtime
	install -m 644 $(BUILD)/libholart.a $(BUILD)/libholart_agent.a $(BUILD)/libcjson.a $(BUILD)/libgc.a $(PREFIX)/lib/holacc/
	cp -R $(ADK_DIR)/. $(PREFIX)/lib/hola-adk/
	cp -R README.md LICENSE NOTICE VERSION examples scripts $(PREFIX)/share/hola-cc-runtime/

uninstall:
	rm -rf $(PREFIX)/lib/holacc $(PREFIX)/lib/hola-adk $(PREFIX)/share/hola-cc-runtime

clean:
	rm -rf $(BUILD) dist

FORCE:
