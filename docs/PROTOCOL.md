# Protocol (the one shared contract)

Version 1 (as implemented). JSON text messages over WebSocket; JPEG frames as binary messages.
JSON was chosen over Protobuf for the prototype: no code generation, easy to read in any tool, and a hand frame is only about 1.2 KB. If bandwidth ever matters, only the encoder/decoder changes.

Hub: `http://<laptop>:8080`. Everything below is a WebSocket at `ws://<laptop>:8080<path>`.

| Path | Peer | Direction |
|---|---|---|
| `/edge` | Pi agent | agent → hub: hello, hands, frames, previews, calib_pattern, calib_result, slides_state. hub → agent: hello_ack, action (if `os_pointer`; in slides mode only swipes), pong, calib_capture, calib_cancel, slides |
| `/display` | projected page (browser on the Pi) | hub → page: content, action, calib, calib_pattern, brightness, camera_view, slides, hb |

## Pi agent → hub (`/edge`)

First message must be `hello`:
```json
{"t":"hello","device":"pi5","source":"picamera","cameras":[0,1],"os_pointer":false,"slides":false,"token":""}
```
`os_pointer`: the agent turns actions into real touches / mouse events (`--touch-device`, `--os-pointer`).
`slides`: the agent is in slides mode (started with `--slides`, or it was switched on before the agent reconnected);
`true` switches the hub's slides mode on, `false` keeps the hub's current setting.
`token` must equal `IPS_TOKEN` from the hub's `.env` if that is set. The hub replies
`{"t":"hello_ack","session":3,"record_frames":false}`; a session row and a recording start here.

One message per camera per frame (about 30/s per camera):
```json
{"t":"hands","cam":0,"seq":1042,"ts":1792867322311000,"track_ms":9.8,
 "hands":[{"right":true,"score":0.95,"pts":[[0.51,0.62,0.0], ...21 entries...]}]}
```
- `cam` camera index; `seq` per-camera counter (gaps are counted as drops).
- `ts` capture time, **wall-clock microseconds** (so end-to-end latency can be measured; needs NTP-synced clocks between Pi and hub).
- `track_ms` time the Pi spent on tracking (feeds the Pi-vs-other benchmark).
- `pts` MediaPipe order, normalized image coordinates. An empty `hands` list means "no hand seen".
- If a hand frame has several hands, the hub's own recognizer uses the one with the highest `score`.
- Optional `"motion"` field: the result of Johnny's motion engine for this frame, computed by the agent from the same
  landmarks (the agent can switch it off with `--no-motion`):
  ```json
  "motion":{"detected_hands":1,
            "hands":[{"id":1,"handedness":"Right","detected":true,"predicted":false,"tip":[0.51,0.62],"raw_tip":[0.5,0.6],
                      "center":[0.5,0.7],"velocity":[0.0,0.0],"pinching":false,"last_seen_ms_ago":0.0}],
            "events":[{"type":"PINCH_START","hand_id":1}]}
  ```
  Event types: `HAND_FOUND`, `PINCH_START`, `PINCH_END` (with `hand_id`), `SWIPE_LEFT|RIGHT|UP|DOWN`, `ZOOM_IN`, `ZOOM_OUT`.
  Coordinates are normalized like the landmarks. Hubs and recordings that do not know the field ignore it.

Optional JPEG frame (binary WebSocket message): `[1 byte camera index][JPEG bytes]`. The hub stores these only when `record.frames` is true in `config.json`.

Live preview (binary WebSocket message, camera view panel): `[0x80 | camera index][JPEG bytes]`. Camera sources
(`camera`, `picamera`, `video`) send about 5 per second (`--preview-fps`, 0 = off), 424 px wide (`--preview-width`),
JPEG quality 60: exactly the image the hand tracker saw (after `--mirror`), with the detected hands drawn on it.
The hub keeps only the newest one per camera, in memory; previews are never recorded, whatever `record.frames` says,
and they are forgotten when the agent disconnects. (An older hub would treat them as frames of camera 128+.)

`{"t":"ping","ts":N}` → `{"t":"pong","ts":N}`.

### Automatic surface calibration (`ips.py calibrate auto`)

The agent owns the camera, so it measures; the hub starts it, relays the pattern and installs the result
(code: `edge/surface_calib.py`, `Hub::calibrate_auto` / `on_calib_result`).
```json
hub → agent  {"t":"calib_capture","id":3,"screen":[1920,1080]}
agent → hub  {"t":"calib_pattern","id":3,"show":true,"grid":6,
              "markers":[{"id":0,"x0":0.07,"y0":0.08,"x1":0.17,"y1":0.27,"bits":"1011000101100110"}, ...]}
agent → hub  {"t":"calib_result","id":3,"screen":[1920,1080],
              "results":[{"cam":0,"ok":true,"h":[9 numbers],"rms_px":1.6,"max_px":3.2,"quality":"good",
                          "markers":15,"of":15,"frames":8,"inliers":60}]}
             (a failed camera: {"cam":1,"ok":false,"reason":"pattern not found in the camera image within 12 s"})
hub → agent  {"t":"calib_cancel","id":3}
```
- Marker positions are fractions of the screen; corners in ArUco order (top-left, top-right, bottom-right, bottom-left).
  `bits` are the marker's inner 4x4 cells row by row (`1` = white), from OpenCV's `DICT_4X4_50`.
