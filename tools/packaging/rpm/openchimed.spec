# RPM packaging for the OpenChime daemon (ARCH-20).
#
# This spec packages an already-built binary rather than building one. The
# release-candidate builds each architecture once against the oldest glibc it supports and
# feeds that same binary to the .deb, the .rpm and the tarball, so all three
# carry an identical artifact instead of three builds that merely share a source
# tree. %build is therefore empty on purpose.
#
# Built by tools/packaging/build_rpm.sh: rpmbuild -bb --target <arch> --define "_version N"
#   --define "_bindir_src <dir>" [--define "_with_tts 1" ...]

# %%{_unitdir} is defined by systemd-rpm-macros. Rather than take that as a build
# dependency for one path, fall back to the value it would supply. The spec then
# builds on any host with rpmbuild, which is how the pipeline runs it (an Ubuntu
# runner).
# (Escaped above: rpm expands macros inside comments and warns about it.)
%{!?_unitdir: %global _unitdir /usr/lib/systemd/system}

# Ship the binary exactly as handed over.
#
# rpm's default post-install pipeline rewrites it -- brp-strip and
# brp-strip-comment-note between them changed a pre-stripped binary by 120
# bytes in testing. That would mean the .rpm, the .deb and the tarball each
# carry a *different* file built from one source, and the useful property here
# is the stronger one: all three ship the identical artifact, verifiable with a
# single checksum. The build strips at the link, before packaging.
#
# Safe for this package specifically: it installs no shared libraries (no
# ldconfig), no man pages (no brp-compress) and no scripts (no shebangs to
# mangle), so the skipped steps have nothing to act on.
%global __os_install_post %{nil}
%global debug_package %{nil}

Name:           openchimed
Version:        %{_version}
Release:        1%{?dist}
Summary:        OpenChime chat daemon

# The daemon's own code and the components it links; the notice the package
# installs (tools/packaging/licenses.sh) is the full list. RPM expects one field, so
# every licence is named: mbedTLS, Argon2 (CC0-1.0 or Apache-2.0, taken as
# Apache-2.0) and the voice model (Apache-2.0); jsmn, QR Code generator,
# utf8proc, SecLists, picohttpparser and the recognizer (MIT); the CMUdict-derived pronunciation data (BSD, two clauses); Opus (BSD,
# three clauses); the web widget's packages (MIT, Apache-2.0, BSD three clauses
# and 0BSD); Mozilla's CA roots (MPL-2.0); and SQLite (public domain,
# SPDX "blessing").
License:        AGPL-3.0-or-later AND Apache-2.0 AND MIT AND BSD-2-Clause AND BSD-3-Clause AND MPL-2.0 AND 0BSD AND blessing
URL:            https://openchime.io
# No BuildArch: that tag is for noarch packages, and set to the target it made
# rpmbuild refuse a cross target ("No compatible architectures found for
# build"). The package's architecture is the --target build_rpm.sh passes.

%description
The OpenChime server: a single-binary chat daemon holding one tenant's messages
in a local SQLite database, speaking a binary protocol over TLS with certificate
pinning.

Self-hosted, it depends on no external service until you connect it to the
OpenChime services and turn on the ones you want, each on its own: sign-in
through central, mobile push delivery, invitation mail and certificates
through central. Either way the daemon
holds all message data locally.

Configuration is entirely by environment variable; the package ships an
EnvironmentFile at /etc/openchime/openchimed.env.

%prep
# Nothing to unpack: the inputs are files staged by build_rpm.sh.

%build
# Intentionally empty -- see the header.

%install
install -D -m 0755 %{_bindir_src}/openchimed          %{buildroot}%{_bindir}/openchimed
install -D -m 0644 %{_bindir_src}/openchimed.service  %{buildroot}%{_unitdir}/openchimed.service
install -D -m 0600 %{_bindir_src}/openchimed.env      %{buildroot}%{_sysconfdir}/openchime/openchimed.env
install -D -m 0644 %{_bindir_src}/copyright           %{buildroot}%{_datadir}/licenses/openchimed/copyright
%if 0%{?_with_tts}
mkdir -p %{buildroot}%{_datadir}/openchime
cp -r %{_bindir_src}/tts %{buildroot}%{_datadir}/openchime/tts
%endif
%if 0%{?_with_stt}
mkdir -p %{buildroot}%{_datadir}/openchime
cp -r %{_bindir_src}/stt %{buildroot}%{_datadir}/openchime/stt
%endif
%if 0%{?_with_pdf}
mkdir -p %{buildroot}%{_datadir}/openchime
cp -r %{_bindir_src}/pdf %{buildroot}%{_datadir}/openchime/pdf
%endif
%if 0%{?_with_web}
mkdir -p %{buildroot}%{_datadir}/openchime
cp -r %{_bindir_src}/web %{buildroot}%{_datadir}/openchime/web
%endif

