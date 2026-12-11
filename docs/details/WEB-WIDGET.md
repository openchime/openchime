# Web widget

How a website lets its visitors chat with a workspace's team: a chat the site
embeds, whose visitor writes in without an account and is answered in a thread
the team sees (REQ-375, ARCH-129). This document is the daemon's design: the
endpoint, the visitor and its session, where a chat lands, and the surface's
security. Built: the endpoint (`libs/openchimed/src/ocd/widget.c` holds its pure parts,
`libs/openchimed/src/ocd/netloop.widget.c` serves it, `libs/openchimed/src/ocd/dbwriter.widget.c` keeps its visitors and
chats), with anonymous visitors. Still to come, each its own change: visitors a site
identifies, business hours with what a visitor is told outside them, and the
script a site embeds.

## 1. Settings

Off unless `OPENCHIME_WIDGET` is on ([CONFIG.md](./CONFIG.md)). Off, no `/widget/`
path is a route, and each answers 404. On, it needs:

- `OPENCHIME_WIDGET_ORIGINS`: the sites allowed to embed it, exact origins
  (`https://www.example.com`), separated by spaces or commas;
- `OPENCHIME_WIDGET_CHANNEL`: the public channel the chats land in, by name;
- `OPENCHIME_WIDGET_ANSWERERS`: the user group that answers them, by handle.
  Empty, the channel's members see the chats and nobody is notified.

## 2. The visitor and its session

`POST /widget/v1/session` with `{}` makes a visitor: a `users` row of kind
`visitor` under a fresh `visitor:` subject, named "Visitor", and a session
([SCHEMA.md](./SCHEMA.md) §3dc). It answers `201 {"token":"<64 hex>","visitor":<id>}`.
The token is shown this once: the daemon keeps only its SHA-256, and a site
keeps the token in the visitor's browser. `{"token":"..."}` resumes the session
(`200 {"visitor":<id>}`); an unknown token is `401`.

Every other request carries the token, as `Authorization: Bearer <token>` over
HTTP or in the first message of a WebSocket.

## 3. Where a chat lands

A visitor's first message opens a **thread** in the widget channel. Its root is
posted as the visitor, "Chat with a visitor (from <site>) @<answerers>", so the
group's members are notified by the mention, and each of them follows the
thread. The visitor's message is the thread's first reply, and every later one is
a reply in it, as the visitor. Every reply a member posts in that thread goes back
to the visitor.

The visitor reaches nothing else. It is no member of the channel or of anything,
so it reads nothing through membership. The writer holds its posts to its own
thread: a root once, in the widget channel, and then replies whose thread is its
session's (`ocd_dbw_widget_access`). It never signs in to the protocol, and is
left out of the directory, presence and typing like every visitor (REQ-375). A
typing frame is taken and goes nowhere.

## 4. The endpoint

Every path is under `/widget/v1/`, on the TLS port. Answers are JSON, and every
answer to an allowed site carries `Access-Control-Allow-Origin: <site>` and
`Vary: Origin`. A browser's `OPTIONS` before a request is answered `204`,
allowing `GET`, `POST`, `Authorization` and `Content-Type`.

| Request | Answer |
|---|---|
| `POST session` | `201 {"token","visitor"}`, `200 {"visitor"}`, or `401` |
| `POST send`, body `{"type":"message","text":"..."}` | `202 {"ok":true}` once queued; `400` malformed, blank or over 4,000 characters; `401`; `503` when the channel names no public channel |
| `GET poll?after=<id>` | `200 {"messages":[...]}`: what the visitor's thread holds after `id`, at most 50, held up to 25 seconds when there is nothing, then empty |
| `GET ws` | a WebSocket (§5) |

A message to the visitor is `{"type":"message","id","from","text","ts","mine"}`:
`from` is the member's name, or `you` for the visitor's own; `mine` says which.
The thread's root is not among them.

## 5. The WebSocket

`GET /widget/v1/ws` upgrades from an allowed site (else `403`) to a WebSocket
whose messages are text: each holds one or more JSON objects, one to a line. The
first from the visitor is `{"type":"auth","token":"...","after":<id>}`; anything
else first, or a token not known, is answered `{"type":"error","error":"unknown
session"}` and closed. Signed in, it is sent `{"type":"ready","visitor":<id>}`,
then what its thread holds after `after` (0 when not given), then each message
of its thread as it is posted, its own among them. From the visitor,
`{"type":"message","text"}` is a message, and `{"type":"typing"}` is taken. An
error, such as a limit, is `{"type":"error","error","retry_after"}`; the
connection stays.

A binary frame, a fragmented message or one over 16 KiB ends it. Once signed in
it is not swept as a connection that never signed in.

## 6. Security

The widget is the daemon's one surface open to anyone on the internet without
an account, so it is bounded on every side:

- **Sites.** A request whose `Origin` is not one of `OPENCHIME_WIDGET_ORIGINS`,
  or that has none, is refused `403` with no CORS headers, so a browser on any
  other site gets nothing it can read. The same holds for the WebSocket's upgrade.
- **Tokens.** 32 random bytes, shown once; only their SHA-256 is stored. A token
  reaches one visitor's own thread and nothing else (§3).
- **Limits.** 30 requests a minute from one address, 600 from one site, and 10
  messages a minute from one visitor, whether sent over HTTP or the WebSocket;
  past one, `429` with `Retry-After: 60`. A WebSocket's upgrade counts against its
  address and site. A request's body, and a WebSocket message, is at most 16 KiB,
  and a message at most 4,000 characters.
- **Writes.** A visitor's posts go through the ordinary send path, with its rate
  limits, idempotency and checks, marked as the widget's so the writer holds them
  to the visitor's thread (§3).

## 7. Tests

- `tests/test/widget.c`: the allowed sites, frames and their 4,000-character
  limit, tokens, a poll's `after`, the routes.
- `tests/test/netloop.c`: off answering 404; a site not allowed refused; a
  session made and resumed, a wrong token refused; a first message opening a
  thread in the channel that mentions the answering group, whose members follow
  it; a held poll answered by a member's reply, and another visitor's held poll
  answered empty; the writer refusing a visitor's post anywhere but its thread;
  the WebSocket's sign-in, history, live replies and messages, and a new
  visitor's chat begun over it; each limit's 429.
- `tests/test/ioloop.c`: the WebSocket's upgrade refused from a site not
  allowed, text messages both ways, and a binary frame ending it.
