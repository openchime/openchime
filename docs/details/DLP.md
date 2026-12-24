# Send-time data-loss prevention

A workspace can have everything its people write checked before it is stored.
The daemon offers each message, edit and file to an endpoint the operator
names, and stores what the endpoint answers: the original, the endpoint's
replacement, or nothing at all. A replacement *is* the message: the original is
never stored, never delivered, never indexed, and so never needs recalling. It
delivers REQ-277 under ARCH-141.

This document is the contract an endpoint is built to (DLP v1, §3-§5), and how
the daemon keeps it (§6-§8). OpenChime does not ship a DLP engine: an operator
runs their own endpoint with their own rules, or, for a managed workspace, the
OpenChime services provide one.

## 1. Who receives the content

- **Self-hosted.** The operator points `OPENCHIME_DLP_URL` at an endpoint they
  run, or one they choose, and signs requests with `OPENCHIME_DLP_SECRET`.
  Nothing goes to a third party unless the operator sends it there.
- **Managed.** The endpoint may be the OpenChime services, at
  `OPENCHIME_ENROLL_URL`'s origin, signed with the enrollment key (ARCH-85). This
  is the one place a service the project operates is in the message path, and
  only while the workspace has DLP on.

Unset, DLP is off and nothing in this document happens.

## 2. Settings

| Variable | Default | Meaning |
|---|---|---|
| `OPENCHIME_DLP_URL` | *(unset: off)* | The endpoint. `https`, or `http` to loopback for a test. At `OPENCHIME_ENROLL_URL`'s origin it is central's and signed with the enrollment key; anywhere else it needs a secret. |
| `OPENCHIME_DLP_SECRET` | | The HMAC key, at least 16 characters. A secret setting: never printed. |
| `OPENCHIME_DLP_CA` | *(built-in roots)* | PEM roots the endpoint's certificate must chain to, *in place of* the built-in roots and `OPENCHIME_EXTRA_CA`: the endpoint's own trust anchor. |
| `OPENCHIME_DLP_FAILURE` | `closed` | No verdict (§5): `closed` refuses, `open` stores unscanned. |
| `OPENCHIME_DLP_TIMEOUT_MS` | `1000` | A message's budget, its one retry included: 100 to 5000. |
| `OPENCHIME_DLP_FILE_TIMEOUT_MS` | `10000` | A file's: 1000 to 60000. |
| `OPENCHIME_DLP_MAX_FILE_MB` | `25` | The largest file sent, 1 to 100; a larger one is a failure. |
| `OPENCHIME_DLP_E2E` | `allow` | Encrypted DMs (§7): `allow` sends them unscanned, each audited; `refuse` refuses them while DLP is on. |

The daemon refuses to start with an endpoint that is neither central's nor
given a secret, a secret under 16 characters, or a URL that is not https (or
loopback http). [CONFIG.md](./CONFIG.md) has the same rows.

## 3. The request

Each check is one `POST` to `OPENCHIME_DLP_URL`, `Content-Type:
application/json`, over TLS verified against `OPENCHIME_DLP_CA` or the
built-in roots, with the host's name checked. The connection is kept open for
the next check.

### 3.1 Signatures

With a secret, the HMAC-SHA-256 that outgoing webhooks use ([WEBHOOKS.md](./WEBHOOKS.md)):

```
X-OpenChime-Timestamp: <unix seconds>
X-OpenChime-Signature: v0=<hex HMAC-SHA-256(secret, "v0:" + timestamp + ":" + body)>
```

At central's origin, the enrollment key's signature, as push and invitation
mail are signed ([AUTH.md](./AUTH.md) §8.7):

```
X-OpenChime-Audience: <the enrollment's audience>
X-OpenChime-Timestamp: <unix seconds>
X-OpenChime-Signature: <base64 ECDSA over openchime-machine-v2|POST|<path>|<audience>|<timestamp>|<sha256hex(body)>>
X-OpenChime-Signature-Version: 2
```

An endpoint verifies the signature over the body exactly as received and
refuses a timestamp more than five minutes from its own clock.

### 3.2 Every request

