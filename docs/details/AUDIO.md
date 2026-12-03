# OpenChime — Audio

How a voice call's audio works: the media path, the client audio engine, and
acoustic echo cancellation. The feature — Calls home, invitations, ending,
missed calls — and the end-to-end encryption are [CALLS.md](./CALLS.md). This is
cross-referenced from [ARCHITECTURE.md](../ARCHITECTURE.md) (ARCH-18, ARCH-28, ARCH-31, ARCH-73,
ARCH-113), [REQUIREMENTS.md](../REQUIREMENTS.md) (§6.2, REQ-150–152, REQ-301–306), [PROTOCOL.md](./PROTOCOL.md) (§5.17),
and [CLIENT.md](./CLIENT.md).

**This document is audio only.** **Screenshare is [CALLS.md](./CALLS.md) §6**
(REQ-161, ARCH-86/87) — it rides this same call, relay, and UDP path, and
builds on the media transport, jitter buffer and device layer of §§2–4, and so
do the cameras ([CALLS.md](./CALLS.md) §7, REQ-160).

**Two halves.** The daemon's signaling, its ephemeral call state and
the UDP relay, which runs in the daemon's event loop (`libs/openchimed/src/ocd/relay.c`); the client's signaling and keys
in the core (`libs/ocapp/src/oca/callsig.c`, on the network thread); and the media
engine (`libs/occall/src/occ/`): capture through the echo canceller and speexdsp's
preprocessor, Opus, SFrame, the relay socket, a jitter buffer and decoder per
sender, and the mixer. The Win32 client and the web client carry it (the browser, with no UDP, over its connection; §4); the TUI lists calls and shows their pages, but has no audio (§8).

---

## 1. The model: a call and its participants

A call is an object of its own (ARCH-73, [CALLS.md](./CALLS.md) §1), with a live roster of up
to ten participants (`OCD_CALL_MAX`). Only its invitees may join it; it lasts
while one participant remains, or until its starter ends it; a dropped
participant rejoins with a fresh `CALL_JOIN`.

**A two-person call is the small case, not a separate feature.** A call with
two participants runs over exactly the same code path as one with ten. There is
no pairwise call model anywhere in the system, and none should be added.

### 1.1 The server is an SFU — it never mixes

ARCH-18/73 forbid the server from decoding Opus, so the relay **forwards
opaque payloads** rather than mixing them. The media framing makes this visible
(`libs/openchimed/src/ocd/audio.h`):

```
client → relay :  token ‖ seq(u16 BE) ‖ stream(u8) ‖ payload
relay  → client :  sender_user_id(u64 BE) ‖ seq(u16 BE) ‖ stream(u8) ‖ payload
```

`stream` is audio, a share or a camera: the one thing about a packet the relay
reads, so it sends a camera only to those who take it ([CALLS.md](./CALLS.md) §5.4, §7).

The payload is an SFrame ciphertext ([CALLS.md](./CALLS.md) §5.4) — a typed plaintext: the
Opus frame and its frame number, a mute state, or a shared screen's fragments and
its viewers' requests ([CALLS.md](./CALLS.md) §6.5), encrypted under the sender's key for the
epoch — or empty, a keep-alive. The relay sees neither the audio nor who is
speaking.

Every packet a client receives is tagged with **who sent it**. In a five-person
call a client receives up to four independent streams.

This single decision drives most of the client design below: **the client
decodes N streams and mixes them itself.** Opus decoders are stateful per
stream, so N participants means N decoder instances and N jitter buffers. That
is the largest piece of work in this document, and it is a consequence of a
server decision already made and shipped — not something to relitigate here.

It also has one convenient effect: the client mixes down to **one** playback
stream, and that mix is exactly the far-end reference the echo canceller needs
(§6). Mixing before cancellation means one reference signal, not N.

### 1.2 What the client does not have to build

Already done, server-side: the SFU relay, roster maintenance and fan-out,
per-join tokens, authorization against the call's invitees ([CALLS.md](./CALLS.md) §1), participant
drop on TCP disconnect, and the media-side silence timeout. NAT traversal also
falls out of the existing design — the client sends an initial packet (empty
payload allowed) so the relay learns its UDP source address, which creates the
outbound mapping. An empty payload — a keepalive — is answered to its sender
alone, so a client knows the relay can hear it.

