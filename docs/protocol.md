# Voice Stick Protocol (v2)

This document defines **Protocol v2** for communication between VoiceStick firmware and desktop clients (macOS, Windows, Linux), introduced in VoiceStick 0.5.0.

## Design Goals

- **App-driven initialization and policy**: Firmware exposes pure hardware primitives (inputs, streams, display, battery) and never persists mode state across connections. Every business workflow (hold-to-talk, click-to-talk, pending confirmation, shake cancellation, swing-to-join, games) lives in the desktop app.
- **Unified bidirectional streaming**: All real-time hardware I/O (`input`, `audio_in`, `imu`, and future `audio_out`) uses one WebRTC-inspired stream lifecycle (`stream.start` / `stream.renew` / `stream.stop`) multiplexed by `stream_id`.
- **Clean RPC control plane**: Standard `snake_case` JSON-RPC request/response correlation (`id`) with explicit error codes and transparent MTU chunking (`0x1F`).
- **Low latency with low idle power**: Short BLE connection intervals with high idle peripheral latency, instant uplink wake, and button-triggered local audio start with in-band DTX-compatible boundaries.
- **Permanent upgrade path**: The BLE service UUID, authorization characteristic, and OTA v1 channel remain unchanged so older 0.4.x firmware can always be upgraded to v2.

---

## BLE GATT

Device name: `VS-XXXX`, where `XXXX` is derived from the last two bytes of the device eFuse MAC.

Service UUID:

```text
8f2f0b84-6e6f-4b23-88f7-3a3ceafc5100
```

### Characteristics

| Group | Name | UUID | Direction | Properties | Purpose |
| --- | --- | --- | --- | --- | --- |
| **Stream** | `stream_tx` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5101` | Device -> App | `notify` | Uplink binary streams (`audio_in`, `imu`, `input`) |
| **Control** | `control_tx` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5102` | Device -> App | `notify` | JSON-RPC responses and system events |
| **Control** | `control_rx` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5103` | App -> Device | `write`, `write without response` (encrypted) | JSON-RPC requests and notifications |
| **OTA** | `ota_rx` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5104` | App -> Device | `write`, `write without response` (encrypted) | OTA v1 control and image chunks |
| **OTA** | `ota_tx` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5105` | Device -> App | `notify` | OTA v1 status notifications |
| **Auth** | `authorized` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5108` | Device -> App | `read` (encrypted) | Returns `0x01` after host authorization |
| **Stream** | `stream_rx` | `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5109` | App -> Device | `write without response` (encrypted) | Reserved for downlink binary streams (`audio_out`, future bulk streams) |

> **GATT caching note**: Because `stream_rx` (`...5109`) is newly added in v2, firmware enables the standard GATT Service Changed (`0x2A05`) service so bonded hosts refresh cached attribute tables after OTA. Clients must not block basic v2 operation if `stream_rx` is absent on a device that does not advertise downlink stream capabilities.

### Advertising, Pairing, and Authorization

With no active BLE link, a 3-second hold of `secondary` (checked on release, not while a recording runs) advertises `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5106` for pairing; so does a press of `primary` when the `local_trigger` setting is `off` (with the trigger on, `primary` records instead, see `settings.set`). A VoiceStick without an authorized host opens this window by itself after boot or wake. The window closes after 60 seconds or a successful encrypted BLE bond. Each VoiceStick authorizes one host at a time but keeps the bonds of up to four hosts, so a previous host can be authorized again in the pairing window without forgetting the device in its system Bluetooth settings. When bond storage is full, the oldest bond other than the authorized host's is removed.

Outside the pairing window, a VoiceStick with an authorized host advertises `8f2f0b84-6e6f-4b23-88f7-3a3ceafc5107` for reconnection; this advertisement is not discoverable, so system "add device" lists only show a VoiceStick in its pairing window. After a link comes up without encryption, the firmware waits 1.5 seconds before sending an SMP Security Request so a host can pair or restore encryption on its own first. Hosts should start pairing a few hundred milliseconds after the link is up rather than with the connection itself, because NimBLE answers a pairing request from a host it still has keys for with Pairing Failed while still reading remote features. Earlier legacy firmware advertised the service UUID directly.

**Queued flag (fork):** every advertisement of this fork also carries manufacturer-specific data: company identifier `0xFFFF` (reserved for tests) and one byte, `1` while the store holds at least one message, `0` while it is empty. A peripheral cannot start a connection, so this is how the stick tells a host that is scanning that a message waits: the host reads the flag from its next scan result and connects at once instead of waiting for a timer. The advertisement restarts when the flag changes while no host is linked. Firmware without the field (upstream, or this fork before the flag) sends no manufacturer data, and a host takes that as "unknown" and keeps its own timer.

Desktop apps use the pairing advertisement in the device picker and check the encrypted `authorized` characteristic before saving the device. Background scanning uses the reconnect and legacy advertisements and matches the local `VS-XXXX` list. Firmware validates the saved host bond before accepting control, stream, or OTA writes or sending notifications. Desktop apps can connect to multiple VoiceSticks simultaneously.

---

## Compatibility, Versioning, and Legacy Upgrade Path

1. **Permanent upgrade path**: The service UUID, `authorized` characteristic, and OTA v1 framing (`ota_rx` / `ota_tx`) stay backward-compatible so a v2 desktop app can always discover and OTA-upgrade older 0.4.x firmware.
2. **Protocol v2 detection & 0.4.x fallback**:
   - After encryption and subscribing to `control_tx` and `stream_tx`, the desktop app sends a v2 framed `device.get_info` request (`0x02 0x10 ...`) to `control_rx`.
   - Legacy 0.4.x firmware expects raw unframed JSON (`0x7B '{'`) on `control_rx` and emits v1 `device_info` without `protocol_version: 2`. If the v2 `device.get_info` request times out (or an unsolicited v1 `device_info` arrives), the app may send legacy `{"event":"get_device_info"}` to read `hardware` and `firmware_version`, block input/streams, and prompt the user to run OTA v1 to upgrade to 0.5.0+.
   - Firmware v2 can also identify legacy unframed writes by checking byte 0 (`0x7B` vs `0x02`) if needed.
3. **Non-breaking future evolution**:
   - Readers must ignore unknown JSON fields and unknown optional stream/capability entries.
   - Preserve existing RPC method names, field names, and field types.
   - New hardware features (downlink `audio_out`, extra buttons, analog axes, wheels, haptics, `stream.update`) are advertised in `device.get_info` and added without incrementing `protocol_version`.
   - Increment `protocol_version` only if the framing envelope or JSON-RPC baseline contract changes incompatibly.

---

## Binary Framing Layer

All multibyte fields are **little-endian**. All v2 frames begin with `uint8_t version = 2` and `uint8_t type`.

### Frame Types Overview

| `type` | Characteristic | Direction | Meaning |
| --- | --- | --- | --- |
| `0x00` | `stream_tx` | Device -> App | `nop` link wake-up frame (4-byte empty frame; clients ignore) |
| `0x01` | `stream_tx` | Device -> App | `audio_in` encoded audio stream frame |
| `0x02` | `stream_rx` | App -> Device | `audio_out` encoded audio stream frame (reserved) |
| `0x03` | `stream_tx` | Device -> App | `imu` accelerometer / gyroscope sample frame |
| `0x04` | `stream_tx` | Device -> App | `input` HID-style full state snapshot frame |
| `0x05` | `stream_tx` | Device -> App | *(fork)* `store_data`: a slice of a stored message, sent for `store.read` |
| `0x10` | `control_rx` / `control_tx` | Bidirectional | Single-packet UTF-8 JSON control/event frame |
| `0x1F` | `control_rx` / `control_tx` | Bidirectional | Chunked UTF-8 JSON control/event frame |

*(OTA v1 frames `0x20`–`0x23` on `ota_rx` and `0x30` on `ota_tx` keep `version = 1`.)*

### Control Single JSON Frame (`type = 0x10`)

Desktop clients limit each control frame to `min(ATT_MTU - 3, 244)` bytes to fit the SF32 control characteristic.

Used on `control_rx` and `control_tx` whenever the UTF-8 JSON fits in the frame budget (`4 + payload_len <= frame_budget`, i.e., `payload_len <= 178` at baseline ATT MTU 185, or `<= 240` at preferred ATT MTU 247):

```text
struct ControlJsonFrame {
  uint8_t  version;      // 2
  uint8_t  type;         // 0x10
  uint16_t payload_len;  // byte length of utf8_json
  uint8_t  utf8_json[payload_len];
}
```

### Control Chunked JSON Frame (`type = 0x1F`)

Used transparently on `control_rx` or `control_tx` whenever a JSON message exceeds the single-packet MTU budget (for example, `device.get_info` with rich capabilities or long UTF-8 display text):