| Field | Type | Meaning |
|---|---|---|
| `version` | number | `1`. |
| `kind` | string | `message` or `file`. |
| `request_id` | string | 32 lowercase hex digits, new for each check (a retry has its own). The audit log names it. |
| `workspace` | string | The workspace's name, or its enrollment audience, or empty. |
| `channel` | object | `id` (number), `kind` (`public`, `private`, `dm` or `group_dm`), `name` (empty for a DM). |
| `author` | object | `id` (number), `name`, `email` (empty when unknown). A webhook's post names its label; a widget visitor is a visitor account. |
| `ts` | number | When the check was made, unix milliseconds. |

Unknown fields are to be ignored: a later version may add some.

### 3.3 A message

| Field | Type | Meaning |
|---|---|---|
| `event` | string | `send`, `edit`, `schedule`, `webhook`, `email`, `widget` or `transcript` (§6). |
| `thread_root` | number | The thread a reply is in; `0` for none. |
| `message_id` | number | The message an edit changes, or the poll or to-do list a change is to; `0` for a new message. |
| `text` | string | The words: a message's body, a poll's question, a task's name. Empty when the check is of extra texts alone. |
| `extra_text` | array of strings | A poll's options, a task's description, a call transcript's lines, in order; empty when none. |
| `attachments` | array of numbers | The files a message carries, each already checked as itself (§3.4). |

```json
{"version":1,"kind":"message","request_id":"3f0c9a8e1b2d4c6e8f0a1b2c3d4e5f60",
 "workspace":"acme","channel":{"id":7,"kind":"private","name":"payroll"},
 "author":{"id":9,"name":"Bob","email":"bob@acme.example"},
 "event":"send","thread_root":0,"message_id":0,
 "text":"my SSN is 123-45-6789","extra_text":[],"attachments":[],"ts":1767225600123}
```

### 3.4 A file

| Field | Type | Meaning |
|---|---|---|
| `file` | object | `id` (number), `name`, `mime`, `size` (bytes), `sha256` (64 lowercase hex digits). |
| `content_base64` | string | The file's bytes, base64 (RFC 4648, padded). |

A file over `OPENCHIME_DLP_MAX_FILE_MB` is never sent: it is a failure (§5).

## 4. The answer

`200` and a JSON object:

| `verdict` | Other fields | What is stored |
|---|---|---|
| `allow` | | The content as written. |
| `replace` | `text` (string); `extra_text` (array) when the request had any | The endpoint's text in place of the original, and its extra texts in place of theirs, one for one. Messages only. |
| `block` | `reason` (string) | Nothing. The sender is told "Not sent: " and the reason, cut to 200 characters; write it for the person who wrote the content, and remember a widget's visitor is outside the organisation. |

`version`, if present, must be `1`. Other fields are ignored.

```json
{"version":1,"verdict":"replace","text":"my SSN is [redacted SSN]"}
{"version":1,"verdict":"block","reason":"Customer account numbers can't be posted here"}
```

A replacement must be well-formed UTF-8 with no NUL, no longer than a message
(64 KiB), and not empty when the request's `text` was not. A replacement's
mentions, links and formatting are read as if typed: what it mentions is
notified, what it links is previewed, and nothing of the original is.

## 5. Failures

Anything else is no verdict, and `OPENCHIME_DLP_FAILURE` decides:
**closed** refuses the content (the sender is told "Not sent: content checking
is unavailable, try again", and a resend with the same idempotency token is one
message once it goes); **open** stores it unscanned. Either way the log says so
and the audit log has a `dlp.failure` row naming the cause:

| Cause | When |
|---|---|
| `connect` | Refused, unresolved, or reset before an answer. |
| `tls` | The certificate is not trusted, not for the host, or expired. |
| `timeout` | No whole answer within the budget: connecting, handshaking, sending or reading. An answer that arrives later is never applied. |
| `io` | Reset or closed mid-answer, a chunked body cut short, a `Content-Length` the body disagrees with. |
| `answer_too_large` | An answer over 256 KiB. |
| `status` | Any status but `200`, redirects included; a redirect is not followed, and `Retry-After` is not waited for. |
| `malformed` | Not a JSON object; no or an unknown `verdict`; a `version` other than `1`; a `replace` whose text is missing, empty, too long or not UTF-8, or whose extra texts are not one for one; a `replace` of a file; a `block` with no reason. |
| `file_too_large` | A file over `OPENCHIME_DLP_MAX_FILE_MB`. |
| `memory` | A file's body could not be given memory within its budget (§8). |
| `file_unreadable` | A file's bytes could not be read. |
| `queue_full` | Every worker busy and 256 checks waiting. |
| `stopped` | The daemon stopped with the check waiting. |

