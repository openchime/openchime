# Outgoing webhooks

An owner or admin points the workspace at an HTTPS address, names the events it
is sent and the channels they come from, and the daemon POSTs each event there,
signed. It is the simple form of the event delivery that installed apps will use
([APPS.md](./APPS.md) §5): the same catalog, the same envelope, the
same signature, with no install, no bot and no commands. It delivers REQ-173
under ARCH-131.

## 1. Managing webhooks

Owners and admins alone create, list, turn on and off, and delete webhooks, in
**Admin > Webhooks** or over the wire ([PROTOCOL.md](./PROTOCOL.md) §5.15a). Each change is an
entry in the admin family of the audit log: `webhook.outgoing.create`,
`.enable`, `.disable` and `.delete`. A workspace has at most 32, as many as the
list shows, so every one can be seen, turned off and deleted; another is refused
with 3154 until one is deleted.

A webhook is:

- **an address**, any `https://` URL with a host. There is no address check
  beyond the scheme: where the events go is the owner's or admin's choice.
  Plain `http://`, or no host, is refused with 3085.
- **its events**, one or more of the catalog in §2. Any other name is refused
  with 3086.
- **its channels**, up to 32 named channels, public or private. A DM or group DM
  is refused with 1003 (`FORBIDDEN`); a channel that is none with the unknown
  channel code. A webhook naming no channel is sent only the events of no
  channel: `user_change`, `team_join`, `channel_created` and `emoji_changed`.

**The endpoint check.** Before a webhook is saved, the daemon sends its address
`{"type":"url_verification","challenge":"<random>"}`, signed as any event is
(§4). The address must answer 2xx with the challenge, as the body or as the
`challenge` of a JSON object, within three seconds; otherwise nothing is saved
and the creation is refused with 3087. The check runs on the delivery worker
(§5), never on the net loop.

**The signing secret** is 20 random bytes, shown and used as its 40 lowercase
hex digits. It is returned once, in `OUTGOING_WEBHOOK_SECRET` to the connection
that made the webhook, and never listed. The daemon keeps it **sealed under the
factor key** (AES-256-GCM, `ocd_factor_seal` in `libs/openchimed/src/ocd/totp.h`, the webhook's
id its associated data, so a sealed secret moved to another row does not open):
a secret that keys an HMAC has to be opened to sign, so it cannot be kept as a
hash. Only the delivery worker opens it. A daemon with no factor key starts no
worker, and refuses creations.

## 2. What a webhook receives

| Event | When |
|---|---|
| `message` | A message is posted in one of its channels, or a reply. Subtypes: `message_changed` (edited), `message_deleted`, `bot_message` (an agent's or a bot's), `me_message` (an action, `/me`), `thread_broadcast` (a reply sent to the channel too), `file_share` (a message sharing files: `files`, `upload`), and the messages Slack posts for a channel's changes: `channel_join` and `channel_leave` (`user`), `channel_topic` (`topic`), `channel_purpose` (`purpose`, the channel's description), `channel_name` (`old_name`, `name`) and `pinned_item` (`item_type`, `item`). |
| `reaction_added`, `reaction_removed` | A reaction on a message in one of its channels. |
| `member_joined_channel`, `member_left_channel` | Someone joins or leaves one of its channels. |
| `channel_rename`, `channel_archive`, `channel_unarchive` | One of its channels changes. |
| `user_change` | A person's profile changes, whatever the webhook's channels. |
| `team_join` | Someone joins the workspace, however their account was made, whatever the webhook's channels. The user object is `user_change`'s. |
| `channel_created` | A public channel is made, whatever the webhook's channels: `channel` with `id`, `is_channel`, `name`, `name_normalized`, `created`, `creator`. A private channel's making is no event. |
| `pin_added`, `pin_removed` | A message is pinned or unpinned in one of its channels: `user`, `channel_id`, `item` (`type` `message`, `created`, `created_by`, `channel`, the `message`); `pin_removed` adds `has_pins`. A message already pinned, or not pinned, is no event. |
| `emoji_changed` | A custom emoji, whatever the webhook's channels: `subtype` `add` (`name`, `value` its image), `rename` (`old_name`, `new_name`, `value`) or `remove` (`names`, the emoji's and the old names it kept). `value` is the image's address under the workspace's (`OPENCHIME_EMAIL_LINKS`) when that is set, else its path, `/api/file/F<id>`. |
| `file_shared` | A file is shared in one of its channels, by the message that carries it: `file_id`, `user_id`, `channel_id`, `file` (`id`), `event_ts`. |
| `subteam_created`, `subteam_updated` | A user group is made, or changed, disabled or enabled again, whatever the webhook's channels: `subteam`, Slack's object (`id`, `team_id`, `is_usergroup`, `name`, `description`, `handle`, `date_create`, `date_update`, `date_delete`, `created_by`, `users`, `user_count`). |
| `subteam_members_changed` | People are added to or taken from a user group, whatever the webhook's channels, one event for each change: `subteam_id`, `team_id`, `date_update`, `added_users`, `added_users_count`, `removed_users`, `removed_users_count`. |