```text
struct ControlChunkFrame {
  uint8_t  version;      // 2
  uint8_t  type;         // 0x1F
  uint16_t payload_len;  // 3 + slice_len
  uint8_t  message_id;   // wrapping per-direction message ID
  uint8_t  chunk_index;  // 0 .. chunk_count - 1
  uint8_t  chunk_count;  // >= 2
  uint8_t  slice[payload_len - 3];
}
```

Chunking rules:
- Chunks of one message are sent strictly in order (`0` to `chunk_count - 1`) without interleaving another `0x1F` message in the same direction.
- Both sides support reassembling messages up to `max_message_bytes` (baseline minimum **1024 bytes**).
- Incomplete reassembly buffers are discarded on disconnect, on receiving a different `message_id`, or after a 2-second reassembly timeout.
- Messages that fit in a single packet must use `0x10`.

### Audio Stream Frame (`type = 0x01` / `0x02`)

Used on `stream_tx` (`0x01`, `audio_in`) and reserved on `stream_rx` (`0x02`, `audio_out`):

```text
struct AudioStreamFrame {
  uint8_t  version;       // 2
  uint8_t  type;          // 0x01 audio_in, 0x02 audio_out
  uint16_t header_len;    // >= 18 (18-byte fixed prefix + optional extension bytes)
  uint16_t stream_id;     // stream ID allocated by stream.start
  uint8_t  flags;         // bit0=start, bit1=end, bit2=flush (audio_out barge-in)
  uint8_t  reserved;      // 0
  uint32_t seq;           // wrapping packet sequence per stream
  uint32_t timestamp_ms;  // monotonic clock in ms (supports discontinuous / DTX gaps)
  uint16_t payload_len;   // encoded audio payload bytes (0 allowed for start/end markers)
  // uint8_t ext[header_len - 18];
  uint8_t  payload[payload_len];
}
```

- Readers must locate `payload` at byte offset `header_len` and ignore any unknown extension bytes.
- **In-band utterance / DTX boundaries**:
  - For discontinuous or button-triggered `audio_in` streams, the stream remains open across multiple utterances. While idle, zero audio frames are sent and the microphone is powered off.
  - At the instant capture begins (`t = 0 ms`), firmware immediately sends a zero-payload frame with `flags = 0x01 (start)` and `timestamp_ms = t0` (before the first Opus frame finishes encoding, so the app can render instant recording feedback).
  - Subsequent frames carry one raw encoded Opus packet (currently 60 ms of 16 kHz mono audio) with `flags = 0`.
  - When capture ends (button release, toggle stop, `stream.stop`, OTA, or low battery), firmware sends a zero-payload frame with `flags = 0x02 (end)` and `timestamp_ms = t1`. The app computes recording duration from `t1 - t0` (or received frame count) and finalizes ASR immediately.
  - If an `audio_in` stream ends cleanly on a single-packet boundary or future VAD/Opus DTX pauses between talkspurts, `timestamp_ms` preserves exact inter-packet timing across silence gaps.
- For future `audio_out` (`0x02`), setting `flags |= 0x04 (flush)` instructs firmware to discard queued playback audio immediately before playing the new payload.

### IMU Stream Frame (`type = 0x03`)

Used on `stream_tx` for 3-axis accelerometer or 6-axis accelerometer + gyroscope streams:

```text
struct ImuStreamFrame {
  uint8_t  version;       // 2
  uint8_t  type;          // 0x03 imu
  uint16_t payload_len;   // 8 + 2 * axis_count (14 for 3-axis, 20 for 6-axis)
  uint16_t stream_id;     // stream ID allocated by stream.start
  uint16_t seq;           // wrapping sample sequence per stream
  uint32_t timestamp_ms;  // wrapping device sampling clock in ms
  int16_t  samples[];     // board-axis order matching stream channels
}
```

- When `channels = ["accel"]`: 3 signed `int16` values (`ax, ay, az`), `payload_len = 14`, total frame **18 bytes**.
- When `channels = ["accel", "gyro"]`: 6 signed `int16` values (`ax, ay, az, gx, gy, gz`), `payload_len = 20`, total frame **24 bytes**.
- Scale factors (`accel_lsb_per_g`, `gyro_lsb_per_dps`) are declared in `device.get_info` (e.g., StickS3 BMI270: `8192` LSB/g and `16.384` LSB/dps; MagiClick 2P5 LIS2DH12: accel-only).

### Input Stream Frame (`type = 0x04`)

Used on `stream_tx` for HID-style full input state snapshots (buttons, plus future axes/wheels):

```text
struct InputStreamFrame {
  uint8_t  version;       // 2
  uint8_t  type;          // 0x04 input
  uint16_t payload_len;   // 12 for buttons-only (extensible per device.get_info)
  uint16_t stream_id;     // stream ID allocated by stream.start
  uint16_t seq;           // wrapping report sequence per stream
  uint32_t timestamp_ms;  // wrapping device monotonic clock in ms
  uint32_t buttons_mask;  // bit N = 1 if buttons[N] from device.get_info is pressed
  // Future extensions declared in device.get_info (e.g. int16 axes[], int16 wheel_deltas[])
}
```

- Total size for buttons-only devices: **16 bytes**.
- Firmware emits a report on every debounced button edge with the full current `buttons_mask` and exact edge `timestamp_ms`.
- Clients derive edges via `changed = mask ^ prev_mask` and measure press/double-click durations via `uint32` wrap-safe `(timestamp_ms - prev_timestamp_ms)`.
- **Self-healing against packet loss**: If `seq` advances by more than 1, the host resets in-progress gesture timers (such as double-click detection) and snaps its held button state to `buttons_mask` without ever leaving a stuck key.

### Store Data Frame (`type = 0x05`) *(fork)*

Used on `stream_tx` to send the bytes of a stored message after a `store.read` (see `store.*` below):

```text
struct StoreDataFrame {
  uint8_t  version;       // 2
  uint8_t  type;          // 0x05 store_data
  uint16_t header_len;    // >= 20 (20-byte fixed prefix + optional extension bytes)
  uint16_t stream_id;     // stream ID returned by store.read
  uint8_t  flags;         // bit0=start (first frame of this read), bit1=end (last byte of the file)
  uint8_t  reserved;      // 0
  uint32_t message_id;    // the stored message
  uint32_t offset;        // file offset of payload[0]
  uint16_t payload_len;   // file bytes in this frame (0 only for an empty read at the end of the file)
  uint16_t reserved2;     // 0
  // uint8_t ext[header_len - 20];
  uint8_t  payload[payload_len];
}
```

- Readers locate `payload` at byte offset `header_len`, as for audio.
- The file is sent in order, with no gap: each frame's `offset` is the previous one's plus its `payload_len`. A frame is at most 244 bytes (the 247-byte preferred MTU less the ATT header), so a 1 MB message is about 4,600 frames. The host writes `payload` at `offset`. A gap, or an `offset` it did not expect, means frames were lost: it reads again from the last offset it holds.
- The frame with `end` carries the last byte. The host then has the whole file and checks it with `store.delete`. No `stream.closed` follows a complete read.

### Link Wake-Up Frame (`type = 0x00`)

Used on `stream_tx` as a minimal 4-byte uplink frame (`[0x02, 0x00, 0x00, 0x00]`) to wake the BLE peripheral radio briefly under `slave_latency > 0` without negotiating a connection parameter change:

```text
struct NopStreamFrame {
  uint8_t  version;       // 2
  uint8_t  type;          // 0x00 nop
  uint16_t payload_len;   // 0
}
```

- Clients must silently ignore `0x00` frames on `stream_tx`.

---

## Control Plane: JSON-RPC and System Events

All JSON payloads on `control_rx` and `control_tx` use full English `snake_case` keys with strictly disjoint top-level envelopes so dispatch is unambiguous:

### Message Envelopes

| Kind | Direction | Top-Level Keys | Example |
| --- | --- | --- | --- |
| **Request** | App -> Device | `id`, `method`, optional `params` | `{"id":1,"method":"device.get_info"}` |
| **Notification** | App -> Device | `method`, optional `params` (no `id`) | `{"method":"stream.renew","params":{"stream_id":3}}` |
| **Success Response** | Device -> App | `id`, `result` | `{"id":1,"result":{...}}` |
| **Error Response** | Device -> App | `id`, `error` (`code`, `message`) | `{"id":3,"error":{"code":"busy","message":"imu in use"}}` |
| **System Event** | Device -> App | `event`, `seq`, `timestamp_ms`, `data` (**never** top-level `id`) | `{"event":"battery.changed","seq":1,"timestamp_ms":60120,"data":{...}}` |

