# OpenChime — Video messages

How a recorded video message works: what a user can do, how the client captures,
encodes and writes it, how it travels to the daemon as an attachment, how another
client plays it back, and what the tests prove. This is the authoritative design;
it is cross-referenced from [ARCHITECTURE.md](../ARCHITECTURE.md) (ARCH-110), [REQUIREMENTS.md](../REQUIREMENTS.md) (§6.3,
REQ-162–166), [PROTOCOL.md](./PROTOCOL.md) (§5.14a), [SCHEMA.md](./SCHEMA.md) (migration 0041) and
[AUDIO.md](./AUDIO.md), whose device layer it shares.

A video message is **a file, not a stream.** Nothing here involves a call, the
audio relay or any real-time path; screenshare in a call is a different design
([CALLS.md](./CALLS.md) §6), and a recorded screen is a video message like any other. A camera in a call is a stream, not a file
([CALLS.md](./CALLS.md) §7, REQ-160). An **audio clip** (REQ-273) is the same
recorder with no camera: §1a.

---

## 1. What a user can do

- **Record** from the composer's camera button. A recording card shows a live
  preview, a camera and a microphone picker, and a level meter. Record counts down
  3-2-1, shows the elapsed time against the cap, and stops on its own at **5:00**.
- **Record a screen or a window** instead (Windows and the browser): the card's *Record* picker
  lists the camera, each screen and each window. With a camera, it is boxed into
  the corner the *Box* picker chooses, a fifth of the frame's width; *No camera*
  leaves it out. *Computer sound* adds what the computer plays to the microphone.
  While a screen records, the card steps aside and a small **recording bar** —
  the countdown, the time, Stop and Discard — stands in for it; Windows draws its
  own border around what is being captured. A window that closes ends the take,
  keeping what came before.
- **Review** before sending: play it back, retake, discard, or send. The composer's
  text becomes the caption. **Nothing leaves the machine until Send.**
- **Post** into a channel, a DM, or a thread (as a reply).
- **Watch** from a card in the conversation — poster, play mark, duration — that
  opens a player: play and pause, seek, volume, mute, download, close.
- **Find** it: previews say "🎥 Video message (m:ss)"; the Files view lists it as
  video; search matches it with `has:video`, and by any word in its transcript
  (§10b).
- **Read** it: where the workspace offers voice input, it has a transcript, under
  the card and as captions while it plays (§10b).

The text-only client shows `[video message m:ss, open in the desktop client]` and the download action; it never
plays media (ARCH-75).

## 1a. Audio clips

- **Record** from the composer's voicemail button, beside the camera's, where
  there is a microphone. The card shows the microphone picker, a level meter
  and, recording, the time against the same 5:00 cap; there is no preview, size
  or source to choose.
- **Review** as for a video: play, retake, discard, send; the composer's text is
  the caption. Sending says "Sending audio clip…", then "Audio clip sent.".
- **The file** is the recorder's audio-only mode (`ocv_recorder_opts.audio_only`):
  Opus in the §5 profile with one audio track and no video track, no poster,
  uploaded as `audio/mp4` named `<Name>-audio-<YYYYMMDDHHMMSS>.m4a`, then
  marked with `ATTACH_MEDIA_SET` kind `3` and its length alone ([PROTOCOL.md](./PROTOCOL.md) §5.14a).
- **Play** from a compact player in the message: play and pause, a scrubber, the
  time and its length; one clip plays at a time, and recording stops it.
- **Find** it: previews say "🎙 Audio clip (m:ss)"; the Files view badges it
  `AUD`. The text-only client shows `🎙 Audio clip, m:ss #id` and the download action.

## 2. Format

