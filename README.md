# hola-cc-runtime

The runtime that `hola-cc` links into the native executables it produces.
When a hola-cc program declares an agent, its executable contains Hola's
agent loop, model providers, profiles and the coder/git tools; the
program's strings are decrypted at startup. This repository publishes
that runtime slice under GPL-3.0-or-later. It contains **no compiler**:
`holacc` itself lives in the separate `hola-cc` project.

## Layout

```
runtime/                  libholart.a / libholart_agent.a sources
  hl_rt.h                 interface between generated code and the runtime
  rt_core.c               strings, arrays, JSON, files, processes, entry
  rt_main.c               program entry (GC init, string decryption)
  rt_agent.c              running agents with the Hola ADK
  chacha20.h              string encryption (ChaCha20)
hola_core/                Hola ADK sources (libhola.a)
  include/hola/*.h        public API
  src/*.c                 core implementation
  third_party/cJSON.c     cJSON (MIT, see NOTICE)
plugins/                  libhola_tools.a sources
  coder_tools/plugin.c, git/plugin.c
third_party/
  cjson/                  cJSON (MIT) — linked into compiled programs
  bdwgc/                  Boehm GC (permissive) — linked into programs
examples/                 compilable example programs (btc_monitor, ...)
tests/                    build/e2e checks
scripts/build-adk.sh      builds build/adk/{include,lib} from hola_core/
Makefile                  builds the four runtime libraries + dist + install
ADK_INVENTORY.md          exact ADK closure this slice publishes
```

## Build

```
make            # builds build/libholart.a, libholart_agent.a, libcjson.a, libgc.a
                # (builds the ADK first via scripts/build-adk.sh)
make test       # builds; runs the example build if holacc is available
make dist       # writes dist/hola-cc-runtime-<version>-linux-x86_64.tar.gz
make install PREFIX=/usr/local
```

Requires: C11 compiler, `libcurl` and `sqlite3` development libraries.
The ADK build also needs `libcurl`/`sqlite3` headers. Compiling `.hl`
programs additionally needs `holacc` + `clang` from the `hola-cc` project.

Install layout (mirrors `hola-cc`):

```
<prefix>/lib/holacc/       libholart.a libholart_agent.a libcjson.a libgc.a
<prefix>/lib/hola-adk/     the Hola ADK (headers, libhola.a, libhola_tools.a)
<prefix>/share/hola-cc-runtime/   README, LICENSE, NOTICE, VERSION, examples
```

## License

GPL-3.0-or-later (see `LICENSE`). cJSON carries the MIT license and the
Boehm GC its own permissive license (see `NOTICE` and
`third_party/cjson/` / `third_party/bdwgc/`).

A compiled agent program statically contains this runtime and the Hola
ADK, and is covered by GPL-3.0-or-later; the Corresponding Source for
any distributed compiled binary is this repository (plus `hola-cc` for
the compiler, where the binary was built with it).
