# The OpenChime Pulse API

The OpenChime Pulse API, "the Pulse API" from here on, is the documented HTTP
API at `/api/<method>` through which scripts, integrations and apps read,
search and post in a workspace (REQ-176, REQ-350–354). It is served in the
method form of the common chat-platform convention, so a client written for
that convention, an app written with Bolt or one of its SDKs included, works
pointed at the workspace ([plans/BOLT.md](../plans/BOLT.md) §1.1, §6). Why it
exists beside the MCP surface, and what was rejected, is ARCH-123; the ids, the
`ts` and the scope catalog are ARCH-131.

The Pulse API is on when `OPENCHIME_API` is on (the default). Off, `/api/` is no
route and answers 404.

Each release publishes a machine-readable description of it, `openapi.json`
and `asyncapi.json` (§12).

## 1. Requests

```
POST https://<workspace>/api/<method>
Authorization: Bearer ocpt_...
Content-Type: application/x-www-form-urlencoded   (or application/json)
```

- A method is called with `POST`, its arguments a form or a JSON object, or
  with `GET` and its arguments in the query string. Arguments in the query and
  the body are read together; where both name one, the query's is used.
- A JSON body's values may be strings, numbers or booleans; a nested object or
  array is passed as its JSON text, as the convention does for `blocks`.
- The body is at most 128 KiB.
- The port is the daemon's own 443, beside the wire, by ALPN (ARCH-54), with
  the daemon's one certificate. There is no other listener.
- Files are the exception to both: an upload's bytes are sent to the address
  `files.getUploadURLExternal` gives, and a file is fetched from
  `/api/file/F<id>` (§9).

## 2. Authentication

Every call carries an **agent token** (`ocpt_…`), minted for an agent by an
owner or admin ([MCP.md](./MCP.md) §3.1, §10), in the `Authorization` header and
nowhere else. The same token opens the MCP endpoint and the API.

- A missing, unknown or revoked token answers `{"ok":false,"error":"invalid_auth"}`,
  the same for each, so the API does not say which tokens once existed. Each
  counts as a failed sign-in from its source, as at `/mcp`; past 20 a minute
  the source is answered 429 `ratelimited` with `Retry-After: 60`.
- A person's session token, and the token a person's AI client holds
  ([AUTH.md](./AUTH.md) §8.13), do not open the API.
- The token is looked up on every call: a revocation, or the agent's removal
  from a channel, takes effect on the next call. Nothing is cached across calls.
- An app's **bot token** opens the API too, as the app's bot, within the
  scopes its install was approved for ([APPS.md](./APPS.md) §2, §4). An app's
  **app-level token** opens only `apps.connections.open`; anything else
  answers `not_allowed_token_type`, as an agent's token does for the
  bot-only methods (§8.7).
- An app's **user token** (`ocpu_…`) acts as the person who approved it
  ([APPS.md](./APPS.md) §4), with that person's permissions narrowed to the
  scopes they granted. It calls `auth.test`, `users.profile.get`,
  `auth.revoke` and the methods of §8.8, and nothing else: any other answers
  `not_allowed_token_type`. A bot's token on the methods of §8.8 answers
  `not_allowed_token_type` too, as the convention's does; an agent's token
  calls them as the agent's own account. A user token stops when it is
  revoked (`auth.revoke`, or by its person in Preferences), when its app is
  uninstalled and when its person is deactivated.

## 3. What an agent reaches

An agent's access is **its token's scopes, narrowed by its channel
memberships** (ARCH-120):

- It reads, searches and posts only in channels it is a member of. A channel it
  is not in answers as one that does not exist, `channel_not_found`.
- It is not in DMs (REQ-321), and an encrypted conversation is never listed,
  read or posted to, even one it were in (REQ-314).
- Every write runs the job a client's frame runs, with the checks a client's
  frame gets: membership, archived channels, roles and channel managers, the
  demo limits, the content check where one is set (REQ-190), and the sends
  limit for posts. What the wire refuses an agent the API refuses too: only a
  person invites to a channel, so `conversations.invite` answers
  `permission_denied`; bookmarks need a moderator or the channel's manager; user
  groups need an admin.

