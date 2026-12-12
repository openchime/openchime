/* The configuration registry (config.priv.h): every environment variable the
 * daemon reads, and the few the clients read, one row each. Adding a setting
 * is adding a row; the loader, CONFIG.md's reference, the packaged environment
 * file and --check-config follow from it. The order here is the order of the
 * reference, grouped by `group`.
 *
 * A row earns its place by being something an operator must decide that the
 * daemon cannot derive. What a managed box is started with is OCD_CFG_MANAGED; what
 * only a test varies is OCD_CFG_DEV, read in development mode alone; everything
 * else is a constant (config.h). */
#include "ocd/config.priv.h"
#include "ocw/protocol.h"   /* the wire's caps */

#include <stddef.h>

/* Structured values, parsed in config.c. */

#define F(field) offsetof(ocd_config, field)
#define STR(n, cls, grp, d, doc, ...)   { n, OCD_CFG_STR,  cls, grp, d, doc, 0, 0, NULL, __VA_ARGS__ }
#define PATHR(n, cls, grp, d, doc, ...) { n, OCD_CFG_PATH, cls, grp, d, doc, 0, 0, NULL, __VA_ARGS__ }
#define INT(n, cls, grp, d, lo, hi, doc, fld)  { n, OCD_CFG_INT,  cls, grp, d, doc, lo, hi, NULL, F(fld), NULL, 0, 0 }
#define U64(n, cls, grp, d, lo, hi, doc, fld)  { n, OCD_CFG_U64,  cls, grp, d, doc, lo, hi, NULL, F(fld), NULL, 0, 0 }
#define BOOL(n, cls, grp, d, doc, fld)         { n, OCD_CFG_BOOL, cls, grp, d, doc, 0, 0, NULL, F(fld), NULL, 0, 0 }
#define ENUM(n, cls, grp, d, vals, doc, fld)   { n, OCD_CFG_ENUM, cls, grp, d, doc, 0, 0, vals, F(fld), NULL, 0, 0 }
#define CUSTOM(n, cls, grp, d, doc, fn, flags) { n, OCD_CFG_CUSTOM, cls, grp, d, doc, 0, 0, NULL, 0, fn, flags, 0 }
/* A client's variable: known and documented, never stored by the daemon. */
#define CLIENT(n, cls, grp, doc) { n, OCD_CFG_STR, cls, grp, NULL, doc, 0, 0, NULL, 0, NULL, OCD_CFG_CLIENT, 0 }

#define G_SET    "Settings"
#define G_FLAG   "Features"
#define G_MAN    "Managed"
#define G_DEV    "Development"

