# syntax=docker/dockerfile:1
#
# The container image: the released daemon and its data on a glibc base. The
# build context is a release tarball laid out by tools/packaging/image_context.sh --
# the same binary the .deb, the .rpm and the tarball ship, read-aloud and
# voice input included -- so nothing compiles here and no RUN step exists,
# which is what lets `buildah build --arch arm64` produce the arm64 image on
# an x86 machine with no emulation (.github/workflows/release-candidate.yml).
#
#   make RELEASE=1 TTS=1 STT=1 SUM=1 WEB=1 EXPORT=1 openchimed tts/manifest stt/manifest   # ARCH=aarch64 for arm64
#   tools/packaging/build_tarball.sh <version> <arch> openchimed dist
#   tools/packaging/image_context.sh dist/openchimed-<version>-linux-<arch>.tar.gz image
#   buildah build --arch <arch> -f Dockerfile -t openchime:<version> image
#
# bookworm's glibc is 2.36, above the 2.34 the binary is linked against. No
# packages are added: the CA roots the daemon's outbound TLS verifies against
# are compiled in (ARCH-10), and it creates and migrates its own database.
#
# Litestream (static, fetched and checksummed by image_context.sh) is the
# replicator a deployment turns on by writing its replica-* files under
# /etc/openchime; the entrypoint writes Litestream's configuration from them at
# boot, and without them never starts it (ARCH-3, ARCH-39).
FROM debian:bookworm-slim

COPY --chmod=755 openchimed /usr/local/bin/openchimed
# Where an installed daemon looks for its data (libs/openchimed/src/ocd/tts_data.h, webapp.h).
COPY tts /usr/share/openchime/tts
COPY stt /usr/share/openchime/stt
COPY pdf /usr/share/openchime/pdf
COPY web /usr/share/openchime/web
COPY --chmod=755 litestream /usr/local/bin/litestream
COPY litestream-LICENSE /usr/share/doc/litestream/LICENSE
# The daemon's own roots (external/ca-roots) as PEM, for Litestream alone:
# the entrypoint names it to Litestream, and the base has no other bundle.
COPY ca-roots.pem /usr/share/openchime/ca-roots.pem
COPY --chmod=755 entrypoint.sh /entrypoint.sh

ENV OPENCHIME_DATA_DIR=/data
ENV OPENCHIME_HEALTH_PORT=8080
ENV OPENCHIME_PORT=8443

EXPOSE 8080 8443/tcp 8443/udp

# No USER: the entrypoint starts as root to hand an existing volume and mounted
# secrets over, and runs the daemon as an account that is not (ARCH-39).

# Whether it answers /healthz, asked by bash's own sockets: the base has no HTTP
# client. With the health port off there is nothing to ask. Kept only in an image
# built in the docker format (tools/make/dist.mk): the OCI one has no place for it.
HEALTHCHECK CMD ["/bin/bash", "-c", "[ \"$OPENCHIME_HEALTH_PORT\" = 0 ] && exit 0; exec 3<>\"/dev/tcp/127.0.0.1/$OPENCHIME_HEALTH_PORT\" && printf 'GET /healthz HTTP/1.0\\r\\n\\r\\n' >&3 && grep -q '^HTTP/1.* 200 ' <&3"]

ENTRYPOINT ["/entrypoint.sh"]
