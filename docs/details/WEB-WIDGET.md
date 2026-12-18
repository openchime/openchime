# Web widget

How a website lets its visitors chat with a workspace's team: a chat the site
embeds, whose visitor writes in without an account and is answered in a thread
the team sees, or in a private channel of the chat's own (REQ-375, REQ-418, REQ-419, ARCH-129). This document is the daemon's design: the
endpoint, the visitor and its session, where a chat lands, and the surface's
security. Built: the endpoint (`libs/openchimed/src/ocd/widget.c` holds its pure parts,
`libs/openchimed/src/ocd/netloop.widget.c` serves it, `libs/openchimed/src/ocd/dbwriter.widget.c` keeps its visitors and
chats), with anonymous visitors and those a site or the visitor names, where their chats
land, the hours they are answered in, and the chat a site embeds (§8). Still to come:
answers written in advance.

## 1. Settings

Off unless `OPENCHIME_WIDGET` is on ([CONFIG.md](./CONFIG.md)). Off, no `/widget/`
path is a route, and each answers 404. On, it needs:

- `OPENCHIME_WIDGET_ORIGINS`: the sites allowed to embed it, exact origins
  (`https://www.example.com`), separated by spaces or commas;
- `OPENCHIME_WIDGET_CHANNEL`: the public channel the chats land in, by name,
  unless each chat has a channel of its own;
- `OPENCHIME_WIDGET_ANSWERERS`: who answers them, a user group by its handle,
  people by their names, or several separated by commas. One that is neither
  names nobody. Empty, the channel's members see the chats and nobody is
  notified.

And may have:

- `OPENCHIME_WIDGET_LANDING`: `thread`, the default, or `channel:<name>`, a
  private channel for each chat (§3);
- `OPENCHIME_WIDGET_HOURS`: when it is answered (§3a);
- `OPENCHIME_WIDGET_IDLE_DAYS`: how long a chat is kept open with nothing said
  in it, 30 days unless set (§3b);
- `OPENCHIME_WIDGET_JWT_ISSUER`, `OPENCHIME_WIDGET_JWT_AUDIENCE` and
  `OPENCHIME_WIDGET_JWKS`, together: the site's tokens for its signed-in
  visitors (§3c);
- `OPENCHIME_WIDGET_VERIFY_URL` and `OPENCHIME_WIDGET_VERIFY_SECRET`, together:
  the webhook that vouches for a name a visitor gives (§3c).

## 2. The visitor and its session

`POST /widget/v1/session` with `{}` makes a visitor: a `users` row of kind
`visitor` under a fresh `visitor:` subject, named "Visitor", and a session
([SCHEMA.md](./SCHEMA.md) §3dc). It answers `201 {"token":"<64 hex>","visitor":<id>}`.
The token is shown this once: the daemon keeps only its SHA-256, and a site
keeps the token in the visitor's browser. `{"token":"..."}` resumes the session
(`200 {"visitor":<id>}`); an unknown token is `401`.

The same request may say who the visitor is (§3c): `{"id_token":"..."}`, the
site's token, or `{"name":"...","email":"..."}`, as the visitor gives them.

Every other request carries the token, as `Authorization: Bearer <token>` over
HTTP or in the first message of a WebSocket.

## 3. Where a chat lands

A visitor's first message opens its chat, which lands where
`OPENCHIME_WIDGET_LANDING` says.

**`thread`**: a thread in the widget channel. Its root is
posted as the visitor, "Chat with a visitor (from <site>) @<answerers>", so
those who answer are notified by the mention, and each of them follows the
thread. The visitor's message is the thread's first reply, and every later one is
a reply in it, as the visitor. Every reply a member posts in that thread goes back
to the visitor.

**`channel:<name>`**: a private channel for each chat. The name is the setting's,
with `{visitor}`, which it must hold, as the first eight digits of the visitor's
subject, and `{date}` as the day the chat began (`YYYYMMDD`, where the server
is); one already taken has `-2` and so on after it. The workspace's own sender
makes it, with those who answer as its members and its managers, so any of them
can add others, or archive it when the chat is done. It needs somebody in
`OPENCHIME_WIDGET_ANSWERERS`: with nobody there, a message is `503`. The same
opening is posted in it, then the visitor's messages, each a message in the
channel. What a member says in the channel goes to the visitor; **what is said in
a thread there does not**, unless it is also sent to the channel, so a thread is
where the team talks among itself. Once the channel is archived, the visitor's
next message is refused as one not sent, and the one after begins another chat.
A chat stays where it began when the setting changes.

