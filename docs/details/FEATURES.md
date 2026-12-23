# OpenChime features

Everything OpenChime does, written for the people who use it: members, admins and owners, operators who run the server, integrators, and contributors who build and package it. There are 396 features in 28 areas, described by 4947 behaviours. Each behaviour is one fact.

Each behaviour is marked with where it applies:

| Mark | Applies to |
|---|---|
| Server | the server (openchimed), whichever client is used |
| All clients | the desktop, web and terminal clients alike |
| Desktop | the desktop client on Windows and Linux |
| Web | the client in a browser |
| Terminal | the terminal client (openchime-tui) |
| Operator | running and installing the server |
| Build | building, testing, packaging and releasing |

**What tests it.** The nightly suite ([TESTING.md](./TESTING.md) §2.2c) drives the server and the desktop client on Linux. After each behaviour marked Server, All clients, Desktop or Operator is the nightly flow that asserts it, as `<suite>/<flow>` (the function `<flow>` in `tests/nightly/<suite>.c`), or why none does. A behaviour should have both a fast-suite test and a nightly flow; one that has the fast-suite test and no flow yet is an exception, and says so: "exception: no flow yet", then the fast-suite test that asserts it (`<suite>` `<test>`, in `tests/test/<suite>.c`). A behaviour marked Web or Terminal names its flow, or says the browser or terminal client is not in the nightly yet, as most do; one marked Build, and the last two areas, are checked by the build, `make dist` and the release, not by the nightly.

## Areas

- [Sign-in, accounts and sessions](#sign-in-accounts-and-sessions) (22 features)
- [Workspaces and connecting](#workspaces-and-connecting) (16 features)
- [Channels](#channels) (23 features)
- [Direct and group messages, encrypted DMs](#direct-and-group-messages-encrypted-dms) (7 features)
- [Messages: send, edit, delete, forward, move, delivery](#messages-send-edit-delete-forward-move-delivery) (23 features)
- [Composer and formatting](#composer-and-formatting) (20 features)
- [Threads](#threads) (5 features)
- [Reactions and emoji](#reactions-and-emoji) (4 features)
- [Polls, to-do lists, snippets, tables](#polls-to-do-lists-snippets-tables) (4 features)
- [Pins, saved, reminders, drafts, scheduled messages](#pins-saved-reminders-drafts-scheduled-messages) (5 features)
- [Unread and read state](#unread-and-read-state) (8 features)
- [Search](#search) (4 features)
- [Notifications, mute, block, do-not-disturb, email, push](#notifications-mute-block-do-not-disturb-email-push) (21 features)
- [Presence, status, typing](#presence-status-typing) (5 features)
- [People, profiles, groups](#people-profiles-groups) (8 features)
- [Files, images, previews](#files-images-previews) (9 features)
- [Calls: audio, video, screen sharing, recording](#calls-audio-video-screen-sharing-recording) (27 features)
- [Video messages](#video-messages) (4 features)
- [Read-aloud](#read-aloud) (8 features)
- [Voice input](#voice-input) (13 features)
- [Summaries](#summaries) (11 features)
- [Client shell: navigation, sidebar, palette, keyboard, preferences, appearance, accessibility, window and platform](#client-shell-navigation-sidebar-palette-keyboard-preferences-appearance-accessibility-window-and-platform) (54 features)
- [Administration and moderation](#administration-and-moderation) (12 features)
- [Integrations: Pulse API, MCP, agents, webhooks, link previews](#integrations-pulse-api-mcp-agents-webhooks-link-previews) (17 features)
- [Compliance and data: retention, audit log, export, import, legal hold](#compliance-and-data-retention-audit-log-export-import-legal-hold) (6 features)
- [Running the server: settings, command line, storage, TLS, relay, central services, limits, logs, upgrades](#running-the-server-settings-command-line-storage-tls-relay-central-services-limits-logs-upgrades) (39 features)
- [Packaging, installing and releasing](#packaging-installing-and-releasing) (7 features)
- [Building, testing and contributing](#building-testing-and-contributing) (14 features)

## Sign-in, accounts and sessions

### Sessions

- A session's last-seen time is updated at most once an hour while it is in use. *(Server)* — `signin/sessions`
- Signing in again on a connection switches it to the new person. *(Server)* — `signin/sessions`
- A session used on a new UTC day counts as active that day for usage figures. *(Server)* — `signin/sessions`
- Revoking all of a person's sessions closes their other live connections at once. *(Server)* — `signin/sessions`
- Sign-in tokens work once; a full table of used tokens refuses new sign-ins rather than forgetting. *(Server)* — `signin/sessions`
- Session tokens are random; only their hash is stored. *(Server)* — `signin/sessions`
- A session unused longer than the idle timeout is deleted, as if signed out. *(Server)* — not asserted: no build sets an idle timeout: it is the constant "none" since OPENCHIME_SESSION_IDLE_DAYS was retired, so no session goes idle
- Resuming a session updates its last use and issues no new token. *(Server)* — `signin/sessions`
- A token that fails a check is not used up; a replayed token is refused and audited. *(Server)* — `signin/sessions`
- Resuming sessions is rate limited per source. *(Server)* — `signin/sessions`
- A session in use refreshes its last-seen time at most hourly. *(Server)* — `signin/sessions`
- A saved session can always be resumed without choosing a sign-in method. *(All clients)* — `signin/sessions_client`
- A fresh sign-in gives the client its session token, role and session expiry. *(All clients)* — `signin/sessions`
- A person can list their sessions, with this device marked. *(All clients)* — `signin/sessions_client`
- A person can sign out one of their sessions; its live connections close at once. *(All clients)* — `signin/sessions_client`
- An expired session is refused. *(All clients)* — `signin/sessions`
- A person can sign out one of their sessions from the session list; it is audited. *(All clients)* — `signin/sessions_client`
- A person can sign out this session or all of them; all closes every connection. *(All clients)* — `signin/sessions_client`
- The session list shows each live session's device, creation, last use and expiry, newest first, marking the current one. *(All clients)* — `signin/sessions_client`
- A person can sign out this session or all of their sessions. *(All clients)* — `signin/sessions_client`
- A fresh sign-in replaces the older stored session for that workspace. *(All clients)* — `signin/sessions_client`
- Signing out removes the session, call key and remembered DM keys, but keeps the certificate trust. *(All clients)* — `signin/sessions_client`
- Logging out revokes the session and does not reconnect. *(All clients)* — `signin/sessions_client`
- A rejected saved session is deleted and the sign-in screen opens, not an error. *(All clients)* — `signin/sessions_client`
- The session list holds up to 32, never showing tokens. *(All clients)* — `signin/sessions_client`
- Each session has a button to sign it out. *(Desktop)* — `signin/sessions_client`
- An expired session opens its sign-in prefilled: "You were signed out of <ws>. Sign in again." *(Desktop)* — `signin/sessions_client`
- Sessions show device or "Unnamed device", "(this device)", last seen and expiry; others can be signed out. *(Desktop)* — `signin/sessions_client`
- Sessions lists sessions with Sign out everywhere. *(Desktop)* — `signin/sessions_client`
- "Active sessions" explains Sign out everywhere revokes all, with Done. *(Desktop)* — `signin/sessions_client`
- The session token is kept in the system keyring where there is one. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Sessions last 30 days by default; the lifetime and idle timeout are configurable. *(Operator)* — not asserted: not true of this build: both are constants since OPENCHIME_SESSION_DAYS and OPENCHIME_SESSION_IDLE_DAYS were retired; the 30 days is asserted by `signin/sessions`
- Sessions last 30 days, or 1 day in a demo. *(Operator)* — `signin/demo_workspace`

### Password sign-in

- Passwords are taken only on the sign-in web page, never over the client connection. *(Server)* — `signin/password_sign_in`
- Sign-in page form posts are limited to 8 KiB. *(Server)* — `signin/password_sign_in`
- Credentials that are too long are refused. *(Server)* — `signin/password_sign_in`
- A burst of password sign-ins does not slow everyone else's messages. *(Server)* — not asserted: a property of elapsed time, which a run's held clocks do not measure ([TESTING.md](./TESTING.md) §2.3); the capacity benchmark ([TESTING.md](./TESTING.md) §5) covers it
- Failed sign-ins are limited to 5 per account per minute, then refused as rate-limited. *(Server)* — `signin/password_sign_in`
- Failed sign-ins are limited to 20 per source address per minute. *(Server)* — `signin/password_sign_in`
- Sign-in takes the same time whether or not the username exists. *(Server)* — not asserted: a property of elapsed time, which a run's held clocks do not measure ([TESTING.md](./TESTING.md) §2.3)
- A local account's display name starts as its login name. *(Server)* — `signin/password_sign_in`
- Sign-in limits group IPv6 addresses by /64; the audit keeps the full address. *(Server)* — not asserted: a run reaches the daemon only from this machine's loopback, which holds no two addresses of one /64
- Passwords are accepted only on the server's own sign-in pages. *(Server)* — `signin/password_sign_in`
- With local accounts off, a password sign-in is refused. *(Server)* — `signin/password_sign_in`
- Rate-limited attempts are refused without being audited. *(Server)* — `signin/password_sign_in`
- The rate limit is checked before the password, so a flood cannot exhaust the CPU. *(Server)* — `signin/password_sign_in`
- A wrong password is audited with the username and source, never the password. *(Server)* — `signin/password_sign_in`
- A successful sign-in clears the account's failure count but not the source's. *(Server)* — `signin/password_sign_in`
- Sign-ins still waiting at shutdown are answered, not dropped. *(Server)* — not asserted: a sign-in waits on the check pool for the few milliseconds its key derivation takes, which no step outside the daemon can hold open across a shutdown
- The server issues its own short-lived sign-in tokens for local accounts, the same kind a provider sign-in produces. *(Server)* — `signin/password_sign_in`
- Password sign-in opens the server's /signin page in the browser. *(All clients)* — `signin/browser_sign_in`
- Apps never send a password in the protocol; local accounts sign in on the server's pages. *(All clients)* — `signin/password_sign_in`
- After a password is set, the sign-in page says "new password set". *(Web)* — not tested: the browser client is not in the nightly yet
- A refused sign-in never says whether the username or the password was wrong. *(Web)* — not tested: the browser client is not in the nightly yet
- Local accounts can be turned off; the pages then refuse passwords and invitations. *(Operator)* — `signin/password_sign_in`

### Signing in

- Before sign-in, a connection may only sign in; anything else closes it with AUTH_REQUIRED. *(Server)* — `signin/signing_in`
- The sign-in screen has Submit, a button per browser provider, Cancel, Back and Advanced. *(Desktop)* — `signin/signing_in`
- Sign-in failures show in the sign-in card, not as toasts. *(Desktop)* — `signin/signing_in`
- After sign-in the app fetches settings, people, channels, custom emoji and notification settings. *(Desktop)* — `signin/signing_in`
- Startup errors show in the sign-in card: "invalid workspace '<ws>'" or "'<ws>' not found: does not resolve in DNS". *(Desktop)* — `signin/signing_in`
- Adding a workspace dims the sign-in card over the live app, never blanking it. *(Desktop)* — `signin/signing_in`
- Sign-in asks only the workspace address; credentials go on the workspace's page in the browser. *(Desktop)* — `signin/signing_in`
- Sign-in opens the default browser. *(Desktop)* — `signin/signing_in`
- While waiting on browser sign-in, Ctrl+C copies the link and Esc cancels. *(Desktop)* — `signin/signing_in`
- Sign-in has two steps: "Enter your workspace address", then "Sign in to <workspace>". *(Desktop)* — `signin/signing_in`
- Step 1 takes a short name with the suffix shown; "Advanced options" takes a domain, host:port or IP. *(Desktop)* — `signin/signing_in`
- Step 1 errors: "invalid workspace '…'", "'…' not found: does not resolve in DNS", "this app and that server are different versions", "the server's certificate was not trusted", "could not reach <host>". *(Desktop)* — `signin/signing_in`
- With one browser sign-in and no passwords, the browser opens straight away. *(Desktop)* — `signin/browser_sign_in`
- Step 2 explains the password goes into the workspace's page, with Sign in, a button per provider, and Remember me (on). *(Desktop)* — `signin/signing_in`
- Step 2 links: "← Use a different workspace", "Have an invite? Create an account", "Have a reset code? Set a new password". *(Desktop)* — `signin/signing_in`
- Enter submits; Esc goes back or cancels. *(Desktop)* — `signin/signing_in`
- Signing back in to a known workspace skips step 1. *(Desktop)* — `signin/signing_in`
- While waiting: "Finish signing in in your browser…", with "Copy sign-in link (Ctrl+C)" and "Your browser did not open." help. *(Desktop)* — `signin/signing_in`
- Only http and https sign-in links open, each once. *(Desktop)* — `signin/signing_in`
- A server that says how to sign in and then goes silent is waited for, with Cancel; nothing times out before the browser opens. *(Desktop)* — `workspaces/silent_server`
- Remember me keeps the workspace and account name. *(Desktop)* — `signin/signing_in`
- In the browser, sign-in navigates the page; the returned token is used once and removed from the address. *(Web)* — not tested: the browser client is not in the nightly yet
- A browser stays signed in when its page is loaded again, without asking. *(Web)* — `web/signed_in`
- Signed out, a page loaded again is signed out. *(Web)* — `web/signed_in`
- In the browser, sign-in starts for the serving workspace and resumes on return: "the sign-in did not start in this tab". *(Web)* — not tested: the browser client is not in the nightly yet
- "Sign in to OpenChime" takes the workspace and "[x] Remember me"; no password is typed in the terminal. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Sign-in offers "Ctrl+B <provider>" in the browser, or a device code for local accounts. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Sign-in errors include "this workspace has no browser sign-in" and "this workspace offers no way to sign in here". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The browser opens once; the URL is always shown: "If it did not open, go to:". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A refused session reopens sign-in; declining closes that workspace. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Choosing how to sign in

- An unknown or unconfigured sign-in method is refused with "no such sign-in source". *(Server)* — `signin/choosing_how_to_sign_in`
- After connecting, the client is offered the workspace's sign-in methods: Password, Continue in your browser, and each single-sign-on connection by its label. *(All clients)* — `signin/choosing_how_to_sign_in`
- The app asks the workspace how it signs people in before anything is typed, sending nothing secret. *(All clients)* — `signin/choosing_how_to_sign_in`
- The check reports unreachable, wrong version or an untrusted certificate separately. *(All clients)* — `signin/choosing_how_to_sign_in`
- A workspace offers local accounts, browser sign-in through central, and its own providers. *(All clients)* — `signin/choosing_how_to_sign_in`
- The app shapes its sign-in prompts to what the workspace offers. *(All clients)* — `signin/choosing_how_to_sign_in`
- The app uses the chosen way, else the first browser way, else the workspace's own pages. *(All clients)* — `signin/choosing_how_to_sign_in`
- A way the workspace does not offer fails with "this workspace doesn't offer that way of signing in". *(All clients)* — `signin/choosing_how_to_sign_in`
- A provider is named, like Google or Microsoft, only when every browser way names one. *(All clients)* — `signin/choosing_how_to_sign_in`

### Device-code sign-in

- Device-code lookups are limited to 10 per minute. *(Server)* — `signin/device_code_sign_in`
- Too many waiting codes from one source are refused with "too many sign-in codes waiting". *(Server)* — `signin/device_code_sign_in`
- A connection waiting on a live device code stays open past the 60-second sign-in deadline. *(Server)* — `signin/device_code_sign_in`
- The session is handed only to the holder of the device code's secret, never for the user code alone. *(Server)* — `signin/device_code_sign_in`
- The resulting ID token is bound to the client's PKCE challenge. *(Server)* — `signin/device_code_sign_in`
- A code expires after 10 minutes. *(Server)* — `signin/device_code_sign_in`
- Clients poll every 5 seconds; polling faster slows them down. *(Server)* — `signin/device_code_sign_in`
- At most 256 codes wait at once, 5 per source. *(Server)* — `signin/device_code_sign_in`
- Waiting codes are lost on restart. *(Server)* — `signin/device_code_sign_in`
- A client can sign in with a device code, entered on the /device page. *(All clients)* — `signin/device_code_sign_in`
- While it waits, the client is told the code is not yet approved, to slow down, refused, expired, or approved. *(All clients)* — `signin/device_code_sign_in`
- Once approved, the terminal's next poll signs it in; if the request lapsed meanwhile, it is told the code expired. *(All clients)* — `signin/device_code_sign_in`
- Codes are 8 consonants shown as XXXX-XXXX, avoiding look-alike letters. *(All clients)* — `signin/device_code_sign_in`
- When no CA vouches for the server, the link carries the accepted fingerprint to check. *(All clients)* — not asserted: only the terminal client asks for a device code; the desktop client signs in through the browser
- Workspaces without local accounts refuse code sign-in with an explanation. *(All clients)* — `signin/device_code_sign_in`
- The app polls at the server's pace, slowing down when told. *(All clients)* — not asserted: only the terminal client asks for a device code; the desktop client signs in through the browser
- Failures read "the sign-in was refused on the sign-in page", "the sign-in code expired: start again", or "too many sign-in codes waiting: try again later". *(All clients)* — not asserted: only the terminal client asks for a device code; the desktop client signs in through the browser
- The code survives a dropped connection; polling resumes after reconnecting. *(All clients)* — not asserted: only the terminal client asks for a device code; the desktop client signs in through the browser
- Cancelling stops polling and shows "sign-in cancelled". *(All clients)* — not asserted: only the terminal client asks for a device code; the desktop client signs in through the browser
- Waiting shows "waiting for the code to be approved"; then "the code expired: start again" or "the sign-in was declined". *(All clients)* — not asserted: only the terminal client asks for a device code; the desktop client signs in through the browser
- /device without a code asks for one. *(Web)* — not tested: the browser client is not in the nightly yet
- Unknown codes entered on /device are limited to 10 per minute per source, then refused. *(Web)* — not tested: the browser client is not in the nightly yet
- An unknown code is reported on the page. *(Web)* — not tested: the browser client is not in the nightly yet
- The device page shows the code, the requesting address and how long ago it asked. *(Web)* — not tested: the browser client is not in the nightly yet
- A person can deny a device sign-in. *(Web)* — not tested: the browser client is not in the nightly yet
- A person approves a device sign-in with their username and password. *(Web)* — not tested: the browser client is not in the nightly yet
- Codes are accepted in any case, with or without the dash or spaces. *(Web)* — not tested: the browser client is not in the nightly yet
- The approval page shows the code, the requesting address and when it was made. *(Web)* — not tested: the browser client is not in the nightly yet
- The person can approve or deny; either answer is given to the client once. *(Web)* — not tested: the browser client is not in the nightly yet
- The /device page takes the terminal's code, then shows it with the address and age, to approve with credentials or deny with "That wasn't me". *(Web)* — not tested: the browser client is not in the nightly yet
- A client without a browser shows a code; the person enters it at /device on any device, signs in and approves. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The app shows the URL and code to enter on any device, with the code's expiry. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Device sign-in shows the URL, the code in large type, a QR code when there is room, and the time left. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- QR codes are drawn in text. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Device codes last 10 minutes; their lifetime and poll interval are configurable. *(Operator)* — `signin/device_code_sign_in`

### Passkeys

- Passkeys can be made only for the workspace's own names, and only with a CA-issued certificate. *(Server)* — `signin/passkeys`
- A passkey is checked against the stored key, and its counter and last use are updated. *(Server)* — `signin/passkeys`
- Passkey data is read strictly; malformed forms are refused. *(Server)* — `signin/passkeys`
- Passkeys use no attestation, with ES256 or RS256 keys. *(Server)* — `signin/passkeys`
- Passkeys are checked for this site, with the person present. *(Server)* — `signin/passkeys`
- A passkey whose counter does not rise is refused as a possible clone. *(Server)* — `signin/passkeys`
- The sign-in page offers passkeys for the name it was reached on. *(Web)* — not tested: the browser client is not in the nightly yet
- Passkeys are offered only when the page was reached on one of the passkey names. *(Web)* — not tested: the browser client is not in the nightly yet
- Adding a passkey needs an authenticator code first, and skips the person's existing passkeys. *(Web)* — not tested: the browser client is not in the nightly yet
- A passkey that was added shows a done screen. *(Web)* — not tested: the browser client is not in the nightly yet
- A passkey ceremony that fails means starting again. *(Web)* — not tested: the browser client is not in the nightly yet
- Adding a passkey needs a current authenticator or recovery code. *(Web)* — not tested: the browser client is not in the nightly yet
- A passkey can only be added to an account with a second step; one already registered is refused; adding is audited. *(Web)* — not tested: the browser client is not in the nightly yet
- A local account can register a passkey and use it as a second step. *(Web)* — not tested: the browser client is not in the nightly yet
- Passkeys are bound to the name the page was reached at; an authenticator code can unlock adding one. *(Web)* — not tested: the browser client is not in the nightly yet
- Passkeys are tied to the workspace's current address and must be added again after a rename. *(Web)* — not tested: the browser client is not in the nightly yet
- Passkeys are offered only under a CA-vouched name, never with OPENCHIME_TLS=self. *(Operator)* — `signin/passkeys`

### Demo workspace

- An action over the demo's daily limits is refused with DEMO_LIMIT, naming the limit. *(Server)* — `signin/demo_workspace`
- A demo visitor gives only a name; the username is made from it and the account gets a random password nobody sees, so it signs in once. *(Server)* — `signin/demo_workspace`
- A demo invitation must be a well-formed signed token. *(Server)* — `signin/demo_workspace`
- Demo limits apply per person per day. *(Server)* — `signin/demo_workspace`
- Demo uploads are small and few; more are refused with DEMO_LIMIT. *(Server)* — `signin/demo_workspace`
- Demo calls last at most 20 minutes. *(Server)* — not asserted: needs a call held 20 minutes on the daemon's clock with media flowing, since the relay drops a participant silent for 20 seconds; no flow carries a call that long
- Demo calls are limited per day. *(Server)* — `signin/demo_workspace`
- Summaries are limited in demo mode. *(Server)* — `signin/demo_workspace`
- Invitations are refused in demo mode. *(Server)* — `signin/demo_workspace`
- The demo's sample messages cannot be edited; only a moderator can delete them. *(Server)* — `signin/demo_workspace`
- In a demo, only a moderator can change topics and descriptions. *(Server)* — `signin/demo_workspace`
- A demo invitation cannot pass as a sign-in token. *(Server)* — `signin/demo_workspace`
- A demo invitation lets one visitor make one member account, within 15 minutes, once. *(Server)* — `signin/demo_workspace`
- A demo visitor's name is at most 40 characters, with no control characters, and cannot be the demo's own name. *(All clients)* — `signin/demo_workspace`
- An app knows it is in a public demo; a limit says "this is a public demo, and that is limited for the day". *(All clients)* — `signin/demo_workspace`
- The demo says "This is a public demo: everyone here can read what you post, and it is all erased every night." *(Desktop)* — `signin/demo_workspace`
- A demo invitation opens a sign-up form that asks only for a name. *(Web)* — not tested: the browser client is not in the nightly yet
- A demo name that is empty, over 40 characters, has unusual characters, or is "OpenChime" or "OpenChime Demo" is refused with its own message. *(Web)* — not tested: the browser client is not in the nightly yet
- The demo sign-up page shows the terms link and the minutes until the nightly erase at 00:00 UTC. *(Web)* — not tested: the browser client is not in the nightly yet
- Demo sign-up takes central's signed invitation, usable once even across restarts. *(Web)* — not tested: the browser client is not in the nightly yet
- A demo visitor cannot take an owner's or admin's name. *(Web)* — not tested: the browser client is not in the nightly yet
- A demo visitor keeps the name they typed; joining is audited with the terms accepted. *(Web)* — not tested: the browser client is not in the nightly yet
- Demo sign-up asks only for a name up to 40 characters, says the demo is public and erased nightly at 00:00 UTC with the time left, and links its terms. *(Web)* — not tested: the browser client is not in the nightly yet
- When the demo is full, sign-up says "The demo is full for today". *(Web)* — not tested: the browser client is not in the nightly yet
- Demo sign-up starts downloading the web client early. *(Web)* — not tested: the browser client is not in the nightly yet
- The demo sign-up page links to OPENCHIME_DEMO_TERMS_URL. *(Operator)* — `signin/demo_workspace`
- OPENCHIME_MODE=demo makes a demo: sign-up takes central's signed invitation, and topics and descriptions are a moderator's. *(Operator)* — `signin/demo_workspace`
- A demo's first start creates #general, #random and #feedback, with topics and descriptions. *(Operator)* — `signin/demo_workspace`
- The demo's #general says it is erased nightly at midnight UTC and has daily limits. *(Operator)* — `signin/demo_workspace`
- The demo posts five sample messages a minute apart, from an "OpenChime Demo" author nobody can sign in as. *(Operator)* — `signin/demo_workspace`
- The demo's sample content is written once, and rolled back entirely if it fails. *(Operator)* — not asserted: nothing outside the daemon can make the sample's write fail part-way
- A demo enforces daily limits per person and per workspace; past one, the action is refused with a sentence explaining it. *(Operator)* — `signin/demo_workspace`
- Demo limits: 200 messages a person and 5,000 a workspace; 20 uploads a person and 500 a workspace, each up to 10 MB. *(Operator)* — `signin/demo_workspace`
- Demo limits: 30 calls a person and 500 a workspace, each up to 20 minutes; 10 invitations a person and 50 a workspace. *(Operator)* — not asserted: only in part: 30 calls a person (`signin/demo_workspace`); the workspace's 500 and the invitations' limits are counted as the person's are, asserted in the `demolimits` suite; the 20 minutes as above
- Demo limits: 5 summaries a person and 100 a workspace; 5,000 pushes and 20 invitation mails a workspace. *(Operator)* — not asserted: only in part: 5 summaries a person (`signin/demo_workspace`); the workspace's 100, its pushes and its invitation mails are counted as the person's are, asserted in the `demolimits` suite
- Call recording is off in a demo. *(Operator)* — `signin/demo_workspace`
- Demo mode needs OPENCHIME_AUTH=local,relay. *(Operator)* — `signin/demo_workspace`
- OPENCHIME_DEMO_TERMS_URL links the demo's terms beside its sign-up form. *(Operator)* — `signin/demo_workspace`

### Single sign-on

- A pending single sign-on expires after 10 minutes. *(Server)* — `signin/single_sign_on`
- At most 256 single sign-ons may be under way, 16 per source; more are refused with "too many sign-ins under way". *(Server)* — `signin/single_sign_on`
- If the provider cannot be reached, sign-in is refused with "the sign-in provider cannot be reached". *(Server)* — `signin/single_sign_on`
- Single sign-on asks the provider for openid, email and profile, with PKCE, state and nonce. *(Server)* — `signin/single_sign_on`
- A returning sign-in must match its pending state once, with a verifier that matches its challenge; otherwise it is refused and audited. *(Server)* — `signin/single_sign_on`
- A directly connected provider's sign-ins are never accepted through the relay. *(Server)* — `signin/single_sign_on`
- A single sign-on token without a full identity is refused and audited. *(Server)* — `signin/single_sign_on`
- An identity from a directly connected provider is refused through the relay and audited. *(Server)* — `signin/single_sign_on`
- Join rules apply only to identities the workspace has not seen. *(Server)* — `signin/single_sign_on`
- An identity no rule or invitation admits is refused and audited with its source and provider. *(Server)* — `signin/single_sign_on`
- A first single sign-on creates the account with the provider's name and email; later sign-ins never overwrite what the person changed. *(Server)* — `signin/single_sign_on`
- A first sign-on past the user cap is refused; existing people still sign in. *(Server)* — `signin/single_sign_on`
- Each sign-in records its provider, tenant, email, verification and time. *(Server)* — `signin/single_sign_on`
- Refused sign-ons count against the source's limit and are audited with the reason, never the token. *(Server)* — `signin/single_sign_on`
- The server checks the provider's ID token against its published keys. *(Server)* — `signin/single_sign_on`
- Only RS256, PS256 and ES256 are accepted; weak keys are refused. *(Server)* — `signin/single_sign_on`
- Issuer, audience, nonce, subject and times are checked, with 60 seconds of leeway. *(Server)* — `signin/single_sign_on`
- Google hosted domains and Microsoft tenants and verified domains are read from the token. *(Server)* — `signin/single_sign_on`
- Unverified addresses never satisfy owner or domain rules. *(Server)* — `signin/single_sign_on`
- Owner wins over member; comparisons ignore case. *(Server)* — `signin/single_sign_on`
- Codes are exchanged with PKCE, with a client secret when one is configured. *(Server)* — `signin/single_sign_on`
- Provider calls use verified HTTPS with a 10-second timeout. *(Server)* — not asserted: its timeout is a socket's, in real time, which no step of a run waits out
- A token signed with an unknown key makes the server refetch the keys, at most once a minute. *(Server)* — `signin/single_sign_on`
- Providers are recognised as Google, Microsoft or generic. *(Server)* — `signin/single_sign_on`
- A Microsoft email counts as verified only when the tenant verified it, or for a personal account. *(Server)* — `signin/single_sign_on`
- email_verified sent as the string "true" is accepted. *(Server)* — `signin/single_sign_on`
- A failed provider sign-in says whether the provider was unavailable or the token invalid. *(All clients)* — `signin/single_sign_on`
- A connection can rewrite 127.0.0.1 return addresses to localhost for providers that require it. *(Operator)* — `signin/single_sign_on`
- OPENCHIME_JOIN says who may join through single sign-on; empty admits nobody new; an unknown rule stops the server at start. *(Operator)* — `signin/single_sign_on`
- The join rules' owner rule makes a new identity owner, and restores an owner to a workspace left without one. *(Operator)* — `signin/single_sign_on`
- OPENCHIME_JOIN is a comma-separated list of rules; by default nobody new joins. *(Operator)* — `signin/single_sign_on`
- owner:<email> admits that verified address as owner. *(Operator)* — `signin/single_sign_on`
- A subject: rule admits that exact provider identity as owner, with no email needed. *(Operator)* — `signin/single_sign_on`
- tenant:google:<domain> and tenant:microsoft:<tenant> admit that organization's people as members. *(Operator)* — `signin/single_sign_on`
- domain:<domain> admits verified addresses at that domain as members. *(Operator)* — `signin/single_sign_on`
- A malformed rule stops startup with the reason. *(Operator)* — `signin/single_sign_on`
- The operator can connect the server directly to their own OpenID providers. *(Operator)* — `signin/single_sign_on`
- Each provider's discovery document and keys are fetched at start and daily; its issuer must match exactly. *(Operator)* — `signin/single_sign_on`
- An unreachable provider is retried every minute and logged; its sign-in is unavailable meanwhile. *(Operator)* — `signin/single_sign_on`
- Microsoft identities can be keyed by oid when configured. *(Operator)* — `signin/single_sign_on`
- Without OPENCHIME_JOIN, the log says nobody new may join except by invitation. *(Operator)* — `signin/single_sign_on`
- Each OPENCHIME_OIDC_CONNECT_n connection becomes a sign-in source, logged with its label and issuer. *(Operator)* — `signin/single_sign_on`
- OPENCHIME_OIDC_CONNECT_1 to 4 each connect a provider with a label, issuer, client id, secret file, subject and redirect host. *(Operator)* — `signin/single_sign_on`
- A connection needs a label, an https issuer and a client id; bad keys or values refuse start. *(Operator)* — `signin/single_sign_on`
- The client secret is read from secret_file; without one the client is public, using PKCE alone. *(Operator)* — `signin/single_sign_on`
- subject=oid uses Microsoft's tenant-wide id; redirect=localhost matches that name at the provider. *(Operator)* — `signin/single_sign_on`
- At most 4 direct provider connections. *(Operator)* — `signin/single_sign_on`

### Browser sign-in

- A browser sign-in may return only to a loopback address or the server's own web app; others are refused and logged. *(Server)* — `signin/browser_sign_in`
- A return address that is too long is refused. *(Server)* — `signin/browser_sign_in`
- Sign-in uses PKCE; a malformed challenge is refused. *(Server)* — `signin/browser_sign_in`
- Relay sign-in tokens are checked against pinned keys plus the relay's latest published keys; pinned keys are never removed. *(Server)* — `signin/browser_sign_in`
- Browser sign-in tokens must match the client's PKCE verifier and work once. *(Server)* — `signin/browser_sign_in`
- Relay tokens are checked for signature, issuer, audience, expiry and the client's verifier. *(Server)* — `signin/browser_sign_in`
- A successful browser sign-in returns an ID token bound to the client's PKCE challenge. *(Server)* — `signin/browser_sign_in`
- Relay sign-in tokens are checked against pinned keys only; nothing is fetched. *(Server)* — not asserted: not true of this build: an enrolled box fetches the relay's published keys beside any pinned one, which `signin/browser_sign_in` asserts
- Several pinned keys allow key rotation. *(Server)* — `signin/browser_sign_in`
- Relay tokens must name this workspace and live at most 5 minutes, with 60 seconds of leeway. *(Server)* — `signin/browser_sign_in`
- Over-long or malformed claims are refused, never cut short. *(Server)* — `signin/browser_sign_in`
- A key rotation published a day ahead reaches every enrolled server. *(Server)* — `signin/browser_sign_in`
- Failed key fetches retry every minute. *(Server)* — `signin/browser_sign_in`
- "Continue in your browser" sends the person to central's sign-in page for this workspace. *(All clients)* — `signin/browser_sign_in`
- A person can sign in through their browser, choosing a provider, with no password in the app. *(All clients)* — `signin/browser_sign_in`
- Without OS randomness, browser sign-in does not start; there is no weak fallback. *(All clients)* — not asserted: the operating system's randomness cannot be taken from a running client
- A setup failure reports "could not start a browser sign-in on this computer". *(All clients)* — not asserted: the setup fails only when the client cannot listen on its own loopback or has no randomness, neither of which a run can take from it
- The browser returns to a private address on loopback only, with a secret path per attempt. *(All clients)* — `signin/browser_sign_in`
- Only the expected return counts; scanners and second tabs end nothing. *(All clients)* — `signin/browser_sign_in`
- The app opens sign-in addresses only over https or loopback; otherwise "the server sent a sign-in address this app will not open". *(All clients)* — not asserted: every daemon builds its sign-in links on its own pages or its enrollment's https or loopback origin, so none of another scheme can reach a client
- While the browser is open, the app shows "waiting for your browser" and opens the address once. *(All clients)* — `signin/browser_sign_in`
- The wait lasts up to 5 minutes or until cancelled. *(All clients)* — `signin/browser_sign_in`
- Cancelling shows "sign-in cancelled". *(All clients)* — `signin/browser_sign_in`
- A provider's error is shown to the person. *(All clients)* — `signin/browser_sign_in`
- Outcomes are "sign-in cancelled", "sign-in timed out: try again", or "the browser sign-in did not finish". *(All clients)* — `signin/browser_sign_in`
- The browser tab waits for the verdict, then reads "You are signed in", "You are not signed in" with the reason, or "Go back to OpenChime". *(All clients)* — `signin/browser_sign_in`
- If the workspace cannot be reached, the tab says "OpenChime could not reach the workspace to finish signing in." *(All clients)* — `signin/browser_sign_in`
- Result pages are never cached and send no referrer. *(All clients)* — `signin/browser_sign_in`
- While the browser is open, Cancel and "Copy link" are offered. *(Desktop)* — `signin/browser_sign_in`
- The web client's sign-in leaves for the browser and returns to /app/. *(Web)* — not tested: the browser client is not in the nightly yet
- The web client resumes a browser sign-in when the page comes back; an incomplete return is refused. *(Web)* — not tested: the browser client is not in the nightly yet
- An enrolled server fetches the relay's keys at start and daily, beside any pinned OPENCHIME_MANAGED_RELAY_KEY. *(Operator)* — `signin/browser_sign_in`
- Problems fetching the relay's keys are logged with the address. *(Operator)* — `signin/browser_sign_in`
- Relay sign-in, enabled in OPENCHIME_AUTH, needs enrollment; without it the server refuses to start. *(Operator)* — `signin/browser_sign_in`

### Sign-in pages

- A sign-in or sign-up link needs a loopback or own-app return address and a valid challenge; otherwise the page says "invalid". *(Server)* — `signin/sign_in_pages`
- A successful sign-in or sign-up returns to the client with its token. *(Server)* — `signin/sign_in_pages`
- Form posts are accepted only from the same origin, form-encoded, up to 8 KiB; others get 403. *(Server)* — `signin/sign_in_pages`
- A page request with a query over 8 KiB gets 400. *(Server)* — `signin/sign_in_pages`
- For a workspace trusted by fingerprint, the app carries its sign-in pages over a private loopback tunnel, so the browser shows no certificate warning. *(All clients)* — `signin/sign_in_pages`
- The tunnel carries only the sign-in, sign-up, password, security and reset pages and their scripts. *(All clients)* — `signin/sign_in_pages`
- The tunnel waits 15 seconds to reach the server and 2 minutes for its answer; failure shows "502 OpenChime could not reach the server." *(All clients)* — not asserted: its waits are a socket's, in real time, which no step of a run waits out
- A page like change password can open on its own, without a sign-in waiting. *(All clients)* — `signin/sign_in_pages`
- Server pages open directly when a CA vouches for the server, so password managers work; otherwise through a tunnel held 10 minutes. *(All clients)* — `signin/sign_in_pages`
- Sign-in pages explain refusals: too many attempts, workspace full, name reserved, sign-ups limited, second step required, wrong current password, wrong credentials. *(Web)* — not tested: the browser client is not in the nightly yet
- Sign-in pages send strict security headers that allow only their own scripts. *(Web)* — not tested: the browser client is not in the nightly yet
- The server serves the pages /signin, /signup, /account/password, /device, /signin/verify, /account/security and /account/reset. *(Web)* — not tested: the browser client is not in the nightly yet
- The pages' scripts give passkeys, a copy button for recovery codes, and a show-password toggle. *(Web)* — not tested: the browser client is not in the nightly yet
- An unknown page answers "not found". *(Web)* — not tested: the browser client is not in the nightly yet
- When browser sign-in is not configured, the pages answer "unavailable". *(Web)* — not tested: the browser client is not in the nightly yet
- The server serves its own pages to sign in, sign up with an invitation, change password, approve a device, enter a code, set up the second step and reset a password. *(Web)* — not tested: the browser client is not in the nightly yet
- The pages work at the workspace's address and through a client's loopback tunnel. *(Web)* — not tested: the browser client is not in the nightly yet
- The pages follow the system's light or dark theme. *(Web)* — not tested: the browser client is not in the nightly yet
- Each page marks its screen, outcome and errors in stable attributes for clients to read. *(Web)* — not tested: the browser client is not in the nightly yet
- Each form error has its own code and sentence, for mismatched, short, common or personal passwords, bad invitations, limits, a full workspace, wrong codes and bad names. *(Web)* — not tested: the browser client is not in the nightly yet
- Errors never reveal whether the username or the password was wrong. *(Web)* — not tested: the browser client is not in the nightly yet
- The sign-in page shows the workspace name, works with password managers, links to sign-up and password change, and says "Your new password is set" after a reset. *(Web)* — not tested: the browser client is not in the nightly yet
- An invalid sign-in link and a workspace without local passwords each get their own page. *(Web)* — not tested: the browser client is not in the nightly yet
- The pages' scripts, for passkeys, copying codes and showing the password, are checked with Subresource Integrity. *(Web)* — not tested: the browser client is not in the nightly yet
- Every page sends a strict Content-Security-Policy, refuses framing, and is never cached. *(Web)* — not tested: the browser client is not in the nightly yet
- Everything a person typed is escaped on the page. *(Web)* — not tested: the browser client is not in the nightly yet
- In the web client, the server's pages are on the same origin; no tunnel. *(Web)* — not tested: the browser client is not in the nightly yet

### Sign-up

- Sign-up redeems an invitation token; a token of the wrong length is refused as invalid. *(Server)* — `signin/sign_up`
- At most 10 accounts can be made per source address per hour. *(Server)* — `signin/sign_up`
- Registering at the user cap is refused with USER_LIMIT. *(All clients)* — `signin/sign_up`
- An invitation link carries the invitation to the sign-up page. *(All clients)* — `signin/sign_up`
- "Create your account" asks for an optional invitation, then opens sign-up in the browser. *(Desktop)* — `signin/sign_up`
- A sign-in link carrying an invitation opens the sign-up form. *(Web)* — not tested: the browser client is not in the nightly yet
- Sign-up happens only on the server's pages, and only when local accounts are on. *(Web)* — not tested: the browser client is not in the nightly yet
- Sign-up attempts are rate limited per source; too many accounts get SIGNUP_LIMITED. *(Web)* — not tested: the browser client is not in the nightly yet
- A bad invitation is reported only as an invalid token. *(Web)* — not tested: the browser client is not in the nightly yet
- Redeeming an invitation creates the account with its role and signs the person in. *(Web)* — not tested: the browser client is not in the nightly yet
- Signing up with a taken username is refused. *(Web)* — not tested: the browser client is not in the nightly yet
- Signing up past the user cap is refused with USER_LIMIT. *(Web)* — not tested: the browser client is not in the nightly yet
- The sign-up page takes the invitation from the link or pasted, a username and the password twice, with the rule shown. *(Web)* — not tested: the browser client is not in the nightly yet

### Passwords

- A new password must match its confirmation, must not be empty, and must pass the password policy. *(Server)* — `signin/passwords`
- The password policy checks a password against the username and the workspace name. *(Server)* — `signin/passwords`
- Passwords are normalized before they are stored or compared. *(Server)* — `signin/passwords`
- Password hashes in an older format match no password. *(Server)* — `signin/passwords`
- A password changed during a sign-in makes that sign-in fail. *(Server)* — not asserted: a race inside one request's key derivation, which no step outside the daemon can place a change into
- A password change fails if another change beat it. *(Server)* — not asserted: a race between two requests' key derivations, which no step outside the daemon can order
- Passwords are hashed with Argon2id at OWASP's minimum settings, with a random salt each. *(Server)* — `signin/passwords`
- Hash settings are stored with each hash, so they can change without breaking stored passwords. *(Server)* — `signin/passwords`
- Password and token comparisons take constant time. *(Server)* — not asserted: a property of elapsed time, which a run's held clocks do not measure ([TESTING.md](./TESTING.md) §2.3)
- Key material is wiped from memory after each check. *(Server)* — not asserted: the daemon's memory is not visible to anything outside it
- Passwords are normalized, so the same characters from any keyboard match. *(Server)* — `signin/passwords`
- There are no character-class rules and passwords never expire. *(Server)* — `signin/passwords`
- The server carries a common-password list to refuse weak passwords. *(Server)* — `signin/passwords`
- Change password and two-step sign-in open the workspace's pages in the browser. *(Desktop)* — `signin/passwords`
- A person can change their password at /account/password by giving the current one. *(Web)* — not tested: the browser client is not in the nightly yet
- A changed password ends on a done page. *(Web)* — not tested: the browser client is not in the nightly yet
- Changing your password signs out every device and is audited. *(Web)* — not tested: the browser client is not in the nightly yet
- New passwords are 15 to 128 characters. *(Web)* — not tested: the browser client is not in the nightly yet
- A password with characters it cannot hold is refused with "That password has characters it can't hold." *(Web)* — not tested: the browser client is not in the nightly yet
- Common passwords and one repeated character are refused with "That password is too common." *(Web)* — not tested: the browser client is not in the nightly yet
- A password built on the username, the workspace's name or OpenChime is refused. *(Web)* — not tested: the browser client is not in the nightly yet
- Too short says "Use at least 15 characters. A short phrase works well."; too long says "Use at most 128 characters." *(Web)* — not tested: the browser client is not in the nightly yet
- The field says "At least 15 characters. Spaces and any characters are fine; a long phrase is easiest." *(Web)* — not tested: the browser client is not in the nightly yet
- The change-password page takes the username, current password and new password twice. *(Web)* — not tested: the browser client is not in the nightly yet
- Change password and Two-step sign-in open the workspace's pages. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- An upgrade deleted old PBKDF2 passwords; those accounts must reset through a link. *(Operator)* — not asserted: needs a database written by a release older than any this tree builds

### Two-step sign-in

- Too many second-step attempts under way from one source are refused with "busy". *(Server)* — `signin/two_step_sign_in`
- Five wrong codes in 5 minutes lock an account's second step, separately from the password limit. *(Server)* — `signin/two_step_sign_in`
- With the policy off, no second step is asked. *(Server)* — `signin/two_step_sign_in`
- An authenticator code cannot be used twice. *(Server)* — `signin/two_step_sign_in`
- Wrong codes have their own limit and are audited. *(Server)* — `signin/two_step_sign_in`
- The second step finishes only if the password is still current and the account still active. *(Server)* — `signin/two_step_sign_in`
- A code from one step before or after is accepted, for clock drift. *(Server)* — `signin/two_step_sign_in`
- Authenticator secrets are encrypted under a key kept outside the database, bound to their account. *(Server)* — `signin/two_step_sign_in`
- After the right password, an account with a second step goes to the /signin/verify page, which offers passkeys where they apply. *(Web)* — not tested: the browser client is not in the nightly yet
- A wrong code asks again while tries remain. *(Web)* — not tested: the browser client is not in the nightly yet
- The second step accepts an authenticator code or a passkey. *(Web)* — not tested: the browser client is not in the nightly yet
- The security page is unavailable when the workspace does not use a second step. *(Web)* — not tested: the browser client is not in the nightly yet
- On the security page, after the password, a person can set up an authenticator, turn the second step off with a code, or add a passkey. *(Web)* — not tested: the browser client is not in the nightly yet
- Setting up an authenticator shows its secret and an otpauth link for a QR code, issued as OpenChime. *(Web)* — not tested: the browser client is not in the nightly yet
- Confirming an authenticator shows recovery codes. *(Web)* — not tested: the browser client is not in the nightly yet
- Turning the second step off shows it is off. *(Web)* — not tested: the browser client is not in the nightly yet
- A wrong password on the security page is refused; too many attempts are refused with 429. *(Web)* — not tested: the browser client is not in the nightly yet
- Too many wrong codes end the attempt; further tries are rate-limited. *(Web)* — not tested: the browser client is not in the nightly yet
- When the second step is required and missing, a correct password sends the person to set it up. *(Web)* — not tested: the browser client is not in the nightly yet
- After the password, an account with a second step is asked for it, and its passkeys are offered. *(Web)* — not tested: the browser client is not in the nightly yet
- The second step accepts a 6-digit authenticator code, a recovery code, or a passkey. *(Web)* — not tested: the browser client is not in the nightly yet
- Setting up shows a new authenticator secret, which turns on only after its first code. *(Web)* — not tested: the browser client is not in the nightly yet
- Turning the second step off needs a current code, and removes the authenticator, recovery codes and passkeys; it is audited. *(Web)* — not tested: the browser client is not in the nightly yet
- The authenticator step uses standard 6-digit, 30-second codes. *(Web)* — not tested: the browser client is not in the nightly yet
- Codes must be exactly six digits. *(Web)* — not tested: the browser client is not in the nightly yet
- The setup key is shown in base32 to type into an authenticator. *(Web)* — not tested: the browser client is not in the nightly yet
- After a correct password, the step page holds the pending sign-in, device approval or password change. *(Web)* — not tested: the browser client is not in the nightly yet
- The step page lasts 5 minutes and allows 5 wrong codes. *(Web)* — not tested: the browser client is not in the nightly yet
- The code page takes an authenticator or recovery code, or offers "Use a passkey". *(Web)* — not tested: the browser client is not in the nightly yet
- Setup shows a QR code drawn on the page, or the key to type, then a code to confirm. *(Web)* — not tested: the browser client is not in the nightly yet
- The second step is off, optional, or required; when required, an account without one must set it up before signing in. *(Operator)* — `signin/two_step_sign_in`
- Without its factor key, no second step can be passed, so such accounts cannot sign in. *(Operator)* — `signin/two_step_sign_in`
- A missing or wrong factor key refuses the second step, logs why, and is audited. *(Operator)* — `signin/two_step_sign_in`
- OPENCHIME_MFA sets the second-step policy. *(Operator)* — `signin/two_step_sign_in`
- OPENCHIME_MFA is off, optional (the default) or required. *(Operator)* — `signin/two_step_sign_in`

### Password reset

- A reset link sets a password without the old one. *(Server)* — `signin/password_reset`
- A reset code opens the set-new-password page, which goes on to sign in. *(All clients)* — `signin/password_reset`
- "Set a new password" takes a reset code, ignoring spaces and case; anything else says "that isn't a reset code…". *(Desktop)* — `signin/password_reset`
- The reset page takes a reset link's token and the new password twice, checked against the policy. *(Web)* — not tested: the browser client is not in the nightly yet
- A reset started from the person's own client returns there, signed in with the new password; from a link, it shows done. *(Web)* — not tested: the browser client is not in the nightly yet
- A used or invalid reset link says so; a password the policy refuses shows the form again. *(Web)* — not tested: the browser client is not in the nightly yet
- An unknown, used or expired reset link is refused. *(Web)* — not tested: the browser client is not in the nightly yet
- A new password built on the username is refused, and the link stays usable. *(Web)* — not tested: the browser client is not in the nightly yet
- Using a reset link sets the password, signs out every session, and clears the second step if asked; it is audited. *(Web)* — not tested: the browser client is not in the nightly yet
- The reset page takes the new password twice and can continue into sign-in. *(Web)* — not tested: the browser client is not in the nightly yet

### Sign-in errors

- A failed sign-in closes the connection with "auth failed" and its reason; retrying needs a new connection. *(All clients)* — `signin/sign_in_errors`
- Refusals are plain: account not allowed, use Google or Microsoft, too many attempts, workspace full, or that way unavailable. *(All clients)* — `signin/sign_in_errors`
- Other refusals read "auth failed", or "session expired: please sign in again" on reconnecting. *(All clients)* — `signin/sign_in_errors`
- Frontends can tell refused, cancelled, timed out and returned-without-sign-in apart. *(All clients)* — `signin/sign_in_errors`
- Sign-in errors read "sign in first", "the sign-in was not accepted", "this workspace is full", "this account isn't allowed in this workspace", and "this way of signing in isn't available right now". *(All clients)* — `signin/sign_in_errors`
- An address that signs in with Google or Microsoft is told so; a missing second step must be set up first. *(All clients)* — `signin/sign_in_errors`

### Signing out

- Signing out drops the connection; signing out everywhere drops the person's other connections too. *(All clients)* — `signin/signing_out`
- Reconnect, Sign out, and Sign out everywhere. *(Desktop)* — `signin/signing_out`
- Signing out keeps the workspace in the list, ready to sign in again. *(Desktop)* — `signin/signing_out`
- Sign out closes that workspace, quitting only when it was the last. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Closing your account

- A closed account is signed out everywhere and leaves all groups and channels except DMs; its password, webhooks, push devices, drafts, scheduled messages and AI clients go. *(Server)* — `signin/closing_your_account`
- A person can deactivate their own account; all their connections drop. *(All clients)* — `signin/closing_your_account`
- Closing your account is audited; the last active owner cannot close theirs. *(All clients)* — `signin/closing_your_account`
- Closing your account ends every session; the last owner is told "a workspace needs at least one owner". *(All clients)* — `signin/closing_your_account`
- Deactivating explains: signed out everywhere, messages stay, an admin can restore; a sole owner must hand over first. *(Desktop)* — `signin/closing_your_account`
- "Deactivate your account?" explains the consequences, y/N. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### SCIM provisioning

- With `OPENCHIME_SCIM_TOKEN` set, an identity provider makes, finds, renames, deactivates and brings back accounts over SCIM 2.0 at `/scim/v2/`, with that bearer token; unset, `/scim/` answers 404. *(Operator)* — not asserted: the `netloop` suite (the SCIM endpoint over loopback HTTPS) and the `scim` suite.
- An account a provider makes is bound to its address and becomes the person whose provider first verifies that address at sign-in; an unverified address binds nothing. *(Server)* — not asserted: the `dbwriter` suite.
- SCIM never changes an owner's or an admin's account, and never erases one: deactivating drops its connections and ends its sessions, and every change is audited without the token. *(Server)* — not asserted: the `netloop` suite.

### Account linking

- A new sign-in whose provider verified the same email as exactly one active member becomes that member, and is audited. *(Server)* — `signin/account_linking`
- Email linking never applies when the address belongs to several people or to a removed account. *(Server)* — `signin/account_linking`
- A direct provider never links by email, and a relay sign-in never links to someone a direct provider knows. *(Server)* — `signin/account_linking`
- The same person signing in through the relay and through a direct connection is two accounts: neither is linked to the other. *(Server)* — `signin/account_linking`
- OPENCHIME_AUTH is local, relay, or local,relay. *(Operator)* — `signin/account_linking`

### Email code sign-in

- An emailed code cannot replace a provider the person already uses, unless the workspace allows it; the attempt is audited. *(Server)* — `signin/email_code_sign_in`

### Recovery codes

- Checking a recovery code takes the same time whichever one matched. *(Server)* — not asserted: a property of elapsed time, which a run's held clocks do not measure ([TESTING.md](./TESTING.md) §2.3)
- Using a recovery code is audited. *(Server)* — `signin/recovery_codes`
- Recovery codes avoid look-alike characters, are stored hashed, and new codes replace old ones. *(Server)* — `signin/recovery_codes`
- Recovery codes are accepted in any case, with or without the dash and spaces, and each works once. *(Web)* — not tested: the browser client is not in the nightly yet
- Turning the second step on issues ten recovery codes, shown once as XXXXX-XXXXX; it is audited. *(Web)* — not tested: the browser client is not in the nightly yet
- Recovery codes are shown once, with Download (openchime-recovery-codes.txt) and Copy buttons. *(Web)* — not tested: the browser client is not in the nightly yet

### Saved sign-ins

- Nothing is written to disk: the session, trusted fingerprint, call key, DM keys and workspace list live in the OS credential store. *(All clients)* — `signin/saved_sign_ins`
- Without an OS credential store, nothing is kept: sign in and confirm certificates again each time. *(All clients)* — `signin/saved_sign_ins`
- A saved session signs back in silently at launch; an expired one is not used. *(All clients)* — `signin/saved_sign_ins`
- With Remember me off, nothing is kept except the certificate trust. *(All clients)* — `signin/saved_sign_ins`
- A saved session can only sign in as the account that saved it. *(All clients)* — `signin/saved_sign_ins`
- A failed save to the credential store is reported. *(All clients)* — `signin/saved_sign_ins`
- Saved entries under an older address are moved once to the workspace name, never overwriting. *(All clients)* — `signin/saved_sign_ins`
- Remember me is a checkbox, clickable on its label. *(Desktop)* — `signin/saved_sign_ins`
- The desktop and terminal clients share one credential store per machine. *(Desktop)* — not asserted: the terminal client is not in the nightly yet
- Only the session token is stored; without a secure store nothing is kept and you sign in again. *(Desktop)* — `signin/saved_sign_ins`
- On Linux, tokens go in the Secret Service (GNOME Keyring or KWallet) as "OpenChime session token (<account>)". *(Desktop)* — not asserted: the harness's keyring stands in for the Secret Service ([TESTING.md](./TESTING.md) §2.2c), so no run writes to it
- Without a reachable Secret Service, nothing is stored. *(Desktop)* — `signin/saved_sign_ins`
- On Windows, tokens go in Credential Manager as "openchime:<workspace>", for this machine only. *(Desktop)* — not asserted: Windows only
- In the browser, tokens are kept in the site's local storage, unencrypted, so they survive a reload. *(Web)* — not tested: the browser client is not in the nightly yet

## Workspaces and connecting

### Protocol handshake

- Every frame after the handshake must carry the negotiated protocol version; any other closes the connection with VERSION_MISMATCH. *(Server)* — `workspaces/protocol_handshake`
- A connection whose first frame is not HELLO is rejected and closed. *(Server)* — `workspaces/protocol_handshake`
- A malformed frame closes the connection. *(Server)* — `workspaces/protocol_handshake`
- A malformed HELLO is rejected with "bad HELLO". *(Server)* — `workspaces/protocol_handshake`
- A client with no protocol version in common is rejected with "unsupported protocol version". *(Server)* — `workspaces/protocol_handshake`
- The server's welcome gives the chosen protocol version and the server's time. *(Server)* — `workspaces/protocol_handshake`
- An unknown message after sign-in closes the connection with "message type not valid in this state". *(Server)* — `workspaces/protocol_handshake`

### Slow clients

- A client that stops reading and falls 1 MiB behind is disconnected, and catches up when it reconnects. *(Server)* — `workspaces/slow_clients`

### Web client

- GET /ws upgrades to a WebSocket for the browser client. *(Server)* — `workspaces/web_client`
- The browser client speaks the binary protocol over a WebSocket. *(Server)* — `workspaces/web_client`
- /app/ is served cross-origin isolated, so the client's threads work. *(Server)* — `workspaces/web_client`
- The web client is sent compressed when the browser accepts it; a stale compressed copy is not served and is logged. *(Server)* — `workspaces/web_client`
- The web client revalidates with ETags rather than downloading again. *(Server)* — `workspaces/web_client`
- The web client's sign-in returns only to /app/ on the host it was served from. *(Server)* — `workspaces/web_client`
- The browser client connects by WebSocket at /ws. *(Web)* — not tested: the browser client is not in the nightly yet
- The page shows download progress. *(Web)* — not tested: the browser client is not in the nightly yet
- A load screen shows progress: "Opening the invitation…", "Downloading N of M MB", "Compiling…", "Starting…". *(Web)* — not tested: the browser client is not in the nightly yet
- Load failures show the reason with Try again. *(Web)* — not tested: the browser client is not in the nightly yet
- The page refuses to load unless opened from the workspace's own address. *(Web)* — not tested: the browser client is not in the nightly yet
- The load screen honours reduced motion. *(Web)* — not tested: the browser client is not in the nightly yet
- The page signs in to its own address, or ?ws=, or ?host=&port=. *(Web)* — not tested: the browser client is not in the nightly yet
- ?open=openchime://… is followed once signed in. *(Web)* — not tested: the browser client is not in the nightly yet
- The load screen goes when OpenChime first draws. *(Web)* — not tested: the browser client is not in the nightly yet
- OpenChime fills the browser window. *(Web)* — not tested: the browser client is not in the nightly yet
- The server serves the web client on its TLS port when the client's files are beside it. *(Operator)* — `workspaces/web_client`
- The server serves the web client under /app/, reading it from beside the executable or /usr/share/openchime/web. *(Operator)* — `workspaces/web_client`
- Without the web client, /app/ does not exist and the log says why. *(Operator)* — `workspaces/web_client`

### Workspace information

- After sign-in the client learns the workspace's name, mode, user cap, call size limit, video size limit and email address name. *(All clients)* — `workspaces/workspace_information`
- After sign-in the client receives the workspace settings marked visible to clients, read-only. *(All clients)* — `workspaces/workspace_information`
- After sign-in the app learns the workspace's name, mode, user cap, call size, video size and audience. *(All clients)* — `workspaces/workspace_information`
- Read receipts and AI clients are on unless the workspace turns them off. *(All clients)* — `workspaces/workspace_information`
- OPENCHIME_WORKSPACE_NAME names the workspace for clients; unset, clients derive a name from the host. *(Operator)* — `workspaces/workspace_information`

### Finding a workspace

- A client that connected by an old address or an IP is told the workspace's current address. *(All clients)* — `workspaces/finding_a_workspace`
- The protocol runs over TLS on port 443 by default; an SRV record or .well-known metadata can move it. *(All clients)* — `workspaces/finding_a_workspace`
- A bare workspace name gets the managed suffix: acme becomes acme.workspace.openchime.io. *(All clients)* — `workspaces/finding_a_workspace`
- A name with a dot, a self-hosted domain, is used as typed. *(All clients)* — `workspaces/finding_a_workspace`
- A typed scheme, path or leading spaces are ignored. *(All clients)* — `workspaces/finding_a_workspace`
- host:port, bracketed IPv6 with or without a port, and bare IPv6 are accepted. *(All clients)* — `workspaces/finding_a_workspace`
- localhost and a trailing dot are understood; localhost is never suffixed. *(All clients)* — `workspaces/finding_a_workspace`
- An IP address is used as given, on port 443 unless one is typed, with no lookups. *(All clients)* — `workspaces/finding_a_workspace`
- The same address typed different ways is one saved workspace. *(All clients)* — `workspaces/finding_a_workspace`
- A malformed address is reported as a bad workspace. *(All clients)* — `workspaces/finding_a_workspace`
- A typed port skips the SRV lookup. *(All clients)* — `workspaces/finding_a_workspace`
- Otherwise the server is found by the SRV record _openchime._tcp.<domain>, using the most preferred target. *(All clients)* — `workspaces/finding_a_workspace`
- Without SRV, the domain's own address on 443 is used, or a port from its /.well-known/openchime document. *(All clients)* — `workspaces/finding_a_workspace`
- The .well-known document can publish the server's certificate fingerprint. *(All clients)* — `workspaces/finding_a_workspace`
- "Workspace does not exist" is reported when the name is not in DNS. *(All clients)* — `workspaces/finding_a_workspace`
- A malformed .well-known document is reported separately from a missing one. *(All clients)* — `workspaces/finding_a_workspace`
- The TLS name is the workspace's own domain even when SRV points elsewhere, so a shared front door can route. *(All clients)* — `workspaces/finding_a_workspace`
- No TLS name is sent to IP addresses; their certificate is checked by IP. *(All clients)* — not asserted: a run's daemon is reached only at this machine's loopback, whose certificate is taken without being checked (ARCH-10); a non-loopback address would open the run to the network. The IP name check is asserted by the TLS unit tests
- The sign-in screen hints the managed suffix only beside a bare name or an empty field. *(All clients)* — `workspaces/finding_a_workspace`
- host:port is shown with IPv6 in brackets. *(All clients)* — `workspaces/finding_a_workspace`
- With no host given, the app connects to 127.0.0.1. *(All clients)* — not asserted: the client core's default when it is given no host; the desktop always gives one, its card asking for a workspace first
- The .well-known document is used only over a verified chain; otherwise the app uses 443, never a weaker check. *(All clients)* — `workspaces/finding_a_workspace`
- Finding a workspace has no time limit: the sign-in card says "Connecting to <host>…" until the server answers, refuses or hangs up. *(Desktop)* — `workspaces/silent_server`
- Cancel or Esc while connecting goes back to the address, as typed. *(Desktop)* — `workspaces/silent_server`
- The .well-known document is waited for, never skipped for being slow. *(All clients)* — `workspaces/silent_server`
- Only a 200 counts as a document; a redirect or error page is no document. *(All clients)* — `workspaces/finding_a_workspace`
- The browser client makes no lookups; it uses the address the page came from. *(Web)* — not tested: the browser client is not in the nightly yet

### Server features

- After sign-in the client learns which optional features the server offers: read-aloud, summaries, voice input, calls, recording, encrypted DMs, export, polls. *(All clients)* — `workspaces/server_features`
- The server names what it offers: read-aloud, voice input, calls, summaries, encrypted DMs, polls, export, recording; absent features are hidden. *(All clients)* — `workspaces/server_features`

### Reconnecting

- On reconnecting, a client catches up on up to 256 conversations at once. *(Server)* — `workspaces/reconnecting`
- Catching up replays at most 500 messages per request; the client asks for more as needed. *(Server)* — `workspaces/reconnecting`
- Catching up replays each missed message with its author, attachments, thread counts and replies also sent to the channel. *(All clients)* — `messages/catch_up`
- Catching up also restores pins, reactions, link previews, forwards, polls, to-do lists, and the person's own saved and collapsed marks. *(All clients)* — `messages/catch_up`
- A client with no history gets the newest 60 messages of each channel. *(All clients)* — `workspaces/reconnecting`
- Reloaded history keeps reactions, previews, forwards, actions, polls, lists, calls, replies, pins, saved state and reminders. *(All clients)* — `messages/catch_up`
- Catching up fetches messages after each conversation's last known one. *(All clients)* — `workspaces/reconnecting`
- Reloaded messages carry reply counts, webhook names, pins, saved and collapsed state. *(All clients)* — `messages/catch_up`
- After a drop the app reconnects silently with its session, keeping what is on screen. *(All clients)* — `workspaces/reconnecting`
- Reconnecting waits from half a second up to 4 seconds, resetting after a good connection. *(All clients)* — `workspaces/reconnecting`
- The status reads "Connection lost: reconnecting in Ns..." with a countdown. *(All clients)* — `workspaces/reconnecting`
- Retry now skips the wait. *(All clients)* — `workspaces/reconnecting`
- "could not reach the server" is reported once, separately from a failed sign-in. *(All clients)* — not asserted: the sentence is not shown on the desktop: the connection banner shows its reconnect countdown in its place (to the owner)
- An app that never signed in does not retry. *(All clients)* — `workspaces/reconnecting`
- A first start resumes each channel from the server's read position; a reconnect from the newest message seen. *(All clients)* — `workspaces/reconnecting`
- Each connection asks for channels, people, groups, drafts, scheduled messages and the read-receipt choice. *(All clients)* — `workspaces/reconnecting`
- After reconnecting, an unfinished voice change completes, and open reaction lists and loading summaries are asked for again. *(All clients)* — not asserted: only in part: an open reaction list and a summary being made are asked for again (`messages/catch_up`); only the terminal client changes the read-aloud voice, and it is not in the nightly yet

### Connecting

- One port serves both the app protocol and the web: peers choose by ALPN, oc/1 or http/1.1. *(Server)* — `workspaces/connecting`
- Each server address gets a few seconds, so a dead IPv6 route does not stall. *(All clients)* — `workspaces/connecting`
- Reconnecting resumes the TLS session, skipping a full handshake. *(All clients)* — `workspaces/connecting`
- A malformed frame drops the connection. *(All clients)* — `workspaces/connecting`
- Stopping the app discards unsent commands. *(All clients)* — `workspaces/connecting`
- Every error shows the client's own sentence for its code, or "the workspace refused that". *(All clients)* — `workspaces/connecting`
- Errors are told apart by kind: protocol, sign-in, certificate, unreachable, reconnecting, local, refused, and encrypted DM closed. *(All clients)* — `workspaces/connecting`
- The last error stays until replaced, not overwritten by "disconnected"; a repeated error still alerts. *(All clients)* — `workspaces/connecting`
- A fatal server error drops the connection. *(All clients)* — `workspaces/connecting`
- Protocol errors read "the workspace could not read a request", "that was too large to send", or "the workspace did not expect that request". *(All clients)* — `workspaces/connecting`
- An internal error reads "the workspace had a problem: try again". *(All clients)* — `workspaces/connecting`
- Connecting tries every address of the server, each for at most 3 seconds. *(All clients)* — `workspaces/connecting`
- Connecting by IP requires the certificate to name that address. *(All clients)* — not asserted: a run's daemon is reached only at this machine's loopback, whose certificate is taken without being checked (ARCH-10); a non-loopback address would open the run to the network. The IP name check is asserted by the TLS unit tests
- "Connecting to <host> … (Esc to cancel)" shows until the server answers, refuses or hangs up. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Versions

- Client and server each speak one protocol version, so a mismatch is caught at connection. *(All clients)* — `workspaces/versions`
- An app too old for the workspace is told "this app is too old for the workspace: update it". *(All clients)* — `workspaces/versions`
- An app newer than the workspace is told "the workspace is older than this app". *(All clients)* — `workspaces/versions`
- A version refusal is final; the app does not retry. *(All clients)* — `workspaces/versions`
- A server choosing a version the app did not offer is refused. *(All clients)* — `workspaces/versions`
- A version change mid-connection reconnects, saying "the connection's version changed: reconnecting". *(All clients)* — not asserted: the sentence is not shown on the desktop: the connection banner shows its reconnect countdown in its place (to the owner). The reconnect itself is asserted by `workspaces/versions`
- Clients learn the server's build id; unstamped builds report "dev". *(All clients)* — `workspaces/versions`

### Certificates

- Loopback is recognised as localhost, 127.x and ::1. *(All clients)* — `workspaces/certificates`
- A published fingerprint is 64 hex digits, colons or spaces allowed; anything else counts as none. *(All clients)* — `workspaces/certificates`
- Native apps judge the certificate themselves; the browser client leaves it to the browser, with no pinning. *(All clients)* — `workspaces/certificates`
- A CA-signed chain is accepted; else the workspace's published fingerprint; else one the person trusted; else loopback; anything else is refused. *(All clients)* — `workspaces/certificates`
- Once a CA vouches for a workspace, any fingerprint trusted earlier is forgotten. *(All clients)* — `workspaces/certificates`
- On a first connection, a certificate differing from the published fingerprint is refused with an explanation. *(All clients)* — `workspaces/certificates`
- A certificate nobody vouches for is shown to the person, with its SHA-256 fingerprint, to judge. *(All clients)* — `workspaces/certificates`
- A changed certificate warns "someone may be in the way; check its fingerprint". *(All clients)* — `workspaces/certificates`
- A new untrusted certificate says to check its fingerprint with the workspace's administrator. *(All clients)* — `workspaces/certificates`
- Trusting a certificate saves it for the workspace and reconnects at once. *(All clients)* — `workspaces/certificates`
- Trusting text that is not a 64-digit fingerprint is refused. *(All clients)* — not asserted: the desktop takes the fingerprint it trusts from the certificate it was shown; nothing a person types becomes one
- After declining, Retry asks again; the app never retries on its own while a decision is pending. *(All clients)* — `workspaces/certificates`
- Loopback servers are trusted without a prompt. *(All clients)* — `workspaces/certificates`
- A trusted fingerprint is kept even with Remember me off. *(All clients)* — `workspaces/certificates`
- A certificate mismatch is its own error. *(All clients)* — `workspaces/certificates`
- A trusted certificate is remembered by fingerprint and can be cleared. *(All clients)* — `workspaces/certificates`
- The first connection is checked against the fingerprint the workspace publishes. *(All clients)* — `workspaces/finding_a_workspace`
- Clients pin the server's certificate fingerprint; a change is reported as "certificate changed", not unreachable. *(All clients)* — `workspaces/certificates`
- Clients also trust the system's roots, so an organisation's own CA works. *(All clients)* — `workspaces/certificates`
- A certificate to judge opens a trust prompt. *(Desktop)* — `workspaces/certificates`
- The certificate dialog has "Trust and connect", "Copy fingerprint", "View certificate" and "Don't connect" (default). *(Desktop)* — `workspaces/certificates`
- The certificate viewer shows "Server certificate" without Install Certificate. *(Desktop)* — not asserted: Windows only: the viewer is Windows' own; on Linux the button is not offered
- An untrusted or changed certificate asks first, more strongly when changed. *(Desktop)* — `workspaces/certificates`
- It shows the SHA-256 fingerprint: "OpenChime will remember this server if you trust it." *(Desktop)* — `workspaces/certificates`
- Copy fingerprint ("Fingerprint copied"), View certificate, or Trust to continue. *(Desktop)* — `workspaces/certificates`
- "Can't verify this server's identity" or "This server's identity has changed", with the safe answer as default, never over another dialog. *(Desktop)* — `workspaces/certificates`
- An untrusted certificate shows its fingerprint and asks "Trust and connect? [y/N]"; changed certificates warn in red. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A certificate change mid-session asks again; declined stays refused until Ctrl+R. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Connection status

- The app shows whether it is connected, signed in or disconnected. *(All clients)* — `workspaces/connection_status`
- The connection banner's Retry reconnects at once. *(Desktop)* — `workspaces/connection_status`
- The header's connection dot retries the connection. *(Desktop)* — `workspaces/connection_status`
- A banner under the header shows errors, warnings or info, with an action like Retry. *(Desktop)* — `workspaces/connection_status`
- The connection dot is green when live, a hollow ring while reconnecting. *(Desktop)* — `workspaces/connection_status`
- The connection dot can be clicked when disconnected. *(Desktop)* — `workspaces/connection_status`
- While not signed in, a banner reads "Connecting…", "Signing in…", "Connection lost: reconnecting in Ns…" or "Reconnecting…", with "Retry now". *(Desktop)* — `workspaces/connection_status`
- Banners show the most severe ongoing state, spoken when it changes. *(Desktop)* — `workspaces/connection_status`
- While reconnecting: "(Ctrl+R to retry now)". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Switching workspaces

- The switcher lists workspaces known on this machine, most recently used first, with address and username. *(All clients)* — `workspaces/switching_workspaces`
- The list can be read without signing in. *(All clients)* — not asserted: the desktop shows its remembered workspaces only from a signed-in workspace's switcher; the card offers the last one alone (to the owner)
- Signing in again never blanks the saved address or username. *(All clients)* — `workspaces/switching_workspaces`
- Forgetting a workspace deletes its session, trust and entry together. *(All clients)* — `workspaces/switching_workspaces`
- An email link opens the right workspace without naming a server; with two matches, the one used last. *(All clients)* — `workspaces/switching_workspaces`
- Switching to a connected workspace is instant; the one left keeps running. *(All clients)* — `workspaces/switching_workspaces`
- Up to 8 workspaces stay connected, each keeping its place. *(All clients)* — `workspaces/switching_workspaces`
- The workspace manager's rows have actions. *(Desktop)* — `workspaces/switching_workspaces`
- Every signed-in workspace runs in the background, gathering unread and notifications. *(Desktop)* — `workspaces/switching_workspaces`
- Signing out of one workspace moves you to another, saying "Signed out of <ws>." *(Desktop)* — `workspaces/switching_workspaces`
- Remove forgets a workspace; a plain sign-out keeps it in the switcher. *(Desktop)* — `workspaces/switching_workspaces`
- With no arguments, the last workspace reconnects silently, and other remembered ones connect too. *(Desktop)* — `workspaces/saved_workspaces`
- The workspace menu switches workspaces, signing in if needed. *(Desktop)* — `workspaces/switching_workspaces`
- A link for another known workspace switches to it; unknown: "This link is for a workspace you're not signed into". *(Desktop)* — `workspaces/switching_workspaces`
- An address that does not resolve says "'<ws>' not found: does not resolve in DNS". *(Desktop)* — `workspaces/finding_a_workspace`
- The workspace tile shows its initial and a badge of unread elsewhere, up to 99 or a dot. *(Desktop)* — `workspaces/switching_workspaces`
- The switcher shows ✓, unread, Ctrl+N, "(connected)" or "(signed out)", with Add a workspace and Manage workspaces. *(Desktop)* — `workspaces/switching_workspaces`
- Switching saves and restores drafts and is announced. *(Desktop)* — `workspaces/switching_workspaces`
- Every signed-in workspace keeps receiving and counting unread; each keeps its channel, scroll and draft; up to 8. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The switcher shows each workspace's unread. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The switcher lists open then remembered workspaces with state, user and unread, and "+ Sign in to a new workspace"; d forgets one. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Workspace moves

- When a workspace moves, the app refiles it under the new address and says "This workspace has moved to <address>; it is used from now on." *(All clients)* — `workspaces/workspace_moves`
- A move to the same or an unusable address does nothing. *(All clients)* — `workspaces/workspace_moves`

### Workspace menu

- The workspace header opens the workspace menu. *(Desktop)* — `workspaces/workspace_menu`
- The workspace menu shows the name, address and mode. *(Desktop)* — `workspaces/workspace_menu`
- The workspace name falls back to the host, then "OpenChime"; the mode line shows the user limit. *(Desktop)* — `workspaces/workspace_menu`
- The workspace menu has invites, Notifications, Mark all as read, shortcuts, About, What's new, Storage, Audit log, Groups, Reconnect now and Sign out everywhere. *(Desktop)* — `workspaces/workspace_menu`

### Saved workspaces

- At start the last workspace opens and the others connect in the background. *(All clients)* — `workspaces/saved_workspaces`
- "Remove all remembered workspaces" deletes saved sign-ins and signs you out. *(Desktop)* — `workspaces/saved_workspaces`
- Add a workspace signs in alongside; Manage workspaces filters as you type. *(Desktop)* — `workspaces/saved_workspaces`
- "Remove unused workspaces" asks Continue. *(Desktop)* — `workspaces/saved_workspaces`
- The Workspaces manager explains Sign out keeps and Remove deletes, with Remove all, Remove unused… and Remove unreachable. *(Desktop)* — `workspaces/saved_workspaces`
- Saved workspaces live in the system credential store. *(Desktop)* — `workspaces/saved_workspaces`
- Removing a workspace signs out of it if open and deletes its saved sign-in. *(Desktop)* — `workspaces/saved_workspaces`
- Remove unused takes a "Not used since" date and counts "N of the M remembered workspaces were last used before that day." *(Desktop)* — `workspaces/saved_workspaces`
- Remove unused errors: "Enter a day first.", "That day has not happened yet.", "No remembered workspace was last used before that day." *(Desktop)* — `workspaces/saved_workspaces`
- Remove unreachable checks every workspace not connected, with no time limit: each is "checking…" until it answers or is "not reachable". *(Desktop)* — `workspaces/saved_workspaces`
- One not reachable is picked as it is found; any may be picked, one still checking included, and Remove N removes those picked. *(Desktop)* — `workspaces/saved_workspaces`
- When all of them answer: "Every remembered workspace answered." *(Desktop)* — `workspaces/saved_workspaces`
- Bulk removal asks "Remove N workspaces?", naming each and warning if you are signed in. *(Desktop)* — `workspaces/saved_workspaces`
- Adding a workspace keeps the current one connected behind the card. *(Desktop)* — `workspaces/saved_workspaces`
- Manage workspaces lists signed-in first, then recent, with a filter by name or address. *(Desktop)* — `workspaces/saved_workspaces`
- Rows show name, state, address and account, with Switch to, Sign out, Sign in and Remove. *(Desktop)* — `workspaces/saved_workspaces`
- Remove asks "Remove workspace?" *(Desktop)* — `workspaces/saved_workspaces`
- The dialog works from the keyboard; typing goes to the filter; Delete removes a row. *(Desktop)* — `workspaces/saved_workspaces`
- Empty: "No workspaces remembered on this device." or "No remembered workspace matches the filter." *(Desktop)* — `workspaces/saved_workspaces`
- Remembered workspaces are the stored credentials; no separate file. *(Desktop)* — `workspaces/saved_workspaces`
- Workspaces are remembered only with Remember me, and reconnect silently with a stored session. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Terminal client

- openchime-tui [<workspace>] opens a sign-in box if omitted; openchime-tui <host> <port> connects directly. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- --version prints "openchime-tui <build> (protocol N)"; --help prints usage. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Exit codes: 2 invalid workspace, 3 not found, 1 no terminal ("failed to init terminal (need a tty)"). *(Terminal)* — not tested: the terminal client is not in the nightly yet

## Channels

### Members

- A person is in a channel if added directly or through one of its groups. *(Server)* — `channels/members`
- A member keeps their original join date while their membership continues. *(Server)* — `channels/members`
- When someone joins, every connected person sees them at once. *(All clients)* — `channels/members_app`
- The directory shows each person's role, email, name, picture, title, time zone, status, pronouns, voice and out-of-office. *(All clients)* — `channels/members`
- A channel's member list shows each member's role and join date, then those in only through a group. *(All clients)* — `channels/members`
- People in a channel only through a group cannot leave or be removed directly. *(All clients)* — `channels/members`
- A new member appears in everyone's member list. *(All clients)* — `channels/members_app`
- The member list shows everyone except web visitors. *(All clients)* — not asserted: nothing in this build makes a web visitor: the kind is in the schema alone (users.kind 'visitor'), and no path creates one
- A phone number is shown on the profile, to everyone in the workspace, not in the member list. *(All clients)* — `people/profiles`, `people/directory_app`
- Anyone signed in can list the workspace's people. *(All clients)* — `channels/members`
- Anyone who can read a channel can see its members in join order; removed members show only in DMs. *(All clients)* — `channels/members`
- Member lists show up to 500, with role and join date; agents can be added and removed too. *(All clients)* — `channels/member_cap`
- A removed person shows as "<name> (deactivated)". *(All clients)* — `channels/member_profiles`
- The header's member count and members button open or close the members pane. *(Desktop)* — `channels/members_app`
- The members pane adds people, adds a group, and removes a group after asking. *(Desktop)* — `channels/members_app`
- Clicking a member opens their profile. *(Desktop)* — `channels/members_app`
- "Members pane" On (default) shows it when opening a channel. *(Desktop)* — `channels/members_app`
- The member list refreshes when its groups change. *(Desktop)* — `channels/members_app`
- Narrow windows say "Widen the window to show the channel's members." *(Desktop)* — `channels/members_app`
- Members lists the channel's own members, groups first with Remove, then people, then agents. *(Desktop)* — `channels/members_app`
- Rows show presence, a crown for owners, a shield for admins, and status. *(Desktop)* — `channels/members_app`
- The members pane gives way below 380 wide and never shows alone. *(Desktop)* — `channels/members_app`
- Members list people, then agents; removed agents are left out. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The roster shows presence ● ◐ ○, owner, admin, deactivated and out of office, with the last invitation. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Members keys: ↑↓, n new DM, Enter opens the menu. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Creating channels

- A person can create a public or private channel with a name. *(All clients)* — `channels/creating_channels`
- The creator joins a new channel and becomes its first manager. *(All clients)* — `channels/creating_channels`
- A new channel's name must be non-empty, within the length limit, and not taken ignoring case. *(All clients)* — `channels/creating_channels`
- Channel names are up to 64 bytes; an empty name does nothing. *(All clients)* — `channels/creating_channels`, `channels/creating_channels_app`
- A taken name says "a channel of that name already exists"; an invalid one "that is not a valid channel name". *(All clients)* — `channels/creating_channels_app`
- Create a channel asks a lower-case name with no spaces, Public or Private, and an optional topic and description. *(Desktop)* — `channels/creating_channels_app`
- Create a channel offers "Start from a template": Blank, Project, Help requests, Team, Announcements, Bug triage or Onboarding; choosing one fills the topic and description, which stay editable. *(Desktop)* — `channels/channel_templates_app`
- A channel made from a template starts with its message pinned, its bookmarks, and, for Announcements, posting limited to its managers and admins. *(Desktop)* — `channels/channel_templates_app`
- A channel just made opens with Add people showing, with Skip; text typed in a dialog never reaches what is behind it. *(Desktop)* — `channels/creating_channels_app`
- A channel's bookmarks sit beside its tabs; its managers, admins and owners add, edit, move and remove them, and everyone in it sees each change. *(Desktop)* — `channels/bookmarks_app`
- A bookmark opens a web address after saying where it goes, and a permalink in the app. *(Desktop)* — `channels/bookmarks_app`
- A bookmark to a message or file can be shown as a tab after the channel's own, up to five; a web address cannot, and stays a bookmark; those who may change bookmarks move the tabs and turn one back into a bookmark. *(Desktop)* — `channels/link_tabs_app`
- A tab with a message's link shows the message in place, with its files and replies; one you cannot see says "You don't have access to this message.", and one in another workspace says so, with Open. *(Desktop)* — `channels/link_tabs_app`
- The Files & links and Pins tabs can be hidden for a channel, and shown again, from the tabs' menu. *(Desktop)* — `channels/link_tabs_app`
- A channel can let only its managers and admins post; anyone else sees "Only this channel's managers and admins can post here." in place of the composer, and nothing is sent. *(Desktop)* — `channels/post_policy_app`
- The About tab says who can post, with a button for its managers, admins and owners to change it. *(Desktop)* — `channels/post_policy_app`
- Create and Rename suggest the workspace's name prefixes, each explained; choosing one starts the name with it. *(Desktop)* — `channels/creating_channels_app`, `channels/about_actions`
- "Open in split" on a conversation's menu, or Alt+click on its row, opens it in a second pane beside the one open now, with its own header, transcript and message box. *(Desktop)* — `channels/split_view_app`
- What is sent from the split pane goes to its conversation; the main pane's is unchanged. *(Desktop)* — `channels/split_view_app`
- Close on the split pane's header closes it. *(Desktop)* — `channels/split_view_app`
- The split pane is 40% of the column, resizable between 30% and 60%; F6 moves between the two message boxes; a window under 1,100 points wide has no split; opening a thread closes it. *(Desktop)* — not asserted: a drag, a key between boxes and a narrower window each need their own flow; the layout is the same code as what is asserted
- A new public channel is announced "@who created #name." in the channel OPENCHIME_NOTICE_CHANNEL_CREATED names. *(Operator)* — `channels/creating_channels`

### Channel list

- A person can list channels. *(All clients)* — `channels/channel_list`
- Each channel in the list shows its last activity, unread count, topic, and a preview of the last message with its author. *(All clients)* — `channels/channel_list`
- The list holds every public channel, marked joined or not, plus the private channels and DMs you belong to. *(All clients)* — `channels/channel_list`
- Each channel carries its newest message time and unread count, for sorting and badges. *(All clients)* — `channels/channel_list`
- An action's preview is its action text; deleted messages and replies are never the preview. *(All clients)* — `channels/channel_list`
- The list carries group-message participants and each channel's groups. *(All clients)* — `channels/channel_list`
- Each channel's preview is up to 120 bytes, with author and action flag. *(All clients)* — `channels/channel_list`
- Loading older history never rewinds the sidebar preview. *(All clients)* — `channels/preview_holds`

### Joining and leaving

- Joining, leaving, inviting and removing work on named channels only. *(Server)* — `channels/joining_and_leaving`
- A person can join or leave a channel. *(All clients)* — `channels/joining_and_leaving`
- Anyone can join a public channel; a private one needs an invitation; visitors cannot join channels. *(All clients)* — `channels/joining_and_leaving`
- Leaving a channel twice is harmless. *(All clients)* — `channels/joining_and_leaving`
- Leaving a channel you are in only through a group is refused, and the client can offer muting instead. *(All clients)* — `channels/joining_and_leaving`
- An unjoined channel's menu offers Join channel. *(Desktop)* — `channels/leaving_and_removing_app`
- In through a group, Leave becomes "IN THROUGH @group: MUTE INSTEAD". *(Desktop)* — `channels/leaving_and_removing_app`
- Join a channel from its menu. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- When joined channels have not been visited for 30 days, a prompt offers to tidy them up, at most once a session. *(Desktop)* — `channels/tidy_app`
- Tidy up lists them with their last visit, all ticked, and leaves or mutes the ticked ones. *(Desktop)* — `channels/tidy_app`
- Later hides the prompt for 30 days, on every device. *(Desktop)* — `channels/tidy_app`
- The daemon keeps when each member last opened each channel, at most once an hour. *(Server)* — exception: no flow yet; `dbwriter` `test_channel_visits`
- Tidy up channels in the action menu lists them: leave or mute all, or leave one. *(Terminal)* — not tested: the terminal client is not in the nightly yet; its list is `client_core` `test_tidy_candidates`

### Channel managers

- Leaving a channel removes manager status, and rejoining does not restore it. *(Server)* — `channels/channel_managers`
- A channel's managers can be added and removed. *(All clients)* — `channels/channel_managers`
- Channel managers, admins and owners can make or remove managers. *(All clients)* — `channels/channel_managers`
- Only a channel member can be made manager; DMs have no managers. *(All clients)* — `channels/channel_managers`
- A channel can have only so many managers. *(All clients)* — `channels/channel_managers`
- Making someone a manager twice, or removing a non-manager, changes nothing. *(All clients)* — `channels/channel_managers`
- Manager changes are audited and every member is told. *(All clients)* — `channels/channel_managers`
- A channel shows its creator and managers; managers can rename, archive and unarchive. *(All clients)* — `channels/channel_managers`

### Channel settings

- A channel can be renamed, given a topic, or archived. *(All clients)* — `channels/channel_settings`
- Changes to a channel reach every member. *(All clients)* — `channels/channel_settings`
- With channel-change notices on, changes are announced in the channel as "@who <did what>". *(All clients)* — `channels/channel_settings`
- Only members can change a channel. *(All clients)* — `channels/channel_settings`
- Every channel change reaches all members, so their sidebars update. *(All clients)* — `channels/channel_settings`
- OPENCHIME_NOTICE_CHANNEL_CHANGES (off by default) announces name, description, visibility and archive changes, naming who. *(Operator)* — `channels/channel_settings`

### Groups in channels

- Adding a group makes its members channel members; removing it takes out those not added directly. *(Server)* — `channels/groups_in_channels`
- Adding or removing a channel's group is audited. *(Server)* — `channels/groups_in_channels`
- A group can be added to or removed from a channel. *(All clients)* — `channels/groups_in_channels`
- A channel's groups are shown wherever the channel is. *(All clients)* — `channels/groups_in_channels`
- People who gain a channel through a group get it as if invited; people who lose it see it as leaving. *(All clients)* — `channels/groups_in_channels`
- Any channel member can add a group to the channel. *(All clients)* — `channels/groups_in_channels`
- Adding a group fails distinctly for an unknown channel, a non-member, or an unknown group. *(All clients)* — `channels/groups_in_channels`
- A channel can have only so many groups. *(All clients)* — `channels/groups_in_channels`
- People added through a group are told in their Workspace DM: "@who added you to #channel, through the group @handle." *(All clients)* — `channels/groups_in_channels`
- Everyone whose membership changed is told. *(All clients)* — `channels/groups_in_channels`
- Groups can be added to and taken off a channel; "This channel already has every group." *(Desktop)* — `channels/groups_in_channels_app`
- Taking a group off asks "Take @group off #channel?" *(Desktop)* — `channels/groups_in_channels_app`
- "<name> is in this channel through @group. Take them out of the group, or the group off the channel." *(Desktop)* — `channels/leaving_and_removing_app`

### Channel description

- A description is never returned longer than the maximum. *(Server)* — `channels/channel_description`
- A person can read a channel's description. *(All clients)* — `channels/channel_description`
- A changed description reaches every connected member. *(All clients)* — `channels/channel_description`
- Anyone can read a public channel's description; only members a private one's. *(All clients)* — `channels/channel_description`
- Any member can set or clear the description; one too long is refused; it is audited. *(All clients)* — `channels/channel_description`
- A description change is announced and reaches every member. *(All clients)* — `channels/channel_description`
- Descriptions are up to 1000 bytes, fetched when needed. *(All clients)* — `channels/channel_description`
- About, Description is multi-line: Enter for a new line, Ctrl+Enter saves. *(Desktop)* — `channels/about_actions`
- About shows the description or "No description yet." with "Edit description" or "Add a description". *(Desktop)* — `channels/channel_details`

### Channel details

- A channel shows its name, kind, visibility, topic, creation time, creator, managers, and whether it is archived or encrypted. *(All clients)* — `channels/channel_details`
- A channel also shows its groups and whether you are a member. *(All clients)* — `channels/channel_details`
- About shows # for public, a lock for private, @ for DMs, and "Archived · read-only". *(Desktop)* — `channels/channel_details`
- About shows the member count and "Created <date>". *(Desktop)* — `channels/channel_details`
- Admins get Rename channel, Make private or public, Archive or Unarchive, and Webhooks. *(Desktop)* — `channels/channel_details`
- The About pane scrolls. *(Desktop)* — `channels/about_scrolls`

### Adding people

- A person added to a channel, or a new DM's peer, sees the conversation at once. *(All clients)* — `channels/adding_people`
- A person can be added to or removed from a channel. *(All clients)* — `channels/adding_people`
- Any member can add anyone to a channel, which is how private channels are reached. *(All clients)* — `channels/adding_people`
- Adding unknown or removed people or visitors is refused without saying why. *(All clients)* — `channels/adding_people`
- Only an owner or admin in the channel can add an agent; it is audited. *(All clients)* — `channels/adding_people`
- An added person is told "@who added you to #channel." and sees it at once. *(All clients)* — `channels/adding_people`
- "Add people" opens the members pane with the people picker. *(Desktop)* — `channels/adding_people_app`
- The channel picker offers only people not yet in it; agents only to admins, labelled "Agent". *(Desktop)* — `channels/adding_people_app`
- The members pane's Add invites everyone chosen, or says "Choose who to add first." *(Desktop)* — `channels/adding_people_app`
- Add person and Add a group open pickers in the pane. *(Desktop)* — `channels/adding_people_app`

### Channel errors

- Refusals say why: name taken, name not valid, no such channel, not a member, no permission, kept in by a group, no such group, too many groups. *(All clients)* — `channels/channel_errors`
- A missing channel says "that channel no longer exists"; one you left says "you are not in that channel". *(All clients)* — `channels/channel_errors`

### Default channels

- Everyone who signs in is a member of #general. *(Server)* — `channels/default_channels`
- OPENCHIME_DEFAULT_CHANNELS names public channels every new member joins, however their account was made. *(Operator)* — `channels/default_channels`
- A default channel that does not exist is logged once at start and skipped. *(Operator)* — `channels/default_channels`
- Default channels are joined beside #general, and clients are told them. *(Operator)* — `channels/default_channels`

### Channel access

- Anyone in the workspace can read a public channel; only members can read a private one. *(Server)* — `channels/channel_access`
- A private channel you are not in is answered as "no such channel". *(All clients)* — `channels/channel_access`

### Channel topic

- Any member can set or clear the topic; one too long is refused; it is audited. *(All clients)* — `channels/channel_topic`
- Topics are up to 250 bytes. *(All clients)* — `channels/channel_topic`
- About, Set topic says "Leave empty to clear it". *(Desktop)* — `channels/about_actions`
- About shows the topic or "No topic set." with "Set topic". *(Desktop)* — `channels/channel_details`

### Channel properties

- Clicking a channel's name in its header opens Channel properties: the star, notifications and Start a call, then About, Members, Integrations and Settings, and the channel's id to copy. *(Desktop)* — `channels/properties_app`
- About shows the topic, description, who created the channel and who manages it; Settings its visibility, archive and who may post. Each change is offered only to whoever may make it. *(Desktop)* — `channels/properties_app`
- Left and Right move between its tabs, Tab between its controls, Enter presses one; the Members tab searches the roster. *(Desktop)* — `channels/properties_app`

### Renaming

- Only an owner, admin or channel manager can rename a channel. *(All clients)* — `channels/renaming`
- A channel name must be non-empty, within the length limit, and unique ignoring case. *(All clients)* — `channels/renaming`
- Renaming keeps membership, history and read positions; it is audited and announced "renamed this channel to #name." *(All clients)* — `channels/renaming`
- About, Rename asks for lowercase without spaces; the channel stays the same. *(Desktop)* — `channels/about_actions`

### Channel visibility

- Only owners and admins can make a channel private or public. *(All clients)* — `channels/channel_visibility`
- Making a channel private leaves only members able to read it; public lets everyone read it; history is unchanged. *(All clients)* — `channels/channel_visibility`
- Making a channel public or private is audited and announced. *(All clients)* — `channels/channel_visibility`
- Making a channel public exposes its whole history, and is audited separately. *(All clients)* — `channels/channel_visibility`
- Making private or public asks first; making public warns that all past history becomes readable. *(Desktop)* — `channels/about_actions`
- Making public shows the whole history for good; making private keeps it for members. *(Desktop)* — `channels/about_actions`

### Archiving

- An owner, admin or channel manager can archive or unarchive a channel; it is audited, announced, and sent to webhooks. *(All clients)* — `channels/archiving`
- Archived channels are hidden from the list unless you are a member; nothing is deleted. *(All clients)* — `channels/archiving`
- Archived channels are read-only. *(All clients)* — `channels/archiving`
- Posting in an archived channel is refused. *(All clients)* — `channels/archiving`
- Archive asks first, saying the channel "becomes read-only…"; Unarchive acts at once. *(Desktop)* — `channels/about_actions`
- Sending in an archived channel says "This channel is archived, so it is read-only." *(Desktop)* — `channels/about_actions`
- Archiving makes a channel read-only and hidden from non-members, still searchable and undoable. *(Desktop)* — `channels/about_actions`
- A channel's About names who created it. *(Desktop)* — `channels/about_actions`

### Removing members

- Any member can remove another; it is audited as moderation and the removed person is told. *(All clients)* — `channels/removing_members`
- Only an owner or admin can remove an agent from a channel; it is audited. *(All clients)* — `channels/removing_members`
- Removing someone in only through a group is refused with the reason. *(Desktop)* — `channels/leaving_and_removing_app`
- "Remove from channel", or "IN THROUGH @group — CAN'T BE REMOVED ALONE". *(Desktop)* — `channels/leaving_and_removing_app`
- "via @group" members cannot be removed alone; you cannot remove yourself. *(Desktop)* — `channels/leaving_and_removing_app`

### Browsing channels

- Clicking an unjoined channel in the directory joins it; a joined one opens it. *(Desktop)* — `channels/browsing_channels`
- "Browse channels" opens the directory's Channels tab, listing every public channel and the private ones you are in. *(Desktop)* — `channels/browsing_channels`
- The Channels tab lists each channel with its member count, topic and Join or Open. *(Desktop)* — `channels/browsing_channels`
- The directory has tabs People, Channels and Groups, sharing the search; the rail's People opens People, and "Browse channels" opens Channels. *(Desktop)* — `channels/directory_app`
- Channels filter to public, or the private ones you are in, to member or not, to archived or not, and sort by name, latest activity or members. *(Desktop)* — `channels/directory_app`
- People filter by role, account state (for owners and admins), title and time zone, and sort by name or recently active; groups sort by name or size. *(Desktop)* — `channels/directory_app`

### Conversation tabs

- Conversation tabs (Messages, Pins, Files, About) refresh when chosen. *(Desktop)* — `channels/conversation_tabs`
- Tabs: Messages, Files & links, Pins, About, those that apply, underlined when chosen. *(Desktop)* — `channels/conversation_tabs`
- Tabs shrink to icons when labels do not fit, keeping the selected label. *(Desktop)* — `channels/conversation_tabs`
- DMs have no About; encrypted DMs no Files or Pins. *(Desktop)* — `channels/conversation_tabs`

### Channel links

- #channel references open the channel. *(Desktop)* — `channels/channel_links`

### Conversation header

- The title shows the channel, a lock for encrypted DMs, and "· archived". *(Desktop)* — `channels/conversation_header`
- The second line shows the topic, or a DM partner's out-of-office message. *(Desktop)* — `channels/conversation_header`
- The title always keeps room beside the controls. *(Desktop)* — `channels/conversation_header`
- The member-count chip lights when the members pane is open; Add people is shown where people can be added. *(Desktop)* — `channels/conversation_header`
- Labels: "# name", a lock for private, "@ person", names with a group mark. *(Desktop)* — `channels/conversation_header`

## Direct and group messages, encrypted DMs

### Encrypted DMs

- Opening encrypted DMs is limited to 30 per 10 seconds. *(Server)* — `direct/pdm_limits`
- Messages in a live encrypted DM go to its two devices only. *(Server)* — `direct/pdm_routing`
- A server holds at most 256 encrypted DMs at once, 16 per person. *(Server)* — `direct/pdm_capacity`
- Handshake messages for a side that is away wait, up to 64 for at most 24 hours. *(Server)* — `direct/pdm_away`
- A side whose connection drops keeps its place; reconnecting with the same session returns to the conversation and what waited. *(Server)* — `direct/pdm_away`
- An ended encrypted DM is closed and removed a day later. *(Server)* — `direct/pdm_kept`
- If too many messages wait for an absent side, the DM ends. *(Server)* — `direct/pdm_away`
- An invitation not accepted within 24 hours expires; a side away for 24 hours ends the DM. *(Server)* — `direct/pdm_away`
- An encrypted DM can be opened only with someone else who is signed in now. *(Server)* — `direct/pdm_limits`
- A handshake from a device that is not part of the DM is refused. *(Server)* — `direct/pdm_routing`
- Encrypted messages count against the send limit and demo limits. *(Server)* — `direct/pdm_limits`
- Encrypted DMs open when the server stopped are closed at start and removed a day later. *(Server)* — `direct/pdm_kept`
- A closed encrypted DM is removed entirely a day later. *(Server)* — `direct/pdm_kept`
- Encrypted messages are never read by the server: no previews, mentions, actions, transcripts or forwards. *(Server)* — `direct/pdm_routing`
- Nothing in an encrypted DM notifies through mentions or broadcasts. *(Server)* — `direct/pdm_routing`
- Encrypted DMs use a Noise XX handshake bound to both people; the server relays what it cannot read. *(Server)* — `direct/pdm_routing`
- Encrypted DMs and open invitations to them are restored at sign-in. *(All clients)* — `direct/pdm_invitations`
- Writing to an encrypted DM from another device is refused with "this encrypted conversation is on another device". *(All clients)* — `direct/pdm_routing`
- Ending before the peer accepts withdraws the invitation from all their devices, and the opener is told why. *(All clients)* — `direct/pdm_invitations`
- Ending after acceptance tells the other side. *(All clients)* — `direct/pdm_routing`
- Open invitations are shown again at sign-in. *(All clients)* — `direct/pdm_invitations`
- Opening an encrypted DM invites every device of the peer. *(All clients)* — `direct/pdm_routing`
- If opening fails, the opener is told it was refused. *(All clients)* — `direct/pdm_limits`
- Opening is limited; extra attempts get "private DM rate exceeded". *(All clients)* — `direct/pdm_limits`
- The first of the peer's devices to answer takes the conversation; their other devices are told it was taken. *(All clients)* — `direct/pdm_routing`
- The other side learns why an encrypted DM ended: closed, lost, or declined. *(All clients)* — `direct/pdm_invitations`
- Voice input is not offered in an encrypted conversation. *(All clients)* — `direct/encrypted_devices`
- Encrypted DMs show no preview in the channel list. *(All clients)* — `direct/encrypted_app`
- Each encrypted DM is a new conversation, separate from the pair's ordinary DM. *(All clients)* — `direct/pdm_routing`
- An encrypted DM cannot be opened with yourself, a removed or unknown person, a non-person, or someone who blocks you or takes no new DMs. *(All clients)* — `direct/encrypted_rules`
- A closed encrypted DM's messages cannot be edited, deleted or reacted to. *(All clients)* — `direct/pdm_routing`
- Encrypted DMs carry text only: no files, forwards or polls, and no AI client posts. *(All clients)* — `direct/encrypted_rules`
- A person can open an encrypted DM where the server offers it. *(All clients)* — `direct/encrypted_app`
- The other person's devices are invited, and accept or decline; a repeated invitation shows once. *(All clients)* — `direct/encrypted_app`
- A device holding 16 encrypted DMs declines new ones. *(All clients)* — not asserted: the daemon refuses a person's 17th first (16 per person, asserted by `direct/pdm_capacity`), so no device is ever offered one; the client's own cap is held by the fast suite (the `client_core` suite)
- The app shows invited, opening, open with its safety words, key changed, or ended with the reason. *(All clients)* — `direct/encrypted_app`
- Both devices show the same seven safety words, from the EFF large wordlist. *(All clients)* — `direct/encrypted_app`
- If the other device's key changed, nothing is sent until you trust it. *(All clients)* — `direct/encrypted_devices`
- Up to 16 peers' key fingerprints are remembered per workspace. *(All clients)* — not asserted: a 17th peer needs 17 people each to finish a handshake with one device: the fast suite holds the cap (the `client_core` suite), and `direct/encrypted_devices` asserts a remembered key at work (a changed one stops the send)
- An encrypted message's text is at most 16384 bytes. *(All clients)* — not asserted: the message box holds 4,000 characters, about 12 KB of text, so only a message of large tables passes the cap; the seal's cap is held by the fast suite (the `client_core` suite, test_pdm_tick), and the box says so, keeping the words, when one does
- Messages, replies and edits are encrypted before leaving the device. *(All clients)* — `direct/encrypted_app`
- Writing where the conversation is not open on this device says "This encrypted conversation is not open on this device." *(All clients)* — not asserted: said by the network thread when a seal fails behind an open session, which the composer's own checks (asserted by `direct/encrypted_devices`: "not on this device", "trust the new key first", "has ended", "Waiting for the other device") leave no way to reach
- Drafts, scheduled messages and polls are never sent in encrypted DMs; forwarding out drops the source. *(All clients)* — `direct/encrypted_rules`
- Your own messages and those already read show in clear, from memory. *(All clients)* — `direct/encrypted_rules`
- Unreadable messages show "Encrypted message: only the device that took part in this conversation can read it." *(All clients)* — not asserted: a device that did not take part never shows the conversation (asserted by `direct/encrypted_devices`), and one that did reads what it holds; the words are shown only to a device holding the channel without the session, which nothing in a run makes
- Encrypted DMs held by another of your devices are hidden here. *(All clients)* — `direct/encrypted_devices`
- A session ends after 10,000 messages or 24 hours. *(All clients)* — `direct/encrypted_rules`
- Closing tells the other side; quitting closes every encrypted DM. *(All clients)* — `direct/encrypted_app`
- A failed handshake ends the session as "lost" on both sides. *(All clients)* — `direct/pdm_invitations`
- Forgetting an ended encrypted DM wipes its text; keys and texts are wiped on exit; only fingerprints are stored. *(All clients)* — `direct/encrypted_rules`
- Encrypted DMs offer no server-reading features; an ended one offers no reply, reaction, edit or delete. *(All clients)* — `direct/encrypted_app`
- Encrypted DMs start with a Noise handshake the server relays but cannot read, authenticating both devices with forward secrecy. *(All clients)* — not asserted: inside the cryptography, below anything a client shows or sends: held by the fast suite's Noise test vectors and handshake rules (the `pdm_crypto` suite); that the server relays it unread is asserted by `direct/pdm_routing`
- Safety words come from the handshake, binding everything said in it. *(All clients)* — not asserted: the same seven words on both devices is asserted by `direct/encrypted_app`; that they come from the handshake's transcript is inside the cryptography (the `pdm_crypto` suite, the `client_core` suite)
- Every message has its own key, wiped after use; a stolen key stops working after the next reply each way. *(All clients)* — not asserted: inside the ratchet, in memory: held by the fast suite (the `pdm_crypto` suite, test_ratchet and test_wipe)
- Messages arriving out of order are still read, up to 256 behind. *(All clients)* — not asserted: the daemon relays in order, so nothing in a run reorders them: held by the fast suite (the `pdm_crypto` suite, test_ratchet and test_ratchet_skip_limit)
- A forged or replayed message changes nothing. *(All clients)* — not asserted: a forgery needs the keys the devices hold in memory: held by the fast suite (the `pdm_crypto` suite, test_noise_rules and test_ratchet)
- Encryption state is kept only in memory. *(All clients)* — `direct/encrypted_rules`
- Encrypted sends wait for an open session: "This encrypted conversation is not on this device.", "Compare the safety words and trust the new key first.", "This encrypted conversation has ended.", "Waiting for the other device." *(Desktop)* — `direct/encrypted_devices`
- The encrypted composer offers only Emoji, @ and Insert a time, and no Send later. *(Desktop)* — `direct/encrypted_app`
- Encrypted DM controls (accept, decline, trust, safety words, end, put away) work by click, screen reader and automation. *(Desktop)* — `direct/encrypted_app`
- End notices read "This encrypted conversation was ended.", "You accepted it on another device.", "The other device went away…", "The invitation was declined." and others. *(Desktop)* — `direct/encrypted_app`
- An invitation reads "<name> asks for an end-to-end encrypted conversation", with "Accept on this device" and "Decline". *(Desktop)* — `direct/encrypted_app`
- States read "Encrypted end to end on another device", "Waiting for <name> to accept…", "<name>'s device key has changed" with "Compare and trust", and "Encrypted end to end, only on this device, while OpenChime is open". *(Desktop)* — `direct/encrypted_app`
- An ended encrypted DM can be put away or forgotten. *(Desktop)* — `direct/encrypted_app`
- The safety words show in two rows: "Compare every word, in person or on a call…". *(Desktop)* — `direct/encrypted_app`
- A changed key asks "Compare the safety words" with "They match: trust". *(Desktop)* — `direct/encrypted_devices`
- An encrypted DM that cannot be opened says "Couldn't start an encrypted conversation with <name>. They may not be signed in.", saying nothing of why. *(Desktop)* — `direct/encrypted_devices`
- An encrypted DM opens as soon as its conversation exists. *(Desktop)* — `direct/encrypted_app`
- An invitation notifies "Encrypted conversation: <name> asks for an end-to-end encrypted conversation.", honouring notification settings. *(Desktop)* — `direct/encrypted_devices`
- Text typed in New message is sent once the encrypted DM opens. *(Desktop)* — `direct/encrypted_app`
- Encrypted DM headers have End and Safety words. *(Desktop)* — `direct/encrypted_app`
- The safety words card has Done. *(Desktop)* — `direct/encrypted_app`
- In the browser, encrypted DMs warn that the code is served by the workspace. *(Web)* — not tested: the browser client is not in the nightly yet
- The status line shows an encrypted DM's state, safety words, key change, end reason, and invitation. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Encrypted DM actions: trust the new key, end, forget. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The launcher accepts or declines a waiting invitation. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Forgetting an encrypted DM wipes its text. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Direct messages

- A DM is defined by its people, so it survives membership damage. *(Server)* — `direct/direct_messages`
- A person can open a DM with someone. *(All clients)* — `direct/direct_messages`
- DMs cannot be renamed, given a topic, or archived. *(All clients)* — `direct/direct_messages`
- A DM is named by the other person. *(All clients)* — `direct/direct_messages`
- Opening a DM with someone you already have one with returns the existing DM. *(All clients)* — `direct/direct_messages`
- Opening a DM with an unknown person, a visitor or an agent is refused without saying why; an app's bot can be sent one. *(All clients)* — `direct/direct_messages`
- Opening a DM with someone who blocked you is refused. *(All clients)* — `direct/direct_messages`
- An existing DM with a removed member still opens; a new one is refused. *(All clients)* — `direct/direct_messages`
- A new DM appears to the other person at once. *(All clients)* — `direct/direct_messages`, `direct/dms_view`
- A person can open or return to a DM. *(All clients)* — `direct/dms_view`
- A DM is titled with the other person's name; a note-to-self with your own. *(All clients)* — `direct/dms_view`

### Group messages

- Repeated names are dropped, and the size is capped. *(Server)* — `direct/group_messages`
- A person can open a group message with several people, up to a limit. *(All clients)* — `direct/group_messages`
- A DM with more than two people is a group message, titled by its participants. *(All clients)* — `direct/group_messages`
- Opening the same set of people again returns the same group message, in any order. *(All clients)* — `direct/group_messages`
- Naming an unknown, removed or non-person user is refused without saying which; visitors cannot open group messages. *(All clients)* — `direct/group_messages`
- A group message naming anyone who blocks you, or a new one naming anyone who takes no new DMs, is refused. *(All clients)* — `direct/group_messages`
- A group message needs at least three people. *(All clients)* — `direct/group_messages`
- A new group message appears to every participant at once. *(All clients)* — `direct/group_messages`
- A group message has 2 to 8 others besides you. *(All clients)* — `direct/group_messages`
- Someone who left a group message drops off its list. *(All clients)* — `direct/leave_group_app`
- A group message's menu has Leave conversation: it goes from your sidebar on every device, the others see "@name left.", and it is theirs from then on. *(All clients)* — `direct/leave_group_app`
- A conversation of two, or an encrypted one, cannot be left, only closed. *(All clients)* — `direct/group_messages`
- A group message is titled with everyone's names alphabetically, ending ", +N" rather than cutting a name. *(All clients)* — `direct/dms_view`, `direct/group_titles`
- A group DM with the same people reopens the existing one. *(All clients)* — `direct/group_messages`
- A group DM's mark shows the number of people. *(Desktop)* — `direct/dms_view`

### Notes to self

- A person can open a DM with themselves as a notes space. *(All clients)* — `direct/direct_messages`

### New message

- The New message pane keeps the sidebar and rail usable. *(Desktop)* — `direct/newmsg_sending`
- Recipients appear as chips with ✕ to remove; clicking a suggestion adds one. *(Desktop)* — `direct/newmsg_recipients`
- Clicking in the To: field places the caret there. *(Desktop)* — `direct/newmsg_recipients`
- The pane has a toggle for end-to-end encryption. *(Desktop)* — `direct/encrypted_app`
- Send sends; Schedule opens the schedule menu, or hints "Choose who this is for, and write something to send." *(Desktop)* — `direct/newmsg_recipients`
- The emoji button, @ button and formatting buttons work on the message body. *(Desktop)* — `direct/newmsg_sending`
- Attaching before choosing recipients says "Choose who this is for first. Then you can attach a file." *(Desktop)* — `direct/newmsg_recipients`
- Attach, or a file dropped on the window, puts the file in New message's own tray; Send posts the words and files as one message in the conversation it opens, a channel, a DM or a group, and files alone can be sent. *(Desktop)* — `direct/newmsg_files`
- When the conversation cannot be opened, the files come back to New message with the words. *(Desktop)* — `direct/newmsg_held`
- Files cannot be sent from New message with the encrypted option on: "Files cannot be sent in an encrypted conversation." *(Desktop)* — `direct/newmsg_files`
- Clicking the background closes the To: suggestions. *(Desktop)* — `direct/newmsg_recipients`
- New message takes the composer with a fresh To: and its saved draft. *(Desktop)* — `direct/newmsg_sending`
- After starting a DM or group message you land in it. *(Desktop)* — `direct/newmsg_sending`
- A message waiting for its DM to open is sent once it exists. *(Desktop)* — `direct/newmsg_sending`
- A message held over 15 seconds returns with "That conversation could not be opened. Your message is back here." *(Desktop)* — `direct/newmsg_held`
- Backspace in the To: field removes one chip at a time. *(Desktop)* — `direct/newmsg_recipients`
- New message sends to at most 8 recipients; group adds take up to 32 at once. *(Desktop)* — `direct/newmsg_limits`
- The encrypted box is offered when the message is for one person. *(Desktop)* — `direct/encrypted_app`, `direct/newmsg_recipients`
- New message pastes text only. *(Desktop)* — `direct/newmsg_sending`
- In the To: field, Tab or Enter moves to the message; Escape closes the pane; Shift+Tab from the message returns. *(Desktop)* — `direct/newmsg_recipients`
- Recipient chips read "#channel" or "@person", with "· Out of office until <date>". *(Desktop)* — `direct/newmsg_recipients`, `direct/newmsg_limits`
- Changing recipients marks the draft unsaved; recipients are saved with it. *(Desktop)* — `direct/newmsg_sending`
- The New message picker offers people and channels, never agents; chosen recipients drop out. *(Desktop)* — `direct/newmsg_recipients`
- Limits say "A message goes to at most 8 people." and "Add at most 32 people at a time." *(Desktop)* — `direct/newmsg_limits`
- Choosing a channel replaces other recipients; choosing a person replaces a channel. *(Desktop)* — `direct/newmsg_recipients`
- "End-to-end encrypted" is offered only for exactly one other person: "Only your device and the one of theirs that accepts can read it." *(Desktop)* — `direct/encrypted_app`, `direct/newmsg_recipients`
- The header says "Saved", "Saving…", or "Not saved as a draft: encrypted". *(Desktop)* — `direct/encrypted_app`, `direct/newmsg_sending`
- The editor grows from 3 to 8 lines, with the same toolbar as the composer. *(Desktop)* — `direct/newmsg_sending`
- Actions are Attach, Emoji and Mention; encrypted messages have no Attach or Send later. *(Desktop)* — `direct/encrypted_app`
- Send lights only when there are recipients, and text or a file. *(Desktop)* — `direct/newmsg_recipients`
- An encrypted message is never kept as a draft. *(Desktop)* — `direct/encrypted_app`
- Leaving saves the draft; reopening restores words and recipients, with current names and removed people dropped. *(Desktop)* — `direct/newmsg_sending`
- New message opens with To: focused and encryption off; closing returns to Home. *(Desktop)* — `direct/newmsg_recipients`
- Refusals: "Who is this for? Add a channel or a person above.", "There is nothing to send yet.", "That channel is archived, so it is read-only.", "Still sending the last one…". *(Desktop)* — `direct/newmsg_recipients`, `direct/newmsg_held`
- Sending to an existing conversation opens it; to new people creates the DM or group, then sends. *(Desktop)* — `direct/newmsg_sending`
- An encrypted send opens an encrypted DM and sends once it opens. *(Desktop)* — `direct/encrypted_app`
- Sending clears the New message draft. *(Desktop)* — `direct/newmsg_sending`
- New group message opens New message with the picker focused. *(Desktop)* — `direct/new_direct_message`

### DMs view

- The DMs view's pencil opens New message; clicking a DM opens it. *(Desktop)* — `direct/dms_view`
- With no conversation open, the DMs view says "Pick a conversation, or start a new one." *(Desktop)* — `direct/dms_view`
- "Direct messages" has a "New message" button. *(Desktop)* — `direct/dms_view`
- Direct messages lists newest first with a compose button. *(Desktop)* — `direct/dms_view`
- Rows show presence, name or "(you)", time in accent when unread, and a preview with "You: ", or "No messages yet". *(Desktop)* — `direct/dms_view`
- Empty: "No conversations yet. Use the compose button." *(Desktop)* — `direct/dms_view`
- The DMs view's sidebar shows only DMs. *(Desktop)* — `direct/dms_view`
- A DM or group DM can be closed from its menu: it leaves your sidebar, on every device, and nobody else's. *(Desktop)* — `direct/close_conversation_app`
- A new message in it, or opening it from the DMs view, brings it back. *(Desktop)* — `direct/close_conversation_app`
- A DM or group DM can be turned into a private channel from its menu, by a name, once everyone in it agrees; one decline ends the proposal. *(Desktop)* — `direct/dm_to_channel_app`
- A waiting proposal shows above the composer, with Agree and Decline, or Withdraw for whoever proposed it. *(Desktop)* — `direct/dm_to_channel_app`
- "Add people…" in a DM's or group DM's menu and header opens the people picker, then asks "Let them see earlier messages?": Yes, or Only from now. *(Desktop)* — `direct/add_people_app`
- People added to a DM join it in place: its title, its people and what was said stay together, with a notice of who was added. *(Desktop)* — `direct/add_people_app`
- Adding people who already have a conversation together says "You already have a conversation with these people." and opens it. *(Desktop)* — `direct/add_people_app`
- "Add people…" is not offered in your own notes. *(Desktop)* — `direct/add_people_app`
- "Add people" in a DM's actions picks them one at a time, then asks whether they see earlier messages; people who already have a conversation together are taken to it. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Starting a DM

- The workspace's own sender cannot be messaged. *(All clients)* — `direct/direct_messages`
- New direct message by username; "No such user in this workspace." *(Desktop)* — `direct/new_direct_message`
- Messaging someone opens the DM once it exists. *(Desktop)* — `direct/new_direct_message`
- A requested DM is selected when it arrives. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- New direct message filters people; Space ticks "End-to-end encrypted". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Space toggles encrypted; Enter opens the DM. *(Terminal)* — not tested: the terminal client is not in the nightly yet

## Messages: send, edit, delete, forward, move, delivery

### Send rate limit

- Message sends are limited per connection over a 3-second window; extra sends are refused with SEND_RATE_LIMITED. *(Server)* — `messages/send_limits`
- Sends over the limit are refused with "send rate exceeded", without dropping the connection. *(All clients)* — `messages/send_limits`, `messages/error_words_app`

### Message size

- A message body over 64 KiB is refused with BODY_TOO_LARGE, without dropping the connection. *(Server)* — `messages/send_limits`
- Messages, replies, edits and poll questions over 64 KiB are refused before sending. *(All clients)* — not asserted: the message box holds 4,000 characters, so only a message of large tables reaches 64 KiB; the daemon's own refusal of one is asserted on the wire by `messages/send_limits`
- An overlong message says "This message is too long to send. Make a table smaller, or split it in two." *(Desktop)* — not asserted: reached only by a message of large tables in a 4,000-character box; the daemon's own refusal is asserted by `messages/send_limits`

### Sending

- A resent message with the same idempotency token is acknowledged but not delivered twice. *(Server)* — `messages/send_limits`
- A send can be refused by encrypted-DM rules, the rate limit, or a demo limit; it is answered "send rejected". *(Server)* — `messages/send_where`
- A message's idempotency token is remembered for 24 hours. *(Server)* — `messages/send_limits`
- A message carries its text and attachments. *(All clients)* — `messages/send_where`
- The sender gets each message's id and server time as confirmation. *(All clients)* — `messages/send_limits`
- A delivered message shows its author, attachments, and "via" the AI client that posted it. *(All clients)* — `integrations/ai_clients`
- Refused actions say so: "move rejected", "edit rejected", "delete rejected", "reaction rejected", "pin rejected", "to-do change refused". *(All clients)* — `messages/refusals`
- Posting to a public channel you are not in joins you to it. *(All clients)* — `messages/send_where`
- Posting to a private channel you are not in, or to an archived channel, is refused. *(All clients)* — `messages/send_where`
- Sending is refused to unknown channels, private ones you are not in, archived channels and the Workspace DM. *(All clients)* — `messages/send_where`
- A sent message arrives with its author, forward, action, poll and list; in DMs it is withheld from those who block the author. *(All clients)* — `messages/send_where`
- A message can carry up to 16 attachments. *(All clients)* — `files/uploads`
- Message errors read "that message is too long", "slow down: too many messages at once", "that message no longer exists", "there is nothing to send", "that message can't be moved there". *(All clients)* — not asserted: "slow down: too many messages at once" and "that message no longer exists" are asserted by `messages/error_words_app`; the desktop refuses a body over the limit and an empty one before sending, and its Move offers only channels a move can reach, so the daemon's other three answers (asserted on the wire by `messages/send_limits` and `messages/moving`) never reach its words

### Forwarding

- A message can be forwarded only from a conversation the person can read. *(Server)* — `messages/forwarding`
- A forwarded message shows where it came from: channel, author, an excerpt and its attachments. *(All clients)* — `messages/forwarding`
- Forwarding needs read access to the source; an unreadable or deleted source sends as a plain message. *(All clients)* — `messages/forwarding`
- A forward is a snapshot: author, an excerpt up to 240 bytes with spoilers hidden, and file count; later edits do not change it. *(All clients)* — `messages/forwarding`
- A forwarded action shows its action text. *(All clients)* — `messages/forwarding`
- A person can forward a message with a note; the server fills in its author and excerpt, so a quote cannot be faked. *(All clients)* — `messages/forwarding`
- A forwarded card jumps to the original, or says "That conversation is not one you can see." *(Desktop)* — `messages/forward_move_app`
- A forward shows "Forwarded from <who>", the excerpt or "(no text)", and "📎 <file> on the original". *(Desktop)* — `messages/forward_move_app`
- Forward and Move choose the destination in the command palette. *(Desktop)* — `messages/forward_move_app`
- Closing the palette cancels a forward or move. *(Desktop)* — `messages/forward_move_app`
- Forward picks a conversation: "Forwarded to @name." or "Forwarded to #channel." *(Desktop)* — `messages/forward_move_app`
- "That message is no longer loaded."; closing says "Forward cancelled." *(Desktop)* — `messages/forward_move_app`

### Editing

- A person can edit a message. *(All clients)* — `messages/editing`
- An edit reaches every member. *(All clients)* — `messages/editing`
- Only the author can edit, within the edit window; deleted messages and to-do lists cannot be edited. *(All clients)* — `messages/editing`
- An edit keeps the message's place, shows when it was edited, and refreshes its link previews. *(All clients)* — `messages/editing`
- A person can edit their own messages, never another's; an empty edit is refused. *(All clients)* — `messages/editing`
- A message with nothing in it, not even spaces, is refused. *(Server)* — `messages/editing`
- An edited message is marked edited; the sidebar preview changes only for the newest message. *(All clients)* — `messages/edit_delete_app`
- Only your own messages can be edited, within the window, not polls or to-do lists or ended encrypted DMs. *(All clients)* — `messages/editing`
- Up in an empty composer edits your newest message. *(Desktop)* — `messages/edit_delete_app`
- Ctrl+Z in an empty composer deletes your newest message, with Undo. *(Desktop)* — `messages/edit_delete_app`
- Escape cancels an edit; Enter saves it. *(Desktop)* — `messages/edit_delete_app`
- An edited message's "(edited)" opens its earlier versions, newest first, each with when it was replaced. *(Desktop)* — `messages/edit_history_app`
- Each earlier version shows the words the next edit took out and put in. *(Desktop)* — `messages/edit_history_app`
- An edited message stays marked edited after a reload. *(All clients)* — `messages/edit_history_app`
- Earlier versions are not searched, and are kept only while the message is. *(All clients)* — not asserted: no flow searches an earlier version's words or deletes an edited message
- Earlier versions are kept, served only to readers, not searched, and gone once the message is deleted for good. *(Server)* — exception: no flow yet; `dbwriter` `test_message_versions`
- "Earlier versions" in a message's menu lists them. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Editing loads the message into the composer, tables as cards; deleted messages cannot be edited. *(Desktop)* — `messages/edit_delete_app`
- An edited message shows a faint "(edited)". *(Desktop)* — `messages/edit_delete_app`
- The status line says why editing is off, or how long the window allows. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Edit fills the composer with the message. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Edit and delete appear within the windows; to-do lists cannot be edited. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Past the window, e or x explains why. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Editing to empty cancels. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Deleting

- A deleted message can be restored within 2 minutes by default. *(Server)* — `messages/deleting`
- Deleting a message removes its poll, votes and collapsed state. *(Server)* — `messages/collapsing`
- A deleted message is held for the restore window; encrypted DM messages are not. *(Server)* — `messages/refusals`
- Restoring a moderator's delete is audited. *(Server)* — `messages/deleting`
- Deleting removes the message's pins, reminders, previews, reactions and poll, and its files are reclaimed. *(Server)* — `messages/deleting`
- Only moderator deletes are audited. *(Server)* — `messages/deleting`
- A person can restore a message they deleted, within the allowed time. *(All clients)* — `messages/deleting`
- A person can delete a message. *(All clients)* — `messages/deleting`
- A deletion reaches every member with who deleted it and when, and updates the thread's counts. *(All clients)* — `messages/deleting`
- A restored message replaces its deleted marker for every member. *(All clients)* — `messages/deleting`
- Only whoever deleted a message can restore it, while still in the channel; text, files, reactions and its list return, but not pins, previews or polls. *(All clients)* — `messages/deleting`
- Authors delete their own within the window; admins and owners delete anyone's at any time. *(All clients)* — `messages/deleting`
- A deleted message leaves a placeholder recording who deleted it. *(All clients)* — `messages/deleting`
- A person can delete a message; everyone sees who deleted it and when. *(All clients)* — `messages/deleting`
- A deleted message leaves a placeholder, losing its reactions, files, previews, pin, saved mark, poll and list, in threads too. *(All clients)* — `messages/deleting`
- The deleter can undo a deletion; everyone gets the message back with its files. *(All clients)* — `messages/deleting`
- Deleted messages get no previews or forwards. *(All clients)* — `messages/forwarding`
- A deleted message shows "(message deleted)", faint. *(Desktop)* — `messages/edit_delete_app`
- Deleting says "Message deleted." with Undo. *(Desktop)* — `messages/edit_delete_app`
- Undo restores a deleted message. *(Desktop)* — `messages/edit_delete_app`
- Admin, Linkifiers: owners and admins add, edit, reorder and delete patterns that turn text into links, and try them on a sample. *(Desktop)* — `messages/linkifiers_app`
- A message's text a linkifier matches is a link to its address, shown before it opens; code is left alone. *(Desktop)* — `messages/linkifiers_app`
- Linkifier patterns match in linear time; a pattern or address that cannot work is refused when saved. *(All clients)* — exception: no flow yet; `re`, `richtext`, `dbwriter` `test_linkifiers`
- A linkified match is followed by its address. *(Terminal)* — not tested in the nightly: the terminal client is not in it yet; `richtext` tests the text it shows
- Deleted messages show "[message deleted]". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Moving messages

- Moves are audited in the destination. *(Server)* — `messages/moving`
- A message can be moved to another channel or into a thread, optionally leaving a marker behind. *(All clients)* — `messages/moving`
- A moved message is announced to the members of both channels once each. *(All clients)* — `messages/moving`
- A message or whole thread can move to another channel, a message into a thread, or a reply out; ids, authors, times, reactions, files and pins come along. *(All clients)* — `messages/moving`
- Owners and admins move anything, authors their own; the mover must be able to post in the destination. *(All clients)* — `messages/moving`
- Nothing moves into or out of DMs, or out of an archived channel. *(All clients)* — `messages/moving`
- A thread cannot move inside another thread. *(All clients)* — `messages/moving`
- Unless the mover says not to, a line is left: "<who> moved a message to #channel." *(All clients)* — `messages/moving`
- Both channels' members see a move. *(All clients)* — `messages/moving`
- Readers of both channels are told how many messages moved. *(All clients)* — `messages/moving`
- A moved message leaves the old scroll and the reply count updates; a whole thread takes the open thread with it. *(All clients)* — `messages/forward_move_app`
- "Move…" appears for your own messages, or any for admins, outside DMs, encrypted and archived channels. *(Desktop)* — `messages/message_menu_app`
- Move picks another open channel: "Moved to #channel." *(Desktop)* — `messages/forward_move_app`
- "Moved to #channel." is said once the server has moved it; a refused move never says it. *(Desktop)* — `messages/forward_move_app`
- Moving into a private channel asks "Move to a private channel?", saying who loses sight of it. *(Desktop)* — `messages/forward_move_app`
- "Move cancelled.", "No matching channel to move it to.", "No matching conversation to forward to." *(Desktop)* — `messages/forward_move_app`
- Moving into a private channel asks y/N, saying who loses it. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Move takes a channel name with or without #: "No other channel is called #x." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Move appears for your own messages, or any for admins. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Workspace notices

- A notice is capped at the maximum message size. *(Server)* — not asserted: every notice names a person or a channel, each at most 64 bytes: none approaches 64 KiB for the cap to act on
- A workspace notice in a conversation notifies nobody and is unread for nobody. *(All clients)* — `messages/workspace_notices`
- Workspace notices come from a sender called "Workspace" that nobody can sign in as. *(All clients)* — `messages/workspace_notices`
- The Workspace sender cannot be given a role, removed, DMed, invited or added to a group. *(All clients)* — `messages/workspace_notices`
- The Workspace sender appears in everyone's member list before its first notice. *(All clients)* — `messages/workspace_notices`
- Workspace notices mention nobody and add to no unread count. *(All clients)* — `messages/workspace_notices`
- A notice for one person arrives in their DM with the Workspace sender. *(All clients)* — `messages/workspace_notices`
- Members see notices arrive with the change that caused them. *(All clients)* — `messages/workspace_notices`
- Nobody can reply in their Workspace DM. *(All clients)* — `messages/workspace_notices`
- The Workspace sender is kept out of people lists; replies to it are refused. *(All clients)* — `messages/workspace_notices`
- Replying to the Workspace says "Messages from the workspace take no replies." *(Desktop)* — `messages/error_words_app`
- OPENCHIME_NOTICE_CHANNEL_CHANGES posts channel-change notices in the channel itself. *(Operator)* — `messages/workspace_notices`
- OPENCHIME_NOTICE_MEMBER_JOINED posts "@name joined the workspace." in a named public channel. *(Operator)* — `messages/workspace_notices`
- OPENCHIME_NOTICE_CHANNEL_CREATED posts new-channel notices in a named public channel. *(Operator)* — `messages/workspace_notices`
- A notice setting that names a missing channel posts nothing and is logged once at start. *(Operator)* — `messages/workspace_notices`

### History

- A person can jump to a message and see the history around it. *(All clients)* — `messages/history`
- A person can jump to a date and time in a channel or thread; the answer says whether the match was exact. *(All clients)* — `messages/history`
- A person can load earlier messages. *(All clients)* — `messages/history`
- The main scroll shows top-level messages and replies also sent to the channel. *(All clients)* — `messages/history`
- Jumping to a date finds the first message at or after it, or the last before it. *(All clients)* — `messages/history`
- Scrolling back shows older pages, with whether more remain. *(All clients)* — `messages/history`
- History is not cached on the device; the server remembers each person's read position. *(All clients)* — `messages/history_app`
- A conversation's history loads the first time it is opened. *(All clients)* — `messages/history_app`
- A permalink, pin, file or activity item opens the messages around it. *(All clients)* — `messages/permalinks_app`
- Jumping to a date in an empty conversation says so. *(All clients)* — `messages/history`
- Scrolling up loads older messages. *(All clients)* — `messages/history_app`
- Clicking a date divider opens Jump to date for that conversation. *(Desktop)* — `messages/jump_date_app`
- The thread pane's Jump to date works within the thread. *(Desktop)* — `messages/jump_date_app`
- Scrolling up loads older pages until the start. *(Desktop)* — `messages/history_app`
- Jumping to an unloaded message fetches around it, or says "Could not find that message." *(Desktop)* — `messages/permalinks_app`
- Offline, loaded history stays readable; otherwise "Nothing loaded for this conversation yet. It appears once you are back online." *(Desktop)* — `messages/offline_app`
- Empty states read "Select a channel to start reading." and, in a channel, "No messages yet: say hello, or set it up first." *(Desktop)* — `messages/history_app`
- The transcript lays out the newest 2000 messages. *(Desktop)* — not asserted: a bound on what is laid out, with nothing a person sees at it but a transcript that still scrolls; paging back past it is asserted by `messages/history_app`
- The newest messages sit at the bottom; a short thread reads top-down. *(Desktop)* — `messages/history_app`
- Scrolling to the top shows "Loading older messages…". *(Desktop)* — `messages/history_app`
- The selected message stays in view. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Older history loads as you scroll. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Long and collapsed messages

- A person can collapse or expand a message for themselves; it syncs to their devices and nobody else sees it. *(All clients)* — `messages/collapsing`
- Only messages in conversations you are in can be collapsed. *(All clients)* — `messages/collapsing`
- A person can fold a message away on all their devices, or open it again. *(All clients)* — `messages/collapsing`
- Clicking "show more" opens a cut-off message. *(Desktop)* — `messages/display_app`
- A collapsed message shows its first line; a message over 25 lines or 3000 characters shows 10 lines with "Show more". *(Desktop)* — `messages/display_app`
- A cut message keeps spoilers covered at the cut. *(Desktop)* — `messages/display_app`
- A long message's cut never falls inside a table: it falls before it, and the table shows whole, as a grid, after "Show more". *(Desktop)* — `messages/long_table_app`
- A long message that starts with a table shows only "Show more" until it is opened. *(Desktop)* — `messages/long_table_app`
- Long messages show 10 rows with "… N more lines (z to show)". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Collapsed messages show "… collapsed (c to expand)"; c folds on every device. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Action messages

- Every message carries whether it is an action, updated after an edit or restore. *(All clients)* — `messages/actions`
- A message starting with /me is an action; this is rechecked on edit and restore, and never applies in encrypted DMs. *(All clients)* — `messages/actions`
- An action reads "<name> <action>" everywhere, including toasts and screen readers; a webhook's label replaces the name. *(All clients)* — `messages/display_app`
- Every preview says whether its message is an action. *(All clients)* — `messages/actions`
- "/me <text>" posts an action: "/me is away" reads "Ada Starr is away". *(All clients)* — `messages/actions`
- Only "/me" at the very start, then a space and text, makes an action. *(All clients)* — `messages/actions`
- An action reads "<name> <text>", the name in bold. *(Desktop)* — `messages/display_app`
- Actions show as "* Ada is away", always named. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Existing /me messages and forwards were converted to actions on upgrade. *(Operator)* — not asserted: a migration that ran once, on databases older than this build; a run's database is made new

### Welcome message

- OPENCHIME_WELCOME_MESSAGE is sent to each new member in a DM from the Workspace; \n becomes a line break. *(Operator)* — `messages/workspace_notices`

### Permalinks

- A permalink opens the message with context on both sides. *(All clients)* — `messages/permalinks_app`
- A permalink to a moved message opens it where it is now, if you can read that channel. *(All clients)* — `messages/permalinks_app`
- A copied link openchime://<host>/c/<channel>/m/<message> opens a conversation or a message. *(All clients)* — `messages/permalinks_app`
- Email links name the workspace by its audience id and can open a thread. *(All clients)* — `messages/permalinks_app`
- Email links open only workspaces already known; the app never connects to a server a link names. *(All clients)* — `messages/permalinks_app`
- Malformed links, missing channels and other schemes are refused. *(All clients)* — `messages/permalinks_app`
- openchime:// links open in the client, never in the system or fetched. *(All clients)* — `messages/permalinks_app`
- An openchime:// link the app was launched with opens once channels load. *(Desktop)* — not asserted: needs the app started with a link by the system; the harness starts it with none, and a link handed to a running app is asserted by `messages/permalinks_app`
- A jumped-to message lands a third of the way down and flashes, or holds still with reduced motion. *(Desktop)* — `messages/permalinks_app`
- Copy link copies "openchime://host/c/<channel>/m/<message>": "Link copied." *(Desktop)* — `messages/message_menu_app`
- Opening at a message switches to Home, loads around it and flashes it. *(Desktop)* — `messages/permalinks_app`
- Thread links open at the thread's start. *(Desktop)* — `messages/permalinks_app`
- "That link is for <host>. Switch workspace first." *(Desktop)* — `messages/permalinks_app`
- "Sign in to open a link." and "That conversation is not one you can see." *(Desktop)* — `messages/permalinks_app`

### Edit and delete windows

- Edit and Delete are hidden once the workspace's window has closed. *(All clients)* — `messages/message_menu_app`
- OPENCHIME_EDIT_WINDOW and OPENCHIME_DELETE_WINDOW set how long authors may edit or delete: always, never, or a duration. *(Operator)* — `messages/editing`
- OPENCHIME_EDIT_WINDOW is empty for always, never, or up to a year in seconds. *(Operator)* — `messages/editing`
- OPENCHIME_DELETE_WINDOW is empty for always, never, or up to a year in seconds; admins' deletes of others are never limited. *(Operator)* — `messages/deleting`

### Offline sending

- Messages typed offline, or unconfirmed at a drop, are resent on reconnect without duplicates. *(All clients)* — `messages/offline_app`
- A thread reply or a poll unconfirmed at a drop is resent on reconnect too, and one the server refuses for good is not. *(All clients)* — not asserted: no flow ends a connection between a message and its answer; the `client_core` suite does
- A resent forward keeps its source. *(All clients)* — `messages/offline_app`
- Unsent messages are kept in memory only; the app can warn before quitting with messages unsent. *(All clients)* — not asserted: the warning is a native dialog (SDL_ShowMessageBox) the headless harness cannot show or answer; resending what was unsent is asserted by `messages/offline_app`
- A message delivered twice shows once; attachments, replies and search hits too. *(All clients)* — `messages/offline_app`
- Quitting with unsent messages asks "Unsent messages … Quitting now will discard them." *(Desktop)* — not asserted: a native dialog (SDL_ShowMessageBox) the headless harness cannot show or answer
- Sending offline keeps the message in the box: "You are offline. Your message stays here; send it once you are back." *(Desktop)* — `messages/offline_app`

### Content checks at send

- A message the workspace's content check refuses is not sent; the composer says "Not sent:" and why, and keeps the text to change and send again. *(Desktop)* — `messages/dlp_refused_app`
- When content checking is unavailable, the composer says "Not sent: content checking is unavailable, try again" and keeps the text. *(Desktop)* — `messages/dlp_refused_app`
- A refused reply's words go back to its thread, not to the conversation; refused once you have moved on, they are kept as that thread's draft. *(Desktop)* — `messages/refused_reply`
- A message the check allows is sent as written. *(All clients)* — `messages/dlp_refused_app`
- With `OPENCHIME_DLP_URL` set, every message, reply, edit, poll, task, scheduled message, webhook post, widget message, voice post and call transcript is checked before it is stored, and what the endpoint answers -- allow, replace, block -- is what is stored. *(Operator)* — not asserted: the `netloop` suite, against its stand-in endpoint
- A replaced message is the endpoint's text everywhere: its mentions, search and previews come from it, and the original is stored nowhere. *(Server)* — not asserted: the `netloop` suite
- A file is checked after its bytes are in and before the upload is confirmed; refused, its bytes are deleted and the uploader told why; nothing is made from it before its verdict. *(Server)* — not asserted: the `netloop` suite and the `dlp` suite
- No verdict -- no answer in time, an error, an answer that is not one -- refuses the content (`OPENCHIME_DLP_FAILURE=closed`, the default) or stores it unscanned (`open`), after one retry; either way it is logged and audited. *(Operator)* — not asserted: the `netloop` suite and the `dlp` suite
- Encrypted DMs are sent unscanned and audited, or refused, as `OPENCHIME_DLP_E2E` says. *(Operator)* — not asserted: the `netloop` suite
- Requests follow the documented, versioned contract and are signed with the operator's secret, or the enrollment key at the OpenChime services. *(Server)* — not asserted: the `dlp` suite
- Every decision but allow is in its own audit family, "content check", without what was written. *(Server)* — not asserted: the `dbwriter` suite and the `netloop` suite

### Message display

- A message shows its author's display name. *(All clients)* — `messages/history_app`
- Durations show as m:ss, or h:mm:ss over an hour. *(All clients)* — `messages/catch_up`
- Messages in a group sit closer together. *(Desktop)* — `messages/display_app`
- Messages by one author within 5 minutes are grouped; never call events, actions or deleted messages. *(Desktop)* — `messages/display_app`
- Space for images, videos and snippets is reserved so the transcript does not jump. *(Desktop)* — not asserted: only in part: a photo's and a video message's space is held before their bytes come (`messages/catch_up`); a snippet's is its text's, laid out at once
- A message header shows the picture or initial, the name, an Agent tag, "via <AI client>" and the time. *(Desktop)* — `integrations/agents_app`
- The hovered, focused and menu-open rows are highlighted. *(Desktop)* — `messages/display_app`
- Author names are coloured per person, from 7 colours. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The workspace's sender shows as "⌂ Workspace". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Headers show "[Agent]", "via <client>" and "(edited)". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Excerpts

- A file-only message previews as "🎥 Video message (m:ss)" or "📎 <filename>". *(All clients)* — `messages/catch_up`
- Previews summarize tables in one line, show times in the reader's zone, and spoilers as "[spoiler]". *(All clients)* — `messages/error_words_app`
- Excerpts read tables as "Table: N rows × M columns" and spoilers as "[spoiler]". *(All clients)* — `messages/error_words_app`

### Message menu

- Right-clicking a message or reply opens the message menu. *(Desktop)* — `messages/message_menu_app`
- Expand unfolds a collapsed message on every device, or shows a long one whole; Collapse folds it. *(Desktop)* — `messages/display_app`
- The message menu works on thread replies too, and stays inside the window. *(Desktop)* — `messages/message_menu_app`
- The menu offers Forward, Copy link, Save for later and Remind me, not in encrypted DMs. *(Desktop)* — `messages/message_menu_app`
- "Copy text" keeps spoilers covered; "View source" shows the raw text. *(Desktop)* — `messages/message_menu_app`
- Edit, Edit poll and Delete appear within the workspace's windows; admins can delete anyone's. *(Desktop)* — `messages/message_menu_app`
- The message menu: block, collapse, spoilers, reply, react, vote, who voted, close poll, download, edit, delete, who reacted, mark unread, remind. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Message focus

- Ctrl+Up and Ctrl+Down move between messages; Shift+F10 or the Menu key opens a message's actions. *(Desktop)* — `messages/message_focus_app`
- Ctrl+Up and Down walk the transcript, scrolling past what is visible. *(Desktop)* — `messages/message_focus_app`
- Shift+F10 or Menu opens actions for the focused message, audit row or conversation. *(Desktop)* — `messages/message_focus_app`
- On a focused message: E edit, R react, T thread, P pin, F forward, S save, U unread, M remind, L copy link. *(Desktop)* — `messages/message_focus_app`
- Keys: Enter menu, t thread, D task, v spoilers, o snippet, c collapse, z show, m remind, w who reacted, x delete, r react, e edit. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Day separators

- Day separators can be turned off. *(Desktop)* — `messages/display_app`
- A day separator is a dated pill on a rule. *(Desktop)* — `messages/jump_date_app`
- Date dividers: Off or On (default). *(Desktop)* — `messages/display_app`
- A message of only emoji, up to 23, is shown large. *(Desktop)* — `messages/emoji_size_app`
- Show emoji as text shows emoji by their names, in messages and reactions. *(Desktop)* — `messages/emoji_size_app`

### Jump to date

- Jumping to a day works in a conversation or a thread's replies. *(All clients)* — `messages/history`
- "JUMP TO" offers Today, Yesterday, Last week, Last month and A date…. *(Desktop)* — `messages/jump_date_app`
- Landing flashes the message; an empty conversation says "There are no messages here yet." *(Desktop)* — `messages/jump_date_app`
- In a thread, the day it began lands on its first message: the replies go to their top and it flashes, as a reply landed on does. *(Desktop)* — `messages/jump_date_app`
- A day without messages says "No messages on <day>; showing the next, <day>." *(Desktop)* — `messages/jump_date_app`
- Future days are faint and cannot be picked; a typed future day says "That day has not happened yet." *(Desktop)* — `messages/jump_date_app`
- Dates can be typed as 2026-05-03 or 3 May; Enter jumps, Esc closes. *(Desktop)* — `messages/jump_date_app`
- The dialog opens on this month with the date field focused, with a calendar. *(Desktop)* — `messages/jump_date_app`
- The hint reads "Pick a day, or type it." or "Opens at the first message on <date>". *(Desktop)* — `messages/jump_date_app`
- Jump says "Pick a day first." or "That is not a date OpenChime can read. Try 2026-05-03." *(Desktop)* — `messages/jump_date_app`
- Jump stays grey until a day is picked; the thread stays open. *(Desktop)* — `messages/jump_date_app`
- Jumping in a thread marks the reply found. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Jump takes "today", "yesterday", "2026-05-03" or "3 may". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Jump opens at the message found, or says "No messages on <day>; showing the next…" or "That reply is not loaded in this thread." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Scrolling releases the jump mark. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Errors: "That thread is no longer open.", "Not a date: try 2026-05-03, today or yesterday." *(Terminal)* — not tested: the terminal client is not in the nightly yet

### View source

- View source shows the message exactly as stored, or "This message has no text." *(Desktop)* — `messages/message_menu_app`
- "Message source" has Copy and Close and scrolls by keyboard. *(Desktop)* — `messages/message_menu_app`
- The source view shows the stored text; j and k scroll, q closes. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- View source works on any message not deleted. *(Terminal)* — not tested: the terminal client is not in the nightly yet

## Composer and formatting

### Mentions

- Whether @here, @channel or @everyone notified is fixed at sending; edits do not change it. *(Server)* — `composer/broadcast_wire`
- An @name that matches nobody stays plain text. *(Server)* — `composer/mentions`
- Mentions inside a spoiler notify nobody. *(Server)* — `composer/mentions`
- Mentions match display names ignoring case; removed people and the Workspace sender are not matched. *(Server)* — `composer/mentions`
- A person is mentioned once per message however often named; mentions past the limit are ignored. *(Server)* — `composer/mentions`
- Mentioning people who are not in the channel is reported to the sender alone, with a count for groups. *(All clients)* — `composer/mentions_outside`
- The sender is told who they mentioned that is not in the conversation, and whether they can add them. *(All clients)* — `composer/mentions_outside`
- @group reaches each member at sending; a group handle wins over a clashing person's name. *(All clients)* — `composer/mentions`
- Someone mentioned in a public channel they are not in still sees it in their feed; in a private channel they do not. *(All clients)* — `composer/mentions_outside`
- Mentions by id show as @ plus the person's name; unknown ids show as written. *(All clients)* — `composer/mentions_app`
- A message mentions you when it names you, uses your id, or names a group you are in, ignoring case. *(All clients)* — `composer/mentions`
- After sending, the sender alone is told who they mentioned outside the channel, up to 8 names, every time. *(All clients)* — `composer/mentions_outside`
- When a group made the total larger than the names shown, the total is given. *(All clients)* — `composer/mentions_outside`
- @ a group's handle mentions its members. *(All clients)* — `composer/mentions`
- Mentions are found the same way for notifications and highlighting. *(All clients)* — `composer/mentions`
- @ counts only at a word start (e@mail is not one); names use letters, digits, . _ - up to 63. *(All clients)* — `composer/mentions`
- Mentions like <@U42> from other platforms' apps work. *(All clients)* — `composer/mentions`
- <@U42> shows as "@<name>"; the message keeps the id. *(All clients)* — `composer/mentions_app`
- A notice appears when you mention someone not in the channel. *(Desktop)* — `composer/mentions_app`
- @mentions highlight as you type when they match a person or group. *(Desktop)* — `composer/mentions_app`
- Mentions by id show as @name and update when the person is renamed. *(Desktop)* — `composer/mentions_app`
- @mentions show in accent, semibold. *(Desktop)* — `composer/mentions_app`
- Messages that mention you are tinted with an accent bar. *(Desktop)* — `composer/mentions_app`
- Mentioning people not in the channel shows "Not in this channel" with "Add them"; private channels warn that adding shares full history. *(Desktop)* — `composer/mentions_app`
- Where nobody can be added: "<names> is not in this conversation." *(Desktop)* — `composer/mentions_app`
- Completions show above the composer, agents [Agent]; Tab cycles. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Tab completes @mentions, #channels and :emoji:, cycling. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- OPENCHIME_BROADCAST_MENTIONS and OPENCHIME_BROADCAST_MENTIONS_LARGE limit @channel, @everyone and @here in large channels to admins, or nobody. *(Operator)* — `composer/broadcast_wire`
- OPENCHIME_BROADCAST_MENTIONS (everyone, admins, nobody) says who may notify a large channel; from others the mention stays text. *(Operator)* — `composer/broadcast_wire`
- OPENCHIME_BROADCAST_LARGE (0 to 500) sets when a channel counts as large; 0 makes every channel large. *(Operator)* — `composer/broadcast_wire`

### Time tokens

- Times show in the reader's zone and their 12- or 24-hour choice, correct across daylight saving. *(All clients)* — `composer/times_app`
- <time:YYYY-MM-DDTHH:MMZ> must be a real UTC date. *(All clients)* — `composer/times_app`
- Times show "15:00" today, "Fri 30 Oct, 15:00" this year, the year otherwise; full form adds the zone. *(All clients)* — `composer/times_app`
- Times follow the 12- or 24-hour preference everywhere. *(Desktop)* — `composer/times_app`
- Insert a time picks a date and time and inserts a token each reader sees in their own zone. *(Desktop)* — `composer/times_app`
- For times, the card says "Each reader sees <when> in their own time". *(Desktop)* — `composer/times_app`
- Times show in accent with a dotted underline; hovering shows the full date, time and zone. *(Desktop)* — `composer/times_app`
- A hex colour (#3366ff or #f80) shows a swatch of it before the code. *(Desktop)* — `composer/colors_app`
- Times update when the clock preference, zone or day changes. *(Desktop)* — `composer/times_app`

### Broadcast mentions

- Before sending, the composer works out what @here, @channel or @everyone will do under the workspace setting. *(All clients)* — `composer/broadcast_app`
- In a large channel the sender confirms "Notify N people?"; below the threshold no confirmation is asked. *(All clients)* — `composer/broadcast_app`
- If the member count is not known yet, the composer says "Checking how many people @x reaches...". *(All clients)* — `composer/wide_held_app`
- A broadcast that will notify nobody says "@x won't notify anyone here.", including in encrypted DMs. *(All clients)* — `composer/broadcast_app`
- @here reaches online members; @channel and @everyone reach all. *(All clients)* — `composer/broadcast_wire`
- The broadcast check applies in New message too. *(Desktop)* — `composer/broadcast_app`
- A declined broadcast returns to the box: "Not sent: your message is back in the box." *(Desktop)* — `composer/broadcast_app`
- A held broadcast resumes only if the box still holds the same text. *(Desktop)* — `composer/wide_held_app`
- The broadcast check runs before sending, not for edits. *(Desktop)* — `composer/broadcast_app`
- The check may add a note and send, wait for the member list, or ask with a "Send" button. *(Desktop)* — `composer/broadcast_app`
- Broadcast notes appear at the composer, the poll question, or as a toast. *(Desktop)* — `composer/broadcast_app`
- Leaving a conversation drops sends held there. *(Desktop)* — `composer/wide_held_app`
- A large broadcast asks "notifies N: Enter to send, Esc to keep editing". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Emoticons

- Typed emoticons like :), :D, <3 and B) become emoji, from a table of 17. *(All clients)* — `composer/autocomplete_app`
- An emoticon converts only as its own word, never inside code. *(All clients)* — `composer/autocomplete_app`
- Conversion happens when the space after it is typed, and on send. *(All clients)* — `composer/autocomplete_app`
- If converting would overflow the message, nothing converts. *(All clients)* — not asserted: no desktop message can reach it: the box holds 4,000 characters, well under the 64 KiB a message carries, so a conversion cannot overflow there; the rule itself is the shared library's, asserted by the unit suite (client_core: too small an output converts nothing)
- Emoticon conversion is a personal setting, off by default. *(All clients)* — `composer/autocomplete_app`
- Nothing converts on display; what was sent is shown. *(All clients)* — `composer/autocomplete_app`
- Undo restores a converted emoticon. *(Desktop)* — `composer/autocomplete_app`
- The last emoticon converts on send. *(Desktop)* — `composer/autocomplete_app`
- Emoticons On turns :) and <3 into emoji on space or send, never in code. *(Desktop)* — `composer/autocomplete_app`
- Smart punctuation, off by default, turns quotes, --, ..., ->, <- and => into their typographic forms as you type; Ctrl+Z takes one back. Never inside code. *(Desktop)* — `composer/smart_punct_app`
- Show long links shortened, off by default, draws a bare link over 40 characters cut with "…"; it opens and copies whole. *(Desktop)* — `composer/smart_punct_app`
- "Emoticons: turn on/off" shares the desktop's setting, off by default. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Emoticons convert on Space and send. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Autocomplete

- The composer completes the word before the cursor; :, @ and # count only at a word's start, so an email address opens nothing. *(All clients)* — `composer/autocomplete_app`
- ":" offers up to 64 emoji and inserts the character. *(All clients)* — `composer/autocomplete_app`
- "@" offers groups first, with member counts, then people by name. *(All clients)* — `composer/autocomplete_app`
- "#" offers channels by name. *(All clients)* — `composer/autocomplete_app`
- Clicking a suggestion accepts it; clicking elsewhere dismisses the list. *(Desktop)* — `composer/autocomplete_app`
- Up and Down choose, wrapping; Enter or Tab accept; Escape closes. *(Desktop)* — `composer/autocomplete_app`
- Up to 8 suggestions; accepting adds a space. *(Desktop)* — `composer/autocomplete_app`
- Suggestions are headed PEOPLE, CHANNELS or EMOJI, tag agents, and hint "Tab or Enter to insert". *(Desktop)* — `composer/autocomplete_app`
- Completion uses the same emoji as the desktop. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### To: field

- The To: field ranks people and channels together; @ limits to people and # to channels. *(All clients)* — `composer/to_field_app`
- Prefix matches come before substring matches, people before channels. *(All clients)* — `composer/to_field_app`
- People match by username, full name or title; rows show the title. *(All clients)* — `composer/to_field_app`
- You, removed people, archived, unjoined and unnamed channels and DMs are never offered. *(All clients)* — `composer/to_field_app`
- A choice is kept by id, not by a possibly shared name. *(All clients)* — `composer/to_field_app`

### Tables

- A table in a message can be edited as a grid and written back as Markdown. *(All clients)* — `composer/tables_app`
- Tables hold up to the dialect's column limit and 200 body rows. *(All clients)* — `composer/tables_limits_app`
- A new table has empty cells and a header row. *(All clients)* — `composer/tables_app`
- Rows and columns can be inserted and removed, keeping the header and at least one row and column. *(All clients)* — `composer/tables_limits_app`
- Each column can be aligned left, center or right. *(All clients)* — `composer/tables_app`
- A table without a header is written with an empty header row. *(All clients)* — `composer/tables_limits_app`
- Pipes, line breaks and tabs in cells are escaped and read back. *(All clients)* — `composer/tables_limits_app`
- Spreadsheet cells paste as a table, first row as header. *(All clients)* — `composer/rich_paste_app`
- "Paste as table" is offered only for rectangular data of at least 2 by 2. *(All clients)* — `composer/rich_paste_app`
- An HTML table paste keeps links, bold, italic and line breaks; spans keep their place; other tags drop. *(All clients)* — `composer/paste_media_app`
- A pasted table over the limits is refused. *(All clients)* — `composer/tables_limits_app`
- Pipe tables with :--- alignment, up to 20 columns; short rows get empty cells. *(All clients)* — `composer/markdown_app`
- Tables never start inside code, a quote or a list; anything invalid is text. *(All clients)* — `composer/markdown_app`
- Cells take formatting and <br> line breaks. *(All clients)* — `composer/markdown_app`
- Wide tables scroll sideways with a horizontal wheel or Shift+wheel. *(Desktop)* — `composer/wide_held_app`
- A table in the composer is one card: the caret steps over it, Backspace removes it, undo restores it. *(Desktop)* — `composer/tables_app`
- Table paste uses the clipboard's HTML when it matches, keeping links and bold. *(Desktop)* — `composer/paste_media_app`
- Tables in a loaded draft or edited message become cards. *(Desktop)* — `composer/tables_limits_app`
- A table card shows a shaded header, alignment, the first rows and "+N more rows · M columns", with Edit and Remove. *(Desktop)* — `composer/tables_app`
- Copying from the composer puts tables on the clipboard as Markdown. *(Desktop)* — `composer/tables_limits_app`
- Tables are refused when too large: "That table is larger than a message can carry.", "The message is too long for another table.", "A message can hold no more tables." *(Desktop)* — `composer/tables_limits_app`
- A table card sits on its own line. *(Desktop)* — `composer/tables_limits_app`
- Clicking a table card selects it; double-click or Edit opens the table editor; Remove deletes it, undoably. *(Desktop)* — `composer/tables_app`
- The composer grows to hold a whole table card. *(Desktop)* — `composer/tables_limits_app`
- Tables draw as grids with formatted cells, mentions, channels and keywords, and per-column alignment. *(Desktop)* — `composer/tables_app`
- Columns size between 40 and 320; larger tables show 200 rows and summarise the rest. *(Desktop)* — `composer/wide_held_app`
- Wide tables scroll sideways in their own frame, remembered, with "+N more rows". *(Desktop)* — `composer/wide_held_app`
- Copy table copies tab-separated values, keeping spoilers covered: "Table copied." *(Desktop)* — `composer/tables_app`

### Spoilers

- >!hidden!< spoilers fit on one line and cannot be split by other markup. *(All clients)* — `composer/markdown_app`, `composer/spoilers_more_app`
- ```spoiler blocks take an optional label. *(All clients)* — `composer/preview_spoilers_links_app`
- An unclosed spoiler can be refused on send. *(All clients)* — `composer/preview_spoilers_links_app`
- Clicking a spoiler reveals it; clicking again covers it. *(Desktop)* — `composer/preview_spoilers_links_app`
- Enter inside an inline spoiler turns it into a block spoiler, so it keeps hiding everything. *(Desktop)* — `composer/spoilers_more_app`
- Deleting a spoiler's visible text in rich mode is refused. *(Desktop)* — `composer/spoilers_more_app`
- Sending an unclosed spoiler is refused: "This spoiler is never closed, so it would be sent readable. Add !< where it ends, or write \>! for the characters themselves." *(Desktop)* — `composer/preview_spoilers_links_app`
- A >! spoiler line is not taken as a quote. *(Desktop)* — `composer/markdown_app`, `composer/spoilers_more_app`
- Copying across a hidden spoiler copies "[spoiler]" or "[spoiler: Label]". *(Desktop)* — `composer/spoilers_more_app`
- Under a covered spoiler, tables, links, channels, custom emoji and times stay hidden and inert. *(Desktop)* — `composer/spoilers_more_app`
- Spoilers stay covered until this reader clicks one, and can be covered again; nothing is sent. *(Desktop)* — `composer/preview_spoilers_links_app`
- Spoilers in table cells cover the cell without shifting it; covers read "Spoiler". *(Desktop)* — `composer/spoilers_more_app`
- $$…$$ in a line is a formula, typeset at the text's size on the line; lines between two lines of $$ are one shown centred on its own line. Fractions, sub- and superscripts, roots, Greek letters, common operators and relations, sums, products, integrals, {} and \left( … \right). *(Desktop)* — `composer/formulas_app`
- A formula outside the supported subset shows its source in the code font, as does a formula being written. *(Desktop)* — `composer/formulas_app`
- Covers read "Spoiler" or "Spoiler: <label>"; clicking reveals. *(Desktop)* — `composer/preview_spoilers_links_app`
- "Show spoilers" and "Hide spoilers" toggle all of a message's spoilers. *(Desktop)* — `composer/preview_spoilers_links_app`
- Spoilers show "[spoiler]" until v reveals them, for this run. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- An unclosed spoiler is refused: "The spoiler at character N is never closed: add !< where it ends, or write \>!" *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The terminal shows spoilers as "[spoiler]" or "[spoiler: Label]". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Composer

- The composer has buttons for attaching, video messages, emoji, preview, formatting, time, @ and send. *(Desktop)* — `composer/sending_app`
- The composer takes the keyboard once there is a conversation, never stealing from another field. *(Desktop)* — `composer/box_app`
- Clicking in the composer places the caret. *(Desktop)* — `composer/box_app`
- Input methods (IME) work in the composer and fields. *(Desktop)* — `composer/box_app`
- The composer shows only where you can type. *(Desktop)* — `composer/sending_app`
- Hints appear at the composer, stay until the next edit, and are spoken. *(Desktop)* — `composer/box_app`
- The composer grows with its text up to 4 lines, then scrolls. *(Desktop)* — `composer/box_app`
- Undo and redo keep 16 steps each. *(Desktop)* — `composer/formatting_app`
- Overlong text is capped without crashing. *(Desktop)* — `composer/box_app`
- Input-method text shows inline at the caret, underlined, with candidates placed at the caret. *(Desktop)* — `composer/box_app`
- Tab is never typed as text; control characters are ignored. *(Desktop)* — `composer/formatting_app`
- Dragging selects; double-click selects a word. *(Desktop)* — `composer/box_app`
- An empty composer shows a one-line cue. *(Desktop)* — `composer/sending_app`
- The caret blinks, staying lit while typing, and not at all with reduced motion. *(Desktop)* — `composer/box_app`
- The composer keeps the caret in view. *(Desktop)* — `composer/box_app`
- The cue reads "Start a new message", "Edit this message. Esc to cancel", "#name is archived, read-only", "Reply", "Message <person>" or "Message #channel". *(Desktop)* — `composer/sending_app`
- Hints appear in a bubble above the box, red for errors, or an out-of-office note. *(Desktop)* — `composer/box_app`
- Formatting buttons sit above the text; action buttons below. *(Desktop)* — `composer/sending_app`
- The composer is live only beside a conversation, thread or call chat. *(Desktop)* — `composer/sending_app`
- The terminal composer holds 1024 bytes. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The prompt is "›", "✎ edit ›" while editing, "[also #channel]". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Backspace removes a whole character. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Esc cancels an edit, else enters navigation at the newest message. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The composer sends text only, no slash commands. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Any Unicode can be typed. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- On Windows, emoji typed as two halves are not joined in the terminal client. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Links

- openchime:// links open inside the app; only http and https go to the browser. *(All clients)* — `composer/links_more_app`
- Only http and https link; trailing punctuation is left out. *(All clients)* — `composer/preview_spoilers_links_app`
- Labelled links need a one-line label; the address shows before opening. *(All clients)* — `composer/preview_spoilers_links_app`
- Links begin only after a space, bracket, line start or >!. *(All clients)* — `composer/markdown_app`
- Trailing punctuation is left out of a link; a closing bracket stays when the link opened it, so Wikipedia links work. *(All clients)* — `composer/preview_spoilers_links_app`
- A labelled link shows its real address while hovered. *(Desktop)* — `composer/links_more_app`
- Links open on release over the same link, not after a drag; labelled links ask first. *(Desktop)* — `composer/links_more_app`
- A labelled link's address tooltip is cut at 80 characters. *(Desktop)* — `composer/links_more_app`
- A labelled link's address shows while writing and hides once sent. *(Desktop)* — `composer/links_more_app`
- Bare http and https addresses and labelled links are clickable, also in tables; not under a covered spoiler. *(Desktop)* — `composer/preview_spoilers_links_app`
- A labelled link asks "Open this link? This link goes to <host>." with "Open link"; labelled permalinks open directly. *(Desktop)* — `composer/preview_spoilers_links_app`

### Rich text

- The composer shows formatting with markup hidden by default, or plain text with markup visible. *(All clients)* — `composer/rich_paste_app`
- Editing that breaks formatting is tidied, leaving no stray markup. *(Desktop)* — `composer/rich_more_app`
- Switching to plain text turns table cards into Markdown, in one undoable step. *(Desktop)* — `composer/rich_paste_app`
- Arrow keys skip hidden markup in one press. *(Desktop)* — `composer/rich_more_app`
- Deleting a formatted run's last letter removes its markup; deleting between two runs merges them. *(Desktop)* — `composer/rich_more_app`
- Formatting shows as you type. *(Desktop)* — `composer/rich_paste_app`
- Message input: Plain text or Rich text, applied live. *(Desktop)* — `composer/rich_paste_app`

### Sending

- Enter sends by default, or adds a line; Ctrl+Enter always sends and Shift+Enter always adds a line. *(All clients)* — `composer/sending_app`
- Send is disabled in archived channels or with nothing to send. *(Desktop)* — `composer/sending_app`
- Whitespace-only messages are not sent. *(Desktop)* — `composer/sending_app`
- Send posts the edit, reply or message and scrolls to the bottom. *(Desktop)* — `composer/sending_app`
- Send is ready with text or files, never in an archived channel. *(Desktop)* — `composer/sending_app`
- The Send / Send later button lights when there is something to send, each half separately on hover. *(Desktop)* — `composer/box_app`

### Toolbar

- Toolbar tooltips appear after 500 ms, naming the shortcut. *(Desktop)* — `composer/box_app`
- Formatting buttons: Bold (Ctrl+B), Italic (Ctrl+I), Strikethrough (Ctrl+Shift+X), Code (Ctrl+Shift+C), Quote (Ctrl+Shift+9), Bulleted list (Ctrl+Shift+8), Numbered list (Ctrl+Shift+7), Insert table. *(Desktop)* — `composer/formatting_app`
- Action buttons: Attach a file, Record a video message, Emoji, Mention someone, Hold to talk (Ctrl+Shift+Space), Free talk (Ctrl+Shift+T), Send, Send later, Insert a time. *(Desktop)* — `composer/toolbar_app`
- The formatting toolbar is hidden in plain-text mode. *(Desktop)* — `composer/rich_paste_app`
- Formatting icons are grouped inline then block; those that do not fit a narrow composer hide but keep their shortcuts. *(Desktop)* — `composer/box_app`
- Video message appears only with a camera; icons drop off on narrow windows so Send stays. *(Desktop)* — `composer/toolbar_app`
- The message box underlines each word it does not know, in English, with a dotted red line once the caret has left it. Never words with digits, mentions, channels, emoji, code or links. *(Desktop)* — `composer/spelling_app`
- Right-clicking an underlined word offers up to five suggestions, "Add to dictionary" and "Ignore"; a suggestion replaces the word, and Ctrl+Z puts it back. *(Desktop)* — `composer/spelling_app`
- "Add to dictionary" keeps the word in your own dictionary, synced to your other desktop clients; "Ignore" stops flagging it until the app closes. *(Desktop)* — `composer/spelling_app`
- Preferences > Messages > Check spelling turns it off and on; it is on at first. *(Desktop)* — `composer/spelling_app`
- Action buttons highlight on hover and show tooltips. *(Desktop)* — `composer/box_app`

### Pasting

- Pasting spreadsheet cells asks every time: Table, Image of the cells, or Text. *(Desktop)* — `composer/rich_paste_app`
- Pasted CRLF becomes one line break. *(Desktop)* — `composer/rich_paste_app`
- Image pastes the clipboard's own picture, or renders the cells to "pasted-table-<date>-<time>.png"; failure says to paste as a table. *(Desktop)* — `composer/paste_media_app`
- In plain-text mode a table pastes as Markdown. *(Desktop)* — `composer/rich_paste_app`
- The paste chooser's keys: Enter or Space choose, Esc pastes nothing, Left, Right and Tab move, anything else dismisses. *(Desktop)* — `composer/rich_paste_app`
- Declining "paste as snippet" pastes normally. *(Desktop)* — `composer/rich_paste_app`
- "Paste as image" takes the picture even when text came too. *(Desktop)* — `composer/paste_media_app`
- Pasted cells keep the links and bold of the clipboard's HTML. *(Desktop)* — `composer/paste_media_app`
- Pasting copied files attaches them. *(Desktop)* — `composer/paste_media_app`
- Pasting an image keeps a GIF animated; text on the clipboard wins. *(Desktop)* — `composer/paste_media_app`
- Ctrl+V pastes text, HTML and images without a permission prompt. *(Web)* — not tested: the browser client is not in the nightly yet

### Formatting

- Bold is *, italic _, strikethrough ~, code `. *(All clients)* — `composer/formatting_app`
- Every client and the server read formatting the same way; the message is never rewritten. *(All clients)* — `composer/markdown_app`
- Formatting: *bold*, **bold**, _italic_, ~strike~, `code`, ``` blocks, > quotes, - bullets, 1. lists, links, [label](https://...), tables, <time:...>, >!spoilers!<. *(All clients)* — `composer/markdown_app`
- Emphasis nests up to 6 deep; quotes and lists up to 3. *(All clients)* — `composer/markdown_app`
- "2 * 3 * 4" and a_variable_name stay literal; emphasis closes on its line. *(All clients)* — `composer/markdown_app`
- ~~x~~ and __x__ stay literal. *(All clients)* — `composer/markdown_app`
- A backslash escapes any formatting character, the pipe included. *(All clients)* — `composer/markdown_app`
- Code suppresses all markup. *(All clients)* — `composer/markdown_app`
- A bullet needs its space: "-1 degrees" is not a list. *(All clients)* — `composer/markdown_app`
- Unclosed markup stays literal. *(All clients)* — `composer/markdown_app`
- Pressing a format again removes it; a selection stays selected. *(Desktop)* — `composer/formatting_app`
- Formatting trims spaces from the selection and snaps a mid-word selection to whole words. *(Desktop)* — `composer/formatting_app`
- With no selection, formatting applies to the word at the caret, or arms the next characters typed. *(Desktop)* — `composer/formatting_app`
- Unformatting part of a run splits it; formatting a partly formatted range covers all of it. *(Desktop)* — `composer/rich_more_app`
- Multi-line selections are formatted line by line; quote and list buttons toggle every line, numbering 1., 2., 3. *(Desktop)* — `composer/formatting_app`
- A new line continues a list or quote; an empty item ends it. *(Desktop)* — `composer/formatting_app`
- Enter at the end of a formatted run leaves the formatting behind. *(Desktop)* — `composer/formatting_app`
- Typing at the edge of a formatted word extends it. *(Desktop)* — `composer/formatting_app`
- Bold, italic, strikethrough, code, links and quotes are rendered; inline markup is hidden; list and quote markers stay faint. *(Desktop)* — `composer/markdown_app`, `composer/rich_more_app`
- Messages show their markdown as written, with times local and mentions by name. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Keyboard

- Ctrl+Left, Ctrl+Right and Ctrl+Backspace move and delete by word. *(Desktop)* — `composer/formatting_app`
- Up and Down move by wrapped line; Home and End go to the start and end. *(Desktop)* — `composer/formatting_app`
- Ctrl+A, C, X, V, Z, and Ctrl+Shift+Z or Ctrl+Y work as expected; Shift with arrows extends the selection. *(Desktop)* — `composer/formatting_app`
- "When I press Enter": Send the message (default) or Start a new line; Ctrl+Enter always sends, Shift+Enter always breaks. *(Desktop)* — `composer/sending_app`

### Preview

- In preview the composer is read-only: Enter sends what is shown, Esc returns to editing. *(Desktop)* — `composer/preview_spoilers_links_app`
- Preview shows the message exactly as it will look, or "Nothing to preview yet." *(Desktop)* — `composer/preview_spoilers_links_app`
- A Preview/Edit toggle hides formatting buttons while previewing; it resets on switching conversation. *(Desktop)* — `composer/preview_spoilers_links_app`
- Ctrl+Shift+P previews the draft. *(Desktop)* — `composer/preview_spoilers_links_app`

### Table editor

- A new table starts 3 columns by 2 rows; editing a card copies it into the editor. *(Desktop)* — `composer/tables_app`
- Opening the editor closes other popups. *(Desktop)* — `composer/tables_limits_app`
- Typing updates the table live. *(Desktop)* — `composer/tables_app`
- Limits: "A table can have at most 200 rows." and "A table can have at most 20 columns." *(Desktop)* — `composer/tables_limits_app`
- Rows and columns can be removed with ×, keeping focus nearby; a stepper sets 1 to 20 columns. *(Desktop)* — `composer/tables_app`
- "Header row" turns a bold header on or off. *(Desktop)* — `composer/tables_app`
- Tab moves across cells, adding a row past the end; Enter moves down; Shift+Enter breaks a line; Ctrl+Enter saves; Esc cancels. *(Desktop)* — `composer/tables_app`
- Closing returns the keyboard to the composer. *(Desktop)* — `composer/tables_app`
- Trailing empty rows are dropped; an empty table says "The table is empty. Type something into a cell first." *(Desktop)* — `composer/tables_app`
- A too-large table says "This table is larger than a message can carry." *(Desktop)* — `composer/tables_limits_app`
- Saving replaces the card in place as one undo step. *(Desktop)* — `composer/tables_app`
- Cells show 4 lines, or 6 while editing; columns are at least 120 wide; the grid scrolls. *(Desktop)* — `composer/tables_limits_app`
- The editor shows "N columns × M rows". *(Desktop)* — `composer/tables_app`
- Each column has alignment buttons, its label and ×. *(Desktop)* — `composer/tables_app`
- The cell being edited is outlined and kept in view. *(Desktop)* — `composer/tables_limits_app`
- "Add row" and "Add column" hide at the limit; a hint reads "Tab: next cell · Enter: next row · Shift+Enter: new line". *(Desktop)* — `composer/tables_limits_app`
- Every editor control is exposed for accessibility. *(Desktop)* — `composer/tables_app`
- Table dialogs keep open on a refusal. *(Desktop)* — `composer/tables_limits_app`

### Channel links

- #channel links work only for channels you can reach; a # inside a URL is part of the URL. *(All clients)* — `composer/autocomplete_app`
- #channel follows the same rules; "C#" and Markdown headings are not references. *(All clients)* — `composer/autocomplete_app`
- #channels are styled like mentions only when they resolve. *(Desktop)* — `composer/autocomplete_app`
- #channel references are clickable, also in tables. *(Desktop)* — `composer/links_more_app`

### Input methods

- Input-method text is underlined at the caret, with the candidates beside it. *(Desktop)* — `composer/box_app`
- Input methods work in the browser, with composition and candidates. *(Web)* — not tested: the browser client is not in the nightly yet

## Threads

### Reply counts

- A message's reply count, last reply time and repliers update for everyone when a reply is posted or deleted. *(All clients)* — `threads/reply_counts`
- A reply updates its thread's reply count and repliers. *(All clients)* — `threads/reply_counts`
- Thread unread counts leave out your own, muted and blocked people's replies. *(All clients)* — `threads/reply_counts`
- A thread shows its most recent distinct repliers, up to a limit. *(All clients)* — `threads/reply_counts`
- Deleting a reply updates the thread's repliers; it stays counted, its placeholder kept in the thread. *(All clients)* — `threads/reply_counts`
- A thread shows its reply count, last reply time and up to 3 recent repliers; counts never go down from stale data. *(All clients)* — not asserted: the count, last reply and three repliers are asserted by `threads/reply_counts` and `threads/thread_pane_app`; a stale frame is a backfill's arriving behind a live one, a timing no flow can arrange, and the model's refusal of it is asserted by the unit suite (client_core test_thread_meta_live)
- Hovering a replier's face shows their name. *(Desktop)* — `threads/thread_pane_app`
- The thread row shows up to three faces, "N replies" and "Last reply <time>"; hovering says "View thread". *(Desktop)* — `threads/thread_pane_app`
- Threads show "↳ N replies: Ana, Ben, Cy". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Replying

- A person can reply in a thread, with attachments. *(All clients)* — `threads/replying`
- A thread reply can also be sent to the channel. *(All clients)* — `threads/replying`
- Thread replies appear in the thread, never in the channel's main scroll. *(All clients)* — `threads/replying`
- A reply also sent to the channel shows in both places. *(All clients)* — `threads/replying`
- A reply shows its attachments and "via" the AI client that posted it. *(All clients)* — `integrations/ai_clients`
- A refused reply is answered "reply rejected". *(All clients)* — `threads/replying`
- Replying to a reply threads under the first message. *(All clients)* — `threads/replying`
- Replying needs a live first message and the right to post. *(All clients)* — `threads/replying`
- A reply can carry everything a channel message can. *(All clients)* — `threads/replying`
- A person can reply in a thread, optionally also sending to the channel. *(All clients)* — `threads/replying`
- A reply also sent to the channel raises no second notification. *(All clients)* — `threads/replying`
- In a thread, the composer has "Also send to channel". *(Desktop)* — `threads/thread_pane_app`
- "Also send to channel" resets after every send. *(Desktop)* — `threads/thread_pane_app`
- The thread composer offers "Also send to #channel", reset per thread. *(Desktop)* — `threads/thread_pane_app`
- A reply also sent to the channel shows "replied to a thread: <first line>", which opens the thread. *(Desktop)* — `threads/thread_pane_app`
- Replies also in the channel show "↳ replied to a thread: <first words>". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Ctrl+T toggles "Also send to #channel", off after each send. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Enter in a thread replies there. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Following threads

- A person is in a thread if they wrote its first message or a live reply, followed it, or follow every thread in the conversation. *(Server)* — `threads/following`
- Unfollowing a thread outranks every other reason to be in it. *(Server)* — `threads/following`
- Deleting your reply takes you out of the thread unless something else keeps you in. *(Server)* — `threads/following`
- Each reply tells the recipient whether they are in that thread. *(All clients)* — `threads/following`
- Following or reading a thread syncs to all of the person's devices. *(All clients)* — `threads/following`
- A person can follow every thread in a conversation. *(All clients)* — `threads/following`
- A person can follow or unfollow one thread. *(All clients)* — `threads/following`
- A thread tells you whether you are in it. *(All clients)* — `threads/following`
- Following every thread changes neither the level nor the mute. *(All clients)* — `threads/following`
- Following one thread answers with the thread's summary. *(All clients)* — `threads/following`
- Unfollowing removes a thread from the Threads view at once. *(All clients)* — `threads/following`
- "Follow all threads": "Following every thread here." or "No longer following every thread here." *(Desktop)* — `threads/thread_pane_app`

### Opening a thread

- A person can open a thread and see its replies. *(All clients)* — `threads/opening`
- A thread that cannot be opened says "thread unavailable". *(All clients)* — `threads/opening`
- An opened thread shows each reply with its actions, polls and to-do lists, and says when it was cut short. *(All clients)* — `threads/opening`
- Replies show oldest first, without those hidden by a block. *(All clients)* — `threads/opening`
- A person can open and close a thread. *(All clients)* — `threads/opening`, `threads/thread_pane_app`
- The replies row under a message opens its thread. *(Desktop)* — `threads/thread_pane_app`
- Double-clicking a message with replies opens its thread. *(Desktop)* — `threads/thread_pane_app`
- The thread pane keeps its own scroll position. *(Desktop)* — `threads/thread_pane_app`
- Opening a thread at a reply scrolls to it and flashes it. *(Desktop)* — `threads/thread_jump_app`
- The menu offers "Reply in thread" or "Open thread"; a reply also in the channel opens its thread. *(Desktop)* — `threads/thread_pane_app`
- The thread pane has a "Thread" header with a jump-to-date button. *(Desktop)* — `threads/thread_pane_app`
- The parent shows on top, then "N replies" with who is typing, then replies or "No replies yet: reply below." *(Desktop)* — `threads/thread_pane_app`
- t on a reply also in the channel opens its thread. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Threads view

- A person can list threads, filtered. *(All clients)* — `threads/threads_list`
- The threads list shows each thread's channel, author, last reply, reply count, unread state, whether you follow it, and a preview. *(All clients)* — `threads/threads_list`
- The Threads view lists every thread you take part in, newest activity first, with reply and unread counts. *(All clients)* — `threads/threads_list`
- The Threads view can show unread threads only; a message without replies is not a thread. *(All clients)* — `threads/threads_list`
- The Threads view lists up to 100 threads you are in, all or unread. *(All clients)* — `threads/threads_list`
- The Threads view's Unread toggle asks the server again. *(Desktop)* — `threads/threads_view_app`
- Each thread has "Turn off replies" and "Mark as read". *(Desktop)* — `threads/threads_view_app`
- Opening a thread marks it read and opens it beside its channel. *(Desktop)* — `threads/threads_view_app`
- Threads reads "Threads — Conversations you are part of, wherever they are." *(Desktop)* — `threads/threads_view_app`
- "All threads" or "Unreads only". *(Desktop)* — `threads/threads_view_app`
- Empty states: "No unread replies" or "You are not in any threads yet". *(Desktop)* — `threads/threads_view_app`
- Cards show the place, last reply time, first author, preview, "N replies" and a "N new" pill, up to 32. *(Desktop)* — `threads/threads_view_app`
- A card's menu turns off replies or marks the thread read. *(Desktop)* — `threads/threads_view_app`
- Threads remembers its unread filter. *(Desktop)* — `threads/threads_view_app`

## Reactions and emoji

### Reactions

- Reactions are limited to 30 per 10 seconds; extra ones are refused. *(Server)* — `reactions/reacting`
- Up to 1,024 reactions are listed for a message. *(All clients)* — `reactions/reacting`
- A person can list who reacted to a message, and with what. *(All clients)* — `reactions/reacting`
- A person can add or remove an emoji reaction on a message. *(All clients)* — `reactions/reacting`
- Reactions over the limit are refused with "reaction rate exceeded". *(All clients)* — `reactions/reacting`
- Reaction changes reach every member. *(All clients)* — `reactions/reacting`
- Reactions from people you muted are left out, and yours are marked. *(All clients)* — `reactions/reactions_app`
- Anyone who can read a message can see who reacted with what. *(All clients)* — `reactions/reacting`
- A person can add or remove one of each emoji on any message they can read. *(All clients)* — `reactions/reacting`
- Reaction counts leave out people you muted. *(All clients)* — `reactions/reactions_app`
- Each person can add a given emoji once per message; adding it again does nothing. *(All clients)* — `reactions/reacting`
- "React to the newest message" picks the newest live message, not a call event. *(All clients)* — `reactions/react_newest_app`
- A person can react or unreact with an emoji up to 32 bytes. *(All clients)* — `reactions/reacting`
- Reaction counts update live; your own reactions are marked. *(All clients)* — `reactions/reactions_app`
- "Who reacted" lists each person and emoji, refreshing as reactions arrive. *(All clients)* — `reactions/reactions_app`
- An invalid reaction is refused with "that is not a valid reaction". *(All clients)* — `reactions/reacting`
- Reacting with an emoji you already used takes it back. *(All clients)* — `reactions/reactions_app`
- "Show" reveals a muted person's reaction in Who reacted. *(Desktop)* — `reactions/reactions_app`
- Clicking a reaction adds yours, or removes it; disabled while an encrypted conversation is locked. *(Desktop)* — `reactions/ended_dm_app`
- Reaction chips show emoji and count, highlighted when yours. *(Desktop)* — `reactions/reactions_app`
- The menu offers "Who reacted", opening the reactors pane. *(Desktop)* — `reactions/reactions_app`
- A muted person's reaction can be revealed one at a time with Show. *(Desktop)* — `reactions/reactions_app`
- Who reacted shows a chip per emoji with live counts, or "No reactions.", leaving out muted people. *(Desktop)* — `reactions/reactions_app`
- Picking an emoji toggles your reaction, on replies too. *(Desktop)* — `reactions/reactions_app`
- Reactions show as the emoji. *(Desktop)* — `reactions/reactions_app`
- Reactions show "emoji count", yours bracketed. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Who reacted folds a muted person's reactions, revealable by digit. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Digits reveal a muted person's reaction. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Custom emoji

- Aliases are limited per emoji and per workspace. *(Server)* — `reactions/custom_emoji`
- A person can list the workspace's custom emoji. *(All clients)* — `reactions/custom_emoji`
- A person can add a custom emoji from an uploaded image, with a name. *(All clients)* — `reactions/custom_emoji`
- A custom emoji can be renamed. *(All clients)* — `reactions/custom_emoji`
- A custom emoji can be deleted. *(All clients)* — `reactions/custom_emoji`
- Each custom emoji shows its name, who added it, when, and its aliases. *(All clients)* — `reactions/custom_emoji`
- Changes to custom emoji reach everyone connected. *(All clients)* — `reactions/custom_emoji`
- Custom emoji are listed by name, up to a limit. *(All clients)* — `reactions/custom_emoji`
- Emoji names are lowercased and use only a-z, 0-9, _, - and +. *(All clients)* — `reactions/custom_emoji`
- An emoji's image must be the adder's own finished image upload. *(All clients)* — `reactions/custom_emoji`
- A name already used, or kept as an old name, cannot be reused. *(All clients)* — `reactions/custom_emoji`
- Only an emoji's creator or an admin can delete or rename it; its old names go with a deletion. *(All clients)* — `reactions/custom_emoji`
- A renamed emoji keeps its old names as aliases, so old messages still show it. *(All clients)* — `reactions/custom_emoji`
- Names are up to 48 bytes; a workspace holds 512 emoji, each with up to 8 old names, 256 in all. *(All clients)* — `reactions/custom_emoji`
- A person can upload an image and add it as an emoji in one step, posting nothing ("emoji added"). *(All clients)* — `reactions/custom_emoji_app`
- Admin, Emoji deletes, after confirming, and renames custom emoji. *(Desktop)* — `reactions/custom_emoji_app`
- Custom emoji show inline as images; not yet loaded, as ":…:". *(Desktop)* — `reactions/custom_emoji_app`
- Admin, Custom emoji has a search box; Esc leaves it, Down, Enter or Tab move to the rows. *(Desktop)* — `reactions/custom_emoji_app`
- :name: in text shows the custom emoji; unknown names stay text. *(Desktop)* — `reactions/custom_emoji_app`
- The picker's Manage opens Admin, Custom emoji. *(Desktop)* — `reactions/custom_emoji_app`
- Custom emoji list by name with image, "Added by <person> on <date>" and old names. *(Desktop)* — `reactions/custom_emoji_app`
- Search narrows the list, or "No custom emoji match." *(Desktop)* — `reactions/custom_emoji_app`
- Only the creator and admins can rename or delete; the old name keeps working after a rename. *(Desktop)* — `reactions/custom_emoji_app`
- Delete asks "Delete :name:?"; messages show the name instead. *(Desktop)* — `reactions/custom_emoji_app`
- The list works from the keyboard; Delete asks about the selected row. *(Desktop)* — `reactions/custom_emoji_app`
- Empty: "No custom emoji yet. Workspace menu → Add custom emoji." *(Desktop)* — `reactions/custom_emoji_app`
- Add custom emoji takes a lower-case shortcode and a png, gif, jpg or webp image. *(Desktop)* — `reactions/custom_emoji_app`
- OPENCHIME_CUSTOM_EMOJI_ADD sets whether everyone or only owners and admins may add emoji. *(Operator)* — `reactions/emoji_who_adds`

### Emoji picker

- A shared emoji catalogue with shortcodes, keywords and categories makes a shortcode mean the same everywhere. *(All clients)* — `reactions/picker_app`
- Eight categories: Smileys, Gestures, People, Nature, Food, Activity, Objects, Symbols. *(All clients)* — `reactions/picker_app`
- Old shortcodes like :nerd:, :sun: and :check: still work; :+1: and :-1: are thumbs up and down. *(All clients)* — `reactions/picker_app`
- Emoji search matches the start of a shortcode or any keyword: "art" finds :art: but not :heart:. *(All clients)* — `reactions/picker_app`
- Six skin tones apply to people and body emoji. *(All clients)* — `reactions/picker_app`
- Frequently used shows 10 of the 24 tracked, custom emoji included, most recent first. *(All clients)* — not asserted: the ranking -- ten shown of twenty-four kept, custom emoji among them, the most recent first -- is the shared library's, asserted by the unit suite (the `emoji` suite, oca_emoji_usage_rank); `reactions/picker_app` shows the row, the latest first, in the app
- Your skin tone applies to every emoji that takes one. *(All clients)* — `reactions/picker_app`
- Clicking outside an emoji picker over a dialog closes the picker only. *(Desktop)* — `reactions/picker_app`
- The picker opens above the composer, or floats by the control that opened it. *(Desktop)* — `reactions/picker_app`
- Its title is "Emoji", "Add reaction", "Status emoji" or "Quick reaction". *(Desktop)* — `reactions/picker_app`
- The picker has a search box and six skin-tone swatches. *(Desktop)* — `reactions/picker_app`
- Frequently used comes first, in your tone; in a quick-reaction picker, without the workspace's own emoji. *(Desktop)* — `reactions/picker_app`
- "This workspace" shows custom emoji before the catalogue, with Manage. *(Desktop)* — `reactions/custom_emoji_app`
- Browsing shows categories; searching shows a flat list, or "No emoji match that." *(Desktop)* — `reactions/picker_app`
- Emoji use syncs per account and workspace. *(Desktop)* — `reactions/picker_app`
- The status picker opens with search focused. *(Desktop)* — `reactions/picker_app`
- The picker opens with search focused. *(Desktop)* — `reactions/picker_app`
- Choosing a skin tone keeps the picker open and saves the tone. *(Desktop)* — `reactions/picker_app`
- In the composer the emoji goes in at the caret. *(Desktop)* — `reactions/picker_app`
- Clicking outside closes it, returning focus. *(Desktop)* — `reactions/picker_app`
- Esc in the picker's search closes it. *(Desktop)* — `reactions/picker_app`
- r opens a searchable picker of "emoji :name:", or "(no matches)"; picking toggles your reaction. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Quick reactions

- Up to six quick reactions; by default +1, heart, joy, tada, eyes, cry; never empty. *(All clients)* — `reactions/reactions_app`, `reactions/picker_app`
- Slots keep their positions; choosing an emoji already in another slot swaps them. *(All clients)* — `reactions/picker_app`
- A skin-toned pick is stored as its base emoji. *(All clients)* — `reactions/picker_app`
- Each quick-reaction slot opens an emoji picker to set it; at least one must stay. *(Desktop)* — `reactions/picker_app`
- The message menu's quick-reaction row reacts at once. *(Desktop)* — `reactions/reactions_app`
- A default quick-reaction set works before any is chosen. *(Desktop)* — `reactions/reactions_app`
- Hovering a message shows up to six quick reactions; one press toggles; not on deleted or locked messages. *(Desktop)* — `reactions/ended_dm_app`
- The menu has a quick-reaction row and "More reactions", not in an ended encrypted DM. *(Desktop)* — `reactions/ended_dm_app`
- Preferences shows six quick-reaction slots; clicking one opens the picker, outlined while picking. *(Desktop)* — `reactions/picker_app`
- A filled slot shows × on hover; the last emoji cannot be cleared. *(Desktop)* — `reactions/picker_app`

## Polls, to-do lists, snippets, tables

### Polls

- A poll with no options is refused. *(Server)* — `structured/polls`
- Votes notify nobody. *(Server)* — `structured/polls`
- Up to 4,096 voters are listed for a poll. *(All clients)* — `structured/polls`
- When a poll's author edits it, everyone sees the new poll and keeps their own choices. *(All clients)* — `structured/poll_edits`
- A person can list a poll's voters. *(All clients)* — `structured/polls`
- Everyone sees a poll's tally; each person sees only their own choices. *(All clients)* — `structured/polls`
- A person can post a poll in a channel or a thread. *(All clients)* — `structured/polls`
- A poll can allow several choices, be anonymous, and close at a set time. *(All clients)* — `structured/polls`
- A person can vote in a poll. *(All clients)* — `structured/polls`
- Votes share the reaction limit; extra votes are refused with "vote rate exceeded". *(All clients)* — `structured/polls`
- A poll's author can edit its options, settings and closing time. *(All clients)* — `structured/poll_edits`
- A person's own choices show on all their devices. *(All clients)* — `structured/polls`
- Readers can see who voted for what, except in anonymous polls. *(All clients)* — `structured/polls`
- A poll has a question, 2 to 10 named options, no files, and an optional future closing time. *(All clients)* — `structured/polls`
- A poll can allow several choices and be anonymous; everyone sees the tally, voter count and their own choice. *(All clients)* — `structured/polls`
- A vote replaces your whole selection; an empty one withdraws it. *(All clients)* — `structured/polls`
- Votes are refused after closing, with too many picks, or unknown or repeated options. *(All clients)* — `structured/polls`
- Votes notify nobody; the new tally reaches the conversation. *(All clients)* — `structured/polls`
- The author can edit a poll until someone votes; after that, only its closing time. *(All clients)* — `structured/poll_edits`
- A person can post a poll in a channel or thread; options are up to 100 bytes; bad input is refused before sending. *(All clients)* — `structured/polls`
- Polls show tallies, voter count and your picks, including after reload. *(All clients)* — `structured/poll_card_app`
- A past deadline closes a poll. *(All clients)* — `structured/polls`
- Errors read invalid poll, "the poll has closed", or the poll already has votes. *(All clients)* — `structured/polls`
- Voting: a single-choice vote moves or is taken back; multiple choice toggles; closed polls take no votes. *(All clients)* — `structured/poll_card_app`
- Close poll now sets the deadline to now. *(All clients)* — `structured/poll_edits`
- Clicking an option votes, or withdraws the vote. *(Desktop)* — `structured/poll_card_app`
- "See who voted" shows the voters; the edit button reopens the poll composer. *(Desktop)* — `structured/poll_card_app`
- "Close poll now" closes a poll at once. *(Desktop)* — `structured/poll_card_app`
- A poll card shows each option's marker, count, percentage and bar, filled for your vote. *(Desktop)* — `structured/poll_card_app`
- "See who voted" appears on non-anonymous polls with votes; "Edit" on your own. *(Desktop)* — `structured/poll_card_app`
- "Create a poll" is offered only where polls exist and the conversation is not encrypted. *(Desktop)* — `structured/encrypted_app`
- A poll's footer reads "N votes · Multiple choice · Anonymous · Closes <when>" or "· Closed". *(Desktop)* — `structured/poll_card_app`
- Poll voters open in the side pane. *(Desktop)* — `structured/poll_card_app`
- Poll voters list each option "label · N" with who chose it, or "Nobody yet"; a gone poll says "This poll is no longer here." *(Desktop)* — `structured/poll_card_app`
- Polls show options with ( ) or [ ], counts, percentages and a footer. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Who voted shows "N votes", then option and name. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### To-do lists

- A change to a to-do list updates it for everyone in the conversation. *(All clients)* — `structured/todos`
- A to-do list shows each task's name, description, whether it is done, and who did it when. *(All clients)* — `structured/todos`
- A person can add a task to a to-do list. *(All clients)* — `structured/todos`
- A person can mark a task done or not done. *(All clients)* — `structured/todos`
- A person can rename a to-do list. *(All clients)* — `structured/todos`
- A message in list form becomes a to-do list with a title and tasks; duplicate or malformed tasks are refused. *(All clients)* — `structured/todos`
- Each task shows whether it is done, by whom and when, up to a task limit. *(All clients)* — `structured/todos`
- A message starting /todo becomes a to-do list, except in encrypted DMs or with a poll. *(All clients)* — `structured/encrypted_app`
- Anyone who can read a list can add tasks and mark them done; only its author renames it; archived channels are read-only. *(All clients)* — `structured/todos`
- A task needs a unique name within length limits; a full list refuses more. *(All clients)* — `structured/todos`
- Marking a task sets its state and records who and when; simultaneous marks agree. *(All clients)* — `structured/todos`
- Every list change reaches the conversation. *(All clients)* — `structured/todos`
- Tasks have names up to 250 bytes and descriptions up to 1000; a list holds 200, and tasks are only appended. *(All clients)* — `structured/todos`
- Each task shows who completed it and when. *(All clients)* — `structured/todos`
- Errors include "the list already has 200 tasks", a duplicate task, an invalid list, and lists that cannot be edited. *(All clients)* — `structured/todos`
- "/todo <title>" makes a list: each following line a task, "- " or "* " ignored, text after ": " the description. *(All clients)* — `structured/todos`
- Lists are refused without a title, over the limits, or with a task named twice. *(All clients)* — `structured/todos`
- Clicking a task's box marks it done or not done. *(Desktop)* — `structured/todo_card_app`
- "Add a task" asks for a unique task name and an optional description. *(Desktop)* — `structured/todo_card_app`
- Rename opens "Rename list" with the current title. *(Desktop)* — `structured/todo_card_app`
- A to-do card shows its title, Rename for its author, task checkboxes and descriptions, "done by <name>", "Add a task" and "N of M done". *(Desktop)* — `structured/todo_card_app`
- A to-do message shows as its card, not its /todo text. *(Desktop)* — `structured/todo_card_app`
- New to-do list takes a title and tasks one per line, "- " bullets and "name: description"; at most 200, no duplicates. *(Desktop)* — `structured/todo_card_app`
- To-do messages show as their list. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Mark a task by number, add "name: description", rename: "The list has no task N.", "That list is no longer here." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Mark, add and rename (author only); not in archived channels. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Snippets

- A snippet carries a title, a language and its text, up to a size limit. *(All clients)* — `structured/snippets_app`
- A snippet is your own text upload with a title and language. *(All clients)* — `structured/snippets_app`
- A long paste, over 40 lines or 4096 bytes, is offered as a snippet. *(All clients)* — `structured/snippets_app`
- A person can post text as a snippet with a title, default "Snippet", up to 120, and a language, up to 1 MiB; it says "snippet posted" (the desktop: "Posting the snippet…"). *(All clients)* — `structured/snippets_app`
- An oversized snippet is refused before sending. *(All clients)* — not asserted: no desktop snippet can reach it: its text comes from the message box, which holds 4,000 characters, or from a paste offered as a snippet only while under the 1 MB limit; the daemon's own refusal past OCW_SNIPPET_MAX_SIZE is at UPLOAD_BEGIN, before any bytes
- Snippets colour C, Python, JavaScript, shell, JSON, YAML, SQL and Go; others are plain. *(All clients)* — not asserted: the colouring is the shared lexer's, every language asserted by the unit suite (the `richtext` suite, oct_lex); `structured/snippets_app` shows a Python snippet coloured in the app
- Language names accept aliases like py, js, ts, sh, bash, yml, golang. *(All clients)* — not asserted: the shared lexer's (oct_lex_language), asserted by the unit suite (the `richtext` suite)
- Clicking a snippet card opens the whole snippet in a viewer. *(Desktop)* — `structured/snippets_app`
- A long paste offers to become a snippet: "Make it a snippet?"; declining pastes normally. *(Desktop)* — `structured/snippets_app`
- Create snippet takes a title and a language: Plain text, C, Python, JavaScript, Shell, JSON, YAML, SQL or Go; it says "A snippet can be at most 1 MB." *(Desktop)* — `structured/snippets_app`
- A snippet card shows its first lines, fetched only when on screen. *(Desktop)* — `structured/snippets_app`
- Snippets are syntax-coloured, tabs as four spaces. *(Desktop)* — `structured/snippets_app`
- A snippet card shows title · language and 5 coloured lines, or "loading…" or "preview unavailable"; clicking opens it. *(Desktop)* — `structured/snippets_app`
- The snippet viewer shows title, language, line numbers and highlighting, or "This snippet could not be loaded." *(Desktop)* — `structured/snippets_app`
- New snippet turns the message box's text into a snippet: "Open a conversation first." or "Write or paste the snippet's text in the message box first." *(Desktop)* — `structured/snippets_app`
- Copy a snippet ("Snippet copied." or "The snippet has not loaded yet."), copy source ("Source copied."), or save as a file. *(Desktop)* — `structured/snippets_app`
- The snippet viewer has Copy, Download and Close. *(Desktop)* — `structured/snippets_app`
- Its uploader can edit a snippet, from its card or the viewer, while they could edit a message; everyone then sees the new text and "(edited)", and no one else is offered Edit. *(Desktop)* — `structured/snippet_edit_app`
- A snippet of up to 2,000 characters is edited in a dialog, its title, language and text; a longer one's text is replaced by the clipboard's, whose size is shown, and an empty clipboard is refused: "The clipboard has no text: copy the new text first." *(Desktop)* — `structured/snippet_edit_app`
- Snippets and message source use Consolas. *(Desktop)* — `structured/snippets_app`
- Snippets show title, language and 3 lines; o opens the whole snippet. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The snippet viewer is line-numbered and coloured; j and k scroll, space pages, q closes. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Viewers: q or Esc close, j and k lines, Space and PgUp page, g top, G bottom. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Poll composer

- One card creates or edits a poll: question, options added one at a time, multiple choice, anonymous, and a deadline. *(Desktop)* — `structured/poll_composer_app`
- After a vote, options and settings lock: "People have voted, so only the question and the deadline can change." *(Desktop)* — `structured/poll_composer_app`
- Deadline times accept "15:45", "3:45 PM", "3:45pm", "3 pm" and "1545". *(Desktop)* — `structured/poll_composer_app`
- Saving only the question leaves the deadline as it was. *(Desktop)* — `structured/poll_composer_app`
- Deadline times show in the 12- or 24-hour format. *(Desktop)* — `structured/poll_composer_app`
- Adding an option focuses it, up to 10; removing shifts rows up, never below two. *(Desktop)* — `structured/poll_composer_app`
- Tab cycles through question, options and time; Enter moves down, adding an option at the last; Escape cancels. *(Desktop)* — `structured/poll_composer_app`
- Typing a time turns the deadline on; errors clear when their field changes. *(Desktop)* — `structured/poll_composer_app`
- Placeholders read "What do you want to ask?" and "Option 1" to "Option 10". *(Desktop)* — `structured/poll_composer_app`
- Too-long options are flagged at their row, not cut. *(Desktop)* — `structured/poll_composer_app`
- Only the author edits a poll; deleted polls cannot be edited. *(Desktop)* — `structured/poll_composer_app`
- The suggested deadline is this time tomorrow, rounded up to the half hour. *(Desktop)* — `structured/poll_composer_app`
- The card opens with the question selected. *(Desktop)* — `structured/poll_composer_app`
- The deadline calendar disables past days and keeps six weeks so it does not jump. *(Desktop)* — `structured/poll_composer_app`
- The deadline reads "No deadline: open until you close it.", "Closes <when>", "Closed <when>", or an error for a bad or past time. *(Desktop)* — `structured/poll_composer_app`
- Fields turn red for their error, accent when focused, flat when locked. *(Desktop)* — `structured/poll_composer_app`
- "Let people choose more than one" and "Anonymous: nobody can see who voted" are checkboxes. *(Desktop)* — `structured/poll_composer_app`
- Deadline chips "No deadline" and "Closes at"; Closes at focuses the time. *(Desktop)* — `structured/poll_composer_app`
- The time shows its zone: "Local time, UTC+H". *(Desktop)* — `structured/poll_composer_app`
- Every poll control has an accessible name. *(Desktop)* — `structured/poll_composer_app`
- Errors: "A poll needs a question.", "An option can be at most 100 characters.", "A poll needs at least two options.", "Type a time of day, such as 15:45.", "<when> has passed. Pick a time in the future." *(Desktop)* — `structured/poll_composer_app`
- Empty options are ignored. *(Desktop)* — `structured/poll_composer_app`
- Editing a poll that is gone says "That poll is no longer here." *(Desktop)* — `structured/poll_composer_app`
- A poll question goes through the broadcast check. *(Desktop)* — `structured/poll_composer_app`
- Failures say "The poll could not be posted." or "The poll could not be changed." *(Desktop)* — not asserted: neither can be reached: the client's post and edit fail only on input the card has already refused (no question, fewer than two options, an option over 100 bytes) or on running out of memory, so the card's own sentences are said instead, as `structured/poll_composer_app` asserts
- Buttons: Close poll now, Cancel, Post poll or Save. *(Desktop)* — `structured/poll_composer_app`

## Pins, saved, reminders, drafts, scheduled messages

### Pins

- A person can list a channel's pins, each with its author, time, who pinned it and when. *(All clients)* — `keep/pins`
- A person can pin and unpin a message. *(All clients)* — `keep/pins`
- Pinning and unpinning reach every member, with the time it was pinned. *(All clients)* — `keep/pins`
- Anyone who can read a channel sees its pins, newest first, with who pinned each. *(All clients)* — `keep/pins`
- Any member can pin or unpin any message in the channel; deleted messages cannot be pinned. *(All clients)* — `keep/pins`
- Pinning needs membership and is not available in encrypted DMs. *(All clients)* — `keep/pins`
- Pins are capped per channel; re-pinning keeps the original pinner. *(All clients)* — `keep/pins`
- Pins reach every member. *(All clients)* — `keep/pins`
- A channel holds at most 100 pins. *(All clients)* — `keep/pins`
- The pins list shows without loaded history, and tells loading from empty. *(All clients)* — `keep/pins`
- Each pin can be unpinned; clicking a pin jumps to the message and closes Pins. *(Desktop)* — `keep/pins_app`
- "Pinned by <name>" with a pin icon sits above a pinned message. *(Desktop)* — `keep/pins_app`
- The menu offers "Pin to channel" and "Unpin from channel", not in encrypted DMs. *(Desktop)* — `keep/pins_app`
- The Pins tab says "Nothing pinned yet. Pin a message from its ⋯ menu." *(Desktop)* — `keep/pins_app`
- Pin rows show author, time, text or file, "pinned by <name>" and Unpin; clicking jumps to the message. *(Desktop)* — `keep/pins_app`

### Scheduled messages

- Scheduled messages that fell due together are all sent promptly. *(Server)* — `keep/scheduled`
- Scheduled thread replies are posted into their thread when due. *(Server)* — `keep/scheduled`
- Scheduled messages are sent like any other message, one at a time. *(Server)* — `keep/scheduled`
- A scheduled message is never posted twice. *(Server)* — `keep/scheduled`
- A scheduled message that cannot be delivered is marked failed for its author. *(All clients)* — `keep/scheduled`
- A person can schedule a message for a channel or a thread at a set time. *(All clients)* — `keep/scheduled`
- A person can list their scheduled messages. *(All clients)* — `keep/scheduled`
- A person can cancel a scheduled message. *(All clients)* — `keep/scheduled`
- A person can change a scheduled message's time and text. *(All clients)* — `keep/scheduled`
- Each scheduled message shows its conversation, time, state and any failure reason. *(All clients)* — `keep/scheduled`
- Scheduling changes sync to all of the author's devices. *(All clients)* — `keep/scheduled`
- A person can schedule only in conversations they are in. *(All clients)* — `keep/scheduled`
- Scheduling is refused in encrypted DMs, and an empty scheduled message is refused. *(All clients)* — `keep/scheduled`
- The list shows pending and failed messages by send time; sent ones drop out. *(All clients)* — `keep/scheduled`
- Editing a failed scheduled message puts it back in the queue. *(All clients)* — `keep/scheduled`
- Another person's or an already-sent scheduled message cannot be edited or cancelled. *(All clients)* — `keep/scheduled`
- A scheduled message fails with "you are no longer in that conversation", "that channel was archived before it could be sent", or "the server could not deliver it". *(All clients)* — `keep/scheduled`
- A scheduled reply whose thread was deleted fails with "the message it replies to was deleted". *(All clients)* — `keep/scheduled`
- Failed scheduled messages are counted. *(All clients)* — `keep/scheduled`
- The app offers only times ahead; a time already due is sent at the server's next check. *(All clients)* — `keep/scheduled`
- The send button's other half opens the schedule menu. *(Desktop)* — `keep/send_later_app`
- Scheduling confirms "Scheduled for <when>. See Drafts, scheduled & sent." *(Desktop)* — `keep/send_later_app`
- Send later offers "In 30 minutes", "In 1 hour", "Tomorrow, 9:00" and "Custom date and time". *(Desktop)* — `keep/send_later_app`
- Send later works from New message, creating the conversation first. *(Desktop)* — `keep/send_later_app`
- Send later refuses too-long messages and unclosed spoilers. *(Desktop)* — `keep/send_later_app`
- Scheduling in an open thread schedules a reply. *(Desktop)* — `keep/send_later_app`
- Scheduled messages pass the broadcast check. *(Desktop)* — `keep/send_later_app`
- After scheduling, the box empties. *(Desktop)* — `keep/send_later_app`
- Times read like "Tuesday, September 15 at 9:00 AM". *(Desktop)* — `keep/send_later_app`
- The custom card opens on the first half hour at least 30 minutes away. *(Desktop)* — `keep/send_later_app`
- The calendar and 48 half-hour slots disable the past. *(Desktop)* — `keep/send_later_app`
- The card says "Sends <when>", or "That time has already passed. Pick a later one." *(Desktop)* — `keep/send_later_app`
- Choosing a day keeps the time if still ahead. *(Desktop)* — `keep/send_later_app`
- A custom send time in the past is refused. *(Desktop)* — `keep/send_later_app`
- Schedule and Insert validate first. *(Desktop)* — `keep/send_later_app`
- Scheduled messages are checked every 15 seconds. *(Operator)* — `keep/scheduled`

### Saved for later

- A person can save or unsave a message, optionally with a reminder time. *(All clients)* — `keep/saved`
- Saved items sync to all of the person's devices, privately. *(All clients)* — `keep/saved`
- The saved list shows each item's message, channel, author, when it was saved and its reminder. *(All clients)* — `keep/saved`
- Any message in a conversation you are in can be saved; encrypted DMs cannot. *(All clients)* — `keep/saved`
- Re-saving keeps the original save time. *(All clients)* — `keep/saved`
- The saved list is newest first; deleted messages and conversations you left drop out. *(All clients)* — `keep/saved`
- The Saved list holds up to 200 items. *(All clients)* — `keep/saved`
- Later filters by channel. *(Desktop)* — `keep/later_app`
- A saved row's reminder opens the reminder menu; its button unsaves; clicking it jumps to the message. *(Desktop)* — `keep/later_app`
- Saved messages show a band and a bookmark. *(Desktop)* — `keep/later_app`
- Save for later says "Saved to Later." *(Desktop)* — `keep/later_app`
- Later reads "Saved messages and your own to-dos. Only you can see this.", per conversation or all. *(Desktop)* — `keep/later_app`
- Empty: "Nothing to do. Save a message with ⋯ → Save for later, or add a to-do." *(Desktop)* — `keep/later_app`
- Rows show author, place, when saved, preview, Remove and the reminder ("Remind me" or its time). *(Desktop)* — `keep/later_app`
- Later lists channels with saved items, newest first: "Channels appear here once you save something in them." *(Desktop)* — `keep/later_app`

### Reminders

- Reminders fire within one check of their time. *(Server)* — `keep/saved`
- A reminder fires once, only if the message still exists and its owner is still in the conversation. *(Server)* — `keep/saved`
- A reminder pushes to its owner alone, never by mail. *(Server)* — not asserted: Push needs an enrolled box and the central stub recording what it is sent; the notifications suite covers push, this line with it. The reminder itself fires in keep/saved and keep/later_app.
- A reminder that comes due appears in the activity feed and sends a push, unless notifications are paused or quiet. *(All clients)* — `keep/saved`
- Re-saving sets a new reminder; 0 clears it. *(All clients)* — `keep/saved`
- A person can be reminded of a message at a time, saving it if needed; 0 clears the reminder. *(All clients)* — `keep/saved`
- A due reminder alerts once while connected and appears in Activity. *(All clients)* — `keep/saved`
- On a Monday, "Next Monday at 9:00" is a week away. *(All clients)* — `keep/later_app`
- A due reminder toasts "Reminder: a message you saved in #x." *(Desktop)* — `keep/later_app`
- Reminders: in 20 minutes, in 1 hour, tomorrow 9:00, next Monday 9:00, or a custom time like 14:30 or 2026-05-03 14:30. *(Desktop)* — `keep/later_app`
- Clearing says "Reminder cleared. The message stays saved."; a past time says "That is not a time to come…". *(Desktop)* — `keep/later_app`
- A set reminder shows "REMINDER: <when>" and Clear reminder. *(Desktop)* — `keep/later_app`
- Setting one says "Saved. You'll be reminded <when>." *(Desktop)* — `keep/later_app`
- To-do lists saved messages and your own to-dos together, open then done, each with a checkbox. *(Desktop)* — `keep/todo_app`
- "New to-do" adds one, with a due day and a reminder to choose. *(Desktop)* — `keep/todo_app`
- A to-do shows its due time and reminder; it can be edited or deleted. *(Desktop)* — `keep/todo_app`
- Checked off, a saved message or a to-do moves to Done, kept there for 30 days; unchecked, it is open again. *(Desktop)* — `keep/todo_app`
- A saved message shows "⏰ Reminder for <when>". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Remind me: In 20 minutes, In 1 hour, Tomorrow at 9:00, Next Monday at 9:00, At a time…, Clear reminder. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Typed times: "20m", "1h", "tomorrow", "monday", "14:30", "2026-05-03 14:30", "clear". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A due reminder shows once: "Reminder: a message you saved in #channel." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- "Not a time to come: try 20m, 1h, tomorrow, monday, 14:30 or clear." *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Drafts

- Each channel and thread keeps a draft; clearing the text deletes it. *(All clients)* — `keep/drafts`
- A draft can name its recipients before it has a conversation. *(All clients)* — `keep/drafts`
- Drafts sync to the person's other devices. *(All clients)* — `keep/drafts`
- A person can list their drafts. *(All clients)* — `keep/drafts`
- Clearing a draft deletes it on every device. *(All clients)* — `keep/drafts`
- A person can keep a draft in any conversation they can read, joined or not. *(All clients)* — `keep/drafts`
- Drafts are not kept in encrypted DMs. *(All clients)* — `keep/drafts_app`
- Each person has one draft in the New message pane, with its recipients. *(All clients)* — `keep/drafts`
- Drafts list newest first; drafts for private channels you left reappear when you return. *(All clients)* — `keep/drafts`
- Sending a reply clears that thread's draft. *(All clients)* — `keep/drafts`
- Sending a message clears that conversation's draft on every device. *(All clients)* — `keep/drafts`
- Drafts are up to 16 KiB. *(All clients)* — `keep/drafts`
- A New message draft keeps its recipients. *(All clients)* — `keep/drafts`
- Your own draft shows in your sidebar at once. *(All clients)* — `keep/drafts_app`
- Drafts deleted on another device while offline disappear on reconnect. *(All clients)* — `keep/drafts_app`
- Drafts and Sent has tabs: Drafts, Scheduled and Sent. *(Desktop)* — `keep/drafts_app`
- Sent lists your messages newest first. *(Desktop)* — `keep/drafts_app`
- The empty state offers to start a New message. *(Desktop)* — `keep/drafts_app`
- A scheduled row can be cancelled; a draft can be deleted after confirming. *(Desktop)* — `keep/send_later_app`
- Clicking a New message draft reopens it; an addressed draft opens its conversation. *(Desktop)* — `keep/drafts_app`
- Drafts save 2 seconds after typing stops; New message shows "Saved". *(Desktop)* — `keep/drafts_app`
- A draft from another device fills an empty composer you are not using. *(Desktop)* — `keep/drafts_app`
- Leaving or closing the window saves the draft at once. *(Desktop)* — `keep/drafts_app`
- Right-clicking a draft offers Open or "Delete draft", deleted at once with Undo. *(Desktop)* — `keep/drafts_app`
- An unchanged draft is not rewritten, and edits of a sent message are never drafts. *(Desktop)* — `keep/drafts_app`
- Drafts keep tables as Markdown; the sidebar marker updates on save. *(Desktop)* — `keep/drafts_app`
- Sending clears the conversation's draft and leaves preview. *(Desktop)* — `keep/drafts_app`
- Opening a conversation restores its draft, or clears the composer. *(Desktop)* — `keep/drafts_app`
- Rows show an icon, the destination or "New message (no recipients yet)", the time and a one-line excerpt. *(Desktop)* — `keep/drafts_app`
- The view reads "Drafts, scheduled & sent — Everything you have written but not said." with Drafts, Scheduled and Sent tabs and counts. *(Desktop)* — `keep/drafts_app`
- Empty Drafts: "Draft messages to send when you’re ready"; empty Scheduled: "Write now, send later"; both offer New Message. *(Desktop)* — `keep/drafts_app`
- Drafts show conversation, text, last edited and Delete. *(Desktop)* — `keep/drafts_app`
- Scheduled rows show the send time, failures with their reason, and Cancel. *(Desktop)* — `keep/send_later_app`
- Sent groups your messages by day, or "Nothing sent yet". *(Desktop)* — `keep/drafts_app`
- Open a draft's conversation, or New message for an unaddressed draft. *(Desktop)* — `keep/drafts_app`
- Deleting a draft says "Draft deleted." with Undo: "Draft restored." *(Desktop)* — `keep/drafts_app`
- Switching conversation saves the old draft and restores the new one's. *(Desktop)* — `keep/drafts_app`
- A conversation keeps up to ten named drafts beside the composer's, saved and loaded from the send button's menu. *(Desktop)* — `keep/drafts_app`
- A pencil marks a conversation with a draft. *(Desktop)* — `keep/drafts_app`
- Later lists my reminders, soonest first, with New reminder, Edit and Delete. *(Desktop)* — `keep/reminders_app`
- A reminder is for me, another person or a channel, at a time, once, daily, on weekdays, weekly or monthly. *(Desktop)* — `keep/reminders_app`
- "Remind someone…" on a message starts one with its text. *(Desktop)* — not tested: the message menu's other entries are tested elsewhere
- A reminder for someone else or a channel is posted by the workspace's sender; repeats follow the creator's time zone; one whose target left is removed and its creator told. *(Server)* — exception: no flow yet; `dbwriter` `test_reminders_for_others`

## Unread and read state

### Mark all read

- A person can mark everything read. *(All clients)* — `unread/mark_all_read`
- Mark all read moves every conversation to its newest message. *(All clients)* — `unread/mark_all_read`
- Mark all read clears at once, in one request. *(All clients)* — `unread/mark_all_read`
- Mark all read says "Marked N conversations read." or "Nothing unread." *(All clients)* — `unread/badges_app`
- Mark all read can ask first: "Mark N conversations as read?" *(Desktop)* — `unread/badges_app`

### Read position

- Read positions only move forward. *(Server)* — `unread/read_position`
- A person's read position in a channel is saved. *(All clients)* — `unread/read_position`
- A person's read position in a thread is saved. *(All clients)* — `unread/thread_read`
- Opening a thread marks its replies read; the thread's read position only moves forward. *(All clients)* — `unread/thread_read`
- History replayed at start is marked read, so a relaunch does not show everything unread. *(All clients)* — `unread/divider_app`
- The first visit to a conversation after a start shows "New" above what arrived while the app was closed. *(Desktop)* — `unread/divider_app`
- A person can mark a thread's replies read up to a message, or all. *(All clients)* — `unread/thread_read`
- Opening a conversation marks it read. *(All clients)* — `unread/read_position`, `unread/divider_app`
- With "Leave what I haven't seen unread", opening a conversation marks read only what has been on screen. *(Desktop)* — `unread/divider_app`
- The conversation on screen, scrolled to the end in the front window, is marked read; not while editing or previewing. *(Desktop)* — `unread/divider_app`

### Read receipts

- A member who joins while receipts are off never has that period's reading shown. *(Server)* — `unread/receipts`
- A person can share or stop sharing their read receipts. *(All clients)* — `unread/receipts`
- When both share receipts, members see how far others have read. *(All clients)* — `unread/receipts`
- The read-receipts choice syncs to all of the person's devices. *(All clients)* — `unread/receipts`
- A person can turn sharing receipts on or off; turning on never shows earlier reading. *(All clients)* — `unread/receipts`
- With receipts off for the workspace, nothing is shared; a person who turned theirs off still sees others'. *(All clients)* — `unread/receipts_off`
- Seen-by lists members who read up to a message, never yourself; nothing shows when receipts are off for the workspace. *(All clients)* — `unread/receipts_app`
- Turning off your receipts still lets you see others'. *(All clients)* — `unread/receipts`
- Notification settings have a switch for sharing read receipts. *(Desktop)* — `unread/receipts_app`
- "✓ Seen by" under the last message names up to 3, then "+N". *(Desktop)* — `unread/receipts_app`
- "Share my read receipts", or "Off for this workspace: nobody sees who has read what." *(Desktop)* — `unread/receipts_app`, `unread/receipts_off_app`
- "✓ seen by …" shows when the workspace has receipts on. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- OPENCHIME_READ_RECEIPTS off hides all reading; turned back on, receipts start from then. *(Operator)* — `unread/receipts_off`
- OPENCHIME_READ_RECEIPTS (on by default) decides whether members see who has read a message. *(Operator)* — `unread/receipts_off`

### Mark unread

- Marking unread needs read access to the channel. *(Server)* — `unread/mark_unread`
- Marking unread moves the read position on all of the person's devices. *(All clients)* — `unread/mark_unread`
- A person can set their read position anywhere, including back to the start. *(All clients)* — `unread/mark_unread`
- Marking unread is private to the person. *(All clients)* — `unread/mark_unread`
- A person can mark unread from a message, or the whole conversation, on every device. *(All clients)* — `unread/mark_unread`
- "Unread from here" moves the read position and the New line: "Marked unread." *(Desktop)* — `unread/divider_app`
- A conversation marked unread stays unread while focused. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Mark unread from here moves the read position. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Unread counts

- Unread counts follow notification levels, ignoring quiet hours and pauses: mutes silence, priority people break through, mentions-only counts mentions, keywords and broadcasts. *(Server)* — `unread/counts`
- Unread counts leave out your own messages, notices, deleted messages, muted people and blocked people. *(Server)* — `unread/read_position`
- Thread replies count in the Threads view, not the channel, unless also sent to the channel. *(All clients)* — `unread/thread_read`
- The Threads badge counts unread replies, rising at once except for muted people. *(All clients)* — `unread/badges_app`
- Each conversation counts unread messages from others since it was last read. *(All clients)* — `unread/read_position`
- Your own messages, Workspace notices and muted people never count. *(All clients)* — `unread/read_position`
- The number counts mentions, keywords and priority people; in a DM, every unread message. *(All clients)* — `unread/counts`
- Other unread shows as a dot; a muted conversation shows neither. *(All clients)* — `unread/badges_app`
- Before history loads, the server's unread count fills the badge. *(All clients)* — `unread/counts`, `unread/badges_app`
- Deleted messages are not counted. *(All clients)* — `unread/read_position`
- Badges count only what is about you; other unread is bold. *(Desktop)* — `unread/badges_app`
- The header shows "N unread · M elsewhere". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Counts show what is about you; other unread is bold. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Unread view

- The unread view shows all unread, unread DMs, or unread in channels set to everything. *(All clients)* — `unread/unread_view_app`
- Reading the unread view marks nothing read. *(All clients)* — `unread/unread_view_app`

### Jump to unread

- The header's "N new ↑" goes to the first unread message. *(Desktop)* — `unread/divider_app`
- A red "N new ↑" pill jumps to unread. *(Desktop)* — `unread/divider_app`
- Next and previous unread skip read conversations. *(Desktop)* — `unread/badges_app`

### Unread divider

- Sending your own message clears the unread divider. *(Desktop)* — `unread/divider_app`
- A red "New" rule marks the first unread message. *(Desktop)* — `unread/divider_app`
- Opening a conversation keeps "New" where the read marker was, then marks it read. *(Desktop)* — `unread/divider_app`

## Search

### Searching

- "Save as channel" on the search screen makes a search channel of what public channels say; "Save for me" makes one of everything you can read. *(Desktop)* — `search/search_channel_app`
- A search channel is in the sidebar with a magnifier, shows what its search finds, history included, and takes no messages. *(Desktop)* — `search/search_channel_app`
- A message posted that its search finds appears in it at once. *(All clients)* — `search/search_channel_app`
- Its maker can edit its search from its About tab; everyone in it is told the search changed. *(Desktop)* — `search/search_channel_app`
- A search channel shows no unread badge. *(Desktop)* — `search/search_channel_app`
- A personal search channel takes no second member, a search channel takes no archive or rename, and a person holds at most 20. *(Server)* — not asserted: the `netloop` suite drives each refusal over the wire
- Search is kept in step with every send, edit and delete. *(Server)* — `search/words`
- A snippet's title and first 64 KiB are searchable. *(Server)* — `search/snippets`
- Search takes words plus from:person, in:channel, has:kind, after and before dates, and a sort order. *(All clients)* — `search/filters`
- Search results come in pages. *(All clients)* — `search/paging`
- Search finds a snippet's title and text. *(All clients)* — `search/snippets`
- Search treats every word as a phrase and needs all of them; punctuation never breaks it. *(All clients)* — `search/words`
- Searching a person's name also finds mentions of them. *(All clients)* — `search/words`
- Search covers channels you can read, and leaves out deleted messages, call events, encrypted DMs and blocked people. *(All clients)* — `search/filters`
- Results come 50 to a page, newest, oldest or by relevance, steady while people post. *(All clients)* — `search/paging`
- Search can use filters alone, without words. *(All clients)* — `search/filters`
- Filters: from, in, a single conversation, has:file, has:image, has:video, has:link, after and before. *(All clients)* — `search/filters`
- A malformed query returns no results rather than an error. *(All clients)* — `search/words`
- Search never finds text hidden in a spoiler, for anyone. *(All clients)* — `search/words`
- Every client parses search the same way. *(All clients)* — not asserted: One parser (libs/octext, searchq) is linked by every client and the daemon, and the unit suite tests it; the terminal client is not in the nightly yet to show the second.
- after: and before: dates mean local midnight. *(All clients)* — `search/panel_app`
- Search covers the current conversation unless in: is typed. *(All clients)* — `search/field_app`
- A conversation can be left out of your search, on every device; in: still searches it. *(All clients)* — `search/search_exclude_app`
- An empty search does nothing. *(All clients)* — `search/field_app`
- The search field says "Search #name", "Search <names>", "Search messages", "Search files" or "Search people", by where you are. *(All clients)* — `search/field_app`

### Search results

- Each result shows its message, channel, author, time and a snippet. *(All clients)* — `search/words`, `search/field_app`
- Search also finds lines in call transcripts. *(All clients)* — `calls/transcripts`
- To-do lists in results show their current state. *(All clients)* — `search/snippets`
- Snippets show context, and never cut inside a spoiler. *(All clients)* — `search/words`
- An action's snippet is its action text. *(All clients)* — `search/words`
- Transcript results show only to the call's invitees. *(All clients)* — `calls/transcripts`
- "Load more" is offered while more results remain. *(All clients)* — `search/paging`, `search/panel_app`
- Search has a filter panel, "More" for the next page, and three sort buttons that rerun it. *(Desktop)* — `search/panel_app`
- "Search everywhere" widens a search limited to one conversation. *(Desktop)* — `search/field_app`
- Clicking a result opens the conversation at that message. *(Desktop)* — `search/field_app`
- The search field searches this conversation, everywhere, files or people, by view, and clears when the kind changes. *(Desktop)* — `search/field_app`
- The search box is centred, hides when too narrow, and has × to clear, keeping focus. *(Desktop)* — `search/field_app`
- The search field shows whenever the top bar does; date filters only with results. *(Desktop)* — `search/field_app`
- Filters write their operator into the query and search again; too long says "That filter does not fit the search. Shorten the words first." *(Desktop)* — `search/panel_app`
- "Messages from" lists Anyone then people; "Messages in" lists Anywhere then your channels. *(Desktop)* — `search/panel_app`
- Has toggles: file, link, image, video. *(Desktop)* — `search/panel_app`
- After, Before and On take YYYY-MM-DD: "Type the date as YYYY-MM-DD, for example 2026-03-04." *(Desktop)* — `search/panel_app`
- The filter panel works from the keyboard: Tab, Space, Enter and Esc. *(Desktop)* — `search/panel_app`
- Ctrl+F focuses search with its text selected; Enter searches; Tab goes to filters; Esc clears and returns to the composer. *(Desktop)* — `search/field_app`
- Files and People filter as you type. *(Desktop)* — `search/field_app`
- Filter chips read "From: <name> ▾" and "In: #<channel> ▾", outlined when set. *(Desktop)* — `search/panel_app`
- The count reads "Type a query and press Enter.", "No matches for “…”.", or "N results for “…”, more below". *(Desktop)* — `search/field_app`
- Order is Newest, Oldest or Best match, kept for next time. *(Desktop)* — `search/panel_app`
- "Filters: …" says how the query was understood. *(Desktop)* — `search/panel_app`
- Results show author with Agent tag, channel, time, and the snippet with the query highlighted. *(Desktop)* — `search/field_app`
- "Load more results" appears while more remain; results scroll. *(Desktop)* — `search/panel_app`
- Search hits are highlighted. *(Desktop)* — `search/field_app`
- Search has Messages, Files, Channels and People tabs, filled by one query, each with its count. *(Desktop)* — `search/search_tabs_app`
- A file found opens its message; a channel opens, joined first; a person opens their profile. *(Desktop)* — `search/search_tabs_app`
- No search tab shows anything the searcher cannot read or join. *(All clients)* — `search/search_tabs_app`
- Results read "N results for "q"", each "#channel HH:MM user:" and snippet; Ctrl+O cycles the order. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Ctrl+O re-runs the search in the next order. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Search indexing

- Words only inside spoilers are not found. *(Server)* — `search/words`

### Search filters

- Filters: from:, in:, has: (file, link, image, video), before:, after:, on:, with quoted values. *(All clients)* — `search/filters`
- Filters also: has:reaction, has:pin, is:thread, is:saved, and during: a year, month or day. *(All clients)* — `search/filters`
- A query is never rejected; unknown has: values become search text. *(All clients)* — `search/words`
- Dates mean your local day; before 1970 is refused. *(All clients)* — `search/panel_app`
- The client shows how it read the query. *(Desktop)* — `search/panel_app`
- The panel sets one filter, keeping the rest; values with " are refused. *(Desktop)* — `search/panel_app`

## Notifications, mute, block, do-not-disturb, email, push

### Mobile push

- People away from the app get a push notification that carries no message content. *(Server)* — `notifications/push`
- Push goes to members other than the author, by their level and do-not-disturb, except in demo mode. *(Server)* — `notifications/who`
- An empty push token is refused. *(Server)* — `notifications/push`
- A device token central reports as stale is removed. *(Server)* — `notifications/push`
- Push goes through central's gateway, carrying only the platform, device token and conversation, never names or content. *(Server)* — `notifications/push`
- Push goes to members other than the author, with a device registered, not removed, and not blocking the author. *(Server)* — `notifications/push`
- Invalid tokens are left out, and nothing is sent when nobody would be woken. *(Server)* — `notifications/push`
- Push never slows the server; past its queue limits, notifications are dropped. *(Server)* — not asserted: The queue holds 4,096; reaching it needs central to stall for that many messages, which the nightly's central does not. Push is sent from its own thread (notifications/push shows the sends).
- Queued pushes are sent before shutdown. *(Server)* — `notifications/push`
- A device can register for push with its platform and token; an invalid token is refused. *(All clients)* — `notifications/push`
- A device can unregister from push. *(All clients)* — `notifications/push`
- Push tokens can be for APNs or FCM; re-registering refreshes one. *(All clients)* — `notifications/push`
- A device unregisters at sign-out or token rotation. *(All clients)* — not asserted: Push tokens are the mobile clients', which are not in the nightly; the desktop registers none. Unregistering is shown on the wire (notifications/push).
- Push works on Android (FCM) and Apple (APNs). *(All clients)* — `notifications/push`
- Push tokens are up to 511 bytes; an invalid one says "this device could not be registered for notifications". *(All clients)* — `notifications/push`
- Without enrollment there is no push gateway, and nothing is sent. *(Operator)* — `notifications/push`
- OPENCHIME_PUSH and OPENCHIME_PUSH_URL start push once enrollment is active. *(Operator)* — `notifications/push`
- OPENCHIME_PUSH (off by default) sends contentless push through the OpenChime services; OPENCHIME_PUSH_URL sends it elsewhere and turns it on. *(Operator)* — `notifications/push`

### Pausing notifications

- A pause ends by the clock, and others see the change. *(Server)* — `notifications/pause`
- A pause whose end has passed reads as no pause. *(Server)* — `notifications/pause`
- A notification pause outlives the session that set it. *(All clients)* — `notifications/pause`
- A person can pause notifications for a number of minutes. *(All clients)* — `notifications/pause`
- A pause lasts up to a week; 0 ends it. *(All clients)* — `notifications/pause`
- A pause reaches all your devices with its end time. *(All clients)* — `notifications/pause`
- "Until tomorrow" in pause and mute menus means 09:00 the next day. *(All clients)* — `notifications/pause_app`
- Pause for 30 minutes, 1 hour, 2 hours or until tomorrow 9:00; Resume says "Notifications resumed." *(Desktop)* — `notifications/pause_app`
- Custom picks a half-hour slot: "Notifications paused until <time>." *(Desktop)* — `notifications/pause_app`
- The Pause flyout has Resume, 30 minutes, 1 hour, 2 hours, Until tomorrow, Custom… and Set a notification schedule. *(Desktop)* — `notifications/pause_app`
- Paused notifications show "Paused until <time>". *(Desktop)* — `notifications/pause_app`

### Muting people

- Nothing from a muted person is pushed, including call invitations. *(Server)* — `notifications/who`
- Reaction counts leave out the reactions of people you muted. *(All clients)* — `notifications/people`
- A person can mute someone; their notifications and reactions are hidden. *(All clients)* — `notifications/people`
- The muted person is never told. *(All clients)* — `notifications/people`
- You cannot mute yourself or the Workspace sender; the muted list is capped. *(All clients)* — `notifications/people`
- Muting someone stops their messages notifying and counting unread on every device; up to 256. *(All clients)* — `notifications/people`
- "Muted people" takes names; removing one unmutes; "Nobody is muted now." *(Desktop)* — `notifications/lists_app`
- Changing who is muted refolds their messages and refreshes unread counts. *(Desktop)* — `notifications/lists_app`
- A muted person's messages fold to "Message from a muted person" until revealed one at a time. *(Desktop)* — `notifications/lists_app`
- The menu mutes or unmutes the author: "Muted. Their messages stay folded away and no longer notify you." *(Desktop)* — `notifications/lists_app`
- Muted people lists them, or "None: mute someone from their profile or a message of theirs.", with Edit. *(Desktop)* — `notifications/lists_app`
- A muted person's messages fold: "Message from a muted person (z to show)". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Thread notifications

- Replies notify the thread's participants, unless a demo limit forbids push. *(Server)* — `notifications/who`
- A reply in a thread you are in can notify you, judged on its full text, following the same rules as other notifications. *(All clients)* — `notifications/activity_app`
- Thread replies notify as "<channel>: thread", unless that thread is open in front. *(Desktop)* — `notifications/activity_app`

### Blocking

- Blocking yourself, nobody, or the Workspace sender is ignored. *(Server)* — `notifications/blocks`
- Blocking and unblocking are audited as moderation. *(Server)* — `notifications/blocks`
- In a DM, a blocked person's message is withheld from the blocker. *(Server)* — `notifications/blocks`
- A person can block or unblock someone. *(All clients)* — `notifications/blocks`
- The block list syncs to all of the blocker's devices; the blocked person is not told. *(All clients)* — `notifications/blocks`
- Muted people, blocked people and who may DM the person sync to all their devices. *(All clients)* — `notifications/people`
- A blocked person cannot start a direct conversation with you. *(All clients)* — `notifications/blocks`
- A blocked person's messages in shared conversations are hidden from you; unblocking does not bring them back. *(All clients)* — `notifications/blocks`
- Refusals for a block or for DM privacy look the same, so neither is revealed. *(All clients)* — `notifications/blocks`
- Blocks do not affect channels; muting is the tool there. *(All clients)* — `notifications/blocks`
- Blocked people's messages never appear in history. *(All clients)* — `notifications/blocks`
- "Blocked people" takes names; removing one unblocks; "Nobody is blocked now." *(Desktop)* — `notifications/lists_app`
- The menu blocks or unblocks the author: "Blocked. They can't start a conversation with you, and you won't get their direct messages." *(Desktop)* — `notifications/lists_app`
- Blocked people lists them, or "None: block someone from their profile or a message of theirs.", with Edit. *(Desktop)* — `notifications/lists_app`
- "Blocked people" lists "Unblock <name>". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Block and unblock from menus. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Who may DM you

- A person chooses whether anyone or nobody may start a DM with them. *(All clients)* — `notifications/blocks`
- With DMs set to nobody, new direct conversations naming you are refused; existing ones stand. *(All clients)* — `notifications/blocks`
- A refused DM says "you can't start a conversation with this person", never why. *(All clients)* — `notifications/blocks`
- A switch chooses who may start a DM with you, confirmed by a toast. *(Desktop)* — `notifications/lists_app`
- Direct messages says who may start one, with "Allow anyone" or "Allow nobody". *(Desktop)* — `notifications/lists_app`
- "Who can start a DM with you" toggles anyone or nobody. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Activity feed

- The activity feed lists mentions, replies, reactions and reminders, filtered to what involves the person by default. *(All clients)* — `notifications/feed`
- The involved feed holds mentions of you by name, keyword or group, broadcasts, reactions to and replies under your messages, summaries made for you, and your reminders. *(All clients)* — `notifications/feed`
- The feed leaves out your own actions, deleted messages, muted people, blocked people and conversations you left. *(All clients)* — `notifications/feed`
- Mentions of you in public channels you have not joined appear in the feed. *(All clients)* — `notifications/feed`
- Opening the feed marks it seen. *(All clients)* — `notifications/feed`
- Activity filters: involved (default), all unread, DMs, channels. *(All clients)* — `notifications/feed`
- Entries are mentions, reactions, replies, unread, summaries and reminders, with who, when and text; up to 200. *(All clients)* — `notifications/feed`
- Activity's tabs refetch only when they ask something different. *(Desktop)* — `notifications/activity_app`
- Activity filters by who: Anyone, People or Agents, with any kind. *(Desktop)* — `integrations/agent_activity_app`
- Clicking an entry jumps to the message, keeping Activity open; a summary notice opens the summary. *(Desktop)* — `notifications/activity_app`
- Activity lists in the second column; clicking an item opens the conversation there. *(Desktop)* — `notifications/activity_app`
- Filters: All, Mentions, Reactions, Threads, Unreads, DMs, Channels. *(Desktop)* — `notifications/activity_app`
- Items show who, when, "Mention", "Reaction", "Unread", "Reminder" or "Thread in #channel", and the text; new ones have an accent bar. *(Desktop)* — `notifications/activity_app`
- Empty: "Nothing unread here. You are all caught up.", "Nothing of that kind.", or "Nothing yet. Mentions, reactions to your messages and replies to your threads land here." *(Desktop)* — `notifications/activity_app`

### Muting conversations

- A timed mute ends when its time runs out. *(Server)* — `notifications/levels`
- A person can mute a conversation, optionally for a number of minutes. *(All clients)* — `notifications/levels`
- A timed mute that has ended shows as unmuted on all the person's devices. *(All clients)* — `notifications/levels`
- A mute can last indefinitely or up to a week; unmuting clears both. *(All clients)* — `notifications/levels`, `notifications/mute_app`
- Muted conversations are dim with no badge. *(Desktop)* — `notifications/mute_app`
- Mute for 30 minutes, 1 hour, 2 hours, until tomorrow 9:00, or "Until I turn it back on". *(Desktop)* — `notifications/mute_app`
- Mute for 30 minutes, 1 hour, 2 hours, until tomorrow, or until turned back on. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Call notifications

- Call invitations reach invitees' phones when their notification settings allow, treated as a mention. *(Server)* — not asserted: Needs a call; the calls suite covers call invitations.
- A call invitation pushes to the invitee alone as a mention; mutes, schedules and pauses still silence it. *(Server)* — not asserted: Needs a call; the calls suite covers call invitations.
- An invitation already taken, declined or ended is not shown. *(All clients)* — not asserted: Needs a call; the calls suite covers call invitations.
- Call invitations notify "<who> is calling in <conversation>" and flash the taskbar. *(Desktop)* — not asserted: Needs a call; the calls suite covers call invitations.
- A call invitation toasts with Join, Decline and the call sound. *(Desktop)* — not asserted: Needs a call; the calls suite covers call invitations.
- Incoming calls raise a system notification with Join, Decline and the call sound, or an in-app notice. *(Desktop)* — not asserted: Needs a call; the calls suite covers call invitations.

### Notification schedule

- With no workspace default, a member without a schedule of their own is never quiet. *(Server)* — `notifications/schedule`
- Others see do-not-disturb change by the clock, within a minute, or at once when the person changes it. *(Server)* — `notifications/pause`
- Quiet hours follow the recipient's own clock and weekday, and wrap past midnight. *(Server)* — `notifications/schedule`
- A person's time zone is used for their quiet hours. *(All clients)* — `notifications/schedule`
- A person sets a notification schedule: a mode, their time zone, and hours for each day. *(All clients)* — `notifications/schedule`
- A schedule change reaches all the person's devices and changes how others see their do-not-disturb. *(All clients)* — `notifications/schedule`
- A custom schedule has its own window for each weekday. *(All clients)* — `notifications/schedule`
- A schedule is replaced whole, or set back to the workspace default. *(All clients)* — `notifications/schedule`
- Each device sends its time zone when it connects, for quiet hours. *(All clients)* — `notifications/schedule_app`
- Each connection sends the device's UTC offset, so quiet hours follow travel and daylight saving. *(All clients)* — `notifications/schedule`
- Allowed hours are off, every day, weekdays or custom per day, or follow the workspace default where it has one. *(All clients)* — `notifications/schedule`
- A day without hours is off. *(All clients)* — `notifications/schedule`
- The schedule is saved with this machine's UTC offset. *(All clients)* — `notifications/schedule_app`
- Quiet hours wrap midnight and follow per-day schedules. *(All clients)* — `notifications/schedule`
- Your UTC offset follows daylight saving, so quiet hours use your own day. *(All clients)* — `notifications/schedule_app`
- Allowed hours may wrap midnight. *(All clients)* — `notifications/schedule`
- Modes: off, weekdays (weekends quiet), custom per day, or one daily window, on your local time. *(All clients)* — `notifications/schedule`
- Times are picked in half-hour slots. *(Desktop)* — `notifications/schedule_app`
- Schedule changes apply at once; there is no Save. *(Desktop)* — `notifications/schedule_app`
- A "use default" button returns to the workspace's schedule. *(Desktop)* — `notifications/schedule_app`
- Four modes; the first choice starts at 08:00–22:00; Custom starts Monday to Friday 09:00–17:00. *(Desktop)* — `notifications/schedule_app`
- Each day has its own on switch and times. *(Desktop)* — `notifications/schedule_app`
- Schedule: Any time, Every day, Weekdays or Custom. *(Desktop)* — `notifications/schedule_app`
- Following the workspace: "Workspace default. Change it to make it your own."; else "Your own." with "Use the workspace default". *(Desktop)* — `notifications/schedule_app`
- Every day and Weekdays take one time range; Custom takes one per day, Monday first, new days at 09:00–17:00. *(Desktop)* — `notifications/schedule_app`
- Hours are typed as HH:MM. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Do not disturb takes "HH:MM HH:MM", "off", or "default". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A person who never set a schedule follows the workspace default, OPENCHIME_DEFAULT_QUIET_HOURS. *(Operator)* — `notifications/schedule`
- OPENCHIME_DEFAULT_QUIET_HOURS is "everyday" or "weekdays" with HH:MM-HH:MM, in each member's local time; a malformed value refuses start. *(Operator)* — `notifications/schedule`
- Old quiet-hours windows were converted to schedules on upgrade. *(Operator)* — not asserted: A one-time conversion of databases from before schedules, run as such a database is first opened; the nightly starts from new databases.

### Keyword alerts

- Keywords match whole words or phrases in your channels, not in your own messages, spoilers or encrypted DMs, nor where you were already mentioned. *(Server)* — `notifications/keywords`
- Keyword and priority-people settings sync to all of the person's devices. *(All clients)* — `notifications/keywords`
- A person can set keyword alerts, up to a number of terms, each with a length limit. *(All clients)* — `notifications/keywords`
- Keywords also alert in thread replies. *(All clients)* — `notifications/keywords`
- Keywords are replaced whole and match regardless of case. *(All clients)* — `notifications/keywords`
- Keyword highlighting and keyword notifications always agree. *(All clients)* — `notifications/lists_app`
- Up to 64 keywords of up to 63 bytes, and up to 64 priority people. *(All clients)* — `notifications/keywords`
- Keywords and group handles count as mentions. *(All clients)* — `notifications/who`
- Keywords match whole words, any case; "deploy" does not match "deployment". *(All clients)* — `notifications/keywords`
- Keywords inside spoilers do not alert. *(All clients)* — `notifications/keywords`
- "My keywords" takes a comma-separated list, confirmed "Keywords saved." or "Keywords cleared." *(Desktop)* — `notifications/lists_app`
- Your keywords are highlighted in messages. *(Desktop)* — `notifications/lists_app`
- My keywords lists them, or "None: messages containing a keyword notify you like a mention.", with Edit. *(Desktop)* — `notifications/lists_app`

### Notification levels

- A person sets a default notification level. *(All clients)* — `notifications/levels`
- A person sets a notification level per conversation. *(All clients)* — `notifications/levels`
- A person can list their notification settings. *(All clients)* — `notifications/levels`
- Notification settings sync to all of the person's devices: levels, mutes, followed threads and the default. *(All clients)* — `notifications/levels`
- A refused notification setting says "notify pref error". *(All clients)* — `notifications/levels`
- All notification settings arrive in one answer. *(All clients)* — `notifications/levels`
- A level can be set for any conversation you can read; changing it never unmutes. *(All clients)* — `notifications/levels`
- The default level applies to conversations without their own. *(All clients)* — `notifications/levels`
- Levels are all, mentions or none, per conversation, with a default for the rest. *(All clients)* — `notifications/levels`
- A channel created mid-session starts at the default level. *(All clients)* — `notifications/mute_app`
- Level chips per conversation, plus a default. *(Desktop)* — `notifications/schedule_app`
- Per-conversation levels open the notifications sheet, saving Preferences. *(Desktop)* — `notifications/schedule_app`
- Default for all channels: All, Mentions or None: "Channels listed below override this."; each channel has its own. *(Desktop)* — `notifications/schedule_app`
- The menu sets All messages, Mentions only or Nothing, and "Follow all threads". *(Desktop)* — `notifications/mute_app`
- Set all, mentions or none, and follow threads. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Priority people

- A person can name priority people, up to a limit, whose messages break through. *(All clients)* — `notifications/keywords`
- Priority people are replaced whole; yourself and unknown people are ignored. *(All clients)* — `notifications/keywords`
- "Priority people" takes names; an unknown one says "No such person: …". *(Desktop)* — `notifications/lists_app`
- Priority people lists them, or "None: they reach you through a level and a pause, never a mute.", with Edit. *(Desktop)* — `notifications/lists_app`

### Who is notified

- One rule decides notifications for push and clients: mutes, muted authors, priority people, levels, mentions, keywords, thread replies, schedule and pause. *(Server)* — `notifications/who`
- Personal mentions and @here, @channel and @everyone count as mentions. *(Server)* — `notifications/who`
- A keyword match counts as a mention for the person whose keyword matched. *(Server)* — `notifications/who`
- A reply notifies the thread's participants at the mentions level. *(Server)* — `notifications/who`
- Your own messages never notify; muted conversations and authors never; priority people always; quiet hours silence; All, Mentions or None decide the rest. *(All clients)* — `notifications/who`

### Email into the workspace

- The channel's About tab has Email: Turn on makes the channel's address, for its managers, admins and owners. *(Desktop)* — `notifications/mail_in_app`
- The address has Copy, Make a new address and Turn off, and who may write: Anyone, Members or A list. *(Desktop)* — `notifications/mail_in_app`
- Email sent to it is posted in the channel under the sender's name, the subject in bold, with its attachments. *(All clients)* — `notifications/mail_in_app`
- "Forward email to OpenChime" in Preferences gives an address of your own; what it gets comes to your notes to self. *(Desktop)* — `notifications/mail_in_app`
- An email address typed in New message is offered "by email" and opens a private channel with that person. *(Desktop)* — `notifications/mail_in_app`
- Their answers are posted under their name and address, without what they quote. *(All clients)* — `notifications/mail_in_app`
- An old address works for a day after a new one is made. *(Server)* — not asserted: the `mail_in` suite, on a held clock.
- A sender counts as proved only by the configured mail server or central. *(Server)* — not asserted: the `mail_in` suite.
- Mail over 10 MiB or 20 attachments is refused whole. *(Server)* — not asserted: the `mail_in` suite.
- Mail comes from a webhook, a mailbox or the OpenChime services. *(Operator)* — not asserted: The webhook is the flow's; the others are the `imap` suite's and the `mail_in` suite's.

### Email settings

- "Email me about unread mentions and messages": Off, 10 min, 30 min (the workspace's default), 1 hour or 4 hours. *(Desktop)* — `notifications/email_app`
- "Email me a digest": Off (default), Weekdays, Every day or Mondays, with a time once it is on. *(Desktop)* — `notifications/email_app`
- "Email me about a new device" is on unless turned off. *(Desktop)* — `notifications/email_app`
- Email settings are saved with Preferences and shown on the person's other devices. *(Desktop)* — `notifications/email_app`
- Where the server sends no email, or the workspace has a kind off, the row says so in place of its choices. *(Desktop)* — `notifications/email_app`
- Admin's Email tab shows the workspace's email settings, read-only. *(Desktop)* — `notifications/email_app`
- A mention or direct message unread after the person's delay is emailed, at most once per conversation per delay, and never with what was written. *(Server)* — not asserted: the `email` suite, on a held clock.
- A digest lists unread mentions, direct messages and starred channels at the person's time; an empty one is not sent. *(Server)* — not asserted: the `email` suite.
- A sign-in on a device the account has not used in 90 days is emailed to its owner. *(Server)* — not asserted: the `email` suite.
- With the operator's own mail server, an address is asked once before it is mailed, and can stop it from any email. *(Server)* — not asserted: the `email` suite.
- "Email settings" edits the email settings as one line. *(Terminal)* — not asserted: The terminal client is not in the nightly; the line is the `client_core` suite's.

### Desktop notifications

- Of a new batch of messages, the newest that should notify is shown, with sound and taskbar flash for mentions, keywords and priority people. *(All clients)* — `notifications/desktop_app`
- Deleted messages, your own, and call events never notify; a missed call does not notify again. *(All clients)* — `notifications/desktop_app`
- Quiet hours and pauses silence notifications per workspace. *(All clients)* — `notifications/desktop_app`, `notifications/workspaces_app`
- No notification for the conversation open in the front window. *(Desktop)* — `notifications/desktop_app`
- Notifications follow the shared rules: mute wins, priority people break through, keywords count as mentions. *(Desktop)* — `notifications/desktop_app`
- Each workspace's quiet hours and pause silence its own notifications. *(Desktop)* — `notifications/workspaces_app`
- A notification shows the sender and preview, or "N new messages", with the channel and the workspace when not on screen. *(Desktop)* — `notifications/desktop_app`, `notifications/workspaces_app`
- Mentions, keywords, priority people and DMs have their own sound. *(Desktop)* — `notifications/desktop_app`
- The taskbar flashes only for mentions, keywords, priority people or DMs, when the window is behind. *(Desktop)* — `notifications/desktop_app`
- The backlog at sign-in raises no notifications. *(Desktop)* — `notifications/desktop_app`
- Toast buttons act through the running app. *(Desktop)* — `notifications/actions_app`
- "Show notifications with": Windows (default), OpenChime or Off. *(Desktop)* — `notifications/own_window_app`
- Desktop notifications: Off, Count or Preview (default), when OpenChime is not in front and outside Do Not Disturb. *(Desktop)* — `notifications/desktop_app`
- On Windows, balloons ride on the tray icon. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.
- System notifications are one per conversation, newest replacing, grouped per workspace; clicking opens it. *(Desktop)* — `notifications/desktop_app`
- A notification is withdrawn once its conversation is read, here or elsewhere. *(Desktop)* — `notifications/desktop_app`
- Where the system cannot show one, OpenChime's own window does. *(Desktop)* — `notifications/own_window_app`
- OpenChime's own notices go through the system silently. *(Desktop)* — not asserted: The notice the app raises of its own is an encrypted conversation's invitation; the calls suite, which covers those, shows it.
- OpenChime's notification window keeps up to 3, newest at the bottom, replacing per conversation. *(Desktop)* — `notifications/own_window_app`
- The window sits bottom right, always on top, never taking focus or a taskbar button. *(Desktop)* — not asserted: Where the desktop puts a window and how it treats it is the desktop's; the harness records the window's stack (notifications/own_window_app), not its place.
- Each lasts 8 seconds, held on hover; clicking opens the conversation, × dismisses. *(Desktop)* — `notifications/own_window_app`
- Notifications carry title, body, source, sound, reply box and buttons where the system allows. *(Desktop)* — `notifications/desktop_app`
- When the system cannot notify, OpenChime falls back without failing. *(Desktop)* — `notifications/own_window_app`
- On Linux, notifications use the desktop's notification service; clicking opens the conversation. *(Desktop)* — not asserted: The harness stands in for the desktop's notification service (D-Bus) with a recorder, so what would go on the bus is not observed; the notification the app asks for is (notifications/desktop_app).
- On Linux, the channel shows under the body; markup is escaped. *(Desktop)* — not asserted: The harness stands in for the desktop's notification service (D-Bus) with a recorder, so what would go on the bus is not observed; the notification the app asks for is (notifications/desktop_app).
- Losing the session bus ends notifications, not the app. *(Desktop)* — not asserted: The harness stands in for the desktop's notification service (D-Bus) with a recorder, so what would go on the bus is not observed; the notification the app asks for is (notifications/desktop_app).
- On Windows, notifications are toasts, falling back to a silent tray balloon. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.
- A message containing & or < still notifies. *(Desktop)* — `notifications/desktop_app`
- Clicking a toast opens the conversation. *(Desktop)* — `notifications/actions_app`
- On older Windows, toasts stack instead of replacing. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.
- Toasts show the sender, the message, and the channel as attribution. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.
- Read conversations' toasts are withdrawn from the Notification Center. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.
- The browser uses toasts instead. *(Web)* — not tested: the browser client is not in the nightly yet
- In the browser, notifications ask permission at start; a click focuses the page and opens the conversation. *(Web)* — not tested: the browser client is not in the nightly yet
- Browser notifications have no buttons or reply box. *(Web)* — not tested: the browser client is not in the nightly yet

### Notification actions

- A reply typed into a notification is sent after the broadcast check. *(Desktop)* — `notifications/actions_app`
- A notification's Reply goes to its conversation, in the workspace it came from. *(Desktop)* — `notifications/actions_app`
- A notification's React reacts to the newest message. *(Desktop)* — `notifications/actions_app`
- Notifications carry a Reply box with Send and up to three quick reactions. *(Desktop)* — `notifications/actions_app`
- Reply, Send, reactions and clicks go to the running OpenChime. *(Desktop)* — `notifications/actions_app`
- On Linux, a reply box appears where the desktop supports it. *(Desktop)* — not asserted: The harness stands in for the desktop's notification service (D-Bus) with a recorder, so what would go on the bus is not observed; the notification the app asks for is (notifications/desktop_app).
- On Windows, toasts take replies and buttons without raising the window. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.

### Sounds

- Notification sound: On (default) or Muted, keeping per-event choices. *(Desktop)* — `notifications/own_window_app`
- Sounds use Windows system sounds and stay silent when you silenced them. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.
- Message, priority, direct message and call each have a sound: Default, Message, Mail, Reminder or Silent. *(Desktop)* — `notifications/own_window_app`
- Each sound has Play beside it, which plays the chosen sound once. *(Desktop)* — `notifications/own_window_app`
- Muting sounds silences every event and keeps their choices. *(Desktop)* — `notifications/own_window_app`
- At most one sound per conversation every 5 seconds. *(Desktop)* — `notifications/desktop_app`
- The system plays the sound, obeying its quiet settings, where it can. *(Desktop)* — `notifications/own_window_app`
- Sounds are named by meaning and mapped to the system's sounds, honouring its silencing. *(Desktop)* — `notifications/own_window_app`
- On Linux, sounds use freedesktop names: message-new-instant, message-new-email, alarm-clock-elapsed. *(Desktop)* — not asserted: The harness stands in for the desktop's notification service (D-Bus) with a recorder, so what would go on the bus is not observed; the notification the app asks for is (notifications/desktop_app).
- On Windows, sounds obey Focus Assist. *(Desktop)* — not asserted: Windows only: the nightly drives the Linux build.

### Taskbar flash

- Flash the taskbar: Never, When idle (default) or Always, for mentions, keywords, priority people and DMs. *(Desktop)* — `notifications/desktop_app`
- The taskbar flashes until focused; "When idle" means no input for 30 seconds. *(Desktop)* — `notifications/desktop_app`

### Notification settings

- The notification settings sheet scrolls. *(Desktop)* — `notifications/lists_app`
- The notifications sheet applies each change at once, with Done. *(Desktop)* — `notifications/lists_app`
- Notification settings show the schedule, read receipts and channels with non-default levels. *(Terminal)* — not tested: the terminal client is not in the nightly yet

## Presence, status, typing

### Presence

- A person is shown offline when their last connection closes. *(Server)* — `presence/presence`
- Presence changes are broadcast at most 5 times per 10 seconds per connection, always ending on the latest state. *(Server)* — `presence/presence`
- A person's first connection announces them online to everyone. *(Server)* — `presence/presence`
- A person is online if any device is online, away if all connected devices are away, and offline if none are connected. *(Server)* — `presence/presence`
- A new connection receives who is online or away, and who has do-not-disturb on. *(All clients)* — `presence/presence`
- Presence changes reach everyone else in the workspace. *(All clients)* — `presence/presence`
- A connected person can set themselves online or away. *(All clients)* — `presence/presence`
- While disconnected, everyone shows offline; once signed in, you show online. *(All clients)* — `presence/presence_app`
- Setting online or away shows at once; offline means not connected. *(All clients)* — `presence/presence`
- Set yourself online or away. *(Desktop)* — `presence/presence_app`
- The app sets you away after 5, 10 or 30 minutes without input (10 by default, or off), and back on your next input; never over an away you set. *(Desktop)* — `presence/presence_app`
- Idle time comes from GNOME on Linux and from the last input on Windows. *(Desktop)* — not asserted: What the desktop answers: the harness stands in for GNOME's idle monitor with an answer of its own (idle_ms), which notifications/desktop_app sets; Windows is not in the nightly.
- Presence differs by shape as well as colour: online filled, away half, do not disturb crescent, offline hollow. *(Desktop)* — `presence/presence_app`
- Set away or online; share read receipts. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Typing indicator

- Typing signals are limited to 3 per 2 seconds; extra ones are dropped. *(Server)* — `presence/typing`
- The typer does not see their own indicator, and nobody without access to the channel causes one. *(Server)* — `presence/typing`
- Typing reaches only members who can read the conversation, never visitors, and is never stored. *(Server)* — `presence/typing`
- Others in a conversation see who is typing, and in which thread. *(All clients)* — `presence/typing`
- Typing shows per conversation or thread, lasting 6 seconds without a refresh. *(All clients)* — `presence/typing_app`
- Typing is sent at most every 2 seconds, into the open thread when replying; never from New message. *(Desktop)* — `presence/typing_app`
- The header reads "<name> is typing…", "<a> and <b> are typing…", or "several people are typing…". *(Desktop)* — `presence/typing_app`
- "✎ X is typing…" or "N people are typing…". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Typing is sent at most every 3 seconds, not for "/". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Status

- A person can set a status with an emoji, text and an end time. *(All clients)* — `presence/status`
- In a call, your status shows 📞 "In a call" unless you set one; it clears when you leave. It can be turned off. *(Desktop)* — `calls/call_status_app`
- Focus pauses notifications for 30 minutes, 1 or 2 hours, or until ended, shows 🎧 "Focusing", and puts your status back after. *(Desktop)* — `presence/focus_app`
- An expired status shows as no status. *(All clients)* — `presence/status`
- Clearing a status's text clears it; status changes are audited. *(All clients)* — `presence/status`
- An expired status arrives empty. *(All clients)* — `presence/status`
- Recent statuses are remembered with your account. *(All clients)* — `presence/status_app`
- The status card has an emoji button, suggestions that fill emoji, text and clear time at once, and five "clear after" chips. *(Desktop)* — `presence/status_app`
- Set and clear status and out of office. *(Desktop)* — `presence/status_app`
- "Set a status" has Clear status, Cancel and Save. *(Desktop)* — `presence/status_app`
- "Set a status" has an emoji and "What are you up to?"; Enter saves. *(Desktop)* — `presence/status_app`
- Suggestions: In a meeting (1 hour), Commuting (30 minutes), Out sick (Today), Vacationing (Never), Working remotely (Today), and up to 4 recent. *(Desktop)* — `presence/status_app`
- "Clear after": Never, 30 minutes, 1 hour, 4 hours, Today. *(Desktop)* — `presence/status_app`

### Out of office

- A person can set out of office with a start, an end and a message. *(All clients)* — `presence/status`
- Out of office needs an end after its start; a past end clears it; everyone sees it. *(All clients)* — `presence/status`
- Out-of-office messages are up to 280 bytes; a bad span is refused. *(All clients)* — `presence/status`
- The composer warns when a DM partner or someone mentioned is out of office: "Out of office until 3 Dec". *(All clients)* — `presence/ooo_app`
- The out-of-office note refreshes every second and clears when the absence ends. *(Desktop)* — `presence/ooo_app`
- The note reads "<name> is out of office until <date>. <message>". *(Desktop)* — `presence/ooo_app`
- Out of office asks From, Back on and an optional Message shown to anyone who writes or mentions you. *(Desktop)* — `presence/ooo_app`
- Dates must be valid, the return later and ahead; empty dates clear it. *(Desktop)* — `presence/ooo_app`
- Out of office takes "YYYY-MM-DD words": the date to return, then the message. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Sending to someone out of office warns first. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Out of office takes "[from date] back date message" or "off", up to 280 bytes, lasting until the morning back. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Do-not-disturb

- Others see a person as do-not-disturb during a pause or their quiet hours, judged in that person's own time zone and weekday. *(Server)* — `presence/presence`
- Others see only that a person is in do-not-disturb, never when it ends. *(All clients)* — `presence/presence`
- A person's pause and schedule apply from their first moment signed in, so colleagues see do-not-disturb at once. *(All clients)* — `presence/presence`

## People, profiles, groups

### Profile fields

- After sign-in the client receives the workspace's custom profile fields. *(All clients)* — `people/fields`
- An admin can add, change and remove custom profile fields, each with a kind, position and label. *(All clients)* — `people/fields`
- A person can fill in custom profile fields. *(All clients)* — `people/fields`
- Changes to profile fields reach everyone. *(All clients)* — `people/fields`
- Custom profile fields are known from sign-in. *(All clients)* — `people/fields`
- Custom profile fields are shown in order, as text or a link. *(All clients)* — `people/fields`
- Owners and admins define, rename, reorder and delete fields; deleting one removes everyone's values; changes are audited. *(All clients)* — `people/fields`
- A field value is up to 200 bytes; a link must start https://; empty clears it. *(All clients)* — `people/fields`
- Up to 20 fields with 64-byte labels, text or https links; values up to 200 bytes; a bad value is refused. *(All clients)* — `people/fields`
- Admins manage profile fields in Admin. *(Desktop)* — `people/fields_app`
- Profile fields list in order with their kind and section, at most 20. *(Desktop)* — `people/fields_app`
- New field asks Label, Kind and Section. *(Desktop)* — `people/fields_app`
- Fields can be renamed, moved up or down, and deleted. *(Desktop)* — `people/fields_app`
- Delete asks "Delete profile field?"; it goes from every profile with its values. *(Desktop)* — `people/fields_app`
- Empty: "No profile fields yet." *(Desktop)* — `people/fields_app`
- Profile fields can be text, a link, a date or a person, each optionally under a section. *(Desktop)* — `people/profile_fields_app`
- Edit profile asks a date as YYYY-MM-DD and offers a person field the workspace's people. *(Desktop)* — `people/profile_fields_app`
- A profile card groups fields under their sections, a date in the reader's format, a person by name, opening their profile. *(Desktop)* — `people/profile_fields_app`
- A date must be a real day and a person someone in the workspace; anything else is refused. *(Server)* — exception: no flow yet; `dbwriter` `test_profile_field_kinds`

### Groups

- Creating, changing and deleting groups is audited. *(Server)* — `people/groups`
- Removed members, visitors, agents and bots cannot join groups. *(Server)* — `people/groups`
- Groups arrive with the member list once per session. *(All clients)* — `people/groups`
- Owners and admins create, rename, describe, delete and fill groups, each with an @handle. *(All clients)* — `people/groups`
- Every group is visible to everyone, and changes reach everyone. *(All clients)* — `people/groups`
- Refusals say why: only owners and admins manage groups, no such group, @name taken, invalid or at its limit. *(All clients)* — `people/groups`
- Groups list by handle, with name, description, creator and members. *(All clients)* — `people/groups`
- A group handle is 1 to 48 letters, digits, dots, underscores or dashes, not starting with a digit or punctuation. *(All clients)* — `people/groups`
- A handle cannot be here, channel, everyone, another group's handle, or a person's name, ignoring case. *(All clients)* — `people/groups`
- Group names and descriptions have length limits, and the number of groups is capped. *(All clients)* — `people/groups`
- Deleting a group removes it from every channel and the membership it gave; past mentions keep their people. *(All clients)* — `people/groups`
- Adding people to a group gives them its channels; removing takes away channels held only through it. *(All clients)* — `people/groups`
- Group member changes are audited; an added person is told "@who added you to the group @handle." *(All clients)* — `people/groups`
- Group members are added and removed in batches; a group's name defaults to its handle. *(All clients)* — `people/groups`, `people/groups_app`
- Limits: names 80, descriptions 500, 1024 members a group, 256 groups a workspace, 32 groups a channel. *(All clients)* — `people/groups`
- Errors read "something already answers to that @name", unknown group, change the group instead, or invalid group. *(All clients)* — `people/groups`
- Admins manage groups in Admin, Groups. *(Desktop)* — `people/groups_app`
- Members may create groups and manage the ones they made, unless the workspace turns it off; at most 10 a day each. *(All clients)* — `people/groups_app`
- The group picker offers people not yet in it, including you, never agents. *(Desktop)* — `people/groups_app`
- Admin, Groups' picker adds chosen people with Add, or says "Choose who to add first." *(Desktop)* — `people/groups_app`
- Groups: "A group is a set of people one @handle reaches…", each with handle, name, count, People, Edit and Delete. *(Desktop)* — `people/groups_app`
- New group asks Handle, Name and Description; Edit uses the same form. *(Desktop)* — `people/groups_app`
- Delete asks "Delete group?": it leaves every channel, and so do people only there through it. *(Desktop)* — `people/groups_app`
- People lists members with Remove, and adds people. *(Desktop)* — `people/groups_app`
- Empty: "No groups yet." or "Nobody in this group yet. Add people." *(Desktop)* — `people/groups_app`
- A group deleted while open returns to the list. *(Desktop)* — `people/groups_app`

### Profiles

- A person can view anyone's full profile, including their own. *(All clients)* — `people/profiles`
- A person can set or clear their picture. *(All clients)* — `people/profiles`
- A person can set their full name, title, pronouns, read-aloud voice, phone and time zone. *(All clients)* — `people/profiles`
- A profile can say how the name is pronounced, and the card plays it in the person's voice. *(All clients)* — `read_aloud/name_app`
- A person can change their email; an address over the length limit is refused. *(All clients)* — `people/profiles`
- A person can change their display name; one over the limit is refused, never cut short. *(All clients)* — `people/profiles`
- A person's own profile changes sync to all their devices. *(All clients)* — `people/profiles`
- A display-name change reaches everyone connected. *(All clients)* — `people/profiles`
- A refused profile change says "profile update rejected". *(All clients)* — `people/profiles`
- Every signed-in person can download anyone's picture. *(All clients)* — `people/profiles`
- A local account can set its email, which is never a verified identity; provider accounts use the provider's address; changes are audited. *(All clients)* — `people/profiles`
- An empty voice keeps the current one; profile changes sync to all your devices. *(All clients)* — `people/profiles`
- A picture must be your own image upload; 0 clears it. *(All clients)* — `people/profiles`
- Anyone in the workspace can read anyone's profile, the phone number with it. *(All clients)* — `people/profiles`
- A display name cannot be a group's handle; the new name reaches everyone. *(All clients)* — `people/groups`
- Display names are up to 48 bytes, and changes reach everyone. *(All clients)* — `people/profiles`
- A local account can set or clear its email, recorded unverified. *(All clients)* — `people/profiles`
- A person can upload an image as their picture in one step ("photo updated"). *(All clients)* — `people/profile_app`
- The time zone list has Not set and common zones; a stored zone not in it is kept. *(Desktop)* — `people/profile_app`
- Profile opens your card. *(Desktop)* — `people/profile_app`
- Edit profile: Full name, Display name, Title, Pronouns, Phone, Timezone, Read-aloud voice with Play, and workspace fields. *(Desktop)* — `people/profile_app`
- Edit profile loads the latest first so Save blanks nothing, and sends only what changed. *(Desktop)* — `people/profile_app`
- Change email address; empty removes it. *(Desktop)* — `people/profile_app`
- On your profile, keys 1–9 and a–k fill each field. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Profile fields prompt "(a link, https://...; empty clears)", then show what was saved. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Profile card

- Your own profile card's buttons run their actions. *(Desktop)* — `people/profile_app`
- A profile card can mute or block the person, explaining what it does. *(Desktop)* — `people/profile_app`
- Link fields on a profile open in the browser. *(Desktop)* — `people/fields_app`
- Message opens a DM with the person. *(Desktop)* — `people/profile_app`
- Dialogs opened from your profile card keep it showing. *(Desktop)* — `people/profile_app`
- Your own card can be previewed as others see it: no buttons, with "This is how others see your profile" and Close. *(Desktop)* — `people/profile_app`
- Profiles open only for people in the workspace: "That person is not in this workspace." *(Desktop)* — not asserted: Reached only for an id the roster lacks; the workspace sends every member, removed ones included (people/directory_app shows a removed one), so nothing a flow can choose opens it.
- A card shows the picture, name and "Active · role"; agents show only the tag. *(Desktop)* — `people/directory_app`
- Others' cards have Message, Mute and Block. *(Desktop)* — `people/directory_app`
- Your card has Edit profile, Change password, Active sessions, Two-step sign-in and Deactivate account. *(Desktop)* — `people/directory_app`
- Cards show out of office, status, title, phone number, timezone, workspace fields with real link addresses, and groups; or "No title, timezone or status set." *(Desktop)* — `people/directory_app`
- Profiles show name, ID, role, presence, title, pronouns, out of office and workspace fields. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### People directory

- Clicking a person in People opens their profile. *(Desktop)* — `people/directory_app`
- People reads "Everyone, every channel and every group in this workspace.", its people searched by name, title or status, its groups in a tab of their own. *(Desktop)* — `people/directory_app`
- Rows show presence, name, out of office, status or title, and timezone. *(Desktop)* — `people/directory_app`
- Admins also see removed people: "Removed — right-click to bring them back". *(Desktop)* — `people/directory_app`
- Empty: "Nobody by that name." or "The roster is empty."; a row opens the profile. *(Desktop)* — `people/directory_app`

### Person menu

- Right-clicking a member opens the person menu. *(Desktop)* — `people/directory_app`
- Right-click a person: View profile, Message, Mute and Block, not on yourself or the workspace's sender. *(Desktop)* — `people/directory_app`
- The member menu: Message, Block, Profile, Make admin, Make member, Remove. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### People picker

- In people pickers, Enter on an empty query adds the chosen people; Escape or Tab leaves. *(Desktop)* — `people/picker_app`
- Up and Down move; Enter accepts only with a query; Escape clears then closes; Tab moves on. *(Desktop)* — `people/picker_app`
- Backspace on an empty query removes the last chip, once per press. *(Desktop)* — `people/picker_app`
- The field shows chips with ×, and the placeholder "#a-channel, or somebody" or "Name, full name or title". *(Desktop)* — `people/picker_app`
- Suggestions float below the field, scrolling to the highlight, with a picture or #, name and sub-label. *(Desktop)* — `people/picker_app`

### Profile photos

- The photo can be uploaded (png, jpg, gif, bmp, webp) or removed, without posting. *(Desktop)* — `people/photo_app`
- The profile form shows the photo at 128 with "Upload photo" and "Remove photo", acting at once. *(Desktop)* — `people/photo_app`
- Avatars are rounded squares with the photo, or an initial in the person's fixed colour. *(Desktop)* — `people/directory_app`
- The workspace's sender shows the workspace mark; removed people a grey tile. *(Desktop)* — `people/directory_app`

## Files, images, previews

### Upload limits

- A file over the maximum attachment size is refused with ATTACHMENT_TOO_LARGE. *(All clients)* — `files/uploads`
- Each attachment is at most 200 MiB, up to 16 per message. *(All clients)* — `files/uploads`
- Errors include too large, unknown, gone, "upload refused: the server is low on storage", and "the file transfer failed: try again". *(All clients)* — `files/uploads`
- Attachments are capped at a maximum size. *(Operator)* — `files/uploads`
- Video has its own size cap, OPENCHIME_MAX_VIDEO_SIZE. *(Operator)* — `video_messages/media_rules`

### Image previews

- Deleting an attachment deletes its previews too. *(Server)* — `files/previews`
- Previews are made when an upload finishes. *(Server)* — `files/previews`
- Only uploads declared as images get previews, judged by the file's own bytes. *(Server)* — `files/previews`
- An image's dimensions and up to two preview sizes are stored. *(Server)* — `files/previews`
- Downloading a preview needs the same access as the original. *(Server)* — `files/previews`
- JPEG, PNG and WebP uploads get previews in their own format, made once. *(Server)* — `files/previews`
- The format is judged from the file's bytes. *(Server)* — `files/previews`
- Small images that fit inline, up to 256 KiB, get no preview. *(Server)* — `files/previews`
- Size and pixel limits are checked before decoding. *(Server)* — `files/preview_limits`
- A preview that runs out of time is abandoned. *(Server)* — not asserted: Needs a decode slower than the 100 ms floor, which a test image does not give; the unit suite (the `preview` suite) runs the limit on an injected clock.
- An image that cannot be previewed just has none; nobody is told. *(Server)* — `files/previews`
- CMYK JPEGs and corrupt images are not previewed. *(Server)* — `files/previews`
- PNG transparency is kept; lossless WebP stays lossless. *(Server)* — `files/preview_limits`
- Previews are smoothly scaled without colour bleed at transparent edges. *(Server)* — `files/preview_limits`
- Previews keep the aspect ratio and are never enlarged. *(Server)* — `files/previews`
- If either preview cannot be stored, neither is kept. *(Server)* — not asserted: Needs the blob store to fail one write; the unit suite's preview job stores both or neither against its own store.
- Images have an inline preview and a larger expanded preview. *(All clients)* — `files/previews`, `files/lightbox_app`
- An image without a preview is shown from the original. *(All clients)* — `files/image_app`
- When a preview is gone, the client shows the original. *(All clients)* — `files/image_app`
- The original is always kept and can be opened. *(All clients)* — `files/previews`
- GIF, HEIC, animated PNG and animated WebP are not previewed; the original is shown. *(All clients)* — `files/previews`
- Inline images up to 8 MiB load into memory with no file written; larger ones are downloaded. *(All clients)* — `files/image_app`
- Without a preview, the original loads silently. *(All clients)* — `files/image_app`
- Images can carry a description, set before sending or later by the uploader, and read by screen readers. *(Desktop)* — `files/alt_text_app`
- Images are decoded only up to 32 MiB and 50 megapixels. *(All clients)* — not asserted: A client-side decoder bound the daemon's own preview limits sit inside; reaching it needs an original past the preview caps sent whole, which files/preview_limits refuses to preview but the app would then fetch: left to the unit coverage of the decoder.
- Hovering an image shows Download and a menu: View full size, Save image as, Copy filename. *(Desktop)* — `files/image_app`
- Images, videos and snippets show as they arrive; images that never arrive stop being asked for. *(Desktop)* — `files/image_app`
- The image toolbar stays while the pointer is on the image or toolbar. *(Desktop)* — `files/image_app`
- Images open larger on click, with save on hover. *(Desktop)* — `files/image_app`
- Images show as thumbnails up to 260×160, never cached on disk. *(Desktop)* — `files/image_app`
- An image shows its name and a fitted thumbnail, never enlarged, or "loading…" or "preview unavailable". *(Desktop)* — `files/image_app`
- The image toolbar's download and more buttons work before the image loads. *(Desktop)* — `files/image_app`
- A thumbnail's menu opens it, downloads it, or copies its name. *(Desktop)* — `files/image_app`
- Images decode JPEG, PNG, still WebP, GIF and BMP within the server's limits; CMYK JPEG and animated WebP are refused. *(Desktop)* — not asserted: The decoder's formats: files/image_app and lightbox_app show JPEG, PNG and WebP, and an undecodable file as "preview unavailable"; GIF, BMP, CMYK and animated WebP are not built by the test's image makers.
- Images decode up to 4096x4096 on Windows and in the browser. *(Desktop)* — not asserted: Windows and the browser: neither runs in the nightly (Linux desktop only).
- Previews can be turned off with previews.enabled. *(Operator)* — `files/previews_off`
- The inline and expanded preview sizes, the byte cap and the pixel cap are configurable. *(Operator)* — `files/previews`
- A failed preview is logged with the attachment and the reason; the original's dimensions are kept. *(Operator)* — `files/previews`
- OPENCHIME_IMAGE_PREVIEWS (on by default) previews JPEG, PNG and WebP; off sends images whole but still serves previews already made. *(Operator)* — `files/previews_off`
- OPENCHIME_PREVIEW_INLINE_PX (480) and OPENCHIME_PREVIEW_EXPANDED_PX (1600) set the previews' longer side. *(Operator)* — `files/previews`
- OPENCHIME_PREVIEW_MAX_BYTES (32 MiB) and OPENCHIME_PREVIEW_MAX_PIXELS (50 million) limit what is previewed, stopping decompression bombs. *(Operator)* — `files/preview_limits`

### Transfers

- A connection runs one file transfer at a time. *(All clients)* — `files/uploads`
- A failed transfer reports "transfer error" without dropping the connection. *(All clients)* — `files/uploads`
- A person can cancel an upload or download. *(All clients)* — `files/tray_send_app`
- A transfer cut off by a drop restarts first; a multi-file post restarts from its first file. *(All clients)* — `files/tray_send_app`
- A post of several files whose server restarts while one is uploading starts over from its first file once reconnected, and arrives once. *(All clients)* — `files/restart_mid_upload`
- A post the server refuses, its message or one of its files, says why, and puts its files and its words back to be sent again. *(Desktop)* — `files/refused_post`
- A post with files, a snippet, an audio clip or a video message is shown as sent once the server has its message; if the connection ends first, it is sent again and arrives once. *(All clients)* — not asserted: no flow ends a connection between the two; the `client_core` suite does, and the `dbwriter` suite posts the repeat
- Transfers queue, one at a time, each showing progress, completion, errors, and which file of a multi-file post. *(All clients)* — `files/tray_send_app`
- The same image is never fetched twice at once. *(All clients)* — not asserted: Inside the app's transfer queue: nothing outside it (daemon, screen) tells one request from two that were merged.
- A queued or running transfer can be cancelled ("cancelled"); only transfer errors stop one. *(All clients)* — `files/tray_send_app`

### Uploads

- An interrupted upload never leaves a partial file. *(Server)* — `files/uploads`
- Upload chunks must arrive in order and never exceed the declared size. *(Server)* — `files/uploads`
- An upload completes only at exactly its declared size, and is confirmed with its SHA-256 digest. *(Server)* — `files/uploads`
- A retried upload with the same token continues the same upload. *(Server)* — `files/uploads`
- Each upload gets a random storage key that never leaves the server. *(Server)* — `files/uploads`
- Only the uploader can finish an upload, once; a wrong size discards it. *(Server)* — `files/uploads`
- An upload declares its conversation, size, file name and type. *(All clients)* — `files/uploads`
- Uploading needs the right to post: unknown, unjoined, archived channels, encrypted DMs and the Workspace DM are refused. *(All clients)* — `files/uploads`
- An upload's confirmation carries its size and SHA-256. *(All clients)* — `files/uploads`
- A file's type is set from its extension, else generic binary. *(All clients)* — `files/attaching`
- Upload errors: "cannot open file", "not a regular file", "file too large", "read error", "send failed", "begin failed". *(All clients)* — not asserted: The terminal client's status line, which the nightly does not drive yet; the desktop refuses such files in the tray first (files/tray_app).
- A single upload is posted as "uploaded NAME (N bytes)". *(All clients)* — `files/tray_app`
- Several files, or pasted images that never touch disk, post as one message; one failure or cancel posts nothing. *(All clients)* — `files/tray_app`
- Dropping a file on the window adds it to the upload tray. *(Desktop)* — `files/tray_app`
- The upload picker takes several files at once. *(Desktop)* — `files/tray_app`
- Removing a file mid-upload cancels its whole post; the rest wait again. *(Desktop)* — `files/tray_send_app`
- Pasting copied files attaches them, keeping GIF animation. *(Desktop)* — `files/tray_app`
- A pasted image is attached as "pasted-image-<date>-<time>". *(Desktop)* — `files/tray_app`
- Files in the tray go with the text as one message; edits leave the tray alone. *(Desktop)* — `files/tray_app`
- Attach opens the system file picker. *(Desktop)* — `files/tray_app`
- Upload progress shows on the taskbar button. *(Desktop)* — `files/tray_app`
- Upload a file opens Home and the file chooser. *(Desktop)* — `files/tray_app`
- File pickers filter by type and allow several files. *(Desktop)* — `files/tray_app`
- Upload takes a typed path, never into an encrypted DM. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Attachments

- A reclaimed attachment records why: orphaned, expired, evicted for space, or deleted. *(Server)* — `files/downloads`
- Only the sender's own finished uploads in the same channel attach to a message; others are ignored. *(Server)* — `files/attaching`
- An attachment shows its file name, type, size, and for media its duration, dimensions and poster. *(All clients)* — `files/attaching`
- An attachment whose bytes were reclaimed is marked as such. *(All clients)* — `files/downloads`
- A message's attachments arrive in order, up to the per-message limit. *(All clients)* — `files/attaching`
- A message stays readable after its attachment is reclaimed, and says the file is no longer available. *(All clients)* — `files/downloads`
- Video length, size and poster, and snippet titles and languages, come with attachments. *(All clients)* — not asserted: only in part: a video's length, size and poster are stored (`video_messages/recording_app`); no flow reads them, or a snippet's title and language, as they arrive with an attachment
- Another person's, missing, or unfinished uploads all answer the same "unknown attachment". *(All clients)* — `files/attaching`
- Other files show as "📎 <file>", or "(no longer available)". *(Desktop)* — `files/image_app`
- Attachments show "📎 name (size) #id", or dimmed "(no longer available)". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- No attachment actions in encrypted DMs. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Files view

- A person can browse the files in one channel, or in every channel they can read. *(All clients)* — `files/files_list`
- A person can list the channels that have files. *(All clients)* — `files/files_list`
- Each file shows its conversation, uploader, size, time, name and type. *(All clients)* — `files/files_list`
- The files column lists the channels you are in that hold files, with counts, most first. *(All clients)* — `files/files_list`
- Files list newest first, in pages. *(All clients)* — `files/files_list`
- Uploads never attached are not listed; reclaimed files are listed and marked. *(All clients)* — `files/files_list`
- Files on messages hidden by a block are not listed. *(All clients)* — `files/files_list`
- Video messages in the list show their length. *(All clients)* — not asserted: no flow reads a video's length on its card
- Files list up to 200 a page, with uploader, size, type, video length, and reclaimed files marked. *(All clients)* — `files/files_list`
- File counts per channel, up to 128 channels. *(All clients)* — `files/files_list`
- "Load more" fetches more files; "Loading…" while it comes. *(Desktop)* — `files/files_view_app`
- A person keeps files in folders of their own, up to 50 of 500 files each, which nobody else sees. *(Server)* — `files/file_folders_app`
- The Files view's column has "My folders" above the channels, with New folder: "Keep files together in folders only you see." *(Desktop)* — `files/file_folders_app`
- A file's "Add to folder" lists the folders and New folder; in a folder, "Remove" takes it out. *(Desktop)* — `files/file_folders_app`
- A folder shows its files as a channel does, with Rename and Delete folder; empty, "Nothing in this folder yet." *(Desktop)* — `files/file_folders_app`
- "Star" and "Unstar" on a file's menu put it in Starred or take it out. *(Desktop)* — `files/starred_recent_app`
- Opening or downloading a file puts it at the top of Recent, which keeps the 20 opened last. *(All clients)* — `files/starred_recent_app`
- Starred and Recent are listed first among the folders once there is something in them, and cannot be renamed or deleted. *(Desktop)* — `files/starred_recent_app`
- A file's Details in the Files view say where it was shared and how many people can see it there; a forward does not count. *(Desktop)* — `files/file_access_app`
- The left column picks all files or a channel. *(Desktop)* — `files/files_view_app`
- Each row has Download; clicking it jumps to the message it was shared in. *(Desktop)* — `files/files_view_app`
- A text file up to 5 MB has View raw: the whole text, line-numbered, with Copy, Download and Close. *(Desktop)* — `files/files_view_app`
- A person's card has View files: the files they shared that you can read, everywhere, with a chip that clears it. *(Desktop)* — `files/files_view_app`
- Menus filter by type (All, Images, Video, Documents, Other), sort (Recently shared, Name, Largest), and who shared it. *(Desktop)* — `files/files_view_app`
- Files filter by type, sharer, channel and name. *(Desktop)* — `files/files_view_app`
- The filter row adapts to the window's width. *(Desktop)* — `files/files_view_app`
- Rows show type, name, channel, uploader, size, date, and "no longer stored". *(Desktop)* — `files/files_view_app`
- Empty filters say "No file here is named like “…”." or "Nothing of that type here." *(Desktop)* — `files/files_view_app`
- A channel's Files tab says "No files shared in this channel yet." *(Desktop)* — `files/files_view_app`
- The sidebar lists channels with counts: "Channels appear here once something is shared in them." *(Desktop)* — `files/files_view_app`
- The header reads "All files" or "Files in #channel" with Upload. *(Desktop)* — `files/files_view_app`
- Empty states read "Nothing shared in this channel yet." or "No files shared anywhere you can see yet." *(Desktop)* — `files/files_view_app`
- Types: Images, Video (with video messages), Docs (text, PDF, Word, sheets, slides), Other. *(Desktop)* — `files/files_view_app`
- Badges: VID, IMG, PDF, DOC, XLS, ZIP, TXT, FILE; faint when reclaimed. *(Desktop)* — `files/files_view_app`
- Dropdowns show the choice with ▾, outlined when set. *(Desktop)* — `files/files_view_app`
- The files page size is configurable, up to a maximum. *(Operator)* — `files/files_list`

### Downloads

- Only finished uploads can be downloaded. *(Server)* — `files/downloads`
- Downloading needs read access to the channel the file was shared in; there are no shareable links. *(Server)* — `files/downloads`
- A person can download an attachment if they can read its message. *(All clients)* — `files/downloads`
- A download carries its file name, type, size and SHA-256. *(All clients)* — `files/downloads`
- A file whose bytes are gone is reported as gone. *(All clients)* — `files/downloads`
- A reclaimed file answers "no longer available", distinct from unknown. *(All clients)* — `files/downloads`
- Downloading to a chosen path shows "downloading to NAME..." then "saved NAME (N bytes)", or the error. *(All clients)* — not asserted: The terminal client's status line, which the nightly does not drive yet; the desktop saves and reveals the file instead (files/files_view_app, image_app).
- A finished download reveals the saved file. *(Desktop)* — `files/files_view_app`
- The menu offers "Download <file>" per attachment, or "(no longer stored)". *(Desktop)* — `files/image_app`
- Save-as opens in Downloads with the suggested name; on Windows it asks before overwriting. *(Desktop)* — `files/files_view_app`
- Download asks where to save under the file's name. *(Desktop)* — `files/files_view_app`
- Saving downloads through the browser. *(Web)* — `files/pdf_web`
- Download file saves the first attachment in the current directory. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Lightbox

- The lightbox pages through images with arrows, plays a video by clicking its poster, and closes on any other click. *(Desktop)* — `files/lightbox_app`
- Clicking an image opens the lightbox; clicking a video message plays it. *(Desktop)* — `files/lightbox_app`
- Escape closes the lightbox; Left and Right page; Enter plays a video. *(Desktop)* — `files/lightbox_app`
- The lightbox pages through every image and video message in the conversation, in order. *(Desktop)* — `files/lightbox_app`
- A video in the lightbox opens in the player; its poster shows a play mark. *(Desktop)* — `video_messages/player_app`
- The backdrop dims; the preview shows larger while the full image loads. *(Desktop)* — `files/lightbox_app`
- The header reads "<poster> · <date and time> · N of M". *(Desktop)* — `files/lightbox_app`
- Arrows appear only where there is somewhere to go. *(Desktop)* — `files/lightbox_app`
- Loading says "Loading…" or "This image could not be loaded." *(Desktop)* — `files/lightbox_app`
- Images fit the window, never enlarged past actual size. *(Desktop)* — `files/lightbox_app`
- A PDF in a message shows its first page, with a "PDF" tag, and opens in the viewer. *(Desktop)* — `files/pdf_app`
- The viewer shows a PDF a page at a time, "Page N of M", turned by its arrows, the arrow keys, Page Up, Page Down, Home and End. *(Desktop)* — `files/pdf_app`
- Save keeps the PDF itself. *(Desktop)* — not asserted: Save opens the system's own dialog; the button is asserted by `files/pdf_app`
- A PDF that can't be shown says so, and can still be saved. *(Desktop)* — `files/pdf_app`
- An image or a PDF page is shown as failed only when the server says there is none to show, never for how long it has taken; opening it again tries again. *(Desktop)* — not asserted: only in part: a PDF the server cannot show says so (`files/pdf_app`); no flow makes a page slow or opens a failed one again
- A PDF in a message opens in the viewer in a browser, a real document's pages drawn and turned as on the desktop. *(Web)* — `files/pdf_web`
- The daemon makes previews of a PDF's first page, and draws any page when it is asked for. *(Server)* — `files/pdf_app`
- Files has Recently deleted: the files a deleted message carried, while they are kept, with Restore. *(Desktop)* — `files/recently_deleted_app`
- Restore posts the file again in its channel, by whoever restores it. *(Desktop)* — `files/recently_deleted_app`
- A deleted message's files are kept OPENCHIME_FILE_RECOVERY_DAYS for their uploader, whoever deleted them, and owners and admins, then reclaimed. *(Server)* — exception: no flow yet; `dbwriter` `test_file_recovery`
- The hint reads "Enter or click to play · ← → to move · Esc to close". *(Desktop)* — `video_messages/player_app`

### Upload tray

- Picked, dropped or pasted files wait in a tray until Send and go with the text as one message. *(Desktop)* — `files/tray_app`
- Each conversation keeps its own tray. *(Desktop)* — `files/tray_app`
- Refusals: "Files cannot be sent in an encrypted conversation.", "A message can carry N files at most.", "That is not a file that can be attached.", "<name> is larger than a message can carry". *(Desktop)* — `files/tray_app`
- Images show a thumbnail; other files a type badge. *(Desktop)* — `files/tray_app`
- Files go into the open thread, honouring "Also send to channel"; failure says "Those files could not be sent." *(Desktop)* — `files/tray_send_app`
- A failed or cancelled post returns the files, marking the failing one, and the text. *(Desktop)* — `files/tray_send_app`
- Removing an uploading file cancels it. *(Desktop)* — `files/tray_send_app`
- Chips show progress, turn green with a tick when done, and linger briefly; static with reduced motion. *(Desktop)* — not asserted: How far a chip has got at a frame depends on transfer timing, so no frame of it is stable; the chip's state text is asserted in files/tray_send_app.
- Chips narrow to fit, then a "+N" pill counts the rest. *(Desktop)* — `files/tray_app`
- Chip status reads "Not sent · Send to try again", "Sent", "Waiting…", "NN% · X of Y", or the size. *(Desktop)* — `files/tray_app`

## Calls: audio, video, screen sharing, recording

### Leaving a call

- Disconnecting leaves any call the person was in. *(Server)* — `calls/leaving_a_call`
- Leaving is recorded, turns off the leaver's camera and share, and the last person out ends the call. *(All clients)* — `calls/leaving_a_call`
- A person can leave a call. *(All clients)* — `calls/leaving_a_call`
- Leaving during a rejoin stops it at once. *(All clients)* — `calls/leave_while_rejoining_app`
- Quitting the app leaves any call. *(All clients)* — `calls/call_view_app`
- Leave works while reconnecting too. *(Desktop)* — `calls/leave_while_rejoining_app`

### Call limits

- Call actions are limited to 60 per 10 seconds; leaving, declining and ending a call are never limited. *(Server)* — `calls/call_limits`
- A server runs at most 64 calls at once. *(Server)* — `calls/call_capacity`
- At most 10 people in one call. *(Server)* — `calls/call_limits`
- Call actions over the limit are refused with "call signalling rate exceeded". *(All clients)* — `calls/call_limits`
- Call actions from outside the call are refused with "not in this call". *(All clients)* — `calls/call_limits`
- A call holds at most 32 people, not counting the recorder. *(All clients)* — `calls/call_capacity`
- Participants plus pending invitations are capped at call_max; an invitation that would not fit is refused in full. *(Operator)* — `calls/inviting_people`

### Recording calls

- A recording interrupted by a server stop resumes when the server starts again. *(Server)* — `calls/recordings_resumed`
- A finished recording is saved with its size, duration and SHA-256, or marked failed with a reason. *(Server)* — `calls/recording_wire`
- If a recording fails to start, it is stopped. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Recordings are processed only while no read-aloud or export work runs. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Stopping a recording processes it in the background. *(Server)* — `calls/recording_wire`
- Recordings left processing are resumed at start, oldest first. *(Server)* — `calls/recordings_resumed`
- The recorder receives every packet of a recorded call, cameras included. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- The recorder asks senders again for lost video, as any viewer would. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Recordings keep media encoded until processed, readable by the server only. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- A recording logs joins, leaves, cameras and sharing. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Stopping wipes every recorder key from memory. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Everyone's voice is aligned and mixed, short losses are smoothed, and loud moments are limited. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- A device that rejoined or paused its audio picks up at the right moment in the recording. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Anyone heard or seen counts as present, even if the timeline missed them. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Recordings are made one at a time, at low priority, never while read-aloud runs. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Raw recording data is removed once the recording is made or can never be. *(Server)* — `calls/recording_wire`
- A server stopped mid-processing makes the recording again at next start. *(Server)* — `calls/recordings_resumed`
- Up to 64 recordings queue. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Long call recordings write to disk as they go; a failure leaves nothing. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Recording is offered only in builds with the recorder. *(All clients)* — `calls/recording_wire`
- The recorder does not count toward a call's size limit. *(All clients)* — `calls/recording_wire`
- The recorder only hears what is said after it joins. *(All clients)* — `calls/recording_app`
- A recording shows who each participant is. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Anyone in a call can start or stop recording where it is offered; otherwise "recording is unavailable". *(All clients)* — `calls/recording_wire`
- A finished recording is posted in the call's chat as a file. *(All clients)* — `calls/recording_app`
- Only a ready or failed recording can be deleted, by its starter or an admin; an admin's deletion is audited. *(All clients)* — `calls/recording_app`
- A recording cannot start once all recordings together reach the configured size cap. *(All clients)* — not asserted: The cap's floor is 1 MB (OPENCHIME_CALL_RECORDING_MAX_MB), past what a short test recording fills; the `dbwriter` suite refuses the start at the cap.
- A recording shows each person's name and picture. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- A finished recording is posted by its starter as "Recording of <subject>", an MP4 that plays as a video message. *(All clients)* — `calls/recording_app`
- A failed recording shows the reason. *(All clients)* — `calls/recording_wire`
- The recorder appears in the call, marked as the recorder. *(All clients)* — `calls/recording_wire`
- A recording becomes one MP4 like a video message: 1280×720 at 15 fps, with one mixed audio track. *(All clients)* — `calls/recording_app`
- The recording shows the speaker large and up to 6 others in a strip below; the speaker changes after 300 ms of someone else talking. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- A shared screen is shown large while shared, with everyone in the strip. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Each person appears with their camera, or a circle with their picture or initials on their own colour, with their name. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Names are cut with an ellipsis to fit. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- A blue ring marks whoever is speaking. *(All clients)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Recordings longer than about 51 minutes are refused with that reason, not cut short. *(All clients)* — not asserted: Needs over 51 minutes of a call's media; the `callrec` suite makes the refusal on a spool that long.
- A recording over 256 MB, a full disk, an empty or damaged recording fails with the reason, such as "nothing was recorded". *(All clients)* — `calls/recording_wire`
- The call shows who started the recording. *(All clients)* — `calls/recording_wire`
- Joining a call being recorded sends nothing until you acknowledge; people already in when recording starts are not held. *(All clients)* — `calls/recording_app`
- A red pill reads "You are recording", "<name> is recording", or "Recorded", with Stop where allowed. *(Desktop)* — `calls/recording_app`
- Everyone in or asked to the call sees the recording mark. *(Desktop)* — `calls/recording_app`
- Before joining a recorded call: "This call is being recorded." "Everyone in it is told it is." "Nothing of yours is sent until you join." with Join and Cancel. *(Desktop)* — `calls/recording_app`
- The recorder shows as the mark, not a tile. *(Desktop)* — `calls/recording_app`
- Play on a call card plays "Recording of <subject>.mp4". *(Desktop)* — `calls/recording_app`
- Anyone in a call can start its transcript from the call's settings, "Transcribe the call", and stop it for everyone. *(Desktop)* — `calls/transcript_app`
- The others are asked "Allow your speech to be transcribed?", with Allow and Don't; only the speech of those who allow it is sent. *(Desktop)* — `calls/transcript_app`
- The call says whose speech is transcribed: "Transcribing: <names>". *(Desktop)* — `calls/transcript_app`
- Each participant can stop their own speech being transcribed, "Stop transcribing me", or allow it later. *(Desktop)* — `calls/transcript_app`
- While a call is transcribed, "Captions" in its settings shows the last three lines said, each with who said it, for six seconds; off to start, and remembered. *(Desktop)* — `calls/captions_app`
- Captions go to everyone in the call as each line is heard, and only while it is transcribed. *(Server)* — `calls/captions_app`
- When it stops, the transcript is posted in the call's chat by whoever started it, each line with when it was said and who said it. *(All clients)* — `calls/transcript_app`
- Where summaries are on, the posted transcript carries notes on it first. *(All clients)* — not asserted: the `summary` suite.
- Record toggles recording; the mark's Stop stops it. *(Desktop)* — `calls/recording_app`
- Joining a recorded call confirms "Joined. This call is being recorded". *(Desktop)* — not asserted: Said when the held state is left by its own Join; every join the app makes goes through pre-join, whose Join already acknowledges the recording, so the held state is not reached from the desktop (calls/recording_app shows the pre-join's notice).
- Recordings are deleted after the configured number of days. *(Operator)* — `compliance/recording_retention`
- Recording is offered only when built in, not turned off with call_recording.enabled, the relay is up, and not on a public demo. *(Operator)* — `calls/recording_wire`
- Recordings are written under <data_dir>/recordings, readable by the server only. *(Operator)* — `calls/recording_app`
- If the recordings worker cannot start, the log says recordings wait; pending ones resume later. *(Operator)* — not asserted: Needs the worker's thread to fail to start, which nothing in a running harness can make happen.
- A recording's size is capped by call_recording.max_mb. *(Operator)* — not asserted: As the cap above: its floor is past what a short test recording fills.
- OPENCHIME_CALL_RECORDING (on by default) allows recording; off, no client shows Record. *(Operator)* — `calls/recording_wire`
- OPENCHIME_CALL_RECORDING_MAX_MB (0 for no cap) caps the space all recordings take. *(Operator)* — not asserted: As the cap above: its floor is past what a short test recording fills.
- Each recording is logged with its length, processing time and size, or why it was not made. *(Operator)* — `calls/recording_wire`
- Call recording exists only in builds made with CALLREC=1. *(Build)* — not tested: a build behaviour, checked by the build and the release

### Call relay

- Every media packet carries its participant's token; unknown or revoked tokens are dropped. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- The relay carries up to 2,048 participants at once. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- Replies leave from the address the participant wrote to, so calls work behind NAT and multi-address hosts. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- The relay is tried on IPv4 first, then IPv6. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- Without UDP within 3 seconds, a call switches to the connection, and returns to UDP when it answers. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- In the browser, calls ride the connection; there is no UDP. *(Web)* — not tested: the browser client is not in the nightly yet
- If the call relay cannot start, calls are off and the log says so. *(Operator)* — `server/listeners`
- Without a media socket configured, calls are refused. *(Operator)* — `server/listeners`
- The call relay uses the same UDP port number as TLS, OPENCHIME_PORT; if it cannot bind, calls are off and logged. *(Operator)* — `server/listeners`

### Calls home

- A call's participants and events are recorded as they happen. *(Server)* — `calls/calls_home`
- Each join and leave is recorded. *(Server)* — `calls/leaving_a_call`
- At sign-in a person sees every running call they were asked to. *(All clients)* — `calls/calls_home_app`
- Recording on and off is shown in the call's timeline. *(All clients)* — `calls/recording_wire`
- Calls home lists a person's own past calls, and each call has a detail page with its transcript. *(All clients)* — `calls/calls_home`
- An admin can delete a call's transcript; the starter or an admin can delete its recording. *(All clients)* — `calls/transcripts`
- Deleting a transcript or recording tells everyone in the call, and the recording's bytes are deleted. *(All clients)* — `calls/transcripts`
- A call's timeline shows camera, screen share, recording and subject changes. *(All clients)* — `calls/calls_home`
- Calls home lists the calls a person was asked to, newest first, in pages. *(All clients)* — `calls/calls_home`
- Each call shows its subject, starter, times, how it ended, its conversation, its chat and how many took part. *(All clients)* — `calls/calls_home`
- Each call is marked joined, declined, missed or pending. *(All clients)* — `calls/missed_calls`
- Calls with a ready recording or a transcript are marked. *(All clients)* — `calls/transcripts`
- Each call shows the faces of who took part, in joining order. *(All clients)* — `calls/calls_home`
- Calls home lists running calls you are invited to, up to 32, with subject, starter, people, sharer and recorder. *(All clients)* — not asserted: Each running call reaches its invitees as CALL_STATE (calls/joining_a_call, calls/screen_sharing, calls/recording_wire); the bound of 32 is a list's length, with nothing a person sees at it.
- Call history pages up to 50, with joined, missed, declined, pending, recording and transcript flags. *(All clients)* — `calls/calls_home`
- The sidebar Calls row opens Calls home and counts calls you are asked to, with New call; hidden when there are none. *(Desktop)* — `calls/calls_home_app`
- The Calls row shows a count of running calls, a red count of missed calls, and New call; screen readers hear a summary. *(Desktop)* — `calls/calls_home_app`
- Past calls group under Today, Yesterday, This week, then month and year. *(Desktop)* — `calls/calls_home_app`
- Each row shows faces, subject, Join or Open, Decline, Call back on missed, and the recording mark. *(Desktop)* — `calls/calls_home_app`
- Calls home reads "Calls — Going on now, and before." with New call; the call page sits beside the list on wide windows. *(Desktop)* — `calls/calls_home_app`
- Up to four active calls show first, or "No calls going on." *(Desktop)* — `calls/calls_home_app`
- Past calls filter All, Joined or Missed. *(Desktop)* — `calls/calls_home_app`
- Past rows read "<when> · Missed" or "<when> · N min · N people". *(Desktop)* — `calls/calls_home_app`
- Empty lists read "No missed calls.", "No calls you were in yet." or "No calls before now." *(Desktop)* — `calls/calls_home_app`
- Older calls load at the end of the list. *(Desktop)* — not asserted: The next page is asked as the list's end is drawn; the paging itself is asserted on the wire (calls/calls_home).
- With none selected: "Select a call — Its people, timeline, recording and chat are here." *(Desktop)* — `calls/calls_home_app`
- A call that ends while Calls is shown moves to Past. *(Desktop)* — `calls/calls_home_app`
- Clicking a row opens its page beside the list on wide windows, else in its place. *(Desktop)* — `calls/calls_home_app`
- Rows have Join or Open, and Decline. *(Desktop)* — `calls/calls_home_app`
- The sidebar lists calls going on and invitations. *(Desktop)* — `calls/calls_home_app`
- Calls lists up to 64, missed in red; Enter opens. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Starting a call

- The starter must be able to read the conversation, and only allowed people are invited. *(Server)* — `calls/starting_a_call`
- A call has a subject, the conversation it started from, its own chat, its starter and its start time. *(All clients)* — `calls/starting_a_call`
- A call's subject cannot be blank and has a length limit. *(All clients)* — `calls/starting_a_call`
- A person can start a call with a subject, from a conversation, inviting people. *(All clients)* — `calls/starting_a_call`
- A call without a subject is refused with "a call needs a subject". *(All clients)* — `calls/starting_a_call`
- Without a relay, calls are refused with "calls are unavailable"; with 64 running, "too many calls". *(All clients)* — `calls/call_capacity`
- Anyone in a call can rename it; the change is shown in its timeline. *(All clients)* — `calls/ending_a_call`
- A call's subject is up to 200 bytes; the starter joins at once. *(All clients)* — `calls/starting_a_call`
- A blank or long subject says "a call needs a subject, of at most 200 bytes". *(All clients)* — `calls/starting_a_call`
- Starting a call asks everyone up to the cap; with more, the starter picks. *(Desktop)* — `calls/new_call_app`
- A channel's managers, admins and owners choose who can start calls from it: everyone, its managers and admins, or nobody. *(Server)* — `calls/call_policy_app`
- Someone the channel does not let start one has no call button in its header. *(Desktop)* — `calls/call_policy_app`
- The About tab says who can start calls, with a button for those who may change it. *(Desktop)* — `calls/call_policy_app`
- The suggested subject is the channel's name, or "Call with <person>". *(Desktop)* — `calls/new_call_app`
- With no call: "No call here — Start one, and everyone in the conversation is asked to join." with "Start a call". *(Desktop)* — `calls/rejoining_app`
- Starting in a conversation with a call going joins that call instead. *(Desktop)* — `calls/banner_prejoin_app`
- Starting sends the subject and people, takes the mic and opens the call view. *(Desktop)* — `calls/new_call_app`
- The Calls + menu lists up to 12 recent conversations to start a call in. *(Desktop)* — not asserted: The sidebar's + opens New call in this build (calls/new_call_app), not a menu of conversations.

### Screen sharing

- Up to four people can share their screens at once, each beside the others; the call names everyone sharing, the newest last. *(All clients)* — `calls/screen_sharing`
- A sharer who leaves stops sharing; the others' shares go on. *(All clients)* — `calls/screen_sharing`
- Sharing on and off is shown in the call's timeline. *(All clients)* — `calls/screen_sharing`
- A shared screen sends frames only when it changes. *(All clients)* — not asserted: How the screen share is sent (frame rate, size, bitrate), which the nightly sees only as the shared picture arriving (calls/camera_share_app); the sender's pacing is not observable from the app or the daemon.
- One person shares at a time; frames go only once the server names you. *(All clients)* — not asserted: How the screen share is sent (frame rate, size, bitrate), which the nightly sees only as the shared picture arriving (calls/camera_share_app); the sender's pacing is not observable from the app or the daemon.
- Sharing sends 15 fps while the screen changes, twice a second while still. *(All clients)* — not asserted: How the screen share is sent (frame rate, size, bitrate), which the nightly sees only as the shared picture arriving (calls/camera_share_app); the sender's pacing is not observable from the app or the daemon.
- On a low bitrate the share drops to 1280x720. *(All clients)* — not asserted: How the screen share is sent (frame rate, size, bitrate), which the nightly sees only as the shared picture arriving (calls/camera_share_app); the sender's pacing is not observable from the app or the daemon.
- Share bitrate adapts to viewers' loss, 150 to 2500 kbit/s. *(All clients)* — not asserted: How the screen share is sent (frame rate, size, bitrate), which the nightly sees only as the shared picture arriving (calls/camera_share_app); the sender's pacing is not observable from the app or the daemon.
- A full-screen shared screen covers everything; only its own bar responds. *(Desktop)* — `calls/camera_share_app`
- Closing the share bar stops sharing. *(Desktop)* — `calls/camera_share_app`
- The share bar has Stop sharing. *(Desktop)* — `calls/camera_share_app`
- The share viewer shows "Waiting for the picture…", then fits the screen or shows it actual size with scrolling. *(Desktop)* — `calls/camera_share_app`
- Your own share is announced, not shown: "You're sharing <name>" "Everyone in the call can see it." with Stop sharing. *(Desktop)* — `calls/camera_share_app`
- Someone's share takes the stage: "<name> is sharing their screen", with Full screen and Actual size or Fit to window; tiles below. *(Desktop)* — `calls/camera_share_app`
- Viewers draw on a shared screen with the pointer; each stroke reaches everyone in the call, in the drawer's colour, and fades after 3 seconds. *(Desktop)* — `calls/share_drawing_app`
- The sharer is told who is drawing: "<name> is drawing on it." *(Desktop)* — `calls/share_drawing_app`
- The sharer sees the strokes over what they share, in a window clicks pass through and no capture has in it; where a window cannot be kept out of a capture, it is not shown. *(Desktop)* — `calls/share_drawing_app`
- The sharer's "Allow drawing" turns drawing off for everyone, and clears it; a viewer then sees "Drawing is off". *(Desktop)* — `calls/share_drawing_app`
- Raise hand (Ctrl+Shift+H) puts a hand on your tile for everyone, first in the order raised; it stays until lowered. *(Desktop)* — `calls/hands_app`
- "<name> raised their hand" is said to the others. *(Desktop)* — `calls/hands_app`
- React sends one of 👍 ❤️ 😂 🎉 👏 😮, shown over your tile for 3 seconds; one a second. *(Desktop)* — `calls/hands_app`
- Be right back, in the React menu, shows on your tile until you are back. *(Desktop)* — `calls/hands_app`
- The share picker lists screens and windows, or "Nothing here can be shared". *(Desktop)* — `calls/camera_share_app`
- Starting is announced "You are sharing your screen"; failure says "Screen sharing could not start." *(Desktop)* — `calls/camera_share_app`
- Stopping is announced "You stopped sharing". *(Desktop)* — `calls/camera_share_app`
- Others sharing at the same time are seen on the stage while your own is shared. *(Desktop)* — `calls/camera_share_app`
- With several others sharing, a choice of whose screen to see, the newest shown at first; choosing one shows it. *(Desktop)* — `calls/camera_share_app`
- A fifth person who starts sharing is told that four are sharing already. *(All clients)* — not asserted: the `netloop` suite.
- "Screen sharing stopped." when the source goes; the border follows a moved window. *(Desktop)* — not asserted: Real capture on Linux goes through the desktop portal and PipeWire; the nightly's capture is the synthetic one (OPENCHIME_DEV_CAPTURE), which has no portal, window or border.
- "<name> started sharing their screen" is announced, with a toast when the call is not on screen. *(Desktop)* — `calls/camera_share_app`
- Full screen shows "<name>'s screen" with Exit full screen. *(Desktop)* — `calls/camera_share_app`
- Shared screens are capped at 1920x1080 on desktops, 960x540 in the browser. *(Desktop)* — not asserted: How the screen share is sent (frame rate, size, bitrate), which the nightly sees only as the shared picture arriving (calls/camera_share_app); the sender's pacing is not observable from the app or the daemon.
- OpenChime's own windows can be left out of screen capture. *(Desktop)* — not asserted: Real capture on Linux goes through the desktop portal and PipeWire; the nightly's capture is the synthetic one (OPENCHIME_DEV_CAPTURE), which has no portal, window or border.
- A border is drawn round the shared screen or window. *(Desktop)* — not asserted: Real capture on Linux goes through the desktop portal and PipeWire; the nightly's capture is the synthetic one (OPENCHIME_DEV_CAPTURE), which has no portal, window or border.
- Sharing shows a bar, "You're sharing <name>" with "Stop sharing", and a green border kept out of the capture. *(Desktop)* — `calls/camera_share_app`
- On Linux, the screen or window is picked in the system dialog, with the cursor. *(Desktop)* — not asserted: Real capture on Linux goes through the desktop portal and PipeWire; the nightly's capture is the synthetic one (OPENCHIME_DEV_CAPTURE), which has no portal, window or border.
- An unanswered portal dialog withdraws after 120 seconds; refusing is "denied". *(Desktop)* — not asserted: Real capture on Linux goes through the desktop portal and PipeWire; the nightly's capture is the synthetic one (OPENCHIME_DEV_CAPTURE), which has no portal, window or border.
- On Windows, screens and windows are listed; OpenChime's own bars stay out; resizes are followed; works without a GPU. *(Desktop)* — not asserted: Windows: the nightly runs the Linux desktop app only.
- In the browser, sharing uses the browser's picker, with sound; stopping from its bar ends it. *(Web)* — not tested: the browser client is not in the nightly yet

### Rejoining

- A person whose connection drops keeps their seat for 15 seconds to rejoin. *(Server)* — `calls/leaving_a_call`
- A call survives a front-door failover if everyone returns within the grace period. *(Server)* — `calls/rejoining_app`
- A seat not reclaimed in time counts as leaving. *(Server)* — `calls/leaving_a_call`
- When a connection drops, the person's seat is held and marked away; their camera and share stop. *(All clients)* — `calls/leaving_a_call`
- Rejoining the same call, for example after an address change, keeps the person's place in its history. *(All clients)* — `calls/rejoining_app`
- A participant whose address changes is dropped and rejoins with a fresh token. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- On a drop, call audio stops at once and the call is rejoined after signing back in. *(All clients)* — `calls/rejoining_app`
- The app rejoins after a relay drop or lost connection, at once and then after 1, 2, 4… up to 30 seconds, until it is back in, the call ends or the person leaves, reporting "rejoining", "lost" or "left". *(All clients)* — `calls/rejoining_app`
- After signing back in, a call not seen within 5 seconds is treated as over. *(All clients)* — not asserted: the `callsig` suite drives it frame by frame on a fake clock; in the nightly, a call that ended while away is told by the server first, so the 5-second fallback is not reached.
- UDP that goes quiet for 12 seconds rejoins the call. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- Reconnecting shows "<subject> · Reconnecting to the call…" with Leave, and "next try in <n> s" while a retry waits. *(Desktop)* — `calls/rejoining_app`
- Reconnection is announced, then "Back in the call." or "Lost the call. Join it again from the channel." *(Desktop)* — `calls/rejoining_app`

### Call audio

- A participant silent for 20 seconds is dropped from the call. *(Server)* — `calls/call_audio`
- Call media sent over a slow connection is dropped rather than queued. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- A participant the relay stops hearing from is removed. *(Server)* — `calls/call_audio`
- When UDP cannot reach the relay, call media travels over the client's connection. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- A participant dropped for silence can rejoin. *(All clients)* — `calls/call_audio`
- The relay answers keep-alives, so a client knows it can be heard. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- A participant can move between UDP and their connection mid-call. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- Call media goes out ahead of uploads and voice input. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- Call voice uses Opus with error correction that follows measured loss, and sends nothing during silence. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- A lost voice packet is rebuilt or concealed. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- Calls cancel echo and clean the microphone. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- Noise suppression and automatic gain can be switched on and off. *(All clients)* — `calls/call_settings_app`
- Without a microphone you can still listen. *(All clients)* — `calls/devices_denied_app`
- An adaptive jitter buffer per person keeps 40 to 240 ms. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- Per-person volume goes from 0 to 2x, remembered while the app runs, with a soft limiter. *(All clients)* — `calls/call_view_app`
- One thing at a time holds the microphone; another gets "busy". *(All clients)* — not asserted: The microphone shared with dictation and video recording: asserted with those, in the voice_input and video_messages suites.
- Push to talk in a call uses the dictation shortcut. *(Desktop)* — not asserted: The microphone shared with dictation and video recording: asserted with those, in the voice_input and video_messages suites.
- Each person's volume can be set from 0 to 200%, spoken as "Quieter" or "Louder". *(Desktop)* — `calls/call_view_app`
- A call takes the microphone from dictation and video recording. *(Desktop)* — not asserted: The microphone shared with dictation and video recording: asserted with those, in the voice_input and video_messages suites.
- Per-person volume moves in 25% steps. *(Desktop)* — `calls/call_view_app`
- Holding the push-to-talk key talks while muted. *(Desktop)* — not asserted: The microphone shared with dictation and video recording: asserted with those, in the voice_input and video_messages suites.
- On Linux, microphone messages point to "the desktop's privacy settings". *(Desktop)* — not asserted: The microphone shared with dictation and video recording: asserted with those, in the voice_input and video_messages suites.
- On Windows, blocked-device messages name "Windows privacy settings" with a button to them. *(Desktop)* — not asserted: Windows: the nightly runs the Linux desktop app only.
- Permission denied and no device are reported separately. *(Desktop)* — `calls/devices_denied_app`
- In the browser, microphone messages point to "the browser's site settings". *(Web)* — not tested: the browser client is not in the nightly yet
- In the browser, the microphone uses the browser's echo cancellation; audio starts on the first click. *(Web)* — not tested: the browser client is not in the nightly yet

### Missed calls

- A call nobody joined leaves a "Missed call" line in its conversation. *(All clients)* — `calls/missed_calls`, `calls/call_cards_app`
- A call only its starter joined is shown as missed. *(All clients)* — `calls/missed_calls`
- A missed call shows as a call event, not as something the starter said. *(All clients)* — `calls/missed_calls`, `calls/call_cards_app`
- Missed calls, newest 32, are cleared once the Calls panel is seen. *(All clients)* — `calls/calls_home_app`
- Old missed-call lines read "Nobody joined your call" or "You missed a call from <name>", with "Call back". *(Desktop)* — `calls/calls_home_app`, `calls/call_cards_app`
- Opening Calls home marks missed calls seen. *(Desktop)* — `calls/calls_home_app`
- Call back opens New call with the past call's people and subject. *(Desktop)* — `calls/calls_home_app`

### Inviting people

- Invitees beyond what fits beside the starter are left out, in the order given. *(Server)* — `calls/inviting_people`
- Only active people who are not visitors can be invited to a call. *(Server)* — `calls/starting_a_call`
- Starting a call records the starter and each named person once. *(Server)* — `calls/starting_a_call`
- Inviting more people records who asked. *(Server)* — `calls/inviting_people`
- A declined invitation is recorded. *(Server)* — `calls/inviting_people`
- Everyone ever asked to a call may join it and is told about it; declining or leaving does not take that away. *(All clients)* — `calls/inviting_people`
- People in a call can invite more people. *(All clients)* — `calls/inviting_people`, `calls/call_page_app`
- Inviting from outside the call says "not in this call". *(All clients)* — `calls/inviting_people`
- An invitee can decline; the call's people see it. *(All clients)* — `calls/inviting_people`, `calls/banner_prejoin_app`
- Invite offers people not already in or asked. *(Desktop)* — `calls/call_page_app`

### Joining a call

- A connection can be in one call at a time. *(Server)* — `calls/joining_a_call`
- Only a call's invitees can see it, its page, chat, recording and transcript. *(Server)* — `calls/joining_a_call`
- Joining a call leaves any other call first. *(All clients)* — `calls/joining_a_call`
- Joining from another device moves the person's seat there; the old device is told. *(All clients)* — `calls/joining_a_call`
- Joining a full call is refused with "the call is full". *(All clients)* — `calls/call_limits`
- Joining removes the person from the pending invitations. *(All clients)* — `calls/joining_a_call`
- Joining gives the person their place, the starter, the start time and the participants. *(All clients)* — `calls/joining_a_call`
- Joining a call that does not exist says "no such call"; one you were not asked to says "not invited to this call". *(All clients)* — `calls/joining_a_call`
- A device that cannot carry audio leaves at once. *(All clients)* — not asserted: Needs a device with no audio path at all; the synthetic devices always have one, and the denied microphone still listens (calls/devices_denied_app).
- If the call moves to another of your devices, this one leaves. *(All clients)* — `calls/joining_a_call`
- Not yet in: Join, "Joining…", and Decline when asked. *(Desktop)* — `calls/banner_prejoin_app`
- Before joining: "<names> is in it" or "Nobody is in it yet." *(Desktop)* — `calls/banner_prejoin_app`
- Pre-join shows the recording notice, or "End-to-end encrypted: only the people in it can hear it." *(Desktop)* — `calls/banner_prejoin_app`
- Pre-join toggles microphone and camera; a failed camera means "you will join with audio only". *(Desktop)* — `calls/banner_prejoin_app`
- Joining from another workspace leaves the other call. *(Desktop)* — not asserted: Needs two workspaces' daemons, each with a call, in one app: asserted in the shell suite's workspace flows.
- Every join goes through pre-join first; its choices apply once joined. *(Desktop)* — `calls/banner_prejoin_app`
- Pre-join's dialog is "Join <subject>" with Cancel and Join. *(Desktop)* — `calls/banner_prejoin_app`

### Call page

- A call's state is sent only to the people asked to it. *(Server)* — `calls/joining_a_call`
- A call shows its subject, starter, start time, conversation, chat, recording state and who started it, participants, pending invitations and current sharer. *(All clients)* — `calls/joining_a_call`
- Each participant shows whether they are away, have their camera on, or are the recorder. *(All clients)* — `calls/cameras`
- A call's page shows when and how long, who came and went, who was asked and by whom, declines, the timeline, recordings and transcript. *(All clients)* — `calls/calls_home`
- Each recording shows its state, who started it, its times, duration, size, and the file once ready. *(All clients)* — `calls/recording_app`
- The page header shows the subject, times and length, or "going on now". *(Desktop)* — `calls/call_page_app`
- Buttons: Chat, Back to Calls, and Join or Open while live. *(Desktop)* — `calls/call_page_app`
- The recording section reads "Recorded by <name> · m:ss", "recording now", "being made…" or "could not be made", with Play. *(Desktop)* — `calls/recording_app`
- "Who was there when" shows a bar per person, with recording marked in red. *(Desktop)* — `calls/call_page_app`
- People show their times; "Asked, and not in it" lists those who did not come, marking declines. *(Desktop)* — `calls/call_page_app`
- The timeline lists camera, sharing, recording and renames. *(Desktop)* — `calls/call_page_app`
- The call page scrolls. *(Desktop)* — `calls/call_page_app`
- The call page can show more history and transcript, join, and play the recording. *(Desktop)* — `calls/call_page_app`, `calls/call_cards_app`
- A call page shows people, recordings and the transcript. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- m loads more transcript; c opens the call's chat; j and k move in the list. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Ending a call

- Calls open when the server stopped are ended at start, with their messages updated. *(Server)* — `calls/ending_a_call`
- An ended call records why: everyone left, ended for all, or the server stopped. *(Server)* — `calls/leaving_a_call`
- When a call ends, recording stops, everyone leaves, and the people asked see that it ended. *(All clients)* — `calls/ending_a_call`
- Only the starter can end a call for everyone; others are told "only the starter can end the call". *(All clients)* — `calls/ending_a_call`
- End for everyone asks "End the call for everyone? Everyone in it is taken out of the call, not only you." *(Desktop)* — `calls/call_page_app`

### Cameras

- Audio and screen share go to everyone; a camera goes only while on, to those who chose it. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- A person can turn their camera on and off; others see the change. *(All clients)* — `calls/cameras`
- Camera changes are shown in the call's timeline and the recording. *(All clients)* — `calls/cameras`
- A person chooses whose cameras they receive: everyone's or a list. *(All clients)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- A camera starts off, and is off again after rejoining. *(All clients)* — `calls/cameras`
- Cameras send up to 640x480 at 30 fps; the preview starts at once; the camera is released at once on stop. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- Camera quality steps down as bandwidth falls and back up after 3 seconds, 60 to 600 kbit/s. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- Cameras are lip-synced to voice. *(All clients)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- A camera turned off shows the placeholder. *(All clients)* — `calls/camera_share_app`
- Capture errors are told apart: denied, no device, busy, failed, gone. *(All clients)* — `calls/devices_denied_app`
- Your own preview is mirrored; others see it as captured. *(Desktop)* — `calls/camera_share_app`
- Cameras fill their tiles; only cameras on screen are received. *(Desktop)* — `calls/camera_share_app`
- Camera errors: access blocked, "No camera was found.", "The camera is in use by another app.", "The camera could not be opened." *(Desktop)* — `calls/devices_denied_app`
- Camera on and off is announced; "The camera could not start." *(Desktop)* — `calls/camera_share_app`
- A camera that stops by itself is turned off, with the reason for 8 seconds. *(Desktop)* — not asserted: Needs the camera to vanish mid-call; the synthetic camera does not.
- Cameras send 640x480 at 30 fps on desktops, 15 fps in the browser. *(Desktop)* — not asserted: Inside the call engine's media path, which the nightly sees only as audio and video arriving (calls/camera_share_app); the `call_media` suite runs it against simulated networks with fixed outcomes.
- On Linux, cameras come through the desktop portal and PipeWire, under Wayland or X11. *(Desktop)* — not asserted: Real capture on Linux goes through the desktop portal and PipeWire; the nightly's capture is the synthetic one (OPENCHIME_DEV_CAPTURE), which has no portal, window or border.
- On Windows, the camera uses the nearest native size; denied and in-use are reported. *(Desktop)* — not asserted: Windows: the nightly runs the Linux desktop app only.

### Call encryption

- The server forwards call keys without reading them; only the named participants can open them. *(Server)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- The relay forwards call media without decoding it; only participants hold the keys. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- A participant's address is fixed by their first packet; packets from elsewhere are dropped, so nobody can hijack their audio. *(Server)* — not asserted: The relay's UDP path, below anything the app shows or the daemon stores; the `netloop` suite sends the relay crafted packets over UDP and asserts what it forwards. The nightly carries real audio, camera and screen between two apps through it (calls/camera_share_app).
- The recorder can open only media from while it was present. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Each new epoch gets a fresh recorder key; old keys are wiped. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Every packet the recorder opens is checked for sender, freshness and authenticity. *(Server)* — not asserted: Inside how a recording is made (the Recorder, its spool and the render), below what the app shows or the daemon stores; the `callrec` suite drives it on recorded spools. The nightly makes one real recording end to end (calls/recording_app) and checks its file, not how it was composed.
- Call audio is end-to-end encrypted, with a fresh key at every change of who is in the call. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- A key is accepted only from someone in the call, for the current call and epoch. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Turning a camera on or off keeps the keys. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Each workspace has a call key kept in the credential store, or for the session only. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Call keys travel device to device sealed with HPKE (RFC 9180); only the device the roster names can open them. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Keys come only from the system's randomness, with no weaker fallback. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Every call packet is encrypted end to end with SFrame (RFC 9605). *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Replayed call packets are refused. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- The relay cannot relabel streams; counters never repeat. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Keys rotate with a grace period and are wiped when retired. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- Packets are accepted only under a key their sender gave. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.

### Call messages

- Starting a call from a conversation leaves a call message there that notifies nobody. *(All clients)* — `calls/call_messages`
- A call's message in its conversation updates when the call is renamed or ends. *(All clients)* — `calls/call_messages`
- The call message reads "<name> started a call: <subject>". *(All clients)* — `calls/call_messages`
- When a call ends, its message adds how long it lasted. *(All clients)* — `calls/call_messages`
- Updates to a call message are not shown as edits. *(All clients)* — `calls/call_messages`
- Call events like "Missed call" are not searched or read aloud. *(All clients)* — `calls/call_messages`
- Call events show as centred lines with a call summary card. *(Desktop)* — `calls/call_cards_app`
- Call participants show as up to three overlapping faces. *(Desktop)* — `calls/call_cards_app`
- A live call card shows "N in it · duration" with Join or Open; after, "N took part · M min" or "Nobody joined", Details, and Play when recorded. *(Desktop)* — `calls/call_cards_app`

### Call chat

- Every call has its own chat. *(All clients)* — `calls/call_chat`
- A call's chat members are its invitees. *(All clients)* — `calls/call_chat`
- A call's chat never appears in the channel list. *(All clients)* — `calls/call_chat`
- In a call view the composer sits in the Chat column. *(Desktop)* — `calls/call_view_app`
- Opening a call or its page shows its chat beside it. *(Desktop)* — `calls/call_view_app`
- The call view shows the conversation beside it when there is room. *(Desktop)* — `calls/call_view_app`
- Two people in a call sit side by side; more fill a row before wrapping. *(Desktop)* — `calls/call_view_app`

### Call errors

- Refused call actions say why, including when recording space is used up. *(All clients)* — `calls/call_errors_app`
- Refusals show in the call view: unavailable, full, not starter, not in call, subject, recording unavailable, "not invited to this call". *(All clients)* — `calls/call_errors_app`
- Refusals show for 8 seconds: "The call is full.", "Only the person who started the call can end it for everyone.", "Calls are unavailable on this server right now.", "You cannot join a call in a conversation you cannot read.", "The call could not be joined." *(Desktop)* — `calls/call_errors_app`

### Transcripts

- A new transcript replaces the old one, and its lines are searchable. *(Server)* — not asserted: Nothing in this build makes a transcript; the daemon's store for one (ocd_dbwriter_call_transcript) is driven by the `netloop` suite, and calls/transcripts shows a stored one paged, searched and deleted.
- A transcript shows each line's speaker, times and text, in pages. *(All clients)* — `calls/transcripts`
- Only admins and owners can delete a transcript; deleting is audited. *(All clients)* — `calls/transcripts`
- A transcript shows its language. *(All clients)* — `calls/transcripts`
- The transcript shows "m:ss <speaker>" and text, with "Show more". *(Desktop)* — `calls/call_cards_app`

### Call controls

- Muted, no audio is sent, only an encrypted muted state the server cannot read. *(All clients)* — `calls/call_view_app`
- Call controls work wherever they appear: call view, call strip, Calls section, header. *(Desktop)* — `calls/banner_prejoin_app`
- The bar has Mute with the mic level, Camera, Share screen, Invite, Settings, Leave, and "End for everyone" for the starter; labels shrink to icons when narrow. *(Desktop)* — `calls/call_view_app`
- The hint line shows device failures, "Sharing stopped…", or "Muted. Hold Ctrl+Shift+Space to talk; Ctrl+Shift+M to unmute." *(Desktop)* — `calls/call_view_app`
- Mute is announced "Muted" or "Unmuted". *(Desktop)* — `calls/call_view_app`
- The header phone opens your call, joins the conversation's, or starts one: "Open the call", "Join the call", "Start a call". *(Desktop)* — `calls/new_call_app`
- A call can be started from a thread, and its card stays in the thread. *(Desktop)* — `calls/thread_call_app`
- A preferred microphone and speaker are remembered per platform, and you are asked before a call or voice input when they are missing or not in use. *(Desktop)* — `calls/preferred_device_app`
- Mute's tooltip says whether you are muted, with Ctrl+Shift+M. *(Desktop)* — `calls/call_view_app`
- The header call button is outlined to start, or filled with the count in a call, green when yours. *(Desktop)* — `calls/new_call_app`

### Call view

- People who leave are forgotten with their keys. *(All clients)* — not asserted: The call keys and packet encryption, which the nightly sees only as calls that work end to end (calls/camera_share_app); the `e2e` suite checks SFrame and HPKE against their RFC vectors and what the vectors do not cover.
- The call view updates continuously: duration, levels, speaking rings. *(Desktop)* — `calls/call_view_app`
- A tile shows camera or picture, name with "(you)", a speaking ring and a muted badge. *(Desktop)* — `calls/call_view_app`
- A reconnecting participant's card dims with "Reconnecting…". *(Desktop)* — `calls/rejoining_app`
- The call header reads the subject or "Starting the call", then "In the call · duration · N people · end-to-end encrypted", "Reconnecting to the call…", or "No call here right now". *(Desktop)* — `calls/call_view_app`
- Buttons: Show or Hide chat, Details, Record or Stop recording, Grid or Speaker view, and the self-view size. *(Desktop)* — `calls/call_view_app`
- Leave and End for everyone sit side by side, never overlapping. *(Desktop)* — `calls/call_view_app`
- Your self card is left out when self-view is small or hidden. *(Desktop)* — `calls/call_view_app`
- Speaker view shows the speaker large and others in a strip; Grid view sizes cards to fill the stage. *(Desktop)* — `calls/call_view_app`
- A small self-view sits in the stage corner. *(Desktop)* — `calls/call_view_app`
- "Invited: <names>" lists people asked who have not come. *(Desktop)* — `calls/call_view_app`
- People's pictures are discarded after a call. *(Desktop)* — not asserted: What the app keeps in memory after a call ends, which nothing on screen or on the wire shows.
- Self-view cycles shown, small, hidden; announced and remembered. *(Desktop)* — `calls/call_view_app`
- Switching Speaker and Grid view is announced and remembered. *(Desktop)* — `calls/call_view_app`
- Two people in a call sit side by side, with the chat open or not. *(Desktop)* — `calls/two_people_app`
- The call header's title and its buttons never overlap: the title is cut short, and the buttons shrink to icons first. *(Desktop)* — `calls/call_view_app`
- A call's title and subtitle end where its header's buttons begin, a long subject shortened; when the buttons leave it too little room, as with the chat open in a small window, they take a row of their own under it. *(Desktop)* — `calls/header_title_app`

### Call banner

- A conversation's call banner shows who is in it and for how long, with Join or Open, and Decline when asked. *(Desktop)* — `calls/banner_prejoin_app`
- The banner has Join or Open, and Decline. *(Desktop)* — `calls/banner_prejoin_app`
- A phone marks a conversation with a call going on. *(Desktop)* — `calls/banner_prejoin_app`

### Call strip

- While in a call the sidebar strip shows subject and duration, or who is sharing, with Mute and Leave and the recording mark. *(Desktop)* — `calls/banner_prejoin_app`
- Clicking the sidebar strip opens the call. *(Desktop)* — `calls/banner_prejoin_app`

### Call settings

- Microphone and speaker change mid-call at once. *(All clients)* — `calls/call_settings_app`
- Settings choose microphone, with level, speaker and camera, and turn noise suppression on or off. *(Desktop)* — `calls/call_settings_app`
- Your microphone, speaker and noise-suppression choices are remembered. *(Desktop)* — `calls/call_settings_app`
- Device menus tick the current one, or the system default; "No camera was found". *(Desktop)* — `calls/call_settings_app`
- Opening settings refreshes devices. *(Desktop)* — `calls/call_settings_app`
- Blur background, Off, Light, Medium or Heavy, in settings and in Preferences' System, is one choice, remembered. *(Desktop)* — `calls/call_settings_app`
- With Blur background on, everything behind you on your camera is blurred on your computer before it is sent, you stay sharp, and your self-view shows what is sent. *(Desktop)* — not asserted: Inside the call engine's camera path, which the nightly sees only as a picture arriving; the `camera_blur` suite puts a picture with a known person through it and asserts the person unchanged and the room around them blurred, more at each strength.
- Browser devices refresh when plugged; unnamed ones read "Camera n", "Microphone n", "Speaker n". *(Web)* — not tested: the browser client is not in the nightly yet

### New call

- New call previews the camera and microphone. *(Desktop)* — `calls/new_call_app`
- New call says "The call holds N people, you among them." *(Desktop)* — `calls/new_call_app`
- A blank subject becomes "Call with A, B, C and N more". *(Desktop)* — `calls/new_call_app`
- New call has a subject, "People · asking N of M" (red when over), chips and a search box. *(Desktop)* — `calls/new_call_app`
- Suggested people are listed with tick boxes and faces. *(Desktop)* — `calls/new_call_app`
- Search finds people, groups ("@handle · N people") and channels ("<name> · everyone in it"), or "Nobody, no group and no channel by that name." *(Desktop)* — `calls/new_call_app`
- From a conversation, New call suggests its recent speakers then members; from a DM, its people. *(Desktop)* — `calls/new_call_app`
- As many suggested people as fit are ticked; people from recent calls are added unticked. *(Desktop)* — `calls/new_call_app`
- From a conversation the subject is filled and Enter starts; elsewhere the subject has focus. *(Desktop)* — `calls/new_call_app`
- New call from Calls home offers anyone in the workspace. *(Desktop)* — `calls/new_call_app`
- "Start the call" stays grey until someone is chosen and the call holds them. *(Desktop)* — `calls/new_call_app`

### Calls in the terminal

- A call can be started from a conversation, with a subject and the people to ask, ticked; joined from its invitation, its conversation or its page; and left. *(Terminal)* — not tested: the terminal client is not in the nightly yet; its call module is checked by the `tui_call` suite
- In a call, Ctrl+U mutes or unmutes and Ctrl+D held talks while muted. *(Terminal)* — not tested: the terminal client is not in the nightly yet; its call module is checked by the `tui_call` suite
- One line says who is in the call, who is speaking or muted, and who is sharing their screen. *(Terminal)* — not tested: the terminal client is not in the nightly yet; its call module is checked by the `tui_call` suite

## Video messages

### Export

- An exported copy is stored and reused until the codec changes. *(Server)* — `video_messages/export_app`
- Everyone waiting on the same export is served when it finishes. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- An export continues even if the requester disconnects. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- No export starts while read-aloud audio is being made. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- Each person may have three exports in hand; beyond that, or with the queue full, export is unavailable. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- An export that finishes after its video was deleted is discarded. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- Export streams, never holding the video whole in memory. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- Bitrate follows picture size, with a keyframe every 2 seconds for seeking. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- Audio becomes mono 96 kbps MP3, gapless. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- A video that changes size mid-way cannot be exported. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- A failed or cancelled export leaves no file. *(Server)* — `video_messages/export_refusals`
- Exports run one at a time, at low priority. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- At most 16 exports wait across everyone. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- Stopping the server cancels the export in progress. *(Server)* — not asserted: Inside the export worker (its queue, its encoder settings, its streaming); the nightly makes a real export end to end (video_messages/export_app: an H.264 and MP3 MP4, stored once and reused) and its refusals (video_messages/export_refusals); the `export` suite covers the writer.
- The compatible copy is H.264 with MP3, under 3.75 GB, with sound lined up to picture; a failure leaves no file. *(Server)* — `video_messages/export_app`
- Exporting something that is not a video is refused. *(All clients)* — `video_messages/export_refusals`
- A refused export says why: not built in, turned off, or busy. *(All clients)* — `video_messages/export_refusals`
- A person can get a video message's exported copy; it is unavailable where export is off. *(All clients)* — `video_messages/export_app`
- Anyone who can read a video message can export it; reclaimed videos, non-videos and encrypted DMs are refused. *(All clients)* — `video_messages/export_refusals`
- A video message exports to an H.264 and MP3 MP4 that other players open. *(All clients)* — `video_messages/export_app`
- A file that is not a video message is refused as "not a video message's file". *(All clients)* — not asserted: The worker's words for a file it cannot read; the daemon refuses such a file before it reaches the worker, with MEDIA_INVALID (video_messages/export_refusals).
- The copy keeps the original's size and frame rate. *(All clients)* — `video_messages/export_app`
- The compatible copy saves as "clip-compatible.mp4"; an incomplete copy leaves no file; offered only where export exists. *(All clients)* — `video_messages/export_app`
- Export errors include "Export is not available right now", not exportable, gone, and write failures. *(All clients)* — `video_messages/export_refusals`
- "Save compatible copy" saves the H.264 and MP3 copy with a "-compatible" name. *(Desktop)* — `video_messages/export_app`
- Save compatible copy asks where, then says "Making a compatible copy…". *(Desktop)* — `video_messages/export_app`
- The menu offers "Save compatible copy of <file>" where the server makes one. *(Desktop)* — `video_messages/export_app`
- Save compatible copy writes "<name>-compatible.mp4" in the current directory. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Turning on OPENCHIME_H264_EXPORT in a build without export logs that export is off. *(Operator)* — not asserted: Needs a daemon built without the export codecs (EXPORT=0); the harness daemon carries them.
- Export keeps its temporary files in <data_dir>/export, readable by the server only. *(Operator)* — `video_messages/export_app`
- Startup logs "export: H.264 + MP3 export on" when export is on. *(Operator)* — `video_messages/export_app`
- Video export needs a build with export and OPENCHIME_H264_EXPORT on. *(Operator)* — `video_messages/export_app`
- A failed export is logged with the attachment and the reason. *(Operator)* — not asserted: Logged when the worker fails on a file it took on; a file the daemon can tell is not one of ours is refused before (video_messages/export_refusals), and every real recording exports.
- OPENCHIME_H264_EXPORT (off by default) exports video messages as H.264 and MP3, needing the operator's patent licence; one at a time, up to 96 MB. *(Operator)* — `video_messages/export_app`
- Each export is logged with its length, size and time taken. *(Operator)* — `video_messages/export_app`
- Video export exists only in builds made with EXPORT=1. *(Build)* — not tested: a build behaviour, checked by the build and the release

### Recording a video message

- A video message's size is capped by the configured maximum video size. *(Server)* — `video_messages/media_rules`
- A refused video message is answered "video message refused". *(All clients)* — not asserted: The recorder never sends what the server would refuse (it stops under the cap and keeps within its sizes), so the app does not meet the refusal; the refusals themselves are asserted on the wire (video_messages/media_rules).
- A video message is an MP4 with a length, even dimensions within limits, and a poster. *(All clients)* — `video_messages/media_rules`, `video_messages/recording_app`
- A video's poster is your own JPEG in the same channel, within a size limit. *(All clients)* — `video_messages/media_rules`
- A video's details cannot change once it is on a message. *(All clients)* — `video_messages/media_rules`
- An oversize video is refused with MEDIA_TOO_LARGE. *(All clients)* — `video_messages/media_rules`
- A person can post a video message with a poster and caption in a channel or thread; it says "video message sent". *(All clients)* — `video_messages/recording_app`
- Video messages are up to 5 minutes and 1920×1080, with a poster up to 1 MiB, within the workspace's size. *(All clients)* — `video_messages/media_rules`
- Video files are named "<Name>-video-<timestamp>". *(All clients)* — `video_messages/recording_app`
- Video errors: too large for this server, refused, could not send, invalid, too large. *(All clients)* — not asserted: As above: the app's own recordings are never refused; the server's refusals are asserted on the wire (video_messages/media_rules).
- Video messages are VP9, at 4000 kbit/s for 1080p, 2500 for 720p, 1200 for 480p. *(All clients)* — `video_messages/recording_app`
- Video messages are MP4 files that play while downloading, made in memory, up to 256 MB. *(All clients)* — `video_messages/recording_app`
- A resized window still fills the recording, with black bars. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- A video message records a camera, or a screen or window with the camera boxed, plus microphone and optionally computer sound, with a poster. *(All clients)* — `video_messages/screen_recording_app`
- Nothing is encoded until recording starts; closing releases devices at once. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- Recordings stop at five minutes or just under the server's video size limit. *(All clients)* — `video_messages/five_minutes_app`
- Quality 360p, 720p or 1080p; a camera that cannot gives its nearest. *(All clients)* — `video_messages/recording_app`
- A slow computer steps down one size rather than falling behind. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- Sound and picture start together. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- Without a microphone, video records alone; a denied microphone is an error; one held by voice input is "busy". *(All clients)* — `video_messages/recorder_denied_app`
- The poster is the first keyframe at or after 1 second. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- Closing the recording bar stops recording. *(Desktop)* — `video_messages/screen_recording_app`
- The recording bar has Stop and Discard. *(Desktop)* — `video_messages/screen_recording_app`
- Video quality is 360, 720 or 1080, synced with preferences. *(Desktop)* — `video_messages/screen_recording_app`
- While recording, the window title reads "● Recording - OpenChime". *(Desktop)* — not asserted: The title is the operating system's, outside the app's frame and tree, which are what the harness reads.
- The recorder lists cameras, microphones, screens and windows; a vanished window falls back to the camera. *(Desktop)* — `video_messages/screen_recording_app`
- Recordings are capped at the workspace's video size. *(Desktop)* — not asserted: The test pattern compresses too well to reach even the 1 MiB floor in a recording of sensible length; the server's cap is asserted on the wire (video_messages/media_rules) and the recording's own five-minute stop in video_messages/five_minutes_app.
- A video message recorded where the workspace offers voice input gets a transcript, made through its recognizer before it is sent. *(Desktop)* — `video_messages/transcript_app`
- "Transcript" under a video message opens its lines, each with when it is said. *(Desktop)* — `video_messages/transcript_app`
- A playing video message shows the line being said as a caption; CC turns captions off and on, on at first. *(Desktop)* — `video_messages/transcript_app`
- Search finds a video message by a word in its transcript, and says it was found there. *(All clients)* — not asserted: the `video_media` suite.
- Opening the recorder stops voice input. *(Desktop)* — `voice_input/dictation_app`
- The composer's text becomes the caption, checked for broadcasts; it goes into the open thread. *(Desktop)* — `video_messages/recording_app`
- Sending shows "Sending video message…", then "Video message sent." or the reason. *(Desktop)* — `video_messages/recording_app`
- Changing camera or microphone reopens the preview. *(Desktop)* — not asserted: The synthetic devices offer one camera and one microphone, so there is nothing to change to.
- Record counts down 3 seconds; Stop during it cancels, after it finishes. *(Desktop)* — `video_messages/recording_app`
- Discard and Close end the recorder; Retake starts again. *(Desktop)* — `video_messages/recording_app`
- Quality: "360p (smallest file)", "720p (standard)", "1080p (best quality)". *(Desktop)* — `video_messages/screen_recording_app`
- Camera and microphone menus tick the current device; screen recordings offer "No camera". *(Desktop)* — `video_messages/screen_recording_app`
- Devices and quality change only before recording. *(Desktop)* — `video_messages/screen_recording_app`
- A button opens the system's camera and microphone privacy settings. *(Desktop)* — not asserted: Windows: the nightly runs the Linux desktop app only. Linux has no such settings page to open (ocg_plat_has_privacy_settings).
- After recording, the take plays back for review. *(Desktop)* — `video_messages/recording_app`
- Recorder errors name the cause: access blocked, no camera, camera in use, microphone in use by voice input, recording not allowed, screen recording unsupported, or could not start. *(Desktop)* — `video_messages/recorder_denied_app`
- The card is titled "Record a video message" or "Review your video message". *(Desktop)* — `video_messages/recording_app`
- Placeholders read "Starting the camera…", "Starting the capture…", "Finishing…". *(Desktop)* — `video_messages/recording_app`
- The status shows the countdown "Recording in N…", a red dot with "Recording mm:ss / cap", the review position, or "Up to 5 minutes" and "No microphone: the video will be silent". *(Desktop)* — `video_messages/recording_app`
- A level meter shows the microphone in preview and while recording. *(Desktop)* — `video_messages/recording_app`
- Buttons follow the phase: Record and Cancel; Stop; Send, Retake, Play and Discard; "Open privacy settings" when denied. *(Desktop)* — `video_messages/recording_app`
- Video options: camera, microphone, screen or window, box corner, quality 360, 720 or 1080, saved. *(Desktop)* — `video_messages/screen_recording_app`
- OPENCHIME_MAX_VIDEO_SIZE caps a video message, 160 MiB by default, 1 to 200 MiB; clients learn it at sign-in. *(Operator)* — `video_messages/media_rules`

### Playing

- Videos are played from memory. *(All clients)* — `video_messages/player_app`
- Playback starts on the first audible sample. *(All clients)* — not asserted: Inside the player's timing, which the nightly sees as playback that advances, pauses, seeks and ends (video_messages/player_app).
- Only OpenChime's own video format is read, never outside the file. *(All clients)* — not asserted: The player's parser's bound, driven with crafted files by the `mp4` fuzzing harness, not on screen.
- Seeking goes to the keyframe at or before the time. *(All clients)* — `video_messages/player_app`
- The player opens paused on the first frame, with play, pause, seek and volume. *(All clients)* — `video_messages/recording_app`
- Video stays in step with audio, showing a frame at least every 100 ms. *(All clients)* — not asserted: Inside the player's timing, which the nightly sees as playback that advances, pauses, seeks and ends (video_messages/player_app).
- Playing after the end restarts from the beginning. *(All clients)* — `video_messages/player_app`
- Recently played videos are kept in memory, up to 8 and 256 MB, so replay is instant. *(Desktop)* — `video_messages/player_app`
- Playing a video opens the in-app player; failure says "This video could not be played"; expired videos cannot play. *(Desktop)* — `video_messages/player_app`
- The player has play, pause, mute, export and download. *(Desktop)* — `video_messages/player_app`
- Video is letterboxed in its box. *(Desktop)* — `video_messages/player_app`
- The player is full-window with "Loading video… NN%". *(Desktop)* — `video_messages/player_app`
- The player bar seeks by click and shows position, duration and volume, with mute, "Save compatible copy" and Download. *(Desktop)* — not asserted: Its position, duration and volume, and mute and Download, are asserted in video_messages/player_app; its export button only where export is on, which player_app is not.
- Keys: Esc stops or closes; Space plays or pauses; M mutes; Left and Right seek 5 seconds; Up and Down change volume; Enter records, stops or sends. *(Desktop)* — `video_messages/player_app`
- A video message shows "Video message · <length>", its poster and a play mark; clicking plays; Download on hover. *(Desktop)* — `video_messages/recording_app`
- Video messages show "[video message <duration>, open in the desktop client]", with Download and Save compatible copy. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Screen recording

- Screen recordings are tuned for sharp text. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- The camera box is a fifth of the width in a corner, with a light border. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- The microphone is echo-cancelled against computer sound, keeping full-band voice. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- Microphone and computer sound are mixed on one timeline. *(All clients)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- A window that closes keeps what was recorded. *(All clients)* — not asserted: Needs the recorded window to close mid-recording; the synthetic window does not.
- Errors: refused, unsupported Windows, screen or window gone. *(All clients)* — not asserted: Refused is the portal's, unsupported is Windows', gone needs a window that closes: none of them happen with the synthetic capture on Linux.
- Screen recording chooses a screen, window or camera, the camera box corner or none, and whether to record computer sound. *(Desktop)* — `video_messages/screen_recording_app`
- During a screen recording the card steps aside for a small recording bar. *(Desktop)* — `video_messages/screen_recording_app`
- The source menu lists Camera, each screen and window; the camera box goes in any corner. *(Desktop)* — `video_messages/screen_recording_app`
- Computer sound can be turned on. *(Desktop)* — `video_messages/screen_recording_app`
- A recorded window that closes ends with "That window is no longer open." *(Desktop)* — not asserted: Needs the recorded window to close mid-recording; the synthetic window does not.
- A screen recording shows an always-on-top bar: "Recording in N…", "● Recording mm:ss / cap" or "Finishing…", with Stop and Discard. *(Desktop)* — `video_messages/screen_recording_app`
- On Windows the bar is kept out of the recording. *(Desktop)* — not asserted: Windows: the nightly runs the Linux desktop app only.
- Computer sound is captured separately from the microphone. *(Desktop)* — not asserted: Inside the recorder's encoding, which the nightly sees as a valid video message made and played (video_messages/recording_app, screen_recording_app, player_app); no suite decodes a recording frame by frame.
- In the browser there are no bars; the call view and recorder carry the controls. *(Web)* — not tested: the browser client is not in the nightly yet
- In the browser, computer sound is the shared tab's or system's sound. *(Web)* — not tested: the browser client is not in the nightly yet
- "Record an audio clip" beside "Record a video message" records the microphone alone, with its level and the time; Stop leads to review: play, retake, discard, send. *(Desktop)* — `video_messages/audio_clip_app`
- An audio clip is stored as an audio-only MP4 named "<Name>-audio-<timestamp>.m4a", with its length and no picture. *(All clients)* — `video_messages/audio_clip_app`
- Sending shows "Sending audio clip…", then "Audio clip sent."; the composer's text is its caption. *(Desktop)* — `video_messages/audio_clip_app`
- In the conversation an audio clip is a compact player: play and pause, a scrubber, the time and its length. *(Desktop)* — `video_messages/audio_clip_app`
- Where the browser has no AudioWorklet, an audio clip still records the microphone and plays aloud. *(Web)* — `web/audio_fallback`

## Read-aloud

### Turning read-aloud on

- Read-aloud runs inside the server; no outside speech service is called. *(Server)* — `read_aloud/availability`
- Without an engine, read-aloud is not offered and requests get TTS_UNAVAILABLE. *(All clients)* — `read_aloud/availability`
- Where read-aloud is not running, requests are refused without dropping the connection. *(All clients)* — `read_aloud/availability`
- Read-aloud runs only with an engine installed and enabled; the log says whether it is on. *(Operator)* — `read_aloud/availability`
- Read-aloud needs a build with a voice model, and the operator can turn it off. *(Operator)* — `read_aloud/availability`
- A binary without a voice for its language refuses to start with OPENCHIME_TTS on. *(Operator)* — not asserted: Needs a daemon built with no voice for its language; every build carries en-US.
- Missing voice data turns read-aloud off, tells clients, and logs why. *(Operator)* — `read_aloud/availability`
- OPENCHIME_TTS (on by default) uses up to about 170 MB while reading aloud. *(Operator)* — not asserted: A memory figure for the built-in model, which the harness engine does not load.

### Voices

- Each voice's sample sentence is prepared once, so previewing a voice plays at once. *(Server)* — `read_aloud/voices`
- The voice picked for an author is saved to their profile once. *(Server)* — `read_aloud/voices`
- Each author gets their chosen voice, or one picked from language, pronouns and author. *(Server)* — `read_aloud/voices`
- Each voice's sample is rendered once and then reused. *(Server)* — `read_aloud/voices`
- A picked voice never overwrites one the person set. *(Server)* — `read_aloud/voices`
- A voice already on a profile is kept while it is still offered. *(Server)* — `read_aloud/voices`
- Pronouns she or he, as whole words, pick a feminine or masculine voice; they/them leaves the choice open. *(Server)* — `read_aloud/voices`
- Pronouns affect the voice only in English. *(Server)* — not asserted: The harness engine, like the built-in model, speaks only en-US, so no other language can be configured; the rule is the daemon's voice choice, in English asserted by read_aloud/voices.
- The same person always gets the same voice, and new people are spread across voices. *(Server)* — `read_aloud/voices`
- After sign-in the client learns the read-aloud voices, their languages and the sample sentence. *(All clients)* — `read_aloud/availability`
- A person can hear a voice before choosing it. *(All clients)* — `read_aloud/voices`
- Previewing a voice while another download runs says "transfer busy" and leaves the listen playing. *(All clients)* — not asserted: The daemon reads no more of a connection while its transfer has a store job in flight, so a sample asked during a download or a listen is answered after it, never refused: read_aloud/voices asserts that (an 8 MB download whole, then the sample).
- An unknown voice is refused. *(All clients)* — `read_aloud/voices`
- Read-aloud speaks US English. *(All clients)* — not asserted: The built-in model's language (OCD_TTS_LANG, en-US); TTS_INFO's language is asserted with the harness engine in read_aloud/availability.
- There are eight voices: Jasper, Bella, Bruno, Luna, Hugo, Rosie, Leo and Kiki. *(All clients)* — not asserted: The built-in model's voices, which the harness daemon does not offer; read_aloud/diagnostics asserts the release daemon has eight.
- Previewing a voice says "This is how your messages are read aloud." *(All clients)* — not asserted: The built-in model's sample sentence; the harness engine has its own, asserted as told and played in read_aloud/availability and voices.
- Each person's messages are read in a voice chosen for them the first time, then kept and shown on their profile. *(All clients)* — `read_aloud/voices`
- A person can change only their read-aloud voice. *(All clients)* — `read_aloud/voices`
- The app lists up to 16 voices with their language, and can play a sample of each. *(All clients)* — `read_aloud/voice_settings_app`
- Everyone hears the same voice for an author. *(All clients)* — `read_aloud/voices`
- A voice sample plays separately; a new one cuts off the last. *(Desktop)* — `read_aloud/voice_settings_app`
- No sample within 12 seconds says "That voice could not be played just now." *(Desktop)* — `read_aloud/voice_settings_app`
- Choosing another voice stops the sample. *(Desktop)* — `read_aloud/voice_settings_app`
- Play beside the voice field shows busy until the sample plays; with Automatic chosen it says "Pick a voice first." *(Desktop)* — `read_aloud/voice_settings_app`
- The voice list has Automatic and each voice the server offers. *(Desktop)* — `read_aloud/voice_settings_app`
- A voice chosen before and not offered now is kept: Edit profile shows Automatic, saving leaves the voice as it was, and the person's messages are read in the voice the server would choose. *(All clients)* — `read_aloud/voice_settings_app`
- The voice menu lists voices with languages; no audio plays. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Listening

- Each message's audio is made once and reused until the voice model changes. *(Server)* — `read_aloud/listening`
- A rendering continues even if the listener disconnects. *(Server)* — not asserted: The harness engine renders in milliseconds, so a flow cannot leave between asking and the rendering ending (a listener that goes first is not served at all); the job runs on regardless (ocd_nl_tts_drop_waiters removes only the waiter).
- Read-aloud requests are limited per connection per minute. *(Server)* — `read_aloud/listening`
- A message's audio is removed when the message ages out. *(Server)* — `compliance/message_retention`
- Two people asking for the same audio share one rendering; with the queue full, read-aloud is unavailable. *(Server)* — `read_aloud/listening`
- An edited message is rendered again. *(Server)* — `read_aloud/listening`
- Read-aloud unloads its model after 5 idle minutes, and allows 60 fetches per connection per minute. *(Server)* — `read_aloud/listening`
- Words are pronounced from a dictionary, or guessed when unknown. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Text with nothing pronounceable makes no audio, without error. *(Server)* — `read_aloud/listening`
- At most 256 segments of a message are read. *(Server)* — not asserted: Not reached by a flow: it needs over 256 segments in one message; the cap is in the rendering both engines share.
- Rendering never blocks the server. *(Server)* — `read_aloud/listening`
- Renders are made in the order asked. *(Server)* — not asserted: Across connections "asked" is the order the daemon reads them, which a flow does not control; the worker's first-in, first-out queue is the `tts_worker` suite's.
- The voice model loads on first use and unloads after an idle period, giving its memory back. *(Server)* — `read_aloud/listening`
- Any change to the voice model, pronunciation data or speaking rate renders messages again. *(Server)* — not asserted: Needs a second model version; the rendering cache's key is the model version (rendered_audio's primary key), and the harness engine has one.
- At stop, the current render finishes and queued ones are dropped. *(Server)* — not asserted: the `tts_worker` suite stops a worker with renders queued; in a flow the harness renders in milliseconds, so nothing is queued when the daemon stops.
- The same text in the same voice always gives the same audio. *(Server)* — `read_aloud/listening`
- Very long text is cut at the model's 512-token limit. *(Server)* — not asserted: Inside the built-in model's rendering, which the harness engine replaces: the `ttskit` suite and the `tts_worker` suite; the real model run end to end by read_aloud/diagnostics.
- A message with nothing to read is reported as not readable. *(All clients)* — `read_aloud/listening`
- A person can get a message's audio in a chosen voice. *(All clients)* — `read_aloud/listening`
- Read-aloud needs read access, and is not available for encrypted DMs, deleted messages or call events. *(All clients)* — `read_aloud/listening`
- Mentions are spoken as display names. *(All clients)* — `read_aloud/reading_aloud`
- An action is spoken as the actor's name followed by the action. *(All clients)* — `read_aloud/reading_aloud`
- A message's audio is an Opus MP4. *(All clients)* — `read_aloud/listening`
- Audio is continuous, with silence at the end so the last words are not clipped. *(All clients)* — `read_aloud/listening`
- Audio comes with its length and size. *(All clients)* — `read_aloud/listening`
- Clips end cleanly, without a thump, click, or trailing noise, and without cutting the last word. *(All clients)* — not asserted: Inside the built-in model's rendering, which the harness engine replaces: the `ttskit` suite and the `tts_worker` suite; the real model run end to end by read_aloud/diagnostics.
- A failed rendering is logged with the reason. *(Operator)* — not asserted: The harness engine does not fail; the `tts_worker` suite drives a failing segment and asserts its reason.
- A failed rendering reports why: speaking, encoding or storing. *(Operator)* — not asserted: As above: the `tts_worker` suite.
- A model that fails to load reports "opening the engine: …". *(Operator)* — not asserted: The harness engine always opens, and damaged model data is refused by the data check before any load (read_aloud/availability).
- The log records model load time and each render's length, time and speed. *(Operator)* — `read_aloud/listening`
- A run that produces nothing reports "the model produced no audio". *(Operator)* — not asserted: Inside the built-in model's rendering, which the harness engine replaces: the `ttskit` suite and the `tts_worker` suite; the real model run end to end by read_aloud/diagnostics.

### Diagnostics

- openchimed --tts-say speaks a text with the built-in voice, to check by ear. *(Operator)* — `read_aloud/diagnostics`
- --tts-say VOICE TEXT OUT renders through the server's own path to MP4, or WAV when OUT ends in .wav. *(Operator)* — `read_aloud/diagnostics`
- --tts-say with an unknown voice lists the voices and exits 2. *(Operator)* — `read_aloud/diagnostics`
- --tts-say reports load time, audio length, render time and speed, or "nothing to say". *(Operator)* — `read_aloud/diagnostics`

### Voice data

- Pronunciation data is read from disk on demand, not held in memory. *(Server)* — not asserted: The built-in model's voice data, which the harness daemon does not carry (its engine is the fixed one): the checks are the `tts_data` suite's and the `ttskit` suite's, on the files a release ships; the same refusals on the harness data are read_aloud/availability's.
- Voice data is files read from /usr/share/openchime/tts, or tts/ beside the server, loaded on demand. *(Operator)* — not asserted: the `tts_data` suite: the system directory, then the one beside the executable; read_aloud/diagnostics runs the release daemon on build/tts beside it.
- Read-aloud needs voice.bin, the English lexicon and guesser, and voice_license. *(Operator)* — not asserted: The built-in model's voice data, which the harness daemon does not carry (its engine is the fixed one): the checks are the `tts_data` suite's and the `ttskit` suite's, on the files a release ships; the same refusals on the harness data are read_aloud/availability's.
- At start the data's manifest must match this build's model version and every file's SHA-256; otherwise read-aloud is off, with the reason. *(Operator)* — `read_aloud/availability`
- Manifest entries cannot point outside the data directory. *(Operator)* — not asserted: The built-in model's voice data, which the harness daemon does not carry (its engine is the fixed one): the checks are the `tts_data` suite's and the `ttskit` suite's, on the files a release ships; the same refusals on the harness data are read_aloud/availability's.
- Pronunciation data for another language is refused. *(Operator)* — not asserted: The built-in model's voice data, which the harness daemon does not carry (its engine is the fixed one): the checks are the `tts_data` suite's and the `ttskit` suite's, on the files a release ships; the same refusals on the harness data are read_aloud/availability's.
- Without the dictionary every word is guessed; without the guesser unknown words are spelled. *(Operator)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- A damaged data file is refused with a reason, never silently ignored. *(Operator)* — `read_aloud/availability`
- Voice data missing any of the eight voices is refused, naming it. *(Operator)* — not asserted: The built-in model's voice data, which the harness daemon does not carry (its engine is the fixed one): the checks are the `tts_data` suite's and the `ttskit` suite's, on the files a release ships; the same refusals on the harness data are read_aloud/availability's.
- Missing or wrong-sized model data is reported by name. *(Operator)* — not asserted: The built-in model's voice data, which the harness daemon does not carry (its engine is the fixed one): the checks are the `tts_data` suite's and the `ttskit` suite's, on the files a release ships; the same refusals on the harness data are read_aloud/availability's.

### Pronunciation

- Numbers are read as words, up to trillions, with thousands separators understood. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Numbers over 18 digits are read digit by digit. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Decimals are read with "point": 3.5 is "three point five". *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Ordinals are read as words: 1st is "first", 20th "twentieth". *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Years are read as years: 1984 "nineteen eighty four", 1905 "nineteen oh five". *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Times are read as spoken: 3:15 "three fifteen", 3:00 "three o'clock", with a m and p m. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Money is read with dollars and cents: $3.50 is "three dollars and fifty cents". *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Percentages are read with "percent"; & is "and" and + is "plus". *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Common abbreviations are expanded: Dr. doctor, e.g. "for example", etc. "et cetera", and month names. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- A word glued to a number is read as both: 5km. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Words come from a dictionary, then a trained guesser, then letter-by-letter spelling. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Short capitalized words like API and CPU are spelled out, as are unknown capitals up to 5 letters. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Common little words are read unstressed, unless they are an initialism like US or IT. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Letters are spelled by name: W is "double-u". *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.
- Punctuation becomes pauses; other symbols are skipped. *(Server)* — not asserted: The pronunciation of the built-in model, which the harness engine (a tone a letter) does not have: asserted word by word in the `ttskit` suite, and the real model run end to end by read_aloud/diagnostics.

### Talking mode

- Talking mode reads a conversation aloud from now on, one message at a time, in each author's voice, skipping your own and call events. *(All clients)* — `read_aloud/talking_mode_app`
- Starting, stopping or switching conversations clears the queue; at most 64 wait. *(All clients)* — not asserted: The clearing is asserted in read_aloud/talking_mode_app (switching away stops it and nothing more is fetched); 64 waiting needs 64 messages to arrive faster than they are heard, which is the client library's bound (oca model), not something to wait through on screen.
- A message that cannot be spoken is skipped with a reason. *(All clients)* — `read_aloud/talking_mode_app`
- The header's talking-mode button turns listening on or off. *(Desktop)* — `read_aloud/talking_mode_app`
- The message being read aloud is highlighted. *(Desktop)* — `read_aloud/talking_mode_app`
- The talking-mode button lights with the count queued; not in encrypted DMs. *(Desktop)* — `read_aloud/talking_mode_app`
- Talking mode toggles for the conversation on screen: "Reading new messages aloud" and "Stopped reading aloud". *(Desktop)* — `read_aloud/talking_mode_app`
- Leaving the conversation stops talking mode. *(Desktop)* — `read_aloud/talking_mode_app`
- Ctrl+L or "Read new messages aloud" turns talking mode on or off for the conversation on screen, with a status line ("Reading aloud: on, 3 queued"); moving away stops it; "No audio device" when nothing can play. *(Terminal)* — not tested: the terminal client is not in the nightly yet; its loop is checked by the `tui_listen` suite
- New messages play one after another; ones that cannot play are skipped. *(Desktop)* — `read_aloud/talking_mode_app`
- Once everything queued is heard, the conversation is marked read. *(Desktop)* — `read_aloud/talking_mode_app`

### Reading aloud

- Code reads "Code block, N lines."; tables "Table, N rows."; links as their host. *(Server)* — `read_aloud/reading_aloud`
- A formula reads "formula", and one on its own line is its own sentence. *(Server)* — `read_aloud/reading_aloud`
- Times are read in full; spoilers are read as "spoiler", never their content. *(Server)* — `read_aloud/reading_aloud`
- Mentions read as names; @here as "everyone here", @channel and @everyone as "everyone". *(Server)* — `read_aloud/reading_aloud`
- Markup and emoji are dropped; quotes are introduced with "Quote:". *(Server)* — `read_aloud/reading_aloud`
- A message of only emoji or an attachment is not read. *(Server)* — `read_aloud/reading_aloud`
- Read-aloud audio seeks exactly. *(All clients)* — not asserted: A property of the audio file (an Opus MP4 with an exact edit list), which the app plays from the start; seeking is the player's, asserted for video in video_messages/player_app.

## Voice input

### Turning voice input on

- The recognizer loads on first use and unloads after it has been idle. *(Server)* — `voice_input/push_to_talk`
- Without a recognizer, voice input is not offered and requests get STT_UNAVAILABLE. *(All clients)* — `voice_input/availability`
- After sign-in the client learns the recognizer's language and maximum segment length. *(All clients)* — `voice_input/availability`
- Voice input runs only with a recognizer installed and enabled; otherwise the log says "voice input is off". *(Operator)* — `voice_input/availability`
- Startup logs voice input's version, queue and limits. *(Operator)* — `voice_input/availability`
- Voice input is off when OPENCHIME_STT is off or its data is missing, logged with the reason. *(Operator)* — `voice_input/availability`
- OPENCHIME_STT (on by default) uses about 55 MB while hearing. *(Operator)* — not asserted: A memory figure for the built-in recognizer, which the harness daemon does not load.

### Limits

- At most 4 speech segments may wait per connection. *(Server)* — not asserted: The harness recognizer answers in milliseconds, so a fifth may find none waiting; the limit is the `netloop` suite's, its recognizer stepped.
- Voice segments are limited per connection per minute, and only a few may wait; more get "too many segments". *(Server)* — `voice_input/errors`
- Closing a connection drops its waiting speech. *(Server)* — not asserted: The harness recognizer answers in milliseconds, so nothing is still waiting when a flow closes a connection; the daemon's dropping of a closed connection's speech is what does it.
- Speech segments are at most 30 seconds, heard in windows cut at a quiet moment; the model unloads after 5 idle minutes. *(Server)* — `voice_input/errors`

### Free talk

- Free-talk posts count against the send limit and go into the thread when one is open. *(Server)* — `voice_input/free_talk`
- In free talk, recognized speech is posted as the speaker through the normal send path. *(All clients)* — `voice_input/free_talk`
- A posted segment returns its text and message; a refused post says "post refused". *(All clients)* — `voice_input/free_talk`
- Free talk starts an utterance after 60 ms of speech, keeping the moment before, and ends it after 700 ms of quiet. *(All clients)* — not asserted: The client's segmenter, which the synthetic microphone's steady tone never pauses: the `voice` suite (the segmenter, over synthetic voiced sound and quiet).
- Utterances with under 400 ms of speech are dropped as noise. *(All clients)* — not asserted: As above: the `voice` suite (the segmenter, over synthetic voiced sound and quiet).
- A composer button turns free talk on and off. *(Desktop)* — `voice_input/dictation_app`
- Free talk is not offered in archived channels. *(Desktop)* — `voice_input/dictation_app`
- Turning free talk on or off is announced "Free talk on" or "Free talk off"; push to talk announces "Listening". *(Desktop)* — `voice_input/dictation_app`

### Push to talk

- In push to talk, recognized words return to the speaker for editing and are not posted. *(All clients)* — `voice_input/push_to_talk`
- Push to talk works in the New message pane before a conversation is chosen. *(All clients)* — `voice_input/push_to_talk`
- Releasing sends what was said; cancelling drops it. *(All clients)* — `voice_input/dictation_app`
- Push to talk keeps everything until release and drops presses with under 160 ms of speech. *(All clients)* — not asserted: As above: the `voice` suite (the segmenter, over synthetic voiced sound and quiet).
- Push-to-talk words go to the composer and thread where spoken. *(All clients)* — `voice_input/dictation_app`
- Holding the microphone button dictates; releasing ends it. *(Desktop)* — `voice_input/dictation_app`
- Leaving the window ends a push-to-talk hold, so the microphone is never left open. *(Desktop)* — not asserted: Needs the window to lose focus, which a headless harness window does not.
- Only the mouse or key that started push to talk can end it. *(Desktop)* — not asserted: The harness drives the button by invoke, which toggles (an invoke cannot be held); mouse and key holds need a real pointer and keyboard.
- Words are inserted at the caret, spaced, each piece undoable. *(Desktop)* — `voice_input/dictation_app`

### Voice input errors

- Speech is checked before recognition; a person not allowed is refused with "segment refused". *(Server)* — `voice_input/push_to_talk`
- A window that fails fails the whole segment with its reason. *(Server)* — not asserted: The harness recognizer does not fail; the `stt` suite (the recognition worker with a stub engine).
- A failed recognition says "recognition failed" and is logged. *(All clients)* — not asserted: The harness recognizer does not fail; the `stt` suite (the recognition worker with a stub engine).
- Voice input is refused with "voice input is off", "bad segment", or "segment too long". *(All clients)* — `voice_input/errors`
- Speech sent out of order or past its length is refused with "bad chunk"; incomplete speech with "incomplete segment". *(All clients)* — `voice_input/errors`
- A busy recognizer says "recognizer busy". *(All clients)* — not asserted: Needs 64 segments waiting at once across connections; the queue's refusal is the `stt` suite (the recognition worker with a stub engine).
- Speech too long for the model is refused with a reason. *(All clients)* — `voice_input/errors`
- Speech being sent when the connection drops is lost. *(All clients)* — not asserted: Needs the connection dropped mid-segment, in the millisecond a segment takes to send.
- Refusals are reported once, with where they were spoken. *(All clients)* — `voice_input/errors`
- Microphone errors: "Microphone blocked by <settings>", "No microphone was found.", "The microphone is in use by a recording.", "The microphone could not be opened." *(Desktop)* — not asserted: As above: blocked asserted in voice_input/dictation_app.
- Server refusals read "That was too long to recognize in one piece.", "Voice input is unavailable right now.", "Sending too fast. That piece was not posted", "What you said could not be recognized." and others. *(Desktop)* — not asserted: The app never sends a segment the server refuses (it cuts at the limit, keeps its pace, and offers dictation only where it is allowed); the refusals are asserted on the wire in voice_input/errors and push_to_talk.
- A recognizer that fails to load reports "opening the engine: …". *(Operator)* — not asserted: The harness recognizer always opens; the `sttkit` suite (the recognizer, its file and a reference fixture).
- A failure to turn tokens into text reports "cannot decode the tokens". *(Operator)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture).

### Mentions

- Spoken names of conversation members become @mentions. *(Server)* — `voice_input/free_talk`
- Trailing punctuation is not taken as part of a spoken name. *(Server)* — `voice_input/free_talk`
- Names with characters a mention cannot hold never become mentions. *(Server)* — not asserted: the `stt` suite (spoken mentions); the seeded accounts' names have none.
- A name must end at a word boundary, so "at Danaher" never becomes @Dana. *(Server)* — `voice_input/free_talk`
- "at <name>" becomes an @mention when exactly one member has that name, written in their own spelling. *(All clients)* — `voice_input/free_talk`
- A name nobody has, or two people share, stays as words. *(All clients)* — `voice_input/free_talk`

### Starting

- Voice input works in push to talk or free talk; free talk needs a conversation. *(All clients)* — `voice_input/push_to_talk`
- Free talk needs the right to post and is refused in archived channels; push to talk needs read access. *(All clients)* — `voice_input/push_to_talk`
- Dictation is offered only signed in, with voice input available, in a conversation, not New message or a video message. *(Desktop)* — `voice_input/dictation_app`
- Dictation goes to the open thread, else the conversation. *(Desktop)* — `voice_input/dictation_app`

### Diagnostics

- openchimed --stt-hear FILE recognizes one recording. *(Operator)* — `voice_input/diagnostics`
- --stt-hear takes a 16-bit mono WAV at any rate and prints what the server would hear, with timing. *(Operator)* — `voice_input/diagnostics`
- --stt-hear refuses files that are not 16-bit mono WAV. *(Operator)* — `voice_input/diagnostics`

### Voice data

- Voice input needs recognizer.bin and recognizer_license. *(Operator)* — not asserted: The built-in recognizer's data, which the harness daemon does not carry: the `sttkit` suite (the recognizer, its file and a reference fixture); voice_input/diagnostics runs the release daemon on build/stt.
- The recognizer is read from /usr/share/openchime/stt, or stt/ beside the server. *(Operator)* — not asserted: the `tts_data` suite (the shared lookup: the system directory, then beside the executable); voice_input/diagnostics runs the release daemon on build/stt beside it.
- The recognizer's manifest is checked at start; a mismatch turns voice input off. *(Operator)* — `voice_input/availability`
- Missing recognizer data turns off voice input only, not read-aloud. *(Operator)* — not asserted: A release keeps the two in separate directories (tts/ and stt/), checked separately at start; the harness engines share one manifest, so a flow cannot spoil one without the other.
- recognizer.bin that is the wrong version, truncated, corrupt, or for another model is refused, naming the fault. *(Operator)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture).
- An unreadable recognizer file reports "cannot read" or "cannot map" with the path. *(Operator)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture).

### Recognition

- Speech recognition runs inside the server; no outside service is called. *(Server)* — `voice_input/availability`
- Recognition has its own thread, so a long read-aloud never delays dictation. *(Server)* — not asserted: the `stt` suite (the recognition worker with a stub engine); read-aloud's worker is a separate one (the `tts_worker` suite).
- Results return in the order speech was sent. *(Server)* — `voice_input/push_to_talk`
- The recognizer loads on first use and unloads when idle. *(Server)* — `voice_input/push_to_talk`
- Long speech is heard in windows cut at quiet moments, so words are not split. *(Server)* — not asserted: The harness recognizer hears a segment whole; the windowing is the built-in recognizer's, the `sttkit` suite (the recognizer, its file and a reference fixture).
- Words from consecutive windows are joined with single spaces. *(Server)* — not asserted: As above: the `sttkit` suite (the recognizer, its file and a reference fixture).
- At stop, the current segment finishes and queued ones are dropped. *(Server)* — not asserted: the `stt` suite (the recognition worker with a stub engine).
- The recognizer runs on one thread with no outside library. *(Server)* — not asserted: A property of the build, the `sttkit` suite (the recognizer, its file and a reference fixture).
- The recognizer's data is read in place, never copied. *(Server)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture).
- Recognition matches the published model exactly. *(Server)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture) (a reference fixture).
- Output is capped per second of audio, so noise cannot make it repeat itself endlessly. *(Server)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture) (the tokens-per-second ceiling).
- Voice input understands US English. *(All clients)* — `voice_input/availability`
- Hearing nothing returns empty text, without error. *(All clients)* — `voice_input/push_to_talk`
- Recognized text is clean words, never cut mid-character. *(All clients)* — not asserted: the `sttkit` suite (the recognizer, its file and a reference fixture).
- The log records load time and each segment's length and speed. *(Operator)* — `voice_input/push_to_talk`

### Privacy

- Dictated audio is never stored; it is freed once heard. *(Server)* — not asserted: Held in memory only and freed once heard; a flow sees the process from outside, where nothing of a segment appears.
- Nothing from dictation is written to disk, and the microphone is released when dictation ends. *(All clients)* — not asserted: As above; the microphone's release is asserted by the recorder taking it in voice_input/dictation_app.
- Speech is sent ahead of file transfers and never written to disk. *(All clients)* — not asserted: The client library's send order, which a flow cannot time against a transfer.

### Dictation

- Steady background noise is ignored without clipping the start of words. *(Server)* — not asserted: The client's segmenter: the `voice` suite (the segmenter, over synthetic voiced sound and quiet).
- Dictation keeps the microphone open for one conversation until stopped, in free talk or push to talk. *(All clients)* — `voice_input/dictation_app`
- A person can choose the microphone, or use the default. *(All clients)* — not asserted: The synthetic device offers one microphone.
- Dictation works in threads as well as channels. *(All clients)* — `voice_input/free_talk`
- The client's own playback is cancelled from the microphone. *(All clients)* — not asserted: the `voice` suite (the echo canceller's ERLE harness).
- A failure to start says whether the microphone is blocked by the system, missing, or busy. *(All clients)* — not asserted: Blocked is asserted in voice_input/dictation_app; missing and busy need a machine with no microphone or one another program holds, which the synthetic device is not.
- A "speaking now" indicator shows when speech is heard. *(All clients)* — `voice_input/dictation_app`
- A segment is at most the server's limit, 30 seconds by default; longer speech continues in the next segment, cut at a pause. *(All clients)* — not asserted: The client's segmenter: the `voice` suite (the segmenter, over synthetic voiced sound and quiet); the server's limit is asserted in voice_input/errors.
- Dictation uses the microphone chosen for video messages. *(Desktop)* — not asserted: The synthetic device offers one microphone.
- Leaving the conversation stops dictation, discarding it. *(Desktop)* — `voice_input/dictation_app`
- The mic button is red for push to talk or accent for free talk, ringed while speech is heard. *(Desktop)* — `voice_input/dictation_app`

### In the terminal

- Ctrl+D held is push to talk, its words put in at the composer's end; Ctrl+G or "Free talk: post what I say" turns free talk on or off; a status line says "Voice input: listening", "Voice input: recognizing" or what went wrong, and "Voice input isn't available on this workspace." where it is not offered. *(Terminal)* — not tested: the terminal client is not in the nightly yet; its loop is checked by the `tui_dictate` suite

## Summaries

### Turning summaries on

- Summary requests made while the model starts wait, and fail if it fails to load. *(Server)* — not asserted: As above: no flow can ask while the bring-up is in hand.
- Summaries are offered only when the summary worker is on. *(All clients)* — `summaries/availability`, `summaries/starting`
- If summaries fail to start, every waiting request is told "Summaries could not be started on this server." *(All clients)* — not asserted: While summaries come up the harness counts the bring-up as work in hand, so no flow can sign in or ask anything until it is done (a SYNC waits for it); a request asked after a failed start is told "Summaries are not turned on." (summaries/starting).
- Where summaries are off, a request says "Summaries are not turned on." *(All clients)* — `summaries/availability`
- OPENCHIME_SUMMARY is off, local (a model inside the server) or cloud:<url>,<model>. *(Operator)* — `summaries/availability`
- OPENCHIME_SUMMARY_API_KEY holds a hosted API key for cloud summaries. *(Operator)* — `summaries/availability`

### Summary notices

- A summary notice is removed a day after it was seen; unseen ones stay. *(Server)* — `summaries/notices`
- Summaries made while a person was away are waiting for them when they sign in. *(All clients)* — `summaries/the_queue`
- A person can open a summary-ready notice or dismiss it. *(All clients)* — `summaries/the_queue`
- A finished summary goes to the screen that asked, or else a notice goes to all the person's devices. *(All clients)* — `summaries/the_queue`
- Unseen summary notices arrive at sign-in, oldest first. *(All clients)* — `summaries/the_queue`
- Closing the app does not stop a summary; it arrives as a notice. *(All clients)* — `summaries/notices`
- Opening a notice shows the summary or why it failed; one no longer kept says "This summary is no longer kept." *(All clients)* — `summaries/the_queue`, `summaries/notices`
- A ready notice reaches every device, and sign-in, until seen. *(All clients)* — `summaries/the_queue`
- Notices read "Your summary of #x (Today) is ready" or "Couldn't summarize #x (Today)". *(All clients)* — `summaries/notify_app`
- A ready summary toasts with "View"; a failed one with "Try again". *(Desktop)* — `summaries/notify_app`
- Notify me says "We'll let you know when your summary is ready."; Cancel says "Summary canceled." *(Desktop)* — `summaries/notify_app`
- Opening a notice shows the summary in its conversation. *(Desktop)* — `summaries/notify_app`
- A finished summary's toast has View; a failed one has Try again. *(Desktop)* — `summaries/notify_app`
- Summary notices read "Ready to read." or "Couldn't summarize. Open it to try again." *(Desktop)* — `summaries/notify_app`
- "Back to the summary" and "Summaries ready (N)": Enter opens, d dismisses. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The header shows "✦ N ready". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- "✦ <title> · Ctrl+K to open". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- d dismisses a ready summary; opening one selects its conversation. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Summarizing

- A stored summary is reused while the summarizer's version is unchanged. *(Server)* — `summaries/reuse`
- Closing a connection drops its pending summary requests. *(Server)* — not asserted: What it drops is the watch: the request goes on and is told as a notice ([PROTOCOL.md](./PROTOCOL.md) §5.16m), asserted in summaries/notices; the queue's rows are the `summary` suite (test_queue).
- Waiting summary requests survive a restart and arrive as notices when made. *(Server)* — `summaries/notices`
- Any change to a message removes the summaries built on it. *(Server)* — `summaries/reuse`
- If summaries cannot start, watched requests are answered; others wait. *(Server)* — not asserted: As above: no flow can ask while the bring-up is in hand.
- A summary stored in an older form is written again. *(Server)* — not asserted: the `summary` suite (test_store): a stored body of an older shape is not readable and is made again.
- Requests wait in a queue that survives restarts, oldest first, up to 64. *(Server)* — `summaries/the_queue`
- A request whose asker left before it started is skipped. *(Server)* — not asserted: the `summary` suite (test_queue): a row taken after it was answered or cancelled is gone, and the worker looks again.
- A request someone is waiting on comes before background work. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Summaries run on one thread at the lowest CPU priority, one model call at a time. *(Server)* — not asserted: The worker's thread and priority are not observable from a flow beyond one call at a time, which the stub sees (summaries/the_queue holds one and the rest wait).
- Everything already summarized is reused, so overlapping requests share work. *(Server)* — `summaries/reuse`
- The same messages with different bounds or time zone make distinct summaries. *(Server)* — `summaries/spans`
- A failed summary keeps the pieces it finished for the next try. *(Server)* — `summaries/notices`
- At stop, generation is abandoned and waiting requests are answered with an error. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion); in a flow the hosted call in hand would hold the stop until it returns.
- Summaries cover people's and integrations' posts, never deleted messages or call events. *(Server)* — `summaries/spans`
- A summary is stored only if every message it was built from is unchanged. *(Server)* — `summaries/reuse`
- A person can summarize a conversation over a chosen span. *(All clients)* — `summaries/availability`
- Encrypted conversations cannot be summarized. *(All clients)* — `summaries/spans`
- A person can stop watching a summary, and be told when it is ready, or cancel it. *(All clients)* — `summaries/the_queue`
- Waiting requests see their place in the queue, or "starting" while the summarizer comes up. *(All clients)* — `summaries/the_queue`
- Summary requests are queued in order; a full queue is refused. *(All clients)* — `summaries/the_queue`
- Asking again for the same span, from any device, joins the waiting request; every device that asked is given the summary. *(All clients)* — `summaries/the_queue`
- Cancelling answers "Summary canceled." and stops one in progress. *(All clients)* — `summaries/the_queue`
- Spans: unread, today, since yesterday, last 7 days, or a date range, in your time zone. *(All clients)* — `summaries/spans`
- A range must end after it starts. *(All clients)* — `summaries/spans`
- A summary from an older version is shown while it is rebuilt. *(All clients)* — not asserted: the `summary` suite (test_store): found by an older version and readable, it is answered while the rebuild waits; the hosted engine's version is its model name, fixed for a run.
- Channels and DMs can be summarized for someone catching up. *(All clients)* — `summaries/availability`
- A span with no messages gives an empty summary, not an error. *(All clients)* — `summaries/spans`
- Summaries are offered only where the server offers them. *(All clients)* — `summaries/availability`
- Asking for a new summary leaves the previous one running unwatched. *(All clients)* — `summaries/notify_app`
- Waiting shows "Waiting: N request(s) ahead of yours.", or that the summarizer is starting or working ("This can take a few minutes."). *(All clients)* — `summaries/summary_app`
- A failed summary can be retried over the same span. *(All clients)* — `summaries/the_queue`
- The menu offers "Unread", "Today", "Since yesterday", "Last 7 days" and "Custom date range". *(All clients)* — `summaries/summary_app`
- A custom range can be typed as two dates; impossible or reversed dates are refused. *(All clients)* — `summaries/range_app`
- Ranges show as "Sep 28 - Oct 5". *(All clients)* — `summaries/range_app`
- While working, the title reads "Summarizing unreads in #general". *(All clients)* — not asserted: The title is made by one function for every span (oca_summary_wait_title); summaries/summary_app asserts it as "Summarizing today in #general", since the unread span is empty for someone with the conversation open (it is asked over the wire in summaries/spans).
- The range calendar shows two months; first click is the start, second the end; future days cannot be picked. *(All clients)* — `summaries/range_app`
- The header's Summarize button opens a menu of spans. *(Desktop)* — `summaries/summary_app`
- Summarize appears only where available, not in encrypted DMs. *(Desktop)* — not asserted: Encrypted DMs need two enrolled devices; the daemon's refusal is "An encrypted conversation cannot be summarized.", and the button's absence where summaries are off is asserted in summaries/availability's offer.
- The Summarize menu offers unread, today, daily, past week and a custom range. *(Desktop)* — `summaries/summary_app`
- The custom range calendar shows last month and this one, Start focused; future days cannot be picked. *(Desktop)* — `summaries/range_app`
- Picking or typing fills Start and End; errors read "A date is written YYYY-MM-DD.", "That day has not happened yet.", "The end date is before the start date." *(Desktop)* — `summaries/range_app`
- Enter summarizes, Esc closes, Tab switches field. *(Desktop)* — `summaries/range_app`
- The range reads "Tue, Sep 15 – Tue, Sep 29, 2026 · 15 days". *(Desktop)* — `summaries/range_app`
- The hint reads "Pick the first day, then the last, or type them as YYYY-MM-DD." *(Desktop)* — `summaries/range_app`
- While it is made, the pane shows what and where it stands, with "Notify me when ready" and "Cancel". *(Desktop)* — `summaries/summary_app`
- Empty: "No messages in this span." or "Nothing to summarize in this span: its threads go on past it." *(Desktop)* — `summaries/range_app`
- Starting a summary opens the pane beside the conversation. *(Desktop)* — `summaries/summary_app`
- Summarize stays grey until both days are picked. *(Desktop)* — `summaries/range_app`
- Spans: Unread, Today, Since yesterday, Last 7 days, Custom date range. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- "Summarize ▾" sits beside the title. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- While being made: what, where and queue position; n notifies when ready, c cancels. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The custom range picker has two date fields and two months; Enter picks first then last day. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Range errors: "A date is YYYY-MM-DD.", "That day has not happened yet.", "The end date is before the start date.", "Pick the first and last day." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Spans open the summary; Custom opens the picker. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Summaries record the tokens read and CPU time spent. *(Operator)* — `summaries/availability`

### Summary errors

- A refused summary says "You cannot read that conversation." or "The summary could not be made." *(All clients)* — `summaries/spans`
- A full queue says "Too many summaries are being made; try again shortly." *(All clients)* — `summaries/the_queue`
- If the conversation keeps changing during a summary, it fails with "the channel kept changing". *(All clients)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Failures say why: the model did not load or answer, the answer was malformed, or reading or storing failed. *(All clients)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) and the `summary` suite (the hosted engine over a fake API, test_cloud); a model refusing the request is asserted in summaries/the_queue.
- Failures read "Summaries aren't available right now", "You can't summarize this conversation", "Summary canceled", or "This summary couldn't be made". *(All clients)* — not asserted: The titles the app gives each status (oca_summary_fail_title); the failed pane is asserted in summaries/notify_app (Try again).
- A failure shows the title, reason and "Try again", unless refused. *(Desktop)* — not asserted: Asserted in summaries/notify_app (the failed pane and its Try again); the refusal's own pane is the same code with no button.
- A failure shows the reason and "Press r to try again."; empty spans say "No messages in this span." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A prompt too long for the model is refused with its size. *(Operator)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).
- Local model failures say why: cannot load, cannot read the prompt, stopped mid-answer, or ran out of room. *(Operator)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).
- Running out of memory for the context is reported with its size. *(Operator)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).

### Summary model

- The summary model's first download follows redirects, checks its SHA-256 and size, and can be stopped. *(Server)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- Fetching and converting the local model runs at idle priority and pauses while the machine is busy. *(Server)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- The model loads on first need and unloads after 5 minutes unused, or at once when memory stays low. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A local model runs in the server on one core. *(Server)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).
- The model file is memory-mapped, so its memory can be given back under pressure. *(Server)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).
- Fetching stops at shutdown. *(Server)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- The local summary model runs on one thread with no outside library. *(Server)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).
- Summaries are offered from the start; requests wait while the model loads. *(All clients)* — not asserted: While summaries come up the harness counts the bring-up as work in hand, so no flow can ask until it is done; offered from the start is the capability asserted in summaries/availability.
- In cloud mode, summaries must answer a test prompt first; in local mode, the model, about 1.3 GB, is fetched at first start, the CPU checked and the model loaded; failures are logged. *(Operator)* — not asserted: Cloud: asserted in summaries/starting (refused probes leave summaries off, logged). Local: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- The local model is Qwen3.5 2B, under Apache-2.0. *(Operator)* — not asserted: The local model is 1.3 GB fetched from Qwen's repository; the nightly runs the hosted engine against the driver's endpoint, and the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite pin it.
- The local model is never packaged; it is fetched from Qwen's repository at a pinned commit when summaries are first on. *(Operator)* — not asserted: The local model is 1.3 GB fetched from Qwen's repository; the nightly runs the hosted engine against the driver's endpoint, and the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite fetch it from a local server.
- Each fetched file is checked against a pinned SHA-256 and size; good files are not fetched again. *(Operator)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- The model is converted to summary/summary.bin beside the database, checked against a pinned SHA-256, and the licence is kept. *(Operator)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- Later starts fetch nothing; a missing or altered model is made again. *(Operator)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- If fetching or converting fails, nothing partial is left and summaries stay off, with the reason. *(Operator)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- Fetching and converting are logged step by step. *(Operator)* — not asserted: the `summary` suite (the model's fetch and conversion, test_model_fetch and test_model_fetch_harness) and the `sumkit` suite.
- A damaged or unrunnable summary.bin is refused at open, naming the fault. *(Operator)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).
- summary.bin records whether it is quantised and its sources' SHA-256. *(Operator)* — not asserted: the `sumkit` suite (the local engine: its file, tokenizer, grammar and forward pass).

### Summary layout

- A summary has an overview, titled topics each with what happened and where it stands, details of who did what, Needs attention, and More topics. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- A summary is about one word per 10 summarized, between 100 and 600, never longer than the original. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- A summary has 2 to 6 topics, about one per 100 words. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- Each topic has up to 3 details, at least 2 in longer summaries. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- Topic titles are 2 to 6 words; accounts one to three sentences; details one sentence. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- Needs attention lists only actions and unanswered questions, at most 5, and is left out when there are none. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- More topics names up to 10 further topics by title, in larger summaries. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- Every line cites up to 3 source messages, so the reader can jump to them. *(All clients)* — not asserted: The body clients get is the `summary` suite's (test_client_body); summaries/availability asserts its posters, count and sources on the wire, and summaries/summary_app the citation and topic in the pane.
- Each topic shows how many messages are behind it and who took part. *(All clients)* — not asserted: The body clients get is the `summary` suite's (test_client_body); summaries/availability asserts its posters, count and sources on the wire, and summaries/summary_app the citation and topic in the pane.
- Topics with decisions or actions come first, then questions, then the busiest and most recent. *(All clients)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- A summary comes with who posted in the span, the message count and the source messages it cites. *(All clients)* — not asserted: The body clients get is the `summary` suite's (test_client_body); summaries/availability asserts its posters, count and sources on the wire, and summaries/summary_app the citation and topic in the pane.
- A cited message deleted since is left out of the sources. *(All clients)* — not asserted: The body clients get is the `summary` suite's (test_client_body); summaries/availability asserts its posters, count and sources on the wire, and summaries/summary_app the citation and topic in the pane.
- Cited messages can be previewed with author, time, thread and full text. *(All clients)* — not asserted: The pane over a two-line summary has none of the longer parts or a hover the harness can hold; its topic toggle, citation and footer are asserted in summaries/summary_app, its frame the baseline frame summary_app_end.
- Posters read "A, B, and C"; cited times "Today at 11:22 AM", with a 24-hour option. *(All clients)* — not asserted: The body clients get is the `summary` suite's (test_client_body); summaries/availability asserts its posters, count and sources on the wire, and summaries/summary_app the citation and topic in the pane.
- Poster names in the text show as mentions. *(All clients)* — not asserted: The body clients get is the `summary` suite's (test_client_body); summaries/availability asserts its posters, count and sources on the wire, and summaries/summary_app the citation and topic in the pane.
- A topic's chevron shows its details; a citation jumps to its message with the summary still open. *(Desktop)* — not asserted: The pane over a two-line summary has none of the longer parts or a hover the harness can hold; its topic toggle, citation and footer are asserted in summaries/summary_app, its frame the baseline frame summary_app_end.
- Topic details open and close per summary. *(Desktop)* — `summaries/summary_app`
- The summary is "of #channel" or "of @person". *(Desktop)* — `summaries/summary_app`
- Posters show as mentions and citations [n] in accent. *(Desktop)* — `summaries/summary_app`
- The header shows the dates, message count and up to three posters' faces. *(Desktop)* — `summaries/summary_app`
- The overview, topics with people and message counts, "More details", "Needs attention" and "More topics" are shown with citations. *(Desktop)* — not asserted: The pane over a two-line summary has none of the longer parts or a hover the harness can hold; its topic toggle, citation and footer are asserted in summaries/summary_app, its frame the baseline frame summary_app_end.
- The footer says "AI-generated summarization may be inaccurate." *(Desktop)* — `summaries/summary_app`
- The summary pane scrolls; hovering shows message counts, posters and "More detail". *(Desktop)* — not asserted: The pane over a two-line summary has none of the longer parts or a hover the harness can hold; its topic toggle, citation and footer are asserted in summaries/summary_app, its frame the baseline frame summary_app_end.
- Hovering a citation shows its author, channel or thread, up to four lines and when. *(Desktop)* — not asserted: The pane over a two-line summary has none of the longer parts or a hover the harness can hold; its topic toggle, citation and footer are asserted in summaries/summary_app, its frame the baseline frame summary_app_end.
- A summary pane closes when you leave its conversation. *(Desktop)* — `summaries/summary_app`
- A thread pane offers Summarize thread where summaries are on; the summary opens in the summary pane, titled as the thread's. *(Desktop)* — `summaries/thread_app`
- A thread is summarized from its root and replies alone, from the store until a new reply comes. *(Server)* — exception: no flow yet; `netloop` `test_summaries`
- The summarize menu offers "This thread" while a thread is open. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Summaries show dates, counts, overview, topics and details with citations. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Selecting a detail shows each cited message under it. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Summaries list "Needs attention", "More topics" and "AI-generated summarization may be inaccurate." *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Keys: ↑↓ select, Space toggles details, Enter goes to the message, Esc closes. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- People named in a summary are highlighted. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A summary closes when you leave its conversation. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Going to a cited message loads around it if needed. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Summary writing

- Summaries say only what the messages say, name people only for their own words, and never interpret. *(Server)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- Greetings and small talk are left out. *(Server)* — not asserted: The stub's answers are the flow's own, fixed sentences, so what a model writes is not the nightly's to judge; the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) holds the form and the sizes.
- Conversations are read in chunks, starting a new one after 45 quiet minutes. *(Server)* — not asserted: the `summary` suite (chunks and splits, test_cut and test_split).
- Thread replies stay with their thread; a large thread is summarized on its own first. *(Server)* — not asserted: the `summary` suite (chunks and splits, test_cut and test_split).
- A huge message is split at paragraphs, lines, sentences, then words. *(Server)* — not asserted: the `summary` suite (chunks and splits, test_cut and test_split).
- Messages without an author name are attributed to "someone". *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Runs of near-identical messages collapse into one line with a count, like "(x14)". *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Dates are marked in what the model reads, so it knows when things happened. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Long spans become notes on events, decisions, actions and questions, merged level by level until the summary can be written. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Extra notes past what was asked are dropped, not the whole answer. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A span small enough is summarized from its messages directly; larger ones from notes. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Notes are grouped under their date in the reader's time zone. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- The model is told whether it reads a #channel or a direct message. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A long message is summarized in parts, then merged. *(Server)* — not asserted: the `summary` suite (chunks and splits, test_cut and test_split).
- An integration's post is attributed to the name it signs with. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A thread belongs to the period of its last activity. *(Server)* — not asserted: the `summary` suite (chunks and splits, test_cut and test_split).
- Each message is read as plain text; one with no text reads "(an attachment)". *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).

### Summary checks

- The model writes within a fixed form, each line opening with citations. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- Citations are read in many forms, and ones naming lines that do not exist are ignored. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- A sentence stating a number its sources do not contain is removed. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- A sentence naming someone its sources do not mention is removed. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- Lines that cite nothing, say nothing, or repeat another are dropped. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- Bullets, numbering and stray punctuation are tidied off. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- Answers that stray from the form are still read where possible. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- More topics lists each new topic once, without citations or trailing periods. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- Empty topics are removed; without an overview, the first topic's account stands in. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- An answer with nothing usable left is a failure. *(Server)* — not asserted: the `summary` suite (the checks on an answer, test_parse).
- A summary more than 20% too long is shortened once by the model. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A part over its cap is rewritten up to twice, keeping every name, number and fact, then cut at a sentence. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A summary still too long moves low-ranked topics to More topics, then drops details and attention items, then cuts at a sentence. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A runaway answer is asked for once more. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).
- A rewrite keeps the original citations, and one that fails the checks leaves the original. *(Server)* — not asserted: the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion).

### Idle-time work

- A local model pauses while the machine is busy; a hosted model does not. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- When the machine is quiet, summaries are made ahead of time so they are ready when asked. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Changed parts of conversations are summarized again first. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Then every channel active in the last 7 days is summarized, a day at a time, most active first. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Background work skips deleted messages, call events and encrypted conversations. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Periods people asked for and a change purged are made again; one that fails is not retried until asked. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Periods made by an older model or prompt are rebuilt. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- After a change removes summaries, that part of the conversation is summarized again. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- A local generation pauses when the machine is busy and resumes where it left off. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Generation pauses above 70% CPU and resumes below 50%. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Generation pauses under 256 MB free memory, and the model unloads after 30 seconds of it. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Generation pauses while the server is busy with people's traffic. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.
- Background work starts only after 15 quiet seconds. *(Server)* — not asserted: the `summary` suite (the load gate, test_gate) and the `summary` suite (the worker's whole build over a stub model, test_build and test_recursion) (idle work); the `summary` suite (test_remote_ungated) for the hosted model's.

### Logging

- Each model call is logged with its stage, tokens and times. *(Operator)* — `summaries/availability`
- Each request logs its calls, tokens, time, dropped sentences, rewrites, retries and outcome. *(Operator)* — `summaries/availability`
- Runaway and malformed answers, and model unloads, are logged. *(Operator)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.

### Hosted model

- Requests send only the fields every such API reads, so any provider can answer. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- The hosted model gets the same prompts; its answer's form is checked by parsing. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- A leading <think> block is dropped. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- At start a one-line probe detects a model that reasons before answering. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- A reasoning model is told not to reason in each provider's way until one works. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- Busy or failing servers are retried up to 5 times, honouring Retry-After, at most 60 seconds a wait. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- One answer may take up to 10 minutes. *(Server)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- Summaries can use any OpenAI-style chat API, given a URL, model name and optional key. *(Operator)* — `summaries/availability`
- The hosted endpoint must be https, or http to loopback. *(Operator)* — not asserted: the `config` suite reads OPENCHIME_SUMMARY's URL; the nightly's endpoint is http on loopback (summaries/availability).
- A model that cannot stop reasoning but still answers is used and logged; one that answers nothing leaves summaries off. *(Operator)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- Each retry wait is logged. *(Operator)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- Hosted failures are told apart: unreachable, bad status, not JSON, refused, empty, or runaway. *(Operator)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.
- Each call records its tokens and time, retries and waits. *(Operator)* — not asserted: the `summary` suite (the hosted engine over a fake API, test_cloud); a retry's real waits (2 to 32 seconds) are kept out of the nightly.

## Client shell: navigation, sidebar, palette, keyboard, preferences, appearance, accessibility, window and platform

### About

- The About screen shows the server's build. *(All clients)* — `shell/about_app`
- About's Copy copies the text: "Copied". *(Desktop)* — `shell/about_app`
- About has Copy, What's new and Close. *(Desktop)* — `shell/about_app`
- About shows the client build and platform, the server build or "not connected", and the protocol. *(Desktop)* — `shell/about_app`
- Copy gives "OpenChime client <build> (<platform>), server <build>, protocol <n>". *(Desktop)* — `shell/about_app`

### What's new

- Release notes are fetched from central for a build. *(Server)* — `shell/whats_new`
- Release notes are kept 6 hours, failures 5 minutes. *(Server)* — `shell/whats_new`
- The client can show the release notes for the server's build, fetched from central. *(All clients)* — `shell/whats_new`
- Release notes that cannot be fetched say "the release notes could not be fetched". *(All clients)* — `shell/whats_new`
- The app shows what is new in the build it runs. *(All clients)* — `shell/about_app`
- Source builds, "dev", never ask for notes. *(All clients)* — `shell/about_app`
- Notes show the release number, date, and sections of items, some linked. *(All clients)* — not asserted: Release notes reach the app only for a release build; the harness app is a source build ("dev") and never asks (shell/about_app). The daemon's side is shell/whats_new; the notes' parsing is the `release_notes` suite.
- The notes link to https://openchime.io/releases/build/<build id>. *(All clients)* — not asserted: As above: a source build has no notes to link; its "Open on openchime.io" is asserted in shell/about_app.
- A build that is not a release is told apart from a failure. *(All clients)* — `shell/whats_new`
- When notes are unavailable, the app offers the web page instead. *(All clients)* — not asserted: As above; "Open on openchime.io" offered for the source build is asserted in shell/about_app.
- Links in What's new open in the browser. *(Desktop)* — not asserted: As above: no notes reach a source build.
- What's new shows this build's release notes, or "not a release" for a source build. *(Desktop)* — `shell/about_app`
- What's new has "Open on openchime.io" and Close. *(Desktop)* — `shell/about_app`
- What's new loads without blocking: "What's new in release N", the date and items, linked items open in the browser. *(Desktop)* — not asserted: As above: no notes reach a source build.
- A source build says "This build is not a release."; a failure says "Could not load the release notes." with a link. *(Desktop)* — `shell/about_app`

### Preferences

- Each kind of client keeps its own settings, synced to all of a person's devices. *(All clients)* — `shell/prefs_app`
- An empty value deletes a setting; settings sync only to devices of the same kind. *(All clients)* — not asserted: The desktop's bucket ("gui") synced to her other device is asserted in shell/sidebar_app, rail_and_menus_app and prefs_app; deletion and other kinds are the daemon's rules, the `dbwriter` suite.
- Settings are kept per kind of client, up to 128 with values up to 512 bytes, applied only to that kind. *(All clients)* — not asserted: The caps are the protocol's (OCW_MAX_CLIENT_SETTINGS, OCW_SETTING_VALUE_MAX), and a full sidebar (32 stars, sections of 32) passes 512 bytes, past which its stars and section members are dropped without a word; the sync is asserted in shell/prefs_app.
- Preferences are stored with your account, so they follow you across machines. *(All clients)* — `shell/prefs_app`
- Nothing is saved until stored preferences arrive, so start-up never overwrites them. *(All clients)* — not asserted: A start-up race between the settings' arrival and a save; the colour menu's "settings are still loading" guard is the sidebar's code, and the flows sign in and wait for settings before changing any.
- Preferences has a category list, including AI clients. *(Desktop)* — `shell/prefs_app`
- Preferences apply on Save; Cancel restores them. *(Desktop)* — `shell/prefs_app`
- Preferences has six categories: Appearance, Messages, Notifications, System, AI clients, Accessibility; it opens on Appearance. *(Desktop)* — `shell/prefs_app`
- Categories sit in a left column, or wrap as chips above the rows when narrow; rows scroll. *(Desktop)* — not asserted: The left column is the baseline frame prefs_appearance; the narrow layout needs a window narrower than the harness's fixed 1120.
- Each row has a label, choice chips and a hint. *(Desktop)* — `shell/prefs_app`
- Changes apply live; Save keeps them and Cancel reverts them all. *(Desktop)* — `shell/prefs_app`
- Each choice has a stable automation id prefs.<row>.<value>. *(Desktop)* — `shell/prefs_app`
- Each choice tells assistive technology its row, its text and whether it is current. *(Desktop)* — `shell/prefs_app`
- Reset restores every default, applied on Save. *(Desktop)* — `shell/prefs_app`
- Also remembered: skin tone, video quality (720 default), noise suppression, devices, call layout, self-view and missed calls seen. *(Desktop)* — not asserted: Each is the setting of its own feature, asserted in its suite (reactions' skin tone, calls' layout and devices, video messages' quality).
- Preferences, Keyboard shortcuts and About open as sheets. *(Desktop)* — `shell/prefs_app`
- Preferences says "Saved to your account, so they follow you to another machine." with Cancel and Save. *(Desktop)* — `shell/prefs_app`
- Mouse, members panel, 24-hour time and panel widths follow your account; the server address never syncs. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- A config file is made on first run with mouse, members_panel, channels_width, members_width, time and workspace. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Defaults: mouse on, members auto, widths 22, 24-hour, no workspace. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Lines read key = value with # comments; widths 10–60. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The file lives in ~/.config/openchime/config, or %LOCALAPPDATA%\openchime\config. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Sidebar

- The sidebar has Starred, your own sections, Channels and Direct messages. *(All clients)* — `shell/sidebar_app`
- A conversation appears once: Starred takes it from other sections, a custom section from Channels and DMs. *(All clients)* — `shell/sidebar_app`
- Up to 32 conversations can be starred; Starred disappears when empty. *(All clients)* — `shell/sidebar_app`
- Up to 8 custom sections of 32 conversations, with names up to 31 characters. *(All clients)* — `shell/sections_app`, `shell/dialogs_app`
- Deleting a section returns its conversations; a full section refuses more. *(All clients)* — `shell/sections_app`
- Each section sorts A-Z, Recent or Unread first. *(All clients)* — `shell/sections_app`
- Each section filters All, Unread or Active. *(All clients)* — `shell/sections_app`
- "Unreads only" keeps the open conversation even once read. *(All clients)* — `shell/sidebar_app`
- "Find a conversation" matches the shown names, ignoring case. *(All clients)* — `shell/sidebar_app`
- Section headers always show with counts; a collapsed section shows only its header. *(All clients)* — `shell/sidebar_app`
- Unjoined unnamed channels and forgotten encrypted DMs are left out. *(All clients)* — not asserted: The sidebar's rows are oca_model_sidebar's, the `client_core` suite; encrypted DMs need two enrolled devices.
- Private channels show a lock; your note-to-self is marked "you"; DMs show the other person's picture and presence. *(All clients)* — not asserted: Drawn in the sidebar, as the baseline frames of the direct and channels suites show it.
- Conversations holding a draft are marked. *(All clients)* — not asserted: The mark is drawn; drafts are the keep suite's, its baseline frames showing the row.
- Sidebar choices sync across your devices. *(All clients)* — `shell/sidebar_app`
- The sidebar stays usable in pane views. *(Desktop)* — not asserted: Asserted in shell/sidebar_app: a conversation opened from the sidebar while New message shows.
- The sidebar header's compose button opens New message. *(Desktop)* — `shell/sidebar_app`
- Each section's menu holds its filter and sort. *(Desktop)* — `shell/sections_app`
- The sidebar has an unread chip. *(Desktop)* — `shell/rail_and_menus_app`
- Clicking a section header collapses or expands it, remembered. *(Desktop)* — `shell/sidebar_app`
- Clicking a conversation opens it, leaving any pane view. *(Desktop)* — `shell/sidebar_app`
- A section's menu button appears while hovering its header. *(Desktop)* — not asserted: Needs a pointer resting on the header; the same menu opens on right-click, asserted in shell/sections_app.
- Right-clicking a section header opens its filter menu; a conversation, the channel menu. *(Desktop)* — `shell/sections_app`
- The sidebar filter sits beside an Unreads toggle; Esc returns to the composer. *(Desktop)* — `shell/sidebar_app`
- Unreads only is remembered. *(Desktop)* — `shell/sidebar_app`
- The find box shows only beside the channel list. *(Desktop)* — not asserted: Asserted in passing: the find box is in the tree on Home (shell/sidebar_app) and its own view's lists are the DMs and files suites'.
- The header has the workspace name with ▾ and a compose button. *(Desktop)* — `shell/sidebar_app`
- "Find a conversation" filters as you type; "Unreads" shows only unread, never hiding the open one. *(Desktop)* — `shell/sidebar_app`
- The shelf has Threads with a count, "Drafts, scheduled & sent" with a count, amber after a failed schedule, and People. *(Desktop)* — `shell/rail_and_menus_app`
- Channel rows show # or a lock and your colour; DMs show presence, a count for groups, a lock for encrypted, "you" after yours. *(Desktop)* — not asserted: Drawn in the sidebar: the baseline frames sidebar and channel_colour (shell), and the direct suite's.
- The sidebar has Channels and Direct messages, with the desktop's sort, filter and collapse. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Labels: "# name", "🔒 name", presence ● ◑ ○, and "you" on your own DM. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Channels keys: ↑↓, ← and → collapse, s sort, f filter, n new, Enter. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Navigation rail

- The rail's views can be reordered and hidden, synced across devices; Home is always first. *(All clients)* — `shell/rail_and_menus_app`
- Rail order and visibility follow your account to other devices. *(All clients)* — `shell/rail_and_menus_app`
- Appearance shows, hides and reorders rail items. *(Desktop)* — `shell/rail_and_menus_app`
- The rail has view buttons, More, the workspace switcher, a New menu and the profile menu. *(Desktop)* — `shell/rail_and_menus_app`
- Right-clicking a rail item offers "Hide from navigation" (not Home) and "Customize navigation…". *(Desktop)* — `shell/rail_and_menus_app`
- Navigation lists the rail's views with a show checkbox and Move up and down; Home stays first "(always shown)". *(Desktop)* — `shell/rail_and_menus_app`
- A Move up or Move down that cannot move is still listed for a screen reader, as unavailable. *(Desktop)* — `shell/rail_and_menus_app`
- Admin is listed only for admins and owners. *(Desktop)* — `shell/rail_and_menus_app`
- Hidden views remain in the command palette (Ctrl+K); changes apply at once. *(Desktop)* — `shell/rail_and_menus_app`
- "Customize navigation…" opens Preferences at Navigation. *(Desktop)* — `shell/rail_and_menus_app`
- Right-click Hide: "Hidden from the rail. It is still in the command palette (Ctrl+K)."; Home cannot be hidden. *(Desktop)* — `shell/rail_and_menus_app`
- DMs, Activity, Files, Later and Admin load their contents when entered. *(Desktop)* — not asserted: Each view's own suite enters it and asserts what it loaded (direct, notifications, files, keep, admin).
- The rail shows your chosen views; what does not fit folds into "More". *(Desktop)* — not asserted: The harness window is tall enough for every view; "More" needs a shorter window than its fixed 820.
- New (+) and You sit at the bottom; You shows presence, your status emoji and "z" during quiet hours. *(Desktop)* — `shell/rail_and_menus_app`
- Rail views: Home, DMs, Activity, Files, Later, Admin; Drafts is on the Home shelf. *(Desktop)* — `shell/rail_and_menus_app`

### Channel colours

- Each channel can have one of 8 personal colours, synced and private, up to 64 channels. *(All clients)* — `shell/rail_and_menus_app`
- Channel colours sync across devices. *(Desktop)* — `shell/rail_and_menus_app`
- A channel's colour dot sits before its name. *(Desktop)* — `shell/rail_and_menus_app`
- Colours: Blue, Indigo, Violet, Pink, Teal, Cyan, Slate, Brown or None, saved to your account. *(Desktop)* — `shell/rail_and_menus_app`
- At the limit: "You have coloured as many channels as you can. Take the colour off one first." *(Desktop)* — not asserted: The cap of 64 is oca_chan_color_set's, the `client_core` suite (OCA_CHAN_COLOR_FULL); a flow would need 65 channels.
- Channel colours are tuned per palette to stay legible. *(Desktop)* — not asserted: the `theme` suite grades the colours against each palette.
- Channel colours show as the nearest terminal colour. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Colours are refused while settings load or at the limit. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Screen readers

- Each message reads as "<sender>, <time>: <text>" by default. *(All clients)* — `shell/window_app`
- Five switches choose sender, time, reactions, reply count and text first. *(All clients)* — `shell/prefs_app`
- A missing sender reads "someone"; a deleted message "message deleted". *(All clients)* — not asserted: The reading is oca's message name, built for every message the flows read (msg_name); those two cases are the messages suite's deleted placeholder.
- Reactions read ", reactions: <emoji> <count>"; replies ", 1 reply" or ", <n> replies". *(All clients)* — `shell/window_app`
- Conversations, messages, the composer, buttons, tabs and rows are exposed to assistive technology, with names, stable ids and an invoke action. *(All clients)* — not asserted: That tree is what every flow reads and invokes by id; on the bus it needs AT-SPI (above).
- Announcements are polite or assertive. *(All clients)* — `shell/window_app`
- New messages are announced "<who> in <conversation>: <preview>", unless your own or muted, when "Announce new messages" is on. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- In a call, screen readers hear "This call is being recorded.", "<name> joined", "<name> left", "started recording", "Recording stopped", "The call is full". *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- Screen-reader options: Say the sender (on), Say the time (on), Say reactions (off), Say replies (off), Sender first or Text first. *(Desktop)* — `shell/prefs_app`
- "Announce new messages" (on) reads others' messages as they arrive, unless the conversation is muted. *(Desktop)* — `shell/prefs_app`
- The recording and sharing bars are their own accessible windows. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- On Windows, UI Automation exposes Conversations, Messages and the composer, with ids openchime, conversations and transcript. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- A message keeps its identity after scrolling. *(Desktop)* — not asserted: Messages are named message.<id> whatever their place, which every flow relies on after scrolling (channels, messages).
- The composer can be read back with its caret and selection, but not typed into by automation. *(Desktop)* — not asserted: The composer's text is read back by every flow (box_is, CHECK_BOX); typing comes only through keys, never through the tree.
- The transcript reads as one document, so "read all" works and text can be found. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- Every pressable item can be invoked; hit-testing returns the item at a point. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- Focus is reported on the composer and named items. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- On Windows, announcements replace rather than queue. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- Without UI Automation, OpenChime starts without accessibility. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- On Linux, the tree is published over AT-SPI, so screen readers find it. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- On Linux, states, ids, events and announcements are reported to AT-SPI. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- Losing the accessibility bus ends accessibility, not the app. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- Buttons are announced by label; "Remove all" as "Remove all workspaces". *(Desktop)* — not asserted: The tree's names: modal.button.remove all workspaces is pressed by that name in workspaces/saved_workspaces.
- On Windows, the system caret follows the drawn caret so magnifiers track it. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- With a dialog or menu open, only it is offered. *(Desktop)* — not asserted: Asserted wherever a dialog is open: the rail and sidebar leave the tree (shell/dialogs_app, signin).
- Menus read as buttons; the status row is "Update your status". *(Desktop)* — not asserted: Asserted in shell/rail_and_menus_app (the profile menu's rows, "Update your status").
- Conversations read "<name>, N for you" or "<name>, unread". *(Desktop)* — `shell/window_app`
- Messages read who, when, what, reactions and replies, in the chosen order. *(Desktop)* — `shell/window_app`
- Tables read "Table, R rows by C columns", each cell after its header. *(Desktop)* — `shell/window_app`
- The composer reads its cue or "Message", its text and caret. *(Desktop)* — not asserted: Every flow reads the composer's cue ("Message #general") and text.
- The admin button reads "N alerts not acknowledged". *(Desktop)* — not asserted: The admin suite's alerts.
- Every control is named: admin tabs, alerts, emoji, spoilers, toasts, header, filters, calls, recorder, tables, upload chips, composer buttons, pickers, activity tabs, reactions and polls. *(Desktop)* — not asserted: Each suite presses these by their ids and reads their names; the ones this branch found unnamed were published in their own commits.
- Summaries, drafts, threads, files, people, dialogs, status, calendars, the table editor, Preferences and the profile form are all named for screen readers. *(Desktop)* — not asserted: As above; the summary pane's text was missing and was published (summaries suite).
- Every toast and banner is spoken, failures assertively. *(Desktop)* — `shell/window_app`
- In the browser, a hidden ARIA layer mirrors each item where it is drawn, keyboard-focusable; Enter or Space invokes it. *(Web)* — not tested: the browser client is not in the nightly yet
- Announcements go through a live region. *(Web)* — not tested: the browser client is not in the nightly yet

### Toasts

- Toasts can be clicked even over a dialog. *(Desktop)* — not asserted: Needs a click at the toast while a dialog is open; toasts' actions are pressed by id (summaries/notify_app's View).
- Toasts stay above call controls. *(Desktop)* — not asserted: Placement over the call view is the baseline frames' of the calls suite.
- Notices: Bottom centre (default), Bottom right or Top right. *(Desktop)* — `shell/dialogs_app`
- Toasts confirm, report failures, show progress, or offer Undo; screen readers hear them, failures assertively. *(Desktop)* — `shell/dialogs_app`
- Errors while signed in show as failure toasts every time. *(Desktop)* — not asserted: Asserted wherever a failure is said (shell/sections_app "Starred is full (32).", summaries/notify_app).
- A text file or snippet's menu offers "Summarize <name>" where summaries are on; its summary opens in the pane, titled with the file's name. *(Desktop)* — `summaries/file_app`
- A text file of up to 1 MB can be summarized, from its text, the same way a conversation is; asked again, the stored summary answers. *(All clients)* — `summaries/file_app`
- "Add to my daily recap" on a channel's menu puts it in the person's daily recap, which Preferences → Notifications → Per-conversation levels lists with its days and time; Edit sets them. *(Desktop)* — `summaries/daily_recap_app`
- At the person's time on a chosen day, the daemon posts one "Daily recap" into their notes-to-self conversation, each chosen channel with something new by name and its summary. *(All clients)* — `summaries/daily_recap_app`
- Toasts have an icon, an optional action like Undo or Retry, and ×. *(Desktop)* — `shell/dialogs_app`
- Toasts stay clear of the composer and banners; with a dialog open they go bottom centre. *(Desktop)* — not asserted: Placement is the baseline frames' (shell/toast, confirmation).
- Hovering holds a toast; clicking it does nothing. *(Desktop)* — `shell/dialogs_app`
- Confirmations leave by themselves after 4 to 10 seconds by length; Undo lasts 10 seconds; failures stay until dismissed. *(Desktop)* — `shell/dialogs_app`
- At most 3 toasts; a repeat restarts rather than stacks. *(Desktop)* — `shell/dialogs_app`
- Pointing at or focusing a toast stops its clock. *(Desktop)* — `shell/dialogs_app`

### Dialogs

- A dialog owns the window: ✕, its buttons, or a click outside it cancels. *(Desktop)* — `shell/dialogs_app`
- Dropdowns open at the current value; a row picks it and anything else closes the list. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Fields can have side buttons, such as test, upload or remove, and choice chips. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Escape cancels a dialog; Enter commits it. *(Desktop)* — `shell/dialogs_app`
- A dialog opened from another returns to it when closed. *(Desktop)* — not asserted: Edit profile opened from her own card returns to the card when saved (people suite: the card still showing after Save).
- Closing overlays closes every sheet and pane. *(Desktop)* — not asserted: Asserted wherever a flow closes overlays with Esc (shell/keyboard_app, dialogs_app).
- Confirmations are cards with Cancel and a red button named for the action. *(Desktop)* — `shell/dialogs_app`
- Esc, clicking outside or ✕ cancels; Enter runs the main button. *(Desktop)* — not asserted: Esc cancelling and Enter running are asserted in shell/dialogs_app and summaries/range_app; outside and ✕ need a pointer.
- Esc closes an open list or picker before the dialog. *(Desktop)* — not asserted: Asserted in the people suite (the timezone list closed by Esc with Edit profile still open).
- A dialog opened from another sheet returns to it when closed. *(Desktop)* — not asserted: As above (people suite).
- Confirmations and pickers keep the current view; others switch to Home. *(Desktop)* — not asserted: Asserted in passing: the confirmation in shell/dialogs_app leaves the manager under it.
- Opening a dialog closes the palette, emoji picker and menus. *(Desktop)* — `shell/dialogs_app`
- Dialogs share one card: dimmed backdrop, title, subtitle, ✕ and buttons; the subtitle drops when short. *(Desktop)* — `shell/dialogs_app`
- The main button is rightmost, danger buttons far left. *(Desktop)* — `shell/dialogs_app`
- Unavailable buttons are grey, still named for screen readers, and ignore clicks. *(Desktop)* — `shell/dialogs_app`
- Overlays are centred, with a title; the active panel is bright. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Audit, storage, blocks and help close on any key. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Confirmations read "y confirm · n / Esc cancel". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Side pane

- Every side pane has one ✕ that closes it. *(Desktop)* — `shell/window_app`
- The right pane's Back returns to the member list; Close hides it. *(Desktop)* — `shell/window_app`
- The side pane shows members, a profile, reactions, votes or a summary, with back and ×. *(Desktop)* — `shell/window_app`

### Command palette

- Clicking a palette row runs it; clicking outside closes it. *(Desktop)* — `shell/keyboard_app`
- The palette opens over a dimmed window; Esc closes, Enter runs, Up and Down move. *(Desktop)* — `shell/keyboard_app`
- The palette runs every action: create, search, upload, Preferences, notifications, shortcuts, profile, views, pausing, presence, invites, admin tools, summaries, polls, snippets, to-do lists, unreads only, reconnect, add a workspace and sign out. *(Desktop)* — not asserted: The palette's rows are asserted in shell/keyboard_app (its actions, its Go to rows, running one); each action is its own feature's.
- Every conversation is listed as "Go to". *(Desktop)* — `shell/keyboard_app`
- Letters match in order: "cp" finds Change password. *(Desktop)* — `shell/keyboard_app`
- Pasting an openchime:// link and pressing Enter follows it. *(Desktop)* — not asserted: Links are followed through open_url in the signin suite.
- Up to 10 results, or "No matching action or conversation." *(Desktop)* — `shell/keyboard_app`
- Ctrl+K or : opens a launcher with fuzzy search and key hints. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The launcher covers channels, search, your settings, admin tools, switching workspace, help and sign out, hiding what does not apply. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The launcher searches label and description as you type. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Menus

- A menu row runs its command; a submenu opens its flyout; clicking elsewhere closes it. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Hovering a submenu row opens its flyout. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Right-click opens context menus. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Arrows move through menus, skipping headings and wrapping. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- The row a menu opened on stays highlighted. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Dangerous items are red; submenus show ›. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Menus take Up, Down, Home, End, Right and Left for flyouts, and Enter or Space. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- The browser's menu is replaced by OpenChime's. *(Web)* — not tested: the browser client is not in the nightly yet

### Navigation

- Each conversation or thread you visit is recorded, up to 100; going somewhere new drops the forward list. *(All clients)* — `shell/window_app`
- A place remembers its scroll position, surviving resizing and new messages. *(All clients)* — not asserted: Restoring a place's scroll needs a transcript long enough to scroll and a resize the harness does not do; restored places are asserted in shell/window_app.
- A jump within a conversation is its own place. *(All clients)* — not asserted: Jumps are the messages suite's (jump to a date).
- Back and forward restore the view, conversation, thread and scroll, skipping conversations you left. *(All clients)* — `shell/window_app`
- Switching workspace starts a new history. *(All clients)* — not asserted: Needs two signed-in workspaces in one app with history in each; workspaces/switching_workspaces switches them.
- The header has back and forward buttons. *(Desktop)* — `shell/window_app`
- History, beside Back and Forward, and Ctrl+Shift+Y list the 15 places you were most recently, each once, with how long ago; choosing one goes there. *(Desktop)* — `shell/window_app`
- Mouse side buttons go back and forward. *(Desktop)* — not asserted: Needs the pointer's side buttons, which the harness does not send.
- Back and forward dim when there is nowhere to go. *(Desktop)* — `shell/window_app`
- Next and previous conversation step through the sidebar, wrapping and honouring the filter. *(Desktop)* — `shell/keyboard_app`
- Browser Back and Forward move through the app's history on the web. *(Web)* — not tested: the browser client is not in the nightly yet
- In the browser, each place is a browser history entry, and its Back and Forward restore it. *(Web)* — not tested: the browser client is not in the nightly yet
- Browser Back and Forward move through OpenChime's history. *(Web)* — not tested: the browser client is not in the nightly yet
- Esc returns to the composer; Tab cycles Channels, Messages, Members. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Layout

- The Home shelf opens Threads, Drafts and Sent and other views. *(Desktop)* — not asserted: The shelf's views are entered by id in the threads and keep suites.
- The window has a top bar, rail, sidebar, header, tabs, banners, transcript, composer and members pane. *(Desktop)* — not asserted: The baseline frames' (every suite's).
- Views: Files, Later, New message, People, Calls home, call page with its Chat column, Threads, Drafts and Sent, Admin. *(Desktop)* — not asserted: Each is its own suite's.
- The middle column shows a thread, search, pins, files, About, webhooks, storage or audit when open. *(Desktop)* — not asserted: Each is its own suite's.
- Views share a header bar with title and subtitle. *(Desktop)* — not asserted: The baseline frames'.
- Panes have a title and ✕. *(Desktop)* — not asserted: The baseline frames'; closing by ✕ is asserted in shell/window_app (the members pane).
- Three columns: navigation, the conversation and people; settings open as dialogs. *(Desktop)* — not asserted: The baseline frames'.
- The sidebar is resized by dragging its edge, 180 to 480 points; double-click puts it back; the width is kept. *(Desktop)* — `shell/window_app`
- A channel is selected when the list arrives, and replaced if it vanishes. *(Desktop)* — not asserted: Every flow starts on the channel selected when the list arrives; a vanishing channel is the channels suite's.
- The terminal client shows a header, Channels, Messages and Members panels, a status line, a composer and key hints. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Emoji and wide characters keep their width. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The members panel is hidden, always shown, or automatic at 74 columns. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Under 24×8: "terminal too small". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The terminal's locale is used so emoji render. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The focused panel's border is in the accent. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Tooltips

- Buttons show tooltips after a pause. *(Desktop)* — not asserted: Tooltips appear after a pause under a resting pointer; the flows press controls by id and never rest the pointer, so none is raised.
- Tooltips include "Add people", "Add a group", "Back (Alt+Left)", "Forward (Alt+Right)". *(Desktop)* — not asserted: Tooltips appear after a pause under a resting pointer; the flows press controls by id and never rest the pointer, so none is raised.
- Hovering a time shows its full date; a replier's face shows their name. *(Desktop)* — not asserted: Tooltips appear after a pause under a resting pointer; the flows press controls by id and never rest the pointer, so none is raised.
- Tooltips show the name and its shortcut, kept on screen. *(Desktop)* — not asserted: Tooltips appear after a pause under a resting pointer; the flows press controls by id and never rest the pointer, so none is raised.

### Window

- The window shows even if its saved place never arrives. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- The window's place and size are saved shortly after moving. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- After sign-in the window returns to its saved place, size and maximized state, if a monitor still shows it. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- The window opens at 1120×820, at least 640 wide, with a dark title bar in the dark theme. *(Desktop)* — `shell/window_app`
- Window position, size and maximised state are remembered per account and workspace. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- Placement is not remembered while minimised or off-screen; maximised keeps the normal size. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- Bringing OpenChime forward restores and raises the window. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- Opening from the tray or a link restores and raises the window. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.

### Taskbar badge

- The taskbar badge clears when the last workspace signs out. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- The taskbar badge shows unread across workspaces, "9+" past nine, or a dot when nothing is about you. *(Desktop)* — `shell/window_app`
- The taskbar badge shows a count or dot; upload progress shows on the taskbar button. *(Desktop)* — `shell/window_app`
- The badge comes back after Explorer restarts. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- The badge shows 1–9, "9+" or a dot, announced "N for you" or "Unread messages". *(Desktop)* — `shell/window_app`
- The unread count shows on the taskbar button. *(Desktop)* — `shell/window_app`
- The tab title shows "(N) OpenChime" or "• OpenChime". *(Web)* — not tested: the browser client is not in the nightly yet

### Scrolling

- The wheel scrolls whatever is under the pointer; a dialog owns the wheel. *(Desktop)* — not asserted: Scrolling by wheel and scrollbar is driven in the channels and messages suites (ui_wheel); dragging the scrollbar needs a pointer held over it.
- The transcript's scrollbar can be dragged. *(Desktop)* — not asserted: Scrolling by wheel and scrollbar is driven in the channels and messages suites (ui_wheel); dragging the scrollbar needs a pointer held over it.
- The transcript has its own draggable scrollbar. *(Desktop)* — not asserted: Scrolling by wheel and scrollbar is driven in the channels and messages suites (ui_wheel); dragging the scrollbar needs a pointer held over it.
- ↑↓ scroll a row, PgUp and PgDn half a screen. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Text selection

- Double-click selects a word; triple-click the whole message or composer. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.
- Dragging selects text across messages; Ctrl+C copies it. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.
- Double-clicking just past a word takes the word. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.
- Selection across messages takes a table whole or not at all. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.
- Dragging selects across messages; double-click takes a word, triple-click the message; a click clears it. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.
- Copying a selection keeps covered spoilers covered. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.

### Mouse

- The pointer is an I-beam over text fields and a hand over links and #channels. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Rows, buttons, menus and cells highlight on hover. *(Desktop)* — not asserted: Menus are driven by invoke throughout (their rows by id); hover, arrow keys and the pointer's shape need a pointer and keyboard focus over a menu, which the flows give by id instead.
- Mouse input follows the preference, changing live. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The wheel scrolls; clicks open channels, fold sections, DM members and open Summarize. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Keyboard shortcuts

- Escape steps back: right pane to member list, submenu then menu, More flyout, selection. *(Desktop)* — not asserted: The right pane's step is asserted in shell/window_app (and fixed on this branch); menus close by Esc throughout.
- Admin, Emoji and the audit log work from the keyboard. *(Desktop)* — not asserted: Each is its own suite's (admin, reactions).
- Shortcuts work wherever focus is. *(Desktop)* — `shell/keyboard_app`
- Tab and Shift+Tab move between fields, selecting their text on the sign-in screen. *(Desktop)* — not asserted: The signin suite types into the card's fields in turn.
- "Keyboard shortcuts" has Close. *(Desktop)* — `shell/keyboard_app`
- Shortcuts work whatever has focus; Ctrl+/ shows them all. *(Desktop)* — `shell/keyboard_app`
- The sheet shows send and new-line keys as Enter is set. *(Desktop)* — `shell/keyboard_app`
- Alt+Up and Down move between conversations; with Shift, unread ones. *(Desktop)* — `shell/keyboard_app`
- Alt+Left and Right go back and forward. *(Desktop)* — `shell/keyboard_app`
- Ctrl+K palette, Ctrl+F search, Ctrl+/ shortcuts, Ctrl+, Preferences. *(Desktop)* — `shell/keyboard_app`
- Ctrl+Shift+U reads this conversation aloud. *(Desktop)* — not asserted: Talking mode is asserted by its button in read_aloud/talking_mode_app; the shortcut is the same command (ACC_LISTEN).
- Hold Ctrl+Shift+Space to talk into the box, or to talk while muted in a call. *(Desktop)* — not asserted: A held key: the harness sends a press and its release together; push to talk is asserted by its button in voice_input/dictation_app.
- Ctrl+Shift+M mutes; Ctrl+Shift+S shares or stops sharing. *(Desktop)* — not asserted: In a call: mute and share are asserted by their buttons in the calls suite; the shortcuts are the same commands (OCG_CC_MUTE, the share toggle).
- Ctrl+Shift+T starts free talk. *(Desktop)* — not asserted: Free talk is asserted by its button in voice_input/dictation_app; the shortcut is the same command.
- Shift+Esc marks everything read. *(Desktop)* — `shell/keyboard_app`
- Ctrl+Shift+Z runs the newest notice's action, such as Undo. *(Desktop)* — not asserted: Undo is asserted by its toast in shell/dialogs_app; the shortcut runs the same action.
- Ctrl+Shift+P previews; Ctrl+Shift+J jumps to a date. *(Desktop)* — `shell/keyboard_app`
- Ctrl+Shift+L starts a new call. *(Desktop)* — not asserted: New call is asserted in the calls suite; the shortcut opens the same card.
- Ctrl+Shift+\ reacts to the newest message. *(Desktop)* — `shell/keyboard_app`
- Ctrl+1 to Ctrl+9 switch workspace; Ctrl+Q quits. *(Desktop)* — not asserted: Switching is the workspaces suite's; quitting ends the harness's client, which the driver stops itself.
- F6 moves between the composer and the filter box. *(Desktop)* — `shell/keyboard_app`
- Composer keys: Ctrl+B, Ctrl+I, Ctrl+Shift+X, Ctrl+Shift+C, Ctrl+Shift+7, 8 and 9; Up in an empty box edits your last message. *(Desktop)* — `shell/keyboard_app`
- Esc closes the topmost thing first, down to the newest notice. *(Desktop)* — `shell/keyboard_app`
- With a dialog open only Esc and Enter act. *(Desktop)* — `shell/keyboard_app`
- Key hints follow context; Channels: s sort, f filter, n new. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Ctrl+Q or Ctrl+C quits anywhere; Esc closes the open view. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Ctrl+K launcher, Ctrl+F search, Ctrl+R reconnect, Ctrl+W switch workspace. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- On an empty composer, ? opens help and : the launcher. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- On Windows, Ctrl+C and Ctrl+Q arrive as keys, and mouse clicks reach the app. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Accessibility

- Screen readers and UI Automation can invoke every control the mouse can. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- Returning to the window rereads reduced motion and high contrast and refocuses the composer. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- What is drawn is published to screen readers every frame. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.
- The system caret follows the composer's, for screen readers, magnifiers and input methods. *(Desktop)* — not asserted: Needs a live accessibility bus (AT-SPI), which a headless run does not have (ocg_a11y_available is false); what the bus would be given is the tree the harness reads, asserted throughout.

### Tray

- "Hide to tray" keeps the app running when the window closes; the first time it says to quit with Ctrl+Q; without a tray it quits. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- The tray icon shows the window on left click, opens a notification's conversation on balloon click, and opens its menu on right click. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- "Minimise to tray" hides the window on minimise. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- Close button: Quit (default) or Hide to tray. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- Minimise to tray: Off (default) or On. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- Quit closes OpenChime. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- The tray icon responds to click, right-click and its balloons. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- On Linux the tray menu has "Open OpenChime" and "More…". *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.
- The tray menu: Open OpenChime, Notifications, Quit OpenChime. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.

### Single instance

- A second launch, toast click or link is handed to the running app, which shows itself. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).
- A second launch hands its link to the running OpenChime. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).

### Display scaling

- Moving to a monitor with a different scale redraws at its DPI. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- Zoom is not remembered. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- Everything scales for DPI and text zoom. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).
- Text stays sharp at fractional scales. *(Desktop)* — not asserted: The harness window is headless, held at 1120x820 at 96 DPI and never moved, minimised, raised or re-scaled by a compositor, so placement and DPI changes do not happen; what DPI and text size do to the frame is asserted through the harness's settings (shell/appearance_app).

### Themes

- With theme System, the app follows the desktop's light, dark and high-contrast settings live. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.
- Theme: Dark, Light or System (default), "System follows the Windows theme."; the window caption matches. *(Desktop)* — `shell/prefs_app`
- System reduce-motion, contrast and light or dark are read at start and when the window regains focus. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.
- On Linux, reduce motion, contrast and light or dark follow the desktop. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.
- The title bar follows dark or light. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.
- Popups have rounded corners on Windows 11. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- On Windows, motion, contrast and light or dark follow the system settings. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.
- Follow system is the default; dark when the system cannot say. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.
- Light keeps the rail darkest and uses a darker accent. *(Desktop)* — `shell/appearance_app`
- The page follows OpenChime's theme; System means dark in the browser. *(Web)* — not tested: the browser client is not in the nightly yet
- 256-colour dark theme with a purple accent, or 8 colours. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Command line

- openchime --version prints the build and protocol version. *(Desktop)* — `shell/window_app`
- Shipped builds refuse --harness options. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).
- An openchime:// link, or --open <url>, goes to the running app, or opens after sign-in. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).
- openchime --signin <ws>, with an optional --invite, starts a browser sign-in; a saved session reconnects instead. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).
- openchime <workspace> reconnects silently with a saved session, or opens sign-in prefilled. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).

### Desktop integration

- The tray icon, notifications and openchime:// links are registered at every start. *(Desktop)* — not asserted: The harness app registers no tray, toast or link handler (in harness mode: nothing of a person's installation is touched), so there is no tray to click; the tray's Linux side is libs/ocplat's.

### Quitting

- Ctrl+Q saves the draft and window, then asks about unsent messages. *(Desktop)* — not asserted: Quitting ends the harness's client, which the driver owns and stops itself; the draft's keeping is the keep suite's.

### Density

- Message density changes the spacing between messages, never text size. *(Desktop)* — `shell/appearance_app`
- Message density: Compact or Cozy (default). *(Desktop)* — `shell/prefs_app`

### Empty states

- Empty states show a faint icon, a headline, an explanation and a button. *(Desktop)* — not asserted: The baseline frames of each view's empty state (files, keep, notifications).
- Placeholders include "Find a conversation", "Search messages", "Run an action or jump to a conversation", "What is the call about? (optional)" and "Add people, a group or a channel". *(Desktop)* — not asserted: The tree carries them as names (sidebar.find, topbar.search); the others are their suites'.
- Placeholders are italic so they are not mistaken for content. *(Desktop)* — not asserted: The baseline frames'.

### Top bar

- The top bar holds back, forward, one search field and Help. *(Desktop)* — `shell/about_app`
- The header shows workspace, you, presence and connection, with "(public demo, erased nightly)". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The pane title names what is shown. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Help

- Help offers Keyboard shortcuts, What's new and About OpenChime. *(Desktop)* — `shell/about_app`
- Help offers Help articles and Show the tour; the palette offers them too. *(Desktop)* — `shell/help_app`
- Help articles: a search over the twelve articles' titles and texts, and the ones that match; one opens in a card with "All articles" and Close. *(Desktop)* — `shell/help_app`
- A first-run tour points at the sidebar, the message box and search, with Next and Skip; finished or skipped, it is not shown again. *(Desktop)* — `shell/help_app`
- ? shows a two-column key reference. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### High contrast

- High contrast: Off, On or Follow system (default). *(Desktop)* — `shell/prefs_app`
- The system high-contrast setting is followed when it changes. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.
- High contrast uses fixed palettes: text 7:1, controls 4.5:1. *(Desktop)* — `shell/prefs_app`
- Faint text is strengthened wherever it falls under 3:1. *(Desktop)* — not asserted: The system's appearance settings (light or dark, contrast, reduce motion) are the desktop's, which a headless run does not report; the harness holds them for its frames (shell/appearance_app), and the `theme` suite grades the palettes.

### Colour schemes

- Colour schemes are swatches, the current one ringed, colouring "the sidebar and the accent"; default Midnight. *(Desktop)* — `shell/prefs_app`
- Schemes do not apply under high contrast, and are kept for after. *(Desktop)* — `shell/prefs_app`
- Schemes: Midnight, Indigo, Teal, Plum, each per mode; swatches show the current mode's pair. *(Desktop)* — `shell/prefs_app`

### Fonts

- Font: one chip per bundled typeface: "The whole interface. Code keeps its own." *(Desktop)* — `shell/prefs_app`
- The interface font is picked from a fixed list; a missing font is detected. *(Desktop)* — not asserted: the `typeface` suite (resolution against what the system has, the fallback, the line box).
- Fonts: Default (Segoe UI), Verdana, Calibri, Sitka; a missing one falls back to Default. *(Desktop)* — `shell/prefs_app`
- Text is never clipped, whichever font. *(Desktop)* — `shell/appearance_app`
- Text uses the system's installed fonts; nothing is bundled. *(Desktop)* — not asserted: the `typeface` suite (resolution against what the system has, the fallback, the line box).
- On Linux, a missing family falls back to the system font, and missing characters to another font. *(Desktop)* — not asserted: the `typeface` suite (resolution against what the system has, the fallback, the line box).
- On Linux, bold and italic are synthesized where a font lacks them. *(Desktop)* — not asserted: the `typeface` suite (resolution against what the system has, the fallback, the line box).
- In the browser, text uses the system font stack down to sans-serif, with colour emoji fonts. *(Web)* — not tested: the browser client is not in the nightly yet

### Text size

- Text size: Small, Default, Large, Larger: "Follows your account, not this machine." *(All clients)* — `shell/prefs_app`
- Text size scales the type: Small 0.90, Default 1.00, Large 1.12, Larger 1.25. *(Desktop)* — `shell/appearance_app`
- Text size scales the sidebars too, never past half the window. *(Desktop)* — `shell/appearance_app`

### Reduced motion

- Reduce motion: Off, On or Follow system (default): a steady caret and no fades or moving bars. *(Desktop)* — `shell/appearance_app`
- A preference changed just before its page is loaded again or closed is not lost: the next page stores it. *(Web)* — `web/unsent_preference`
- The caret blinks every 530 ms, or stays steady with reduced motion. *(Desktop)* — `shell/appearance_app`
- With reduced motion, jump highlights hold, progress bars jump, and waiting bars hold steady. *(Desktop)* — not asserted: the `motion` suite (the jump highlight, the file tray's bar and pulse and the caret, held when reduced); the caret is asserted on screen in shell/appearance_app.
- In the browser, motion and contrast follow prefers-reduced-motion and prefers-contrast. *(Web)* — not tested: the browser client is not in the nightly yet

### Time format

- Time format: 12-hour or 24-hour (default). *(All clients)* — `shell/prefs_app`
- Times read now, N min, Nh, Yesterday, then a date; days Today, Yesterday, "Friday, July 25". *(Desktop)* — not asserted: The harness's clock is held, so messages read "now" and "Today"; the other spans are oca's formatting, the `client_core` suite.
- Times show in 24-hour or AM/PM, or "--:--". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Start at login

- "Start with Windows" applies at once, not on Save. *(Desktop)* — not asserted: Start at login writes the platform's autostart; the harness app records it as "autostart" but a flow would change nothing it can see beyond that record. Windows wording only on Windows (fixed on this branch).
- On Linux, start at login uses an autostart entry and respects the desktop turning it off. *(Desktop)* — not asserted: The autostart entry is the platform layer's file, which the harness replaces with its record.
- On Windows, start at login uses the per-user Run key. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.

### New menu

- The New menu offers channel, direct message, group message, poll, snippet, to-do list, upload, search, Jump to (Ctrl+K), Browse channels, sidebar section and custom emoji, where allowed. *(Desktop)* — `shell/rail_and_menus_app`

### Profile menu

- The profile menu has status, out of office, away or active, Pause notifications, Profile, Preferences (Ctrl+,), AI clients and Sign out. *(Desktop)* — `shell/rail_and_menus_app`
- The profile menu shows your presence and "notifications paused", and your status or "Update your status". *(Desktop)* — `shell/rail_and_menus_app`

### Sidebar sections

- Sections, sorts, filters, collapse and up to 32 stars follow your account. *(All clients)* — `shell/sidebar_app`
- New sidebar section, only you see it, at most 8: "You already have 8 sections." *(Desktop)* — `shell/sections_app`
- A section can collapse, sort, filter, rename and be removed, returning its conversations. *(Desktop)* — `shell/sections_app`
- Starred, Channels, Direct messages and custom sections collapse, with a ⋯ menu. *(Desktop)* — `shell/sections_app`
- A menu longer than the window scrolls, by the wheel or the arrow keys, and every row of it can be reached. *(Desktop)* — `shell/sections_app`
- An empty section says "No matches", "All caught up" or "Empty". *(Desktop)* — `shell/sidebar_app`
- Sections sort A–Z, Recent activity or Unread first, and filter All, Unread only, Joined only or Online only. *(Desktop)* — `shell/sections_app`
- A workspace can pin up to 12 public channels to the top of everyone's sidebar. *(Desktop)* — `shell/pinned_app`
- Sections can hide muted conversations, put private channels apart, and list mentions first. *(Desktop)* — `shell/sidebar_options_app`
- Ctrl-click and Shift-click select several conversations; their menu moves, stars, mutes, marks read or leaves them all. *(Desktop)* — `shell/multi_select_app`
- Custom sections can be renamed or removed. *(Desktop)* — `shell/sections_app`
- A full section says "That section is full (32)." *(Desktop)* — `shell/sections_app`
- Starring is capped: "Starred is full (32)." *(Desktop)* — `shell/sections_app`
- The stars and every section's conversations follow your account to your other devices, up to the limits, whatever the conversations' ids. *(All clients)* — `shell/sections_app`
- With no sections of your own, "Organise your sidebar?" offers Unread often, Announcements and Quiet, with their channels, from what is posted where; Create makes the ticked ones, and Not now puts it away for good. *(Desktop)* — `shell/suggested_sections_app`
- Channels already starred or in a section are left out, and a channel joined later is never moved into one. *(Desktop)* — `shell/suggested_sections_app`
- The terminal keeps its own sidebar arrangement. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Section headers show collapse, count, sort and filter. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Sidebar arrangement and colours apply once they arrive from the server. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- The workspace's folders (OPENCHIME_SIDEBAR_FOLDER_<n>) are in everyone's sidebar below their own sections, holding the channels they name in that order. *(Desktop)* — `shell/sidebar_folders_app`
- A folder collapses with a click and stays collapsed for that person; it has no menu and cannot be hidden. *(Desktop)* — `shell/sidebar_folders_app`
- The workspace's pinned channels and folders are in the terminal's sidebar too, each section under its own name, with its unread count. *(Terminal)* — the `tui_sidebar` suite

### Forms

- Fields are text, password, checkbox, chips, lists and multi-line; focus has an accent ring, errors a red border and hint. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- A checkbox's label is clickable; chips wrap. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Lists open over the fields, up to 8 rows, scrolling, current highlighted. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- A list can have a button beside it, busy while it works. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Multi-line fields are 5 to 16 lines; Enter breaks and Ctrl+Enter submits; in one-line fields Enter submits. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Long forms scroll, bringing the focused row into view. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Tab moves through every field; the first text field opens selected. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Space or Enter toggles a check or opens a list; arrows change the value. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Time fields list 48 half-hours, opening at the current time. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Prompts for new channel, search, display name, webhook label and AI client code. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Dates and calendars

- Calendars start on Sunday, ring today, fill the chosen day and band a range. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.
- Dates can be typed as 2026-05-03, "3 May" or "May 3 2026"; times as 14:30, tomorrow if passed. *(Desktop)* — not asserted: The form controls are the dialogs' own, exercised wherever a flow fills a form (people/edit profile, summaries/range_app, shell/dialogs_app); the drawing of each state is the baseline frames'.

### Platforms

- A feature a platform lacks is simply unavailable. *(Desktop)* — not asserted: Asserted where it applies: the privacy-settings button absent on Linux (video_messages/recorder_denied_app).
- A privacy-settings button appears only where the system has such a page. *(Desktop)* — not asserted: Asserted in video_messages/recorder_denied_app: none on Linux.
- On Linux, data lives in $XDG_DATA_HOME/openchime, private to you. *(Desktop)* — not asserted: Where data lives is the platform layer's; the harness gives each client a home of its own, so the person's directories are not touched.
- On Windows, data lives in %LOCALAPPDATA%\OpenChime. *(Desktop)* — not asserted: Windows only: the nightly runs the Linux desktop app.

### Links

- openchime:// links open OpenChime, registered per user without elevation. *(Desktop)* — not asserted: Starting the shipped app with these options opens a window on the screen, which the nightly never does; the harness's own launch takes them and links handed over are asserted in signin (open_url).
- Links open in the desktop browser. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Text fields

- Search boxes show a magnifier. *(Desktop)* — not asserted: The baseline frames'.
- Fields move by character, word (Ctrl), line and whole text, Shift extending. *(Desktop)* — not asserted: The field's caret is the composer's code, driven by keys throughout the composer suite.
- Backspace and Delete by character, Ctrl by word. *(Desktop)* — `shell/dialogs_app`
- Ctrl+A, C, X and V work in every field. *(Desktop)* — `shell/dialogs_app`
- Password fields show bullets and cannot be copied. *(Desktop)* — not asserted: The signin suite's password field; its baseline frames show the bullets.
- Pasting into one line stops at the first break. *(Desktop)* — `shell/dialogs_app`
- Text over a field's limit is refused; emoji are never split. *(Desktop)* — not asserted: The section name's cap of 31 is asserted in shell/dialogs_app; the field's own cap and clusters are sdltext's (above).
- Click places the caret; Shift+click extends; drag selects; double-click takes a word. *(Desktop)* — not asserted: Selection in the transcript needs a pointer dragged across rows; the harness drives the transcript by its items, and the selection code's rules are the `richtext` suite and the `table` suite.
- Clicking outside fields returns the keyboard to the window; with a dialog open only its fields respond. *(Desktop)* — not asserted: Needs a click on nothing; with a dialog open only its keys act is asserted in shell/keyboard_app.
- Fields show a faint placeholder and keep the caret in view. *(Desktop)* — `shell/dialogs_app`
- Copy also writes to the browser clipboard. *(Web)* — not tested: the browser client is not in the nightly yet
- Fields hold 512 bytes, with placeholders and masked passwords. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Channel menu

- The channel menu offers Starred, Mute or Unmute (with its end), Colour, Mark as read, Jump to date and Summarize. *(Desktop)* — `shell/rail_and_menus_app`
- Channels also offer Add or Remove someone, Add or Remove a group, Webhooks, Create webhook, and Leave channel. *(Desktop)* — `shell/rail_and_menus_app`
- The channel menu: join, open, summarize, jump to date, notification level, follow threads, webhooks, leave. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Privacy

- Directories are created private to you. *(All clients)* — not asserted: Where data lives is the platform layer's; the harness gives each client a home of its own, so the person's directories are not touched.
- OpenChime writes no files of its own and removes old ones. *(Desktop)* — not asserted: Where data lives is the platform layer's; the harness gives each client a home of its own, so the person's directories are not touched.
- The terminal client writes no cache and removes old ones. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Sizes

- Sizes show as B, KB, MB, GB, TB. *(Desktop)* — not asserted: Shown in the files suite's rows and baseline frames ("18 KB"); no flow steps through the units.

### Lists

- Typing filters any list; Esc clears then cancels. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Right-to-left

- In right-to-left paragraphs, left and right alignment mean leading and trailing. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Right-to-left and mixed text is laid out with the paragraph direction taken from its first strong character. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Right-to-left runs draw in visual order in the browser. *(Web)* — not tested: the browser client is not in the nightly yet

### Text rendering

- Invalid UTF-8 shows as �. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- The caret and selection move by whole characters: emoji sequences, combining marks and flags stay whole. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Lines break after spaces and hyphens and between CJK characters or emoji, never inside numbers or before closing punctuation. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- On Linux, colour emoji come from the system emoji font; VS15 forces text style. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Ligatures, kerning and complex scripts are shaped. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- A tab is four spaces; control characters take no room. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Words longer than a line are cut where they stop fitting. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Trimmed text ends in "…"; a lone character that does not fit is clipped. *(Desktop)* — not asserted: Text layout is sdltext's: the `sdltext_layout` suite and the `sdltext_unicode` suite (breaks, bidi, clusters, trimming) on every backend.
- Emoji are never cropped at the line box. *(Web)* — not tested: the browser client is not in the nightly yet

## Administration and moderation

### Invitations

- When enrolled, the server reports invitation emails to central. *(Server)* — not asserted: The invitation mail and central's queued invitations need an enrolled workspace with a central that relays mail; the `invite_mail` suite drives the report against a stand-in for central.
- An invitation with an email address is mailed, unless demo mode forbids mail. *(Server)* — not asserted: The invitation mail and central's queued invitations need an enrolled workspace with a central that relays mail; the `invite_mail` suite.
- Invitations requested by central are made, and central is told the outcome. *(Server)* — not asserted: the `central_invites` suite (central's queued invitations made, and the outcome reported).
- An invitation must be redeemed within 7 days. *(Server)* — `admin/invitations`
- An invitation bound to a verified email admits that identity with the invitation's role, and spends every open invitation for the address. *(Server)* — not asserted: Needs a provider (OIDC) sign-in workspace, which the harness daemon is not; the address-bound path is the `dbwriter` suite's (invitations spent by a verified address).
- When an address was invited twice, the newest invitation's role wins. *(Server)* — not asserted: Needs a provider (OIDC) sign-in workspace, which the harness daemon is not; the address-bound path is the `dbwriter` suite's (invitations spent by a verified address).
- An expired or used-up invitation cannot be redeemed. *(Server)* — `admin/invitations`
- An invitation token is shown once and stored only hashed. *(Server)* — `admin/invitations`
- Invitations from the hosted service are single-use member invitations for an email; others are refused with a reason. *(Server)* — not asserted: the `central_invites` suite.
- Invitations are audited with role and address. *(Server)* — `admin/invitations`
- Revoking deletes the invitation and is audited. *(Server)* — `admin/invitations`
- An enrolled workspace fetches invitations central has queued for it; central never calls in. *(Server)* — not asserted: the `central_invites` suite.
- Invite and webhook tokens are shown as lowercase hex. *(All clients)* — `admin/invitations`
- An admin can invite a person with a role, a number of uses and an optional email. *(All clients)* — `admin/invitations`
- An admin can list invitations and revoke one. *(All clients)* — `admin/invitations`
- A new invitation gives its token, role, expiry and uses. *(All clients)* — `admin/invitations`
- Inviting by email where nobody signs in by email is refused with "invite with a token instead". *(All clients)* — `admin/invitations`
- An invitation can have several uses, or unlimited when set to 0. *(All clients)* — `admin/invitations`
- Owners and admins invite; only an owner invites admins and owners. *(All clients)* — `admin/invitations`
- An invitation either names an email address, spent by that address's verified sign-in, or is a link. *(All clients)* — not asserted: The link is asserted in admin/invitations; the address-bound one needs a provider sign-in workspace: Needs a provider (OIDC) sign-in workspace, which the harness daemon is not; the address-bound path is the `dbwriter` suite's (invitations spent by a verified address).
- Links with several uses make members only. *(All clients)* — `admin/invitations`
- An email invitation is refused where no provider sign-in could redeem it. *(All clients)* — `admin/invitations`
- Open invitations list soonest-expiring first, with role, expiry, creator and uses. *(All clients)* — `admin/invitations`
- An email invitation needs a plausible address; pasted whitespace is trimmed. *(All clients)* — `admin/invitations`
- An invitation with several uses is a shareable link. *(All clients)* — `admin/invitations`
- A new invitation's token is shown once, with role, expiry and uses. *(All clients)* — `admin/invitations`
- The invitation text names the workspace, how to sign in, the link then the token, how many uses, the expiry in UTC, and the role. *(All clients)* — `admin/console_app`
- Open invitations list up to 64, without tokens. *(All clients)* — `admin/invitations`
- Errors say the workspace signs nobody in by email, or too many accounts came from this address. *(All clients)* — not asserted: The first is asserted in admin/invitations; the second is signin's (ten accounts from one source an hour).
- Revoke asks "Revoke invite?" and warns it cannot be undone. *(Desktop)* — `admin/console_app`
- Invites list soonest expiry first; a token shows once, and a lost one must be revoked and reissued. *(Desktop)* — not asserted: The order is asserted on the wire (admin/invitations), the token shown once and the Revoke in admin/console_app.
- Each invite reads "Invite as <role>" or "Invite link, N of M used", with its expiry, creator and Revoke. *(Desktop)* — `admin/console_app`
- Empty: "No invites outstanding. Workspace menu → Invite people." *(Desktop)* — `admin/console_app`
- Invite people as member or admin. *(Desktop)* — `admin/console_app`
- Invite people takes several addresses at once, up to 50, and shows one invitation for all. *(Desktop)* — `signin/invite_many_app`
- Password workspaces mint a link for One person, Up to 5, Up to 25, or Anyone with the link until it expires. *(Desktop)* — `admin/console_app`
- Provider workspaces invite an email address; leaving it empty makes a link where links exist. *(Desktop)* — not asserted: Needs a provider (OIDC) sign-in workspace, which the harness daemon is not; the address-bound path is the `dbwriter` suite's (invitations spent by a verified address).
- Admin invitations are single-use. *(Desktop)* — not asserted: Asserted on the wire: an admin link for three is refused (admin/invitations); the dialog offers no uses for an admin invitation.
- "An email address is needed to invite someone here." and "That does not look like an email address." *(Desktop)* — not asserted: Said by the invite dialog of a provider workspace, which the harness daemon is not.
- The new invitation shows once. *(Desktop)* — `admin/console_app`
- A one-time token shows in a selectable field, already copied, never shown again. *(Desktop)* — not asserted: Shown once and copied: admin/console_app (the baseline frame invite_shown_once and the clipboard).
- A new invitation copies the full text to send, with how to sign in, expiry and a web link. *(Desktop)* — `admin/console_app`
- Invitation links go straight to sign-up. *(Web)* — not tested: the browser client is not in the nightly yet
- An invitation shows a web link where pages open directly. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Pasted addresses are trimmed. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Password workspaces ask uses for a link (0 no limit); provider workspaces ask an address. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- After inviting, the roster shows the invitation. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Invite: blank for one use, a number for a shared link, or an email: "That is too many people for one link." *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Alerts

- A critical failure raises an alert; raising it again updates the same alert. *(Server)* — `admin/alerts`
- An acknowledged alert stays acknowledged until it stops and comes back. *(Server)* — not asserted: A flow stops the failure (admin/alerts: the CA answering again); bringing it back needs the certificate worker to try again after a success, which it does only at renewal, weeks on.
- A cleared alert is marked no longer current, with the time. *(Server)* — `server/tls_refused`
- At most 100 alerts are kept; the oldest cleared ones go first. *(Server)* — not asserted: Needs 101 distinct failures; the daemon raises them from a handful of keys (tls.obtain and the like).
- Owners and admins get an alerts summary when they sign in. *(All clients)* — `admin/alerts`
- Owners and admins can list critical-failure alerts. *(All clients)* — `admin/alerts`
- An alert can be acknowledged. *(All clients)* — `admin/alerts`
- Each alert shows when it was first and last seen, how often, whether it is current or acknowledged, and its message. *(All clients)* — `admin/alerts`
- Owners and admins see the count of open and current alerts as it changes. *(All clients)* — `admin/alerts`
- Others are refused with "alerts are for owners and admins". *(All clients)* — `admin/alerts`
- Every active owner and admin is told when alert counts change. *(All clients)* — `admin/alerts`
- Alerts are listed newest first; access is judged on the role held now. *(All clients)* — `admin/alerts`
- An admin can acknowledge one alert or all; acknowledging is audited. *(All clients)* — `admin/alerts`
- Owners and admins see alert counts as soon as they sign in; nobody else does. *(All clients)* — `admin/alerts`
- Up to 100 alerts are listed; one or all can be acknowledged. *(All clients)* — `admin/alerts`
- Clicking an alert acknowledges it. *(Desktop)* — not asserted: An alert on screen needs the certificate worker failing under the app; acknowledging is asserted on the wire (admin/alerts) and the console's buttons are admin.alert.<id>.ack.
- Admin, Alerts refreshes when counts change. *(Desktop)* — not asserted: As above: the counts' push is asserted on the wire (admin/alerts).

### Blocks

- Owners and admins can see who has blocked whom; others are refused. *(All clients)* — `admin/blocks_audit_usage_storage`
- Owners and admins see every block, newest first, with blocker, blocked and since when. *(All clients)* — `admin/blocks_audit_usage_storage`
- The blocks list holds up to 500. *(All clients)* — not asserted: A cap of the daemon's (dbwriter), not reached with four people.
- Owners and admins see who blocks whom: "A blocks B — since <date>", or "Nobody has blocked anyone." *(Desktop)* — `admin/console_app`
- "A blocks B since <date>". *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Roles

- Only an active human owner or admin can perform admin actions. *(Server)* — `admin/roles_and_removal`
- Role changes, and denied attempts, are audited. *(Server)* — `admin/roles_and_removal`
- An admin can set a person's role. *(All clients)* — `admin/roles_and_removal`
- A role change takes effect on the person's devices at once. *(All clients)* — `admin/roles_and_removal`
- The last active owner cannot be demoted. *(All clients)* — `admin/roles_and_removal`
- The person is told "@who made you an owner", "an admin" or "a member". *(All clients)* — `admin/roles_and_removal`
- Members cannot change roles. *(All clients)* — `admin/roles_and_removal`
- Only an owner grants or removes the owner role, and can set any role. *(All clients)* — `admin/roles_and_removal`
- An admin can only make or keep members, never touch admins or owners. *(All clients)* — `admin/roles_and_removal`
- Owners and admins invite and remove members. *(All clients)* — `admin/roles_and_removal`
- Admins and the person see "<name> now admin", "now owner", "now member" or "removed". *(All clients)* — not asserted: The client's words for USER_UPDATED (oca model); the frame is asserted in admin/roles_and_removal.
- Forbidden actions say "you are not allowed to do that". *(All clients)* — `admin/invitations`
- Admins set Member, Admin or Owner (Owner only by owners), reset passwords and two-step sign-in, and remove from the workspace. *(Desktop)* — not asserted: Each is asserted on the wire (admin/roles_and_removal, resets); the member menu offering them is the people suite's.
- Make admin, Make member, Remove. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Removing people

- A removed member cannot sign in by any route, but their messages keep their name. *(Server)* — `admin/roles_and_removal`
- A removed member is refused as an invalid credential, so removal is not disclosed. *(Server)* — `admin/roles_and_removal`
- A removed member's messages, files, reactions, pins and DMs are kept. *(Server)* — `admin/roles_and_removal`
- An admin can remove a person, and bring them back. *(All clients)* — `admin/roles_and_removal`
- A removed person's connections are dropped, and everyone sees them deactivated. *(All clients)* — `admin/roles_and_removal`
- Bringing a person back gives the admin a reset link for them to set a password. *(All clients)* — `admin/roles_and_removal`
- Only an owner can bring back an admin or owner; it is audited. *(All clients)* — `admin/roles_and_removal`
- Bringing someone back is refused when the workspace is at its user cap. *(All clients)* — not asserted: Needs a managed workspace's user cap (OPENCHIME_MANAGED_MAX_USERS), which signin's managed flows set; not with removal.
- A returning member gets back none of their channels, groups or drafts, only the default channel. *(All clients)* — `admin/roles_and_removal`
- Owners and admins remove members; an admin cannot remove an admin or owner; the last owner cannot be removed; it is audited. *(All clients)* — `admin/roles_and_removal`
- Admins can "Bring back to the workspace", which shows a password reset. *(Desktop)* — not asserted: Asserted on the wire (admin/roles_and_removal: the reset link with the return).

### Audit log

- Audit entries come in five families: admin, account, security, moderation and MCP. *(Server)* — not asserted: The four a flow makes are asserted by family in admin/blocks_audit_usage_storage (account filtered); MCP's are the `dbwriter` suite's.
- Each family is kept separately, so a flood of one kind cannot push out another. *(Server)* — not asserted: Not driven: a flood of one family needs thousands of entries; MCP's own 365 days are the `dbwriter` suite's.
- MCP audit entries are kept for 365 days. *(Server)* — not asserted: the `dbwriter` suite and the `mcp` suite.
- Audit entries keep the actor's name, so they read correctly after the actor is removed. *(Server)* — `admin/blocks_audit_usage_storage`
- Audit details never contain the secret involved. *(Server)* — not asserted: Asserted for a reset link in admin/resets (the token in no detail).
- A failure to write an audit entry never fails the action. *(Server)* — not asserted: Not driven: a failing audit write needs the database to refuse one insert and not the action's.
- Fresh sign-ins are audited with how the person signed in; resuming a session is not. *(Server)* — `admin/blocks_audit_usage_storage`
- Owners and admins can read the audit log, filtered by family, actor, action and time, 50 entries a page by default. *(All clients)* — `admin/blocks_audit_usage_storage`
- Each audit entry shows its time, actor, target, family, outcome, action, detail and channel. *(All clients)* — `admin/blocks_audit_usage_storage`
- Others are refused with "audit query denied". *(All clients)* — `admin/blocks_audit_usage_storage`
- An audit entry can name its channel, so a reader can go there. *(All clients)* — not asserted: The entry's channel_id field (protocol 46), filled by the channels suite's actions.
- The audit log pages by time, newest first, steady as new entries arrive. *(All clients)* — `admin/blocks_audit_usage_storage`
- An audit page holds 50 entries by default, at most 200. *(All clients)* — `admin/blocks_audit_usage_storage`
- The audit log never shows secrets. *(All clients)* — not asserted: As above (admin/resets).
- The audit log filters by family chips, actor and action; clicking an entry's actor or action filters by it. *(Desktop)* — not asserted: The filters' effect is asserted on the wire (admin/blocks_audit_usage_storage); the chips are in the baseline frame audit_log; clicking a row's actor needs its row published.
- The audit log loads older entries at the bottom. *(Desktop)* — not asserted: Needs more than a page of entries; paging by time is asserted on the wire.
- Right-clicking an entry shows where it leads and filters to apply. *(Desktop)* — not asserted: The audit rows are drawn rows without ids.
- Filters: All, Admin, Account, Security, Moderation. *(Desktop)* — `admin/console_app`
- Entries show time, actor or "system", action and target, failures in red. *(Desktop)* — `admin/console_app`
- Clicking an actor or action filters by it, shown as "By <name> ×" or "<action> ×". *(Desktop)* — not asserted: As above: the rows are drawn without ids.
- Empty: "No audit entries." or "Nothing matches these filters yet." *(Desktop)* — not asserted: A workspace always has its sign-ins audited, so the log is never empty in a flow.
- Scrolling down loads older entries. *(Desktop)* — not asserted: Needs more than a page of entries.
- Up, Down, Home and End move between rows. *(Desktop)* — not asserted: The rows are drawn without ids to read the highlight from.
- A row's menu opens the member, channel or message, or filters, where possible; else "That conversation is not one you can see." *(Desktop)* — not asserted: As above.
- The audit log can show as its own pane. *(Desktop)* — not asserted: The workspace menu's "Audit log" (menu.61) opens it; the tab is asserted in admin/console_app.
- The audit log shows when, family, action, actor, target and detail, failures in red. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Usage

- Usage only counts; it reads nothing anyone wrote. *(Server)* — `admin/blocks_audit_usage_storage`
- Signing in or resuming marks a member active for that UTC day. *(Server)* — `admin/blocks_audit_usage_storage`
- Owners and admins can see usage over a number of days: daily and weekly counts and the busiest channels. *(All clients)* — `admin/blocks_audit_usage_storage`
- Others are refused with "usage is for owners and admins". *(All clients)* — `admin/blocks_audit_usage_storage`
- Usage shows active members per day over a chosen number of days. *(All clients)* — `admin/blocks_audit_usage_storage`
- Usage shows messages per day, not counting workspace notices or call events. *(All clients)* — `admin/blocks_audit_usage_storage`
- Usage shows active members per week. *(All clients)* — `admin/blocks_audit_usage_storage`
- Usage shows the ten busiest channels, never DMs. *(All clients)* — `admin/blocks_audit_usage_storage`
- A private channel's name appears in usage only to someone who is in it. *(All clients)* — `admin/blocks_audit_usage_storage`
- Usage covers 1 to 90 days. *(All clients)* — `admin/blocks_audit_usage_storage`
- Usage covers the last 7, 30 (default) or 90 days. *(Desktop)* — `admin/console_app`
- Charts show active members by day and week and messages by day. *(Desktop)* — `admin/console_app`
- Busiest channels show counts; private channels you are not in show as "private channel". *(Desktop)* — `admin/console_app`

### Storage

- Owners and admins can see disk space, attachment totals, what was reclaimed and when, the age limit, the reserve and whether eviction is on. *(All clients)* — `admin/blocks_audit_usage_storage`
- Others are refused with "storage status denied"; a role revoked mid-session takes effect at once. *(All clients)* — `admin/blocks_audit_usage_storage`
- Storage status shows live attachments and bytes, and counts reclaimed as orphaned, expired or evicted, with the last reclaim time. *(All clients)* — `admin/blocks_audit_usage_storage`
- The storage panel has Refresh. *(Desktop)* — `admin/console_app`
- Storage has Refresh and "Loading…". *(Desktop)* — `admin/console_app`
- Disk shows "X free of Y", red under pressure, or "not measured (attachments in S3)", and "under pressure: uploads may be refused". *(Desktop)* — `admin/console_app`
- Policy shows attachment expiry or "kept indefinitely", eviction, and the database reserve. *(Desktop)* — `admin/console_app`
- "Reclaimed so far" counts abandoned, expired and evicted files, red after any eviction. *(Desktop)* — `admin/console_app`
- Storage can also show as its own pane, "Storage usage". *(Desktop)* — not asserted: The workspace menu's "Storage usage" (menu.60) opens it; the tab is asserted in admin/console_app.
- Storage shows disk, attachments, policy and reclaimed counts; "No report yet: owner/admin only." *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Password resets

- Only an owner can reset an owner's or admin's password; admins reset members; denied attempts are audited. *(Server)* — `admin/resets`
- Accounts that sign in through a provider cannot be reset. *(Server)* — not asserted: Needs a provider (OIDC) sign-in workspace, which the harness daemon is not; the address-bound path is the `dbwriter` suite's (invitations spent by a verified address).
- Issuing a reset is audited, and the link is stored only as a hash. *(Server)* — `admin/resets`
- A removed account can be reset for its return. *(Server)* — `admin/resets`
- An admin can reset someone's password, optionally clearing their second step, and gets a reset link. *(All clients)* — `admin/resets`
- A reset link works once, for 24 hours. *(All clients)* — `admin/resets`
- A reset can also clear the account's second step. *(All clients)* — `admin/resets`
- The reset text says it works once, for a day, and that a new password signs out everywhere. *(All clients)* — not asserted: The once and the day are asserted in admin/resets; the text the app copies is the members code's.
- A password reset shows once. *(Desktop)* — not asserted: The reset is asserted on the wire (admin/resets).
- A reset copies the text to send: "It works once, for a day, and is not shown again." *(Desktop)* — not asserted: As above.

### Invitation mail

- A failed mail never fails the invitation; its link still stands. *(Server)* — not asserted: the `invite_mail` suite.
- Failed reports retry for a day, and over a restart. *(Server)* — not asserted: the `email` suite.
- With OPENCHIME_INVITE_MAIL=on and enrollment active, central sends a fixed mail for each email invitation. *(Operator)* — not asserted: The invitation mail and central's queued invitations need an enrolled workspace with a central that relays mail; the `invite_mail` suite.
- Logs name only the invitation, never the email address. *(Operator)* — not asserted: the `invite_mail` suite.
- Invitation mail without enrollment logs that invitations are shared by copying. *(Operator)* — not asserted: the `invite_mail` suite.
- OPENCHIME_INVITE_MAIL (off by default) has central mail email invitations. *(Operator)* — not asserted: the `config` suite reads it; the mail is the `invite_mail` suite's.

### Moderation

- Owners and admins can delete others' messages. *(All clients)* — `admin/blocks_audit_usage_storage`

### Admin console

- The admin view has tabs, including Usage. *(Desktop)* — `admin/console_app`
- Admin has tabs: Storage, Audit log, Invites, Groups, Alerts, Custom emoji, Usage, Blocks, Profile fields, Agents, AI clients, Webhooks. *(Desktop)* — `admin/console_app`
- Members see only Custom emoji; other tabs say "Admin only." *(Desktop)* — not asserted: Members have no Admin on the rail (shell/rail_and_menus_app); Custom emoji is theirs by command, the reactions suite's.
- Admin opens on Alerts while any is unacknowledged, otherwise the last tab. *(Desktop)* — not asserted: Needs an alert under the app (see Clicking an alert).
- Each tab loads fresh when chosen. *(Desktop)* — `admin/console_app`
- The admin console's Members tab lists everyone: name, email, role, status and last seen; each column sorts; the find box filters by name or email. *(Desktop)* — `admin/members_app`
- Members select by click, Ctrl, Shift and select-all, and change role, deactivate or reactivate together, each by its own rules; the tab says how many changed and why any did not. *(Desktop)* — `admin/members_app`
- The admin console's tabs wrap onto a second row when they do not fit, each keeping its label, so every tab can be reached. *(Desktop)* — `admin/members_app`
- An owner or admin sees "Set up your workspace" at the foot of the sidebar, its steps ticking themselves, with how many are done; it can be put away for good. *(Desktop)* — `admin/getting_started_app`
- A channel with no messages yet offers Add people, Add a description and Add a bookmark. *(Desktop)* — `admin/getting_started_app`
- When someone you invited joins, "<name> joined. Say hello?" offers Message, which opens a DM with them. *(Desktop)* — `admin/getting_started_app`
- Storage usage and Audit log open as panes over Home; Groups and Custom emoji by command. *(Desktop)* — not asserted: The workspace menu offers them (menu.60, 61, 87: the shell suite's exploration); the tabs are asserted in admin/console_app.
- The Usage tab shows the heavy work's memory, what of it is in use, and what waits for it by kind. *(Desktop)* — `admin/usage_heavy_app`
- OPENCHIME_HEAVY_MEMORY_MB sets the memory read-aloud, voice input, exports, call recordings and summaries may hold at once; 60% of the machine's by default, never under 256. *(Operator)* — `admin/usage_heavy_app`

## Integrations: Pulse API, MCP, agents, webhooks, link previews

### Pulse API

- Scripts, integrations and apps call the OpenChime Pulse API, the HTTP API at /api/<method>, with POST and a form or JSON body or with GET and a query, as apps written for the common chat platform do. *(Server)* — not asserted: the `netloop` suite, against the daemon
- The API opens with an agent's token, an app's bot or user token, in the Authorization header; a missing, unknown or revoked token, a person's session or a person's AI client's token all get "invalid_auth". *(Server)* — not asserted: the `netloop` suite, against the daemon
- A revoked token, or an agent removed from a channel, is refused on its very next call. *(Server)* — not asserted: the `netloop` suite, against the daemon
- An agent reaches only the channels it is in; any other answers "channel_not_found", and an encrypted conversation is never listed, read or posted to. *(Server)* — not asserted: the `netloop` suite, against the daemon
- Each method needs its scope; a missing one answers "missing_scope" with the scopes needed and held. *(Server)* — not asserted: the `netloop` suite, against the daemon
- A message is named by its ts, the second it was posted and its id, which reads back as that message. *(Server)* — not asserted: the `webapi` suite and the `webhooks_out` suite
- Lists page by an opaque cursor, so a message posted between pages makes none repeat or vanish. *(Server)* — not asserted: the `netloop` suite, against the daemon
- search.messages takes the search box's operators, looks only in the agent's channels, and pages by cursor. *(Server)* — not asserted: the `netloop` suite, against the daemon
- Posts, edits, deletes, scheduled messages, reactions, pins, bookmarks, topics, membership and user groups are made as a client's same act is, with its checks; what the wire refuses an agent the API refuses too. *(Server)* — not asserted: the `netloop` suite and the `dbwriter` suite, against the daemon
- A post's text is offered to the content check, when one is set, as a client's is; a blocked one answers "content_blocked" with the reason. *(Server)* — not asserted: the `netloop` suite, against the daemon
- The same Idempotency-Key from the same token makes one post; the same key with other text answers "idempotency_conflict". *(Server)* — not asserted: the `netloop` suite and the `dbwriter` suite, against the daemon
- Reads, searches and posts each have a budget a minute per token, told in RateLimit headers; over it a call gets 429 with Retry-After, and a post also counts against the agent's sends. *(Server)* — not asserted: the `netloop` suite, against the daemon
- Every call is audited as api.<method> with the token's name, never with text, a query or a token. *(Server)* — not asserted: the `netloop` suite and the `dbwriter` suite, against the daemon
- A disabled user group is kept but not listed to the clients, and a mention of its handle reaches nobody until it is enabled. *(Server)* — not asserted: the `netloop` suite, against the daemon
- Files are uploaded in three calls: an address of a length, held to the attachment limits; the bytes, streamed to it; then shared into a channel as the agent's message. *(Server)* — not asserted: the `netloop` suite, against the daemon
- An upload address works once, for ten minutes, while the token that asked exists; a body not the length given is refused. *(Server)* — not asserted: the `netloop` suite and the `dbwriter` suite
- An upload's bytes go to the store as they arrive, never gathered whole; the connection is not read while a piece is stored. *(Server)* — not asserted: the `ioloop` suite and the `netloop` suite
- An upload is offered to the content check before it is kept; a blocked one is refused with the reason. *(Server)* — not asserted: the `netloop` suite, against the daemon
- files.info and files.list show the files shared in the agent's channels and its own unshared uploads; a file is fetched whole with the agent's token. *(Server)* — not asserted: the `netloop` suite, against the daemon
- Only a file's uploader can delete it; a shared one is removed by deleting the message it was shared on. *(Server)* — not asserted: the `netloop` suite, against the daemon
- An app's bot holding chat:write.customize posts under another name and icon: username, icon_emoji or an https icon_url on chat.postMessage and chat.postEphemeral; the emoji wins, and a value that is not one is dropped, the post still made. *(Server)* — not asserted: the `dbwriter` suite and the `netloop` suite, against the daemon
- Such a message reads back, and reaches apps' message events, with its username and icons. *(Server)* — not asserted: the `dbwriter` suite and the `webhooks_out` suite
- A message an app posted under an emoji shows that emoji in the avatar's place, beside the name it gave; one under an address shows the app's own picture, since a client fetches no image itself. *(Desktop)* — not asserted: the `client_core` suite asserts what stands for the author

### Incoming webhooks

- Each incoming webhook may post 60 times a minute, so one integration cannot flood a channel. *(Server)* — `integrations/webhooks_in`
- An unknown webhook path gets 404 "not found". *(Server)* — `integrations/webhooks_in`
- A webhook's message is capped at the maximum message size; an empty one gets 400 "empty message". *(Server)* — `integrations/webhooks_in`
- A query string on a webhook URL is ignored. *(Server)* — `integrations/webhooks_in`
- A webhook over its rate gets 429 "rate limited". *(Server)* — `integrations/webhooks_in`
- A successful post answers 200 with the message's id. *(Server)* — `integrations/webhooks_in`
- A revoked webhook gets 404 "unknown webhook"; an archived channel gets 403 "channel is archived". *(Server)* — `integrations/webhooks_in`
- Incoming webhooks post to /webhook/<token>. *(Server)* — `integrations/webhooks_in`
- A self-hosted workspace nothing outside can reach takes its incoming webhooks through central, at `https://<central>/v1/hooks/workspace/<audience id>/webhook/<token>`, when `OPENCHIME_WEBHOOK_FORWARDING` is on: each is handled as the same post made directly, and nothing of it is kept on the way. *(Operator)* — not asserted: the `netloop` suite and the `hookfwd` suite, against a stand-in for central.
- A webhook stops when turned off or its creator is removed, but keeps working after the creator leaves the channel. *(Server)* — `integrations/webhooks_in`
- A body that is neither JSON nor a form is posted as sent. *(Server)* — `integrations/webhooks_in`
- Form bodies are read from their payload field as JSON. *(Server)* — `integrations/webhooks_in`
- Slack-style JSON is accepted: blocks become lines of text, otherwise text is used. *(Server)* — `integrations/webhooks_in`
- Attachments become pretext, a linked title, text and "title: value" fields, or their fallback. *(Server)* — `integrations/webhooks_in`
- Slack markup becomes Markdown: links, @here, @channel, @everyone, #channel and email addresses. *(Server)* — `integrations/webhooks_in`
- Username, icon, channel and formatting flags are ignored; the webhook's label is the author. *(Server)* — `integrations/webhooks_in`
- Long text is cut at a character boundary. *(Server)* — `integrations/webhooks_in`
- JSON that does not parse makes no message. *(Server)* — `integrations/webhooks_in`
- An admin can create an incoming webhook for a channel, with a label. *(All clients)* — `integrations/webhooks_in`
- An incoming webhook can be turned on or off. *(All clients)* — `integrations/webhooks_in`
- An incoming webhook's token can be rotated. *(All clients)* — `integrations/webhooks_in`
- Incoming webhooks can be listed per channel. *(All clients)* — `integrations/webhooks_in`
- An incoming webhook can be deleted. *(All clients)* — `integrations/webhooks_in`
- An incoming webhook's token is shown once to its creator. *(All clients)* — `integrations/webhooks_in`
- A webhook's post appears under the webhook's label, and can be an action message. *(All clients)* — `integrations/webhooks_in`
- A refused webhook change says "webhook error". *(All clients)* — `integrations/webhooks_in`
- Anyone who can post to a channel can create a webhook for it, except archived channels and encrypted DMs; it is audited. *(All clients)* — `integrations/webhooks_in`
- Every post is a new message, posted as the creator under the label, or the creator's name without one. *(All clients)* — `integrations/webhooks_in`
- Anyone who can read a channel can list its webhooks. *(All clients)* — `integrations/webhooks_in`
- Any channel member can delete or switch a webhook; it is audited. *(All clients)* — `integrations/webhooks_in`
- A lost token cannot be shown again, only rotated; the old one stops at once; it is audited. *(All clients)* — `integrations/webhooks_in`
- A deleted webhook says "that webhook no longer exists". *(All clients)* — `integrations/webhooks_in`
- About, Webhooks opens the channel's webhooks. *(Desktop)* — `integrations/webhooks_app`
- The webhooks list can switch, rotate after confirming ("The current token stops working immediately…"), and delete after confirming. *(Desktop)* — `integrations/webhooks_app`
- "Webhooks: <channel>" lists each with active or disabled, and Enable, Disable, Rotate and Delete. *(Desktop)* — `integrations/webhooks_app`
- A token shows once and a leaked one must be rotated; empty: "No webhooks. Right-click the channel → Create webhook." *(Desktop)* — `integrations/webhooks_app`
- Create webhook asks a label; the token shows once. *(Desktop)* — `integrations/webhooks_app`
- Webhooks show their labels; a new token shows once. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### MCP

- Failed MCP sign-ins are limited to 20 per source per minute. *(Server)* — `integrations/mcp_endpoint`
- MCP request bodies are limited to 256 KiB. *(Server)* — `integrations/mcp_endpoint`
- The MCP endpoint is /mcp, with or without a query string. *(Server)* — `integrations/mcp_endpoint`
- Each MCP request is one JSON-RPC call, authenticated by its token every time. *(Server)* — `integrations/mcp_endpoint`
- A missing or invalid token gets 401 with a pointer to the resource metadata. *(Server)* — `integrations/mcp_endpoint`
- Every tool call is audited without its text, query or token; a person's AI client is named in the entry. *(Server)* — `integrations/mcp_endpoint`, `integrations/ai_clients`
- Scopes are space-separated. *(Server)* — `integrations/agents`
- Discovery answers without a token, saying how to get one. *(Server)* — `integrations/mcp_endpoint`
- Too many failed sign-ins from one source get 429 "Too many failed sign-ins" with Retry-After: 60. *(Server)* — `integrations/mcp_endpoint`
- A failed token counts as a failed sign-in and is audited as mcp.auth_failed; a good one clears the count. *(Server)* — `integrations/mcp_endpoint`
- Calls over budget get 429 with Retry-After and are audited; posts also count against the send limit. *(Server)* — `integrations/mcp_endpoint`
- Audit entries name the token used, never the token itself. *(Server)* — `integrations/mcp_endpoint`
- The MCP server follows protocol revision 2026-07-28: stateless, one request per POST, tools only. *(Server)* — `integrations/mcp_endpoint`
- Methods are server/discover, tools/list and tools/call; others get "Method not found". *(Server)* — `integrations/mcp_endpoint`
- The old initialize handshake is refused, naming the supported revision. *(Server)* — `integrations/mcp_endpoint`
- The revision and method must agree between headers and body. *(Server)* — `integrations/mcp_endpoint`
- Browser pages from other origins are refused with 403 "Origin not allowed". *(Server)* — `integrations/mcp_endpoint`
- server/discover names the server, its version and its tools. *(Server)* — `integrations/mcp_endpoint`
- ocpt_ tokens are agents'; ocpa_ tokens are a person's AI client. *(Server)* — `integrations/agents`, `integrations/oauth`, `integrations/ai_clients`
- Each token's call rate and burst come from mcp.per_minute and mcp.burst; a search costs three calls. *(Operator)* — `integrations/mcp_tools`
- /mcp exists only when MCP is enabled; GET and DELETE get 405. *(Operator)* — `integrations/mcp_endpoint`
- OPENCHIME_MCP (off by default) turns on /mcp, where an agent token reads, searches and posts as itself. *(Operator)* — `integrations/mcp_endpoint`
- OPENCHIME_MCP_CALLS_PER_MINUTE (60) and OPENCHIME_MCP_BURST (20) pace each token. *(Operator)* — `integrations/mcp_endpoint`

### Outgoing webhooks

- Deliveries go out every second, a few at a time, and each outcome is recorded. *(Server)* — `integrations/webhooks_out`
- An outgoing webhook's signing secret is 40 hex digits, stored encrypted. *(Server)* — `integrations/webhooks_out`
- A failed delivery is retried on Slack's schedule: after 1 second, a minute, five minutes, then hourly, until 24 hours after the first attempt. *(Server)* — `integrations/webhooks_out`
- An address that fails a delivery with X-Slack-No-Retry: 1 is not retried. *(Server)* — `integrations/webhooks_out`
- Webhooks receive channel_created, team_join, pin_added, pin_removed and emoji_changed, and a reply sent to the channel too as a thread_broadcast message. *(Server)* — `integrations/webhooks_out`
- A webhook that keeps failing for 24 hours is turned off. *(Server)* — `integrations/webhooks_app`
- Webhooks receive member_joined_channel and member_left_channel events. *(Server)* — `integrations/webhooks_out`
- Webhooks watch named channels only; DMs, group messages and encrypted conversations never produce events. *(Server)* — `integrations/webhooks_out`
- Events use a Slack-style envelope with team, app, event id and time. *(Server)* — `integrations/webhooks_out`
- A webhook receives only the events it subscribed to, from its chosen channels. *(Server)* — `integrations/webhooks_out`
- Webhooks receive channel_rename, channel_archive and channel_unarchive events. *(Server)* — `integrations/webhooks_out`
- Webhooks receive Slack's messages for a channel's changes: channel_join, channel_leave, channel_topic, channel_purpose, channel_name and pinned_item. *(Server)* — `integrations/webhooks_out`
- Webhooks receive subteam_created, subteam_updated and subteam_members_changed, whatever their channels. *(Server)* — `integrations/webhooks_out`
- A file shared in a watched channel sends file_shared, and its message comes as file_share with its files, to webhooks and to apps holding files:read. *(Server)* — not asserted: the nightly webhook flow shares no file; held by the fast suite (the `webhooks_out` suite, test_app_events)
- Apps are sent these events as webhooks are, from where their bot is, the user groups' to those holding usergroups:read; subteam_self_added and subteam_self_removed are accepted and never sent, since a bot is never in a group. *(Server)* — not asserted: the nightly suite installs no app that listens for them; held by the fast suite (the `webhooks_out` suite, test_app_events)
- Webhooks receive reaction_added and reaction_removed; repeats produce no event. *(Server)* — `integrations/webhooks_out`
- Mentions in webhook messages are written as <@U42>, <!here>, <!channel> or <!everyone>. *(Server)* — `integrations/webhooks_out`
- Webhooks receive new, changed and deleted message events, with Slack-style subtypes for bots, actions and replies. *(Server)* — `integrations/webhooks_out`
- Call events are not sent to webhooks. *(Server)* — `integrations/webhooks_out`
- New messages, edits and deletes reach webhooks as they happen. *(Server)* — `integrations/webhooks_out`
- Profile changes reach webhooks as user_change. *(Server)* — `integrations/webhooks_out`
- Events: message, reaction added or removed, member joined or left, channel renamed, archived, unarchived, user changed. *(Server)* — `integrations/webhooks_out`
- Creating one is audited. *(Server)* — `integrations/webhooks_out`
- A delivery never answered is sent again later, after a restart too, and never twice at once. *(Server)* — `integrations/webhooks_out_limits`
- Deliveries are JSON POSTs over HTTPS, queued in the database so the server never waits. *(Server)* — `integrations/webhooks_out`
- A delivery succeeds on a 2xx within 3 seconds; anything else is retried. *(Server)* — `integrations/webhooks_out`
- Deliveries are signed the Slack way, with X-Slack-Request-Timestamp and X-Slack-Signature. *(Server)* — `integrations/webhooks_out`
- Retries carry X-Slack-Retry-Num and X-Slack-Retry-Reason. *(Server)* — `integrations/webhooks_out`
- The endpoint check is a signed url_verification request that must echo its challenge. *(Server)* — `integrations/webhooks_out`
- Unsent deliveries survive shutdown and go out after restart. *(Server)* — `integrations/webhooks_out_limits`
- A workspace has at most 32 outgoing webhooks; another says "This workspace has 32 outgoing webhooks, the most it can have. Delete one to add another.", and deleting one makes room. *(All clients)* — `integrations/webhooks_out_limits`
- Owners and admins are told when a webhook is turned off after delivery failures. *(All clients)* — `integrations/webhooks_app`
- Creating an outgoing webhook calls its endpoint first; one that does not answer is refused. *(All clients)* — `integrations/webhooks_out`
- An admin can create outgoing webhooks for chosen events and channels, list them, turn them on or off, and delete them. *(All clients)* — `integrations/webhooks_out`
- Where outgoing webhooks are not available, creating one says so. *(All clients)* — `integrations/webhooks_out_limits`
- An outgoing webhook's signing secret is shown once to its creator. *(All clients)* — `integrations/webhooks_out`
- The list shows each webhook's URL, events, channels, state, why it was turned off, and who made it when. *(All clients)* — `integrations/webhooks_out`
- A refused webhook says "outgoing webhook refused". *(All clients)* — `integrations/webhooks_out`
- Only owners and admins manage outgoing webhooks. *(All clients)* — `integrations/webhooks_out`
- The address must be https, up to 2048 characters, without spaces. *(All clients)* — `integrations/webhooks_out`
- A webhook needs at least one event and may be limited to named channels, never DMs. *(All clients)* — `integrations/webhooks_out`
- Turning a webhook back on starts it afresh; deleting it drops pending deliveries; both are audited. *(All clients)* — `integrations/webhooks_out`
- A webhook turned off for failing is audited, and owners and admins are told to turn it on in Admin, Webhooks. *(All clients)* — `integrations/webhooks_app`
- Outgoing webhooks take up to 32 channels. *(All clients)* — `integrations/webhooks_out_limits`
- Errors: bad address, bad events, or the address did not answer the check. *(All clients)* — `integrations/webhooks_out`
- Webhooks list address, events, channels or "no channels: profile changes only", and "Off: <reason>" in red. *(Desktop)* — `integrations/webhooks_app`
- Each can be turned on or off or deleted: "Delete this webhook?" drops pending events. *(Desktop)* — `integrations/webhooks_app`
- New webhook asks an https address that answers the check, channels and events: message, reaction_added, reaction_removed, member_joined_channel, member_left_channel, channel_rename, channel_archive, channel_unarchive, user_change, channel_created, team_join, pin_added, pin_removed, emoji_changed, file_shared, subteam_created, subteam_updated, subteam_members_changed. *(Desktop)* — `integrations/webhooks_app`
- An unknown channel says "No channel is called X: nothing was made."; an event must be chosen. *(Desktop)* — `integrations/webhooks_app`
- The signing secret shows once, with Copy. *(Desktop)* — `integrations/webhooks_app`
- Empty: "No webhooks yet…". *(Desktop)* — `integrations/webhooks_app`
- Outgoing webhooks need the factor key, which encrypts their secrets; without it none are delivered. *(Operator)* — `integrations/webhooks_out_limits`

### Web widget

- A website the operator allows can embed a chat whose visitors write in without an account; off, every `/widget/` path answers 404. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A request from a site not allowed, or from none, is refused 403 and told nothing more; an allowed site is answered with its CORS headers. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor's session is made with a token shown once, which resumes it later; only the token's hash is kept. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor's first message opens a thread in the widget channel, "Chat with a visitor (from <site>) @<group>", notifying the answering group, whose members follow it. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- Every reply in that thread reaches the visitor, pushed over its WebSocket or answering its poll, held up to 25 seconds. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor reaches nothing but its own chat, and is a member of nothing. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- With `OPENCHIME_WIDGET_LANDING` a channel, each chat is a private channel named by its pattern, with who answers as its members; what is said in a thread there is not sent to the visitor. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- `OPENCHIME_WIDGET_ANSWERERS` takes a user group, people by name, or several of either. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- Archiving a chat's channel ends the chat; what the visitor writes after that begins another. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A chat with nothing said in it for `OPENCHIME_WIDGET_IDLE_DAYS` (30) ends: the thread says so or the channel is archived, the visitor and the address they left are removed, and it is audited as widget.archive. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A site may say who its signed-in visitor is with a token its sign-in signed, checked against the keys in `OPENCHIME_WIDGET_JWKS`; the same person is the same visitor in any browser, and a token that fails is refused. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor may give a name and email; the team sees the name marked (unverified) until the webhook at `OPENCHIME_WIDGET_VERIFY_URL` vouches for it. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor the site named is kept when its chat ends idle, and its next message begins another. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor's message is at most 4,000 characters; 30 requests a minute from one address, 600 from one site and 10 messages a minute from one visitor, then 429 with when to come back. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A visitor's message that was taken and then refused, by the content check or an archived channel, is told to its WebSocket as not sent. *(Server)* — not asserted: the widget is a website's, which no client of this repository is; the `netloop` suite drives it over the wire
- A site that includes the widget's script shows its bubble, and loads the chat behind it only when pressed. *(Web)* — `web/widget_chat`
- A visitor's message opens the chat, and a reply in its thread is shown as it is posted; one who writes nothing is nobody to the daemon. *(Web)* — `web/widget_chat`
- The chat is opened, written in and closed with the keyboard alone, and a reply while it is closed marks the bubble. *(Web)* — `web/widget_chat`
- The chat is there again, with all that was said, when the site is loaded again. *(Web)* — `web/widget_chat`
- The site's styles do not reach the chat, and text on the site's colour is black or white, whichever reads on it. *(Web)* — `web/widget_chat`
- A message past the limit says it was not sent, and can be sent again. *(Web)* — `web/widget_chat`
- Where no WebSocket can be had, the chat is carried on by polling, both ways. *(Web)* — `web/widget_polls`
- With the daemon gone the chat says the connection was lost, keeps what was written, and carries on when asked to. *(Web)* — `web/widget_polls`
- Outside the hours it is answered in, a visitor who writes is told when somebody will reply, by their own clock, and can leave an email address. *(Web)* — `web/widget_away`
- The address is in the chat, where the team reads it, and is not asked for again; a reply takes the notice away. *(Web)* — `web/widget_away`

### OAuth for AI clients

- OAuth client registrations and sign-in starts are limited to 20 per source per minute. *(Server)* — `integrations/oauth`
- OAuth pages and answers send strict security headers and are never cached. *(Server)* — `integrations/oauth`
- An AI client discovers the server from /mcp's challenge, registers or is identified by its metadata document, then sends the person to /oauth/authorize. *(Server)* — `integrations/oauth`
- An approval code lasts one minute and is exchanged with PKCE for a one-hour access token and a refresh token. *(Server)* — `integrations/oauth`
- Client metadata on loopback or private addresses is refused. *(Server)* — `integrations/oauth`
- Metadata paths also answer with a resource suffix. *(Server)* — `integrations/oauth`
- A client's metadata document must be on a public address and under 64 KiB; failures say why. *(Server)* — `integrations/oauth`
- At most 8 metadata documents are fetched at once; when busy, 503 "could not be fetched just now". *(Server)* — not asserted: nine authorize requests would have to be held open at once while their documents are fetched; the driver makes one HTTP request at a time and the web stand-in answers at once
- A bad Host header gets 400 "bad host". *(Server)* — `integrations/oauth`
- The server's metadata can be read from any web origin. *(Server)* — `integrations/oauth`
- Starting authorization is limited to 20 per source per minute. *(Server)* — `integrations/oauth`
- The token endpoint takes form-encoded authorization-code or refresh-token grants. *(Server)* — `integrations/oauth`
- Dynamic client registration is limited to 20 per source per minute; bad metadata is refused. *(Server)* — `integrations/oauth`
- Registration answers the client's id, name and return addresses. *(Server)* — `integrations/oauth`
- Approving or declining returns to the client with a code or an error; a return address that is too long is refused. *(Server)* — `integrations/oauth`
- With MCP on, the server serves OAuth metadata, authorize, token and registration endpoints. *(Server)* — `integrations/oauth`
- The server is the OAuth server for AI clients acting as a person; every secret is stored only hashed. *(Server)* — `integrations/oauth`
- Registration records the client's name and return addresses with the source address. *(Server)* — `integrations/oauth`
- A client's metadata document is fetched when first seen or a day old. *(Server)* — `integrations/oauth`
- An unknown client or undeclared return address is refused; otherwise the approval waits ten minutes behind an eight-letter code. *(Server)* — `integrations/oauth`
- An authorization code is bound to its client, return address, resource and PKCE verifier. *(Server)* — `integrations/oauth`
- Refreshing rotates the refresh token; a refused refresh is audited with the reason. *(Server)* — `integrations/oauth`
- The server publishes protected-resource metadata naming /mcp and its authorization server. *(Server)* — `integrations/oauth`
- The authorization-server metadata offers the code and refresh grants, PKCE S256 only, public clients only, and client metadata documents. *(Server)* — `integrations/oauth`
- The endpoints are /oauth/authorize, /oauth/token and /oauth/register. *(Server)* — `integrations/oauth`
- Registration takes a name up to 100 bytes, default "An unnamed client", and 1 to 8 return addresses; errors are explained in words. *(Server)* — `integrations/oauth`
- Registration answers a client id beginning occl_. *(Server)* — `integrations/oauth`
- A client id that is an https URL is fetched as its metadata document and kept a day. *(Server)* — `integrations/oauth`
- Return addresses must be https, or http to loopback on any port, without unsafe characters, up to 512 bytes. *(Server)* — `integrations/oauth`
- The PKCE verifier must match the challenge. *(Server)* — `integrations/oauth`
- Secrets carry prefixes: ocpa_ access tokens last an hour, ocpr_ refresh tokens the connection's life, ocac_ codes one minute. *(Server)* — `integrations/oauth`
- The authorize page signs nobody in; it names the client, shows an eight-letter code, and waits while the person approves it in their app. *(Web)* — not tested: the browser client is not in the nightly yet
- While AI clients are off, the authorize page says so. *(Web)* — not tested: the browser client is not in the nightly yet
- An invalid authorize request shows a refusal page with the reason. *(Web)* — not tested: the browser client is not in the nightly yet
- The authorize page shows pending or expired. *(Web)* — not tested: the browser client is not in the nightly yet
- Each problem with an authorize request shows its own sentence on the page. *(Web)* — not tested: the browser client is not in the nightly yet
- The page says pending with the steps to approve, expired after ten minutes, off, or refused with the reason. *(Web)* — not tested: the browser client is not in the nightly yet
- A reload this workspace did not start says "This request is not one this workspace made." *(Web)* — not tested: the browser client is not in the nightly yet

### Link previews

- Links in sent or edited messages get previews when previews are on. *(Server)* — `integrations/link_previews`
- Only the first few links in a message get previews. *(Server)* — `integrations/link_previews`
- Links inside spoilers get no preview. *(Server)* — `integrations/link_previews`
- Encrypted channels get no link previews. *(Server)* — `integrations/link_previews_more`
- Editing a message updates its link previews; removed links lose theirs. *(Server)* — `integrations/link_previews`
- Links in thread replies get previews, except in encrypted DMs. *(Server)* — `integrations/link_previews`
- At most 3 links per message get previews. *(Server)* — `integrations/link_previews`
- A preview is kept only while its link is still visible in the message, not removed or hidden in a spoiler. *(Server)* — `integrations/link_previews`
- Links in a message get a preview with a title and description, fetched after sending. *(Server)* — `integrations/link_previews`
- A failed fetch leaves no preview; previews are best effort. *(Server)* — `integrations/link_previews`
- Only http and https links up to 2,048 characters are fetched; fragments are never sent. *(Server)* — `integrations/link_previews`
- Links resolving to private, loopback or reserved addresses are never fetched. *(Server)* — `integrations/link_previews`
- Up to 3 redirects are followed, each checked the same way. *(Server)* — `integrations/link_previews`
- A fetch is limited to 10 seconds and 128 KiB. *(Server)* — not asserted: only in part: the 128 KiB cap is (`integrations/link_previews_more`, a title past it gives no preview); the 10 seconds need a page held that long on the wall clock, which the web stand-in does not do
- Only HTML pages answering 200 are used. *(Server)* — `integrations/link_previews`
- Fetches identify themselves as openchimed-unfurl. *(Server)* — `integrations/link_previews`
- Bot walls and error pages produce no preview. *(Server)* — `integrations/link_previews`
- Links inside spoilers get no preview; at most 64 addresses are considered. *(Server)* — `integrations/link_previews_more`
- Links in code or after a backslash get no preview. *(Server)* — `integrations/link_previews`
- A link preview shows the page's title and description once fetched. *(All clients)* — `integrations/link_previews`
- The title comes from og:title or the page title; the description from og:description or the meta description. *(All clients)* — `integrations/link_previews`
- Titles are up to 256 bytes and descriptions up to 512, with entities decoded. *(All clients)* — `integrations/link_previews`
- Link previews have a title and description, never a thumbnail. *(All clients)* — `integrations/link_previews`
- Link previews arrive after the message, up to 3, and return on reload. *(All clients)* — `integrations/link_previews`
- Link preview cards show a bar, title and description. *(Desktop)* — `integrations/link_previews_more`
- If HTTPS cannot be set up, https previews are disabled and logged. *(Operator)* — not asserted: no setting makes the previews' TLS client fail: an OPENCHIME_EXTRA_CA that is not PEM certificates stops the daemon at start as a configuration error, and the built-in roots always parse
- Link previews are always on. *(Operator)* — `integrations/link_previews`

### Channel feeds

- A channel's managers, admins and owners add and remove its RSS and Atom feeds on its About tab. *(Desktop)* — `integrations/feeds`
- The About tab lists a channel's feeds, by title once fetched, to every member; only those who may change them have Add and Remove. *(Desktop)* — `integrations/feeds`
- A feed's first fetch posts only its newest item, under the feed's title: its title and its link. *(Server)* — `integrations/feeds`
- Each feed is fetched every 15 minutes (OPENCHIME_FEED_INTERVAL_MIN), through the link previews' public-address gate, asking only for what changed; at most 5 new items are posted a time, the rest counted; ten failures in a row pause it, with one notice. *(Server)* — not asserted: 15 minutes and ten failures of the harness's clock make a long flow for what the unit suites (`feed`, `dbwriter`, `netloop`) assert on a held clock

### AI clients

- A person's AI client gets exactly that person's access, with its own budget. *(Server)* — `integrations/ai_clients`
- A person's AI client reads their channels, DMs and group messages, never encrypted ones. *(Server)* — `integrations/ai_clients`
- An AI client's access stops at once when its connection is revoked or expires, or the person is removed. *(Server)* — `integrations/ai_clients`
- A person can look up an AI client's connection code. *(All clients)* — `integrations/ai_clients`
- A person approves or denies an AI client, choosing for how many days. *(All clients)* — `integrations/ai_clients`
- A person can list their AI clients; an admin can list everyone's. *(All clients)* — `integrations/ai_clients`
- A person can revoke any of their AI clients. *(All clients)* — `integrations/ai_clients`
- An approval request shows the code, the client's name and where it returns to. *(All clients)* — `integrations/ai_clients`
- The list shows each client's person, name, creation, last use, expiry and lifetime, newest first. *(All clients)* — `integrations/ai_clients`
- A refused approval says "connection refused". *(All clients)* — `integrations/ai_clients`
- Messages show the AI client they were posted through. *(All clients)* — `integrations/ai_clients`
- Only people, not visitors, agents or removed members, can approve AI clients. *(All clients)* — not asserted: the approval is sent on a signed-in connection, which only a person has: an agent reaches /mcp alone, a removed member's sessions end with the removal, and nothing in this build makes a web visitor (users.kind 'visitor' is in the schema alone)
- An approval can never expire; a bad lifetime is refused; approvals and declines are audited. *(All clients)* — `integrations/ai_clients`
- The connections list holds up to 500. *(All clients)* — `integrations/connections_cap`
- Owners and admins can revoke anyone's AI client; its tokens stop at once; it is audited. *(All clients)* — `integrations/ai_clients`
- The approval code is 8 consonants shown XXXX-XXXX, typed in any case. *(All clients)* — `integrations/ai_clients`
- A connection lasts forever, 30, 90 or 365 days. *(All clients)* — `integrations/ai_clients`
- A message posted through an AI client shows "via <client>". *(All clients)* — `integrations/ai_clients`
- The approval code can be typed in any case, with dashes. *(All clients)* — `integrations/ai_clients`
- Errors: unknown code, unknown connection, bad lifetime, or AI clients off. *(All clients)* — `integrations/ai_clients`
- With AI clients off: "This workspace does not let people connect their own AI clients." *(Desktop)* — `integrations/ai_clients_app`
- "Your AI clients" has "Approve an AI client"; a connected client acts as you. *(Desktop)* — `integrations/ai_clients_app`
- Approving asks for the eight-letter code the client's page shows. *(Desktop)* — `integrations/ai_clients_app`
- A request reads "<client> wants to connect as you", "It returns to <url>", with 30 days (default), 90 days, 365 days or No end, and Approve or Decline. *(Desktop)* — `integrations/ai_clients_app`
- Connected clients show when approved, last used, end date and Revoke, or "None connected." *(Desktop)* — `integrations/ai_clients_app`
- Revoke asks "Revoke this AI client?" *(Desktop)* — `integrations/ai_clients_app`
- Admins revoking someone's client confirm "Revoke this person's AI client?"; the person is not told and the audit log records it. *(Desktop)* — `integrations/ai_clients_app`
- Admins see "Everyone's AI clients", each with its person, dates and Revoke. *(Desktop)* — `integrations/ai_clients_app`
- Approve a client for 30, 90 or 365 days or no end, or decline; list and revoke. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Entering a code opens approve or decline; "None connected" when empty. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- AI clients can be turned off with mcp.connections; requests then say "AI clients are off". *(Operator)* — `integrations/ai_clients_app`
- OPENCHIME_MCP_CONNECTIONS (on by default) lets people connect their own AI clients; clients are told. *(Operator)* — `integrations/ai_clients_app`

### Agents

- An agent holds at most 10 tokens. *(Server)* — `integrations/agents`
- Visitors and agents are never in a DM, group message or user group; a bot is never in a user group. *(Server)* — `integrations/agents`
- An agent reads only channels it was added to; never DMs, group messages, encrypted conversations or unjoined public channels. *(Server)* — `integrations/agents`
- Creating an agent with its first token, default name "first", succeeds or fails as a whole; it is audited. *(Server)* — `integrations/agents`
- Token scopes must be from the catalog; an agent's token count is capped; tokens are stored only hashed; minting is audited. *(Server)* — `integrations/agents`
- A removed agent or bot cannot be given tokens. *(Server)* — `integrations/agents`
- Revoking a token is audited. *(Server)* — `integrations/agents`
- A revoked token or removed agent is refused at once; last use is recorded at most once a minute. *(Server)* — `integrations/agents`
- Accounts are people, agents, bots or visitors; visitors are outside the user cap and the member list. *(Server)* — `integrations/agents`
- An admin can create an agent account with a name, its first token and scopes. *(All clients)* — `integrations/agents`
- An admin can give an agent another token with its own scopes. *(All clients)* — `integrations/agents`
- An admin can remove an agent. *(All clients)* — `integrations/agents`
- An agent's tokens are listed with their scopes, creator, creation time, and when and from where they were last used. *(All clients)* — `integrations/agents`
- An agent token can be revoked. *(All clients)* — `integrations/agents`
- A new token is shown once, only to the admin who made it. *(All clients)* — `integrations/agents`
- A new agent appears in everyone's member list. *(All clients)* — `integrations/agents`
- A refused agent change says "agent operation refused". *(All clients)* — `integrations/agents`
- Lists never show a token or secret once it was made. *(All clients)* — `integrations/agents`
- Removing an agent revokes its tokens and channels; its messages stay under its name; it is audited. *(All clients)* — `integrations/agents`
- Agents are marked in the member list. *(All clients)* — `integrations/agents_app`
- An agent can have up to 10 tokens. *(All clients)* — `integrations/agents`
- Agent tokens start "ocpt_", so secret scanners recognise them. *(All clients)* — `integrations/agents`
- There are 42 scopes, each described: chat:write, channels:read, channels:history, groups:read, groups:history, im:history, users:read, users:read.email, reactions:read, reactions:write, app_mentions:read, commands, links:read, links:write, channels:manage, groups:write, users.profile:read, usergroups:read, usergroups:write, dnd:read, pins:read, pins:write, bookmarks:read, bookmarks:write, files:read, files:write, team:read, emoji:read, im:write, mpim:write, channels:join, chat:write.public, im:read, mpim:read, mpim:history, chat:write.customize, reminders:read, reminders:write, todos:read, todos:write, users:write, users.profile:write. *(All clients)* — `integrations/agents_app`
- Scope lists are put in order without duplicates; unknown scopes are refused. *(All clients)* — `integrations/agents`
- Agents join only joined channels, never DMs. *(All clients)* — `integrations/agents`
- Agent tokens and webhook secrets are shown once when made. *(Desktop)* — `integrations/agents_app`
- Agents list with Tokens and Remove: "No agents yet. An agent acts through a token, in the channels it is added to." *(Desktop)* — `integrations/agents_app`
- New agent asks the agent's name, the token's name (default "first") and its scopes. *(Desktop)* — `integrations/agents_app`
- Remove asks "Remove <agent>?"; its tokens stop, it leaves every channel, its posts stay. *(Desktop)* — `integrations/agents_app`
- Agents carry an "Agent" tag. *(Desktop)* — `integrations/agents_app`
- Admins manage agents: tokens, new token, add to channel, remove. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- New agent asks the name, the first token's name and scopes. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Admins view, mint and revoke tokens, add agents to the open channel, and remove agents. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### App secrets

- An external app's client secret is shown once, at its first upload, before approval. *(Desktop)* — `admin/apps_app`

### App manifests

- A manifest that breaks the schema is refused when its package is uploaded, naming the field and what it must be; `openchimed --check-app` and `--sign-app` say the same of a file. *(Server)* — not asserted: the `manifest`, `apppkg` and `dbwriter` suites
- An address in a manifest needs a host name or an IP address, an email a whole domain, and the text must be JSON to the comma. *(Server)* — not asserted: the `manifest` suite
- An app installed, or an upload waiting, before a rule was added goes on working, and meets the rule at its next upload. *(Server)* — not asserted: the `dbwriter` and `apprt` suites, against the daemon

### Apps acting as a person

- An app's manifest asks for the scopes a person grants (reminders, to-dos, presence, profile) under oauth_config.scopes.user; asked for as a bot's, they are refused at upload, saying where they go. *(Server)* — not asserted: the `manifest` suite
- For an installed app, a request asking only to act as a person is that person's to approve, whatever their role, and installs nothing; the app is given their user token, `ocpu_`, in `authed_user`. *(Server)* — not asserted: the `netloop` suite, against the daemon
- A user token acts as its person on auth.test, users.profile.get, auth.revoke, reminders.*, todos.*, users.setPresence and users.profile.set, with their permissions and its scopes; any other method answers "not_allowed_token_type", as a bot's token does on those. *(Server)* — not asserted: the `netloop` suite and the `apispec` suite, against the daemon
- An agent's token holding those scopes calls the same methods as the agent's own account. *(Server)* — not asserted: the `apispec` suite, against the daemon
- Reminders take a Unix time or seconds from now, a person to remind and a recurrence (daily, weekdays, weekly, monthly); any other recurrence is "invalid_arguments". *(Server)* — not asserted: the `netloop` suite, against the daemon
- A user token is kept only hashed, one per person per app, and stops when revoked, when the app is uninstalled or when its person is deactivated; each mint and revocation is audited. *(Server)* — not asserted: the `netloop` suite and the `dbwriter` suite, against the daemon
- An app's page asking only to act as a person sends them to Preferences > AI clients, not to an admin. *(Server)* — `integrations/app_grants_app`
- "Apps acting as you" lists each app a person let act as them, what it may do, when approved and last used, with Revoke, or "None." *(Desktop)* — `integrations/app_grants_app`
- "Approve by code" asks for the eight letters the app's page shows; the request reads "<app> wants to act as you", where it returns and what each scope lets it do, with Approve or Decline. *(Desktop)* — `integrations/app_grants_app`
- Revoke asks "Stop <app> acting as you?"; its token is refused from its next request, and the audit log records it. *(Desktop)* — `integrations/app_grants_app`

### In-workspace apps in WebAssembly

- An in-workspace app may be a WebAssembly module, compiled from C or another language, under the same manifest as a JavaScript one. *(Server)* — `admin/apps_app`
- A module that imports anything but the daemon's host call, WASI included, is refused when its package is uploaded, saying why. *(Server)* — not asserted: the nightly installs a good module; the `apppkg` suite uploads one that imports WASI and asserts the refusal
- A module's command is answered, and its bot posts through the Pulse API as a JavaScript app's does. *(Server)* — `admin/apps_app`
- A module has the same memory, stack and CPU limits as a JavaScript app; a loop that calls nothing is stopped at its CPU deadline. *(Server)* — not asserted: an overrun is invisible to a person until the third quarantines the app; the `apprt` suite asserts each limit

### In-workspace apps in Python

- An in-workspace app may be written in Python, one `.py` file under the same manifest as a JavaScript one. *(Server)* — not asserted: the `appflow` suite installs a signed one and runs it, against the daemon
- An app whose Python does not compile is refused when its package is uploaded, with the line and the error. *(Server)* — not asserted: the `apppkg` suite, against the daemon
- Its listeners are decorators, with the kinds, services and Pulse API methods a JavaScript app has, written `def` or `async def`. *(Server)* — not asserted: the `apprt` suite runs one app in both languages and compares every call and answer
- A Python app has no files, sockets, processes or waiting; importing a module that offers them is an ImportError. *(Server)* — not asserted: the `pykit` suite
- It has the same memory, stack and CPU limits as a JavaScript app; a loop that calls nothing and a built-in operation that would not end are both stopped, and no `except` or `finally` holds that off. *(Server)* — not asserted: an overrun is invisible to a person until the third quarantines the app; the `pykit` and `apprt` suites assert each limit

### Block Kit's newer blocks

- A message's newer blocks are drawn: a layout's items side by side, a container with its title, a data table with its caption, header and rows, a carousel's cards, feedback and icon buttons, a plan's tasks and a task card. *(Desktop)* — `apps/newer_blocks_app`
- Every control inside a layout, a container, a data table or a carousel is a control of its own, pressed by its name. *(Desktop)* — `apps/newer_blocks_app`
- Pressing one sends the app block_actions naming the element, the block holding it and its value. *(Desktop)* — `apps/newer_blocks_app`
- Feedback buttons send the value of the one pressed. *(Desktop)* — `apps/newer_blocks_app`
- An icon button shown only to some people is drawn only for them. *(Desktop)* — `apps/newer_blocks_app`
- A data table shows its caption, a header row and a page of rows, with "Page <n> of <m> (<rows> rows)" when there are more. *(Desktop)* — `apps/table_app`
- Pressing a column's header sorts by it, numbers as numbers; pressing it again reverses the order. *(Desktop)* — `apps/table_app`
- Previous and next pages; the first has no previous, the last no next. *(Desktop)* — `apps/table_app`
- Filter asks for words and keeps the rows holding them, from the first page; "Nothing matches." when none does. *(Desktop)* — `apps/table_app`
- A chart is drawn under its title: bars, lines or filled areas against its axes, named, or a pie, with a legend of its series or slices. *(Desktop)* — `apps/charts_app`
- A chart's numbers are also given as words to whoever cannot see it: each slice's share, each series' points. *(Desktop)* — `apps/charts_app`
- An app's modal shows an alert and a rich text input among its blocks. *(Desktop)* — `apps/modal_app`
- What is typed in a rich text input, its line breaks kept, reaches the app as rich_text_value, as the common chat platform gives it. *(Desktop)* — `apps/modal_app`
- An app's Home tab, opened from its bot's direct message, shows what the app publishes there: alerts, layouts with their label, containers, data tables, carousels and charts. *(Desktop)* — `apps/home_app`
- A button inside a layout or a carousel on the Home tab reaches the app as block_actions from the view. *(Desktop)* — `apps/home_app`
- A container on the Home tab closes, its title kept and its controls hidden. *(Desktop)* — `apps/home_app`
- In a narrow window a layout's items stack, each the full width, in order. *(Desktop)* — `apps/narrow_app`
- An app in WebAssembly posts newer blocks, which the desktop client draws as it draws any app's: a layout holding a container and a data table, feedback buttons, a task card. *(Desktop)* — `apps/wasm_app`
- A press on a WebAssembly app's button, nested in a container in a layout, or on its feedback buttons, runs the module with block_actions naming the element, its block and its value. *(Desktop)* — `apps/wasm_app`
- The same module answers its other commands. *(Desktop)* — `apps/wasm_app`
- An external app posts newer blocks with chat.postMessage, and the desktop client draws them. *(Desktop)* — `apps/http_app`
- Blocks a message may not carry are refused as invalid_blocks, the reason named. *(Server)* — `apps/http_app`
- chat.update replaces a message's blocks, and the client redraws them. *(Desktop)* — `apps/http_app`
- conversations.history gives back a message's blocks as posted. *(Server)* — `apps/http_app`
- views.publish puts newer blocks in a person's Home tab, which the client shows; a block the Home tab may not hold is refused with the reason in response_metadata. *(Desktop)* — `apps/http_app`

### MCP tools

- MCP offers three tools: read_history, search and post. *(Server)* — `integrations/mcp_tools`
- Conversations are named "#name", "@person", a bare name, or an id. *(Server)* — `integrations/mcp_tools`
- A refused tool call answers with a tool error and is audited. *(Server)* — `integrations/mcp_tools`
- tools/list names the caller's conversations. *(Server)* — `integrations/mcp_tools`
- An unknown conversation and one the caller is not in both answer "no such conversation". *(Server)* — `integrations/mcp_tools`
- post needs the chat:write scope. *(Server)* — `integrations/mcp_tools`
- post refuses text over 64 KiB, and posting where a demo forbids it. *(Server)* — not asserted: only in part: the 64 KiB refusal is (`integrations/mcp_tools`); a demo workspace starts only enrolled with central and has no owner to make an agent, so no agent posts in one
- post can reply in a thread; a person's post shows "via" the client. *(Server)* — `integrations/ai_clients`
- The same idempotency key from the same token makes one post. *(Server)* — `integrations/mcp_tools`
- Reading a public channel or DM needs channels:history; a private channel needs groups:history. *(Server)* — `integrations/mcp_tools`
- read_history takes a limit, a since time, a thread, and before or after message ids. *(Server)* — `integrations/mcp_tools`
- search takes a query, an author, a time range and a cursor, and covers only conversations the scopes allow. *(Server)* — `integrations/mcp_tools`
- An unknown thread answers "no such thread". *(Server)* — `integrations/mcp_tools`
- Messages come with their author, author kind, time, text, edit and reply state, conversation, files and paging cursors. *(Server)* — `integrations/mcp_tools`
- A successful post answers its id and time, and appears like any message. *(Server)* — `integrations/mcp_tools`
- post explains a refusal: no such thread, conversation archived, no such conversation, or refused. *(Server)* — `integrations/mcp_tools`
- DMs are named by the other people's handles, like "@alice,@bob". *(Server)* — `integrations/ai_clients`
- read_history returns top-level messages or one thread, 50 by default, without deleted or blocked messages. *(Server)* — `integrations/mcp_tools`, `integrations/ai_clients`
- search needs every word, treats nothing as an operator, filters by visibility, channel, author and time, and returns 20 by default, by relevance. *(Server)* — `integrations/mcp_tools`
- tools/list can be cached for 60 seconds. *(Server)* — `integrations/mcp_tools`
- read_history returns newest first, 1 to 200 per page, 50 by default. *(Server)* — `integrations/mcp_tools`
- search returns best match first, 1 to 50 per page, 20 by default. *(Server)* — `integrations/mcp_tools`
- post takes a channel, text up to 65,536 characters, an optional thread and an idempotency key up to 64 characters. *(Server)* — `integrations/mcp_tools`
- Wrong arguments get a sentence, like "channel is required" or "limit must be 1 to 200". *(Server)* — `integrations/mcp_tools`
- An unknown tool gets "Unknown tool". *(Server)* — `integrations/mcp_tools`
- Ids are accepted as numbers or strings. *(Server)* — `integrations/mcp_tools`
- Messages over 8,000 characters are cut at a line break and marked truncated, unless alone on the page. *(Server)* — `integrations/mcp_tools`
- A page holds at most 64 KiB of text and at least one message, with cursors when more exist. *(Server)* — `integrations/mcp_tools`
- Search results give the conversation and an excerpt of up to 300 characters around the first query word. *(Server)* — `integrations/mcp_tools`

### Web visitors

- A web visitor reaches only their own conversation; anything else reads as an unknown user. *(Server)* — not asserted: nothing in this build makes a web visitor: the kind is in the schema alone (users.kind 'visitor'), and no path creates one

### Agent tokens

- Tokens show scopes, made, last used and where, or "never used", with Revoke ("Revoke this token?"). *(Desktop)* — `integrations/agents_app`
- A new token shows once: "Copy it now: it is not shown again.", with Copy and Done. *(Desktop)* — `integrations/agents_app`
- Empty: "This agent has no tokens." *(Desktop)* — `integrations/agents_app`
- Scopes are ticked; tokens list scopes and last use, never values; a new one shows once and is wiped on close. *(Terminal)* — not tested: the terminal client is not in the nightly yet
- "<agent> has no tokens." *(Terminal)* — not tested: the terminal client is not in the nightly yet

## Compliance and data: retention, audit log, export, import, legal hold

### Workspace export

- openchimed --export FILE writes the workspace's history to one compressed file, beside the running server, and prints the fingerprint it is signed by. *(Operator)* — `server/exports`
- openchimed --check-export FILE says whether an export is whole and unchanged: 0 yes, 1 no, 3 signed by a key it was not told of. *(Operator)* — `server/exports`
- An export never replaces a file that is there, and one that fails leaves none. *(Operator)* — `server/exports`
- An export is signed, not encrypted: it holds private channels and DMs, readable. Encrypted DMs, drafts, sessions and passwords are never in it. *(Operator)* — not asserted: its contents are asserted in the `wsexport` suite

### Workspace import

- openchimed --import FILE FINGERPRINT reads an export into a new workspace or one in use, with the server stopped; all of it goes in, or none. *(Operator)* — `server/imports`
- People are matched by email; anyone else gets a deactivated account, which is theirs when they are invited later. *(Operator)* — not asserted: asserted in the `wsimport` suite and the `dbwriter` suite
- Importing the same export again adds nothing. *(Operator)* — `server/imports`
- It writes a log beside the export, ending in a report of what came, what needs attention and which accounts were made; never what a message says. *(Operator)* — `server/imports`
- It refuses while the server is running, and an export signed by a key it was not told of. *(Operator)* — `server/imports`

### Audit log

- Maintenance deletes audit entries past their age. *(Operator)* — `compliance/audit_retention`

### Message retention

- An aged message takes its search entries, summaries and read-aloud audio; its files are reclaimed. *(Server)* — `compliance/message_retention`
- A forward keeps its excerpt until the forward itself ages out. *(Server)* — `compliance/message_retention`
- Ended calls past the age are removed with their people, timeline, recordings, transcripts, chat and files; running calls never are. *(Server)* — not asserted: only in part: an ended call's removal with its people, timeline, recording and chat is (`compliance/message_retention`); its transcript and files, and a call still going a day later (which needs its people's media every 20 seconds of the daemon's day), are asserted in the `dbwriter` suite
- A call's message in its conversation stays until it ages itself, naming no call. *(All clients)* — `compliance/message_retention`
- Messages older than the workspace's retention period are deleted. *(Operator)* — `compliance/message_retention`
- A change to the retention setting is audited at start with its old and new values. *(Operator)* — `compliance/retention_settings`
- Messages older than the configured days are deleted; a thread goes only when its newest reply is past the age too. *(Operator)* — `compliance/message_retention`
- OPENCHIME_RETENTION_DAYS (0 keeps forever, up to 36,500) sets how long messages are kept, with their files, search entries, pins, reactions and summaries. *(Operator)* — `compliance/message_retention`, `compliance/retention_settings`

### Audit retention

- Audit entries age out per family after 365 days, so one family cannot erase another. *(Operator)* — `compliance/audit_retention`

### Recording retention

- OPENCHIME_CALL_RECORDING_DAYS deletes recordings that many days after their call; the call shows the recording gone. *(Operator)* — `compliance/recording_retention`
- OPENCHIME_CALL_RECORDING_DAYS (0 keeps as long as the call) sets how long recordings are kept. *(Operator)* — `compliance/recording_retention`

## Running the server: settings, command line, storage, TLS, relay, central services, limits, logs, upgrades

### Client connections

- The server serves every client on one TLS port, on all interfaces. *(Server)* — `server/listeners`
- A TLS connection that does not ask for the OpenChime protocol is served as HTTP (webhooks, MCP, sign-in pages). *(Server)* — `server/health_port`
- The server listens on IPv6 and IPv4 together. *(Server)* — `server/listeners`

### Health port

- An optional plain-text health port serves /healthz and the landing page. *(Operator)* — `server/health_port`
- The health port is on by default, at 8080. *(Operator)* — `server/listeners`
- The health port answers any HTTP method and ignores a request body of up to 4 KiB. *(Operator)* — `server/health_port`
- The health port ignores the allowed-networks list, so a platform probe always gets an answer. *(Operator)* — `server/allowed_networks`
- Health-port connections count toward the per-address cap. *(Operator)* — `server/connection_limits`
- The health port answers only while the server serves. *(Operator)* — `server/health_port`
- If the health port cannot bind, the server logs it and keeps running. *(Operator)* — `server/health_port`
- /healthz answers 200 "OK". *(Operator)* — `server/health_port`
- Every other path shows a landing page, "An OpenChime workspace is running here", revealing no workspace details. *(Operator)* — `server/health_port`
- The landing page links to the web client when the server serves one. *(Operator)* — `server/central_address`
- The health port answers only while the server serves, so a server that never started never looks healthy. *(Operator)* — `server/health_port`
- OPENCHIME_HEALTH_PORT (8080) serves /healthz and the landing page; 0 opens none. *(Operator)* — `server/health_port`

### Allowed networks

- Connections from outside OPENCHIME_ALLOWED_NETWORKS are closed before any TLS work. *(Operator)* — `server/allowed_networks`
- The server counts the connections it has refused since it started. *(Operator)* — not asserted: only in part: the log's count is since it last said so (`server/allowed_networks`); the running total is read by no client or route
- Refused connections are logged at most once a minute, with the count and the last address. *(Operator)* — `server/allowed_networks`
- An address that does not parse is outside every allowed network. *(Operator)* — not asserted: a connection always has an address the kernel gave it; an unparsable one is made only inside the loop, which the `netloop` suite drives
- With no allowed networks set, everyone is served. *(Operator)* — `server/allowed_networks`
- OPENCHIME_ALLOWED_NETWORKS limits who may connect to the TLS port, by address or CIDR, before TLS or sign-in; the health port is never restricted. *(Operator)* — `server/allowed_networks`

### Sign-in deadline

- A connection that has not signed in within 60 seconds of being accepted is closed. *(Server)* — `server/sign_in_deadline`

### Connection limits

- A connection with more than 8 catch-up requests queued is closed. *(Server)* — not asserted: needs eight catch-ups held unanswered on one connection; the daemon answers each as it reads it. Asserted in the `netloop` suite
- One server holds at most 4,096 open sockets and files at once. *(Server)* — not asserted: a limit of the process's descriptors, set at start; reaching it needs four thousand connections, beyond a nightly flow
- An action over its rate limit is refused with SEND_RATE_LIMITED. *(Server)* — `server/listeners`
- Concurrent connections to single-sign-on providers are capped. *(Server)* — not asserted: needs that many sign-ins held open at a provider at once; the driver's provider answers at once
- Connections are capped per address. *(Server)* — `server/connection_limits`
- IPv6 clients are counted by their /64, so one host cannot spread across it. *(Server)* — not asserted: needs clients from many addresses of one /64; loopback has one. Asserted in the `srccount` suite
- At most 1,024 connections per client address. *(Server)* — not asserted: the cap itself is shown at a smaller setting (`server/connection_limits`); a thousand connections is beyond a nightly flow
- Each client address may hold at most max_conns_per_ip connections at once. *(Operator)* — `server/connection_limits`
- A proxied client is counted by the address its forwarder names, and refused before TLS when over the cap. *(Operator)* — `server/connection_limits`

### Proxies

- A trusted forwarder that sends no valid PROXY v2 header is disconnected. *(Server)* — `server/proxies`
- A forwarder's own health check keeps its address. *(Server)* — `server/proxies`
- Behind a trusted forwarder, a client is judged by the address in the forwarder's PROXY header. *(Operator)* — `server/proxies`
- A PROXY LOCAL header, the forwarder's own health check, is judged by the forwarder's address. *(Operator)* — `server/proxies`
- Only forwarders listed in trusted_proxies are trusted; an empty list trusts nobody. *(Operator)* — `server/proxies`
- Trusted forwarders send PROXY v2, so the server sees and can refuse the real client address before TLS. *(Operator)* — `server/proxies`
- OPENCHIME_TRUSTED_PROXIES lists the forwarders, by address or CIDR, whose PROXY v2 header is believed; empty trusts nobody. *(Operator)* — `server/proxies`
- A malformed entry stops startup, naming it. *(Operator)* — `server/proxies`

### Workspace address

- When the server adopts a new address, its landing page is updated to match. *(Server)* — `server/central_address`
- The workspace address is OPENCHIME_MANAGED_ADDRESS when set, otherwise the name in central's certificate. *(Operator)* — not asserted: a managed box's address is told to clients only as central's own; no client of the harness reads it apart from the sign-in suites' managed flows

### Address proof

- Central checks the workspace's address by asking it to sign a nonce at /enroll-proof. *(Server)* — `server/central_address`
- /enroll-proof answers 404 until enrollment is active. *(Server)* — `server/central_address`
- Address-proof requests are limited to 5 per caller per minute. *(Server)* — `server/central_address`
- /enroll-proof takes JSON {"nonce": ...} and answers {"signature": ...}; a bad nonce gets 400. *(Server)* — `server/central_address`

### Exit codes

- A failed start prints "openchimed: cannot start: <what>: <why>"; a bind failure names the port. *(Operator)* — `server/exit_codes`
- A blob store that cannot open is named by its path. *(Operator)* — `server/exit_codes`
- Exit 4 means a newer server wrote the database. *(Operator)* — `server/exit_codes`, `server/upgrades`
- Exit 1 when the server never started, logged "exiting: the server never started". *(Operator)* — `server/exit_codes`
- A clean shutdown logs "shutdown complete" and exits 0. *(Operator)* — `server/exit_codes`
- A configuration error exits 1 before anything opens, naming the variable, value and what is accepted. *(Operator)* — `server/configuration`
- A database that cannot be opened or migrated logs "DB init failed" and exits 1. *(Operator)* — `server/exit_codes`

### Maintenance

- An idle server still runs its maintenance at least every half second. *(Server)* — not asserted: the loop's own tick on the wall clock, which the harness holds; its passes are shown on the daemon's clock (`server/storage_maintenance`)

### Shutdown

- Shutdown wipes the factor key and TLS private keys from memory. *(Server)* — not asserted: memory after exit cannot be read by a flow; the wiping is asserted in the `totp` suite and the `dbwriter` suite
- Shutdown interrupts waits at once; a request in flight finishes. *(Server)* — not asserted: needs a request held in flight at the moment of the signal, which the driver cannot place
- A client vanishing mid-write cannot kill the server. *(Server)* — not asserted: every flow's clients are closed under the daemon, sometimes mid-answer, and it keeps serving; no one flow can make the race happen on demand
- On shutdown the server closes every connection and logs a stop message. *(Operator)* — `server/exit_codes`
- SIGINT and SIGTERM stop the server gracefully. *(Operator)* — `server/exit_codes`

### Object storage

- On a managed box, S3 objects nobody references are deleted only after 30 days, past the restore window. *(Server)* — not asserted: the managed sweep needs a managed box with S3 and a prefix, healthy for days; asserted in the `blob_cache` suite
- S3 transfers stream, so no file is held whole in memory. *(Server)* — not asserted: memory use is not visible to a flow; asserted in the `blob_s3` suite
- An aborted upload never leaves a partial S3 object. *(Server)* — not asserted: needs an upload cut mid-transfer to the store; asserted in the `blob_s3` suite
- Listing stays under the configured prefix, never the bucket root. *(Server)* — `server/object_storage`
- The upload queue survives restarts, and a crash never loses an upload. *(Server)* — `server/object_storage`
- Deletes are queued, so a store that was down still loses the object once back. *(Server)* — not asserted: an attachment is deleted from the store only when reclaimed, after its grace; asserted in the `blob_cache` suite
- Reads come from disk, or are fetched from S3 into the cache. *(Server)* — `server/object_storage`
- Short of disk space, uploads go straight to S3 and reads stream uncached. *(Server)* — not asserted: needs the disk short of space; no setting fakes free space. Asserted in the `blob_cache` suite
- The cache uses half the free space above the pressure point, evicting least recently read first, never anything not yet uploaded. *(Server)* — not asserted: needs the cache filled to its share of the disk; its eviction is asserted in the `blob_cache` suite
- Queued uploads go every minute, oldest first, retrying with growing delays forever. *(Server)* — `server/object_storage`
- An upload in progress at shutdown stays queued. *(Server)* — not asserted: needs an upload caught in flight by the signal; a queued one surviving a restart is shown (`server/object_storage`)
- Outbound services are verified against Mozilla's roots plus any the operator adds. *(Server)* — `server/outbound`
- With S3, the blob cache's status is logged every pass while uploads wait or fail, and hourly otherwise. *(Operator)* — not asserted: only in part: the line is logged while an upload fails (`server/object_storage`); its hourly rhythm is not checked
- With S3, free space is never low enough to refuse an upload. *(Operator)* — not asserted: needs the disk short of space; no setting fakes free space. Asserted in the `storage` suite
- With S3, the local blob folder is a cache kept to a share of free space. *(Operator)* — not asserted: needs the cache filled to its share; asserted in the `blob_cache` suite
- Attachments stored on disk before S3 was turned on are uploaded to it. *(Operator)* — `server/object_storage`
- Files can be stored in S3 or MinIO, with signed requests. *(Operator)* — `server/object_storage`
- OPENCHIME_S3 stores attachments in S3 as an s3:// URL with key, secret, host, bucket, prefix and region, keeping blobs/ as a cache. *(Operator)* — `server/object_storage`
- A key prefix lets several servers share a bucket. *(Operator)* — `server/object_storage`
- OPENCHIME_S3_FILE reads the S3 URL from a file, keeping credentials out of the environment; setting both refuses start. *(Operator)* — `server/object_storage`
- Without S3, attachments are files in blobs/ under the data directory, logged "blob storage = local disk". *(Operator)* — `server/object_storage`
- S3 uses verified HTTPS, or plain http only with http+s3:// or a non-443 port; IPv6 endpoints work. *(Operator)* — `server/object_storage`
- An S3 TLS failure is logged as "certificate not trusted, or name mismatch". *(Operator)* — not asserted: the driver's S3 stand-in speaks plain http (http+s3://); the same failure for other outbound calls is `server/outbound`
- With S3, blobs/ is a disk cache; writes land on disk and upload in the background. *(Operator)* — `server/object_storage`
- Upload failures are logged with the retry delay; recovery is logged "reachable again". *(Operator)* — `server/object_storage`
- A blob directory newly given a store, or a different one, uploads everything it holds. *(Operator)* — `server/object_storage`
- A managed box with a prefix deletes unreferenced S3 objects daily, only when everything is healthy. *(Operator)* — not asserted: needs a managed box with S3, healthy over days; asserted in the `blob_cache` suite
- In the image, attachment storage credentials are passed in a private file, not the environment. *(Operator)* — not asserted: the image's entrypoint, checked by make dist; OPENCHIME_S3_FILE itself is `server/object_storage`

### Storage maintenance

- A stored file that fails to delete is retried by the next sweep. *(Server)* — not asserted: needs a delete that fails on local disk; asserted in the `storage` suite
- A stored file is kept while any attachment, audio, export or preview uses it. *(Server)* — not asserted: asserted in the `storage` suite, which builds every kind of use; a flow shows the plain attachment kept (`server/storage_maintenance`)
- A reclaimed file is marked with its reason before its bytes are deleted, so a crash never leaves a message pointing at nothing. *(Server)* — `server/storage_maintenance`
- A reclaimed snippet is no longer searchable; a reclaimed video takes its poster. *(Server)* — not asserted: reclaiming a snippet or video needs pressure or age, neither reachable; asserted in the `storage` suite
- Exports and previews whose original is gone are removed every pass; under pressure, the least recently used go. *(Server)* — not asserted: asserted in the `storage` suite and the `preview` suite
- Uploads never attached to a message are reclaimed after a grace period. *(Server)* — `server/storage_maintenance`
- Pictures, custom emoji and live video posters are never reclaimed. *(Server)* — not asserted: needs eviction to run, which needs pressure; asserted in the `storage` suite (test_avatars_kept)
- Storage maintenance runs every 5 minutes. *(Server)* — `server/storage_maintenance`
- Storage maintenance runs every five minutes, even when the server is idle. *(Operator)* — `server/storage_maintenance`
- Every maintenance pass removes stored files no message refers to. *(Operator)* — `server/storage_maintenance`
- Startup logs the maintenance interval, attachment age limit, eviction setting and free space. *(Operator)* — `server/storage_maintenance`
- Maintenance logs how many files it reclaimed, by reason, and the free space. *(Operator)* — `server/storage_maintenance`
- Maintenance works in batches of 64, so a store over its limits recovers without stalling. *(Operator)* — not asserted: needs more than 64 reclaimable files at once; asserted in the `storage` suite (test_batch_cap)
- No attachment is reclaimed for its age alone; attachments are kept. *(Operator)* — not asserted: shown with "Attachments never expire by age" (`server/storage_maintenance`, an attachment kept 400 days)

### Disk pressure

- Uploads are refused with STORAGE_FULL when the disk nears the space kept for the database. *(Server)* — not asserted: needs the disk short of space; no setting fakes free space. Asserted in the `storage` suite
- Previews that are used are kept longest when storage is reclaimed. *(Server)* — not asserted: needs pressure; asserted in the `storage` suite and the `preview` suite
- Exported copies nobody asks for are reclaimed first. *(Server)* — not asserted: needs pressure; asserted in the `export` suite and the `storage` suite
- Read-aloud audio nobody played is reclaimed first. *(Server)* — not asserted: needs pressure; asserted in the `storage` suite (test_renderings_first)
- Under disk pressure, read-aloud audio goes first, least recently heard first. *(Server)* — not asserted: needs pressure; asserted in the `storage` suite (test_renderings_first)
- Reclaiming starts when free space falls below 512 MiB. *(Server)* — not asserted: needs the disk short of space; asserted in the `storage` suite (test_thresholds)
- New uploads are refused below 256 MiB free, the database's reserve. *(Server)* — not asserted: needs the disk short of space; asserted in the `storage` suite (test_thresholds)
- On local disk, eviction is always on, and nothing younger than 24 hours is evicted. *(Server)* — not asserted: needs pressure; asserted in the `storage` suite (test_pressure)
- Attachments never expire by age. *(Server)* — `server/storage_maintenance`
- Pressure is handled least destructively first: reclaim orphans, evict the oldest files, then refuse uploads. *(Server)* — not asserted: needs pressure; asserted in the `storage` suite
- A filesystem that cannot be measured is treated as unconstrained. *(Server)* — not asserted: needs a filesystem statvfs fails on; asserted in the `storage` suite (test_sample)
- With S3, attachments are not evicted; only the database reserve applies. *(Server)* — not asserted: needs pressure; asserted in the `storage` suite and the `blob_cache` suite
- Old attachments are evicted only when free space is below the watermark; on local disk eviction is always on. *(Operator)* — not asserted: needs pressure; asserted in the `storage` suite (test_pressure)
- Under disk pressure the oldest files are evicted, except those younger than 24 hours. *(Operator)* — not asserted: needs pressure; asserted in the `storage` suite (test_pressure)

### Call relay

- The length of call media tokens' prefix is configurable. *(Operator)* — not asserted: a managed box's front door setting (OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX); the prefix on a token is read by the relay alone, asserted in the `netloop` suite
- Clients are told the media port in audio_advertise_port when set, otherwise the port the relay bound. *(Operator)* — not asserted: a managed box's setting; the port clients are told is asserted by the calls suite's joins (the relay's own port) and in the `netloop` suite

### Upgrades

- Each migration runs in its own transaction, so a failure leaves the last good version and a restart resumes. *(Server)* — not asserted: needs a migration that fails part-way; asserted in the `migrate` suite
- Moving the identity out of the main database is crash-safe; a fresh database beside a kept identity takes that identity. *(Server)* — not asserted: needs a database from before the identity's move; asserted in the `migrate` suite and the `dbwriter` suite
- A database written by a newer server is refused at start, naming both versions. *(Operator)* — `server/upgrades`
- An old database is scanned once at start so every message's mentions are indexed. *(Operator)* — not asserted: runs only when migrating from before schema 60; asserted in the `dbwriter` suite (test_index_mentions)
- openchimed --check-data PATH says, writing nothing, whether this server can run on that database: 0 yes, 1 unopenable, 4 newer. *(Operator)* — `server/upgrades`
- Database migrations run automatically at start; there is no separate step. *(Operator)* — `server/upgrades`
- An upgrade removed member-less DMs and duplicate DMs, keeping the oldest. *(Operator)* — not asserted: a past migration's clean-up, of databases older than any a flow can make; not asserted by any test
- An upgrade removed channels whose names clashed ignoring case, keeping the oldest. *(Operator)* — not asserted: a past migration's clean-up, of databases older than any a flow can make; not asserted by any test
- Messages imported without mentions, such as Slack exports, are indexed for mentions. *(Operator)* — not asserted: runs only when migrating from before schema 60; asserted in the `dbwriter` suite (test_index_mentions)
- Data written by a newer server refuses to start (exit 4). *(Operator)* — `server/upgrades`

### Performance

- A fast client cannot starve others on the same thread. *(Server)* — not asserted: a matter of the I/O threads' turns under load, which a flow cannot measure; asserted in the `ioloop` suite
- A slow file store cannot freeze other users. *(Server)* — not asserted: needs a store held slow while others are served, which no stand-in does; not asserted by any test
- A client uploading faster than the store is slowed by flow control. *(Server)* — not asserted: needs a store slower than the client; the connection's pause is asserted in the `ioloop` suite
- The idempotency map's retention and prune interval can be tuned. *(Operator)* — not asserted: development settings of the idempotency map, read by the `dbwriter` suite; no operator setting tunes it

### Managed workspaces

- The user cap counts only active people; removed members, visitors, agents and bots take no seat. *(Server)* — not asserted: the cap on sign-up is the signin suite's (signin/sign_up); who takes a seat is asserted in the `dbwriter` suite
- A claim is active, pending and retried, or refused for good when the ticket is spent, expired, or another workspace's. *(Server)* — `server/managed`
- A managed box claims its binding once serving, retrying for up to two minutes. *(Server)* — `server/managed`
- After a claim, push, release notes, invitations and the central certificate start at once. *(Server)* — not asserted: only in part: invitations and the certificate start at once (`server/managed`); push and release notes are asked of central only when used
- OPENCHIME_MANAGED_MAX_USERS caps registered users; 0 or less means no cap. *(Operator)* — not asserted: asserted in the signin suite's sign-up flow (signin/sign_up, a managed box capped at fifteen)
- A managed workspace's first start creates #general with a welcome topic and description naming the workspace. *(Operator)* — `server/managed`
- An existing #general is never changed by the managed welcome. *(Operator)* — `server/managed`
- The workspace name in the welcome is cut to 64 bytes. *(Operator)* — `server/managed`
- A managed box started with a one-time ticket claims its binding from central. *(Operator)* — `server/managed`
- A managed box refuses to start under a different audience from the one it stored. *(Operator)* — `server/managed`
- A managed box that moved asks central for a certificate covering both addresses during the move. *(Operator)* — not asserted: needs a managed box moved between addresses with central issuing for both; asserted in the `enroll` suite
- A box is managed when started with OPENCHIME_MANAGED_TICKET, which also needs OPENCHIME_ENROLL_URL and OPENCHIME_MANAGED_AUDIENCE. *(Operator)* — `server/managed`
- OPENCHIME_MANAGED_TICKET is the one-time claim ticket that makes a box managed. *(Operator)* — `server/managed`
- OPENCHIME_MANAGED_AUDIENCE is the audience registered with central. *(Operator)* — `server/managed`
- OPENCHIME_MANAGED_RELAY_KEY pins a relay key beneath the published ones. *(Operator)* — not asserted: the relay keys a managed box checks sign-ins with; asserted in the `relaykeys` suite and the signin suite's relay flows
- OPENCHIME_MANAGED_ADDRESS gives the address after a move; clients re-file the workspace under it. *(Operator)* — not asserted: the clients' re-filing is the workspaces suite's (workspaces/workspace_moves)
- OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT and OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX let a front door map and route call audio. *(Operator)* — not asserted: needs a front door between clients and the relay; asserted in the `netloop` suite

### Identity file

- Identity tables are recreated empty at start if lost. *(Server)* — `server/identity_file`
- The factor key is kept, imported once from its old file, or made new, but never made new while second steps sealed under a lost key remain. *(Operator)* — `server/identity_file`
- If the factor key is missing but authenticator secrets are stored, startup says so and asks for the identity to be restored. *(Operator)* — `server/identity_file`
- The server's own sign-in token issuer is made once and kept in the identity file. *(Operator)* — not asserted: shown by every restart in the signin suite signing in with the same issuer; asserted in the `dbwriter` suite
- The identity is its own file beside the database, so a replicator streams it. *(Operator)* — `server/data_directory`
- A factor key of the wrong size or unreadable is reported, and no second step passes until it is fixed. *(Operator)* — `server/identity_file`
- A factor key file readable by others is logged as a warning. *(Operator)* — `server/identity_file`
- The box's identity is kept in identity/identity.db, so the data can be reset or restored while its certificate, enrollment and keys stay. *(Operator)* — `server/data_directory`
- An old factor key is imported from factor.key in the data directory. *(Operator)* — `server/identity_file`

### First run

- The first-run setup link makes an owner only while the workspace has none. *(Server)* — `server/first_run`
- A workspace with no owner gets a one-time owner invitation. *(Operator)* — `server/first_run`
- Each start without an owner mints a new owner link; only the newest works, and none once an owner can sign in. *(Operator)* — `server/first_run`
- With no owner, a one-time setup token is printed to the log for the sign-up page. *(Operator)* — `server/first_run`

### TLS certificates

- Names already validated at the CA are not proved again. *(Server)* — not asserted: the driver's CA asks for validation on every order; asserted in the `acme` suite
- Every certificate gets a fresh key. *(Server)* — `server/tls_acme`
- A renewal names the certificate it replaces. *(Server)* — `server/tls_acme`
- The server follows the CA's suggested renewal window where offered. *(Server)* — `server/tls_acme`
- A new certificate takes effect on the live listener without a restart; until then the starting one is used. *(Server)* — `server/tls_acme`
- Renewal happens at a random point between 60% and two-thirds of the certificate's life. *(Server)* — not asserted: a draw over months; asserted in the `acme` suite (ocd_certs_window_pick)
- Where the CA suggests a window, it replaces the server's own. *(Server)* — `server/tls_acme`
- Renewal is checked hourly; failures retry after 1, 10 and 100 minutes, then daily. *(Server)* — `server/tls_refused`
- A certificate that will not load counts as a failure. *(Server)* — not asserted: needs a CA issuing a certificate the daemon cannot load; asserted in the `acme` suite
- Through central, the server asks which names it may have, then requests a certificate for them with a fresh key. *(Server)* — `server/managed`
- While central is still working, the server waits as told, 30 seconds by default. *(Server)* — not asserted: the driver's central issues at once; asserted in the `enroll` suite
- Validation connections end after the handshake. *(Server)* — not asserted: the CA's side of the handshake; asserted in the `ioloop` suite and the `acme` suite
- An ACME account is reused only with its own CA. *(Server)* — not asserted: needs a second CA; asserted in the `acme` suite
- Every connection is TLS, with no plaintext fallback. *(Server)* — `server/tls_self`
- Without a configured certificate, the server makes its own on first run and keeps it. *(Server)* — `server/tls_self`
- The server publishes its certificate's SHA-256 fingerprint. *(Server)* — not asserted: every flow's clients pin the fingerprint the daemon presents (the workspaces suite's certificate flows show it to people)
- A renewed certificate takes effect for new connections without disturbing existing ones. *(Server)* — `server/tls_acme`
- ACME TLS-ALPN-01 validation answers only the matching challenge. *(Server)* — not asserted: needs a validation for another name; asserted in the `acme` suite
- Port 443 carries both the client protocol and HTTP. *(Server)* — `server/tls_self`
- Clients can resume TLS sessions for 24 hours; a restart ends them. *(Server)* — not asserted: session tickets on the wall clock inside mbedTLS; asserted in the `tls` suite
- Operators can add trusted roots from a PEM file; if any fails to parse, none are used. *(Server)* — not asserted: only in part: added roots are trusted (`server/outbound`) and a file that is not PEM stops the start (`server/configuration`)
- The TLS certificate and key are kept in the database, so they survive a restore onto a new machine. *(Operator)* — `server/tls_self`
- The ACME account and the CA-issued certificate, with its names and expiry, are kept in the database. *(Operator)* — `server/tls_acme`
- The server gets its own certificate from any ACME CA, public or internal, by its directory URL. *(Operator)* — `server/tls_acme`
- Validation uses TLS-ALPN-01 on the port the server already serves. *(Operator)* — `server/tls_acme`
- A CA without tls-alpn-01 fails with "the CA offers no tls-alpn-01 challenge for <name>". *(Operator)* — not asserted: the driver's CA offers tls-alpn-01 alone; asserted in the `acme` suite
- A validation failure reports the name, its status and the CA's detail. *(Operator)* — `server/tls_refused`
- A certificate covers up to 16 names, comma-separated. *(Operator)* — not asserted: the driver's CA validates only names it can dial back (one); the cap is asserted in the `acme` suite
- The ACME account is created once and kept, agreeing to the CA's terms, with an optional contact email. *(Operator)* — `server/tls_acme`
- An unreadable kept account key fails with "the kept ACME account key does not parse". *(Operator)* — not asserted: asserted in the `acme` suite
- The server checks pending orders every 2 seconds by default, up to 60 times, and stops promptly on shutdown. *(Operator)* — not asserted: the driver's CA answers at once; asserted in the `acme` suite
- A CA without renewal information is reported, and issuance still works. *(Operator)* — not asserted: the driver's CA offers renewal information; asserted in the `acme` suite
- A certificate comes from ACME, or for a connected workspace, from a CA through central. *(Operator)* — `server/managed`
- When the CA asks for renewal now, the server renews at once, logs it and raises the tls.replace alert. *(Operator)* — `server/tls_acme`
- A refusal from central is not retried until restart. *(Operator)* — not asserted: asserted in the `enroll` suite; the address report's refusal is the same rule
- The tls.obtain alert is raised when a certificate cannot be obtained, and cleared on success. *(Operator)* — `server/tls_refused`
- The tls.expiring alert is raised within 7 days of expiry. *(Operator)* — not asserted: needs a certificate near expiry the CA will not renew; asserted in the `acme` suite
- Each success logs the names and expiry; each failure logs the reason. *(Operator)* — `server/tls_acme`
- Central giving no names, or refusing the certificate, is reported with its status. *(Operator)* — not asserted: asserted in the `enroll` suite
- OPENCHIME_TLS=central without enrollment refuses to start. *(Operator)* — `server/configuration`
- A self-signed certificate is made on first run and kept, so a restored box keeps its fingerprint. *(Operator)* — `server/tls_self`
- With OPENCHIME_TLS=file, the operator's own certificate is used and never stored. *(Operator)* — `server/tls_file`
- At restart, a kept certificate is presented at once if it still fits; otherwise the self-signed one is used until a new one arrives. *(Operator)* — `server/tls_acme`
- Certificate problems the server cannot fix raise alerts for owners and admins. *(Operator)* — `server/tls_refused`
- OPENCHIME_TLS defaults to central on a managed box, otherwise self. *(Operator)* — `server/tls_self`, `server/managed`
- OPENCHIME_TLS=file needs readable cert.pem and key.pem in the data directory. *(Operator)* — `server/tls_file`
- OPENCHIME_TLS is self, file, acme:<names> with optional email and directory, or central. *(Operator)* — `server/tls_file`
- ACME names must be DNS names; the directory defaults to Let's Encrypt and must be https. *(Operator)* — not asserted: only in part: a directory over http is refused (`server/tls_file`); the default directory is never contacted by a flow

### Enrollment

- The server activates by calling central and proving its key; central never calls the server. *(Server)* — `server/enrollment`
- The enrollment key, audience and state are kept. *(Operator)* — `server/enrollment`
- On first start the server makes its enrollment key and audience id. *(Operator)* — `server/enrollment`
- The server prints an oce1. enrollment code for the operator to enter on central's enrollment page. *(Operator)* — `server/enrollment`
- Activation stays pending until the operator has entered the code. *(Operator)* — `server/enrollment`
- Activation is tried once per start and logged as activated, pending or failed. *(Operator)* — `server/enrollment`
- OPENCHIME_ENROLL_URL connects the box to the OpenChime services and prints an oce1. code on first run. *(Operator)* — `server/enrollment`

### Backups

- Writes wait up to 5 seconds for a replicator's lock rather than failing. *(Operator)* — not asserted: needs a replicator holding the database's lock; the busy timeout is asserted in the `dbwriter` suite

### Central services

- Failed reports retry with growing waits for up to 15 minutes a round; a refusal stops reporting until restart. *(Server)* — not asserted: asserted in the `address_report` suite; a recorded report and its two-hourly repeat are `server/central_address`
- Queued invitations are fetched at start, then when central says or hourly, backing off up to a day on failure. *(Server)* — not asserted: only in part: fetched at start (`server/managed`); the rhythm is asserted in the `central_invites` suite
- The adopted name is dropped when central no longer lists it. *(Server)* — `server/central_address`
- Calls to central use verified HTTPS; plain http only to loopback. *(Server)* — not asserted: the driver's central is plain http on loopback; an http enrollment URL elsewhere is refused (`server/configuration`)
- Central can ask the server at /enroll-proof to prove its address, and the server signs the answer. *(Server)* — `server/central_address`
- A connected self-hosted workspace reports its address to central, at start and every 2 hours. *(Operator)* — `server/central_address`
- The log says when central recorded the address, refused it, or will try again. *(Operator)* — `server/central_address`
- A self-hosted server adopts the first name of a central-issued certificate as its address. *(Operator)* — `server/central_address`
- A box that moved to a new address gets a new certificate at boot. *(Operator)* — not asserted: needs a managed box moved between addresses; asserted in the `enroll` suite
- A TLS failure reaching central is logged with the host. *(Operator)* — not asserted: the driver's central is plain http; the same failure for other outbound calls is `server/outbound`
- The reported address is OPENCHIME_MANAGED_ADDRESS, or the first ACME name, with the port unless 443. *(Operator)* — not asserted: asserted in the `enroll` suite (ocd_enroll_address_body); the flow reports none and has central prove it (`server/central_address`)
- An address that is not a usable DNS name is rejected. *(Operator)* — not asserted: asserted in the `enroll` suite (ocd_enroll_address_body)
- An adopted address is told to clients, linked from the landing page and logged. *(Operator)* — not asserted: only in part: linked and logged (`server/central_address`); clients told is the workspaces suite's
- An adopted address is dropped, and logged, when its certificate lapses or central stops listing it. *(Operator)* — not asserted: only in part: dropped when central stops listing it (`server/central_address`); a lapse needs months
- A non-DNS address is logged and not reported; a managed box reports none. *(Operator)* — not asserted: asserted in the `enroll` suite; a managed box reporting none is `server/managed` (no address report)

### Ports

- The server serves HTTP on its TLS port, chosen by ALPN, and on a plaintext health port. *(Operator)* — `server/health_port`
- Every port listens on IPv6 and IPv4, or IPv4 alone where there is no IPv6. *(Operator)* — `server/listeners`
- A failure to listen names the call and the error. *(Operator)* — `server/exit_codes`
- OPENCHIME_PORT (8443) carries the protocol, web client, sign-in pages and call audio. *(Operator)* — `server/listeners`

### HTTP hardening

- Request heads over 8 KiB or 32 headers are refused. *(Server)* — `server/http_hardening`
- Chunked bodies, duplicate key headers and conflicting lengths are refused, against request smuggling. *(Server)* — `server/http_hardening`
- A body over the route's limit is refused with 413 before it is read. *(Server)* — `server/http_hardening`
- Unknown paths get 404 and wrong methods 405. *(Server)* — `server/http_hardening`
- Error bodies are short plain text: "bad request", "not found", "too large" and the like. *(Server)* — `server/http_hardening`
- WebSocket frames must be masked and within size limits, or the connection ends. *(Server)* — not asserted: the web client's WebSocket; asserted in the `http` suite and the `ioloop` suite
- A request must arrive whole within 10 seconds, or it gets 408. *(Server)* — `server/http_hardening`

### HTTP serving

- Static pages are served gzip-compressed when the browser accepts it. *(Server)* — `server/http_serving`
- Static pages carry ETags and answer 304 when unchanged. *(Server)* — `server/http_serving`

### Outbound connections

- The server calls out only over https, or http to loopback. *(Server)* — not asserted: only in part: an enrollment URL over http elsewhere is refused (`server/configuration`); every stand-in is on loopback
- Outbound HTTPS is verified against built-in roots plus OPENCHIME_EXTRA_CA. *(Operator)* — `server/outbound`
- A TLS failure says when the peer's certificate was not trusted. *(Operator)* — `server/outbound`
- An OPENCHIME_EXTRA_CA that is not readable PEM stops the boot. *(Operator)* — `server/configuration`
- OPENCHIME_EXTRA_CA adds trusted roots for the server's outbound connections: push, enrollment, link previews and S3. *(Operator)* — `server/outbound`

### Command line

- openchimed with no arguments starts the server; all configuration comes from the environment. *(Operator)* — `server/command_line`
- openchimed --version prints the build id and protocol version. *(Operator)* — `server/command_line`
- An unknown argument prints usage, points to the settings reference, and exits 2. *(Operator)* — `server/command_line`

### Checking configuration

- openchimed --check-config prints every setting's value and source and the mode the server would start in; exit 1 on an error. *(Operator)* — `server/checking_configuration`
- --check-config --env-file PATH checks an environment file first, naming a bad line. *(Operator)* — `server/checking_configuration`
- openchimed --config-reference prints the settings reference as Markdown. *(Operator)* — `server/checking_configuration`
- openchimed --config-env prints the packaged environment file, every setting commented at its default. *(Operator)* — `server/checking_configuration`
- Environment files take NAME=value lines, comments, optional export and quotes, with no expansion. *(Operator)* — `server/checking_configuration`
- The report shows each setting's value and source; secrets show as (set). *(Operator)* — `server/checking_configuration`

### systemd

- Once serving, the server notifies systemd with READY=1 when NOTIFY_SOCKET is set. *(Operator)* — `server/command_line`
- The service starts after the network, as a dynamic user with a private state directory. *(Operator)* — not asserted: the packaged unit file's; checked by make dist
- The service holds only the right to bind low ports, and is sandboxed. *(Operator)* — not asserted: the packaged unit file's; checked by make dist
- It restarts on failure after 5 seconds. *(Operator)* — not asserted: the packaged unit file's; checked by make dist

### Logs

- Startup logs the build id, protocol version, deployment model and workspace name. *(Operator)* — `server/logs`
- Development mode logs a prominent DEVELOPMENT MODE warning; demo mode says so. *(Operator)* — `server/logs`

### Data directory

- The data directory is created owner-only if missing; failing that, the server exits. *(Operator)* — `server/data_directory`
- OPENCHIME_DATA_DIR, /data by default and /var/lib/openchime in packages, holds the database, identity, files, certificate and summary model. *(Operator)* — not asserted: only in part: what it holds is `server/data_directory`; the defaults are the image's and the packages', checked by make dist
- The database is openchime.db, attachments are in blobs/, the certificate in cert.pem and key.pem, owner-only. *(Operator)* — `server/data_directory`
- Trailing slashes on the data directory are ignored; an over-long path refuses start. *(Operator)* — `server/data_directory`

### Configuration

- Settings meant for clients are shared read-only, lower-cased without OPENCHIME_, never secrets. *(All clients)* — `server/client_settings`
- Up to 64 read-only workspace settings are sent after sign-in. *(All clients)* — `server/client_settings`
- Every environment variable the server reads is in one registry. *(Operator)* — not asserted: a property of the settings registry's source, which no test reads
- A bad value, unknown name or setting not this box's stops the server at once, naming the variable, value and what is accepted. *(Operator)* — `server/configuration`
- An empty value counts as unset. *(Operator)* — `server/configuration`
- An unknown OPENCHIME_ name is refused with "did you mean" the nearest setting. *(Operator)* — `server/configuration`
- A removed setting is refused with "X is no longer read" and what to do instead. *(Operator)* — `server/configuration`
- OPENCHIME_DEV_ settings outside development mode refuse start. *(Operator)* — `server/configuration`
- OPENCHIME_MANAGED_ settings without OPENCHIME_MANAGED_TICKET refuse start. *(Operator)* — `server/configuration`
- Booleans accept 1/0, on/off, true/false and yes/no. *(Operator)* — `server/configuration`
- Numbers must be plain decimals within range; choices must be one of the listed words; required paths must be readable. *(Operator)* — `server/configuration`
- OPENCHIME_AUTH=relay, OPENCHIME_PUSH=on and OPENCHIME_TLS=central need OPENCHIME_ENROLL_URL. *(Operator)* — `server/configuration`
- OPENCHIME_ENROLL_URL, OPENCHIME_PUSH_URL and OPENCHIME_DEMO_TERMS_URL must be https. *(Operator)* — `server/configuration`
- The settings reference is grouped by kind, with defaults, ranges, client keys and a "No longer read" table. *(Operator)* — `server/checking_configuration`
- OPENCHIME_MODE is normal, development or demo; only development reads development settings. *(Operator)* — `server/configuration`
- openchimed --config-env writes the env file with commented defaults; only OPENCHIME_DATA_DIR is set. *(Operator)* — `server/checking_configuration`
- The env file documents every setting: workspace behaviour, media, network and access, storage and features. *(Operator)* — not asserted: only in part: the packaged env file's form is `server/checking_configuration`; what it says is documentation

### Crash reports

- A crash in the last run is reported at the next start. *(Desktop)* — not asserted: only in part: the report is written as it crashes, and a run that left none gets a post-mortem at the next start (`server/crash_reports`); nothing is shown on screen
- On Linux, a crash writes crash-<pid>.txt to the data directory with the signal, address, state and backtrace. *(Desktop)* — `server/crash_reports`
- On Windows, a crash writes crash-<pid>.txt and a minidump without data. *(Desktop)* — not asserted: the Windows client is not in the nightly
- Crash reports include the last 64 actions, the view and sign-in state. *(Desktop)* — `server/crash_reports`
- A run that ended without a clean exit or crash report leaves postmortem-<pid>.txt at the next start. *(Desktop)* — `server/crash_reports`
- In the browser, crashes go to the console; no tray, autostart, link scheme, sounds or idle time. *(Web)* — not tested: the browser client is not in the nightly yet
- A tool turns a Windows crash address into function, file and line. *(Build)* — not tested: a build behaviour, checked by the build and the release

### Alerts

- Alerts list failures newest first, with "still failing" or "stopped", count, age and "not acknowledged". *(Desktop)* — `server/alerts_app`
- Summary: "N not acknowledged · M still failing". *(Desktop)* — `server/alerts_app`
- Acknowledge, per alert or all. *(Desktop)* — `server/alerts_app`
- Empty: "Nothing has failed that needs a person." *(Desktop)* — `server/alerts_app`
- Admin carries a red warning while a failure is unacknowledged, amber while one still holds. *(Desktop)* — `server/alerts_app`
- Admins see "⚠ N alerts" or "⚠ N ongoing". *(Terminal)* — not tested: the terminal client is not in the nightly yet
- Alerts: a acknowledges one, A all. *(Terminal)* — not tested: the terminal client is not in the nightly yet

### Web client

- The server carries the web client inside it. *(Server)* — `server/http_serving`

### Database

- SQLite is built with full-text search and without extension loading. *(Server)* — not asserted: only in part: full-text search is every search flow; extension loading is a build option no client can reach

### Replication

- First boot with an empty replica starts replicating. *(Operator)* — not asserted: the image's entrypoint with Litestream; checked by make dist
- An empty volume restores database and identity, keeping the same certificate. *(Operator)* — not asserted: the image's entrypoint with Litestream; checked by make dist
- Data can begin again under a new prefix, keeping identity. *(Operator)* — not asserted: the image's entrypoint with Litestream; checked by make dist
- Restoring to a time with no copy exits 3; a wrong secret fails; neither creates a database. *(Operator)* — not asserted: the image's entrypoint with Litestream; checked by make dist
- Replication without an identity prefix or endpoint is refused (exit 1). *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- In the image the server does not run as root, and takes over a volume an earlier image wrote as root. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- The image's health check asks `/healthz`. *(Operator)* — not asserted: the image's; checked by make dist
- Without replica files the server runs without replication. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- Replication is set by six files in /etc/openchime: replica-endpoint, -bucket, -prefix, -identity-prefix, -accesskey, -secretkey. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- Optional: replica-restore-at, replica-restore-from, replica-blob-prefix. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- Settings are validated; the identity and data prefixes must differ; mistakes exit 1. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- Identity is kept in its own database. *(Operator)* — not asserted: the daemon's side is `server/data_directory` (identity/identity.db); its replication is the image's, checked by make dist
- Replication syncs every 60 seconds, with daily snapshots kept 14 days. *(Operator)* — not asserted: Litestream's configuration in the image; checked by make dist
- An empty volume restores identity, then the database, with a full integrity check; a failed restore stops with exit 3. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- Boot reports stable tokens: replica=misconfigured, identity-restore=ok, empty or failed, restore=failed, data=too-new. *(Operator)* — not asserted: the image's entrypoint; checked by make dist
- The server runs under Litestream without its credentials in its environment. *(Operator)* — not asserted: the image's entrypoint; checked by make dist

## Packaging, installing and releasing

*Not in the nightly: `make dist` builds and checks what ships, and the release-candidate and release check the rest.*

### Linux packages

- The packaged environment file sets OPENCHIME_DATA_DIR=/var/lib/openchime, comments the rest at their defaults, and survives upgrades. *(Operator)*
- The .deb installs /usr/bin/openchimed, speech and web data, and the systemd unit. *(Operator)*
- /etc/openchime/openchimed.env is private and kept on upgrade. *(Operator)*
- Packages carry the copyright file and checksums for verification. *(Operator)*
- Installing checks the configuration and prints any problem. *(Operator)*
- Installing starts the service; upgrading restarts it; removing stops it. *(Operator)*
- First install says the setup token is in the service's journal (journalctl -u openchimed), and that the port is 8443. *(Operator)*
- Purging never deletes /var/lib/openchime, and says how. *(Operator)*
- The .rpm lists AGPL-3.0-or-later and the bundled licences. *(Operator)*
- The tarball carries binary, data, unit, env file and COPYRIGHT. *(Operator)*
- The install script needs root, keeps an existing env file, and starts the service under systemd. *(Operator)*
- The tarball's README covers install, glibc, removal and checksums. *(Operator)*
- Archives are reproducible, with a .sha256 beside them. *(Operator)*
- make dist PART=packages builds the server's .deb, .rpm and tarball for x86_64 and arm64. *(Build)*
- The server runs on glibc 2.39 or later; older systems run the container image. *(Build)*
- Release builds carry no test or harness hooks. *(Build)*
- The .deb, .rpm and tarball carry the identical binary. *(Build)*
- Each release binary speaks a sentence and hears it back before shipping. *(Build)*
- The .deb is installed and the systemd unit verified before shipping. *(Build)*

### Windows

- openchime.exe carries the icon and version information. *(Desktop)*
- The app's identity matches its Start-menu shortcut. *(Desktop)*
- OpenChime keeps its Start-menu shortcut correct, and its icon even from a network path. *(Desktop)*
- Binaries carry company and product "OpenChime", version 1.0.<build>.0 and "build <commit>". *(Desktop)*
- openchime-tui.exe carries version information. *(Terminal)*
- The terminal client runs natively on Windows 10 or later with UTF-8 output. *(Terminal)*
- The Windows installer is openchime-<v>-windows-x64-setup.exe, installing per user to %LOCALAPPDATA%\Programs\OpenChime without elevation. *(Operator)*
- It runs on x64 and ARM64 (under emulation) only. *(Operator)*
- The installer closes a running copy and removes an earlier Inno Setup install. *(Operator)*
- It adds a Start-menu shortcut, the openchime:// handler and an uninstall entry. *(Operator)*
- Options: desktop shortcut (on), start at sign-in (off), terminal client on PATH (off). *(Operator)*
- Uninstalling keeps saved sign-ins and preferences. *(Operator)*
- The finish page offers "Launch OpenChime". *(Operator)*
- An MSIX for the Store needs Windows 10 1809, with the terminal client as openchime-tui.exe. *(Operator)*
- Windows versions are 1.0.<release>.0. *(Operator)*
- Windows binaries are signed with Azure Trusted Signing when configured, else shipped unsigned with a warning; the MSIX is left for the Store to sign. *(Operator)*
- Windows clients are cross-compiled and statically linked, reproducibly, for Windows 7 and later. *(Build)*
- Debug information is kept beside the .exe. *(Build)*

### Linux client

- The application ID io.openchime.OpenChime groups windows under the installed entry. *(Desktop)*
- The client .deb installs /usr/bin/openchime with a desktop entry, metainfo and icons. *(Operator)*
- The client .deb and .rpm depend on freetype, harfbuzz, fontconfig, PipeWire, GLib and libsecret. *(Operator)*
- The desktop entry opens openchime:// links, under Network, Chat and InstantMessaging. *(Operator)*
- AppStream metadata declares AGPL-3.0-or-later and an OARS 1.1 rating. *(Operator)*
- The client runs on glibc 2.39 or later. *(Operator)*
- The desktop client is built against distro libraries and against the Freedesktop SDK. *(Build)*
- Before shipping, the desktop entry and metainfo validate, dependencies cover every library, and --version answers. *(Build)*

### Licences

- Icons are 47 vector icons from Lucide (ISC), scaling to any size. *(Desktop)*
- The licence tool assembles the AGPL header and every third-party licence, refusing if one is missing. *(Build)*

### Container image

- The image holds openchimed, speech and web data, Litestream and CA roots. *(Operator)*
- Defaults: data in /data, health on 8080, chat on 8443 TCP and UDP. *(Operator)*
- Arguments pass to the server. *(Operator)*
- Images are tagged :N, :latest and :rc by digest. *(Operator)*
- The image is built per architecture without emulation, on debian:trixie-slim. *(Build)*
- Before shipping, the image must answer /healthz within 60 seconds and pass replication and restore scenarios. *(Build)*

### Flatpak

- The client ships as a Flatpak bundle io.openchime.OpenChime, using Flathub for its runtime. *(Operator)*
- The Flatpak sandbox allows Wayland (X11 fallback), network, PipeWire, portals, notifications, the tray, accessibility and the secrets service. *(Operator)*
- The Flatpak repository is signed, with .flatpakrepo and .flatpakref files; resign repairs unsigned commits. *(Operator)*
- Before shipping, the Flatpak runs on its pinned runtime. *(Build)*

### Repositories

- Signed apt, rpm and Flatpak repositories are published to a primary and a mirror bucket, with the signing key and openchime.repo. *(Operator)*
- The apt suite is stable, for amd64 and arm64, with signed Release and InRelease; rpm packages and metadata are signed. *(Operator)*
- apt and rpm repositories update incrementally and never delete. *(Build)*
- Publishing refuses inconsistent indexes or a duplicate version, reconciles the mirror, and uploads the signed index last. *(Build)*
- Verification counts each package and checks every signature and hash. *(Build)*

## Building, testing and contributing

*Not in the nightly: these are the build, the suites and the release themselves.*

### Development mode

- OPENCHIME_DEV_* settings work only with OPENCHIME_MODE=development. *(All clients)*
- Development mode stores sign-ins under "openchime-dev", never touching your own. *(All clients)*
- A development server tells the page so, enabling development inputs. *(Web)*
- ?env=NAME=value works only from a development-mode server. *(Web)*
- Development mode may change the per-address connection cap; 0 removes it. *(Operator)*
- OPENCHIME_DEV_LOOPBACK makes a development server listen on 127.0.0.1 only. *(Operator)*
- OPENCHIME_DEV_SEND_RATE changes the send limit in development; 0 removes it. *(Operator)*
- In development, the health port also serves /ws in the clear. *(Operator)*
- OPENCHIME_DEV_LOOPBACK listens on 127.0.0.1 only. *(Operator)*
- OPENCHIME_DEV_USERS makes test accounts at start, as name:password[:role], never overwriting a password. *(Operator)*
- With OPENCHIME_DEV_LOOPBACK, the call relay also binds 127.0.0.1 only. *(Operator)*
- Development mode may enrol only with a loopback test service. *(Operator)*
- Outside development mode, development-only values are fixed regardless of settings. *(Operator)*
- Development settings shrink file pages and call size, and change send and connection limits, for tests. *(Operator)*

### Model data

- openchimed --tts-manifest and --stt-manifest write the read-aloud and voice-input data manifests. *(Build)*
- openchimed --voice-pack, --recognizer-pack and --summary-pack build the model data files from published models, in every build. *(Build)*
- openchimed --tts-pack, --stt-check and --sum-check run the speech and summary models' tools and checks. *(Build)*
- --tts-pack ipa converts the CMU dictionary to IPA. *(Build)*
- --tts-pack lexicon and guesser pack pronunciation data. *(Build)*
- --tts-pack word and text print how words and sentences are pronounced, and where each came from. *(Build)*
- --tts-pack say speaks text exactly as the server does, to a WAV. *(Build)*
- --tts-pack parity checks the voice model against reference renders and fails on any mismatch. *(Build)*
- --tts-pack bench measures render speed and peak memory, or each layer's time. *(Build)*
- --stt-check parity checks the recognizer against reference fixtures and fails on mismatch. *(Build)*
- --stt-check bench measures recognition speed and memory; hear prints one raw recording's words. *(Build)*
- --sum-check parity checks the model against reference outputs. *(Build)*
- --sum-check kl checks the quantised model is no worse than a standard baseline. *(Build)*
- --sum-check bench reports speed and peak memory, failing above 2500 MB. *(Build)*
- --sum-check tokenizer extracts the tokenizer alone. *(Build)*
- --sum-check exits 0 when the check holds, 1 when not, 2 on bad input. *(Build)*
- Packing refuses language tags over 15 characters rather than cutting them. *(Build)*
- Packing a lexicon lowercases words, skips comments and over-long entries, refuses malformed lines and keeps the first of duplicates. *(Build)*
- Packing a guesser reads a Phonetisaurus ARPA model and checks its counts. *(Build)*
- The CMU dictionary is converted to American English IPA. *(Build)*
- --voice-pack builds voice.bin from the published model and voices with no outside library, the same bytes on every machine. *(Build)*
- --voice-pack checks every tensor, operator setting and constant against what the engine expects, refusing anything unknown by name. *(Build)*
- --voice-pack refuses a voices archive that is compressed or not exactly the eight voices, and anything that is not an ONNX model. *(Build)*
- voice.bin records the SHA-256 of its sources. *(Build)*
- Model data files are written through a temporary file and renamed into place; failure leaves nothing. *(Build)*
- The pack tools report what they wrote, or the reason and exit 1. *(Build)*
- --recognizer-pack DIR OUT builds recognizer.bin from the published model's graphs, tokenizer and configuration. *(Build)*
- --recognizer-pack --list prints each graph's inputs, outputs, constants and nodes. *(Build)*
- --recognizer-pack bounds-checks every offset, so a damaged or hostile file is refused. *(Build)*
- --recognizer-pack refuses dimensions, weights, settings or constants the engine does not expect, naming them. *(Build)*
- A grammar that does not parse is refused with the reason and where. *(Build)*
- --summary-pack DIR OUT builds summary.bin from Qwen's published files; --full writes it unquantised for checks. *(Build)*
- --summary-pack with wrong arguments prints its usage and exits 2. *(Build)*
- Feed-forward weights are quantised to 4 bits and the rest to 6, using ggml's reference algorithms. *(Build)*
- Only the text model is converted; vision and extra prediction layers are skipped. *(Build)*
- --summary-pack refuses a configuration, tokenizer or weight file that is not the expected Qwen3.5 text model, naming the problem. *(Build)*
- Conversion holds one row at a time, so it needs little memory. *(Build)*
- Conversion can be stopped between tensors. *(Build)*
- The speech-sources tool's fetch downloads and checks the voice and recognizer sources; its check verifies a copy. *(Build)*
- The read-aloud data tool's check rebuilds the lexicon and compares it; its install copies it in. *(Build)*

### Test settings

- Development settings give clients synthetic or denied microphones, cameras and screens, echo, shorter video caps, call timers and a DNS suffix. *(All clients)*
- OPENCHIME_DEV_CALL_TIMERS shortens call timers for tests. *(All clients)*
- OPENCHIME_DEV_AUDIO=synthetic gives tone devices; mic-denied refuses the microphone; OPENCHIME_DEV_MIC_ECHO and OPENCHIME_DEV_MIC_LEAD_MS shape it. *(All clients)*
- OPENCHIME_DEV_CAPTURE=synthetic, synthetic-camera or denied, and OPENCHIME_DEV_SCREEN_GONE_MS, give test sources. *(All clients)*
- OPENCHIME_DEV_VIDEO_CAP_MS overrides the five-minute cap. *(All clients)*

### Summary evaluation

- An evaluation tool traces every model call and builds spans directly, varying chunk size and gap. *(Build)*

### Portability

- Read-aloud, voice input and summaries share plain-C kernels with no dependencies, building anywhere a C compiler does. *(Build)*
- Results are bit-identical on every machine. *(Build)*

### Emoji catalogue

- The catalogue is capped at 1024; the build fails past that. *(Build)*

### Testing

- A test build runs headless, driven by automation ids, keys, settings, a fixed clock and screenshots. *(Build)*
- ThreadSanitizer and AddressSanitizer builds are available. *(Build)*
- make test builds and runs the tests and records the tree as tested; every pull request runs it. *(Build)*
- Test suites are found by folder. *(Build)*
- make test-rc runs the release-candidate's suite: the tests, the conversation test against recorded frames, every fuzz harness over its known inputs, and the threaded suites under ThreadSanitizer for at most 180 seconds. *(Build)*
- make test-nightly runs five hours of fuzzing a harness and both sanitizer passes; SHARD=list names the shards, SHARD=<shard> runs one. *(Build)*
- make test-baseline records new frames and writes their manifest. *(Build)*
- build/fuzz-seeds generates seed corpora. *(Build)*
- The sanitizer tool runs the suite under ThreadSanitizer, or AddressSanitizer with leak checks, recording the report. *(Build)*
- The nightly runs on the public repository, from main, gating nothing: one job a shard, each fuzz harness for five hours. *(Build)*
- The nightly keeps corpus and history 90 days and uploads findings only sealed. *(Build)*
- The recorded frames and their manifest are kept in the bucket, never in the repository; the release-candidate fetches the capture of its commit or its newest captured ancestor. *(Build)*

### Diagnostics

- ?stats shows the statistics overlay. *(Web)*

### Building

- make with no goal runs make build. *(Build)*
- Goals: build, test, test-rc, test-nightly, baseline, clean, dist PART=, build-server, build-tui, build-gui, build-web, or any single output. *(Build)*
- One build runs per machine at a time; others wait. *(Build)*
- Parallel jobs default to the lower of CPUs and GiB of RAM; -jN overrides. *(Build)*
- Switches: ARCH, PART, PKG_VERSION, OC_BUILD_ID, OC_BUILD_NUM, SHARD. *(Build)*
- Everything compiles as C11 with warnings as errors. *(Build)*
- The build id is compiled in, "dev" when unset; changing it or the compiler flags rebuilds what depends on them. *(Build)*
- A missing system package is named before compiling: gio-2.0, libsecret-1, libpipewire-0.3, freetype2, harfbuzz, fontconfig. *(Build)*
- make clean removes build/ but keeps fetched dependencies and speech data. *(Build)*
- make build-server builds build/openchimed and the speech data manifests. *(Build)*
- make build-tui builds the terminal client for Linux and Windows; make build-gui the desktop client. *(Build)*
- make build also builds the web client, harness copies, tests, nightly and fuzzing binaries, and records the tree as built. *(Build)*
- make build/manual/<name> and build/tools/<name> build single tools. *(Build)*
- make build-web builds the web client: openchime.js, openchime.wasm and openchime.html, with a reproducible gzipped copy. *(Build)*
- Emscripten 6.0.13 is fetched into build/deps, about 400 MB. *(Build)*
- Speech and model code gives identical results on x86 and arm64. *(Build)*
- Test hooks are compiled only into test, nightly, sanitizer and fuzz builds; the harness only into its own. *(Build)*
- Toolchains and libraries are fetched pinned by version and SHA-256: llvm-mingw, mbedTLS 3.6.7, libjpeg-turbo, libspng, libwebp, libvpx, Opus, SpeexDSP, libavc, LAME, SDL3, Emscripten. *(Build)*
- The Linux build needs both Wayland and X11 support. *(Build)*
- arm64 is cross-built against a pinned Ubuntu 24.04 sysroot. *(Build)*
- Flatpak builds use a pinned Freedesktop SDK 26.08. *(Build)*

### Releases

- Signing and packaging tools are pinned: jsign 7.6, makemsix, NSIS WinShell, rclone v1.76.0. *(Build)*
- The CA-roots tool refreshes the CA bundle from a pinned, checked source. *(Build)*
- A release candidate is cut by hand on staging's tip, one per commit, refusing a commit already released or one main cannot take. *(Build)*
- The candidate scans attribution since the last release; commit policy only warns. *(Build)*
- The candidate runs make build and make test, failing if anything is written outside build/. *(Build)*
- The candidate builds and checks the Linux client, server packages, images and Windows clients for both architectures. *(Build)*
- Missing release credentials are reported, never failing the candidate. *(Build)*
- A signed manifest lists every file's checksum and the image digests; builds are stored with the manifest last. *(Build)*
- Stored builds older than 30 days that no release names are pruned. *(Build)*
- Publishing re-verifies the stored build, tags release-N-rcK, and marks earlier candidates superseded. *(Build)*
- Candidates are copied to the public repository. *(Build)*
- A release is made only from a published candidate tag, refusing missing credentials before reserving a number. *(Build)*
- The number is checked, then reserved as release-N before packaging; numbers are never reused. *(Build)*
- A release publishes the candidate's packages as they are, without compiling or testing. *(Build)*
- main moves to the Release N snapshot, fast-forward only. *(Build)*
- The GitHub release carries tarballs, checksums, Flatpak bundles, the Windows installer and symbols, stating signing status. *(Build)*
- A release summarises its six channels and smoke-tests what it published. *(Build)*
- Shipped issues are closed and sent to the control plane for release notes, never failing the release. *(Build)*
- Candidate prereleases are removed, and everything is copied to the public repository. *(Build)*
- main is a line of Release and Documentation snapshots. *(Build)*
- A release cannot go backwards. *(Build)*
- Promoted documentation is carried onto a release; settings main lacks are skipped. *(Build)*
- The release's tools list, close and report shipped issues. *(Build)*
- The release waits up to 600 seconds for its signed indexes to be served. *(Build)*
- Smoke tests install from apt on Ubuntu 24.04 and dnf on Rocky Linux 9 and 10, add the Flatpak remote, pull the image and verify every index. *(Build)*
- Promote, by hand, snapshots documentation-only commits onto main and the public repository. *(Build)*

### Contributing

- The pre-push hook refuses a branch not built and tested, except documentation-only changes. *(Build)*
- The hook refuses a subject the policy would. *(Build)*
- Enable hooks once with git config core.hooksPath .githooks. *(Build)*
- Commits and tags with banned attribution are refused. *(Build)*
- Pushes may not contain merge commits; a commit has a subject only, optionally a sign-off. *(Build)*
- Subjects read "OC-<n>: Capitalised description", at most 72 characters with the PR number. *(Build)*
- A change touching only Markdown or docs/ counts as documentation-only. *(Build)*
- Tracked files may not reference issues, even across a line break. *(Build)*
- The tree layout must match the documented structure. *(Build)*
- Pull requests into staging are checked for attribution, issue references, tree layout, the title rule and an empty body. *(Build)*
- A pull request's OC-<n> must be an open issue. *(Build)*

### Manual tools

- The capacity benchmark measures memory per idle connection and message latency at 50, 100 and 200 connections. *(Build)*
- demo_client exercises push tokens, sending, replies, summaries, speech, push-to-talk and single sign-on. *(Build)*
- s3_smoke tests real S3 round trips. *(Build)*
- A tool compares pinned and latest toolchains. *(Build)*
- web/serve serves build/web on 127.0.0.1:8765 with the isolation headers. *(Build)*

### Fuzzing

- The nightly fuzzing replays past crashes, then fuzzes on every core, keeping the grown corpus for the next night. *(Build)*
- Findings are kept private, sealed to the project's key in a fixed-size file. *(Build)*
- Seed corpora cover every harness: frames, HTTP, JSON, CBOR, tokens, WebAuthn, Noise, ratchet, SFrame, HPKE, images. *(Build)*
- The nightly restores corpus and history, and requires its recorded frames. *(Build)*
- New findings are grouped and filed as a "Security issue" with a draft advisory holding the details. *(Build)*
- Filing fails if the newest nightly record is over two days old. *(Build)*
- A private daily job unseals and files the findings. *(Build)*

### CI

- Network commands in CI retry on transport failures only, never on a real refusal. *(Build)*