- `id` is a positive integer generated monotonically by the app per connection (recommended RPC timeout: **3 seconds**, accommodating Apple-compliant idle wake periods up to 2 seconds).
- Standard `error.code` values:
  - `unsupported` — method, stream kind, codec, rate, or capability is not supported by this board/firmware.
  - `invalid_params` — missing, malformed, or out-of-range parameters.
  - `busy` — hardware resource cannot be acquired right now (e.g., OTA active, or board cannot run concurrent streams).
  - `not_found` — unknown or already-closed `stream_id`; *(fork)* no stored message with that id.
  - `mismatch` *(fork)* — `store.delete`'s `bytes` or `sha256` is not the stored file's, so nothing was deleted.
  - `internal` — unexpected hardware/driver failure.
- Event `seq` is a monotonic unsigned integer per connection. Event `timestamp_ms` is the device's monotonic millisecond clock (exact unsigned JSON integer `<= 2^53 - 1`).

---

### Baseline RPC methods

#### 1. `device.get_info`

Read-only query returning device identity, protocol baseline, full hardware capabilities, and current battery reading. Has **no side effects** on running streams or display state. Automatically uses `0x1F` chunking if larger than the negotiated single-packet MTU.

Request:
```json
{"id": 1, "method": "device.get_info"}
```

Response (StickS3 example):
```json
{
  "id": 1,
  "result": {
    "protocol_version": 2,
    "hardware": "stick_s3",
    "firmware_version": "0.5.0",
    "device_uuid": "5a8f3b0e-2c71-4e6b-9d12-7f84b06d3ac1",
    "max_message_bytes": 1024,
    "buttons": ["primary", "secondary"],
    "streams": {
      "input": {},
      "audio_in": {
        "codecs": ["opus"],
        "sample_rates": [16000],
        "channels": [1],
        "frame_ms": [60],
        "triggers": ["button_hold", "button_toggle", "immediate"]
      },
      "imu": {
        "channels": ["accel", "gyro"],
        "rates_hz": [50, 100],
        "accel_lsb_per_g": 8192,
        "gyro_lsb_per_dps": 16.384,
        "max_lease_ms": 5000
      }
    },
    "display": {
      "scenes": ["idle", "recording", "busy", "error"]
    },
    "battery": {
      "percent": 73,
      "charging": false,
      "usb_powered": false
    }
  }
}
```

Board capability variations:
- **VoiceStick C3 v1**: `"hardware": "voicestick_c3"`, `"buttons": ["primary", "secondary", "prev", "next"]`, no `"imu"`, `"display": null`, `"battery": {...}`.
- **MagiClick 2P5**: `"hardware": "magiclick_2p5"`, `"imu": {"channels": ["accel"], "rates_hz": [50], "accel_lsb_per_g": ..., "max_lease_ms": 5000}`, `"display": {...}`, `"battery": null` (if unsupported).
- **Future speaker board**: includes `"streams": { ..., "audio_out": {"codecs": ["opus"], "sample_rates": [16000, 24000], "channels": [1], "frame_ms": [60], "max_buffer_frames": 12} }`.
- `device_uuid` is a persistent UUIDv4 stored in NVS across reboots and re-pairing.
- *(fork)* A board whose message store is mounted adds `"store": {"messages": 3, "used": 81920, "capacity": 2031616, "full": false}`. Its presence means the board has the `store.*` methods. `full` means a new recording cannot start until synced messages are deleted.

#### 2. `device.reset`

Resets all runtime state to a clean neutral baseline: stops every active stream (emitting `END` on any capturing `audio_in` stream first), resets the display to default idle, and clears temporary link state. Executes the **exact same internal routine** as BLE disconnect.

The desktop app **must** call `device.reset` immediately after `device.get_info` when taking ownership of a connection—including when the app restarts and re-attaches to an OS-maintained BLE link that never physically disconnected—eliminating stale game/IMU/UI state.

Request:
```json
{"id": 2, "method": "device.reset"}
```

Response:
```json
{"id": 2, "result": {}}
```

#### 3. `stream.start`

Opens a data stream and returns a connection-unique `stream_id` (`uint16`, `1..65535`). Multiple streams of different kinds (e.g., `input` + `audio_in` + `imu`) may run concurrently unless the board returns `error.code = "busy"`.

- **`kind: "input"`** — Starts emitting `0x04` `InputStreamFrame` reports on `stream_tx`, and returns the current `buttons_mask` immediately:
  ```json
  // Request
  {"id": 3, "method": "stream.start", "params": {"kind": "input"}}
  // Response
  {"id": 3, "result": {"stream_id": 1, "buttons_mask": 0}}
  ```

- **`kind: "audio_in"`** — Opens an uplink audio stream (`0x01` frames on `stream_tx`):
  ```json
  // Request (Hold-to-Talk armed on primary button)
  {
    "id": 4,
    "method": "stream.start",
    "params": {
      "kind": "audio_in",
      "format": {
        "codec": "opus",
        "sample_rate": 16000,
        "channels": 1,
        "frame_ms": 60
      },
      "trigger": {
        "mode": "button_hold",
        "button": "primary"
      },
      "local_display_feedback": true
    }
  }
  // Response
  {"id": 4, "result": {"stream_id": 2}}
  ```
  - `trigger.mode`:
    - `"button_hold"`: Starts capturing on `button` down and stops on `button` up (0 ms local start, no round-trip delay).
    - `"button_toggle"`: Starts capturing on first `button` down and stops on the next `button` down.
    - `"immediate"`: Starts capturing immediately upon `stream.start` and continues until `stream.stop` (or optional `lease_ms` expiry).
  - `local_display_feedback` (optional bool, default `false`): When `true`, firmware immediately switches the display to `recording` while local capture is active and restores the last `display.set` state when capture ends.
  - `start_if_held` (optional bool for `button_hold`): On opening a new stream, start capture if the trigger button is already down. SF32 already samples the held state on open. Older ESP firmware only observes new button edges. A host using a press to confirm a draft defers re-arming until that press is released. Start and audio frames can arrive before the control reply and should be associated with its returned stream ID.
  - `reuse_matching` (optional bool, default `false`): Firmware returns the current audio stream ID when the requested format, trigger, local feedback and any lease duration match. A host can retry after a lost reply without restarting capture or resetting sequence numbers. Older firmware may return `busy`.
  - `dtx` (optional bool, default `false`): Reserved for future native Opus/VAD discontinuous transmission.

- **`kind: "imu"`** — Opens an uplink IMU stream (`0x03` frames on `stream_tx`) with a mandatory lease:
  ```json
  // Request (e.g., 100 Hz 6-axis for Tennis, or 50 Hz accel-only for shake confirmation)
  {
    "id": 5,
    "method": "stream.start",
    "params": {
      "kind": "imu",
      "format": {
        "channels": ["accel", "gyro"],
        "rate_hz": 100
      },
      "lease_ms": 3000
    }
  }
  // Response
  {"id": 5, "result": {"stream_id": 3}}
  ```
  - Only `channels` and `rates_hz` advertised in `device.get_info` are accepted; unsupported requests return `error.code = "unsupported"` or `"invalid_params"`.
  - If the lease expires without `stream.renew`, firmware stops the sensor automatically and emits `stream.closed` (`reason: "lease_expired"`).

- **`kind: "audio_out"` *(reserved for future speaker hardware)*** — Opens a downlink audio stream (`0x02` frames on `stream_rx`) with credit-based flow control:
  ```json
  // Request
  {
    "id": 6,
    "method": "stream.start",
    "params": {
      "kind": "audio_out",
      "format": {"codec": "opus", "sample_rate": 24000, "channels": 1, "frame_ms": 60},
      "volume": 80
    }
  }
  // Response
  {"id": 6, "result": {"stream_id": 4, "initial_credits": 10}}
  ```

#### 4. `stream.renew`

Extends the lease of an active leased stream (such as `imu`) by its configured `lease_ms`. Typically sent as a **Notification** (without `id`) every 0.8 seconds; if sent with `id`, firmware replies `{"id": ..., "result": {}}` (or `not_found`).

```json
{"method": "stream.renew", "params": {"stream_id": 3}}
```

#### 5. `stream.stop`

Closes an active stream and releases its hardware resources. If an `audio_in` stream is currently capturing, firmware emits a final `AudioStreamFrame` with `flags = 0x02 (end)` before closing the stream.

```json
// Request
{"id": 7, "method": "stream.stop", "params": {"stream_id": 3}}
// Response
{"id": 7, "result": {}}
```

#### 6. `display.set`

Pure presentation command for boards advertising `"display"`. Firmware does not attach business semantics (such as blocking recording or arming shake detection) to display scenes. Can be sent as a Notification (best-effort) or Request (acknowledged).

