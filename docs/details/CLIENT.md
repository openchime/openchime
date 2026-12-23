# OpenChime — Client

The client's architecture and how it's built. Cross-referenced from
[ARCHITECTURE.md](../ARCHITECTURE.md) (ARCH-11, **ARCH-74**) and
[PROTOCOL.md](./PROTOCOL.md) (the wire flow the core drives).

**Direction (ARCH-74, ARCH-80).** The client is **one shared C app-core** —
the *tdlib* model's core-and-view split — under **one portable, self-rendered
desktop GUI** (SDL3 + the portable text layer, per-platform text backends and
native shims) plus the TUI. Text shaping and the accessibility anchor stay
native per platform; everything else in the view is written once. The Win32
client is the reference implementation and runs on the portable stack: an SDL3
renderer on its own native window, primitives through oc_gfx, text through
sdltext's DirectWrite backend.

**Frontends.** The app-core carries the **TUI** and the **portable GUI**, whose
reference implementation is the Win32 client. The same GUI on Linux, macOS and the
web (compiled to WebAssembly and served by the daemon) is a port of that one
program, not a further frontend; mobile (Android, iOS) has its own frontends over
the same core (§3).

---

## 1. Layers

```
libs/ocwire, ocnet, ocsys,   the wire contract and what it rests on: protocol,
  occrypt, octext, ocmedia   framebuf, tls, sockets, clocks, crypto, text, the
                             MP4 profile (daemon + clients)
libs/ocapp     the app-core -- frontend-agnostic, headless-testable C: net
               thread + session + credential store + the view-model
               (channels, messages, roster, presence, unread) + reducers
libs/ocav, occall, ocvoice   media: capture, devices, recorder and player; the
               call engine; voice input
libs/octui     terminal frontend over the core, on tuikit
libs/ocgui     the graphical application, portable: SDL3 for the window and
               input, gfx for drawing (ARCH-107), sdltext for text (ARCH-80);
               platform.h -- what a platform supplies -- and one source per
               platform implementing it: platform.win32.c (the reference),
               platform.web.c, platform.linux.c; macOS is next
libs/ocplat    assets and services shared by the TUI and the GUI: icons, the
               OS notification backends, the credential store backends
libs/sdltext   portable text layout and hit-testing, one backend per platform
```

**The platform contract** (`libs/ocgui/src/ocg/platform.h`) is the whole of
what the application asks of an operating system beyond SDL: crash reports
and the breadcrumb ring, the single-instance handoff, the window's caption,
corners and capture exclusion, the taskbar badge and progress, the tray, the
file pickers, the certificate viewer, autostart and the URL scheme, the
notification sound, idle time, the clipboard's images and files, image
decoding, the text backend, the screen-share source and its limits, the OS's
privacy and microphone settings, and the browser sign-in hand-off. Everything else -- the window, its events,
timers, the cursor, clipboard text, the drawn text fields -- is SDL and the
application's own. A platform that cannot do one of them answers "not
available" and the application carries on, so a new platform starts from
stubs (the web directory is the model) and earns each capability. What the
platform has to say asynchronously (a URL handed over by a second launch, a
tray click, an accessibility invoke) arrives as one SDL user event, so the
application has one inbox. The accessibility tree is published through
`libs/ocgui/src/ocg/a11y.h` the same way: UIA on Windows, an ARIA mirror on
the web (`a11y.web.c`), AT-SPI on Linux (`a11y.linux.c`).

The **app-core is the one shared asset.** It holds *all* logic and state; a
frontend is pure view + input — it renders the view-model and emits intents. Get
this boundary right and each new frontend is small; get it wrong and you rewrite
the client per platform. The core lives in the same repo and links the daemon's
exact wire source (`libs/ocwire/`), so client and server can't drift (the same
reason the nightly `e2e` suite reuses `libs/ocwire/src/ocw/protocol.c`).

## 2. The app-core (`libs/ocapp/src/oca/`)

- **`signin.c` — a browser sign-in's client half** ([AUTH.md](./AUTH.md) §8.1–§8.2). The
  per-attempt verifier and its challenge, from the operating system's random
  source with no weaker fallback, and the **loopback listener**: `127.0.0.1` on a
  kernel-chosen port, one `GET` accepted on a path carrying a per-attempt secret,
  everything else answered 404 and ignored. For a direct connection's provider
  ([AUTH.md](./AUTH.md) §8.5), which matches its registered redirect, the redirect has no
  path and the callback is `/`, with the daemon's `state` in the secret's place;
  that listener takes `[::1]` at the same port as well, so a redirect the daemon
  writes as `localhost` arrives whichever address the browser resolves it to. The network thread
  takes the source asked for (`oca_client_start_signin`), else the first browser
  source the challenge offers, else local accounts, sends `AUTH_BEGIN`, checks
  the daemon's URL is `https` (or `http` to loopback), publishes it as
  `model->signin_url` for the frontend to open, and closes the connection. For
  local accounts the daemon answers with a **path** on its own sign-in pages
  ([AUTH.md](./AUTH.md) §8.10), and the client picks the origin from how its connection
  accepted the certificate: the daemon's own `https` origin when a trusted
  authority vouched for it, else the listener's **tunnel**, `/p/<secret>/…`,
  which carries `/signin`, `/signin/verify`, `/signup`, the `/account/` pages,
  `/codes.js` and `/showpw.js` — only those ([AUTH.md](./AUTH.md) §8.10), only
  for a request naming the listener as its `Host`, and only to the certificate
  the connection accepted — to the daemon over TLS as its own origin. An
  invitation rides along (`&invite=`) and opens the sign-up page;
  `oca_client_start_reset` opens instead the page that sets a reset account's
  new password (`/account/reset?t=…`), carrying the sign-in it goes on to.
  `oca_client_open_page` opens `account/password` the same way, on a tunnel of its
  own held ten minutes. `oca_client_start_device` signs in with a **device code**
  instead ([AUTH.md](./AUTH.md) §8.11): the thread asks for one, publishes
  `model->device_url`, `device_code`, `device_fp` (the accepted fingerprint,
  where no authority vouches for the daemon) and `device_expires_ms`, polls at the
  daemon's interval — longer on `AUTH_SLOW_DOWN` — and presents the token when it
  comes; a dropped connection keeps the code and polls on. When the
  browser comes back it connects again and presents the token with the verifier,
  then wipes both. The browser's request is held unanswered meanwhile
  (`oca_loopback_answer`): its page says "You are signed in" once the daemon has
  accepted the token, "You are not signed in" with the client's own words for a
  refusal or a connection that never got that far, and only "Go back to
  OpenChime" when the client stops first — never a success it does not know of. `oca_client_cancel_signin` and a five-minute timeout end the
  wait; a refused sign-in reaches `last_error` worded by its code — as does
  every other refusal, in the client's own words for the reason code
  (`ocw_error_text`), never the server's free text.
  Every connection — the probe too — names the workspace's domain in its
  handshake ([TLS.md](./TLS.md)), which is its store key minus any port. `oca_net_probe` is the step before any of it: connect, read the sources the
  workspace offers, leave — so a frontend draws the controls it offers before
  asking for anything. The TUI's sign-in dialog probes
  once the workspace is named, offers the browser on Ctrl+B, goes straight to it
  where the workspace takes no passwords, and while the browser is open shows the
  URL in full beside trying the platform's opener.
  The Win32 sign-in card asks at the same point — when step 1 resolves the
  workspace — and **collects no password**: step 2's heading names the
  workspace, the line under it gives the address only where the heading does
  not already say it, and the card says the username and password
  go into the workspace's own page, and its Sign in opens the browser for local
  accounts, beside a button in the daemon's words for each browser source — the
  relay, and each of the operator's own providers; a workspace with no local
  accounts and one browser source goes straight to it. "Have an
  invite? Create an account" asks only for the invitation, to fill in the sign-up
  page; "Have a reset code? Set a new password", where the workspace has local
  accounts, asks for the code an administrator sent and opens the reset page
  through this client's own connection; and Change password opens the password
  page. The workspace book takes the
  account's name from the roster once it lists the signed-in user. While the browser is open the card says so, with
  **Copy sign-in link** (Ctrl+C) beside Cancel (Esc): the link the browser was
  given, for one of the person's own choosing, and the way in where no browser
  opened at all (none installed, a locked-down or remote desktop), which the
  card says plainly when the platform's opener fails.
- **`net.c` — the network thread.** A blocking-socket TLS connection (the client
  is one connection on its own thread, so no epoll): `dial` → `ocn_tls_handshake`
  → `HELLO`/`WELCOME` → `AUTH_CHALLENGE` → `AUTH` → `AUTH_OK`, then a serve loop
  that interleaves sending queued intents with reading + dispatching server
  frames, as the nightly `e2e` suite's client does. A process normally has one oca_client
  (one net thread), but a multi-client test spins several
  concurrently; that is safe because the vendored mbedTLS is built with
  **`MBEDTLS_THREADING`** (`tools/build/mbedtls.sh`), so its internal shared
  state is mutex-protected.
- **`queue.c` — two thread-safe queues** (mutex+condvar FIFO, the daemon's
  net↔dbwriter shape): **intents in** (send, backfill, react, edit, delete,
  typing) and **events out** (connected, auth-ok, message, channel, presence,
  reaction, edit, delete, typing, disconnected, error).
- **`event.h` — the core's wire-agnostic vocabulary:** the `oca_ev` (net→UI) and
  `oca_cmd` (UI→net) types crossing the queues.
- **`model.c` — the view-model + reducers.** `oca_model` holds the connection
  state, the channel/DM list, a per-channel message buffer (with the ARCH-45
  high-water dedup mark) carrying per-message reaction aggregates and
  edited/deleted flags, roster/presence, an ephemeral (expiring) typing table,
  and per-channel unread + read-marker counts. The read marker only advances on
  reading, and moves back only by marking unread (`oca_client_set_read_cursor`,
  REQ-235), which sets it at once and recounts the badge by the notify rule, and
  again when the daemon's `READ_CURSOR` naming this user arrives -- so another
  device's mark-unread lands here too. `oca_model_apply` folds one `oca_ev`
  into that state. A frontend owns an `oca_model`, drains events each tick, applies
  them, and renders — the "read events at frame start" shape, fed by the net
  thread. Single-threaded on the frontend, so no locking.
- **`client.c` — the facade.** The lifecycle is `oca_client_start_verified` (or, for a browser sign-in, `oca_client_start_signin`), then `oca_client_tick()` (drain + apply),
  `oca_client_model()` and `oca_client_stop()`; the messaging core is
  `send` / `backfill` / `history` / `history_around` / `mark_read` / `react` /
  `edit` / `delete` / `typing`. **`libs/ocapp/src/oca/client.h` is the authoritative
  list** — it declares over a hundred entry points, covering threads, pins, saved
  items, activity, search with operators and paging, channel and member
  management, files, drafts, scheduling, custom emoji, profile and status,
  notification settings, admin and storage. This document does not enumerate
  them; read the header. A frontend uses only this facade.
- **Summaries (REQ-310–313).** `oca_client_summarize(channel, scope, start, end)`
  asks for one, over the five scopes of `SUMMARIZE` (unread, today, since
  yesterday, the last 7 days, or a range of days), and returns the request's id
  — the first request in the core that carries one. The model holds one open
  summary: loading, with its place in the daemon's queue, until its `SUMMARY`
  arrives, then its status and, when it is one, the body read by
  `libs/ocapp/src/oca/summary.c` into the overview; topics (a title, who was in it, how
  many messages it rests on, what happened, and details each with the message
  ids it came from); what needs attention; the titles of further topics; who
  posted and how many messages the span holds; and the cited messages
  themselves. An answer to anything but the open
  request is dropped, and closing forgets it: a summary is shown to the person
  who asked and kept nowhere, as Slack's are. The same file has what both
  frontends draw from: each span's name, the dates a span covers ("Sep 28 - Oct
  5"), the waiting lines, the posters as their hover reads, a citation's "Today
  at 11:22 AM", the posters' names in a text (drawn as mentions), and the custom
  range picker (`oca_sumcal`: two months, the first day then the last, nothing
  after today). Frontends offer it only where `oca_model_summarize_available`
  (the `summarize` capability), and close it when the conversation changes.
  A connection lost while it waits asks again once signed in (the daemon drops
  what a closed connection waited for). One that was not made has a headline
  for why (`oca_summary_fail_title`: unavailable, refused, or failed) over the
  daemon's own sentence, and, unless it was refused, `oca_client_summary_retry`
  asks again for the same span. Closing one still being made, or
  `oca_client_summary_detach`, stops watching it: it goes on, and the daemon
  tells this person when it is made (`SUMMARY_READY`), as a notice the model
  keeps (`sum_notices`, each once however often told) until it is opened
  (`oca_client_summary_open_notice`: the summary as it was made fills the open
  summary) or dismissed; `oca_model_summary_notice_take` gives each new one to
  the frontend once, for a toast, and `oca_summary_notice_title` words it.
  `oca_client_summary_cancel` cancels one being made. Activity lists notices as
  kind 4.

- **Agents** (REQ-321, REQ-322, [docs/details/MCP.md](./MCP.md) §3.1). Each roster entry
  carries whether it is an agent (`USER_LIST`'s `OCW_USER_AGENT`, held as
  `oca_member.agent`, asked with `oca_model_user_is_agent`). An owner or admin
  makes one with `oca_client_create_agent` (a name, its first token's name and
  scopes), mints more with `oca_client_mint_agent_token`, lists an agent's tokens
  with `oca_client_list_agent_tokens` (held as `atokens`, replaced by each list,
  never holding a token), revokes one with `oca_client_revoke_agent_token`, and
  removes the agent with `oca_client_remove_agent`. A minted token arrives once
  and is held until a frontend takes it with `oca_model_take_agent_token`, which
  clears it: no other copy is kept. Scopes are the catalog's names
  (`libs/ocwire/src/ocw/scopes.h`), each with the words a frontend shows beside it. An agent
  is put in a channel with `oca_client_channel_invite`, as a person is.

- **Images at the size they are drawn** (REQ-142, REQ-390, ARCH-137).
  `oca_client_fetch_image(c, attachment, rung)` fetches an image attachment into
  memory at a preview rung -- `OCW_PREVIEW_RUNG_INLINE_WIRE` for the timeline,
  `OCW_PREVIEW_RUNG_EXPANDED_WIRE` for the viewer -- with `PREVIEW_BEGIN` and the
  daemon's `PREVIEW_INFO`/`PREVIEW_CHUNK`/`PREVIEW_END`, queued as a fetch is. A
  daemon with no preview at that rung answers `PREVIEW_MISSING`, and the core
  then fetches the **original** in its place, quietly: no status line, since a
  small image, a GIF and one uploaded before previews all have none. Either way
  the bytes arrive as `OCA_EV_ATTACHMENT_DATA` carrying the rung asked for, and
  `oca_model_take_image` hands them over with it, so a frontend caches each rung
  under a key of its own. The original is fetched whole only to be saved or
  opened (`oca_client_download`).

- **Transfers queue** (REQ-140/162). A connection runs one transfer at a time,
  as the daemon requires, so the net thread keeps a FIFO of transfer commands —
  uploads, downloads, in-memory fetches and video posts — instead of refusing a
  second one as busy. Each carries a tag its `OCA_EV_XFER` progress (at most ten
  a second) and completion events repeat, and `oca_client_cancel_transfer` drops a
  queued one or aborts the running one. A post is finished when the daemon
  acknowledges its message, not when that is written: meanwhile it waits beside
  the queue, which goes on, and can no longer be cancelled. A refusal naming the message fails it; a link
  that drops first puts it back at the front, and it goes again with the same
  idempotency token, so one that had arrived is not posted twice (REQ-093). A fetch already queued for the same
  attachment is not queued twice. The queue outlives a connection: the job
  running when the link drops goes back to the front and starts over, a write of
  its own that fails being the link dropping and no fault of the job's.
  `oca_client_post_files` is one job for up to `OCW_MAX_ATTACH` files and a line of
  text, and `oca_client_post_items` the same job whose files may also be bytes in
  memory under a name -- an image pasted from the clipboard, which the core copies
  and uploads without writing anything to disk (ARCH-88): it uploads the files in order and then sends ONE message carrying the
  text and all of them, to a channel or into a thread; a file that cannot be
  read, an upload the daemon refuses, or a cancel posts nothing, and a restart
  after a lost link starts from the first file (what an earlier connection
  finished was never posted, and the daemon reclaims it). Its progress names
  the file moving. An upload's progress counts what the daemon has
  acknowledged — it acknowledges a chunk once it is written (ARCH-69) — not
  what has merely been sent. The model keeps each recent transfer's latest
  notice by tag (`oca_model_xfer`), because a frame drains every event before it
  draws: a small file that finished between two frames would otherwise never be
  seen to finish. **Save compatible copy** (`oca_client_export`, ARCH-135) is a
  queued transfer like a download: `EXPORT_GET`, then the daemon's
  `EXPORT_INFO`/`EXPORT_CHUNK`/`EXPORT_END` written to the file the person chose,
  tagged `OCA_EXPORT_TAG(attachment id)` so it is never taken for a download of the
  same video. A copy that does not arrive whole leaves no file. Refused, its notice
  says why -- `OCA_EXPORT_UNAVAILABLE_TEXT`, "Export is not available right now",
  for `EXPORT_UNAVAILABLE` -- and the queue moves on. A frontend offers it only
  when `oca_model_export_available` says the daemon lists `h264-export`, under the
  name `oca_export_copy_name` gives: the video's own with `-compatible` before
  `.mp4`.
