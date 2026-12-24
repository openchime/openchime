# Apps — the app platform

How an app is defined, signed, installed and trusted; what it may call and
receive; how it shows UI; and how an app that runs inside the workspace is
sandboxed. It answers REQ-172, REQ-173 and REQ-175, and REQ-376 to REQ-381.
The decisions, and what each rejected, are ARCH-130 to ARCH-133. The Pulse API
an app calls is REQ-176 and REQ-350 to REQ-354 ([API.md](./API.md)); the shapes an
app written with Bolt expects are recorded in
[BOLT.md](../plans/BOLT.md), and the suite `appflow` runs one such app over
each delivery.

This is the reference: everything here is built, unless §15 says otherwise.

## Names

| Name | What it is |
|---|---|
| **OpenChime Foundry** | The developer program and its SDK, "Foundry" for short: this documentation, the sample apps, the `foundry` command-line tool, and the framework apps are written with. It serves apps Belfry runs, in JavaScript, Python and WebAssembly, and apps hosted on the developer's own infrastructure, in JavaScript and Python, which reach the workspace through the Pulse API or a WebSocket (Socket Mode, §5.3). The SDK is kept in its own public repository, `openchime/openchime-foundry`. |
| **OpenChime Pulse API** | The HTTP API at `/api/<method>` that apps, scripts and integrations call ([API.md](./API.md)); "the Pulse API" for short. |
| **Belfry** | The runtime that runs apps inside the workspace, in JavaScript, Python or WebAssembly (§10). |

## 1. Who it is for, and the two app types

An **app** is a third party's code acting in a workspace under its own
identity: posting, answering commands and buttons, reacting to what happens,
and showing UI in the clients. A workspace's owners and admins decide which
apps it has and what each may do.

There are two types, defined by the same manifest (§3).

- **An external app** is a manifest plus code on the developer's own server.
  It calls the Pulse API over HTTPS and receives events either as signed HTTPS
  POSTs to the endpoints it declares, or over a connection it opens itself
  (Socket Mode, §5.4). An app written with Bolt runs unchanged, pointed at the
  workspace's address by configuration ([BOLT.md](../plans/BOLT.md) §6).
- **An in-workspace app** is a manifest plus JavaScript, Python, or a
  WebAssembly module compiled from another language, that the daemon runs
  itself (§10). It needs no server of its own. It calls the same Pulse API
  methods and receives the same events and payloads: in JavaScript and Python
  through a Bolt-like listener API (§10.3, §10.6), in WebAssembly through one
  host call (§10.5).

Both see the same methods, the same events and the same payloads, so an app
can move from one type to the other without being rewritten.

Agents ([MCP.md](./MCP.md) §3.1) are not apps, but they share the token store
(§2), the scopes (§4) and the Pulse API.

## 2. The principal

- **A bot is a `users` row of kind `bot`**, made when its app is first
  approved, named after the app. A bot is not a person: it takes no seat in the
  registered-user cap, cannot sign in to a client, and is in a conversation
  only when a member adds it (any member may, while its app is installed) or
  the app joins or opens one with the scopes for it (§4). A bot no install has
  is put nowhere.
- **Its subject** is `bot:<app_key>:<16 hex>`.
- **One hashed token store** (`principal_tokens`, whose `purpose` is `api`,
  `bot` or `app`). A token is shown once, stored only as its SHA-256 and found
  by one indexed probe, as session and webhook tokens are (ARCH-58, ARCH-71).
  Each row carries the scopes granted to it.
- **Each install gets**, each shown once to the owner or admin who approved it:
  - a **bot token**, for the Pulse API (an upload install; an OAuth install gets
    it from `oauth.v2.access`, §9.2);
  - a **signing secret**, 64 hex characters, which signs everything sent to the
    app (§5.3);
  - an **app-level token**, when `delivery` is `socket`, which can do one thing
    only: open a connection (§5.4).
- **Posts are attributed to the app**: its name and icon, with an app mark,
  wherever a person's name would appear, in both clients and in exports.

**Ids.** An id is a kind letter followed by the numeric id: `U` for a person,
bot or agent, `C` for a public or private channel, `D` for a DM or group DM,
`B` for a bot (the same number as its `U`), `A` for an install (`api_app_id`),
`V` for a view, `T` for the workspace (`T` and its audience id's short form, or
`T0` without one). A message's id is its `ts`, a reply's parent its
`thread_ts`. The same forms are used in the Pulse API, in every payload, and
inside `<@ID>` mentions ([MARKDOWN.md](./MARKDOWN.md)).

## 3. The manifest

The manifest is **OpenChime's own schema**, as JSON. It is the **only
definition of an app**: nothing keeps a separate copy that could drift from it.

- **The schema is the master**:
  [app-manifest.schema.json](./app-manifest.schema.json), a JSON Schema
  (2020-12) of every field, limit, scope and event. A rule JSON Schema cannot
  state is in the field's description, after "Also:", or in the schema's own.
  An editor or a build system can check a manifest against it.
- **There may be more than one validator.** Each accepts what the schema
  accepts, refuses what it refuses and names the same field; its wording, and
  how many faults it reports at once, are its own. The daemon's
  (`libs/ocwire/src/ocw/manifest.c`, over the vendored jsmn) checks an upload,
  and a file for `openchimed --check-app` and `--sign-app` (REQ-376), with the
  same plain-language messages in each. It does not read the schema.
- **An unknown field is refused** and named: a manifest that says something the
  platform cannot honour is refused at install rather than silently narrowed.
- **The cases** every validator is held to are
  `tests/test/data/app_manifest_cases.json`: each a `manifest`, whether it is
  `accepted`, and the `field` a refusal names, an unknown one after the object
  holding it (`commands[0].alias`) and `""` for a fault of the whole file.
  `text` stands for a manifest that cannot be written as a JSON object there,
  `padTo` fills it with spaces to that many bytes, and `"schemaCatches": false`
  marks a rule JSON Schema alone does not catch. The suite `manifest` runs them
  against the daemon's; another program copies them by hand.
- **A change to what a manifest may hold** changes the schema, the cases and
  the daemon's validator together.
