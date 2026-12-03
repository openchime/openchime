# Developing OpenChime

Building the daemon and the clients from source, and running them on this
machine. The process for a change — branches, commits, the suite before
every push — is [CONTRIBUTING.md](./CONTRIBUTING.md); the suites are
[TESTING.md](./TESTING.md).

## Building

```
make build      # everything (a bare `make`): the daemon, the web, Linux and Windows clients, the tests
make test       # the test suite, before every push (TESTING.md)
make build-daemon, make build-tui, make build-gui, make build-web   # one part
make <file>     # that file and what it needs, e.g. make build/openchimed
```

The commands and their switches are [MAKE.md](../MAKE.md); the layout they
build is [STRUCTURE.md](../STRUCTURE.md). Everything the build writes is
under `build/`: `build/openchimed` with its data beside it (`build/tts/`,
`build/stt/`, `build/web/`), `build/openchime-tui`, `build/openchime-gui`,
`build/openchime.exe` and `build/openchime-tui.exe`, the test binaries and the
harnesses. There is one configuration: every feature and every client, as
many compiles at once as the machine's CPUs and memory allow ([TESTING.md](./TESTING.md),
"One build at a time").

It needs a C toolchain, Python 3, CMake 3.28+, a C++17 compiler, nasm, xz and
curl with network access on the first build: the vendored libraries are built
once into `build/deps/`, and Emscripten (the web client) and llvm-mingw (the
Windows clients) are fetched pinned (`tools/make/deps.mk`). Python 3
generates the sources the daemon embeds (its web page, password list and
font). The Linux clients and the suites need the Linux GUI's development
packages -- FreeType, HarfBuzz, fontconfig, GLib, libsecret, libpipewire, the
X11, Wayland, xkbcommon, EGL, OpenGL and libdecor headers -- with the DejaVu
fonts, `dbus-run-session`, `pipewire` and `wireplumber` ("The Linux GUI",
below); and `ffprobe` (`ffmpeg`). [TESTING.md](./TESTING.md)
§1, "Prerequisites", is the whole list. `make build-daemon` needs none of the
desktop's packages. The speech models are committed.

`make build OC_BUILD_ID=<commit>` stamps the build id into `openchimed
--version` and the clients; an unstamped build reports `dev`. There is one
build: the tests and the demo scripts run it with
`OPENCHIME_MODE=development`, which a deployment never sets ([CONFIG.md](./CONFIG.md),
"Mode"). `make dist`, which builds and checks what a release ships -- the
daemon for `ARCH=x86_64` or `aarch64` with gcc 12, stripped -- runs in the
release-candidate, and here with its tools installed ([TESTING.md](./TESTING.md) §1).

To build the distributable packages from an already-built binary:

```sh
tools/packaging/build_deb.sh     <version> amd64 build/openchimed build/dist
tools/packaging/build_rpm.sh     <version> amd64 build/openchimed build/dist   # needs rpmbuild
tools/packaging/build_tarball.sh <version> amd64 build/openchimed build/dist
```

Note the release binaries are built on **Ubuntu 22.04**, with its own gcc 12,
because a binary linked against a newer glibc will not start on an older one:
built there, they need glibc 2.35 at most, the oldest supported. The arm64
daemon comes off the same x86 runner, cross-compiled with Ubuntu's
`aarch64-linux-gnu-gcc-12` against Ubuntu 22.04's arm64 glibc (`make dist ARCH=aarch64`).
gcc 12 rather than the release's default gcc 11, which leaves read-aloud's
kernels unvectorised and about five times slower.
`make dist PART=packages` asserts the result rather than trusting it: if the built binary
needs a symbol above `GLIBC_2.35`, the build fails. A binary built on a newer
machine, this one say, links and runs there and is refused by that check. Linux runners build everything, the Windows installer and MSIX
included (NSIS and makemsix, signed with jsign when configured); nothing in the
pipeline uses Docker or Windows.

## The clients

The client ([CLIENT.md](./CLIENT.md)) is **one shared C app-core under one
portable graphical client and a terminal client** (the tdlib model, ARCH-74). The app-core
(`libs/ocapp/src/oca/`) is frontend-agnostic — it links the daemon's exact
wire code (`libs/ocwire/`), owns the network thread and the view-model, and is driven headlessly
by `make test` (`tests/test/client_core.c`).

