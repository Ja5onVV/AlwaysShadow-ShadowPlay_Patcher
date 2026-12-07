# NVIDIA App overlay recovery

The opt-in **Repair replay failures / RDP (restart overlay)** switch works around the
capture backend retaining an unusable state after an RDP session. The Instant
Replay ON registry flag cannot distinguish a healthy replay buffer from the
reported zero-second buffer. NVIDIA's UI can also display the configured replay
length (for example 180 seconds) while its actual running status is false. Repair
uses RDP events and fresh capture diagnostics rather than buffer-length detection.

## Replay health diagnostics

The failure observed with NVIDIA App 11.0.9.251 had all of these at once:

- The replay ON registry flag was 1, and overlay/desktop capture were enabled.
- `GetInstantReplayEnableStatus` returned true, but
  `GetInstantReplayRunningStatus` returned false.
- The replay panel logged `IR Enabled: true Running: false`.
- Alt+F10 reached `DVRSave`, followed by
  `Attempted to save and instant replay while instant replay was disabled`.

The UI's main-menu duration is read from `replayLengthSeconds`; its Save button
and hotkey handler require the distinct recording state. Thus the duration and
ON flag can look correct without a working recording session. These observations
identify the inconsistent state, not the underlying NVIDIA driver defect.

`src/replay_health.c` incrementally reads the current user's
`NVIDIA Corporation\NVIDIA Overlay\console.log` under LocalAppData. It accepts
only timestamped messages from the known replay services, successful typed
running-status responses, and known capture/save events. A fresh failure must
remain unrecovered for thirty seconds while the existing worker rules allow
recovery and `IsShadowPlayEnabledUser`, `DwmEnabledUser` and `DwmDvrEnabledV1`
are all 1. Replay itself must still report ON. With desktop capture off, waiting
for a supported game is normal and does not authorize a health reset.

The reader handles split writes, CRLF, malformed/oversized JSON, missing files,
truncation and file replacement. It reads at most 64 KiB of new data per poll,
ignores messages older than sixty seconds or in the future, and starts at EOF
after startup, suspension, rotation or an excessive backlog. An unknown interval
clears fault evidence. Native initialization is followed by a second health and
policy check immediately before mutation, allowing a late recording recovery to
cancel the reset.

Any non-cancelled repair consumes the incident, including missing/failed native
APIs and RDP repairs. A new health repair requires positive recording evidence
stable for thirty seconds and a five-minute cooldown; a stale ON flag or merely
waiting longer does not rearm it. RDP events and explicitly re-enabling the
option can still schedule their original single repair. The setting retains its
old registry name for upgrade compatibility.

This is passive diagnostic monitoring. Opening replay UI or trying Alt+F10
produces useful queries/errors, and capture transitions produce events. It cannot
detect a completely silent failure or prove that every saved video is playable.
NVIDIA updates may change the undocumented log format; unknown entries cause no
automatic reset. No screenshots or recorded media are read by this monitor.

## RDP events

The worker latches RDP connect/disconnect notifications for its own Windows
session. A live protocol query also detects startup in RDP or missing WTS
notifications. Enabling the option explicitly schedules one repair of an
already-affected session. Ordinary local startup, locking/unlocking, display
changes and settings reload do not schedule a repair. Disabling the option
cancels a pending repair.

Repair starts only after the normal physical-input confirmation, ten-second
settling period and pause/whitelist/exclusive checks. The worker suspends patch
protection before calling NVIDIA, then checks the current rules again immediately
before disabling the overlay. It completes the off/on operation and resets replay
observation so the deliberate stop is not mistaken for another capture failure.
Normal settling and control reload then run again before replay is resumed.

## Native adapter

`src/nvidia_overlay.c` uses the same versioned `nvspapi64.dll` interface used by
NVIDIA App's `NvIGOUtil.dll` for `ToggleIGO`. It neither writes NVIDIA registry
values directly nor kills NVIDIA processes. It reads the current user's
`IsShadowPlayEnabledUser` value and the API's current status; an already-disabled
overlay is preserved. The DLL is located from the 64-bit machine `NvApp\FullPath`
installation entry, with the standard Program Files location as a fallback.
DLL loading excludes the working directory and PATH.

