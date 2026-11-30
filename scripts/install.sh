#!/usr/bin/env bash
# Install hola-cc-runtime: PREFIX/lib/holacc, PREFIX/lib/hola-adk,
# PREFIX/share/hola-cc-runtime. Mirrors the Makefile install target.
# Works from both the dist tarball tree (files at top level) and the
# source tree (runtime in build/).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
PREFIX="${1:-${PREFIX:-$HOME/.local}}"
# dist tree: <here>/lib/holacc/*.a ; source tree: <here>/../build/*.a
if [ -d "$here/lib/holacc" ]; then
  SRC_RT="$here/lib/holacc"
else
  SRC_RT="$here/../build"
fi
if [ -d "$here/lib/hola-adk" ]; then
  SRC_ADK="$here/lib/hola-adk"
else
  SRC_ADK="$here/../build/adk"
fi
mkdir -p "$PREFIX/lib/holacc" "$PREFIX/lib/hola-adk" "$PREFIX/share/hola-cc-runtime"
install -m 644 "$SRC_RT"/libholart.a "$SRC_RT"/libholart_agent.a "$SRC_RT"/libcjson.a "$SRC_RT"/libgc.a "$PREFIX/lib/holacc/"
cp -R "$SRC_ADK"/. "$PREFIX/lib/hola-adk/"
# share files: dist tree has them beside install.sh or under share/
for entry in README.md LICENSE NOTICE VERSION; do
  if [ -f "$here/$entry" ]; then cp "$here/$entry" "$PREFIX/share/hola-cc-runtime/"; fi
done
if [ -d "$here/share/hola-cc-runtime" ]; then
  cp -R "$here/share/hola-cc-runtime/." "$PREFIX/share/hola-cc-runtime/"
elif [ -d "$here/../examples" ]; then
  cp -R "$here/../examples" "$PREFIX/share/hola-cc-runtime/"
  cp "$here/../scripts/install.sh" "$PREFIX/share/hola-cc-runtime/" 2>/dev/null || true
fi
echo "installed to $PREFIX"
