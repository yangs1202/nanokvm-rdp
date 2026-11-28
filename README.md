# NanoKVM RDP Gateway

[![Language: C](https://img.shields.io/badge/language-C11-00599C?logo=c&logoColor=white)](https://en.wikipedia.org/wiki/C11_(C_standard_revision))
[![Build system: CMake](https://img.shields.io/badge/build-CMake-064F8C?logo=cmake&logoColor=white)](https://cmake.org/)
[![Protocol: RDP](https://img.shields.io/badge/protocol-RDP-0078D4)](https://learn.microsoft.com/windows-server/remote/remote-desktop-services/clients/remote-desktop-protocol)
[![Video: H.264 over RTP](https://img.shields.io/badge/video-H.264%20over%20RTP-5C2D91)](https://datatracker.ietf.org/doc/html/rfc6184)

> A single-client remote desktop gateway for NanoKVM devices.

**Tags:** `nanokvm` · `rdp` · `remote-desktop` · `h264` · `rtp` · `udp` · `hid` · `ffmpeg` · `freerdp` · `c11` · `cmake`

`nanokvm-rdp` separates capture and RDP serving into two processes:

- **`nanokvm-agent`** runs on the NanoKVM device. It reads H.264 Annex-B frames from `libkvm.so`, packetizes them as RTP/H.264, and forwards RDP input as USB HID reports.
- **`nanokvm-rdp-gateway`** runs on a separate host. It receives the stream, decodes it with FFmpeg, and serves the resulting desktop through an RDP listener backed by FreeRDP.

The project supports one NanoKVM device and one connected RDP client at a time. When a new client completes RDP negotiation, the gateway disconnects the previous client and releases its held keys and mouse buttons before handing control to the new session.

## Architecture

```text
RDP client
    │ TCP 3389 (TLS)
    ▼
nanokvm-rdp-gateway ───── TCP 3390 control ─────▶ nanokvm-agent
    │                                                    │
    │ ◀──────── UDP 5004 RTP/H.264 ──────────────────────┘
    ▼
RDP bitmap updates                                  NanoKVM capture + USB HID
```

## Transport and recovery

| Channel | Direction | Default port | Purpose |
| --- | --- | ---: | --- |
| RDP | Client → gateway | TCP `3389` | TLS-protected RDP session |
| Control | Agent → gateway | TCP `3390` | Input, stream state, heartbeat, and statistics |
| Video | Agent → gateway | UDP `5004` | RTP payload type 96 carrying H.264 |

The video sender uses a 1200-byte default MTU and supports both single-NAL packets and FU-A fragmentation. If the gateway detects an RTP sequence gap, it sends `IDR_REQUEST`; the agent drops P-frames until the next IDR frame.

The binary control protocol includes `HELLO`, `START_STREAM`, `STOP_STREAM`, `IDR_REQUEST`, `KEY`, `POINTER_ABS`, `POINTER_REL`, `WHEEL`, `RELEASE_ALL`, `PING`, `PONG`, `STATS`, and `ERROR`. The agent releases active HID state when the control connection ends, a stream stops, or the process exits.

## Prerequisites

- CMake 3.24 or later
- A C11 compiler and POSIX threads
- A FreeRDP source tree when building the gateway
- FFmpeg development libraries (`libavcodec`, `libavutil`, `libswscale`) and pkg-config for gateway builds; corresponding runtime libraries on the gateway
- NanoKVM runtime libraries, including `libkvm.so`, available to the agent at runtime

## Build and test

Run local unit tests without building the device agent or gateway:

```sh
cmake -S . -B build/unit -G 'Unix Makefiles' \
  -DNANOKVM_RDP_BUILD_SERVER=OFF \
  -DNANOKVM_RDP_BUILD_AGENT=OFF
cmake --build build/unit --parallel 4
ctest --test-dir build/unit --output-on-failure
```

To also check live FFmpeg output buffering, configure with
`-DNANOKVM_RDP_TEST_FFMPEG=ON` (requires `ffmpeg` with `libx264` on `PATH`).
This test checks that each complete H.264 frame, including P-frames, is decoded
without waiting for the next frame. The gateway passes RTP access units directly
to libavcodec and converts them to BGRA with libswscale, avoiding subprocess pipes,
byte-stream parser lookahead, and rawvideo output encoder buffering.

The gateway retains only the newest decoded frame while waiting to send. All
H.264 reference frames are decoded, but only frames selected for RDP output are
converted to BGRA. The conversion buffer is reused; black padding is initialized
when geometry changes. Container builds use Release optimization and run the tests
before producing the runtime image.

Progressive output starts at a 40 ms interval and adapts between 16 and 100 ms.
Eight consecutive ACKs within 60 ms without a reported client backlog reduce the interval
by 2 ms. ACKs over 120 ms, queues over 256 KiB, or local work exceeding the interval
increase it by 8 ms (at most once per 100 ms). The three-frame in-flight limit stays
in place. Explicit ACK suspension resets stale congestion history to 20 ms, following
the protocol indication that the client can decode faster than delivery. Slow
local sends still increase that interval; eight successful sends costing at most
half the interval reduce it by 2 ms toward 20 ms even without further ACKs.
Clients that have not yet provided feedback start at 40 ms. `STATS` includes
`converted` and `interval_ms`; `decode_ms` measures decode to raw-frame availability,
and `rdp_send_ms` now includes BGRA conversion and RDP encoding/submission. Neither
metric measures end-to-end display latency.

Build only the NanoKVM agent:

```sh
cmake -S . -B build/agent -G 'Unix Makefiles' \
  -DNANOKVM_RDP_BUILD_SERVER=OFF \
  -DNANOKVM_RDP_BUILD_TESTS=OFF
cmake --build build/agent --target nanokvm-agent --parallel 4
```

Build the gateway. `NANOKVM_RDP_FREERDP_DIR` must point to a FreeRDP source tree; it is deliberately not hard-coded in this repository.

```sh
cmake -S . -B build/gateway -G 'Unix Makefiles' \
  -DNANOKVM_RDP_FREERDP_DIR=/path/to/FreeRDP
cmake --build build/gateway --target nanokvm-rdp-gateway --parallel 4
```

For a cross-compiled gateway, also set `-DNANOKVM_RDP_OPENSSL_ROOT=/path/to/openssl-prefix` when needed by the toolchain.

## Run

Start the gateway with its defaults:

```sh
./build/gateway/nanokvm-rdp-gateway
```

Useful gateway options:

```text
-listen host:port  -cert file  -key file
-width n           -height n  -bitrate n
-control-port n    -video-port n
-http-port n       -jpeg-quality n
-direct-gfx
-swap-alt-command
```

HTTP snapshot API listens on `-http-port` (default `8080`) without an RDP client. `GET /snapshot.jpg` returns the newest JPEG. `GET /api/status` reports frame size. `POST /api/mouse` takes source-pixel `x`/`y` from that JPEG and maps them onto the configured desktop. `POST /api/key`, `POST /api/text`, `POST /api/wheel`, and `POST /api/release` send HID input through the same control channel as RDP. `GET /` is a small viewer. JPEG quality is FFmpeg's 2-31 scale, where lower is better; the default is 8.

The gateway advertises Korean keyboard layout `0x00000412` and forwards physical scan codes.
Keyboard scan codes, including Control+Space, Right Alt, Right GUI, and Caps Lock, are forwarded as their real HID keys. The agent does not synthesize a language toggle. Unsent HID reports are retried in order when USB becomes writable, including the final key/button release when no further input arrives. See [input reliability](docs/input-reliability.md) for recovery behavior and diagnostics.
Pass `-swap-alt-command` to exchange Alt and Command: Left/Right Alt become Left/Right Command, and Left/Right Command become Left/Right Alt.
The relative mouse carries the left, right, and middle buttons and vertical wheel; the absolute mouse carries position and extra buttons. Both endpoints share an ordered queue so clicks cannot overtake position changes. Horizontal wheel events require the absolute report AC Pan byte.

Start the agent by supplying the gateway hostname or IPv4 address:

While running, the gateway sends one unit of relative HID mouse motion every ten seconds over the agent control connection to keep the connected computer awake, including when no RDP client is connected. Motion alternates left and right and is deferred while the RDP client holds a mouse button or modifier. The visible distance depends on the host's pointer settings and may differ from one screen pixel. The agent also retains a five-minute local fallback for periods without a gateway connection.

```sh
./build/agent/nanokvm-agent -gateway nanokvm-gw.yangs.sh \
  -control-port 3390 -video-port 5004 \
  -width 1920 -height 1080 -bitrate 4000
```

The agent and its service script default to 4000 kbps to reduce encoded frame size and IDR burst pressure. This may reduce image quality during motion; the actual IDR size depends on the encoder and scene. GOP and capture cadence are unchanged. `IDR_REQUEST` waits for the next encoder-generated IDR; it does not force an immediate keyframe. The gateway's default render size is 1920×1080 and its bitrate option defaults to 3000, but AVC420 passthrough uses the agent's bitrate setting. Use the same control and video port values on both sides.

## Deployment

Deployment scripts are provided in [`deploy/`](deploy/):

- [`S100nanokvm-agent`](deploy/S100nanokvm-agent) installs and manages the NanoKVM agent.
- [`S100nanokvm-rdp`](deploy/S100nanokvm-rdp) manages the legacy on-device RDP service.

Before starting the agent, update `GATEWAY`, `CONTROL_PORT`, `VIDEO_PORT`, `WIDTH`, `HEIGHT`, and `BITRATE` in `deploy/S100nanokvm-agent` for the target environment. Permit outbound traffic from NanoKVM to the gateway on TCP `3390` and UDP `5004`, and permit RDP clients to reach gateway TCP `3389`. The HTTP snapshot API listens on TCP `8080`.

Do not run this agent simultaneously with the device's existing FoldVNC or stock KVM service: they share the NanoKVM capture path. The agent deployment script stops those services before starting the agent.

## Project layout

```text
src/       Gateway, agent, RTP/H.264, HID, and protocol implementation
tests/     Local unit and RTP loopback tests
deploy/    NanoKVM init scripts
cmake/     Toolchain configuration
tools/     Video decoder probes
```

## Security notes

- The RDP listener uses TLS. Provide a certificate and private key with `-cert` and `-key` in production.
- Network exposure is intentionally small but not authenticated by this repository's control protocol. Keep the control and video ports on a trusted network segment.
- This project is intended for controlled environments where the NanoKVM device and gateway are operated together.