**One retry.** A failed call is made once more if at least 100 ms of the budget
remain; only then does the failure policy apply.

## 6. What is checked

| Where it comes from | `event` | Checked |
|---|---|---|
| A message or a reply, from any client; a forward's added text; a snippet's text | `send` | Before it is stored. |
| A poll: its question and options | `send` | Together, in one check. |
| Voice input's free talk | `send` | Each recognized piece, before it is posted; the speaker is told back what was posted. |
| An edit; a poll's new options; a to-do task added or a list renamed | `edit` | Before the change is stored. |
| A scheduled message, scheduled or changed | `schedule` | When its text is stored, not when it is sent: a policy that changes in between does not apply to it. |
| An agent's post over MCP ([MCP.md](./MCP.md)) | `send` | Before it is stored; refused, the tool call answers an error, `blocked: <reason>` or the check unavailable, and nothing is posted. |
| An incoming webhook's post | `webhook` | Refused with `403` and `blocked: <reason>`, or `503` when unavailable. |
| An email's post ([EMAIL.md](./EMAIL.md) §10) | `email` | Not posted; the sender is answered as for no such address. Its attachments are left out. |
| A web widget visitor's message | `widget` | Not the chat's opening, which is the widget's own words. |
| A call's transcript | `transcript` | Its lines, before they are stored; the post that tells them in the call's chat follows them, and is not made if they are refused. What is replaced or refused stays so for the rest of the call. Captions, shown live to those in the call, who hear it said, are not checked. |
| An upload | file | After its bytes are in and before `UPLOAD_OK` (§8). One through the Pulse API ([API.md](./API.md) §9) is checked before it is shared, so its `channel` is id 0; refused, its address is answered `403` and `content_blocked: <reason>`, or `503` when unavailable. |

**Not checked:** an RSS or Atom feed's items, which come from outside rather
than from anyone in the workspace; a person's own private to-do items; a
message the daemon writes itself (a notice, a welcome); a scheduled message
when it fires, which stores nothing new.

## 7. Encrypted DMs

The daemon holds only ciphertext for an encrypted DM ([PRIVATE-DM.md](./PRIVATE-DM.md)),
so nothing can be checked. With `OPENCHIME_DLP_E2E=allow` each send goes
unscanned and is audited as `dlp.unscanned_e2e`, with no content; with
`refuse` each is refused as unavailable while DLP is on.

## 8. How the daemon does it

- **Off the event loop.** The loop hands each check to a pool of four workers
  (`libs/openchimed/src/ocd/dlp.c`) and holds the job; a verdict comes back on
  an eventfd and the loop stores, refuses or audits. The loop never waits.
- **Order.** Each connection's checks (and a call's, a widget visitor's) form a
  lane, and only a lane's first is with the workers, so a person's messages
  are stored in the order sent, while other people's go on around a slow one.
- **Kept connections.** Each worker keeps its connection to the endpoint open;
  one the endpoint closed while idle is found before it is used and opened
  again, which is no failure.
- **Files.** The worker reads the file from the blob store and asks the
  heavy-work memory budget for its body first (twice the base64 and a read
  buffer). Before its verdict nothing is made from it: a workspace with S3
  keeps it in the local cache, not queued for the store, until it is allowed;
  previews are made only once it is finalized. Blocked, its bytes are deleted.
- **Audit.** Every decision but `allow` is a row in the `content check` family
  (6) of the audit log: `dlp.replace`, `dlp.block`, `dlp.failure` (with its
  cause) and `dlp.unscanned_e2e` -- the author, the channel, the event and the
  request id, never what was written.

## 9. Testing an endpoint

The test suites carry the reference endpoint REQ-277 asks for
(`tests/test/dlp_endpoint.h`): it holds every request to this contract, and
replaces a US Social Security number (`123-45-6789`) with `[redacted SSN]` in a
message and blocks a file that has one. It stands in for the connection itself,
through the kept connection's dialer (`libs/openchimed/src/ocd/https_client.h`), on the test's own
thread: a slow answer, a trickle or a connect that never finishes is the held
clock moved past the budget, never a real wait. It is a test's stand-in, not
something to deploy.

## 10. Versions

This is DLP v1. A change an endpoint must understand is a new version, sent in
`version`; an endpoint answers with the version it understood or none.
