# Core integration

The SDK separates protocol handling from the board and transport.

The [Waveshare](../examples/waveshare), [M5Stack CoreS3 LITE](../examples/m5stack),
and [Sonatino](../examples/sonatino) examples use these same components with
different board drivers. A new board should supply audio callbacks and
networking without modifying transport code.
The ESP-IDF peer component supplies its own privately named SCTP sleep shim;
it does not depend on a launcher's POSIX compatibility library.

## Portable C library

Add `components/live` as an ESP-IDF component, or compile `live.c` with cJSON in
your own build. [`live.h`](../components/live/include/live.h) is usable from C
and C++. It does not initialize networking, capture audio, or retain an API key.

The application's transport performs this sequence:

1. Create a `live_session_t` with model settings and `send` / `on_event` callbacks.
2. Gather an SDP offer that includes audio and a reliable data channel.
3. Call `live_session_offer` to produce the session-creation JSON body.
4. POST it over authenticated HTTPS to `/v1/live/sessions`.
5. Pass the HTTP status/body to `live_session_answer` and apply the returned SDP
   answer to your peer connection.
6. Feed each complete data-channel JSON message to `live_session_receive`.
7. Wait for `session.started` before sending mute or close commands.
8. On shutdown, send `live_session_close` and continue processing events until
   `session.closed` or a bounded timeout. Then tear down the transport.