The visitor reaches nothing else. It is no member of either channel or of anything,
so it reads nothing through membership, and no list of members shows it. The writer holds its posts to its own
chat: an opening once, in the widget channel, and then replies whose thread is its
session's; or messages in the channel its session names, in no thread
(`ocd_dbw_widget_access`). It never signs in to the protocol, and is
left out of the directory, presence and typing like every visitor (REQ-375). A
typing frame is taken and goes nowhere.

## 3a. When nobody is there

The widget is answered in `OPENCHIME_WIDGET_HOURS`: days and hours such as
`Mon-Fri 09:00-17:00, Sat 10:00-14:00`, separated by commas, in the server's
time zone (the daemon's `TZ`, else the machine's), through its clock changes.
Empty, always. A span ends the day it begins, at 24:00 at the latest; one that
goes past midnight is two.

Outside them, or in them with nobody who answers online (with nobody named, no
member of the channel), the session's answer and the WebSocket's `ready` carry
`"away":{"opens":<ms>,"email":<bool>}`: the next opening, or `0` when it is open
and nobody is there; and whether an email address is still wanted. The chat says
so under what the visitor wrote, the opening by the visitor's own clock, and
offers a field for the address, until the team replies.

An address given is kept on the visitor's session (`widget_sessions.email`) and
said in the chat as the visitor, "My email address is <address>", which is where
the team reads it. The daemon sends nothing to it.

## 3b. When a chat ends

A chat in which nobody has said anything for `OPENCHIME_WIDGET_IDLE_DAYS` is
ended by the maintenance pass; 0 never ends one. A thread is given a last reply
from the workspace, "This chat ended: nothing was said in it for 30 days.",
which notifies nobody; a chat's own channel is archived. The visitor is removed,
unless the site's token said who it is (§3c):
its session, with the address in it, is deleted and its account disabled, or
deleted when it never wrote. What was said stays, until the workspace's
retention (`OPENCHIME_RETENTION_DAYS`) takes it. Each is audited as
`widget.archive`. The token is then unknown, so a visitor who comes back begins
another chat.

## 3c. Who the visitor is

A visitor is "Visitor" to the team unless it is told who.

**The site's token.** A site whose visitor is signed in to it may pass the
widget a token its sign-in made: a JWT (RS256, PS256 or ES256) whose `iss` is
`OPENCHIME_WIDGET_JWT_ISSUER`, whose `aud` is `OPENCHIME_WIDGET_JWT_AUDIENCE`,
signed by a key in the key set in the file `OPENCHIME_WIDGET_JWKS` names, and in
its time, `exp` and any `nbf` or `iat`, give or take a minute. The key set is
read at start, so nothing is fetched while a visitor waits; a new key needs a
restart. `POST session` with `{"id_token":"..."}` answers `201` with a token of
its own for a visitor known by the token's `sub`: the same subject is the same
visitor in every browser, named by the token's `name`, else its `email`, its
address kept with it. Each such request gives the visitor a new session token,
so the one before it is no longer known. A token that fails any check is
`401`, never a visitor with no name; one for a visitor the team removed is
`403`; and without the three settings, an `id_token` is `400`. Such a visitor is
kept when its chat ends idle (§3b): the chat ends, the visitor and its session
stay, and its next message begins another.

**A name it gives.** Without a token, `POST session` may carry the visitor's
`name` (1 to 64 characters, no control characters) and `email`, once: given
again, they are not taken. The team sees the name with "(unverified)" after it,
wherever the visitor's name is shown, since it is the visitor's display name.
With `OPENCHIME_WIDGET_VERIFY_URL`, the daemon POSTs
`{"type":"widget_visitor","visitor":"U<id>","name","email","origin"}` there once,
signed as an outgoing webhook is ([WEBHOOKS.md](./WEBHOOKS.md):
`X-Slack-Request-Timestamp` and `X-Slack-Signature`, `v0=` and HMAC-SHA-256 over
`v0:<timestamp>:<body>`, keyed by `OPENCHIME_WIDGET_VERIFY_SECRET`), only to a
public address, and gives it 5 seconds. A `2xx` answer of `{"verified":true}`
vouches for it, and the mark goes; anything else, or no answer, leaves it. The
visitor is never kept waiting for it.

