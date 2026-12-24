# Upgrading

For operators: how a version is named, how to upgrade, and what an upgrade
changes that an operator has to know about. Installing is in the
[INSTALLING.md](./INSTALLING.md); every setting is in
[CONFIG.md](./CONFIG.md).

## Versions: a build id and a release number

A build is identified by its **build id**: the short commit it was built from
(`ce31d6d`). It is compiled into the daemon, the web client the daemon serves
and the Windows clients, and it is what `openchimed --version`, the startup
log, `openchime-tui --version`, the Windows file properties (ProductVersion
`build ce31d6d`) and the GUI's About OpenChime report. About shows the
daemon's too, which the daemon sends each client at sign-in ([PROTOCOL.md](./PROTOCOL.md)
`SERVER_BUILD`). A daemon built from source without one reports `dev`.

A **release number** is a label given to one build id when it is released:
`release-1` is build `ce31d6d`. It appears only where a growing version is
required: the deb and rpm versions and filenames, the tarball and installer
filenames, the installer's version, the `release-N` tag and the GitHub
release, whose notes name the build id. Nothing about a release number is in
a binary; the tag on the commit maps one to the other. The number is a plain
integer and only grows.

## How to upgrade

- **apt / dnf:** `sudo apt update && sudo apt install openchimed`, or
  `sudo dnf upgrade openchimed`. The package keeps
  `/etc/openchime/openchimed.env`, checks it (below), and restarts the daemon
  if it was running. If the check printed anything, fix it and run
  `systemctl restart openchimed`.
- **Tarball:** run the new tarball's `install.sh`; it keeps an existing
  `/etc/openchime/openchimed.env` and writes the new default beside it as
  `openchimed.env.new`. It neither checks the settings nor restarts a running
  daemon: run the check below, then `systemctl restart openchimed`.
- **Container image:** build the new release's image from its tarball ([INSTALLING.md](./INSTALLING.md),
  "Container") and start it on the same volume.
- **Clients:** the web client is the daemon's own and updates with it. On
  Windows, run the newer release's `-setup.exe` over the old one. The terminal
  client built from source is rebuilt from the new release's source.

The daemon applies its own database migrations at start ([SCHEMA.md](./SCHEMA.md) §1,
"The migration mechanism"). Take a backup first (below): a migrated database
cannot be opened by an older daemon.

## From a package to the container image

The packages and the tarball need glibc 2.39: Ubuntu 24.04, Debian 13
(trixie), Fedora 40, RHEL 10 or newer ([INSTALLING.md](./INSTALLING.md)). On
an older system (Ubuntu 22.04, Debian 12, RHEL 9 and the like) apt and dnf
refuse the new package and keep the installed one, and a new tarball's
daemon does not start. Move to the container image, which carries its own
glibc, or move the machine to a supported release.

To move to the image, on the same machine:

1. Stop the daemon and take a backup (below): `systemctl stop openchimed`,
   then copy `/var/lib/openchime` whole.
2. Build the new release's image ([INSTALLING.md](./INSTALLING.md), "Container").
3. Give it the data: a host directory in place of a volume,
   `-v /var/lib/openchime:/data`, or a new volume with the directory's
   contents copied in. The container takes the files over for its own
   account at the first start.
4. Carry the settings across: copy `/etc/openchime/openchimed.env` to your
   own `openchime.env` and delete its `OPENCHIME_DATA_DIR` line, which would
   move the data off `/data`; pass it with `--env-file openchime.env`. A
   secret named by path (`secret_file`, `OPENCHIME_S3_FILE`) must be mounted
   into the container at that path.
5. Start the container with the same ports, check `/healthz` and sign in,
   then disable the package's unit (`systemctl disable openchimed`) or remove
   the package (`apt remove openchimed`, `dnf remove openchimed`), which
   leaves `/var/lib/openchime` in place.

## Backing up

Everything the daemon keeps is in its data directory (`/var/lib/openchime` for
the packages, `/data` in the image): `openchime.db`, `identity/identity.db`,
`blobs/` (unless attachments are kept in S3), and `cert.pem`/`key.pem`. Back
the two databases up together: `identity/identity.db` holds the box's identity
(ARCH-66b): its certificates and key, the enrollment with central, the local
issuer and the second-step key. A copy of `openchime.db` restored without it
brings back the messages, but the daemon begins a new identity, and accounts
with a second step cannot sign in until the identity is restored. For a
consistent copy, stop the daemon (`systemctl stop openchimed`), copy the whole
directory, and start it again;
or, live, copy each database with `sqlite3 <db> ".backup <copy>"` and the rest
of the directory beside them. Keep the copy taken before an upgrade until you
are sure you will not go back.

An image that replicates ([CONFIG.md](./CONFIG.md) "Replication, for the image only") also
copies its databases to S3; it needs all six `replica-*` files, `replica-endpoint`
and `replica-identity-prefix` among them, and stops the boot as misconfigured
(`entrypoint: replica=misconfigured`) with only some.

## Before restarting: check the settings

The daemon is strict about its settings ([CONFIG.md](./CONFIG.md)): an unknown `OPENCHIME_*`
name, one that was a setting once ([CONFIG.md](./CONFIG.md) "No longer read"), or a
value that does not parse or is out of its range stops it, rather than letting
it run with a setting it misread. A box upgraded with an old environment file
can therefore fail to come up, by design. The packages run

    openchimed --check-config --env-file /etc/openchime/openchimed.env

on install and print what the new daemon would refuse; run the same yourself
after editing the file, before restarting.

## Push has its own switch

`OPENCHIME_PUSH=on` turns mobile push on, through the OpenChime services at the
connection's origin (`OPENCHIME_ENROLL_URL`), like the other services
([CONFIG.md](./CONFIG.md) "The OpenChime services"). A box that already sets
`OPENCHIME_PUSH_URL` needs no change: set alone it still turns push on, and
beside `OPENCHIME_PUSH=on` it names where push goes.

## The OpenChime services have their own address

A box connected to the OpenChime services reaches them at the OpenChime API's
origin, and every request it makes is under `/v1/workspace/` there: enrollment,
the address report, invitation mail, push, certificates through central, the
sign-in relay (whose issuer is now `<origin>/v1/workspace/oidc`) and release
notes. Set

    OPENCHIME_ENROLL_URL=https://api.openchime.io

before restarting on this release. A box still naming `https://openchime.io`
cannot reach the services: nothing answers the old paths there. A box that is
not connected (no `OPENCHIME_ENROLL_URL`) needs no change; its clients' What's
new offers the release's page instead of the notes.

The package repositories have moved with the services, to
`https://api.openchime.io/v1/public/releases/dist/`; nothing is served at
`https://openchime.io/dist/` any more. On Debian and Ubuntu, change the `deb`
line in `/etc/apt/sources.list.d/openchime.list` to
`https://api.openchime.io/v1/public/releases/dist/apt stable main`; on RHEL and
Fedora, fetch `openchime.repo` again from the new address
([INSTALLING.md](./INSTALLING.md)). The signing key is the same.

## Nothing that ships runs in development mode

There is one build, and the tests run the binary that ships; what keeps a
deployment ordinary is `OPENCHIME_MODE`, which defaults to `normal`
([CONFIG.md](./CONFIG.md) "Mode"). A development input in a deployment's environment stops
the daemon.
