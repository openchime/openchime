# OpenChime — Authentication

How users prove who they are, and how a session is established and revoked.
This is the authoritative design; it is cross-referenced from [ARCHITECTURE.md](../ARCHITECTURE.md)
(ARCH-19, ARCH-55–ARCH-60), [REQUIREMENTS.md](../REQUIREMENTS.md) (§1.2, §8.1), [PROTOCOL.md](./PROTOCOL.md) (§4), and
[SCHEMA.md](./SCHEMA.md) (migration 0002).

---

## 1. Identity sources, one session

A deployment proves identity through one or more **identity sources**, enabled
in its configuration (ARCH-55). They differ only in how identity is *proven*;
all then **converge on a daemon-issued session** (§4), so everything downstream
— SEND, backfill, reconnect, revocation — is identical whichever source was
used.

| Source | How identity is proven | Depends on |
|---|---|---|
| **Local** (§2) | The daemon manages accounts + passwords itself; the password is typed into the daemon's own sign-in page, in the browser (§8.10). | Nothing outside the box — fully air-gappable. |
| **Relay** (§3) | The client signs in with Google, Microsoft or a code mailed to their address through the project's central service, which re-issues a token the daemon trusts. | The project's central service, at login time only. |
| **Direct connection** (§8.5) | The client signs in at an OIDC provider the operator names, and the daemon is the relying party: it exchanges the code and checks the provider's ID token. | The operator's own provider, at login time only. No OpenChime-operated service. |

What a deployment may enable follows from the two deployment models of
ARCH-76, because the relay is one of the OpenChime services a self-hosted box
turns on or not, and the other two sources need nothing from the project.

| Deployment model (ARCH-76) | Sources |
|---|---|
| **Self-hosted** | **Local**, optionally with one or more **direct connections** beside it; and the **relay** when the box is connected to the OpenChime services (`OPENCHIME_ENROLL_URL`) and turns it on (`OPENCHIME_AUTH=relay` or `local,relay`). A connected box may equally leave the relay off and turn on only push, invitation mail, or a name and certificate. A box that is not connected depends on no OpenChime-operated service; on local accounts alone it is fully air-gappable. |
| **Managed** | The **relay**, operated by the project alongside the daemons. |

