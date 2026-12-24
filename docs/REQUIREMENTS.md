# OpenChime — Requirements

This document is a **target-state specification**, written in descriptive
present-perfect ("the system has supported X") as a *contract* — the form the
finished system is required to take.

**It does not track status.** Which requirements are built, partly built or
missing is the job of the [issue tracker](https://github.com/openchime/openchime/issues),
which is the project's only issue list and the place priority is expressed —
this document says *what*.

Sections 1–14 cover the chat core: messaging, auth, roles, channels, DMs,
reactions, threads, search, presence and typing, notifications, attachments
and media (calls, screenshare, video messages, read-aloud, voice input,
summaries), encrypted DMs, integrations, security, platform support, and compliance. Section 15 collects
the cross-client UI-parity requirements a competitive analysis against Slack and
Pumble surfaced; Section 16 records what the product deliberately excludes.

This document is technical scope only. **Deployment topology is an
architectural concern and is tracked here** — the two deployment models
(self-hosted and managed, ARCH-76) and the services a self-hosted box turns on determine
what a given deployment does and does not do, so requirements state which
models they apply to. Pricing and go-to-market decisions remain out of scope
and are not tracked in this repository; licensing is [docs/details/LICENSING.md](./details/LICENSING.md)'s. Technical design decisions —
*how* a requirement below has been implemented — live in
[ARCHITECTURE.md](./ARCHITECTURE.md) and are cross-referenced by `ARCH-N` id
where one exists.

**Conventions.**
- Each requirement carries a stable identifier of the form `REQ-NNN`.
  Identifiers were first assigned in increments of 10 at the start of each
  subsection and by 1 within it. A requirement added later takes the next free
  number (or, rarely, a letter suffix such as `REQ-036a`) and is placed in the
  subsection it belongs to, so numbers are not in order across the document
  and nothing is ever renumbered.
- Requirements are written in present-perfect tense, as a factual statement
  of what the finished system does — not as a to-do or a design rationale.
  Rationale, when it matters, is a separate sentence after the requirement.
- "The system" refers to the daemon and a client jointly. "The daemon" and
  "the client" are used when a requirement applies to only one side.
- "Tenant" refers to one organization's workspace — one daemon, one SQLite
  database (ARCH-4) — in either deployment model (ARCH-76).
  "Organization" and "tenant" are used interchangeably.
- "Deployment model" means one of the two shapes defined in ARCH-76:
  **self-hosted** (the operator runs the daemon and owns all message data, and
  turns on, one by one, whichever OpenChime-operated services ARCH-76 lists it
  wants, or none) and **managed** (OpenChime operates the daemon and those
  services). A requirement that applies to one model, or only where a service
  is on, says so.
- Cross-references cite the implementing decision as `(ARCH-N)`.

---

## Table of contents

1. [Tenancy, Identity, and Access](#1-tenancy-identity-and-access)
2. [Messaging](#2-messaging)
3. [Delivery and Reliability](#3-delivery-and-reliability)
4. [Presence and Real-Time State](#4-presence-and-real-time-state)
5. [Notifications](#5-notifications)
6. [Attachments and Media](#6-attachments-and-media)
7. [Integrations](#7-integrations)
8. [Security Posture](#8-security-posture)
9. [Client and Platform Support](#9-client-and-platform-support)
10. [Infrastructure and Resource Constraints](#10-infrastructure-and-resource-constraints)
11. [Rich Text and Message Composition](#11-rich-text-and-message-composition)
12. [Message Organization and Retrieval](#12-message-organization-and-retrieval)
13. [User Profiles](#13-user-profiles)
14. [Compliance and Data Governance](#14-compliance-and-data-governance)
15. [Client Experience and UI Shell](#15-client-experience-and-ui-shell)
16. [Explicitly Out of Scope](#16-explicitly-out-of-scope)

---

## 1. Tenancy, Identity, and Access

### 1.1 Tenant Discovery and Resolution

- **REQ-010.** The client has collected a **workspace** (the tenant's
  address) and the user's **email** at sign-in, and has resolved the workspace
  to a daemon address by plain DNS before opening a connection — with no
  resolution *service* involved in any deployment model (ARCH-14/76). A
  workspace given as a full domain (e.g. `chat.acme.com`) — a self-hosted
  box on the operator's own DNS — has
  resolved via SRV records plus optional `.well-known` metadata — the document
  being `https://<domain>/.well-known/openchime`, a flat JSON object, fetched
  with a verified certificate chain or not at all (ARCH-10/14), carrying a
  `port` and optionally the daemon's certificate fingerprint; a workspace
  given as a bare name (e.g. `acme`) — a managed workspace, or a self-hosted
  one that took a name under the service suffix — has had the
  service's known DNS suffix appended client-side (`acme` →
  `acme.workspace.openchime.io`) and then resolved by ordinary DNS. In every case
  the mapping has lived in static DNS records, so no lookup has reached an
  OpenChime-operated service. The
  email has been used only to drive the OIDC login (REQ-020), not to derive
  the workspace.
- **REQ-011.** Resolution failure (the workspace name does not resolve in DNS,
  no SRV record, malformed `.well-known` metadata — a document served where one
  belongs that is not this one, told apart from no document at all) has produced a distinct,
  user-facing error rather than being conflated with an authentication or
  network failure, since the user has needed to know which of "this org
  doesn't exist," "the org is unreachable," and "your login failed" applies.

### 1.1a Multiple Workspaces

- **REQ-012.** A client has remembered every workspace the user has signed into
  on that device — the address they typed, the account they used, and when they
  last used it — so that returning to a workspace has never required retyping
  its address or re-resolving it by hand. Forgetting a workspace has removed its
  stored credentials and its entry, so that "forget" has left nothing of that
  workspace on disk (a client caches no history, REQ-201).
- **REQ-013.** Every client has offered a **workspace switcher** with the same
  shape across platforms: the remembered workspaces, an indication of unread
  activity and connection state for each, and an always-present entry for
  signing in to another workspace ("Sign in to a new workspace" in the TUI, "Add a
  workspace" in the graphical client). Switching has been possible at any time without restarting
  the client.
- **REQ-014.** A client has held sessions to **several workspaces at once**, so
  that activity in a workspace the user is not currently looking at has still
  arrived and been counted as unread — the switcher has therefore shown live
  unread state rather than state as of the last visit. Each workspace's
  connection, credentials and model have stayed isolated from
  every other's; nothing has crossed between them (REQ-040).
- **REQ-015.** Per-workspace view state — the focused channel, scroll position,
  and a partly-typed message — has survived switching away and back, so that a
  switch has not discarded work in progress. The partly-typed message belongs to
  the workspace it was typed in: a client writes it as that workspace's draft (or
  keeps it with that workspace's state) before the switch takes effect, and shows
  the arriving workspace's own draft, never the text left in the box. Channel ids
  are per-workspace and collide across workspaces, so text carried over would be
  saved into an unrelated workspace's channel (REQ-014).

### 1.2 Authentication

- **REQ-020.** The system has authenticated a user through the
  **identity sources** its deployment enables (ARCH-19, ARCH-55,
  [AUTH.md](./details/AUTH.md)): **local** (daemon-managed username+password), the
  **relay** (social login via the project's central service), or a **direct
  connection** to an OIDC provider the operator names (REQ-027). Local accounts
  and direct connections depend on no project-operated service, so a self-hosted
  box that is not connected has used either; the relay is one of the OpenChime
  services (ARCH-76), so a connected self-hosted box has added it by turning it
  on; managed deployments have used the relay or a direct connection to
  the customer's own provider. A deployment has enabled more than one source
  together. Through every source the login has been a client-driven browser flow using
  platform-native auth session APIs — `ASWebAuthenticationSession` on iOS/macOS,
  a loopback redirect on desktop — with PKCE; for local accounts, on the
  daemon's own sign-in pages ([AUTH.md](./details/AUTH.md) §8.10), and from a terminal with no
  browser of its own, by a device code entered on those pages from any device
  ([AUTH.md](./details/AUTH.md) §8.11). The daemon has advertised its
  enabled sources to the client before authentication.
- **REQ-021.** The system has supported OIDC login against Microsoft Entra
  ID and Google Workspace as identity providers. For relay sign-ins, provider
  integration has lived in the central service (ARCH-56); a direct connection
  (REQ-027) to Google or Entra is handled by the daemon itself, which knows
  their issuers and claims (`tid`, `hd`, `oid`, Entra's `xms_edov`).
- **REQ-022.** The system has supported Apple Sign-In, required for iOS App
  Store compliance for any app offering third-party login. The system has
  not supported Facebook login. (Also brokered by the central service.)
- **REQ-023.** The daemon has established a session only against a verified
  credential appropriate to the source, rejecting a connection outright on any
  mismatch without partial trust (ARCH-19): through the **relay**, an ES256 JWT
  re-issued by the central service, verified against the keys the central service publishes (and any key
  pinned beneath them) with the algorithm pinned to `ES256` plus `iss`/`aud`/`exp` checks (ARCH-56/57) — on
  this path the daemon has not validated raw *provider* JWTs or fetched provider
  JWKS itself; through a **direct connection**, the provider's own
  ID token, which the daemon has obtained as the relying party and validated
  against that provider's published keys; with **local** accounts a
  username+password checked against the stored Argon2id hash (ARCH-59).
- **REQ-024.** In local mode the daemon has managed accounts itself: passwords
  hashed with Argon2id and never stored in the clear, the first owner
  bootstrapped from a one-time setup token, further users created by invite
  token, and repeated failed attempts rate-limited (ARCH-59). No OpenChime
  client has collected a password: signing in, signing up with an invitation and
  changing a password have happened on the daemon's own pages, in the browser,
  and a sign-in has ended with the client holding an ID token the daemon signed
  ([AUTH.md](./details/AUTH.md) §8.10). An owner or admin has been able to reset a local account's
  password by a one-time link, good for a day and spent once, optionally clearing
  its second step ([AUTH.md](./details/AUTH.md) §2). This mode has required no external identity
  provider and has functioned air-gapped.
- **REQ-025.** For a relay sign-in (REQ-020) the maintainer's central service has held the
  provider app credentials and re-issued a workspace-scoped identity token that
  the daemon trusts; self-hosted deployments have reached it through a relay so
  their users get social login without registering provider apps, and the client
  (not the central service) has carried the token to the daemon (ARCH-56).
- **REQ-026.** An owner/admin has been able to create a **shareable invite link**
  — a multi-use, expirable invite URL — in addition to the single-use per-user
  invite token (REQ-024/033), and has managed outstanding invites: listing
  pending ones, setting an expiry and a target role, and revoking one before it
  is redeemed. The link has resolved to the same account-creation path as a token
  (ARCH-59), so it has granted no capability a token does not.
- **REQ-027.** An organization has been able to point the daemon **directly at its own
  OIDC identity provider** — a **bring-your-own-IdP** connection in which the
  daemon is the relying party (ARCH-55) and no project-operated service takes
  part in the login — beside, or instead of, OIDC brokered through the
  project's central service (REQ-020/025). The system has **not** supported
  **SAML 2.0**, and that is a deliberate exclusion — so an organization whose
  procurement mandates SAML is unserved. The ARCH-55-consistent path, were it
  ever wanted, is central terminating SAML and re-issuing the same ES256 JWT (a
  concern of central's, not the daemon's).

  **The exact position, stated so it is never inferred from a tick in a table:**

  | | Slack | Pumble | **OpenChime** |
  |---|---|---|---|
  | SAML 2.0 | from Business+ | top tier only | **not supported** — a deliberate exclusion |
  | OIDC / social login | yes | OAuth2, top tier | **yes**, brokered by the central relay (ARCH-56/57) |
  | Bring-your-own IdP, direct to the server | yes | yes | **yes** (ARCH-55) — the daemon as relying party to the operator's own OIDC provider |
  | Providers reachable | any IdP | any IdP | Google, Entra and Apple through the relay (REQ-021/022); any OIDC provider (Google and Entra included) through a direct connection |

  Two consequences follow. An RFP requiring SAML 2.0 disqualifies this system
  outright. And the relay is not equivalent to their SSO: it costs a self-hoster
  a login-time dependency on the project and gives the project visibility into
  who signs in to which workspace ([AUTH.md](./details/AUTH.md) §3.4). The direct connection is what
  removes both.
- **REQ-028.** In a deployment using OIDC — brokered or direct — an identity the
  workspace has not seen has joined only when its operator allowed it: by a
  configured rule naming an owner's address, an owner's exact provider subject,
  an organization's tenant at the provider, or a verified email domain, or by an
  invitation an owner or admin
  bound to that address. Every rule on an address has required the provider to
  have verified it, and the default has been to refuse. The decision has been the
  daemon's, which owns the `users` table; the central service has held no member
  list (REQ-040). A refusal has been distinguishable to the client from a bad
  credential, and audited ([AUTH.md](./details/AUTH.md) §8.4).
- **REQ-029.** A brokered or direct sign-in has been usable only by the client
  that began it, and only once: the client has held a secret the browser never
  carried, and the daemon has refused a token or code presented without it, or
  presented a second time. A token captured from the redirect, from browser
  history, or by another account on the same machine has granted nothing
  ([AUTH.md](./details/AUTH.md) §8.2).

### 1.3 Authorization and Roles

- **REQ-030.** Every user in a tenant has held exactly one tenant-level role
  at a time: **owner**, **admin**, **moderator** (REQ-371) or **member**, stored
  as a `role` column on `users` and enforced in the DB-writer handlers (ARCH-60,
  ARCH-128). A tenant has had at
  least one owner at all times; the system has refused an action that would
  remove or demote the last owner.
- **REQ-031.** Channel membership has been independent of tenant role: a
  member has belonged to zero or more channels, and only channel members
  have been able to read or post in a channel that is not public. Membership
  has been stored in the `channel_members` table, with `channels.is_public`
  gating read/post on non-public channels (ARCH-50).

  **Tidying up.** The daemon has recorded when each member last opened each
  channel, so it is the same on every device. A member with joined channels
  not opened for 30 days has been offered, at most once a session, to tidy
  them up: a list of those channels, all ticked, left or muted together. Later
  has hidden the offer for 30 days. Only channels the member could leave have
  been listed: no DMs, and none they are in only through a group
  ([SCHEMA.md](./details/SCHEMA.md) §3cl).
- **REQ-032.** A user has been able to edit or delete only their own
  messages, with one exception: an owner, admin or moderator (REQ-371) has been
  able to delete (not edit) any message in a channel they belong to, for
  moderation purposes. Deletion by a non-author has been distinguishable in the
  message record from self-deletion via the `messages.deleted_by` column
  (REQ-052), with the gate enforced in the delete handler (ARCH-60).
- **REQ-033.** Only an owner or admin has been able to remove a member from
  the tenant; who may invite people to it has been the workspace's
  configuration, owners and admins by default (REQ-374). Channel-level
  invite/remove for private channels
  has been available to any existing member of that channel, not gated to
  admins. Both gates have been enforced in the DB-writer handlers (ARCH-60).
  Removal has deactivated a member and deleted nothing anyone said: every
  message, file, reaction and pin, and every DM and group DM they were in, has
  stayed readable by everyone who could read it, with the removed member shown
  **(deactivated)** and their avatar dimmed; opening a DM with them again has
  found the same conversation. What removal has taken is the account's reach:
  sign-in, sessions, devices and pushes, webhooks, scheduled messages, and any
  new conversation or channel with them.
  An invitation has been by **email address** where the workspace signs people in
  through a provider — bound to the address and spent by its first verified
  sign-in — and by **one-time token** where it has local accounts; the client has
  offered each only where the workspace can redeem it, and the daemon has refused
  an address-bound invite where no source could ever spend it. In every
  deployment model the inviter has been shown the invitation as **copyable
  text**: the workspace address, how to sign in (the provider and the invited
  address, or the token) and when it expires.
- **REQ-371.** A workspace has had a **moderator** role, between admin and
  member. A moderator has been able to delete another person's message,
  remove people from a channel (not from the workspace), and resolve reports
  (REQ-372). A moderator has not been able to change anyone's role or invite
  people to the workspace. Owners and admins have kept everything a moderator
  may do, and only they have appointed or removed moderators (ARCH-128).
- **REQ-372.** Any member has been able to **report a message** in a
  conversation they can read, other than their own, with a reason from a fixed
  list (spam, harassment, inappropriate, other) and an optional note.
  Moderators, admins and owners have seen the open reports and resolved each
  as "action taken" or "dismissed", with a note. Filing and resolving have both
  been in the audit log's moderation family. The reported person has never been
  told who reported them.
- **REQ-373.** A report of a message in a **private channel or a DM** has
  carried a copy of only that message and its sender, so the moderator who
  resolves it sees what was reported and nothing else from the conversation,
  without being in it.
- **REQ-374.** Who may **create public channels**, who may **create private
  channels** and who may **invite people to the workspace** have each been the
  workspace's configuration: everyone, moderators and up, or admins and up.
  The defaults have matched what came before (anyone creates either kind of
  channel; owners and admins invite), so an upgrade has changed nothing.
  Clients have been told the three and offered only what a person may do; the
  daemon has refused the rest.
- **REQ-396.** A channel has been made with its topic and description, both
  optional, set in the step that makes it. In the desktop app the new channel
  then opens with Add people showing, as Slack's does, so the people it is for
  can be added straight away, or the step skipped
  ([PROTOCOL.md](./details/PROTOCOL.md) §5.7).
- **REQ-426.** A channel has been able to **start from a template**: the
  desktop app's create-channel form has offered six built in (Project, Help
  requests, Team, Announcements, Bug triage and Onboarding) beside Blank. A
  template has filled the topic and description, still editable, and once the
  channel was made has done the rest through the same requests a person would
  use: pinned its message, and where it has them, added its bookmarks and
  limited who may post. Templates of
  a workspace's own have been out of scope.
- **REQ-397.** A channel has kept its standing links as bookmarks, in order,
  beside its tabs: up to 32 titled web addresses or permalinks to a message or
  a file. Everyone in the channel has seen them and every change to them; its
  managers, admins and owners have added, edited, moved and removed them, and
  nobody has while it is archived. A web address has said where it goes before
  it opens ([PROTOCOL.md](./details/PROTOCOL.md) §5.7b). Up to five links to
  a message or a file have been shown as **tabs** beside the channel's own,
  each showing it there; a web address has stayed a bookmark, which opens it in
  fewer steps. The same people have been able to hide the Files and Pins tabs for
  the channel.
- **REQ-034.** Each channel has carried an optional human-set **topic/
  description** — a short line shown in the channel header — set by a channel
  member. It is metadata on the channel, distinct from the channel name
  (ARCH-93, [PROTOCOL.md](./details/PROTOCOL.md) §5.7a).

  Beside the topic, a channel has also carried a **long-form description** — its
  purpose, its norms, the links it keeps coming back to — which the one header
  line cannot hold. Any member may set it, on the same reasoning; it is up to
  1,000 bytes, may run to several lines, and is shown in the channel's About. It
  is readable by exactly the people who may read the channel (ARCH-93).
- **REQ-035.** A channel has been **archivable** by an owner or admin, or by one
  of the channel's managers (REQ-036b): an
  archived channel has become read-only and hidden from the default channel list
  while its history remained searchable and retrievable (REQ-031/080), and it has
  been restorable. Archiving (reversible) is distinct from deletion, which is not
  offered for channels holding history. Read-only has held for **every** writer,
  the incoming webhook included: no message, reply, edit, reaction, pin or vote
  has landed in one, and nothing has moved into or out of one. Deleting a
  message has stayed allowed, so something that must go can still be removed; a
  member has kept an archived channel in their
  list, and the way back (ARCH-93, [PROTOCOL.md](./details/PROTOCOL.md) §5.7a).
- **REQ-036a.** A channel's **visibility has been changeable** by an owner/admin —
  public to private and back — without touching its membership or its history.
  **Mechanism (ARCH-93):** two ops (`OCW_CHUP_PRIVATE` / `OCW_CHUP_PUBLIC`)
  rather than one toggle, so the request names a target state and two admins acting
  at once cannot flip it twice. No membership surgery in either direction: read
  access is already `is_public=1 OR is_member`, so **private** pins the audience to
  the people who actually joined (browsers lose access, and it leaves the directory),
  and **public** adds nobody — membership is a subscription, not permission.
  **The directions are not symmetric, and the product says so.** Private only
  narrows; public retroactively exposes everything said while the channel was
  private, which flipping it back does not undo. The client confirms that in those
  words, and the daemon audits the two as distinct actions so an audit reader can see
  which way it went without opening the row.
- **REQ-036.** A channel has been **renamable** by an owner/admin, or by one of the
  channel's managers (REQ-036b), the rename applying everywhere the
  channel is shown without breaking membership, history, or permalinks (REQ-232).
  The name is distinct from the topic (REQ-034). A rename keeps the channel id
  and is refused on a name already taken (ARCH-93).
- **REQ-036b.** A channel has had **managers**: members who run it. The person who
  created a channel has been its first manager; any of its managers, an admin or
  an owner has been able to name another member of the channel a manager, and to
  take the role from any manager, the creator included. Managers are peers: none
  outranks another. Leaving the channel, or being removed from it, has ended the
  role, and rejoining has not restored it. A channel has been able to have no
  managers — every channel made before the role existed starts with none — and
  its owners and admins have managed it then as always. A manager has renamed,
  archived and unarchived the channel (REQ-035/036); its visibility (REQ-036a)
  has stayed with owners and admins, and its topic, description, membership and
  webhooks with every member, as before (ARCH-134).
- **REQ-398.** A channel has been able to let only its managers, admins and
  owners post in it, as an announcements channel needs, set and lifted by the
  same people who rename it. Anyone else's message, thread reply or message
  moved into it has been refused; reactions and pins have not, nor has a post
  through an incoming webhook. A person who may not post has been told so in
  place of the composer, and nothing they typed has been sent or shown as
  typing ([PROTOCOL.md](./details/PROTOCOL.md) §5.7a).
- **REQ-037.** A deployment has been able to admit **guest accounts** — users
  restricted to one channel (single-channel guest) or an explicit set
  (multi-channel guest) rather than the whole tenant — created and scoped by an
  owner/admin. A guest has been an ordinary user (REQ-030) whose channel
  membership (REQ-031) is the whole of their reach: they have seen no channel they
  were not added to and have not browsed the directory (REQ-038).
- **REQ-038.** A user has been able to **browse the tenant's public channels** —
  a searchable directory of joinable channels they are not yet a member of — and
  join one directly, so discovering a channel has not required an invitation.
  Private channels (REQ-031) have never appeared in the directory.

### 1.4 Multi-Tenant Data Isolation

- **REQ-040.** No query path in the daemon has been able to return data
  belonging to a different tenant, because each tenant has run as a
  separate daemon process against a separate SQLite database file with no
  shared connection or shared query surface (ARCH-4). Isolation has
  therefore been a property of the deployment topology, not of a
  tenant-ID filter inside shared queries.
- **REQ-041.** **A tenant's messages have been stored only by that tenant's own
  daemon, and by default have gone nowhere else — in any deployment model
  (ARCH-76).** Every message a tenant sends, stores, backfills, or searches has
  been handled by that tenant's own daemon and database (REQ-040), which has been
  the only store of record for it: no OpenChime-operated service has held a
  tenant's message history, whether the deployment was self-hosted, with any
  services on or none, or managed. With nothing configured, no shared, always-on runtime component has
  sat in the message/data path and message content has left the daemon only
  toward that workspace's own members (apart from the URLs unfurling fetches,
  below). Workspace resolution has
  been plain DNS (REQ-010, ARCH-14), so the name-to-daemon-address mapping has
  lived in static DNS records rather than in a resolution service, and no lookup
  traffic has reached the project.

  **Content has left the daemon for a third party only where the tenant
  configured it to.** Cloud summaries (REQ-313, `OPENCHIME_SUMMARY=cloud:…`)
  send the messages being summarised to the hosted model the operator named, and
  compliance capture (REQ-276) and send-time DLP (REQ-277) hand message content
  to an endpoint the tenant named. That has been the tenant's decision, made per
  workspace, visible in its configuration and off until made; it has never been
  a property of the deployment model, and the daemon has remained where the
  message is stored whatever inspected it on the way in. One thing does leave by
  default: unfurling (REQ-222) is always on, so the daemon fetches each URL a
  message contains from the host it names — the URL, not the rest of the
  message's text. The guarantee is therefore about
  **storage and default behaviour**: where messages live, and that nothing reads
  them unless the tenant said so — not that content can never be inspected.

  A **self-hosted** deployment with services on has additionally depended on
  the OpenChime-operated services it turned on (ARCH-76). Each of these has brokered only
  **identity, notification, discovery, or provisioning metadata**: which user
  signed in to which workspace, that a notification is due and for whom, which
  integrations exist, which accounts to provision. **None has carried message
  content, and none has sat in the message path**, so turning a service on has
  not, by itself, moved any message content: a box with services on has held
  exactly the same data-sovereignty guarantee as one with none — it has traded
  independence of *availability* (those functions stop when the project's
  services are unreachable) for capability, and message content has stayed
  subject to the tenant's own configuration and nothing else.

  A **self-hosted** deployment with every service off has depended on no
  OpenChime-operated service at all at runtime, at the cost of what those
  services do — most visibly mobile push (REQ-133). A **managed** deployment has run the same daemon
  with the same per-tenant isolation, operated by the project.

  So multi-tenant *data* isolation has been unconditional across both
  models; what has varied between them is only which non-message functions a
  deployment has delegated.

### 1.5 Workspace Administration

  **One exception, and it is opt-in:** email a workspace has had central receive
  (REQ-410). Central has encrypted each message on receipt to the workspace's mail
  key, kept only that, carried it to the daemon encrypted, and deleted it once the
  daemon answered for it, or after 72 hours.
- **REQ-042.** A workspace has had **workspace-level settings and branding** —
  the workspace display name and icon, a set of default channels new members
  auto-join, and the tenant's join/invite policy — shown wherever the workspace
  is presented (the switcher, REQ-013; the client header). **Workspace settings
  are the daemon's configuration** (ARCH-127): set by whoever runs it — the
  control plane for a managed workspace, the operator for a self-hosted one —
  never from inside the app, and told to every client read-only.

  **The workspace speaks for itself,** as configuration rather than an
  in-app setting: a new member is sent its welcome
  (`OPENCHIME_WELCOME_MESSAGE`), and it posts notices where it is told to — a
  member joined (`OPENCHIME_NOTICE_MEMBER_JOINED`), a public channel created
  (`OPENCHIME_NOTICE_CHANNEL_CREATED`), a channel's name, description,
  visibility or archived state changed, in that channel
  (`OPENCHIME_NOTICE_CHANNEL_CHANGES`). A person is always told, in their DM
  with the workspace, when someone adds them to a channel or a group or
  changes their role. These come from the workspace's own sender, never a
  person; they notify nobody and count as unread for nobody.
- **REQ-043.** An owner/admin has had an **administration console** distinct from
  the ordinary chat surface: a sortable member table with bulk actions (role
  change, remove — REQ-030/033), a channel-management view
  (archive/unarchive/rename/visibility — REQ-035/036/036a), and workspace usage figures building on the storage and audit
  surfaces already present (REQ-214/251).

---

## 2. Messaging

### 2.1 Core Messaging

- **REQ-050.** Every message has belonged to exactly one channel or one
  direct-message conversation, has recorded its author, and has recorded a
  server-assigned timestamp distinct from any client-supplied send time.
- **REQ-400.** A DM or group DM has been able to become a private channel
  when everyone in it agrees: any of them proposes a name, the others agree or
  decline, and one decline ends it. Its history, pins and threads have stayed
  with it, its proposer has been its first manager, and each step has been said
  in the conversation. An end-to-end DM has not been turned into a channel
  ([PROTOCOL.md](./details/PROTOCOL.md) §5.12).
- **REQ-051.** A user has been able to edit their own message after sending
  it. An edited message has carried a visible "edited" marker and has
  retained its original send timestamp and position in history. The workspace's
  configuration may limit it (`OPENCHIME_EDIT_WINDOW`: `never`, or seconds
  after sending; by default always), which the daemon enforces and clients
  are told.

  **Earlier versions.** Each edit has kept the text it replaced, and anyone
  who can read the message has been able to open them from its "edited"
  marker: newest first, each with when it was replaced, and the words each
  edit took out and put in. Earlier versions are part of the message, not
  messages of their own: they are not searched, notified or counted unread,
  and they go when the message is deleted for good
  ([SCHEMA.md](./details/SCHEMA.md) §3cn).
- **REQ-052.** A user has been able to delete their own message after
  sending it, within the window the workspace's configuration sets
  (`OPENCHIME_DELETE_WINDOW`, by default always); an admin's or owner's
  delete of someone else's message (REQ-032) is never limited. Deletion has produced a tombstone record (author, timestamp,
  and thread linkage preserved; body removed) rather than removing the row,
  so that thread reply counts and quoted references have not broken.
  A tombstone has also dropped everything that hung off the body — its
  reactions, its pins, and **its attachments**. For two minutes the person who
  deleted a message has been able to **restore** it, body, files and reactions
  back in place (files the storage sweep has already reclaimed excepted;
  [PROTOCOL.md](./details/PROTOCOL.md) `RESTORE`, [SCHEMA.md](./details/SCHEMA.md) migration 0052, [PRIVATE-DM.md](./details/PRIVATE-DM.md) for an
  encrypted DM, ARCH-78).

  **Recovering files.** After that, a deleted message's files have been kept
  for `OPENCHIME_FILE_RECOVERY_DAYS` (30 by default; 0 reclaims them as
  before) under Files, **Recently deleted**. Their uploader, whoever deleted
  the message, and owners and admins have been able to restore one, which
  posts it again as a new message in its channel by the person restoring it,
  since the original is a tombstone. Files removed by retention or a channel
  purge have not been kept ([SCHEMA.md](./details/SCHEMA.md) §3cq).

- **REQ-053.** Full message history has had no retention cutoff or paid-tier
  history cap of the kind Slack's free tier imposes.
- **REQ-054.** A message body has been capped at approximately 64KB
  (ARCH-30). Attachment bytes (REQ-140) are exempt from this cap: they are
  chunked across many frames (ARCH-69) and bounded instead by
  `OCW_MAX_ATTACHMENT_SIZE` (200 MiB, a constant); each individual chunk still fits one frame.
- **REQ-055.** A user has been able to open a direct-message conversation with
  **themselves** — a private personal space ("notes to self" / saved messages) —
  realized as a single-participant DM. Like any DM it has been idempotent (a
  second open returned the existing self-DM), members-only, and reached through
  the ordinary messaging path; the daemon has not treated a self-target as an
  error ([PROTOCOL.md](./details/PROTOCOL.md) §5.12, ARCH-50).
- **REQ-056.** A **group direct message** among three or more users has been
  supported as a first-class conversation distinct from a named channel — a
  participant-defined, unnamed DM any participant could post to, add people to and
  leave, but not rename or take anyone else out of. It has ridden the same message model as a 1:1 or self-DM
  (REQ-050/055), extended to N participants. The decision:
  **a group DM is a DM with more than two participants** — the same `channels.kind`,
  identified by the same `dm_key` (the sorted participant ids under a unique index)
  the 1:1 case has always used. No migration, no second code path for membership or
  read access, and no way for the two to disagree about what a DM is. Reopening the
  same set — in any order, by any participant — returns the same conversation.
  Capped at 9 people: a group DM with fifty in it is a channel, and pretending
  otherwise gives you a conversation nobody can name or govern. One of three or
  more, not encrypted, has been left by any of them: they drop off its people
  everywhere, it says so, and it is the remaining people's conversation from then
  on -- unless they have one already, which stays the one their set opens, while
  this one keeps what was said in it. A conversation of two has been closed
  instead, not left. The participant list rides `CHANNEL_INFO` and `CHANNEL_LIST`, so a client titles it by
  its people on first paint rather than after a roster fetch per group.
- **REQ-057.** A user has been able to **forward (share) a message** to another
  channel or DM they can post to, carrying a reference to the original — its
  author and a quoted excerpt — rather than copying the text opaquely, so a
  forwarded message has stayed attributable to its source.
  The reference is **structured, not prose** (ARCH-117): the client sends the two
  source ids on `SEND` and the daemon resolves the author, the excerpt and the
  attachment count from the row it holds, so a client cannot claim someone said
  something they did not, and the recipient renders a card it recognises rather
  than string-matching a sentence anyone could have typed by hand. The excerpt is
  a **snapshot** taken when the forward was sent — editing the original later does
  not rewrite what was forwarded.
  The forwarder must be able to **read the source**, or the message sends with no
  reference at all: without that gate, forwarding is a way to read a channel you
  were never in by asking the daemon to quote it at you. A source that is gone or
  unreadable degrades to an ordinary message rather than an error, because a stale
  permalink is not a failure the sender can act on.
  **The original's attachments do not travel.** The card names them — the first
  by filename, the rest as a count — and clicking the card opens the original; one attachment belongs to one message, so copying would
  mean either a second row sharing a `storage_key` — which breaks the orphan model
  reclamation counts on (ARCH-77/78) — or duplicating the bytes. Naming rather
  than offering is also what a recipient who cannot read the source needs: a
  download button would fail for exactly the people most likely to press it.
- **REQ-058.** A user has been able to **describe what they are doing in the
  third person**: a message that begins `/me`, one or more spaces, then text —
  `/me is away` — has read as **Ada Starr is away** everywhere it appears: the
  transcript, previews, search, activity, threads, pins, saved items, forwards,
  notifications, the screen reader and read-aloud. The name is the person's
  current one, so a rename follows; a webhook's action is told in its label. Sends,
  thread replies, webhook posts and scheduled messages have all qualified; an edit
  has made or unmade one, a delete has removed it and a restore has brought it back.
  **The daemon records an action as its own object (ARCH-115)** beside a body that
  stays exactly what was typed (REQ-054), and every surface reads that object — no
  client has ever decided for itself whether text is an action. An action has
  never been grouped under the message before it, so it is never left without a
  visible author, and in the transcript it names its actor rather than "you".

### 2.2 Threads

- **REQ-060.** Every message has been eligible to be replied to as a
  thread. A thread reply has not appeared inline in the parent channel's
  main scroll; the parent message has displayed a reply count and the most
  recent repliers.
- **REQ-061.** Replying in a thread has notified the thread's participants
  (message author plus prior repliers) according to their per-channel
  notification setting (REQ-130), independent of whether they were
  `@mentioned`.

  **Participation is the audience, and it is derived rather than stored**
  (ARCH-104): you are in a thread if you wrote its root or any reply, with
  `thread_follows` carrying only overrides — an explicit follow of one you never
  wrote in, and an explicit unfollow that **outranks having replied**, because
  otherwise "turn off replies" does nothing for the person most likely to want
  it. The push decision asks the same predicate the cross-channel thread list
  asks, so the view and the notification cannot disagree about who is in a
  thread.

  Being a participant satisfies the **mentions** level, exactly as a keyword hit
  does (REQ-135) — it is another way to pass the level, not a way around it, so
  mute, the schedule and the pause all still silence a reply and `none` still
  passes nothing. An `@mention` in a reply is an ordinary mention, stored and
  resolved as one anywhere else.

  **The desktop has raised a toast for one too**, not only the phone. A client
  cannot derive its own participation — it holds a thread's replies only while
  that thread is open — so `THREAD_REPLY` has carried the answer as a
  per-recipient byte, and the client has asked the shared evaluator with it
  rather than being told the verdict. The daemon and the desktop therefore agree
  about a reply for the same reason they agree about a message: one function
  decides, and both ask it. Replies streamed back by `LIST_THREAD` have carried
  the same true byte and raised nothing, because history a user asked for is not
  news; a reply that arrived while a client was disconnected has surfaced in the
  thread's unread count (REQ-062) rather than as a toast on reconnect.
- **REQ-062.** A user has been able to **follow or unfollow a thread**
  independently of having replied to it, and has had a **followed-threads view**
  aggregating every thread they participate in or follow across channels, with
  unread reply counts — so keeping up with threads has not required revisiting
  each parent channel. A reply has optionally also been **posted to the channel's
  main scroll** rather than only the thread: one message, stored once with a flag
  and never copied, shown in both places, counted once in the channel's unread
  and notifying once ([PROTOCOL.md](./details/PROTOCOL.md) §5.10, [SCHEMA.md](./details/SCHEMA.md) §3bl).
- **REQ-282.** A user has been able to **follow every thread in a chosen channel
  or DM** — a per-conversation setting distinct from following one thread
  (REQ-062) — so that every new thread started there, and every reply within it,
  has notified them under that conversation's level (REQ-130). This is the setting
  a person responsible for a channel actually wants: following threads one at a
  time requires already having seen the thread, which is the thing being missed.
  It has composed with mute (REQ-137) in the obvious direction — a muted
  conversation has stayed silent regardless — and that ordering is fixed by
  REQ-281's precedence, not decided per client.

### 2.3 Reactions

- **REQ-070.** A user has been able to attach one or more emoji reactions to
  any message they can read, including their own. A given user has been
  limited to one reaction of the same emoji per message (toggled, not
  stacked).
- **REQ-071.** A message has displayed an aggregate count per distinct
  emoji reacted with, and the identities of the reacting users have been
  available on inspection (hover/tap).
- **REQ-072.** A tenant has been able to register **custom emoji** (a named
  image usable in reactions and message text) beyond the built-in Unicode set;
  any member may add one, or only owners and admins where the workspace's
  configuration says so (`OPENCHIME_CUSTOM_EMOJI_ADD`, which clients are told and
  the daemon enforces), and only its creator or an admin may delete it. A reaction (REQ-070) references an
  emoji by a stable shortcode that resolves to either a Unicode sequence or a
  tenant custom-emoji asset; a text-only client (the TUI) shows the shortcode
  rather than the image.
  Storage: the image is an **attachment id** (migration 0029's `custom_emoji`), so the
  existing store handles upload, the size cap, dedup and reclamation — a second binary
  store in SQLite would be a second thing to back up and a second thing to get wrong.
  Namespace: **flat and workspace-wide**, name as primary key, lowercased and
  restricted to `[a-z0-9_+-]`. `:shipit:` has to mean one image or every message
  containing it is ambiguous, so a duplicate is REFUSED rather than replacing the
  image every existing message already refers to. Who may add: any member (adding one
  is additive and cheap); **deleting** is the creator or an admin, because deletion
  breaks every message that used the shortcode. The TUI shows the shortcode, as this
  requirement always said it would.
  **Rename** is allowed to whoever may delete it, and breaks nothing: the old name
  becomes an **alias** resolving to the same image, so every message and reaction
  that used it still shows it, aliases already pointing at the old name follow to
  the new one, and an alias holds its name against a new emoji. Deleting an emoji
  deletes its aliases. An emoji keeps at most 8 old names and a workspace 256, which
  keeps the whole catalogue in one frame; past that a rename is refused and the
  emoji can be added again under the new name.
- **REQ-073.** A user has had **one-click quick reactions** — a small,
  per-user-configurable set of frequently-used emoji offered inline on a message
  as a shortcut over the full picker (REQ-070/265). The set has been a per-user
  preference synced across their devices.

### 2.4 Search

- **REQ-080.** Full-text search has covered the complete message history
  visible to the searching user (i.e., channels they are a member of, per
  REQ-031), with no retention cutoff, implemented via SQLite FTS5 (ARCH-15).
  A search has been able to be **limited to one conversation** — a channel, a
  DM or a group DM, by its id — under the same read rule, and a graphical
  client has offered one always-present search field that limits itself to the
  open conversation and can widen to everywhere.
- **REQ-081.** Search has accepted **structured operators** that scope a query —
  at minimum `from:<user>`, `in:<channel>`, `has:<file|link|image|video>`, and a date
  range (`before:`/`after:`/`on:`, and `during:` a year, a month or a day), and
  `has:reaction`, `has:pin`, `is:thread` and `is:saved` — combined with free-text terms, all still
  bounded to history the searcher may read (REQ-031). A person has been able to
  leave conversations out of their own search, on every device of theirs; naming
  one with `in:`, or searching within it, has still searched it.

---

## 3. Delivery and Reliability

### 3.1 Message Delivery Guarantees

- **REQ-090.** The daemon has delivered every accepted message to every
  currently-connected, authorized client at least once. The wire protocol's
  `msg_type` enum has included an explicit ack message type used by the
  client to confirm receipt (ARCH-8).

  **Seen-by is a choice.** The workspace may turn read receipts off
  (`OPENCHIME_READ_RECEIPTS`, configuration), and then no member's read
  position reaches anyone. Each person may stop sharing their own; they still
  see everyone else's. Neither is retroactive: a read from before a person
  shared, or from while receipts were off, is never shown.
- **REQ-091.** A client has treated redelivery of a message it has already
  acked as a duplicate and has suppressed it rather than rendering it twice,
  keyed on the server-assigned message id (REQ-050), using a per-channel
  high-water mark of the highest id seen (ARCH-45).
- **REQ-092.** Within a single channel, the daemon has delivered messages to
  a given connected client in the order the daemon accepted them. Ordering
  across different channels has carried no guarantee relative to each other.
- **REQ-093.** A send the daemon has not acknowledged (connection drop before
  ack) has been safely retryable by the client without risk of the message
  being accepted twice, via a client-generated 16-byte idempotency token
  distinct from the server-assigned message id, carried on the `SEND` frame
  and de-duplicated by a persisted `(channel, token) → id` mapping (ARCH-44).
- **REQ-094.** A message acknowledged to its sender has been durably committed
  to the tenant's local database before the ack was sent (ARCH-23) — the daemon
  has never acked on the strength of an in-memory buffer alone. **Off-box
  durability, and therefore the deployment's recovery point objective, has been
  a property of the deployment rather than of the daemon** (ARCH-3): a
  deployment that turns on the image's replicator, giving it the bucket and
  the key, has had the database streamed to it
  at least once a minute and restored it onto a box that found none, refusing
  to start when it could not; otherwise the operator has backed
  up the SQLite file by their own means, and their RPO has been whatever that
  backup schedule gives them. The daemon has neither required nor assumed any
  particular backup mechanism.
- **REQ-095.** The system has optionally surfaced **read state** — for a direct
  message, whether the other participant has seen a message; for a channel, an
  aggregate "seen by" on inspection — derived from the per-(user, channel)
  delivery cursor the daemon already maintains (REQ-090, `CLIENT_ACK`). Read
  receipts have been a privacy-governed setting, off where a deployment or user
  disables them, and have never applied retroactively to messages sent before the
  feature was enabled.

### 3.2 Reconnect and Offline Behavior

- **REQ-100.** A client that has lost its connection has reconnected
  automatically and has resumed the session without requiring the user to
  re-authenticate, so long as the daemon session it holds has not expired or
  been revoked (REQ-181/182).
- **REQ-101.** On reconnect, the client has requested and received a replay
  of messages accepted by the daemon after the last message the client
  acked, across all channels the client is a member of, so that no message
  sent during the disconnection window has been silently missed, via a
  `BACKFILL_REQUEST` carrying per-channel `after_message_id` cursors answered
  with replayed messages and a `BACKFILL_DONE` marker (ARCH-46).
- **REQ-102.** A message composed while the client is disconnected has been
  queued locally in the client's **offline outbox** and sent automatically on
  reconnect, in the order composed, each with its original idempotency token
  (REQ-093), without requiring the user to resend it manually. The outbox lives
  **in memory** for the life of the process (ARCH-88): "queued locally and sent
  on reconnect" is what this requirement asks for, and surviving a process exit
  is not. **No client has embedded a database engine or written any file** — see
  REQ-201. The stated cost is that a message still queued when the client closes
  is lost, so a frontend warns before quitting with a non-empty outbox.

### 3.3 Protocol Versioning and Compatibility

- **REQ-110.** The daemon has rejected a connection whose declared protocol
  `version` it does not support, cleanly and before parsing any subsequent
  frame, rather than attempting to misparse a frame in an unrecognized
  version's layout (ARCH-8, ARCH-10).
- **REQ-111.** A protocol version rejection has carried a machine-readable
  reason code distinguishing "client too old" from "client too new," so a
  client has been able to present "please update the app" only when that is
  actually the correct remedy, via the `VERSION_TOO_OLD` / `VERSION_TOO_NEW`
  reason codes returned in the handshake `REJECT` frame (ARCH-41, ARCH-47).

---

## 4. Presence and Real-Time State

- **REQ-120.** Clients have reflected other users' online, away, and offline
  state in near-real-time, propagated via the `PRESENCE_UPDATE` message type
  (ARCH-8). Presence is derived from live connection state on the network thread
  and never persisted (ARCH-67): a `SET_PRESENCE` marks a connection away/online,
  a user is online while any connection is active and offline once the last
  closes, and each transition fans out tenant-wide to other authenticated
  clients while a newly authenticated client gets a snapshot of who is online.
  The desktop client sets its own connection away after the idle time the
  person chose (5, 10 or 30 minutes, 10 by default, or off), and online again
  on the next input; it never turns an away they set themselves online.
- **REQ-121.** Clients have shown a transient "user is typing" indicator
  scoped to the active channel or thread, which has expired automatically
  client-side if no further typing signal arrives within a short window
  (avoiding a stuck indicator on an ungraceful disconnect). A `TYPING` signal is
  relayed as a member-scoped `TYPING_UPDATE` (ARCH-68), so private-channel and DM
  typing never leaks to non-members; the server keeps no expiry timer.
  The indicator expires **client-side after ~6 seconds**, refreshed by each new
  `TYPING` signal — no "stopped typing" frame is sent.
- **REQ-425.** A person has been able to **focus**: for 30 minutes, an hour,
  two hours or until they end it, their notifications have paused and their
  status has read 🎧 "Focusing", for others to see. Ending it, or its time
  running out, has resumed notifications and put back the status they had
  before, unless they changed it meanwhile. It has been the graphical client's,
  over the pause (REQ-278) and the status (REQ-241), with nothing new on the
  daemon.
- **REQ-122.** A user's **do-not-disturb and custom status** (REQ-136/278/241)
  has been surfaced to other users alongside their presence (REQ-120) — a
  distinct indicator on the presence dot plus a status line in the roster — so a
  colleague has known someone was unavailable before messaging them. Presence
  has never been shown by colour alone: each state, and do-not-disturb, has had
  a marker shape of its own. This has been display only: it has not changed
  delivery, which the schedule and the pause govern separately.
  **Being away for days has an out-of-office of its own**, apart from the
  custom status, which shows beside it: a start, an end and an optional message.
  It is in force between the two and ends by itself, so there is nothing to
  forget to clear. While it holds, every client marks the person "Out of office
  until <date>" wherever they appear, and someone writing them a DM or
  mentioning them is told so, with the message, before sending. Like the status
  it is display only; not being interrupted is still the pause and the schedule.

  **Availability and do-not-disturb are two INDEPENDENT axes, as in Slack.**
  Presence (REQ-120) answers *are they around* — active / away / offline.
  Do-not-disturb answers *may they be interrupted* — on / off. Neither implies
  the other: someone active can be paused, and someone away can be perfectly
  interruptible. Slack keeps them in separate APIs for exactly this reason
  (`users.getPresence` versus `dnd.info`) and renders DND as a badge *over* the
  presence dot rather than as a fourth presence value. Collapsing them into one
  enum would make "away" and "do not disturb" mutually exclusive, which is wrong
  in both directions.

  **What other people see is the fact, not the timing** (REQ-278 gives the
  reasoning): a viewer learns that someone is not to be disturbed, never when it
  ends.

  **How it is projected.** `PRESENCE_UPDATE` carries a second, **independent**
  DND byte beside the status byte — not a fourth status value, per the two-axis
  note above. **Both** do-not-disturb mechanisms answer it: the recurring
  schedule (REQ-136) and the transient pause (REQ-278). A sender wants the fact,
  and which mechanism produced it is not their business.

  The schedule half is evaluated through the shared `oct_notify_quiet`, the same
  rule the push path decides delivery with, so a colleague's badge and a phone's
  silence cannot disagree. Both halves are held in the net thread's memory, which
  has no database of its own (ARCH-67) — and are re-announced by its maintenance
  tick when the clock, rather than a person, changes the answer.

  Custom status with expiry (migration 0027) is shown beside names in the member
  pane and profile.

---

## 5. Notifications

- **REQ-130.** Each user has been able to independently set a notification
  level — all messages, mentions only, or none — per channel they belong to,
  the same on all their devices (ARCH-72).
- **REQ-131.** Absorbed by **REQ-136**, the single recurring quiet-hours
  mechanism: a daily do-not-disturb window is REQ-136's *Every day* mode with one
  start and end. What this requirement contributes survives there — quiet hours
  suppress notification delivery (push, and the client's own desktop toasts)
  without altering in-app unread state, because badges and counts are a record
  rather than an interruption. The **transient pause** to an absolute instant is
  REQ-278 (a different type — a minutes-of-day window is periodic by
  construction and cannot express "until 5pm today"), and a **workspace-level
  default** is REQ-279. The naming follows Slack's: the recurring half is the
  **schedule**, the manual half is the **pause/snooze**, they are separate
  mechanisms with separate ways to cancel, and cancelling one never cancels the
  other.
- **REQ-132.** Push notifications have been delivered via APNs on iOS/macOS
  and FCM on Android (ARCH-16), at no per-notification cost, per the
  providers' free tiers.
- **REQ-133.** Push delivery has been one of the **OpenChime services** (ARCH-76): the
  published mobile clients are signed under the maintaining project's Apple and
  Google developer accounts, so only the project has been able to mint valid
  APNs/FCM credentials for them, and a self-hoster has not been able to register
  its own application identity for the published apps (ARCH-16). Consequently
  push has been available to **managed** boxes and to **self-hosted** boxes that
  turn it on — routed through the project's push gateway — and **absent on a
  self-hosted box with push off**, whose mobile clients have fallen back to in-app/foreground
  notification only. Where the gateway has been used it has received only the
  fact that a notification is due and for whom, never message content (REQ-041).
  An operator unwilling to depend on the gateway and unwilling to lose push has
  had one remaining option: build and sign their own mobile clients under their
  own developer accounts, which is outside what this project distributes.
- **REQ-134.** Each user has had a **global (workspace-default) notification
  level** — all / mentions / none — applying to every channel lacking an explicit
  per-channel override (REQ-130), so a user has not had to set each channel
  individually. Where a per-channel level was set, it has won (ARCH-72, [SCHEMA.md](./details/SCHEMA.md)
  migration 0028).
- **REQ-135.** A user has been able to define **keyword (highlight-word)
  notifications** — terms that notify them regardless of a channel's level
  (REQ-130/134) — and to designate **priority people** whose messages always
  notify. Both have driven notification like a mention (REQ-221).

  **Keywords are part of the `mentions` level, not a switch of their own.**
  Slack's middle level is literally "Mentions & keywords", so a
  channel set to *mentions* notifies on both and a channel set to *none* notifies
  on neither. Matching is **case-insensitive and exact** — "deploy" does not
  match "deployment" — and phrases are allowed, as Slack's are. A hit surfaces in
  the activity feed as a **mention**, not a fourth kind, for the same reason.

  **Keywords fire in threads, which is a deliberate divergence.** Slack's own
  help says keywords in thread messages never notify; that reads as a limitation
  rather than a decision, and a thread is where the substantive discussion
  usually is — the worst place to go deaf. REQ-061 already notifies thread
  participants, so this costs nothing extra.

  **Priority people pierce a level, and a pause, but never a mute.** A level and a
  pause are statements about *when and how much*; a VIP is a statement about
  *who*, and it is the recipient's own list — which is precisely why REQ-278
  declines a sender-side override while accepting this. Mute is different in kind:
  REQ-137 deliberately separated it from level as the strongest "I do not want to
  hear from this", and a VIP that overrode it would make mute unreliable at the
  moment somebody is reaching for it. Slack documents the pause case only and is
  silent on the other two; these are ours. **Settled by ARCH-103:**
  keywords one per row in `notify_keywords`, priority people as a
  relation in `priority_people`, and a hit written into `mentions` with its own
  kind — so the push query, the activity feed and the reader's highlight all keep
  working unchanged. Matched by `libs/octext/src/oct/mention.c`, never by SQL.
- **REQ-136.** A user has been able to configure a **recurring notification
  schedule**: notifications allowed **Every day**, **Weekdays**, or **Custom** —
  Custom carrying an independent start and end time **per day of the week** —
  suppressing notification delivery outside the allowed hours without altering
  in-app unread state. Slack's shape, and the reason its schedule is a *schedule*
  rather than a window: "quiet after 18:00 on weekdays and all weekend" is not
  expressible as one daily range. A user's own schedule has overridden any
  workspace-level default (REQ-279).

  **This is the ONLY recurring mechanism — it absorbs REQ-131.**
  Slack has exactly one: *Every day* with a single start and end simply **is**
  the daily-window case, which is why its API exposes one schedule and not two
  settings. A single window beside a per-weekday schedule would be
  two things able to disagree about the same question, which is the trap REQ-278
  is written to avoid.

  **Stored against the user's local calendar day** (their timezone, REQ-241), not
  UTC. A per-weekday window is only meaningful locally: in UTC somebody's "Friday
  evening" silently becomes Saturday for a large part of the world.

  **Settled by ARCH-103:** `dnd_mode` selects
  off/every day/weekdays/custom, the window columns carry the first
  three, and only *custom* adds rows to `notify_schedule`. The local day is
  resolved against a stored UTC offset the client refreshes on connect, not an
  IANA zone the daemon would have to parse per push.
- **REQ-278.** A user has been able to **pause notifications until a chosen
  instant** — "do not disturb until 17:00" — as a **one-shot** act distinct from
  any recurring window (REQ-131/136). The client has offered **durations**
  (30 minutes, 1 hour, 2 hours, until tomorrow) and a **custom** end time, picked
  from the day's half-hour times rather than typed (today, or tomorrow if the time
  has passed, and said back when it is set); the
  pause has expired on its own; and the user has been able to **resume
  immediately** without waiting for it. While paused, the **fact** that the user
  is not to be disturbed has been visible to other people beside their presence
  (REQ-122), so a sender knows before writing rather than after being ignored.

  **This is a different type from REQ-131, not a longer version of it.** A
  recurring window is a pair of minutes-of-day and is periodic by construction; a
  pause is a single **absolute instant**. Neither can express the other, which is
  why both exist in every product that ships this and why REQ-131 alone left "DND
  until 5pm" unbuildable.

  **A pause only ever ADDS silence.** It cannot un-silence someone inside their
  scheduled quiet hours — there is no "notify me anyway until 17:00" in Slack or
  in this requirement — so a pause and a schedule never disagree in a way needing
  a precedence rule. When a pause expires the schedule simply applies again.

  **The fact is public; the timing is private.** Slack's help says other people
  see a snooze icon, while its API marks every `snooze_*` field self-only and
  returns just `dnd_enabled` and the next schedule boundaries for another user.
  The coherent reading, and the one adopted here: others learn **that** someone
  is not to be disturbed, never **when they will be back**. A colleague needs the
  first to decide whether to write; the second is a movement report. See REQ-122
  for the presence surface that carries it.

  **VIPs pierce a pause; senders do not.** Slack allows both — a nominated VIP
  always gets through, and a sender may additionally force one urgent DM past a
  pause once a day. The VIP half is adopted (it is REQ-135's priority people, and
  it is the *recipient* choosing who may reach them). **The sender override is a
  deliberate divergence and the only one in this requirement:** a
  do-not-disturb any sender can pierce is a weaker promise than the words
  suggest, and the legitimate need behind it is already served from the right
  side by the VIP list. Recorded here so the difference from Slack is a choice
  rather than an omission (ARCH-72; [SCHEMA.md](./details/SCHEMA.md) `dnd_until_ms`).
- **REQ-279.** A workspace has had **default do-not-disturb hours**, set in
  its configuration (ARCH-127), applying to members who have not
  configured their own, and **any member has been able to override them** with
  their own schedule (REQ-136) or turn do-not-disturb off entirely. A default
  that could not be overridden would be an availability policy rather than a
  notification preference, and this is deliberately the latter.
- **REQ-137.** A user has been able to **mute a channel or DM**: muting has
  suppressed its notifications **and de-emphasized it in the sidebar** (dimmed,
  excluded from the unread badge) without the user leaving it — distinct from
  setting its level to `none` (REQ-130), which governs notification only.
  Storage is `notification_prefs.muted` (migration 0026), set with `SET_MUTE`;
  push excludes a muted conversation unconditionally, so mute outranks both the
  level and a priority person.

  **A mute may be set to end at a chosen time** — for 30 minutes, 1 hour, 2
  hours, until 09:00 tomorrow, or until turned off — the durations the pause
  offers. The client sends minutes from now; the daemon resolves the end once
  (`notification_prefs.muted_until_ms`, migration 0093), ends the mute on its
  own clock for every device, and tells each of the person's connections; push
  treats a mute whose end has passed as over at once.

  **What a muted conversation contributes to a badge is nothing**, and every
  badge asks one function for it. A muted conversation's unread is excluded;
  thread replies are included, because they bump no channel's unread and a day
  of nothing but replies must not leave a badge claiming there is nothing. The
  taskbar overlay and the workspace rail's "N elsewhere" both read that one
  rule — two separate sums would disagree, and a muted channel in a background
  workspace would still light the rail.

  REQ-284 answers the finer question — a badge counts what would have notified,
  with the schedule and the pause left out — and mute remains the first thing it
  asks.
- **REQ-399.** A user has been able to **close a DM or group DM**: it leaves
  their sidebar, on every device of theirs and nobody else's, until anyone says
  something in it again, a thread reply included, or they open it, from the DMs
  view say. An end-to-end DM is not closed this way, and a channel is left or
  archived instead ([PROTOCOL.md](./details/PROTOCOL.md) §5.12).
- **REQ-385.** A user has been able to **mute a person**: what that person
  writes, their mentions of the user, their reactions and their thread replies
  have notified the user of nothing, counted toward none of the user's unread,
  and been left out of the user's activity feed and reaction counts — in every
  conversation, the person's messages still shown. Like a conversation's mute it
  is absolute, a priority person (REQ-135) included, and it is the user's alone:
  the muted person is not told, and nothing of theirs changes for anyone else
  ([SCHEMA.md](./details/SCHEMA.md) §3bp).
- **REQ-386.** A user has been able to **block a person**, and to say **who may
  start a direct conversation with them** — anyone, or nobody. A blocked person
  has been unable to open a DM or group DM naming the blocker; in a conversation
  the two already share, what the blocked person writes has reached its other
  members but not the blocker, anywhere — live, in history, search, threads,
  pins, files and counts — and lifting the block has not brought it back. The
  person blocked is never told. Channels are untouched: there, muting the person
  (REQ-385) is the tool. Placing and lifting a block are audited in the
  moderation family, and an owner or admin may list blocks ([SCHEMA.md](./details/SCHEMA.md) §3br,
  [PROTOCOL.md](./details/PROTOCOL.md) §5.20).
- **REQ-138.** A client has surfaced **OS-native desktop notifications** (a system
  toast) for messages due under the user's notification settings (REQ-130/134),
  with a content-preview toggle, plus optional **notification sounds and unread
  badges** on the app icon. These are per-client rendering of the server's notify
  decision (ARCH-72), not a new server surface. **On Win32:** toasts and
  tray balloons gated by the shared notify evaluator (`libs/octext/src/oct/notify.c`,
  REQ-281), a taskbar overlay **unread badge**, and a taskbar **flash** on
  notification (REQ-286).

  On Win32 the delivery chain, close and hide behaviour and toast actions are
  specified in [CLIENT.md](./details/CLIENT.md) §8 ("Badges, and notifications that leave when read").

  **Sounds have been per event type, not one sound for everything** — a distinct,
  user-chosen sound for a new message, a priority-person message (REQ-135), a
  call starting (REQ-285), and a direct message received while already viewing
  that conversation — plus a single **mute-all-sounds** switch that has silenced
  every one of them without disturbing the individual choices. Slack's set, and
  the reason for it is that an audible cue is only useful if it distinguishes:
  one sound for all events carries no more information than a badge. Sound choice
  is a **client preference** (the synced `client_settings` bucket, ARCH-88), never
  a server surface — the daemon decides *whether* to notify, never how it sounds.
  Sounds are the system's own, asked for by name (`ms-winsoundevent:` for the
  toast, `PlaySound`/`SND_ALIAS` for the client's window); nothing is bundled.
- **REQ-139.** A client has offered an **activity feed / notification inbox** — an
  aggregated, filterable view of @mentions (REQ-221), reactions to the user's
  messages (REQ-070), and thread replies (REQ-060/061) across all channels — so a
  user has caught up on what involved them without scanning every channel; it has
  also listed summary notices (REQ-310), left out the user's own actions and
  marked what is new (ARCH-95).

  **The filter set is Slack's.** Mentions, reactions and thread replies answer
  "what involved me". Slack's Activity also answers "what have I not read",
  through three further filters:

  | Filter | What it lists |
  |---|---|
  | **Unreads** | every message not yet read, in any conversation the user is in |
  | **DMs** | unread direct messages |
  | **Channels** | unread messages in channels whose notification level is *all* |

  The feed is therefore not only "things addressed to me" but an inbox. The three share one shape — *messages
  past my read cursor, in conversations I belong to*, filtered by channel kind or
  notification level — so they are one query with three predicates rather than
  three features, and the cursor they need is `delivery_cursors`, which REQ-090
  already maintains per (user, channel).

  Slack's **saved custom views** are not adopted: they are a way to cope with a
  filter set larger than this one.
- **REQ-280.** **Email notifications have been provided, in every deployment
  model, of four kinds and no others: the mention email (REQ-365), the
  digest (REQ-366), the new-device notice (REQ-408) and the messages of a
  conversation with somebody outside (REQ-414).** Each has been switched
  on or off by the person, within what the workspace and the operator allow
  (REQ-367, ARCH-125), and all have been sent through the daemon's one email path (REQ-368, ARCH-126), which
  invitation mail (`OPENCHIME_INVITE_MAIL`, ARCH-85) has used as well. Nothing
  else has been mailed: not a reaction, not a thread reply that names no one,
  not a reminder (REQ-283) and not a call (REQ-285) — those stay in the
  activity feed (REQ-139), on the desktop (REQ-138) and in push (REQ-133).
  The design is [EMAIL.md](./details/EMAIL.md).

  **This reverses an exclusion, and the two reasons for it have been answered
  rather than dropped.** The exclusion rested on two costs. **Operationally**,
  mail would oblige every self-hoster to run or rent a relay and inherit
  deliverability, bounces and unsubscribe handling. That cost has been moved,
  not imposed: an enrolled or managed workspace has relayed through central,
  which has carried the relay, the confirmation of every address and the
  unsubscribe (REQ-370), and an operator who wants no mail at all has had it by
  choosing no provider. **On principle**, a notification mail put message
  content into a third-party mail system. It has not here: relayed mail has
  carried names and a link, **never message text** (REQ-369), so what central
  and the recipient's mail provider learn is that someone was mentioned in a
  named conversation, not what was said — the same class of fact push already
  carries (REQ-133), and a narrower one than REQ-040/041 forbid.

  **The consequence for a box with no services has been stated rather than discovered.**
  Push is an OpenChime service (REQ-133). A **self-hosted box that is not
  connected has had email as its one out-of-app notification path, and only where
  its operator has given it a mail server of their own** (`smtp`, REQ-368);
  without one, a user who is not looking at a client is not
  reached, and their unread state is waiting when they return. That is an
  acceptable trade for an air-gappable deployment, and an operator has been told
  it up front rather than inferring it after leaving every service off.
- **REQ-365.** A person has been sent a **mention email** for an **@mention or a
  DM still unread on every one of their devices after a delay they choose**:
  10 minutes, **30 minutes by default**, 1 hour or 4 hours. It has been sent **at
  most once per conversation per delay window** — a burst of mentions in one
  channel is one email, not ten — and never for what the person has read in the
  meantime on any device, since the read cursor is the server's (REQ-090/095).
  **Muted conversations and people have been excluded**, by the one notification
  evaluator (REQ-281) rather than a second rule written for mail. The person has
  been able to switch it on or off (REQ-367).

  **Unread on every device, because the mail is for someone who is away.** A
  mention read on the phone has reached its reader; mailing it as well would
  teach people to filter the mail, which is the failure that makes the feature
  worthless. The delay is the person's because "away" differs: four hours suits
  someone who checks in twice a day, ten minutes someone who wants to be found.
- **REQ-366.** A person has been able to receive a **digest**: on the **days**
  and at the **time** they choose — **Monday to Friday at 08:00 in their own
  timezone by default** (REQ-240) — one email listing their **unread mentions
  and DMs** and the **unread counts in their starred channels** (REQ-234) since
  the last digest. The digest has been **off by default**.

  **Off by default because it is a habit, not an alert.** A mention email
  answers "someone needs me"; a digest is a routine, and one nobody chose is
  mail nobody reads.
- **REQ-367.** Every feature that can reach a person outside the product — the
  mention email and the digest first — has been **switched on or off at three
  levels, and has worked only where all three allow it** (ARCH-125):
  - **system:** the operator's choice of email provider (REQ-368), fixed by
    central on a managed box;
  - **workspace:** the workspace's switches, and the defaults members start
    from, in its configuration (ARCH-127);
  - **person:** their own notification settings, the same on all their devices
    (ARCH-72).

  A level that is off has been **said by name** in the person's settings — "your
  workspace has turned this off", "this server sends no email" — rather than the
  switch simply missing or doing nothing. A member's own choice has overridden
  the workspace's default, as REQ-279's do-not-disturb default is overridden; it
  has never overridden the workspace's switch.
- **REQ-368.** The daemon has sent email through **one provider interface**,
  chosen by the operator, with four providers:
  - **`none`:** no email is sent, and the features that need it say so
    (REQ-367);
  - **`null`:** every message is accepted and dropped, so the rest of the path —
    the triggers, the outbox, the settings — can be built, run and tested with no
    mail system at all;
  - **`openchime`:** messages are relayed to OpenChime's central service, for a
    **managed or connected self-hosted** workspace with an active enrollment (ARCH-84), and
    are the only provider on a managed box;
  - **`smtp`:** messages are submitted to the operator's own mail server, over
    TLS always, signed in to with a password or, at Google and Microsoft, with the
    account's own OAuth sign-in. The daemon has rendered them as plain text, with
    links to the workspace's own address, and has itself asked each address once
    before mailing it and honoured its unsubscribe, as central does for
    `openchime` (REQ-370).

  Further providers have been additions behind the same interface, not a second
  mail path (ARCH-126).
- **REQ-369.** Email relayed through central has carried **names and a link,
  never message text**: the names of the people, the conversation and the
  workspace ("Ana mentioned you in #ops"), counts, and a link — never a
  message's body, an attachment, a preview or a quoted line (REQ-040/041). The
  link has been **opaque**: central has kept a permanent map from a random id to
  the destination the daemon reported, and the email has linked to that id on
  OpenChime's domain, whose page has opened the installed app at the workspace
  (by its id) or, failing that, the web client. A self-hosted workspace's address
  has been the one central recorded at enrollment, after the daemon proved it
  holds the workspace's key, so a link can only ever open the workspace that
  sent it.
  **One kind is the exception, by what it is:** a conversation with somebody outside
  the workspace (REQ-414) has carried its messages, and only those.
- **REQ-370.** Central has **confirmed every recipient address once** before
  sending notification email to it, and has **honoured unsubscribe** itself: an
  address that unsubscribed has not been mailed again whatever a daemon asks,
  and the person has been able to switch the feature back on from their own
  settings (REQ-367). A daemon has not been able to make central mail an address
  that never confirmed.
- **REQ-408.** When an account has **signed in on a device it has not used in 90
  days**, its owner has been **emailed**: which device, as it names itself, when,
  the network address the workspace saw, and what to do if it was not them. It has
  been **on by default**, and the person has been able to switch it off with
  their other email settings. An account's first sign-in has sent none, and the
  three levels have applied (REQ-367), the workspace having no switch of its own
  for this one.

  **On by default because it is the owner's only warning.** Somebody else's
  sign-in is otherwise seen only by a person who thinks to open their list of
  devices.
- **REQ-281.** The decision *whether to notify a given user about a given
  message* has been made in **exactly one evaluator**, with a **documented
  precedence order**, and covered by a **truth table** rather than case-by-case
  tests. **The evaluator is** `libs/octext/src/oct/notify.c` (`oct_notify_decide`, with
  `oct_notify_quiet` for the schedule), which states the precedence — own message never;
  mute is absolute, and so is a person the reader muted (REQ-385), even a
  priority person; a priority person pierces everything else; then the schedule
  and the pause; then the level, with keywords part of *mentions*. Every input
  feeds that one function: the per-channel level resolved against the global
  default (REQ-130/134), mute (REQ-137), priority people (REQ-135), mention and
  keyword hits (REQ-221/135), thread participation (REQ-061), the schedule
  (REQ-136) and the pause (REQ-278). Follow-every-thread (REQ-282) enters as
  thread participation, and the workspace default (REQ-279) as the schedule.

  **This exists because the failure mode is precedence errors assembled
  inline** — silent, and invisible until somebody who muted a conversation is
  notified anyway. Two properties make the order testable rather than merely
  written down. First, the evaluator is **pure** — inputs in, a decision out, no
  I/O — so the truth table is a unit test with no daemon, matching how
  `libs/octext/src/oct/mention.c` and `libs/octext/src/oct/searchq.c` are already shared and tested.
  Second, it must be the **single** implementation both the push worker and
  every client consult, for the same reason ARCH-89 gives for the mention
  scanner: two copies of a notify rule will disagree, and the disagreement will
  be invisible — one side silently notifying where the other would not.
- **REQ-283.** A user has been able to set a **reminder** — on a message ("remind
  me about this" at a chosen time), as a **due date on a saved item** and on a
  user's own to-do item (REQ-231) — and has been notified when it came due, unless
  the item had been checked off, through the same notify
  path as everything else (REQ-281) and rendered by the same client surfaces
  (REQ-138/139). A reminder has been **private** to the user who set it, exactly
  as a saved item is, and has survived a client restart because it lives on the
  server.

  **In scope, and narrower than Slack's.** Delivery has been **in-app and push
  only** — never email (REQ-280) — so on a box with push off a reminder waits
  in the activity feed rather than chasing the user, consistent with that
  box's stated trade. Slack routes reminders through Slackbot as a DM; a conversation
  with a bot is not a thing this product has (REQ-275), so the reminder has
  surfaced as an activity-feed entry and a notification instead of a synthetic
  message from a fake user.

  **Storage and delivery.** A reminder is a saved item with a time
  (migration 0075: `remind_at_ms` and `reminded_at_ms` on `saved_items`), set
  through `SAVE_ITEM` and told to the owner's devices in `SAVED_UPDATED`; a
  reminder on an unsaved message saves it. It fires once, within the
  scheduled-message tick of its time (fifteen seconds, the tick scheduled
  messages already use, not the five-minute maintenance pass): an activity entry
  of its own kind, sent live to the owner's connections, and a push held back by
  a mute, quiet hours or a pause like any other. Clearing it, unsaving, or
  deleting the message removes it. The desktop client offers "Remind me…" on a
  message and in Saved (in 20 minutes, in 1 hour, tomorrow at 9:00, next Monday
  at 9:00, or a chosen time); the terminal client offers the same choices in
  its message menu, with the chosen time typed.

  **For others, and repeating.** A user has also been able to set a reminder
  for another member of the workspace, or for a channel they may post in, and
  to have any reminder repeat: daily, on weekdays, weekly or monthly, in their
  own time zone (a monthly one on a day the month lacks falls to its last
  day). These are not private: when one comes due the workspace's own sender
  posts "Reminder from @name: …" to that person directly or in that channel, as
  the workspace's other notices are posted. A reminder whose person has left,
  or whose channel can no longer be posted in, is removed and its creator told.
  At most 100 a person ([SCHEMA.md](./details/SCHEMA.md) §3co). The desktop
  client lists them at the top of Later, with New reminder, Edit and Delete,
  and offers "Remind someone…" on a message.
- **REQ-284.** What the **unread badge counts** has been defined
  rather than left implicit: a conversation's badge has counted the messages that
  **would have notified** the user under their settings (REQ-130/134/135/137) —
  the quieter reading, because a badge that counts everything is a badge nobody
  reads. Both the daemon's channel list and the client's own tally have computed
  it, and have computed the same thing.

  **The schedule and the pause are left out of that question** (REQ-136,
  REQ-278). They govern *when* to interrupt someone, not whether a message
  mattered, so a night of quiet hours has still left a count to find in the
  morning — the evaluator asked with `quiet` and `paused` both false. Everything
  else applies: mute silences absolutely, a priority person pierces the level,
  and a mention or a keyword hit satisfies `mentions`.

  **Thread replies have counted in the thread's own badge, not the channel's**
  (REQ-060/061/062). A reply is deliberately not in the main scroll, so counting
  it against the channel would badge a conversation for something no one can find
  by opening it.

  **This is a requirement about meaning, not three settings.** The product ships
  badges (REQ-138) and per-channel unread (REQ-014), and without a statement of
  what a number on a conversation *represents*, two clients end up disagreeing
  about the same count and both looking correct.

  **The rule above is fixed, not a preference.**
- **REQ-285.** A user has been **notified when they are asked to a call**
  (REQ-302), subject to the same notification settings as a message (REQ-281) —
  because a call is time-sensitive in a way a message is not: a missed message
  is read later, a missed call is simply missed. The notification has named who
  started it and its subject, and its Join has taken the user to the call's
  pre-join screen. The invitation follows the settings of the conversation the
  call was started from, if any, as a mention does, rather than being a level of
  its own.
- **REQ-286.** A desktop client's **window and notification-area behaviour has
  been specified and user-controllable**: whether closing the window **quits the
  application or leaves it running in the notification area / tray** still
  receiving notifications, and whether the taskbar entry is **flashed or
  highlighted** when a notification arrives. The default has been to **quit** on
  close, with *Hide to tray* one setting away (REQ-138); the cost — a closed
  client stops notifying — is why that option exists.

  This is per-platform surface (ARCH-92), not a server concern.

---

## 6. Attachments and Media

### 6.1 File Attachments

- **REQ-140.** A user has been able to upload and share a file attachment in
  a channel, thread, or direct message, persisted outside SQLite (ARCH-17) —
  either on the box's **local disk** or in an **operator-supplied S3-compatible
  service**, selected by whether S3 credentials are configured (ARCH-70).
  OpenChime has shipped **no object-storage server of its own** in any
  deployment model: where S3 is used the daemon has been purely a *client* of a
  service the operator provides. Bytes are **proxied through the daemon** over the
  existing TLS connection in chunks (ARCH-69, [PROTOCOL.md](./details/PROTOCOL.md) §5.14); the
  blob lands in object storage behind a swappable adapter (ARCH-70) while only a
  pointer + metadata row is stored in SQLite ([SCHEMA.md](./details/SCHEMA.md) migration 0009). An
  attachment is published by referencing it from a message, so it rides the one
  message model through delivery, backfill, threads, and DMs. A file has been
  attachable by picking it, dropping it on the window, or **pasting** it: copied
  files paste as themselves, and an image copied from any other program pastes as
  an image, with nothing written to disk on the way.
- **REQ-395.** An image attachment can carry a description, written for a
  reader who cannot see it, of at most 1,000 bytes. It is set before sending,
  from the image waiting in the tray, or later by the person who uploaded it,
  and by no one else; everyone reading the message sees the change. A screen
  reader names the image by its description, or as an image with no
  description when it has none, and the description shows when the pointer
  rests on the image. While an image waits to be sent without one, the desktop
  app says that images without a description are invisible to screen-reader
  users, unless that reminder is turned off in Accessibility
  ([PROTOCOL.md](./details/PROTOCOL.md) §5.14g).
- **REQ-141.** An attachment has remained retrievable by any user authorized
  to read the message it is attached to (REQ-031), and by no one else, for
  as long as the message itself exists — **except where storage pressure forced
  its eviction (REQ-215) or an operator's retention policy aged it out
  (REQ-250)**. In both exceptions the attachment's metadata has survived as a
  tombstone so the message stays intelligible; the *authorization* rule below is
  unconditional and has never been relaxed for any reason (ARCH-69).
- **REQ-142.** A graphical client has **rendered image attachments inline** — a
  thumbnail in the transcript, expandable to a preview — rather than showing only
  a filename line, for the common image types. This is a graphical-frontend
  capability; the **text-only TUI is exempt** (ARCH-75, no graphics), continuing
  to show the attachment line. Non-image types have shown a typed placeholder.
  The thumbnail and the expanded view are drawn from the daemon's **image
  previews** at the rung matching their size (REQ-390), and from the original
  where an image has none; the original is downloaded whole only to be saved or
  opened.
- **REQ-143.** A user has been able to browse a channel's **files** — a view
  listing the attachments shared in a channel (and, per-user, files they shared or
  that were shared with them) — building on the attachment metadata already
  stored (REQ-140, [SCHEMA.md](./details/SCHEMA.md) migration 0009). A channel with thousands of files
  has been browsable past the first page (ARCH-91, [PROTOCOL.md](./details/PROTOCOL.md) `LIST_FILES`).
  A user has been able to keep files in **folders of their own** — at most 50,
  of 500 files each, which nobody else sees — and to browse a folder as a
  channel's files are. A file has been able to be in several folders. Only a
  file the user can read has gone into one, and a file they can no longer read
  (they left its conversation, or its message was deleted) has been neither
  listed nor counted there. A user has been able to **star** a file, and to find
  the 20 files they **opened last**, newest first; both lists have followed them
  to every device.
- **REQ-390.** The daemon has made **previews** of an uploaded JPEG, PNG or WebP,
  once, when its upload finished: an **inline** rung for the timeline and an
  **expanded** rung for the image viewer, each scaled down with its aspect kept
  and each **in its original's format**, so a screenshot stays lossless and a
  photo stays lossy (ARCH-137). An image that already fits the inline box and is
  small has had **no preview**, the original being as cheap to send. An animated
  GIF has never been previewed, only shown at a capped size; a HEIC, an animated
  PNG or WebP, and any other type have passed through unpreviewed. A client has
  asked for the rung matching the size it draws an image at ([PROTOCOL.md](./details/PROTOCOL.md)
  §5.14f), so a channel of photos has rendered without its originals being
  downloaded.
- **REQ-415.** A **PDF** has had the same two previews, of its first page, as PNGs: a
  message has shown that page, with the file's name and what it is. One that is
  damaged, needs a password or has no pages has had none, and has been offered as a
  file.
- **REQ-416.** A PDF has been **read in the client, a page at a time**, without being
  saved or another program opened: which page of how many, the next and the one before,
  the first and the last, by button and by key, and the file saved from there. Each page
  has been drawn by the daemon when it was asked for, for whoever may download the file,
  under the bounds of REQ-391, and stored nowhere. A page, like an image, has been
  shown as failed only when the daemon has said there is none to show, never for how
  long it has taken, and the rest of the client has been served meanwhile.
- **REQ-391.** Making a preview has been **bounded four ways**, none of which can be
  turned off: only hardened decoders (libjpeg-turbo, libspng, libwebp, and for a PDF pdfkit, ARCH-143), a cap on
  the bytes decoded, a cap on the pixels read from the image's header **before
  any pixel buffer is allocated** (what stops a decompression bomb), and a cap on
  the work a small file can ask for: a JPEG's scans, and the steps drawing a PDF's
  page takes. None has been a time, so a file has been refused on every machine or
  on none. An image refused by a bound, or one that does not decode, has simply had
  no preview, and its uploader has been told of no error. Previews have been made
  on the transfer workers, never on the network loop (ARCH-69, ARCH-137).
- **REQ-392.** Previews have been **derived data**: made again from the original,
  never tombstoned, and **reclaimed before any original** under storage pressure,
  least recently served first (REQ-215, REQ-217). A preview has gone when its
  attachment's bytes went. A client that finds a rung missing has shown the
  original instead, saying nothing of it.
- **REQ-393.** An operator has been able to turn previews off, and to set each
  rung's size and the decode's byte cap and pixel cap ([CONFIG.md](./details/CONFIG.md),
  `OPENCHIME_IMAGE_PREVIEWS` and the `OPENCHIME_PREVIEW_*` settings). Turned off,
  no previews have been made and every image has been sent whole; previews already
  made have still been served.

### 6.2 Audio Conferencing

*Design: [CALLS.md](./details/CALLS.md) — the feature and its encryption — and
[AUDIO.md](./details/AUDIO.md), the media engine.*

- **REQ-150.** A user has been able to start a server-relayed audio call, from
  Calls home or from a channel, a direct message or a group DM, and to join one
  they were asked to (REQ-301/302), from the graphical clients, Win32, Linux
  and web, and from the terminal client, audio only, which has named a person
  sharing a screen rather than shown it (ARCH-75). No
  peer-to-peer or ICE negotiation path has existed (ARCH-18).
- **REQ-151.** Audio has been encoded with Opus by the client — 16 kHz, in-band
  FEC and DTX, through the echo canceller and noise suppression — and relayed
  over UDP by the daemon, in a bounded share of each turn of its event loop, so
  a call cannot starve message delivery on the same tenant and messaging cannot
  hold up a call (ARCH-18/22). The daemon never touches the codec (ARCH-73).
- **REQ-152.** A participant's connection loss during a call has not ended the
  call for the others; the daemon has kept relaying for them and has let the
  disconnected participant rejoin. A `CALL_LEAVE` or the relay's silence sweep
  (20 s) drops the participant, the rest rekey, and the call persists while one
  remains; a TCP disconnect holds the participant's seat for 15 s before it is
  dropped. The client rejoins by itself — after a reconnect, a sweep or a moved
  media path — with a fresh `CALL_JOIN`, and says so while it does (ARCH-73).
- **REQ-301.** A user has been able to **start a call** with a **subject**, from
  Calls home (asking anyone in the workspace) or from a conversation's call
  button, which has opened the same picker with the conversation's subject
  suggested and its people ticked, up to the cap, the most recently active
  first. The starter has been taken to the call, and a call started from a
  conversation has posted one message there that follows it. A call has been an
  object of its own: its subject, who was in it and when, who was asked, its
  timeline, a **chat** of its own, and — where the daemon offers it — a
  **recording** any participant starts and stops, made by the daemon into one
  video in the call's chat. The call has ended when its last participant left,
  or when its **starter ended it for everyone** (ARCH-73, ARCH-136). A
  channel's managers, admins and owners have been able to **restrict who starts
  a call from it**: everyone (the default), its managers and admins, or nobody.
  Someone it does not allow has had no call button in its header, and the
  channel's About page has said who can. Starting from Calls home and joining a
  call one was asked to have been unaffected, and a DM has had no such rule.
- **REQ-302.** An invitation has been **listed and notified** — a toast with
  Join and Decline on the desktop, a push on a phone — through the same decision
  as a mention (REQ-281, ARCH-103), so a muted conversation, the schedule and a
  pause have silenced it. There has been no ringing loop. An invitation has
  lasted until taken, declined or the call ended, and anyone in a call has been
  able to invite anyone in the workspace. Only those asked have been able to
  join a call, see it, or open its page, chat, recording or transcript.
- **REQ-303.** The Home sidebar has had a **Calls** row opening **Calls home**:
  the calls going on that the user was asked to, with Join and Decline, their
  past calls a page at a time, and **New call**. A call has had a **page** — its
  people and their times, who was asked, its timeline, its chat, its recording
  to play and its transcript — and a **call view**: its subject, who is in it,
  with speaking and muted marks and a volume for each, its chat beside it, and
  Mute, push to talk, the microphone and speaker with a live level, noise
  suppression, Invite, Record, Leave and — for the starter — End. The terminal
  client has listed past calls and shown a call's page and chat.
- **REQ-424.** A participant in a call has been able to **raise a hand,
  react and say they will be right back** without speaking: a raised hand has
  put their tile first among the others, in the order hands went up, until they
  lowered it; a reaction, one of six, has shown over their tile for three
  seconds, at most one a second; and "be right back" has shown on their tile
  until they cleared it. These have travelled in the call's own end-to-end
  encrypted packets, so the daemon and the relay have seen nothing of them
  ([CALLS.md](./details/CALLS.md)).
- **REQ-304.** A call started from a conversation has left **one message** there,
  a call event rather than a message (ARCH-90), not searched, not read aloud and
  not notifying, which says what the call is about and follows it — Join while
  it runs, its page after. A call started from a thread has left that message
  in the thread, as a reply, and none in the conversation's main scroll. A call the user was asked to and missed has been
  listed as **missed** in their history; missed-call lines stored before have
  still read as they did.
- **REQ-305.** A call has held at most **ten** people (`OCD_CALL_MAX`); a join
  or invitation past it has been refused as full. The Recorder has not counted.
- **REQ-306.** A call has been **end-to-end encrypted** unless a participant
  records it: the daemon, the relay and the network have carried audio only the
  participants' devices could decrypt, with keys that change on every join and
  leave (ARCH-113). While a participant records it the daemon's Recorder is in
  it — readable by the daemon from the epoch it joined at to the one it left
  at, and shown to everyone in the call — and someone joining a recorded call
  has sent nothing until they acknowledged "This call is being recorded."
  (ARCH-136). A participant has also been able to **transcribe** a call: each
  of the others has been asked "Allow your speech to be transcribed?", and only
  the speech of those who allowed it has gone, from their own device, to their
  workspace's recognizer — never the call's media, and never anyone else's
  speech — with whose speech is taken shown to everyone in the call. When it
  stopped, its transcript has been posted in the call's chat, with notes where
  summaries are on (ARCH-113, [CALLS.md](./details/CALLS.md) §8.5).

### 6.3 Video — camera video and screenshare in calls, and video messages

*Design: [CALLS.md](./details/CALLS.md) §7 (cameras) and §6 (screenshare),
[VIDEO-MESSAGES.md](./details/VIDEO-MESSAGES.md) (video messages).*

- **REQ-160.** A participant in a call has been able to **turn their camera on
  and off**, and the others have seen it, each person with their own picture.
  A camera has ridden the call's relay inside its end-to-end encryption, as the
  audio and a shared screen do (ARCH-86, ARCH-113), in the call's one codec,
  VP9 (ARCH-87), at most **640×480 at 30 frames a second and 600 kbit/s per
  sender** — less where a platform's encoder cannot keep up (15 frames a second
  in a browser). On a weak connection the picture has got **smaller first, then
  less frequent**, and come back a step at a time once the connection has. Each
  participant has received only the cameras it shows, a subscription the relay
  has honoured, and a receiver that takes nobody's camera has not held its
  sender's rate down. A picture has been shown **with its sender's voice** (lip
  sync). The roster has said whose cameras are on; a camera has gone off when its
  owner left, lost the connection or rejoined, and been released at once when
  turned off. The relay has read which stream a packet belongs to — audio, a
  share, a camera — and nothing more, so the server has seen who sends video and
  never what. A **text-only frontend has been permanently exempt** (ARCH-75).
  Video streaming or playback beyond generic file-attachment handling (REQ-140)
  has not been supported, apart from **recorded video messages** (REQ-162–166,
  ARCH-110), which need no real-time path: each is a file, an attachment and a
  message. *Camera video in calls was first excluded (ARCH-86), when screenshare
  alone was admitted for its cheaper content profile; that exclusion is
  reversed.*
- **REQ-428.** A participant in a call has been able to **blur the background
  of their camera**: everything behind them blurred and they themselves left
  sharp, in what the others see and in their own self-view. It has been done on
  their own machine, before the picture is encoded and encrypted, so the relay
  and the others have carried and decoded an ordinary picture, and the server
  has never seen one to blur. The person has been told from the room by a small
  segmentation model shipped inside the client, with nothing fetched and no
  inference library, its cost bounded by a fixed count of operations for each
  mask and each pixel, and a new mask taken on every third frame only. It has
  had **three strengths, Light, Medium and Heavy**, from a softened room to
  one left as a wash of colour, each costing the same. Blur background has
  been one choice in the desktop client, Off or a strength, in a call's settings
  and in Preferences, kept with the person's other settings and off until
  chosen ([CALLS.md](./details/CALLS.md) §7.9, ARCH-145). Replacing the
  background with a picture has been out of scope.
- **REQ-161.** A participant in a call has been able to **share a screen or
  window** to the other participants, to watch and to draw on, never to
  control. **Up to four have shared at
  once**, each beside the others; a fifth has been told that four are sharing.
  Each viewer has **chosen whose share to see**, the newest shown until they
  chose, and the relay has sent each viewer only that one, so the load stays
  bounded. Screenshare has ridden the
  existing server-relay media path on a stream of its own (ARCH-73/86): the relay forwards the
  encoded payload opaquely exactly as it forwards Opus, inside the call's
  end-to-end encryption, so no server-side codec has existed and no transcoding
  has been possible. Consequently **all clients have spoken one mandatory codec —
  VP9 via libvpx (ARCH-87)** — negotiated on the wire ([PROTOCOL.md](./details/PROTOCOL.md) §5.17) rather
  than chosen per frontend. Lost packets have been asked for again and a keyframe
  requested when a picture could not be recovered; the bitrate has followed what
  the viewers receive, within a ceiling of 2.5 Mbit/s; sharing has been part of
  every call, with no switch to turn it off. The sharer has seen that they are
  sharing and a way to stop, and a frame around what is shared; the viewers have
  seen it fitted, full screen or at actual size. Remote control has been out of
  scope: it would hand a participant the sharer's machine, which no consent in a
  call can make safe, and it is not a screen to watch but a second desktop.
  Recording a share separately and the computer's sound have been out of scope
  of a call too. **Viewers have drawn on a share** with the pointer: each stroke
  has reached everyone in the call in the drawer's colour, inside the call's
  end-to-end encryption, and faded after three seconds, and the sharer has been
  able to turn drawing off. The sharer has seen the strokes over what they
  share, in a window clicks pass through and the capture leaves out; where a
  platform cannot leave a window out of a capture, none has been shown, so a
  mark has never entered the video. A camera beside a share is REQ-160, and a
  *recorded* screen is a video message (REQ-162). A **text-only frontend has been
  permanently exempt** (ARCH-75 — the TUI renders no graphics). [CALLS.md](./details/CALLS.md) §6
  is the design.
- **REQ-162.** A user has been able to **record a video message and
  post it** into a channel, a DM or a thread, with the composer's text as its
  caption. It has recorded **the camera, a screen or one window**, and a screen or
  window **with the camera in a box** in the corner the user picked; its sound has
  been the microphone, and on a screen recording the **computer's sound** too when
  the user chose it. Recording only — no trimming or editing — and **capped at five
  minutes**, where recording stops on its own. The recording is reviewed before it
  is sent (play it back, retake, discard or send) and **nothing leaves the machine
  until Send** (ARCH-110).
- **REQ-163.** Every graphical client has captured through **one
  capture interface** whose frame format is fixed at the boundary — planar I420,
  BT.709 limited range — so the encoder and the preview see one thing whatever the
  camera delivers. The interface has a backend per platform — Media Foundation
  (Windows), `getUserMedia` (web), V4L2 (Linux), AVFoundation (macOS),
  AVCaptureSession (iOS) and Camera2 through the NDK (Android), each built
  together with the client for its platform. **A screen or window
  is a source behind the same interface** — on Windows, Windows.Graphics.Capture —
  so the camera box is composited and the result encoded exactly as a camera is.
  Microphone, speaker and the computer's own sound have gone through the audio
  device layer the call client uses (REQ-151, [AUDIO.md](./details/AUDIO.md) §3.2).
- **REQ-164.** A video message has been stored as **VP9 video and
  Opus audio in MP4**, encoded in the client (ARCH-110). The daemon has decoded and
  encoded none of it and treats the file as an ordinary attachment (REQ-140) with media
  metadata beside it — duration, dimensions and a poster image. Because the daemon
  cannot measure a duration, the reported one is advisory and the enforced bound
  is a **byte cap** for video messages (`OPENCHIME_MAX_VIDEO_SIZE`, 160 MiB by
  default), which the daemon tells clients and enforces.
- **REQ-165.** A video message has **played back in the client**: a
  card in the conversation with its poster, a play mark and its duration, opening
  a player with play and pause, seeking, volume and download. Previews name it
  ("Video message", with its length) wherever a message is summarised, the Files
  view lists it as video, and search finds it with `has:video`. Where the
  workspace offers voice input, a video message has had a **transcript**, made
  through the workspace's own recognizer before it was sent: under the card as
  its timed lines, over the video as **captions** while it plays (on by default,
  turned off with CC), and searchable by its words ([VIDEO-MESSAGES.md](./details/VIDEO-MESSAGES.md) §10b). A text-only
  frontend has shown that a video message is there and offered the download
  (ARCH-75).
- **REQ-166.** Recording has been **consented to and visible**. A
  camera or microphone the operating system blocks has been reported as that, with
  a way to the system setting, never as a generic failure; a recording in progress
  has been visibly marked; the camera has been released as soon as the recording
  surface closes; and a recording has never been written to disk, so one that was
  discarded or interrupted by a crash has left nothing behind (ARCH-88). **A screen
  recording** has shown what it captures while it does — the operating system's own
  capture border around it, and a recording bar with the time and Stop — kept its
  own controls out of the picture where the system allows, recorded the computer's
  sound only when that was chosen, and ended, keeping what it had, when the window
  it recorded closed.
- **REQ-273.** A user has been able to **record an audio clip** from the
  composer, beside the video message, and send it into a channel, a DM or a
  thread: the microphone alone, up to five minutes, reviewed before it is sent
  (played, retaken, discarded), with the composer's text as its caption. It has
  been made by the same recorder as a video message, in the same file format
  with no picture (ARCH-110), and has played in the conversation from a compact
  player: play and pause, a scrubber, the time and its length. The terminal
  client has said "Audio clip, m:ss" and offered its download. This reverses an
  earlier exclusion of clips; reading a message aloud (REQ-291–295) and speaking
  one (REQ-296–300) are still not clips: nothing is recorded or posted.
- **REQ-382.** A video message has been **exportable as a copy other players
  open**: H.264 video and MP3 audio in MP4, made by the workspace's own daemon on
  request, at the source's picture size, with picture and sound within a frame of
  each other, and saved by the client as a file (ARCH-135).
- **REQ-383.** Export has been **off unless the operator turned it on**
  (`OPENCHIME_H264_EXPORT`), in a build that carries it. Off, a request has been
  refused by name and nothing else on the connection has changed. The setting has
  said that turning it on needs the operator's own H.264 patent licence (ARCH-135).
- **REQ-384.** Export has been **bounded**: the gate has been the download's; one
  transcode has run at a time, below the daemon's other work, and none while
  read-aloud renders; a person has had at most three requests in hand; a 1080p
  export has peaked under 96 MB; a copy has been cached, reclaimed before any
  attachment and deleted with its video; and no temporary file has outlived its
  export (ARCH-135).

### 6.4 Read-aloud

*Design: [READ-ALOUD.md](./details/READ-ALOUD.md) (the feature), [TTSKIT.md](./details/TTSKIT.md)
(pronunciation).*

- **REQ-291.** A user has been able to **listen to a
  channel** instead of reading it: turned on for the conversation on screen, each message
  that arrives from that moment on and has something to say is spoken in order, in the one
  language the server provides, until it is turned off or the user goes elsewhere. It reads
  forward, not back: there is no starting from an earlier message, no pause and no skip, and
  a user does not hear their own messages read to them. Playback runs at one fixed speaking
  rate; there is no listener speed setting. What is spoken is the message text made
  speakable — code blocks announced and skipped, links reduced to their site, mentions
  said as names, formatting and emoji dropped, numbers and times read as words.
- **REQ-292.** Each author has been **read in a voice of
  their own** — a synthetic voice chosen from a fixed set and held on their profile
  (REQ-240), the same for every listener on every device. A listener has not overridden it.
  A new user's voice has defaulted from their declared pronouns where the server's language
  is one whose pronouns it reads, else from a stable choice keyed on their account, and the
  user has been able to change it by name from the list the server offers, hearing any
  voice on request before choosing it. A change has
  applied to messages rendered afterwards, not retroactively. A voice chosen has
  been kept when the server stops offering it, read-aloud turned off included:
  meanwhile the person's messages have been read in the voice the server would
  choose for them, shown as automatic, and the chosen one has stood again once
  offered.
- **REQ-293.** Speech has been **synthesized on the server, once per
  message text, voice and language**, by the daemon itself from a voice model installed beside it (ARCH-111), and
  kept so every later listener and every re-listen reuses it. Identical text in the same
  voice has been synthesized once. A rendering has been reclaimable storage: reclaimed
  first under pressure, with nothing shown in its place, and synthesized again on the
  next request.
- **REQ-294.** A message with **nothing to say** — a bare attachment, only
  emoji — has been marked not renderable and skipped by a listener, rather than played
  as silence or refused as an error.
- **REQ-295.** Read-aloud has been **absent where it is turned off**:
  a server whose operator has disabled it has offered nothing and no client has shown it,
  and a server with it on has needed nothing fetched to provide it: the voice data ships in the same package as the daemon, and data that is missing or does not match the daemon has turned read-aloud off, said why in the log, and left the rest of the server running. No
  message text has left the tenant's own box to be spoken, and no third-party part
  of the speech chain has been under a copyleft licence (ARCH-111).

### 6.5 Voice input

*Design: [VOICE-INPUT.md](./details/VOICE-INPUT.md).*

- **REQ-296.** A user has been able to **speak instead of typing** in
  the composer of a channel, DM or thread, in two modes. In **push to talk**, speech
  held on a key or button has landed as text in the composer, unsent, for the user to
  edit before sending. In **free talk**, turned on until turned off or the user goes
  elsewhere, speech has been cut at pauses and each piece posted as its own message
  as soon as it was recognized, in the order spoken, with no review step.
- **REQ-297.** A spoken message has been **an ordinary text message
  from the speaker**, posted through the ordinary send path — by the daemon in free
  talk, by the user from the composer in push to talk — so authorship, permissions,
  rate limits, search, mentions, edit and delete have applied unchanged. No new
  message type has existed, and no audio has been stored, attached or posted;
  an audio clip (REQ-273) is recorded and sent on purpose, not spoken here.
- **REQ-298.** The client has decided **where an utterance ends** and
  the daemon **what was said**: the client has cut speech at pauses and sent each
  segment over the existing connection, and the daemon has recognized it itself, with
  a model installed beside it (ARCH-112) — posting it in free talk, returning it to
  the speaker's connection only in push to talk. A segment has been capped at 30
  seconds, the recognizer's own limit, and its audio discarded once recognized
  and written nowhere.
- **REQ-299.** The microphone has been **open only on the user's say,
  visibly, and to one use at a time**: from press to release in push to talk, from
  on to off in free talk, marked as live throughout, never shared with a recording or
  a call, and a microphone the operating system blocks reported as that (as
  REQ-166). The client's own playback has been cancelled and never heard as speech.
- **REQ-300.** Voice input has been **absent where it is turned off**:
  a server whose operator has disabled it, or whose recognizer data is missing or
  does not match the daemon, has offered nothing and no client has shown it, and the
  rest of the server — read-aloud included — has run on. No audio has left the
  tenant's own box to be recognized, and no third-party part of the recognition
  chain has been under a copyleft licence (ARCH-112).

### 6.6 Summaries

*Design: [SUMMARIES.md](./details/SUMMARIES.md).*

- **REQ-310.** A user has been able to **summarize a channel or DM** they can
  read, from a Summarize button in its header, over one of five spans: what they
  have not read, today, since yesterday, the last seven days, and a range of days
  they pick on a calendar. Days have been the reader's own, by their time zone.
  A **thread** has been summarizable on its own, too, from its pane: its root
  and every reply, and nothing else of the conversation; a new reply makes
  its summary again.
  Any span with a message in it has been summarized, however short. A summary
  has kept to one standard whatever it covers, sized to the span: about a word
  to every ten of the span's, between 100 and 600, and never longer than the
  span itself; the most important outcome first; two to six topics, each with
  who was in it, how many messages it rests on, what happened and where it
  stands, and up to three details; what needs attention — actions and unanswered questions — labelled;
  the titles of further topics. Every line has cited the messages it came from;
  a citation has shown the message it cites and gone to it. Integrations' posts
  have been summarized under the names they sign with; call events and deleted
  messages have not. Nobody has had to wait for one: a summary being made has
  gone on when its asker closed it, asked to be told when it is ready, left the
  app, or the daemon restarted, and they have been told in the app — a toast,
  and an entry in Activity — when it was ready, opening it as it was made; or
  they have cancelled it. A **text file or snippet** of up to 1 MB in a
  conversation they can read has been summarized the same way, from its text,
  through "Summarize" on its menu, its summary titled with the file's name and
  kept for the next person who asks. A user has also been able to have a **daily recap**:
  up to 20 channels chosen from their menus, summarized at a time and on days of
  their choosing, by their own clock, and posted as one message into their
  notes-to-self conversation, each channel with something new by name with its
  summary; nothing is posted when nothing is new, and a channel they have left is
  skipped.
- **REQ-311.** A summary has been **made recursively, from small pieces**: a
  span whose messages fit one prompt summarized from them directly; a larger one
  cut into chunks of whole messages (a whole thread where it fits) under one
  size limit, a constant in the code, with notes taken on each chunk, and the
  notes merged — at least two sets into one, fewer notes out than lines in — level
  after level until they fit one prompt, then summarized with the messages they
  cite. How much is written and that the recursion ends have been held by the
  code, never left to the model. A thread or a message too big for a chunk has
  been merged to one piece the same way. A thread has belonged to the period of
  its last activity. Every piece has been kept in the database and reused by
  everything later built on the same messages. The work has run single-threaded,
  in idle time, and has paused while the machine's CPU was busy or its memory
  low; a summary someone asked for has been made while they waited, ahead of and
  interrupting any work no one was waiting on, in the order asked, with the
  asker told how many requests were ahead of theirs. Work no one asked for has
  gone back no further than the last seven days. The queue of requests has been
  kept in the database, where it can be seen.
- **REQ-312.** A summary has been **kept current**: a message sent, edited,
  deleted or restored has removed every summary built on it, recursively, and they
  have been made again from what is there now. A summary made by an older model or
  prompt has been kept and served until the new one was made.
- **REQ-313.** Summaries have been **absent unless the operator turns them on**:
  `OPENCHIME_SUMMARY` off (the default), `local` or `cloud:<url>,<model>`. *Local* runs one known,
  open-licensed model inside the daemon, fetched on first setup. A model that cannot
  be fetched or loaded, or a CPU that cannot run it, has left summaries off, said why
  in the log, and left the rest of the server running. Where summaries are off, no
  client has shown them (ARCH-116).

### 6.7 Encrypted direct messages

*Design: [PRIVATE-DM.md](./details/PRIVATE-DM.md).*

- **REQ-314.** Two people have been able to talk in an **encrypted DM**, end to end
  encrypted between one device of each ([PRIVATE-DM.md](./details/PRIVATE-DM.md), ARCH-118), started from New
  message with "End-to-end encrypted" ticked and shown as a DM marked with a lock:
  the daemon has carried and stored its messages as ciphertext and never been able to
  read them, every message has had its own key, nothing readable of it has been kept
  once either app closed or it ended, its channel has been closed when it ended and
  deleted a day later, and each side has been shown its safety words and warned when
  the other device's key changed. In an encrypted DM, the server's features that read
  messages (search, mentions, keywords, previews and excerpts, link previews,
  summaries, read-aloud, voice input, forwards) have not applied, and files,
  webhooks, scheduled messages, drafts, pins and saves have been refused.

---

## 7. Integrations

- **REQ-170.** A third-party service has been able to post a message into a
  channel via an incoming webhook URL scoped to that channel, without that
  service holding a user session or JWT, over the embedded HTTP listener
  (ARCH-32, ARCH-71).
- **REQ-171.** A tenant that takes webhooks has been able to present a
  CA-issued certificate on that endpoint, since third-party webhook senders
  validate against a standard CA trust store and can be told to trust nothing
  else (ARCH-34). It is the daemon's one certificate, obtained as REQ-183 says
  and served to every connection.
- **REQ-172.** A tenant has been able to install **app integrations** that post
  and respond in channels under a **bot identity** distinct from human users,
  including **slash-command apps** invoked as `/command` from the composer and
  dispatched to a registered integration endpoint. Install has been role-gated to
  owner/admin. The design is [details/APPS.md](./details/APPS.md): an app is a
  signed manifest (REQ-376, REQ-377) acting as a bot, a principal of its own
  kind beside agents, either external (code on the developer's server) or
  in-workspace (code the daemon runs, REQ-381), with scopes approved at install
  (REQ-378), namespaced commands (REQ-379) and Block Kit UI (REQ-380)
  (ARCH-130 to ARCH-133).
- **REQ-173.** The system has supported **outgoing webhooks / event
  subscriptions**: a tenant-registered endpoint has received notifications of
  selected events (new message in a channel, mention, membership change) so
  external systems could react to activity — the outbound complement to the
  incoming webhooks of REQ-170. Delivery has been at-least-once with retry and a
  signed payload so the receiver could verify origin. The **event catalog and
  the signing scheme have been shared** by installed apps and plain outgoing
  webhooks: one set of event names and payloads, following the common
  chat-platform convention, and one `v0=` HMAC-SHA-256 signature over the
  timestamp and body ([details/APPS.md](./details/APPS.md) §5, ARCH-131).
- **REQ-403.** A channel has been able to **follow RSS 2.0 and Atom 1.0
  feeds**, built into the daemon rather than as an app: its managers, admins and
  owners have added and removed up to 10 feeds a channel, audited
  (`channel.feed`), and every member has seen the list on the channel's About
  tab. Each feed has been fetched every 15 minutes (`OPENCHIME_FEED_INTERVAL_MIN`,
  5 to 1440) through the same gate as link previews -- public addresses only, a
  5-second bound and a 2 MiB cap -- asking with the last answer's `ETag` and
  `Last-Modified`. Each new item has been posted to the channel under the feed's
  title: its title, its link and up to 300 characters of its summary as plain
  text, oldest first; the first fetch has posted only the newest, and one fetch
  at most 5, the rest counted as "and N more". A feed that has failed 10 times
  in a row has been paused, with one notice in the channel.
- **REQ-174.** The system has offered **workflow automation** — declarative
  triggers (a message match, a schedule, a form submission) driving actions (post
  a message, call a webhook) — so common routines could run without an external
  app. This may reduce to a first-party consumer of the app platform (REQ-172).
- **REQ-175.** Installable integrations have been discoverable through an **app
  directory** curated by the maintaining project, from which an owner/admin could
  install an app into their tenant. Directory hosting has been one of the
  **OpenChime services** (ARCH-76, cf. ARCH-56), not the daemon's — so the directory has been
  available to managed deployments and connected self-hosted ones, while a self-hosted
  box that is not connected has installed integrations by direct configuration
  instead of browsing a curated catalog. Every deployment has had a **local
  catalog** of the apps registered with its daemon; enrolled deployments have
  also seen the **curated catalog** central serves, each entry's signature
  verified by the daemon before it is offered, in the same package format as
  the local one ([details/APPS.md](./details/APPS.md) §15).
- **REQ-176.** The system has offered a **third-party API / SDK** — a documented
  programmatic surface for external tools to read and post on a user's or bot's
  (REQ-172) behalf — as the general-purpose complement to the single-purpose
  incoming/outgoing webhooks (REQ-170/173). Because the client-daemon wire is a
  custom binary protocol (ARCH-6), an external API has been an additional surface
  (likely HTTP over the ALPN-demuxed listener, ARCH-32/54), not the wire itself.
  The **MCP surface** (REQ-320–325, ARCH-120) has been the first such surface: an
  AI agent, or a person's own AI client, has read and posted through it.
  It has been designed as a **documented HTTP API**, the OpenChime Pulse API, for reading history,
  searching and posting, kept beside the MCP surface for agents rather than in
  place of it (ARCH-123, REQ-350–354); its reference is
  [details/API.md](./details/API.md).
- **REQ-376.** An app has been defined by **one manifest**, in OpenChime's own
  schema, kept in the developer's repository: its identity, scopes, commands,
  event subscriptions, endpoints or code, outbound hosts, secrets, schedules and
  providers. No console, catalog or daemon has kept a separate copy of an app's
  definition. What a manifest may hold has been one JSON Schema, the master
  ([app-manifest.schema.json](./details/app-manifest.schema.json)): there may
  have been more than one validator of a manifest, and each has accepted what
  the schema accepts, refused what it refuses, and named the same field. The
  daemon's has checked a manifest at upload and for the developer's tools, with
  the same plain-language messages. A rule added since an app was installed has
  been met at the app's next upload, and has stopped no app in place
  ([details/APPS.md](./details/APPS.md) §3, ARCH-130).
- **REQ-377.** **Nothing has loaded unsigned**, in any deployment model. An app
  has been installed only when its package's signature verified against a key
  the daemon trusts: the project's, the daemon's own identity key, or a
  delegate key an admin added. Adding a delegate key has been audited (REQ-251)
  and has taken effect only after a restart (ARCH-130).
- **REQ-378.** An app has asked for named **scopes**, each with a plain-language
  description, approved by an owner or admin at install, and every call and
  every event has been checked against them and against the bot's channel
  memberships. An update asking for a new scope has waited for approval again
  ([details/APPS.md](./details/APPS.md) §4, ARCH-131).
- **REQ-427.** An app holding `chat:write.customize` has been able to **post
  under another name and icon**: a name, and an emoji shortcode or an `https`
  image address, the emoji winning, on a message or an ephemeral message; a
  value that is not one of those has been dropped and the post has gone ahead.
  The name and icon have been read back and delivered with the message, and a
  workspace export has kept them. Clients have never fetched an image address:
  they have shown the emoji in the avatar's place, or else the app's own avatar
  ([APPS.md](./details/APPS.md) §7.1).
- **REQ-379.** Slash commands have been **namespaced by app**, `/<app>/<command>`,
  with an unqualified alias only where exactly one app declares it, and a
  channel-scoped command has resolved only where its app is a member
  (ARCH-131).
- **REQ-380.** An app's UI has been **block layouts** (Block Kit, tracked by its
  spec version), drawn by each client with its own controls, and every block
  has had a defined text form, so the terminal client has lost no app function
  (ARCH-132).
- **REQ-381.** An app has been able to run **inside the workspace** (Belfry), as code the
  daemon runs in its own process, sandboxed: no ambient authority, its own
  memory, stack and CPU limits, quarantine for an app that keeps overrunning,
  and a switch per workspace and per app, within the lean memory profile
  (REQ-210). Its code has been **JavaScript, Python, or a WebAssembly module**
  compiled from another language, chosen by its entry under the same manifest,
  with the same methods, events, limits and switches for each. Python has had
  the listener API JavaScript has, in one source file. A module has reached
  nothing but the daemon's one host call. A module that would be refused, and
  Python that does not compile, have been refused when the package was installed
  (ARCH-133).
- **REQ-350.** The Pulse API has been a **stable contract in the method form
  the common chat-platform convention uses**: each method served at
  `/api/<method>` (`chat.postMessage`, `conversations.history`), taking a form
  or JSON body and answering with `ok`, so an app written against that
  convention runs pointed at the workspace by configuration (ARCH-123, ARCH-131).
  It has been documented as the reference an integration is written against and
  changed only by additions — a new method, a new field, a new optional
  parameter. A change that could break a working integration has been a new
  method beside the old one, never a silent change to it.
- **REQ-351.** The Pulse API has been **authenticated by tokens the daemon
  minted for a non-human principal**, and by nothing else but the one
  exception below: an **agent** or an app's **bot** (REQ-172) — an account
  distinct from any person, created and revoked by an owner/admin — its token
  stored only as its hash, as a session token is (ARCH-58). A token has carried
  **scopes** from the app platform's catalog, and the principal's **channel
  memberships have narrowed them**: it has read, searched and posted only where
  a scope allows it and only in the channels it was added to, whatever the role
  of the person who created it. A person's session token or browser sign-in has
  not opened the API (ARCH-123). The exception has been an app's **user
  token**, a person's own: a member who approved an installed app for
  themself has let it act as them, with their permissions narrowed to the
  scopes they granted, on the methods that act for a person. It has been one
  per person per install, stored only as its hash, refused once the person
  revoked it, the app was uninstalled or the person was deactivated, and each
  mint and revocation has been audited.
- **REQ-352.** Every Pulse API request has been checked by **the same membership
  checks as the wire handlers** that do the same thing — reading history,
  searching, posting, replying in a thread — run against the agent's current
  memberships at the time of the request, so removing an agent from a channel
  has taken effect on its next request. Search has stayed bounded to history
  the agent may read (REQ-031, REQ-081), an archived channel has refused posts
  as it does on the wire, and an encrypted DM (REQ-314), which the daemon
  cannot read, has been neither served nor posted to.
- **REQ-353.** Every Pulse API **read and write has been audited** in the audit
  log (REQ-251): when, which agent, what it did, on which channel or message,
  and the outcome — refusals included, and **never the token** nor a message
  body. API and MCP entries have shared one audit family of their own, so their
  volume has aged out by itself (REQ-251b) and has not pushed out the
  administrative record.
- **REQ-354.** The Pulse API has been **rate-limited per token**, with reads,
  searches and posts counted separately, answering excess requests with a
  distinct "too many requests" status and the time to wait rather than
  dropping them, and reporting on every response the limit, what remains of it
  and when it resets, so a well-behaved integration has been able to pace itself
  without ever being refused (cf. REQ-190, ARCH-71's per-token webhook limit).
- **REQ-177.** A channel has been able to have an **email address**: mail sent to
  it has been **posted into the channel as one message under the sender's name**,
  with its subject, its text and its attachments, within REQ-413's limits. The
  channel's managers (REQ-036b), admins and owners have turned it on, renewed it and
  turned it off, each of them audited. It has not been offered in a DM or an
  archived channel.
- **REQ-409.** Each person has been able to turn on an **address of their own**:
  mail sent to it has been posted into their notes to self (REQ-055), from which
  they can share it. Renewing it retires the old address, and it can be turned off.
- **REQ-410.** A workspace has received mail from one or more **sources its operator
  turned on**: central (a managed or connected box, opt-in); a **webhook**, the raw
  message under a shared-secret signature; and a **mailbox** the daemon watches over
  IMAP, signing in with a password or, at Google and Microsoft, with the account's
  OAuth sign-in. Every source has fed the same pipeline, and none is needed.
- **REQ-411.** Every address has carried a **128-bit token**, case-insensitive,
  the database holding only its hash. A renewed address has worked for 24 hours
  more; an unknown, retired or turned-off one has been refused, with nothing posted.
- **REQ-412.** A channel's address has accepted **anyone**, the workspace's
  **members**, or a **list** of addresses and domains; a person's, **themselves**
  (the default) or anyone. Any but "anyone" has needed the sender's address proved by
  DMARC, and that result has been taken **only from the configured source**, never
  from what the message says of itself.
- **REQ-413.** A message has been at most **10 MiB with 20 attachments**, one over
  either refused whole; its text cut at 40,000 characters, with a line that says so.
  Addresses and the workspace have been limited by the minute. Mail a program sent has
  never been answered, nor posted as anybody's reply.
- **REQ-414.** A member has been able to hold a **conversation by email with somebody
  outside the workspace**, from New message. Members write in a private channel; each
  message there has been emailed to the person outside, and their answers, sent to the
  conversation's own address, have been posted under their name and address with what
  they quote removed. At most 20 such conversations and 50 emails a day per person,
  and the workspace can turn it off.

  **It is the one email that carries what somebody wrote** (REQ-369), because the
  member wrote it to the person it goes to.
- **REQ-320.** The daemon has served an **MCP (Model Context Protocol) endpoint**,
  `POST /mcp`, on the 2026-07-28 revision of the protocol, over the
  ALPN-demuxed HTTP listener (ARCH-32/54) — **stateless**: every request has
  stood alone, carrying its protocol version and its credential, with no
  session, no handshake and no stream held open between requests (ARCH-120).
  The endpoint has been **off unless the operator turns it on**; while it is off
  the path has not existed. A request on another revision has been refused with
  the revision the daemon speaks, and every request has been rate-limited per
  principal (REQ-190/191).
- **REQ-321.** A workspace has been able to have **agents**: an AI agent has been
  an account of its own kind, created and removed by an owner or admin, that
  reads and posts through the MCP surface and nothing else — it has not signed
  in to a client, been in a DM or group DM, or been reachable by one. **Its
  access has been its token's scopes, narrowed by its channel memberships**: an
  agent has read and posted only in the channels it has been added to, and only
  as far as the scopes an owner or admin chose for its token allow (the app
  platform's catalog, REQ-378). An agent has **not counted against the
  registered-user cap** ([AUTH.md](./details/AUTH.md) §2), and every member surface that lists or
  names one has marked it as an agent.
- **REQ-322.** An agent has authenticated with a **bearer token the daemon
  minted**: random, shown once when an owner or admin creates it, stored only
  hashed, as a session or webhook token is (ARCH-58/71), listed by name and
  creation and last-use time, and **revocable** — a revoked token, or one whose
  agent was removed, has been refused on the very next request. Tokens have
  needed no identity source and no OpenChime-operated service, so agents have
  worked on a workspace with nothing else configured and on one that is
  air-gapped, in every deployment model (ARCH-76).
- **REQ-375.** A **web visitor** has been a principal of its own: a `users` row
  of kind `visitor` under the `visitor:` subject namespace, someone outside the
  workspace who writes in through the embeddable widget. Its **session has
  been its only authority**: its chat has been one thread in the channel a
  workspace's widget lands in, or one private channel made for it (REQ-418),
  which it has reached and nothing else, though
  it has been a member of nothing ([WEB-WIDGET.md](./details/WEB-WIDGET.md) §3). A visitor has **not counted against the registered-user cap**
  ([AUTH.md](./details/AUTH.md) §2), which has counted people only. It has been absent from the
  directory and roster (REQ-289), and from presence and typing. Nobody has been
  able to open a DM or group DM with it, invite it to a channel or add it to a
  user group, and it has opened, joined and invited nothing itself. A refusal
  has read as one for an unknown user, so nothing has disclosed that a visitor
  is there, and a name in a message has never resolved to one.
- **REQ-417.** A website the operator allows has **embedded a chat with one line**:
  a bubble that has cost the page almost nothing until it was pressed, and
  behind it a panel where a visitor has written without an account and read the
  team's replies as they were posted ([WEB-WIDGET.md](./details/WEB-WIDGET.md) §8). It has taken the site's name
  and colour, kept its text readable on any colour, been worked by the keyboard
  alone and named its parts to a screen reader, and been there with what was said on the site's next
  page. It has said when a message was not sent and when the connection was
  lost, and has never shown as sent what did not arrive.
- **REQ-418.** An operator has chosen **where a website's chats land and who
  answers them**: each a thread in one channel, or each a private channel named
  by a pattern, with a user group or named people notified of every new one. In a
  chat's own channel a thread has been the team's, and the visitor has not been
  sent it. **Outside the hours** the operator set, or with nobody who answers
  online, a visitor who wrote has been told when somebody would reply, by their
  own clock, and has been able to **leave an email address**, which the team has
  read in the chat. A chat in which nothing was said for the days the operator
  set has **ended**: its channel archived or its thread saying so, its visitor and
  the address removed, and the ending audited ([WEB-WIDGET.md](./details/WEB-WIDGET.md) §3–§3b).
- **REQ-419.** A website has been able to say **who its signed-in visitor is**,
  with a token its own sign-in signed, checked by the daemon against keys the
  operator gave it and nothing fetched; the same person has been the same
  visitor in any browser, and a token that failed has been refused. A visitor
  has been able to give a name and email, which the team has seen marked
  **unverified** until the operator's webhook vouched for them
  ([WEB-WIDGET.md](./details/WEB-WIDGET.md) §3c).
- **REQ-323.** A person has been able to **connect their own AI client** to the
  workspace through the MCP surface, and that client has acted **as them, with
  exactly their access** — the channels and DMs they can read and post in, no
  more — for as long as the connection stands. The client has signed in through
  **MCP's OAuth authorization flow with the daemon as the authorization
  server**, the person approving it **in their signed-in OpenChime app** by the
  code the daemon's authorize page showed, after seeing the client's name and
  where it returns, and **choosing how long it lasts**: never ending, or 30, 90
  or 365 days. A person has been able to see and revoke their own connections,
  and an **owner or admin to see and revoke everyone's**; a revoked connection,
  one past its lifetime, or a removed person's has been refused on the next
  request. An operator has been able to turn people's connections off
  (`OPENCHIME_MCP_CONNECTIONS`, shown to clients read-only), refusing every one
  until it is on again, agents unaffected. Encrypted DMs (REQ-314) have stayed
  unreadable through it, since the daemon cannot read them.
- **REQ-324.** A **write through the MCP surface has been visibly attributed**: an
  agent's post has been authored by the agent and shown as an agent's, and a
  post through a person's connection has been authored by the person and shown
  as sent through their AI client — so no reader has mistaken either for
  something a person typed. Posts have otherwise been ordinary messages,
  delivered, notified, searched and retained as any other.
- **REQ-325.** **Reads through the MCP surface have been recorded** in an audit
  family of their own (REQ-251) — each history read and search, with who made
  it, through which agent or connection, in which channel, and how many messages
  it returned, never their content — and each post with the message it made.
  The family has been bounded like every other (REQ-251a) and aged out on its
  own (REQ-251b), so an agent reading heavily has never pushed security or
  administrative entries out of the log.
- **REQ-330.** A person has been able to **ask the assistant** a question in
  plain words — from an Ask pane in the GUI, and from the action launcher in the
  terminal client — and has been answered from the messages they can read. **The
  asker's read access has been its only scope**: exactly the history search
  covers for them (REQ-080/081), checked when the question is asked, so a channel
  they have left, a private channel they are not in, a deleted message and an
  encrypted DM (REQ-314) have never informed an answer, and two people asking the
  same question have each been answered from their own access alone. The
  assistant has had no access of its own (ARCH-121).
- **REQ-331.** **Every answer has cited the messages it used**, each citation a
  permalink (REQ-232) that has shown the message it cites and gone to it. A
  statement citing nothing has not been shown. Where nothing the asker can read
  bears on the question, the answer has said so rather than answering from the
  model's own knowledge.
- **REQ-332.** The assistant has **taken no actions and posted nothing**: it has
  sent, edited, reacted, invited, scheduled and changed nothing, and has had no
  identity a message could be posted under. An answer has gone only to the person
  who asked; whatever of their conversation with it is kept has been theirs alone,
  seen by no other member, owner or admin. Supervised reply stays an integration
  (REQ-275).
- **REQ-333.** **Nothing has left the box**: the question, the messages read for
  it and the answer have been handled on the workspace's own server by a local
  model, on the summary engine (ARCH-116), and the assistant has had no hosted
  model option, whatever summaries are set to (REQ-313). The one thing fetched
  from outside has been the model itself, on first use, checked against a pinned
  digest.
- **REQ-334.** The assistant has been **absent where no model is configured**: off
  unless the operator turns it on, and off — with the reason in the log and the
  rest of the server running — where the model cannot be fetched or loaded, the CPU
  cannot run it, or it does not fit the deployment's memory (REQ-210). Where it is
  off, no client has shown it.

---

## 8. Security Posture

### 8.1 Transport and Session Security

- **REQ-180.** Every client-daemon connection has been encrypted in transit;
  the system has offered no unencrypted TCP fallback (ARCH-6, ARCH-10). A call's
  audio, which travels over UDP beside that connection — or through it, when the
  network passes no UDP to the relay — has been encrypted end to end between the
  participants' devices, so neither the network nor the daemon can hear it
  (REQ-306, ARCH-113).
- **REQ-181.** A session has been the daemon's own to control: after a
  successful auth (REQ-023) the daemon has minted an opaque session token with a
  daemon-set expiry, recorded in a local `sessions` table (ARCH-58), rather than
  binding the session lifetime to an external provider token's expiry. The
  daemon has not extended a session past its recorded expiry.
- **REQ-182.** A user has been able to revoke an active session (e.g. "log
  out other devices") from any authenticated client; the daemon has deleted the
  targeted `sessions` row and terminated the targeted connection on its next
  protocol interaction (ARCH-58). Because sessions are validated against the
  daemon's own local session table — not against a stateless provider token —
  revocation is an immediate row delete.
- **REQ-183.** Certificate trust for the client-daemon connection has been
  ordinary CA-chain validation under the workspace's name, against the built-in
  roots and the operating system's (where an organisation's internal CA is),
  and a daemon has been able to obtain and renew such a certificate itself — by
  ACME from a public or internal CA, or through central for a name under the
  service suffix (ARCH-10). A daemon with only its self-signed certificate has
  been accepted by a client only on the person's explicit trust of its
  fingerprint, on a fingerprint the workspace published over verified HTTPS, or
  on loopback; never merely for having been seen before.
- **REQ-184.** In local mode (REQ-024) the daemon has supported
  **multi-factor authentication** — a second step (TOTP or a passkey, with
  one-time recovery codes) required after the password check, which the operator
  sets off, optional (the default) or required with `OPENCHIME_MFA` (ARCH-59,
  [AUTH.md](./details/AUTH.md) §8.6) — so a compromised password alone has not granted a session. A
  provider sign-in (relay or direct, REQ-020) has inherited whatever MFA the
  provider enforced, so this requirement targets local accounts.

### 8.2 Abuse Prevention and Rate Limiting

- **REQ-190.** The daemon has rate-limited message-send frequency
  per-connection, rejecting excess sends with a distinct error rather than
  silently dropping them. **Mechanism:** a fixed-window counter in the net loop —
  **30 sends per 3 s per connection** (`OCD_SEND_RATE_MAX` in
  `libs/openchimed/src/ocd/config.h`, `SEND_RATE_WINDOW_MS` in `libs/openchimed/src/ocd/netloop.priv.h`) — over the limit returns the
  non-fatal `SEND_RATE_LIMITED` (3004). A fixed window rather than a token bucket
  because the check runs per frame on the hot path and the window is short enough
  that the boundary burst it permits is irrelevant at these numbers. The values
  are compile-time, not configurable.
- **REQ-191.** The daemon has rate-limited failed authentication attempts,
  per account and per source, to blunt credential-stuffing and brute-force
  against local-mode passwords, answering excess attempts with
  `AUTH_RATE_LIMITED` (ARCH-59). (OIDC-mode credential checking is a signature
  verification against the relay's published keys, not a guessable secret, so the local-auth
  path is the meaningful target.)
- **REQ-192.** A deployment has optionally restricted access by **source
  network** — an IP allowlist / CIDR restriction enforced at connection accept,
  refusing a connection from outside the permitted ranges before authentication —
  for organizations requiring network-level access control. The default has been
  unrestricted. Delivered as `OPENCHIME_ALLOWED_NETWORKS` ([CONFIG.md](./details/CONFIG.md)): the TLS
  port closes a client outside it before TLS, judging a proxied client by the
  address its trusted forwarder names; the health port is never restricted
  (ARCH-22, ARCH-25).

---

## 9. Client and Platform Support

- **REQ-200.** Native clients have run on Linux, Windows, macOS, iOS, and
  Android. This platform list follows from the packaging decisions
  (ARCH-20, ARCH-21), the platform-native auth session APIs required by
  REQ-020 (iOS/macOS), and push delivery via both APNs and FCM (REQ-132).
  A browser client, built from the same app core to WebAssembly and served by
  the daemon ([WEB.md](./details/WEB.md)), has run in current desktop browsers, with calls, video
  messages and voice input; its credential store is the browser's own
  (`localStorage`), the one place a client can keep a token there.

- **REQ-201.** **No client has stored anything locally beyond its credentials.**
  Every client's durable state — the session token, a certificate the person
  trusted (REQ-183) and the
  remembered-workspace book (REQ-012) — has lived in the **operating system's
  credential store**, one entry per workspace, and a client has embedded no
  database engine and written **no files** (ARCH-88). Cached history has not been
  kept at all, and the offline outbox (REQ-102) has lived in memory for the life
  of the process. This has been possible because the **read position is
  server-side** (REQ-090): a client that remembers nothing asks the daemon where
  it was. Where no OS credential store exists, nothing has been persisted and the
  user has signed in again. This is a client-side rule only — the daemon's own
  store is SQLite by ARCH-2 and is unaffected.

  The rule governs **state the client maintains about itself**, not configuration
  the **user** authors: a hand-editable preferences file (the TUI's
  `~/.config/openchime/config`, [CLIENT.md](./details/CLIENT.md) §3) is the user's document, in the same
  sense as a shell rc file, and is deliberately machine-local. What the rule
  forbids is the client keeping its own cache, queue, or credential on disk.

---

## 10. Infrastructure and Resource Constraints

- **REQ-210.** The daemon has operated within a lean memory profile
  (~256MB) for a low-usage tenant and has scaled to a standard profile
  (~512MB) for a higher-concurrency tenant, without requiring an
  architecture change between the two profiles (ARCH-4).
- **REQ-211.** The daemon has supported at least a low-hundreds count of
  concurrent client connections per tenant within the lean memory profile
  (ARCH-30), sufficient for a workspace of 50–100 people.

### 10.1 Disk-Space Management

*Design premise: a self-hosted box is assumed to be **unmanaged** — nobody is
watching a dashboard, and nobody will intervene before the disk fills. The
daemon has therefore had to keep itself alive on a finite disk without operator
action (ARCH-77). These requirements apply to the **local** blob backend; where
attachments live in external S3 (REQ-140) the disk holds their cache, which
keeps to its own share of the free space and gives it back under pressure
(ARCH-70), so only database growth is local, and only REQ-212/213/214 apply.*

- **REQ-212.** **Text messaging has survived attachment-storage exhaustion.**
  No amount of attachment data has been able to prevent the daemon from
  accepting, storing, delivering, or searching messages: the database's required
  headroom has been reserved and never consumed by attachment bytes. A box out
  of attachment space has degraded to "attachments unavailable," never to "chat
  down." This has been the highest-priority invariant of this subsection —
  every mechanism below exists to preserve it.
- **REQ-213.** The daemon has continuously reclaimed storage that nothing was
  promised to keep, without operator action and without user-visible loss:
  staged bytes from aborted or interrupted uploads, and blobs orphaned by
  message deletion (REQ-052) or by an upload that was never referenced by a
  message. This garbage collection has run before any destructive measure, so
  that reclaimable waste has always been freed ahead of data a user could still
  see.
- **REQ-214.** The daemon has monitored available disk space and surfaced it to
  owners and admins — current attachment usage, free space, and whether the
  daemon is currently under storage pressure — so that an operator who *is*
  paying attention has been able to act before automation did.
- **REQ-215.** Under sustained storage pressure, after REQ-213's reclamation was
  exhausted, the daemon has **automatically evicted attachment blobs, oldest
  first, by default and without operator action**, until free space returned
  above its recovery watermark. This is a deliberate trade of durability for
  unattended uptime, made because the target deployment is an unmanaged box
  where the alternative outcome is a full disk and a dead tenant (REQ-212).
  Constrained as follows, so the trade stays bounded:
  - **Messages have never been evicted.** Only attachment *bytes* are
    reclaimed; message history has remained complete and searchable, so
    REQ-053's "no retention cutoff" has continued to hold for messages.
  - **An evicted attachment has left a tombstone, not a hole.** Its metadata row
    — filename, size, uploader, timestamp — has been retained and marked
    unavailable, so a client has rendered "this attachment is no longer
    available" rather than failing an opaque download. The conversation has
    stayed intelligible.
  - **A grace period has protected recent uploads.** An attachment younger than
    a fixed minimum age (24 h) has never been evicted, so a file shared into a
    live conversation could not vanish mid-discussion.
  - **Eviction has been auditable** — each eviction recorded (REQ-251) and
    reported through REQ-214 — so an operator has been able to discover after
    the fact exactly what was reclaimed and why.
  - **Eviction has always been on** for the local backend; upload refusal
    (REQ-216) has followed only when eviction could not recover the space.
- **REQ-216.** When free space has fallen below its floor and neither
  reclamation (REQ-213) nor eviction (REQ-215) could recover it — because
  everything remaining was within the grace period —
  the daemon has **refused new uploads** with a distinct, user-facing error
  rather than failing partway through a transfer or writing into the database's
  reserve. Refusal has been the terminal state, never silent failure, and has
  never affected messaging (REQ-212).

- **REQ-217.** The daemon has been able to expire attachments by **age** — blob
  bytes reclaimed, metadata left as a tombstone (REQ-215) so the conversation
  stayed intelligible — as a standing policy applied continuously, distinct from the two other paths that remove attachment bytes:
  it is not triggered by storage pressure (REQ-215) and it is not the
  compliance-driven, opt-in retention policy that can also age out *messages*
  (REQ-250). The maximum age is fixed at none, so attachments have been kept
  indefinitely, bounded only by REQ-215.
- **REQ-218.** The daemon has run a **periodic maintenance pass** — on its own
  schedule, not merely when other work happened to occur — that has performed
  the storage housekeeping of this subsection: reclaiming orphaned and aborted
  uploads (REQ-213), expiring attachments past the maximum age (REQ-217),
  measuring free space and publishing it (REQ-214), and, under pressure,
  evicting (REQ-215). Running on a timer rather than opportunistically has been
  the point: **an idle tenant is precisely the one whose disk fills without
  anything prompting a cleanup**, so maintenance driven only by incoming writes
  would stop exactly when it was most needed. The pass has been bounded in the
  work it does per run, so housekeeping has never blocked message delivery or
  monopolized the daemon, and its interval has been fixed (five minutes), with a test
  compressing it through the policy it passes.
---

## 11. Rich Text and Message Composition

*Content-level messaging features layered on the core message model (Section 2).*

- **REQ-220.** A message body has supported **inline rich-text formatting** —
  bold, italic, strikethrough, inline `code`, fenced code blocks, blockquotes,
  ordered/unordered lists, **links with text of their own** (`[label](url)`,
  whose real address a reader has seen before one opens), and **tables** — a
  header row, column alignment, formatting, emoji and line breaks in cells; typed
  as Markdown, pasted from a spreadsheet as a table or a picture of one, or built
  in a table editor; shown in the composer as a card that reopens the editor —
  authored in a
  markdown-like syntax and rendered
  by each client per its capabilities (a text frontend renders the same structure
  without proportional styling; the TUI shows code blocks and emphasis in-band).
  The stored body has remained plain UTF-8 (REQ-054) with formatting expressed
  in-band, so no schema change is required, and a client that does not render a
  construct has shown its literal source legibly.

  **Settled by ARCH-100:** a Slack-compatible subset for inline
  emphasis, extended with the list syntax Slack's markup lacks and Markdown's
  labelled links, parsed by one parser in **`libs/octext/`** that every client and the
  daemon's read-aloud use, returning spans over
  the unchanged body. Full dialect, the escaping rules, and the places we
  deliberately diverge from Slack are in [MARKDOWN.md](./details/MARKDOWN.md).
- **REQ-221.** A message has been able to **@mention** a user, and the broadcast
  audiences `@here` / `@channel` / `@everyone`. A mention has been written by
  name (`@ada`) or by id (`<@U42>`, optionally `<@U42|label>`, the form apps
  written for other chat platforms post; [MARKDOWN.md](./details/MARKDOWN.md) §1e); both have been
  resolved under the same rules, a person named both ways in one message has
  been mentioned once, and every client has shown the id form as the person's
  name. A mention has been stored as a
  stable reference (user id) that survives display-name changes, has highlighted
  for the mentioned party, and has driven notification delivery under the
  recipient's per-channel level (REQ-130) — the "mentions" notification level
  *depends* on this feature (ARCH-89).

  Who may notify a whole channel is the workspace's configuration
  (`OPENCHIME_BROADCAST_MENTIONS`: everyone, owners and admins, or nobody),
  from a member count that makes a channel large
  (`OPENCHIME_BROADCAST_LARGE`; 0, every channel; at most 500). From anyone
  else, in a large channel, `@here`, `@channel` and `@everyone` stay in the
  message as text and notify nobody. The rule is the same in a DM and a group
  DM, by their member count. In an encrypted DM the daemon cannot read the
  body, stores no mention for it, and a broadcast there notifies nobody,
  whoever writes it. The daemon decides, and every message
  it delivers, live or replayed, says whether its send stored a broadcast
  mention, so a client counts, notifies and highlights a broadcast mention
  exactly as the daemon stored it, in every channel and not only the open
  one, and after an edit too: an edit stores no mentions, so a broadcast it
  removes counts no more and one it puts back counts as the send stored it.
  Wherever a message is written to a channel, a DM or a group DM (the
  composer, sending it later, a new message, the one a new message sends
  into the DM or group DM it opens, a poll's question, a reply from a
  notification), the client says before sending when a broadcast will notify
  nobody, judged from that conversation's own member list, asked for when it
  does not hold it, and in an encrypted DM that it notifies nobody because
  the conversation is encrypted; and asks for confirmation when it will
  notify a large one, naming how many, or "everyone here" when it has more
  members than the list carries.
- **REQ-287.** Mentioning someone who is **not in the channel** has
  never been silent. The sender has been told — privately, in a notice only they see, since
  it concerns their action and not the conversation — that the mention reached
  nobody, and offered the remedy that fits the channel: **add them**, or **send
  them the message** so they have it without joining, or do nothing.

  **The problem it fixes is not the missing invite; it is the false
  confirmation.** Resolution requires channel membership (REQ-221/ARCH-89) but
  the *highlight* is syntactic — `libs/octext/src/oct/mention.c` marks any `@name`, and the
  client colours the span without asking whether it resolved. So a mention that
  notified nobody renders **identically** to one that worked: accent-coloured,
  semi-bold, apparently fine. The sender has every reason to believe the person
  was pinged and no way to discover otherwise. A feature that fails silently is
  worse than one that is absent, because the absent one does not lie.

  **Public and private are genuinely different and have been treated as such.**
  In a **public** channel the person can already read the message, so the only
  thing missing is the notification (REQ-288) and adding them is a convenience.
  In a **private** channel they cannot see the message at all until invited, and
  inviting them **discloses the channel's history** — the same disclosure
  REQ-036a records for making a private channel public. So the private case has
  named that consequence rather than offering a one-click reflex, and has stayed
  refusable: not every mention of a name is a decision to admit its owner.

  Where the sender cannot add anyone — a DM or group DM, an archived channel
  (REQ-035), or a channel whose membership they may not change — the notice has
  said so plainly instead of offering an action that would fail. The mentioned
  name has also been **rendered as ordinary text rather than as a live mention**
  once known to be unresolved, so the transcript stops asserting something untrue.
- **REQ-288.** A mention in a **public** channel has notified the mentioned
  person **even when they are not a member**, landing in their activity feed
  (REQ-139), because a public channel is one they can already read: the message
  is available to them, and withholding the notification only means they find out
  later or never. In a **private** channel it has NOT — they cannot open the
  message, and a notification pointing at something unreadable is worse than
  silence.

  This is Slack's split, verified in its documentation: a mention in a public
  channel "will receive a notification in their Activity feed", while in a private
  channel they "won't be notified and can't see your message until you invite
  them to join the channel".

  **Deliberately narrow.** Delivery is the **activity feed
  only**: push stays membership-gated, so this never rings a phone about a
  channel somebody never joined. The mention notifies **regardless of notification
  level**, because a mention is a direct address and a non-member has no
  per-channel preference to consult — routing it through their global default
  would apply a setting never made with this case in mind. It touches **three**
  gates: mention resolution, the activity-feed query (where it actually lands —
  without that the row is stored and nobody ever sees it), and push, which is
  left alone on purpose.
- **REQ-307.** A workspace has had **user groups**: a named set of people with an
  `@handle` — `@design`, `@oncall`. Owners and admins have created, renamed and
  deleted them and chosen who is in them; where the workspace allows it
  (`OPENCHIME_MEMBERS_CREATE_GROUPS`, on unless turned off), any member has
  created them too, at most 10 a day, and managed those they created;
  everyone has seen them, in the
  composer, the directory and on a person's profile. A handle has been one
  namespace with people's names and the broadcast words: no group has taken a
  name someone answers to, and nobody has renamed themselves to a group's handle.
  A group has held people, not other groups.
- **REQ-308.** **`@group`** in a message has reached every member of the group
  who can read the channel, each under their own notification level, schedule
  and pause — one decision per person, the one a personal mention gets (REQ-281,
  ARCH-103) — highlighted for them and found in their activity feed as a
  mention. It has been resolved when sent: who joins the group later is not
  reached by what was said before. Members who cannot read the channel have
  been told to the sender, as a person not in the channel is (REQ-287), with
  the total when there were more than the notice names.
- **REQ-309.** A channel has been able to take a **group as a member**, by
  reference: its members have been in the channel through it, following the
  group — added to it, in; taken out, out, unless also added directly. Any member
  of the channel has been able to give it a group or take one away, as any
  member can invite a person. Leaving and being removed have cleared a direct
  membership, and a group has kept its members in; someone in a channel only
  through a group has not been able to leave it, or be removed from it, alone:
  the client has said why and offered a mute. Everyone who gained or lost a channel this way has been told
  at once.
- **REQ-420.** A workspace has been able to turn **short codes into links**:
  its owners and admins have kept a list of up to 50 patterns, each a
  regular expression of a small, linear-time subset and an `https://` address
  its matches fill in, tested as they are written. Every client has shown a
  match outside code and existing links as a link, the first pattern in the
  list winning and matches never overlapping, with the real address seen before
  it opens (REQ-220). The stored body has never changed
  ([MARKDOWN.md](./details/MARKDOWN.md) §4).
- **REQ-222.** A URL in a message has been **unfurled** into a preview
  (its title and description) fetched from the linked page. The fetch has been
  performed **server-side by the daemon** — never by pushing
  arbitrary client-side fetches — consistent with the island model. **Unfurling
  is simply on — no switch, no per-tenant disable.** The safety this feature
  needs lives in the fetch itself (the SSRF gate and its caps), not in an off
  button (ARCH-105).
- **REQ-421.** A message has been able to carry **formulas**, inline between
  `$$` on a line or on lines of their own between `$$` lines, never inside code.
  The graphical clients have typeset a common subset (fractions, sub- and
  superscripts, roots, Greek letters, operators and relations, and grouping)
  at the message's text size, and shown anything beyond it as its source in the
  code style; the terminal client has shown the source, and read-aloud has said
  "formula". The stored body has never changed
  ([MARKDOWN.md](./details/MARKDOWN.md)).
- **REQ-223.** An unsent composer's contents (per channel/thread/DM) have been
  preserved as a **draft** across app restarts and, for a signed-in identity,
  synced across that user's devices, so a half-written message has not been lost.
  **Settled by ARCH-101:** server-stored, in its own `drafts` table
  keyed `(user_id, channel_id, thread_root)` with its own ops — deliberately not
  the `client_settings` bucket, which is partitioned per frontend and would leave
  a GUI draft invisible in the TUI. `thread_root` is in the key (0 = the channel), so a thread's draft is a
  client matter and never a migration.

  **A draft is user content, with the consequences that follow.** It is in scope
  for compliance capture (REQ-276). For DLP (REQ-277) the *timing* is what
  matters: that requirement redacts on write, and applying it literally to a
  draft would rewrite the author's own half-typed text underneath them on every
  save. **Decided: redaction happens once, at send.** DLP over a draft is
  **advisory — it may flag, never rewrite** — so the author's own unsent text is
  never mutated underneath them, and the single point at which content is
  redacted stays the moment it becomes a message.

  **The surface follows Slack's as closely as it can.** A conversation holding an
  unsent draft is marked in the sidebar, the draft is restored into the composer
  on returning to it, and it clears on send — the behaviour people already have
  the habit for. It is not counted as unread: it is your own text and must not
  make a channel look like it wants attention. The hub Slack pairs this with is **REQ-228** — the Drafts,
  scheduled & sent pane, reached from the Home sidebar rather than the rail,
  which is not where Slack puts it.

  **Beside it, up to ten NAMED drafts a conversation.** Text can be set aside
  under a name from the send button's menu, which empties the box, and loaded
  back from the same menu, which takes it out of the list (its text is the
  composer's again, and what was in the box is set aside as "Earlier"). Sending
  clears the composer's draft only; named drafts stay until loaded or deleted.
  They are listed in the Drafts pane under their names. Not in threads, New
  message or the terminal client.
- **REQ-422.** The graphical clients have **checked spelling** in the
  composer, in English: a word they do not know has been underlined once the
  caret has left it, with up to five suggestions, "Add to dictionary" and
  "Ignore" on it, and choosing a suggestion has replaced the word, undoably.
  Code, links, mentions, channels, emoji, times and words with digits have never
  been flagged. A person's own dictionary has followed them to their other
  clients of the same kind, and the check has been theirs to turn off. The word
  list has been compiled in, so nothing has been sent anywhere to check it. The
  terminal client has had none.
- **REQ-224.** A user has been able to **schedule a message** for future delivery
  to a channel or DM, or as a **reply in a thread** (it fires into that thread, not
  the channel, and fails with a reason if the message it answers was deleted); the
  message has been held until its send time, then
  delivered through the ordinary path (REQ-090), and cancelable before it fired.
  **Settled by ARCH-102:** held in its own `scheduled_messages`
  table rather than in `messages` — it is not a message yet, and a "pending" flag
  would make every history, search, backfill and unread query responsible for
  excluding it. Fired by a daemon sweep on its own ~15 s timer (storage
  maintenance's five minutes is not a send time), delivered through the ordinary
  send path so mentions and notifications cannot diverge, with the **daemon
  minting the idempotency token at fire time** — the client's token belongs to
  the scheduling request. Editable and cancelable until it fires. A channel
  archived or an author removed in between marks it **failed with a reason the
  author sees**: a message promised and not sent is the one case where silence is
  indefensible.

  Surfaced in the **Scheduled** tab of the Drafts, scheduled & sent pane
  (REQ-228), which is where Slack puts it and where a user goes looking.
- **REQ-228.** A user has been able to reach one place holding **everything they
  have written but not said, and everything they have said** — drafts (REQ-223),
  scheduled messages (REQ-224) and a **sent list**: their own messages, newest
  first, grouped by day, across every conversation they can see, each row naming
  its destination and reading its first line. Slack's *Drafts & sent*, reached
  from the Home sidebar rather than from a top-level destination, carrying a
  count of the drafts waiting in it.

  **The sent half needs no server surface of its own:** REQ-080's search already accepts a
  filters-only query, scopes results to what the user may read, orders newest
  first and pages on a keyset cursor, so "everything I sent" is `from:<own name>`
  through the query that exists.

- **REQ-229.** A user has been able to start a message **before choosing who it
  is for** — composing in a first-class pane, addressing it either to **one
  channel** or to **one or more people**, never a mix of the two, because a
  channel and a person are two conversations and a message goes to one. The
  half-written result — the words **and** the recipients — has been **preserved as
  an unaddressed draft** (REQ-223, ARCH-101) so closing the pane has not lost it,
  and reopening it has restored both. The pane's text has never been filed as any
  conversation's draft. Sending has resolved the recipients into the right
  conversation: an existing channel, a direct message, or a group DM (REQ-056),
  and a send that could not be resolved has returned the message to the pane with
  the reason rather than appearing to have succeeded. Addressing has offered only
  destinations a message can actually reach: not a removed account, not an
  archived channel, and not a channel the user has not joined.

- **REQ-225.** A user has been able to post a **poll** — a question with options
  other members vote on, results tallied and shown live — as a first-class message
  type rather than via an external app (ARCH-119). A poll is posted anywhere a
  message goes —
  a channel, a DM, a group DM or a thread — except an encrypted DM. It has two to
  ten options; its maker chooses whether several may be picked, whether it is
  anonymous, and an optional deadline, any date and time in their own time zone,
  after which it takes no more votes. Its maker can change all of that until
  anyone votes, and after that its question and deadline, closing it at once if
  they like. A vote replaces the voter's whole selection, can be withdrawn,
  and notifies nobody; every member sees the tally move, and only the voter sees
  their own choice marked. Who picked what can be asked of any poll but an
  anonymous one, which the daemon refuses. Deleting the message deletes the poll.
- **REQ-226.** A user has been able to share a **snippet** — a named, multi-line
  block of text or code with optional syntax highlighting — as a first-class
  object distinct from an inline fenced code block (REQ-220), so a long paste has
  not flooded the transcript. Its uploader has been able to edit its title,
  language and text, while a message of theirs could be edited (REQ-051); readers
  have been shown the new text, marked edited, and no earlier version is kept.
- **REQ-387.** A user has been able to hide part of a message as a
  **spoiler** — inline (`>!text!<`) or as a block with an optional label — that
  a reader sees only when they choose to reveal it, in every client ([MARKDOWN.md](./details/MARKDOWN.md)
  §1d). What a spoiler hides has been left out of search for everyone, its
  author included, so searching for a word cannot reveal it.
- **REQ-388.** A user has been able to post a **to-do list** — a message whose
  body is a title and a task per line — whose tasks anyone who can read it has
  been able to mark done or not done and add to, each change shown live with who
  made it, and whose title its author has been able to rename. A list holds at
  most 200 tasks, each named once; it is placed, permissioned, moved and deleted
  as its message is, and an encrypted DM holds none ([PROTOCOL.md](./details/PROTOCOL.md) §5.16o,
  [SCHEMA.md](./details/SCHEMA.md) §3bx).

---

## 12. Message Organization and Retrieval

*Ways to mark, find, and revisit individual messages.*

- **REQ-230.** Any channel member has been able to **pin** a message to its
  channel; pinned messages have been listed for the channel, visible to all
  members, and unpinnable by any member, someone else's pin included; a channel
  has held at most 100, and pin state has survived a reconnect (ARCH-90).
- **REQ-231.** A user has been able to **save (bookmark)** any message they can
  read into a private, personal list for later retrieval, visible only to them.
  Leaving a channel has removed its messages from the list (ARCH-95). The list
  has been a **to-do list**: a saved message can be checked off as done and back,
  and a user has kept **to-do items of their own** that are not messages (a text,
  a due time, a reminder), no more than 500 open. Open items have been shown
  first, those due soonest at the top; done ones for 30 days.
- **REQ-232.** Every message has had a stable **permalink** — an addressable
  reference resolving to the message in its channel/thread — that a client could
  follow to **jump to that message** in context, loading surrounding history as
  needed, and has survived a channel rename (REQ-036; ARCH-96).
- **REQ-233.** Folded into **REQ-283**, the single reminder requirement — one
  mechanism, one delivery path (the activity feed and the notify path, never a
  bot DM, per REQ-275).
- **REQ-234.** A user has been able to **star (favorite)** channels and DMs and
  organize their sidebar into **custom sections** — per-user view state that has
  synced across their devices without affecting other users. Mechanism:
  both halves live in `oca_sidebar_opts` and persist through the daemon's
  `client_settings` bucket, so the client stores nothing locally (ARCH-88) and the
  state follows the account. A conversation appears exactly once — a section lifts it
  out of Channels/DMs and a star lifts it out of everything, with the star taking
  precedence. Caps refuse rather than evict: 32 stars, 8 sections, 32 conversations
  per section. A workspace has also been able to **pin** up to 12 public channels,
  in its order, to the top of everyone's sidebar (`OPENCHIME_PINNED_CHANNELS`): a
  pinned channel is shown there alone, above Starred; a person may close the group
  but not remove it or unpin.
  Beside a person's own sections, the workspace has been able to give **everyone the same
  folders**: up to 16, each of up to 64 public channels, set by whoever runs it
  (ARCH-127), below each person's own sections and above Channels. A person has
  been able to collapse a folder but not hide or change it; a channel they starred
  or put in a section of their own has stayed there.
  A person with no sections has been **offered some**, from what is posted where:
  channels busy most days, channels where a few people announce, and channels
  gone quiet. They have been made only when asked for, and declined for good; no
  channel has been sorted by itself.
- **REQ-401.** A user has been able to **save a search as a channel**: from the
  search screen, a channel that sits in the channel list beside public and
  private channels, with its own icon, showing what its query finds (REQ-080,
  REQ-081), history included, and gaining each new match as it is posted. It
  has been one of two scopes, fixed when it was made: **public**, matching
  public channels only and open to members added as to any channel, or
  **personal**, matching also its maker's private channels and DMs and holding
  its maker alone. A person has held at most 20 ([SEARCH-CHANNELS.md](./details/SEARCH-CHANNELS.md)).
- **REQ-402.** A search channel's contents have been **derived, never stored**:
  reading it has run its query, so edits, deletes and tombstones have been
  reflected as search reflects them. It has been **read-only** — no message has
  been posted into it, and it has not been renamed, re-scoped or archived — and
  its maker alone has changed its query, the change said in it to everyone in
  it. Nothing about a conversation its members cannot read has been disclosed by
  it, not even that one exists. Its unread badge has been off by default.
- **REQ-235.** A user has been able to **mark a message (or a whole conversation)
  as unread**, moving their read marker back so the conversation re-surfaces as
  unread for later attention, without altering anyone else's state. This has been
  a per-user adjustment of the read cursor the daemon already maintains
  (REQ-090/095, `CLIENT_ACK`). It has taken effect at once and on every device
  the user is signed in on: the badge has counted again from the marked message,
  the new-message divider (REQ-236) has moved there, and staying in the
  conversation has not read it again until the user left and came back.
- **REQ-236.** A client has shown a **new-message divider** marking where unread
  messages begin in a conversation, and offered **jump-to-unread** (and moving
  between unread conversations by keyboard), so a returning user has found the
  first thing they had not seen without scrolling. This has been derived
  client-side from the per-user read cursor (REQ-090/235); no server change is
  required. A person has been able to choose what opening a conversation does
  to it: mark it all read, or leave unread what has not yet been on their
  screen, the read cursor following what they have seen.
- **REQ-237.** A client has offered **aggregate unread views** — an "all unreads"
  surface showing unread messages across every conversation in one place, and an
  **unreads-only** sidebar mode hiding read conversations — so triaging a backlog
  has not meant opening each channel.
- **REQ-238.** A user has been able to **mark all as read** — clearing unread
  state across the workspace, or catching up channel-by-channel — advancing every
  read cursor to the latest message in one action (REQ-090/235). A person who
  wants a moment's thought has been able to have it ask first, saying how many
  conversations it will clear.
- **REQ-389.** A user has been able to **collapse a message** — fold it away to
  one line in the transcript, and expand it again — for themselves alone. What
  they collapsed has stayed collapsed on every device they use, and has been
  nobody else's business: no one else sees it folded ([SCHEMA.md](./details/SCHEMA.md) §3bi).

---

## 13. User Profiles

*Per-user identity presentation beyond the display name already carried on
messages (author name, ARCH-74).*

- **REQ-240.** Each user has had a **profile** — full name, display name, avatar
  image, title/role text, pronouns, phone, timezone, the voice their messages are
  read aloud in (REQ-292), and how their name is pronounced, which the profile
  card plays in that voice where the workspace reads aloud — set by the user and
  shown wherever the user appears. Avatars have been stored as image assets in
  object storage (ARCH-17), not SQLite.

  Beside these fixed fields, a workspace has had **profile fields of its own** —
  department, location, manager — defined by an owner or admin (at most 20, each
  text, a link, a date or a person) and filled in by each person for themselves, shown on the
  profile ([SCHEMA.md](./details/SCHEMA.md) §3bs, §3ck). A field may sit under a
  **section**, a heading the profile groups it under, such as Work. A date is a
  real day, written YYYY-MM-DD and shown in the reader's own format; a person is
  someone in the workspace, picked from a list and shown by name, opening their
  profile, or as "Former member" once they are gone.

  **One screen owns it.** The fields are edited together on a single Edit
  profile card and committed by one button, rather than scattered across a
  dialog per field: two sheets both titled "Edit profile" is one more than a
  person can tell apart. Status is deliberately not on it — it is transient and
  has its own dialog (REQ-241).

  **Full name and display name are both carried, and answer different
  questions** — what somebody is called on paper, and what a transcript calls
  them. Neither substitutes for the other.

  **Timezone is chosen from a list, not typed.** A free-text box asks a person
  to recall an IANA zone from memory and validates nothing. The list leads with
  US and North American zones. What it records is *where somebody is*: quiet
  hours run on the offset the client refreshes from the OS on each connect
  (REQ-136, ARCH-103), not on this field.

  The avatar is an ordinary attachment id (`users.avatar_attachment_id`), so it
  lands in the existing blob store — object storage where one is configured —
  rather than inventing storage; it is readable workspace-wide, and only an
  attachment the setter uploaded can become one. Edit authority over a
  person's profile is their own: an owner or admin defines the workspace's own
  fields, but never fills in anyone's values, which is the simpler half of the
  choice and the one a self-hosted deployment can live with.
- **REQ-289.** A user has been able to **browse the people in the workspace** — a
  directory listing everyone with their avatar, display name, title, custom status
  and presence, searchable by name or title, opening a person's profile. Without
  it the channels directory (REQ-038) has no counterpart for people, and the only
  ways to find somebody are the DM picker and the command palette, both of which
  answer "who do I already know the name of".

  Full name, pronouns, title, timezone and custom status ride `USER_LIST` as
  well as `PROFILE_INFO` for this directory's sake: `PROFILE_INFO` goes only to
  the one connection that asked for a card (or edited its own), so the roster is
  the one place every client learns everyone's. A **phone number does not ride the roster** — it is
  contact detail rather than a name decoration, and reaches a client through
  `PROFILE_INFO` when a card is opened, anyone's in the workspace.
- **REQ-241.** A user has been able to set a transient **custom status** — a
  short text plus an emoji, with an optional expiry — shown alongside their name
  and presence (Section 4), beside names in the member pane and profile
  (REQ-122/240); it has expired even while the user's client was not running
  ([SCHEMA.md](./details/SCHEMA.md) migration 0027, [PROTOCOL.md](./details/PROTOCOL.md) §5.16e).

---

## 14. Compliance and Data Governance

*Data-lifecycle and governance surface for organizations with compliance obligations.*

- **REQ-250.** A tenant has optionally configured a **message retention policy** —
  retain forever (the default, REQ-053) or delete messages/attachments older than
  a set age — applied uniformly and irreversibly once messages age out. This has
  been opt-in for organizations with data-minimization obligations and is **not** a
  paid-tier history *cap* (REQ-053 stands). It has been the workspace's
  configuration, one age for every channel and DM, set by an owner (ARCH-127,
  ARCH-138). A message past it has gone with its files, search entries, pins,
  reactions, summaries and spoken copies; a thread has gone only whole, once
  its newest reply was past it; a forward has kept its excerpt until it aged
  out itself; and a call has gone, with its recordings, transcripts and chat,
  once it ended that long ago. Database backups have kept their own window. A
  change has been audited (REQ-251).
- **REQ-251.** The daemon has recorded an **audit log** of administrative and
  security-relevant actions, **append-only, admin-readable, and kept apart from
  the message store** (ARCH-79). The catalog has covered six families:
  **administrative** (role change, user invite/remove, channel archive,
  retention or storage-policy change), **account lifecycle** (registration,
  password change, invite redeemed, owner bootstrap), **security** (a successful
  sign-in, session revocation, failed authentication, denied privileged action),
  **moderation** (a moderator deleting another user's message, removing a member
  from a channel, filing and resolving a report), **integration access** (each
  read, search and post made through the MCP surface or the Pulse API, REQ-325,
  REQ-353), and **compliance capture** (a capture credential's mint, grant,
  revocation and reads, REQ-341). A sign-in is recorded when a credential is proven
  — a password or an identity-provider token — and not when an
  already-authenticated session reconnects, so the log answers "who signed in,
  when" rather than counting reconnects. Each entry has recorded when, who acted, what action, on what
  target, and the outcome — **never the secret involved**: that a password
  changed, never the password; that an invite was redeemed, never the token.
- **REQ-251a.** The audit log has been **bounded**, since an unbounded table on a
  finite disk is the failure mode REQ-212 exists to prevent: entries older than a
  fixed maximum age (365 days) have been dropped by the maintenance pass (REQ-218).
  "Append-only" has therefore described how entries are *written* — never updated,
  never selectively deleted — rather than promising infinite retention.
- **REQ-251b.** **Retention has been by age alone, applied per family** (365
  days each): an entry has left only by growing old, so no volume of one family's
  entries has been able to push another's out. A flood of failed sign-ins has been
  bounded by the authentication rate limits (REQ-191), not by the audit log.
- **REQ-252.** A tenant subject to legal/compliance obligations has been able to
  place a **legal hold** on message history (including DMs, subject to
  authorization policy), suspending retention (REQ-250) for the held scope.
  The *export* and *DLP* halves are their own requirements — REQ-276 and
  REQ-277 — because they are different features with different risk: one reads,
  the other writes to other people's messages. Legal hold is this requirement.
  **The hold is one switch for the whole workspace**, `OPENCHIME_LEGAL_HOLD`,
  the operator's, placed and lifted by a restart and audited: while it is on,
  retention removes nothing, no file is reclaimed, and the original of every
  message deleted or edited is kept beside it, out of every client's reach,
  for compliance capture (REQ-345). Holding one person or one channel is not
  offered.

- **REQ-253.** A tenant has been able to **provision and deprovision
  accounts via SCIM 2.0**, served by the workspace's own daemon at `/scim/v2/`
  and authenticated with a **bearer token** the operator sets, so a self-hosted
  box uses it with or without the OpenChime services. It provisions **users
  only**, never groups: an account is made **bound to an address** and becomes
  the person whose provider first verifies that address at sign-in, so SCIM
  never handles a password; it is renamed, **deactivated** (as removing a member
  is, its sessions ended and its history kept) and brought back, and never
  erased. **Owners and admins are out of its reach.** Every change is audited,
  never with the token ([AUTH.md](./details/AUTH.md) §8.14). A box with no token manages accounts
  locally instead (REQ-024/033).

- **REQ-276.** A tenant has been able to **capture its history for compliance** —
  every message, thread, file, channel and user, including **edits and deletions**
  where retention preserved them — so an eDiscovery or archiving system holds a
  faithful record without a human exporting files by hand.

  **Two delivery mechanisms, because the market has two and they are not
  interchangeable.**

  **(a) Vendor-format push (Global Relay EML).** The archiving vendors define the
  interchange, not the chat products: Mattermost's "Actiance XML" is Smarsh's
  ingest format and its "Global Relay EML" is Global Relay's. The reachable one for
  us is **RFC-5322 email**, because it turns up twice independently — Global Relay
  ingests it, and Microsoft **Purview**'s third-party connectors (the documented
  Slack path uses 17a-4's DataParser) convert messages *into* email and import them
  to mailboxes before litigation hold and retention apply. RFC 5322/2045 are public
  and any mail parser validates our output locally, which no gated vendor schema
  allows.

  **Transport is SMTP, and that is a real dependency.** Global Relay and Proofpoint
  are *journaling* destinations: the platform mails each record to a per-customer
  address using vendor-issued SMTP credentials (Mattermost's config is customer
  account type A9/A10/Custom plus SMTP user, password, address, and for Custom a
  server and port). Actiance XML and CSV are written to a **local directory** for a
  collector to take instead. So:

  | Mechanism | Delivery | New machinery |
  |---|---|---|
  | Global Relay EML / Proofpoint | SMTP submission, authenticated | MIME assembly **+ an SMTP client** (AUTH, TLS, queue, retry) |
  | File drop | Files in a spool directory | Encoder only |

  The **file drop needs the least** — same extract, no network client, no
  credentials, nothing new to fail under someone's compliance obligation. SMTP
  journaling needs vendor-issued credentials to test against.

  **(b) A first-class pull API, ours, documented and published.** A whole-instance
  read interface for a compliance consumer that wants to fetch rather than be sent
  to. Deliberately **our own**, not a Slack impersonation: Slack publishes no
  machine-readable Discovery spec (its OpenAPI repo carries only the Web and Events
  APIs; `api.slack.com/admins/discovery` is 403; there is no `docs.slack.dev` method
  page), so "wire compatible" would be guesswork about field names. We conform to
  what we can verify and document it properly instead.

  **Constraints that follow from decisions already made here:**

  - **The caller is not a person.** A compliance consumer authenticates with an
    owner-minted **scoped, revocable, audited** credential — never a user session,
    which would hand it every user-facing operation and would die when that owner
    signs out everywhere (REQ-182).
  - **Paging is a keyset cursor**, never an offset — the same reasoning as search
   : a message posted mid-export must not make a row repeat or vanish.
  - **DMs and private channels are the point and the danger.** Including them is
    what makes it a compliance tool, so it is a deliberate, separately audited act.
  - **The self-hosted operator already has the database**, so this earns its keep in
    the managed model (ARCH-76) and wherever a connector is the requirement.
  - **A vendor is named as "supported" only once its ingest has been tested.**

  For contrast, **Pumble** offers a workspace-owner ZIP of PUBLIC channels only — no
  DMs, no private channels, no API, deleted 10 days after download. Compliance
  capture is a differentiator in this segment, not table stakes.

  **Settled by ARCH-122**, with the design in
  [plans/COMPLIANCE-CAPTURE.md](./plans/COMPLIANCE-CAPTURE.md): the file drop is
  built first, the pull API second and SMTP journaling after them, all three
  reading one record of what changed. What a captured record holds, who may
  read it and how a person becomes an email address are REQ-340–345.

- **REQ-340.** Compliance capture has delivered **one extract schema** in every
  mechanism: a captured **message, edit, deletion, draft, file, channel and
  user** has each been a record with its own fields — the ids it concerns, the
  server's timestamps (REQ-050), its author or actor, and its content as stored
  — and a record has carried the same fields as `X-OpenChime-` headers of its
  EML and as members of its pull-API JSON, so an archive fed by one mechanism
  has held what an archive fed by the other holds. Every record has had a
  **capture sequence number**, server-assigned and strictly increasing, which
  is the cursor each mechanism keeps and the key the pull API pages by
  (REQ-276's keyset cursor). Turning capture on has begun with a **baseline**:
  every channel, user and stored message as it stands, marked as a baseline,
  since what changed before capture was on was not recorded (ARCH-122).
- **REQ-341.** The pull API has been read with a **capture credential**, never
  a user session (REQ-182): **minted by an owner**, shown once and **stored
  only as its hash** (as a session token is, ARCH-58), carrying a label and a
  **scope**, **revocable** by any owner with effect on the next request,
  **rate-limited** per credential, and **audited in a family of its own** —
  each mint, grant, revocation and read recorded as REQ-251's compliance-capture
  family, never the credential itself. A credential has been able to read
  through the pull API and nothing else: it has opened no session, sent
  nothing and held no role.
- **REQ-342.** A captured person has been given **an email address by one
  rule**, the same in the EML and the pull API: the address a sign-in
  provider **verified**, else the **address on the profile**, else
  `<username>@<workspace address>`, **marked as synthetic** wherever it
  appears, so an archive has never taken a made-up address for a mailbox
  someone reads. A record has also carried the user's id, so the person stays
  identifiable when the address changes.
- **REQ-343.** **Private channels, DMs and group DMs have been a separate
  grant.** A capture credential has read public channels, their messages and
  files, and the workspace's users by default; private channels, DMs, group
  DMs and drafts have been read only under a second scope granted by an owner
  as **its own audited act**, never implied by the first. The file drop and
  journaling have taken the same two scopes from the operator's configuration,
  and the daemon has recorded in the same audit family which scopes were in
  force whenever they changed. Records outside a reader's scope have been left
  out, not blanked. An encrypted DM (REQ-314) has been captured as the
  conversation, its participants and each message's id, author and time —
  never its content, which the daemon has never been able to read.
- **REQ-344.** **Edits, deletions and drafts have been captured as they
  happened**, which is what REQ-276's "where retention preserved them" has
  meant: the daemon keeps only a message's latest text (REQ-051) and nulls a
  deleted one's (REQ-052), so capture has recorded each change when it was
  made — an edit as a record with the new text and a reference to the record
  holding the old, a deletion as a record of who deleted it and when,
  author or moderator, and a restore inside REQ-052's two minutes as a record
  of its own. A draft (REQ-223) has been captured as stored user content each
  time its stored text changed and when it was cleared. What a DLP webhook
  (REQ-277) rewrote has been captured as it was stored: the original was
  never stored, so it has never been captured.
- **REQ-345.** **A legal hold has widened what capture has, never narrowed
  it.** Where a hold (REQ-252) has kept an original that would otherwise have
  gone — a body retention (REQ-250) would have removed, or the prior text of
  an edited or deleted message — capture has included it, marked as held, and
  the record of its eventual release has been captured too. Capture has not
  depended on a hold: it has recorded every change whether or not one was in
  force, and lifting a hold has removed nothing from an archive.

- **REQ-277.** A tenant has been able to apply **data-loss prevention to messages
  before they are stored** — content is offered to a configured **DLP webhook**, and
  what the webhook returns is what gets posted. A redaction therefore *replaces* the
  message on the way in; the original is never stored, never delivered, and never
  needs recalling.

  **Drafts (REQ-223) are advisory only** — see REQ-223.

  **This is deliberately not Slack's model.** Slack's Discovery API redacts
  *afterwards* (`discovery.chats.tombstone`), which needs a restore window, a
  tombstone rendered faithfully in every surface — transcript, thread, search, pins,
  saved items, files, exports — and accepts that the original was already delivered
  to everyone. Redacting **at send time** removes all of that: there is no
  after-the-fact mutation of other people's messages, no second deletion semantics
  beside REQ-052's, and nothing to un-show.

  **The example to ship and test: US Social Security numbers.** A reference webhook
  that rewrites `123-45-6789` to a redaction marker, to be exercised in the test
  suite so the contract is executable rather than described — the daemon posts the redacted
  text, and the original never reaches the database.

  **The constraints, which ARE the compliance posture:**

  - **The send path becomes blocking on an external call.** Timeout, retry and
    failure policy are the feature: **fail-open** (post the original when the webhook
    is unreachable — availability first, and a gap in enforcement) or **fail-closed**
    (refuse the send — enforcement first, and the product stops when the webhook
    does). It must be configurable and it must be logged either way, because "which
    one was in force" is the first question an auditor asks.
  - **Latency is now in the user's send.** A budget belongs in the config, and
    exceeding it is a failure that hits the policy above.
  - **The webhook sees everything before anyone else does**, including DMs. That is
    the most sensitive egress in the product and needs its own scope, its own audit
    family, and TLS with a pinned or operator-supplied trust anchor.
  - **Edits and attachments.** An edit is a new send and goes through the same path.
    A file's content is checked too, after its bytes are in and before the upload
    is confirmed, up to a size the operator sets; nothing is made from it (a copy
    in the object store, a preview) before its verdict, and a larger file falls
    under the failure policy.
  - **Every way words are stored.** Besides a message, a reply and an edit: a
    poll, a to-do list's tasks, voice input's free talk, a scheduled message
    (when it is scheduled or changed), an incoming webhook's post, a web widget
    visitor's message, and a call's transcript before its lines are stored. An
    encrypted DM cannot be read and is sent unscanned and audited, or refused,
    as the operator chooses. A feed's items, which come from outside, are not
    checked.
  - **Who receives it.** A self-hosted workspace's endpoint is the operator's
    own, signed with their secret, so its content goes to no third party. A
    managed workspace's may be the OpenChime services': the one place a service
    the project operates is in the message path, and only while DLP is on.

  **Decided** (ARCH-141, [DLP.md](./details/DLP.md)): fail closed by default; a
  message's budget 1 s (at most 5 s), a file's 10 s, files to 25 MB; one retry
  inside the budget; the endpoint's API documented as a versioned contract, so
  an operator can build their own.

- **REQ-360.** A team has been able to **move its history into OpenChime, and an
  operator to take a portable copy out** (ARCH-124). The export has been
  **one documented, versioned, compressed file** ([EXPORT.md](./details/EXPORT.md)): one JSON Lines
  file per kind — users, channels and DMs with their members, messages with
  their threads, reactions, pins, attachments — the attachments' bytes beside
  them, and a manifest carrying the format version, record counts and digests. It has been
  **signed by the workspace, and not encrypted**: anything changed in it, taken out or put in
  since has been found before any of it was trusted, and a file signed by somebody else has
  been told by its key's fingerprint.
  It has been written by an operator command of the daemon binary, run against
  the workspace's own database. The import has read the same file into a
  fresh or existing workspace, keeping **each message's original time and
  author**: a person has been **matched to an existing account by email**, and
  one with no match has been **created deactivated**, so authorship survived
  without opening an account nobody asked for. Invited later at that address, they have
  had that account, with what was in it. All of an export has gone in or none of it has, and
  the same one twice has added nothing. The import has written **a log, with a report at its
  end**: who was matched and who was created, and whatever did not come as it was. Sessions, credentials, encrypted DMs and drafts have never been
  exported.

  **The project's own converters have moved teams from other products.**
  Converters for Microsoft Teams, Slack, Mattermost and Zulip have been built
  here, as a command of their own beside the export and the import, reading
  and writing the published format. Teams has been read through an Entra app
  registration the customer creates; the project has published none. Slack has
  gone both ways, and the copy written for Slack has carried plain messages
  only, with what it drops documented. Mattermost has gone both ways, and a
  message longer than Mattermost's 4,000 characters has been cut with a marker
  and listed in the converter's report. How Zulip's topics map has not been
  decided.

  **This is migration, not compliance capture (REQ-276) or legal hold
  (REQ-252).** Capture is continuous, keeps edits and deletions, and delivers to
  an archive the tenant names; a hold suspends retention. An export is one
  operator's copy of the history as it stands, taken to move a team.

  **It has been customer-side only, in every deployment model (ARCH-76).** The
  export has been written by the tenant's own daemon to a place its operator
  chose, and the import read by one; no service the project operates has read,
  carried or stored either, so central has still never read message content
  (REQ-040/041).

---

## 15. Client Experience and UI Shell

*Cross-client UX-parity requirements a competitive analysis against Slack and
Pumble surfaced — capabilities every
graphical client is expected to have, largely independent of the daemon. "The
client" here means each native frontend (ARCH-74); the TUI was the reference for
most of these ([CLIENT.md](./details/CLIENT.md) §3).
**ARCH-92 settles how they are decided:** these are per-frontend renderings of
state the shared core already holds, so there is no cross-client architecture to
choose — which makes each one a per-frontend *obligation*.*

- **REQ-260.** Every client has offered a **command palette / quick switcher** —
  a keyboard-driven surface (the TUI's Ctrl+K, ARCH-83) to jump to any channel/DM
  or run any action by fuzzy search — so navigation and actions have not required
  hunting through menus. (ARCH-92: per-frontend.)
- **REQ-261.** Every client has exposed an **in-app Settings/Preferences hub** —
  notifications, appearance, time format, and sidebar behavior editable in the app
  rather than only via a config file — writing through the client's existing
  settings mechanism (the daemon's per-`(user, client_type)` bucket plus the local
  config file, [CLIENT.md](./details/CLIENT.md) §3). (ARCH-92: per-frontend.)
- **REQ-262.** Every client has offered **theme/appearance selection** — at least
  light, dark, and follow-system — applied in-app. The TUI ships a 256-color theme
  (ARCH-83); the GUIs honor the OS dark-mode signal (ARCH-80). The graphical
  clients' appearance settings have also offered the interface font, chosen
  from a short list of families the system already has (ARCH-97).

  **A theme's ink has cleared 3:1 against the surface it is drawn on**, which is
  what WCAG asks of non-text UI and the floor below which an element is not dim
  but absent. The guarantee has belonged to the *pair*, not the colour: an ink is
  asked for together with the surface beneath it and answered with the next
  stronger one where the pair would not clear, so the faint tier survives where
  it reads and is abandoned only where it never did. Palette-wide and asserted
  from the palette rather than from a screenshot — every ink against every
  surface, in both modes and all four colour schemes — because a check that
  grades captured frames can only fail on a pixel something actually painted: a
  marker no scene draws, or a fill derived per scheme whose other values are
  never rendered, is invisible to it.

  **The graphical clients have offered high contrast**, Off, On or Follow
  system, the default; Follow system is on when the system asks for it
  (Windows' high contrast, a browser's `prefers-contrast: more`, the Linux desktop's `contrast` appearance setting). On, light or
  dark still follows the theme, and a fixed palette of the client's own
  replaces the colour scheme, in which every text ink has cleared **7:1** and
  every control ink **4.5:1** against every surface it is drawn on, asserted
  from the palette as the 3:1 floor is.
- **REQ-263.** A failure of the daemon's own that needs a person — a TLS
  certificate it cannot obtain or renew, one close to expiry — has been shown to
  the workspace's owners and admins in every client, with a distinct warning
  sign, until acknowledged. Every client has presented a **transient error/toast and
  connection-status surface** — a visible, non-blocking channel for failures
  (failed send, rate-limit REQ-190, bad login, storage pressure REQ-214) and for
  connection state (reconnecting with a countdown, REQ-100) — so a failure or a
  dropped connection has never been silent. (ARCH-92: per-frontend.)
- **REQ-264.** Every client has provided a **keyboard-shortcut reference** — a
  discoverable list of its shortcuts (the TUI's `?` help overlay, ARCH-83). (ARCH-92: per-frontend.)
- **REQ-265.** A client's composer has offered **input aids** — inline
  autocomplete for `@user`, `#channel`, and `:emoji:` (REQ-221/072) and a full,
  searchable **emoji picker** (beyond a hardcoded set) that leads with the emoji
  the user uses most — so mentioning, linking a channel, or reacting has not
  required typing exact names. (ARCH-92:
  per-frontend, over the shared `libs/ocapp/src/oca/complete.c` catalogue.)
- **REQ-266.** A client has let a user **view another user's profile** — opening a
  profile pane from a name or avatar anywhere the user appears — showing the fields
  of REQ-240 (display name, avatar, title, timezone, status).
- **REQ-267.** A client's **sidebar** has organized conversations to parity with
  the reference clients — a dedicated **direct-message section**, collapsible
  Public/Private/DM groups, per-user custom sections and starred/favorite
  conversations (whose storage is REQ-234), and a **sidebar search/filter** —
  rather than a flat, unsearchable list. An **unreads-only mode** has collapsed the
  whole sidebar to the conversations with something unread, while always keeping
  the one open so reading it does not make it vanish; it persists with the rest of
  the sidebar state. (ARCH-92: per-frontend.)
- **REQ-268.** A client has provided **first-run onboarding** — a signup /
  first-owner setup UI that redeems the one-time owner setup token or an invite
  (REQ-024/026) into a working account — so bringing up a new tenant, or joining
  one, has not required a command line. (ARCH-92: per-frontend.)
- **REQ-269.** Every graphical client has been **operable without a mouse and
  legible to assistive technology**. Concretely: every action reachable by
  pointer has had a keyboard route; focus has been visible and has moved in a
  predictable order; and the client has exposed its structure — conversation
  list, transcript, message authorship and timestamps, composer, unread state —
  to the platform's accessibility layer, so a screen reader can convey a
  conversation rather than an unlabelled rectangle.

  **On Win32 (ARCH-99)** the client is keyboard-operable in the ordinary
  paths (composer, completion, conversation movement, command palette, shortcut
  sheet) and answers `WM_GETOBJECT` with a **UI Automation provider over the
  self-drawn UI**, raising UIA events, and keeps a real system caret at the
  drawn one so assistive technology can follow typing (ARCH-99). The
  **context menus have a keyboard route**: Ctrl+Up / Ctrl+Down put the keyboard on
  a message, Shift+F10 (or the Menu key) opens that message's actions — or, with
  no message under the keyboard, the conversation's own — and the menu that opens
  is walked with the arrows and chosen from with Enter. **Admin → Custom emoji**
  opens from the palette, and its search box and rows take Tab, the arrows and
  Delete ([CLIENT.md](./details/CLIENT.md)). A
  self-drawn UI gets nothing for free here, which is exactly why this is a
  requirement and not an assumption: the cost grows with every pane added.

  **Motion can be reduced.** A graphical client has offered a **Reduce motion**
  preference — Off, On, or Follow system, the default — and, following the
  system, has read the platform's own setting (Windows' "Show animations", a
  browser's `prefers-reduced-motion`). Reduced, nothing on screen has moved for
  its own sake: the highlight on a message jumped to has held and then gone
  without fading, the upload tray's bar has shown its figure without pulsing,
  easing or a moving light, and the caret has been steady ([CLIENT.md](./details/CLIENT.md),
  Preferences).

  **The approach (ARCH-99): accessibility is implemented *for* the custom
  controls, not by retreating from them** — the self-drawn surfaces are the
  product's rendering strategy (ARCH-82/98) and a deliberate choice.

- **REQ-290.** Every element a user can act on in a graphical client has carried a
  **stable, unique automation identifier** — Win32's UIA `AutomationId`, and the
  equivalent on each other platform — that does not change with layout, wording,
  window size, theme, language or the element's position in a list.

  **Why it is a requirement of its own.** REQ-269 is about what assistive
  technology can *convey*; this is about what it can *address and press*.
  Screen readers, voice control and switch access locate a control by its id
  and act on it through UI Automation, and they cannot do that reliably by
  coordinates, visible text or tree position: coordinates move whenever a pane
  is re-laid out, visible text moves when wording or locale changes, and tree
  position moves when a list gains a row.

  **The identifier is part of the control.** It is assigned where the control
  is defined, is reviewed like any other name, and does not change casually — a
  renamed id is a breaking change to the accessibility tree in the same way a
  renamed wire field is to the protocol.

  **Dynamic elements get composed ids**: a per-conversation row is
  `conv.<channel_id>`, not `conv.3`, because the third row is a different
  conversation tomorrow. The id is derived from the thing's identity, never from
  where it happens to be drawn.

  **On Win32,** every rail and shelf row,
  conversation, message, composer control, formatting button, filter chip, tab,
  pane row and modal button carries an id and — where it is a control rather than
  content — an `InvokePattern`, so a client can press it rather than click at a
  measured point.

  **Invokes are marshalled, not executed where they arrive.** UIA calls come in on
  an RPC thread; the app posts the element's token to its own window and runs it
  there, because every rect, menu and model pointer it touches belongs to the UI
  thread. Each token ends in the same call the mouse path makes, so an invoke and
  a click cannot do different things.
- **REQ-423.** A person has been able to **follow a second conversation
  beside the first** in the graphical client: a split pane in the thread pane's
  place, with its own header, transcript, scroll position and composer, which
  marks its conversation read as the main pane does, and closes when a thread
  opens. (ARCH-92: per-frontend.)
- **REQ-394.** A person has been able to **arrange the graphical client's
  navigation rail**: hide the views they do not use and put the rest in the
  order they work in, with Home always first and shown. The arrangement has
  followed their account to their other graphical clients, and a hidden view
  has stayed reachable from the command palette. (ARCH-92: per-frontend.)

---

## 16. Explicitly Out of Scope

*Features present in the reference products (Slack, Pumble) that OpenChime
deliberately does not implement, recorded so each omission is on the record rather
than merely absent. Several are reachable by a third party through
the app platform (REQ-172) or webhooks (REQ-170/173) without being a first-party
feature.*

- **REQ-270.** *(Excluded by decision)* **GIF/Giphy and sticker pickers** have not been a first-party
  feature. In the reference products these are app-provided; an integration
  (REQ-172) could add one. Out of scope for the core client. A GIF copied from
  anywhere has been sendable all the same, by pasting it (REQ-140).
- **REQ-271.** *(Excluded by decision)* **Canvas / collaborative documents** (in-workspace rich documents
  with embedded media and comments) have not been supported — a document-editing
  product adjacent to chat, out of scope for a messaging system.
- **REQ-272.** *(Excluded by decision)* **Lists / tables / project boards** (structured task/records
  surfaces) have not been supported — project-management territory (the space
  Pumble's sibling product Plaky occupies), out of scope. A to-do list posted
  as a message (REQ-388) is not one: it is a message with tasks, placed and
  permissioned as its message is, not a board or a record store.
- **REQ-274.** *(Excluded by decision)* **Slack-Connect-style cross-organization shared channels and
  external DMs** have not been supported. Cross-tenant messaging is precluded by
  the island model (ARCH-4/REQ-040); federation between tenants is a separate
  deployment concern (ARCH-76), not an in-product shared-channel feature.
  Reaffirmed on 2026-10-31: shared channels would reopen the island model
  (ARCH-4, REQ-040) — one daemon trusting another, identities from a foreign
  workspace, and a question of where each copy of a message is stored.
- **REQ-275.** *(Excluded by decision)* A **first-party bot that acts or posts on
  its own** has not been provided: nothing in the product posts, invites or
  changes anything unless a person, or an integration the workspace installed
  (REQ-172), asks it to. Supervised reply — an agent drafts, a person edits,
  rejects or sends — has been an external integration built on webhooks
  (REQ-170/173) and the MCP surface, not a product feature. Two things this once
  excluded have since been admitted, each under requirements of its own in §7: an
  authenticated MCP surface (REQ-320–325, ARCH-120), and a first-party assistant
  (REQ-330–334, ARCH-121). The assistant answers only: it answers a
  person's questions from what they can read, citing the messages it used, and
  takes no action and posts nothing. It runs locally, on the workspace's own
  server with a local model, and nothing it reads or answers leaves the box.
  Summaries of a channel or DM (REQ-310) are a core feature and are not an
  assistant: they answer no questions, take no actions and post nothing.
- **REQ-315.** *(Excluded by decision)* **Translating the clients' interface** into other
  languages has not been provided. It touches every string in every client, and
  is a separate project to be taken up as one, not a feature added piece by piece.
- **REQ-316.** *(Excluded by decision)* **Public channels readable without an account** have
  not been offered. Every reader is a member of the workspace (REQ-031); an
  anonymous view is a large surface with security weight, for little demand in a
  self-hosted product.
- **REQ-317.** *(Excluded by decision)* **Topics as a second level within a channel** —
  naming, renaming and resolving a topic, or requiring one on every message — have
  not been supported. A channel's conversation is one stream with threads under
  its messages (REQ-060); a second level would change how every message is placed,
  read and searched.
- **REQ-318.** *(Excluded by decision)* **Joining a call from a phone line** (dial-in over
  the PSTN or SIP) has not been supported. A phone participant's audio could not
  be end-to-end encrypted (REQ-306), and the bridge would need a SIP or PSTN
  gateway and a paid telephony vendor in the call's path.