| | |
|---|---|
| Container | MP4 (ISO BMFF), progressive, `moov` before `mdat` |
| Video | VP9 (libvpx) at the quality the user picks — 360p, 720p (the default) or 1080p — at 30 fps; a camera that cannot deliver the size gives the nearest it has, and anything larger is scaled down. One size smaller (720p, or 360p at 24 fps) when the encoder falls behind |
| Video rate | constant-bitrate target 4 Mbps at 1080p, 2.5 Mbps at 720p, 1.2 Mbps at 480p, 0.8 Mbps at 360p; a keyframe every 2 s |
| A screen | fitted, keeping its shape, inside the chosen quality's 16:9 size (a 2560×1600 screen at 720p is 1152×720), even dimensions, never enlarged; a window resized while it records is fitted into the size it started at. VP9 tuned for screen content |
| Audio | Opus (libopus), 48 kHz mono, 20 ms frames, 48 kbps, VOIP application; on a screen recording with computer sound, the microphone and the computer's sound mixed (§4.2) |
| Poster | JPEG, the first keyframe at or after 1 s, at the video's own dimensions |
| Length cap | 5 minutes, stopped by the recorder |
| Size cap | `OPENCHIME_MAX_VIDEO_SIZE`, 160 MiB by default, enforced by the daemon and sent to clients in `WORKSPACE_INFO`; the recorder stops 5 MiB short of it so a take always fits |
| File name | `<display name>-video-<YYYYMMDDHHMMSS>.mp4`, and the poster the same with `.jpg` |

Five minutes is about 30 MB at 360p, 95 MB at 720p and 150 MB at 1080p. The daemon
enforces bytes, not seconds (§6).

## 3. Capture

### 3.1 The interface

One interface for every platform, in `libs/ocav/src/ocv/capture.h`:

```c
typedef struct {                      /* media.h */
    int      width, height;          /* even */
    int64_t  pts_us;                  /* ocv_media_clock_us() at capture */
    uint8_t *plane[3];                /* Y, U, V */
    int      stride[3];
} ocm_frame;                           /* planar I420, BT.709 limited range */

int  ocv_capture_list(ocv_capture_device *out, int cap);
ocv_capture *ocv_capture_open(const char *device_id, int want_w, int want_h, int want_fps, int *err);
int  ocv_capture_start(ocv_capture *c);
int  ocv_capture_next(ocv_capture *c, ocm_frame *f, int timeout_ms);  /* 1 frame, 0 timeout, <0 error */
void ocv_capture_stop(ocv_capture *c);
void ocv_capture_close(ocv_capture *c);
```

A backend is an `ocv_capture_backend` — the same six operations — and the front
functions forward to the one in use: the synthetic source when
`OPENCHIME_DEV_CAPTURE` asks for it, otherwise `ocv_capture_platform()`, which is
NULL on a platform with no backend.

Errors are typed so the UI can say the right thing: `OCV_CAP_DENIED` (the operating
system blocks the camera), `OCV_CAP_NODEVICE`, `OCV_CAP_BUSY` (another application
holds it), `OCV_CAP_FAILED`.

**One frame format.** Sources deliver NV12, BGRA or RGBA depending on the backend.
Every backend converts to planar I420 so the encoder — whose own input is I420 — and
the preview see exactly one thing.

**One clock.** Video frames and microphone buffers are stamped from
`ocv_media_clock_us()`, a monotonic clock, so the recorder can interleave and sync
them without trusting either device's own timestamps.

### 3.2 Backends

| Platform | Source | Native format | File |
|---|---|---|---|
| Windows | Media Foundation `IMFSourceReader`, video processing enabled, asynchronous | NV12 (the reader converts YUY2 and MJPEG) | `libs/ocav/src/ocv/capture.win32.c` |
| Windows, screens and windows | Windows.Graphics.Capture, a free-threaded frame pool polled from a worker | BGRA through a staging texture | `libs/ocav/src/ocv/capture.screen.win32.c` |
| Web | `getUserMedia` into a `<video>`, each decoded frame (`requestVideoFrameCallback`) drawn to a canvas and read back; screens and windows through `getDisplayMedia`, the browser's own picker, fitted as WGC's are | RGBA | `libs/ocav/src/ocv/capture.web.c` |
| Tests | a synthetic source: moving bars, a frame counter, a denied mode; and a synthetic 2560×1600 screen of text that changes five times a second | I420 | `capture.c` |

**The Windows reader runs asynchronously.** A blocking `ReadSample` on a camera
that stops delivering never returns and cannot be cancelled, so closing the
camera would hang; with a callback, closing stops asking for frames, flushes, and
waits a bounded time for the callback to go quiet.