- **An app in place goes on working.** A manifest being brought in is held to
  the whole schema (`ocw_manifest_check`). One already stored, an install's or
  a waiting upload's, is read by the rules it was taken under
  (`ocw_manifest_parse`): its commas, the host names in its addresses and its
  email's domain are not refused, and meet the schema at the app's next upload.

### 3.1 Fields

| Field | Type | Required | Meaning |
|---|---|---|---|
| `schema` | integer | yes | The manifest schema's version: 1. |
| `id` | string | yes | The app's key: lowercase letters, digits and `-`, 2 to 32 characters. The namespace of its commands (§6). |
| `name` | string | yes | Shown to people, at most 64 characters. |
| `description` | string | yes | One paragraph, shown at install, at most 500 characters. |
| `icon` | string | no | A path inside the package to a square PNG, 512 × 512 at most. |
| `version` | string | yes | `MAJOR.MINOR.PATCH`. |
| `developer` | object | yes | `name`, and `url` or `email`. |
| `type` | string | yes | `external` or `in-workspace`. |
| `scopes` | array of strings | yes | The scopes the app asks for (§4). May be empty. |
| `commands` | array of objects | no | At most 25, each `{name, description, usage_hint, scope}`, `scope` `workspace` or `channel` (§6). |
| `shortcuts` | array of objects | no | At most 10, each `{callback_id, name, description, type}`, `type` `global` or `message`. |
| `events` | array of strings | no | At most 32 event names (§5.1), each needing the scope §4 names for it. |
| `delivery` | string | external: yes | `http` or `socket`. |
| `urls` | object | external, `http`: as needed | `events`, `interactivity`, `commands` (each `https`), and `redirect`, at most 8 OAuth redirect addresses (§9.2). With `socket`, only `redirect`. |
| `token_rotation` | boolean | no | External: an OAuth install's bot tokens rotate (§9.2). |
| `oauth_config` | object | no | External: `{"scopes": {"user": [...]}}`, the scopes the app asks of a person who lets it act as them (§4, §9.2). |
| `entry` | string | in-workspace: yes | The file the runtime loads (§10): JavaScript ending `.js`, Python ending `.py` (one file, §10.6), or a WebAssembly module ending `.wasm`. |
| `outbound_hosts` | array of strings | no | In-workspace: at most 32 hosts it may call over HTTPS, exact names or `*.` and a domain. |
| `secrets` | array of objects | no | At most 32, each `{name, description}`: a value an owner or admin sets (§10.4). |
| `schedules` | array of objects | no | In-workspace: at most 16, each `{name, every}` (seconds) or `{name, cron}`. |
| `inbound_webhook` | boolean | no | In-workspace: the install may have an address of its own (§11). |
| `auth_providers` | array of objects | no | At most 8, each `{id, name, authorize_url, token_url, scopes}` (§10.4). |
| `unfurl_domains` | array of strings | no | At most 16 domains whose links it previews (§15). |
| `blocks` | string | no | The Block Kit version its UI is written against. |

An in-workspace example:

```json
{
  "schema": 1,
  "id": "oncall",
  "name": "On call",
  "description": "Pages whoever is on call when a channel asks for help.",
  "version": "0.3.1",
  "developer": {"name": "Ops team", "email": "ops@example.org"},
  "type": "in-workspace",
  "scopes": ["chat:write", "app_mentions:read", "users:read"],
  "events": ["app_mention"],
  "entry": "main.js",
  "outbound_hosts": ["api.pager.example"],
  "secrets": [{"name": "PAGER_KEY", "description": "The paging service's API key"}],
  "schedules": [{"name": "handover", "cron": "0 9 * * 1"}],
  "inbound_webhook": true
}
```

## 4. Scopes

- An app asks for named **scopes**; an owner or admin approves them at install,
  each shown with its description. Nothing an app may call or receive is
  outside them. The catalog (42 scopes) is `libs/ocwire/src/ocw/scopes.c`,
  shared with agents; [API.md](./API.md) gives each method's scope.
- **Narrowed by membership.** A bot reads and posts only in conversations it is
  in, and hears events only from them, except `chat:write.public` (post in a
  public channel it is not in).
- **Bot-only scopes**: `im:write` and `mpim:write` (open a DM or group DM),
  `channels:join`, `channels:manage`, `chat:write.public`,
  `chat:write.customize` (post under another name and icon, §7.3), `commands`,
  `app_mentions:read`; and `im:read`, `mpim:read` and `mpim:history`, with
  which a bot lists and reads the DMs and group DMs it is part of
  (`conversations.list` with `types=im,mpim`, `.info`, `.members`,
  `.history`, `.replies`). `im:history` reads a DM, `mpim:history` a group DM.
- **A person's scopes**: `reminders:read`, `reminders:write`, `todos:read`,
  `todos:write`, `users:write` (presence) and `users.profile:write` act for a
  person, never for a bot. A manifest asks for them under
  `oauth_config.scopes.user`; one in `scopes` is refused at upload, saying
  where it goes. A person grants them for themself, and the app is given
  their **user token** (`ocpu_…`), one per person per install, which calls
  only `auth.test`, `auth.revoke`, `users.profile.get` and the methods that
  act for a person ([API.md](./API.md) §8.8, §11). An agent's token may hold
  them too, and acts as the agent's own account.
