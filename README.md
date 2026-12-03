# recorder-host

Headless OBS (libobs 32.2.2, no UI) that records League of Legends for the DPM desktop app.
DPM spawns `recorder-host.exe` as a child process and drives it over stdin/stdout.

GPL-2.0-or-later, because it links libobs. DPM itself only talks to it through pipes and links nothing.

## Build

Needs Visual Studio 2026 (C++ workload, Windows SDK 10.0.26100), git and node.

```
scripts\build.cmd            # build\obs-install\bin\64bit\recorder-host.exe
scripts\build.cmd --sign     # + signs graphics-hook, inject-helper, get-graphics-offsets and the host (DPM_SIGN_KEYPAIR)
scripts\build.cmd --sign --copy   # + assembles build\dist (what DPM ships) and copies it to DPM_APP_RECORDER_HOST_DIR
```

Clone with `git clone --recursive`, or let the script fetch the submodule. Signing is optional and needs your own
certificate: `--sign` calls DigiCert's `smctl` with the keypair alias in `DPM_SIGN_KEYPAIR`. An unsigned build records
the desktop fine, but Vanguard refuses an unsigned graphics hook, so game capture needs a signed one.

The script initialises `obs-studio/` (submodule pinned to 32.2.2), applies `patches/`, builds OBS without
frontend/browser/websocket/scripting, builds the host, then copies the obs-deps DLLs the binaries really import.

`patches/0001-dpm.patch` numbers split files (`{seq}` in the file name format), refreshes the hook copy when its contents change, and renames graphics-hook's kernel objects (`DPMCaptureHook_*`) and its ProgramData folder
(`dpm-recorder-hook`), so our hook never collides with an OBS Studio installed on the same machine.

## Protocol

One JSON object per line. stdout carries only protocol lines; libobs logs go to stderr
(`RECORDER_HOST_DEBUG=1` adds debug logs; tests only: `RECORDER_HOST_ADAPTER=n` renders on GPU n). Closing stdin shuts the host down.

Commands (`id` is echoed back on replies and errors):

| cmd | params | reply |
|---|---|---|
| `info` | – | `info {obsVersion, inputs, outputs, encoders, defaultEncoder, wgcBorderless}` (inputs/outputs = Windows endpoint ids + names; `wgcBorderless`: Windows lets WGC capture without its yellow border) |
| `audio_apps` | – | `audio_apps {apps: [{executable, pid, active}]}`: apps with an audio session on any output |
| `monitor` | `audio` | `monitoring`: opens the tracks with meters, writes nothing (the settings mixer) |
| `start` | `output: {segments: {directory, prefix, seconds}, vod?}`, `video`, `audio` | `starting {encoder, path, vod, width, height, fps, tracks}` |
| `set_volume` | `track`, `volume` (0–2) | `ok` |
| `loudness` | `sinceWallMs` | `loudness {loudnessLufs?, peakDb?}` of the mix since then |
| `set_source` | `video` (source fields only) | `ok`: swaps the video source while recording, outputs keep running |
| `stop` | – | `stopped {vod, loudnessLufs?, peakDb?}` once every output is closed |
| `shutdown` | – | – |

`video: {source, width?, height?, fps?, bitrateKbps?, encoder?, …}`, where `source` is one of:

- `game` (default): game_capture, the hook. `window?` in OBS's `title:class:exe` form, defaults to League's game window.
  `hookTimeoutSec?` caps the wait for a first hook: past it the host sends `hook_timeout {fallback}` and switches to
  `fallback?` (another `video` object), without stopping the outputs. Without a budget it waits forever.