- **Video messages** (`libs/ocav/src/ocv/`, ARCH-110). The media library —
  capture, the audio device layer, VP9 and Opus, the restricted MP4 writer and
  reader, the recorder and the player — is kept out of `CORE_SRC`, so a frontend
  links it for what it does: the TUI records nothing, and links the player and the
  audio device layer to read messages aloud ([READ-ALOUD.md](./READ-ALOUD.md) §7). `oca_client_post_video` takes the
  recorder's MP4 and poster (in memory: ARCH-88) and runs one queued job: upload
  the poster, upload the video, `ATTACH_MEDIA_SET`, then `SEND` or `SEND_REPLY`;
  `OCA_EV_MEDIA_POSTED` says it went. `oca_client_fetch_media` fetches a video into
  memory under the attachment ceiling rather than the 8 MiB inline one.
  `oca_client_post_audio_clip` is its audio clip (REQ-273): the recorder's
  audio-only MP4 uploaded, `ATTACH_MEDIA_SET` with its length, then the message.
  `oca_model_msg_preview` is the one-line summary of a message — its text, or
  "🎥 Video message (m:ss)", or "🎙 Audio clip (m:ss)" — for sidebars and
  notifications. See [VIDEO-MESSAGES.md](./VIDEO-MESSAGES.md).
- **Voice input** (`libs/ocvoice/src/ocvo/`, ARCH-112). The dictation
  session, the libfvad segmenter and the speexdsp echo canceller, over the media
  library's device layer — linked by the GUI (Win32 and web) and the tests. Segments go to the daemon
  beside, not behind, the transfer queue. See [VOICE-INPUT.md](./VOICE-INPUT.md).
- **Calls** (ARCH-73/113). Signaling, the device key and the media keys are the
  core's, on the network thread (`libs/ocapp/src/oca/callsig.c`): `oca_client_call_start`,
  `_join`, `_leave`, `_decline`, `_end` and `_invite`, answered in the model as
  `calls` (Calls home), `call_hist` and `call_page` ([CALLS.md](./CALLS.md) §1), `call`/`in_call` and `call_error`, with invitations
  worth a toast drained by `oca_client_call_notify_take`. A call the device was put
  out of by its connection, a sweep or a moved media path is rejoined by the core
  ([CALLS.md](./CALLS.md) §4): `call_rejoining` names it meanwhile, `call` still describing it,
  and `call_back_seq` / `call_lost_seq` count how such attempts ended. The Win32
  client keeps the in-call strip and the call view up, reading "Reconnecting to
  the call…", the tiles greyed and Leave the one control; it says "Back in the
  call." when that works and "Lost the call. Join it again from the channel." when
  it does not. Someone else whose connection went (`call.away`, from the roster's
  `AWAY` flag) has a greyed tile reading "Reconnecting…" until they are back or
  their seat goes. In the call view, toasts stand above the call's controls and
  the line of who is invited, not on them. Cameras (REQ-160) are
  `oca_client_call_camera` and `oca_client_call_video_sub`, with whose are on in the
  model's `call.camera`; the GUI turns its own on and off through the engine
  (`occ_call_engine_camera_start`/`_stop`, within `ocg_plat_camera_limits`), draws
  each card's picture from `occ_call_engine_camera_frame` -- its own preview
  mirrored at upload -- and, once a tick, tells the engine and the daemon whose
  cameras it drew, when that changed ([CALLS.md](./CALLS.md) §2, §7). The audio is the
  engine's (`libs/occall/src/occ/`, linked by the GUI (Win32 and web) and the tests),
  plugged in with `oca_client_set_call_media` behind the `occ_call_media` seam, so
  the TUI links no call engine. See [CALLS.md](./CALLS.md) and [AUDIO.md](./AUDIO.md).

**Headless-testable.** `tests/test/client_core.c` starts the daemon's netloop
in-process (like the itest) and drives real `oca_client`s against it — connect +
auth, channel-list populate, send round-trip, unread + mark-read, history
backfill, display names, reaction aggregates, edit/delete, and typing — so the
whole reducer set is CI-covered with no UI.

## 3. Frontends

Each frontend is thin: create a client, loop { `oca_client_tick`; render the
model; translate input to intents }, stop.