The **web client** ([`WEB.md`](./WEB.md)) is the same graphical client -- one
portable application over its platform's sources (`libs/ocgui/src/ocg/`,
`platform.web.c`) -- compiled for the browser with Emscripten, with text
through a canvas backend and the protocol inside a WebSocket. **The daemon
serves it**: open the workspace's address in a browser, sign in on the daemon's
own page, and the client is there -- the page and loader are compiled into the
daemon and the wasm ships beside it, so a daemon always serves the client that
matches it. Building the web client needs Emscripten, which make fetches
pinned; `make build-web` builds it alone, into `build/web/`.

One frontend is a **TUI** (`make build/openchime-tui`, built on the in-tree `tuikit`
toolbox over termbox2 + utf8proc, ARCH-83), built on the host like the daemon and
also shipping on Windows (ARCH-81). It is menu- and screen-driven — panels, context
menus, dialogs, and a Ctrl+K command palette; there are no slash commands. It
covers live messaging with history backfill, reactions, edit/delete, typing,
threads, search, channel + DM management, roster + presence, who-reacted,
notification prefs + DND, admin (roles/invite/remove), webhooks, attachments,
storage and audit overlays, multiple workspaces, and logout. The app-core **writes nothing to disk** (ARCH-88/REQ-201): one credential per
workspace in the OS credential store carries the session token, the TOFU pin and
the workspace book, so it reconnects silently across restarts and queues sends
made while disconnected — in memory, for the life of the process. History comes
from the server's own read cursor rather than a local cache (REQ-100/101/102).

A native **Windows GUI**, pure C, presents through an **SDL3 renderer on its own
Win32 window**: every primitive is drawn by the in-tree gfx layer (`ocg/gfx.h`) and every
glyph is laid out and rasterized by **sdltext** over DirectWrite
(ARCH-80/106/107). The window class, message loop, tray, IME and the
accessibility provider stay Win32. Direct2D is used only as sdltext's
rasterizer on this platform — it is not the client's presentation layer.

It is the reference client: every engine feature is reachable from it.
Accessibility is first-class (REQ-269/ARCH-99: a UI Automation
provider over the self-drawn UI, a system caret and spoken notifications), with
an automation id and an invoke pattern on every actionable element (REQ-290).
Rich text and its
toolbar (REQ-220/ARCH-100), drafts, scheduled send, the notification schedule
with keywords and priority people, cross-channel threads, the People directory
and link-unfurl cards all run end to end with their daemon halves.

Every desktop shares one portable self-rendered application layer over SDL3 and
sdltext, with a thin native shim per platform (ARCH-80), so Linux and macOS are
ports of that layer rather than GTK and AppKit rewrites, as the web client
already is. Linux is (below); macOS is next. Mobile has frontends of its own
over the same core.

### The Linux GUI

The **Linux GUI** is that application over `libs/ocgui/src/ocg/`
([CLIENT.md](./CLIENT.md) §3): text through sdltext's FreeType, HarfBuzz and fontconfig
backend, D-Bus through GLib's GIO for notifications, accessibility (AT-SPI)
and the desktop portals, the session token in the keyring through libsecret,
and the camera and the screen through the portals and PipeWire. `make
build-gui` builds it as `build/openchime-gui` (and the Windows client); `make
build` builds it too. Run it from a desktop session, Wayland or X11.

On Ubuntu or Debian it needs:

```sh
sudo apt install cmake pkg-config \
  libfreetype-dev libharfbuzz-dev libfontconfig-dev libglib2.0-dev libsecret-1-dev libpipewire-0.3-dev \
  libx11-dev libxext-dev libxcursor-dev libxfixes-dev libxi-dev libxrandr-dev libxss-dev \
  libwayland-dev libxkbcommon-dev libegl-dev libgl-dev libdecor-0-dev \
  fonts-dejavu-core dbus pipewire wireplumber
```