This is an undocumented vendor ABI. The minimal adapter was checked against
NVIDIA App **11.0.9.251**, including a successful read-only call to the installed
DLL and a preflight through the production adapter that cancelled before any
mutating call. No NVIDIA binaries or SDK implementation are redistributed.

The 64-bit v1 ABI used here is:

| Operation | ABI |
| --- | --- |
| Factory | Export `CreateShadowPlayApiInterface`; `{ version=0x10018, interfaceVersion=0x10008, client=6, reserved=0, interface** }` |
| Release | Virtual slot 0; `{ version=0x10008, timeoutMs }` |
| Enable / disable | Virtual slots 3 / 4; `{ version=0x10010, timeoutMs, flags=0, origin=1 }` |
| Status | Virtual slot 5; `{ version=0x10010, enabled, userEnabled, serverState }`; the last three fields are outputs |

Methods return `HRESULT`. A running enabled overlay reports server state **3**.
Known not-running, idle and disabled backend states (1, 2 and 4) are also eligible
when both the registry and API still report the user's overlay preference as ON;
these can be the very states needing recovery after RDP. Unknown states and
invalid boolean outputs do not authorize a reset. The API checks the requested structure and
interface versions; missing exports, rejected versions and failed queries cause
the repair to be skipped and logged.

Client **6** is NVIDIA's `ShadowPlayApi_TestingTool` endpoint. Client 4 belongs to
the NVIDIA App UI: using it while the app is open causes an address collision and
a rejected message-bus join. The diagnostic endpoint allows this adapter and the
open NVIDIA App to coexist. If another diagnostic client owns that address, a
failed query is handled without changing the overlay.

Enable/disable requests supply a five-second timeout; release supplies one
second. These fields do not bound all vendor work: in particular, the status
query has no timeout field, and the vendor's initial message-bus join may wait
about thirty seconds before reporting an error. Work runs on the existing
recovery worker, not the window thread.

Once disable is attempted, enable is attempted even if disable returned an
error, since the backend might already have stopped. Enable can be retried once;
disable is never repeated in that repair. A pause, exit or session change during
the call does not cancel restoration of the original enabled setting. Further
Instant Replay commands still require a confirmed physical desktop. Failure to
restore produces a localized warning and requires fresh local input after the
user has manually re-enabled the overlay. A process crash or forced termination
during the off/on operation cannot guarantee restoration.

## Validation

`make test` exercises the adapter with fake registry, DLL and API boundaries,
including version/load/query failures, disabled preferences, cancellation before
mutation, partial disable, restore retries and cleanup. Worker integration tests
cover stale ON state, RDP startup/return, local save failures, physical input,
policy deferral, late cancellation, post-reset settling and prevention of
repeated resets. The separate replay health tests use temporary logs and fake
preferences to cover real parsing/reading, timestamps, partial writes, rotation,
normal game-only idle states, read failures, confirmation and cooldown.

Local hardware validation on 2026-09-12 also exercised the complete health
repair path with NVIDIA App 11.0.9.251. Alt+F10 produced the rejected-save
diagnostic at 14:05:26. The updated worker suspended patches at 14:05:57,
completed one native overlay cycle at 14:06:00, and resumed replay after its
settling period. NVIDIA logged `IR Started` at 14:06:13. A subsequent Alt+F10
at 14:07:37 produced `IR Saved` and an 82.033767-second MP4 with H.264 video
at 2560x1440/60 fps and AAC audio. `ffprobe` read the container successfully;
`ffmpeg -v error -xerror` decoded the entire saved video and audio without
errors. All twelve automated test programs passed. This validates the observed
local failure and recovery on this installation, not every driver or RDP case.

For hardware validation, enable the switch, connect and disconnect RDP, then
sign in to the same account at the PC and use its physical keyboard or mouse.
After settling and the single overlay reset, verify that replay time grows above
zero, save a clip and play it. Repeat with the option off and with AlwaysShadow
paused. Resetting the overlay interrupts any current recording and discards its
unsaved replay buffer, just as toggling the NVIDIA setting manually does.
The automated tests do not establish driver-wide compatibility or reproduce an
actual RDP transition.
