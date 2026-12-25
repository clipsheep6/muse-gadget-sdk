# Agent entry — Muse Gadget SDK product fork

This repository is a product fork of `meta/muse-gadget-sdk` (Apache-2.0),
carrying the `muse-product` branch: a personal voice terminal built on the
upstream SDK for two boards — Waveshare ESP32-S3-Touch-AMOLED-2.16 (`s3-216`)
and the PDTECH AIDOL badge (`aidol-p4`, ESP32-P4 + C6).

Read in this order:

1. [`CODING_STANDARDS.md`](CODING_STANDARDS.md) — fork rules: where code goes,
   API discipline, memory placement, review checklist, build environment.
2. [`docs/index.md`](docs/index.md) — taking-over guide (Chinese): environment,
   build/flash/test commands, the four memory gates, dual-board overview,
   full docs map.
3. [`esp32/AGENTS.md`](esp32/AGENTS.md) — upstream build/system bible
   (English): every subsystem, console commands, test harnesses.
4. [`esp32/devices/AGENTS.md`](esp32/devices/AGENTS.md) — upstream board-port
   recipe.

Non-negotiables (details in the files above):

- ESP-IDF **v6.0.3** only. Build with `esp32/tools/muse/board.sh build
  <s3-216|aidol-p4>`; the four memory gates run after every successful build
  and fail the build on budget violations.
- The SDK token lives **outside the tree**
  (`~/.config/muse-gadgets/sdkconfig.sdk_token`); never commit it, never log
  it, never copy a token-bearing image into shared directories.
- Flashing is **human-supervised and backup-gated**: verify a full flash
  backup exists before any write; never flash without explicit approval.
- Push only to the fork remote; `origin` (upstream) is never pushable.
- Product logic is additive: new modules + `muse_board_t` hooks; shared
  upstream core stays unchanged except small, isolated seams.
- Verify in order: host tests → simulator → build + gates → flash + boot →
  bench → cloud acceptance. "Not done" is never reported as "passed".

Product requirements and design live in [`docs/`](docs/README.md)
(`PRD.md`, `SPEC.md`, `DESIGN.md`, `design/`, `boards/`). Upstream subsystem
documentation stays in `esp32/docs/` (English, unchanged).