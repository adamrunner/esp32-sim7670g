# Glance UI Customization Plan

Status: closed 2026-12-03. Phases 0 (local dev loop, `tools/webui_dev.py`) and
1 (card registry, drag-to-reorder, show/hide) shipped and work in the truck.
Phases 2–4 were not pursued; revisit them as new work if needed.

## Purpose

The Glance view is the screen you check in the truck. Today its cards, their
order and their logic are fixed in firmware, and the only way to see a UI
change is to cut a release, OTA it to the truck and walk out to the truck.
This plan:

1. Makes UI work possible without the truck or a spare board (Phase 0).
2. Lets you rearrange and hide cards (Phases 1–2).
3. Ships UI changes without a firmware release (Phase 3).
4. Optionally gives a remote view of the truck without opening inbound access
   to the device (Phase 4).

## What constrains the design

- **Size is not a constraint.** `main/www/index.html` is about 51 KB (13 KB
  gzipped). The app image is 1.43 MB in a 4 MB OTA slot, about 7.9 MB of flash
  is unallocated, and the board has 8 MB of PSRAM. The browser renders the
  page; the ESP32 only serves bytes and JSON.
- **The HTTP session table is a constraint.** It is capped at 8 sessions
  (`WEBUI_MAX_CLIENT_SESSIONS`, `main/webui.c`), the result of the work in
  LOCAL_WEBUI_STABILITY_PLAN.md. Every extra asset file is another request
  competing for those slots. The UI must keep shipping as **one bundled
  file**.
- **The UI depends only on the JSON.** The Glance cards are functions from
  `/api/status`, `/api/wifi` and `/api/ota` to HTML. Previewing a UI change
  needs realistic JSON, not the device.
- **In the field the phone is on the gateway's SoftAP, usually with no
  internet route.** The device must serve the UI itself. A UI loaded from a
  CDN or adamrunner.com would not load in the truck.
- **SD is less reliable than internal flash in a vehicle** (heat, vibration,
  FAT damage on power loss, the card being removed). Anything stored on SD
  needs a fallback.
- **Flash wear is not a real concern for UI settings.** Layout changes are
  rare and made by hand, and NVS does wear leveling.

## Decisions

- **Cards are code, not a config language.** A declarative card format
  powerful enough for the battery card (runtime estimate, alerts, a fill bar)
  turns into a poor programming language. Cards stay JavaScript functions.
  Only *layout* (order and visibility) is data.
- **No on-device editor.** Editing JSON on a phone in the truck is a poor
  experience. Rearranging by drag covers the real need.
- **No VPN or tailnet on the device for now.** No Tailscale client exists for
  ESP32. ESP-IDF WireGuard ports exist, but the keepalives work against
  LOW_POWER_PLAN.md, the stack adds another layer to the PPP/WiFi routing
  quirks, and it would expose `/api/at`, `/api/reboot` and OTA remotely.
  Revisit only if remote *control* becomes a requirement; remote *viewing* is
  Phase 4.

## Phase 0: Local dev loop

Goal: edit `main/www/index.html` and see the result in a browser in seconds,
against realistic data covering normal and failure states, with no hardware.

- `tools/webui_dev.py`: a stdlib-only Python server.
  - Serves `main/www/index.html` from disk on every request (no build step)
    and injects a small dev toolbar plus live reload. The injected code is never
    part of the shipped file.
  - Answers `/api/status`, `/api/wifi`, `/api/ota`, `/api/events` and
    `/api/mqtt` from fixtures. POSTs return a plausible success response and
    are logged to the terminal.
  - **Scenarios**: a fixture set holds `nominal.json` (all endpoints, every
    field the firmware emits) plus one file per scenario that is a JSON Merge
    Patch (RFC 7396) on top of it. `null` deletes a field, which is how
    "sensor never detected" states are expressed. A scenario can also force an
    HTTP error or a delay on an endpoint to exercise the timeout and error
    paths.
  - The scenario is switched from the toolbar or with `--scenario`.
  - `--device URL` proxies `/api/*` to a real gateway instead (on the SoftAP,
    or over any future tunnel).
  - `--capture DIR` uses a `tools/webui_capture.py` capture as the base.
  - `--host 0.0.0.0` makes it reachable from a phone on the LAN, for testing
    real viewport size and touch.