**The recording gate** ([CALLS.md](./CALLS.md) §8.4) is the engine's, beside mute: a device
that comes into a call whose roster has the Recorder treats its microphone as
muted and holds its camera until the frontend says the user acknowledged "This
call is being recorded." (`occ_call_engine_ack_recording`); it lifts by itself if
the recording stops. A device already in the call when recording starts is not
held. The Recorder is, to the engine, one more peer its key is sealed to.

---

## 2. Pipeline shape

```
          ┌──────────────── network (UDP, to/from relay) ──────────────────┐
          │                                                               │
   ┌──────┴──────┐                                                 ┌──────┴──────┐
   │ Opus encode │ ← AEC-cleaned capture                mixed PCM →│ Opus decode │ × N
   └──────┬──────┘                                                 └──────┬──────┘
          │                                                               │
   ┌──────┴───────────────────────────────────────────────────────────────┴──────┐
   │  audio engine (capture + playback devices, aligned by the reference)        │
   │     capture ──→ [ AEC ] ──→ [ NS/AGC ] ──→ gate ──→ encode ──→ SFrame       │
   │     playback ←── mixer ←── jitter buffers ←── decode                        │
   │                     └────────────────────────→ AEC far-end reference        │
   └─────────────────────────────────────────────────────────────────────────────┘
```

**16 kHz mono, 20 ms frames (320 samples).** Opus encodes wideband natively at
16 kHz; the AEC's adaptive filter costs roughly a third of what it would at
48 kHz and converges faster; and 20 ms is the standard voice frame. The tradeoff
is wideband rather than fullband audio — clearly better than a phone call,
short of music-grade. For a work huddle that is the right trade, and it is the
single cheapest lever on echo-canceller cost.

Capture and playback are opened as **two devices**, and aligned through the
playback reference: the device layer records every frame a playback device hands
out against the media clock, and the canceller takes from it the frames played at
the instant a capture frame was taken (§3.3, `ocv_audio_reference`). A device's
own **duplex mode** — both directions in one callback — would give that
alignment by construction, which is why it is worth understanding what it does
and does not buy.

**Duplex gives one callback, not necessarily one clock.** That distinction
matters and is easy to get wrong. On most platforms capture and playback are
*separate objects* even for a single piece of hardware: PulseAudio and PipeWire
expose a sink and a source, and **WASAPI has no duplex device concept at all** —
you open a render endpoint and a capture endpoint. Only ALSA against a single
card, and CoreAudio with one device or an aggregate, give a genuinely shared
clock. So duplex mode buys **alignment** (both buffers in one callback, with a
known relationship), which is what the delay contract in §6.3 needs. It does not
by itself buy a shared clock.

What decides drift is the **clock domain**, and it correlates usefully with where
echo cancellation is actually needed:

| Setup | Clock | Is AEC needed? |
|---|---|---|
| Built-in laptop speaker + mic | **shared** (one codec chip) | **Yes — the case AEC exists for** |
| USB headset | shared (one USB device) | Barely — it is in your ears |
| Bluetooth headset | the headset's own | Barely — in your ears |
| USB mic + desk speakers | **two crystals** | Yes, and the worst case for drift |

The happy part: the configuration where AEC matters most (built-in laptop) is
also the one with a shared clock. The nasty case — a separate microphone and
speakers — is both the hardest for drift and a real setup people use.

So the engine does not assume the problem away:

- **It prefers a single physical device.** The defaults are the system's, which
  on a laptop are the built-in pair.
- **The canceller re-converges** under 100 ppm of drift (§6.4).

**Bluetooth deserves its own note**, because it fails in a way clocks do not
explain. A headset is one physical device, but audio rides two profiles: **A2DP**
(good stereo, *playback only, no microphone*) and **HSP/HFP** (bidirectional, but
8 kHz mono with CVSD, or 16 kHz with mSBC where both ends support it). The moment
the microphone opens, the stack switches A2DP → HFP and playback quality
collapses — on Linux automatically, since WirePlumber auto-switches on detecting
an input stream. This is unavoidable and is why every Bluetooth headset sounds
markedly worse on a call than on music. One convenient consequence: our 16 kHz
pipeline is exactly mSBC's rate, so on a wideband-capable headset we lose nothing
to our own choice — the Bluetooth link is the bottleneck, not us.