Do not send `session.start` on the WebRTC data channel. The HTTP creation call
already initializes the session. The public
[WebRTC guide](https://developers.openai.com/api/docs/guides/voice-webrtc?api=live)
describes the API exchange.

`send` must copy or consume its payload before returning; zero means accepted
locally, not acknowledged by the server. Configuration strings are copied.
Callback payloads are borrowed only during the callback. Copy data before
queueing it, and serialize all core calls on one task. Callbacks may use getters
but must queue mutations until they return.

Unknown events and nested Responses events are forwarded unchanged. The core
does not interpret backend text as spoken transcript text. Use the input/output
transcript events for captions.

### Speech wake and standby

Set `live_config_t.wake_on_speech` to send `session.wake_policy.type: speech`.
Optionally set `idle_timeout_s` to 5–60 seconds to return to standby after
inactivity. Leave both fields zero to start inference immediately. Keep the
audio track sending while in standby so that speech can wake the session.

`LIVE_ACTIVE` means the session is open. `live_session_in_standby()` tracks
inference readiness within that state. It starts true for speech wake and
updates on `session.resumed` and `session.paused`. The first transcript can
also indicate readiness before the server's first pause. Feed both events to the
core if you filter data-channel traffic. Mute and close work in standby.
Send commentary once inference is awake. The ESP32 adapter exposes the
same readiness as `live_esp32_status_t.standby` and keeps the same local
session and audio queues across wake cycles.

For GPT-6.2 Responses model IDs, the core serializes `responses_instructions`
as a developer message at the start of `session.input`. Other backend model
IDs continue to use `session.delegation.responses.instructions`.

## ESP-IDF adapter

Add `components/live`, `components/live_esp32`, and `components/live_peer`
to your ESP-IDF project. `live_peer` builds the portable `packages/peer` library
and pinned source dependencies prepared by `tools/prepare_peer.py`. Include
the prepared Mbed TLS component as well; it retains ESP-IDF's hardware and
certificate-bundle integration with the pinned 3.6.8 source. The adapter's manifest
resolves its audio codec dependency. The Waveshare preparation script is a
complete example of wiring these components into an application.

The [Mosaico example](../examples/mosaico/README.md) uses a separately pinned
IDF 6.2 preview for ESP32-S31, an isolated Mbed TLS 4.1.2/PSA component,
managed cJSON, and `esp_audio_codec` 2.6.2. Its preparation tool applies the same
X.509 fix and the matching ESP-IDF hardware port without modifying the IDF checkout. Existing S3 examples
retain their IDF 5.5.6, Mbed TLS 3.6.8 and codec 2.4.1 pins.

Initialize [`live_esp32.h`](../components/live_esp32/include/live_esp32.h) once
with an application-owned configuration that remains alive for the process:

```c
live_esp32_config_t config = {
    .api_key = device_api_key,
    .model = "gpt-live-1.2",
    .responses_model = "gpt-6-luna",
    .audio_open = board_audio_open,
    .audio_close = board_audio_close,
    .read = board_read_microphone,
    .write = board_write_speaker,
    .responses_service_tier = "priority",
    .responses_web_search = true,
};
// Keep config strings and context alive; callbacks are application supplied.
ESP_ERROR_CHECK(live_esp32_init(&config));
// Connect Wi-Fi and obtain an IP address before starting.
ESP_ERROR_CHECK(live_esp32_start());
```

Audio callbacks exchange 24 kHz signed 16-bit mono PCM and must return within
one second, including during shutdown. Capture and playback run on separate
tasks, exchanging bounded queues with the controller, which owns every peer/core
call and sends queued microphone packets. No separate sender calls the transport.
The adapter is a process-lifetime
singleton; `start`, `stop`, and `mute` are nonblocking GUI-safe operations.

Playback primes a bounded PCM reserve using actual decoded sample counts,
then lets the speaker's blocking writes pace playback. Set `playout_buffer_ms`
to 20–300 ms or leave it zero for 120 ms. Priming ends when the reserve
fills or that time elapses from the first decoded packet. This bounds the
wait for short final packets. The fixed PCM allocation in PSRAM covers up to
300 ms plus one 120 ms Opus packet at 24 kHz mono (about 19.7 KiB). Increasing
the target adds playback latency without changing that allocation.

An optional `output_starvations` callback reports a nonblocking, monotonic
`uint32_t` hardware starvation counter; wrap is supported. After a starvation,
the next audio primes a new reserve. Without this callback, a write gap over
the configured target triggers re-priming. Counters can include intentional
silence and do not by themselves establish an audible glitch. Call
`live_esp32_playout_buffer(false)` before starting a session to disable priming
for comparisons; the default is enabled. This setting is captured at playback
startup and does not change an active call.

On transmit, the controller can retry a microphone packet rejected by a
temporarily full local UDP queue. It keeps polling for incoming media and
control while waiting. `send_recovered` counts successful retries and
`send_errors` counts frames that ultimately failed. This cannot recover a
packet lost after the socket accepted it.

## Connection preparation

For faster first-tap startup, opt into background TLS preconnection with
`live_esp32_preconnect(true)` while the voice interface is open. Notify the SDK
of each acquired/changed IP with `live_esp32_network_changed(true)` and each
disconnect/lost IP with `live_esp32_network_changed(false)`. These calls are
nonblocking and can precede initialization. Call `live_esp32_preconnect(false)`
when leaving the interface. The component enables ESP-IDF's custom HTTP
transport support through Kconfig.

With the default configuration, preconnection opens one verified TLS socket, without sending HTTP, credentials,
or microphone audio. Start consumes it or completes the pending handshake;
if unavailable, Start connects normally. A cached socket is invalidated on
network changes, peer closure, or after 10 seconds. Failed warmups back off for
five seconds. Cleanup runs on the controller task; DNS/TCP setup can take up to
the underlying network timeout before a queued cancellation is processed.
HTTP/TLS resources are released before audio starts. No session-creation POST
is retried after its body begins sending.

`preconnect_ready` and `preconnect_pending` describe idle preparation;
`https_preconnected` records whether the latest session used it. An immediately
tapped Start may still wait for TLS. All startup checkpoints include that wait.

The adapter includes TLS certificate verification and disables redirects while
using the API key. The example enables Responses delegation and web search;
see the [public delegation guide](https://developers.openai.com/api/docs/guides/live-delegation).

### Instant Connect

Set `instant_connect = true` before initialization and enable
`live_esp32_preconnect(true)` to prepare a single-use connection. This sends
the session configuration and SDP over authenticated HTTPS while idle.
Preparation holds a peer, its private DTLS identity and the answer in RAM.
It sends no ICE traffic, microphone audio or camera frames. Start applies
the answer to that same peer and begins ICE. If preparation is missing or
unsuccessful, Start uses ordinary session creation. There is no automatic
second call after activation, even if the backend rejects the configuration.

`instant_ready` indicates a prepared ticket and `instant_used` records whether
Start activated it. The SDK discards unused tickets on network changes,
when preparation is disabled, within 30 seconds of server expiry, or after
one hour. Failed preparations back off for one minute. A connection ID is
distinct from the session ID. Wait for `session.started` to confirm model
access and obtain the actual session ID. Speech wake and idle timeout work
independently of the choice of signaling endpoint.

Portable C callers send the body from `live_session_offer` to
`POST /v1/live/connections` and parse the 201 response with
`live_connection_answer`. Keep the original peer, protect the answer like a
credential and never reuse an activated ticket. The optional ESP32
`exchange_sdp` callback can instead transport offers and answers through
your own authenticated backend. Do not trust unauthenticated SDP because it
determines the remote DTLS identity.

## Camera input

A null `capture_video` leaves the SDP audio and data only. To opt in, supply
an encoder callback like [StackChan's](../examples/stackchan/main/Video.cpp).
It produces a self-contained Annex B H.264 access unit (SPS, PPS and IDR)
of at most 64 KiB. The adapter requests up to one frame per second while
awake, serializing camera and tool callbacks on a low-priority task. The
callback may return `ESP_OK` with a zero length to skip an unchanged image.
These samples increment `video_frames_skipped` separately from errors.
StackChan limits these skips with a periodic refresh. Applications with a
persistent encoder can release it in `video_close`, which runs on the same
worker after an in-flight capture. The adapter drops stale results across
mute, standby, Stop and reconnect. One packet per peer poll keeps large
frames from monopolizing the audio loop. `video_frames_sent` counts
completed local sends and does not imply server acknowledgment. Explicit `capture_photo` tools remain independent of the
live video track. Both video and Instant Connect are optional.

## Status, captions, and usage

`live_esp32_status` returns a synchronized status snapshot. Startup checkpoints
record elapsed milliseconds from Start through HTTPS, WebRTC setup, and first
audio. `live_esp32_transcripts` returns eight bounded transcript blocks with
separate user/assistant roles. Same-speaker fragments within 1.5 seconds extend
the same block, preserving UTF-8 boundaries. This grouping is a UI heuristic,
not a server-defined conversational turn.
Each block has a stable `id` within the snapshot's `generation`. Clearing the
transcript increments the generation, so displays can distinguish new-session
text from incremental updates even when timestamps and lengths repeat. The
Waveshare example uses these cursors to avoid replaying text after page breaks
or ring-buffer rollover.

Usage is retained until the next session or audio diagnostic; reboot clears it.
Cumulative `session.usage.updated.usage.seconds` replaces the prior snapshot.
A valid `session.closed.usage.seconds` is authoritative. Without it, retain the
last report and label it incomplete. Never sum duration snapshots or treat
context-window pressure as token billing.

Backend counters sum valid usage from distinct terminal Responses events,
deduplicated by response ID. They retain input, output, total, and cached-input
counts. Tracking is bounded to 128 response IDs; exceeding that limit or missing
terminal usage marks totals as partial. No reported usage means unavailable,
not zero. Model names start from configuration and update from server events.

## Resource and lifecycle limits

| Item | SDK limit |
| --- | --- |
| Incoming JSON | 16 KiB, 32 nesting levels |
| SDP | 8 KiB |
| Session ID and event type | 127 bytes |
| Instructions | 4,096 bytes |
| Responses client function tools | 16 tools in 8,192 bytes of JSON |
| Transcript history | Eight blocks of 255 text bytes |
| Deduplicated backend responses | 128 per session |

These are SDK limits, not API limits. Larger valid API events can exceed them.
Upstream allows eight client function tools in 4,096 bytes; this fork raises
that to `LIVE_MAX_FUNCTION_TOOLS` (16) and `LIVE_MAX_FUNCTION_TOOLS_BYTES`
(8,192) in `live.h`, for an application with ten tools in about 5 KB. The
hosted `web_search` tool is not counted. The whole session request, with the
SDP, the instructions and the tools, must still fit `LIVE_MAX_JSON_BYTES`.
The server repeats the session with its tools in events such as
`session.started` and `session.closed`, and a cJSON tree takes several times
the length of the JSON. This fork's core parses an incoming event without the
value of any `"tools"` array or object, which becomes `[]` or `{}`; the event
callback still receives the event as it came. The size, nesting and NUL
limits above are checked on the whole event first, so the dropped values are
held to them too. Applications that parse such events themselves can use
`live_json_without_tools` in the same way, after the same checks. The core
also frees its tree of the session configuration once the offer is made, lends
it to the request instead of copying it, and prints the request straight into
the caller's buffer.
Raw or decoded NUL bytes and ambiguous lifecycle fields are rejected. JSON
parsing allocates on the control path; the audio path uses bounded buffers.

`live_session_finalized` is true only after `session.closed`. A transport close
without that event is not successful finalization. The adapter allows 20 seconds
for graceful close before local teardown. Destroy closed core handles and create
new ones for subsequent sessions.
