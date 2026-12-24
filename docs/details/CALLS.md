# OpenChime — Calls

How people talk to each other by voice: how a call is started, found, joined and ended,
what Calls home and a call's page show, how the audio is encrypted end to end so that
neither the daemon nor its relay can hear it, how a screen is shared in a call (§6), how
people see each other's cameras (§7), and how a call is recorded and its transcript kept
(§8). Cross-referenced from [ARCHITECTURE.md](../ARCHITECTURE.md) (ARCH-73,
ARCH-86, ARCH-113), [REQUIREMENTS.md](../REQUIREMENTS.md) (§6.2, §6.3, REQ-150–152, REQ-160, REQ-301–306),
[PROTOCOL.md](./PROTOCOL.md) (§5.17) and [AUDIO.md](./AUDIO.md) (the media engine and echo cancellation).

The client is the Win32 GUI, and the same application in a browser ([WEB.md](./WEB.md)), which has no
UDP and carries a call over its connection (§4); the TUI lists calls and shows their pages
and chats, but has no audio to join one with.

---

## 1. The model

A **call is an object of its own** (ARCH-73): a row in `calls` with its id, its
**subject**, who started it, the conversation it was started from (none for one started
from Calls home), when it started and ended, and how it ended ([SCHEMA.md](./SCHEMA.md) §3bz). Its id is
the call's everywhere: in every call frame, in the HPKE info its keys are sealed under, in
the history and on its page.

- **Who it is for.** A call has **invitees**: whoever its starter asked, whoever anyone in
  it asked since, and the starter. Only an invitee may join it, see it in Calls home, open
  its page, read its chat, play its recording or read its transcript; `CALL_STATE` goes to
  invitees alone. Being a member of the conversation it was started from gives nothing.
  There is no ringing and no answering: a call is **there**, listed for its invitees, until
  it ends.
- **Starting.** Every call starts from **New Call**, one dialog wherever it is opened from
  (§2): the Calls panel's **New**, the sidebar's **+**, a conversation's call button and
  Ctrl+Shift+L. From a conversation it opens with the subject the conversation suggests — a
  channel's name, or "Call with" and who a DM is with — and its people asked, as many as the
  call holds, the most recently active first. A subject left blank becomes "Call with" and
  the people asked. It is at most `OCW_CALL_SUBJECT_MAX` (200 bytes), and anyone in the call
  may rename it. A channel can keep starting a call from it to its managers and admins,
  or to nobody (REQ-301, `call_policy`); a start it does not allow is refused
  `CALLS_RESTRICTED`, and the header's call button is not shown to whom it refuses.
- **The call's message.** A call started from a conversation posts one message there,
  readable by any client ("alice started a call: Weekly review"), which carries the call's
  id: a client draws it as the call's **summary card** (§2), which follows the call — who
  is in it and **Join** (**Open** once you are in it) while it runs; who took part, for how
  long, the recording's **Play** and **Details** after. It notifies nobody (the invitation
  does that) and is edited in place as the call goes. A call started from a thread
  (`CALL_START`'s `from_thread`) posts that message in the thread, as a reply to its
  root, and nothing in the main scroll; the thread pane's call button starts one, with
  the thread's people asked and its first message as the subject. A call started from
  the Calls panel posts nothing anywhere.
- **The call's chat.** Every call has a conversation of its own, made with it: a DM in
  kind, marked with the call's id, its members the call's invitees and participants. No
  conversation list shows it; it is reached from the call view and the call's page.
  Messages, files and search work in it as in any conversation, and its messages notify as
  a group DM's do. The recording, once made, is a message in it (§8).
- **Invitations** are listed in Calls home and notified as a mention is (a toast on the
  desktop, a push on a phone), through the same decision a message takes (ARCH-103): a
  muted conversation, the notification schedule and a pause silence them. An invitation
  lasts until it is taken, declined, or the call ends.
- **Inviting more.** Anyone in the call may invite anyone in the workspace, within the cap;
  an invitee is a member of the call's chat from then.
- **Ending.** A call ends when the last person leaves, or when its **starter ends it** for
  everyone; one the daemon stopped with is ended, as `stopped`, when it next starts.
- **The record.** Each person's stays (a join to its leave; a reconnect inside the held seat
  is the same stay), each invitation and its answer, and the timeline — cameras, shares,
  recordings and renames, each with who and when — are kept, and are the call's page.
- **Missed calls.** A call you were asked to, never joined nor declined, and that is over is
  in your history as **missed**, and marked on the sidebar's Calls row until you open the
  Calls panel; when you last did is kept with the preferences, so a missed call is marked on
  every device until it is seen on one. Nothing is written in the conversation for it.
  Missed-call lines stored before calls had records still read as they did.
- **The cap.** At most ten people in a call (`OCD_CALL_MAX`; development mode may set
  `OPENCHIME_DEV_CALL_MAX`, 2 to 32). A join or an invitation past it is refused with
  `CALL_FULL`. The Recorder (§8) is not counted. In a public demo a call ends after twenty
  minutes, and each person may join thirty a day ([AUTH.md](./AUTH.md) §8.12).
- **One call at a time.** A connection is in at most one call; joining another leaves the
  first. A user is in a call from one device: joining from a second moves them.
- **Losing the connection is not leaving.** The daemon holds a disconnected participant's
  seat for 15 s, and the client gets back into the call by itself — after a reconnect, a
  sweep, or its media path moving — saying "Reconnecting to the call…" meanwhile, and
  "Lost the call" if it cannot (§4). A call whose members all lose their connection at
  once is still there when they come back.

What happens in a call is held by the net loop in memory, as presence is (ARCH-67); what a
call **was** — its row, its people, its timeline, its chat, its recording and transcript —
is in the database, and stays after a restart.

## 2. Calls home

One Calls panel, one New Call, one pre-join screen and one call record: whichever way a
person comes to a call, it is the same place, and the same words.

**The sidebar** has a **Calls** row above Channels and Direct messages, with how many calls
are going on that you were asked to (accented while one waits for your answer), a mark for
missed calls not yet seen, and **+**, New Call. A conversation with a call going on that was
started from it carries a phone beside its name, as it would a count.

**The Calls panel** (Calls home) is one scrolling list:

- **Active** first, its heading staying in view while the rest scrolls: each running call
  you were asked to, with its subject, who is in it (up to three faces), for how long, the
  recording mark when it is recorded, and **Join** (accented while you are asked) and
  **Decline**, or **Open** once you are in it;
- then **Past**, newest first, under date headings — Today, Yesterday, This week, then by
  month — each row with up to three faces of who took part, its subject, when and for how
  long, the recording mark, and missed calls drawn as missed with **Call back**, which
  opens New Call with the same people and subject. Older calls load as the list scrolls;
- **All**, **Joined** and **Missed** filter it, and **New** at the top opens New Call.

Selecting a call opens its **page**: beside the list on a wide window, in place of it on a
narrow one, with **Back**.

**New Call** is one dialog. It has the **subject**, a **search** that adds people, user
groups and conversations (a group or a conversation adds everyone in it) as chips — a chip's
× takes its person off — and, under it, **suggestions**: the conversation's people, then
those called recently. A **counter** stands against the call's cap and refuses past it,
saying how many the call holds. Beside it a **preview** of the camera and the microphone's
level, with the microphone, speaker and camera pickers. From a conversation it opens filled
in, with nothing focused but **Start**, so Enter starts the call. In a call, **Invite** opens
it to invite: **Invite** asks who is picked into the call going on.

**The pre-join screen** comes before every join — from the panel, the card, the banner, the
call view and an invitation's toast. It says who is already in the call and whether it is
end-to-end encrypted or being recorded ("This call is being recorded.", §8.4), shows a
preview of the camera with the microphone's level and the microphone, speaker and camera
pickers, and lets you join with the microphone off and the camera on or off. Nothing of yours
is sent until you press **Join**, and **Cancel** leaves you out. A camera that cannot start
is said there; the camera cannot be turned on, and you join with audio only.

**In the conversation** a call was started from, its **summary card** is the way in. While
the call runs: its subject, who is in it, for how long and **Join** (**Open** once you are
in it). After: who took part, for how long, the recording mark and **Play** when it was
recorded, and **Details**, its page. While it runs, a banner under the header says who is
in it and for how long, with **Join** (**Open** once you are in it) and, when you were
asked, **Decline**. The header's phone button says what it will do on hover — "Start a
call" or "Join the call"; pressed with no call going on, it opens New Call.

**The recording mark** is one red mark wherever a recording shows — the call view, the strip
while in a call elsewhere, the Calls panel, the summary card and the call's page. While a
recording goes on it names who started it ("alice is recording", "You are recording"), from
`CALL_STATE`'s `rec_by`, and in the call it marks, **Stop** is on it; over, it says
"Recorded".