**Screens and windows are a second list** (`ocv_capture_list_screens`) and a second
open (`ocv_capture_open_screen`), behind the same interface and frame format. The
Windows backend calls Windows.Graphics.Capture from C: the handful of WinRT
interfaces it needs are declared in the file — mingw's headers carry the capture
session and nothing else of the API — and every entry point is found at run time,
so the client starts where the API is missing and lists no screens there. It
captures a monitor, or one window whether or not anything covers it; lists windows
that are shown, titled, top-level, not tool windows and not cloaked, OpenChime's
own included; leaves the cursor in; and leaves on the border Windows draws around
what is captured. The system delivers a frame only when something changed, so the
**front end repeats the last one at the frame rate** — a still screen still records
at 30 fps. A window that closes ends the capture with `OCV_CAP_GONE`.

**Whole-screen capture needs a drawn desktop.** A Remote Desktop session whose
window is minimised or covered is not drawn, and every screen-capture API returns
black or refuses (measured: Windows.Graphics.Capture one black frame, DXGI
duplication `E_ACCESSDENIED`, GDI black). A window is captured either way.

**The synthetic sources** are selected with `OPENCHIME_DEV_CAPTURE=synthetic` (or
`denied`, which fails with `OCV_CAP_DENIED`); `synthetic-camera` makes only the
camera synthetic, so a real screen can be recorded with a known picture in its box.
They are how every automated test records without a camera.
`OPENCHIME_DEV_SCREEN_GONE_MS` makes the synthetic screen go away after that long.

### 3.3 Microphone and speaker

Audio goes through the **miniaudio** device layer [AUDIO.md](./AUDIO.md) §3.2 chose for calls,
in `libs/ocav/src/ocv/audio_dev.{c,h}`: device lists, capture and playback, and
lock-free single-producer rings between the device callback and the media threads.
The callback never allocates, locks or does I/O. Video messages build this layer
first; the call engine uses it too. Recording opens capture at **48 kHz mono**
(calls run at 16 kHz), resampled by miniaudio when the device runs at another rate.
**The computer's sound** is, on Windows, the output device's WASAPI loopback and,
in a browser, the audio the screen capture carries; both are opened through the same
layer (`ocv_audio_loopback_open`). It is not the microphone and takes nothing
from the microphone's one owner. A loopback device is silent by not calling back at
all while nothing plays, so the layer writes that gap as silence, keeping every
sample on the media clock.

## 4. Recording

`libs/ocav/src/ocv/recorder.c` turns a capture device and a microphone into an MP4
and a poster, both **held in memory**: a client writes no files (ARCH-88), and five
minutes of video is at most 155 MiB at the default size cap (160 MiB, less 5 MiB
of headroom).

- **Threads.** The capture thread pulls frames; the audio callback fills a ring; one
  encode thread takes both, encodes, and hands samples to the muxer. Queues are
  bounded so a slow encoder shows up as queue depth, never as unbounded memory.
- **Falling behind.** When the encode queue holds more than 500 ms, the encoder is
  restarted once a size smaller — 1080p to 720p, 720p to 360p at 24 fps; its first
  frame is a keyframe carrying the new size, which VP9 decoders follow. The track
  and the media row keep the size the recording started at, which has the same
  shape.
- **The byte budget.** The recorder also stops 5 MiB short of the workspace's
  video cap, which the daemon sends at sign-in (`WORKSPACE_INFO`'s
  `max_video_size`; `ocv_recorder_budget`), so a take cannot outgrow it and fail
  at upload. With no cap known it records nothing.
- **The cap.** The recorder stops when the recorded duration reaches the cap. Tests
  shorten it with `OPENCHIME_DEV_VIDEO_CAP_MS`.
- **Poster.** The first keyframe at or after 1 s is decoded back and written as JPEG
  (stb_image_write). A recording shorter than 1 s uses its first keyframe.
- **A screen.** The screen is the capture the size comes from. The camera, when
  there is one, runs on a thread of its own into a latest-frame slot, and the
  capture thread scales it into its corner of each screen frame (`ocv_i420_inset`: a
  fifth of the width, the camera's shape, 2% in from the edges, a 2-pixel white
  border) **before** the preview or the encoder sees the frame. The file is the
  same one-track VP9 as a camera recording, so nothing downstream knows the
  difference. A window that closes mid-take ends it as Stop does.