Finally, **it is expensive to retrofit.** Decoupled capture and playback paths are
the natural thing to build and the hard thing to undo; the engine keeps them
decoupled but aligned through the reference, which is what the canceller needs.

---

## 3. The audio engine

The engine owns **both directions**, independent of the network and of any
frontend, on the device layer in `libs/ocav/src/ocv/audio_dev.{c,h}` (§3.2).

### 3.1 The real-time contract

The device callback runs on a real-time thread supplied by the audio backend.
**It must never allocate, never take a lock, and never perform I/O.** Violating
this produces crackling and dropouts that are consistently misdiagnosed as
network problems.

Everything crossing the boundary therefore goes through **lock-free single-
producer/single-consumer ring buffers**:

```
audio callback thread          media thread
  capture → [ring] ──────────────→ encode → UDP send
  playback ← [ring] ←────────────── mix ← decode ← UDP recv
```

The media thread does the work that can block — encoding, decoding, socket I/O,
and allocation. The callback only moves bytes. This mirrors the existing
net-thread / DB-writer split (ARCH-52): the thread with the hard timing
constraint does no work that can stall.

### 3.2 Device backend

**miniaudio**, vendored as a single header, matching the existing pattern
(termbox2, utf8proc, jsmn — ARCH-75). MIT-0/public-domain, so it does not
disturb the licensing stance that ruled out notcurses. It wraps ALSA,
PulseAudio (and so PipeWire, through its PulseAudio and ALSA layers), CoreAudio,
and WASAPI behind one API, with resampling so the engine can request
16 kHz regardless of what the hardware prefers.