**The call view** shows the call's subject and how long it has run, and the roster: each
person's card, sized to fill the stage, with their avatar, a ring while they speak (the
accent colour, not the presence dot's green), a mark when they are muted, and a volume for
each, with its value as a percentage. The call's chat — its messages and composer — is in a
panel on the right, open by default and folded away with **Hide chat**; **Details** opens
the call's page. While the call is recorded the recording mark is at the top right of the
stage, for everyone in it and everyone asked, and **Record** (§8) — **Stop recording** while
it is — is beside Details where the daemon records calls. **Self-view** shrinks your own
picture to a corner of the stage, hides it, or shows it among the others again; the choice
is kept with the preferences. The controls are one bar:
**Mute** (with the microphone's level on it, and a tooltip saying "You are currently muted"
or "You are currently not muted", and Ctrl+Shift+M), **Camera**, **Share screen**,
**Invite**, **Settings** and **Leave**; **End for everyone**, for the starter alone, sits
apart at the far end and asks for confirmation before it ends the call. Where the bar is
short, Camera, then Share, then Invite and Settings show their icons alone, and End for
everyone says "End"; each keeps its full name for a screen reader. **Settings** opens a
panel holding the **microphone**, **speaker** and **camera** pickers, the microphone's level
and **Noise suppression**.

