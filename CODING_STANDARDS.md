# Muse product fork — coding standards

Rules for the `muse-product` branch of this SDK fork. Goal: keep upstream
rebases cheap and board ports isolated. Upstream conventions still apply
(`esp32/AGENTS.md` for building, `esp32/devices/AGENTS.md` for adding a board);
this file only adds fork rules.

## Fork model

- `main` tracks `origin/main` (upstream). Never commit product work to `main`.
- `muse-product` is the product branch, rebased onto upstream `main` at each
  sync. Current base: `dfff3ea5`. Push only to the fork remote; `origin`
  (upstream) is never pushable.
- Small topical commits, one concern each, so a rebase can drop or reorder
  them individually. Prefix product commit subjects with `muse:` to tell them
  from upstream commits (`esp32:`, `linux:`, ...).
- Prefer upstreaming a fix over carrying it: a patch that survives here must
  be justified in its commit message.

## Where code goes

- **Board-specific code lives in board files** (`esp32/components/muse/boards/board_<id>.c`),
  exposed only through `muse_board_t` hooks (`muse_board.h`). Pins, codecs,
  PMU, AEC front ends, `echo_cancelled` wiring: all board-side. Follow the
  recipe in `esp32/devices/AGENTS.md` (Kconfig choice, CMake source list,
  `idf_component.yml` rule keyed on `MUSE_BOARD_ID`, overlay, `board.sh` alias).
- **Shared core stays unchanged**: UI, voice loop, settings, chat, turn state
  machine, barge-in semantics. If a product feature seems to need a core edit,
  first look for an existing hook (`muse_board_t`, `muse_tts_set_provider`,
  chat/voice public APIs). A core edit is a last resort and must be its own
  commit with the reason stated.
- **New product modules are additive**: new files (e.g. `muse_tts_edge.c`,
  `muse_feedback.c`) in their own component or appended to the muse source
  list, never woven into existing upstream files beyond the registration call.

## API discipline

- Call public headers only: `muse_board.h`, `muse_voice.h`, `muse_tts.h`,
  `muse_chat.h`, `muse_state.h`. Do not call `static`-adjacent internals or
  include private headers from product code.
- Wrap upstream calls a product module depends on in a thin adapter (one
  small `.c/.h` pair) so an upstream rename is a one-file fix. Known renames
  at the current base (`esp32/components/muse/sdkconfig.rename`):
  `CONFIG_MUSE_HATCH` → `CONFIG_MUSE_VOICE_SESSION`,
  `CONFIG_MUSE_HATCH_COMPACT_BUFFERS` → `CONFIG_MUSE_VOICE_SESSION_COMPACT_BUFFERS`;
  cancel API `muse_hatch_turn_cancel` → `muse_chat_turn_cancel`. Never
  reintroduce the old names in code, overlays, or generated configs.

## Memory placement

- DMA-capable buffers (I2S, SPI, LCD) stay in internal SRAM
  (`MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL`). PSRAM is not DMA-capable here.
- Large buffers and task-only statics go to PSRAM through `linker.lf`
  (the `muse_extram_bss` scheme in `esp32/components/muse/linker.lf`, gated by
  `CONFIG_MUSE_STATIC_BUFFERS_IN_PSRAM`), or `heap_caps_malloc(MALLOC_CAP_SPIRAM)`.
  Anything touched from an ISR or a flash-write path stays internal.
- Internal DMA-capable RAM is the binding budget on S3 (radios + display +
  audio compete for it; PSRAM cannot serve peripheral DMA). Any new audio
  path that opens a codec / I2S channel MUST precheck the DMA budget with
  `muse_audio_dma_fits()` (muse_audio.h) and degrade gracefully (return error
  → `MUSE_MODE_ERROR` caption), NEVER `ESP_ERROR_CHECK`-abort on a short DMA
  heap. The 216 AEC reboot loop (2026-12-21) came from bypassing this guard.
  Keep DMA milestone logs (`heap_caps_get_free_size/largest_free_block(MALLOC_CAP_DMA)`)
  at audio init, and call `muse_audio_dma_probe()` (muse_audio.h) there: it warns
  once when the largest DMA block is under the 16 KiB TLS TX reserve
  (`NOISE_TX_DMA_RESERVE_BYTES`), never aborts — exhaustion is caught at boot,
  not by crash. The 216 board calls it from `audio_init` on both audio paths.
  Task stacks that never touch flash go to PSRAM (`MUSE_STACKS_IN_PSRAM`);
  size them for the worst path (the voice reply path needed 12 KiB, not 6).
- After a footprint-affecting change, rebuild `s3-216` and check the app bin
  against the 4 MB OTA slot; record the new baseline in
  `docs/design/memory-budget.md` when it moves. Also run the internal-DIRAM budget
  gate `tools/check_memory_budget.py BUILD_DIR` (`board.sh build` runs
  it after every successful S3 build): used DIRAM >60% warns, >75% fails the
  build. `--warn-pct/--fail-pct/--strict` or `MUSE_DIRAM_WARN_PCT` /
  `MUSE_DIRAM_FAIL_PCT` / `MUSE_DIRAM_STRICT` override; `--archives` lists
  per-component internal statics so one module's regression is visible. A
  static map check alone cannot catch runtime DMA exhaustion — pair it with
  the boot DMA probe above. `board.sh build` also runs
  `tools/check_ram_budget.py BUILD_DIR` after every successful S3/P4 build:
  it parses the map itself and gates internal SRAM (IRAM + DRAM statics,
  >60% warns / >75% fails) and PSRAM (.ext_ram statics + 64K-page-aligned
  XIP copies, >70% warns / >85% fails of the per-board total: 216 8 MB,
  AIDOL 32 MB). `MUSE_SRAM_*_PCT` / `MUSE_PSRAM_*_PCT` / `MUSE_RAM_STRICT`
  override; `--boot-log FILE` additionally warns when a captured boot log's
  lowest DMA free/largest block is under the 16 KiB boot floor (advisory,
  never blocks the build).