- Fixtures contain no real IMEI, ICCID, IP address or location.
- Tests:
  - Every scenario resolves to valid JSON.
  - The shipped Glance renderer runs against every scenario in the existing
    Node harness without throwing and without rendering `undefined` or `NaN`.
  - The nominal fixture contains every key the firmware's `*_status_json`
    builders emit, so fixtures cannot quietly fall behind the firmware.

## Phase 1: Card modularity and drag-to-reorder

**Needs a requirements discussion before work starts.** The intended
direction:

- Refactor each Glance card into a registry entry such as
  `{id, title, render(status, ctx) -> {level, big, sub, alerts}}`. The grid
  is generated from the registry plus a layout. Alerts stay aggregated
  globally, as they are today.
- An edit mode with drag-to-reorder and show/hide toggles. The layout is
  stored in `localStorage`, so this phase needs no new endpoint.
- Unknown card ids in a stored layout are ignored. New cards that are missing
  from a stored layout are appended, so a layout never hides a new card.

Decisions (2026-12-01):

1. **Per phone.** The layout lives in `localStorage` only. Revisit (Phase 2)
   if that becomes a problem.
2. **Drag and drop first**, to find out whether it is pleasant on a phone.
   It is built on Pointer Events with a drag handle (`touch-action: none` on
   the handle only, so the page still scrolls normally). iOS Safari's HTML5
   drag-and-drop API is not used, and no native app is needed. If drag turns
   out to be annoying, the fallback is up/down buttons in the same edit mode.
3. **Hidden cards still raise alerts.** Every card renders every poll, and
   hiding only removes the tile. The footer says how many cards are hidden.
4. **One flat ordered grid**, one card size. No sections, no wide cards.
5. **No new cards in this phase.** The registry should make adding one a
   single entry plus a render function.
6. **Glance only.** Details is the diagnostic view and keeps its fixed layout.
7. **Restore defaults** from edit mode clears the stored layout.

## Phase 2: Per-truck layout (optional)

`GET/POST /api/ui/layout`: a small, validated JSON blob in NVS (max ~1 KB).
`localStorage` holds a per-phone override. Only worth building if per-phone
layouts turn out to be annoying.

## Phase 3: UI bundle channel, separate from firmware OTA

Ship UI changes as roughly 13 KB of data instead of a 1.4 MB firmware image
(~100× less cellular data, no reboot).

- `ui-manifest.json` on adamrunner.com, next to the firmware manifest:
  `{version, sha256, size, min_api_version, url}`.
- The device checks it on the existing OTA schedule, downloads
  `index.html.gz` to `/sdcard/www/` using write-to-temp, verify sha256, then
  rename.
- `/` serves the SD bundle when present, verified and compatible. Otherwise
  it serves the embedded copy. `/builtin` always serves the embedded copy.
  This is the escape hatch from a broken bundle.
- **Prerequisite:** an `api_version` field in `/api/status`, bumped whenever a
  field the UI depends on changes shape. The bundle declares
  `min_api_version`, and the device refuses an incompatible bundle. This is
  also the prerequisite in the Swift client idea.
- `tools/release_ui.sh` mirrors `tools/release.sh`.
- Test hardware: the firmware side (SD serving, the downloader) can be tested
  on a generic ESP32-S3 dev board with an SD slot, with the modem absent.

## Phase 4: Remote view through anton (optional)

Instead of making the device reachable, push the data out. The device
already publishes to the broker. Add a compact Glance-relevant status
snapshot on a slow cadence (or reuse existing telemetry), and serve the same
UI bundle on anton with a small adapter that maps anton's data to the
`/api/status` shape. This also previews UI changes against live truck data
before a Phase 3 rollout. Data cost: a few hundred bytes per snapshot, so set
the cadence with LOW_POWER_PLAN.md in mind.

## Non-goals

- A general config DSL for cards.
- Editing configuration or code on the device itself.
- Running a VPN or tailnet client on the gateway.
- Splitting the UI into several served files.