- **Ended** when the person revokes it in Preferences > AI clients ("Apps
  acting as you", which lists what each app may do and when it last did), when
  the app calls `auth.revoke`, when the app is uninstalled and when the
  person is deactivated; each mint and each revocation is audited.
- Every call is checked against the token's scopes, then membership. Every
  event is filtered the same way before it is queued.
- An update that asks for more waits for approval (§9.3).

`auth.test`, `apps.connections.open` (app-level token) and `oauth.v2.access`
need no scope. `app_uninstalled`, `tokens_revoked` and `app_home_opened` are
always delivered. Encrypted DMs ([PRIVATE-DM.md](./PRIVATE-DM.md)) are never
readable by an app.

## 5. Events

One event catalog and one signing scheme serve installed apps and the
outgoing webhooks an owner or admin sets up (REQ-173,
[WEBHOOKS.md](./WEBHOOKS.md)). An app's delivery rides the same queue
(`app_deliveries`) and worker as a webhook's.

### 5.1 The catalog and the envelope

Every event's payload, the envelope, slash commands, interactions and Socket
Mode's messages are described as JSON Schema in `asyncapi.json`, published
with each release ([API.md](./API.md) §12).

| Event | When |
|---|---|
| `message` | A message in a conversation the bot is in (with `message_changed`, `message_deleted`, `bot_message`, `me_message`, and `thread_broadcast` for a reply sent to the channel too). Slack's other subtypes come under it too: `file_share` for a message sharing files (with `files` and `upload`); in a channel, `channel_join` and `channel_leave` (with `user`); `channel_topic` (with `topic`), `channel_purpose` (`purpose`, the channel's description) and `channel_name` (`old_name`, `name`); and `pinned_item` (`item_type`, `item`) for a message pinned. |
| `app_mention` | A message names the bot; to that app alone. |
| `reaction_added`, `reaction_removed` | A reaction in a conversation the bot is in. |
| `member_joined_channel`, `member_left_channel`, `channel_rename`, `channel_archive`, `channel_unarchive` | A conversation the bot is in changes. |
| `user_change` | A person's profile changes. |
| `team_join` | Someone joins the workspace, however their account was made (`users:read`). |
| `channel_created` | A public channel is made; whatever channels the app is in (`channels:read`). |
| `pin_added`, `pin_removed` | A message is pinned or unpinned in a conversation the bot is in (`pins:read`). |
| `emoji_changed` | A custom emoji is added (`subtype` `add`), renamed (`rename`) or removed (`remove`, with every name it had) (`emoji:read`). |
| `file_shared` | A file is shared, by the message that carries it, in a conversation the bot is in: `file_id`, `user_id`, `channel_id`, `file{id}` (`files:read`). |
| `subteam_created`, `subteam_updated` | A user group is made, or changed, disabled or enabled again, with Slack's `subteam` object; whatever channels the app is in (`usergroups:read`). |
| `subteam_members_changed` | People are added to or taken from a user group: `added_users`, `removed_users` and their counts, one event for each change, so `usergroups.users.update` names both (`usergroups:read`). |
| `subteam_self_added`, `subteam_self_removed` | Accepted, and never sent: a user group holds people, never a bot, as in Slack (`usergroups:read`). |
| `app_home_opened` | A person opens the app's Home tab. |
| `app_uninstalled`, `tokens_revoked` | The install or a token ends. |

```json
{
  "type": "event_callback",
  "team_id": "T0",
  "api_app_id": "A1",
  "event_id": "Ev40f54ed598e2679f465a",
  "event_time": 1780315200,
  "authorizations": [
    {"enterprise_id": null, "team_id": "T0", "user_id": "U2", "is_bot": true, "is_enterprise_install": false}
  ],
  "event": {"type": "app_mention", "user": "U1", "text": "<@U2> status",
            "ts": "1780315200.000002", "channel": "C2", "event_ts": "1780315200.000002"}
}
```

Message text gives every mention as `<@ID>`. `event_id` is stable across
redeliveries.

### 5.2 Delivery and signing

- **Signing.** `X-Slack-Request-Timestamp` (Unix seconds) and
  `X-Slack-Signature`, `v0=` and the hex HMAC-SHA-256 of
  `v0:{timestamp}:{raw body}` under the install's signing secret: the names and
  scheme Bolt verifies ([BOLT.md](../plans/BOLT.md) §1.3).
- **At least once.** Done when the endpoint answers 2xx within three seconds;
  otherwise retried on Slack's schedule: almost at once (one second), a minute
  later, five minutes after that, then hourly until 24 hours after the first
  attempt, when it is dropped. Each retry carries `X-Slack-Retry-Num` and
  `X-Slack-Retry-Reason`. An answer that fails with `X-Slack-No-Retry: 1` drops
  the delivery at once. The schedule is one table, `RETRY_AFTER_MS` in
  `dbwriter.webhooks.c`, shared with outgoing webhooks
  ([WEBHOOKS.md](./WEBHOOKS.md) §5). An outgoing webhook failing for 24 hours
  is disabled and owners and admins are told; an app never is.
- **Off the net loop**, on the webhook worker, the queue in the database.
- An in-workspace app's events are taken from the same queue by the runtime
  (§10) and handed to its listeners; a listener that fails is retried as a
  failed delivery is.

### 5.3 Socket Mode

- `delivery: "socket"`. `apps.connections.open` with the app-level token
  returns a single-use `wss://…/apps/socket?ticket=…`, good for 30 seconds.