The relay keeps the daemon lean on that path (it never handles multiple
providers — it verifies one ES256 JWT against the relay's own keys, §3.3) and means a
self-hoster never registers provider apps or holds provider credentials; its
price is a login-time dependency on the project, and the project seeing who
signs in where (§3.4). A direct connection is for the operator who would rather
hold those credentials than pay that price, and it is the only single sign-on a
box that is not connected can have. **SAML is not a source** (REQ-027).

**Sources may be enabled together** — an organization's provider for staff
beside local accounts for contractors or a break-glass owner.

A deployment's sources are set in the daemon's static config (ARCH-26) and
advertised to the client in-protocol via `AUTH_CHALLENGE` (§5).

---

## 2. Local authentication (ARCH-59)

For deployments that run no identity provider. The daemon is the identity
authority.

- **Credentials:** username + password. Passwords are hashed with **Argon2id**
  (the reference implementation, vendored in `external/argon2`) at OWASP's
  floor: 19 MiB of memory, two passes, one lane, a per-user random salt. Only
  the derived hash, the salt and the settings it was made with
  (`argon2id$v=19$m=19456,t=2,p=1`) are stored (`local_credentials`, migration
  0002, in this form since 0062), so the memory cost can be raised without a format change; a hash with
  settings this daemon does not make matches no password. **No OpenChime client
  collects a password.**
  It is typed only into the daemon's own sign-in page, in the system browser, and
  reaches the daemon only inside TLS — directly, or through the client's loopback
  tunnel (§8.10). It is never stored. A password in a frame is refused, in every
  build: the protocol has no frame that carries one, and `AUTH{local}` is refused
  with `AUTH_SOURCE_UNAVAILABLE` (§5).
- **What a password must be** (NIST SP 800-63B rev 4, `libs/openchimed/src/ocd/pwpolicy.c`):
  15 to 128 characters, counted after Unicode NFKC normalization; not one of
  the common passwords of that length in SecLists' list of a million
  (`external/pwlist`, compiled in, compared without regard to case), not one
  character repeated, and not containing the username or the workspace's name
  (when four characters or more) or "openchime", at sign-up, on a change and on
  a reset alike. Nothing else: spaces and every
  printable character are allowed, there are no composition rules, and a
  password never expires. The page says the rule beside the field, and why a
  password was refused. Every password, set or presented, is normalized the
  same way before it is hashed, so the same characters typed on any keyboard
  match. The pages allow pasting and a password manager's fill, and offer a
  "Show password" toggle (a script of the daemon's own, `/showpw.js`).
- **Bootstrapping the first owner:** the initial account (tenant **owner**) is
  created at first run from a one-time **setup token**. There is no config file
  and no configuration variable for it (ARCH-26): the daemon **mints** the token
  itself when a local-mode start finds no owner who can sign in, and prints it
  once to stderr. The owner is created with it on the sign-up page (§8.10). Only
  the newest token works — each start prints one, and a log keeps them all — and
  none works once an owner can sign in. This avoids the chicken-and-egg of "you
  need an admin to create the first admin" without requiring email
  (air-gapped-safe); and since a removed owner is no owner, a workspace whose
  owners were all removed gets a token again.
- **Adding users:** an owner/admin issues an **invite token**; the invitee
  creates the account — username and password — by presenting it on the sign-up
  page (§8.10). A token may be good for one person, for N, or for anyone until
  it expires (REQ-026; the shared kinds make members only), and where the
  daemon's pages open directly it is sent as a link to the daemon's own web
  client (`/app/?invite=<hex>`, [WEB.md](./WEB.md)). Email delivery is never required.
- **Resetting a password:** an owner or admin makes a one-time link for a local
  account (`RESET_CREDENTIAL`; who may reset whom is who may remove whom) and
  sends it to its person, who sets a new password on `/account/reset`: by its
  link where a CA vouches for the workspace's certificate, or by entering its
  code on the sign-in card, whose client opens the page through its own tunnel
  and carries a sign-in the page goes on to once the password is set. The link
  is kept as the SHA-256 of its token, is good for a day and once; using it
  stores the new password under a new version, signs the account out on every
  device, and — if the reset said so — turns its second step off (§8.6), for a
  person who lost their phone and their recovery codes. The new password is
  derived on the auth pool, with no old one to check. Issuing and using a link
  are both audited.
- **Registered-user cap:** the daemon honors `OPENCHIME_MANAGED_MAX_USERS` (0/unset
  = unlimited). Creating a *new* user past the cap — by signing up with an invite or
  the setup token, by a first-time provider sign-in, or by bringing a removed
  member back — is refused with `ERROR USER_LIMIT`; an existing user still logs in, and a removed member
  (`disabled=1`) frees a seat (the count is active people only: a web visitor, an
  agent or a bot takes no seat, [SCHEMA.md](./SCHEMA.md) §3bj). It is a managed
  box's setting, refused without `OPENCHIME_MANAGED_TICKET` outside development
  ([CONFIG.md](./CONFIG.md) "A managed box"); only the daemon can enforce it, since only it
  holds the users table.
- **Brute-force protection (REQ-191):** the daemon rate-limits failed local-auth
  attempts per account **and** per source IP (`libs/openchimed/src/ocd/ratelimit.c`, fixed-window
  counters checked before the hash so a flood can't burn CPU), answering excess
  attempts with `ERROR AUTH_RATE_LIMITED`: five failures per account and
  twenty per source in a minute. The per-source cap is higher than
  per-account, so many users behind one NAT are tolerated while an account-spray
  from a single IP is still stopped; a successful login clears the account
  counter but not the source counter. The sign-in and password pages (§8.10)
  go through the same limiters, by the address the request came from — the
  browser's, or the client's through its tunnel — and a sign-up with an
  invitation that is not valid counts against its source. Accounts made on the
  sign-up page are limited to ten an hour per source (`SIGNUP_LIMITED`, the
  page answering 429), so a team behind one address joins freely and a script
  making accounts on a shared invitation does not.
- **Where the derivation runs:** not on the database writer. The writer checks
  the limiters, a reader fetches the stored credential and its version, a
  two-thread auth pool derives and compares, and the writer finishes the
  sign-in — session, audit — only if the credential still carries that version
  ([SCHEMA.md](./SCHEMA.md) migration 0047). Every write of a password takes a new version from
  a counter that only rises, so a password changed meanwhile, or an account
  removed and its id given to another, fails the sign-in (ARCH-5). A burst of
  sign-ins therefore does not hold up everyone's sends. Changing a password
  goes the same way — the pool checks the old password and derives the new one,
  and the writer stores the new one only if the credential still carries the
  version the old one was checked against; a change that lost that race is
  refused, and the password is whatever the change that won it set. A name
  with no account is checked the same way, against a credential no password
  matches, so how long a refusal takes says nothing of which names exist.
- **A connection that has not signed in is let go:** a failed `AUTH` is a fatal
  `ERROR` and the connection is closed, so another try is a new connection the
  limiters count afresh; and one not signed in within 60 seconds of being
  accepted (`OCD_UNAUTHED_MS`) is closed, whether it is still in its TLS
  handshake or never said `HELLO`. A connection polling a device code that is
  still live (§8.11) is waiting, not idle: each answered poll starts its 60
  seconds again, so an approval that takes longer signs in on the connection
  that waited, and the code's own life bounds how long that can be.
  The per-source counter stands in front of **every** source: a refused relay
  token and a wrong session token count against the address they came from, the
  check runs before any signature work, and a refused relay sign-in is audited as
  `auth.failed` (or `auth.denied`, when the identity was valid and no rule admits
  it) with its reason and address — never the token. `auth.success` records the
  source and the provider. Behind a TCP forwarder the address is the client's,
  taken from the forwarder's PROXY protocol v2 header — believed only from the
  peers `OPENCHIME_TRUSTED_PROXIES` names (`libs/openchimed/src/ocd/proxyproto.c`), since anybody
  else who sent one could claim any address and walk past the limiter.

---

## 3. OIDC via the central service and relay (ARCH-56)

For social login (Google and Microsoft Entra, per REQ-021, and a code
mailed to the address) without
each operator registering provider apps.

### 3.1 The idea

The **central service** (maintainer-controlled) is the OIDC Relying Party: it
holds the Google and Microsoft client credentials, runs the login flow, and
**re-issues** an OpenChime **ES256 JWT** (§3.3) that the daemon trusts. For this
source the providers' OIDC machinery — their discovery and keys, provider quirks,
multi-provider handling — lives in that service (a higher-level web service),
**not in the C daemon**. The daemon only verifies one JWT signature against the
keys the relay publishes (plus a tiny vendored JSON reader for the claims).

### 3.2 The flow — the client is the courier

The central service **never connects to a self-hosted daemon** — the client
carries the token from center to daemon. This preserves the island model
(ARCH-4): no central→daemon link.

**The client never talks to the provider directly, and never mints PKCE.** It
starts at central, and central runs the whole Authorization-Code-+-PKCE exchange
as the Relying Party. That is what makes the flow completable: the verifier stays
with the party that redeems the code, which is central. A client-minted challenge
would have to be handed over to be of any use, and there would be nothing to hand
it over on.

```
  ┌────────┐  1. GET central <issuer>/authorize     ┌───────────────┐
  │ client │─────(workspace, redirect_uri)─────────▶│    central    │
  │ (app)  │                                        │    service    │
  └───┬────┘                                        └───────┬───────┘
      │                              2. redirect to provider │
      │                                 (central's client_id,│
      │                                  central's PKCE,     │
      │                                  state = {workspace, │
      │                                    client redirect}) │
      │                                        ┌─────────────┘
      │                                        ▼
      │                                  ┌──────────┐
      │                3. user logs in   │ provider │
      │                                  │ (Google) │
      │                                  └────┬─────┘
      │                    4. auth code ──────┘
      │                       to central's callback
      │                            │
      │  5. redirect to the client's own redirect_uri,
      │◀─────carrying the ES256 JWT (aud=<opaque ws id>)
      │
      │  6. AUTH{method=oidc, token}
      ▼
  ┌────────────────┐  verifies signature vs central's published keys,
  │ daemon         │  checks audience==self + not expired,
  │ (acme.example) │  provisions/looks-up user, mints a session (§4)
  └────────────────┘
```

1. The client opens a browser at **central's** `<issuer>/authorize` — the relay's
   issuer is `<origin of OPENCHIME_ENROLL_URL>/v1/workspace/oidc`, the OpenChime
   API's (`https://api.openchime.io/v1/workspace/oidc`), never the bare origin — naming the
   target **workspace** and its own `redirect_uri` — a loopback `127.0.0.1` URI
   on desktop (RFC 8252), or `[::1]` on a host with no IPv4 loopback, or a configured `https` destination.
2. **Central validates that `redirect_uri` before the user authenticates**,
   against an allowlist: loopback per RFC 8252, or exact-match https. Doing it
   at authorize rather than at callback is the point — an unvalidated
   destination is an open redirect that would carry a live token, and by
   callback the user has already logged in.
   Central then redirects to the provider with **its own** `client_id` and
   **its own** PKCE challenge, sealing the workspace and the client's
   `redirect_uri` into `state`.
3. The user authenticates at the provider.
4. The provider redirects to central's callback with an auth code.
5. Central exchanges the code (its own verifier plus its client secret),
   verifies the provider token, extracts identity (subject, email, name), and
   mints an **ES256 JWT scoped to that workspace** (`aud = <the workspace's
   opaque id>`, not its DNS name — see §3.3). It returns it by redirecting to
   the client's `redirect_uri`: **in the query for loopback**, and **in the
   fragment for a configured web destination**, so a browser destination never
   puts the token in a server log.
6. The client presents that token to the `acme.example` daemon in `AUTH`
   (method `oidc`). The daemon verifies it (§3.3) and mints a session.

The client half of this is the browser launch and the loopback listener. The
listener answers the browser only once the daemon has answered `AUTH`, so the
page the person is left on says whether they are signed in — and, if not, why.

### 3.3 The identity token — an ES256 JWT (ARCH-57)

Central issues a **standard JWT** signed with **ES256** (ECDSA P-256 + SHA-256),
carrying the identity claims:

```
{ "iss": "https://central.example",     // the central service — see below
  "aud": "ws_7f3a…9c21",                 // the target workspace's opaque id
  "sub": "<provider issuer>|<subject>",  // stable identity
  "email": "...", "email_verified": true, "name": "...",
  "idp": "google", "tenant": "acme.example",
  "nonce": "…", "jti": "…",
  "iat": ..., "nbf": ..., "exp": ... }
```

The claims and what each means are §8.3.

**The audience is an opaque random id — not the DNS name.** The `aud` value is a
random identifier (≥128-bit) established when the workspace **enrolls** with
central and recorded in central's workspace registry (§3.6); central mints a
token only for a **registered** audience. It is deliberately **decoupled from the
workspace address** — a workspace can change its domain or add a vanity name
(ARCH-14) without invalidating its OIDC identity, and the audience registry is
never consulted for discovery. (The enrollment
flow itself — how the id is proposed and bound — is central's concern,
out of scope for this doc.)

**The issuer above is illustrative, not normative.** It is a string the daemon
compares with `strcmp` and never dereferences — there is no discovery document,
because the keys are read from the relay's origin (§3.4). The daemon expects
the origin of the address it enrolled at (`OPENCHIME_ENROLL_URL`), and an
implementer should not read the example as a URL that has to resolve, or as
requiring a particular subdomain.

The daemon validates it by **fixing the algorithm and trusting only the relay's
keys**
(`libs/openchimed/src/ocd/jwt.c`):

- it requires `alg = ES256` and rejects anything else — this closes JWT's classic
  footguns (`alg=none`, RS256/HS256 confusion) up front;
- it verifies the signature with mbedTLS (ES256 = ECDSA-P256, which mbedTLS
  supports directly; EdDSA/Ed25519 is not supported, so ES256 is the choice);
- it chooses the key by the header's `kid` — the signing key's RFC 7638
  thumbprint, which it computes for each key it holds (§3.4) — and refuses a
  token whose `kid` is absent or names none of them;
- it checks `iss` (central's origin) and `aud` (== this workspace's enrolled opaque id —
  not its hostname — so a token minted for one workspace cannot be replayed at
  another);
- it requires `sub`, `nonce`, `jti`, `iat` and `exp`, refuses a token that is
  expired, not yet valid, or whose life is longer than 300 seconds, and accepts a
  `jti` once — the ids of accepted tokens are held in memory until they expire;
- it JSON-unescapes claim strings and refuses an over-long claim rather than
  truncating it.

The JWT payload is JSON, so the daemon vendors a single-file JSON tokenizer
(**jsmn** — MIT, zero-allocation, ~300 lines, in the same spirit as
picohttpparser) to read the claims, plus a small base64url decoder. A bespoke
compact binary token was considered — to avoid the JSON parser — and rejected:
JWT is a standard, battle-tested format with well-understood mitigations, which
is exactly what a security-critical validation path wants; and the JSON cost is
negligible for a **once-per-login** token. (ARCH-6's "no JSON overhead" rule
targets the high-frequency message path, not the auth bootstrap.)

### 3.4 Trust setup and dependency

- The relay is the central service the box is enrolled with
  (`OPENCHIME_ENROLL_URL`, §8.3): its keys are the ones it publishes, and this
  workspace's **`audience` id** — the opaque registered id described in §3.3 —
  is the enrollment's (§3.6; on a managed box `OPENCHIME_MANAGED_AUDIENCE`,
  §8.7). A self-hoster enabling relay-OIDC enrolls their workspace with central
  once, after which central will mint tokens for that audience.
- **An enrolled box follows a rotation by itself.** It reads
  `<enroll origin>/v1/workspace/oidc/jwks` at boot and daily (`libs/openchimed/src/ocd/relaykeys.c`) — every minute while it gets no
  good answer — over HTTPS verified with the built-in roots and any
  `OPENCHIME_EXTRA_CA`, and trusts the ES256
  P-256 signing keys there, beside a managed box's pinned one
  (`OPENCHIME_MANAGED_RELAY_KEY`). Each answer replaces the last;
  none removes a pinned key, which is the floor whatever central publishes. So
  central rotates by publishing the next key, signing with it a day later, and
  dropping the old one after that, and no box's operator does anything. A box
  that is not enrolled — no `OPENCHIME_ENROLL_URL` — has no relay at all.
- **Dependency is login-time only.** Once the daemon issues a session (§4), it
  never contacts central again; existing sessions survive a central outage. Only
  *new logins* need central up, and the message path never does. Local mode has
  no central dependency at all — which is what lets a self-hosted box run with
  every service off (ARCH-76).
- **Privacy tradeoff:** in relay-OIDC the central service sees *who* logs into
  which workspace (identities, not message content — it never touches
  messages/channels). A self-hoster wanting zero project visibility declines the
  relay and uses local accounts (§1); a self-hosted box with every service off
  (ARCH-76) gives the project nothing to see.

### 3.5 Reconciling with the island model (REQ-041)

REQ-041 states that **a tenant's messages are stored only by its own daemon and
by default go nowhere else, in any deployment model** — and that holds here: data
isolation (REQ-040) is untouched. The central OIDC service is contacted at **login time only** (never
per-message), brokers **identity only** (it never sees message or channel
content), and is **absent entirely in local mode**, hence absent from every
self-hosted box that leaves the relay off.

OIDC is not the only OpenChime service, though — a connected self-hosted box
may also turn on push (ARCH-16), invitation mail (ARCH-85), and a name and
certificate under the service suffix (ARCH-14, §8.9), and may take packages
(ARCH-20) and the app directory (REQ-175); SCIM provisioning (REQ-253) is not
one of them but the daemon's own (§8.14). What unites them, and what REQ-041
actually guarantees, is that each brokers identity, notification or discovery
metadata and **none carries message content**. So federating costs availability
independence and moves no message content; content leaves a daemon only toward
an endpoint the tenant itself configured (REQ-276, REQ-277).

### 3.6 The central service / relay (separate component)

The central service + relay are a **separate system** — a web service, not the C
daemon. Its contract with the daemon is narrow:

- run the Authorization-Code-+-PKCE flow against the configured providers;
- mint ES256 JWTs (§3.3), `iss` the relay's issuer `<origin>/v1/workspace/oidc`, signed by one of the keys it publishes at `/v1/workspace/oidc/jwks`,
  audience-scoped to the requesting workspace;
- maintain the workspace registry (which `audience` ids are valid), binding each
  workspace's opaque id at enrollment (§3.3) and minting a token only for a
  registered audience. This registry is part of the OIDC function and is never
  consulted for workspace discovery, which is plain DNS in every model (ARCH-14).

The daemon's OIDC path is tested with a **test issuer**:
generate an ECDSA-P256 keypair in the test, mint central-style ES256 JWTs, and
hand the daemon the test public key as one of the relay's — the same faking approach as the
existing TLS/netloop integration tests.

**The daemon's enrollment client (ARCH-84).** How a connected box *obtains* its
audience id is implemented daemon-side in `libs/openchimed/src/ocd/enroll.c`, gated on
`OPENCHIME_ENROLL_URL`. On first boot the daemon generates its own ECDSA-P256 keypair +
a random `audience` (`ws_…`), persists them (so they survive restarts), and prints
an `oce1.` **enrollment code** the operator enters on central's enrollment page. The daemon then calls out (CA-verified HTTPS — it dials central, never the
reverse, ARCH-56) to prove possession of the private key and activate the binding.
The enrolled audience is the relay's audience (§3.4): an enrolled box is given none
by hand. The enrollment *flow/registry* remains central's concern; only the
client half is here. Activation is tried once at each start: the first prints the
code and serves pending, and the boot after the operator reserves it comes up
active.

**The address proof.** Central records the address a connected self-hosted
workspace answers at, so it can mail the workspace's invitations and open it
from a link in a notification email, and records it only once the server there
has shown it holds the enrollment key. Once the binding is active and the
daemon is serving, it reports the address in a signed machine request (§8.7's
scheme), `POST /v1/workspace/machine/address` `{"address": "<host>[:<port>]"}`. The
address is `OPENCHIME_MANAGED_ADDRESS` when set, otherwise the first name in
`OPENCHIME_TLS=acme:<names>`, lower-cased, with `:<port>` unless the daemon
serves on 443. A server with neither, one reached only at a public IP address,
reports `{}`: central takes the address the report came from and checks it on
port 443, so 443 must reach the daemon, directly or forwarded ([TLS.md](./TLS.md)), and the
daemon sends no port. A server whose outgoing traffic leaves from a different
address than the one it is reached at (a second uplink, carrier-grade NAT)
needs a DNS name of its own. A managed box reports nothing (its address is
central's own). Either way the address is proved, never taken on trust:
central POSTs
`{"nonce": "<base64url of 32 bytes>"}` to `https://<address>/enroll-proof`, and
the daemon answers `{"signature": "<base64>"}`: the enrollment key's ASN.1 DER
ECDSA signature over SHA-256 of `openchime-address-proof-v1|<aud>|<nonce>`. The
prefix is fixed and versioned, so the signature is good for this check and for
nothing else, and the handshake's `openchime-enroll-v1` signature does not pass
for it. `/enroll-proof` answers `404` until the binding is active, `400` for a
nonce of any other shape, and `429` past five a minute from one address. This
is the one connection central makes to the daemon, and the daemon asks for it.
The report is made at each start and again every two hours while the daemon
runs, so a server whose address changes is proved at the new one within two
hours (`libs/openchimed/src/ocd/address_report.c`). Each round is tried again while central
cannot be reached, asks it to wait (`429`), could not check the address (`422`)
or fails (`5xx`), for up to fifteen minutes; any other answer ends reporting,
and the next start reports again.

**The activity report.** A managed box tells central whether it is in use, so
central can stop its machine while nobody uses it and start it again when it
is needed. Once the binding is active and the daemon is serving, it sends a
signed machine request (§8.7's scheme), `POST /v1/workspace/machine/activity`,
at start, every 60 seconds, and at once when it goes idle or busy:

```
{"version":1,"idle":true,"idleSince":"2026-06-01T12:00:00Z",
 "busy":{"sessions":0,"requests":0,"calls":0,"callWork":0,"outgoing":0,
         "imports":0,"exports":0,"appJobs":0},
 "nextWakeAt":"2026-06-01T13:00:00Z"}
```

The daemon is busy while any count under `busy` is above zero, and idle only
when all are zero: `sessions`, the signed-in clients and connected apps;
`requests`, the HTTP requests the TLS port answered in the last minute (the
health port's probes are not counted); `calls`, the calls in progress;
`callWork`, recordings, transcripts and calls' notes being made; `outgoing`,
push and webhooks queued and mail being sent; `exports`, video exports;
`appJobs`, the apps' commands and jobs; `imports`, an import (which runs with
the daemon stopped, so a report never shows one). `idleSince` is when it last
went idle, `null` while busy. Work that runs on a timer is not busy until it
runs: `nextWakeAt` is when the earliest of it is next due, `null` for none,
from scheduled messages, reminders, feed polls, mail still to fetch,
certificate renewal, and storage maintenance (a day after its last pass).
Both times are UTC. The answers are the address report's: a `2xx` is recorded;
no answer, `422`, `429` or a `5xx` is tried again after five seconds, the wait
doubling to a minute; any other answer ends reporting until the next start
(`libs/openchimed/src/ocd/activity_report.c`, `libs/openchimed/src/ocd/activity.c`). A self-hosted
box keeps none of this and sends nothing: its machine is its operator's. Central may stop the machine
with `SIGTERM`, and the daemon is out within 110 seconds
(`libs/openchimed/src/ocd/stopwatch.c`): each service stops as it does, and a stop
still under way after 105 seconds is logged with what it was stopping, the
database writer is asked to commit what it is doing, and the process ends five
seconds later.

**The daemon's push emitter (ARCH-85).** An enrolled box with
`OPENCHIME_PUSH=on` (central's push gateway at the connection's origin, or
`OPENCHIME_PUSH_URL`) delivers
mobile push (REQ-132/133). The daemon owns a device-token registry
(`REGISTER_DEVICE_TOKEN`); a committed SEND drives an off-hot-path worker that selects
recipients (members − author, past their notification level — ALL, or
MENTIONS when the message mentions them; a priority person pierces it — not
muted, not in DND, holding a token), signs a
**contentless** batch with the enrollment key — the same request-signature scheme
central verifies (§8.7) — and POSTs it to
the gateway, which relays to APNs/FCM and returns stale tokens to prune. Absent on
a box with push off (no enrollment, or neither `OPENCHIME_PUSH=on` nor `OPENCHIME_PUSH_URL`).

---

## 4. Sessions — the convergence point (ARCH-58)

However identity was proven (local password, OIDC token, or an existing session
token on reconnect), the daemon then does the same thing:

1. **Provision/look-up the user** (`users` table). A local user is keyed by
   `users.subject`, `local:<username>`; a person signing in by OIDC by their
   identities (§8.4), of which they may have several — one per way they sign in.
   OIDC users are provisioned just-in-time on first login, as **member** unless
   an `owner:`/`subject:` join rule or an address-bound invite says otherwise
   (§8.4). Local users
   are created by invite (§2).
2. **Mint a session:** a random 32-byte token, returned to the client. The daemon
   stores only **`SHA-256(token)`** (so a database leak does not expose live
   sessions), with `user_id`, `created_at_ms`, `expires_at_ms`, `last_seen_ms`, and an
   optional `device_label` (`sessions` table).
3. **Return `AUTH_OK`** with the session token, its expiry, the user id, and the
   user's role.

- **Reconnect (REQ-100):** the client re-presents its session token
  (`AUTH{method=session}`); the daemon hashes and looks it up, and resumes
  without a full re-auth. The session lifetime is the daemon's to set (REQ-181) —
  it is not tied to a provider token's expiry.
- **Lifetime (REQ-181):** a session lives 30 days from its sign-in
  (`OCD_SESSION_TTL_MS`), or a day in demo mode (`OCD_DEMO_SESSION_TTL_MS`,
  §8.12); no setting varies it. The writer can also
  refuse — and delete — one unused for a given time at its next use, which the
  daemon sets to no limit. "Unused" is measured: a session's
  `last_seen_ms` is written at its sign-in and then, while its connection sends
  anything, at most hourly, in one batched writer job, so it costs nothing per
  message.
- **Revocation (REQ-182):** signing out deletes the session of this device
  alone, or of every device the user has (`LOGOUT`'s scope), or one other device
  picked from the sessions list (`REVOKE_SESSION`); a password change deletes
  them all. Each connection on a deleted session is closed at
  once — it is authenticated in memory, so the row alone would not stop it — and
  re-presenting the token fails. This local revocation is exactly what a stateless provider JWT cannot
  provide, and is the reason the daemon issues its own sessions.

---

## 5. Mode selection and the auth handshake

After `WELCOME` and before `AUTH`, the daemon sends **`AUTH_CHALLENGE`**
([PROTOCOL.md](./PROTOCOL.md) §4) listing the sources this deployment signs people in with
(`OPENCHIME_AUTH`: `local`, `relay`, or both; and each direct connection,
§8.5). The client draws one control
per source and replies with `AUTH`, whose `method` discriminator selects the path:

- `local` — the method's number is kept for the challenge's listing; an `AUTH`
  with it is refused (`AUTH_SOURCE_UNAVAILABLE`, fatal; §2), and local accounts
  sign in in the browser (§8.10).
- `oidc` — a browser sign-in. `AUTH_BEGIN` gets the authorize URL from the daemon;
  `AUTH` then carries an ES256 JWT and the verifier (§8.2): the central-issued one
  (§3.3) for the relay, or, with source `local`, the daemon's own (§8.10); with
  a direct connection's source, the provider's code instead (§8.5).
- `session` — a previously issued session token (reconnect).

The daemon answers with `AUTH_OK` (session established) or an `ERROR`
(`AUTH_INVALID_TOKEN`, `AUTH_RATE_LIMITED`, `AUTH_NOT_ALLOWED`, `AUTH_REQUIRED`).
The whole exchange is §8.1.

---

## 6. Roles (ARCH-60)

Every user holds exactly one tenant-level role — `owner`, `admin`, or `member`
(REQ-030) — stored as a `role` column on `users`. Enforcement lives in the
DB-writer handlers (the single write path); the policy predicates are pure and
unit-tested in `libs/openchimed/src/ocd/roles.c`.

- **Role changes:** `SET_ROLE` applies the policy — only owner/admin
  may change roles, only an owner may grant/revoke owner, an admin may only
  promote/keep members — refusing with `FORBIDDEN`.
- **≥1 owner invariant:** demoting or removing the tenant's last owner is
  refused with `LAST_OWNER` (REQ-030), checked against a live `COUNT(*)` of owners
  who can sign in — a removed owner keeps the role on its row but counts for
  nothing.
- **Moderation delete (REQ-032):** an admin/owner who belongs to the
  channel may delete (not edit) others' messages; `process_delete` performs the
  tombstone after an `ocd_role_can_moderate` check for a non-author and records it
  as a moderator deletion via `messages.deleted_by` (and in the audit log).
- **Invite/remove (REQ-033):** only owner/admin may invite or remove
  tenant members (`ocd_role_can_manage_members`), and only an owner may invite at
  or remove an admin/owner. Invite mints a token for one person, for N, or for anyone until it
  expires (`invites`, REQ-026);
  `REMOVE_USER` deactivates the member via `users.disabled` (migration 0003) and
  revokes their sessions/credentials rather than deleting the row; nothing they
  said goes, their DMs included ([PROTOCOL.md](./PROTOCOL.md) §5.8). Channel-level
  invite/remove for private channels is any member of that channel ([PROTOCOL.md](./PROTOCOL.md)
  §5.7). Wire frames: [PROTOCOL.md](./PROTOCOL.md) §5.8.

---

## 7. Excluded

Deliberate omissions from this design:

- **Email magic-link** local login: it needs outbound email and is not
  air-gapped-safe.
- **Cert-vs-restore interaction** (a self-signed daemon's certificate changing
  when a database is restored onto a new box): handled by persisting the TLS
  identity in the box's identity database, kept and replicated apart from the
  data (ARCH-66b); orthogonal to auth.

---

## 8. The sign-in contract

One exchange serves every identity source of §1, so a client is written once and
adding a source changes no frame. This is the contract the daemon, the clients
and the central service each implement, stated once so the three cannot drift
apart.

### 8.1 The exchange

```
client                                            daemon
  | ---- HELLO ---------------------------------> |
  | <--- WELCOME, AUTH_CHALLENGE{sources} ------- |   each source: id, kind, label
  |                                               |
  |  every source signs in in the browser — local accounts on the
  |  daemon's own pages (§8.10), the relay at central (§3), a direct
  |  connection at the operator's provider (§8.5):
  | ---- AUTH_BEGIN{source, redirect_uri, challenge} -> |
  | <--- AUTH_REDIRECT{authorize_url} ----------- |   the daemon builds the whole URL
  |        … the person signs in in their browser; the client may disconnect …
  | ---- AUTH{oidc, source, verifier, what came back, state} -> |
  |                                               |
  | <--- AUTH_OK | ERROR ------------------------ |
```

- **`AUTH_CHALLENGE` lists sources** — `{id, kind, label}`, `kind` being `local`,
  `relay` or `oidc`, the last a direct connection with the operator's label. The
  client draws one control per source, with fixed text for local accounts and
  the relay.
  Resuming a session (§4) is always accepted and is not a listed source.
- **The daemon builds the authorize URL.** The client never assembles or parses an
  operator's or a provider's string, so it is the same client for the relay and
  for local accounts, and the workspace's audience reaches the relay from the one
  party that knows it. The client opens the URL only if it is `https` (plain
  `http` to loopback, for development).
- **`redirect_uri` is loopback** (RFC 8252), or the daemon's own web client at
  `https://<host>/app/` (§8.10); the daemon refuses anything else
  before it echoes it into a URL.
- **No connection is held open while the browser is.** Nothing between
  `AUTH_REDIRECT` and `AUTH` lives on the connection (§8.2), so the client may
  disconnect and an unauthenticated connection can be short-lived.
- **Errors a client can explain:** `AUTH_NOT_ALLOWED` (a valid identity that may
  not join, §8.4), `AUTH_SOURCE_UNAVAILABLE` (a provider that cannot be reached,
  or that this deployment does not offer), beside the codes that exist.
- **Protocol versions.** The daemon speaks exactly one protocol version
  (`OCW_PROTOCOL_VERSION`); a client on another is refused with `REJECT`
  ([PROTOCOL.md](./PROTOCOL.md) §3.3).

### 8.2 Proof of possession

The client makes a random 32-byte **verifier** per attempt and sends
`challenge = base64url(SHA-256(verifier))` in `AUTH_BEGIN` — RFC 7636's
construction, used here between the client and the daemon.

- **Through the relay,** the daemon puts the challenge in the authorize URL as
  `nonce`, central copies it into the token it mints, and the daemon accepts a
  token only when it arrives with the verifier whose hash is that `nonce` — and
  only once: a token's `jti` is remembered until its `exp`.
- **Through a direct connection,** the daemon is the relying party, so it keeps
  the challenge with the sign-in it began (§8.5) and checks the verifier against
  it before the code goes anywhere. The provider sees a PKCE challenge of the
  daemon's own, never the client's.

A token or a code lifted from the loopback redirect, from browser history, or by
another account on a shared machine is therefore useless: whoever presents it
must also hold the verifier, which never left the client. The check survives the
client reconnecting between the two frames: the relay path needs no state in the
daemon, and a direct connection's is keyed by `state`, not by the connection.

### 8.3 The relay's token

Standard JWT, ES256, as §3.3. The claims:

| Claim | Meaning |
|---|---|
| `iss`, `aud` | Central, and this workspace's opaque id (§3.3). |
| `sub` | `<upstream issuer>|<stable subject>`. For Google the provider's `sub`. For Microsoft, `oid` under the tenant's issuer — `https://login.microsoftonline.com/<tid>/v2.0|<oid>` — not the per-application `sub`. |
| `idp` | Which provider vouched: `google`, `microsoft`, or `email` for a sign-in by a code central mailed to the address. |
| `tenant` | The organization the provider places the person in: Google's hosted domain, Microsoft's tenant id. Absent for a personal account and for an emailed code. |
| `email`, `email_verified`, `name` | As the provider gave them. `email_verified` is true only when the provider says so; for Microsoft, only when the address's domain is verified by the tenant. |
| `nonce`, `jti` | §8.2. |
| `iat`, `nbf`, `exp` | `exp` at most 300 seconds after `iat`. |

`iss`, `aud`, `sub`, `nonce`, `jti`, `iat` and `exp` are **required**; a token
missing one is refused. Claim strings are JSON-unescaped, and an over-long claim is
refused rather than truncated — a truncated subject is a different person's
subject.

**The subject is the provider's stable one so that a person is the same identity
whichever way they arrive.** A Microsoft identity is `<issuer>|<oid>` — the
tenant's own stable id for the person — so it would be the same identity from any
other relying party of that tenant.

**Keys** and their rotation are §3.4; the key is chosen by `kid` (§3.3).

**Which provider.** `/v1/workspace/oidc/authorize` takes `workspace`, `redirect_uri` and
`nonce`. Central sends the person straight to the workspace's provider when it has
one, and asks when it has several; which providers a workspace offers is a fact in
central's registry, because it configures central's page and not the box. A new
provider at central therefore needs no daemon or client release.

**Where the relay is.** At the origin of `OPENCHIME_ENROLL_URL`, which is also
its issuer — a workspace must be enrolled for central to mint for it, so the
relay needs no address of its own, and `OPENCHIME_AUTH=relay` without an
enrollment refuses the start.

### 8.4 Identity, and who may join

**A person is `(upstream issuer, subject)`**, held in a `user_identities` table,
whichever source delivered them.

**Who may join is one setting, `OPENCHIME_JOIN`** — a comma-separated list
of rules, default deny, evaluated only for an identity the workspace has not seen:

| Rule | Admits |
|---|---|
| `owner:<email>` | that verified address, created as **owner**. It also applies whenever the workspace has no active owner, which makes it the recovery path as well as the first-run one. |
| `subject:<issuer>\|<subject>` | that one identity — the relay's `sub`, matched exactly — as **owner**, on the same terms as `owner:`. It needs no address, so it names an owner whose provider verifies none: a Microsoft work account in a tenant that sends no `xms_edov`. |
| `tenant:google:<hosted domain>`, `tenant:microsoft:<tenant id>` | anyone the provider places in that organization, as member. |
| `domain:<domain>` | a **verified** address at that domain, as member. |

An identity that matches no rule joins only through an **invite bound to its
address** — tenant data an owner or admin creates (`INVITE_USER` carrying an
email), consumed at that address's first verified sign-in, setting the role.
Otherwise the answer is `AUTH_NOT_ALLOWED`, audited with the provider and tenant.
Only a provider sign-in spends such an invite, through the relay or a direct
connection (§8.5) alike, and the daemon makes one only where one of them is on:
with neither, it refuses with `INVITE_UNREDEEMABLE`. What the inviter sends the invited person is the invitation
text their client shows — the workspace, the provider and the address, the
expiry — or, with `OPENCHIME_INVITE_MAIL=on`, a message central or the operator's
own mail server mails ([EMAIL.md](./EMAIL.md) §4).

A client says in `HELLO` what its device is ("Desktop app on Windows (LAPTOP)",
with the machine's name; "Web app" in a browser). It names the session in the
person's list of devices, and one their account has not used in 90 days is
emailed to them (REQ-408).
A known identity signs in without consulting the rules, unless disabled; the seat
cap is unchanged.

Rules on an address need `email_verified`, because an unverified address is
whatever its holder typed. Tenant rules exist because that is not enough: a
Microsoft address is often absent or unverified, so a domain rule alone cannot say
"only our organization". A `domain:` rule needs no proof that the operator owns
the domain — it admits that domain's people into the operator's *own* workspace,
so a false claim harms nobody else.

Bearer invite tokens (§2) remain for the local source only, and the sign-up page
refuses one where local accounts are not enabled: with a provider in charge, a
bearer token would be the phishable credential the provider exists to remove.

**A person who signs in a second way is the same person.** An identity the
workspace has not seen, whose provider verified its address, signs in as the
member one of whose identities has that address verified too, compared without
case — Google one day and Microsoft the next is one account, with its channels,
history and role — and the new identity is recorded beside the old
(`auth.subject_linked` in the audit log, with the provider, never the token). The
join rules are not consulted, as for any known identity, and no seat is taken.
There is no link on an address its provider did not verify, into a member who is
disabled or removed — a new way in does not revive an account — or where the
address is verified for more than one member, since it cannot then say which;
each of those is a first sign-in, which the rules and invites decide. Linking
comes after every check on the token and its source, so it never admits an
identity the relay may not deliver.

**A direct connection's people are its provider's.** An identity from a direct
connection (§8.5) is never linked by address, in either direction: the operator
named that provider as the authority for its people, and an address another
provider vouches for is not that authority's word. Nor does the relay deliver a
direct connection's issuer — that would be a second way in to the same accounts
that bypasses the operator's own client registration.

**Never downward.** An emailed code proves only that its holder reads the
mailbox, so it does not sign into a person who signs in here with a provider —
and that provider's second factor: it is refused with `AUTH_USE_PROVIDER`
(`auth.denied`, `reason=downgrade`), and the client says to use the provider. An
emailed code for an address is always the same identity, so only a person who
came by emailed code signs in by one. The other way links: a person known by
emailed code who later signs in with Google or Microsoft is the same person, by
the stronger proof. The downward link is never allowed (the writer has the
switch; the daemon sets it off).

A first sign-in sets the display name and address from the token; later ones
update the identity row only, and never overwrite a name the person chose.

### 8.5 Direct connections

A **direct connection** signs people in at the operator's own OpenID Connect
provider — Google Workspace, Entra ID, Okta, Keycloak — with the daemon as the
relying party and no OpenChime-operated service involved. Each one is a source in
`AUTH_CHALLENGE`, `oidc-<n>`, drawn with the operator's label. The operator's
guide to registering the application at each provider is [docs/details/SSO.md](./SSO.md).

**Discovery and keys.** At boot, and daily, the daemon reads
`<issuer>/.well-known/openid-configuration`, whose `issuer` must equal the
configured one exactly, and the `jwks_uri` it names — over HTTPS verified with the
built-in roots and `OPENCHIME_EXTRA_CA`. A token signed by a key it does not hold
fetches the set again, at most once a minute. Of the discovery document the
daemon reads `issuer`, `authorization_endpoint`, `token_endpoint` and
`jwks_uri`; of the key set, `RSA` (`n`, `e`) and `EC` P-256 (`x`, `y`) keys
whose `use`, if given, is `sig`. A provider that does not answer — at boot or
at a daily refresh — is retried every minute, and until it answers its source returns
`AUTH_SOURCE_UNAVAILABLE` at `AUTH_BEGIN`; sessions already made are untouched.

**The exchange.**
1. `AUTH_BEGIN{oidc-n, redirect_uri, challenge}` makes a **pending sign-in**:
   a random `state`, the daemon's own PKCE verifier, a random `nonce`, the client's
   challenge and its `redirect_uri`, for ten minutes, at most sixteen per client address (an IPv6 client's /64) and
   256 in all, beyond which `AUTH_BEGIN` is answered `AUTH_RATE_LIMITED`.
   `AUTH_REDIRECT` carries the provider's authorize URL — `response_type=code`,
   `scope=openid email profile`, S256 from the daemon's verifier. With
   `redirect=localhost` the loopback address is written as `localhost`, for a
   provider that registers that name.
2. The provider sends the browser back to the client's redirect — its loopback
   listener, or for the web client `https://<host>/app/` — with `code` and
   `state`. The client sends `AUTH{oidc, oidc-n, credential = the code, proof =
   its verifier, state}`.
3. The daemon finds the pending sign-in by `state` and spends it, whatever comes
   of the attempt; checks the verifier against the challenge kept with it; then
   POSTs the code to the provider's token endpoint with its own verifier and the
   client secret (`client_secret_basic`, or none for a public client). Neither a
   wrong `state` nor a wrong verifier lets a code reach the provider.
4. **The ID token** is checked by the daemon itself: RS256, PS256 or ES256 only,
   the key chosen by `kid` (or, with none, the set's one key of that type);
   `iss` exact; `aud` a string or a list holding the client id; `azp`, when
   present, equal to it, and required when there are several audiences; `exp`, `nbf` and
   `iat` with sixty seconds of skew; `nonce` the one kept; `sub` present. No `jti`
   is needed: the code is single-use at the provider and the pending sign-in at
   the daemon.

**The identity** is `(issuer, sub)` — or `oid`, Microsoft's tenant-wide id, with
`subject=oid`, as the relay keys a Microsoft account (§8.3) — and from there it is
§8.4's: the join rules, invites, `subject:` for a first owner. The provider is
`google` for `https://accounts.google.com`, `microsoft` for an Entra issuer,
`oidc` otherwise, and the tenant Google's `hd` or Microsoft's `tid` (none for a
personal Microsoft account), so the `tenant:` rules read the same as through the
relay. Microsoft's address counts as verified only for a personal account or with
`xms_edov`, as the relay decides it. Join rules apply whenever any provider
source is on, with or without the relay.

**What a direct connection does not have.** Redirect ports: the provider must
accept any loopback port (`http://127.0.0.1:<port>`, or `http://[::1]:<port>` on
a host with no IPv4 loopback), which each provider's desktop or native
application type does ([docs/details/SSO.md](./SSO.md)); the web client the daemon serves redirects
to `https://<host>/app/` exactly, which the registration must list as well. A terminal: the provider's page needs a browser on the
machine the client runs on, so a headless terminal signs in by device code
(§8.11) with a local account.

### 8.6 A second step for local accounts

An account with a second step (REQ-184) passes it on the daemon's own pages,
after its password: the step happens where the password does, so no client
changes and no frame carries it.

- **When.** A right password on `/signin`, on `/account/password`, or approving a
  device code on `/device` (§8.11), for an account with a confirmed TOTP secret,
  is answered with the step page instead of a token, a stored password or an
  approval. Nothing is minted or changed until the step is passed.
- **The ticket.** What the password proved — the account, the version of its
  password, and what the page was doing: a sign-in's callback and challenge, a
  device code, a password change's new key, already derived — is kept in the
  event loop's memory against a random ticket the step page carries. Only its
  hash is kept; it lives five minutes and five wrong codes; a source holds up
  to 32 at once; a restart drops them.
- **The code.** `POST /signin/verify` with the ticket and a code: six digits are
  a TOTP code (RFC 6238, HMAC-SHA1, thirty-second steps, one step either side,
  never a step already used); anything else is tried as a recovery code, which
  is spent. The writer checks the password is still the one checked, then the
  code, then does what the page was doing. Wrong codes have a limiter of their
  own — five per account in five minutes — apart from the password's, and are
  audited (`auth.failed`, `step=code`); a recovery code spent is audited too.
- **The secret is sealed** under the factor key, kept in the box's identity
  apart from the data ([SCHEMA.md](./SCHEMA.md) migrations 0053 and 0064), so a copy of the
  data alone gives away no second step; a box never makes a new key while
  secrets sealed under a lost one are kept. Without the key, or with the wrong one, the step cannot be
  passed: the sign-in is refused and the log says why, rather than letting the
  person in without it.

**Setting it up** is a page too, `/account/security`, reached from the sign-in
page and from each client's account menu. The password first, as on every page;
then a new secret — sealed, kept unconfirmed — shown as a key to type and a QR
code (inline SVG, so the page still fetches nothing) of its `otpauth://` URI. The
first code it shows turns the step on and hands out ten recovery codes, shown
once (only salted hashes are kept), with a link that downloads them as a text
file the page itself holds and a button that copies them. On, the same page turns it off with a code
or a recovery code, which removes the secret and the codes. Wrong codes count
as a sign-in step's do.

**Passkeys** (WebAuthn) answer the step in place of a code, as a second
factor: an account adds one on `/account/security` once a code from its
authenticator or a recovery code allows it, so a password alone never adds a
way past the step. They are offered only on the workspace's own name where a CA
vouches for its certificate — the workspace address, or an ACME or operator's
certificate name — never through the loopback tunnel, where a passkey would
bind to `127.0.0.1`. The relying party is that name and the origin
`https://<name>`; attestation is `none`; ES256 and RS256 keys are taken; a
signature counter that is not zero must rise. The page's script,
`/webauthn.js`, is served by the daemon and named by its SRI hash. Scripts
(`script-src 'self'`) are allowed only on a page that offers a passkey, on
a page with a password field, whose "Show password" toggle is `/showpw.js`, and on
the recovery codes, whose copy button is `/codes.js`, served and named the same
way, and carried by the tunnel. A passkey is
bound to its name, so one made before a rename does not answer after it; the
page says to add it again. Turning the step off, or a reset that clears it,
removes them. Passkey-only accounts, with no password, are not offered.

**Policy** is `OPENCHIME_MFA`: `optional` (the default) asks for the step
where one is set up; `required` also refuses the sign-in of an account with none
until it sets one up — the page says where; `off` asks for none and closes the
setup page.

A provider's own second factor is the provider's business and never reaches this
step.

### 8.7 Enrolling a managed workspace

Exactly one party mints a workspace's audience. **Self-hosted:** the daemon, as
§3.6 — an operator couriers the code. **Managed:** central; the box is started
with that `OPENCHIME_MANAGED_AUDIENCE` and a one-time `OPENCHIME_MANAGED_TICKET`
([CONFIG.md](./CONFIG.md) "A managed box"). The daemon
adopts that audience, generates its own key as it always does, and claims the
binding: the ticket, its public key, and a signature over
`openchime-claim-v1|<aud>|<base64url(SHA-256(ticket))>|<base64url(SHA-256(public key))>`,
the key hashed as its SubjectPublicKeyInfo DER, posted to
`/v1/workspace/machine/enroll/claim` at the enrollment origin as
`{audienceId, ticket, publicKey, signature}` — the ticket base64url, the key and the
DER signature base64. The claim is made once the daemon is serving — its protocol
listener bound and its loop about to serve — so an activated binding always names
a box that is serving; the push emitter and invitation mail start when
it succeeds. The daemon retries while central cannot be reached, for a
bounded time, and not at all once the ticket is refused; a box that already holds
a different audience refuses to start rather than become a second workspace.
Central checks the ticket — single use, short-lived — and the signature, stores
the public key and activates. The ticket is the authorization the operator's
paste is in the self-hosted flow; the private key still never leaves the box.

Requests the daemon makes afterwards — push batches, invitation reports,
certificates through central, and taking and reporting the invitations central
queued for the workspace (ARCH-85) — are each signed on their own with the same key.
The canonical string is
`openchime-machine-v2|<METHOD>|<path>|<aud>|<unix_ts>|<sha256hex(body)>`: the
method, the path and query as sent, and the lowercase hex SHA-256 of the exact
request body, so a signature is good for one request to one endpoint and cannot
be replayed at another that takes the same body. The signature is ASN.1-DER
ECDSA P-256 over the SHA-256 of that string, base64. The request carries it in
four headers — `X-OpenChime-Audience`, `X-OpenChime-Timestamp` (unix seconds),
`X-OpenChime-Signature` and `X-OpenChime-Signature-Version: 2`. Central verifies it against the stored public key,
refuses a timestamp more than 300 seconds from its own clock, and requires the
binding to be active. At the one endpoint a signature names, the freshness
window is what bounds a replay.

### 8.8 Configuration

| Setting | Meaning |
|---|---|
| `OPENCHIME_AUTH` | The sources — `local` (the default), `relay`, or `local,relay`. `relay` needs `OPENCHIME_ENROLL_URL`: the relay is the central service the box is enrolled with, its issuer that origin, its keys the published ones (§8.3). |
| `OPENCHIME_MFA` | Local accounts' second step: `optional`, `required`, `off` (§8.6). |
| `OPENCHIME_JOIN` | Who may join (§8.4). |
| `OPENCHIME_OIDC_CONNECT_<n>` | A direct connection, `n` 1 to 4 (§8.5): `label=…;issuer=https://…;client_id=…;secret_file=…;subject=sub\|oid;redirect=127.0.0.1\|localhost`. Any error in one stops the boot. |
| `OPENCHIME_MANAGED_*` (`_TICKET`, `_AUDIENCE`, `_RELAY_KEY`, `_MAX_USERS`, `_ADDRESS`, ...) | Managed workspaces only (§8.7, [CONFIG.md](./CONFIG.md) "A managed box"). |

### 8.9 Certificates through central

A daemon bound to central (§8.7) with `OPENCHIME_TLS=central` (the managed default) gets its
TLS certificate for its name under the service suffix through central, which
holds that DNS zone and so completes an ACME DNS-01 challenge on the daemon's
behalf; the daemon needs no inbound access and no DNS of its own (ARCH-10). Both
requests are machine requests, signed as §8.7 says, to the enrollment origin:

- `POST /v1/workspace/machine/tls/names` with body `{}` answers `200 {"names":"<a,b>"}`:
  the names this workspace may have, which are central's to say.
- `POST /v1/workspace/machine/tls/certificate` with body `{"csr":"<base64url DER>"}` — a
  CSR for those names over a key the daemon has just made, which never leaves it
  — answers `200 {"names":"<a,b>","chain_pem":"<leaf then intermediates>"}`;
  `202` with `Retry-After` (seconds) while central is still completing the
  challenge; or a `4xx`, which is final until the next boot.

A box whose `OPENCHIME_MANAGED_ADDRESS` its kept certificate does not name — it
moved to a new address and was restarted — asks for a new one at boot
rather than presenting the old one until renewal.

The daemon asks again at a random moment from 60% to two-thirds of the
certificate's life, and after a failure a minute later, then ten, a hundred, and
daily.

### 8.10 Local accounts in the browser

A local account signs in on the daemon's own pages, in the system browser; no
OpenChime client collects a password, and the sign-in ends, as the relay's does,
with the client holding an ID token.

**The daemon as an issuer.** At first start the daemon makes a P-256 key and an
issuer name (`openchime-local:<random>`) and keeps them in the box's identity
(`local_issuer`, [SCHEMA.md](./SCHEMA.md) migrations 0050 and 0064), apart from the data, so it
survives the data being restored. Its token has the relay token's shape (§8.3): `iss` its name,
`aud` `openchime-client`, `sub` `local|<user id>`, `nonce` the client's PKCE
challenge, a fresh `jti`, and a life of 120 seconds; ES256, `kid` the key's
thumbprint.

**The exchange.** `AUTH_BEGIN{source: "local", redirect_uri, challenge}`, with the
same loopback and challenge checks as §8.1, is answered with a **path**:
`/signin?redirect_uri=…&nonce=…`. The client decides where the browser goes:

- **Directly**, when a trusted authority vouched for the daemon's certificate
  under the workspace's name (ARCH-10) — every managed workspace, and a
  self-hosted one with a certificate from ACME, a file or an internal CA:
  `https://<workspace>[:port]/signin…`. The page has the workspace's own origin,
  which password managers and passkeys key on.
- **Through the client's loopback tunnel** otherwise — a self-signed daemon
  trusted by fingerprint, or one on loopback: `http://127.0.0.1:<port>/p/<secret>/signin…`.
  A loopback origin is one the browser treats as secure, so there is no warning.
  Either way the client offers the link to copy while it waits, so a browser
  that did not open, or is not the one wanted, is a paste away; the terminal
  client shows its URL and a device code instead (§8.11).
  The tunnel carries only `/signin`, `/signin/verify`, `/signup`,
  `/account/password`, `/account/security`, `/account/reset`, `/codes.js` and
  `/showpw.js` (Show password, §2); only a
  request whose `Host` is the listener's own (DNS rebinding); and only to the
  certificate the client's own connection accepted — over TLS with ALPN
  `http/1.1`, as the daemon's origin: its `Host`, and for a post from the
  tunnel's own page its `Origin`. A post from any other page keeps its own
  `Origin`, which the daemon refuses. Each request gets fifteen seconds to reach
  the daemon and hand it over, and then waits for the answer on a budget of its
  own — up to two minutes, for as long as the browser is still connected — since
  a page that sets a password derives hashes before it answers, which on a busy
  server is longer than any fixed few seconds. It closes after the callback, on
  cancel, or after five minutes (ten, for a page opened on its own).

- **To itself**, for the web client the daemon serves ([WEB.md](./WEB.md)): the page is
  already on the daemon's origin, so its redirect is its own address,
  `https://<host>/app/` exactly, which the daemon accepts in place of a
  loopback address when `<host>` is the `Host` the page's WebSocket was
  upgraded with (`libs/openchimed/src/ocd/webapp.h`). The browser leaves the client for the
  sign-in page and comes back to it with the token on the address, and the
  client resumes from what it kept in the tab's session storage. An invitation
  link (`/app/?invite=`) does not wait for the client: the page itself makes
  the verifier and challenge with Web Crypto, keeps them where the client
  would, and goes straight to the sign-up page, so the client loads once, after
  the account exists. Without Web Crypto (not a secure context) the client
  begins it as for any sign-in.

The person signs in on the page; the daemon checks the password on the same
staged path as §2 — the limiters, the pool, the credential's version, the audit
— and answers `303` to `redirect_uri?token=<jwt>`. The client presents
`AUTH{oidc, source "local", token, verifier}`; the daemon verifies it against its
own key, name and audience, then the verifier (§8.2), then single use, and takes
the user by id from `sub` — no join rules, nothing created; a removed member is
refused. The session is minted as for any sign-in.

**The pages.** Served on the TLS port to a peer that negotiates HTTP (ARCH-54),
from `libs/openchimed/src/ocd/webpages.c`:

- `/signin` — username and password. A sign-in link carrying `invite=` opens the
  sign-up form instead.
- `/signup` — an invitation or the setup token, a username and a password twice.
  It makes the account, then goes on as a sign-in. In a demo workspace,
  central's invite opens a form of one field instead (§8.12).
- `/account/password` — username, current password and a new one twice. It
  needs no session, so the limiters stand in front of it as of a sign-in. A
  change revokes every session the account has and closes each connection on
  one: a device signed in with the old password signs in again (REQ-182).

Every page is self-contained HTML with its output escaped, no script but the
daemon's own (§8.6), no cookies and no state kept between requests, with
`Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline';
frame-ancestors 'none'; base-uri 'none'; form-action 'self' <the callback's
origin>` (browsers hold a form's redirect to `form-action`; a page that runs a
script adds `script-src 'self'`; for a callback at the IPv6 loopback, `[::1]`,
which a policy's host grammar cannot name, `form-action` is left out altogether
and the page still posts only to itself),
`X-Frame-Options: DENY`, `X-Content-Type-Options: nosniff`,
`Cache-Control: no-store` and `Referrer-Policy: same-origin` — no other site is
told a page's URL, and the page's own posts carry its origin (under
`no-referrer` a browser sends `Origin: null`, which the check below refuses).
Every URL on a page is relative, so the same pages serve both ways in — but the
passkey script's, `/webauthn.js`, which only the workspace's own name serves a
page for. A post must be a form
whose `Origin` is `https://` + its `Host`, and a sign-in's `redirect_uri` must be
loopback or this daemon's own `https://<Host>/app/`, and its `nonce` a challenge. A refusal shows the form again and never
says which half of a credential was wrong.

**Machine-readable state.** Every page names its screen on
`<main data-oc-page="…">` (`signin`, `signup`, `device-code`, `device-confirm`,
`device-done`, `step`, `security-signin` … `security-passkey-done`, `reset`,
`reset-done`, `password`, `password-done`; the static link pages
`<body data-oc-page="invalid">` and `"unavailable"`), an outcome on
`data-oc-result` (`password-set`, `password-changed`, `approved`, `denied`,
`step-on`, `step-off`, `passkey-added`), and a refusal's kind on its message,
`data-oc-error` (`pw-mismatch`, `pw-short`, `bad-credentials`, `code-wrong`,
`rate-limited`, … — `ocd_page_err` in `libs/openchimed/src/ocd/webpages.h`). These are stable: a
test reads them, never the words, which are for the person and
may be reworded. The client's loopback answer page carries the same on its
heading: `data-oc-result` `signed-in`, `refused` or `pending`
(`libs/ocapp/src/oca/signin.h`).

**No password in a frame** (§2). The test suites sign in as a person does: a
helper plays the browser against the page (`tests/test/testsignin.h`) and the client
presents the token the page ends with ([TESTING.md](./TESTING.md)).

**The terminal client** signs in to a local account with a device code (§8.11),
which works where it has no browser of its own.

### 8.11 A terminal signs in with a code

A client with no browser of its own — the terminal client over SSH, on a
headless host — signs in to a local account with a **device code** (RFC 8628,
as the GitHub CLI and AWS SSO do), on its protocol connection:

1. `AUTH_DEVICE_BEGIN{source: "local", challenge}` — the client's PKCE challenge
   (§8.2) — is answered with `AUTH_DEVICE{device_code, user_code,
   verification_path: "/device", interval_s, expires_in_s}`. The **user code** is
   eight letters from `BCDFGHJKLMNPQRSTVWXZ`, shown `XXXX-XXXX` — no vowels, none
   people confuse. The **device code** is 32 random bytes, base64url: the
   client's secret, never shown, and the daemon keeps only its SHA-256.
2. The client shows `https://<workspace>/device?code=<user code>`, the code, and
   the URL as a QR code; where no authority vouches for the daemon's certificate
   it shows the fingerprint it accepted, for the person to check against the
   browser's warning.
3. The person opens the page on any device. It shows **who is asking** — the
   requesting connection's address and how long ago — and asks for the username
   and password, with **Sign in the terminal** and **That wasn't me**. Approving
   runs the sign-in of §8.10 — the same staged check and limiters — whose token
   is bound to the terminal's challenge rather than a callback's, and kept for
   the terminal to collect.
4. The client polls with `AUTH_DEVICE_POLL{device_code}` at the interval:
   `AUTH_PENDING` until then; `AUTH_SLOW_DOWN` for a poll sooner than the
   interval, which grows by five seconds (RFC 8628 §3.5); `AUTH_DENIED` once, for
   a refusal; `AUTH_EXPIRED` for a code that ran out, was collected, or never
   was. Approved, it is answered `AUTH_DEVICE_TOKEN{token}`, once, and the client
   presents `AUTH{oidc, "local", token, verifier}` on the same connection. A
   dropped connection keeps the device code, and the next one polls on.

**Bounds.** The pending requests live in the event loop's memory — ten minutes
each, dropped by a restart — at most 256, and at most five waiting from one
source. A lookup of a code that is not waiting counts against its source, ten a
minute, so the codes cannot be walked (20⁸ of them against ten guesses a
minute). A code is found only while pending; the page never says whose it is.

**Phishing.** A device code can be sent to someone to approve for an attacker,
so the page says where the request came from and when, tells the person to go on
only if it was them, and offers a refusal the terminal is told about.

### 8.12 A demo workspace

A workspace started with `OPENCHIME_MODE=demo` ([CONFIG.md](./CONFIG.md) "Mode") is the public
demo: open to anyone, through central, with everything working but
bounded. It needs `OPENCHIME_AUTH=local,relay`: visitors make local accounts,
and the relay's keys are what vouch for them.

- **Getting in.** Central mints an invite and sends the browser to `https://<demo>/app/?invite=<invite>`. The
  invite is a JWS signed with the relay's keys (`/v1/workspace/oidc/jwks`, §3.3), header
  `typ` `oc-demo-invite+jwt`, claims `iss` (the relay's issuer, `<origin>/v1/workspace/oidc`), `aud`
  (the workspace's audience), `iat`, `exp` (fifteen minutes at most), `jti`
  and `role` `member`. The web client passes it to the sign-up page like any
  invitation, and only in demo mode does the page take one: the writer checks
  the signature, the type, the issuer and audience, the life and the role
  (`ocd_jwt_verify_demo_invite`), and that its `jti` was never used -- kept as a
  spent invite, so a restart does not forget it. A sign-in token is no invite
  and an invite no sign-in token: the type and the claims differ.
- **One field.** With central's invite the sign-up page asks for the visitor's
  name and nothing else, and says under its one button that the demo is
  public, is erased every night at 00:00 UTC (with the time left), takes no
  personal information, and that entering agrees to the demo terms, linked
  where `OPENCHIME_DEMO_TERMS_URL` says (named without a link when it is empty). The name is trimmed and must be 1 to 40
  characters, with no control or format character, and not "OpenChime",
  "OpenChime Demo" or an owner's or admin's display name, ignoring case; a
  refused name spends nothing. The username is made from it (its ASCII letters
  and digits, lowercased, up to 20, then `-` and four random characters;
  `guest` when it has none), and the password is 32 random bytes nobody is
  shown, so the account is signed into once, from this page, and no password
  sign-in, password change or second step opens it. The visitor goes on signed
  in as from any sign-up, and the `user.demo_join` audit entry records that the
  terms were accepted. At the workspace's user cap the page says the demo is
  full until 00:00 UTC. The page prefetches the web client while the name is
  typed: its policy allows this origin (`default-src 'self'`) and still runs no
  script.
- **What a visitor is.** A member. Members cannot manage people, so the admin
  screens are shown through the owner's account, which is the operator's.
- **Daily limits** (`libs/openchimed/src/ocd/demolimits.c`), per person and per workspace, in a
  UTC day: messages (200, 5,000), files shared (20, 500; 10 MB each), calls
  joined (30, 500; each ends after 20 minutes), invitations (10, 50),
  summaries (5, 100), and for the workspace alone push notifications (5,000)
  and invitations mailed (20). Past one, the thing is refused with `ERROR
  DEMO_LIMIT` (3037) (a summary: a `SUMMARY` marked unavailable) and a
  sentence saying which limit -- a refusal is the
  product too -- or, for push and mail, quietly not sent. The counts are held
  in memory; a restart forgets the day.
- **Sessions** last a day rather than thirty.
- **Sample content.** At first start the workspace seeds #general, #random
  and #feedback with their topics, descriptions and a few messages, by
  "OpenChime Demo", an account nobody signs in as: nobody can edit them, and
  only a moderator delete them. A channel's topic and description are a
  moderator's in a demo, so a visitor cannot reword them.
- **Saying so.** `WORKSPACE_INFO` carries the mode ([PROTOCOL.md](./PROTOCOL.md) §4.3a); every
  client shows that this is a public demo, read by everyone and erased every
  night, for as long as it is open.

### 8.13 The MCP endpoint's authorization server

A person connects an AI client of their own to the MCP endpoint ([MCP.md](./MCP.md) §3.2,
REQ-323) through MCP's OAuth authorization flow, with **the daemon as the
authorization server**: OAuth 2.1 with PKCE, Protected Resource Metadata (RFC
9728), Authorization Server Metadata (RFC 8414), Dynamic Client Registration
(RFC 7591) and Client ID Metadata Documents, and the resource indicator (RFC
8707). It exists while MCP is on (`OPENCHIME_MCP`), and people's connections
are refused while `OPENCHIME_MCP_CONNECTIONS` is off (on by default; clients
are told it read-only): the authorize and registration endpoints say so, every
connection's request at `/mcp` is `401`, and the app's approval is refused
`CONNECTIONS_OFF`; agents are unaffected. Built: `libs/openchimed/src/ocd/oauth.c` (the
documents, the checks, PKCE, the tokens, the page), the routes in
`libs/openchimed/src/ocd/netloop.mcp.c`, the state in `libs/openchimed/src/ocd/dbwriter.mcp.c` ([SCHEMA.md](./SCHEMA.md) §3cd), the
app's frames ([PROTOCOL.md](./PROTOCOL.md) §5.16q).

**Metadata.** `GET /.well-known/oauth-protected-resource` (and the same under
`/mcp`) names the resource `https://<host>/mcp` and the daemon as its
authorization server; `GET /.well-known/oauth-authorization-server` names the
issuer `https://<host>`, the authorize, token and registration endpoints,
`S256` as the only code challenge method, the grant types `authorization_code`
and `refresh_token`, public clients only (`token_endpoint_auth_method` `none`),
the `iss` response parameter (RFC 9207), and that client ID metadata documents
are supported. A `401` from `/mcp` carries
`WWW-Authenticate: Bearer resource_metadata="https://<host>/.well-known/oauth-protected-resource"`.
`<host>` is the request's own Host.

**Client identification**, either way:

- **Registration.** `POST /oauth/register` with a JSON body: `client_name` (at
  most 100 bytes, no control character; "An unnamed client" when absent) and
  one to eight `redirect_uris`. `grant_types`, `response_types` and
  `token_endpoint_auth_method`, if present, may hold only what is supported.
  Answered `201` with a minted `client_id` (`occl_` and 32 random bytes in
  base64url). Twenty registrations a minute per source, as failed sign-ins are
  limited (REQ-191).
- **A metadata document.** A `client_id` that is an `https` URL with a path is
  fetched, off the event loop, with a 64 KiB cap and a five-second limit, from
  a public address only; its `client_id` must be its own URL, and its name and
  redirect URIs are read as a registration's. It is kept 24 hours, then fetched
  again on the next request.

Either way a redirect URI is `https` with a host, or `http` to a loopback
address (`127.0.0.1`, `[::1]`, `localhost`), with no fragment, and an authorize
request's must be one the client declared — for loopback, on any port (RFC 8252
§7.3).

**The authorize page.** `GET /oauth/authorize` with `response_type=code`, a
known `client_id`, a declared `redirect_uri`, an `S256` `code_challenge`, a
`state` and a `resource` naming this workspace's `/mcp`. Anything else is
refused on the page, never redirected. Twenty requests a minute per source. The
page **signs nobody in and runs no script** (its policy allows neither script
nor form): it names the client and shows an **eight-letter code** from the
device codes' alphabet (§8.11), as `XXXX-XXXX`, and asks the person to approve
it in their OpenChime app. It reloads itself every **three seconds** (a meta
refresh carrying its own handle and the code, which the daemon keeps hashed
only). The request waits **ten minutes**; then the page says it expired.
Approved, the next reload redirects to the `redirect_uri` with an authorization
code, the `state` and `iss`; declined, with `error=access_denied`. Collected
once: a later reload says it is over.

**The approval, in the app.** A signed-in person enters the code (either case,
a dash or spaces anywhere) and is shown the client's name and where it will
return; they approve choosing the connection's **lifetime** — never ending, 30,
90 or 365 days — or decline. An unknown, expired or used code is refused
`UNKNOWN_CODE`; a visitor, an agent or a removed account is refused. Approving
and declining are audited in the account family. In the GUI this is
Preferences > AI clients, reached too from the profile menu; in the terminal
client, the launcher's "Approve an AI client".

**Tokens.** The authorization code (`ocac_`) is good **once, within 60
seconds**: `POST /oauth/token` with `grant_type=authorization_code` checks the
PKCE verifier, the `client_id`, the `redirect_uri` and, when sent, the
`resource`; any failed try spends it. It answers an **access token** (`ocpa_`)
valid **one hour** and a **refresh token** (`ocpr_`) valid for the connection's
lifetime. `grant_type=refresh_token` with the same `client_id` returns a new
pair and **retires the old refresh token**; a refused refresh (unknown,
retired, revoked, expired, another client, a removed person) is audited in the
security family. Every token is 32 random bytes in base64url behind its prefix,
sent once, stored only as its SHA-256; the prefixes tell a person's access
token from an agent's (`ocpt_`) at `/mcp`.

**At `/mcp`.** A person's access token acts as the person: `tools/list` names
their channels as `#name`, their DMs and group DMs by the others' handles
(`@alice`, `@alice,@bob`), never an encrypted DM; `read_history`, `search` and
`post` reach exactly what they can. A post stores the client's name in
`messages.via`, carried on `BROADCAST` and `THREAD_REPLY` and shown as
"via <client>" beside the author. Every tool call is audited in the MCP family
with the person as actor and `client=<name>` in `detail`. Each connection has a
budget of its own (`OPENCHIME_MCP_CALLS_PER_MINUTE`, `OPENCHIME_MCP_BURST`).

**Connections.** A person lists their own (the client, when it was approved and
last used, when it ends; never a token) and revokes any; an owner or admin
lists everyone's and revokes any — audited in the account family for one's
own, the administrative for another's. In the GUI a person's own are in
Preferences > AI clients, and everyone's on Admin's AI clients tab, which only
owners and admins are shown. Revoking deletes the connection's tokens, so its
next request is `401`. Removing a person revokes theirs.

### 8.13a Installing an app by OAuth

The daemon is also the authorization server for installing an app
([APPS.md](./APPS.md) §9.2), on the same pattern as §8.13: a service that hosts
the app sends an owner or admin to `/oauth/v2/authorize`, which shows the app's
name and an eight-letter code and signs nobody in; they approve it in their
signed-in client (`APP_CODE`), and the service exchanges the single-use code,
with its PKCE verifier and a redirect address the manifest lists, at
`oauth.v2.access` for the app's bot token. The tokens are an app's, not a
person's: they act as the app's bot, never as the person who approved it, and
uninstalling the app revokes them all.

**A user token** is the exception, and a person's own: an app installed
already asks with `user_scope` alone, and the person approving, any member,
grants it the scopes its manifest asks of a person, for themself
([APPS.md](./APPS.md) §4). The code is entered in Preferences > AI clients,
not Admin > Apps, and the page says so. The app is given an `ocpu_` token
for that person, one per person per install: it acts as them, with their
permissions narrowed to those scopes, on the few methods that act for a
person ([API.md](./API.md) §8.8, §11). It is kept only as its SHA-256, looked
up on every call, and refused once revoked (by the person in Preferences, by
the app's `auth.revoke`), once the app is uninstalled or once the person is
deactivated. Each mint and each revocation is a security audit row.

A person connecting their own account at another service to an in-workspace
app (`app.oauth.connectUrl`, [APPS.md](./APPS.md) §10.4) is OAuth the other way round:
the daemon is the client, the provider's tokens are sealed in `app_links`, and
the person ends the link in Preferences, or an owner or admin in Admin > Apps.

### 8.14 SCIM provisioning

An identity provider (Okta, Microsoft Entra ID and the like) can make, change
and deactivate this workspace's accounts itself, over **SCIM 2.0** (RFC 7643,
RFC 7644) at `https://<workspace>/scim/v2/`. It is on when
`OPENCHIME_SCIM_TOKEN` is set ([CONFIG.md](./CONFIG.md)); off, every `/scim/`
path answers `404`.

**Pointing a provider at it.** In the provider's SCIM app, the base URL is
`https://<workspace>/scim/v2` and the authentication a **bearer token**, the
value of `OPENCHIME_SCIM_TOKEN` (at least 32 characters; generate it, for
example with `openssl rand -hex 32`). Map the provider's user's address to
`userName`. Users only: turn off group push. A request without the token, or
with another, answers `401` with a SCIM error and `WWW-Authenticate: Bearer`;
the token is compared in constant time and never written down. Requests are
paced per source as a webhook's are (60 a minute; over it `429` with
`Retry-After`).

**What is served.** `GET /ServiceProviderConfig`, `/Schemas` and
`/ResourceTypes`; `GET /Users`, filtered by `userName eq "<address>"` or
`externalId eq "<id>"` and paged by `startIndex` and `count` (at most 100);
`GET /Users/<id>`; `POST /Users`; `PUT` and `PATCH /Users/<id>`; `DELETE
/Users/<id>`. The attributes kept are `userName`, `displayName` (or
`name.formatted`, or `name.givenName` and `familyName`), the primary of
`emails`, `active` and `externalId`; others a provider sends are accepted and
ignored. A `PATCH` takes `add` and `replace` with or without a `path`, and
`remove` of `externalId`. Anything else under `/scim/v2/` answers `501`;
another filter `400 invalidFilter`.

**An account.** `POST` makes a member's account **bound to the address**: the
`userName` when it is an address, else the primary email. Its subject is
`scim:<address>`, it has no password and nothing is mailed, and it takes a
seat. The first sign-in whose provider **verified** that address binds the
identity to it and joins it as a new member (default channels, the welcome,
the join notice), as an invitation bound to the address admits one; an
unverified address binds nothing. A second account for the same address
answers `409 uniqueness`. The SCIM `id` is the user's id; `externalId` is kept
on the account (`users.scim_external_id`).

**Changes.** `active: false` (by `PATCH` or `PUT`) and `DELETE` deactivate the
account through the same path as removing a member: its connections are
dropped, its sessions, password and memberships go, and everything it said
stays; nothing is erased. `active: true` brings it back, if a seat is free.
An owner's or an admin's account is **never** changed by SCIM (`403`), so the
last owner cannot be locked out by it. Agents and the workspace's own account
are not listed and cannot be reached. Every change is audited in the
administrative family, the account its target and no actor: `scim.create`,
`scim.update`, `scim.deactivate`, `scim.activate`; a provisioned account's
first sign-in, `auth.scim_bound` in the security family.

**An imported account** ([EXPORT.md](./EXPORT.md) §6) is one a workspace import made for a
person who had none: deactivated, with the address it had, its subject `imported:…`. It admits
nobody. When somebody not seen before is admitted by an invitation or a join rule and their
provider **verified** that address, they get that account, activated, in place of a new one,
with the role the invitation gives. It is audited as `auth.import_bound` in the security
family.
