# OpenChime: The Export Format

How a workspace's history leaves a daemon as files, and the shape another
daemon reads back in (REQ-360). This document is the format, version 1; the
decision, the alternatives rejected and how an import maps people are
ARCH-124. `openchimed --export FILE` writes it, `openchimed --check-export FILE` says
whether one is whole and unchanged, and `openchimed --import FILE` reads one in
([CONFIG.md](./CONFIG.md), "Command line"; §6).

An export is for **moving a team**: out of OpenChime, into it from another
product by way of a converter, or from one daemon to another. It is not
compliance capture (REQ-276), which is continuous, keeps edits and deletions,
and is delivered to an archive the tenant names; and it is not a legal hold
(REQ-252). It is written by the workspace's own daemon from its own database, to
a file the operator chooses, and nothing in it passes through a service the
project operates (REQ-040/041).

---

## 1. The file

An export is **one file, a `.tar.gz`**: a ustar archive in one gzip member, compressed as
hard as gzip goes. Messages come to about a fifth of their size. Any computer opens it.
Everything in it is a plain file under one folder, `openchime-export/`:

```
manifest.json
manifest.sig
signer.pem
users.jsonl
profile_fields.jsonl
groups.jsonl
channels.jsonl
bookmarks.jsonl
messages.jsonl
reactions.jsonl
pins.jsonl
emoji.jsonl
attachments.jsonl
calls.jsonl
attachments/
```

Every file is present in every export, empty where there are no records, so a
reader never has to tell a missing file from a missing kind. They come in no order a
reader may lean on: the daemon writes the attachments first and the manifest after
everything it vouches for.

It is **signed (§2.1), not encrypted**: whoever holds the file can read every message and
every file in it, those of private channels and DMs too. Keep it as the workspace's
database is kept.

**The `.jsonl` files** are UTF-8, one JSON object per line, each line ended by a
line feed. A file can be read a line at a time, so a workspace of any size is
read in bounded memory, and two exports of the same workspace compare line by
line.

**Ids are strings** (`"1042"`), in every file and wherever one record names
another. A daemon's ids are 64-bit integers, and a reader in a language whose
numbers are doubles would round one above 2^53 without saying so. An id
identifies a record **within this export**: a reader maps it to whatever id its
own store gives the record, and never assumes the two are the same.

**Times are integers**, milliseconds since the Unix epoch, UTC, named `*_ms`:
the daemon's own unit ([SCHEMA.md](./SCHEMA.md) §2) and the wire's, so nothing is rounded on
the way out. **Absent values are `null`**, not an empty string and not a
missing key, so a field that is there and empty can be told from one that was
never set.

**Records are in id order.** In `messages.jsonl` that is the order the daemon
accepted them (ARCH-43), so a thread's root always comes before its replies and
a reader can resolve each reference as it goes.

## 2. `manifest.json`

One JSON object:

| Field | Meaning | Source |
|---|---|---|
| `version` | The format version, the integer `1`. | constant |
| `workspace` | The workspace's display name, or `null` when the operator has not set one. | derived: the daemon's configuration, `OPENCHIME_WORKSPACE_NAME`; the database holds no name |
| `exported_ms` | When the export began. | derived: the clock |
| `daemon` | The build id of the daemon that wrote it, as `openchimed --version` prints it. | derived: the binary |
| `files` | One entry per `.jsonl` file, keyed by its name: `{"count": N, "sha256": "<hex>"}`, the number of records and the SHA-256 of the file's bytes. | derived: computed over the files written |

### 2.1 The signature

`manifest.sig` is an ECDSA signature, DER, on P-256 over the SHA-256 of `manifest.json`'s
bytes exactly as they are in the archive, and `signer.pem` is the public key that checks
it. The manifest gives the digest of every `.jsonl` file, and `attachments.jsonl` (§3.6) the
digest of every attachment's bytes, so **one signature covers everything in the archive**.
Nothing but a public tool is needed to check it:

```
openssl dgst -sha256 -verify signer.pem -signature manifest.sig manifest.json
```

The key is the workspace's own, made once, used for nothing else, and kept with the box's
identity (ARCH-66b), so every export of a workspace is signed by the same one.

**A signature says that a key signed, not whose key it is.** Whoever changes an export can
sign it again with a key of their own and put that key in `signer.pem`. So each key has a
**fingerprint**: the first 16 bytes of the SHA-256 of the public key (its
SubjectPublicKeyInfo, DER), in hex, as eight groups of four. `--export` prints it, and it is
to be kept apart from the file; whoever checks the file says which fingerprint they expect,
and one that differs is refused. The server that wrote an export knows its own without
being told.

