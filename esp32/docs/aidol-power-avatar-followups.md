# AIDOL power / avatar / provisioning follow-ups (record only, not implemented)

Status: **document-only**. These are future hardware / backend / conditional
items surfaced by the upstream closed-PR review
(`wiki/sources/upstream-closed-prs-power-avatar-2026-12-23.md`) and the LVGL
cross-task lock audit (`wiki/sources/lvgl-cross-task-lock-audit-2026-12-23.md`).
None is implemented in firmware here; this note records the route and the
preconditions so a later change starts from the right facts. The SoftAP portal
(§4) is the one item whose hardening **is** merged; only its enablement macro
stays off by decision.

## 1. AIDOL "charging" display needs a CHRG GPIO (hardware rev)

The AIDOL badge charges with a TP4057 whose CHRG status pin drives only an LED;
it is **not routed to the ESP32-P4**, so firmware cannot read charge state
(`boards/aidol_power.c` fills only voltage/SOC, `usb`/`charging` stay false).
Upstream PR #558 (OpenGND S1) shows this is a wiring choice, not a chip limit:
that board ties its TP4056 CHRG to a GPIO and can show "charging".

Route for a future AIDOL hardware rev (or a fly-wire): bring TP4057 CHRG to a
free P4 GPIO, then expose it through `aidol_power_read()` (`muse_power_t.usb` /
`.charging`) and the existing charge/keep-awake UI. Cheaper than replacing the
charger IC. Until then the "keep screen on while charging" setting stays hidden
on AIDOL (no USB awareness).

## 2. Backend should serve device-friendly avatar copies (#552) — N/A for this product

**N/A (decision 2026-12-23): we do not plan to build our own Muse backend.** We
use the official cloud backend, which already serves the device-friendly copies
below, and our firmware already selects them. No action. The note is kept only
as the contract to honor *if* we ever self-host avatars/images.

Upstream rejected adding a JPEG parser to firmware (#552) and fixed avatar
sync server-side instead: the identity response lists multi-size **WebP +
baseline JPEG** renditions and the device picks the smallest one that covers
its avatar size (#566, already the route this fork uses —
`main/avatar_identity.h`, `main/avatar_sync.c`).

When our own cloud backend serves avatars/images, do the same: emit
device-friendly copies (baseline JPEG / WebP, multiple sizes) and let the device
**select, not transcode**. Keep the on-device decode surface small (WebP stills
+ tinyh264 motion). Avoid progressive JPEG: without scaled decode it holds
~6 bytes/source pixel (a 1600x1600 image peaks ~15 MiB), which 8 MB-PSRAM boards
cannot hold. Size copies to the display avatar (216 ~256 px, AIDOL ~160 px),
never to the source image.

## 3. Avatar pose-caching + partial repaint — only if a CPU bottleneck is measured

Upstream PR #513 cached fully-shaded poses in PSRAM and repainted only changed
regions. That is a useful technique **if** avatar rendering becomes the CPU
bottleneck, but it is not added now:

- Our motion pipeline decodes 192 px short clips frame-by-frame (12 fps) with
  rate limiting that yields to audio; account stills already skip per-frame
  decode. The benefit model differs from static pose switching, so measure
  first (`muse_perf` CPU share / frame timing) before caching anything.
- Any cache must pass the memory gates first: 8 full poses resident in PSRAM is
  a large fixed cost against our PSRAM budget (512 K reserve + decoder sized by
  SPS). Do not add a cache that breaks the SRAM/PSRAM gates.

Precondition to implement: a measured avatar CPU bottleneck on a release image,
and a cache design that clears the build memory gates.

## 4. SoftAP Wi-Fi portal — hardened, enablement macro stays off (decision 2026-12-23)

Decision: **finish the hardening, keep the macro off.** Done as stated:

- Hardening merged on `muse-product` (`94952643`, lane d95 / `p1-softap`,
  test-only). All six #886 review bugs were verified **already-correct** in this
  fork (it rides the merged upstream #886); no production source changed. Added
  host regression coverage for the three that lacked a direct assertion:
  bounded HTTP recv (4 s deadline + 500 ms per-recv + `PORTAL_REQUEST_MAX`),
  hotspot-close restores the runtime Wi-Fi power-save policy, and display-sleep
  mid-join does not cancel a successful join. `test_wifi_portal` 11/11 +
  `test_muse_wifi_keeper` 13/13.
- `CONFIG_MUSE_WIFI_PORTAL` stays **default n** and Kconfig-gated to
  `MUSE_BOARD_WAVESHARE_S3_18`; it is **not set in the s3-216 or aidol-p4 board
  configs**, so the portal is not compiled into either product image. Current
  SoftAP RAM cost on our boards = 0.

Why off for now: BLE GATT is the primary provisioning path (SPEC §8.7 D1) and is
being verified end-to-end (216 phone re-pair pending). SoftAP is a fallback, not
a requirement of the primary path. Enabling it is deferred until BLE pairing is
confirmed reliable; revisit sooner if BLE shows real problems (notably AIDOL,
whose donor firmware had BLE/portal provisioning trouble) or to cover phones
without BLE.

What enabling would take (separate evaluation, upstream open #909 / wiki action
#8): relax the Kconfig board dependency, measure the two-board memory delta, and
verify provisioning on hardware. When active the portal is on-demand and
transient: a ~8–9 KB session in PSRAM (scan table + networks + request buffer)
plus Wi-Fi AP-mode / DHCP internal buffers, only during the ≤3-minute setup
window; zero idle cost. It does not solve captive-portal auth — the D2
reachability probe (`muse_recovery.c`) stays required.

Fallback UX (manual, from Settings → Wi-Fi → "Set up with phone"): device pauses
its link and scans → shows QR + temporary WPA2 SSID/password → phone joins the
hotspot and the captive page opens (or `http://192.168.4.1`) → pick a 2.4 GHz
network + password → "Send to gadget" closes the hotspot → device shows a
confirm card → a real fresh finger tap on "Join network" within 60 s approves
(scripted/BLE/pre-existing touch approves nothing) → ≤20 s to join → "Connected
and saved". Hotspot auto-closes on submit/exit/3 min; failure keeps prior
credentials. This step needs no Muse token, no internet, and pairs no account.