A page tells the widget who its visitor is with a function, which it calls when
the visitor first writes: `window.openchimeVisitor = async () => ({ id_token })`,
or `({ name, email })`.

## 4. The endpoint

Every path is under `/widget/v1/`, on the TLS port. Answers are JSON, and every
answer to an allowed site carries `Access-Control-Allow-Origin: <site>` and
`Vary: Origin`. A browser's `OPTIONS` before a request is answered `204`,
allowing `GET`, `POST`, `Authorization` and `Content-Type`.

| Request | Answer |
|---|---|
| `POST session` | `201 {"token","visitor"}`, `200 {"visitor"}`, each with `"away"` when nobody is there (§3a); `400` for a name, address or `id_token` that is none; `401` for an unknown token or one of the site's that fails its checks; `403` (§3c) |
| `POST send`, body `{"type":"message","text":"..."}` | `202 {"ok":true}` once queued; `400` malformed, blank or over 4,000 characters; `401`; `503` when a chat has nowhere to land |
| `POST send`, body `{"type":"email","email":"..."}` | `202 {"ok":true}`; `400` when it is no address, or the visitor has no chat yet; `401` |
| `GET poll?after=<id>` | `200 {"messages":[...]}`: what the visitor's chat holds after `id`, at most 50, held up to 25 seconds when there is nothing, then empty |
| `GET ws` | a WebSocket (§5) |

A message to the visitor is `{"type":"message","id","from","text","ts","mine"}`:
`from` is the member's name, or `you` for the visitor's own; `mine` says which.
The chat's opening is not among them.

## 5. The WebSocket

`GET /widget/v1/ws` upgrades from an allowed site (else `403`) to a WebSocket
whose messages are text: each holds one or more JSON objects, one to a line. The
first from the visitor is `{"type":"auth","token":"...","after":<id>}`; anything
else first, or a token not known, is answered `{"type":"error","error":"unknown
session"}` and closed. Signed in, it is sent `{"type":"ready","visitor":<id>}`, with `"away"` when nobody is there (§3a),
then what its chat holds after `after` (0 when not given), then each message
of its chat as it is posted, its own among them. From the visitor,
`{"type":"message","text"}` is a message, `{"type":"email","email"}` an address, and `{"type":"typing"}` is taken. An
error, such as a limit, is `{"type":"error","error","retry_after"}`; the
connection stays. A message taken and then not posted, because the content check
([DLP.md](./DLP.md)) refused it or the channel is archived, is
`{"type":"error","error":"not sent"}`. Over HTTP it is answered `202` all the
same, and never appears.

A binary frame, a fragmented message or one over 16 KiB ends it. Once signed in
it is not swept as a connection that never signed in.

## 6. Security

The widget is the daemon's one surface open to anyone on the internet without
an account, so it is bounded on every side:

- **Sites.** A request whose `Origin` is not one of `OPENCHIME_WIDGET_ORIGINS`,
  or that has none, is refused `403` with no CORS headers, so a browser on any
  other site gets nothing it can read. The same holds for the WebSocket's upgrade.
- **Tokens.** 32 random bytes, shown once; only their SHA-256 is stored. A token
  reaches one visitor's own chat and nothing else (§3).
- **Limits.** 30 requests a minute from one address, 600 from one site, and 10
  messages a minute from one visitor, whether sent over HTTP or the WebSocket;
  past one, `429` with `Retry-After: 60`. A WebSocket's upgrade counts against its
  address and site. A request's body, and a WebSocket message, is at most 16 KiB,
  and a message at most 4,000 characters.
- **Who a visitor is.** The site's token is checked against keys the operator
  put on disk: its signature by one of them, its issuer, its audience and its
  time; a token that fails is refused, never taken as nobody. A name a visitor
  gives is marked unverified to the team until the operator's webhook vouches
  for it, which is asked at a public address only, signed, with 5 seconds to
  answer.
- **Writes.** A visitor's posts go through the ordinary send path, with its rate
  limits, idempotency and checks, marked as the widget's so the writer holds them
  to the visitor's chat (§3).

## 7. Tests

