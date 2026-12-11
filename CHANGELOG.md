# Changelog

Changes after the first public release are listed here.

## Unreleased

- New at level 2: **network receive** per class (`net_receive` in `classes.csv`, the summary and hitch lines): the time spent processing each actor's received data and the number of actors it created (`new_actors_per_s`; `recv_ms`, `recv_calls`, `recv_new_actors` in `frames.csv`). On a game client this shows what creating the buildings and vehicles the server sends as you travel costs, per class.
- New on a game client: the UI (`slate`), viewport draw (`viewport_draw`) and waiting for the render thread (`render_wait`) are timed as stages outside the world tick, so far less of a client's frame is "untimed". A stage called from inside another (Slate waiting for the render thread, a rendering flush inside the world tick) stays part of the outer one, so the stages add up to the frame without overlap.
- Fixed: on Windows, `swap_mb` in `host.csv` was the process's committed memory, not swap, so `analyze.py` wrongly flagged a game or server with a large commit as swapping. Windows has no per-process swap figure, so the column is now -1 there (n/a in the report), as for the other Linux-only columns.
- Hitch lines name received and replicated classes as such, e.g. `Build_ConveyorBeltMk1_C (received, 40 new) 12.3`.

## 0.1.1

- Built for game version 1.2.5.1 (build 520140) and SML 3.12.1, which this version now requires.
- Fixed: on game 1.2.5.1, version 0.1.0 reported wrong per-player network numbers (ping, bandwidth, packets, packet loss, send backlog), because the engine's network connection data changed layout in that update. Frame timing, per-class data and admin checks were not affected. Use 0.1.1 on 1.2.5.1; 0.1.0 remains for game 1.2.5.0.
- Fixed: the description of the automatic hitch threshold (`HitchMs` = 0) in `/perf settings`, the Mods menu and the README left out that the threshold rises to twice the previous second's average frame time when that is higher. The threshold itself works as before.
