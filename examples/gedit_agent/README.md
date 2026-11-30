# gedit_agent

A coding agent written in hola-cc, compiled to a shared library and loaded by gedit.

- `agent.hl`: the agent (`EditorCoder extends coder`) and `run_task`, the function gedit calls.
- `plugin.c`: a small gedit 50 plugin. It adds a **Hola-cc Agent** side panel and runs each task on one
  worker thread that owns the library: `hl_lib_init`, `hl_lib_set_root`, `hl_lib_try(run_task)`. The run's log
  (each tool call) streams into the panel through `hl_lib_set_log_fd`; **Stop** calls `hl_lib_cancel`. A failed
  run shows its error instead of closing gedit. Files the agent changed are reloaded when they have no unsaved edits.

## Build and install

From this directory:

```bash
make install
```

That is the whole setup. It builds `holacc` and its runtime from this checkout, builds the agent with
`holacc build agent.hl --shared`, builds the plugin against it, and copies both into
`~/.local/share/gedit/plugins`. The Hola ADK is found the way `bootstrap.sh` finds it: `HOLA_ADK_DIR`, then
`/opt/hola/hola_core`, `~/.local/hola/hola_core`, then `.hola-adk` in this checkout (run `../../bootstrap.sh`
once if there is none). gedit's development files are needed too (`pkg-config gedit`).

Then enable **Hola-cc Agent** under Preferences → Plugins and choose it in the side panel (F9).
`make uninstall` removes it.

The model is your default profile in `~/.hola/profiles.json` at build time; the key is read from the same file
when the agent runs. `HOLA_PROFILE=<name>` picks another profile when gedit starts.