**A reader trusts nothing before all of it has been checked**: the signature; each file the
manifest names, there and with its count and digest; each attachment whose record has a
`path`, there and with its size and digest; and that the archive holds nothing that neither
names, nothing twice, and nothing after its end. `ocd_wsexport_check` is that check, and
reads the archive once, writing nothing.

## 3. The records

The **Source** column names the column in the daemon's database each field is
read from ([SCHEMA.md](./SCHEMA.md)), or says how it is derived where nothing stores it.

### 3.1 `users.jsonl`

Every account, deactivated ones included: a message keeps its author.

| Field | Meaning | Source |
|---|---|---|
| `id` | The user's id. | `users.id` |
| `subject` | The identity key: `local:<username>`, or `oidc:` and the provider's issuer and subject. | `users.subject` |
| `username` | A local account's username; `null` for an account that signs in through a provider. | derived: `subject` after `local:` |
| `display_name` | What a transcript calls them. | `users.display_name` |
| `full_name` | Their full name. | `users.full_name` |
| `email` | Their address; `null` where none is known. | `users.email` |
| `role` | `owner`, `admin` or `member`. | `users.role` |
| `deactivated` | `true` once the account has been removed from the workspace. | `users.disabled` |
| `created_ms` | When the account was first seen. | `users.created_at_ms` |
| `kind` | `person`; `agent` or `bot` for a program's account; `visitor` for somebody who wrote through the chat widget; `system` for the workspace's own senders. | derived: `users.kind`, `users.is_system` |
| `title`, `pronouns`, `pronunciation`, `phone`, `time_zone` | Their profile, as they wrote it; each `null` where it is not set. | the `users` columns |
| `picture` | Their picture, in `attachments.jsonl`; `null` for none. | `users.avatar_attachment_id` |
| `fields` | Their values of the workspace's own profile fields: `{field, value}` each, `field` in `profile_fields.jsonl` (§3.8). For a field of kind `person` the value is a user's `id`. | `profile_field_values` |

### 3.2 `channels.jsonl`

Every channel and every DM, archived ones included, but encrypted DMs (§4).

| Field | Meaning | Source |
|---|---|---|
| `id` | The channel's id. | `channels.id` |
| `kind` | `channel`, `dm` or `group_dm`. | derived: `channels.kind`, and a `dm` with three or more members is a `group_dm`; the database has no third kind ([SCHEMA.md](./SCHEMA.md) §2). A DM with one member is a self-DM. |
| `name` | The channel's name, without `#`; `null` for a DM. | `channels.name` |
| `topic` | The one-line topic, or `null`. | `channels.topic` |
| `description` | The long-form description, or `null`. | `channels.description` |
| `visibility` | `public` or `private`; a DM is always `private`. | derived: `channels.is_public` |
| `archived_ms` | When it was archived; `null` when it is not. | `channels.archived_at_ms` |
| `members` | The member user ids. | derived: the channel's `channel_members` rows |
| `direct` | Those of `members` who were added themselves, and would stay if the channel's groups went. | `channel_members.direct` |
| `managers` | The user ids of those who manage it. | `channel_managers` |
| `groups` | The user groups it has, in `groups.jsonl`. | `channel_groups` |
| `posting` | Who may post: `everyone`, or `managers` (with owners and admins). | derived: `channels.post_policy` |
| `created_ms` | When it was made. | `channels.created_at_ms` |
| `call` | For a call's own chat, the call (in `calls.jsonl`); `null` for any other. | `channels.call_id` |

A call's chat is a DM in kind and is exported as one, with its call named; a
reader that knows no calls shows it as a group DM.

`members` is who is in the channel when the export is taken, however they came
to be: added directly, or through a user group the channel has. `direct` and `groups`
say which; a reader that knows no groups has the people in `members`.

### 3.3 `messages.jsonl`

Every message in an exported channel, thread replies included.

