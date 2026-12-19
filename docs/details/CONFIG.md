# OpenChime — Daemon Configuration Reference

Everything that controls how the daemon runs: every environment variable it
reads, then the state in its database that governs it, the SQLite settings it
fixes in code, its command line and its build switches. **There is no
configuration file** (ARCH-26): the daemon is configured entirely from its
process environment, read once at startup into a single `ocd_config` singleton
(`libs/openchimed/src/ocd/config.c`) from one registry (`libs/openchimed/src/ocd/config.table.c`), which is also
where the reference below, the packaged environment file and
`openchimed --check-config` come from. The files the loader opens are the ones
the data directory holds and the files the environment names (any extra CA
roots, a direct connection's secret).

**The surface is small, on purpose.** An operator sees two kinds of row:
**features**, each a flag that turns a capability on or off with its one value
where there is anything to configure (`OPENCHIME_TLS=acme:chat.example.com`,
`OPENCHIME_S3=s3://…`, `OPENCHIME_SUMMARY=cloud:<url>,<model>`), and
**settings**, values with no feature behind them (the name, the data
directory, the ports, who may join, the mode, and the workspace's own
policies). Every path is under one
`OPENCHIME_DATA_DIR` at a fixed name, the deployment model is derived from
what the box was started with rather than declared, and everything nobody
varies — session life, worker counts, queue depths, rate limits, the call
cap — is a constant in `libs/openchimed/src/ocd/config.h`, and the storage policy's watermarks
are set in `libs/openchimed/src/ocd/config.c`; none is a row. A managed
box has rows of its own ("A managed box", below), set only with
`OPENCHIME_MANAGED_TICKET`; without it they refuse the start.
The development inputs, the daemon's and the clients', are read only in
development mode ("Mode", below).

**The daemon is strict about its environment.** A value that does not parse,
a value outside its range, a name it does not know (a typo, or a name it no
longer reads), a managed row without the ticket and, outside development
mode, a development input each stop the daemon before it opens anything, with one
line naming the variable, the value and what is accepted. An empty value is
unset. There is no lenient mode:
`openchimed --check-config --env-file /etc/openchime/openchimed.env` runs the
same loader over a file and prints every effective value with its source, so
an edit is tested before a restart (the .deb and .rpm run it on install; the
tarball's `install.sh` does not).

Under systemd this is an `Environment=` / `EnvironmentFile=` block (ARCH-20);
in the container image it is the container environment (ARCH-4). Nothing here is
ever fetched from central at runtime, in either deployment model — a connected
box contacts the services it turned on for their own function, never to learn
how to run (ARCH-26/76).

**The packages ship an `EnvironmentFile`.** The `.deb`, `.rpm` and tarball
install `/etc/openchime/openchimed.env` and the unit reads it. It is marked as
configuration (`conffiles` / `%config(noreplace)`), so an upgrade preserves
your edits. It is mode `0600`, owned by root — it can hold an S3 key and a
summary API key, and it is systemd that reads it, not the daemon's own user —
and an install tightens a file an older one left wider. It sets the one thing
a packaged install must: `OPENCHIME_DATA_DIR=/var/lib/openchime`, the unit's
`StateDirectory`, since the binary's own default is `/data`, which suits the
container image and exists nowhere else.

**The data directory's layout** is fixed: `openchime.db` (the database, which
the daemon creates and migrates), `blobs/` (attachments on local disk; with
`OPENCHIME_S3`, their disk cache), `identity/identity.db` (the box's identity, a database of its
own: the certificates and their keys, the enrollment, the local issuer and the
key local accounts' second-step secrets are sealed under; back it up with the
database), `cert.pem` and `key.pem` (the self-signed identity, written by the
daemon, or with `OPENCHIME_TLS=file` your own certificate; a CA-issued
certificate is kept in the identity instead) and `summary/` (the local summary
model, fetched at the first start with `OPENCHIME_SUMMARY=local`). A
`factor.key` an older daemon left is taken into the identity at the first start
and removed. The
daemon makes the directory if it is absent (not its parents), and everything
inside it. The speech features'
data and the web client are not configuration: they are found at
`/usr/share/openchime/{tts,stt,web}`, else beside the executable.

**Replication, for the image only.** The image replicates `openchime.db` and the
identity, and restores each onto a box that has none, when its deployment writes these files
under `/etc/openchime`, mode 0600 (ARCH-3, ARCH-39). They are the deployment's,
not settings: the daemon never reads them, and no environment variable stands
in for them.

| File | Holds |
|---|---|
| `replica-endpoint` | The S3 endpoint's URL, `https://` (or `http://` for a local S3 implementation). There is no default. |
| `replica-bucket` | The S3 bucket. |
| `replica-prefix` | Where the data goes in the bucket, path segments of `[a-z0-9-]`; the database goes to `<prefix>/db`. |
| `replica-identity-prefix` | Where the identity goes, apart from the data (`<prefix>/db`); it must differ from `replica-prefix`. |
| `replica-accesskey` | The access key id for that place. |
| `replica-secretkey` | Its secret. |
| `replica-restore-at` | Optional: a time (RFC 3339). A database restored at this boot is the copy as it was then, not the latest; the identity is always the latest. A restore asked for this way, or with `replica-restore-from`, must find a copy: with none, the boot stops rather than starting empty. |
| `replica-restore-from` | Optional: where a database restored at this boot is read from, when not `replica-prefix`. An earlier copy is read from its own place while the box replicates to a new one, never on top of the old history. |
| `replica-blob-prefix` | Optional: attachments in the bucket under it, with the same key, with `blobs/` as their disk cache (written for the daemon as `OPENCHIME_S3_FILE`). Attachments already on the disk are sent there in the background, and stay as cache. |

The first six come together or not at all: none is a box that is not
replicated, some is a boot that stops. The identity's place is one of them
because the identity is not in the database: data replicated alone would come
back after a lost host beside a new identity, which a managed box's one-time
enrollment ticket cannot enroll. The entrypoint writes Litestream's
configuration from them to `/run/litestream.yml` at boot and hands Litestream
the key through Litestream's own variables, which the daemon's environment
does not carry.

**What a restore brings back.** The database holds the workspace: its people,
channels and messages. The identity, replicated on its own, holds what makes
the box itself — the certificate and key (`server_identity`, rewritten to
`cert.pem` and `key.pem` on boot unless `OPENCHIME_TLS=file`, so the fingerprint people trusted survives,
ARCH-66b), the CA-issued certificate, the enrollment with central (ARCH-84),
the local issuer, and the factor key the second steps are sealed under. Kept
apart, the data can be begun again or restored to an earlier time while the
identity stays, and a copy of the data alone still gives away no second step.
Attachments are kept with the replica under `replica-blob-prefix` when it is
given, and otherwise are not replicated; `summary/` is fetched again. A box
whose identity is lost while second-step secrets are kept does not make a new
factor key that could never open them: it says so, and those accounts cannot
pass their second step until the identity is restored.

**No aliases.** A name that was a setting once is not read; a daemon started
with one says what replaced it, or the constant it became, and stops (the
table at the end lists them).

## Mode

`OPENCHIME_MODE` says what a box is for, and it is the only thing that does:
there is one build, and the same binary is a deployment, a test fixture or
the public demo by this setting alone. The daemon and every client read it.

| Mode | For | What it changes |
|---|---|---|
| `normal` (the default) | every deployment, self-hosted or managed | Nothing: the constants hold, and a development input refuses the daemon's start (a client ignores one). |
| `development` | the tests, CI, the scripts, a box of your own | The development inputs below are read: fixture accounts, a smaller call or file page, a per-address connection cap that can be lifted, and the clients' synthetic devices; a client keeps its sign-ins in a credential store of its own (`openchime-dev`), apart from the person's. Enrolment and certificates through central reach a loopback test service only; the managed rows are taken without the ticket, so a fixture can stand in for a managed box. The startup log says so in capitals. |
| `demo` | the public demo workspace | A development input refuses the start, as in `normal`. Needs `OPENCHIME_AUTH=local,relay`. Visitors sign up with central's signed invite; daily limits per person and per workspace; one-day sessions; sample content at first start; every client says it is a public demo ([AUTH.md](./AUTH.md) §8.12). |

Nothing that ships sets `development`: no release path (the
release-candidate and release workflows, the Dockerfile and its entrypoint,
`tools/packaging/`) names it or a development input. The test code behind
the inputs is in every binary and does nothing outside development mode.

**The web client takes its mode from the daemon that serves it.** A browser
has no environment, so the page builds one, and its own address is not a
source the mode may come from: a link must not be able to turn the development
inputs on in a visitor's browser. The daemon writes its mode into the page it serves at
`/app/`; only a page from a development daemon (or from
`tools/manual/web/serve.c`, which serves one the same way) honours `?env=`, and
`?env=` never sets `OPENCHIME_MODE`.

---

<!-- config-reference -->
<!-- Generated by `openchimed --config-reference` from libs/openchimed/src/ocd/config.table.c; do not edit by hand: replace it with what `build/openchimed --config-reference` prints. -->

## Settings and features

Everything an operator may set. A value that does not parse, is out of its range, or names a setting that does not exist stops the daemon before it opens anything; an empty value is unset. `openchimed --check-config` tests a file before a restart.

### Settings

| Variable | Default | Meaning |
|---|---|---|
| `OPENCHIME_MODE` | `normal` | What the box is for: `normal` (a deployment), `development` (the tests and harnesses; the only mode that reads the Development rows) or `demo` (the public demo workspace). One of `normal`, `development`, `demo`. |
| `OPENCHIME_BROADCAST_MENTIONS` | `everyone` | Who may notify a whole large channel with `@channel`, `@everyone` or `@here` (REQ-221): `everyone`, `admins` (owners and admins) or `nobody`. From anyone else the mention stays in the message as text and notifies nobody. One of `everyone`, `admins`, `nobody`. Clients are told it, read-only, as `broadcast_mentions`. |
| `OPENCHIME_BROADCAST_LARGE` | `0` | The member count from which a channel is large for `OPENCHIME_BROADCAST_MENTIONS`; 0 makes every channel large. At most 500, the most members a channel's member list carries, so a client counts a channel as the daemon does. Integer 0..500. Clients are told it, read-only, as `broadcast_large`. |
| `OPENCHIME_WELCOME_MESSAGE` | *(empty)* | The welcome each new member is sent once, as a direct message from the workspace, when their account is made: the text as it is then, in the message formatting ([MARKDOWN.md](./MARKDOWN.md)), `\n` for a line break. Empty: none is sent. |
| `OPENCHIME_NOTICE_MEMBER_JOINED` | *(empty)* | The public channel the workspace posts in when a new member joins, naming them. Empty: none is posted. A name that is no public, unarchived channel is said once at start, and nothing is posted. |
| `OPENCHIME_CHANNEL_PREFIXES` | `help-:Questions and support,proj-:A project,team-:A team's own channel,ann-:Announcements,social-:Off-topic` | The channel name prefixes a client suggests while a channel is named or renamed: `prefix:description` pairs, comma-separated, at most 8 of them, a prefix at most 20 characters. Suggestions only: names are not restricted. Empty: none are suggested. Clients are told it, read-only, as `channel_prefixes`. |
| `OPENCHIME_NOTICE_CHANNEL_CREATED` | *(empty)* | The public channel the workspace posts in when a public channel is created, naming it and who made it. Empty: none is posted. |
| `OPENCHIME_NOTICE_CHANNEL_CHANGES` | `off` | Whether the workspace posts in a channel when its name, description, visibility or archived state changes, naming who changed it. `on` or `off`. |
| `OPENCHIME_DEFAULT_QUIET_HOURS` | *(empty)* | The quiet hours a member follows until they set their own (REQ-136): `everyday` or `weekdays`, a space, and the hours notifications are allowed, `HH:MM-HH:MM` in each member's own time, as in `weekdays 09:00-18:00`. Empty: none, and a member without their own is never quiet. Clients are told it, read-only, as `default_quiet_hours`. |
| `OPENCHIME_READ_RECEIPTS` | `on` | Whether members see who has read a message (seen-by, REQ-090): `on`, or `off`, when no member's read position reaches anyone else. Each member may also stop sharing their own. Turned back on, reads from while it was off are never shown. One of `on`, `off`. Clients are told it, read-only, as `read_receipts`. |
| `OPENCHIME_MEMBERS_CREATE_GROUPS` | `on` | Whether any member may create a user group (REQ-307), and then rename it, change who is in it and delete it, as owners and admins may any group; at most 10 groups a person a day. Off, only owners and admins make and manage groups. `on` or `off`. Clients are told it, read-only, as `members_create_groups`. |
| `OPENCHIME_DEMO_TERMS_URL` | *(empty)* | The public demo's terms, linked beside its sign-up form ([AUTH.md](./AUTH.md) §8.12): a full https URL. Empty: the page names the terms without a link. |
| `OPENCHIME_WORKSPACE_NAME` | *(empty)* | The workspace's display name, shown to clients; unset, a client derives one from the host. Clients are told it, read-only, as `workspace_name`. |
| `OPENCHIME_CUSTOM_EMOJI_ADD` | `everyone` | Who may add a custom emoji (REQ-072): `everyone`, or `admins` (owners and admins). Deleting stays the emoji's creator's, an admin's or an owner's. One of `everyone`, `admins`. Clients are told it, read-only, as `custom_emoji_add`. |
| `OPENCHIME_EDIT_WINDOW` | *(empty)* | How long an author may edit their own message (REQ-051): `never`, or seconds after sending, 1 to 31536000. Empty: always. Clients are told it, read-only, as `edit_window`. |
| `OPENCHIME_DELETE_WINDOW` | *(empty)* | How long an author may delete their own message (REQ-052): `never`, or seconds after sending, 1 to 31536000. Empty: always. An admin's or owner's delete of someone else's message is never limited. Clients are told it, read-only, as `delete_window`. |
| `OPENCHIME_DEFAULT_CHANNELS` | *(empty)* | Public channels, by name and comma-separated, that a new member joins when their account is made, beside #general. A name that matches no public, unarchived channel is skipped, said once in the log at start. Clients are told it, read-only, as `default_channels`. |
| `OPENCHIME_PINNED_CHANNELS` | *(empty)* | Public channels, by name and comma-separated, pinned in that order to the top of everyone's sidebar, at most 12; a name that is no public, unarchived channel is skipped and said at start. Clients are told the channels' ids. Takes effect on restart. Clients are told it, read-only, as `pinned_channels`. |
| `OPENCHIME_SIDEBAR_FOLDER_<n>` | *(unset)* | A folder in everyone's sidebar, 1 to 16, below each person's own sections (REQ-234): `Name: #a #b #c`, a name of up to 32 bytes without `:` and up to 64 public channels by name. A person may collapse it but not hide it; a channel they starred or put in a section of their own stays there. A name that is no public, unarchived channel is skipped, said once in the log at start. Read at start; clients are told each, read-only, as `sidebar_folder_<n>` = `Name:id,id,…`. |
| `OPENCHIME_MAX_VIDEO_SIZE` | `167772160` | The most bytes one video message may hold (REQ-164), at most the attachment cap of 209715200; clients learn it at sign-in and record within it. 160 MiB by default. Integer 1048576..209715200. |
| `OPENCHIME_HEAVY_MEMORY_MB` | `0` | The memory, in MiB, the daemon's heavy work may hold at once (read-aloud, voice input, exports, call recordings, summaries): each job asks for its estimated peak first and waits while the rest would not fit, voice input and read-aloud ahead of exports, recordings and summaries. 0: 60% of the machine's memory. Never under 256. |
| `OPENCHIME_IMAGE_PREVIEWS` | `on` | Whether the daemon makes previews of an uploaded JPEG, PNG or WebP (ARCH-137): two smaller copies in the image's own format, made once at upload on a transfer worker, so a reader is sent a thumbnail rather than the original. Off: none are made and every image is sent whole; previews already made are still served. `on` or `off`. |
| `OPENCHIME_PREVIEW_INLINE_PX` | `480` | The longer side, in pixels, of the inline preview: the one a message shows in the timeline. An image that fits it and is under 256 KiB gets no preview at all. Integer 64..2048. |
| `OPENCHIME_PREVIEW_EXPANDED_PX` | `1600` | The longer side, in pixels, of the expanded preview: the one the image viewer shows. The original is always kept and sent when asked for. Integer 256..4096. |
| `OPENCHIME_PREVIEW_MAX_BYTES` | `33554432` | The largest image, in bytes, the daemon decodes to make a preview; a larger one gets none and is sent whole. 32 MiB by default. Integer 1048576..209715200. |
| `OPENCHIME_PREVIEW_MAX_PIXELS` | `50000000` | The most pixels (width times height, read from the image's header before anything is decoded) an image may have to be previewed; a larger one gets none. This is what stops a decompression bomb. 50 megapixels by default. Integer 1000000..268435456. |
| `OPENCHIME_FEED_INTERVAL_MIN` | `15` | How often, in minutes, each RSS or Atom feed a channel follows is fetched for new items. Integer 5..1440. |
| `OPENCHIME_DATA_DIR` | `/data` | Where the daemon keeps everything: `openchime.db`, `identity/`, `blobs/`, `cert.pem`, `key.pem`, `summary/`. The packages set `/var/lib/openchime`. |
| `OPENCHIME_PORT` | `8443` | The TLS port the protocol, the web client and the sign-in pages are served on, and the UDP port calls use (443 for a real deployment, ARCH-54). Integer 1..65535. |
| `OPENCHIME_HEALTH_PORT` | `8080` | The plaintext port for `/healthz` and the landing page (ARCH-25); 0 opens none. Integer 0..65535. |
| `OPENCHIME_JOIN` | *(unset)* | Who may join by signing in through a provider: `domain:`, `tenant:`, `subject:` and `owner:` rules, comma-separated ([AUTH.md](./AUTH.md) §8.4). Unset: only by invitation. |
| `OPENCHIME_OIDC_CONNECT_<n>` | *(unset)* | A direct connection to your own provider, 1 to 4 ([SSO.md](./SSO.md)): `label=…;issuer=https://…;client_id=…;secret_file=…;subject=sub|oid;redirect=127.0.0.1|localhost`. |
| `OPENCHIME_EXTRA_CA` | *(unset)* | PEM roots the daemon trusts beside the built-in ones for its own outbound connections (push, enrollment, unfurls, S3): a service behind a private CA. No client reads it: a client trusts a private CA only through the operating system's store. |
| `OPENCHIME_TRUSTED_PROXIES` | *(unset)* | Addresses or CIDRs whose PROXY protocol v2 header is believed, comma-separated; the connection's address is then the one the proxy saw. |
| `OPENCHIME_ALLOWED_NETWORKS` | *(unset)* | Addresses or CIDRs, IPv4 or IPv6, comma-separated, that may connect to the TLS port (REQ-192): any other client is closed before TLS or sign-in, judged by the address a trusted proxy's header names. Unset or empty: everyone. The health port is never restricted. |
| `OPENCHIME_FILE_RECOVERY_DAYS` | `30` | How many days a file stays recoverable after the message carrying it is deleted (REQ-052): its uploader, whoever deleted it, or an owner or admin can post it again from Files, Recently deleted. 0 lets the storage pass reclaim it at once, as before. Files removed by retention or a channel purge are not kept. 0–365. |
| `OPENCHIME_RETENTION_DAYS` | `0` | How many days messages are kept (REQ-250); 0 keeps them for ever. Past it the storage pass deletes a message with its files, search entries, pins, reactions and summaries, a thread only once its newest reply is past it, and a call with its recordings and transcripts once it ended that long ago. Database backups and replicas keep their own window. Changing it is audited. Integer 0..36500. |
| `OPENCHIME_LEGAL_HOLD` | `off` | A legal hold on the whole workspace (REQ-252): while it is on, retention removes nothing, no file is reclaimed, and the original of every message deleted or edited is kept, out of every client's reach, for compliance capture. Placing or lifting it is a restart, and is audited. `on` or `off`. |
| `OPENCHIME_EMAIL_MENTIONS` | `on` | Whether members are emailed about a mention or a direct message they have not read after their delay (REQ-365). Each member may turn their own off; `off` turns it off for everyone. `on` or `off`. Clients are told it, read-only, as `email_mentions`. |
| `OPENCHIME_EMAIL_DIGEST` | `on` | Whether members may have a digest by email (REQ-366), which each turns on for themselves; `off` turns it off for everyone. `on` or `off`. Clients are told it, read-only, as `email_digest`. |
| `OPENCHIME_EMAIL_MENTION_DELAY_DEFAULT` | `30` | How many minutes a mention stays unread before it is emailed, for a member who has not chosen. One of `10`, `30`, `60`, `240`. Clients are told it, read-only, as `email_mention_delay_default`. |
| `OPENCHIME_EMAIL_DIGEST_DAYS_DEFAULT` | `mon,tue,wed,thu,fri` | The days a digest comes on for a member who has not chosen: `sun` to `sat`, comma-separated. Clients are told it, read-only, as `email_digest_days_default`. |
| `OPENCHIME_EMAIL_DIGEST_TIME_DEFAULT` | `08:00` | When a digest comes, in the member's own time, for one who has not chosen: HH:MM. Clients are told it, read-only, as `email_digest_time_default`. |
| `OPENCHIME_EMAIL_EXTERNAL` | `on` | Whether members may hold a conversation by email with somebody outside the workspace (REQ-414); needs a way to send email and one to receive it. `on` or `off`. Clients are told it, read-only, as `email_external`. |

### Features

| Variable | Default | Meaning |
|---|---|---|
| `OPENCHIME_TLS` | `self` | The certificate the daemon presents ([TLS.md](./TLS.md)): `self` (its own, made at first run), `file` (`cert.pem` and `key.pem` in the data directory), `acme:<names>[;email=…][;directory=…]` (RFC 8555 for the comma-separated names), or `central` (through central; the default on a managed box). |
| `OPENCHIME_AUTH` | `local` | Where accounts come from: `local` (passwords held here), `relay` (sign-in through the central service this box is enrolled with, ARCH-56), or `local,relay`. |
| `OPENCHIME_MFA` | `optional` | Whether local accounts are asked for a second step ([AUTH.md](./AUTH.md) §8.6). One of `off`, `optional`, `required`. |
| `OPENCHIME_S3` | *(unset)* | Attachments in S3, with `blobs/` under the data directory as their disk cache (ARCH-70): `s3://KEY:SECRET@host[:port]/bucket[/prefix][?region=…]`, or `http+s3://` for a plaintext endpoint; percent-encode `/`, `+` and `@` in the key and secret. Uploads are accepted onto the disk and sent to S3 in the background, retried until it takes them; the cache keeps to half the free space above the low-space point. A prefix puts the keys under it, so several daemons can share a bucket. Unset: local disk. |
| `OPENCHIME_S3_FILE` | *(unset)* | `OPENCHIME_S3`'s value, read from this file instead (mode 0600; a trailing newline is ignored), so the key and secret are not in the environment. Set one or the other, not both. |
| `OPENCHIME_TTS` | `on` | Read-aloud (ARCH-111), in a build that carries it. While it reads aloud the daemon holds up to 170 MB, against about 25 MB idle ([TESTING.md](./TESTING.md), "Speech models' memory"); off saves that. `on` or `off`. |
| `OPENCHIME_STT` | `on` | Voice input (ARCH-112), in a build that carries it. While it hears a segment the daemon holds about 55 MB, 40 MB of it the mapped model, against about 25 MB idle ([TESTING.md](./TESTING.md), "Speech models' memory"); off saves that. `on` or `off`. |
| `OPENCHIME_H264_EXPORT` | `off` | Export of a video message as an H.264 and MP3 copy that other players open (ARCH-135), in a build that carries it. H.264 is patent-encumbered: turning this on needs the operator's own H.264 patent licence, which is why it is off. A transcode runs one at a time, below the daemon's other work, and holds up to 96 MB while it runs. `on` or `off`. |
| `OPENCHIME_CALL_RECORDING` | `on` | Recording calls ([CALLS.md](./CALLS.md) §8). Off, nobody can record a call, and no client shows Record. A recorded call is readable by the daemon while its Recorder is in it, and everyone in it is shown so; a call nobody records stays end to end encrypted. Processing a recording holds up to 200 MB while it runs. A public demo never records. `on` or `off`. |
| `OPENCHIME_CALL_RECORDING_DAYS` | `0` | How many days a call's recording is kept, from the call's end; 0 keeps it as long as the call is. A recording past it is deleted by the storage pass. Integer 0..36500. |
| `OPENCHIME_MCP` | `off` | The MCP endpoint, `/mcp` ([docs/details/MCP.md](./MCP.md)): an agent holding a token reads the channels it is a member of, searches them and posts as itself. Off, `/mcp` does not exist. `on` or `off`. |
| `OPENCHIME_MCP_CALLS_PER_MINUTE` | `60` | How many MCP tool calls one agent token may make a minute, refilled continuously; a search counts as three. Over it a call is answered 429 with Retry-After. Integer 1..6000. |
| `OPENCHIME_MCP_BURST` | `20` | How many MCP tool calls one agent token may make at once before `OPENCHIME_MCP_CALLS_PER_MINUTE` paces it. Integer 1..1000. |
| `OPENCHIME_API` | `on` | The Pulse API, `/api/<method>` ([docs/details/API.md](./API.md)): an agent holding a token reads, searches and posts in the channels it is a member of, in the method form apps written for the common chat platform call. Off, `/api/` does not exist. `on` or `off`. |
| `OPENCHIME_API_READS_PER_MINUTE` | `600` | How many reading calls to the Pulse API one agent token may make a minute, refilled continuously, up to a minute's worth at once. Over it a call is answered 429 with Retry-After. Integer 1..60000. |
| `OPENCHIME_API_SEARCHES_PER_MINUTE` | `60` | How many `search.messages` calls one agent token may make a minute, counted apart from its other reads. Integer 1..6000. |
| `OPENCHIME_APPS_RUNTIME` | `on` | The runtime in-workspace apps run in ([APPS.md](./APPS.md) §10): off, none of them runs, and their events wait as an unreachable app's do. Read on each tick, so it takes effect without a restart. Each app has its own switch besides, an owner's or admin's in Apps. `on` or `off`. |
| `OPENCHIME_APPS_MEMORY_MB` | `48` | The memory, in MiB, every in-workspace app's JavaScript may hold together; each app has 16 MiB of it at most. An app that asks for more is stopped there, and counts an overrun. Integer 16..4096. |
| `OPENCHIME_API_POSTS_PER_MINUTE` | `60` | How many calls that post or change something one agent token may make a minute. A post also counts against the agent's sends, as a person's does. Integer 1..6000. |
| `OPENCHIME_MCP_CONNECTIONS` | `on` | Whether people may connect their own AI clients to the MCP endpoint ([docs/details/AUTH.md](./AUTH.md) §8.13): a client is approved in the person's signed-in app with a code, and acts as them. Off, `/oauth/authorize` and `/oauth/register` say so and every such connection is refused at `/mcp`; agents are not affected. Needs `OPENCHIME_MCP`. `on` or `off`. Clients are told it, read-only, as `mcp_connections`. |
| `OPENCHIME_SCIM_TOKEN` | *(empty)* | The bearer token an identity provider provisions accounts with, at `/scim/v2/` ([docs/details/AUTH.md](./AUTH.md) §8.14): SCIM 2.0 Users, created bound to an address, renamed, deactivated and brought back. At least 32 characters. Empty: every `/scim/` path answers 404. A secret: never printed. |
| `OPENCHIME_CALL_RECORDING_MAX_MB` | `0` | The most space, in megabytes, the calls' recordings may take together; 0 is no cap. At the cap a recording cannot be started. Integer 0..100000000. |
| `OPENCHIME_WIDGET` | `off` | The web widget ([WEB-WIDGET.md](./WEB-WIDGET.md)): a chat a website embeds, whose visitors write in without an account. Off, every `/widget/` path answers 404. Needs `OPENCHIME_WIDGET_ORIGINS` and `OPENCHIME_WIDGET_CHANNEL`. `on` or `off`. |
| `OPENCHIME_WIDGET_ORIGINS` | *(empty)* | The websites allowed to embed the web widget: exact origins, such as `https://www.example.com`, separated by spaces or commas. A request from any other origin is refused 403. |
| `OPENCHIME_WIDGET_LANDING` | `thread` | Where a web widget chat lands: `thread`, each a thread in `OPENCHIME_WIDGET_CHANNEL`; or `channel:<name>`, each a private channel of its own with `OPENCHIME_WIDGET_ANSWERERS` in it, named with `{visitor}` as a short id of the visitor and `{date}` as the day it began (`channel:support-{date}-{visitor}`). `{visitor}` is required. |
| `OPENCHIME_WIDGET_CHANNEL` | *(empty)* | The public channel the web widget's chats land in, by name: each visitor's chat is a thread there. Not used when `OPENCHIME_WIDGET_LANDING` gives each chat a channel. |
| `OPENCHIME_WIDGET_ANSWERERS` | *(empty)* | Who answers the web widget's chats: a user group's handle, or people's display names, or several of either separated by commas (`support, Dana Lee`). Each new chat mentions them, and they follow its thread. Empty: the channel's members see the chats, and nobody is notified; a chat with a channel of its own needs at least one. |
| `OPENCHIME_WIDGET_HOURS` | *(empty)* | When the web widget is answered: days and hours, separated by commas, in the server's time zone (`TZ`), as in `Mon-Fri 09:00-17:00, Sat 10:00-14:00`. Outside them a visitor who writes is told when somebody will reply, in their own time, and may leave an email address. Empty: always. |
| `OPENCHIME_WIDGET_IDLE_DAYS` | `30` | How many days a web widget chat is kept open with nothing said in it. Past it the chat is ended: a thread says so, a chat's own channel is archived, and the visitor is removed, with the email address they left. What was said stays. 0 keeps them open. Integer 0..36500. |
| `OPENCHIME_WIDGET_JWT_ISSUER` | *(empty)* | Who signs the tokens a website gives the web widget for a visitor who is signed in to it: the tokens' `iss`. With `OPENCHIME_WIDGET_JWT_AUDIENCE` and `OPENCHIME_WIDGET_JWKS`, such a visitor is known by the token's subject, name and email. Empty: no token is taken. |
| `OPENCHIME_WIDGET_JWT_AUDIENCE` | *(empty)* | The `aud` a web widget visitor's token must have: who it was made for. |
| `OPENCHIME_WIDGET_JWKS` | *(empty)* | The file holding the key set (a JWKS document) a web widget visitor's token is checked against, read at start: nothing is fetched while a visitor waits. RS256, PS256 and ES256. |
| `OPENCHIME_WIDGET_VERIFY_URL` | *(empty)* | The webhook asked once whether to vouch for the name and email a web widget visitor gave: a signed POST, answered `{"verified":true}` or not within 5 seconds. https, at a public address. Without it, or without its yes, the team sees the name marked unverified. |
| `OPENCHIME_WIDGET_VERIFY_SECRET` | *(empty)* | The key requests to `OPENCHIME_WIDGET_VERIFY_URL` are signed with (HMAC-SHA-256, as outgoing webhooks are), at least 16 characters. |
| `OPENCHIME_DLP_URL` | *(unset)* | Send-time data-loss prevention (REQ-277, [DLP.md](./DLP.md)): every message, edit and file is offered to the endpoint at this address before it is stored, and what it answers -- allow, replace the text, or block -- is what is stored. https, or http to loopback for a test. An endpoint at `OPENCHIME_ENROLL_URL`'s origin (a managed workspace's, through the OpenChime services) is signed with the enrollment key; any other needs `OPENCHIME_DLP_SECRET`. Unset: off. |
| `OPENCHIME_DLP_SECRET` | *(empty)* | The key DLP requests are signed with (HMAC-SHA-256, [DLP.md](./DLP.md) §3), at least 16 characters; the endpoint checks it. Needed unless the endpoint is at `OPENCHIME_ENROLL_URL`'s origin. |
| `OPENCHIME_DLP_CA` | *(unset)* | PEM roots the DLP endpoint's certificate must chain to, in place of the built-in ones: the endpoint's own trust anchor. Unset: the built-in roots and `OPENCHIME_EXTRA_CA`. |
| `OPENCHIME_DLP_FAILURE` | `closed` | What happens when the DLP endpoint gives no verdict -- no answer in time, an error, an answer that is not one: `closed` refuses the message or file, `open` stores it unscanned. Either way it is logged and audited. One of `closed`, `open`. |
| `OPENCHIME_DLP_TIMEOUT_MS` | `1000` | How long a message waits for the DLP endpoint's verdict, one retry included, in milliseconds; past it is a failure. Integer 100..5000. |
| `OPENCHIME_DLP_FILE_TIMEOUT_MS` | `10000` | How long a file waits for the DLP endpoint's verdict, one retry included, in milliseconds. Integer 1000..60000. |
| `OPENCHIME_DLP_MAX_FILE_MB` | `25` | The largest file sent to the DLP endpoint, in megabytes; a larger one is a failure, under `OPENCHIME_DLP_FAILURE`. Integer 1..100. |
| `OPENCHIME_DLP_E2E` | `allow` | Encrypted DMs while DLP is on: the daemon cannot read them, so `allow` sends them unscanned, each audited, and `refuse` refuses them. One of `allow`, `refuse`. |
| `OPENCHIME_SUMMARY` | `off` | Summaries (REQ-310): `off`, `local` (the model runs inside the daemon, fetched on first start), or `cloud:<url>,<model>` (a hosted API's base URL and the model there). |
| `OPENCHIME_SUMMARY_API_KEY` | *(empty)* | The hosted API's key, for `cloud`. |
| `OPENCHIME_ENROLL_URL` | *(unset)* | Connects this box to the OpenChime services at this origin, the OpenChime API's (`https://api.openchime.io` for the OpenChime services; ARCH-84); the daemon's paths are under `/v1/workspace/`, which it adds itself. Each service is then turned on by its own setting. https, or http to loopback for a test. Prints an `oce1.` code to the log on first run. |
| `OPENCHIME_PUSH` | `off` | Whether mobile push (ARCH-16/85), contentless, goes through the OpenChime services at the connection's origin; needs OPENCHIME_ENROLL_URL. One of `off`, `on`. |
| `OPENCHIME_PUSH_URL` | *(unset)* | Where push goes instead of the connection's origin; set alone, it turns push on. https, or http to loopback for a test. |
| `OPENCHIME_INVITE_MAIL` | `off` | Whether invitations bound to an address are mailed (REQ-280): by central, which each is reported to, with an active enrollment; or by your own mail server with `OPENCHIME_EMAIL_PROVIDER=smtp`. One of `off`, `on`. |
| `OPENCHIME_EMAIL_PROVIDER` | `none` | How this server sends email (REQ-280, [EMAIL.md](./EMAIL.md)): `none` sends nothing, and the settings that need it say so; `null` takes every message and drops it; `openchime` relays through the OpenChime services, and needs an active enrollment; `smtp` sends through your own mail server (OPENCHIME_SMTP_HOST). One of `none`, `null`, `openchime`, `smtp`. |
| `OPENCHIME_SMTP_HOST` | *(empty)* | The mail server email is submitted to, with `OPENCHIME_EMAIL_PROVIDER=smtp`: its name, which its certificate is checked against. |
| `OPENCHIME_SMTP_PORT` | `465` | The mail server's port: 465 for `tls`, commonly 587 for `starttls`. Integer 1..65535. |
| `OPENCHIME_SMTP_TLS` | `tls` | How the connection is encrypted: from its start, or after STARTTLS. Mail is never sent in the clear. One of `tls`, `starttls`. |
| `OPENCHIME_SMTP_USER` | *(empty)* | The account signed in to the mail server; empty signs in to none. |
| `OPENCHIME_SMTP_PASSWORD` | *(empty)* | That account's password. Not used with OPENCHIME_MAIL_OAUTH_PROVIDER. |
| `OPENCHIME_EMAIL_FROM` | *(empty)* | Who email is from, with `smtp`: `chime@example.com`, or `Example Chime <chime@example.com>`. |
| `OPENCHIME_EMAIL_LINKS` | *(empty)* | This workspace's address as people open it, `https://chat.example.com`: where the links in email sent with `smtp` lead. |
| `OPENCHIME_MAIL_OAUTH_PROVIDER` | `none` | Signs in to the mail account with OAuth 2.0 in place of a password, as Google and Microsoft need: your own OAuth client, below, and one sign-in with `openchimed --mail-signin`. One of `none`, `google`, `microsoft`. |
| `OPENCHIME_MAIL_OAUTH_CLIENT_ID` | *(empty)* | Your OAuth client's id there. |
| `OPENCHIME_MAIL_OAUTH_CLIENT_SECRET` | *(empty)* | Its secret, where the provider gives one. |
| `OPENCHIME_MAIL_CENTRAL` | `off` | Whether the OpenChime services receive email for this workspace (REQ-410): each message is encrypted to a key only this server has, carried here and deleted there. Needs an active enrollment; addresses are the services' own. One of `off`, `on`. |
| `OPENCHIME_MAIL_ADDRESS_FORMAT` | *(empty)* | How an address this workspace receives email at is written, with the webhook or a mailbox: `chime+{token}@example.com`, every such address delivered to it. |
| `OPENCHIME_MAIL_AUTHSERV_ID` | *(empty)* | The name your mail server puts first in the `Authentication-Results` header it adds (`mx.example.com`): with the webhook or a mailbox, a sender counts as proved only by that header. Empty: nobody does, and only addresses open to anyone receive. |
| `OPENCHIME_MAIL_WEBHOOK_SECRET` | *(empty)* | Turns on `POST /mail/inbound`, which takes one raw message signed with this secret ([EMAIL.md](./EMAIL.md) §10.3). |
| `OPENCHIME_MAIL_IMAP_HOST` | *(empty)* | Receives email from a mailbox there, which this server watches: the IMAP server's name, which its certificate is checked against. |
| `OPENCHIME_MAIL_IMAP_PORT` | `993` | The IMAP server's port. Integer 1..65535. |
| `OPENCHIME_MAIL_IMAP_TLS` | `tls` | How that connection is encrypted: from its start, or after STARTTLS. One of `tls`, `starttls`. |
| `OPENCHIME_MAIL_IMAP_USER` | *(empty)* | The mailbox's account. With OPENCHIME_MAIL_OAUTH_PROVIDER it is signed in to with that sign-in. |
| `OPENCHIME_MAIL_IMAP_PASSWORD` | *(empty)* | That account's password. |
| `OPENCHIME_MAIL_IMAP_FOLDER` | `INBOX` | The folder watched. Every message in it is taken. |
| `OPENCHIME_MAIL_IMAP_DONE_FOLDER` | *(empty)* | The folder a handled message is moved to; empty deletes it. |
| `OPENCHIME_WEBHOOK_FORWARDING` | `off` | Whether this workspace's webhooks reach it through central when nothing outside can reach the box: it holds one connection out to central, which hands down each request sent to `https://<central>/v1/hooks/workspace/<audience id>/webhook/<token>`, and nothing is kept on the way ([PROTOCOL.md](./PROTOCOL.md) §5.15). Needs an active enrollment. One of `off`, `on`. |

## Managed

A managed box's rows ("A managed box", below), set only with `OPENCHIME_MANAGED_TICKET`; without it, each refuses the start.

### Managed

| Variable | Default | Meaning |
|---|---|---|
| `OPENCHIME_MANAGED_TICKET` | *(unset)* | The one-time claim ticket; with it the box is managed and the other rows here may be set. |
| `OPENCHIME_MANAGED_AUDIENCE` | *(unset)* | The audience registered with central for this workspace; the relay's tokens carry it. |
| `OPENCHIME_MANAGED_RELAY_KEY` | *(unset)* | A relay public key, PEM, pinned beneath the keys the relay publishes ([AUTH.md](./AUTH.md) §8.3). |
| `OPENCHIME_MANAGED_MAX_USERS` | `0` | The most registered users ([AUTH.md](./AUTH.md) §2); 0 is unlimited. Integer 0..1000000. |
| `OPENCHIME_MANAGED_ADDRESS` | *(empty)* | The workspace's canonical address, when it moved and still answers at the old one; clients re-file it under this. |
| `OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT` | `0` | The UDP port clients are told, where a front door maps it ([AUDIO.md](./AUDIO.md) §4); 0 is the bound one. Integer 0..65535. |
| `OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX` | *(unset)* | Hex bytes (at most 16) that lead every relay token, so a front door can route by them. |

## Development mode only

Read by the daemon or a client only when `OPENCHIME_MODE=development` ([TESTING.md](./TESTING.md)): the tests, the harnesses and the scripts. In any other mode each refuses the daemon's start, and a client ignores it.

### Development

| Variable | Default | Meaning |
|---|---|---|
| `OPENCHIME_DEV_USERS` | *(unset)* | Accounts made at first start, `name:password:role,…`, for a fixture; a real deployment's first owner comes from the setup token. |
| `OPENCHIME_DEV_FILE_PAGE` | `200` | How many files one LIST_FILES page carries, so a test sees a second page. Integer 1..200. |
| `OPENCHIME_DEV_CALL_MAX` | `10` | The most people in one call, so a test can fill one. Integer 2..32. |
| `OPENCHIME_DEV_LOOPBACK` | `off` | Listen on 127.0.0.1 only (the protocol, health and call-audio ports), as a development daemon run by hand does ([DEVELOPMENT.md](./DEVELOPMENT.md)), so it and its fixed passwords are not reachable from the network. `on` or `off`. |
| `OPENCHIME_DEV_TEST_HOOKS` | `off` | The harness and test builds only ([TESTING.md](./TESTING.md) §2.2c); the daemon that ships has no such setting and refuses it. Answer a test harness's `SYNC` barrier and `CLOCK_ADVANCE` ([PROTOCOL.md](./PROTOCOL.md) §5.16s): every earlier frame of a connection done and sent, and the daemon's clocks stepped. Off, both are refused as unknown. `on` or `off`. |
| `OPENCHIME_HARNESS_WALL_MS` | `0` | The harness build only ([TESTING.md](./TESTING.md) §2.2c); the daemon that ships refuses it. Hold the wall clock at this instant, in milliseconds since 1970, so every time the daemon stores and sends is the same on every run; 0 lets it run. |
| `OPENCHIME_DEV_HARNESS_SPEECH` | `off` | The harness and test builds only ([TESTING.md](./TESTING.md) §2.2c). Read-aloud and voice input use the harness's fixed engines (a tone a segment; the phrases `OPENCHIME_DEV_HARNESS_STT_SAY` names) in place of the built-in models, their data checked in `OPENCHIME_DEV_HARNESS_SPEECH_DATA` as the models' is. `on` or `off`. |
| `OPENCHIME_DEV_HARNESS_SPEECH_DATA` | *(unset)* | The harness and test builds only. The fixed engines' data directory: its manifest names version `harness-1` and the files `voice.bin` (read-aloud) and `model.bin` (voice input) with their SHA-256s. |
| `OPENCHIME_DEV_HARNESS_STT_SAY` | *(unset)* | The harness and test builds only. What the fixed recognizer hears, one phrase an utterance, `|` between, in turn and then again from the first. |
| `OPENCHIME_DEV_HARNESS_SUMMARY_ORIGIN` | *(unset)* | The harness and test builds only. Where the local summary model is fetched, in place of the pinned release (http to loopback allowed), ending in `/`. |
| `OPENCHIME_DEV_HARNESS_SUMMARY_PINS` | *(unset)* | The harness and test builds only. A file of the pins the fetched model is checked against, in place of the release's: a line `file <name> <saved as> <sha256> <max bytes>` a file, and `pack <sha256>` for `summary.bin`. |
| `OPENCHIME_DEV_HARNESS_RESOLVE` | *(unset)* | The harness and test builds only. `name=address,…`: the names the daemon's outbound connections (link previews, AI clients' documents, ACME, sign-in providers, webhooks) resolve so, in place of DNS; every other name is not found. The address still goes through every check a resolved one does. |
| `OPENCHIME_DEV_HARNESS_WEB` | *(unset)* | The harness and test builds only. The folder whose `web/` the web client's files are read from, in place of the one beside the executable. |
| `OPENCHIME_DEV_HARNESS_LOAD` | *(unset)* | The harness and test builds only. The machine's load as the summaries' gate reads it, `cpu=<percent>,mem=<available MB>,net=<bytes a second>`, in place of `/proc`. |
| `OPENCHIME_DEV_HARNESS_WALL_MS` | *(unset)* | Clients, the harness build only. The wall clock, in milliseconds since the epoch, a driven client holds from its start, before anything it does at start reads the time; the driver's `clock` command moves it after. |
| `OPENCHIME_DEV_HARNESS_TOUR` | *(unset)* | Clients, the harness build only: `on` shows the first-run tour ([CLIENT.md](./CLIENT.md), "Help"), which a driven client otherwise never shows, so the flows that are not about it never meet it. |
| `OPENCHIME_DEV_HARNESS_KEYRING` | *(unset)* | Clients, the harness build only. `off` starts a driven client on a machine with no keyring, so nothing it would store is kept. |
| `OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE` | *(unset)* | Clients, the harness build only. `name=host:port,…`: the workspace names a driven client finds, each as its SRV record would give it; no other name is found, and DNS is never asked. |
| `OPENCHIME_DEV_HARNESS_CLIENT_CA` | *(unset)* | Clients, the harness build only. A PEM file a driven client takes as the system's trusted roots, as an organization installs its own CA. |
| `OPENCHIME_DEV_SEND_RATE` | `30` | Messages one connection may send in 3 seconds; 0 is no cap, for a fixture that seeds many at once. Integer 0..1000000. |
| `OPENCHIME_DEV_CONNS_PER_IP` | `1024` | Connections one address may hold; 0 is no cap, for a load test from one host. Integer 0..1000000. |
| `OPENCHIME_DEV_AUDIO` | *(unset)* | Clients: `synthetic` audio devices, or `mic-denied`. |
| `OPENCHIME_DEV_MIC_LEAD_MS` | *(unset)* | Clients: silence before the synthetic microphone's tone, in ms. |
| `OPENCHIME_DEV_MIC_ECHO` | *(unset)* | Clients: the speaker echoed into the microphone (`1`), or alone (`only`). |
| `OPENCHIME_DEV_CAPTURE` | *(unset)* | Clients: `synthetic` camera and screen, `synthetic-camera`, or `denied`. |
| `OPENCHIME_DEV_SCREEN_GONE_MS` | *(unset)* | Clients: the synthetic screen ends after this many ms. |
| `OPENCHIME_DEV_VIDEO_CAP_MS` | *(unset)* | Clients: a shorter video message cap, in ms. |
| `OPENCHIME_DEV_CALL_TIMERS` | *(unset)* | Clients: `probe:<ms>,udp_wait:<ms>,udp_lost:<ms>,tcp_probe:<ms>`, any subset. |
| `OPENCHIME_DEV_SUFFIX` | *(unset)* | Clients: the DNS suffix appended to a bare workspace name instead of the service's (ARCH-14). |

## No longer read

A name that was a setting once. Set, it stops the daemon with the line below; the constants it names are in `libs/openchimed/src/ocd/config.h`.

| Name | Instead |
|---|---|
| `OPENCHIME_DEPLOYMENT_MODE` | derived: managed with OPENCHIME_MANAGED_TICKET, else self-hosted |
| `OPENCHIME_DB_PATH` | the database is openchime.db under OPENCHIME_DATA_DIR |
| `OPENCHIME_BLOB_DIR` | attachments are blobs/ under OPENCHIME_DATA_DIR |
| `OPENCHIME_TLS_CERT` | cert.pem under OPENCHIME_DATA_DIR |
| `OPENCHIME_TLS_KEY` | key.pem under OPENCHIME_DATA_DIR |
| `OPENCHIME_FACTOR_KEY_FILE` | factor.key under OPENCHIME_DATA_DIR |
| `OPENCHIME_TTS_DATA_DIR` | the voice data is found at /usr/share/openchime/tts, else tts/ beside the executable |
| `OPENCHIME_STT_DATA_DIR` | the recognizer's data is found at /usr/share/openchime/stt, else stt/ beside the executable |
| `OPENCHIME_PROTO_PORT` | renamed OPENCHIME_PORT |
| `OPENCHIME_AUDIO_PORT` | the call relay's UDP port is OPENCHIME_PORT |
| `OPENCHIME_WORKSPACE_ADDRESS` | renamed OPENCHIME_MANAGED_ADDRESS (a managed box's) |
| `OPENCHIME_MAX_USERS` | renamed OPENCHIME_MANAGED_MAX_USERS (a managed box's) |
| `OPENCHIME_MAX_CONNS_PER_IP` | a constant, 1024; development mode reads OPENCHIME_DEV_CONNS_PER_IP |
| `OPENCHIME_XFER_WORKERS` | a constant, 2 |
| `OPENCHIME_SESSION_DAYS` | a constant, 30 |
| `OPENCHIME_SESSION_IDLE_DAYS` | a constant: no idle limit |
| `OPENCHIME_LOCAL_MFA` | renamed OPENCHIME_MFA |
| `OPENCHIME_AUTH_MODE` | renamed OPENCHIME_AUTH |
| `OPENCHIME_OIDC_ISSUER` | the relay is central: its issuer is OPENCHIME_ENROLL_URL's origin followed by /v1/workspace/oidc |
| `OPENCHIME_OIDC_AUDIENCE` | an enrolled box's audience is its enrollment's; a managed box is started with OPENCHIME_MANAGED_AUDIENCE |
| `OPENCHIME_OIDC_PUBKEY` | the relay's keys are the ones it publishes; a managed box may pin one with OPENCHIME_MANAGED_RELAY_KEY |
| `OPENCHIME_OIDC_PUBKEY_FILE` | the relay's keys are the ones it publishes |
| `OPENCHIME_OIDC_ALLOW` | renamed OPENCHIME_JOIN |
| `OPENCHIME_OIDC_EMAIL_LINK` | a constant: an emailed code signs into a person a provider knows only through that provider |
| `OPENCHIME_TLS_SOURCE` | OPENCHIME_TLS=self|file|acme:<names>|central |
| `OPENCHIME_TLS_NAME` | OPENCHIME_TLS=acme:<names> |
| `OPENCHIME_ACME_DIRECTORY` | OPENCHIME_TLS=acme:<names>;directory=<url> |
| `OPENCHIME_ACME_EMAIL` | OPENCHIME_TLS=acme:<names>;email=<address> |
| `OPENCHIME_MAX_ATTACHMENT_SIZE` | a constant: the wire's cap, 200 MiB |
| `OPENCHIME_MAX_VIDEO_MESSAGE_SIZE` | renamed OPENCHIME_MAX_VIDEO_SIZE |
| `OPENCHIME_S3_ENDPOINT` | OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…] |
| `OPENCHIME_S3_BUCKET` | OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…] |
| `OPENCHIME_S3_ACCESS_KEY` | OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…] |
| `OPENCHIME_S3_SECRET_KEY` | OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…] |
| `OPENCHIME_S3_REGION` | OPENCHIME_S3=s3://…/bucket?region=<region> |
| `OPENCHIME_ATTACH_MAX_AGE_DAYS` | a constant: attachments are kept |
| `OPENCHIME_EVICT` | a constant: on, on local disk |
| `OPENCHIME_EVICT_GRACE_HOURS` | a constant, 24 |
| `OPENCHIME_DB_RESERVE_MB` | a constant, 256 |
| `OPENCHIME_PRESSURE_MB` | a constant, 512 |
| `OPENCHIME_MAINT_BATCH` | a constant, 64 |
| `OPENCHIME_AUDIT_MAX_DAYS` | a constant, 365 |
| `OPENCHIME_MAINT_INTERVAL_MS` | a constant, five minutes |
| `OPENCHIME_SCHED_TICK_MS` | a constant, fifteen seconds |
| `OPENCHIME_ENROLL_CODE_FILE` | the enrollment code is in the log |
| `OPENCHIME_ENROLL_WAIT_SECS` | a constant: one attempt at first start, then each boot; a managed box waits two minutes for its claim |
| `OPENCHIME_ENROLL_TICKET` | renamed OPENCHIME_MANAGED_TICKET |
| `OPENCHIME_AUDIO_ADVERTISE_PORT` | renamed OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT (a managed box's) |
| `OPENCHIME_AUDIO_TOKEN_PREFIX` | renamed OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX (a managed box's) |
| `OPENCHIME_CALL_MAX` | a constant, 10; development mode reads OPENCHIME_DEV_CALL_MAX |
| `OPENCHIME_TTS_LANG` | the binary carries one language |
| `OPENCHIME_TTS_QUEUE` | a constant, 256 |
| `OPENCHIME_TTS_IDLE_SECS` | a constant, 300 |
| `OPENCHIME_TTS_RATE` | a constant, 60 a minute |
| `OPENCHIME_STT_QUEUE` | a constant, 64 |
| `OPENCHIME_STT_IDLE_SECS` | a constant, 300 |
| `OPENCHIME_STT_RATE` | a constant, 60 a minute |
| `OPENCHIME_STT_MAX_SECS` | a constant, 30: the model's limit |
| `OPENCHIME_SUMMARY_URL` | OPENCHIME_SUMMARY=cloud:<url>,<model> |
| `OPENCHIME_SUMMARY_MODEL` | OPENCHIME_SUMMARY=cloud:<url>,<model> |
| `OPENCHIME_TEST_PASSWORD_AUTH` | removed: a password is taken only on the sign-in page; tests sign in through it (tests/test/testsignin.h) |
| `OPENCHIME_DEMO_PASSWORD_FRAMES` | removed: a password is taken only on the sign-in page; tests sign in through it (tests/test/testsignin.h) |
| `OPENCHIME_PREVIEW_TIMEOUT_MS` | removed: making a preview has no time limit; what it may take is bounded by the image's bytes and pixels and a PDF page's drawing steps |
| `OPENCHIME_BOOTSTRAP_USERS` | renamed OPENCHIME_DEV_USERS (OPENCHIME_MODE=development) |
| `OPENCHIME_FILE_PAGE` | renamed OPENCHIME_DEV_FILE_PAGE (OPENCHIME_MODE=development) |
| `OPENCHIME_UNFURL_ALLOW_PRIVATE` | nothing read it: the unfurl fetcher never reaches a private address |
| `OPENCHIME_TEST_OS_ROOTS` | nothing read it: the operating system's roots, with OPENCHIME_EXTRA_CA beside them |
| `OPENCHIME_DEMO_USERS` | renamed OPENCHIME_DEV_USERS (OPENCHIME_MODE=development) |
| `OPENCHIME_DEMO_FILE_PAGE` | renamed OPENCHIME_DEV_FILE_PAGE (OPENCHIME_MODE=development) |
| `OPENCHIME_DEMO_CALL_MAX` | renamed OPENCHIME_DEV_CALL_MAX (OPENCHIME_MODE=development) |
| `OPENCHIME_DEMO_CONNS_PER_IP` | renamed OPENCHIME_DEV_CONNS_PER_IP (OPENCHIME_MODE=development) |
| `OPENCHIME_DEMO_MAINT_MS` | nothing read it: the maintenance pass runs every five minutes |
| `OPENCHIME_DEMO_SCHED_MS` | nothing read it: scheduled messages are swept every fifteen seconds |
| `OPENCHIME_DEMO_PRIVATE_UNFURL` | nothing read it: the unfurl fetcher never reaches a private address |
| `OPENCHIME_DEMO_OS_ROOTS` | nothing read it: the operating system's roots, with OPENCHIME_EXTRA_CA beside them |
| `OPENCHIME_TEST_AUDIO` | renamed OPENCHIME_DEV_AUDIO (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_MIC_LEAD_MS` | renamed OPENCHIME_DEV_MIC_LEAD_MS (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_MIC_ECHO` | renamed OPENCHIME_DEV_MIC_ECHO (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_CAPTURE` | renamed OPENCHIME_DEV_CAPTURE (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_SCREEN_GONE_MS` | renamed OPENCHIME_DEV_SCREEN_GONE_MS (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_VIDEO_CAP_MS` | renamed OPENCHIME_DEV_VIDEO_CAP_MS (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_CALL_TIMERS` | renamed OPENCHIME_DEV_CALL_TIMERS (OPENCHIME_MODE=development) |
| `OPENCHIME_TEST_SUFFIX` | renamed OPENCHIME_DEV_SUFFIX (OPENCHIME_MODE=development) |
| `OPENCHIME_SUFFIX` | the service suffix is built in; a client in development mode reads OPENCHIME_DEV_SUFFIX |
| `OPENCHIME_RECOVER_MB` | nothing read it |
| `OPENCHIME_BLOB_BACKEND` | OPENCHIME_S3 set is S3; unset is local disk |
| `OPENCHIME_STATE` | the TUI keeps its state in the credential store (ARCH-88) |
<!-- /config-reference -->

## Attachments in S3

With `OPENCHIME_S3` (or `OPENCHIME_S3_FILE`) the store is the real copy and
`blobs/` under the data directory is its disk cache, which nobody has to tend:

- An upload is accepted once it is on the disk, and sent to the store in the
  background. A store that is down or slow does not hold the upload up: the
  daemon retries, waiting longer after each failure (up to 15 minutes between
  tries), for as long as it takes. Attachments not yet sent are never evicted.
- A download is served from the disk when the attachment is there, and
  otherwise fetched from the store into it.
- The cache uses at most half of the free space above the low-space point
  (512 MB), measured on every pass, and gives space back, least recently read
  first, as soon as something else needs it. With too little room to stage an
  upload, it goes straight to the store.
- Attachments already in `blobs/` when a store is first given, or a different
  one, are sent to it the same way, and stay as cache.
- The journal says how many attachments are not yet in the store, how much
  they hold and how long the oldest has waited, with the cache's size, budget,
  hits, misses and evictions: on every maintenance pass while anything waits
  or the store is failing, hourly otherwise.

On a managed box with a store prefix, the daemon also deletes from the store,
once a day, objects older than 30 days that no database row names (longer than
the replica's 14-day restore window, and keys are never reused), and says in the
journal how many it deleted or that it could not. Nowhere else does it delete anything it did not
write and then reclaim.

## The OpenChime services

A self-hosted box (ARCH-76) uses no OpenChime-operated service until its
operator turns one on. Connecting is one setting, and each service is then its
own, off by default:

| Setting | What it does |
|---|---|
| `OPENCHIME_ENROLL_URL` | **Connects** the box to the OpenChime services at that origin (the enrollment, ARCH-84). On its own it turns nothing on. |
| `OPENCHIME_AUTH=relay` (or `local,relay`) | Sign-in through the relay (ARCH-56). |
| `OPENCHIME_PUSH=on` | Mobile push through the push gateway at the connection's origin (ARCH-16/85); `OPENCHIME_PUSH_URL` names another place for it, and set alone turns push on. |
| `OPENCHIME_INVITE_MAIL=on` | Invitation mail (REQ-280, ARCH-85). |
| `OPENCHIME_WEBHOOK_FORWARDING=on` | Webhooks through central, for a box nothing outside can reach ([PROTOCOL.md](./PROTOCOL.md) §5.15). |
| `OPENCHIME_TLS=central` | The certificate for a name under the service suffix, through central (ARCH-14, [TLS.md](./TLS.md)). |

Every service needs `OPENCHIME_ENROLL_URL`: the relay, `OPENCHIME_PUSH=on` and
the central certificate refuse the start without it; invitation mail without it
says so in the log and leaves invitations to be shared by copying them; and
push, with only `OPENCHIME_PUSH_URL`, starts only once the box has an active
enrollment. A box connected with every
service off is valid and gets nothing from the connection. A managed box is
started with the services it needs (below).

## A managed box

The `OPENCHIME_MANAGED_*` rows above configure a managed box (ARCH-76, the
managed model), one bound to a workspace at central by a one-time ticket. A box that is not
managed leaves them unset; a daemon started with one of them and
no ticket refuses to start, naming this section. What the rows carry, beyond the table:

- **`OPENCHIME_MANAGED_TICKET`** is the one-time claim ticket ([AUTH.md](./AUTH.md) §8.7).
  Its presence is what makes the box managed, and it needs
  `OPENCHIME_ENROLL_URL` and `OPENCHIME_MANAGED_AUDIENCE` beside it.
- **`OPENCHIME_MANAGED_AUDIENCE`** is adopted: the daemon generates its own key
  and claims the binding. A database holding a different audience stops the
  boot rather than becoming two workspaces.
- **`OPENCHIME_MANAGED_RELAY_KEY`** is optional; the keys the relay publishes at
  `<enroll origin>/v1/workspace/oidc/jwks` alone are the ordinary case.
- **`OPENCHIME_MANAGED_ADDRESS`** is how a moved workspace is re-filed by clients
  ([PROTOCOL.md](./PROTOCOL.md) §4.3b); during the move, the certificate through central is
  asked for both names ([AUTH.md](./AUTH.md) §8.9).

Beside them, a managed box takes the ordinary operator rows as any deployment
does; `OPENCHIME_ENROLL_URL` is required with the ticket.

**What is derived.**

- **The deployment model** is `managed` when the ticket is set, else
  `self-hosted`; nothing declares it.
- **The relay** needs no issuer, key file or audience of its own: the issuer
  is the enroll URL's origin, the keys are fetched from it, and the audience is
  the enrollment's — which on a managed box is the one above.
- **The certificate** comes through central (`OPENCHIME_TLS=central`) unless
  told otherwise.
- **The claim** is made once the daemon serves and retried for two minutes
  (`OCD_CLAIM_WAIT_SECS`) while central cannot be reached; a refused ticket is
  not retried.

**A demo workspace** ([AUTH.md](./AUTH.md) §8.12) is a managed box started with
`OPENCHIME_MODE=demo` and `OPENCHIME_AUTH=local,relay`: visitors make local
accounts with a signed invite from central, checked against the relay's
published keys, and the operator signs in through the relay as its owner.

**Development mode** accepts the managed rows without the ticket, so the
fixtures can stand in for a managed box (a user cap in the menu, a relay port
nothing answers on); it still never enrols anywhere but loopback.

## Link unfurls (REQ-222, ARCH-105)

Always on — there is deliberately **no on/off variable**. Every fetch passes an
SSRF gate (no loopback, private, link-local, CGNAT, multicast or reserved
destination — checked on every resolved address and re-checked per redirect)
and is capped in bytes, redirects and time; an air-gapped box's fetches simply
fail, bounded and silent.

## Image previews (REQ-390–393, ARCH-137)

On by default: an uploaded JPEG, PNG or WebP larger than the inline box gets two
smaller copies, in its own format, made once on a transfer worker. The settings
in the reference above:

- `OPENCHIME_IMAGE_PREVIEWS` — `off` makes none, and every image is sent whole;
  previews already made are still served.
- `OPENCHIME_PREVIEW_INLINE_PX`, `OPENCHIME_PREVIEW_EXPANDED_PX` — each rung's
  longer side. An image within the inline box and under 256 KiB gets none.
- `OPENCHIME_PREVIEW_MAX_BYTES`, `OPENCHIME_PREVIEW_MAX_PIXELS` — the decode's
  bounds: an image over the byte cap is never read, and one whose header claims
  more pixels than the cap is never decoded. Each can be tightened or loosened,
  neither removed. Refused, an image simply gets no preview.

Previews cost storage, a fraction of their originals', and are the first
uploads reclaimed under pressure. Memory while one is made is about four bytes
a pixel of the decoded image, once per transfer worker (`OCD_XFER_WORKERS`) at
most; the pixel cap is what bounds it.

## Email (REQ-280, ARCH-126)

`OPENCHIME_EMAIL_PROVIDER` chooses how the daemon sends email:
[EMAIL.md](./EMAIL.md) §3. The daemon does not start with `openchime` and no
enrollment, nor with `smtp` and no `OPENCHIME_SMTP_HOST`, `OPENCHIME_EMAIL_FROM` or
`OPENCHIME_EMAIL_LINKS`.

Your own mail server, with a password:

```
OPENCHIME_EMAIL_PROVIDER=smtp
OPENCHIME_SMTP_HOST=mail.example.com
OPENCHIME_SMTP_USER=chime@example.com
OPENCHIME_SMTP_PASSWORD=...
OPENCHIME_EMAIL_FROM=Example Chime <chime@example.com>
OPENCHIME_EMAIL_LINKS=https://chat.example.com
```

A Google or Microsoft account takes `OPENCHIME_MAIL_OAUTH_PROVIDER` and your
OAuth client's id in place of the password, and one sign-in, run as the
daemon's user with the daemon's settings:

```
openchimed --mail-signin
```

`mail.key` and `mail-account` in the data directory are that sign-in and what
signs the links in mail; without `mail.key`, links already sent stop working.
To receive email ([EMAIL.md](./EMAIL.md) §10), a mailbox every
`chime+<anything>@example.com` is delivered to:

```
OPENCHIME_MAIL_ADDRESS_FORMAT=chime+{token}@example.com
OPENCHIME_MAIL_IMAP_HOST=mail.example.com
OPENCHIME_MAIL_IMAP_USER=chime@example.com
OPENCHIME_MAIL_IMAP_PASSWORD=...
OPENCHIME_MAIL_AUTHSERV_ID=mail.example.com
```

Invitations keep their own switch, `OPENCHIME_INVITE_MAIL`.

---

## Database-held state

None of this is set by an operator directly; the daemon writes it and reads it
back at startup, and it outranks the environment where the two overlap. Full
column detail is in [SCHEMA.md](./SCHEMA.md). The identity's rows —
`server_identity`, `local_issuer`, `acme_account`, `tls_certificate`,
`enrollment` and `factor_key` — are in `identity/identity.db`, attached as
`ident` (migration 0064); the rest are in `openchime.db`. A database written
by a newer daemon is refused at startup, before anything is written, with exit
status 4.

| Where | Written | What it controls |
|---|---|---|
| `schema_version` | By the migrator, one row per applied migration | Which migrations have run. At each boot every migration above the highest row is applied in its own transaction; a failure rolls that one back and stops the boot (ARCH-27). |
| `ident.factor_key` (one row) | At first start with local accounts, or taken in from an older daemon's `factor.key` | The 32-byte key local accounts' second-step secrets are sealed under ([AUTH.md](./AUTH.md) §8.6). Never made anew while sealed secrets are kept. |
| `server_identity` (one row) | On the first run that generates a TLS identity | The daemon's certificate and private key. When present it is written over `cert.pem` / `key.pem` in the data directory at startup (not with `OPENCHIME_TLS=file`, whose files are the operator's), so a restored database keeps the fingerprint clients pinned (ARCH-10/66b). |
| `local_issuer` (one row) | At first start | The key and issuer name that sign the ID token a browser sign-in on the daemon's own pages ends with ([AUTH.md](./AUTH.md) §8.10, migration 0050): a restored database still verifies what it signed. A private key. |
| `acme_account`, `tls_certificate` (one row each) | When a CA-issued certificate is first obtained | The ACME account (with its CA's directory) and the certificate presented, with its source, names and expiry; presented at once on a restart that still has that source and those names (migration 0049). |
| `enrollment` (one row) | When `OPENCHIME_ENROLL_URL` first takes effect | The enrollment key, the audience and `pending` / `active`. The stored audience is the relay's; a managed box's must match `OPENCHIME_MANAGED_AUDIENCE`, and push and invitation mail need `active` (ARCH-84/85). |
| `invites` with no `created_by` | At boot, in `local` auth mode, while no owner who can sign in exists | The first-run setup token, printed once to stderr; redeeming it creates the owner (REQ-024, ARCH-59). A newer token spends the older ones, and none is redeemed once an owner can sign in. |
| `users.role` | By owners and admins | `owner` / `admin` / `member` — who may administer the workspace (ARCH-60). |
| `users.disabled` | By member removal | A removed member cannot sign in and does not count against `OPENCHIME_MANAGED_MAX_USERS` ([AUTH.md](./AUTH.md) §2). |
| `webhooks` | By members of each webhook's channel | Incoming webhooks and the channel each posts to (REQ-170). |
| `custom_emoji` | By members | The workspace's own emoji (REQ-072). |

Each person's preferences are also stored here and steer what the daemon sends
them: notification level and mute per channel (`notification_prefs`), the default
level, schedule, pause and time zone (`users.notify_default`, `dnd_mode`,
`allow_start_min` / `allow_end_min`, `dnd_until_ms`, `tz_offset_min`, and the
`notify_schedule` table), keywords and priority people (`notify_keywords`,
`priority_people`), thread follows (`thread_follows`), the voice they are read in
(`users.voice_id`) and each client's synced settings (`client_settings`).

## SQLite settings

Fixed in code (`libs/openchimed/src/ocd/dbwriter.c`, and `libs/openchimed/src/ocd/push.c` and
`libs/openchimed/src/ocd/sum_worker.c` for their read-only connections); nothing in the environment changes them.
`libs/openchimed/src/ocd/push.c` opens its connection read-only (`SQLITE_OPEN_READONLY`) rather
than setting `query_only`.

| Setting | Value | Why |
|---|---|---|
| `journal_mode` | `WAL` | Readers run beside the single writer without blocking it (ARCH-2/66). |
| `foreign_keys` | `ON` | The schema's references and cascades are enforced. |
| `query_only` (the writer's readers and the summary worker's) | `1` | Queries go through the writer's three reader connections, which cannot write (ARCH-66); the summary worker's is read-only the same way. |
| `busy_timeout` (every connection) | 5000 ms | How long a read or a commit waits on a lock before failing. The writer needs it too because a replicator beside the daemon (the image's Litestream, ARCH-3) holds the write lock for a moment at each checkpoint. |

## Command line

Configuration never comes from arguments; these are the only ones the daemon
accepts, and any other stops it with exit status 2.

| Argument | What it does |
|---|---|
| `--version`, `-V` | Prints the version and protocol version, then exits. |
| `--check-config [--env-file PATH]` | Loads the configuration from the environment, with PATH's `NAME=value` lines applied over it (systemd's `EnvironmentFile` grammar), prints every setting's effective value and source and the mode it would start in, and exits 0 only when the daemon would start. |
| `--check-data PATH` | Opens the database at PATH read-only and exits 4 when a newer daemon wrote it ([SCHEMA.md](./SCHEMA.md) §1), 0 when this one would run on it or there is none, 1 when it cannot be opened. Writes nothing. The image's entrypoint asks it before Litestream starts, since Litestream exits 1 for any failure of the daemon it runs. |
| `--export FILE` | Writes the workspace's history to FILE, one signed `.tar.gz`, as [EXPORT.md](./EXPORT.md) defines it; FILE must not be there already. The configuration is loaded as the daemon loads it, its database read in one snapshot on a read-only connection and its files read from the store (with S3, without starting the cache's uploader), so it runs beside a live daemon. Prints a line per file, and the fingerprint of the key it signed with, to stderr; exits 1 on a failure, leaving no file. It is signed, not encrypted: keep it as you keep the database. |
| `--check-export FILE [FINGERPRINT]` | Reads the export FILE through and says whether it is whole and unchanged since it was signed, writing nothing. Exits 0 when it is and the key is the one FINGERPRINT names, or, with none given, this server's own; 3 when it is sound but signed by another key, whose fingerprint it prints to be compared; 1 when it is not sound, saying what is wrong. |
| `--import FILE [FINGERPRINT]` | Reads the export FILE into this server's workspace, new or in use ([EXPORT.md](./EXPORT.md) §6). Run it with the daemon stopped: it refuses while one has the database open, and refuses a database this daemon has not yet been started on. FINGERPRINT is the key the export must be signed with; with none given, it must be this server's own. All of it goes in or none. Writes a log beside FILE, with a report at its end. Exits 0 when it is in, 3 when the export is another server's and no FINGERPRINT was given, 1 on any other failure. |
| `--config-reference` | Prints the settings reference above, as markdown, from the registry. |
| `--mail-signin` | Signs in to the mail account of `OPENCHIME_MAIL_OAUTH_PROVIDER` ([EMAIL.md](./EMAIL.md) §3). |
| `--config-env` | Prints the packaged environment file (`tools/packaging/openchimed.env`), from the registry. |
| `--tts-say VOICE TEXT OUT` | Renders TEXT in VOICE to OUT with the built-in model — a WAV when OUT ends `.wav`, otherwise an MP4 — then exits. Only in a build with read-aloud. |
| `--tts-manifest DIR` | Writes the manifest for the read-aloud data in DIR, then exits. In every build, with read-aloud or not. |
| `--voice-pack MODEL.onnx VOICES.npz OUT` | Converts the upstream voice model and its voices into `voice.bin` at OUT, the same bytes on every run ([VENDORS.md](./VENDORS.md) has the pinned inputs; [TTSKIT.md](./TTSKIT.md) §6 the format), then exits. In every build, with read-aloud or not. |
| `--recognizer-pack DIR OUT` | Converts the upstream recognizer's published files in DIR into `recognizer.bin` at OUT, the same bytes on every run ([VENDORS.md](./VENDORS.md) has the pinned inputs; [STTKIT.md](./STTKIT.md) §5 the format), then exits. In every build, with voice input or not. |
| `--recognizer-pack --list DIR` | Prints every graph of the upstream recognizer's published files in DIR — inputs, outputs, constants and nodes — then exits. In every build. |
| `--stt-hear IN.wav` | Prints the text recognized in a 16-bit mono WAV, then exits. Only in a build with voice input. |
| `--stt-manifest DIR` | Writes the manifest for the recognizer data in DIR, then exits. In every build, with voice input or not. |

## Build switches

There is one build: every daemon carries read-aloud, voice input, the summary
engine, the web client, the export of a video message and the recording of
calls, each turned on or off by its setting here, never by how it was built
([MAKE.md](../MAKE.md)). The one value fixed into the binary:

| Variable | Default | What it controls |
|---|---|---|
| `OC_BUILD_ID` | *(unset: `dev`)* | The build id `--version` prints: the short commit the release-candidate compiled (ARCH-20, [UPGRADING.md](./UPGRADING.md)). A release number is assigned to a build afterwards and is not compiled in. |