**A screen reader is told**, once each, when a recording starts ("alice started
recording") or stops, when someone joins or leaves the call you are in, and, joining a
recorded call, that it is being recorded and by whom.

**The call's page** — from a row in the Calls panel, Details in the call view, or the
summary card once the call is over — shows its subject and when it ran, then, in this
order: the **Recording**, each with the recording mark, who started it, its length and
**Play**, which plays it as a video message is played (or that it is being made, or could
not be); **Who was there when**, a strip with a bar for each person across the call's
length and the recording's span marked over them; **People**, each with when they were in
it; **Asked, and not in it**, with who declined; the **Timeline**; and the **Transcript**,
line by line with who said it and when, a page at a time. The call's chat is beside it, as
beside the call. A page of a call still going on offers **Join** or **Open the call**.

**Cameras** (REQ-160, §7). **Camera** turns yours on and off; while it is on the button is
filled and says **Stop camera**. Your own card shows it at once, mirrored as a mirror shows
a face, and the others see it once the roster marks it on. A card with its camera on shows
the picture, filling the card and cropped to it, with the name and the volume on a band
across its foot, the speaking ring round the card and the mute mark in its corner; with it
off, the card is the face it always was. A camera the system blocks, that is missing, or
that another app holds is said in the words the video recorder uses ("Windows is blocking
camera access for OpenChime.", "No camera was found.", "The camera is in use by another
app."), on the bar's hint line and as a notice, and the camera stays off. **Speaker view**,
beside Hide chat, shows whoever is speaking large, staying until someone else speaks, and
everyone else in a strip of tiles under them; **Grid view** goes back; the choice is
remembered with the preferences. Under a shared screen the strip is tiles too, each a camera
or a face. The view takes only the cameras it draws — every card in the grid, the large one
and the strip's tiles otherwise, none while another view is on screen — and tells the relay
when that changes (`CALL_VIDEO_SUB`, §7.4). The controls are `call.camera`,
`call.camera.picker`, `call.layout` and `call.selfview` to a screen reader,
as every call control is. Above the bar is the push-to-talk hint, whatever route the audio
takes. Before joining the view shows who is in the call and **Join** (and **Decline** for an
invitation), which opens the pre-join screen.

**While in a call elsewhere**, a strip at the foot of the sidebar shows the call's subject and
its length — or who is sharing a screen — and the recording mark while it is recorded, with
Mute (and its tooltip), Leave, and a way back to the call view.

**Sharing a screen** (REQ-161): anyone in the call can share a screen or a window, up to
four at once. Each viewer sees one of the shares — the newest until they choose another
from the names above the stage, when more than one is shared. The others see it
on the call view's stage, fitted, or full screen, or at actual size, with each person in the
call under it by face and name and the ring on whoever is speaking; the sharer's view says
"You're sharing", with **Stop sharing** on that banner, and a bar and a green frame around
what is shared. §6 is the design.

**Keys.** Ctrl+Shift+M mutes and unmutes. Holding **Ctrl+Shift+Space** talks while muted
(push to talk) — voice input's chord; in a call the call owns the microphone, so the two
never compete. **Ctrl+Shift+S** shares your screen, or stops sharing it.

**Devices, noise suppression, the layout and self-view** are remembered with the other preferences:
the microphone, the speaker and the camera by a hash of their ids, so another machine,
which has other ids, uses its own defaults.

**Invitation toasts** carry **Join** and **Decline**, and the call sound.

**Every control has a name** for a screen reader: `sidebar.calls`,
`sidebar.calls.new`, `calls.new`, `calls.filter.all`, `calls.filter.joined`,
`calls.filter.missed`, `calls.row.<id>`, `calls.join.<id>`, `calls.decline.<id>`,
`calls.callback.<id>`, `callpage.back`, `call.msg.<id>`, `call.msg.<id>.play`,
`call.pick.<user>`, `call.pick.group.<id>`, `call.pick.conv.<id>`, `call.pick.chip.<user>`,
`prejoin.mic`, `prejoin.camera`, `call.page`, `call.record`, `<where>.recmark.stop` (`call`,
`strip`, `home`, `card` or `page`), `call.selfview`, `call.rec.join`, `call.rec.cancel`,
`callpage.join`, `callpage.chat`, `callpage.play.<recording>` and
`callpage.transcript.more`, beside the call view's own. New Call's and the pre-join
screen's Start, Invite, Join and Cancel are the dialog's buttons.

**The terminal client** takes part in calls, audio only (`libs/octui/src/ocui/call.c`):
it plugs the same engine into the core as the desktop app does, so it is in the
same encrypted calls. **Start a call**, from a channel's actions or the launcher,
asks what it is about and then lists the conversation's people, ticked, up to the
call's cap. An invitation shows as "bob is calling: Lunch plans." with Ctrl+Y to
answer and Ctrl+N to decline; a call going on is joined from its conversation's
actions, or from its page with `j`. In a call the status line is the call: its
subject and time, who is in it, who is speaking and who is muted, and who is
sharing a screen, whose picture a terminal does not show (ARCH-75). Ctrl+U mutes
and unmutes, Ctrl+D held talks while muted, and Ctrl+E leaves. A terminal never
says a key was let go, so Ctrl+D is held while its repeats come
([VOICE-INPUT.md](./VOICE-INPUT.md) §2a). A recorded call says so and sends
nothing until Ctrl+Y. The microphone and speaker are the system's defaults, and
the call has the microphone: voice input waits until it is over. The call goes on
while another workspace is on screen. It also lists past calls: **Calls**, from the launcher,
is the history, newest first, with each call's subject, when, how many were in it and
whether it was missed, recorded or has a transcript; Enter opens its page — its people and
their times, its recordings, its transcript (**m** for more) — and **c** opens its chat as
any conversation is opened.

## 3. The microphone and the media engine

A call owns the microphone, as voice input and the video recorder do; the device layer
refuses a second capture (ARCH-112). Joining a call stops voice input and closes the video
recorder.

The engine is [AUDIO.md](./AUDIO.md)'s design, in `libs/occall/src/occ/`:

- **16 kHz mono, 20 ms frames**: echo canceller (`ocv_processor_speex`) against the call's
  own mix, then speexdsp's noise suppression and gain (switchable), then the mute /
  push-to-talk gate; Opus VoIP at 24 kbit/s with in-band FEC and DTX; a keep-alive at least
  every 5 s; an adaptive jitter buffer per sender (40–240 ms); a soft-limited mix. [AUDIO.md](./AUDIO.md)
  §4 has the detail.

## 4. Signaling

[PROTOCOL.md](./PROTOCOL.md) §5.17 has the frames. Every call frame names the call by its id. In short:

- `CALL_START {from channel, subject, device key, codecs, invitees}` — start a call, from a
  conversation or none, asking the invitees; the starter is in it.
  `CALL_JOIN {call, device key, codecs}` — join one you were asked to. `codecs` says which
  video codecs the joiner can decode.
- `CALL_JOINED` to the joiner: the relay's port, the joiner's media token and slot, the
  call's id, starter, start time and epoch, and every participant with their device key.
  `CALL_ROSTER` to the others: the participants and the epoch, on every change.
- `CALL_INVITE`, `CALL_DECLINE`, `CALL_END` (the starter only), `CALL_LEAVE`;
  `CALL_SUBJECT {call, subject}` renames it.
- `CALL_SHARE {call, on}` — start or stop sharing a screen; up to four at once.
- `CALL_SHARE_SUB {call, sharer}` — whose share the relay sends this participant (§6).
- `CALL_CAMERA {call, on}` — turn this participant's camera on or off; the roster
  marks whose are on (§7.5).
- `CALL_VIDEO_SUB {call, all, users}` — whose cameras the relay sends this
  participant (§7.4).
- `CALL_RECORD {call, on}` — start or stop recording it (§8).
- `CALL_STATE {call, subject, from channel, chat, starter, started, participants, invited,
  sharer, flags, ended}` to every invitee and every participant on every change, and at
  sign-in for each call they are asked to: what Calls home lists. `flags` says whether it is
  recorded.
- `CALL_HISTORY` / `CALL_HISTORY_PAGE`: a page of this user's calls; `CALL_DETAIL` /
  `CALL_PAGE`: one call's page; `CALL_DELETE` / `CALL_DELETED`: an admin deletes a call's
  transcript or a recording.
- `CALL_KEY` / `CALL_KEY_FOR`: sealed media keys (§5), forwarded unread.

The cap rides on `WORKSPACE_INFO` (`call_max`), so the picker knows how many to tick; and
`CAPABILITIES` names `calls` while the relay is up to carry them, so a client shows no call
control a daemon cannot back, and `call-recording` where calls may be recorded (§8).

**The call's message** is a message whose **kind** is *call event* ([SCHEMA.md](./SCHEMA.md)
`messages.kind`) and whose `call_id` names the call, written by the daemon with a readable
body ("alice started a call: Weekly review", then who took part and for how long once it
is over), edited in place as the call goes. It is not searchable, not read aloud and never
notifies. ARCH-90 excludes system messages; this is the one kind it admits. Missed-call
lines from before calls had records are the same kind with no call.

**The relay** runs in the daemon's event loop (ARCH-18/31): it forwards opaque payloads
tagged with the sender and never decodes them — audio, a shared screen and the viewers'
requests alike. What it forwards is ciphertext. When its silence sweep drops a participant
the loop removes them from the call so the roster stays honest, and tells that participant,
if its connection is still open, with a roster without it.

**Getting back in** ([PROTOCOL.md](./PROTOCOL.md) §5.17, `libs/ocapp/src/oca/callsig.c`). A device put out of a call
by anything but its own act stops its media — its token is dead — and remembers the call:

- **its connection dropped:** once a connection signs in again, it rejoins if the sign-in
  `CALL_STATE` still lists the call, and gives up if the call ended, another took its place,
  or none is reported within 5 s;
- **a roster without it:** if the roster names its user on another device, it moved there
  and is out; otherwise it was swept, and it rejoins at once;
- **its media path moved:** the engine reports UDP that worked going quiet for 12 s ([AUDIO.md](./AUDIO.md)
  §4), and it rejoins for a fresh token, which the relay binds to the new address.

The first rejoin goes at once, and each later one waits a delay doubling from 1 s to
30 s (`OCA_CALLSIG_BACKOFF_*`), reset once the device has held its place for 30 s; the
call view counts the wait down ("Reconnecting… next try in 8 s"). There is no overall
limit: it stops when it is back in, when the call ends or is not reported within 5 s of
signing in, or when the person leaves. A rejoin refused because the call is full is tried
again on the same backoff, since a seat can open, and the refusal is not shown; any other
refusal ends it. A camera that was on when it was lost is turned on again once back in
(`CALL_CAMERA`); a screen share is not resumed.
Leaving while getting back in stops it, and a client closing on purpose sends `CALL_LEAVE`
first. Each rejoin is an ordinary join: a new epoch, new keys (§5.3). A participant whose
network passes no UDP carries the same packets over its connection (`CALL_MEDIA`, offered
as `calls-tcp`; [PROTOCOL.md](./PROTOCOL.md) §5.17, [AUDIO.md](./AUDIO.md) §4), and the relay forwards between the two
transports; nothing about the encryption changes, since the packets are the same.

## 5. End-to-end encryption

The daemon and the relay can **never** hear a call. Every packet is encrypted by the
sender's device with a key only the other participants' devices hold.

### 5.1 Pieces

- **SFrame** (RFC 9605) encrypts each packet, suite **AES_128_GCM_SHA256_128** (`0x0004`).
- **HPKE** (RFC 9180) in **Auth mode** — `DHKEM(X25519, HKDF-SHA256)`, `HKDF-SHA256`,
  `AES-128-GCM` — carries each sender's key to each receiver. Auth mode authenticates the
  sender's static key as well as encrypting to the receiver's, so a key cannot be forged
  in another participant's name without that participant's private key, and no signature
  scheme is needed.
- Both over **mbedTLS** (X25519, HKDF, AES-GCM, CTR-DRBG), already vendored. Secrets are
  wiped when done with; comparisons of authentication data are constant-time (mbedTLS's).

### 5.2 Device keys

Each client device holds an **X25519 key pair per workspace**, made on the first call and
kept in the OS credential store beside the session token (`libs/ocapp/src/oca/store.c`); a client
with no store (ARCH-88) makes one for the session. The **private key never leaves the
device.** The public key rides on `CALL_JOIN`; the daemon keeps it for the length of the
participation and hands it to the others in `CALL_JOINED` and `CALL_ROSTER`.

### 5.3 Media keys and epochs

The daemon numbers the call's membership: the **epoch** starts at 1 and goes up by one on
every join and every leave, and when a participant's connection goes and its seat is held.
On each epoch every participant device:

1. makes a fresh random 16-byte SFrame **base key**, used only by it, only for this epoch;
2. **seals** it to every other participant's device key with HPKE Auth mode (its own
   device key as the sender's), with

   ```
   info = "OpenChime call key v1" ‖ call_id(u64) ‖ epoch(u32)
          ‖ sender_user(u64) ‖ recipient_user(u64)
   ```

   and an empty AAD, so a sealed key opens only for that call, that epoch, that sender and
   that recipient;
3. sends the sealed copies in one `CALL_KEY`. The daemon checks that the sender and every
   recipient are in the call and forwards each copy as `CALL_KEY_FOR`; it cannot open them.

A receiver opens a `CALL_KEY_FOR` with its own private key and the **sender's device key
from the roster**, for the epoch it names. It installs a key only for the current epoch or
the one before — a key can cross a roster on the way — and only once per (sender, epoch):
a replayed or stale copy is ignored.

**Switching.** The sender keeps encrypting with its previous key for **1 s** after the new
epoch, so receivers have the new one before it is used, then switches. Receivers keep a
sender's previous key for **5 s** after the switch, for packets in flight, then wipe it.
A joiner is never given a previous key, so it hears the others from the end of their
grace — about a second after joining — and not before; the test that measures a join
counts those packets and requires none after.

### 5.4 Packets

Each packet is an SFrame ciphertext: the SFrame header (KID, CTR), then the AES-GCM
encryption, with the header as AAD, of a plaintext whose first byte is its **type**:

| Type | Then |
|---|---|
| 0 audio | the frame number (u32) and the Opus packet |
| 1 state | one byte: bit 0 muted, bit 1 a hand raised, bit 2 be right back (§5.8) |
| 2 video | a fragment of a shared screen's frame (§6.5.2) |
| 3 control | a viewer's NACK, keyframe request or report, to the sharer (§6.5.3), or a watcher's to a camera's sender (§7.3) |
| 4 camera | a fragment of a camera's frame (§7.2) |
| 6 react | one byte: a reaction, an index into 👍 ❤️ 😂 🎉 👏 😮 (§5.8) |

Every type is sealed under the same key with the same counter, so the counter never
repeats however the types interleave.

- **KID** = `epoch << 8 | slot`, where the **slot** (0–255) is the number the daemon gives a
  participant for as long as they are in the call. A KID therefore names one sender's key
  for one epoch.
- **CTR** is the sender's packet counter, restarted at 0 with each new key. Every key is
  random and used by one sender, and a counter never repeats under one key, so a (key,
  nonce) pair is never reused (RFC 9605 §4.4.1).
- The SFrame key and salt are derived from the base key as RFC 9605 §4.4.2 says.

The relay's framing is `token ‖ seq ‖ stream ‖ payload` in, `sender ‖ seq ‖ stream ‖
payload` out, with the SFrame ciphertext as the payload. Its 16-bit `seq` is
unauthenticated and not used: the jitter buffer orders by the frame number inside the
encryption, and loss is counted from the authenticated CTR. **`stream`** says which of
the sender's streams a packet is on — 0 audio (types 0, 1, 3 and 6), 1 a shared screen
(type 2), 2 a camera (type 4) — in the clear, because the relay acts on it: it sends a
camera's packets only while that camera is on and only to those who take it (§7.4). It
is the SFrame **metadata**, authenticated with the header, so a relay that relabelled a
packet would have it dropped by every receiver; and a receiver drops a packet whose type
is not its stream's, so a camera cannot ride the audio stream past the subscriptions.

A receiver drops a packet whose KID it has no key for, whose authentication fails, or whose
CTR is older than a **1024-packet window** or already seen in it (replay).

### 5.5 What it guarantees

- The daemon, the relay and the network cannot decrypt any audio, any shared screen, or
  any camera.
- A packet altered or replayed on the way is dropped.
- **Someone who leaves** cannot decrypt what is said after they leave — past the 1 s grace
  in which the others still use the previous epoch's key (and the relay stops forwarding
  to a leaver at once).
- **Someone who joins** cannot decrypt what was said before they joined. A rejoin is a
  join: nothing said while a device was out is decryptable to it, and a seat held for a
  disconnected device receives nothing — its token is revoked at the disconnect.
- **Unless it is recorded** (§8): while a participant records it, the Recorder is in it and
  the daemon can read it, from the epoch it came in at to the one it left at, and everyone
  in it is shown so. A call nobody records stays end to end encrypted throughout.

### 5.6 What it does not

- **Nobody joins from a phone line.** A participant dialling in over the PSTN or
  SIP would reach the call through a gateway that hears the audio, so the call could
  not stay end-to-end encrypted; joining by phone is excluded ([REQUIREMENTS.md](../REQUIREMENTS.md)
  REQ-318).
- **The daemon hands out the device keys.** A daemon that substituted its own key for a
  participant's could sit in the middle of the key exchange. Detecting that needs a
  **safety words** the people can compare, and there are none: the
  guarantee holds against a daemon that follows the protocol and against everything
  between the daemon and the devices — the network, the relay, a copy of its memory or
  database — but not against a daemon that has been altered to attack its own users.
- **Metadata is visible to the server**: who is in which call, when, and the timing and
  sizes of their packets — and which stream each packet is on, so who is sharing a
  screen and whose camera is sending, though never what is in either (§7.4).
- **Within a call**, every participant holds every sender's key, so a participant could
  forge audio in another's name (RFC 9605 §9.5). The KID is bound to a slot, and the
  receiver checks that it agrees with the sender the relay names, which stops a forgery
  through the relay — not a malicious participant who also controls the relay.

### 5.7 Tests

`tests/test/e2e.c` checks both constructions against the RFC test vectors (RFC 9180 A.1.3,
Auth mode; RFC 9605 C.1 headers and C.3 suite 0x0004), and then what the vectors do not
cover: tampering, a wrong key or another sender, another info or aad, low-order keys, the
replay window. The client end-to-end test, which runs the switches between epochs, (`tests/test/client_core.c`) taps the relay and checks it sees only
ciphertext, and that after a participant leaves every packet is under an epoch it was
never given a key for; and a shared screen crosses it as SFrame too (§6.9).

### 5.8 Signals: a hand, a reaction, be right back

What a person says in a call without speaking travels in its own packets, inside
SFrame like every other, so the daemon and relay see nothing of it and needed no change
(`libs/occall/src/occ/engine.c`, the pieces in `share.c`).

- **State** (type 1) carries flags: muted, a **hand raised**, **be right back**. It is sent
  at once when one changes, and about once a second while any holds -- from the
  microphone's loop while muted, otherwise from the engine's viewing thread, so it does
  not depend on the microphone. A receiver holds each flag 2.5 seconds past the last
  state that said it, and keeps when a hand went up: raised hands come first among the
  people in the call view, in the order they went up, each with a hand, and the others are
  told "<name> raised their hand".
- **A reaction** (type 6) is one of six, shown over the sender's tile for 3 seconds; a
  sender sends at most one a second ("One reaction a second." when held back).
- **In the call view** the bar has **React**, whose menu holds **Raise hand** (or Lower
  hand), the six reactions and **Be right back** (or I'm back); a ✋ button for the hand
  sits beside it when the bar has room. Ctrl+Shift+H raises or lowers the hand.

## 6. Screen sharing

What screen sharing is and is not, why it rides the call relay unchanged, the
codec, and the transport built on top of it — fragments, loss recovery and rate
control. Cross-referenced from [ARCHITECTURE.md](../ARCHITECTURE.md) (ARCH-86, ARCH-87) and
[REQUIREMENTS.md](../REQUIREMENTS.md) (§6.3, REQ-161). Cameras use the same transport and are §7. Recorded
**video messages** are a separate design with no real-time path:
[VIDEO-MESSAGES.md](./VIDEO-MESSAGES.md).

### 6.1 Why it is in scope at all

Screenshare is the one video-shaped feature with a clear, bounded work-chat
justification: showing someone an error, a diff, a design, or a spreadsheet.
Both reference products ship it — Slack in huddles, Pumble in its paid
tiers. It buys **parity, not differentiation**.

### 6.2 Scope

| In scope | Out of scope |
|---|---|
| One participant shares a screen or window; the others view it | A camera — that is §7, and may run beside a share |
| View-only for the viewers | Remote control of the sharer's machine |
| Screen audio is **not** captured; voice rides the call's audio | Recording the share |
| **Up to four sharers at once**; each viewer sees the one they choose, the newest at first | Remote control — it would hand the sharer's machine to someone else |
| | Drawing on someone's share |

Sharing is part of every call: there is no switch to turn it off. What bounds its
cost is the bitrate ceiling (§6.6).

### 6.3 It rides the existing relay unchanged

**The relay never decodes anything.** It forwards opaque payloads tagged with the
sender (`libs/openchimed/src/ocd/audio.h`), and a share's packets relay exactly as audio's do, on the
share's stream (§5.4). So screenshare needs **no server-side codec** (ARCH-86); the
daemon stays free of libvpx as it is of libopus. A
participant whose network passes no UDP sends and receives the share over its
connection, as its audio (`CALL_MEDIA`, [AUDIO.md](./AUDIO.md) §4), and nothing about the share
changes: a packet the daemon drops rather than let a backed-up connection grow is
recovered by the same resend and keyframe requests as a lost datagram.

The same property has a hard consequence:

> **There is no transcoding fallback, and there cannot be one.** A conventional
> media server bridges participants that disagree on a codec by decoding and
> re-encoding. ARCH-18/73 forbid the server touching the payload at all. A call
> can contain a macOS client and a Windows client simultaneously, so if two
> clients disagree on the codec **the call simply does not work**.

That makes the codec a **wire contract** (ARCH-87), carried on `CALL_JOIN` (§6.7).

The relay does drain its socket in batches and asks for a 4 MB socket buffer each
way, since a keyframe arrives as a burst of a hundred packets or more.

### 6.4 Codec — VP9 via libvpx (ARCH-87)

**Exactly one mandatory codec: VP9, encoded and decoded with libvpx
(BSD-3-Clause), with screen-content tuning enabled** — the libvpx the video
recorder already links ([VENDORS.md](./VENDORS.md)).

Why VP9:

- **Permissive licence.** BSD-3-Clause.
- **Royalty-free in practice.** Google's patent grant; the MPEG-LA VP8 pool
  settled in 2013. Contrast **openh264**, whose BSD licence covers only the
  binaries **Cisco itself distributes**; **x264/x265 are GPL**.
- **Identical on every client by construction.** One C source built for every
  platform — what §6.3's no-transcode constraint requires.
- **Screen-content tuning.** `VP9E_SET_TUNE_CONTENT` = `VP9E_CONTENT_SCREEN`
  keeps text's hard edges sharp at low bitrate. An unreadable share is the one
  failure screenshare cannot have.
- **Decode is cheap.** One participant encodes; N decode.

**Rejected alternatives**, recorded so they are not relitigated:

| Option | Why not |
|---|---|
| **Platform-native codecs** (Media Foundation, VideoToolbox, MediaCodec) | Fatal under §6.3: a Mac and a Windows client in one call must interoperate, and the server cannot bridge them. |
| **openh264** | Patent grant covers only Cisco-distributed binaries. |
| **x264 / x265** | GPL — fails the licence posture. |
| **FFmpeg / libavcodec** | An enormous dependency for one codec. |
| **AV1** (SVT-AV1 + dav1d) | The best screen-content option and royalty-free, but realtime software encode is materially harder. **The designated successor**: a client says which codecs it can decode (§6.7), so a second codec can arrive without a flag day. |
| **VP8** | Cheaper CPU, but no screen-content tuning. |

The encoder (`ocm_vp9enc_open_share`) is realtime, `cpu-used` 8, CBR at the
bitrate rate control sets (§6.6), with each frame's duration taken from the time
since the one before — a share's frame rate varies — and **keyframes only when
asked for**: the loss recovery below decides when one is needed.

### 6.5 The media path

Everything below is in the client, inside the call's encryption. The pure rules —
fragmenting, reassembly, NACK, PLI, rate — are `libs/occall/src/occ/share.c`
(`libs/occall/src/occ/share.h`), with no sockets or threads; the call engine
(`libs/occall/src/occ/engine.c`) runs them.

#### 6.5.1 Packets

Every call packet's plaintext starts with a **type** (§5.4):

| Type | Plaintext after the type byte |
|---|---|
| 0 audio | `frame(u32) ‖ opus` |
| 1 state | `flags(u8)` — bit 0 muted |
| 2 video | `frame(u32) ‖ frag(u16) ‖ nfrags(u16) ‖ flags(u8) ‖ width(u16) ‖ height(u16) ‖ bytes` |
| 3 control | `target(u64) ‖ kind(u8) ‖ body` |

All four are sealed under the sender's SFrame key for the epoch with **one
counter across the types**, so a nonce is never reused. Nothing new is added to
key exchange.

#### 6.5.2 Fragments

An encoded frame is split into fragments of at most **1100 bytes**, each its own
packet: with the 14-byte header, the SFrame overhead and the relay's framing, a
packet stays under the relay's 1300-byte datagram, behind a token of up to 32 bytes. A frame of up to 1024
fragments (1.1 MB) can be sent; `flags` bit 0 marks a keyframe. Frames and
fragments are numbered **inside the encryption**, so the relay's unauthenticated
16-bit `seq` is not used, as it is not for audio. Frame numbers carry on across a
sharer's shares, so a viewer tells an old share's stragglers from a new one's.

A viewer reassembles by frame number in 32 slots, tolerating reordering and
duplicates, and hands frames to the decoder **in order**. It starts at a keyframe,
and whenever frames were lost it starts again at the next complete keyframe.

#### 6.5.3 Loss recovery: NACK, then PLI

Control packets go from a viewer to the sharer, relayed to everyone and acted on
only by the user they name.

- **NACK** `{frame(u32), n(u16), frag(u16)×n}` — n = 0 means the whole frame. A
  viewer asks for fragments missing **60 ms** after their frame began to arrive,
  at most three times, and for a whole frame missing when a later one arrives.
  The sharer keeps **a second** of what it sent and sends the named fragments
  again.
- **PLI** `{}` — a keyframe, please. A viewer asks when a frame it needs is still
  incomplete after **300 ms** (it gives that frame up), when the decoder fails, and
  on arriving: a viewer who joins late waits 250 ms for the keyframe a new share
  starts with, then asks. At most one PLI per 500 ms from a viewer, and none while
  a keyframe is already arriving. The sharer sends a keyframe for a PLI **at most
  once a second**, and **every ten seconds** regardless.

#### 6.5.4 Rate control

Every **500 ms** each viewer sends a **REPORT** `{loss‰(u16), kbps(u32)}`: the
loss over that time, counted from gaps in the sharer's authenticated SFrame
counter, and the video bitrate received. The sharer's rate is what the
worst-placed viewer can take:

- any viewer losing **more than 5%** halves it (at most once a second);
- anyone losing more than 2% holds it;
- otherwise it grows by **a tenth a second**;
- between **150 kbit/s** and the built-in ceiling of **2500 kbit/s**, starting at
  1200.

A viewer who leaves the call stops holding the rate down.

#### 6.5.5 What is sent

The source is captured at up to **15 fps**, fitted inside **1920×1080** (**960×540** in a
browser, `ocg_plat_share_limits`). A frame
identical to the last one sent (a fingerprint of its pixels) is skipped, unless
half a second has passed: a still screen goes at **2 fps**, which is what lets VP9
sharpen it and costs almost nothing. Below 600 kbit/s the frame is fitted inside
**1280×720** instead, and back at the full size above 1000 — the gap keeps it from
flapping. A change of size reopens the encoder with a keyframe.

#### 6.5.6 The engine

In the call engine, beside the audio threads:

- a **share thread** while this device shares: capture → change check → fit →
  encode → fragments → sealed and sent;
- a **view thread** for the whole call: asks for what is missing, reports, takes
  whole frames in order, decodes, and publishes the newest picture for the
  frontend (`occ_call_engine_share_frame`).

A share starts in two steps. `occ_call_engine_share_start` opens the source (so a
refusal is known at once), and the frontend sends `CALL_SHARE` on; frames go only
once the daemon's `CALL_STATE` names this device the sharer. When a `CALL_STATE`
names someone else, this device's share stops.

### 6.6 Bandwidth

Screenshare bitrate is content-dependent, because a static screen produces
almost no inter-frame difference:

| Content (1080p) | Typical bitrate |
|---|---|
| Static slides, a document, an idle editor | 100–300 kbps |
| Scrolling code, dragging windows | 500 kbps – 1.5 Mbps |
| Full motion — video playback, animation | more than the ceiling allows |

The **ceiling of 2.5 Mbit/s** bounds each share, and there is one share per
call, so the relay's egress for a share is at most `2.5 Mbit/s × (N−1)` — about
22 Mbit/s for a ten-person call. That is what makes sharing safe to have on
without a switch. Full-motion video shared at the ceiling is watchable, not
smooth.

### 6.7 Signaling

[PROTOCOL.md](./PROTOCOL.md) §5.17 has the frames:

- `CALL_JOIN` carries **the video codecs the joiner can decode**, as bits
  (`OCW_CALL_CODEC_VP9` = 1); `CALL_JOINED` and `CALL_ROSTER` carry each
  participant's. Every client decodes VP9, so it is VP9; another codec is a
  new bit, used only when everyone has it.
- `CALL_SHARE {channel, on}` starts or stops sharing. The daemon keeps **up
  to four sharers per call**, in the order they began; a fifth is refused with
  `SHARE_LIMIT`. Someone not in the call is refused (`NOT_IN_CALL`); a stop from
  someone not sharing, or a second start, changes nothing.
- `CALL_STATE` carries everyone sharing and `sharer`, the newest (0 for
  nobody), so Calls home, the call view and every participant know who is
  sharing. A recording shows the newest share.
- **Which share a viewer sees.** The client core shows the share the viewer
  chose while that person shares, else the newest that is not its own. When
  that changes it tells the engine, which asks the new sharer for a keyframe
  at once, and sends `CALL_SHARE_SUB {call, sharer}`, after which the relay
  sends that participant that share alone. The share stream carries only a
  share's frames (its viewers' NACKs, keyframe requests and reports travel on
  the audio stream), so the relay filters it by stream and sender alone, as it
  does cameras. A participant starts with every share, and again on a rejoin.
- A sharer who leaves, disconnects, is swept by the relay, or rejoins stops
  sharing.

### 6.8 Client surfaces

**Windows** (`libs/ocgui/src/ocg/calls.c`), after Slack's huddles:

- **Share screen** beside Invite in the call view, and **Ctrl+Shift+S**, open the
  list of screens and windows — the video recorder's (`ocv_capture_list_screens`).
- **While you share**: a small bar at the top of the screen — "You're sharing …"
  and **Stop sharing** — and a **green frame** around what is shared, both kept out
  of the capture where Windows allows it (`WDA_EXCLUDEFROMCAPTURE`), as the
  recording bar is. The call view says "You're sharing …" and does not show the
  picture, which would contain itself. Someone else starting to share stops yours
  and says so.
- **Watching**: the share takes the call view's stage, fitted, under "Alice is
  sharing their screen", with the people as a row of tiles beneath it — each their
  camera, or their face (§2).
  **Full screen** covers the window (Esc returns); **Actual size** shows it one
  pixel to one pixel, scrolled with the wheel (Shift for across).
- **Elsewhere**: the in-call strip says "Alice is sharing", Calls home's
  row shows a screen, and a toast says "Alice started sharing their screen" when
  the call is not on screen.
- **Accessibility**: `call.share`, `call.share.stop`, `call.share.fullscreen`,
  `call.share.actualsize`, and the picture itself as `call.share.stage`, named
  "Alice's shared screen".

**The TUI** renders no graphics (ARCH-75) and shows no calls, so no shares either.

**Capture** is per platform — Windows Graphics Capture, `getDisplayMedia` in a browser
(`libs/ocav/src/ocv/capture.web.c`), with the synthetic screen
for tests (`OPENCHIME_DEV_CAPTURE=synthetic`) — and **the codec is not**: frames
cross into the app's media layer (`libs/ocav/`) and are encoded there, so the wire is the same everywhere.

### 6.9 Tests

- `tests/test/share_media.c`: a sharer and a viewer over a simulated network that
  loses, delays, reorders and duplicates — fragments at the edge sizes, 5% loss
  recovered by NACKs, a whole frame lost and asked for, a frame that cannot be
  recovered given up for a PLI and a keyframe, a late joiner, the rate's halving,
  holding, growth, floor and ceiling, the size's step down and back, and malformed
  fragments refused. No suite carries the screen through VP9.
- `tests/test/netloop.c`: `CALL_SHARE` start, take-over, a stop that is not the
  sharer's, leave and disconnect clearing it, someone outside the call refused,
  and codecs on the roster.
- `tests/test/client_core.c`: through the real daemon and relay, with a tap
  between them — dana shares the synthetic screen and erik decodes it at its size
  with rising frame numbers; the relay carries only SFrame; 10% loss at the tap
  costs NACKs and resends, not the picture; faye joins late and has a picture
  within seconds; erik stops and the picture goes.
- `tests/test/netloop.c`: two sharers at once, each viewer receiving only the
  share it chose; a leaving sharer removed; the cap of four.
- `tests/test/callsig.c`: which share is shown, and each change told once.


### 6.10 Drawing on a share

A viewer draws on the share it sees with the pointer (`libs/ocgui/src/ocg/calls.c`), and each
stroke goes to everyone in the call as a stroke packet, `OCC_CALLPKT_STROKE` (5), inside SFrame
like every call packet, so the relay forwards what it cannot read (`libs/occall/src/occ/share.h`):

```
type(u8)=5 sharer(u64) stroke(u32) flags(u8) colour(u8) n(u8) n × { x(u16) y(u16) }
```

- **Points** are in the shared picture's coordinates scaled to 0..65535, so a stroke lands in
  the same place at any size, fitted or at actual size; at most 32 to a packet, sent as the
  stroke is drawn, each batch carrying on from the last point.
- **A stroke** is its drawer's (the SFrame sender) and its number; every receiver joins its
  batches and draws it in the drawer's colour -- one of eight, by the drawer's place in the
  call -- fading to nothing over 3 seconds from its last point (`occ_strokes`). Strokes on
  another share, or before the share changed, are dropped.
- **The sharer's say.** Flags `STATE` with or without `ALLOW`: whether drawing is allowed, on
  by default, sent when it changes and every 2 seconds while sharing, so a viewer who joins
  later hears it; turning it off clears every stroke (`CLEAR`). With it off a viewer's drawing
  is refused ("Drawing is off: the sharer turned it off") and strokes that still arrive are
  ignored. It is the call's own business, so it travels in the call's packets and the daemon
  holds nothing of it.
- **The sharer** is shown no picture of their own screen, so the banner says who is drawing
  ("bob is drawing on it.") while their stroke shows. Where the desktop can keep a window out
  of a capture -- Windows 10 2004 and later, `ocg_plat_window_capture_exclude` -- the strokes
  are also drawn over what is shared, in their drawers' colours and fading as the viewers see
  them: a window of the same kind as the green frame (§6.8), transparent, passing clicks to
  what is under it and following a shared window (`ocg_bars_shareover_tick`). It is there
  while sharing with drawing allowed, and left out of the capture, so the marks are never in
  the picture; where that cannot be had it is not shown at all. A sharer on the web has no
  preview to draw them in.
- **Two at once.** A sharer may be watching another's share: what is drawn on their own is
  kept apart from what is drawn on the one they watch (`occ_call_engine_my_strokes`), as are
  the two sharers' says.

## 7. Camera video

Each person in a call may turn their camera on, and the others see it, each on their own
tile (REQ-160, ARCH-86). A camera is the share's transport (§6.5) on its own packet type
and stream, with its own rate bounds, its own encoder settings, a ladder of sizes and
frame rates, a subscription the relay honours, and lip sync. The call view's cards,
layouts and camera controls (§2) stand on it.

### 7.1 What is sent

- **At most 640×480 at 30 fps and 600 kbit/s per sender** (`OCC_CAM_KBPS_MAX`), whatever
  the receivers could take, and at most what the platform's encoder can keep up with
  (`ocg_plat_camera_limits`: 640×480 at 30 on Windows, at 15 in a browser).
- **VP9 without screen tuning** (`ocm_vp9enc_open_camera`): realtime CBR at the rate
  control's bitrate, error resilient, each frame's duration taken from its timestamp,
  and keyframes only when asked for or every ten seconds (§6.5.3).
- **The ladder** (`occ_cam_ladder_pick`, `libs/occall/src/occ/share.c`). As the rate falls
  the picture gets smaller first, then less frequent:

  | Step | Fitted inside | Frame rate | Taken while the rate is at least |
  |---|---|---|---|
  | 0 | 640×480 | 30 | 400 kbit/s |
  | 1 | 320×240 | 30 | 200 |
  | 2 | 160×120 | 30 | 120 |
  | 3 | 160×120 | 15 | 80 |
  | 4 | 160×120 | 7 | — |

  A step down is taken at once, as many as the rate needs; a step up, one at a time,
  once the rate covers the step above and **3 s** have passed since the last step, so a
  rate between two steps holds where it is. A camera's own shape is kept inside each
  box (a 16:9 camera sends 640×360). A change of size reopens the encoder with a
  keyframe; a change of frame rate only spaces the frames out.
- **The rate** is the share's rule (§6.5.4) with the camera's bounds: from 400 kbit/s,
  halved when any watcher loses more than 5%, held while anyone loses more than 2%,
  grown by a tenth a second otherwise, between 60 and 600.

### 7.2 Packets

A camera's frame is `aframe(u32) ‖ VP9 frame`: the sender's **audio frame number** when
the picture was captured (§7.6), then the encoded frame. It is split exactly as a
share's frame is (§6.5.2) into packets of **type 4**, with the same 14-byte header, on
the **camera stream**. A sender has one camera; frame numbers carry on while it stays on.

### 7.3 Loss recovery and reports

As a share's (§6.5.3–§6.5.4), per sender: each watcher reassembles that sender's camera
in order, asks for missing fragments, asks for a keyframe when a frame cannot be
recovered or it starts watching, and reports loss and bitrate every 500 ms. Its control
packets are type 3 with **`OCC_CTL_CAMERA`** in the kind, so a camera's NACK or PLI never
reaches the sender's share, nor a share's its camera.

### 7.4 Subscriptions

A participant takes **every camera** until it says otherwise: `CALL_VIDEO_SUB` names the
cameras it shows (or every one again), the relay sends it a camera's packets only if it
takes that camera, and its engine (`occ_call_engine_camera_subscribe`) watches only those
— so a watcher that takes nobody's camera sends no report for it and does not hold its
rate down. Audio and a share go to everyone regardless. The relay reads only the stream
tag (§5.4) to do this; it cannot see a picture, and a packet it relabelled would not
open.

### 7.5 Signaling

- `CALL_CAMERA {channel, on}` turns a participant's camera on or off. The relay carries
  its camera stream only while it is on, and every participant gets a `CALL_ROSTER`
  marking it (`CAMERA`, flags bit 1) **in the same epoch**: nobody came or went, so
  nobody rekeys — a client rekeys only on a new epoch.
- A participant who leaves, loses the connection or rejoins has its camera off, as a
  sharer stops sharing; turning it on again is another `CALL_CAMERA`, which a client
  sends by itself after a rejoin when its camera was on (§4).
- A sender's frames go out only once the roster marks its camera on; until then the
  camera is open and is the preview.

### 7.6 Lip sync

The receiver plays a sender's voice through its jitter buffer ([AUDIO.md](./AUDIO.md) §4), 40–240 ms
behind, and the picture would otherwise run ahead of it. So a decoded camera frame is
shown when that sender's voice playing here has reached its `aframe`
(`occ_cam_sync`):

- **ahead** of the voice: held, up to **300 ms**, then shown anyway — the voice may have
  stalled. Frames wait in order and encoded, up to sixteen, and are decoded as they
  are shown, so waiting costs a few kilobytes a frame, not a picture;
- **behind** it by more than **200 ms**: dropped;
- otherwise, and whenever no voice is playing (muted, silent, no microphone): shown.

The sender stamps `aframe` from the audio frame being captured and its time on the same
monotonic clock the camera's frames carry, so a picture and the words said with it carry
the same number.

### 7.7 The engine

Beside the share's threads (§6.5.6), in `libs/occall/src/occ/engine.c`:

- a **camera thread** while this device's camera is on: capture → preview → ladder → fit
  → encode → fragments → sealed and sent. `occ_call_engine_camera_start` opens the camera
  (so a refusal is known at once, as `camera_error`) and its picture is the preview at
  once; the frontend sends `CALL_CAMERA` on; frames go once the roster marks it.
  `occ_call_engine_camera_stop` releases the camera at once.
- the **view thread** also watches every camera that is on and taken: reassembly, NACKs,
  reports, decode, lip sync, and the newest picture per person for the frontend
  (`occ_call_engine_camera_frame`, which for this device's own user gives the preview,
  unmirrored).

### 7.8 Bandwidth

Each camera is at most 600 kbit/s, so the relay's egress for cameras is at most
`0.6 Mbit/s × N × (N−1)` with everyone taking everyone — 54 Mbit/s for ten people — and
less as views take fewer: a speaker layout of the speaker and a strip of four takes five.

### 7.9 Background blur

A person may have **the background of their camera blurred** (REQ-428, ARCH-145): Blur
background, in the call's settings and in Preferences' System, one choice of **Off, Light,
Medium or Heavy**, kept with the desktop client's other settings (`B:` in its preferences:
0 off, 2 light, 3 medium, 4 heavy; 1, the plain "on" of a build before the strengths, reads
as medium) and off until chosen. In the call's settings each press takes the next. It is done
on the sender's machine, before the frame is encoded, so it costs the relay and the
receivers nothing, and the daemon never sees a picture to do it with (§7.4).

- **The mask.** segkit (`libs/segkit/`) tells the person from the room with Google's
  MediaPipe Selfie Segmentation, its landscape model, run in plain C on nnkit's kernels:
  the frame shrunk to **256×144** RGB, the model's 55 convolutions, and a mask of how
  likely each of its pixels is to be the person. Its weights, converted once into
  `libs/segkit/data/segment.bin` (213,258 bytes, [VENDORS.md](./VENDORS.md)), are compiled into the
  client; nothing is fetched or loaded from disk.
- **Its cost, bounded by counting.** One mask is **36,052,864 multiply-adds**, the model's
  count at that size. A mask is made on every **third** frame (`SG_MASK_EVERY`) and kept
  for the two between, and again at once whenever the frame's size changes, so at the
  ladder's 30 frames a second it is ten masks a second, and fewer as the ladder lowers
  the rate (§7.1). The blur and the blend do **18 operations a pixel** of each plane
  (`SG_BLUR_OPS_PER_PX`), whatever the picture.
- **The blur** (`sg_blur_i420`) is on the frame **at the size it is sent**, after the
  ladder has fitted it: two box blurs each way of every plane, the radius by the
  strength (`SG_BLUR_LIGHT`, `SG_BLUR_MEDIUM`, `SG_BLUR_HEAVY`), an **80th, 40th or 20th**
  of the width for the luma and half that for the chroma, by running sums, so a stronger
  blur costs no more; then each pixel is
  `mask × frame + (1 − mask) × blurred`, the mask resized to the plane, so where the
  mask is sure of the person, the frame is left as it was.
- **The self-view** shows the frame that is sent while blur is on, so a person sees what
  the others see; off, it is the captured picture, as before.
- Turning it on or off, or changing its strength, takes effect on the next frame (`occ_call_engine_camera_blur`);
  the encoder is not reopened.

### 7.10 Tests

- `tests/test/share_media.c`: a camera's stream over the simulated network at 5% loss;
  its packets and control kept apart from a share's; its rate's bounds; the ladder down
  and back up, its quiet period, the source's shape and the platform's ceiling; and lip
  sync's hold, show and drop, across the frame number's wrap. No suite runs the
  camera's encoder.
- `tests/test/audio.c`: the relay passing the stream tag on; a camera's packets only
  while its camera is on and only to those who take it, over UDP and the connection;
  a stream that does not exist dropped; a re-authorized token starting with its camera
  off and every camera taken.
- `tests/test/netloop.c`: `CALL_CAMERA` marking the roster in the same epoch, and a
  leave, a disconnect and a rejoin clearing it; someone outside the call refused;
  `CALL_VIDEO_SUB` only from a participant, and the relay honouring it.
- `tests/test/client_core.c`: through the real daemon and relay with a tap — two people
  turn their synthetic cameras on and each decodes the other's rising frame numbers; the
  tap sees only SFrame behind the camera's stream tag; one shares a screen with the
  camera on and the other decodes both; one taking nobody's camera stops getting it but
  still hears, and no longer reports on it; a packet relabelled with another stream on
  the way does not open; a camera turned off stops its packets and its picture.
- `tests/test/camera_blur.c`: a picture with a hand-masked person, captured at twice
  the size sent, through the camera loop's own step: off, what is encoded is the frame
  fitted and the preview the frame captured; on, at each strength, the person is
  unchanged and the room around them is not, more at each step up, and the preview is
  what is encoded.
- `libs/segkit/tests/test/segkit.c`: the converter, its pinned output and refusals; the
  mask against Google's own runtime on five pictures (at most 0.02 apart, 0.005 on
  average) and against hand-made masks (an overlap of at least 0.90 on each); the counts
  of §7.9, the same at every strength; the person left unchanged by the blur, and the
  room's edges softer at each step up.
- The nightly's `calls/call_settings_app`: Blur background in the call's settings and in
  Preferences, one remembered choice of four.

---

## 8. Recording and transcripts

A participant may **record** a call where the daemon offers it. A recorded call is the one
exception to §5.5: while it is recorded, the daemon can read it, and everyone in it is
shown that it can.

### 8.1 When it is offered

Recording needs the codecs a recording is made with (libvpx and libopus),
which every daemon carries; an admin may turn it off with
`OPENCHIME_CALL_RECORDING` (on by default); a public demo never records.
Where it is offered `CAPABILITIES` names `call-recording` and clients show **Record**;
elsewhere `CALL_RECORD` is refused with `RECORDING_UNAVAILABLE`. Two more settings bound it:
`OPENCHIME_CALL_RECORDING_DAYS`, how long a recording is kept from its call's end (none:
as long as the call is), and `OPENCHIME_CALL_RECORDING_MAX_MB`, the space all recordings
may take together — at it, a recording cannot be started ([CONFIG.md](./CONFIG.md)).

### 8.2 The Recorder

Starting a recording brings the **Recorder** into the call: a participant the net loop
plays itself (`libs/openchimed/src/ocd/callrec.c`), with the user id `OCW_CALL_RECORDER_ID`, a slot of its own
and an X25519 key pair made for this recording and wiped when it leaves. It joins **at a new
epoch**, marked `RECORDER` on the roster and not counted toward the cap, so every device
seals its next key to it as to anyone (§5.3): it can read what is said from that epoch on,
and nothing before. Stopping — anyone in the call may — takes it out at a new epoch, so
nothing said after is sealed to it. `CALL_STATE` carries the recorded flag and who started
it (`rec_by`), and every client shows the recording mark, naming them, while it is set (§2).
Starting, the Recorder writes a `people` file to the spool — each person's id, name and
avatar's key, from the writer's user rows — and adds whoever joins later. The call ending, or the daemon stopping,
stops it.

The relay hands the Recorder every packet relayed in a recorded call (a hook beside the
connection transport's), and it sends its own control packets through the relay as from its
slot: a NACK for a lost fragment, a PLI for a keyframe, as a viewer does (§6.5.3). It opens
each packet with the sender's key for its KID, under the same checks a client makes — the
key the sender's, the counter new, the stream the packet's own — and keeps what it opened
still encoded. A packet whose key has not reached it yet (a device's first after it came
in) is held two seconds for it.

### 8.3 The spool and the recording

What it keeps is a **spool**, a directory per recording under the data directory
(`recordings/<id>`): each person's audio frames with their frame numbers, each camera's and
the shared screen's frames as reassembled, all stamped with when they were had, and a
timeline of joins, leaves, cameras and shares. Stopping hands the spool to a worker
(`libs/openchimed/src/ocd/callrec_worker.c`) that makes **one recording** of it (`libs/openchimed/src/ocd/callrec_render.c`):

- **the audio**: everyone's voice, put back on the call's clock by its frame numbers, a lost
  frame concealed, mixed and softly limited, into one mono Opus track at 48 kHz;
- **the picture**: the call view's speaker layout — whoever is speaking large, staying until
  someone else speaks, everyone else in a strip below; a shared screen large while it is
  shared, everyone in the strip; each person their camera while it is on, else their avatar
  (or their initials on their own colour, without one) with their name under it, and a ring
  round whoever is speaking — in VP9 at 1280×720, 15 fps, 450 kbps. Avatars are decoded
  with stb_image, names drawn with stb_truetype in Noto Sans, compiled in ([VENDORS.md](./VENDORS.md));
- in the restricted MP4 the clients play (`libs/ocmedia/src/ocm/mp4.c`), written to a file as it goes.

The recording goes into the store and is a **message in the call's chat**, from who started
it — a video, played as a video message is (ARCH-110) — and on the call's page. Its state is
`recording`, then `processing`, then `ready` (or `failed`, with why); the spool goes once
it is made or cannot be. A daemon stopped while making one makes it again from the spool
when it starts. Making one holds up to about 200 MB, asked of the heavy work's memory budget first (ARCH-135, `OPENCHIME_HEAVY_MEMORY_MB`); it waits while that memory is held, behind voice input, read-aloud and exports.

The recording's profile bounds it: 200,000 audio and video frames together, about 51
minutes, and 256 MB.
A longer recording is marked **failed**, with that reason, rather than made wrong.

### 8.4 Joining a recorded call

A client that joins a call already being recorded says "This call is being recorded." on
the pre-join screen (§2), with **Join** and **Cancel**: nothing of its user's is sent unless
they press Join. The engine holds the same line (`libs/occall/src/occ/engine.c`): a device
that comes into a call whose roster has the Recorder sends no audio and no camera until its
user acknowledges, and the hold lifts by itself if the recording stops. Someone already in
the call when recording starts is not held back; they see the mark.

### 8.5 Transcripts

A call may have a **transcript**: lines, each with who said it and when, stored through the
daemon's transcript function (`ocd_dbwriter_call_transcript`) and indexed for search. It is
on the call's page, a page of lines at a time, and found by search, for the call's invitees
and nobody else.

**Made with its people's consent** (REQ-306). Anyone in a call, where the daemon offers
voice input (`stt`), starts a transcript from the call's settings, **Transcribe the call**,
and consents by doing so; anyone in the call stops it, for everyone. Each of the others is
asked **"Allow your speech to be transcribed?"**, with **Allow** and **Don't**, once a run;
each may stop their own later (**Stop transcribing me**) or allow it after all. The call's
subtitle says to everyone whose speech is taken: "Transcribing: Ana, Ben". A consent goes
with its giver when they leave; a rejoin is asked again.

- `CALL_TRANSCRIBE {call, action}` starts, stops, allows or refuses; the daemon keeps who
  consents and sends `CALL_TRANSCRIPTION {call, on, by, who}` to every participant on each
  change, and to a joiner. A call in an encrypted conversation is not transcribed.
- **Only consenting speech is taken.** A consenting device cuts what its call engine sends
  into utterances with voice input's segmenter (`libs/ocvoice/src/ocvo/calltr.c`) and sends each as a
  voice-input segment in mode `call`, naming the call ([VOICE-INPUT.md](./VOICE-INPUT.md) §5). The engine
  hands the segmenter each frame the call sends, after its echo canceller, and nothing
  while muted (`occ_call_engine_set_heard`). A device that does not consent sends
  nothing, and the daemon refuses a segment from anyone not consenting at that moment
  (`FORBIDDEN`). The call's media stay sealed (§5.5): what is transcribed is what each
  consenting person sent of their own, over their connection.
- The daemon hears each segment as voice input does ([VOICE-INPUT.md](./VOICE-INPUT.md) §6) and keeps the
  words as a line of the call's transcript — its speaker, and when it was said, from when
  its last chunk came less its length — and sends them back to the speaker.
- **Told when it stops.** A stop waits for what was said before it to be heard; then
  every line of the call is stored, and this run's are posted as one message in the
  call's chat, from whoever started it, as a recording is: "Notes and transcript of
  <subject>", the notes, then each line "m:ss Name: text". A long message folds in the
  clients until opened ([CLIENT.md](./CLIENT.md) "Long messages"); past what a message holds it is
  cut at a line, saying search finds the rest. Where summaries are on, the summary
  worker writes the notes first, from the lines as it reads a conversation
  ([SUMMARIES.md](./SUMMARIES.md) §5), ahead of any other work; where they are off, or the notes cannot be
  made, it is posted without them. The call ending stops it, with what was heard by then.

**Captions.** While a call is transcribed, each line is also sent, as it is heard,
to everyone in the call (`CALL_CAPTION`); with no transcript there are no captions.
They are the same consenting speech, shown to people who are hearing it, so a
content check ([DLP.md](./DLP.md)), which judges what is stored and posted, does not
hold them back. Each viewer turns them on for themselves, off to start: in the
desktop app **Captions** in the call's settings shows the last three lines over the
stage's foot, each with who said it, for six seconds, and remembers the choice; in
the terminal client **Captions in the call**, from the launcher, puts the newest line
on the call's line. They go when transcription stops.

### 8.6 Deleting

An admin may delete a call's transcript or one of its recordings (`CALL_DELETE`); its
bytes are reclaimed as any file's are, and its invitees are told (`CALL_DELETED`). A
recording past `OPENCHIME_CALL_RECORDING_DAYS` is deleted by the storage pass.

### 8.7 Tests

- `tests/test/callrec.c` (in `make test`): a spool made into a recording with stand-in
  codecs — the voices mixed and each where it was said, after a silence and after a device
  counted afresh; the speaker layout following who spoke; a share large while shared; a
  person drawn as their avatar with their name under it and the ring on the speaker; the
  worker storing it under its key and removing the spool, finishing on its next start one
  it was stopped in the middle of, and failing a damaged spool with why.
- `tests/test/client_core.c`: the Recorder through the real daemon and relay at 10% loss —
  every packet of its epochs opened, none from before it came, what was lost asked for
  again, and the spool what the senders encoded; the recording made into the call's chat;
  the history and the page through the core, a transcript in two pages and an admin's
  delete; and the gate — a joiner of a recorded call is not heard until it acknowledges.
- `tests/test/netloop.c`: who may record, the Recorder on the roster at a new epoch and
  not counted toward the cap, the recording's row and spool, and an empty one failed.
- `tests/test/dbwriter.c`: a recording made and failed in the database, the list a start
  resumes, and the retention.
- `tests/test/netloop.c`: a transcript — refused to someone not in the call, nobody's
  speech taken before a start, the start and each consent told to everyone, a refused
  person's speech refused, the stop telling every line with who said it and when in the
  call's chat as its starter, stored and indexed, and a second run telling only its own.
- `tests/test/summary.c`: a call's notes made first, one line a note; none when the model
  fails or the worker stops.
- `tests/test/voice.c`, `tests/test/client_core.c` and `tests/test/callsig.c`: a consenting
  device's utterances sent as the call's and nothing said while muted; the engine's frames
  handed over, and none while muted or once taken away; the frames and the model.
- `tests/nightly/calls.c` (`transcript_app`): the whole of it in the desktop client.

## 9. Capacity

The cap of ten (§1, REQ-305) was set before anything was measured. Every join and
leave starts a new epoch whose keys every participant must hold (§5, ARCH-113), and
the relay sends each sender's packets to everyone else, so the relay's work grows with
`N × (N−1)`. `tools/manual/call_bench.sh` measures both ([TESTING.md](./TESTING.md)
§5): it fills one call with `call_load` participants, one of them sharing the synthetic
screen, every participant's microphone a steady tone so all of them talk all the time,
the last one leaving and joining again every 15 s, and holds it for 60 s.

Measured on a 12-core WSL2 host, the clients on the same host as the daemon, over
loopback; the lean profile is the daemon in a systemd user scope of 256 MB, no swap and
one CPU ([DEVELOPMENT.md](./DEVELOPMENT.md)). Rekey is from a join until every
participant holds the new epoch's keys; loss and jitter are what the participants heard
over the hold, the jitter as their jitter buffers' targets.

| Profile | People | Daemon CPU | Peak RSS | Relay in | Relay out | Rekey p50 / p95 / max | Loss avg / max | Jitter target avg / max |
|---|---|---|---|---|---|---|---|---|
| this host | 10 | 9% | 85 MB | 678 pkt/s, 227 kB/s | 6,065 pkt/s, 1,986 kB/s | 62 / 83 / 87 ms | 0 / 0% | 40 / 40 ms |
| this host | 20 | 58% | 86 MB | 1,199 pkt/s, 272 kB/s | 22,649 pkt/s, 4,973 kB/s | 126 / 945 / 1,130 ms | 0 / 0% | 56 / 120 ms |
| this host | 32 | 58% | 87 MB | 1,780 pkt/s, 328 kB/s | 52,555 pkt/s, 9,211 kB/s | 524 / 2,116 / 2,227 ms | 0 / 0% | 209 / 240 ms |
| lean | 10 | 8% | 85 MB | 678 pkt/s, 226 kB/s | 6,059 pkt/s, 1,984 kB/s | 58 / 91 / 102 ms | 0 / 0% | 40 / 40 ms |
| lean | 20 | 40% | 86 MB | 1,203 pkt/s, 276 kB/s | 22,738 pkt/s, 5,060 kB/s | 116 / 552 / 571 ms | 0 / 0% | 42 / 80 ms |
| lean | 32 | 73% | 87 MB | 1,945 pkt/s, 451 kB/s | 59,920 pkt/s, 13,465 kB/s | 501 / 2,151 / 2,840 ms | 0.4 / 2.3% | 108 / 240 ms |

CPU is the share of one core over the hold. The memory is almost all the 32 sign-ins'
Argon2id buffers ([TESTING.md](./TESTING.md) §5); a call itself adds little. What limits a call is the
relay's CPU and the time a rekey takes, not memory: the relay's output grows as
`N × (N−1)` (about 60,000 packets a second at 32), and a rekey's last key arrives within
a tenth of a second at 10, within a second at 20 and within about three seconds at 32,
in which the joiner is not heard. At 32 on one CPU the first loss appears. The figures
are an upper bound on what the daemon can do -- the network costs nothing on loopback,
and the clients' own load shares the host -- and a 1-CPU hosted machine, measured
apart, is the figure to set the cap by.