const ocd_cfg_row ocd_cfg_table[] = {
    /* --- Settings: no feature behind them, a value an operator chooses -------- */
    /* First: the mode decides whether the development rows below may be read. */
    ENUM("OPENCHIME_MODE", OCD_CFG_OPERATOR, G_SET, "normal", "normal|development|demo", "What the box is for: `normal` (a deployment), `development` (the tests and harnesses; the only mode that reads the Development rows) or `demo` (the public demo workspace).", mode),
    /* ENUMs and INTs a client is told (OCD_CFG_VISIBLE), written out: the macros have no flags. */
    { "OPENCHIME_BROADCAST_MENTIONS", OCD_CFG_ENUM, OCD_CFG_OPERATOR, G_SET, "everyone",
      "Who may notify a whole large channel with `@channel`, `@everyone` or `@here` (REQ-221): `everyone`, `admins` (owners and admins) or `nobody`. From anyone else the mention stays in the message as text and notifies nobody.",
      0, 0, "everyone|admins|nobody", F(broadcast_mentions), NULL, OCD_CFG_VISIBLE, 0 },
    { "OPENCHIME_BROADCAST_LARGE", OCD_CFG_INT, OCD_CFG_OPERATOR, G_SET, "0",
      "The member count from which a channel is large for `OPENCHIME_BROADCAST_MENTIONS`; 0 makes every channel large. At most 500, the most members a channel's member list carries, so a client counts a channel as the daemon does.",
      0, (int64_t)OCW_MAX_MEMBER_LIST, NULL, F(broadcast_large), NULL, OCD_CFG_VISIBLE, 0 },
    STR("OPENCHIME_WELCOME_MESSAGE", OCD_CFG_OPERATOR, G_SET, "", "The welcome each new member is sent once, as a direct message from the workspace, when their account is made: the text as it is then, in the message formatting (MARKDOWN.md), `\\n` for a line break. Empty: none is sent.", F(welcome_message), NULL, 0, 0),
    STR("OPENCHIME_NOTICE_MEMBER_JOINED", OCD_CFG_OPERATOR, G_SET, "", "The public channel the workspace posts in when a new member joins, naming them. Empty: none is posted. A name that is no public, unarchived channel is said once at start, and nothing is posted.", F(notice_member_joined), NULL, 0, 0),
    STR("OPENCHIME_CHANNEL_PREFIXES", OCD_CFG_OPERATOR, G_SET, "help-:Questions and support,proj-:A project,team-:A team's own channel,ann-:Announcements,social-:Off-topic", "The channel name prefixes a client suggests while a channel is named or renamed: `prefix:description` pairs, comma-separated, at most 8 of them, a prefix at most 20 characters. Suggestions only: names are not restricted. Empty: none are suggested.", F(channel_prefixes), NULL, OCD_CFG_VISIBLE, 0),
    STR("OPENCHIME_NOTICE_CHANNEL_CREATED", OCD_CFG_OPERATOR, G_SET, "", "The public channel the workspace posts in when a public channel is created, naming it and who made it. Empty: none is posted.", F(notice_channel_created), NULL, 0, 0),
    BOOL("OPENCHIME_NOTICE_CHANNEL_CHANGES", OCD_CFG_OPERATOR, G_SET, "off", "Whether the workspace posts in a channel when its name, description, visibility or archived state changes, naming who changed it.", notice_channel_changes),
    STR("OPENCHIME_DEFAULT_QUIET_HOURS", OCD_CFG_OPERATOR, G_SET, "", "The quiet hours a member follows until they set their own (REQ-136): `everyday` or `weekdays`, a space, and the hours notifications are allowed, `HH:MM-HH:MM` in each member's own time, as in `weekdays 09:00-18:00`. Empty: none, and a member without their own is never quiet.", F(default_quiet_hours), ocd_cfg_parse_quiet, OCD_CFG_VISIBLE, 0),
    /* An ENUM a client is told (OCD_CFG_VISIBLE), written out: the macro has no flags. */
    { "OPENCHIME_READ_RECEIPTS", OCD_CFG_ENUM, OCD_CFG_OPERATOR, G_SET, "on",
      "Whether members see who has read a message (seen-by, REQ-090): `on`, or `off`, when no member's read position reaches anyone else. Each member may also stop sharing their own. Turned back on, reads from while it was off are never shown.",
      0, 0, "on|off", F(read_receipts), NULL, OCD_CFG_VISIBLE, 0 },
    /* A BOOL a client is told (OCD_CFG_VISIBLE), written out: the macro has no flags. */
    { "OPENCHIME_MEMBERS_CREATE_GROUPS", OCD_CFG_BOOL, OCD_CFG_OPERATOR, G_SET, "on",
      "Whether any member may create a user group (REQ-307), and then rename it, change who is in it and delete it, as owners and admins may any group; at most 10 groups a person a day. Off, only owners and admins make and manage groups.",
      0, 0, NULL, F(members_create_groups), NULL, OCD_CFG_VISIBLE, 0 },
    STR("OPENCHIME_DEMO_TERMS_URL", OCD_CFG_OPERATOR, G_SET, "", "The public demo's terms, linked beside its sign-up form (AUTH.md §8.12): a full https URL. Empty: the page names the terms without a link.", F(demo_terms_url), NULL, 0, 0),
    STR("OPENCHIME_WORKSPACE_NAME", OCD_CFG_OPERATOR, G_SET, "", "The workspace's display name, shown to clients; unset, a client derives one from the host.", F(workspace_name), NULL, OCD_CFG_VISIBLE, 0),
    /* An ENUM a client is told (OCD_CFG_VISIBLE), written out: the macro has no flags. */
    { "OPENCHIME_CUSTOM_EMOJI_ADD", OCD_CFG_ENUM, OCD_CFG_OPERATOR, G_SET, "everyone",
      "Who may add a custom emoji (REQ-072): `everyone`, or `admins` (owners and admins). Deleting stays the emoji's creator's, an admin's or an owner's.",
      0, 0, "everyone|admins", F(custom_emoji_add), NULL, OCD_CFG_VISIBLE, 0 },
    STR("OPENCHIME_EDIT_WINDOW", OCD_CFG_OPERATOR, G_SET, "", "How long an author may edit their own message (REQ-051): `never`, or seconds after sending, 1 to 31536000. Empty: always.", F(edit_window), ocd_cfg_parse_window, OCD_CFG_VISIBLE, 0),
    STR("OPENCHIME_DELETE_WINDOW", OCD_CFG_OPERATOR, G_SET, "", "How long an author may delete their own message (REQ-052): `never`, or seconds after sending, 1 to 31536000. Empty: always. An admin's or owner's delete of someone else's message is never limited.", F(delete_window), ocd_cfg_parse_window, OCD_CFG_VISIBLE, 0),
    STR("OPENCHIME_DEFAULT_CHANNELS", OCD_CFG_OPERATOR, G_SET, "", "Public channels, by name and comma-separated, that a new member joins when their account is made, beside #general. A name that matches no public, unarchived channel is skipped, said once in the log at start.", F(default_channels), NULL, OCD_CFG_VISIBLE, 0),
    STR("OPENCHIME_PINNED_CHANNELS", OCD_CFG_OPERATOR, G_SET, "", "Public channels, by name and comma-separated, pinned in that order to the top of everyone's sidebar, at most 12; a name that is no public, unarchived channel is skipped and said at start. Clients are told the channels' ids. Takes effect on restart.", F(pinned_channels), NULL, OCD_CFG_VISIBLE, 0),
    U64("OPENCHIME_MAX_VIDEO_SIZE", OCD_CFG_OPERATOR, G_SET, "167772160", 1048576, (int64_t)OCW_MAX_ATTACHMENT_SIZE, "The most bytes one video message may hold (REQ-164), at most the attachment cap of 209715200; clients learn it at sign-in and record within it. 160 MiB by default.", max_video_size),
    INT("OPENCHIME_HEAVY_MEMORY_MB", OCD_CFG_OPERATOR, G_SET, "0", 0, 1048576, "The memory, in MiB, the daemon's heavy work may hold at once (read-aloud, voice input, exports, call recordings, summaries): each job asks for its estimated peak first and waits while the rest would not fit, voice input and read-aloud ahead of exports, recordings and summaries. 0: 60% of the machine's memory. Never under 256.", heavy_memory_mb),
    { "OPENCHIME_SIDEBAR_FOLDER_%d", OCD_CFG_CUSTOM, OCD_CFG_OPERATOR, G_SET, NULL,
      "A folder in everyone's sidebar, 1 to 16, below each person's own sections: `Name: #a #b #c`, a name of up to 32 bytes without `:` and up to 64 public channels by name. A person may collapse it but not hide it; a channel they starred or put in a section of their own stays there. A name that is no public, unarchived channel is skipped, said once in the log at start. Read at start.",
      0, 0, NULL, 0, ocd_cfg_parse_sidebar_folder, OCD_CFG_PATTERN, OCD_SIDEBAR_FOLDERS },
    BOOL("OPENCHIME_IMAGE_PREVIEWS", OCD_CFG_OPERATOR, G_SET, "on", "Whether the daemon makes previews of an uploaded JPEG, PNG or WebP (ARCH-137): two smaller copies in the image's own format, made once at upload on a transfer worker, so a reader is sent a thumbnail rather than the original. Off: none are made and every image is sent whole; previews already made are still served.", previews.enabled),
    INT("OPENCHIME_PREVIEW_INLINE_PX", OCD_CFG_OPERATOR, G_SET, "480", 64, 2048, "The longer side, in pixels, of the inline preview: the one a message shows in the timeline. An image that fits it and is under 256 KiB gets no preview at all.", previews.inline_px),
    INT("OPENCHIME_PREVIEW_EXPANDED_PX", OCD_CFG_OPERATOR, G_SET, "1600", 256, 4096, "The longer side, in pixels, of the expanded preview: the one the image viewer shows. The original is always kept and sent when asked for.", previews.expanded_px),
    U64("OPENCHIME_PREVIEW_MAX_BYTES", OCD_CFG_OPERATOR, G_SET, "33554432", 1048576, (int64_t)OCW_MAX_ATTACHMENT_SIZE, "The largest image, in bytes, the daemon decodes to make a preview; a larger one gets none and is sent whole. 32 MiB by default.", previews.max_bytes),
    U64("OPENCHIME_PREVIEW_MAX_PIXELS", OCD_CFG_OPERATOR, G_SET, "50000000", 1000000, 268435456, "The most pixels (width times height, read from the image's header before anything is decoded) an image may have to be previewed; a larger one gets none. This is what stops a decompression bomb. 50 megapixels by default.", previews.max_pixels),
    INT("OPENCHIME_FEED_INTERVAL_MIN", OCD_CFG_OPERATOR, G_SET, "15", 5, 1440, "How often, in minutes, each RSS or Atom feed a channel follows is fetched for new items.", feed_interval_min),
    INT("OPENCHIME_PREVIEW_TIMEOUT_MS", OCD_CFG_OPERATOR, G_SET, "5000", 100, 60000, "How long, in milliseconds, making one image's previews may take before it is given up and the image gets none.", previews.timeout_ms),
    PATHR("OPENCHIME_DATA_DIR", OCD_CFG_OPERATOR, G_SET, "/data", "Where the daemon keeps everything: `openchime.db`, `identity/`, `blobs/`, `cert.pem`, `key.pem`, `summary/`. The packages set `/var/lib/openchime`.", F(data_dir), NULL, 0, 0),
    INT("OPENCHIME_PORT", OCD_CFG_OPERATOR, G_SET, "8443", 1, 65535, "The TLS port the protocol, the web client and the sign-in pages are served on, and the UDP port calls use (443 for a real deployment, ARCH-54).", proto_port),
    INT("OPENCHIME_HEALTH_PORT", OCD_CFG_OPERATOR, G_SET, "8080", 0, 65535, "The plaintext port for `/healthz` and the landing page (ARCH-25); 0 opens none.", health_port),
    STR("OPENCHIME_JOIN", OCD_CFG_OPERATOR, G_SET, NULL, "Who may join by signing in through a provider: `domain:`, `tenant:`, `subject:` and `owner:` rules, comma-separated (AUTH.md §8.4). Unset: only by invitation.", F(oidc.allow), NULL, 0, 0),
    { "OPENCHIME_OIDC_CONNECT_%d", OCD_CFG_CUSTOM, OCD_CFG_OPERATOR, G_SET, NULL,
      "A direct connection to your own provider, 1 to 4 (SSO.md): `label=…;issuer=https://…;client_id=…;secret_file=…;subject=sub|oid;redirect=127.0.0.1|localhost`.",
      0, 0, NULL, 0, ocd_cfg_parse_connect, OCD_CFG_PATTERN, OCD_OIDC_MAX_CONNECT },
    PATHR("OPENCHIME_EXTRA_CA", OCD_CFG_OPERATOR, G_SET, NULL, "PEM roots the daemon trusts beside the built-in ones for its own outbound connections (push, enrollment, unfurls, S3): a service behind a private CA. No client reads it: a client trusts a private CA only through the operating system's store.", F(extra_ca), NULL, OCD_CFG_MUST_EXIST, 0),
    CUSTOM("OPENCHIME_TRUSTED_PROXIES", OCD_CFG_OPERATOR, G_SET, NULL,
           "Addresses or CIDRs whose PROXY protocol v2 header is believed, comma-separated; the connection's address is then the one the proxy saw.",
           ocd_cfg_parse_trusted_proxies, 0),
    CUSTOM("OPENCHIME_ALLOWED_NETWORKS", OCD_CFG_OPERATOR, G_SET, NULL,
           "Addresses or CIDRs, IPv4 or IPv6, comma-separated, that may connect to the TLS port (REQ-192): any other client is closed before TLS or sign-in, judged by the address a trusted proxy's header names. Unset or empty: everyone. The health port is never restricted.",
           ocd_cfg_parse_allowed_networks, 0),

    /* --- Features: each turns a capability on or off, with its one value ------- */
    CUSTOM("OPENCHIME_TLS", OCD_CFG_OPERATOR, G_FLAG, "self",
           "The certificate the daemon presents (TLS.md): `self` (its own, made at first run), `file` (`cert.pem` and `key.pem` in the data directory), `acme:<names>[;email=…][;directory=…]` (RFC 8555 for the comma-separated names), or `central` (through central; the default on a managed box).",
           ocd_cfg_parse_tls, 0),
    CUSTOM("OPENCHIME_AUTH", OCD_CFG_OPERATOR, G_FLAG, "local",
           "Where accounts come from: `local` (passwords held here), `relay` (sign-in through the central service this box is enrolled with, ARCH-56), or `local,relay`.",
           ocd_cfg_parse_auth, 0),
    ENUM("OPENCHIME_MFA", OCD_CFG_OPERATOR, G_FLAG, "optional", "off|optional|required", "Whether local accounts are asked for a second step (AUTH.md §8.6).", local_mfa),
    CUSTOM("OPENCHIME_S3", OCD_CFG_OPERATOR, G_FLAG, NULL,
           "Attachments in S3, with `blobs/` under the data directory as their disk cache (ARCH-70): `s3://KEY:SECRET@host[:port]/bucket[/prefix][?region=…]`, or `http+s3://` for a plaintext endpoint; percent-encode `/`, `+` and `@` in the key and secret. Uploads are accepted onto the disk and sent to S3 in the background, retried until it takes them; the cache keeps to half the free space above the low-space point. A prefix puts the keys under it, so several daemons can share a bucket. Unset: local disk.",
           ocd_cfg_parse_s3, OCD_CFG_SECRET),
    CUSTOM("OPENCHIME_S3_FILE", OCD_CFG_OPERATOR, G_FLAG, NULL,
           "`OPENCHIME_S3`'s value, read from this file instead (mode 0600; a trailing newline is ignored), so the key and secret are not in the environment. Set one or the other, not both.",
           ocd_cfg_parse_s3_file, 0),
    BOOL("OPENCHIME_TTS", OCD_CFG_OPERATOR, G_FLAG, "on", "Read-aloud (ARCH-111), in a build that carries it. While it reads aloud the daemon holds up to 170 MB, against about 25 MB idle (TESTING.md, \"Speech models' memory\"); off saves that.", tts.enabled),
    BOOL("OPENCHIME_STT", OCD_CFG_OPERATOR, G_FLAG, "on", "Voice input (ARCH-112), in a build that carries it. While it hears a segment the daemon holds about 55 MB, 40 MB of it the mapped model, against about 25 MB idle (TESTING.md, \"Speech models' memory\"); off saves that.", stt.enabled),
    BOOL("OPENCHIME_H264_EXPORT", OCD_CFG_OPERATOR, G_FLAG, "off", "Export of a video message as an H.264 and MP3 copy that other players open (ARCH-135), in a build that carries it. H.264 is patent-encumbered: turning this on needs the operator's own H.264 patent licence, which is why it is off. A transcode runs one at a time, below the daemon's other work, and holds up to 96 MB while it runs.", export_h264.enabled),
    BOOL("OPENCHIME_CALL_RECORDING", OCD_CFG_OPERATOR, G_FLAG, "on", "Recording calls (CALLS.md §8), in a build that carries it (CALLREC=1). Off, nobody can record a call, and no client shows Record. A recorded call is readable by the daemon while its Recorder is in it, and everyone in it is shown so; a call nobody records stays end to end encrypted. Processing a recording holds up to 200 MB while it runs. A public demo never records.", call_recording.enabled),
    INT("OPENCHIME_CALL_RECORDING_DAYS", OCD_CFG_OPERATOR, G_FLAG, "0", 0, 36500, "How many days a call's recording is kept, from the call's end; 0 keeps it as long as the call is. A recording past it is deleted by the storage pass.", call_recording.days),
    INT("OPENCHIME_FILE_RECOVERY_DAYS", OCD_CFG_OPERATOR, G_SET, "30", 0, 365, "How many days a file stays recoverable after the message carrying it is deleted (REQ-052): its uploader, whoever deleted it, or an owner or admin can post it again from Files, Recently deleted. 0 lets the storage pass reclaim it at once, as before. Files removed by retention or a channel purge are not kept.", file_recovery_days),
    INT("OPENCHIME_RETENTION_DAYS", OCD_CFG_OPERATOR, G_SET, "0", 0, 36500, "How many days messages are kept (REQ-250); 0 keeps them for ever. Past it the storage pass deletes a message with its files, search entries, pins, reactions and summaries, a thread only once its newest reply is past it, and a call with its recordings and transcripts once it ended that long ago. Database backups and replicas keep their own window. Changing it is audited.", retention_days),
    BOOL("OPENCHIME_LEGAL_HOLD", OCD_CFG_OPERATOR, G_SET, "off", "A legal hold on the whole workspace (REQ-252): while it is on, retention removes nothing, no file is reclaimed, and the original of every message deleted or edited is kept, out of every client's reach, for compliance capture. Placing or lifting it is a restart, and is audited.", legal_hold),
    BOOL("OPENCHIME_MCP", OCD_CFG_OPERATOR, G_FLAG, "off", "The MCP endpoint, `/mcp` (docs/details/MCP.md): an agent holding a token reads the channels it is a member of, searches them and posts as itself. Off, `/mcp` does not exist.", mcp.enabled),
    INT("OPENCHIME_MCP_CALLS_PER_MINUTE", OCD_CFG_OPERATOR, G_FLAG, "60", 1, 6000, "How many MCP tool calls one agent token may make a minute, refilled continuously; a search counts as three. Over it a call is answered 429 with Retry-After.", mcp.per_minute),
    INT("OPENCHIME_MCP_BURST", OCD_CFG_OPERATOR, G_FLAG, "20", 1, 1000, "How many MCP tool calls one agent token may make at once before `OPENCHIME_MCP_CALLS_PER_MINUTE` paces it.", mcp.burst),
    /* A BOOL a client is told (OCD_CFG_VISIBLE), written out: the macro has no flags. */
    { "OPENCHIME_MCP_CONNECTIONS", OCD_CFG_BOOL, OCD_CFG_OPERATOR, G_FLAG, "on",
      "Whether people may connect their own AI clients to the MCP endpoint (docs/details/AUTH.md §8.13): a client is approved in the person's signed-in app with a code, and acts as them. Off, `/oauth/authorize` and `/oauth/register` say so and every such connection is refused at `/mcp`; agents are not affected. Needs `OPENCHIME_MCP`.",
      0, 0, NULL, F(mcp.connections), NULL, OCD_CFG_VISIBLE, 0 },
    CUSTOM("OPENCHIME_SCIM_TOKEN", OCD_CFG_OPERATOR, G_FLAG, "",
           "The bearer token an identity provider provisions accounts with, at `/scim/v2/` (docs/details/AUTH.md §8.14): SCIM 2.0 Users, created bound to an address, renamed, deactivated and brought back. At least 32 characters. Empty: every `/scim/` path answers 404.",
           ocd_cfg_parse_scim_token, OCD_CFG_SECRET),
    U64("OPENCHIME_CALL_RECORDING_MAX_MB", OCD_CFG_OPERATOR, G_FLAG, "0", 0, 100000000, "The most space, in megabytes, the calls' recordings may take together; 0 is no cap. At the cap a recording cannot be started.", call_recording.max_mb),
    BOOL("OPENCHIME_WIDGET", OCD_CFG_OPERATOR, G_FLAG, "off", "The web widget (docs/details/WEB-WIDGET.md): a chat a website embeds, whose visitors write in without an account. Off, every `/widget/` path answers 404. Needs `OPENCHIME_WIDGET_ORIGINS` and `OPENCHIME_WIDGET_CHANNEL`.", widget.enabled),
    STR("OPENCHIME_WIDGET_ORIGINS", OCD_CFG_OPERATOR, G_FLAG, "", "The websites allowed to embed the web widget: exact origins, such as `https://www.example.com`, separated by spaces or commas. A request from any other origin is refused 403.", F(widget.origins), NULL, 0, 0),
    STR("OPENCHIME_WIDGET_CHANNEL", OCD_CFG_OPERATOR, G_FLAG, "", "The public channel the web widget's chats land in, by name: each visitor's chat is a thread there.", F(widget.channel), NULL, 0, 0),
    STR("OPENCHIME_WIDGET_ANSWERERS", OCD_CFG_OPERATOR, G_FLAG, "", "The user group that answers the web widget's chats, by its handle without the `@`: each new chat mentions it, and its members follow the chat's thread. Empty: the channel's members see the chats, and nobody is notified.", F(widget.answerers), NULL, 0, 0),
    STR("OPENCHIME_DLP_URL", OCD_CFG_OPERATOR, G_FLAG, NULL, "Send-time data-loss prevention (REQ-277, docs/details/DLP.md): every message, edit and file is offered to the endpoint at this address before it is stored, and what it answers -- allow, replace the text, or block -- is what is stored. https, or http to loopback for a test. An endpoint at `OPENCHIME_ENROLL_URL`'s origin (a managed workspace's, through the OpenChime services) is signed with the enrollment key; any other needs `OPENCHIME_DLP_SECRET`. Unset: off.", F(dlp.url), NULL, 0, 0),
    STR("OPENCHIME_DLP_SECRET", OCD_CFG_OPERATOR, G_FLAG, "", "The key DLP requests are signed with (HMAC-SHA-256, docs/details/DLP.md §3), at least 16 characters; the endpoint checks it. Needed unless the endpoint is at `OPENCHIME_ENROLL_URL`'s origin.", F(dlp.secret), NULL, OCD_CFG_SECRET, 0),
    PATHR("OPENCHIME_DLP_CA", OCD_CFG_OPERATOR, G_FLAG, NULL, "PEM roots the DLP endpoint's certificate must chain to, in place of the built-in ones: the endpoint's own trust anchor. Unset: the built-in roots and `OPENCHIME_EXTRA_CA`.", F(dlp.ca), NULL, OCD_CFG_MUST_EXIST, 0),
    ENUM("OPENCHIME_DLP_FAILURE", OCD_CFG_OPERATOR, G_FLAG, "closed", "closed|open", "What happens when the DLP endpoint gives no verdict -- no answer in time, an error, an answer that is not one: `closed` refuses the message or file, `open` stores it unscanned. Either way it is logged and audited.", dlp.failure),
    INT("OPENCHIME_DLP_TIMEOUT_MS", OCD_CFG_OPERATOR, G_FLAG, "1000", 100, 5000, "How long a message waits for the DLP endpoint's verdict, one retry included, in milliseconds; past it is a failure.", dlp.timeout_ms),
    INT("OPENCHIME_DLP_FILE_TIMEOUT_MS", OCD_CFG_OPERATOR, G_FLAG, "10000", 1000, 60000, "How long a file waits for the DLP endpoint's verdict, one retry included, in milliseconds.", dlp.file_timeout_ms),
    INT("OPENCHIME_DLP_MAX_FILE_MB", OCD_CFG_OPERATOR, G_FLAG, "25", 1, 100, "The largest file sent to the DLP endpoint, in megabytes; a larger one is a failure, under `OPENCHIME_DLP_FAILURE`.", dlp.max_file_mb),
    ENUM("OPENCHIME_DLP_E2E", OCD_CFG_OPERATOR, G_FLAG, "allow", "allow|refuse", "Encrypted DMs while DLP is on: the daemon cannot read them, so `allow` sends them unscanned, each audited, and `refuse` refuses them.", dlp.e2e),
    CUSTOM("OPENCHIME_SUMMARY", OCD_CFG_OPERATOR, G_FLAG, "off",
           "Summaries (REQ-310): `off`, `local` (the model runs inside the daemon, fetched on first start), or `cloud:<url>,<model>` (a hosted API's base URL and the model there).",
           ocd_cfg_parse_summary, 0),
    STR("OPENCHIME_SUMMARY_API_KEY", OCD_CFG_OPERATOR, G_FLAG, "", "The hosted API's key, for `cloud`.", F(summary.api_key), NULL, OCD_CFG_SECRET, 0),
    STR("OPENCHIME_ENROLL_URL", OCD_CFG_OPERATOR, G_FLAG, NULL, "Connects this box to the OpenChime services at this origin, the OpenChime API's (`https://api.openchime.io` for the OpenChime services; ARCH-84); the daemon's paths are under `/v1/workspace/`, which it adds itself. Each service is then turned on by its own setting. https, or http to loopback for a test. Prints an `oce1.` code to the log on first run.", F(enroll.url), NULL, 0, 0),
    ENUM("OPENCHIME_PUSH", OCD_CFG_OPERATOR, G_FLAG, "off", "off|on", "Whether mobile push (ARCH-16/85), contentless, goes through the OpenChime services at the connection's origin; needs OPENCHIME_ENROLL_URL.", push.on),
    STR("OPENCHIME_PUSH_URL", OCD_CFG_OPERATOR, G_FLAG, NULL, "Where push goes instead of the connection's origin; set alone, it turns push on. https, or http to loopback for a test.", F(push.url), NULL, 0, 0),
    ENUM("OPENCHIME_INVITE_MAIL", OCD_CFG_OPERATOR, G_FLAG, "off", "off|on", "Whether invitations bound to an address are mailed (REQ-280): by central, which each is reported to, with an active enrollment; or by your own mail server with `OPENCHIME_EMAIL_PROVIDER=smtp`.", invite_mail),
    ENUM("OPENCHIME_EMAIL_PROVIDER", OCD_CFG_OPERATOR, G_FLAG, "none", "none|null|openchime|smtp", "How this server sends email (REQ-280, docs/details/EMAIL.md): `none` sends nothing, and the settings that need it say so; `null` takes every message and drops it; `openchime` relays through the OpenChime services, and needs an active enrollment; `smtp` sends through your own mail server (OPENCHIME_SMTP_HOST).", email.provider),
    /* BOOLs a client is told (OCD_CFG_VISIBLE), written out: the macro has no flags. */
    { "OPENCHIME_EMAIL_MENTIONS", OCD_CFG_BOOL, OCD_CFG_OPERATOR, G_SET, "on",
      "Whether members are emailed about a mention or a direct message they have not read after their delay (REQ-365). Each member may turn their own off; `off` turns it off for everyone.",
      0, 0, NULL, F(email.mentions), NULL, OCD_CFG_VISIBLE, 0 },
    { "OPENCHIME_EMAIL_DIGEST", OCD_CFG_BOOL, OCD_CFG_OPERATOR, G_SET, "on",
      "Whether members may have a digest by email (REQ-366), which each turns on for themselves; `off` turns it off for everyone.",
      0, 0, NULL, F(email.digest), NULL, OCD_CFG_VISIBLE, 0 },
    { "OPENCHIME_EMAIL_MENTION_DELAY_DEFAULT", OCD_CFG_ENUM, OCD_CFG_OPERATOR, G_SET, "30",
      "How many minutes a mention stays unread before it is emailed, for a member who has not chosen.",
      0, 0, "10|30|60|240", F(email.delay), NULL, OCD_CFG_VISIBLE, 0 },
    STR("OPENCHIME_EMAIL_DIGEST_DAYS_DEFAULT", OCD_CFG_OPERATOR, G_SET, "mon,tue,wed,thu,fri", "The days a digest comes on for a member who has not chosen: `sun` to `sat`, comma-separated.", F(email.digest_days_text), ocd_cfg_parse_digest_days, OCD_CFG_VISIBLE, 0),
    STR("OPENCHIME_EMAIL_DIGEST_TIME_DEFAULT", OCD_CFG_OPERATOR, G_SET, "08:00", "When a digest comes, in the member's own time, for one who has not chosen: HH:MM.", F(email.digest_time_text), ocd_cfg_parse_digest_time, OCD_CFG_VISIBLE, 0),
    STR("OPENCHIME_SMTP_HOST", OCD_CFG_OPERATOR, G_FLAG, "", "The mail server email is submitted to, with `OPENCHIME_EMAIL_PROVIDER=smtp`: its name, which its certificate is checked against.", F(email.smtp_host), NULL, 0, 0),
    INT("OPENCHIME_SMTP_PORT", OCD_CFG_OPERATOR, G_FLAG, "465", 1, 65535, "The mail server's port: 465 for `tls`, commonly 587 for `starttls`.", email.smtp_port),
    ENUM("OPENCHIME_SMTP_TLS", OCD_CFG_OPERATOR, G_FLAG, "tls", "tls|starttls", "How the connection is encrypted: from its start, or after STARTTLS. Mail is never sent in the clear.", email.smtp_tls),
    STR("OPENCHIME_SMTP_USER", OCD_CFG_OPERATOR, G_FLAG, "", "The account signed in to the mail server; empty signs in to none.", F(email.smtp_user), NULL, 0, 0),
    STR("OPENCHIME_SMTP_PASSWORD", OCD_CFG_OPERATOR, G_FLAG, "", "That account's password. Not used with OPENCHIME_MAIL_OAUTH_PROVIDER.", F(email.smtp_password), NULL, OCD_CFG_SECRET, 0),
    STR("OPENCHIME_EMAIL_FROM", OCD_CFG_OPERATOR, G_FLAG, "", "Who email is from, with `smtp`: `chime@example.com`, or `Example Chime <chime@example.com>`.", F(email.from), NULL, 0, 0),
    STR("OPENCHIME_EMAIL_LINKS", OCD_CFG_OPERATOR, G_FLAG, "", "This workspace's address as people open it, `https://chat.example.com`: where the links in email sent with `smtp` lead.", F(email.links), NULL, 0, 0),
    ENUM("OPENCHIME_MAIL_OAUTH_PROVIDER", OCD_CFG_OPERATOR, G_FLAG, "none", "none|google|microsoft", "Signs in to the mail account with OAuth 2.0 in place of a password, as Google and Microsoft need: your own OAuth client, below, and one sign-in with `openchimed --mail-signin`.", email.oauth),
    STR("OPENCHIME_MAIL_OAUTH_CLIENT_ID", OCD_CFG_OPERATOR, G_FLAG, "", "Your OAuth client's id there.", F(email.oauth_client), NULL, 0, 0),
    STR("OPENCHIME_MAIL_OAUTH_CLIENT_SECRET", OCD_CFG_OPERATOR, G_FLAG, "", "Its secret, where the provider gives one.", F(email.oauth_secret), NULL, OCD_CFG_SECRET, 0),
    ENUM("OPENCHIME_WEBHOOK_FORWARDING", OCD_CFG_OPERATOR, G_FLAG, "off", "off|on", "Whether this workspace's webhooks reach it through central when nothing outside can reach the box: it holds one connection out to central, which hands down each request sent to `https://<central>/v1/hooks/workspace/<audience id>/webhook/<token>`, and nothing is kept on the way (docs/details/PROTOCOL.md §5.15). Needs an active enrollment.", webhook_forwarding),

    /* --- Managed: set only with the box's ticket (CONFIG.md "A managed box") */
    STR("OPENCHIME_MANAGED_TICKET", OCD_CFG_MANAGED, G_MAN, NULL, "The one-time claim ticket; with it the box is managed and the other rows here may be set.", F(enroll.ticket), NULL, OCD_CFG_SECRET, 0),
    STR("OPENCHIME_MANAGED_AUDIENCE", OCD_CFG_MANAGED, G_MAN, NULL, "The audience registered with central for this workspace; the relay's tokens carry it.", F(oidc.audience), NULL, 0, 0),
    STR("OPENCHIME_MANAGED_RELAY_KEY", OCD_CFG_MANAGED, G_MAN, NULL, "A relay public key, PEM, pinned beneath the keys the relay publishes (AUTH.md §8.3).", F(oidc.pubkey), NULL, 0, 0),
    INT("OPENCHIME_MANAGED_MAX_USERS", OCD_CFG_MANAGED, G_MAN, "0", 0, 1000000, "The most registered users (AUTH.md §2); 0 is unlimited.", max_users),
    STR("OPENCHIME_MANAGED_ADDRESS", OCD_CFG_MANAGED, G_MAN, "", "The workspace's canonical address, when it moved and still answers at the old one; clients re-file it under this.", F(workspace_address), NULL, 0, 0),
    INT("OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT", OCD_CFG_MANAGED, G_MAN, "0", 0, 65535, "The UDP port clients are told, where a front door maps it (AUDIO.md §4); 0 is the bound one.", audio_advertise_port),
    CUSTOM("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX", OCD_CFG_MANAGED, G_MAN, NULL,
           "Hex bytes (at most 16) that lead every relay token, so a front door can route by them.",
           ocd_cfg_parse_token_prefix, 0),

    /* --- Development mode only (OPENCHIME_MODE=development) ---------------------- */
    STR("OPENCHIME_DEV_USERS", OCD_CFG_DEV, G_DEV, NULL, "Accounts made at first start, `name:password:role,…`, for a fixture; a real deployment's first owner comes from the setup token.", F(dev.users), NULL, OCD_CFG_SECRET, 0),
    INT("OPENCHIME_DEV_FILE_PAGE", OCD_CFG_DEV, G_DEV, "200", 1, (int64_t)OCW_MAX_FILE_LIST, "How many files one LIST_FILES page carries, so a test sees a second page.", file_page),
    INT("OPENCHIME_DEV_CALL_MAX", OCD_CFG_DEV, G_DEV, "10", 2, (int64_t)OCW_MAX_CALL_PARTICIPANTS, "The most people in one call, so a test can fill one.", call_max),
    BOOL("OPENCHIME_DEV_LOOPBACK", OCD_CFG_DEV, G_DEV, "off", "Listen on 127.0.0.1 only (the protocol, health and call-audio ports), as a development daemon run by hand sets it (TESTING.md §6), so it and its fixed passwords are not reachable from the network.", dev.loopback),
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)   /* the test harness's barrier: never in what ships */
    BOOL("OPENCHIME_DEV_TEST_HOOKS", OCD_CFG_DEV, G_DEV, "off", "Answer a test harness's SYNC barrier (PROTOCOL.md §5.16s, TESTING.md §2.2c): every earlier frame of a connection done and sent. Off, SYNC is refused as unknown.", dev.test_hooks),