```json
{"method": "display.set", "params": {"scene": "idle", "text": "Hold to Talk"}}
{"method": "display.set", "params": {"scene": "busy", "text": "Confirm or cancel"}}
{"method": "display.set", "params": {"scene": "idle", "text": "Racket"}}
{"method": "display.set", "params": {"scene": "error", "text": "ASR timeout"}}
```

- `scene`: Built-in visual state advertised in `device.get_info.display.scenes` (currently `"idle"`, `"recording"`, `"busy"`, `"error"`).
- `text`: Optional short UTF-8 display hint/label (empty string clears custom text). Current StickS3 LVGL font renders ASCII labels directly.

#### 7. `settings.get` / `settings.set` *(fork)*

Device settings kept in NVS (namespace `vs_settings`), so they survive reboots, deep sleep and an app-only flash. `settings.get` takes no params; `settings.set` takes one or both keys, checks them, saves them, applies them and returns the full settings.

```json
{"id": 30, "method": "settings.get"}
{"id": 30, "result": {"local_trigger": "toggle", "volume": 60}}
{"id": 31, "method": "settings.set", "params": {"local_trigger": "hold"}}
{"id": 31, "result": {"local_trigger": "hold", "volume": 60}}
```

- `local_trigger`: `"off"`, `"toggle"` or `"hold"` (default, VoiceStick ADR-028; a stick that saved another value keeps it). When it is not `off`, `primary` records on the device itself whenever no host `audio_in` or `input` stream is armed, with or without a BLE link: `toggle` starts on a press and stops on the next press; `hold` starts once the press has lasted `CONFIG_VOICE_STICK_HOLD_MS` (300 ms; the start tone marks it) and stops on release, and a press released sooner is a click, which records nothing: it wakes a resting screen (the wake sound) and has nothing else to do yet. A host stream takes the button back while it is armed; a local recording and a host recording exclude each other. Until the device stores recordings, a local recording is captured and discarded.
- `volume`: integer 0 through 75, percent of the codec output for tones (default 60; 0 silences them).
- A missing params object, no known key, an unknown trigger name or a volume out of range returns `invalid_params`; a failed NVS write returns `internal`.

#### 8. `store.list` / `store.read` / `store.delete` *(fork)*

The board records on its own (`local_trigger`) and keeps each message in flash as one file in the VSM1 format: a 32-byte header, one record per Opus frame and a 12-byte trailer (VoiceStick ADR-005, `components/store/include/store_core.h`). These three methods move the messages to the host. A message is deleted only once the host proves it holds an exact copy (VoiceStick ADR-006). Message ids are never reused. A board without a mounted store answers `unsupported`.

```json
{"id": 40, "method": "store.list", "params": {"after_id": 0}}
{"id": 40, "result": {"messages": [{"id": 7, "bytes": 52344, "started_ms": 812340, "frames": 290, "flags": 0, "gesture": 0},
                                   {"id": 9, "bytes": 13, "damaged": true}],
                      "total": 2, "used": 81920, "capacity": 2031616, "full": false, "more": false}}
{"id": 41, "method": "store.read", "params": {"id": 7, "offset": 0}}
{"id": 41, "result": {"stream_id": 4, "id": 7, "bytes": 52344, "offset": 0}}
{"id": 42, "method": "store.delete", "params": {"id": 7, "bytes": 52344, "sha256": "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"}}
{"id": 42, "result": {"id": 7, "total": 1, "full": false}}
```

- **`store.list`** returns the committed messages above `after_id` (optional, default 0), lowest id first. A page holds at most 8, fewer when the reply would not fit one control message. While `more` is true, the host asks again with the last id it got.
  - Each entry has `id` and `bytes`, the file size. A file whose header and trailer parse also has:
    - `started_ms`: the uptime when the recording started;
    - `frames`;
    - `flags`: bit0 recovered after a reset, bit1 cut short because the store was full, bit2 cut short by a write error;
    - `gesture`: how the recording was started, the same byte as in the file's trailer (VoiceStick ADR-008):
      - 0: not recorded: a toggle recording, a host-armed one, or a message recovered after a reset.
      - 1: click. Not written yet: a click records nothing in `hold` mode (ADR-028).
      - 2: hold. Written by a `hold` recording.
      - 3: double click. The host transcribes it with its best model.
      - 4: reserved. It was meant for the secondary button held for the whole recording (VoiceStick ADR-021), but
        the firmware never writes it, and since ADR-030 only the primary button records: the secondary one wakes
        the stick, steps through its options and opens pairing.
      - Other values are reserved, and a host treats them as 0.
  - Otherwise the entry has `"damaged": true`. It can still be read and deleted.
  - A message that is still recording is never listed.
- **`store.read`** sends message `id` from `offset` (optional, default 0, at most `bytes`) as `0x05` frames on `stream_tx`, after the reply. The frames go out as fast as the link takes them, and the board asks for its fast connection interval meanwhile.
  - One read runs at a time: a new `store.read` ends the one before, with `stream.closed` reason `replaced`.
  - `stream.stop` with the read's `stream_id` ends it, with no event.
  - Starting a recording ends the read, with reason `recording`: a recording never waits for a sync. So do an OTA and a reset.
  - If the board cannot send or read the file, the read ends with reason `link_lost` or `read_error`. The host resumes with `offset`.
  - The method answers `busy` while recording or updating, before `stream_tx` and `control_tx` are subscribed, and while the link is still at the 23-byte default MTU. It answers `not_found` for an unknown id.
- **`store.delete`** deletes message `id` only when the stored file is exactly `bytes` long and its SHA-256 is `sha256` (64 hex digits) over the whole file, header and trailer included. The board hashes the file again before it deletes, which takes a moment for a long message.
  - On success the reply carries the new `total` and `full`.
  - A wrong length or hash returns `mismatch` and keeps the file.
  - An unknown id returns `not_found`, which is also what the host gets when it retries a delete that already succeeded.
  - It answers `busy` while recording or updating, and while that message is being read.

#### 9. `device.get_boot` *(fork)*

How this run started and how the previous one ended, so a host can tell after a dropped link whether the stick reset or went to deep sleep. Takes no params.

```json
{"id": 40, "method": "device.get_boot"}
{"id": 40, "result": {"reset_reason": 8, "wakeup_causes": 16, "uptime_ms": 81234, "boots": 12, "last_reset": 1,
                      "find": false, "last_sleep": {"connected": false, "low_battery": false, "uptime_s": 64}}}
```

- `find` is whether find my stick is on (`find.set`, section 11).

- `reset_reason` is ESP-IDF's `esp_reset_reason_t` for this run (1 power-on, 3 software, 4 panic, 5 interrupt watchdog, 6 task watchdog, 8 deep sleep, 9 brownout, 11 USB, 14 power glitch). `wakeup_causes` is the `esp_sleep_get_wakeup_causes()` bit mask (16 the timer, 8 an EXT1 button, 1 not a wake from deep sleep).
- `boots`, `last_reset` and `last_sleep` live in RTC memory: they survive deep sleep and resets, and start again from zero after a power loss. `last_reset` is the last reset reason that was not a wake from deep sleep; `last_sleep` describes the most recent deep sleep: whether a host link was up when it began, whether it was the low-battery sleep, and the uptime before it.

#### 10. `debug.set` *(fork, test knobs)*

Changes power and link settings to compare link stability without a rebuild. All are kept in RAM only: a reboot or deep sleep restores the build's values. Each param is optional; without params the method only reads them.

```json
{"id": 41, "method": "debug.set", "params": {"latency": 0, "light_sleep": false, "modem_sleep": false}}
{"id": 41, "result": {"latency": 0, "latency_default": 0, "light_sleep": false, "modem_sleep": false}}
```

