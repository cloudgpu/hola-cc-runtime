ROOT := $(abspath ../..)
HOLACC := $(ROOT)/build/holacc
PLUGIN_DIR ?= $(HOME)/.local/share/gedit/plugins
PKGS := gedit libpeas-1.0 libgedit-tepl-6 gtk+-3.0 gio-unix-2.0

ADK_CANDIDATES := $(HOLA_ADK_DIR) /opt/hola/hola_core $(HOME)/.local/hola/hola_core $(ROOT)/.hola-adk
ADK := $(firstword $(foreach d,$(ADK_CANDIDATES),$(if $(wildcard $(d)/lib/libhola.a),$(if $(wildcard $(d)/lib/libhola_tools.a),$(d)))))

.PHONY: all toolchain check install uninstall clean

all: libgeditagent.so libgeditagentplugin.so

toolchain:
	@test -n "$(ADK)" || { echo "No Hola ADK found. Run $(ROOT)/bootstrap.sh once, or set HOLA_ADK_DIR."; exit 1; }
	$(MAKE) -C $(ROOT) HOLA_ADK_DIR=$(ADK)

libgeditagent.so: agent.hl toolchain
	HOLA_ADK_DIR=$(ADK) $(HOLACC) build agent.hl --shared -o $@

libgeditagentplugin.so: plugin.c libgeditagent.so
	$(CC) -O2 -Wall -fPIC -shared $(shell pkg-config --cflags $(PKGS)) $< -o $@ \
		-L. -lgeditagent -Wl,-rpath,'$$ORIGIN' $(shell pkg-config --libs $(PKGS))

check: toolchain
	HOLA_ADK_DIR=$(ADK) $(HOLACC) check agent.hl

install: all
	mkdir -p $(PLUGIN_DIR)
	install -m 755 libgeditagent.so libgeditagentplugin.so $(PLUGIN_DIR)/
	install -m 644 geditagent.plugin $(PLUGIN_DIR)/

uninstall:
	rm -f $(PLUGIN_DIR)/libgeditagent.so $(PLUGIN_DIR)/libgeditagentplugin.so $(PLUGIN_DIR)/geditagent.plugin

clean:
	rm -f libgeditagent.so libgeditagentplugin.so