## 4. Answers

Every answer is `200` with a JSON object whose `ok` says whether the call did
what it asked; a refused call says why in `error`, one of the codes in §8:

```json
{"ok":true,"channel":"C41","ts":"1730295731.090211","message":{...}}
{"ok":false,"error":"channel_not_found"}
```

A call over its budget is the one exception: `429` with `Retry-After` (§6).

**Ids** are strings of a kind letter and the numeric id: `U42` a person or
agent, `C7` a channel, `S3` a user group, `Bk5` a bookmark, `Q9` a scheduled
message. `T1` is the workspace.

**A message's `ts`** is the Unix second it was posted, a dot, and its id
zero-padded to at least six digits: `1730295731.090211` (ARCH-131). An app that
reads a `ts` as a time gets the right second; one that passes it back names
that message. A `ts` given as a bound (`oldest`, `latest`) that names no message
is read as a time. The webhook envelope carries the same `ts`
([WEBHOOKS.md](./WEBHOOKS.md)).

**A message** is
`{"type":"message","user":"U42","text":"…","ts":"…","thread_ts":"…","reply_count":n,"reactions":[…],"edited":{…}}`,
`thread_ts` and the rest only where they apply; text names people and channels
as `<@U42>` and `<#C7>`.

## 5. Paging

A list that can be long takes `limit` and `cursor`, and answers
`"response_metadata":{"next_cursor":"…"}`, empty at the end. A cursor is opaque
and names the last row given, not an offset, so a message posted or deleted
between two pages cannot make one repeat or vanish. `limit` 0 or absent is the
method's default, and above its maximum is its maximum; one that is not a
number is `invalid_limit`, a cursor that does not read is `invalid_cursor`.

| Method | Default | Maximum |
|---|---|---|
| `conversations.history`, `.replies`, `.list`, `.members`, `users.conversations`, `reactions.list` | 100 | 1000 |
| `users.list` | 200 | 1000 |
| `search.messages` (`count` or `limit`) | 20 | 50 |

`files.list` pages as the convention's does, by `count` (default 100, at most
1000) and `page` (from 1), and answers `paging{count,total,page,pages}`.

## 6. Limits

Each token has three budgets, refilled continuously:

| Budget | Setting | Default | Counts |
|---|---|---|---|
| Reads | `OPENCHIME_API_READS_PER_MINUTE` | 600 | every method that reads |
| Searches | `OPENCHIME_API_SEARCHES_PER_MINUTE` | 60 | `search.messages` |
| Posts | `OPENCHIME_API_POSTS_PER_MINUTE` | 60 | every method that changes something |

`chat.postMessage` is also one of the agent's sends, under the limit a person's
client has (REQ-190). `auth.test` and `api.test` cost nothing. Every answer
carries `RateLimit-Limit`, `RateLimit-Remaining` and `RateLimit-Reset` for the
budget the method counts against; over it, the answer is `429`,
`{"ok":false,"error":"ratelimited"}`, with `Retry-After` in seconds.

## 7. Idempotency and audit

`chat.postMessage` takes an `Idempotency-Key` header, up to 255 bytes. The same
key from the same token makes one post: a second call answers the first's
message, and one with other text or another thread is
`idempotency_conflict`. Without a key, each call is its own post.

Every call is one row in the audit family agents' MCP calls are in (ARCH-79):
the action `api.<method>`, the agent, the token's name, the outcome, the
conversation, and the id of what it changed or how many it found, never a
message's text, a query or a token. A refused token is a security row.

## 8. Methods

The scope a method needs is in the table; where two are named, the first is
for public channels and the second for private ones, and the call needs the one
its conversation asks for. A missing scope answers
`{"ok":false,"error":"missing_scope","needed":"…","provided":"…"}`.

Every method may also answer `invalid_auth`, `missing_scope`, `ratelimited`,
`invalid_arguments`, `invalid_form_data`, `invalid_json`, `invalid_post_type`,
`restricted_action` (a write a demo workspace forbids) or `internal_error`; an
unknown method answers `unknown_method`. The errors below are each method's
own.