Only named channels' events are sent, never a DM's or a group DM's. A message
that is a call's event, and the workspace's own notices, are not messages here.
A reaction already there, or already gone, is no event.

## 3. The envelope

The writer builds each event and queues it for each webhook that receives it,
**in the same transaction as the event**, so an event that is written is sent
and one rolled back is not. The body is the convention's envelope:

```json
{
  "type": "event_callback",
  "team_id": "T5f3a9c",
  "api_app_id": "W3",
  "event_id": "Ev8d2e61a07b4c9f13e2a0",
  "event_time": 1730295731,
  "authorizations": [],
  "event": {"type": "message", "channel": "C7", "channel_type": "channel",
            "user": "U42", "text": "ship it, <@U57>", "ts": "1730295731.090211", "event_ts": "1730295731.090211"}
}
```

- `team_id` is `T` and the workspace's audience id without its `ws_`; `T0` when
  the workspace is not enrolled.
- `api_app_id` is `W` and the webhook's id: a webhook is no app, and the letter
  says so.
- `event_id` is `Ev` and 20 random hex digits, unique per delivery and the same
  on every retry, so a receiver can drop a duplicate.
- `event_time` is Unix seconds when the event was written.
- `authorizations` is empty: no bot is installed.
- Ids are `U42` for a person, agent or bot, and `C7` for a channel. A
  message's `ts` is the Unix second it was posted, a dot, and its id
  zero-padded to at least six digits (`1730295731.090211`), so a receiver that
  reads it as a time gets the right second and the part after the dot names
  the message; a reply carries `thread_ts`, its thread's first message's `ts`.
- `channel_type` is `channel` for a public channel and `group` for a private
  one (`C` and `G` in the membership events).
- Text gives every mention of a person as `<@U42>`, whichever form its author
  typed; `@here`, `@channel` and `@everyone` become `<!here>`, `<!channel>` and
  `<!everyone>`. A name that names no member of the channel is left as written.

The other events, in the order of §2:

```json
{"type":"message","subtype":"message_changed","hidden":true,"channel":"C7","channel_type":"channel",
 "message":{"type":"message","user":"U42","text":"ship it now","ts":"1730295731.090211",
            "edited":{"user":"U42","ts":"1730295731.090211"}},"ts":"1730295731.090211","event_ts":"1730295731.090211"}
{"type":"message","subtype":"message_deleted","hidden":true,"channel":"C7","channel_type":"channel",
 "deleted_ts":"1730295731.090211","ts":"1730295731.090211","event_ts":"1730295731.090211","user":"U42"}
{"type":"reaction_added","user":"U57","reaction":"thumbsup","item_user":"U42",
 "item":{"type":"message","channel":"C7","ts":"1730295731.090211"},"event_ts":"1730295731.090211"}
{"type":"member_joined_channel","user":"U57","channel":"C7","channel_type":"C"}
{"type":"channel_rename","channel":{"id":"C7","name":"launch","created":1730000000}}
{"type":"channel_archive","channel":"C7","user":"U42"}
{"type":"user_change","user":{"id":"U57","name":"ada","real_name":"Ada Lovelace","tz":"Europe/London",
 "is_bot":false,"profile":{"display_name":"ada","real_name":"Ada Lovelace","title":"Analyst",
 "pronouns":"she/her"}},"event_ts":"1730295731000"}
```

## 4. Signing

Every request is a POST of the envelope as `application/json`, with:

