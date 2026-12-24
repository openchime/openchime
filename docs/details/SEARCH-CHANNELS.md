# Search channels

How a search becomes a place: a channel whose contents are what its query
finds, that sits in the channel list beside the others and gains new matches as
they are posted (REQ-401, REQ-402, ARCH-140). Built: the daemon
(`libs/openchimed/src/ocd/dbwriter.search.c` makes them and matches new messages,
`libs/openchimed/src/ocd/dbwriter.history.c` reads them, `libs/openchimed/src/ocd/netloop.search.c` tells
their members), and both clients.

## 1. What one is

A `channels` row of kind `search` and a `search_channels` row holding its query,
its scope and its creator ([SCHEMA.md](./SCHEMA.md) §3de). Its contents are never
stored: reading it runs its query, so a new one comes with its history at no
cost, and what it shows cannot disagree with what search finds.

**Two scopes, fixed when it is made.**

- **Public** (`OCW_SEARCH_SCOPE_PUBLIC`): it matches public channels only, which
  everyone can read anyway, so it may take members, added as to any channel, and
  all of them see the same contents.
- **Personal** (`OCW_SEARCH_SCOPE_PERSONAL`): it also matches its creator's private
  channels and DMs, so it is its creator's alone: adding anyone is refused
  `SEARCH_PERSONAL`.

A scope never changes. Changing it would make two members of one channel see
different messages, and adding someone would need a warning about what they
could not see. With fixed scopes there is no filtering per viewer anywhere.

**What it never shows.** An encrypted DM's messages (the daemon does not hold
their words) and a call's chat. Nothing of a channel its members cannot read:
by construction, since a public one reads public channels and a personal one
has its creator alone, not by a filter. A placeholder for a match one cannot see
was rejected: even an empty one says that a conversation on a topic exists, and
roughly when.

## 2. Reading it

The existing history frames, unchanged: a backfill or a page of a search
channel answers with its own notices and what its query matches within its
scope, newest page first, older by scrolling back. A matched message comes as the
search channel's own, at its top level: its replies are found in its own
conversation. Deleted messages are left out, because the read is the query.

## 3. The query, and one probe a message

The query is read as search reads typed words (REQ-080): each word quoted,
every one required, a name also matching its mentions. It is at most 512 bytes,
and a query that finds no words is refused `SEARCH_QUERY`.

FTS5 is the one matcher, on the write path too. When a message or a reply is
stored, each search channel whose scope could hold its conversation asks the
index about that one row: `messages_fts MATCH ? AND rowid = ?`. A match is sent
to the search channel's members as a `BROADCAST` into it, at once. A C scanner
approximating FTS5 would be a second matcher that cannot agree with it, which is
what ARCH-89 and ARCH-103 rule out.

## 4. What it refuses

It is a lens, not a room: a post or a reply into it is refused `SEARCH_CHANNEL`,
and so are rename, topic, visibility and archive. It may be left, and a public
one invited to. The clients offer no composer.

## 5. Changing its query

Its creator alone (`SET_SEARCH_QUERY`; anyone else is refused `FORBIDDEN`). The
change is a notice in it, from the workspace, "@ana changed this channel's search
to "...".", since what everyone in it sees changes for a reason none of them
did. Its members are sent `SEARCH_CHANNEL_INFO` again.

## 6. Limits and the sidebar

A person holds at most 20 (`SEARCH_LIMIT`). Its unread badge is off: a broad
query would light it for everything and teach people to ignore badges. In the
clients it has a magnifier where a channel has `#`, and its query and scope on its
About tab, where its creator edits the search. Starred channels and custom
sections (REQ-234) take it as they take any channel.

## 7. Tests

- `tests/test/netloop.c`: both scopes' contents, by a page and by backfill; a
  new match sent into both; the post, archive and second-member refusals; the
  query changed by its creator alone, with its notice; the cap of 20; its query
  told at sign-in.
- `tests/test/migrate.c`: the rebuild of `channels` on a database with rows in it.
- `tests/nightly/search.c` (`search_channel_app`): saving a search as either scope,
  reading it, a live match, and editing its search, in the desktop client.