**The device layer is one file over a backend seam.** What is the same
everywhere -- the rings, the timestamps, the far-end reference, the
microphone's one owner, the synthetic test devices -- is
`libs/ocav/src/ocv/audio_dev.c`; a backend (`audio_dev.priv.h`) lists and opens
the devices and runs their callbacks, which hand samples to the device layer and
do nothing else. miniaudio is the backend on the desktops (`ocv/audio_dev.backend.native.c`, and the
phones' when they come); the browser's is Web Audio
(`libs/ocav/src/ocv/audio_dev.backend.web.c`, [WEB.md](./WEB.md)): an AudioContext per sample
rate, a microphone as a `getUserMedia` stream into an AudioWorklet node, a
speaker as such a node into the destination, the node's process callback --
this code on the browser's audio rendering thread -- moving samples between
the browser's planar floats and the rings, per quantum, so the reference
stays on the media clock; a `ScriptProcessorNode` stands in where a browser
cannot run the worklet. The computer's own
sound (loopback) is the audio track the browser gives with a screen capture --
a tab's sound anywhere, the system's on Chromium for Windows -- and absent
where it gives none.

**The device layer** is shared with video messages (ARCH-110):
`libs/ocav/src/ocv/audio_dev.{c,h}` enumerates capture and playback devices,
opens either at a requested rate and channel count, and joins each device
callback to its media thread with a lock-free single-producer ring. The callback
never allocates, locks or does I/O; captured samples are stamped from the media
clock video frames use; playback reports the samples the device has consumed,
which is the clock a player — or a call's jitter buffer — runs on. Video messages
record at 48 kHz mono; calls open it at 16 kHz. `OPENCHIME_DEV_AUDIO=synthetic`
swaps the devices for a tone source and a real-time sink, so both run in
`make test` on a machine with no sound hardware, and `OPENCHIME_DEV_AUDIO=mic-denied`
refuses the microphone as the operating system refuses a blocked one.

**Voice input opens it too** (ARCH-112, [VOICE-INPUT.md](./VOICE-INPUT.md)), at
16 kHz mono. The microphone has one owner: a second capture is refused
(`OCV_AUDIO_BUSY`), and joining a call stops voice input and closes the video
recorder. Voice input and the call engine share the playback reference — every playback device's
output, mixed to mono at 16 kHz on the media clock (`ocv_audio_reference`) — and
the processor seam of §3.3 with speexdsp (§6).

### 3.3 The processor seam

Between capture and encode sits an **optional processor**, a vtable in the shape
of `ocd_blob_backend` (ARCH-70):

```c
typedef struct {
    const char *name;
    void *(*open)(int sample_rate, int frame_samples);
    void  (*close)(void *p);
    /* Both directions, same frame, so a canceller can align them. */
    void  (*process)(void *p, int16_t *capture, const int16_t *playback,
                     int frame_samples);
} ocv_audio_processor;
```

The first implementation is a **no-op**, so the engine ships and is testable
before any canceller exists. AEC then drops in as a swap rather than a
restructure, exactly as S3 did for blob storage.

The signature is the important part: `process` receives **both** the capture
frame and the playback frame that was emitted at the same instant. A processor
seam that only sees capture cannot ever host an echo canceller.

There are three processors: `ocv_processor_none`; `ocv_processor_speex`, speexdsp's
linear canceller, which voice input runs at 16 kHz (ARCH-112); and
`ocv_processor_speex_48k`, for full-band audio — a screen recording's microphone
against the computer's sound ([VIDEO-MESSAGES.md](./VIDEO-MESSAGES.md) §4.2) — which runs the 16 kHz
canceller on the band below 7 kHz and takes the echo it finds out of the 48 kHz
microphone, 1 ms late for its filters. The computer's own sound comes from the
device layer's **loopback** device (`ocv_audio_loopback_open`), which captures what
an output device plays and writes the stretches where nothing played as silence,
so its samples stay on the media clock.

---

## 4. Media transport

**Send.** Every 20 ms of captured audio is a frame, numbered whether or not it is
sent. It passes the echo canceller, then speexdsp's **preprocessor** — noise
suppression (−25 dB) and automatic gain, which the call view can turn off — then
the mute and push-to-talk gate. speexdsp's voice-activity detector is not used:
its own warning calls it "a hack pending a complete rewrite"; whether someone is
speaking is judged by level. Opus encodes it: VoIP mode,
16 kHz, 24 kbit/s VBR, with **in-band FEC**, a packet-loss hint taken from the
loss the others' packets show, and **DTX**, so a packet of two bytes or fewer —
silence the encoder need not have sent — is not sent. What is sent is the audio
type, the frame number and the Opus packet, encrypted as one SFrame ([CALLS.md](./CALLS.md) §5.4), behind
`token ‖ seq ‖ stream` to the relay. A muted client sends no audio, only, once a second,
an encrypted packet saying it is muted; and every client sends an empty
**keep-alive** at least every 5 s, so the relay's 20 s silence sweep takes only
the vanished and never someone quiet. The relay answers a keep-alive to its sender alone,
so a client hears back from the relay even when nobody else is in the call — and a
client sends one every 4 s while talking too, three in every 12 s, so that answer
alone proves the path when nobody else is sending.

**The return address is bound on first use.** The relay learns where to send a
participant's audio from the first datagram carrying their token, and after that
drops that token from any other address. The token leads every packet in the
clear, so re-learning the address freely would let anyone who saw one packet
redirect that participant's audio to themselves. A client whose address changes
mid-call — NAT rebinding, a switch from Wi-Fi to cellular, a load balancer's
failover — is therefore not relayed from the new one. Its engine notices first:
UDP that worked and has gone quiet for 12 s is reported as a lost path, and the
client rejoins with `CALL_JOIN`, which issues a fresh token over the
authenticated TCP connection and binds the new address (the connection transport
carries the audio meanwhile, where the daemon offers it). Failing that, the
relay's silence sweep drops it at 20 s and tells it, and it rejoins then.

**Reaching the relay.** The relay binds its UDP port on every address, IPv6 and
IPv4 on one socket, as the protocol port does. It answers each participant
**from the address that participant's packets arrived at**, not whichever one
the kernel would choose for the reply: a host with several addresses otherwise
answers from the wrong one, and the client's NAT, or a load balancer in front
of the host, discards it. A load balancer that delivers UDP to an address of its
own, and drops a reply from the machine's, needs exactly this, and the daemon
needs no setting for it. A datagram is at most **1,300 bytes** either way,
below what common UDP paths carry, with room to spare. The client sends to the relay at the address its workspace's host
resolves to and the port `CALL_JOINED` names — over IPv4 when the host has an
IPv4 address, since some networks carry UDP on IPv4 only, and over
IPv6 when that is all it has, so a workspace typed as an IPv6 address or an
IPv6-only name is reached over IPv6. A client that cannot open a UDP socket at
all carries the call's audio over its TCP connection instead of leaving.

When the relay is reached through a UDP proxy that serves several workspaces
from one address, clients reach it at the proxy's port rather than its own, and
the proxy tells workspaces apart by the packet alone. Two managed-box settings
cover this ([CONFIG.md](./CONFIG.md) "A managed box"):
`OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT` names the port `CALL_JOINED` gives out,
and `OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX` puts up to 16 fixed bytes in front of
every token's 16 random ones, for the proxy to route by. Both are off by
default, and a daemon reached directly behaves as it always has. The token is
opaque to the client, which holds up to 32 bytes, so neither needs a client
that knows about it.

The daemon advertises `calls` when its relay is running, not when clients can
reach it: nothing on the host can tell whether a firewall or platform in front
of it passes the relay's port. The relay's UDP port is the protocol's
(`OPENCHIME_PORT`), so a deployment exposes one number twice: TCP and UDP.

**When UDP does not get through.** The daemon also advertises `calls-tcp`, and a
client whose network passes no UDP to the relay sends and receives its media over
its connection instead (`CALL_MEDIA`, [PROTOCOL.md](./PROTOCOL.md) §5.17). A call starts on UDP,
sending a keepalive every second until the relay answers — its echo of the
keepalive, or anyone speaking. With no answer in 3 s, or none for 12 s mid-call,
the engine moves to the connection; there it still sends a UDP keepalive every
10 s, and the first datagram back moves it to UDP again. The relay forwards each
participant's packets to each other participant by that participant's own
transport. While media goes by the connection, the call engine's threads queue
each packet (64 at most, the oldest dropped) and wake the network thread, which
writes queued media first in each turn, ahead of an upload's chunks or a voice
segment. The call view does not say which route the audio takes: the route is
the call's business, and it shows the usual push-to-talk hint either way.
Over TCP a lost segment holds up the ones behind it, which the jitter buffer
absorbs up to its 240 ms ceiling; on a lossy network the call is less clear than
over UDP, and on an ordinary one the same.

**Receive.** Demultiplex on `sender_user_id`; drop a packet whose SFrame KID is
not a key that sender gave, that fails authentication, or that the replay window
has seen; route audio to that sender's jitter buffer by frame number, and a
shared screen's packets to the share's reassembly ([CALLS.md](./CALLS.md) §6.5). Loss is
counted from gaps in the authenticated SFrame counter — a gap in frame numbers
alone may be DTX.

**Jitter buffer**, one per sender (`libs/occall/src/occ/jitter.c`): ordered by frame
number, duplicates dropped. Its **target delay adapts**: the 95th percentile of
how late packets arrive relative to the earliest over the last two seconds, plus
a frame, between 40 and 240 ms. It reaches the target by waiting — at the start
of a talk spurt, or by concealing a frame when a packet came too late — and gives
delay back only by skipping a frame while nothing is being said, so speech is
never cut to catch up. A lost frame whose successor has arrived is rebuilt from
the successor's **FEC**; otherwise **Opus PLC** (`opus_decode` with no payload)
conceals up to three frames, then there is silence until the next packet, which
starts a new talk spurt. `tests/test/call_media.c` holds it to that on a simulated
network.

**Mixing.** The playout thread runs on the speaker's clock — it keeps 60 ms queued
and makes a frame whenever the device takes one — pulling a frame from every
sender, applying that person's volume (0 to 2), summing in 32 bits and limiting
with a soft knee above −3 dBFS, so many people at once get quieter rather than
distorted. The mix plays through the device layer, which is what puts it in the
canceller's reference.

**Speaking** marks come from each sender's decoded level, computed where it is
heard: the server cannot know, since it never decodes.

## 5. Call signaling in the app-core

Signaling is ordinary protocol work on the network thread (`libs/ocapp/src/oca/callsig.c`):
`OCA_CMD_CALL_JOIN/INVITE/LEAVE/DECLINE/END/SHARE` out, and `CALL_JOINED`, `CALL_ROSTER`,
`CALL_STATE`, `CALL_KEY_FOR` and `CALL_MEDIA` in. It keeps the device key, makes and seals the
media key on every epoch and opens the others' ([CALLS.md](./CALLS.md) §5), and folds the call
into the model as `OCA_EV_CALL_*`: Calls home's list, the call this client
is in, a refusal. The media endpoint, the token and every key go to the engine
through the **`occ_call_media` seam** — start, roster, the key to send with, a
sender's key, stop, who is sharing, the connection transport, a lost path — and
never reach a frontend. The seam is why the core links
no codec: the TUI builds without the engine, and a frontend that does calls plugs
it in with `oca_client_set_call_media`.

## 6. Acoustic echo cancellation

### 6.1 The problem

The speaker plays the far end, the microphone picks it up, and it is sent back —
so the far end hears itself delayed. With both sides doing it, the loop can howl.

Subtracting the known playback signal does not work, for four reasons that
together define the difficulty:

1. **The room transforms it.** The microphone hears playback convolved with the
   room's impulse response — direct path, reflections, reverb. The filter must
   be *estimated adaptively*, not derived.
2. **Clocks drift.** Separate capture and playback crystals slide continuously,
   so a converged filter goes stale. §2's device preference and the canceller's
   re-convergence (§6.4) are the mitigation — there is no runtime drift
   detection — and duplex mode alone does not guarantee a shared clock.
3. **Speakers are nonlinear.** A linear filter mathematically cannot cancel a
   nonlinearly distorted echo, so a residual suppressor after the linear stage
   is mandatory, not optional polish.
4. **Double-talk.** When both parties speak, the filter tries to cancel the near
   end and corrupts itself; adaptation must freeze.

### 6.2 Choice of canceller

We do not write one. This is a mature field and a competitive implementation is
a research project.

| Option | Language | Assessment |
|---|---|---|
| **speexdsp** `speex_echo_state` | C | BSD, small, drops into this codebase with no toolchain change. **Attenuates rather than truly cancels**, and is drift-sensitive — it ships a diagnostic script whose purpose is detecting drift, which says how chronic that failure is. Old code, long-stable rather than maintained. |
| **WebRTC AEC3** | C++ | BSD, clearly the strongest: handles drift, nonlinearity, and double-talk properly. Costs a C++ toolchain in a pure-C codebase, and is **much less forgiving of integration error** — field reports describe it over-cancelling into a flat, dead microphone when fed bad delay or misaligned buffers. |

**Start with speexdsp**, behind §3.3's vtable. The reasoning is failure mode,
not quality: speexdsp degrades by leaking residual echo — annoying, still a
usable conversation — whereas a misintegrated AEC3 degrades by deleting the
user's voice, which is worse and much harder to diagnose. For a first
implementation, failing softly is the more valuable property, and the vtable
means the decision is reversible.

The mitigations in §2 (preferring a single physical device, and 16 kHz) and the
mixer's soft limit above −3 dBFS (§4), which keeps the speaker out of clipping,
address speexdsp's weaknesses directly. They move it from "mediocre" to "acceptable on most machines."

### 6.3 Delay is the thing to get right

The canceller must know how long after a sample is handed to playback its echo
appears in the capture stream. Get this wrong and cancellation is not degraded,
it is **absent** — the filter correlates against the wrong part of the signal and
converges to nothing.

The playback reference makes this tractable: every frame a playback device
hands out is stamped on the media clock, and the canceller takes the frames
played at the instant each capture frame was taken (§3.3,
`ocv_audio_reference`). It must not guess.

### 6.4 Measuring it: the ERLE harness

**Build this before tuning anything.** AEC is deterministically testable with no
hardware:

1. Take a far-end signal; convolve it with a synthetic room impulse response to
   produce an "echo."
2. Mix in a near-end signal.
3. Feed both to the processor.
4. Measure **ERLE** — echo return loss enhancement, in dB — the ratio of echo
   energy before and after cancellation.

That is a hermetic unit test in `make test`: no microphone, no flake, a number.
Extending it costs little and buys a lot:

- inject deliberate clock drift by resampling one side, and assert the filter
  re-converges;
- assert **near-end speech survives** during double-talk, which is the failure
  that makes AEC3 dangerous and would otherwise be invisible;
- compare cancellers on identical inputs, so "is speexdsp good enough" is a
  measurement rather than an argument.

Most homegrown echo cancellation is unverified precisely because this step is
skipped.

**The harness** (`tests/test/voice.c`). speexdsp's linear canceller at
16 kHz, 20 ms frames and a 300 ms echo path, against a synthetic room: a direct
path 30 ms late and a decaying tail:

| Case | Result |
|---|---|
| Converged | 22.5 dB ERLE |
| Far end resampled 100 ppm fast | 15.5 dB ERLE — re-converges |
| Double-talk | 16.7 dB of echo removed; output correlates 0.91 with the near-end voice |
| The same rooms at 48 kHz, on the 16 kHz band (`ocv_processor_speex_48k`) | 22.1 dB converged; 16.6 dB in double-talk, voice correlating 0.91 — against 23.2 dB, 15.1 dB and 0.87 for speexdsp run directly at 48 kHz (a one-off run of the same rooms; the harness does not measure that case) |

speexdsp's **residual-echo suppressor is left off**: in the same double-talk it
cut the near-end voice to a correlation of 0.05. The linear filter alone keeps the
speech, which is the failure the harness exists to catch.

**After the canceller, the preprocessor.** A call runs speexdsp's preprocessor on
the cancelled frame: noise suppression and automatic gain, after cancellation so
the far end's echo is gone before the gain can lift it. It is what makes a steady hum disappear, and why the call view offers it as a
switch.

---

## 7. Where it lives

| Piece | Where |
|---|---|
| Device layer, playback reference, processor seam, canceller | `libs/ocav/src/ocv/` (ARCH-110/112) |
| Opus at 16 kHz with FEC, DTX and concealment | `libs/ocmedia/src/ocm/codec.opus.c` |
| Signaling, device key, media keys | `libs/ocapp/src/oca/callsig.c`, `libs/ocapp/src/oca/store.c` |
| Engine: capture, preprocessor, SFrame, socket, jitter buffers, mixer | `libs/occall/src/occ/` |
| HPKE and SFrame | `libs/occrypt/src/ocx/hpke.c`, `libs/occrypt/src/ocx/sframe.c` |
| Call state, invitations, keys forwarded, missed calls | `libs/openchimed/src/ocd/netloop.calls.c`, `libs/openchimed/src/ocd/dbwriter.calls.c` |
| Relay | `libs/openchimed/src/ocd/relay.c`, driven by `libs/openchimed/src/ocd/netloop.calls.c` |
| Calls home, call page, call view, strip, toasts, keys | `libs/ocgui/src/ocg/calls.c` |

## 8. TUI surface

The TUI joins no calls: it links the core without the engine. It lists them —
**Calls** in the launcher, the history, and a call's page and chat ([CALLS.md](./CALLS.md) §2). **There are no slash commands** (ARCH-83), so if it gains joining a call, joining
and leaving are actions in the Ctrl+K command palette and the channel action
menu, the roster renders in the Members panel with speaking and muted marks, mute
is a key binding rather than a menu item — it is used mid-sentence — and
**push-to-talk is a first-class control**, the natural terminal idiom, which also
sidesteps echo entirely while held.

## 9. Limits

- **Recording** is made by a participant the daemon runs, the Recorder, since
  nothing else can hear the call (ARCH-113, ARCH-136): it is in the call only
  while someone records it, and everyone in the call is shown that it is
  ([CALLS.md](./CALLS.md) §8). This engine sees it as one more peer its key is sealed to (§1.2).
- **IPv6.** A client reaches the relay over IPv4 when the workspace's host has
  an IPv4 address, even where IPv6 would also work (§4); a client whose only
  path to such a host is IPv6 is not heard over UDP.