%files
%{_bindir}/openchimed
%{_unitdir}/openchimed.service
%if 0%{?_with_tts}
%{_datadir}/openchime/tts
%endif
%if 0%{?_with_stt}
%{_datadir}/openchime/stt
%endif
%if 0%{?_with_pdf}
%{_datadir}/openchime/pdf
%endif
%if 0%{?_with_web}
%{_datadir}/openchime/web
%endif
# noreplace is the %config form that preserves an operator's edits across an
# upgrade, writing any new version alongside as .rpmnew. It is the RPM
# equivalent of Debian's conffiles.
# 0600: it holds secrets, and systemd (root) is what reads it, not the daemon.
%attr(0600,root,root) %config(noreplace) %{_sysconfdir}/openchime/openchimed.env
%license %{_datadir}/licenses/openchimed/copyright
%dir %{_sysconfdir}/openchime

# The scriptlets are hand-written rather than using the %systemd_* macros, so the
# spec needs no systemd-rpm-macros at build time and behaves the same as the
# Debian maintainer scripts. $1 is the count of installed versions: 1 on a fresh
# install, 2+ on an upgrade.
%post
# An install from before the file was made private keeps its own mode: tighten it.
[ -f %{_sysconfdir}/openchime/openchimed.env ] && chmod 0600 %{_sysconfdir}/openchime/openchimed.env || :
# The settings as the new daemon reads them, before the restart below (the
# install does not fail on them).
if [ -f %{_sysconfdir}/openchime/openchimed.env ] && [ -x %{_bindir}/openchimed ]; then
    %{_bindir}/openchimed --check-config --env-file %{_sysconfdir}/openchime/openchimed.env >/dev/null 2>/tmp/openchimed-check.$$ \
      || { echo "openchimed: the settings in %{_sysconfdir}/openchime/openchimed.env would stop the daemon:"; cat /tmp/openchimed-check.$$; echo "  fix them, then: systemctl restart openchimed"; }
    rm -f /tmp/openchimed-check.$$
fi
if [ -d /run/systemd/system ]; then
    systemctl daemon-reload >/dev/null 2>&1 || :
    if [ "$1" -eq 1 ]; then
        systemctl enable --now openchimed.service >/dev/null 2>&1 || :
    else
        systemctl try-restart openchimed.service >/dev/null 2>&1 || :
    fi
fi
if [ "$1" -eq 1 ]; then
cat <<'EOF'

OpenChime is installed and starting.

  Configuration:  /etc/openchime/openchimed.env   (edit, then: systemctl restart openchimed)
  State:          /var/lib/openchime/
  Logs:           journalctl -u openchimed

The first-run owner setup token is printed to the log once, at first start:

  journalctl -u openchimed | grep -i 'setup token'

The daemon listens on 8443 by default. For a real deployment set
OPENCHIME_PORT=443 -- the unit already holds CAP_NET_BIND_SERVICE.

EOF
fi

%preun
# $1 is 0 on a real removal, 1 on the remove half of an upgrade.
if [ "$1" -eq 0 ] && [ -d /run/systemd/system ]; then
    systemctl --no-reload disable --now openchimed.service >/dev/null 2>&1 || :
fi

%postun
if [ -d /run/systemd/system ]; then
    systemctl daemon-reload >/dev/null 2>&1 || :
fi
# /var/lib/openchime is deliberately never removed. It holds the tenant's entire
# message history, and the daemon has no replication or backup component by
# design (ARCH-3) -- that file may be the only copy. Uninstalling is not consent
# to destroy it.
if [ "$1" -eq 0 ] && [ -d /var/lib/openchime ]; then
    echo "openchimed: /var/lib/openchime left in place (database, blobs, TLS identity)."
fi

%changelog
# Deliberately empty. Releases are numbered by CI (ARCH-20) and the history lives
# in git; a hand-maintained changelog here would be a second, worse copy.
