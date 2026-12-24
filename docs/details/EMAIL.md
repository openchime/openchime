# Email

The email the daemon sends: a mention email and a digest for the people who
want them, a notice of a sign-in on a new device, and the invitation (REQ-280,
REQ-365–370, REQ-408). This document is the
design; the decisions and what was rejected are ARCH-125 (the three levels at
which a feature is switched on) and ARCH-126 (the providers and the outbox).
The code is `libs/openchimed/src/ocd/email.c` (the providers and the outbox),
`dbwriter.email.c` (what makes a message due), `email.smtp.c`, `email.render.c`
and `mailauth.c` (the operator's own mail server).

## 1. What is mailed

| Kind | Sent when | Default |
|---|---|---|
| Mention email | an @mention or a DM is still unread on every one of the person's devices after their delay: 10 min, 30 min, 1 h or 4 h | 30 min delay; on or off as the workspace's default for members says (§2) |
| Digest | on the person's days, at their time, in their timezone | Monday to Friday, 08:00; **off** |
| New-device notice | an account signs in on a device it has not used in 90 days (REQ-408) | on |
| Invitation | an invite bound to an address is made, with invitation mail turned on (ARCH-85) | as today |

Nothing else is mailed (REQ-280). A mention email is sent **at most once per
conversation per delay window**: a burst of mentions in `#ops` is one email,
and the next one about `#ops` waits a full delay after it. Muted conversations
and people are left out by the one notification evaluator (`libs/octext/src/oct/notify.c`,
REQ-281), asked the same question push asks.

## 2. Who decides: three levels

Each kind works only where all three levels allow it (ARCH-125):

| Level | Who | Where it is held |
|---|---|---|
| System | the operator | the email provider, chosen in the environment (§3); fixed to `openchime` by central on a managed box |
| Workspace | whoever runs the workspace | its configuration (ARCH-127): a switch per kind, and the defaults members start from |
| Person | the person | their notification settings, synced to every device (ARCH-72): each kind on or off, the delay, the digest's days and time |

A person's choice overrides the workspace's default, never its switch. The
daemon answers "is this on for this person" in one function, and tells a
client the state of each level, so the settings screen can say which one is
off ("this server sends no email", "your workspace has turned this off")
rather than hide the control.

## 3. Providers

The daemon hands every message to one provider, chosen by the operator:

| Provider | What it does | Where |
|---|---|---|
| `none` | sends nothing; the features that need mail say so (§2) | any box; the default |
| `null` | accepts every message and drops it | any box; for building and testing everything else without a mail system |
| `openchime` | relays each message to central, signed with the enrollment key over the transport push already uses (ARCH-84/85) | a managed or connected self-hosted box with an active enrollment, without which the daemon does not start; the only provider on a managed box |
| `smtp` | submits to the operator's own mail server, the message rendered here as plain text | any box |

**The interface.** A provider is a small table (`ocd_email_provider`): `name`,
for the journal, and `send`, which takes one message (§5) and answers *sent*,
*retry later* or *refused*. The outbox (§4) is the only caller, so a provider
never sees the event loop or the writer. `null` answers *sent* and counts what
it was given.

**`openchime`.** Each message is one signed POST to central: an invitation to
`/v1/workspace/machine/invite/notify`, every other kind to
`/v1/workspace/machine/mail/notify`. A 2xx is sent; no answer and a 5xx are
retried; every 4xx is final. Central answers 409 for an address that has not
agreed or has unsubscribed, and withholds the mail itself, so the daemon keeps
no list of them.

**`smtp`.** One message a connection to `OPENCHIME_SMTP_HOST`, encrypted from
its start (`tls`, port 465) or after `STARTTLS` (port 587), the server's
certificate checked against the daemon's roots, `OPENCHIME_EXTRA_CA` included.
Nothing but `EHLO` is said before it is encrypted, and a server that offers no
STARTTLS, or speaks ahead of the handshake, is not signed in to. The sign-in is
`AUTH PLAIN` with `OPENCHIME_SMTP_USER` and `OPENCHIME_SMTP_PASSWORD`, or
`XOAUTH2` (below), or none where no user is set. A 5xx for the address or the
message is final; everything else, a refused sign-in included, is retried, for
the operator to put right.

What central does for `openchime` (§8) the daemon does here itself:

- An address is **asked once** before any notification mail: one message with a
  signed link to `/mail/confirm` on the workspace's own address
  (`OPENCHIME_EMAIL_LINKS`). Until it is followed nothing else is written for
  that address; it is asked again only after 30 days. An invitation needs no
  agreement.
- Mention emails and digests carry `List-Unsubscribe` and
  `List-Unsubscribe-Post` (RFC 8058) and the same link in their text, to
  `/mail/stop`. An address that stopped is not mailed until the person saves
  their email settings with a kind on.
- Both pages ask with a button on GET and act on POST. A link is an address and
  an HMAC of it and what it asks, under `mail.key` in the data directory.

**A mail account's sign-in.** Google and Microsoft take no password from a
program. With `OPENCHIME_MAIL_OAUTH_PROVIDER` and the operator's own OAuth
client (`OPENCHIME_MAIL_OAUTH_CLIENT_ID`, `_CLIENT_SECRET`), they run
`openchimed --mail-signin` once, with the settings the daemon runs with:

- **Microsoft:** it shows an address and a code to enter there, in any browser
  (the device-authorization grant, RFC 8628).
- **Google**, whose device grant gives no mail scope: it shows an address to
  open in a browser; agreeing ends at a page on `127.0.0.1` that does not load,
  whose address is pasted back (RFC 8252, with PKCE). The client is one of type
  "Desktop app".

The refresh token is kept in `mail-account` in the data directory, sealed with
AES-256-GCM under `mail.key` and bound to that provider and client. Access
tokens are made from it a minute before each runs out.

## 4. The outbox

A trigger (§6) never talks to a provider. It writes a row into an outbox table
on the DB-writer thread (ARCH-5), in the same transaction that records why the
mail was due — so a mail is either owed and recorded, or neither. A worker
thread of its own takes rows to the provider, so a slow or absent provider
delays no frame and no send (ARCH-23).

- *Sent:* the row is done.
- *Retry later* (for `openchime`, a 5xx or no answer): tried again with
  backoff.
- *Refused* (a 4xx): final, and logged with the kind and the reason, never the
  address.
- A row survives a restart, and the worker picks up where it was.

The backoff doubles from 30 seconds to an hour, a row older than
a day is given up and logged, and done rows are pruned by the maintenance pass
(ARCH-78) after a week. A mention email that waited an hour in the outbox
because central was down is still worth sending; one a day late is not.

An invitation is one more kind in the outbox, written in the transaction that
makes the invite. `OPENCHIME_INVITE_MAIL` is its own switch: on, it goes through
the operator's mail server where the provider is `smtp`, and otherwise through
central, which needs an active enrollment whatever the provider is. Its message
holds no code, only where to sign in.

## 5. Messages

A message is a kind and its fields; the provider renders it — for
`openchime`, central does, so no HTML is built in the daemon. **No field is
ever message text**: not a body, a preview, an attachment's name or a quoted
line (REQ-369). A field is a name, a count, a time or a link destination.

| Kind | Fields |
|---|---|
| Mention email | recipient address; workspace id and name; conversation kind (channel or DM), id and name (for a DM, the other people's names); the names of who mentioned or wrote, and how many unread; the destination of the first unread one |
| Digest | recipient address; workspace id and name; the period it covers; per conversation with unread mentions or DMs: its kind, id, name, who, how many, and its destination; per starred channel with unread messages: its name, the count and its destination |
| New-device notice | recipient address; what the device calls itself, when, and the address the daemon saw it from |
| Invitation | as today (ARCH-85): the invitation's id, the address and when it expires |

A name is the one the product shows at the moment the message is made: a
person's display name, a channel's name, the workspace's display name.

For `openchime` a message is one JSON object, central's contract:
`kind` (`mention`, `digest` or `new_signin`), `messageId` (32 lowercase hex, the
same on every try), `workspaceId` (the enrollment's audience) and `recipient`,
then the kind's own:

- `mention`: `conversation` (`kind` `channel` with `id` and `name`, or `dm` with
  `id` and `names`), `from` (names), `count`, and `destination`
  (`conversationId`, `messageId`).
- `digest`: `period` (`from`, `to`, unix seconds), `conversations` (each as a
  mention's fields) and `starred` (each `name`, `count`, `destination`).
- `new_signin`: `device`, `at` (unix seconds) and `address`.

Ids are decimal strings. A name is at most 200 characters of one line, and a
list at most 50 entries.

## 6. Triggers and timing

Both notification kinds are found by the daemon on the **scheduled-message
tick** — the ~15 s connectionless sweep that fires scheduled messages
(ARCH-102) — rather than a timer per mention or a scheduler of their own.
Fifteen seconds is well inside the shortest delay a person can choose.

**Mention email.** On each tick the daemon looks for people with mention email
on, at all three levels, who have an @mention (any `mentions` row naming them,
ARCH-89/103) or a DM message that is past their read cursor (REQ-090/095) and
older than their delay. A message read on any device in the meantime has moved
the cursor and is no longer found. For each such (person, conversation) not
mailed within the last delay window, it writes one outbox row and records the
time, which is what holds the next email back.

**Digest.** On each tick the daemon looks for people with the digest on whose
chosen time has passed today, on one of their chosen days, by their stored
UTC offset (`users.tz_offset_min`, ARCH-103), and who have had no digest for
that slot. The digest covers what is unread since the last one (or since it was
switched on), and a digest with nothing in it is not sent.

**New device.** Found at the sign-in, not on the tick. A device is what it calls
itself in `HELLO` ("Desktop app on Windows (LAPTOP)"), kept per account in
`user_devices` with when it was last seen. One not seen in 90 days writes the
notice, except an account's very first.

Encrypted DMs ([PRIVATE-DM.md](./PRIVATE-DM.md)) are never in a mention email or a digest.

## 7. Links

With `smtp` a link is to the workspace's own address (`OPENCHIME_EMAIL_LINKS`).
With `openchime` every link in a notification email goes through central:

1. The daemon reports the **destination**: the workspace's id, the
   conversation and, where there is one, the message (a permalink's id pair,
   ARCH-96).
2. Central keeps a **permanent map** from an opaque random id to that
   destination and puts a link to the id, on OpenChime's own domain, in the
   email. Nothing in the link says which workspace, conversation or message it
   points at.
3. The page at that link opens the **installed app** at the workspace, found by
   its id, and failing that the **web client** at the workspace's address. A
   self-hosted workspace's address is the one central recorded at enrollment,
   after the daemon proved it holds the workspace's key; a managed one's is
   central's own record. So a link can only open the workspace that sent it.

The client half — opening a workspace, conversation and message from that
page — is the client's ([CLIENT.md](./CLIENT.md)).

## 8. What central does

Central renders and sends the mail, and it alone:

- **confirms every recipient address once** before sending it notification
  mail, so a daemon cannot make central mail an address that never agreed
  (REQ-370);
- **honours unsubscribe**, whatever a daemon asks afterwards; a person turns
  mail back on from their own settings;
- keeps the link map (§7).

Central's mail endpoint, its confirmation, unsubscribe and caps are specified
in the control plane's own documents, not here.

## 9. Elsewhere

The wire, the storage, the settings and the screens are filled in as they are
built, each in its own document:

- [CONFIG.md](./CONFIG.md): the provider setting (§3), and the workspace's
  switches and defaults (§2);
- [SCHEMA.md](./SCHEMA.md): the outbox (§4), each person's email settings (§2),
  and what holds back the next mention email and digest (§6);
- [PROTOCOL.md](./PROTOCOL.md): the frames that read and set the person's
  settings, and that tell a client each level's state (§2);
- [CLIENT.md](./CLIENT.md): the settings screens, and opening a link (§7).

## 10. Inbound

Email into the workspace: to a channel (REQ-177), to one's own notes (REQ-409),
and the answers in a conversation with somebody outside (REQ-414). `mail_in.c` is
the one way in, whatever brought it.

### 10.1 Addresses

An address ends its local part with a token of 26 base32 characters, after a
`+`, `.` or `-`: `chime+<token>@example.com`. It is written as
`OPENCHIME_MAIL_ADDRESS_FORMAT` says, or, through central with no format set, as
central assigns in its `ready` (`<alias>.<token>@in.openchime.com`, from its
`mail_alias` and `mail_domain`). The token is the first 128 bits of an HMAC of
the address's nonce under `mail.key` in the data directory; the database holds the
nonce and the token's hash. Losing `mail.key` retires every address.

Where the source names no recipient, the token is looked for in `X-Original-To`,
`Delivered-To`, `Envelope-To`, `To` and `Cc`, in that order.

### 10.2 What is posted

The subject in bold, the text, and the attachments. The plain part is read where
there is one, and HTML as Markdown text otherwise. A channel's post carries the
sender's name; a reply from outside carries their name and address, without what it
quotes. With a DLP endpoint set ([DLP.md](./DLP.md)) the text is checked as any
post's is, event `email`, and the attachments are left out, with a line saying how
many.

| Answer | When |
|---|---|
| 202 | posted |
| 404 | no address with that token, turned off or retired; a sender its policy refuses; a program's mail to a reply address; blocked by DLP |
| 413 | over 10 MiB, or more than 20 attachments |
| 429 | over 30 a minute to the address, or 120 to the workspace |
| 503 | not now: send it again |

Whatever brought the mail waits for that answer and for nothing else: however long the
content check and the writer take, each post comes to one (`ocd_mail_in_done`). Only the
daemon's own stop ends the wait without it (`ocd_mail_in_stop`), as 503, so a mailbox or
central gives the message again. What was not posted leaves no files behind.

### 10.3 The webhook

With `OPENCHIME_MAIL_WEBHOOK_SECRET`, `POST /mail/inbound` takes one raw RFC 5322
message as its body, with two headers: `X-OpenChime-Timestamp`, unix seconds within
five minutes of the server's, and `X-OpenChime-Signature`, the HMAC-SHA-256 in hex of
the timestamp, a newline and the body under the secret. 401 for a wrong one. From a
mail server that can pipe to a program:

```
#!/bin/sh
f=$(mktemp); cat > "$f"; t=$(date +%s)
s=$( { printf '%s\n' "$t"; cat "$f"; } | openssl dgst -sha256 -hmac "$SECRET" -r | cut -d' ' -f1)
curl -fsS --data-binary @"$f" -H "X-OpenChime-Timestamp: $t" -H "X-OpenChime-Signature: $s" https://chat.example.com/mail/inbound
rm "$f"
```

### 10.4 The mailbox

With `OPENCHIME_MAIL_IMAP_HOST` the daemon signs in and takes every message in
`OPENCHIME_MAIL_IMAP_FOLDER`, waiting with IDLE, or looking every two minutes where the
server has none. One handled, posted or refused, is moved to
`OPENCHIME_MAIL_IMAP_DONE_FOLDER`, or deleted; one that could not be posted now stays,
and is taken again. Give it a mailbox of its own. A lost connection is made again
after 5 seconds, doubling to 10 minutes.

### 10.5 Through central

With `OPENCHIME_MAIL_CENTRAL=on` and an active enrollment. `{"type":"mail","id","size"}`
comes down the forwarding connection; the daemon answers with signed requests
(ARCH-85):

- `/v1/workspace/machine/mail/key` `{"keyId","publicKey","previousKeyId"}`, at start,
  daily and when the key changes; answered `{"previousQueued"}`, how many messages are
  still sealed to the one before.
- `/v1/workspace/machine/mail/fetch` `{"id"}`, answered `{"keyId","enc","ciphertext",
  "recipient","dmarc"}`, the two byte strings base64. The seal's `info` is
  `openchime-mail-v1`; its additional data is
  `openchime-mail-v1|<id>|<audience>|<recipient>|<dmarc>`.
- `/v1/workspace/machine/mail/ack` `{"id","status"}`, the table's answer; central
  deletes the message for anything but 503.

The key is `mail-receive.key` in the data directory, made at first start and
rotated every ninety days, or at once by `openchimed --rotate-mail-key`; the
daemon sees the file change and registers the new key. The one before is kept
until central answers that it holds nothing for it, and the command is refused
while it is.

### 10.6 Who the sender is

A policy other than "anyone" needs the `From` address proved by DMARC. Through
central that is what central sealed with the message. For the webhook and the
mailbox it is the topmost `Authentication-Results` header, and only when its first
word is `OPENCHIME_MAIL_AUTHSERV_ID` and it says `dmarc=pass` for the sender's domain:
set it to the name your own mail server writes there, and have that server remove any
such header that comes from outside. Unset, nobody is proved.

### 10.7 Somebody outside

New message to an email address opens a private channel `email-<name>` whose topic is
"Email with <address>". A message there is owed to the outbox (§4) as the kind
`external_message`, with its text (`from`, `replyTo`, `text`), and its `Reply-To` is
the conversation's own address. Adding a member to the channel adds them to the
conversation. An address that followed an email's link to get no more is not written
to again, and the channel says so.