- **TUI (`libs/octui/src/ocui/`, first):** a terminal cell grid — a channel sidebar (with
  unread counts and presence dots), a scrolling wrapped message pane, and an
  input line — built on
  **termbox2** (the cell grid + input) and **utf8proc** (Unicode width +
  grapheme breaking), both **MIT**, both vendored as committed single-file source
  (ARCH-75). The one property that matters to a chat client is **correct
  wide-character / emoji width**, so emoji reactions (REQ-070/071) and wrapped
  messages don't corrupt the layout — utf8proc's `utf8proc_charwidth` + UAX #29
  segmentation (with bundled UCD tables) gives us that without hand-rolling.
  **notcurses is rejected on licensing** — it hard-depends on libunistring
  (LGPL); termbox2 + utf8proc keep the whole client permissive. **The TUI is
  text-only and never renders graphics — no images, ever.** Built on the host
  like the daemon (`make build/openchime-tui`), with no dependency beyond termbox2, utf8proc,
  the vendored mbedTLS and, for reading aloud, the media library with miniaudio, Opus and
  libvpx (`libs/ocav/`), except an optional link to libsecret-1 (and its glib stack) where
  `pkg-config` finds it, for the keyring. The widget/
  formatting layer above termbox2 is the in-tree **`tuikit`** toolbox (ARCH-83,
  [TUIKIT.md](./TUIKIT.md)): panels, modal lists, a command palette, text
  prompts, and a 256-color theme.

  **Interaction model — modeless and menu-driven, not slash-command-driven.**
  The input line is always ready to type a message (Enter sends only); every
  action is reached through discoverable UI — pane action menus (Enter on a
  selected message/member/channel), modal prompt dialogs, and a global action
  launcher (Ctrl+K or `:`). Navigation is Esc/Tab between the composer and the
  panels plus a few Ctrl chords (Ctrl+F search, Ctrl+W workspaces, Ctrl+R
  reconnect, Ctrl+Q quit). There are no slash commands. A chat app's
  reflex is "type and hit Enter"; a modal/vim scheme taxes every message with an
  `i` first, so it's rejected. **Loop:** termbox2 on the main thread, draining
  `oca_client` events each iteration and polling input with a short timeout
  (`tb_peek_event`, the "read events at frame start" shape); a wakeup fd on the
  client queue is a later optimization if idle cost ever matters. **Layout (v2,
  the lazygit/k9s idiom):** a header bar (workspace · you · presence · connection ·
  unread), three **bordered, titled panels** — Channels │ Messages │ Members
  (the active one drawn in a bright border) — a status line, the always-ready
  composer, and a **context keybinding hint bar**; `?` opens a full
  help overlay. (The GUI has no such bar, by decision: its actions are found in
  its menus, its tooltips and the Ctrl+/ shortcuts sheet, and a permanent footer
  would cost every view a line of height.) Read-only overlays (thread, search, roster, who-reacted,
  notification prefs, webhooks) render inside the Messages panel. Everything is
  drawn cell-by-cell, re-laid-out on resize, measuring glyph width with utf8proc.
  **Navigation mode** (Esc from the composer, or Tab on an empty composer): a
  panel is focused (bright border); Tab cycles Channels / Messages / Members,
  the arrow keys move a highlighted selection (there are no `j`/`k`
  bindings), Esc returns to the composer. On Channels, `s` cycles the section's
  sort (A–Z, recent, unread) and `f` its filter (all, unread, active)
  (`OCA_SB_SORT_*`/`OCA_SB_FILTER_*`); ← folds the section under the cursor and →
  unfolds it, Enter on a section header toggles the fold, and `n` creates a
  channel. On the Messages
  panel, Enter opens an action menu (Reply in thread / Add reaction / on a poll,
  Vote: each option, Who voted and, for its author, Close poll now / Download /
  Edit / Delete / Who reacted / View source (§8, "View source") / Mark unread from here --
  which holds off the
  keep-the-open-conversation-read step until focus moves, or the next frame
  would read it again); single-key accelerators act directly: `t`
  thread, `r` react (opens a filterable emoji picker), `e` edit (prefills the
  composer), `x` (or `d`) delete, `w` who-reacted, `m` Remind me (the reminder
  choices the menu's "Remind me..." opens; `m` in the graphical client too),
  `z` shows a long or muted message whole, and folds it back. On Members, Enter opens a
  member menu (Message / Make admin / Make member / Remove); `n` opens the New
  direct message picker. **Action launcher** (`:` on an empty composer, or Ctrl+K): a
  fuzzy-filtered, sectioned list of every action — New channel, Leave,
  Notifications, Webhooks, Upload, Search, New DM, Set away/online, Change
  display name/password, Two-step sign-in, DND, Profile, Invite, Storage usage,
  Audit log, Daemon alerts, Switch workspace, Help, Log out, and Summarize where
  the daemon makes summaries. Enter runs a parameterless action immediately, or
  opens a modal prompt dialog for one needing an argument.
  **Emoji picker:** `r` on a selected message opens a filterable emoji popup
  (type a shortcode name, Enter reacts with the real Unicode emoji, toggling).
  **Calls:** audio only, with Ctrl+Y and Ctrl+N to answer or decline, Ctrl+U to
  mute, Ctrl+D held to talk while muted and Ctrl+E to leave ([CALLS.md](./CALLS.md) §2).
  **Voice input:** Ctrl+D held is push to talk, Ctrl+G free talk ([VOICE-INPUT.md](./VOICE-INPUT.md) §2a).
  **Mouse + config:** the TUI enables mouse input (click a channel to open it or a
  member to message them, wheel to scroll the messages) and reads machine-local prefs from a
  hand-edited config file (`libs/octui/src/ocui/config.c`, created with commented defaults
  on first run): `$XDG_CONFIG_HOME/openchime/config` — else
  `~/.config/openchime/config` — on Linux/macOS, and
  `%LOCALAPPDATA%\openchime\config` on Windows, so each platform uses its own
  convention and the two TUI builds share one code path: `mouse`, `members_panel` (off/on/auto), panel widths,
  `time` (12/24h), and a default `workspace`. **Layered config:** the portable
  prefs (everything but `workspace`) also sync through the daemon's per-`(user,
  client_type)` settings bucket (a `client_settings` key/value table; wire
  `SET_CLIENT_SETTING` / `LIST_CLIENT_SETTINGS` / `CLIENT_SETTINGS`), layered
  *over* the machine-local file — a value in the daemon bucket wins, else the
  file default stands. The core exposes it as `oca_client_set_setting` /
  `oca_client_list_settings`, folding each snapshot into the model
  (`oca_model_setting`); the `tui` bucket is separate from the `gui` one the
  Win32 client identifies as, so
  frontends never step on each other. The TUI pulls the daemon bucket on connect
  and layers it over the machine-local `~/.config/openchime/config` file. Most
  display prefs are read-only there — editing the file is how they change — but
  the TUI **does** write two things back, through `oca_client_set_setting`: its
  sidebar sort, filter and collapse state, and its channel colours (`colors`,
  below). Which server you connect to
  (`workspace`) is deliberately machine-local and never synced.
  **Storage report (REQ-214):** the launcher's "Storage usage" opens an admin overlay showing free
  space, live attachment usage, the active retention/eviction policy, and how
  much maintenance has reclaimed by reason — with pressure and any evictions
  called out in red, since an operator should not have to read carefully to
  notice the daemon deleted files nobody approved individually. Owner/admin
  only; the daemon refuses a member's request rather than sending zeros. An
  attachment reclaimed by age or pressure returns `OCW_ERR_ATTACHMENT_GONE`,
  which the core renders as "no longer available" rather than a generic
  transfer error (REQ-215). The message list shows the same thing **in place**:
  the attachment metadata carries a `reclaimed` flag, so a tombstoned file
  renders dimmed as `📎 name (no longer available)` with no download id, instead
  of offering a fetch that is guaranteed to fail.
  **Audit log (REQ-251):** the launcher's "Audit log" opens an admin overlay of
  administrative/security actions, newest first, with denials/failures in red;
  owner/admin only.
  **Daemon alerts (REQ-263):** for an owner or admin, the header shows a warning
  sign — "⚠ 2 alerts" in red while any of the daemon's critical failures is
  unacknowledged, "⚠ 1 ongoing" in yellow while an acknowledged one still holds —
  left of the unread count; members never see it. The launcher's "Daemon alerts"
  lists them, newest first, each with its state, count and message; `a`
  acknowledges the one selected, `A` all of them.
  **Summaries (REQ-310):** where the daemon makes them, "Summarize ▾" at the
  right of the conversation's title (a click, with the mouse on), the launcher's
  "Summarize" and the channel menu's offer the span — Unread, Today, Since
  yesterday, Last 7 days, Custom date range. The custom range is a card: Start
  and End fields that take a typed date, and two months side by side, the
  arrows moving the day, Enter picking the first day and then the last, PgUp/PgDn
  changing month, Tab going round the fields and buttons, and Summarize doing
  nothing until both days are picked. The summary opens over the conversation:
  while the daemon makes it (minutes, on a small server, for one not made yet)
  what it is summarizing and its place in the daemon's queue; then the dates,
  how many messages and who posted, the overview, and each topic — its title,
  who was in it and how many messages, what happened, and under "More details"
  its details, each ending in its citations, [n] — then "Needs attention"
  (actions and questions, cited the same way) and "More topics". ↑/↓ selects a
  topic, a detail or an item that needs attention; the selected detail shows
  the message it cites under it (who, where, its first lines, when); Space, or
  Enter on a topic, shows or hides its details; Enter on a detail or an item
  goes to its message, selecting it in
  the conversation and fetching the history around it when it is not loaded.
  Posters' names are drawn in the mention colour. The launcher's "Back to the
  summary" reopens it while you stay in the conversation. While it is made, n
  asks to be told when it is ready and c cancels it; Esc closes it and it goes
  on. A summary made while you were away is shown in the header (✦ n ready)
  and on the status line, and the launcher's "Summaries ready (n)" lists them:
  Enter opens one in its conversation, d dismisses it. One not made says why,
  and r asks again. Esc, or moving to another conversation, forgets it.
  **Multiple workspaces (REQ-012–015):** the TUI holds **one `oca_client` per
  signed-in workspace** (`g_ws`, capped at `MAX_WS`) and ticks *all* of them every
  frame, rendering only the active one — so a workspace you aren't looking at
  keeps receiving and counting unread, and the header shows an "N elsewhere"
  badge. `Ctrl+W` (or launcher "Switch workspace") opens the **switcher**: each remembered
  workspace with its connection dot, account, and unread count, plus an
  always-present **"+ Sign in to a new workspace"** row; `d` forgets a closed one.
  The list comes from the store's **workspace book** (§5) unioned with the open
  sessions, so a workspace with no running client is still offered — selecting it
  reconnects silently on its stored session token, falling back to the login box
  pre-filled from the book. Each session carries its own focused channel, scroll,
  and half-typed message, restored on switch-back, and nothing crosses between
  workspaces: separate connection, credentials, model, and cached history.
  **Composer autocomplete:** as you type, a live suggestion strip offers
  context-aware completions — `#channel` names, `@user` names, and `:emoji:`
  shortcodes (inserting the real Unicode emoji). Tab accepts the first and
  cycles; on an empty composer Tab enters navigation mode.
  **Feature surface**, over the lean core loop (sidebar, focus/switch, history
  backfill on open, live messages + display names, send, unread, scrollback,
  reflow, per-nick colors) — each of the following surfaces one engine feature
  on the wire —
  - **reactions** — emoji aggregates with a `[n]` "you reacted" marker; `r` on a
    selected message (the emoji picker) or the message menu's "Add reaction"
    toggles a reaction (exercising the wide-char/emoji correctness that justified
    the toolkit).
  - **edit/delete** — the message menu (or `e`/`x` on a selected message); an
    `(edited)` marker + `[message deleted]` tombstone.
  - **typing indicators** — throttled `TYPING` while composing; `✎ X is typing…`
    on the status line.
  - **threads** — the message menu's "Reply in thread" (or `t`) opens a message's
    thread in place of the channel (Enter then posts a reply), with a `↳ N
    replies` marker on the parent; Esc exits. In a thread, Ctrl+T toggles "also
    send to the channel" (REQ-062), shown as `[also #channel]` before the
    composer and in the hint line; it is off by default and off again after
    each send. Such a reply shows in the channel too, under a `↳ replied to a
    thread: <excerpt>` line (the line alone when the parent is not loaded), and
    the message menu's thread entry (or `t`) on it opens its thread.
  - **search** — Ctrl+F (or the launcher's "Search messages") overlays matching
    messages (channel, author, snippet).
  - **channel management** — `n` in the Channels pane creates a channel; the
    channel menu's Join/Open/Leave manage membership; non-joined public channels
    show dimmed with a `+`.
  - **roster + presence** — the Members panel lists the channel's own members
    (REQ-031) with online/away/offline dots + roles; the launcher's "Set
    away/online" sets your own presence. The pane does not scroll: it lists the
    roster from the top, as many as fit (a channel roster runs to 500).
  - **direct messages** — `n` in the Members pane (or a member menu's "Message")
    opens a 1:1 DM, titled `@peer` in the sidebar (the daemon reports the DM peer
    in `CHANNEL_INFO`).
  - **logout** — the launcher's "Log out" revokes this session server-side and
    quits once the connection drops.
  - **who-reacted** — `w` on a selected message (or the message menu's "Who
    reacted") overlays the full reactor list, each reactor paired with the emoji
    they used (REQ-071).
  - **email settings** — "Email settings" in the launcher edits them as one
    line, `mentions 30; digest weekdays 08:00; devices on`
    (`libs/ocapp/src/oca/emailprefs.c`), and "Notifications" shows it, or that the
    workspace sends none. The graphical client has them as rows of Preferences,
    Notifications, and Admin shows the workspace's in Email, read-only;
  - **email in** — a channel's address is in its properties, Integrations; one's own
    is in Preferences, Notifications; New message offers an email address typed in To
    as "by email". In the terminal, the launcher's "Forward email here", "This
    channel's email address" and "Message somebody outside by email", the addresses
    themselves shown under Notifications;
  - **notification prefs + DND** — the launcher's "Notifications" overlays the DND
    window + per-channel levels; the channel menu's "Notify: all|mentions|none"
    sets the focused channel; the launcher's "Do not disturb" sets the
    do-not-disturb window (REQ-130/131; each SET returns a full sync that the
    model folds in).
  - **read receipts / seen-by (REQ-090)** — the core sends a `CLIENT_ACK`
    whenever the focused channel's read marker advances; the daemon fans each
    member's read cursor to the others as `READ_CURSOR`, and the TUI renders a
    dim "✓ seen by …" footer under the last message naming everyone (bar you)
    who has read up to it.
  - **self-service profile (REQ-240)** — the launcher's "Your profile" opens a
    modal with your name, role, id, and presence; "Change display name" renames
    you (the daemon fans a `PROFILE_UPDATED` so every roster — and your own header
    — updates live); "Change password" opens the workspace's password page in the
    browser ([AUTH.md](./AUTH.md) §8.10), where the old password is checked and the new one set;
    every device, this one included, then signs in again. "Active sessions"
    (each device signed in, with "Sign out" on every one but this;
    `REVOKE_SESSION`, REQ-182) and "Change email address" (a local account's
    own address, `SET_EMAIL`; it signs nobody in) are the Win32 client's; the
    TUI has neither. "Two-step sign-in" opens
    the workspace's page for setting up or turning off a TOTP second step the same
    way ([AUTH.md](./AUTH.md) §8.6); the terminal client's launcher has it too.
  - **admin / user management** — in the Win32 client only, a member menu's "Reset password…" (or with
    their two-step sign-in too; the menu widens to its longest item, measured
    in the text it is drawn in, so neither is cut) shows the reset to send them, copied to the
    clipboard (`oca_model_reset_text`: the workspace, the code to enter on the
    sign-in card, and the page's link only where a CA vouches for the
    certificate, since a tunnel's works on this computer alone; [AUTH.md](./AUTH.md) §2);
    an owner's or admin's People pane lists removed members too, and right-click
    on one brings them back, with the reset to set a password (`ENABLE_USER`;
    the TUI has neither the reset nor the removed list); in both clients,
    "Make admin/Make member/Remove"
    and the launcher's "Invite a user" manage users (REQ-030/033, owner/admin
    only; a `USER_UPDATED` folds each change into the roster, and someone who
    joins meanwhile arrives in an unasked `USER_LIST` and is listed at once). "Invite a user"
    asks for an email address where the workspace offers a browser sign-in — the
    invitation is bound to it, and the prompt says the address must be able to
    sign in with the workspace's provider, by name where the workspace's browser
    sources say which (`oca_model_signin_provider`: a source id `google` is
    Google, `microsoft` Microsoft) — and, where it also has password accounts, a
    blank address mints a one-time token instead, and a number is how many may
    join by one shared link (`0` for no limit; REQ-026); a workspace with
    password accounts only asks the same without the address. Anything that is
    not an address or a number (`ocw_email_plausible`) keeps the prompt open and
    says so. The invitation text
    (`oca_model_invitation_text`: the workspace, how to sign in, the expiry, and
    the link to the daemon's web client where its pages open directly) is
    printed atop the roster, which opens on it.
  - **webhook management** — the channel menu's "Webhooks" overlays the focused
    channel's incoming webhooks; "Create webhook" mints one (the 32-byte token is
    shown once atop the overlay, like an invite) — REQ-170, CREATE/LIST_WEBHOOK.
    **Deleting a webhook is not surfaced**: the core exposes
    `oca_client_delete_webhook` and the daemon handles `DELETE_WEBHOOK`, but the
    overlay is read-only, and its header still prints `(/webhook create <label>,
    /webhook rm <id>)`, commands that do not exist (both are known gaps).
  - **attachments** — the launcher's "Upload a file" streams a local file through
    the daemon (UPLOAD_BEGIN → CHUNKs within the advertised window → END → OK) and
    links it into a message; the message menu's "Download file" saves an
    attachment by id, and on a video message, where the daemon exports,
    "Save compatible copy" saves its H.264 + MP3 copy as
    `<name>-compatible.mp4` in the working directory (ARCH-135). The net thread runs one transfer at a time as a state
    machine over the frame stream; received messages carry attachment metadata
    (id, filename, mime, size), rendered as a `📎 name (size) #id` line.
    Text-only, so files are never rendered inline (REQ-140/141).

  `oca_client_set_setting` **is called by both frontends** — the TUI persists
  its sidebar sort/filter/collapse and its channel colours through it and the
  Win32 client its preferences.

  `INVITE_TO_CHANNEL` and
  `REMOVE_FROM_CHANNEL` are core entry points (`oca_client_channel_invite` /
  `_channel_kick`), and redeeming a workspace invitation is the sign-up page
  (`oca_client_start_signin` with the invitation); the Win32 client surfaces all
  three.
- **Windows (`libs/ocgui/src/ocg/` over `libs/ocgui/src/ocg/`):** the
  portable application (ARCH-80) for every surface (message transcript,
  sidebar, rails, **the composer**, every text field and every menu): an
  **SDL3 window and renderer**, primitives through **oc_gfx** (ARCH-107),
  text shaped by **DirectWrite through sdltext** (ARCH-106), inline images
  decoded by **WIC** behind the platform contract -- and the platform's own
  where it still earns its keep: the file picker, the certificate viewer, the
  taskbar, the tray, UIA. The text fields were native `EDIT` boxes once and are
  drawn now (see "The text fields are drawn"); nothing in the application
  names a Win32 call. No WinUI, no .NET, no C++. The composer and every menu are
  drawn into the scene (ARCH-98), so **`RichEdit`,
  `TrackPopupMenu`, `CreatePopupMenu` and `AppendMenuW` appear nowhere in the
  client**. The **Windows TUI** (ARCH-81) validates the core port —
  pthreads, DNS SRV, sockets — via a termbox2-API layer over the Windows Console
  API, so a GUI bug is unambiguously a GUI bug. **The GUI is
  affordance-driven — buttons/menus/dialogs/drag-drop, never slash commands**
  (those do not exist anywhere; the TUI is menu-driven too, ARCH-83).

  **Shell layout.** A **global left-nav rail** (Lucide icons stroke-tessellated
  by oc_gfx) holds the workspace avatar → switcher, six primary views (Home, DMs,
  Activity, Files, Later, Admin — the last owner/admin-gated, with a "More"
  overflow flyout), and a bottom cluster of New (+) / profile avatar. A person
  arranges the views (REQ-394): Preferences → Appearance → **Navigation** lists
  them in order, each with a show/hide box and Move up / Move down
  (`prefs.nav.<view>.show|up|down`), and right-clicking a rail view offers
  "Hide from navigation" and "Customize navigation…". Home is always first and
  shown; Admin is listed only for an admin, and while it is hidden its alert
  badge is drawn nowhere on the rail. The arrangement is kept under its own key,
  `rail`, in the GUI's synced bucket (`oca_rail_opts`, by the views' stable
  names, so a build that adds or drops a view reads another's value without
  losing one), and written only once the account's settings have arrived. A
  hidden view stays reachable: the command palette has "Go to DMs", "Go to
  Activity", "Go to Files", "Go to Later" and, for an admin, "Go to Admin",
  each doing exactly what the rail button does (`view_go`). The terminal client
  has no rail and is unaffected.
  Three self-drawn dropdowns hang off the rail and the channel header —
  **workspace** (invites, notifications, mark all read, shortcuts, storage/audit,
  reconnect, sign out everywhere), **profile** (status, away, pause
  notifications, Profile, Preferences, sign out), and **New** (channel, DM,
  group message, upload, search, jump to, browse, section, custom emoji).
  **Invite people** (as member or as admin) asks for an email address where the
  workspace offers a browser sign-in, saying the address must be able to sign in
  with the workspace's provider — by name where the workspace's sources say which,
  as the TUI does — and refusing anything that is not an address at the field, in
  red, with the form asked again;
  where it also has password accounts the address
  may be left empty for a token, and **Who can use it** says how many may:
  one person, up to 5, up to 25, or anyone with the link until it expires
  (REQ-026; a shared one is member-role only, so an invitation as admin is not
  asked). Where it has password accounts only, that is the one question. The
  answer opens the invitation — the workspace address as typed, how to sign in
  (the provider and the invited address, or the link to the daemon's web client
  where its pages open directly, and the token) and the expiry — in a
  selectable field, already on the clipboard, as a one-time secret is shown.
  Admin > Invites shows a shared one as "Invite link, 2 of 5 used". **Each
  destination has one door in the visible chrome**: an item is not repeated in a
  second menu a click away, and an icon does not open a menu something beside it
  already opens. Right of the rail sits the channel column (header with the
  workspace name, which opens the workspace menu, and a compose button, which
  starts a new message; a "Find a conversation" filter with an **Unreads** chip
  beside it, which narrows every section to what has something unread and always
  keeps the open conversation; then the channel list), the transcript, the
  self-drawn composer, and an optional members pane. **Home, DMs and Activity** render that chat shell
  (`shell_visible()`), and Home and DMs are not the same: the second column holds
  channels in one and conversations in the other (`sidebar_kind()`), and DMs shows
  an index until a conversation is picked. **Files, Later, Drafts, Threads,
  People, Admin and Preferences are full surfaces**; Activity is a list in the
  second column beside the conversation,
  answering REQ-139, REQ-143, REQ-231, REQ-223/224/228, REQ-062,
  REQ-289 and REQ-261.

  **Admin → Alerts (REQ-263)** lists the daemon's critical failures, newest first — what failed, whether it still holds, how often and when, and its message — with **Acknowledge** on each unacknowledged one and **Acknowledge all** above. The Admin rail item carries a warning-sign badge, red while any is unacknowledged and amber while an acknowledged one still holds (on **More** when Admin is folded into it); a glyph, so it is not read as unread messages, with the count in its accessible name. Entering Admin while any is unacknowledged opens this tab.

  **Admin → Custom emoji (REQ-072)** lists the workspace's custom emoji by name, each with its picture and who added it, narrowed by a search box, and is the one tab a member is shown too. It opens from the emoji picker's **Manage** link and the palette's "Manage custom emoji". **Delete** is on the rows of the emoji's creator, and on every row for admins and owners, and asks first, since the messages that used it then show the name; the list follows `EMOJI_LIST` as it arrives. By keys (REQ-269): Tab or F6 focuses the search box; Down, Enter or Tab from there, or the arrows, Page Up/Down, Home and End in the pane, select a row, highlighted; Delete asks about the selected row; Esc leaves the box, then the row. The tabs themselves take no keys, in Admin or anywhere: the palette is the keyboard's way between Admin's tabs.

  **User groups (REQ-307–309)** appear in these places:
  - **Admin → Groups** lists every group with its handle, name and size. New, Edit and Delete (confirmed) act on a group, and **People** opens its members, with Remove on each. Add people above them is the target picker New message uses (REQ-229), limited to people, yourself included, and to those not yet in the group. Up to 32 can be chosen, and Add (or Enter on an empty query) adds them in one go. The two uses share one picker, which belongs to one of them at a time: opening a group's people takes it, and New message's recipients stay in its draft.
  - A channel's menu gains **Add a group** and **Remove a group**, each a pick from the groups it lacks or has. In the members pane, groups sit under a quiet **GROUPS** subheading whose **+** (tooltip "Add a group") adds one; there are no rows of buttons — every action is beside what it acts on.
  - **Add someone** (the channel menu) and **Add people** — a person-with-a-plus icon in the channel header beside the member count, tooltip "Add people" — open the people picker in the members pane — the target picker New message uses (REQ-229), limited to people not already in the channel, directly or through a group. Several can be chosen, and Add (or Enter on an empty query) invites them all; Escape on an empty query, or Cancel under it, closes it. A click anywhere else gives the keys back, so typing in the composer never lands in the picker. A narrow window, where the pane yields to the conversation, says so. The roster on screen asks for the channel's members again whenever a `CHANNEL_INFO` for the channel arrives (the model's `info_seq`), as it does when the channel's groups change: an invite and a removal are each answered with one and nothing else, and the pane kept showing the channel as it was.
  - **Remove someone** opens the members pane on the roster: a person's Remove is on their row when hovered, dimmed with the reason for anyone a group keeps in. Both icons are named on hover after the toolbar's dwell, below the button, and have accessible names.
  - The members pane heads the roster with the channel's groups. Each group row has a Remove, which asks first, since everyone in the channel only through that group leaves with it; the menu's Remove a group asks the same way.
  - A hovered member row offers Remove, and the member menu offers Remove from channel. Someone in only through a group is marked "via @handle"; their Remove is dimmed and says why when clicked, and the member menu shows the reason in its place.
  - For a user in the open channel only through a group, the channel menu replaces Leave with the reason, and Mute is the way to quiet it. Remove for someone who is in only through a group says why instead of sending. For a channel whose roster is not loaded, Leave is offered, and the daemon's refusal says why.
  - The notice for a message that could not reach everyone it named adds "and N more" when a group named more than it lists.
  - The composer offers groups beside people after `@`, and colours a group's handle as it does a name.
  - A message naming a group I am in tints and toasts as one naming me.
  - People lists the groups above the roster, and a profile card lists a person's groups.

  **Summaries (REQ-310)**, where the daemon makes them: **Summarize** in the
  conversation's header opens a menu of the spans — Unread, Today, Since
  yesterday, Last 7 days, Custom date range — and the channel menu's
  **Summarize** and the palette's "Summarize this conversation" open the same
  menu. Custom date range is a card, "Summarize custom date range": Start and
  End fields that take a typed date, and two months side by side with ‹ ›, today
  ringed, days after today faint and not taken, the first click the first day
  and the second the last, the range between tinted; Summarize stays grey until
  both days are picked. The summary opens in the context pane, beside the
  conversation, under a **SUMMARY** header. While the daemon makes it: what it is
  summarizing ("Summarizing unreads in #general"), its place in the daemon's
  queue, and three placeholder lines. Then, as Slack's: "Summary of #channel",
  the dates, and on the right the message count and the posters' faces (each
  named on hover); the overview; each topic's title, with a chevron that shows
  or hides its details ("Less detail"/"More detail"), who was in it and how many
  messages, what happened, and under "More details" its details, each ending in
  its citations, [n], numbered through the summary; "Needs attention", its
  actions and questions cited the same way; and "More topics", the titles that
  did not fit. Hovering a citation shows the message as a card — face, who, where,
  its first four lines, when; clicking it goes to the message in the
  transcript, which scrolls to it and flashes it, as a pin does; the pane stays.
  Posters' names are drawn as mentions. Under the summary: "AI-generated
  summarization may be inaccurate." One not made keeps the header and says why,
  with **Try again** unless it was refused. While it is made, **Notify me when
  ready** closes the pane and lets it go on, and **Cancel** stops it; closing
  the pane is the same as Notify me. When one made while you were not watching
  is ready, a toast says so ("Your summary of #kudos (Today) is ready") with
  **View**, and stays until it is opened or closed (`OCP_FB_NOTICE`), which opens it beside its conversation; one not made says so with
  **Try again**. Activity lists them with the sparkles icon; clicking one opens
  it. The pane scrolls; its back arrow or close
  forgets the summary, and so does moving to another conversation. The header's
  Summarize (`header.summarize`), each topic's chevron (`summary.topic.<t>`),
  each citation (`summary.cite.<n>`) and each pickable day of the range card
  (`sumrange.day.<yyyymmdd>`, with `sumrange.prev`/`.next`) are buttons in the
  accessibility tree, invoked as a click.