- `latency` (integer 0-30) is the `slave_latency` the board asks for on its normal link (see BLE Link Parameters; the build's value is `CONFIG_VOICE_STICK_BLE_SLAVE_LATENCY`: 0 on the StickS3, 30 upstream). It applies from the next normal-interval request, which every new link makes 3 s after it connects; a link already past that keeps its parameters.
- `light_sleep` (boolean) turns automatic light sleep on or off at once (`esp_pm_configure`); the build turns it on at boot.
- `modem_sleep` (boolean) turns the BLE controller's sleep between radio events on or off at once (`esp_bt_sleep_enable` / `esp_bt_sleep_disable`); the controller turns it on when it starts.
- `normal_link` (integer 0-2) is what the board asks for 3 s after a link comes up: 0 the build's range, 1 nothing, 2 30-45 ms.
- `fast_link` (integer 0-4) is the range the board asks for while a `store.read` runs, in 1.25 ms units: 0 `12-24` (15-30 ms, upstream's), 1 `12-12`, 2 `12-18`, 3 `6-12`, 4 (the fork's default) `6-12` too, except that it asks for nothing when no request has been made on the link yet and the link already runs at 15 ms or faster (macOS starts every link at 10 ms, so a read that begins soon after connecting keeps that). It applies from the next fast request, which the next `store.read` makes. The host may pick any interval in the range, or ignore it (macOS picks the top of it, and takes a range with `max < min + 15 ms` all the same).
- The result also reads the live link: `link` (`itvl` in 1.25 ms units, `latency`, `timeout` in 10 ms units, `mtu`, `tx_phy` and `rx_phy` as 1 = 1M, 2 = 2M, 3 = coded, 255 = unknown, `up_ms`) and `journal`, a string of the last 16 link events as `<ms after link-up><tag><a>,<b>,<c>;`: `C` connect (handle), `U` connection updated (interval, latency, timeout; `u` when its status is not 0), `F` or `N` an interval request sent for the fast or the normal link (min, max, latency; `f` or `n` when it waited behind one in flight), `A` a request answered (status), `D` the data length request (its result, 0 = asked), `L` the data length now in force (max tx octets, max rx octets, max tx time), `P` the PHY changed (tx, rx, status), `S` and `E` a `store.read` start (offset, size in KiB) and end (frames sent, 1 if it was cut short), `X` disconnect (reason). The journal starts again at each link and stays readable after a drop only until the next link.
- A wrong type or range returns `invalid_params`; a failed power change returns `internal`.
- At each disconnect the board logs a `link summary` line on its serial console: how long the link was up, how many control writes reached the host stack and how long before the end the last one did, how many notifications it handed to the stack and when the last one went, and the free mbufs. Five lines follow it:
  - `link hci`: counts for this link at the HCI boundary between the controller and the host. These are the ACL packets the controller handed over (`acl in at vhci`), how many of them reached the host's queue (`to host`; the rest were dropped in between), the ACL packets the host sent and how many of those sends failed, the packets the controller reported done (Number Of Completed Packets), all HCI events, Hardware Error and Data Buffer Overflow events, and whether modem sleep was on. Each `last … ms ago` is counted back from the disconnect.
  - `link acl in` and `link acl out`: the last 32 ACL packets each way, as `ms after link-up:ATT opcode` (`+` a continuation fragment, `cN` a non-ATT channel, `!rc` a failed send).
  - `link writes`: the last 32 control writes that reached the GATT layer, in ms after link-up.
  - `link pools`: every NimBLE memory pool as `name blocks/free/min free`, the minimum since boot.

#### 11. `find.set` *(fork)*

Find my stick: the stick plays its loud `call` sound on a schedule, awake or in deep sleep, until it is found. A sleeping stick cannot be reached, so the host turns find on while it is connected and the stick carries on by itself. Needs a speaker.

```json
{"id": 50, "method": "find.set", "params": {"on": true}}
{"id": 50, "result": {"on": true}}
```

- `on` (boolean) turns it on or off. Without params the method only reads the state. A wrong type returns `invalid_params`, and `on: true` on a board with no speaker returns `unsupported`. Turning it on while it is on changes nothing.
- On, the stick plays the call at once and again every `CONFIG_VOICE_STICK_FIND_PERIOD_S` seconds (30), `CONFIG_VOICE_STICK_FIND_CALL_REPEATS` times each (3, about half a second per repeat). The call plays at the loudest volume, whatever the `volume` setting says, even 0.
- Asleep, the stick wakes from deep sleep for each call (the timer is the sooner of the find call and a queued message's sync wake), advertises for `CONFIG_VOICE_STICK_FIND_WAKE_AWAKE_S` seconds (10) so the host can connect, then sleeps again. A stick on USB power never sleeps and calls from an awake timer.
- A press of any button turns it off, as does a wake by a button, a power-on reset, a power loss and the critical-battery sleep (the stick then sleeps until USB is connected and does not call again). Nothing else does, so a connected host that wants it off sends `find.set {"on": false}`. The state lives in RTC memory, so it survives deep sleep and a watchdog or panic reset (the stick keeps calling after one), not a power loss.
- A find wake lights the screen only when the battery reads at or above `CONFIG_VOICE_STICK_FIND_SCREEN_MIN_PERCENT` (30). Below it, or when the battery cannot be read, the screen stays dark. A call while the stick is awake never touches the screen.
- While the stick records, a call is skipped.

#### 12. `wifi.get` / `wifi.set` / `wifi.connect` / `wifi.disconnect` *(fork)*

Wi-Fi station (VoiceStick ADR-035). The radio is off until `wifi.connect`; nothing is uploaded or synced over it yet. Up to four networks are stored in NVS (namespace `vs_wifi`); a password is written by `wifi.set` and never returned.

```json
{"id": 60, "method": "wifi.set", "params": {"networks": [{"ssid": "home", "password": "…"}, {"ssid": "open cafe"}]}}
{"id": 60, "result": {"state": "off", "internal_free": 118000, "internal_free_before": 118000, "max_networks": 4, "networks": ["home", "open cafe"]}}
{"id": 61, "method": "wifi.connect"}
{"id": 61, "result": {"state": "scanning", "internal_free": 117000, "internal_free_before": 118000, "max_networks": 4, "networks": ["home", "open cafe"]}}
{"id": 62, "method": "wifi.get"}
{"id": 62, "result": {"state": "connected", "ssid": "home", "rssi": -52, "ip": "192.168.1.9", "internal_free": 92000, "internal_free_before": 118000, "max_networks": 4, "networks": ["home", "open cafe"]}}
```

- `wifi.set` replaces the whole list; `{"networks": []}` clears it. A name is 1 to 32 bytes and a password is empty (an open network, the key may be left out) or 8 to 63 characters, else `invalid_params`; so are more than four networks, a repeated name and a missing `networks` array. It does not touch a connection that is up.
- `wifi.connect` returns at once with `state` `scanning`. The stick scans every channel, joins the stored network it hears strongest (a name shared by several access points counts at its best one) and waits for an address, at most `CONFIG_VOICE_STICK_WIFI_CONNECT_TIMEOUT_S` seconds (20). It tries that one network only. With nothing stored it returns `invalid_params`; while scanning, connecting or connected it changes nothing.
- `state` is `off`, `scanning`, `connecting`, `connected` or `failed`. `ssid` is the network being joined or joined; `rssi` (dBm) and `ip` (dotted quad) come only with `connected`; `reason` and `disconnect_reason` (the driver's code of the last disconnect, 0 when none) come only with `failed`. Reasons: `no_networks`, `no_network` (none stored was heard), `auth` (refused: a wrong password, or a failed handshake), `no_ap`, `refused` (another disconnect code), `timeout`, `lost` (a connection that was up ended), `driver`, `no_memory`.
- A failed attempt stops the radio and frees the driver, as do `wifi.disconnect`, which returns at once, and deep sleep. A `failed` state is kept until the next `wifi.connect` or `wifi.disconnect`. There is no retry and no reconnect.
- `internal_free` is the free internal heap in bytes now and `internal_free_before` what it was before the driver started, so the cost of the radio is their difference. Only 2.4 GHz networks are heard, and a hidden network is not found.

---

### Output peripherals

The App addresses each output through `output.set` and selects the peripheral with `kind`. LCDs, RGB LEDs, and future haptic actuators belong to this interface. A board may have several output kinds at once. A command targets one kind, so a game can update the score on the LCD and trigger a vibration independently.

Current boards advertise one visual output through `display.output` and implement `lcd` or `rgb`. For future boards with multiple outputs, the proposed discovery field is a top-level `outputs` object in `device.get_info`, keyed by supported kind. A linear motor would advertise `haptic` there. Its driver would generate a bounded vibration pulse from the duration and intensity requested by the App and report the supported limits. Current firmware does not advertise or implement haptics. This fork advertises `tone` there on boards with a speaker (see Tones below). The existing `display.set` remains available for legacy visual scenes.

#### Direct LCD and RGB output

The optional `display.output` field in `device.get_info` identifies a physical output as `"lcd"` or `"rgb"`. Apps send an acknowledged `output.set` request on `control_rx` and receive an empty success result on `control_tx`. Each request replaces the last presentation. Firmware retains the latest output across ordinary button and stream events. Pairing, firmware update and power management can take over the physical device. Reset and disconnect clear the requested output.

```json
{"id":21,"method":"output.set","params":{"kind":"lcd","icon":"none","title":"Player 2","text":"Score 15"}}
```

```json
{"id":22,"method":"output.set","params":{"kind":"rgb","rgb":65280}}
```

LCD requests supply a title of up to 31 UTF-8 bytes, text of up to 95 UTF-8 bytes, and a built-in image name (`none`, `ready`, `mic`, `thinking`, or `error`). Empty strings clear the labels. Supported glyphs depend on the board font. RGB accepts an integer from 0 through 16777215 in `0xRRGGBB` channel order. Zero turns the LED off. RGB requests may opt into the local idle low-battery indication with `"low_battery_hint":true`. Desktop voice clients enable it for idle only. The board scales channel brightness to its normal operating range. A mismatched output kind returns `unsupported`; malformed content for the supported kind returns `invalid_params`.

RGB boards advertising `"effects":["breathe"]` in `display` can animate a color locally. Send `"effect":"breathe"` with an integer `period_ms` from 500 through 10000. The period covers a full brighten-and-dim cycle. Each new color starts at its minimum brightness and reaches its peak halfway through the cycle. A subsequent static color (or zero) cancels the animation. The desktop voice workflow uses red during recording and green during finalization, both with a 2000 ms period. Confirmation and completion clear the animation before the App sends the NOP window stop. Errors use steady purple. Direct RGB outputs without the effect use steady colors.

Direct output and NOP ownership are independent. Desktop voice clients map their own workflow to content, disable local capture display feedback on direct-output boards, and close the voice window when sending confirmation, ready, or error output. A game can send scores or colors using the same method without opening a voice stream or a NOP window. Older firmware omits `display.output`; desktop clients use the original `display.set` scenes there. New firmware continues accepting that legacy method.

#### Tones *(fork)*

Boards with a speaker (the StickS3: ES8311 codec and AW8737 amplifier) advertise `"outputs":{"tone":{"names":[...]}}` in `device.get_info` and play a built-in sound on request. The sounds are short recordings embedded in the firmware (`components/sound/clips/`), not synthesised tones. The names are `dictation_started`, `dictation_finished`, `dictation_failed`, `sync_started`, `sync_complete`, `sync_failed`, `wake`, `refusal`, `setting`, `call`, `link` and `transfer_runs`. The firmware plays most of them itself: the dictation sounds around a local recording, `refusal` when the store is full, `wake` when a button wake starts no recording, `setting` when `settings.set` changes a value, `link` when the host connects or goes away, and `sync_started`, `sync_complete`, `sync_failed` and a looping `transfer_runs` around `store.read`; `call` on request, and repeatedly while find my stick is on (`find.set`). `output.set` plays one pass of any of them. Sounds play at the `volume` setting (`call` always at the loudest volume, and the amplifier is opened again when a queued sound needs another volume), queue (up to 8) behind one already playing and can sound during a recording, except that the firmware keeps its own `link` and `setting` sounds and the `transfer_runs` loop out of one.

```json
{"id":23,"method":"output.set","params":{"kind":"tone","name":"sync_complete"}}
```

The reply is an empty success result once the tone is queued. A board without a speaker returns `unsupported`, an unknown name `invalid_params`, a full queue `busy`.

---

### App-controlled NOP window

This optional v2 extension reuses the existing control and stream characteristics.

An authorized App may request a temporary window for responsive downlink. The App owns the timing policy for the connection. Firmware schedules low-priority NOPs when uplink traffic is quiet. The same mechanism works with buttons, audio, IMU and boards without a display.

#### Capability and ownership

Supporting firmware includes this optional top-level field in the result of `device.get_info`. The current SF32 and ESP firmware advertises these limits, in integer milliseconds.

```json
{"nop_window":{"min_interval_ms":100,"max_interval_ms":1000,"max_lease_ms":10000}}
```

After connect or `device.reset`, firmware uses its existing automatic window policy. Reading capabilities has no side effects. A supporting App subscribes to `stream_tx` and, immediately after the usual reset, sends an acknowledged stop (example below). The first successful `link.set_nop_window`, including a stop, clears any automatic window and gives the App exclusive control until disconnect or the next reset. Expiry and subsequent stops leave automatic windows disabled. Thus an old App keeps its existing behavior, and a new App talking to an old board skips the extension if the capability is absent.

#### Control request

The App sends `link.set_nop_window` as an acknowledged request on `control_rx`. The response on `control_tx` is the usual `{"id":12,"result":{}}` with the matching request ID. Successful changes take effect when the device processes the request.

| Operation | Example request | Effect |
| --- | --- | --- |
| Start | `{"id":12,"method":"link.set_nop_window","params":{"interval_ms":300,"lease_ms":5000}}` | Start immediately with an idle interval of 300 ms and a deadline 5 s from now. |
| Renew or change cadence | `{"id":13,"method":"link.set_nop_window","params":{"interval_ms":200,"lease_ms":5000}}` | Replace the interval and deadline on this connection. Repeating the request grants a fresh lease. |
| Stop or opt in with no window | `{"id":14,"method":"link.set_nop_window","params":{"lease_ms":0}}` | Cancel the schedule immediately. Also succeeds when already stopped. |

- For start or renewal, both parameters are required integers. The interval must be within the advertised inclusive range, and the lease must be from 1 through `max_lease_ms`. A stop omits `interval_ms`. Invalid requests return `invalid_params` and preserve the current schedule and ownership.
- Start or renewal requires an active `stream_tx` subscription and no active OTA. Otherwise return `busy`. Stop is valid in either case. Disconnect, reset, loss of subscription, OTA start, or lease expiry cancels the active schedule. Ending OTA or resubscribing does not restart it. Only reset or reconnect restores the legacy policy.
- There is one window per device connection. The App serializes updates in control-channel order and cancels its old renewal timers before stopping or switching workflows. After an RPC timeout it resends the currently desired state. It sends the final display or stream command before the stop if that command needs prompt delivery.

#### Device scheduling

1. On a fresh start, set the first idle deadline one interval after acceptance. Count each successfully queued uplink notification, including a control response, input, audio, IMU or NOP, as activity. Schedule the next opportunity one interval after that activity. On cadence changes, use the new interval relative to the latest activity.
2. At an opportunity, check expiry first using the device's monotonic clock. If still active and no real uplink is due, firmware may queue one existing four-byte NOP on `stream_tx`. Real traffic has priority. Skip missed opportunities under congestion and retry at a later interval without sending catch-up bursts. A stop prevents new NOPs from being queued. An already queued packet may still arrive.
3. Audio and IMU traffic naturally suppresses NOPs while it flows. Starting or stopping a stream, releasing a button, or receiving any `display.set` scene leaves the App's lease intact. The interval is a target for idle uplink opportunities. Actual downlink latency depends on negotiated BLE timing and controller scheduling.

#### App workflows and acceptance checks

- **Voice:** When actual capture begins, queue the 300 ms / 5 s window before the recording display command. This keeps the link responsive for clearing the display even when a short tap ends the audio immediately. Hold-to-talk streams can be armed for a long time before anyone speaks, so use the audio START event in that mode. For immediate capture the App can request the window directly after opening the stream. Renew before expiry while capture or recognition still needs prompt downlink (for example every 3 s). Audio frames suppress NOPs during speech. While a display or window request awaits its RPC reply, keep only the latest unsent display and window settings for that device. Finish any message already in transmission. Send the final display update before stopping the window. If the App dies, the device stops within the last granted lease.
- **Right button and games:** An input-only handler requests no window. If the App expects a follow-up LED or LCD command, it can open a short window while handling the input. During a 50 Hz IMU stream, a 300 ms window should produce no extra NOPs while samples continue to go out.
- **Verification before release:** Exercise old App/new board and new App/old board. With a new pair, confirm an ordinary release after opt-in sends no NOP. Record for longer than one lease, renew, stop speaking and check for the selected idle cadence. Change 300 ms to 200 ms, send an idle display scene and confirm the window continues. Check explicit stop, natural expiry, disconnect/reset, OTA and subscription loss. An invalid renewal must leave the previous deadline in force.

---

### System Events (2 Active + 1 Reserved)

Firmware emits system events on `control_tx` only while connected and authorized.

#### 1. `battery.changed`

Emitted when battery percentage (`0..100`), charging state, or USB power state changes (checked at startup, on USB power changes, after charging settles, and on a 60-second poll). Initial battery state is returned in `device.get_info`.

```json
{
  "event": "battery.changed",
  "seq": 1,
  "timestamp_ms": 60120,
  "data": {
    "percent": 72,
    "charging": false,
    "usb_powered": false
  }
}
```

#### 2. `stream.closed`

Emitted when firmware passively terminates a stream without an explicit `stream.stop` from the app (for example, lease expiration, OTA start, low-battery shutdown, or sensor error).

```json
{
  "event": "stream.closed",
  "seq": 2,
  "timestamp_ms": 95400,
  "data": {
    "stream_id": 3,
    "reason": "lease_expired"
  }
}
```

Standard `reason` values: `"lease_expired"`, `"ota"`, `"low_battery"`, `"error"`. *(fork)* A `store.read` stream can also close with `"recording"`, `"replaced"`, `"reset"`, `"link_lost"` or `"read_error"`.

#### 3. `stream.credit` *(reserved for future `audio_out`)*

Replenishes downlink frame credits as the device drains its playback buffer:

```json
{
  "event": "stream.credit",
  "seq": 3,
  "timestamp_ms": 102000,
  "data": {
    "stream_id": 4,
    "credits": 4
  }
}
```

---

## Connection Lifecycle, Power Management, and Concurrency

### Standard Initialization Handshake

```text
1. BLE connect -> encrypt -> subscribe to control_tx (5102) & stream_tx (5101)
2. App -> FW:  {"id":1, "method":"device.get_info"}
   FW  -> App: {"id":1, "result":{"protocol_version":2, ...}}
   (If legacy 0.4.x detected -> stop here and offer OTA v1 upgrade)
3. App -> FW:  {"id":2, "method":"device.reset"}
   FW  -> App: {"id":2, "result":{}}
4. App -> FW:  {"id":3, "method":"stream.start", "params":{"kind":"input"}}
   FW  -> App: {"id":3, "result":{"stream_id":1, "buttons_mask":0}}
5. App -> FW:  {"id":4, "method":"stream.start", "params":{"kind":"audio_in", ...}}
   FW  -> App: {"id":4, "result":{"stream_id":2}}
6. App -> FW:  {"method":"display.set", "params":{"scene":"idle","text":"Hold to Talk"}}
```

### Runtime Reset & Deep Sleep

- **Non-persistent runtime state**: NVS stores only `device_uuid`, BLE bonds/owner, the `settings.set` values, the stored messages' counter and the `wifi.set` networks. Active streams, display state, and connection parameters are strictly volatile.
- **Disconnect**: Firmware immediately stops all streams, powers off sensors/microphone, and resets display to default idle.
- **Deep sleep**:
  - StickS3 dims the display after 30 seconds of idle time and enters deep sleep on battery after 5 minutes (or 1 minute while disconnected). While USB powered or charging, it stays at the dimmed stage.
  - VoiceStick C3 turns off its status LED while waiting for the host and enters deep sleep after 60 minutes idle on battery (or 1 minute while disconnected).
  - Active leased streams (`imu`), active audio capture, or OTA prevent deep sleep.
  - Waking from deep sleep via the front button boots cleanly, reconnects BLE, and goes through the standard App initialization handshake before any voice or game streams run.
  - With the `local_trigger` setting `toggle`, the click that wakes the device also starts a local recording once it has booted (about 1.5 s later; the start tone marks it), even though the button was released before the firmware could see it. A press still held when the buttons are read is handled as a normal press (`hold` records once it has lasted `CONFIG_VOICE_STICK_HOLD_MS` since the driver saw it, until its release). With `hold` the waking click, which the firmware never sees, only plays the wake sound.
  - **Sync wake (fork)**: while the store holds at least one message, deep sleep also arms a timer (`CONFIG_VOICE_STICK_SYNC_WAKE_INTERVAL_S`, 1 hour). The timer wake keeps the display dark and advertises; with no host connected it sleeps again after `CONFIG_VOICE_STICK_SYNC_WAKE_ADVERTISE_S` (10 s). A connected host gets the normal timeouts, and a running `store.read` holds off sleep. A button press ends the sync wake (display on, normal timeouts). An empty store sleeps until a button or USB wakes it.

### BLE Link Parameters & Power Strategy

VoiceStick follows the same BLE power strategy as modern BLE mice: keep a short connection interval with a large `slave_latency` during normal operation, and only drop `slave_latency` to `0` for sustained downlink bursts (OTA):

- **Normal link (default after connect handshake)**: `interval = 15–30 ms`, `slave_latency = 30`, `supervision_timeout = 6 s` (voice-only boards without high-rate IMU, such as VoiceStick C3, may configure `interval = 45–60 ms`, `slave_latency = 30`, giving an Apple-compliant `~1.86 s` idle wake period).
  - Complies with Apple's Bluetooth Accessory Design Guidelines (`interval_min >= 15 ms`, `slave_latency <= 30`, `interval_max * (latency + 1) <= 2 s`, `timeout <= 6 s`).
  - **Zero extra uplink latency**: Per the BLE Link Layer spec, `slave_latency` only allows the peripheral to skip connection events when it has nothing to transmit. Whenever the user presses a button, captures Opus audio, or streams 50/100 Hz IMU data, the device wakes immediately on the next negotiated event and transmits continuously at full uplink throughput without needing any L2CAP parameter update.
  - **Immediate standby savings**: As soon as the user stops speaking or IMU stops, the radio immediately resumes skipping `slave_latency` events instead of staying awake at `latency = 0` for 30 seconds.
  - *(fork)* The StickS3 build asks for `slave_latency = 0` instead (`CONFIG_VOICE_STICK_BLE_SLAVE_LATENCY` in its board's `sdkconfig.defaults`): a host's request is answered within about 0.3 s instead of up to about 1.5 s at 30, at an unmeasured battery cost. It was first chosen to stop a stall on macOS (a write left unanswered until the host's 30 s ATT timeout ends the link), but that stall happens at 0 too. The interval and timeout are unchanged.
  - **Connect handshake grace window**: When a BLE link first connects, hosts start with `slave_latency = 0`. Firmware waits **3 seconds** after connection before requesting `slave_latency = 30`, allowing the serial initialization RPCs (`device.get_info` → `device.reset` → `stream.start`) to finish in milliseconds.
  - **Automatic fast-downlink window for legacy Apps**: After a button release or stopping `audio_in` capture on boards advertising `display` (LCD screens or RGB status LEDs such as VoiceStick C3), firmware opens a brief **1.5-second** fast-downlink window: every **180 ms**, if no other uplink notification was sent in the past 180 ms, firmware emits a 4-byte `nop` (`0x00`) frame on `stream_tx` so the radio wakes at the next connection event and immediately receives queued host commands (`display.set`, `stream.stop`, etc.) within `~90–180 ms` instead of waiting for the full idle wake period. The window stops immediately upon receiving `display.set` with `scene = "idle"` or `"error"`, or when audio capture / IMU streaming starts. Boards without any display/LED output disable this NOP window completely. On SF32 A0/A1, successful transmission of the audio end frame starts a window capped at 5 seconds. The window stays open through recognition and pending confirmation until the host sends the ready (`idle`) or error scene, streaming resumes, or the timeout expires. Button releases keep their 1.5-second window and do not reset an active voice window.
- **OTA link (bulk downlink)**: `interval = 15–30 ms`, `slave_latency = 0`, `supervision_timeout = 4 s`.
  - Held continuously while **OTA is active** (from `OtaBeginFrame` until reboot, abort, or error), because OTA transfers megabytes of host-to-device downlink data that would otherwise be throttled by `slave_latency`.
  - On OTA abort or error, firmware immediately returns to the normal `slave_latency = 30` link.
- **Display dim decoupled**: Display dimming (30 seconds of inactivity on screen-equipped boards) is managed independently of BLE connection parameters.

### Concurrent Stream TX Priority

All notifications share the underlying BLE controller TX buffer pool. When multiple streams run concurrently (e.g., `input` + `audio_in` + `imu`) under radio congestion, firmware enforces strict priority:

1. `control_tx` (RPC responses & system events) — highest priority, never dropped for stream traffic.
2. `stream_tx` `input` (`0x04`) & `audio_in` (`0x01`) — high priority.
3. `stream_tx` `imu` (`0x03`) — best-effort; stale IMU samples may be dropped if TX buffers run low.

---

## Desktop App Workflows (Policy Ownership)

The desktop app owns all product workflows on top of Protocol v2 primitives:

- **Single-device mode arbitration**: Each connected device operates either as a system voice input device or in game / WebSocket passthrough mode.
- **Voice dictation**:
  - Arms `audio_in` with `button_hold` (Hold-to-Talk) or `button_toggle` (Click-to-Talk) on `primary`.
  - Discards utterances shorter than 0.5 seconds locally (measured from `AudioStreamFrame` `START`..`END` timestamps/frames) without calling ASR.
  - Recognizes `secondary` short-click (`< 3000 ms`) to cancel or restore, and on macOS recognizes a `secondary` double-click (second press within 180 ms of first release, second hold `<= 180 ms`) to toggle translation mode.
- **Pending confirmation & shake-to-cancel**:
  - When entering `pending_confirmation`, the app calls `stream.stop` on `audio_in` (so `primary` confirms/pauses instead of recording), sends the confirmation prompt to LCD outputs or turns the RGB output off, and—if the device advertises `"imu"` with `"accel"`—calls `stream.start({"kind":"imu","format":{"channels":["accel"],"rate_hz":50},"lease_ms":3000})` to run shake detection locally in the app.
  - On confirm, cancel, or timeout, the app stops the `imu` stream, re-arms `audio_in`, and sets `display.set({"scene":"idle",...})`.
- **Swing-to-join & motion games**:
  - For swing-to-join, the app opens 50 Hz 6-axis `imu` streams on candidate devices (keeping `input` open) and runs quiet-grip + sustained-turn detection locally in the app.
  - Once a player's device is bound to a game role, the app stops `audio_in` (unless the game wants voice), upgrades the bound device's `imu` stream to 100 Hz, sets `display.set({"scene":"idle","text":"Racket"})` (or `"Left Hand"` / `"Right Hand"`), and stops all candidate probes.

---

## BLE OTA (v1 — Unchanged)

The firmware uses a custom OTA channel over the same Voice Stick service (`ota_rx` / `ota_tx`). Desktop apps write OTA `begin` and `end` frames with BLE write-with-response, and choose the data write mode from the receiver capabilities. SF32 uses one write-with-response per data frame while it programs flash. Other boards can stream write-without-response when supported. The device sends progress notifications roughly every 32 KB of accepted firmware data.

When OTA begins (`OtaBeginFrame`), firmware immediately closes any active v2 streams (emitting `AudioStreamFrame(END)` if `audio_in` was capturing, followed by `stream.closed` with `reason: "ota"`), rejects new `stream.start` requests with `error.code = "busy"`, and pauses display dimming and deep sleep timers.

The desktop app starts OTA for one connected device at a time. It discovers updates from the latest firmware manifest, downloads the manifest `ota_url`, verifies byte size and SHA-256, then sends the verified app-slot image over BLE. For ESP boards, the browser flasher uses the manifest `merged_url` instead because USB flashing writes a merged image at offset `0x0`.

On SF32, the loader installs the verified image from slot B into slot A after reboot. See the [SF32 flash layout and USB recovery procedure](../firmware/sf32/README.md).

The ESP32 8 MB flash layout uses two 3 MB OTA app slots and keeps the remaining flash as a reserved SPIFFS data partition:

| Name | Offset | Size |
| --- | ---: | ---: |
| `ota_0` | `0x10000` | 3 MB |
| `ota_1` | `0x310000` | 3 MB |
| `storage` | `0x610000` | 1984 KB |

All multibyte fields are little-endian.

```text
struct OtaBeginFrame {
  uint8_t  version;       // 1
  uint8_t  type;          // 0x20 begin
  uint16_t header_len;    // 12
  uint32_t image_size;
  uint32_t transfer_id;
}

struct OtaDataFrame {
  uint8_t  version;       // 1
  uint8_t  type;          // 0x21 data
  uint16_t header_len;    // 12
  uint32_t transfer_id;
  uint32_t offset;
  uint8_t  payload[];
}

struct OtaEndFrame {
  uint8_t  version;       // 1
  uint8_t  type;          // 0x22 end
  uint16_t header_len;    // 12
  uint32_t transfer_id;
  uint32_t image_size;
}

struct OtaAbortFrame {
  uint8_t  version;       // 1
  uint8_t  type;          // 0x23 abort
  uint16_t header_len;    // 8
  uint32_t transfer_id;
}
```

`ota_tx` sends a state frame:

```text
struct OtaStateFrame {
  uint8_t  version;       // 1
  uint8_t  type;          // 0x30 OTA state
  uint16_t payload_len;
  uint8_t  json[payload_len];
}
```

OTA state events include:

```json
{"event":"ready","transfer_id":1,"size":1385760,"partition":"ota_1"}
{"event":"progress","transfer_id":1,"written":32768,"size":1385760}
{"event":"done","transfer_id":1,"reboot_ms":500}
{"event":"error","code":"bad_offset","esp_err":258}
{"event":"aborted"}
```

On the device display, OTA switches the UI to `Updating` with percentage while writing, then `Rebooting` after selecting the new boot partition. After a successful transfer, firmware waits about 500 ms after sending `done` and calls `esp_restart()`. Sending `OtaAbortFrame` aborts the transfer and keeps booting the current firmware.

---

## ASR Transport

The desktop app can connect either directly to Volcengine or to VoiceStick Cloud. Both providers use the same WebSocket binary framing in the client, so request, audio, response, and error handling are shared. For OpenAI Realtime, the app decodes incoming Opus packets to 24 kHz mono PCM16; for VoiceStick Cloud and Volcengine, it wraps them into Ogg Opus.

Volcengine endpoint:

```text
wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async
```

VoiceStick Cloud default endpoint:

```text
wss://api.xiaozhi.me/voicestick/asr/
```

The first request payload currently sent by the desktop app is:

```json
{
  "user": {"uid": "voice-stick-local"},
  "audio": {
    "format": "ogg",
    "codec": "opus",
    "rate": 16000,
    "bits": 16,
    "channel": 1
  },
  "request": {
    "model_name": "bigmodel",
    "enable_nonstream": true,
    "show_utterances": false,
    "enable_ddc": true
  }
}
```

The desktop app buffers Ogg chunks until the recording reaches 0.5 seconds, then starts ASR and flushes the buffered chunks. On `AudioStreamFrame(END)`, it sends the final Ogg chunk with the WebSocket last-packet flag and waits for the final response.

VoiceStick Cloud business errors use the same error frame shape as Volcengine: message type `0x0f`, a four-byte big-endian error code, a four-byte big-endian message size, and a UTF-8 message. For quota or billing errors, the message is JSON so the desktop app can surface an upgrade action:

```json
{
  "error": "quota_exceeded",
  "message": "Daily free quota has been used up.",
  "upgrade_url": "https://voicestick.app/account/billing"
}
```

See `docs/volcengine-asr.md` for the trimmed Volcengine API notes used by the desktop app.

---

## Open Local WebSocket Motion Bridge

The desktop app owns all BLE connections and exposes an open loopback-only WebSocket bridge (`ws://127.0.0.1:47892`) so web games (including the official Games lobby at `https://78.github.io/voicestick-games/` and third-party websites in Chromium-based browsers) can use 6-axis `imu` and `input` streams without URL tokens:

- **Authorization & security boundary**:
  - No URL token is required; the host validates the browser-supplied HTTP `Origin` header (`scheme://host[:port]`).
  - Loopback origins (`127.0.0.1`, `localhost`) are trusted automatically for local development.
  - First-time external origins receive `{"type":"auth_required","origin":"..."}` while the desktop app shows a single modal prompt (**Allow Always** / **Allow Once** / **Deny**). While a prompt is open, concurrent unauthorized requests are rejected without stacking duplicate prompts. Users can revoke authorized origins anytime in Settings.
  - Only 6-axis `imu` samples, `button` edges, and `identify` events are exposed; microphone audio, OTA, and pairing/settings are never exposed over WebSocket.
- **Passive observation vs. game claim**:
  - Upon authorization, the host sends `{"type":"welcome","protocol":1,"sampleRateHz":100,...}` followed by periodic `{"type":"roster","roster":{...}}` updates listing connected 6-axis-capable devices (gated by `device.get_info` capabilities).
  - Merely connecting to the bridge (for example, while browsing the Games lobby) **does not claim any device**; all devices remain active for voice dictation until a game requests roles.
- **Role assignment & swing-to-join**:
  - A game claims 1 or 2 devices by sending a JSON `InputRequest`: `{"roles":["racket"],"swingToJoin":true}` (single-hand games like Tennis/Bowling) or `{"roles":["leftHand","rightHand"],"swingToJoin":true}` (two-hand games like Boxing/Dance), or explicit `{"roles":[...],"assignments":{"racket":"<uuid>"}}`.
  - When `"swingToJoin":true` is requested, the host opens 50 Hz 6-axis `imu` streams (3 s leases renewed every 0.8 s) on non-busy candidates, detects quiet-grip + sustained-turn swings, settles ambiguity after 350 ms, and sequentially binds left/right roles for two-hand games.
  - Bound devices switch to 100 Hz 6-axis `imu` streaming, pause `audio_in`, and display their role label (`Racket`, `Left Hand`, `Right Hand`) via `display.set`.
  - Sending `{"action":"release"}` or closing the WebSocket immediately stops `imu` streaming and restores voice dictation.
- **Data frames**:
  - **Binary IMU sample (36 bytes)**: 20-byte normalized 6-axis motion sample (`01 11`, `uint16 seq`, `uint32 timestamp_ms`, 6 × `int16` accel/gyro) followed by the source device's 16-byte RFC UUID.
  - **Button events (JSON text)**: `{"type":"button","deviceId":"...","button":"primary"|"secondary","action":"down"|"up","timestamp_ms":...}` forwarded for bound devices so games can support full remote menu navigation and in-game controls.
  - **Identify event (JSON text)**: `{"type":"identify","deviceId":"..."}` emitted on short `secondary` clicks (`< 3000 ms`) while a game is bound.