- **Nothing on disk.** Encoded samples accumulate in memory while recording, and
  finishing assembles the file in memory. Discarding frees it, sending frees it once
  the upload completes, and a crash takes it with the process — so an interrupted
  recording leaves nothing behind by construction, with no sweep to run (REQ-166).

### 4.1 Encoder settings

| libvpx VP9 | |
|---|---|
| Deadline | `VPX_DL_REALTIME` |
| `VP8E_SET_CPUUSED` | 8 |
| Row multithreading | on; `g_threads` = logical cores − 1, from 1 to 8 |
| `g_lag_in_frames` | 0 |
| Rate control | CBR, target per §2 |
| `kf_max_dist` | 2 s of frames |
| Content tuning | default for a camera; `VP9E_CONTENT_SCREEN` for a screen or window |

| libopus | |
|---|---|
| Application | `OPUS_APPLICATION_VOIP` |
| Rate, channels, frame | 48 000 Hz, 1, 20 ms |
| Bitrate | 48 000, VBR |

### 4.2 The computer's sound

With *Computer sound* on, the recording carries the microphone and the loopback of
the output device, mixed on one timeline from the first frame in 20 ms blocks. A
block waits for both until it is 300 ms old, then takes silence for what never
came — the computer says nothing at all while it plays nothing.

A microphone near speakers hears the computer's sound come back a few tens of
milliseconds late, and a mix would carry it twice. So the microphone is
**echo-cancelled against the loopback** before the two are mixed, through the
processor seam ([AUDIO.md](./AUDIO.md) §3.3) with `ocv_processor_speex_48k`: speexdsp's canceller
run at 16 kHz, where voice input proved it, on the microphone and the loopback
band-limited to 7 kHz, and the echo it finds there — up-sampled — taken out of the
full-band microphone, delayed 1 ms to meet it. The narration keeps everything
above 8 kHz. Run at 48 kHz directly, speexdsp models the echo path with three
times the taps and keeps less of a voice talking over it. On the ERLE
harness's room (the band column is what `make test` prints; the direct 48 kHz
column is a one-off run of the same room, which the harness does not measure):

| | speexdsp at 48 kHz | the 16 kHz band, 48 kHz out |
|---|---|---|
| Echo removed, converged | 23.2 dB | 22.1 dB |
| Echo removed, double-talk | 15.1 dB | 16.6 dB |
| Voice kept (correlation) | 0.87 | 0.91 |

**What it does not do.** Echo above 7 kHz is left in. And a talker who never
pauses, over sound that never stops, is any canceller's worst case: with a steady
tone over a steady tone, twelve recordings kept 73–97% of the voice and carried
the computer's sound at 0.74–1.39 of its level, where no canceller at all gives
about 1.26. Speech pauses, and the canceller converges in the pauses; headphones
avoid the echo altogether.

## 5. The MP4 profile

`libs/ocmedia/src/ocm/mp4.{c,h}` writes and reads **exactly one profile**, which is
what makes an in-tree implementation reasonable. No small, maintained library covers
VP9 and Opus in MP4, and a general demuxer is far more parser than one fixed layout
needs. It lives in a shared submodule (`ocmedia`) because the daemon writes the same profile with the video
`trak` left out, for read-aloud renders ([READ-ALOUD.md](./READ-ALOUD.md) §4); the reader accepts either.

```
ftyp   major "isom", compatible "isom" "iso6" "mp41"
moov
  mvhd
  trak (video)
    tkhd
    mdia  mdhd (timescale 90000) · hdlr "vide"
      minf  vmhd · dinf/dref
        stbl
          stsd  vp09 (width, height) + vpcC (profile 0, level, bit depth 8, 4:2:0, BT.709)
          stts · stss (keyframes) · stsz · stsc · stco
  trak (audio)
    tkhd
    edts  elst (skips the Opus pre-skip)
    mdia  mdhd (timescale 48000) · hdlr "soun"
      minf  smhd · dinf/dref
        stbl
          stsd  Opus (channels 1, rate 48000) + dOps (PreSkip 312, input rate 48000)
          stts · stsz · stsc · stco
mdat
```