| Field | Meaning | Source |
|---|---|---|
| `id` | The message's id. | `messages.id` |
| `channel` | The channel it is in. | `messages.channel_id` |
| `author` | Who sent it. | `messages.author_id` |
| `created_ms` | When the daemon accepted it; an edit does not change it. | `messages.created_at_ms` |
| `body` | The text as typed, its formatting marks and `@names` as written ([MARKDOWN.md](./MARKDOWN.md)), or `null` for a deleted message. A mention by id, `<@U<id>>` or `<@U<id>\|label>` ([MARKDOWN.md](./MARKDOWN.md) §1e), names the user whose `id` in `users.jsonl` is `<id>`. | `messages.body` |
| `edited_ms` | When it was last edited; `null` if never. | `messages.edited_at_ms` |
| `thread_root` | The top-level message it replies to; `null` for a top-level message. | `messages.parent_id` |
| `kind` | `message`, or `call` for the message the daemon writes of a call in the conversation it was started from (or, before calls had records, of a missed call). | derived: `messages.kind` (`0`, `1`) |
| `call` | For a `call` message, the call it is about, in `calls.jsonl`; `null` otherwise, and for a missed call from before calls had records. | `messages.call_id` |
| `attachments` | The ids of its files, in `attachments.jsonl`; `[]` for none. | derived: the `attachments` rows whose `message_id` is this message |
| `poll` | `null`, or the message's poll, whose question is its `body`: `{multiple, anonymous, close_ms, options, counts, votes}`. `options` are the labels in their order, and `counts` the votes each had. `votes` is `{user, option, at_ms}` each, `option` counting from 0. | `polls`, `poll_options`, `poll_votes` |
| `posted_as` | The name it was posted under, where that was not its author's: a webhook's, say. `null` otherwise. | `messages.author_name` |
| `posted_icon` | The icon an app posted it under ([APPS.md](./APPS.md) §7.3): an emoji's `:name:` or an https address. `null` otherwise. An import keeps it only when it is one. | `messages.author_icon` |
| `via` | The connection it was posted through, by name; `null` for none. | `messages.via` |
| `in_channel` | `true` for a reply that was also sent to the channel. | `messages.also_channel` |
| `forward` | `null`, or for a forwarded message what it showed of the one it came from: `{channel, message, author, excerpt, files, file, action}`. `excerpt` is the text as it was then, `files` how many files it had and `file` the first one's name. `channel` and `message` may name ones the export does not have. | `forwards` |

**An anonymous poll's voters are in no export**: its `votes` is `null`, and `counts` is all
there is. The people who voted were told that nobody sees who did.

**A deleted message is kept, with a `null` body**, as the daemon keeps it
(REQ-052), so the replies of a deleted root still have a root. A thread is one
level deep: `thread_root` always names a top-level message.

A reader that meets a `kind` it does not know shows the message as an ordinary
one: the body of every kind is written to be read.

### 3.4 `reactions.jsonl`

| Field | Meaning | Source |
|---|---|---|
| `message` | The message reacted to. | `reactions.message_id` |
| `user` | Who reacted. | `reactions.user_id` |
| `emoji` | The emoji, as the daemon stores it. | `reactions.emoji` |

One record per person per emoji per message (REQ-070).

### 3.5 `pins.jsonl`

| Field | Meaning | Source |
|---|---|---|
| `message` | The pinned message. A message is pinned or not, so it appears once. | `pins.message_id` |
| `by` | Who pinned it, or `null` where the daemon did not record one. | `pins.pinned_by` |
| `at_ms` | When it was pinned. | `pins.created_at_ms` |

### 3.6 `attachments.jsonl`

Every file a message in the export carries, the pictures of people and the images of
custom emoji, and the bytes of them all in `attachments/`.

| Field | Meaning | Source |
|---|---|---|
| `id` | The attachment's id. | `attachments.id` |
| `filename` | The name it was uploaded under. | `attachments.filename` |
| `mime` | The content type the uploader declared. | `attachments.mime` |
| `size` | Its length in bytes. | `attachments.size` |
| `sha256` | The SHA-256 of its bytes, as lower-case hex. `null` only where the bytes are gone and the daemon recorded none. | derived: over the bytes as they are written, which must be what `attachments.sha256` says where it says |
| `path` | Where its bytes are, relative to `openchime-export/`: `attachments/<id>`. `null` when the bytes are gone. | derived: from `id`; `null` when `attachments.reclaimed_at_ms` is set |

**The bytes are named by id, not by filename**, so two files called
`report.pdf` cannot collide and no name can reach outside the folder. A reader
refuses a `path` that is not `attachments/` followed by a name with no slash.

**A file whose bytes the daemon reclaimed** (REQ-215) keeps its record with a
`null` `path`, as it keeps its row, so the message still says a file was there.