#endif
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)   /* the harness's stand-ins: never in what ships */
    BOOL("OPENCHIME_DEV_HARNESS_SPEECH", OCD_CFG_DEV, G_DEV, "off", "The harness and test builds only: read-aloud and voice input use the harness's fixed engines (a tone a segment; the phrases OPENCHIME_DEV_HARNESS_STT_SAY names) in place of the built-in models, their data checked in OPENCHIME_DEV_HARNESS_SPEECH_DATA as the models' is.", harness.speech),
    STR("OPENCHIME_DEV_HARNESS_SPEECH_DATA", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: the fixed engines' data directory, its manifest naming version `harness-1` and the files `voice.bin` (read-aloud) and `model.bin` (voice input) with their SHA-256s.", F(harness.speech_data), NULL, 0, 0),
    STR("OPENCHIME_DEV_HARNESS_STT_SAY", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: what the fixed recognizer hears, one phrase an utterance, `|` between, in turn and then again from the first.", F(harness.stt_say), NULL, 0, 0),
    STR("OPENCHIME_DEV_HARNESS_SUMMARY_ORIGIN", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: where the local summary model is fetched, in place of the pinned release (http to loopback allowed), ending in `/`.", F(harness.summary_origin), NULL, 0, 0),
    STR("OPENCHIME_DEV_HARNESS_SUMMARY_PINS", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: a file of the pins the fetched model is checked against, in place of the release's: a line `file <name> <saved as> <sha256> <max bytes>` a file, and `pack <sha256>` for summary.bin.", F(harness.summary_pins), NULL, 0, 0),
    STR("OPENCHIME_DEV_HARNESS_RESOLVE", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: `name=address,…`, names the daemon's outbound fetches (link previews, AI clients' documents) resolve so, in place of DNS; every other name is not found. The address still goes through every check a resolved one does.", F(harness.resolve), NULL, 0, 0),
    CLIENT("OPENCHIME_DEV_HARNESS_WALL_MS", OCD_CFG_DEV, G_DEV, "Clients, the harness build only: the wall clock, in milliseconds since the epoch, a driven client holds from its start, before anything it does at start reads the time."),
    CLIENT("OPENCHIME_DEV_HARNESS_TOUR", OCD_CFG_DEV, G_DEV, "Clients, the harness build only: `on` shows the first-run tour (CLIENT.md, \"Help\"), which a driven client otherwise never shows, so the flows that are not about it never meet it."),
    CLIENT("OPENCHIME_DEV_HARNESS_KEYRING", OCD_CFG_DEV, G_DEV, "Clients, the harness build only: `off` starts a driven client on a machine with no keyring, so nothing it would store is kept."),
    CLIENT("OPENCHIME_DEV_HARNESS_CLIENT_CA", OCD_CFG_DEV, G_DEV, "Clients, the harness build only: a PEM file a driven client takes as the system's trusted roots, as an organization installs its own CA."),
    CLIENT("OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE", OCD_CFG_DEV, G_DEV, "Clients, the harness build only: `name=host:port,…`, the workspace names a driven client finds, each as its SRV record would give it; no other name is found, and DNS is never asked."),
    STR("OPENCHIME_DEV_HARNESS_WEB", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: the folder whose web/ the web client's files are read from, in place of the one beside the executable.", F(harness.web), NULL, 0, 0),
    STR("OPENCHIME_DEV_HARNESS_LOAD", OCD_CFG_DEV, G_DEV, NULL, "The harness and test builds only: the machine's load as the summaries' gate reads it, `cpu=<percent>,mem=<available MB>,net=<bytes a second>`, in place of /proc.", F(harness.load), NULL, 0, 0),
#endif
#ifdef OC_HARNESS
    U64("OPENCHIME_HARNESS_WALL_MS", OCD_CFG_DEV, G_DEV, "0", 0, INT64_MAX, "The harness build only: hold the wall clock at this instant (milliseconds since 1970), so every time the daemon stores and sends is the same on every run; 0 lets it run.", dev.harness_wall_ms),
#endif
    INT("OPENCHIME_DEV_SEND_RATE", OCD_CFG_DEV, G_DEV, "30", 0, 1000000, "Messages one connection may send in 3 seconds; 0 is no cap, for a fixture that seeds many at once.", send_rate_max),
    INT("OPENCHIME_DEV_CONNS_PER_IP", OCD_CFG_DEV, G_DEV, "1024", 0, 1000000, "Connections one address may hold; 0 is no cap, for a load test from one host.", max_conns_per_ip),
    CLIENT("OPENCHIME_DEV_AUDIO", OCD_CFG_DEV, G_DEV, "Clients: `synthetic` audio devices, or `mic-denied`."),
    CLIENT("OPENCHIME_DEV_MIC_LEAD_MS", OCD_CFG_DEV, G_DEV, "Clients: silence before the synthetic microphone's tone, in ms."),
    CLIENT("OPENCHIME_DEV_MIC_ECHO", OCD_CFG_DEV, G_DEV, "Clients: the speaker echoed into the microphone (`1`), or alone (`only`)."),
    CLIENT("OPENCHIME_DEV_CAPTURE", OCD_CFG_DEV, G_DEV, "Clients: `synthetic` camera and screen, `synthetic-camera`, or `denied`."),
    CLIENT("OPENCHIME_DEV_SCREEN_GONE_MS", OCD_CFG_DEV, G_DEV, "Clients: the synthetic screen ends after this many ms."),
    CLIENT("OPENCHIME_DEV_VIDEO_CAP_MS", OCD_CFG_DEV, G_DEV, "Clients: a shorter video message cap, in ms."),
    CLIENT("OPENCHIME_DEV_CALL_TIMERS", OCD_CFG_DEV, G_DEV, "Clients: `probe:<ms>,udp_wait:<ms>,udp_lost:<ms>,tcp_probe:<ms>`, any subset."),
    CLIENT("OPENCHIME_DEV_SUFFIX", OCD_CFG_DEV, G_DEV, "Clients: the DNS suffix appended to a bare workspace name instead of the service's (ARCH-14)."),

    { NULL, OCD_CFG_STR, OCD_CFG_OPERATOR, NULL, NULL, NULL, 0, 0, NULL, 0, NULL, 0, 0 }
};

/* Every name that was a setting and is not: the replacement, or the constant
 * it became. A production value is in config.h. */
const ocd_cfg_removed ocd_cfg_removed_table[] = {
    { "OPENCHIME_DEPLOYMENT_MODE",   "derived: managed with OPENCHIME_MANAGED_TICKET, else self-hosted" },
    { "OPENCHIME_DB_PATH",           "the database is openchime.db under OPENCHIME_DATA_DIR" },
    { "OPENCHIME_BLOB_DIR",          "attachments are blobs/ under OPENCHIME_DATA_DIR" },
    { "OPENCHIME_TLS_CERT",          "cert.pem under OPENCHIME_DATA_DIR" },
    { "OPENCHIME_TLS_KEY",           "key.pem under OPENCHIME_DATA_DIR" },
    { "OPENCHIME_FACTOR_KEY_FILE",   "factor.key under OPENCHIME_DATA_DIR" },
    { "OPENCHIME_TTS_DATA_DIR",      "the voice data is found at /usr/share/openchime/tts, else tts/ beside the executable" },
    { "OPENCHIME_STT_DATA_DIR",      "the recognizer's data is found at /usr/share/openchime/stt, else stt/ beside the executable" },
    { "OPENCHIME_PROTO_PORT",        "renamed OPENCHIME_PORT" },
    { "OPENCHIME_AUDIO_PORT",        "the call relay's UDP port is OPENCHIME_PORT" },
    { "OPENCHIME_WORKSPACE_ADDRESS", "renamed OPENCHIME_MANAGED_ADDRESS (a managed box's)" },
    { "OPENCHIME_MAX_USERS",         "renamed OPENCHIME_MANAGED_MAX_USERS (a managed box's)" },
    { "OPENCHIME_MAX_CONNS_PER_IP",  "a constant, 1024; development mode reads OPENCHIME_DEV_CONNS_PER_IP" },
    { "OPENCHIME_XFER_WORKERS",      "a constant, 2" },
    { "OPENCHIME_SESSION_DAYS",      "a constant, 30" },
    { "OPENCHIME_SESSION_IDLE_DAYS", "a constant: no idle limit" },
    { "OPENCHIME_LOCAL_MFA",         "renamed OPENCHIME_MFA" },
    { "OPENCHIME_AUTH_MODE",         "renamed OPENCHIME_AUTH" },
    { "OPENCHIME_OIDC_ISSUER",       "the relay is central: its issuer is OPENCHIME_ENROLL_URL's origin followed by /v1/workspace/oidc" },
    { "OPENCHIME_OIDC_AUDIENCE",     "an enrolled box's audience is its enrollment's; a managed box is started with OPENCHIME_MANAGED_AUDIENCE" },
    { "OPENCHIME_OIDC_PUBKEY",       "the relay's keys are the ones it publishes; a managed box may pin one with OPENCHIME_MANAGED_RELAY_KEY" },
    { "OPENCHIME_OIDC_PUBKEY_FILE",  "the relay's keys are the ones it publishes" },
    { "OPENCHIME_OIDC_ALLOW",        "renamed OPENCHIME_JOIN" },
    { "OPENCHIME_OIDC_EMAIL_LINK",   "a constant: an emailed code signs into a person a provider knows only through that provider" },
    { "OPENCHIME_TLS_SOURCE",        "OPENCHIME_TLS=self|file|acme:<names>|central" },
    { "OPENCHIME_TLS_NAME",          "OPENCHIME_TLS=acme:<names>" },
    { "OPENCHIME_ACME_DIRECTORY",    "OPENCHIME_TLS=acme:<names>;directory=<url>" },
    { "OPENCHIME_ACME_EMAIL",        "OPENCHIME_TLS=acme:<names>;email=<address>" },
    { "OPENCHIME_MAX_ATTACHMENT_SIZE",    "a constant: the wire's cap, 200 MiB" },
    { "OPENCHIME_MAX_VIDEO_MESSAGE_SIZE", "renamed OPENCHIME_MAX_VIDEO_SIZE" },
    { "OPENCHIME_S3_ENDPOINT",       "OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…]" },
    { "OPENCHIME_S3_BUCKET",         "OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…]" },
    { "OPENCHIME_S3_ACCESS_KEY",     "OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…]" },
    { "OPENCHIME_S3_SECRET_KEY",     "OPENCHIME_S3=s3://KEY:SECRET@host[:port]/bucket[?region=…]" },
    { "OPENCHIME_S3_REGION",         "OPENCHIME_S3=s3://…/bucket?region=<region>" },
    { "OPENCHIME_ATTACH_MAX_AGE_DAYS", "a constant: attachments are kept" },
    { "OPENCHIME_EVICT",             "a constant: on, on local disk" },
    { "OPENCHIME_EVICT_GRACE_HOURS", "a constant, 24" },
    { "OPENCHIME_DB_RESERVE_MB",     "a constant, 256" },
    { "OPENCHIME_PRESSURE_MB",       "a constant, 512" },
    { "OPENCHIME_MAINT_BATCH",       "a constant, 64" },
    { "OPENCHIME_AUDIT_MAX_DAYS",    "a constant, 365" },
    { "OPENCHIME_MAINT_INTERVAL_MS", "a constant, five minutes" },
    { "OPENCHIME_SCHED_TICK_MS",     "a constant, fifteen seconds" },
    { "OPENCHIME_ENROLL_CODE_FILE",  "the enrollment code is in the log" },
    { "OPENCHIME_ENROLL_WAIT_SECS",  "a constant: one attempt at first start, then each boot; a managed box waits two minutes for its claim" },
    { "OPENCHIME_ENROLL_TICKET",     "renamed OPENCHIME_MANAGED_TICKET" },
    { "OPENCHIME_AUDIO_ADVERTISE_PORT", "renamed OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT (a managed box's)" },
    { "OPENCHIME_AUDIO_TOKEN_PREFIX",   "renamed OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX (a managed box's)" },
    { "OPENCHIME_CALL_MAX",          "a constant, 10; development mode reads OPENCHIME_DEV_CALL_MAX" },
    { "OPENCHIME_TTS_LANG",          "the binary carries one language" },
    { "OPENCHIME_TTS_QUEUE",         "a constant, 256" },
    { "OPENCHIME_TTS_IDLE_SECS",     "a constant, 300" },
    { "OPENCHIME_TTS_RATE",          "a constant, 60 a minute" },
    { "OPENCHIME_STT_QUEUE",         "a constant, 64" },
    { "OPENCHIME_STT_IDLE_SECS",     "a constant, 300" },
    { "OPENCHIME_STT_RATE",          "a constant, 60 a minute" },
    { "OPENCHIME_STT_MAX_SECS",      "a constant, 30: the model's limit" },
    { "OPENCHIME_SUMMARY_URL",       "OPENCHIME_SUMMARY=cloud:<url>,<model>" },
    { "OPENCHIME_SUMMARY_MODEL",     "OPENCHIME_SUMMARY=cloud:<url>,<model>" },
    { "OPENCHIME_TEST_PASSWORD_AUTH",    "removed: a password is taken only on the sign-in page; tests sign in through it (tests/test/testsignin.h)" },
    { "OPENCHIME_DEMO_PASSWORD_FRAMES",  "removed: a password is taken only on the sign-in page; tests sign in through it (tests/test/testsignin.h)" },
    { "OPENCHIME_BOOTSTRAP_USERS",       "renamed OPENCHIME_DEV_USERS (OPENCHIME_MODE=development)" },
    { "OPENCHIME_FILE_PAGE",             "renamed OPENCHIME_DEV_FILE_PAGE (OPENCHIME_MODE=development)" },
    { "OPENCHIME_UNFURL_ALLOW_PRIVATE",  "nothing read it: the unfurl fetcher never reaches a private address" },
    { "OPENCHIME_TEST_OS_ROOTS",         "nothing read it: the operating system's roots, with OPENCHIME_EXTRA_CA beside them" },
    { "OPENCHIME_DEMO_USERS",            "renamed OPENCHIME_DEV_USERS (OPENCHIME_MODE=development)" },
    { "OPENCHIME_DEMO_FILE_PAGE",        "renamed OPENCHIME_DEV_FILE_PAGE (OPENCHIME_MODE=development)" },
    { "OPENCHIME_DEMO_CALL_MAX",         "renamed OPENCHIME_DEV_CALL_MAX (OPENCHIME_MODE=development)" },
    { "OPENCHIME_DEMO_CONNS_PER_IP",     "renamed OPENCHIME_DEV_CONNS_PER_IP (OPENCHIME_MODE=development)" },
    { "OPENCHIME_DEMO_MAINT_MS",         "nothing read it: the maintenance pass runs every five minutes" },
    { "OPENCHIME_DEMO_SCHED_MS",         "nothing read it: scheduled messages are swept every fifteen seconds" },
    { "OPENCHIME_DEMO_PRIVATE_UNFURL",   "nothing read it: the unfurl fetcher never reaches a private address" },
    { "OPENCHIME_DEMO_OS_ROOTS",         "nothing read it: the operating system's roots, with OPENCHIME_EXTRA_CA beside them" },
    { "OPENCHIME_TEST_AUDIO",            "renamed OPENCHIME_DEV_AUDIO (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_MIC_LEAD_MS",      "renamed OPENCHIME_DEV_MIC_LEAD_MS (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_MIC_ECHO",         "renamed OPENCHIME_DEV_MIC_ECHO (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_CAPTURE",          "renamed OPENCHIME_DEV_CAPTURE (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_SCREEN_GONE_MS",   "renamed OPENCHIME_DEV_SCREEN_GONE_MS (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_VIDEO_CAP_MS",     "renamed OPENCHIME_DEV_VIDEO_CAP_MS (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_CALL_TIMERS",      "renamed OPENCHIME_DEV_CALL_TIMERS (OPENCHIME_MODE=development)" },
    { "OPENCHIME_TEST_SUFFIX",           "renamed OPENCHIME_DEV_SUFFIX (OPENCHIME_MODE=development)" },
    { "OPENCHIME_SUFFIX",            "the service suffix is built in; a client in development mode reads OPENCHIME_DEV_SUFFIX" },
    { "OPENCHIME_RECOVER_MB",        "nothing read it" },
    { "OPENCHIME_BLOB_BACKEND",      "OPENCHIME_S3 set is S3; unset is local disk" },
    { "OPENCHIME_STATE",             "the TUI keeps its state in the credential store (ARCH-88)" },
    { NULL, NULL }
};