- `X-Slack-Request-Timestamp`: Unix seconds when it was sent;
- `X-Slack-Signature`: `v0=` and the hex HMAC-SHA-256, keyed by the secret's
  40 hex digits, of `v0:{timestamp}:{raw body}`.

A receiver computes the same and compares in constant time, and rejects a
timestamp more than five minutes from its own clock. These are the names and
the scheme Bolt's request verification reads ([plans/BOLT.md](../plans/BOLT.md)
§1.3), so a Bolt app verifies a webhook's requests unchanged.

**Verifying one by hand.** With the secret
`8f742231b10e8888abcd99yyyzzz85a5`, a request timestamped `1531420618` whose
body is the convention's published example
(`token=xyzz0WbapA4vBCDEFasx0q6G&team_id=T1DC2JH3J&...`, quoted whole in
`tests/test/webhooks_out.c`) is signed
`v0=a2114d57b48eac39b9ad189dd8316235a7b4a8d21a10bd27519666489c69b503`. In a
shell, for a body saved in `body.json`:

```sh
printf 'v0:%s:%s' "$TS" "$(cat body.json)" |
  openssl dgst -sha256 -hmac "$SECRET" | sed 's/^.*= /v0=/'
```

## 5. Delivery

The queue is the `webhook_deliveries` table ([SCHEMA.md](./SCHEMA.md) §3ce), so a restart
loses nothing. The net loop asks the writer for the deliveries due once a second
while the worker has room (`OUTWH_TAKE`, at most 16 at once), each then held
for a minute so the next take does not hand it out again; one never answered,
the daemon having stopped, is taken again when its hold ends. It hands them to
the delivery worker (`libs/openchimed/src/ocd/webhooks_out.c`), a thread of its own, which opens
the secret, signs and POSTs, and gives back how it went; the net loop writes
that back (`OUTWH_DONE`). Neither the delivery nor the check ever runs on the
net loop.

- **Done** when the address answers 2xx within three seconds.
- **Retried** otherwise, on Slack's schedule: after one second, then a minute
  later, then five minutes after that, then hourly, until 24 hours after the
  first attempt; a retry that would fall later is not made, and the delivery is
  dropped. Each retry carries `X-Slack-Retry-Num` (the attempts before it) and
  `X-Slack-Retry-Reason`: `http_timeout` when no answer came in time,
  `http_error` for an answer other than 2xx, `connection_failed` when no
  connection was made. The schedule is one table (`RETRY_AFTER_MS`, read by
  `ocd_dbw_owh_retry_at`), which an app's deliveries share; each delivery keeps
  when it was first tried (`first_at_ms`).
- **Not retried** when the address answers other than 2xx with
  `X-Slack-No-Retry: 1`: the delivery is dropped at once.
- **Turned off after a day of failing.** A webhook's first failure since its
  last success is noted (`failing_since_ms`); a failure a day or more after it
  turns the webhook off, with the reason kept and shown in Admin, tells every
  owner and admin in their workspace DM, and is audited as
  `webhook.outgoing.disable` with no actor. Turned on again, it starts afresh,
  and the deliveries still queued for it go out.
- A webhook turned off is sent nothing, and nothing is queued for it; one
  deleted takes its channels and its queued deliveries with it.

## 6. Where it lives

| Part | Where |
|---|---|
| Frames | `libs/ocwire/src/ocw/protocol.h` (`OCW_MSG_*_OUTGOING_WEBHOOK*`, 0x0154–0x0159), [PROTOCOL.md](./PROTOCOL.md) §5.15a |
| Tables | migrations 0092 and 0135, [SCHEMA.md](./SCHEMA.md) §3ce |
| Management, the envelope, the queue | `libs/openchimed/src/ocd/dbwriter.webhooks.c`, the `owh_*` functions |
| The delivery worker and the check | `libs/openchimed/src/ocd/webhooks_out.c` |
| Glue | `libs/openchimed/src/ocd/netloop.webhooks.c` (`owh_tick`), `libs/openchimed/src/ocd/main.c` |
| Admin > Webhooks | `libs/ocgui/src/ocg/admin.c`; the client core's `oc_client_*_outgoing_webhook*` |
| Tests | `tests/test/dbwriter.c` (`test_outgoing_webhooks`), `tests/test/webhooks_out.c`, `tests/test/protocol.c`, `tests/test/migrate.c` |