Uploads never sent are not exported.

### 3.7 `calls.jsonl`

Every call ([CALLS.md](./CALLS.md) §1), with its record. A call's recording is a file of its
chat, so its bytes are in `attachments.jsonl` and `attachments/` like any other.

| Field | Meaning | Source |
|---|---|---|
| `id` | The call's id. | `calls.id` |
| `subject` | What it was about. | `calls.subject` |
| `starter` | Who started it. | `calls.starter` |
| `from_channel` | The conversation it was started from; `null` for one started from Calls home. | `calls.from_channel` |
| `chat` | Its own chat, in `channels.jsonl`. | derived: the channel whose `call_id` is this call |
| `started_ms`, `ended_ms` | When it started and ended; `ended_ms` `null` while it runs. | `calls.started_at_ms`, `calls.ended_at_ms` |
| `end_reason` | `left` (the last one left), `ended` (ended for everyone) or `stopped` (the daemon stopped with it open); `null` while it runs. | `calls.end_reason` |
| `invitees` | Who was asked: `{user, by, at_ms, declined_ms}` each, `declined_ms` `null` for one who did not decline. | `call_invitees` |
| `stays` | Who was in it and when: `{user, joined_ms, left_ms}` each, in join order; one person may have several. | `call_participants` |
| `events` | The timeline: `{at_ms, user, kind, detail}` each, `kind` one of `camera_on`, `camera_off`, `share_on`, `share_off`, `record_on`, `record_off`, `subject` (whose `detail` is the new subject; `null` for the rest). | `call_events` |
| `recordings` | `{id, by, started_ms, stopped_ms, state, duration_ms, attachment}` each: `state` `recording`, `processing`, `ready` or `failed`; `attachment` the video's id in `attachments.jsonl`, `null` unless ready. | `call_recordings` |
| `transcript` | `null`, or `{language, lines}`, each line `{speaker, start_ms, end_ms, text}`, its times from the call's start. | `call_transcripts`, `call_transcript_lines` |

A call's people and transcript are exported with it however few of them are
still members of anything: the record is the call's, not the channel's.

### 3.8 `profile_fields.jsonl`

The profile fields a workspace added for itself.

| Field | Meaning | Source |
|---|---|---|
| `id` | The field's id, which `users.jsonl` names. | `profile_fields.id` |
| `label`, `section` | What it is called, and the heading it is under (`""` for none). | `profile_fields.label`, `.section` |
| `kind` | `text`, `link`, `date` or `person`. | `profile_fields.kind` |
| `position` | Its place among them, from 0. | `profile_fields.position` |
| `created_ms` | When it was added. | `profile_fields.created_at_ms` |

### 3.9 `groups.jsonl`

| Field | Meaning | Source |
|---|---|---|
| `id` | The group's id. A mention of it by id names this. | `user_groups.id` |
| `handle`, `name`, `description` | What is typed after `@`, what it is called, and what it is for (`null` for none). | `user_groups` |
| `members` | The user ids in it. | `user_group_members` |
| `by`, `created_ms` | Who made it, `null` where it is not known, and when. | `user_groups.created_by`, `.created_at_ms` |

### 3.10 `bookmarks.jsonl`

The links kept at the top of a channel, each channel's together and in their order.

| Field | Meaning | Source |
|---|---|---|
| `channel` | The channel it is in. | `channel_bookmarks.channel_id` |
| `title`, `address` | What it says and where it goes: an `https://` address, or an `openchime://` link to something in this workspace, whose ids are this export's. | `channel_bookmarks` |
| `tab` | `true` where it is shown as a tab. | `channel_bookmarks.as_tab` |
| `by`, `created_ms` | Who added it, and when. | `channel_bookmarks.created_by`, `.created_at_ms` |

### 3.11 `emoji.jsonl`

| Field | Meaning | Source |
|---|---|---|
| `name` | What is typed between colons, and what a body or a reaction has. | `custom_emoji.name` |
| `aliases` | The names it had before, which older messages still use. | `custom_emoji_aliases` |
| `image` | Its image, in `attachments.jsonl`. | `custom_emoji.attachment_id` |
| `by`, `created_ms` | Who added it, and when. | `custom_emoji.created_by`, `.created_at_ms` |

### 3.12 How it is written