Every method declares the arguments it reads: each one's form (text, an id of
given kinds, an integer, a boolean, a `ts`, JSON, a list), whether it is
required, and the error the method answers when it is missing or malformed.
They are checked before the method runs, with that error: `chat.postMessage`
without `channel` answers `channel_not_found`, `conversations.history` with
`limit=ten` `invalid_limit`. An empty value counts as missing. What only the
method can judge (whether a channel exists, whether the caller may post there)
it judges itself, after; so a call wrong in two ways, a malformed argument and
a private channel's missing scope say, is answered with the argument's error.

### 8.1 Tests and the workspace

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `auth.test` | — | — | `url`, `team`, `user`, `team_id`, `user_id`, `is_enterprise_install`; for a bot, `bot_id`; for a user token, its person | — |
| `auth.revoke` | a user token's alone | `test` | `revoked`; the token ended, unless `test` | `not_allowed_token_type` for any other token |
| `api.test` | — | any; `error` | `args`, the arguments back | the `error` given |
| `team.info` | `team:read` | — | `team{id,name,domain,icon}` | — |
| `emoji.list` | `emoji:read` | — | `emoji{name:url}` | — |

### 8.2 Conversations

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `conversations.list` | `channels:read` / `groups:read` | `types` (`public_channel`, `private_channel`), `exclude_archived`, `limit`, `cursor` | `channels[]` | `invalid_types` |
| `users.conversations` | `channels:read` / `groups:read` | `user` (the agent's own by default), `types`, `exclude_archived`, `limit`, `cursor` | `channels[]` | `user_not_found`, `channel_not_found` |
| `conversations.info` | `channels:read` / `groups:read` | `channel` | `channel` | `channel_not_found` |
| `conversations.members` | `channels:read` / `groups:read` | `channel`, `limit`, `cursor` | `members[]` | `channel_not_found` |
| `conversations.history` | `channels:history` / `groups:history` | `channel`, `oldest`, `latest`, `inclusive`, `limit`, `cursor` | `messages[]`, newest first, top-level only; `has_more` | `channel_not_found`, `invalid_ts_bound` |
| `conversations.replies` | `channels:history` / `groups:history` | `channel`, `ts`, `oldest`, `latest`, `inclusive`, `limit`, `cursor` | `messages[]`, the parent first | `channel_not_found`, `thread_not_found`, `invalid_ts_bound` |
| `conversations.kick` | `channels:manage` / `groups:write` | `channel`, `user` | — | `not_in_channel`, `cant_kick_self`, `user_not_found` |
| `conversations.invite` | `channels:manage` / `groups:write` | `channel`, `users` | `channel` | `permission_denied` (only a person invites), `already_in_channel`, `cant_invite_self` |
| `conversations.leave` | `channels:manage` / `groups:write` | `channel` | — | `cant_leave_general` |
| `conversations.rename` | `channels:manage` / `groups:write` | `channel`, `name` | `channel` | `invalid_name`, `permission_denied` |
| `conversations.archive` | `channels:manage` / `groups:write` | `channel` | — | `already_archived`, `cant_archive_general`, `permission_denied` |
| `conversations.unarchive` | `channels:manage` / `groups:write` | `channel` | — | `not_archived`, `permission_denied` |
| `conversations.setTopic` | `channels:manage` / `groups:write` | `channel`, `topic` | `channel` | `is_archived` |
| `conversations.setPurpose` | `channels:manage` / `groups:write` | `channel`, `purpose` | `channel` | `is_archived` |
| `conversations.mark` | `channels:manage` / `groups:write` | `channel`, `ts` | — | `message_not_found` |

### 8.3 Messages

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `chat.postMessage` | `chat:write` | `channel`, `text`, `blocks` (a bot's, [APPS.md](./APPS.md) §7.1), `thread_ts`, `reply_broadcast`; `Idempotency-Key` | `channel`, `ts`, `message` | `invalid_blocks` (naming the block at fault), `no_text`, `msg_too_long`, `is_archived`, `thread_not_found`, `idempotency_conflict`, `content_blocked` (with `reason`), `content_check_unavailable` |
| `chat.update` | `chat:write` | `channel`, `ts`, `text` | `channel`, `ts`, `text` | `message_not_found`, `cant_update_message`, `no_text`, `msg_too_long`, `content_blocked` |
| `chat.delete` | `chat:write` | `channel`, `ts` | `channel`, `ts` | `message_not_found`, `cant_delete_message` |
| `chat.scheduleMessage` | `chat:write` | `channel`, `text`, `post_at` (Unix seconds), `thread_ts` | `channel`, `scheduled_message_id`, `post_at`, `message` | `time_in_past`, `invalid_time`, `no_text`, `msg_too_long`, `content_blocked` |
| `chat.deleteScheduledMessage` | `chat:write` | `channel`, `scheduled_message_id` | — | `invalid_scheduled_message_id` |
| `chat.scheduledMessages.list` | `chat:write` | `channel` | `scheduled_messages[]`, the agent's own | — |
| `chat.getPermalink` | — | `channel`, `message_ts` | `channel`, `permalink` | `message_not_found` |
| `search.messages` | `channels:history` / `groups:history` | `query`, `count`, `sort` (`score`, `timestamp`), `sort_dir`, `cursor` | `messages{total,matches[],pagination}`; each match a message with `channel{id,name,is_private}` and `permalink` | `no_query`, `invalid_sort`, `invalid_sort_dir` |

A message read back (`conversations.history`, `.replies`, `reactions.get`,
`chat.postMessage`'s `message`) carries its `blocks`, `team` (the workspace's
`T` id) and, when an app's bot wrote it, `bot_id`, `app_id` and `bot_profile`,
with `username` and `icons` when it posted under another name and icon
([APPS.md](./APPS.md) §7.3).

`search.messages` reads the query as the clients' search box does: words and
phrases, `from:@name`, `in:#channel`, `has:link`, `has:file`, `has:image`,
`has:video`, `has:reaction`, `has:pin`, `is:thread`, `before:`, `after:` and `on:` with a date. It looks only in the
agent's channels, thread replies included; a `from:` or `in:` that names
nothing finds nothing.

### 8.4 People and groups

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `users.info` | `users:read` | `user` | `user` | `user_not_found`, `channel_not_found` |
| `users.list` | `users:read` | `limit`, `cursor` | `members[]` | — |
| `users.getPresence` | `users:read` | `user` (the agent by default) | `presence` (`active` or `away`), `online` | `user_not_found`, `channel_not_found` |
| `users.lookupByEmail` | `users:read.email` | `email` | `user` | `users_not_found` |
| `users.profile.get` | `users.profile:read` | `user` | `profile` | `user_not_found`, `channel_not_found` |
| `dnd.info` | `dnd:read` | `user` | `dnd_enabled`, `next_dnd_start_ts`, `next_dnd_end_ts`, `snooze_enabled` | `user_not_found`, `channel_not_found` |
| `dnd.teamInfo` | `dnd:read` | `users` | `users{U…:{dnd_enabled,…}}` | — |
| `usergroups.list` | `usergroups:read` | `include_users`, `include_disabled` | `usergroups[]` | — |
| `usergroups.users.list` | `usergroups:read` | `usergroup` | `users[]` | `no_such_subteam` |
| `usergroups.create` | `usergroups:write` | `name`, `handle`, `description` | `usergroup` | `invalid_name`, `permission_denied` |
| `usergroups.update` | `usergroups:write` | `usergroup`, `name`, `handle`, `description` | `usergroup` | `no_such_subteam`, `permission_denied` |
| `usergroups.disable` | `usergroups:write` | `usergroup` | `usergroup` | `no_such_subteam`, `permission_denied` |
| `usergroups.enable` | `usergroups:write` | `usergroup` | `usergroup` | `no_such_subteam`, `permission_denied` |
| `usergroups.users.update` | `usergroups:write` | `usergroup`, `users` (comma-separated) | `usergroup` | `no_such_subteam`, `no_user`, `too_many_users` |

A disabled group is kept with its members, is not offered to the clients, and a
mention of its handle reaches nobody until it is enabled again.

### 8.5 Reactions, pins and bookmarks

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `reactions.add` | `reactions:write` | `channel`, `timestamp`, `name` | — | `message_not_found`, `already_reacted` |
| `reactions.remove` | `reactions:write` | `channel`, `timestamp`, `name` | — | `message_not_found`, `no_reaction` |
| `reactions.get` | `reactions:read` | `channel`, `timestamp` | `message` with its `reactions[]` | `message_not_found` |
| `reactions.list` | `reactions:read` | `user`, `limit`, `cursor` | `items[]` | — |
| `pins.add` | `pins:write` | `channel`, `timestamp` | — | `message_not_found`, `already_pinned` |
| `pins.remove` | `pins:write` | `channel`, `timestamp` | — | `no_pin` |
| `pins.list` | `pins:read` | `channel` | `items[]` | — |
| `bookmarks.add` | `bookmarks:write` | `channel_id`, `title`, `type` (`link`), `link` | `bookmark` | `invalid_title`, `invalid_link`, `invalid_type`, `permission_denied` |
| `bookmarks.edit` | `bookmarks:write` | `channel_id`, `bookmark_id`, `title`, `link` | `bookmark` | `invalid_bookmark_id`, `not_found`, `permission_denied` |
| `bookmarks.remove` | `bookmarks:write` | `channel_id`, `bookmark_id` | — | `invalid_bookmark_id`, `not_found`, `permission_denied` |
| `bookmarks.list` | `bookmarks:read` | `channel_id` | `bookmarks[]` | — |

### 8.6 Files

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `files.getUploadURLExternal` | `files:write` | `filename`, `length` (bytes), `alt_txt` (an image's description) | `upload_url`, `file_id` | `file_too_large`, `storage_full` |
| `files.completeUploadExternal` | `files:write` | `files` (a JSON array of `{"id":"F…"}`), `channel_id` (or `channels`, one id), `initial_comment`, `thread_ts` | `files[]` | `file_not_found`, `channel_not_found`, `is_archived`, `thread_not_found`, `msg_too_long`, `content_blocked` |
| `files.info` | `files:read` | `file` | `file` | `file_not_found` |
| `files.list` | `files:read` | `channel`, `user`, `ts_from`, `ts_to` (Unix seconds), `types` (`all` or `images`), `count`, `page` | `files[]`, `paging` | `invalid_types` |
| `files.delete` | `files:write` | `file` | — | `file_not_found`, `cant_delete_file` |

A file is `{"id":"F12","name","title","mimetype","size","created","user","url_private","url_private_download","channels":[…],"is_public"}`.

### 8.7 Bots

These answer only an app's bot token ([APPS.md](./APPS.md)); an agent's
token gets `not_allowed_token_type`. A bot reaches the conversations it is a
member of, and those these methods put it in.

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `conversations.open` | `im:write`; `mpim:write` for more than one person | `users` (one or more `U` ids) | `channel{id}`, the same DM or group DM each time | `no_user`, `user_not_found` |
| `conversations.close` | `im:write` / `mpim:write` | `channel` | — | `channel_not_found`, `method_not_supported_for_channel_type` |
| `conversations.join` | `channels:join` | `channel` (public) | `channel` | `channel_not_found`, `is_private`, `is_archived` |
| `conversations.create` | `channels:manage` | `name`, `is_private` | `channel` | `invalid_name_required`, `invalid_name_maxlength`, `invalid_name_specials`, `name_taken` |
| `chat.postMessage` to a public channel it is not in | `chat:write.public` | as §8.3 | as §8.3 | as §8.3 |
| `chat.postMessage` to a person's `U` id | `chat:write` and `im:write` | as §8.3; the DM is opened | as §8.3 | as §8.3 |
| `chat.postMessage`, `chat.postEphemeral` under another name and icon | `chat:write.customize` | `username`, `icon_emoji` (`:name:`), `icon_url` (https); the emoji wins; a value that is not one is dropped | as each; read back with `subtype` `bot_message`, `username` and `icons` ([APPS.md](./APPS.md) §7.3) | none of its own |
| `chat.postEphemeral` | `chat:write` | `channel`, `user`, `text`, `blocks`, `thread_ts` | `message_ts`; shown to that person alone, never stored | `user_not_in_channel`, `no_text`, `msg_too_long` |
| `chat.meMessage` | `chat:write` | `channel`, `text` | `channel`, `ts`; posted as an action, read back with subtype `me_message` | `channel_not_found`, `no_text`, `msg_too_long`, `is_archived`, `content_blocked` |
| `bots.info` | `users:read` | `bot` (a `B` id; the caller's own by default) | `bot{id,deleted,name,updated,app_id,user_id,icons}` | `bot_not_found` |
| `conversations.list`, `users.conversations` with `types` `im`, `mpim` | `im:read` / `mpim:read` | as §8.2 | the DMs and group DMs it is part of, each with `is_im` or `is_mpim` (and a DM's `user`) | as §8.2 |
| `conversations.info`, `.members` of a DM or group DM | `im:read` / `mpim:read` | as §8.2 | as §8.2 | as §8.2 |
| `conversations.history`, `.replies` of a DM or group DM | `im:history` / `mpim:history` | as §8.2 | as §8.2 | as §8.2 |
| `views.open` | — | `trigger_id`, `view` | `view{id,hash,…}` | `invalid_trigger_id`, `expired_trigger_id`, `exchanged_trigger_id`, `invalid_blocks` |
| `views.push` | — | `trigger_id`, `view` | `view` | `invalid_trigger_id`, `expired_trigger_id`, `exchanged_trigger_id`, `push_limit_reached` |
| `views.update` | — | `view_id` or `external_id`, `hash`, `view` | `view` | `not_found`, `hash_conflict`, `invalid_blocks` |
| `views.publish` | — | `user_id`, `view` (`home`), `hash` | `view` | `hash_conflict`, `invalid_blocks` |
| `apps.connections.open` | the app-level token | — | `url`, single use, 30 seconds | `not_allowed_token_type` |
| `oauth.v2.access` | none: the client's own credentials, `client_id` and `client_secret` in HTTP Basic or the form | `code` and `client_secret` or `code_verifier` (both when the code was issued with a challenge), `redirect_uri` (optional), or `grant_type=refresh_token` and `refresh_token` | [APPS.md](./APPS.md) §9.2; `scope` comma-separated, `app_id` `A<install id>` | `invalid_client_id`, `bad_client_secret`, `invalid_arguments`, `invalid_code`, `code_expired`, `invalid_code_verifier`, `bad_redirect_uri`, `invalid_refresh_token` |

### 8.8 A person's own

These act for a person: called with an app's user token, as its person; with
an agent's token, as the agent. A bot's token answers `not_allowed_token_type`.
Each runs the job the person's client runs for the same act, so it makes the
same checks and its change reaches their clients the same way.

| Method | Scope | Arguments | Answers | Errors |
|---|---|---|---|---|
| `reminders.add` | `reminders:write` | `text`, `time` (Unix seconds, or seconds from now up to a day), `user` (another person to remind; the caller by default), `recurrence` (`daily`, `weekdays`, `weekly`, `monthly`, or the convention's `{"frequency":…}` object) | `reminder{id,creator,user,text,recurring,recurrence,time,complete_ts}` | `no_text`, `cannot_parse`, `time_in_past`, `user_not_found`, `invalid_arguments` (a recurrence not one of those, or the reminder refused) |
| `reminders.info` | `reminders:read` | `reminder` (`Rm…`) | `reminder` | `not_found` |
| `reminders.list` | `reminders:read` | — | `reminders[]`, those the caller set | — |
| `reminders.complete` | `reminders:write` | `reminder` | — ; it does not come | `not_found`, `cant_complete_recurring` |
| `reminders.delete` | `reminders:write` | `reminder` | — | `not_found` |
| `todos.add` | `todos:write` | `text`, `due` (Unix seconds) | `todo{id,text,due,done,date_done,created}` | `no_text`, `msg_too_long`, `too_many_todos` |
| `todos.list` | `todos:read` | `include_done` (those done in the last 30 days too) | `todos[]` | — |
| `todos.edit` | `todos:write` | `todo` (`Td…`), `text`, `due` (0 for none) | `todo` | `not_found`, `msg_too_long` |
| `todos.complete` | `todos:write` | `todo`, `done` (`true` by default; `false` undoes it) | `todo` | `not_found` |
| `todos.delete` | `todos:write` | `todo` | — | `not_found` |
| `users.setPresence` | `users:write` | `presence`: `auto` or `away` | — ; set on each of the caller's connections, as their client's own choice, and told to everyone | `invalid_presence` |
| `users.profile.set` | `users.profile:write` | `profile` (a JSON object: `real_name`, or `first_name` and `last_name`; `title`, `phone`, `pronouns`, `status_text`, `status_emoji`, `status_expiration`; `fields{"Xf…":{"value":…}}`), or `name` and `value` for one field | `profile`, as it is after | `invalid_profile` |

The `todos.*` methods are OpenChime's own: the convention has no to-do list.
A reminder's time is never read from words: `in 10 minutes` is
`cannot_parse`.

A `views.*` method needs the `commands` scope's trigger, from an interaction
or a command, good once and for three seconds: used again it is
`exchanged_trigger_id`, late `expired_trigger_id`, never made
`invalid_trigger_id`; a `view` is Block Kit ([APPS.md](./APPS.md) §7). An app's
`response_url` takes a JSON POST with no token: `text`, `blocks`,
`response_type`, `replace_original`, `delete_original`, five uses within 30
minutes.

## 9. Files

A file moves in three calls, as the convention's external upload does:

1. **`files.getUploadURLExternal`** names the file and its length. It is held
   to the attachment limits (200 MiB, a demo's smaller one, free storage) before a byte moves, and answers an `upload_url` and a `file_id`.
   The address is good once, for ten minutes, and only while the token that
   asked for it exists. A file's type is taken from its name's extension, as
   the clients declare one.
2. **The bytes** are sent to `upload_url` with `POST`, the raw file as the
   body and its `Content-Length` the length given; no token is needed, the
   address is one. They are streamed to the store as they arrive, through the
   same path a client's upload takes: never gathered in memory, the connection
   not read while a piece is stored, the whole checked by the content check
   where one is set ([DLP.md](./DLP.md)) before it is kept. The answer is plain text:
   `200 OK - <bytes>`; `400` when the body is not the length given; `404`
   when the address is unknown, used or expired; `403` with the content
   check's reason when it blocks the file; `507` when storage is full.
3. **`files.completeUploadExternal`** shares the uploads into a channel the
   agent is in, as one message of the agent's own carrying them, with
   `initial_comment` as its text and in `thread_ts`'s thread if given, posted
   as `chat.postMessage` posts. Without a channel the files stay the agent's,
   unshared. A file never shared is collected as a client's unsent upload is.

**Fetching.** `url_private` is `https://<workspace>/api/file/F<id>`, fetched
with `GET` and the agent's token in the `Authorization` header, under
`files:read` and the reads budget. The answer is the file itself, streamed
from the store, with its type, length and name; a file the agent may not see
is `404` `file_not_found`, one whose bytes are gone `404` `file_deleted`.

**What an agent sees** is the files shared in channels it is in, and its own
uploads not yet shared. **Deleting** is for the uploader alone: a shared
file is removed as a client removes one, by deleting the message it was
shared on (kept to be restored as any deleted file is, REQ-052); one never
shared is let go.

Every upload and every fetch is one audit row, `api.files.upload` or
`api.files.download`, naming the file by its id, never its name or bytes.

## 10. Settings

| Setting | Default | Meaning |
|---|---|---|
| `OPENCHIME_API` | `on` | Whether `/api/` is served. |
| `OPENCHIME_API_READS_PER_MINUTE` | `600` | §6. |
| `OPENCHIME_API_SEARCHES_PER_MINUTE` | `60` | §6. |
| `OPENCHIME_API_POSTS_PER_MINUTE` | `60` | §6. |

Each is described in [CONFIG.md](./CONFIG.md).

## 11. User tokens

An app asks a person to let it act as them with `user_scope` at its
authorize page, `/oauth/v2/authorize` ([APPS.md](./APPS.md) §9.2), naming
scopes its manifest asks of a person (`oauth_config.scopes.user`). The six
such scopes are `reminders:read`, `reminders:write`, `todos:read`,
`todos:write`, `users:write` and `users.profile:write`; a bot is never given
one. For an app installed already, a request with `user_scope` alone is the
person's own to approve, from Preferences, whatever their role; with `scope`
too it is an install, an owner's or admin's.

`oauth.v2.access` then answers the convention's `authed_user`: `id`, `scope`
(comma-separated), `access_token` (`ocpu_…`), `token_type` `"user"`, and,
when the app rotates its tokens, `refresh_token` and `expires_in`. A person
has one token per app: approving again replaces it. It is kept only as its
SHA-256, and each mint and each revocation is audited
(`app.user_token.mint`, `app.user_token.revoke`).

## 12. The description

The Pulse API is described in two documents, for tools that generate
reference pages, clients and checks from them:

- **`openapi.json`** (OpenAPI 3.1): every method of §8 at `/<method>`, its
  arguments for both a form and a JSON body, its scopes, its answer's schema
  and the error's. Each argument carries its form and the errors of §8's
  check as `x-openchime-form`, `x-openchime-id-kinds`,
  `x-openchime-error-missing` and `x-openchime-error-invalid`; each method its
  scopes as `x-openchime-scopes` (in the order of §8's table) and its budget
  (§6) as `x-openchime-rate-limit`. `auth.test`, `api.test` and every `chat.*`,
  `conversations.*` and `users.*` method has its answer described field by
  field; the others' are described only as an object with `ok`, marked
  `x-openchime-undescribed`.
- **`asyncapi.json`** (AsyncAPI 3.0): what a workspace sends an app
  ([APPS.md](./APPS.md) §5): an event in its envelope, with a payload schema
  for each event of the catalog, the request URL check, a slash command, the
  interactions (`block_actions`, `block_suggestion`, `view_submission`,
  `view_closed`), and Socket Mode's envelope, `hello` and `disconnect`.

The schemas are JSON Schema, using only `type`, `properties`, `required`,
`items`, `enum`, `const`, `oneOf`, `$ref`, `additionalProperties` and
annotations (`description` and the like): the subset the daemon's own
validator checks (`libs/octext/src/oct/jsonschema.c`). An object names the
fields it may carry and requires only those it always does; a field it does
not name may appear, and a client must ignore what it does not know.

**Where it comes from.** Both are written from the code that serves the API:
the method table (`libs/openchimed/src/ocd/webapi.c`, which also declares the
arguments) and the schemas beside it (`webapi.schemas.c`), by `build/apispec`
(`tools/gen/apispec.c`, built with `make build/apispec`).
`make dist PART=api-spec` writes them to `build/dist/api/`, numbered as the
release (`PKG_VERSION`), and refuses a document that does not parse, has a
schema using anything outside the subset, or a `$ref` that names nothing.

**Where it is published.** Each release-candidate builds them into the build
it stores, and each release attaches both to its GitHub release, which is
copied to `openchime/openchime`. The newest are always at

    https://github.com/openchime/openchime/releases/latest/download/openapi.json
    https://github.com/openchime/openchime/releases/latest/download/asyncapi.json

and release N's at `releases/download/release-N/openapi.json` and
`asyncapi.json`. The control plane reads them from there to publish the
reference.

**How it is held to the daemon.** The `apispec` suite checks the documents
are well-formed and complete (every method, every event, every scope in the
catalog), then installs an app and calls every method on a workspace of its
own, checking each answer against its method's schema, one refusal of each
against the error's, and that no method reads an argument it does not
declare; a method it has no call for fails it. The `appflow` suite checks
every answer and everything the app is sent against the documents, over HTTP
delivery, Socket Mode and in the workspace ([TESTING.md](./TESTING.md)).