- `tests/test/widget.c`: the allowed sites, frames and their 4,000-character
  limit, tokens, a poll's `after`, the routes, an email address, the hours and
  the next opening through a clock change, and the name of a chat's channel; a
  site's token taken, and refused when expired, from another issuer, for another
  audience or signed by another key; the visitor a subject is; a name given, what
  the webhook is sent and what it may answer.
- `tests/test/webhooks_out.c`: the webhook asked, signed, with its 5 seconds;
  its yes, its no, a failure and nobody there; a private address not asked.
- `tests/test/netloop.c`: off answering 404; a site not allowed refused; a
  session made and resumed, a wrong token refused; a first message opening a
  thread in the channel that mentions the answering group, whose members follow
  it; a held poll answered by a member's reply, and another visitor's held poll
  answered empty; the writer refusing a visitor's post anywhere but its thread;
  the WebSocket's sign-in, history, live replies and messages, and a new
  visitor's chat begun over it; each limit's 429. And with a channel for each
  chat: who is in it, what the visitor is and is not sent, its archiving, an
  address kept and said, nobody there and the hours, and a chat idle too long.
  And who a visitor is: the site's token naming it and resuming it in another
  browser, bad tokens refused, a name given marked until the webhook vouches, its
  no and no answer leaving the mark, the name as the team sees it, and a named
  visitor kept past an idle chat.
- `tests/test/dbwriter.c`: idle chats that are threads ended, at the limit's edge.
- `tests/test/ioloop.c`: the WebSocket's upgrade refused from a site not
  allowed, text messages both ways, and a binary frame ending it.
- `tests/nightly/web.c`: the chat itself, in a browser, on a site whose own
  styles would undo it: opened by the keyboard, written in, answered, found
  again on the next page, held to its limit, over a WebSocket and by polling,
  and through the daemon going away and coming back; and told when somebody
  will be there, with an address left.

## 8. What a site embeds

A site in `OPENCHIME_WIDGET_ORIGINS` includes one line, with the workspace's address:

```html
<script src="https://chat.example.com/widget/v1/widget.js" async
        data-workspace="Acme" data-color="#0b6e4f"></script>
```

| Attribute | Is |
|---|---|
| `data-workspace` | Optional: the name at the top of the chat and in its bubble's label. |
| `data-color` | Optional: the bubble, the Send button and the visitor's messages, as `#rrggbb` or `#rgb`. The text on it is black or white, whichever reads more easily, which is never under 4.5 to 1. |

The script is the bubble and no more, in plain JavaScript. Pressed, it loads the
panel from the same daemon: React with Cloudscape, the one part of OpenChime
that is (ARCH-144). Both are drawn in a shadow root, so neither the site's
styles nor the chat's reach the other. A site with a Content-Security-Policy
allows the workspace's address in `script-src`, `style-src` and `connect-src`
(there as `https:` and `wss:` both), and needs no `unsafe-inline` for it.

| File, under `/widget/v1/` | Holds | Cached |
|---|---|---|
| `widget.js` | The bubble: at most 6,000 bytes gzipped | Asked for at each use, and answered `304` until the daemon changes |
| `panel.<hash>.js`, `panel.<hash>.css` | The panel: at most 150,000 bytes gzipped together | For good; the name is of what it holds |
| `licenses.txt` | The notices of the packages in them | As `widget.js` |

They are served while `OPENCHIME_WIDGET` is on, to anyone: they are public, and
do nothing on a site that is not allowed. The source is
`libs/openchimed/data/widget/`; `tools/build/widget.sh` bundles it, and stops
the build when either is over its size.

**The visitor.** The session's token is kept in the page's `localStorage`, under
the daemon's address, so the chat is there on the site's next page. A visitor is
made by the first message: one who opens the chat and writes nothing is nobody
to the daemon.

**The connection.** The WebSocket first; where it cannot be had, polling. A lost
connection is taken up again at once, and when neither answers the chat says it
was lost: it tries again when the visitor asks, sends or comes back to the page,
or the browser is online again. Nothing waits on a clock. A message is shown as
being sent until it is in the chat, and one that did not arrive says so and can
be sent again.

**Accessibility.** The bubble says what it is, whether the chat is open and
whether there is a new reply. The panel is a dialog whose messages are a live
log; it opens with the keyboard in the message box, Enter sends and Shift+Enter
starts a line, and Escape closes it, back to the bubble.