- **Writing.** Samples accumulate in a buffer as they are encoded. Finishing
  assembles `ftyp`, `moov` and `mdat`, with `stco` offsets computed for `moov`
  first; `moov`'s size does not depend on the offsets it holds, so it is measured
  once and then written. VP9 has no reordering, so there is no `ctts`.
- **Reading.** The demuxer accepts this layout and nothing else. Every box size is
  checked against its parent, table entry counts are checked against the file size,
  and anything unexpected is a clean refusal, never a crash. It exposes each track's
  samples with timestamps and the video keyframes for seeking. It is fuzzed in
  `make test` like every other parser the client runs over bytes it did not write.

## 6. Posting and the daemon

A video message is **an ordinary attachment** (REQ-140) with a media row beside it.

The wire sequence, what `ATTACH_MEDIA_SET` checks and where the media row travels
are in [PROTOCOL.md](./PROTOCOL.md) §5.14a. The client runs the four steps as one queued job (§7.1),
so a thumbnail fetch in flight does not refuse the post, and a failure at any step
cancels the rest and reports why.

**The duration is advisory.** The daemon links no codec (ARCH-110), so it cannot
measure one; a modified client could report thirty seconds for a longer file. The
byte cap is the bound it can enforce, and it is set from the five-minute cap at the
bitrates in §2.

### 6.1 The poster belongs to its video

The poster is its own attachment, never itself attached to a message. Left to the
ordinary rules it would be an orphan: collected by the maintenance sweep, and
unreadable by anyone but its uploader. So:

- the **orphan sweep skips** an attachment named as a poster, as it skips avatars
  and custom emoji;
- **eviction reclaims the poster with its video**;
- **reading a poster is allowed exactly when reading its video is** — the same
  channel-read check, applied through the media row.

## 7. The client core

### 7.1 Transfers queue

A connection runs one transfer at a time. The client **queues** uploads and
downloads in order rather than refusing a second one as busy. A video post is one job made
of the four steps in [PROTOCOL.md](./PROTOCOL.md) §5.14a, cancellable as a whole. Progress is reported per chunk,
throttled, as bytes done and total — for the upload bar and the download ring.

### 7.2 Downloads of a video