- On it: `hello` (with `num_connections` and the app's id), pings, and
  `disconnect` before the daemon closes it.
- Each message is an envelope with `envelope_id`, `type` (`events_api`,
  `slash_commands` or `interactive`), `payload` (the body HTTP delivery would
  carry), `accepts_response_payload`, `retry_attempt` and `retry_reason`.
- The app answers `{"envelope_id": …, "payload": {…}}` within three seconds;
  `payload` stands in for an HTTP answer's body. An envelope not acknowledged
  is sent again on the app's next connection, as a retry.
- At most 10 connections an app, 32 envelopes unacknowledged on one, 64 KiB a
  message from the app.

## 6. Slash commands and shortcuts

- **Namespaced.** `/<app>/<command>` always; `/<command>` only where exactly
  one installed app declares it. `/me` and `/todo` are never an app's alias.
- **Channel-scoped** commands work only where the bot is a member
  ("/deploy works only where Standup is a member.").
- **Delivery**: form fields `command` (the name the app registered), `text`,
  `trigger_id`, `response_url`, `channel_id`, `user_id`, `team_id`; to the
  `commands` address, as `slash_commands` over Socket Mode, or to the runtime.
- **Three seconds.** The answer is the acknowledgement; its text, if any, is
  shown to the person only. Otherwise the person is told one of: "<App> did not
  answer in time.", "<App> answered with an error.", "<App> could not be
  reached.", "<App> is not connected." A command nobody has: "No app has the
  command /<name>."
- **Shortcuts**, global and message, are interactions (§7.2).
- **Completion** in both clients lists the commands usable where the person is,
  with descriptions and usage hints.

## 7. UI

### 7.1 Blocks

- **Block Kit**, as published. An app sends a description, never code; each
  client draws it with its own controls. One parser
  (`libs/octext/src/oct/blocks.c`) reads it for the daemon (strictly) and the
  clients.
- **Ids**, as Slack's: a `block_id` is unique in the whole message, modal or
  Home, nested blocks included; an `action_id` among the elements of the
  block that holds it, so a block and an element may share one, and so may
  elements of different blocks. A repeat is refused, "<id> is used twice".
- **Blocks**: `section`, `header`, `divider`, `context`, `actions`, `input`,
  `image`, `rich_text`, `markdown`, `table`, `file` and `video` (a link and its
  title); and the newer ones, with Slack's fields, limits and surfaces (one
  elsewhere is refused, "<type> is not allowed in a message"):
  - `alert`: text (200), level `default`, `info`, `warning`, `error` or
    `success`. Modals and Home.
  - `card`: `hero_image`, `icon` or `slack_icon`, title and subtitle (150),
    body and subtext (200), up to 3 buttons; one of the image, title, body or
    buttons at least. Everywhere.
  - `carousel`: 1 to 10 cards. Messages and Home.
  - `container`: title (or `rich_text_title`), subtitle, icon, width
    (`narrow`, `standard`, `wide`, `full`), `is_collapsible`,
    `default_collapsed`, `has_header_divider`; 1 to 10 child blocks of
    `actions`, `context`, `divider`, `file`, `header`, `image`, `input`,
    `layout`, `rich_text`, `section`, `table`, `video`. Messages and Home.
  - `layout`: a label (150), `is_label_visible`, `grid_lines` (`none`,
    `rows`, `outer`), 1 to 5 rows of 1 to 3 items, each a block (not
    `markdown`) with a width (`narrow` 1, `standard` 2, `wide` 3) and
    `horizontal_alignment`; carousels, data tables and charts never share a
    row, and a chart takes more than half of its row. Its `fallback`, stable
    blocks only, is kept as sent, and given back as `[]` when there was none.
    Everywhere.
  - Layouts and containers nest two deep at most.
  - `context_actions`: up to 5 feedback buttons or icon buttons. Messages.
  - `data_table`: a caption, a header row and 1 to 200 rows of 1 to 20
    cells (`raw_text`, `raw_number`, `action_cell` holding a button,
    `rich_text` but not in the header), `page_size` (5), and
    `row_header_column_index`. A client pages it, sorts a column by number
    when every cell in it is a `raw_number` and by its words otherwise, and
    filters its rows (`libs/octext/src/oct/bkview.c`). Messages and Home.
  - `data_visualization`: a title (50) and a `pie` of 1 to 12 segments, or a
    `bar`, `area` or `line` chart of 1 to 12 uniquely named series, each a
    point for every one of its axis's categories. Messages and Home.
  - `plan` (a title and up to 50 tasks, each `task_id` once) and
    `task_card`: a task's title, status (`in_progress`, `complete`,
    `error`), details, output, sources and icon. Messages.
  - Every rich-text element Slack lists gives its words, the newer
    references (citation, tag, team, message, file, canvas, list record,
    workflow, Work Object, attachment, Salesforce field) included.
- **Elements**: buttons; every static, external, users, conversations and
  channels select, single and multiple; `overflow`; date, time and date-time
  pickers; checkboxes and radio buttons; text, email, URL and number inputs;
  file input; and the confirmation dialog. And `feedback_buttons` (a
  positive and a negative button, each a value of 2000 at most) and
  `icon_button` (`trash`; shown, and pressed, only by the people in
  `visible_to_user_ids` when it has them) in messages; `url_source` in a
  task; `rich_text_input` (placeholder 150, `min_lines` and `max_lines` 1 to
  100) in modals and Home. The workflow button and the Auth provider block
  are not taken.
- Inside a container, a carousel or a layout, an element is counted among
  those of its top-level block in reading order; an action names the block
  holding it.
- **Limits**: 50 blocks in a message, 100 in a view, blocks inside others
  counted; 65 536 bytes of JSON.
- Stored with the message (`message_blocks`), carried as `MESSAGE_BLOCKS`
  (0x01E3) after it, live and in history. A message with blocks and no text
  takes their text form as its text.
- **Every block has a text form**, so the terminal client loses nothing: a
  button is a numbered choice, a select a list, an input a prompt
  ([TUIKIT.md](./TUIKIT.md)). One a client cannot draw shows its text.
- Images go through the link-preview path, never fetched by a client directly.

### 7.2 Interactions, modals and Home

- A click, a choice or a submission reaches the app as `block_actions`,
  `view_submission`, `view_closed`, `shortcut` or `message_action`, in a form
  field `payload` holding JSON (HTTP), as `interactive` (Socket Mode), or to the
  runtime. A value not among the element's own is refused here ("<App> cannot
  take that."), as is an icon button pressed by someone it is not shown to.
  A feedback button gives the value of the one pressed, an icon button its
  own; a rich text input is submitted as `rich_text_value`, a rich text
  block of one section.
- Each carries a **`trigger_id`**, good once and for three seconds, for
  `views.open` or `views.push`, and, from a message, a **`response_url`**: no
  token, five uses within 30 minutes, which may post, replace or delete the
  message. A trigger used again gets `exchanged_trigger_id`, one past its
  three seconds `expired_trigger_id`, and one never made (or made for another
  app) `invalid_trigger_id`, as Slack names them; a used or expired trigger is
  remembered ten minutes to tell them apart.
- **Modals**: `views.open`, `views.update` (with `hash`), `views.push`; at most
  three stacked. A required input left empty is told here and the app not
  asked. A submission's acknowledgement may carry `response_action`: `errors`
  (shown against the fields), `update`, `push` or `clear`; none closes the top
  view. A modal is forgotten after 24 hours.
- **Home**: `views.publish` keeps one view per install and person, shown on the
  bot's Home tab in both clients; opening it sends `app_home_opened`.