- **Size trend (fail-open)**: after a successful build `board.sh` also runs
  `tools/muse/size_trend.py record BUILD_DIR --board <alias>`, which appends
  flash / internal SRAM (= esp_idf_size DIRAM on the S3) / PSRAM to a local
  gitignored history (`build-muse-size-trend/history.jsonl`,
  `MUSE_SIZE_TREND_HISTORY` overrides) and prints the delta vs the previous
  build of that profile plus a dual-board delta table. This catches
  sub-threshold creep the absolute gates miss (a few hundred bytes per commit,
  each reasonable alone). Trend reporting NEVER fails the build; the four
  gates above stay fail-closed. `--archives` adds the per-component internal
  breakdown and its delta; `report` prints the table without building;
  `self-test` checks the parsers on a synthetic map. Stdlib only, no third
  party (upstream #660's idea, localized).

## No one-off workarounds

- Fix the root cause or add the missing hook; do not sprinkle `#ifdef` board
  specials through shared code, sleep-based timing hacks, or silent error
  swallowing. A temporary hack needs a comment naming its removal condition
  and a backlog entry — otherwise it does not land.

## Review & acceptance checklist

Adopted from upstream's maintainer review guide (#869, withdrawn upstream but
the practice stands). Applies to code review and to batch acceptance
(`docs/DEV_WORKFLOW.md`):

- **Evidence or it is not a finding.** Every finding cites `file:line` at the
  reviewed head, with input/state → code path → wrong result. No evidence, no
  finding.
- **Sweep siblings, not just the one site.** When a bug class appears once,
  name the sibling locations (other boards, codecs, transports, the
  Linux/Zephyr twins) and fix them in the same pass.
- **What blocks**: bugs a user or attacker can actually hit, security bugs
  (unauthenticated BLE/LAN input, token/pairing leaks, trust boundaries,
  memory safety), and defect-prone code (broken ownership, races, unchecked
  error paths). **Style, naming and taste never block.**
- **Nits ≤ 5**, and drop any with no user impact.
- **A missing, skipped or failed check is itself a finding.** Do not repeat
  what CI already reports, but a gate that did not run (or was skipped) in a
  batch acceptance is a finding, not a default pass — same honesty as "not
  done is not claimed passed".
- **Follow-up review**: first verify each prior finding against the new head
  (fixed or not), then review only the increment.

## Build environment

- ESP-IDF **v6.0.3** only: source the workspace-local activation script
  (`env.sh` at the workspace root; it sets `IDF_TOOLS_PATH` to the
  workspace toolchain). See `docs/ENV_SETUP.md`.
- 216 board: `cd esp32 && tools/muse/board.sh build s3-216`
  (target `esp32s3`, `CONFIG_MUSE_BOARD_WAVESHARE_S3_216`, build dir
  `build-muse-waveshare-s3-216/`). `board.sh` cleans `managed_components/`
  after each build; resolved versions are in `muse_build.log`.
- One build per checkout: parallel implementation tasks use separate git
  worktrees (`isolation="worktree"`) so they do not race on `build-*/` or the
  git index; merge each worktree branch back into `muse-product` sequentially,
  resolving shared-wiring conflicts (`muse_glue.c`, `Kconfig`, `CMakeLists.txt`,
  board overlay). Read-only research may share the checkout.
- **SDK token: fingerprint + pre-flash image check.** The token stays in its
  out-of-tree fragment (`~/.config/muse-gadgets/sdkconfig.sdk_token`,
  `MUSE_SDK_TOKEN_FRAGMENT` overrides, empty = none); `board.sh` masks it in
  build output and the `MUSE_INCREMENTAL` warm path is unchanged. At build,
  `tools/muse/sdk_token_guard.py fingerprint` prints only the token's length +
  SHA-256 prefix (the firmware's `token_fp_text()` / `tools/redact.py`
  `fingerprint()` text), never the token. Before flashing,
  `sdk_token_guard.py image BUILD_DIR` (fail-closed) verifies the built
  `muse-gadget.bin` embeds exactly the configured token — or no `mgst_` token
  when none is configured — so a stale or wrong-token image is never flashed.
  A token-bearing image is a secret: never copy it into share/archive dirs.
  The firmware logs no token characters (`tests/test_token_logs.py` pins this;
  the unmasked serial monitor relies on it).
- Flashing is a human-supervised step.

## Debug & hardware discipline

- **Audio (keep it quiet):** during dev/test cap reply volume at ~30% (not max)
  and earcon volume low; announce before any audio test (TTS spike, AEC
  calibration, earcons); keep tests brief — no continuous loud playback. AEC
  calibration inherently needs the speaker to emit (echo path), but a moderate
  level suffices. Product default volume is a separate decision.
- **Serial port is exclusive:** AIDOL = `/dev/ttyUSB0` (CH340), 216 =
  `/dev/ttyACM0` (S3 native USB-CDC). Only one reader at a time; kill any live
  monitor before flashing or capturing. Port access via `sg dialout -c "..."`
  (no sudo). Passive capture must force run-state lines (`dtr=False, rts=False`)
  or the CH340 auto-reset circuit holds the chip in reset/bootloader.
- **Flashing is backup-gated and human-approved:** verify a full flash backup
  (size + md5) before any write; build must succeed before flash; never flash
  without explicit user approval. `write_flash` verifies each block; prefer
  chunked reads with baud fallback for flaky CH340 backups.
- No `sudo`; keep scratch files inside the workspace.