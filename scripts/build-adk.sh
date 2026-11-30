#!/usr/bin/env bash
# build-adk.sh — build the Hola ADK for hola-cc-runtime from hola_core/ in
# this tree. Same artifact set as the Hola repo's scripts/build-adk.sh:
#   include/hola/*.h, include/cJSON.h   the core's public API
#   lib/libhola.a                        agent loop, providers, profiles, ...
#   lib/libhola_tools.a                  coder + git tools (register them with
#                                        hl_builtin_coder_tools()/hl_builtin_git())
#   VERSION, LICENSE, README
#
# usage: scripts/build-adk.sh [OUT_DIR]
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
version="$(cat "$root/VERSION" 2>/dev/null || echo 0.1.0)"
out="${1:-$root/build/adk}"
cc="${CC:-cc}"

[ "$(uname -s)" = Linux ] || { echo "build-adk.sh: Linux only for now" >&2; exit 1; }

make -s -C "$root/hola_core" lib >/dev/null

rm -rf "$out"
mkdir -p "$out/include/hola" "$out/lib"
cp "$root"/hola_core/include/hola/*.h "$out/include/hola/"
cp "$root/hola_core/third_party/cJSON.h" "$out/include/"
cp "$root/hola_core/bin/libhola.a" "$out/lib/"

# The coder and git tools as a static library. Entry points renamed so both
# can live in one program. GPL-3.0-or-later.
obj="$(mktemp -d)"; trap 'rm -rf "$obj"' EXIT
plugins="$root/plugins"
flags=(-O2 -fPIC -std=c11 -D_GNU_SOURCE -w -I"$root/hola_core/include" -I"$root/hola_core/third_party")
"$cc" "${flags[@]}" -Dhola_plugin_register=hl_builtin_coder_tools -c "$plugins/coder_tools/plugin.c" -o "$obj/coder_tools.o"
"$cc" "${flags[@]}" -Dhola_plugin_register=hl_builtin_git -c "$plugins/git/plugin.c" -o "$obj/git.o"
ar rcs "$out/lib/libhola_tools.a" "$obj/coder_tools.o" "$obj/git.o"
strip --strip-debug "$out/lib/libhola.a" "$out/lib/libhola_tools.a"

cat > "$out/include/hola/builtin_tools.h" <<'EOF'
/*
 * builtin_tools.h — Hola's coder and git tools, linked from libhola_tools.a.
 * GPL-3.0-or-later.
 */
#ifndef HOLA_BUILTIN_TOOLS_H
#define HOLA_BUILTIN_TOOLS_H
#include "hola/plugin.h"
#ifdef __cplusplus
extern "C" {
#endif
int hl_builtin_coder_tools(hola_tool_registry_t *registry, hola_plugin_desc_t *out_desc);
int hl_builtin_git(hola_tool_registry_t *registry, hola_plugin_desc_t *out_desc);
#ifdef __cplusplus
}
#endif
#endif
EOF

echo "$version" > "$out/VERSION"
cp "$root/hola_core/LICENSE" "$out/LICENSE" 2>/dev/null || cp "$root/LICENSE" "$out/LICENSE"
cat > "$out/README" <<EOF
Hola ADK $version (Linux x86_64)

Compile with:  -I<adk>/include
Link with:     <adk>/lib/libhola_tools.a -Wl,--whole-archive <adk>/lib/libhola.a -Wl,--no-whole-archive \\
               -lcurl -lsqlite3 -lpthread -ldl -lm
EOF

echo "$out"