- **Refusals**: a view the `views.*` methods cannot take (a block or element
  its surface may not hold, a field out of range, more than its bytes) is
  answered `invalid_arguments`, with the reason as Slack gives it:
  `"response_metadata":{"messages":["[ERROR] view.blocks[0]: plan is not allowed in the Home tab"]}`.
- **Layouts on a narrow screen**: a layout's row whose standard item would be
  narrower than 280 pixels stacks, each item the full width, in order.

### 7.3 Messages read back

A message the API gives back (`conversations.history`, `.replies`,
`reactions.get`, `chat.postMessage`'s answer) carries its `blocks` as the app
sent them (a layout without a `fallback` given `"fallback":[]`), `team` (the workspace's `T` id), and, for an app's bot, `bot_id`
(`B<bot user id>`), `app_id` (`A<install id>`) and `bot_profile` (`id`,
`app_id`, `name`, `deleted`, `updated`, `team_id`, `icons`). `bots.info` gives
the same bot (`bot` defaults to the caller's own; another unknown is
`bot_not_found`). `chat.meMessage` posts an action ("/me …"), read back with
subtype `me_message`.

**Its own name and icon.** A bot holding `chat:write.customize` may post under
another name and icon, as in Slack:

- `chat.postMessage` and `chat.postEphemeral` take `username`, `icon_emoji`
  (a `:name:` shortcode) and `icon_url` (https only); `icon_emoji` wins over
  `icon_url`. `chat.scheduleMessage` and `chat.update` take none of them.
- A value that is not one is dropped and the post still made, as Slack lists no
  error for them: a name of control characters, an emoji that is not a
  shortcode, an address that is not https or longer than 500 bytes. A name is
  cut to 80 bytes. Without the scope, or for an agent, all three are ignored.
- The name is stored where an incoming webhook's is (`messages.author_name`),
  the icon beside it (`author_icon`). Read back and in `message` events, the
  message has `subtype: bot_message`, `username`, and `icons` with `emoji`, or
  `image_36`, `image_48` and `image_72` each the address, beside `bot_id` and
  `bot_profile`.
- Clients show the name, and the emoji in the avatar's place, a catalogue
  emoji or the workspace's own. An address is never fetched (§7.1): the bot's
  own picture stands for it. The terminal client shows the name.

### 7.4 External selects

An `external_select` (or `multi_external_select`) has no options of its own:
the client asks for them as the person types.

- A client sends `APP_OPTIONS_GET` (0x01EE) with what was typed, once it is at
  least `min_query_length` characters (3 when the element does not say).
- The app is sent `block_suggestion`, Slack's payload: `type`, `team`, `user`,
  `api_app_id`, `action_id`, `block_id`, `value` (the query), `container`, and
  the `channel` and `message` or the `view`. It goes in the form field
  `payload` (HTTP), as `interactive` with `accepts_response_payload` (Socket
  Mode), or to the runtime's `app.options(action_id, listener)`, whose `ack`
  takes the options.
- The app answers within three seconds with `{"options": [...]}` or
  `{"option_groups": [...]}`, at most 100; a bare acknowledgement means none.
  The daemon reads the answer as a client will and sends it back, to the
  client that asked alone, as `APP_OPTIONS` (0x01EF). Options it cannot read
  are not passed on: the client is told "<App> sent options that cannot be
  shown.", and, as for a command, "<App> did not answer in time." and the
  like.
- The person's choice is a `block_actions`, as any select's; a value the app
  offered is taken though it is not among the element's own.

## 8. Signing and trust

- **A package** is a `.tar.gz` of the manifest, the icon, the code (in-workspace)
  and a signature: `signer.pem` and `signature`, ECDSA on P-256 over SHA-256 of
  a listing of every file's name and hash (ARCH-130). An external app's package
  is its manifest and icon. At most 256 files, 32 MB unpacked, 16 MB uploaded.
- **The daemon trusts**:
  - **its own app-signing key**, in the identity database, made on first use;
    `openchimed --sign-app <package>` signs with it on the host, so possession
    of the host is the authority to sign for it;
  - **delegate keys** an owner or admin adds in Admin > Apps, for packages a
    build system signs. Adding one grants authority over the workspace: it is
    audited and trusted only from the next start.
- **Nothing loads unsigned** (ARCH-76), and a package altered after signing is
  refused.

## 9. Install, update and uninstall

### 9.1 Install

- **Owners and admins only** (REQ-172). The install screen says in words what
  the app asks for: each scope, each outbound host, each secret, an inbound
  webhook, each third-party service.
- By **upload** (the package, in pieces, `APP_UPLOAD`) or by **OAuth** (§9.2).
  An upload waits, pending, until an owner or admin approves it. An invalid or
  untrusted package is refused with the validator's message
  (`OCW_ERR_APP_REFUSED`, 3155).
- Every install and change is audited.

### 9.2 Install by OAuth

A service that hosts an app sends an owner or admin to
`/oauth/v2/authorize`; they approve it in their signed-in client with the code
the page shows, as [AUTH.md](./AUTH.md) §8.13 does; the service exchanges the
code at `oauth.v2.access` for the bot token, as Bolt's `InstallProvider` does.
The answer carries `access_token`, `token_type`, `scope` (comma-separated, as
Slack sends it), `bot_user_id`, `app_id` (`A<install id>`), `team.id`,
`enterprise`, `is_enterprise_install` and `authed_user`. With
`token_rotation`, bot tokens live 12 hours and the answer adds
`refresh_token` (prefixed `ocar_`) and `expires_in`.

- **The client secret.** An external app is given an OAuth client secret at
  its first upload, shown once with its other secrets; only its SHA-256 is
  kept, carried to the install on approval and kept across updates. An owner
  or admin makes a new one in Admin > Apps ("New client secret",
  `ROTATE_APP_CLIENT_SECRET`); the old one stops working at once, the new one
  is shown once, and the change is audited (`app.client_secret.rotate`).
- **The exchange** takes `client_id` and `client_secret` in HTTP Basic or the
  form, and the `code`. A wrong secret is `bad_client_secret`; a code past its
  life `code_expired`.
- **PKCE** is optional for an app with a client secret, as in Slack; one sent
  must be `S256`, and a code issued with a challenge needs its verifier
  (`invalid_code_verifier`). An app without a secret must use PKCE.
- **`redirect_uri`** may be left out; then it is the first in
  `urls.redirect`. One given must be listed there, and the exchange checks it
  only when it names one.
- Codes are single-use and short-lived.
- **`user_scope`** asks the person approving to let the app act as them
  (§4), with scopes from `oauth_config.scopes.user`; one the manifest does not
  name is refused on the page. With `scope` too, it is an install and the
  owner or admin approving is that person. With `user_scope` alone, for an
  app installed already, any member approves it for themself: the page sends
  them to Preferences > AI clients, "Approve by code", where the request names
  the app, where it returns and what each scope lets it do. It installs
  nothing. `authed_user` then carries their token: `id`, `scope`,
  `access_token`, `token_type` `"user"`, and with `token_rotation`
  `refresh_token` and `expires_in`.

### 9.3 Updates

An upload of a newer version of an installed app waits for an owner's or
admin's approval, whatever it changes. There is no rollback to an earlier
version.

### 9.4 Uninstall

Ends every token, the people's user tokens included, and Socket Mode connection, removes the bot from every
conversation, deletes the app's data, files, secrets, schedules, connected
accounts and views, and tells an external app `app_uninstalled`. Its messages
stay, attributed to it.

## 10. Belfry, the in-workspace runtime

Belfry runs the apps a workspace runs itself, inside the daemon.

### 10.1 Where it runs

- **In the daemon's process**, on three hosts behind the same runtime
  (`libs/openchimed/src/ocd/apprt.c`). One binary and one process (ARCH-28,
  ARCH-36); the protection is the sandbox (§10.2).
  - **JavaScript** on quickjs-ng 0.18.0, vendored in `external/quickjs-ng`;
    `quickjs-libc` is not vendored. The measurements are in
    [QUICKJS.md](../plans/QUICKJS.md).
  - **WebAssembly** on WAMR 2.4.6's interpreter, vendored in `external/wamr`
    ([VENDORS.md](./VENDORS.md)): the fast interpreter only, with no AOT or
    JIT compiler, so no memory is ever made executable; no WASI and no libc of
    its own (`libs/wasmkit`, the one library that links WAMR).
  - **Python** on MicroPython 1.29.0, vendored in `external/micropython`
    ([VENDORS.md](./VENDORS.md)): the language and its modules that touch
    nothing outside it, each app with an interpreter of its own (`libs/pykit`,
    the one library that links MicroPython).
- **The entry chooses the host**: an entry ending `.wasm` whose bytes start
  with WebAssembly's magic and version is a module; one ending `.py` is Python;
  anything else is JavaScript. There is no other manifest field, and
  installing, loading, switching, quarantine and delivery are the same for all.
- **One runtime per app**, on a pool of two worker threads, never on the net
  loop or the writer.
- **JavaScript and Python as source, WebAssembly as a module.** A JavaScript
  or Python entry is compiled when the app is loaded, and no bytecode of either
  is ever stored or taken from a package. Python is also compiled, and not
  run, when its package is installed, and one that does not compile is refused
  there with the line and the error. A WebAssembly entry is the module itself: checked
  when its package is installed, and checked and instantiated again each time
  it is loaded. A module that would be refused (§10.5) is refused at install,
  saying why.

### 10.2 The sandbox

- **No ambient authority.** A JavaScript app gets a raw context with only base
  objects, Date, eval, RegExp, JSON, Map and Set, Promise, typed arrays,
  BigInt, `atob` and `btoa`, and the host bindings. A WebAssembly app may
  import only `openchime.call` and `openchime.result` (§10.5). A Python app has
  the built-in names and modules of §10.6; `open` and `time.sleep` do not
  exist, and `import os`, `socket`, `_thread` or `machine` is an ImportError.
  None has a file system, environment, sockets, process, timers or `Proxy`, and
  nothing is shared with another app.
- **Limits per app**: a 16 MB heap, a 256 KB stack, 100 ms of CPU a call (time
  in host calls not counted), and 1 s of CPU a minute (60 one-second slots).
  For a WebAssembly app the heap is its linear memory and everything the
  runtime holds for it, all taken through the runtime's own allocator; a
  module whose memory starts beyond it is refused, and one that grows past it
  stops. Its CPU is bounded by a timer on the worker thread's own CPU clock,
  armed at a run's start for what remains of its deadline and of its minute;
  when it fires the module is stopped at its next branch or call, so a loop
  that calls nothing stops too, and nothing polls or waits.
  A Python app's heap is its interpreter, its source and every object it has;
  its CPU is bounded by the same kind of timer, in two steps. At the deadline
  the interpreter stops at its next branch, and no `except` or `finally` holds
  it off. One built-in operation, a long search or sort say, reaches no branch,
  so a run still going 50 ms of CPU later is left where it stands, its
  interpreter and all its memory are thrown away, and its next run makes it
  again from its source. Its globals begin again then.
  At a limit the call stops and the daemon goes on. **Three overruns in an
  hour quarantine** the app: `runtime_enabled` off, and the admins are told
  from its bot: "<name> was stopped: it ran over its limits three times in an
  hour. An owner or admin can turn it on again in Apps."
- **A combined heap** for all apps, `OPENCHIME_APPS_MEMORY_MB` (48 by default,
  [CONFIG.md](./CONFIG.md)).
- **Every binding checks every argument**, and every Pulse API call goes through
  the same scope, budget, audit and content checks as an HTTP call: it is
  dispatched as the bot on a connection with no socket.
- **Switches**: `OPENCHIME_APPS_RUNTIME` for the workspace, read on each tick,
  and one per app in Admin > Apps.

### 10.3 The bindings and the listener API

The bindings are **written by hand** (ARCH-133), in
`libs/openchimed/src/ocd/apprt.bindings.c`: a short JavaScript prelude over one
host call, and the C side that checks and serves it. Python's prelude, over the same
host call, is `apprt.python.c` (§10.6).

```js
app.message('hello', async ({ say }) => { await say('Hey there'); });
app.event('app_mention', async ({ event, say }) => { await say({ text: 'On it', thread_ts: event.ts }); });
app.command('/ticket', async ({ command, ack, client }) => {
  await ack();
  await client.views.open({ trigger_id: command.trigger_id, view: MODAL });
});
app.action('approve', async ({ ack, respond }) => { await ack(); await respond('Approved'); });
app.options('project', async ({ ack, options }) => { await ack({ options: find(options.value) }); });
app.view('ticket_modal', async ({ ack, view }) => { await ack(); });
app.shortcut('save', async ({ ack, shortcut }) => { await ack(); });
app.schedule('handover', async ({ client }) => { /* … */ });
app.webhook(async ({ request }) => ({ status: 201, body: { ok: true } }));
```

`client.<method>` is every Pulse API method the bot's scopes allow, answering as
the Pulse API does and rejecting as Bolt's client does. Handlers get `ack`,
`say`, `respond`, `client`, `context`, `body` and `logger`, as in Bolt.

### 10.4 Platform services

| Service | |
|---|---|
| **Store** | `app.store.get/set/delete/list`: keys up to 256 bytes, values up to 64 KB of JSON, 4 MB an install; a list gives at most 1000. In the database, through the writer. |
| **Files** | `app.files.put/get/delete/list`: text or bytes, 4 MB each, 32 MB an install, in the database (`app_data`), private to the app. A file it posts in a message is a copy, through the ordinary attachment path. |
| **Secrets** | `app.secrets.get(name)`, for the names its manifest declares. An owner or admin sets each (at most 4096 characters; empty removes it) in Admin > Apps or the terminal client's app menu; sealed with AES-GCM under the factor key, associated data `app-secret:<install>:<name>`; never shown again or exported; set and removed are audited by name. |
| **Outbound HTTPS** | `app.fetch(url, {method, headers, body})`: `https` only, to a host in `outbound_hosts`, every address it resolves to public; GET, POST, PUT, PATCH, DELETE or HEAD; never `Host`, `Content-Length`, `Connection`, `Transfer-Encoding`, `User-Agent` or `Accept`, nor a CR or LF; 1 MB each way, 10 seconds. |
| **Schedules** | `every` seconds or `cron`, in the server's time zone, checked every 30 seconds. A schedule first seen starts from then; a run missed while the daemon was down runs once. |
| **Inbound webhook** | §11. |
| **A person's account** | `app.oauth.connectUrl({user, provider})` gives `<base>/apps/connect/<state>` (10 minutes, once), which sends the person to the provider; the provider returns to `/apps/connect/return`, the code is exchanged on a worker, and the tokens are sealed. `app.oauth.token({user, provider})` gives an access token, refreshed on a worker within 60 seconds of expiry. The provider's client id and secret are an owner's to set as the secrets `<ID>_CLIENT_ID` and `<ID>_CLIENT_SECRET`, which the app cannot read. A person sees and ends their own connections (Preferences; the launcher's "You: Accounts connected to apps"); an owner or admin anyone's (Admin > Apps; "Admin: Everyone's accounts connected to apps"). |

### 10.5 The WebAssembly interface

A module is an app when it has this shape; any other is refused, saying what
is wrong.

| | |
|---|---|
| **Imports** | Only `openchime.call(method, method_len, args, args_len) -> i32` and `openchime.result(dst, cap) -> i32`. Anything else, WASI included, is refused. |
| **Exports** | `memory`; `oc_alloc(size) -> ptr`, where the daemon writes a run's input; `oc_dispatch(ptr, len) -> i64`, the answer's address in the high 32 bits and its length in the low; and optionally `oc_init()`, run once at load under the same limits. A module that exports `malloc` or `free` is refused: the runtime would take them for its own. |
| **Features** | WebAssembly 1.0 with bulk memory, sign extension, mutable globals, non-trapping float-to-int and multi-value. Threads, SIMD, reference types, exceptions, GC and 64-bit memory are not built, and a module using them is refused. |

A run's input is the JSON a JavaScript app's `dispatch()` takes
(`{"type": ..., "body": {...}}`), and its answer is what `dispatch()` returns:
for a command or interaction, the acknowledgement's JSON, or nothing. Every
address and length the module hands the daemon is checked against its memory
first, and one outside it ends the run with an error.

`call` reaches the same host call as the JavaScript bindings (§10.3), with the
same methods (`api`, `kv.*`, `files.*`, `secrets.get`, `oauth.*`, `fetch`,
`respond`) and the same scope and membership checks. It returns the answer's
length, or minus the length of the reason it was refused; `result` then
copies that text into the module's memory. The CPU the daemon spends serving
a call is not the app's.

```c
__attribute__((import_module("openchime"), import_name("call")))
int oc_call(const char *method, int method_len, const char *args, int args_len);

__attribute__((export_name("oc_dispatch")))
long long oc_dispatch(const char *in, int n) {
    static const char a[] = "{\"method\":\"chat.postMessage\",\"args\":{\"channel\":\"C1\",\"text\":\"Hi\"}}";
    oc_call("api", 3, a, sizeof a - 1);
    return 0;   /* no answer */
}
```

The listener API (`app.command` and the rest) is JavaScript's and Python's; a WebAssembly
app reads the run's JSON itself. `tests/nightly/data/poc_wasm.c` is an app in C,
built with `clang --target=wasm32 -nostdlib`.

### 10.6 The Python interface

```python
import re

@app.message('hello')
def hello(message, say):
    say(f"Hey there <@{message['user']}>")

@app.message(re.compile(r'deploy (\w+)'))
def deploy(context, say):
    say('Deploying ' + context['matches'][0])

@app.command('/ticket')
def ticket(command, ack, client):
    ack()
    client.views_open(trigger_id=command['trigger_id'], view=MODAL)

@app.action('approve')
async def approve(ack, respond, client):
    await ack()
    try:
        await client.chat_postMessage(channel='C1', text='Approved')
    except ApiError as e:
        await respond('Not posted: ' + e.response['error'])

@app.schedule('handover')
def handover(client):
    n = app.store.get('runs', 0) + 1
    app.store.set('runs', n)

@app.webhook
def hook(request):
    return {'status': 201, 'body': {'ok': True}}
```

- **Listeners** are §10.3's, as decorators: `message`, `event`, `command`,
  `action`, `options`, `view`, `shortcut`, `schedule` and `webhook`, each given
  the same constraint as in JavaScript (a string, a compiled `re`, or a dict of
  ids) and, all but `webhook`, `middleware=[...]`, functions run first that call
  `next()` to go on.
- **A listener is given the arguments it names**, from `ack`, `say`, `respond`,
  `client`, `context`, `body`, `payload`, `logger`, `next`, and the one of its
  kind (`message`, `event`, `command`, `action`, `options`, `view`, `shortcut`,
  `schedule`, `request`). `context` is a dict with `bot_user_id`, `team_id` and,
  for a pattern, `matches`, its groups.
- **`def` or `async def`.** Every call answers when it returns; in a listener
  written `async def` each is awaited instead. Nothing runs meanwhile.
- **`client`** has every Pulse API method, its dots as underscores
  (`client.conversations_history(channel=...)`), or by name with
  `client.api_call('conversations.history', {...})`. An argument that is `None`
  is not sent. A method that fails raises `ApiError`, its `response` the
  answer; `app.store` and the other services raise it too.
- **Services** are §10.4's: `app.store.get(key, default)`, `set`, `delete` and
  `list`; `app.files.put`, `get(name, binary=True)`, `delete` and `list`;
  `app.secrets.get`; `app.oauth.connect_url(user=, provider=)` and `token`,
  which gives `access_token` and `expires_in`; and
  `app.fetch(url, method=, headers=, body=)`, which gives `status`, `ok`,
  `headers`, `text` and `json()`.
- **Modules**: `json`, `re`, `math`, `collections`, `binascii`, `hashlib`
  (SHA-256) and `struct`; `time` with `time()` and `gmtime()`; `random` with
  `random()`, `randint()` and `choice()`. `print` writes nowhere.

It is MicroPython's Python, which differs from CPython's:

- An app is one file, of about 200 KB at most: compiling it counts against
  the 100 ms of CPU its load may use. There is no `pip`, no package from PyPI
  and no standard library beyond the modules above.
- The language is Python 3.4's with f-strings, `async`, `:=` and unpacking from
  later ones. There is no `match`, no `eval`, `exec` or `compile`, and
  annotations are read and ignored.
- A `dict` does not keep the order its keys were added in;
  `collections.OrderedDict` does.
- `re` has classes, groups, greedy and lazy repeats, and `match`, `search`,
  `sub` and a compiled pattern's `split`; no named groups, look-ahead or `findall`.
- Integers are exact at any size and floats are double, as in CPython.
- Globals last between runs until the app is loaded again or a run is stopped
  inside a built-in operation (§10.2). Keep in `app.store` what must last.

## 11. Inbound webhooks

An install whose manifest says `inbound_webhook` gets an address when an owner
or admin asks for one: `<base>/hooks/<48 hex>`, shown once, only its SHA-256
kept. A request to it is handed to the app's `app.webhook` listener and its
answer returned. A wrong address is 404; making a new one ends the old; 60
requests a minute from one address, bodies up to 256 KiB. The incoming
webhooks of ARCH-71 stay as they are.

## 12. The wire and the stores

- **Frames** ([PROTOCOL.md](./PROTOCOL.md)): the apps list, upload, decide,
  uninstall, secrets, runtime switch, delegates, refusals and OAuth codes
  (0x01D2–0x01DE), `EPHEMERAL` (0x01DF), commands and runs (0x01E0–0x01E2),
  blocks (0x01E3), actions and views (0x01E4–0x01E7), `SET_APP_SECRET` 0x01E8,
  `ROTATE_APP_HOOK` 0x01E9, `APP_HOOK` 0x01EA (shown once), `APP_LINKS_GET`
  0x01EB, `APP_LINKS` 0x01EC, `APP_LINK_REVOKE` 0x01ED, `APP_OPTIONS_GET`
  0x01EE and `APP_OPTIONS` 0x01EF (§7.4), `ROTATE_APP_CLIENT_SECRET` 0x01F0
  (§9.2). `APP_INFO` carries `secrets_set` and `hook_set`; `APP_SECRETS`
  carries `client_secret`. Protocol 103.
- **Tables** ([SCHEMA.md](./SCHEMA.md)), migration M0133_APPS: `app_pending`,
  `app_installs`, `app_files` (a package's files), `app_deliveries`,
  `app_commands`, `app_responses`, `app_views`, `message_blocks`, `app_kv`,
  `app_data` (an app's own files), `app_secrets`, `app_schedules`, `app_links`
  and `app_link_states`; M0134 adds `client_secret_hash` to `app_pending` and
  `app_installs`, M0135 `first_at_ms` to `app_deliveries`; the signing and
  delegate keys are in the identity database (`app_key`, `app_delegate_key`).

## 13. Decisions made in building it

- A delegate key is added while the daemon runs and trusted from the next
  start; packages are `.tar.gz`.
- EPHEMERAL messages are never stored; a client keeps the last 16.
- In-workspace installs are never offered to the Socket Mode take.
- The person's own connected accounts are listed in Preferences, beside the AI
  clients, rather than in a menu of the bot's DM.
- Inviting an app's bot to a conversation is any member's, as in Slack, while
  the app is installed.
- `auth.test` with a bot token answers `bot_id` beside `user_id`, which Bolt
  keeps at its start.
- A WebAssembly app's memory cap is enforced on what it holds, not only on
  what it declares: a module whose memory starts beyond the cap is refused,
  and one whose memory grows past it is stopped as any app at its heap is.

## 14. What each deployment model gets

Everything here works with no OpenChime-operated service, in every deployment
model.

## 15. Not in this release

- The local and curated catalogs and the developer console (REQ-175's
  directory), and developer keys registered with it.
- A watched directory, rollback to an earlier version, and automatic code-only
  updates.
- Forwarding inbound webhooks through central for a workspace that is not
  publicly reachable.
- `link_shared` and `chat.unfurl`: `unfurl_domains` is accepted and not yet
  acted on.
- Tokens that act as a person, and blocking a bot.
