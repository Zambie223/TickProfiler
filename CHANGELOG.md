# Changelog

Changes after the first public release are listed here.

## 0.2.0

Your game's frame rate (FPS), not just the server's tick rate:
- New in a game (single player, or a client joined to any server): the UI (Slate), viewport drawing, waiting for the render side, rendering flushes and blocking loads are timed as their own frame stages, so far less of a game's frame is "untimed".
- New in a game: the engine's game thread, render thread, RHI thread and GPU frame times per second (`gt_`, `rt_`, `rhi_`, `gpu_avg_ms`/`_max_ms` in `frames.csv`), shader compile hitches per second, video memory used and budget (`host.csv`), and the render settings in effect (`session.json`, changes in `marks.csv`).
- New in a game: hitch lines are tagged with their likely cause: `[SHADER]`, `[LOAD]`, `[RENDER FLUSH]`, `[GC]`.
- New in a game: `/perf client [summary | hitches | status | mark <text>]` in chat shows and marks your own game's data, also while you're on a server. The server ignores it.
- New setting `ShaderHitchLog` (on by default; launch parameter `-TickProfilerNoShaderLog`): counts shader compile hitches in a game. No effect on a dedicated server.
- New file `frametimes.NNN.jsonl`: per-minute frame-time histograms, for 1% and 0.1% lows.

Servers and games:
- New at level 2: network receive per class (`net_receive` rows in `classes.csv`, the summary and hitch lines): the time spent processing each actor's received data, and the actors it spawned (`new_actors_per_s`; `recv_ms`, `recv_calls`, `recv_new_actors` in `frames.csv`).
- Hitch lines label classes that were replicated or received rather than ticked, e.g. `Foo_C (replicated)`, `Bar_C (received, 40 new)`.
- A map load is now recorded as one marked span instead of counting as frames and hitches, so loads no longer drag the averages down.
- "Untimed" now means frame work outside every timed stage (nested stages count once), instead of work outside the world tick and the core ticker.
- New in `host.csv`: committed memory on Windows (`commit_mb`).
- Fixed: on Windows, `swap_mb` in `host.csv` was the process's committed memory, not swap, so `analyze.py` wrongly flagged a game or server with a large commit as swapping. Windows has no per-process swap figure, so the column is now -1 there; the committed memory moved to the new `commit_mb`.
- `kbits_per_s` in `classes.csv` and `objects.csv` is now written only for replication rows.
- Data format: in `frames.csv` the five new stage columns (`render_wait`, `slate`, `viewport`, `blocking_load`, `render_flush`, each `_avg_ms`/`_max_ms`) come before `profiler_avg_ms`, so the columns from there on move right; every other new column is added at the end of its row. Tools that read columns by name (like `analyze.py`) keep working; tools that read them by position need updating. On a dedicated server the new stage and engine-time columns stay 0.

`analyze.py`:
- What limits the frame rate, per second: the game thread, the render thread, the GPU, a frame cap or vsync. A clearly largest render-side stage is named with "(probably)".
- 1% and 0.1% lows, hitch causes, memory and video memory flags, network receive by class.
- `--pair <folder>`: lines up a server capture with a player's capture from the same time, and shows whether the player's hitches match the server's slow seconds.

## 0.1.1

- Built for game version 1.2.5.1 (build 520140) and SML 3.12.1, which this version now requires.
- Fixed: on game 1.2.5.1, version 0.1.0 reported wrong per-player network numbers (ping, bandwidth, packets, packet loss, send backlog), because the engine's network connection data changed layout in that update. Frame timing, per-class data and admin checks were not affected. Use 0.1.1 on 1.2.5.1; 0.1.0 remains for game 1.2.5.0.
- Fixed: the description of the automatic hitch threshold (`HitchMs` = 0) in `/perf settings`, the Mods menu and the README left out that the threshold rises to twice the previous second's average frame time when that is higher. The threshold itself works as before.