`openchimed --export FILE` writes the archive from the daemon's own database and
file store, and refuses a FILE that is there already. It reads one snapshot,
on a read-only connection, so it can run beside a live daemon and the files
agree with each other. The file is its owner's alone to read.

**It has its name only when it is whole.** It is written as `FILE.partial`, and takes its
name once it is signed and on the disk; one that fails leaves neither. Beside it, while it
is written, the `.jsonl` files wait uncompressed and without names, so that folder needs
room for them as well as for the archive. An attachment whose bytes the store cannot give
back (and that was not reclaimed), or whose bytes are not the ones that were uploaded,
stops the export rather than being written as gone.

## 4. What is never exported

- **Sessions** and **push device tokens**: they are someone's live access, and
  meaningless to another daemon.
- **Credentials**: passwords, second steps (TOTP secrets, recovery codes,
  passkeys), provider identities, invites, webhook tokens. A person imported
  into another workspace signs in there afresh.
- **Encrypted DMs** and everything in them. Their bodies are ciphertext the
  daemon cannot read, and the keys that would open them are on the two devices
  and nowhere else ([PRIVATE-DM.md](./PRIVATE-DM.md)); the daemon has none to export.
- **Drafts**: what someone has typed and not sent is theirs, not the
  workspace's history.

- **Who voted in an anonymous poll** (§3.3).

Also not in version 1, and free to arrive in a later export as new fields or
new files under §5's rule: statuses, forwards, saved items, reminders, scheduled messages,
a webhook post's display name, the sidebar, notification settings and read state.

## 5. Versions

**A reader ignores a field it does not know**, in the manifest and in every
record, and ignores a file it does not know. A later export may therefore add a
field or a file and keep the same version, and a version 1 reader reads it.

**A change that a version 1 reader would misread is a new version, and a new
number**: removing or renaming a field, changing what one means or its type, or
changing the folder's layout. `version` is a single integer, so there is no
minor version to reason about: a reader refuses a version it does not know
rather than guessing at it.

## 6. The import

`openchimed --import FILE [FINGERPRINT]` reads an export into this server's workspace, new or
in use. **The server is stopped**, and has been started once, so that it has a database. The
fingerprint is the one the server that made the export printed; a workspace's own export needs
none.

**All of it goes in, or none.** The signature, every digest and every file are checked before
anything is written. The records then go in together, in one transaction; on any failure it is
undone and the files already stored are removed.

**People** are matched to an account by email, without regard to case: the address on the
account, or one its identity provider gave. An account that is here is left as it is: its name,
role, title and picture stand. Anyone else gets an account, **deactivated** and a member
whatever they were, so what they wrote has an author and nobody gains a way in. When a person
is later let in at that address, by an invitation or a join rule, and their provider has
verified it, that account becomes theirs, with its messages, channels and DMs
([AUTH.md](./AUTH.md) §8.4). An account with no email cannot be found that way.

**What keeps its place.** Every message keeps its time, its author and its thread. Ids are new,
and what names something by id is put right: a mention (`<@U42>`), a permalink, a bookmark of
one, a forwarded message's source. A permalink is rewritten when its channel and message are
both in the export; any other is left as it was. Everything arrives read, and notifies nobody.

**What is already taken.**

| In the export | Here already | What happens |
|---|---|---|
| A channel | One of that name, with messages | It comes in as `<name>-imported` |
| A channel | One of that name, empty | That one is used, as with a new workspace's `#general` |
| A DM | The same people have one, with messages | It comes in as a private channel, `dm-imported`, of theirs |
| A group | One with that handle | `@<handle>-imported` |
| A custom emoji | One of that name | `:<name>-imported:`, in the messages and reactions that use it too |
| A profile field | One of that label and kind | That one is used |

**Polls.** An anonymous poll comes with its counts and no voters, so nobody could be told they
had voted already: one still open is closed, with the votes it had.

**Importing again** adds only what is new. Each record's id in the export is kept beside its id
here, by the key it was signed with ([SCHEMA.md](./SCHEMA.md) §33do), so the same file twice
adds nothing, and a later export of the same workspace adds what was said since. What somebody
removed here in between is not brought back, and an edit or a deletion made there is not
carried.

**The log** is written beside the export, as `FILE.import-<time>.log`, readable by its owner
only. It has a line for each person, each channel and anything that could not come as it was,
and **a report at its end**: the result, the counts, what needs attention, and the accounts that
were made. A failed import's log ends with the same report, saying why and how far it got. It
never holds what a message says.