- **Linux GUI (`libs/ocgui/`, its `.linux.c` platform sources,
  `make build-gui`):** the **same portable client** (ARCH-80), the same
  sources as Windows and the web, over SDL3 built for Linux with both its
  video backends: Wayland first, and X11 through the same code, SDL choosing
  whichever the session offers. Not a GTK app: the client self-draws
  everything a toolkit would supply, and asks the desktop for the rest through
  the freedesktop conventions -- D-Bus, the desktop portals, XDG directories
  and `.desktop` files -- rather than any one desktop's API, so it holds under
  GNOME, KDE and the others. D-Bus is GLib's GIO, spoken directly; no
  libdbus, libnotify, ATK or libatspi. What each part of the platform contract
  is here (`libs/ocgui/src/ocg/platform.linux.c`):
  - **Text:** sdltext's FreeType backend (`libs/sdltext/src/st/sdltext.linux.c`, ARCH-106):
    families resolved by fontconfig (`system-ui` is the desktop's own UI
    font, ARCH-97), each run shaped by HarfBuzz, a code point the face lacks
    drawn from fontconfig's fallback.
  - **Files and state:** the data directory is `$XDG_DATA_HOME/openchime`;
    the crash rings are files there, `mmap`'d; a crash report is written by a
    signal handler on its own stack. A second launch hands its URL to the
    running instance over a Unix socket in `$XDG_RUNTIME_DIR`. Autostart is a
    `.desktop` file in `$XDG_CONFIG_HOME/autostart`; `openchime://` links are
    a `.desktop` file in `$XDG_DATA_HOME/applications`, made the
    `x-scheme-handler` default in `mimeapps.list`. The session token is in the
    keyring through libsecret (`libs/ocplat/src/ocp/secret.linux.c`).
  - **The desktop:** the clipboard's files (`text/uri-list`), images and HTML
    are SDL's clipboard data; the file pickers are SDL3's dialogs, the
    portal's FileChooser; sign-in opens the default browser (`SDL_OpenURL`).
    Dark or light, high contrast and reduced motion come from the Settings
    portal (`org.freedesktop.appearance`'s `color-scheme` and `contrast`,
    `org.gnome.desktop.interface`'s `enable-animations`), each "cannot say"
    where the setting is absent. Idle time is GNOME's idle monitor, and 0,
    unknown, on a compositor that offers none.
  - **Images:** JPEG, PNG and WebP decode through the daemon's hardened
    decoders (libjpeg-turbo, libspng, libwebp), GIF and BMP through
    `stb_image`, all behind ARCH-137's byte and pixel caps.
  - **Notifications** (`libs/ocplat/src/ocp/osnotify.linux.c`): the desktop's
    notification server, `org.freedesktop.Notifications`. A second for the
    same conversation replaces the first, a read conversation's is withdrawn
    (`CloseNotification`), the sound is the freedesktop sound theme's name,
    and a click or a button comes back as `ActionInvoked`, the click carrying
    the conversation's `openchime://` link. The reply box is offered only
    where the server lists `inline-reply`. With no server, the client's own
    notification window carries on, as when Windows' chain runs out.
  - **Accessibility** (`a11y.linux.c`, ARCH-99): the published snapshot as
    AT-SPI objects on the accessibility bus -- each item's name, role,
    extents and states (focused, selected), its automation id as the
    accessible id (REQ-290), the composer's text and caret through the Text
    interface, `DoAction` raising the same invoke event a UIA invoke does, and
    announcements spoken through an announcement event. There is no system
    caret to place: assistive technology reads the caret from the Text
    interface.
  - **Capture** (`libs/ocav/src/ocv/capture.linux.c`): the camera and the screen
    through the Camera and ScreenCast portals, the frames read from the
    PipeWire stream the portal opens. The portal's own dialog picks the
    screen or window; a refused or dismissed request is the same "denied" as
    Windows' privacy block. No V4L2 device is opened and no X11 screen grabbed.
  - **The tray:** `SDL_CreateTray`, a StatusNotifierItem where the desktop
    shows one, and nothing where it cannot be made (the client carries on
    without it). It is an icon with a menu, **Open OpenChime** and
    **More…**, standing for the click and the right-click the Windows tray
    takes, because SDL 3.4's Linux tray reports no clicks on the icon itself.
  - **What Wayland forbids** answers "not available", as the contract allows:
    a window cannot be kept out of another application's capture, a shared
    window or screen cannot be found on the desktop (so no border is drawn
    round it), and a window asked to sit at a screen corner (the client's own
    notification window) stays where the compositor places it. The caption's colour and the window's corners are
    the compositor's. Bringing the window to the front asks with an
    xdg-activation token where the compositor offers one, and a compositor
    may still decline. There is no taskbar badge or progress common to the
    desktops, no certificate viewer, and no privacy settings page to open.
- **macOS/iOS:** the portable client over SDL3 on macOS, with a
  CoreText backend and an Obj-C native shim where Apple leaves no C surface;
  UIKit on iOS is its own effort over the core.
- **Android:** Android views (Kotlin) over the core.
- **Web:** the portable client compiled to WebAssembly — the core and the GUI,
  SDL3 under Emscripten — served by the daemon over HTTPS from its own origin, with
  the protocol carried inside WebSocket frames (a browser opens no raw socket) and
  a shim for what the browser provides: text drawn through the canvas, an ARIA tree
  mirroring the accessibility tree, the credential store, notifications, file
  pickers and media capture. Nothing is installed: the browser loads it from the
  workspace. The application is the same sources as Windows over
  `libs/ocgui/src/ocg/` (`make build/web/openchime.js`; checked by `make test`); the design is
  [WEB.md](./WEB.md).

**Across the graphical frontends.** Win32 is the reference client (ARCH-82): it
surfaces every engine feature, and a feature is surfaced there first.
Accessibility (REQ-269) is a UIA provider over the self-drawn UI, a real system
caret and UIA events (**ARCH-99**), with an `AutomationId` and an
`InvokePattern` on every actionable element (**REQ-290**). Preferences' choices are
published as tabs named for their row and choice ("Reduce motion: On"), with
the current one marked ", selected", under ids `prefs.<row>.<value>`, the value
being what the choice stores. What a message says to a screen reader
is the person's to choose, in Preferences > Accessibility: the sender, the time,
the reactions and the replies, each on or off, the text before or after the
sender and the time, and whether a new message from someone else is read out
as it arrives. One function builds every message's name from those settings
(`libs/ocapp/src/oca/spoken.c`); the defaults read as the client always has, "<who>,
<when>: <text>", with arrivals announced. The settings are synced with the other
preferences. The recording and sharing bars are
windows of their own, so each is served as its own small tree (`recbar`,
`sharebar`: the line as Text, the buttons invokable). Rich text and its toolbar
(**REQ-220**, ARCH-100) are a shared parser in `libs/octext/src/oct/richtext.c` plus sdltext
byte ranges. Each platform has its own screen capture for sharing in calls; the
codec and the transport are in the core (REQ-161, [CALLS.md](./CALLS.md) §6).

## 4. The wire layer (reused, already tested)

The core links `libs/ocwire/src/ocw/protocol.c` (every `ocw_encode_*`/`ocw_decode_*` for both
directions exists), `libs/ocnet/src/ocn/tls.c` (client TLS and verification), `libs/ocwire/src/ocw/framebuf.c`
(reassembly), and `libs/ocnet/src/ocn/sock.h` (POSIX/Winsock shim). The wire sequence is
[PROTOCOL.md](./PROTOCOL.md) §3–§6 and the §10 state machine. **Trust (ARCH-10,
[TLS.md](./TLS.md)):** a daemon's certificate must chain to a trusted root —
built in, or the operating system's (`OPENCHIME_EXTRA_CA` is a daemon setting,
for its own outbound TLS; no client reads it) — and name the
workspace. One that does not is accepted only if the workspace's `.well-known`
publishes its fingerprint, if the person has trusted it, or if the daemon is on
loopback (`libs/ocapp/src/oca/net.c:cert_judge`). Otherwise the attempt ends with
`OCA_EV_CERT_UNTRUSTED` carrying its fingerprint (`model->cert_fp`, `cert_changed`,
`cert_seq`), and the net thread waits: `oca_client_trust_cert` keeps it with the
workspace's credential (`oca_store_save_pin`, §5) and connects again at once; a
retry (`oca_client_reconnect`) connects again and asks again, the way back for
someone who declined. The sign-in probe judges the same way before anything is
typed (`oca_net_probe_ex`, `OCA_PROBE_UNTRUSTED`); both carry the certificate
itself as well as its fingerprint (`oca_cert_seen`, `model->cert_der`). The
question takes the shape security prompts share — the Remote Desktop and browser
warnings, and the research behind Chrome's: a title saying what is wrong ("Can't
verify this server's identity", or "This server's identity has changed" with a
stronger icon), the fingerprint as an administrator's tools print it (upper case,
colons: `oca_fingerprint_format`), and the safe answer as the default — Enter
declines. The Win32 client asks in a `confirm()` on the modal frame, over the
sign-in card too: **Don't connect** is the primary, **Trust and connect** the
danger button on the far left, with **Copy fingerprint** and **View certificate**
(Windows' own viewer, its "Install Certificate" disabled: that would trust the
certificate as a root for everything). Trusting a probe's certificate runs that
sign-in step again. The TUI asks on a full screen, `[y/N]`, at sign-in and for
the workspace on screen after it. Both
ask about a question that came before they first looked, as one does for a
workspace connected at start-up. A trusted certificate that
is replaced is shown as a change, not taken on the old trust; a CA-issued one
replaces the trust, which is forgotten (`oca_store_clear_pin`).

## 5. Local store

The core **stores nothing locally beyond credentials** (ARCH-88/REQ-201). There is
no database and no file: `libs/ocapp/src/oca/store.c` is a thin front for the OS
credential store (in the web client, the origin's `localStorage`, unencrypted:
`libs/ocplat/src/ocp/secret.web.c`), holding one entry per workspace with the session token, the
trusted certificate (if any), and the book fields (typed address, account,
last-used). Because there
is one credential per workspace, **enumerating the credential store is the
workspace book** (`ocp_secret_each`), and "forget" is a single delete. **The
entry is keyed by the workspace as named** (`oca_workspace_key`: its domain,
lowercased, with the port only if one was typed; an IPv6 address in its
canonical spelling, bracketed) — not by the address resolution
produced, which is an answer and can change: an SRV record moves, two names share a
front door, and the trust and the session belong to the name a person trusted. An
entry an earlier client filed under `host:port`, or under whatever was typed, is
moved to the key the first time it is found (`oca_store_adopt`) — token with its
owner, trust, device key and book fields together, never overwriting what the
name already holds. **Remember me** governs the session, not the trust: off
(`oca_client_start_verified`), no token, account, device key or switcher entry is kept,
and a certificate the person trusted still is — it is not a secret, and without it
they would be asked about the same certificate every time (ARCH-10).

**A workspace that moved is re-filed.** A managed workspace can change its address,
and answers at the former one for a while; a self-hosted workspace first added by
its IP address is given a name by central, and answers at both. Its daemon says
where it is now (`WORKSPACE_ADDRESS`); when that is another key, the net thread moves what is kept
to it (`oca_workspace_move`, which adopts as above), shows the new address in the
book, and names it on the next connection. `OCA_EV_WORKSPACE_MOVED` carries the new
key, and the model says so in the status line.