A video message is fetched into memory like any attachment, but under its own
ceiling (the daemon's video cap, not the inline-attachment one) and with progress
reported. The client keeps the most recently played videos, up to 256 MiB, and drops
the oldest past that; nothing is written to disk (ARCH-88). **Download** in the
player is the one place bytes reach a file, and only one the user chose — with
**Save compatible copy** beside it where the daemon exports (§7.3).

### 7.3 Save compatible copy

Where the daemon lists `h264-export` (§10a), the client core asks for a video
message's H.264 + MP3 copy with `EXPORT_GET` and writes what comes back to the
file the person chose (`oca_client_export`), queued like any transfer and under
its own tag (`OCA_EXPORT_TAG`). The name offered is the video's with `-compatible`
before `.mp4` (`oca_export_copy_name`). A refusal is said in a sentence — "Export
is not available right now" for `EXPORT_UNAVAILABLE` — and leaves no file, and
the queue moves on. The web client saves it through the browser's download, as
any saved file, and then lets the page's copy go.

## 8. Playback

`libs/ocav/src/ocv/player.c` plays an MP4 held in memory.

- **Decode.** A worker thread demuxes and decodes VP9 to I420 and Opus to PCM.
- **Sync.** **The audio clock is the master** — the samples the speaker has
  consumed. A video frame is shown when its presentation time is at or before that
  clock; a frame still unshown when the next is also due is dropped rather than
  shown out of step, though one is always shown at least every 100 ms. A decoder
  that falls further behind skips to the latest keyframe the clock has passed. With
  no audio track or no speaker, the monotonic clock stands in.
- **Seek.** To the keyframe at or before the target. Opus restarts 80 ms early and
  discards up to the matching sample, so sound resumes converged.
- **Output.** I420 converted to BGRA for the UI; PCM into the playback ring. Tests
  use `OPENCHIME_DEV_AUDIO=synthetic`, a sink that consumes at real-time pace.

## 9. The Win32 client

- **Composer:** a camera button beside the attach button, shown when a camera
  exists. The composer's text becomes the caption; with a thread open, the video
  goes into the thread.
- **Recording card:** an overlay with the live preview, dropdowns for the quality
  (360p, 720p, 1080p — kept with the preferences), the camera and the microphone,
  a level meter, the
  3-2-1 countdown, the red recording mark and timer "m:ss / 5:00" with Stop, then
  review — the camera already released — with Play, Retake, Discard and Send.
  Enter records, stops and sends; Esc stops a recording or closes the card.
  Where screens can be captured, a row above holds *Record* (the camera, a screen
  or a window, listed afresh when it opens), *Box* (the camera's corner) and
  *Computer sound*; on a screen recording the camera picker also offers *No
  camera*.
- **Recording bar:** while a screen counts down, records or finishes, the card and
  its backdrop step aside and an always-on-top tool window stands in for them —
  "Recording in 3…" and Cancel, then "● Recording m:ss / 5:00" with Stop, and
  Discard throughout. Its controls are drawn with the app's own primitives, as the
  share bar's are. It asks to be left out of the capture
  (`SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`, Windows 10 2004 and later);
  where Windows cannot, it appears in the recording. Closing it is Stop.
- **Conversation card:** poster, play mark, duration badge and caption; clicking
  fetches the video with a progress bar, then opens the player. The most recently
  played videos stay in memory, up to 256 MiB.
- **Player:** a full-window overlay — the video fitted to the window, a control bar
  with play and pause, a seek bar, time and volume, mute and download, and close;
  where the daemon exports, **Save compatible copy** beside download, which the
  message's menu also offers ("Save compatible copy of <name>"). The text-only
  client offers it in a video message's actions, beside Download file.
  Keys: Space, ← and → by 5 s, ↑ and ↓ for volume, M, Esc.
- **Elsewhere:** a VID badge and a Video filter in the Files view; "🎥 Video
  message (m:ss)" in the sidebar and the notification when there is no caption.

## 10. Consent and privacy

- A camera or microphone the operating system blocks is reported as exactly that,
  with a button to the system privacy page (on Windows `ms-settings:privacy-webcam`
  and `ms-settings:privacy-microphone`) — never as a generic failure.
- While recording, a red mark shows on the card and in the window title; a screen
  recording shows the recording bar and Windows' own capture border.
- The computer's sound is recorded only when *Computer sound* is ticked.
- The camera and microphone are released the moment the recording card closes.
- Nothing is uploaded before Send; a recording never touches the disk, so a
  discarded or interrupted one leaves nothing behind (§4).

## 10a. Export

A video message's VP9 and Opus play only where a VP9 decoder is: in OpenChime,
in browsers, not in Apple's frameworks or many other players. So the daemon makes
a **copy that they open**, on request, when its operator has turned it on
(ARCH-135, REQ-382–384): H.264 Constrained Baseline at the recording's size and
frame rate, MP3 at 48 kHz mono and 96 kbit/s, in an MP4.

- **Off unless turned on.** Every daemon carries the codecs;
  `OPENCHIME_H264_EXPORT=on` turns export on, and needs the operator's own H.264
  patent licence. Otherwise `EXPORT_GET` is refused `EXPORT_UNAVAILABLE` and the
  client offers nothing (`CAPABILITIES` lacks `h264-export`).
- **How the copy is made.** `libs/openchimed/src/ocd/export_render.c` reads the video from the
  blob store front to back — `ocm_mp4_parse_head` on its index, then each sample in
  the order it lies in `mdat` — and hands each to the codecs (`libs/openchimed/src/ocd/export_render.engine.c`):
  libvpx and libopus decode, as the player does (`libs/ocmedia/src/ocm/vp9dec.c`,
  `libs/ocmedia/src/ocm/opusdec.c`); libavc encodes the pictures, an IDR every two seconds;
  LAME encodes the sound after the Opus pre-skip. `ocm_mp4_export_*` writes the file
  as it goes, `ftyp · mdat · moov`, with an edit list that skips the MP3 encoder's
  and decoder's delay so the sound starts with the picture.
- **What it costs.** One transcode at a time on the export worker
  (`libs/openchimed/src/ocd/export_worker.c`), below the daemon's other work and never while
  read-aloud renders; ten seconds of 1080p take about two on a desktop core, and
  the transcode peaks under 96 MB. The copy is stored as a blob and recorded in
  `exported_video`, so the next request is served from it; it is reclaimed first
  under storage pressure and deleted with its video.

## 10b. Transcripts and captions

A video message recorded where the workspace offers voice input (the daemon
sends `STT_INFO`) gets a **transcript**, made through the workspace's own
recognizer before the message is sent, so the daemon never parses MP4 or
decodes Opus.

- **Making it.** The recorder keeps the microphone alone, at 16 kHz mono, on the
  video's timeline (`ocv_rec_result.speech`; the computer's sound is not in it).
  While the take is reviewed, voice input's segmenter cuts it into segments of
  speech, each with where it began, and the client sends each through the STT
  frames in **transcript mode** (`OCW_STT_MODE_TRANSCRIPT`): the words come back,
  for no composer, and nothing is posted. **Send** waits for the words, up to 15
  seconds ("Transcribing…"), then posts with what came back. With no recognizer,
  nothing is sent and the message has no transcript.
- **What it is.** Lines of `<start ms>` TAB `<text>`, in time order, at most 64
  KiB (`oca_transcript_build`). It is uploaded after the video as a `text/plain`
  file, named by `ATTACH_MEDIA_SET`'s `transcript_id`, which also carries its
  text. The daemon holds the upload to the poster's rules (§6.1) and keeps it
  as it keeps the poster: shared while its video is, collected with it. It
  indexes the words, without the times, for search under the video's id,
  as a snippet's are; a hit reads "Video message, in transcript: …". Deleting
  the message removes them.
- **Reading it.** The attachment entry carries `transcript_id`. Under the video
  a **Transcript** row opens its lines, each with when it is said. While the
  video plays, the line being said shows as a **caption** over the bottom of
  the picture, for up to six seconds after it began. **CC** beside the volume
  turns captions off and on; they are on at first, and the choice is the client
  setting `vm_captions`.

The terminal client shows neither: it never plays media (ARCH-75).

## 11. Tests

| Where | What it proves |
|---|---|
| Full suite — media | MP4 write-then-read gives the same samples and timestamps; a recorded file reads back as one VP9 and one Opus track with the right duration; the demuxer survives random and mutated input; VP9 round trip on the synthetic pattern is above 35 dB PSNR and decodes the frames in order; an Opus chirp round-trips aligned to the encoder's look-ahead; a synthetic recording stopped by the cap is the cap's length ± one frame, with its audio and video tracks within a frame and an Opus block of each other, and a JPEG poster from a keyframe at or after 1 s; stopping early and closing mid-recording both finish cleanly; a denied source is reported as denied; the player presents every frame of a normal play, lands seeks on keyframes, and under a slow decoder drops frames and catches up to the next keyframe |
| `make test` — daemon | every `ATTACH_MEDIA_SET` refusal; the poster survives the orphan sweep while its video is live, is collected once the video's message is deleted or the video was never sent, and is reclaimed in the same pass as its video; the media row on SEND, backfill and the Files listing; `has:video`; the media fields on `BROADCAST`, `THREAD_REPLY` and `FILE_ENTRY` and the new frames round-trip; two clients over the wire — one posts, the other receives the fields and fetches the poster |
| Full suite — client core | a video post completes through the queue while a thumbnail fetch is in flight; progress, cancel, a video download above the inline limit, preview text |
| `make test` — screen recording | a frame view and the camera box's geometry in every corner; the screen front end delivering 30 fps from a screen that changes five times a second, all one size, fitted; a synthetic screen recorded with the camera boxed into each corner, found there by colour in a decoded frame and absent from the opposite corner; a window with no camera and no box; the window going away mid-take (kept) and before the first frame (refused as gone); the capture refused; the computer's sound mixed with the microphone, and — the microphone hearing only the echo — present once, not twice |
| `make test` — export | the H.264 + MP3 writer; the render and worker with stub codecs; the cache; a daemon with export off, on without codecs, and on (§10a) |
| `make test` — canceller | the ERLE harness at 48 kHz on the 16 kHz band, on the same rooms as voice input's (§4.2) |
| By hand, once | a real camera and microphone: permission prompts, switching devices, a full five-minute recording, CPU use; a narrated screen recording with the camera in each corner, watched back |
