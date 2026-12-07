# Kirn DAP adapter

Run `src/server.py` as a dependency-free Debug Adapter Protocol server. It
supports initialize, launch, source breakpoint registration, configuration
completion, threads, stack/scopes/variables requests, output, exit, terminate,
and disconnect.

The current interpreter has no cooperative pause/step hook. Breakpoints are
therefore verified as source locations but are display-only; the adapter never
fabricates a stopped event or local variables. Set `KIRN_BIN` when `kirn` is not
on `PATH`.