**A refused session is `signed_out`, not an error.** When a stored or reconnecting
session is refused and there is no credential to fall back on, the core drops the
dead token, raises `OCA_EV_SIGNED_OUT` and stops; the model's `signed_out` is set
until the next successful sign-in. Both frontends answer it by opening that
workspace's sign-in with the workspace filled in — over another live workspace
where there is one — and neither starts a browser sign-in unasked.

  **There is no plaintext fallback** on a native client (the web client's store
  is `localStorage` itself, base64 and not encrypted). Where no store exists — headless, no D-Bus,
  a locked keychain — `oca_store_save_session`/`load_session` simply do nothing, so
  that machine keeps no session and the user signs in again next launch. Opening a
  store also **erases any `state.db` an older build left behind**, so upgrading
  costs one re-sign-in (and a self-signed daemon's certificate asked about again)
rather than leaving a plaintext credential
  on disk. No macOS Keychain backend is written.

**One credential per workspace holds six things**, in a flat versioned blob
(`SEC_VER`) rather than a schema:

- the **session token**, which is what makes silent reconnect across a restart
  work (REQ-100);
- **whose token it is** — the account it authenticated as. A workspace holds one
  credential, so without this a client told to sign in as somebody else rode in
  on whoever signed in last: the credential it was handed was never consulted,
  and the second person on a machine simply *was* the first. It is written only
  by `oca_store_save_session`, in the same write as the token, and cleared with
  it. It is deliberately **not** the book's account below, which any frontend
  writes before it knows whether the sign-in worked — reading that one instead is
  exactly the bug, and it looks like a fix until two people share a machine;
- a **trusted certificate** (REQ-183): the fingerprint of a self-signed daemon's
  certificate the person accepted. Not secret but integrity-sensitive — rewriting
  it is how a man-in-the-middle is accepted — so it lives where the token does
  rather than in a file anyone can edit;
- the **workspace book** fields (REQ-012) — the address the user typed, the
  account, and a last-used stamp;
- the **device key** (ARCH-113) — this device's X25519 private key for calls in
  the workspace, made on the first call and forgotten with the session on sign
  out. It is the most secret thing here, and here for the token's reason: this is
  the one place the client keeps anything;
- the **private-DM peers** ([PRIVATE-DM.md](./PRIVATE-DM.md) §5) — for each person this account has
  had an encrypted DM with, their user id and a fingerprint of the device key
  they used, so a later handshake with another key is noticed.

**Migrations read rather than convert.** Versions 2, 3 and 4 each appended a
field at the end (the token's account, the device key, the private-DM peers), so
an older entry is a byte-exact prefix of a newer one: it is read as it stands (a
version 1 entry with the account unknown), and the next write of anything
upgrades it in place. Refusing it would have dropped that
workspace's trusted certificate along with its token, and the person would be
asked about it again. The rule this pays for: a token whose account is unknown is not
reused when a caller names an account — one browser sign-in, once, rather than a
client that is quietly the wrong person. **Downgrading costs more**: an older
client cannot read a newer entry and its next write drops the entry, so going
back a release is one re-sign-in (and a self-signed daemon's certificate asked
about again).

**A token belongs to one account, but a workspace has room for one token.** So a
launch that names an account gets that account, and a launch that names nobody —
a silent reconnect — gets whoever signed in last at that address. Two accounts on
one machine therefore means naming the account each time.

**Cached history does not exist**, and the **offline outbox is in memory** on the
net thread for the life of the process (ARCH-88). Every message, thread
reply and poll is kept there with its idempotency token until its `SEND_ACK`, so one
composed while disconnected, or in flight when the connection dropped, is
resent on reconnect and deduped by the daemon. One the daemon refuses for good
leaves it too, and its text goes back to the composer it was written in, or to that
conversation's or thread's draft; one refused for the send rate, or for a fault of the
daemon's, stays for the next connection. But **a message still queued when
the process exits is lost**, which is why a frontend warns on quit while the
outbox is non-empty.

The store is owned by the net thread. An unusable store just disables persistence
and the client runs in memory. The TUI resolves
`$HOME/.local/state/openchime/state`, purely as an on/off flag — nothing is
written at that path, and resolving it deletes a pre-ARCH-88 `state.db` if one is
there.

**Reconnect and offline (REQ-100/101/102) are complete**, at the stated cost:
no offline reading of history, and a queued message dies with the process.

## 6. Auth + reconnect/offline

**In-session auto-reconnect (REQ-100/101).** The net thread runs one
connection after another in a loop: it captures the `session_token` from
`AUTH_OK`, and on an unexpected drop it silently re-authenticates with that token
(`OCW_AUTH_SESSION` — no password) under exponential backoff, then
`BACKFILL_REQUEST`s each known channel from its last-seen message id to recover
anything missed while offline. The in-memory model is preserved across the blip
(replays dedup on the high-water mark), so a reconnect is invisible beyond a
brief status line. A graceful logout (the launcher's "Log out") or a fatal
reject (bad version, expired session) ends the loop instead of retrying. The net thread tracks its own
per-channel high-water for the reconnect cursors; a headless test bounces the
daemon and asserts the client re-auths, keeps its history, and can send again.
While backing off, the status line counts the wait down (`Connection lost:
reconnecting in Ns…`; the TUI appends its own `(Ctrl+R to retry now)`, since a
keybinding belongs to a frontend and not the shared core), and
`oca_client_reconnect` (bound to
`Ctrl+R` in the TUI) cuts the current sleep short to retry immediately.

**Cross-restart reconnect (via the §5 store).** The net thread
pre-loads a still-valid stored token and any certificate the person trusted, so the
*first* connect after a relaunch already uses `OCW_AUTH_SESSION` — no password
prompt. A rejected token (expired/revoked) is dropped and the workspace is
`signed_out` (§5); logging out clears the stored token.

**The offline outbox (REQ-102)** is §5's. **One outbox per connection**, and so one count
per connection: `oca_net_outbox_pending` answers for the `oca_net` it is given, and
a frontend with several workspaces signed in adds them up (the Win32 quit prompt
does). A single global written by every net thread would make the answer
whichever thread published last — a workspace holding unsent messages reporting
none, which is exactly the case the prompt exists for.

**Finding a workspace never holds up the app, and has no time limit**
(`libs/ocapp/src/oca/lookup.c`). Resolving the name and probing the server run
on a thread of the lookup's own; the app polls for the result and draws
"Connecting to <host>" with a way to cancel. The wait ends when the server
answers, refuses or hangs up, or the person cancels (`oca_lookup_end`, which
wakes the socket wait through `cancel.c`): a slow server is not an unreachable
one, and how long to wait is the person's to say. The `.well-known` document is
waited for too, since it may name the certificate the server must present. A
workspace with a stored session is opened by `oca_client_start_named`, whose
network thread makes the lookup; the sign-in that follows has no limit either,
short of the five minutes in the browser. "Remove unreachable" counts no time
either: it looks up every remembered workspace not connected at once, each row
"checking…" until it answers or is "not reachable" (refused, dropped or not
found), and the person picks which to remove, any of them at any moment; one
not reachable is picked as it is found, and closing the dialog gives up the rest.

**Workspace resolution (REQ-010/011,** `libs/ocapp/src/oca/resolve.c`**).** A
user-typed workspace — a full domain (`chat.acme.com`) or a bare
name (`acme`, which gets the service suffix — or, in development mode,
`$OPENCHIME_DEV_SUFFIX` — appended) — resolves by plain DNS: SRV (`_openchime._tcp.<domain>`) first; else the
domain at 443, unless `https://<domain>/.well-known/openchime` names a `port`
(and, optionally, a certificate `fingerprint`, [TLS.md](./TLS.md)). A resolution failure is a distinct status, so the
TUI tells "workspace not found" apart from "could not reach the server" (connect)
and "auth failed" (login). The TUI accepts `<workspace>` (resolved) or a raw
`<host> <port>` (dev/local); an explicit `:port` on the workspace
(`chat.acme.com:9000`) pins the port and skips SRV. **An IP address is dialled
as typed** — `192.0.2.7`, `192.0.2.7:8443`, `[2001:db8::7]`,
`[2001:db8::7]:8443`, or a bare `2001:db8::7` — at the port given or 443, with
no SRV query, no DNS lookup and no `.well-known` request, so a client on an
air-gapped network contacts its daemon and nothing else. The address is kept in
one spelling (`inet_ntop`'s), which is also its credential-store key, and text
that shows a host and port (`oca_hostport`) brackets an IPv6 one. Loopback
(`oca_addr_is_loopback`) is `127.0.0.0/8`, `::1` in any spelling, an
IPv4-mapped `127.x` and `localhost`. The Win32 sign-in form's advanced mode
takes a bracketed IPv6 address as an address, as it does an IPv4 one. Outside
advanced mode the form shows the suffix beside its workspace field only while
what is typed would get it — nothing yet, or a bare name — and never beside an
address, a `:port`, a dotted name or `localhost`
(`oca_workspace_takes_suffix`).

**The local login box (REQ-020 local mode).** With no credential and no
stored session token, the TUI shows a modal **Sign in** dialog — the workspace
and *Remember me*, **no password** ([AUTH.md](./AUTH.md) §8.10). Enter signs in to local
accounts with a **device code** (§8.11); Ctrl+B takes the workspace's browser
source where it has one. A direct connection's provider needs a browser on the
same machine, since its answer comes back to this machine's loopback; a terminal
without one signs in to a local account by device code. The code's screen shows where to go and the code, the
URL as a QR code (`libs/tuikit/src/tk/qr.c`, qrcodegen, half blocks, light modules on a dark
ground, xterm colours 7 on 8) where the terminal has room,
the daemon's fingerprint where the browser will warn about its certificate, and
the time left; it also opens the page where there is a desktop to open it on,
and Esc cancels. A `host port` command line connects directly to that address
(dev/local); sign-in is still by browser or device code. The dialog resolves the workspace on submit
(inline "not found"), then connects; an auth failure keeps the box up with the
reason to retry. *Remember me* gates whether the
session token persists (the store) or stays session-only. A returning user with a
stored token skips the box entirely (silent reconnect). Cross-cutting: the model
gained a sticky `last_error` (not overwritten by "disconnected") so the flow can
tell auth-failure from unreachable.

## 7. Build

The core + TUI build on the host (`make build/openchime-tui`, linking the archives of
`libs/ocapp`, `libs/octui`, `libs/tuikit` and the wire submodules, and `external/utf8proc`, with
`termbox2.h` compiled `TB_IMPL` in one TU), like the daemon — no cross-compile,
no container, no external build system. termbox2 and utf8proc are **vendored as
committed single-file source** in `external/` (like jsmn, pinned to termbox2
v2.5.0 / utf8proc v2.11.3), both MIT, so local and CI share identical sources with
no transitive dependencies of their own (ARCH-75); the TUI's one optional
system link is libsecret-1, for the keyring, where `pkg-config` finds it. The GUI is one application
(`libs/ocgui/`) compiled with its platform's sources: `make build`
cross-compiles it with the pinned llvm-mingw over the `.win32.c` sources
and the SDL3 and mbedTLS built for Windows, and builds the same
sources natively over the `.linux.c` sources, with SDL3 built for Linux
(`tools/build/sdl3_linux.sh`) and the system packages it needs
([DEVELOPMENT.md](./DEVELOPMENT.md), "The Linux GUI"), and a macOS build will be the same sources
over its own platform directory. Release artifacts
come from CI/CD, never a dev machine.
The web build (`make build/web/openchime.js`, [WEB.md](./WEB.md)) fetches its pinned Emscripten and
builds mbedTLS, SDL3 and the codecs for wasm once into `build/wasm/`, beside the
native trees.

## 8. The graphical client

The rules and the surfaces of the portable GUI (§3, Windows, Linux and the web) that a
change to it has to keep.

### Components

`libs/ocgui/src/ocg/` is one component per feature ([STRUCTURE.md](../STRUCTURE.md) §4), each a header
that declares only what other components use and a source (with parts where a feature
has several: `composer.table.c`, `workspaces.signin.c`). They sit in layers, and a
component uses only its own layer's components below it and the layers under it --
never one above, so there is no cycle (`tools/policy/structure.sh` checks it):

| Layer | Components |
|---|---|
| The platform | `platform`, `gfx`, `theme`, `typeface`, `motion`, `a11y`, `keys`, `harness` |
| The base | `ui` (the shared state, the scale, the clock, invalidation, and the hooks below), `crash`, `draw` (primitives, text, glyphs, icons, avatars, the image cache), `field`, `history`, `feedback`, `menu`, `modal` (the frame, forms, confirm), `reactions`, `emoji`, `msgtext` (a message laid out and drawn, for every view that shows messages) |
| The features | `composer` (and its parts: dictation, New message, the poll composer, send later, the table editor, the upload tray, video messages), `calls`, `bars`, `transcript`, `thread`, `sidebar`, `header`, `palette`, `search`, `members`, `dms`, `files`, `activity`, `summary`, `status`, `reminders`, `jumpcal`, `prefs`, `shortcuts`, `about`, `chprops`, `admin`, `messagemenu`, `voice`, `lightbox`, `notify`, `toasts`, `workspaces` (and `workspaces.signin`), `wsmgr` -- a feature uses another only one way: never one that uses it |
| The program | `access`: the window's accessibility tree, published after every frame (ARCH-99); `dispatch` (and `dispatch.modal`): what only the program may do -- the command dispatch, the modal frame's dispatch, opening a conversation, changing workspace -- registered by `main()`; and `main.c`: `main()`, the loop, the inbox and the window's events, the click and key dispatch, `paint()`, and the test harness |

**Channel properties** (`chprops`) is a channel's details and settings in one
dialog, opened by clicking the channel's name in its header, from the About
tab's "Channel properties…", or from the channel menu ("Channel properties…";
"Webhooks" opens it on Integrations). A DM opens
none. Its header has the star, the notification level and Start a call; its
tabs are About (name, topic, description, who created it and who manages it,
Leave), Members (the roster, searched, with Add people and each person's
Remove), Integrations (the channel's webhooks) and Settings (visibility and
archive); its footer copies the channel's id. A change is offered only to
whoever the daemon lets make it, and only to a member of the channel: the topic
and description to any member, rename and archive to a manager of the channel,
an admin or an owner, visibility to an admin or an owner. Its actions are the
About tab's (`ocg_about_act`); a form or a confirm opened from it is drawn in
its place and gives it back when it closes. Left and Right move between its
tabs, Tab and Shift+Tab between its controls, Enter or Space presses the one
reached; the search box takes the keys once it is clicked.

A feature that needs something only `main.c` can do -- open another feature's dialog,
run a command, change the conversation, quit -- calls the base's entry point for it
(`ocg_ui_command`, `ocg_ui_select_channel`, `ocg_ui_modal_enter`, ...), which reaches
`main.c` through the hook table (`ocg_ui_main_hooks()`) that `main()` fills before
anything runs. Nothing calls up into `main.c` directly.

### The text fields are drawn (every platform)

The find, search, files-search and people boxes, the palette, the emoji
search, the sign-in fields, the status card's field, the summary range's two
dates and a form's fields are **drawn fields** (`ocg_field`, `libs/ocgui/src/ocg/field.h`): a UTF-8
buffer with a caret and a selection, measured and hit-tested through sdltext,
drawn into the rect the view hands it, with a placeholder, a password mode,
a multi-line mode for a form's description, an IME composition shown inline,
and the keys every field has (the arrows, Home and End, word steps, Ctrl+A,
copy, cut and paste through SDL's clipboard). Each owner adds its own keys
through a hook -- Enter submits the search, Esc closes the picker, Tab moves
between the sign-in fields -- and a change hook, which is what the native
`EN_CHANGE` was. The composer is the same idea with its own, richer editor
(ARCH-98).

They were native `EDIT` children once. A child window composited **above**
the rendered scene, so a control left visible while its surface was not drawn
floated over whatever was -- the recurring failure class the rule below was
written for -- and a native control is the one thing a second platform
cannot reuse. Drawn, a field is part of the scene: z-order is paint order,
and the web client draws it the same way.

**Every field's visibility is still decided in one place, `layout_natives()`**
(the name kept so the rule's history reads), from three shared predicates --

- `sidebar_kind()` -- what the second column currently holds (channels · DMs ·
  activity). Anything that depends on the column's *content* asks this, not
  `transcript_shell()`, which only says whether the middle column is the
  conversation shell.
- `main_is_conversation()` -- whether the middle column is something you can type
  into. The DMs view has a sidebar but shows an index until you pick someone;
  the index has a header of its own ("Direct messages" and New message, which
  opens the New message pane as the sidebar's compose button does; Back and
  Forward are in the top bar), so a banner -- the demo notice, a lost connection -- sits under a
  header there as it does over a conversation, never under an empty strip.
- `window_is_covered()` -- whether a modal, the palette, the lightbox, a menu or
  the sign-in card owns the whole window.

A hidden field is not drawn, takes no click and gives up the keyboard. **And
the drawing must ask the same question as the field**: a box painted around a
field that is hidden is a field you cannot type into. A new view or overlay
has to name itself in one of those predicates. It cannot silently inherit
another surface's fields.

*A predicate whose default is a real answer* is the trap this fix walked into
itself: `sidebar_kind()` returns `NONE` for a view with no second column, and
`NONE` is the enum's zero -- a fallback that is a real answer (`CHANNELS`, say)
hands that answer to every view its author has not thought about.

**The keyboard has one owner.** `g_focus` is the drawn field with the
keyboard, or NULL for the window itself (the composer, the menus, the
shortcuts) -- what `SetFocus`/`GetFocus` did for the native children, as one
variable. A press outside every field returns the keyboard to the window, as
clicking a native window did; the shortcuts (`accel_dispatch`) run before any
field sees a key, as they always have.

**The four search boxes are one control.** Find a conversation, the top bar's
search (messages, files or people, by view), Jump to (Ctrl+K) and search emoji
are each a field over chrome the client draws, and all four are built the same
way:
`search_box_draw()` draws the chrome -- `SEARCH_BOX_H` tall, following the text
scale, with the glyph centred -- and `search_text_box()` is where the field's
text goes, after the glyph, up to the right inset. The field wears the UI
token (`g_ui`), so it follows the text size and the DPI as everything else
does.

A new gated field (Admin's "Search custom emoji" box, `g_efind`, is the model)
is gated on the view it belongs to -- never on a predicate that merely happens
to be true there.

### The top bar and its one search field (REQ-080)

A **top bar** spans the window above the rail, the sidebar and the view,
`TOPBAR_H` tall (it follows the text scale), with Back and Forward at its left
(`header.back`, `header.forward`; Alt+Left and Alt+Right as before) and one
search field in its middle (`topbar.search`), room on the right left for later.
The scene below it is drawn as it always was: the drawing layer is given an
origin (`gfx_set_origin`) that far down, the pointer is moved up by as much
before any handler sees it, and the accessibility rectangles and the
input-method area are moved down to match, so every view, pane, menu, modal
and popover keeps its own coordinates and the bar sits above their zero, at
negative y (`g_scene_dy`). `client_rect` gives the scene the window less the
bar. The sign-in card has no bar.

The field replaces the Files and People views' own boxes and the search
overlay's query box. What it searches, and what it says while empty, is one
function in the client core (`oca_model_search_target`): in a channel, "Search
#name", its messages only; in a DM or group DM, "Search" and its names, its
messages only, by the conversation's id (`SEARCH`'s `channel_id`, [PROTOCOL.md](./PROTOCOL.md)
§5.11); in an end-to-end DM, which the server cannot search, "Search messages",
everywhere; in Files, "Search files", filtering as you type; in People,
"Search people", the same; anywhere else, "Search messages", everywhere.
Enter runs a message search and shows its results in the search pane, the
query kept in the field and the "Filters:" line saying what was understood; a
search limited to one conversation offers **Search everywhere**, which runs it
again with no limit. A typed `in:` wins over the conversation: no id is sent,
and `in:` works by name. Escape clears the field and closes the results.
Ctrl+F gives the field the keyboard with its text selected.

**The results' filters panel** (REQ-081) sits at the top of the search results,
under the field: **From** (a picker of everyone by display name, Anyone first),
**In** (a picker of your channels, Anywhere first), a box each for Files,
Links, Images and Videos, and **After**, **Before** and **On** date fields
(YYYY-MM-DD, resolved in your own timezone as typed dates are). The query text
is the only model: the panel is drawn each frame from `oct_searchq_parse` of the
field's text, and each control writes its one operator back through
`oct_searchq_set` (libs/octext/src/oct/searchq.c) and runs the search again in its order and
its conversation, so a choice in the panel and the same operator typed give the
same `SEARCH`. A name with a space is written quoted; On replaces After and
Before, and either of those replaces On. From the field, Tab moves into the
panel and on through its controls in the order drawn (Shift+Tab back); Space
turns a box over, Enter opens a picker, turns a box over or applies a date,
and Escape closes the results. Each control is published as
`search.filter.from`, `search.filter.in`, `search.filter.has.file`,
`.has.link`, `.has.image`, `.has.video`, `search.filter.after`, `.before` and
`.on`. The "Filters:" line still says what was understood.

### Shortcuts belong in the message loop, not a window proc

The shortcut table in `shortcuts.c` drives **both** the sheet (Ctrl+/) and the keys, and
`ocg_shortcuts_accel_dispatch()` runs from the message loop before any window sees the message.

This is not tidiness. When the text fields were native children, the main
window almost never had focus, and a native child consumed what it did not
recognise, so a chord handled in a window proc was dead whenever the caret sat
in any EDIT box, while the shortcut sheet advertised it anyway. A drawn field
(`g_focus`) is no different: it answers the keys it knows. Dispatching from the message
loop, before any window sees the message, is what makes a chord work from every
focus.

- **A new global shortcut goes in `SHORTCUTS[]`** with an `ACC_*` action. It then
  works from every focus and appears in the sheet, because they read the same rows.
- **Focus-specific keys stay in their procs** and are `ACC_NONE` rows in the table:
  Enter sends only in the composer; Esc means something different in every surface.
- **Shortcuts are suppressed while a modal is open** — a modal owns the window, and
  opening a second surface behind it would leave two things claiming the screen.
  Esc and Enter reach it through `modal_key`.
- **The keyboard on a message.** Ctrl+Up / Ctrl+Down put the keyboard on a
  message, and Shift+F10 (or the Menu key) opens its menu (REQ-264). While a
  message has the keyboard, a single letter runs that menu's item on it: `e`
  Edit, `r` react (the emoji picker, as "More reactions"), `t` its thread (open
  or reply), `p` Pin or Unpin, `f` Forward, `s` Save for later, `u` Unread from
  here, `m` Remind me (its choices open, the first highlighted) and `l` Copy
  link. `e`, `r`, `t` and `m` are the terminal client's letters for the same
  actions. A key looks its item up in the menu built for that message
  (`kb_msg_key`), so it does only what the menu offers there; a letter whose item
  is not offered does nothing, and is not typed. Upper case is the same key;
  with Ctrl or Alt held, or while a menu, a modal, a drawn field or an edit has
  the keyboard, letters are what they were. Edit and the thread take the
  keyboard off the message, to the typing. The sheet lists them.

### Modals: one frame, explicit commit

Every modal is drawn by `ocg_modal_frame()` (`modal.c`) from an `ocg_modal_spec`. The
frame owns the scrim, the card, the title bar with its close button, the footer
rule and the button row; a caller draws only content and decides none of that.
One frame, four callers:

- a dialog card is an `ocg_modal_spec`,
- a middle-column pane uses **`ocg_draw_pane_header()`** instead — its own header with a
  real ✕ and no modal furniture, because a pane is not a modal: it fills the
  middle column and the rest of the app stays live beside it,
- a typed form is `form_dialog()` **on the frame** (below),
- and a confirmation is `confirm()`. Exactly one native message box exists, in
  `on_close_request`: quit has to be answered before the window goes away, and our own
  frame needs a message loop that is about to end.

**Explicit commit, never live-apply.** A form modal declares `snapshot`/`restore`
and the frame copies its values on open, so `Save` commits and `Cancel`/`✕`/`Esc`
put them back — all three meaning the same thing. Live-apply makes Cancel a lie:
it either does nothing, or has to undo changes nobody recorded.

**Dialogs stack.** A dialog opened from another returns to it when it closes,
whichever way it closes — Remove in Workspaces asks its question and the list is
still there afterwards, a row shorter and scrolled where it was, so several can
go in a row. `modal_enter()` remembers the opener's flag and `modal_finish()`
hands it back without re-taking its snapshot: the dialog on top was a detour, not
a second opening. Only the list dialogs are resumable; a form, the status card
and the schedule card hold half-typed input that is collected as they close.
Leaving is not closing: anything that calls `close_overlays()` — switching
workspace, signing out — empties the stack, so removing the workspace you are in
does not hand the dialog back on top of the sign-in.

**A dialog keeps the view it was opened over only where the view is the
point.** The your-account dialogs move the window to Home; a confirmation and
the schedule card keep the view they are about; and the sign-in card is kept
under any dialog opened over it. The attempt "Have an invite?" or "Have a reset
code?" starts is watched only while the card is the view, so a dialog that
moved to Home would leave that attempt running with nobody watching it.

**The Workspaces list scrolls** between a fixed header and footer, on the shared
overlay offset the wheel already drives for a modal. The arrows, Page Up/Down,
Home and End move a row focus the paint keeps in view, and Delete asks to remove
that row. A row's buttons are published as `wsmgr.<remove|signout|go>.<address>`,
clipped to the list, and a hit-box scrolled under the footer takes no click.

Not every modal is a form. Workspaces performs immediate irreversible actions and
Shortcuts is a reference sheet, so neither snapshots and both carry one dismissing
button. Where the setting lives on the SERVER — per-channel notification levels —
`restore` re-sends the snapshot rather than writing a local, and only for rows
that actually changed.

#### `form_dialog()` — our frame, our fields

`form_dialog(owner, title, fields, n)` is the generic typed form (`FF_TEXT`,
`FF_PASSWORD`, `FF_CHECK`, `FF_CHOICE`, `FF_SELECT`) behind every typed form in
the client —
topics, renames, webhooks, invites, sign-up, keywords, priority people, the
custom pause time, profile fields, sections and more. It splits the work
deliberately:

- the **text fields are drawn fields** (`field`, "The text fields are drawn"),
  like every other text field in the client;
- the **chrome is ours**, because sixteen grey Windows-95 boxes in the middle of a
  themed app were never worth it — and none of them was dismissible the way every
  other sheet is.

**The tree publishes what is REACHABLE, not what was laid out.** Two rules, both
about rects that describe space an element is clipped away from — which reads as
bounds to a screen reader, and is wrong:

- **A scrolling surface's rows are clipped to it.** A row's rect is in the list's
  own coordinates, so the topmost one routinely starts above the list and the
  last ends below it. It is published as the part that lands on the surface, and
  a row scrolled out entirely is not published. `acc_push` does this for anything
  drawn while `g_acc_surface` is set; the transcript's rows do it by hand,
  because they are published with a name and an id rather than through it. Before
  this, the first transcript row claimed 80 device pixels of the channel header
  and paired with both its buttons.
- **A surface that did not draw this frame publishes nothing.** The transcript's
  rows outlive the frame that made them, so a view drawing no transcript — Files,
  Threads, People — published the last one's rows over its own. `g_msglist_drawn`
  is set by `draw_msglist` and cleared each paint, the way `g_caret_placed` is.
  The hover reaction strip is the same story with a shorter fix: `draw_msglist`
  already refills it whenever it runs, so clearing it each paint is enough to
  make it empty unless this frame drew it.
- **A RECT is a hit-box as much as a row is.** The conversation header's listen
  button and member chip are set where they are drawn, so the Files view — which
  draws its own header with an Upload button in that corner — inherited the
  listen button's rect and the fit check paired a button nobody could see with
  the one really there. They are cleared in `render_scene`'s reset block beside
  the row arrays, where the call header's own button already was.
- **A popup declares its layer.** The quick reactions float over the row they
  belong to, so they are published with `g_acc_layer` raised, as the new-message
  matches are; the overlap half compares within a layer, and covering the row is
  what the strip is for. Six chips over one row was twelve reported collisions
  for a pointer resting on a message.

**Prose gets `FF_MULTILINE`.** A drawn field in its multi-line mode, and the one
rule that changes is Enter: in a multi-line field it is a new line, so saving
moves to **Ctrl+Enter**, as it does in every editor that has both; Esc still
cancels from anywhere. There is no scrollbar — the field follows the caret
instead, and the wheel and the arrows reach every line. The
box is five lines at least and grows to the value it opens with, up to sixteen
(`form_multi_h`): the field counts the lines it wraps that value into once it has
its width (`field_line_count`), and the form is painted and placed again at that height, so a text
shown to be read and sent — an invitation, a reset with its code — is all on
screen, since nothing about the field says that it scrolls. A channel's description is its first user.

**Text gets the height its glyphs need, not a round number.** A rect written as
`y + 80` is three lines at 100% and not two at the largest text size on a scaled
display, and the difference is a sentence losing its last word inside a box every
rect-based check calls correct. `text_rect()` measures instead. A field that must stay ONE line, like the
composer's cue, takes a non-wrapping format so it ends in an ellipsis rather than
wrapping into a second line there is no room for, and its rect is the format's
pinned line box.

**A choice of emoji is never typed.** The quick reactions are six slots in
Preferences → Messages, each opening the emoji picker for that slot: the same
picker the status dialog uses, floating over the card that owns it
(`picker_floats()`). A pick already in another slot swaps with it, so the set
never offers one reaction twice, and the last emoji left cannot be cleared.
The set is still stored as catalogue shortcodes. A skin-toned pick resolves to
its base, and the workspace's own emoji are not offered.

**The picker leads with the emoji you use** (REQ-265). With nothing searched,
it opens on a "Frequently used" row before "This workspace" and the
catalogue: the emoji used last, then the rest by how often, at most ten
(`oca_emoji_usage_rank`, `libs/ocapp/src/oca/complete.c`). A pick that goes into the
composer or adds a reaction counts; taking a reaction back, a status emoji, a
quick-reaction slot, the quick-reaction strip and a typed `:shortcode:` do
not. The usage is kept under its own settings key, `emoji.frequent`, in the
GUI's synced bucket, per account and workspace, as `key=count` pairs, most
recent first: a catalogue emoji by its base shortcode (it is drawn in the
reader's skin tone) and a workspace emoji as `:name:`, shown only while the
workspace still has it and never in a quick-reaction slot's picker. Up to 24
are kept, counts halve past 99, and nothing is written until the account's
settings have arrived, so a pick at start cannot overwrite them.
`Ctrl+Shift+\` opens the emoji picker to react to the conversation's newest
message (`oca_model_last_reactable`: not a deleted one, not a call event), as
the reference client binds it.

**A time is never typed either.** Pause notifications' custom end time is a
select of the day's half-hour slots, in the user's 12- or 24-hour format. The
composer's send-later menu — in a channel, or in a thread, where what it
schedules is a reply — offers
three presets (*In 30 minutes*, *In 1 hour*, *Tomorrow, 9:00*) and **Custom date and
time**, which opens the *Schedule message* card: a month calendar and the chosen
day's half-hour slots, both drawn inside the card, with a line saying exactly when
the message will go (REQ-224). Past days and slots are faint and take no click,
and Schedule checks the time again when pressed, so a slot that passed while the
card was open is refused with the reason rather than sent at once. A menu row runs
by its menu's own dispatcher (`menu_run_kind()`) whether it was clicked or invoked
through automation, because a context menu's command numbers are its own.

**`FF_CHOICE` and `FF_SELECT` are the same question at two sizes.** Choice is a
chip row — right for a handful of options you want to see at once. Select is a
closed field opening a scrolling list, for a set you scan rather than survey
(the timezone list, REQ-240). Both carry their options in `hint` as `"a|b|c"`
and both write the chosen **index** into `value`, so a caller reads them alike.

**A form with a select is measured with the list open.** The card reserves the
list's full eight rows below its fields, because the list is sized to the space
the body has: measured only to its closed fields, a one-field time picker opened
a two-row list. (And a card that wants little height stays that size: the frame's
"window too small to inset" rule is asked of the window, not of the card.)

The list is drawn **inside the card body**, flipping above the field when there
is no room below, rather than floating over the card the way the emoji picker
does — the body is clipped to itself, so a panel drawn past its bottom edge is
simply cut off, and keeping it inside the clip makes the geometry the whole fix.

**Its fields are hidden while the list is open**: the list is drawn over
them, and a hidden field takes no click and gives up the keyboard. This is the
`layout_natives()` predicate rule above, and a new field has to name itself
there too.

The fields are shown by `layout_natives()` from rects the painter recorded —
the arrangement the sign-in card already uses. Two consequences worth knowing
before touching it:

- **The form's fields do not consult `window_is_covered()`.** They are part of the
  modal; the modal is what covers the window.
- **Esc and Enter are answered by the field**, in its key hook (`form_key`), so
  the frame's Enter-commits/Esc-cancels work in the one modal where you are
  always typing.

It stays **synchronous**, by a nested message loop, because every caller reads
the answer on the next line. The loop runs from inside `on_click`; that
re-entrancy is a known, accepted property.

**Two rules the frame cannot enforce for you:**

- **Open through `modal_enter()`**, so the snapshot is always taken and the
  transient overlays are closed. The command palette and emoji picker each claim
  *every* click while open, and `layout_natives` hides their boxes whenever
  something covers the window — so a palette left open behind a modal is invisible
  and eats every click meant for the card.
- **A click inside the card that matches no control stops there.** Letting it
  fall through to the shell underneath means a stray click in a modal's empty
  space can change channel behind the dimmed card.

#### The status dialog is bespoke, and its emoji is picked

Set a status (the profile menu) is not a `form_dialog`: its card is a
content-measured bespoke body. The emoji slot is a button that opens the real
emoji picker floating *over* the card — the time-dropdown rule: drawn after
`draw_modal`, clicks claimed ahead of the frame's scrim-cancel, Esc closes it
before it closes the card, and `modal_finish` closes it with the card. The text
field offers suggested statuses (five defaults plus recent ones, kept under the
`status.recents` settings key, as the emoji picker's usage is under
`emoji.frequent`); choosing one fills emoji, text and its default
clear time in one click. The "Clear after" chips are prefilled by bucketing the
member's live `status_expires`, so the dialog reopens showing what is actually
set. The card publishes its buttons, suggestion rows and chips to the a11y
tree.

### Preferences is two-paned, and appearance applies live

Categories left (**Appearance / Messages / Notifications / System**), one pane's
rows right. **System** is where the app behaves as an application rather than as a
chat surface — what the close button does, whether it starts with Windows — and it
ends with Reset. There is no *Advanced*: it held Reset and a DPI override, the
override was not a setting a person needs (the app takes its scale from what
Windows reports, ARCH-97), and one button is not a category.

A row's hit-boxes exist only while its category is showing — the click
router and the painter share `g_pref_cat` so they cannot disagree — and the sheet
reopens on the pane you left it on.

**Appearance applies live and reverts on Cancel.** A colour, a text size and a
density are their own preview; you cannot judge any of them from a label. The
snapshot therefore covers the accent, the text size, the font, the density and the DPI, and
`prefs_restore` re-applies each through the one path that knows what it
costs (`scale_apply` rebuilds every text format and drops the raster caches;
`dpi_set` lets the next paint's scale pass rebuild them lazily).

**A colour scheme is a PAIR** — the nav rail and the accent — because they are seen
together: an accent chosen against a fixed rail could fight it, and that looked like a
bug rather than a choice. Each scheme carries both colours for both modes, and the
selected-row tint is derived from the accent rather than being a palette constant, so
a plum scheme does not leave a blue selection behind. Every rail is dark in both
modes on purpose: rail icons and labels are near-white, so a light rail would need its
own foreground set and a second contrast problem to keep solved.

**The two scale multipliers stay separate (ARCH-97).** Text size is a preference
and follows the account; DPI belongs to the display. There is no per-window zoom.
`g_text_scale` is the text size's multiplier alone; anything that caches a font
size of its own is rebuilt by `scale_apply`.

**Reduce motion is Off, On or Follow system (REQ-269).** Follow system is the
default and asks the platform (`ocg_plat_reduce_motion`: Windows' "Show
animations", `SPI_GETCLIENTAREAANIMATION`; a browser's
`prefers-reduced-motion`) at start and whenever the window gains focus, so a
change made in the system's settings is followed without a restart; an
unknown answer reads as not reduced. Reduced, three things stop moving: the
jump highlight is held at full strength for its 1.6 s and then removed rather
than faded; the upload tray's bar shows the real figure at once, its waiting
track keeps one strength and carries no sweeping light, and the done tick
appears whole; and the caret of the message box, the drawn fields and the To:
box is lit for as long as its field has focus instead of blinking. The system
caret assistive technology follows is unchanged: it is never shown (ARCH-99).
The arithmetic is `libs/ocgui/src/ocg/motion.c`, one function per moving thing, so
`make test` asserts the reduced case beside the moving one. The choice is kept
with the other preferences in the account's bucket under `M:` (0 Off, 1 On,
2 Follow system), reverts on Cancel and returns to Follow system on Reset.

**High contrast is Off, On or Follow system (REQ-262)**, the row after Theme.
Follow system is the default and asks the platform (`ocg_plat_high_contrast`:
Windows' high contrast, `SPI_GETHIGHCONTRAST`'s `HCF_HIGHCONTRASTON`; a
browser's `prefers-contrast: more`) at start, whenever the window gains focus
and on `SDL_EVENT_SYSTEM_THEME_CHANGED`; an unknown answer reads as off, and
the palette is re-applied (`palette_changed`) only when the answer moves. It is
a switch beside the mode, not a third mode: light or dark still follows the
Theme row. On, `libs/ocgui/src/ocg/theme.c` copies one of two fixed palettes,
`HC_DARK` or `HC_LIGHT`, in place of the mode's palette and the colour scheme,
the derived selection tint included; the scheme row says it does not apply,
and a scheme picked meanwhile is kept and takes effect when high contrast goes
off. In both palettes every text ink (TEXT, MUTED, FAINT, ACCENT, DANGER)
clears 7:1 against every surface it is drawn on and every control ink
(BORDER, ACCENT_DIM, ONLINE, AWAY, NOTICE) 4.5:1, which `tests/test/theme.c`
asserts from the tables. A label or icon on an accent, accent-dim or danger
fill is drawn in its own token, `OCG_COL_ON_ACCENT`, never a literal white:
white in the ordinary palettes, black in the dark high-contrast one, where no
accent light enough to read on black can carry white at 7:1. The choice is
kept with the other preferences under `H:` (0 Off, 1 On, 2 Follow system;
absent reads as Follow system), is in the Preferences snapshot so Cancel
reverts it, and returns to Follow system on Reset.

### About OpenChime: both builds on one screen

The workspace menu's **About OpenChime** (and the palette's) is a small dialog
with three rows: the client's build id and platform (`dev (web)`,
`74359c0 (Windows)`), the daemon's build id, and the protocol version. The
daemon's comes from `SERVER_BUILD` at sign-in ([PROTOCOL.md](./PROTOCOL.md) §4.3c), held in the
model as `server_build`; it reads "not connected" when signed out and "not
reported (an older daemon)" from a daemon that predates the frame. A build is
the short commit it was compiled from (`libs/ocwire/src/ocw/build_id.h`, [UPGRADING.md](./UPGRADING.md)); a
release number is a label on a build and is not in either binary, so the build
is what is shown. **Copy** puts the whole as one line on the clipboard --
`OpenChime client <build> (win32), server <build>, protocol <n>` -- for pasting
into a report.

### Help: articles and a first-run tour

The Help menu offers **Help articles**, **Show the tour**, Keyboard shortcuts, What's new and
About; the palette (Ctrl+K) offers the first two as well.

- **The articles** are twelve short pages written for the app and shipped with it, in the
  message format: getting started, channels and DMs, threads, search and its operators,
  files, calls, video messages, reading aloud, voice input, notifications and do not
  disturb, keyboard and screen readers, and your account. They are kept in
  `libs/ocgui/data/help/`, one file each whose first line is `# <title>`, in the order of
  their names, and compiled into the client by `tools/build/help_table.sh`
  (`libs/ocgui/src/ocg/help.h`); nothing is fetched. **Help articles** opens the palette in
  its help mode: what is typed is looked for in the titles and texts, any case, and choosing
  one shows it in the About card, its title as the card's, its text drawn by the message
  renderer and named whole for a screen reader, with "All articles" back to the list.
- **The tour** (`libs/ocgui/src/ocg/tour.c`): three steps pointing at the sidebar, the
  message box and the search field, each with Next and Skip (Done on the last); Enter goes
  on and Esc skips. It shows once the synced settings have arrived when `tour_done` is not
  among them, and finishing or skipping sets it, so it is not shown again on any device of
  this client type; **Show the tour** shows it again. Under the test harness it is off unless
  `OPENCHIME_DEV_HARNESS_TOUR=on`, so a flow not about it never meets it.

### What's new: this build's release notes

**What's new** is in the workspace menu after About OpenChime, in the palette
beside it, and a button on the About card. It turns the card into the notes of
the release this client is: the control plane writes them once from what the
release shipped, and the client asks its own daemon for them by its build id
(`oca_client_get_release_notes`, `RELEASE_NOTES_GET`, [PROTOCOL.md](./PROTOCOL.md) §5.16r). The
daemon asks central with its workspace credential, a signed `GET` to
`<OPENCHIME_ENROLL_URL's origin>/v1/workspace/releases/build/<build id>`, and
keeps the answer six hours; no client reaches central, and no request crosses
origins. The notes (`libs/ocapp/src/oca/releasenotes.{h,c}`) are the release's number,
date and sections of items, each with its link. The card says "Loading…" while
it asks -- the window never waits on it -- then "What's new in release N", its
date and each section's items; an item with a link opens it in the browser.
**Open on openchime.io** opens the same notes as a page,
`https://openchime.io/releases/build/<build id>`. A build that is not a release
says "This build is not a release." with a link to every release -- a source
build ("dev") is never asked about -- and a fetch that fails or times out says
"Could not load the release notes." with the page's link.

### What the window says, and where (REQ-263)

Each kind of message has one surface, decided by what it is
(`libs/ocplat/src/ocp/feedback.{h,c}`, which holds the state with time passed in; the
GUI only draws it):

- **A confirmation** the screen does not already show (copied, saved, marked
  read): a toast that leaves by itself — four seconds, longer for a longer
  sentence. Nothing for what the screen shows anyway: joining a channel opens it.
- **Something undoable** (a deleted draft or message): a toast with **Undo**, ten
  seconds, instead of a question before every delete. A message's Undo asks the
  daemon to restore it (`RESTORE`), so it comes back for everyone.
- **Progress** (sending a video message): one toast, updated in place, ending as a
  confirmation or a failure.
- **A failure with nothing to mark**: a toast that stays until dismissed, said
  assertively — one that leaves by itself is one nobody saw.
- **An ongoing state** (the connection): a banner under the tabs, the most severe
  first, said once as it starts and gone when it ends. While it is down, what was
  loaded stays readable under it; nobody, you included, reads as present (the
  model's presence is stale until the connection says otherwise); and a message
  written meanwhile waits in the composer, said there, until it can be sent.
- **A hint about a field or the composer** ("Who is this for?", a file too large):
  inline at that field or composer — above the conversation's composer, under the
  New message pane's — until the next edit; a form's field turns red and the form
  asks again.

A toast is a card sized to what it says: an icon by kind, the text wrapped, its
one action, and a close button. The pointer on one holds it; Esc dismisses the
newest; Ctrl+Shift+Z does what the newest offers. At most three show, where the
**Notices** preference puts them (bottom centre, bottom right, top right — under
the tab strip and any banner, never over them). While a dialog is open they go
to the window's bottom edge, centred under its card, whatever the preference;
where there is no room for even one, the newest overlaps the footer's empty
middle. Toasts are painted above everything, a dialog included, and take a
click before anything under them, so one can always be closed. Every
toast, banner and hint is spoken — politely, or assertively for a failure — and
each toast's action and close are published for UI Automation.

### Badges, and notifications that leave when read (REQ-138)

**Two tiers, everywhere a conversation is counted** (`oca_model_badge`): a
**count** for what is about you — a mention, a keyword, a priority person, and
in a direct message every message, since all of it is to you — and for any other
unread only the conversation's name in bold (the dot every chat client uses).
Muted shows neither. The sidebar's pill, the workspace badge on the rail (a small
dot when only plain unread waits elsewhere), the taskbar overlay (a disc with no
number for the same) and the TUI's sidebar all follow it, and each accessible
name says "N for you" or "unread".

**A notification leaves when its conversation is read.** Every conversation the
OS is showing a notification for is withdrawn from the Notification Center
(`ocp_osn_withdraw`) once its unread is gone — read here, or on another device,
since that read reaches this model too — so the Notification Center, the badge
and the app agree. A busy conversation's notifications chime at most once every
five seconds; the rest arrive silently. A notification is raised for any
conversation but the one being read in a focused window.

**Two settings, because there are two questions.** *Where* a notification
appears — Windows' notification centre, OpenChime's own window, or nowhere —
and *how much* it says (Off / Count / Preview). Someone who wants the OS
surface and someone who wants a preview are not answering the same thing.

**The default is the real OS notification**, and it is a real one: a
Notification Center toast, not a tray balloon. **Delivery is a CHAIN, not a
mechanism** — OS toast, else the balloon, else the client's own window. The
balloon remains in the chain as the one surface needing no identity, and the
chain exists because a single mechanism can fail silently: a
`Shell_NotifyIcon` that fails at logon drops every notification for the
session with nothing to reach for.

**The client's own notification is its own window** — borderless, topmost,
and never taking focus — not a panel inside the shell. A notification exists
for when you are *not* looking at the app, which may be closed to the tray. It shows the app's mark, the
conversation, and who said what; Windows already labels its own toasts with
the application, so spending the title on the app name says only what the
icon says.

**A click opens the conversation**, on every surface. The OS toast carries an
`openchime://` permalink and is activated by protocol, so it needs no COM
activator: the app already speaks those links. A URL arriving on the command
line is handed to the **already-running** client rather than starting a
second one.

**A notification can be acted on without opening the app**: a reply box and a
quick reaction, sent from the toast itself. The reply is the reason the
client registers a COM activator at all — Windows delivers an `<input>`'s text
only to one, and protocol activation, which carries the toast body's own
click, cannot. Buttons activate in the *background*, because reacting to a
message should not drag you into the application.

**Closing the window quits, unless you ask it not to.** The close button is a
setting — *Quit* or *Hide to tray* — under System, and it defaults to **Quit**,
because close meaning close is what a window button is generally taken to
mean. The cost is real and is the reason the other option exists: a client
that quits on close stops notifying, which is the whole point of the
application. Minimising is a separate switch, off by default, because wanting
the taskbar button gone while working is a different wish from wanting the
close button to mean something unusual.

**When set to hide, the app keeps running and keeps notifying.**
A chat client that stops notifying the moment its window closes has stopped
being one. The
window is restored by clicking the tray icon, and quitting is a deliberate act
— Ctrl+Q, or Quit from the tray menu — which is where the unsent-outbox
question is asked. **Said once**, by a balloon the first time it happens:
an app that vanishes without a word reads as a crash. That notice is remembered
per account, because the thing you learn is what closing does, and you learn it
once.
The fallback matters: if the tray icon could not be created there is nothing to
restore the window from, so closing quits rather than leaving
a process that can be neither reached nor closed.
A **hidden window can still be the foreground window** — `SW_HIDE` hands the
foreground to nobody — so "are you looking at this?" is answered by
foreground **and** visible **and** not minimised. Asking only the first
would suppress every toast while the window is closed to the tray, which is
exactly the case this exists for.

### Email notifications (REQ-365–367, ARCH-125)

The Notifications pane will gain the mention email (on or off, and its delay)
and the digest (on or off, its days and time); the workspace's switches and
member defaults are its configuration (ARCH-127), shown read-only. Where a level above
the person's has turned a kind off, the row says which ("this server sends no
email", "your workspace has turned this off") rather than disappearing. A link
in a notification email opens the app at a workspace, conversation and message
([EMAIL.md](./EMAIL.md) §7). Each is specified here as it is built; the design is
[EMAIL.md](./EMAIL.md).

### Images: a preview at the size drawn, and how a file comes in

**The rung matches the size.** The timeline draws an image inside a box of
260 × 160 points, so it asks for the **inline** rung; the viewer draws it up to
the window, so it asks for the **expanded** rung, and shows the inline rung,
larger, while that comes, rather than nothing. Each is cached under the
attachment and the rung (`IMG_KEY`). A GIF and a BMP have no previews and are
fetched as they are, as are avatars and a video's poster. Where the daemon has
no preview the core brings the original instead (§2), which the same cache holds
under the rung's key, drawn scaled as before. A client never asks for the
original to show an image; Save does, and the file saved is the original.

**How a file comes in**, the same in the Win32 and web clients, since both are
the one SDL application:

- **Attach**, the composer's paperclip: the platform's file picker.
- **Drop** files on the window (`SDL_EVENT_DROP_FILE`): each goes into the open
  conversation's tray, as a picked file does.
- **Paste** (Ctrl+V; ⌘V in a browser on a Mac): copied files paste as
  themselves; an image copied from any other program (`ocg_plat_clipboard_image`)
  pastes as an image named `pasted-image-YYYYMMDD-HHMMSS.<ext>`, held in memory
  and uploaded from there, never written to disk (ARCH-88).

The terminal client draws no images (ARCH-75): an image is its attachment line,
and it attaches by path.

**A PDF** is drawn as an image is, by its first page's inline rung with a "PDF" tag on it;
when there is none, by the tag and "Open to view". It opens in the same viewer
(`lightbox.pages.c`), which then shows one page at a time, fitted to the window, under the
file's name and "Page N of M": the arrows, Left and Right, Up and Down, Page Up and Page
Down and Space turn it, Home and End go to the first and last, and Save keeps the file. The
page after the one shown is asked for ahead. A page or an image that is being fetched says
"Loading…" until it comes or the core says there is none to show: every fetch ends in one or
the other (`oca_model_take_image`, `oca_model_take_missing`), a lost connection asks again, and
no client guesses from how long one has taken. Closing the viewer gives up the page it waited
for, and opening it again tries what failed. A press on the page does nothing; off it, the
viewer closes. The original is fetched only to save it (REQ-415, REQ-416).

### Agents: administration and the tag

**Administration** is an owner's or an admin's (REQ-321, [docs/details/MCP.md](./MCP.md) §3.1):

- **The graphical client:** Admin, **Agents**. New agent asks for a name, its
  first token's name and its scopes, each a checkbox with its description
  (`libs/ocwire/src/ocw/scopes.h`). A token is shown once, with its scopes and their
  descriptions, a Copy button and Done, which wipes it from memory. Each agent
  has Tokens (name, scopes, when made, when last used and from where, never the
  token; New token and Revoke) and Remove. Remove and Revoke ask first.
- **The terminal client:** New agent is in the Ctrl+K launcher under Admin; it
  asks for the name, the first token's name and the scopes, one line each,
  `[x] scope  description`. Enter on an agent in the members panel opens its
  menu: Profile, Tokens (Enter revokes one), New token, Add to the channel in
  focus, and Remove agent. A token is shown once, alone on its line, for the
  terminal's own copy; any key closes it and wipes it.

**Adding one to a channel** is the channel's member list's Add someone in the
graphical client, which offers agents to owners and admins alone; New message
and group DMs never offer one.

**The tag.** Everywhere a name appears an agent's carries **Agent**: the
transcript, the member list, mention suggestions, a profile, search results
and a summary's list of who posted (`[Agent]` and "(Agent)" in the terminal
client). A channel's member list shows its agents in a group of their own,
below the people. An agent shows no presence, status or local time, and its
profile offers no Message, Mute or Block.

### Links

An `openchime://` link opens a conversation, and a line in it, in the app. It
comes in two forms (`libs/ocapp/src/oca/permalink.h`):

- **A copied permalink**, `openchime://<host>/c/<channel>[/m/<message>]`, names
  its workspace by the address it was copied from. It opens in the workspace
  open now when that is the one it names; otherwise the app says which
  workspace it is for and asks you to switch to it first.
- **An email link**, `openchime://w/<audience>/c/<channel>[/m/<message>][/t/<thread>]`,
  names its workspace by its **audience id** with OpenChime's services: the id
  the daemon gives a signed-in client in `WORKSPACE_INFO` ([PROTOCOL.md](./PROTOCOL.md) §4.3a),
  which the app keeps beside the workspace in its book (`store.h`). The app
  opens the workspace this device is signed into, or remembers, with that id:
  the one open now, or another, switched to and the link followed there once it
  has signed in. A link for any other id says "This link is for a workspace
  you're not signed into" and connects nowhere. The link never names a server,
  so an email cannot send the app anywhere it has not been. `/t/<thread>` is the
  thread's root, which the link opens at.

A link arrives by a click (a message's link, a toast) or on the command line, as
the first argument or after `--open`; the web client takes it as `?open=`
([WEB.md](./WEB.md)). One that arrives before there is anything to open it into waits until
the workspace is signed in.

### The directory

People, channels and user groups are one view, the Directory, with a tab for
each (People, Channels, Groups) and one search across them: the top bar's
field. The rail's People and the People command open it on People; "Browse
channels" on Channels. Each tab's filters and sort are buttons that step
through their values, applied in the client to what it already holds, by
`oca_dir_filter_people`, `oca_dir_filter_channels` and `oca_dir_filter_groups`
(`libs/ocapp/src/oca/directory.c`):

- People by role; by account state, active or deactivated, for owners and
  admins (others see only active accounts); by title and by time zone, each
  stepping through the values the roster holds; sorted by name or by most
  recently active. Agents are not listed.
- Channels: public, or private ones you are in; member or not; archived or
  not; sorted by name, latest activity or members -- each channel's member
  count rides `CHANNEL_LIST` ([PROTOCOL.md](./PROTOCOL.md), since version 92). Each has Join, or
  Open when you are in it; joining keeps you in the directory.
- Groups by name or by size.

DMs and calls' chats are never listed.

### A channel's bookmarks (REQ-397)

A channel's bookmarks sit on its tab row, after the tabs and a thin rule, as
Slack has them: a chip each, in order, opening a web address through the same
"Open this link?" check a labelled link takes, and a permalink in the app.
Those that do not fit are behind "+N"; when none fits (the members pane beside
a narrow conversation) one pill holds them all, named "N bookmarks", or with
the count alone. A chip's menu (a right-click) has Open and Copy address, and
for its managers, admins and owners Edit, Move left, Move right and Remove; +
after them adds one, for those alone. The core asks for a channel's list once,
as it is first opened; every change after that comes by itself, whole. The
terminal client lists them under "Bookmarks" in the launcher, opening a web
address in the browser and showing a permalink by its address.

### Two standing UI rules

**No "…" on a command.** Not in menus, not on buttons, not in cue banners. The
convention means "this opens something", but the app is affordance-driven — nearly
every command opens something — so it decorated almost everything and distinguished
nothing. Ellipses survive only where they mean *continuation*: "Loading…",
"Reconnecting…", "alice is typing…", and the `:…:` placeholder for an emoji whose
image has not arrived.

**A marker on a tile is sized and seated BY the tile.** The presence dot is the
one that taught this: every call site passed its own centre and its own radius,
the radius was 4.5 at all six of them, and it had been tuned for the 18 DIP
sidebar tile. On that tile the marker covered better than a third of the picture
and put a grey donut through the initial; on the 40 DIP menu avatar the same
marker at a constant inset floated clear off the disc, because a fixed inset
from a bounding box is not a point on a circle. `draw_avatar_presence()` takes
the tile and nothing else — size is a fraction of it, the ring scales with the
dot, and the seat is where the bottom-right diagonal crosses the edge. A call
site cannot pass an inset, so no call site can get one wrong, and a new avatar
size is right on the day it is added. **The marker's shape says the state, not
only its colour** (REQ-122): online is a filled disc, away a half-filled disc
(the left half filled, inside a ring of the away colour), offline a ring, and
do-not-disturb a crescent, whatever the presence under it. Green against amber
is the pair red-green colour blindness confuses, so the colour only repeats
what the shape already says. `ocg_presence_mark()` (`theme.c`) decides the
shape in one place and `draw_presence_dot_dnd()` draws whatever it returns, so
the sidebar, the members pane, avatars, menus and the profile all agree.

**A person is a rounded square, everywhere.** The reference product draws every
person that way — message authors, DM rows, the profile pane, the popover and the
rail's You button alone — and a circle in one place beside a square in another
reads as two products. `draw_user_avatar()` takes no shape: the corner is a fixed
fraction of the tile (`avatar_corner()`), so a 20 DIP row avatar and a 128 DIP
profile photo are the same shape, and the presence seat derives from the same
corner.

**An expanded section that is empty says so**, in italics — the app's only italic
(ARCH-97 names weights, not styles) precisely so it cannot be read as a conversation
called "Empty". It says "No matches" instead when a find filter is what emptied it,
and "All caught up" when the Unreads chip did, because "you have none of these" and "none of yours match" are different answers and
an empty list gives the same silence to both.

**A `#channel` in a message is a link.** The completer inserts `#name`
(`libs/ocapp/src/oca/complete.c`); `oct_chanref_scan` in `libs/octext/src/oct/mention.c` reads it back
— beside the `@` scanner, because the two are one text rule and the way a rule
drifts is by being written down twice. The transcript styles a reference like a
mention and opens the conversation on release, the way a URL opens a browser.

Two exclusions, both of them "what looks like a link is one". A reference is
styled **only when it resolves** against the channels this client holds, so a
private channel you are not in, and any `#word` that was never a channel, stay
ordinary text. And a `#` inside a URL belongs to the URL: `https://example.com/#general`
is one address that opens a browser, and the word-boundary rule cannot see it,
because the byte before the `#` is a `/`.

### The composer is ours (ARCH-98)

There is no RichEdit and **no child window**. The field is drawn into the
scene by `ed_draw()`, and the **main window** owns the keyboard while `g_ed_focus` is
set. Consequences worth knowing before touching it:

- **`layout_composer()` computes a rect, it does not move a control.** `g_ed_box` is
  both what `ed_draw` paints into and what `ed_hit` tests against, so what you click
  is what you see. When the middle column is not a conversation the rect is emptied
  **and focus is dropped** — keys must not go to a field nobody can see.
- **Every mutation goes through `ed_begin_edit()`**, which pushes an undo snapshot.
  Undo is whole-text snapshots rather than a journal: a message is at most 4000 UTF-16
  units, so a snapshot is 8KB, and it cannot get out of step with the buffer.
- **`ed_changed()` is the one post-edit path** — it re-measures the box, fires the
  typing indicator, refreshes the completion popover
  and resets the caret blink. A key handler that mutates text and skips it will look
  almost right.
- **The IME composition string is spliced into the layout at the caret**, not appended
  to the buffer: that is what makes it wrap and measure like real text, and therefore
  what makes the candidate window land in the right place. Hit-testing subtracts its
  length again, because it is in the layout and not in the text.
- **Anything that replaces `g_body` must call `ed_invalidate_layout()`** (see
  `scale_apply`). A stale layout is not visibly broken, which is worse than broken.
- **Files wait in the box until Send** (REQ-140). The attach button, the file
  picker (several at once), dropping files on the window, pasting, and the Files
  view's Upload all put chips in a tray at the top of the box — an image shows itself,
  anything else the Files view's type badge — and nothing moves until Send,
  which posts them with the text as one message (`oca_client_post_files`) into
  the conversation, or the thread, it is sent in. A chip's × removes it; once
  sending, it cancels that whole post, since a message goes whole or not at all,
  and the rest of its files wait again. Each chip then shows its file's
  progress, read by tag every tick, as a bar that eases toward the real figure
  with a light sweeping along it; the taskbar button fills with the total. A
  failure puts the files back, the one it stopped at marked, and the text back
  in the box — or, if you have moved on, into that conversation's draft. The
  tray height is part of `composer_chrome()`, so the box and the field agree
  about it, and a chip belongs to its workspace's client as well as its
  conversation. An edit changes text only; the tray waits it out.
- **Pasting attaches what is not text** (REQ-140). Ctrl+V in the message box
  checks the clipboard before it pastes: copied files become chips as they are,
  so a GIF keeps its animation; clipboard content that carries text pastes as
  text, since a copy out of a document puts a picture of it beside the words;
  otherwise an image becomes a chip named `pasted-image-<date>-<time>` -- a GIF's
  own bytes where the source put the `GIF` format on the clipboard, else its `PNG`,
  else the bitmap re-encoded as PNG through WIC, so a screenshot travels at PNG
  size. The bytes stay in memory until Send (`oca_client_post_items`). The New
  message pane pastes text only: the tray belongs to a conversation.
- **What Enter does is a preference** (Preferences → Messages, "When I press
  Enter"), kept with the account's other preferences. With "Send the message",
  the default, Enter sends; with "Start a new line", Enter starts a new line.
  Ctrl+Enter sends and Shift+Enter starts a new line in both, so neither chord
  changes meaning with the choice; inside a code block Enter does what the
  choice says. An open completion list still takes Enter first, saving an
  edited message is sending it, the New message pane sends to its recipients,
  and in Preview Enter and Ctrl+Enter both send. The shortcuts sheet names the
  keys for the chosen mode. The terminal client's input line is one line, where
  Enter only sends.
- **Rich mode carries a typing-intent layer** — pending styles and continuation
  across whitespace — described with the dialect in
  [MARKDOWN.md](./MARKDOWN.md) §6, since it is a property of how the editor
  keeps markup out of sight rather than of this window plumbing.
- **Preview shows the draft as it will read** (Ctrl+Shift+P, or Preview at the
  right of the formatting row; in plain text, which has no such row, just before
  Send). The text `ed_md_all()` would send — each table
  card its Markdown — is laid out by `body_layout()` and drawn by `body_draw()`,
  the transcript's own renderer, in place of the field, so what the preview
  shows is what the conversation will. The field is only hidden: its text,
  caret and selection stay as they were, and no key, paste or click edits it
  until Edit (or Esc) brings it back. Enter or Send sends from the preview.
  Previewing writes nothing to the connection: no typing notice, since nothing
  is edited, and what would otherwise go out by itself waits for the preview to
  close: the draft's save, a custom emoji's or an attachment's image not yet
  fetched, older messages, and the read marker. A person's own action elsewhere
  in the window (a reaction, say) still goes, being theirs. The terminal client has no preview: it shows a body as
  written ([MARKDOWN.md](./MARKDOWN.md) §5), so its message box is already
  what the conversation will show.

### Spelling

The message box checks spelling as you write, in English: American and British
spellings both, from SCOWL's word lists to size 60 (`external/scowl/`, about
124,000 words), which the build compiles into the client
(`tools/build/spell_words.sh`). The checker is our own, `libs/octext/src/oct/spell.c`:
a binary search per word, so a whole 4,000-character message is checked on every
edit. It is not in the terminal client.

- **What is checked.** Words of letters, with apostrophes inside them; one in
  title case or all capitals as its lower case. Never a word with a digit or an
  underscore, one letter alone, an @mention, a #channel, an `:emoji:` shortcode,
  or anything in code, a link or a time token. Words of another script are not
  English's to judge.
- **The underline.** A dotted red line under each unknown word once the caret
  has left it, so a word is not flagged while it is being typed. Each is a
  control named for the word (`composer.spell.<n>`).
- **The menu.** Right-clicking an underlined word offers up to five known words
  within two edits of it (a letter added, removed or changed, or two swapped),
  nearest first, then a word of the same letters, then the commoner; then "Add
  to dictionary" and "Ignore". A suggestion replaces the word as one edit, so
  Ctrl+Z puts it back. Ignore lasts until the app closes.
- **Your own dictionary.** At most 1,000 words (and 9,000 bytes), kept in the
  client settings `spell.words.0` to `spell.words.19`, one word to a line: a
  setting holds 512 bytes, so the list is spread over as many as it needs. Like
  every client setting it follows you to your other desktop clients.
- **Turning it off.** Preferences › Messages › Check spelling, the client
  setting `spell` (`on`, the default, or `off`).

### Replies also sent to the channel (REQ-062)

While the composer replies in a thread, an **Also send to #channel** check box
("Also send to this conversation" in a DM) sits just before Send, published as
`composer.also_channel`. It is off by default and goes off again after each
send and in another thread; with it on, the reply, its files or a video
message go to the thread and to the channel's main scroll (`also_channel` on
`SEND_REPLY`). In the main scroll such a reply is drawn under a "replied to a
thread" line, with the parent's first words when the parent is loaded and the
line alone when it is not; nothing is fetched to fill it in. Clicking the line,
or the message menu's "Open thread", opens that thread. The client core puts
the reply in the scroll once, whether it arrives live or with the history,
counts it toward unread once, and notifies it once: as a thread notice when
the thread is one of yours, otherwise as a channel message.

### The sidebar's settings

What a person does to their sidebar -- sorts, filters, what is collapsed and
shown, starred conversations, sections of their own -- follows their account, in
the settings of the client type they did it in. A setting holds 512 bytes, so it
is several (`oca_sidebar_opts_load`, `oca_client_save_sidebar`): `sidebar`, the
choices and the sections' names; `sidebar.s`, the starred conversations' ids; and
`sidebar.u1` to `sidebar.u8`, each section's. The ids are in base 36, so the 32
starred and the 32 in each of eight sections fit whatever the ids are. A 33rd is
refused -- "Starred is full (32).", "That section is full (32)." -- and stays where
it was. A `sidebar` written before the ids had settings of their own, with the ids
in it, still reads, and the next change writes the new form; a client from before
reads the choices from the new form, without the ids.

### Channel colours

A person can colour a channel to tell it apart: its menu's **Colour…** opens a
menu of its own with eight colours (blue, indigo, violet, pink, teal, cyan,
slate, brown, each with its swatch) and None, the one in force ticked. The
colour is a filled dot before the channel's name in the sidebar and in the
conversation header. None of the eight is green, amber or red, which mean
presence and danger, and each clears 3:1 on the sidebar and header in the
dark, light and both high-contrast palettes (`ocg_theme_chan_color`,
`tests/test/theme.c`). DMs are not coloured.

Colours are the person's own and nobody else sees them. They are kept under the
settings key `colors`, beside `sidebar`, grouped by colour (`1:12,45;2:7`,
`oca_chan_colors` in the client core), at most 64 channels and never more than
fits one setting; a channel past either is refused with a short message. Each
client type keeps its own bucket, so the graphical client's colours and the
terminal client's are separate: the terminal client has its own **Colour**
action in its channel menu and draws the mark as the 256-colour cell nearest
each colour. Nothing is written before the account's settings have arrived.

### Getting started

A new workspace and a new channel say what to set up next, from what the
client already knows (`libs/ocapp/src/oca/onboarding.c`,
`libs/ocgui/src/ocg/checklist.c`):

- **The workspace checklist.** An owner or an admin sees "Set up your
  workspace" at the foot of the sidebar, with five steps that tick
  themselves -- create a channel, invite someone (someone else is here), post a
  message, set your profile picture, turn on notifications on this device --
  and how many are done ("3 of 5"). A step once ticked stays ticked; × puts the
  checklist away for good; it goes when all five are done. The ticks are kept in
  the workspace's client setting `ws_checklist` and its putting away in
  `ws_checklist_done`, so every device agrees.
- **A channel from a template.** Create a channel offers "Start from a template"
  (`libs/ocapp/src/oca/templates.c`): Blank, or one of six that set the channel
  up for its purpose. Choosing one fills the topic and description, which stay
  editable; once the channel is made the app posts and pins the template's
  message, adds its bookmarks and sets who may post, each with the request the
  app already makes for it. **Project** pins how the channel is used, with
  placeholder bookmarks Plan and Tracker to edit; **Help requests** pins "How to
  ask"; **Team**, "Team norms"; **Announcements** lets only managers and admins
  post; **Bug triage** pins the steps for each bug; **Onboarding**, a first-week
  checklist.
  Each step follows an answer, not a time: the channel opens when the daemon says it is
  made (the model's `made_*`, which also says it was refused, or that the connection was
  lost first), and the message is pinned when the daemon acknowledges it with its id, on
  this connection or the one that sends it again (`oca_client_send_pinned`).
- **A new channel's cards.** A channel with no messages yet shows, under "No
  messages yet", cards for Add people, Add a description and Add a bookmark,
  each opening the action it names; they go with its first message.
- **Saying hello.** When someone this person invited joins (`INVITEE_JOINED`,
  [PROTOCOL.md](./PROTOCOL.md)), a notice says "Dana Lee joined. Say hello?",
  and its Message opens a DM with them.

### Split view

A second conversation can sit beside the one open now: "Open in split" on a
conversation's menu, or Alt+click on its row in the sidebar. It takes the right of the conversation column, 40% of it,
resizable between 30% and 60% by dragging its divider, and has its own header
with Close, its own transcript and scroll position, and its own message box,
where Enter sends to its conversation. It marks what it shows read, as the
main pane does. F6 moves the keyboard between the two panes' message boxes.
The window must be at least 1,100 points wide; narrower, the command says so
and nothing opens. Opening a thread, from either pane, closes the split, and
closing the thread does not bring it back. One split at a time
(`libs/ocgui/src/ocg/split.c`).

### Closing a conversation (REQ-399)

**Adding people to a DM.** "Add people…" in a DM's or group DM's menu, and the
same icon in its header, open the picker in the members pane, and then ask "Let
them see earlier messages?": Yes, or Only from now. The conversation grows in
place (`ADD_TO_DM`), up to nine people in all. Where those people have a
conversation already, the client says so and opens that one. It is not offered
in an encrypted DM, in your own notes or in a full one. The terminal client has
it in the conversation's actions, picking one person at a time.

**The sidebar's suggestions.** A person with no sections of their own sees
"Organise your sidebar?" at the sidebar's foot when the daemon sees sections
their channels could have (`SIDEBAR_SUGGESTIONS`, asked for once each sign-in):
Unread often, Announcements and Quiet, each with its channels and a box, ticked.
Channels already starred or in a section are left out, and one with fewer than
two left is not offered. Create makes the ticked ones as any section is made;
Not now puts the card away for good, in the client setting
`sb.suggest_dismissed`. A channel joined later is never moved. The setup
checklist, where it shows, comes first. The desktop app alone has it.

A DM's or group DM's menu, but an end-to-end one's, has "Close conversation":
it leaves the sidebar at once, the core marking it before the daemon answers,
and if it was on screen the first channel the person is in takes its place.
The sidebar (`oca_model_sidebar`) leaves out what is closed; the DMs view does
not, and opening one from there opens it again. A message in it, or a live
thread reply, brings it back; a history replay does not. The terminal client's
actions offer the same, in place of Leave.

### Muting a conversation for a set time (REQ-137)

A conversation's menu offers **Mute…** in both clients, which opens a menu of
its own with the "Pause notifications" durations: For 30 minutes, For 1 hour,
For 2 hours, Until tomorrow (09:00 the next day, from the local clock, through
`oca_minutes_until_local` in the client core, which the pause uses too), and
Until I turn it back on. A muted conversation's menu offers **Unmute**; in the
graphical client a timed mute's says when it ends ("Unmute (muted until Tue
09:00)"). The client sends minutes from now (`SET_MUTE`); the daemon resolves
the end, ends the mute on its own clock and tells every device with
`NOTIFY_PREFS`, so the client keeps no timer and shows what the daemon last
said (`oca_channel.muted_until_ms`). The sidebar row is dimmed as for any mute.

### Long messages

A message a reader **collapses** (its menu's Collapse, or `c` in the terminal
client) shows its author, time and first line, and "… Show message". It is
theirs on every device: the daemon keeps the set (`SET_COLLAPSED`,
`collapsed_messages`) and replays it with history, and tells their other
connections at once. Show message, or Expand in the menu, opens it and clears
the flag.

A message longer than **25 lines or 3,000 characters**, as drawn, is
**auto-collapsed** for everyone: its first **10 lines** and "Show more". Opening
it is this view's alone — nothing is stored or sent — and lasts until the
client closes. The rule is the clients', the same in both: the graphical client
measures lines at the width the message is drawn at; the terminal client counts
the rows a body wraps to, and `z` shows it whole. A cut message is cut on its
prefix, so formatting still applies to what shows. The cut never falls inside
a table: in the graphical client it moves back to the table's start, so the
table shows whole, as a grid, once the message is opened, and a message that
starts with a table shows only "Show more" until then.

Both are reachable without a pointer: the message's menu (Ctrl+Up to the
message, Shift+F10) offers Collapse or Expand, and each "Show …" is a button
for assistive technology (`message.<id>.expand`).

### View source

Every message that is not deleted, anyone's, offers **View source** in its
menu: the body exactly as stored, before any formatting, with spoiler markup
and what it covers shown as written ("Copy text" still keeps covered spoilers
covered). For an end-to-end message it is the decrypted body, the one the
client renders. Nothing is fetched: the body the client holds is the stored
one.

- **Graphical client** — a "Message source" dialog: the text wrapped in the
  code face, scrolled with the wheel, the arrow keys, Page Up / Page Down and
  Home / End, and published to assistive technology as `source.body`. Copy
  (`modal.button.copy`) puts every byte of the body on the
  clipboard; Close (`modal.button.close`) or Esc dismisses it. It is drawn
  text, not a field, so there is no partial selection.
- **Terminal client** — "View source" in the message menu opens the body over
  the screen, wrapped to its width: `j`/`k` scroll, space and Page Down page,
  `g`/`G` go to the start and end, `q` or Esc closes it. Copying is the
  terminal's own selection.

### Typography (graphical clients) — ARCH-97

The platform owns the **family**, we own the **scale**. Full reasoning is in
ARCH-97; what a frontend author needs is the table and two rules.

| Token | DIP | Weight | Used for |
|---|---|---|---|
| `display` | 17 | 600 | view + workspace titles |
| `title` | 15 | 600 | channel header, author names |
| `body` | 15 | 400 | message text **and** the composer |
| `ui` | 14 | 400 / 600 | controls, list rows, buttons |
| `meta` | 12.5 | 400 | timestamps, sublabels, chips, counts |
| `micro` | 10 | 600 | rail labels |

**Rule one: name the role, never the size.** The Win32 client's formats are
`g_display`, `g_title`, `g_body`,
`g_ui`/`g_ui_b`, `g_meta`/`g_meta_w`/`g_meta_r`, `g_avatar`, `g_micro` — the same
tokens the other graphical clients will declare, so a reviewer moving between
them reads one vocabulary. A size-named format (a `g_small`) accumulates uses
across unrelated roles — timestamps, chips, counts, hints, section headers —
until none of them can change without changing all of them.

**Rule two: two weights.** Regular 400 and Semibold 600 in all chrome. Bold 700
belongs to markdown `**strong**` in message bodies and nowhere else, so weight
carries one meaning in the UI and a different, deliberate one in content.

Sizes are DIPs and are multiplied by the user's **text size** factor when the
formats are built (`fonts_build`); system DPI is applied
separately, for the reasons ARCH-97 gives. Rebuilding the formats is the only way
to change a format's size, so any preference that moves the scale must call
`fonts_build` and then force a relayout.

**The font is a preference** (Appearance, Font): Default, the platform's UI
family (Segoe UI Variable Text, else Segoe UI; the browser's own on the web),
or Verdana, Calibri or Sitka Text, a fixed list in `libs/ocgui/src/ocg/typeface.c`.
`fonts_build` resolves the choice through `st_family_present` and builds every
format made with the UI family in it; code keeps Consolas and the toolbar's
decorations keep Georgia. A family the system lacks falls back to the default,
never to the system's own substitute. Each format's pinned line box and
baseline are derived from the family's own ascent and cap height, read with
`st_family_metrics` (ARCH-108), Segoe UI's when they can't be read, so the
table's pairs are Segoe UI's and another family has its own. The font follows
the account (`F:` in the preferences value), previews at once and reverts on
Cancel like text size, and Reset returns it to Default.