- `window`: window_capture of `window?` (same form and default), cursor included. `method?` 2 = WGC (default), 1 = BitBlt.
- `monitor`: monitor_capture of the monitor holding `hwnd?` (the game window, signed 64-bit), else `monitor?` (an
  HMONITOR; its low 32 bits are used, so a zero-extended handle works too), else the primary one. `method?` 1 = DXGI
  (default), 2 = WGC. Cursor included. When the game sits on another screen for 2 s (moved, or its screen plugged back
  in under a new handle), the capture is rebuilt there (`source` with reason `monitor_changed`).
  The screen is shown only while `hwnd` (or, without it, League's window) is in front and not minimized, and only 400 ms
  after it came back; otherwise the frame is black and the capture is stopped. An unknown window counts as not in front.
  Shown without any frame for 3 s is a stall (desktop duplication can deliver nothing after a screen wakes up, until
  the display mode changes): the host sends `stalled {stalled: true}`, recreates the capture every 5 s, and sends
  `stalled {stalled: false}` once a frame arrives.
  OBS duplicates only from its render GPU. When that GPU does not drive the screen, or Windows refuses it (hybrid PCs,
  887A0004), the host duplicates on the GPU that drives the screen and copies frames through the CPU, capped at the
  recording frame rate (about half a core at 3440x1440): `source` then carries `copy: true, refusal`.

`method` 0 (OBS's "auto") is refused: it can pick WGC on a hybrid laptop, and WGC draws a yellow border on Windows 10.

`audio: [{id, kind: "process", executable | window} | {id, kind: "input", deviceId}, volume?, mono?]`, 5 at most.
A process track captures the app's process tree wherever it plays (WASAPI process loopback). Inputs are downmixed to mono
unless `mono: false` (a mic on input 1 of a stereo interface would otherwise sit in the left ear only).

Stream layout, in the segments and the vod alike: video, then audio track 0 `mix` (every source at its volume, what
players play), then one track per source in `audio` order (kept for re-mixing). `set_volume` changes the mix live.

Segments: OBS splits on keyframes (GOP = `seconds`) into `{prefix}_000000.ts`, `{prefix}_000001.ts`, … and the host
sends `segment {file, startWallMs, endWallMs}` as each one closes, like a line of ffmpeg's segment list. The first
segment can be longer than `seconds`.

`vod` is a path for a Hybrid MP4 written as the game plays: readable even after a crash, and complete the moment `stop`
returns — no remux. If it cannot start, a `warning` is sent and the ring still records.

Other events: `ready`, `started`, `source {source, method: "hook" | "wgc" | "dxgi" | "bitblt", reason: "start" |
"hook_timeout" | "requested" | "monitor_changed", monitor?, border?, copy?, refusal?}` (each time a source goes on screen; `monitor` = the screen's GDI name; `border` with WGC only, true when Windows still draws the yellow border), `masked {masked}` (screen capture hidden or
shown), `stalled {stalled}` (screen capture delivering no frame, or again), `hook_timeout {fallback}`, `hooked {title, class, executable}`, `unhooked`, `levels {levels: {trackId: peakDb}}`
(4x/s while tracks are open), `output_stopped {output, code, error?}` (a non-zero code outside `stop` means the output
died), `anchor`, `warning {message}`, `error {cmd, id, message}`.

### Anchor

`anchor {kind: "first" | "check", ptsSec, wallMs, dtsWallMs}` maps file time to wall clock (Unix ms):
`wall(t) = wallMs + (t - ptsSec) * 1000`. It is sent on the first video keyframe, then every 30 keyframes (~60 s) as a drift check.
`wallMs` is the frame's composition time (`os_gettime_ns`, QPC) converted with a clock pair sampled at conversion time.

Measured 2026-09-28: 6 screen flashes at logged times land +20 to +36 ms late (1–2 frames of display/capture latency), and
in game the HUD clock's second boundaries land within 7–24 ms of the Live Client API game time. No drift over the recording.

### Loudness

The mix is measured live (ITU-R BS.1770-4: K-weighting, 400 ms blocks, absolute and relative gates) so a recording knows its
normalisation gain when it stops, and a clip can ask for its own window, without decoding anything again.