The first line of packages is what the GUI compiles and links against, each
found through `pkg-config` and only by the targets that need it; one missing
stops the build before anything compiles, naming the `pkg-config` names it
could not find. The next two are the headers of SDL3's two video backends: the
first build of the client builds SDL3 for Linux once from the committed tree
(`tools/build/sdl3_linux.sh`, a few minutes, into
`build/deps/sdl3-3.4.14/`), with both X11 and Wayland, and stops, naming the
backend, if SDL could not find the headers for either. Neither library of a
backend is linked: SDL opens the one the session offers when it starts. The
DejaVu fonts, `dbus`, `pipewire` and `wireplumber` are for its two suites
([TESTING.md](./TESTING.md) §2.2c): `sdltext_layout` in `make test`, and `linux_gui` in `make
nightly`, which starts a PipeWire and a WirePlumber of its own for its stream
group, under its own temporary directory, and stops them, so one already
running for the desktop is neither used nor disturbed.

`build/openchime-gui --version` prints the build it is (`openchime <build id>
(protocol <n>)`) and exits, opening no window, as the TUI and the daemon do.
The desktop knows the client by its application ID, `io.openchime.OpenChime`,
which also names its desktop entry, its icons and its AppStream metainfo
(`tools/packaging/linux_client/`), the Flatpak and the window's class; a package
installs the binary as `openchime`.

**The release's client.** `make dist PART=linux-client` builds the
client twice, against libraries in a sysroot rather than the machine's: for
the `.deb` and `.rpm`, the distribution's (for arm64, Ubuntu 24.04's arm64
packages, `tools/build/sysroot_ubuntu_arm64.sh`, with Ubuntu's gcc 12 cross
compiler), and for the Flatpak, the Freedesktop SDK pinned in
`tools/packaging/linux_client/freedesktop_runtime.conf`
(`tools/build/freedesktop_sdk.sh`, about 950 MB per architecture, needing
`flatpak` and `ostree`). Both are fetched pinned into `build/deps/` and
install nothing on the machine ([VENDORS.md](./VENDORS.md) §2).

## Local development environment

Nothing in this project runs in a container. Build the daemon and run it
directly:

```sh
make build-daemon build-tui
OPENCHIME_MODE=development OPENCHIME_DATA_DIR=/tmp/openchime-dev OPENCHIME_PORT=8443 \
  OPENCHIME_HEALTH_PORT=8080 OPENCHIME_DEV_LOOPBACK=on \
  OPENCHIME_DEV_USERS='alice:pw:owner,bob:pw:member' build/openchimed
```

That is a dev daemon on port 8443 (health on 8080) with its database and
blobs under `/tmp/openchime-dev` and two bootstrap users (`alice/pw`,
`bob/pw`). It listens on `127.0.0.1` only (`OPENCHIME_DEV_LOOPBACK=on`), so
those fixed passwords are not reachable from the network. Connect with the
TUI and sign in as `alice` / `pw` (in the browser or with a device code):

```
build/openchime-tui 127.0.0.1 8443
```

To run it under the lean profile's ceiling (ARCH-4, REQ-210) -- at most 256
MB of memory with no swap, and one CPU -- start it in a transient systemd user
scope: `systemd-run --user --scope -p MemoryMax=256M -p MemorySwapMax=0 -p
CPUQuota=100% -- build/openchimed`, with the same environment. Past the
ceiling the daemon is killed, as a small box would kill it, instead of
swapping. It is an approximation of a small machine, not a copy of one: the
disk, the network and the kernel are still this machine's. It needs a systemd
user session with the memory and cpu controllers delegated.

Stop it with Ctrl-C. To start from scratch, delete `/tmp/openchime-dev` — there
are no volumes and no daemon holding state anywhere else.

### Verify the health check

The dev daemon serves `/healthz` on `OPENCHIME_HEALTH_PORT` (8080 by default):

```
curl http://localhost:8080/healthz
```

Should return `OK`.

## Known fidelity gaps

- **Local development only approximates the deployment target.**
  The daemon run by hand has no resource limits; in a systemd user scope it
  has the lean profile's memory and CPU ceiling (ARCH-4, REQ-210), but on this
  machine's disk, network and kernel, so constrained-resource behaviour is
  approximated rather than reproduced.
- The container image is exercised by `make dist PART=image`'s checks
  ([TESTING.md](./TESTING.md) §3.2: started, asked `/healthz`, replicated and restored) and by
  the release's smoke, which pulls the released tag and asks it `--version`.
  The end-to-end suite drives a natively-built daemon, not the image.