- `h` maps a **normalized camera point** (same space as the hand landmarks, after `--mirror`) to a **fraction of the
  screen**, row-major. The hub checks it (9 finite numbers, not singular) before installing it, and ignores results
  whose `id` is not the request it is waiting for.
- Sources without images (`synthetic`, `replay`) answer `calib_capture` at once with `ok:false`.

### Slides mode (swipes → arrow keys, switched at runtime)

The hub owns the on / off state (`POST /api/slides`, the launcher's "Slides mode" tile, the Slides app, `--slides`) and
tells the agent, which swaps its output between its normal pointer (touchscreen / mouse / nothing) and the arrow-key
`SlidePointer` (presses keys with `wtype` on Wayland; code: `Link.set_slides` in `edge/agent.py`, `Hub::set_slides`).
```json
hub → agent  {"t":"slides","on":true}            sent after hello_ack (current state) and on every change
agent → hub  {"t":"slides_state","on":true,"ok":true,"keys":"wtype","error":""}
             (no way to press keys: {"t":"slides_state","on":false,"ok":false,"keys":"","error":"cannot press keys: ..."})
```
While slides mode is on the hub sends the agent only `swipe` actions (the agent ignores up / down swipes and applies a
repeat / return-stroke guard), and actions to the display no longer carry `"os":true`, so the page does its own clicks
in our pages. Shown in `/api/status` → `slides`.

## Hub → display page (`/display`)

```json
{"t":"content","url":"/apps/snake.html","app":"snake"}          switch the app shown in the page
{"t":"action","kind":"move|down|up|swipe|zoom|home|hide","x":960,"y":540,"detail":"left"}
{"t":"calib","step":0,"total":4,"x":192,"y":108}                 show a calibration marker
{"t":"calib","done":true,"cameras_calibrated":2}
{"t":"calib","done":true,"auto":true,"cameras_calibrated":0,"error":"..."}  automatic calibration failed
{"t":"calib_pattern","show":true,"grid":6,"markers":[...]}           cover the screen with the marker pattern
{"t":"calib_pattern","show":false}
{"t":"brightness","value":0.6}
{"t":"camera_view","show":true}                                    show / hide the camera view panel (also sent on connect)
{"t":"slides","on":true,"deck":false}                             slides mode; deck = the Slides app is presenting
{"t":"hb"}                                                        heartbeat, every second
```
`x`,`y` are projector pixels in the display page's own coordinate system (the page reports its size with `POST /api/display_size`). `detail` is the swipe direction (`left|right|up|down`) or the zoom direction (`in|out`); the page passes them to the app as the `ips-swipe` / `ips-zoom` events.

The same `action` messages go to the agent when it said `os_pointer:true`, so a real browser or any window on the Pi can be driven with OS mouse events.

In slides mode the page shows swipes only as a small arrow badge and does not pass them to the app as `ips-swipe` (the
real arrow key already reaches it). While a deck is presented (`on` and `deck`) the hub sends no `move` / `down` / `up` /
`zoom` actions (one `hide` when it starts) and the page hides the cursor and the Home button; `swipe`, `home` and
`hide` still arrive. The deck ends when the app changes (home gesture, Home button, launch) or the Slides app says so;
if the deck switched slides mode on, slides mode goes off with it.

## HTTP API (hub)

| Call | Meaning |
|---|---|
| `GET /api/status` | live numbers: fps, latency, drops, gestures acted on, `gesture_source`, `compare` (what each engine detected), `motion_frames`, cameras, storage base |
| `GET /api/apps` | configured apps |
| `POST /api/launch {"app":"snake"}` | switch app (id, `launcher`, or a URL) |
| `POST /api/home` | back to launcher |
| `POST /api/slides {"on":true}` | slides mode on / off (manual switch). `{"deck":true}` / `{"deck":false}`: the Slides app shows / stops showing a deck (a deck switches slides mode on, and off again when it ends unless it was switched on by hand). Answers the state: `{"ok":true,"on":true,"deck":false,"auto":false,"presenting":false,"suppressed":0,"agent":{...}}`. `GET /api/slides` returns the state |
| `POST /api/slides/link {"url":"...","check":true}` | Slides app: convert a pasted link (Google Slides, OneDrive / SharePoint / PowerPoint, .pptx / .pdf URL, `<iframe>` embed code, `/decks/x.pdf`) into an address that can be framed: `{"ok":true,"kind":"google_slides","url":"https://...embed?...","note":"..."}`. With `check`, the hub requests it (headers only, follows redirects, so short 1drv.ms links get converted too) and adds `"check":{"done":true,"frameable":false,"reason":"...","status":200,"final_url":"..."}` (X-Frame-Options / CSP frame-ancestors, sign-in redirects, HTTP errors). `done:false` + `error` when the check could not run (offline) |
| `GET /api/slides/decks` | PDFs in `data/decks` (`decks_dir` in config.json): `[{"name":"talk.pdf","url":"/decks/talk.pdf"}]` |
| `POST /api/calibrate/auto` | automatic surface calibration; `{"ok":true,"id":n}`, or 409 with `error` when no agent is connected. The outcome appears in `/api/status` → `auto_calib.last` |
| `POST /api/calibrate/cancel` | stop a running automatic calibration (takes the pattern down) |
| `POST /api/calibrate/set {"cam":0,"h":[9 numbers]}` | install a mapping measured offline (`tools/surface_calib.py fit --apply`) |
| `POST /api/calibrate/pattern {"show":true,"grid":6,"markers":[...]}` | show / hide the pattern without measuring |
| `POST /api/calibrate/start` · `/reset` | the older pinch-at-4-markers calibration · forget the calibration |
| `POST /api/brightness {"value":0.5}` | dim the projected image |
| `POST /api/camera_view {"show":true}` | show / hide the camera view panel on the projected page; `{}` toggles. Answers `{"ok":true,"show":bool}` |
| `GET /api/camera` | camera view geometry, see below |
| `GET /api/camera/0.jpg` | the newest preview of camera 0 (`image/jpeg`); 404 when there is none from the last 5 s |
| `POST /api/display_size {"w":1920,"h":1080}` | sent by the display page |
| `POST /api/ai {"prompt":"..."}` | ask the AI (key read from the hub's `.env`) |
| `GET /api/sessions` · `GET /api/assets?kind=video_mjpeg` | what the database knows |
| `POST /api/shutdown` | flush recordings and exit |

Static: `/ui/display.html`, `/status`, `/apps/*.html`, `/decks/*.pdf` (files in `decks_dir`, served as `application/pdf`).

`GET /api/camera` (what the camera view panel draws; open like `/api/status`, it contains no picture):
```json
{"show":false,"screen":[1920,1080],
 "cams":{"0":{"calibrated":true,"h":[9 numbers],"h_inv":[9 numbers],
              "screen_seen":0.55,"edges":{"top":0.0,"right":0.4,"bottom":0.9,"left":0.3},
              "corners":[[0.1,-0.6],[0.9,-0.5],[1.1,0.8],null],
              "corner_seen":{"tl":0.0,"tr":0.0,"br":0.6,"bl":0.4},
              "summary":"camera sees 55% of the screen; not visible: top edge; partly visible: right, left edges",
              "preview":{"age_ms":120,"bytes":14800}}}}
```
- `h` is the calibration: normalized camera point (the landmarks' space, after `--mirror`) → fraction of the screen.
  `h_inv` is its inverse: fraction of the screen → normalized camera point. Both row-major 3x3.
- `screen_seen`: share of the screen's area inside the camera image. `edges`: share of each screen edge inside it.
- `corners`: the screen's corners (top-left, top-right, bottom-right, bottom-left) in normalized camera coordinates;
  values outside 0..1 are outside the camera image; `null` = at infinity.
- `corner_seen`: share of a 30% x 30% box in each screen corner that the camera sees (the panel goes to the lowest).
- An uncalibrated camera has only `calibrated:false`, `preview` and a `summary` saying so.

## Who may call what

| Caller | Allowed |
|---|---|
| This computer (loopback) | everything |
| `/edge` | Pi agent | agent → hub: hello, hands, frames, previews, calib_pattern, calib_result, slides_state. hub → agent: hello_ack, action (if `os_pointer`; in slides mode only swipes), pong, calib_capture, calib_cancel, slides |
| `/display` | projected page (browser on the Pi) | hub → page: content, action, calib, calib_pattern, brightness, camera_view, slides, hb |
URLs under `/ui/` and `/apps/` can only name files inside the `ui/` folder; anything else is a 404.
A malformed message on `/edge` is counted in `bad_messages` and skipped; it never closes the connection.
Large messages may reach a client split into several WebSocket frames (normal; browsers and the agent's client reassemble them).

## Rules
- The hub always uses the newest data: a camera not heard from for `stale_ms` (150 ms) is ignored, so a stalled camera cannot move the cursor.
- Click/swipe/home actions are never merged or dropped; `move` actions are suppressed inside the dead zone.
- Add fields freely; unknown fields are ignored.
- Secrets never travel over this protocol except the optional `token`.
