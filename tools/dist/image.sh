#!/usr/bin/env bash
# tools/dist/image.sh <image>
#
# The image starts and answers /healthz: its entrypoint, its data directory,
# the binary on this base and the data beside it hold together. The plain
# start, with no bucket and so no replicator (db_restore.sh is the replicated
# one). Twice over, and neither time as root (ARCH-39):
#
#   A  a volume an earlier image wrote as root, and a sign-in secret mounted
#      0600 and root's: it starts, with the certificate that volume had, the
#      whole volume its own, the secret's original untouched, and no root in
#      any process; and the image's health check says it is well.
#   B  a new volume, the health port off and a port below 1024: it starts, and
#      the health check has nothing to say.
#
# An image for another architecture is not started.
#
# Needs: podman, curl; <image> in podman's store; port 18080 free.
# Run by: make dist PART=image.
. "$(dirname "$0")/../common.sh"
need podman "podman"; need curl "curl"
image=${1:?usage: image.sh <image>}
if ! image_runnable "$image"; then echo "$TEST: $image is not for this machine ($(uname -m)); not started"; exit 0; fi
W=$(mktemp -d)
trap 'for c in oc-image-check oc-image-root; do podman rm -f "$c" >/dev/null 2>&1 || true; done; for v in oc-image-a oc-image-b; do podman volume rm -f "$v" >/dev/null 2>&1 || true; done; rm -rf "$W"' EXIT
for v in oc-image-a oc-image-b; do podman volume rm -f "$v" >/dev/null 2>&1 || true; done
# What a container's processes are: one that has uid 0 anywhere in it is root's.
uids() { podman exec "$1" sh -c 'cat /proc/[0-9]*/status' | awk '/^Name:/{n=$2} /^Uid:/{if (n!="cat" && n!="sh") print $2, $3, $4, $5}' | sort -u; }
answers() {
    wait_healthz http://127.0.0.1:18080/healthz 60 && return 0
    podman logs "$1" 2>&1 | tail -30 >&2
    fail "$2 did not answer /healthz within 60 s"
}

podman run -d --name oc-image-root -p 127.0.0.1:18080:8080 -v oc-image-a:/data -e OPENCHIME_WORKSPACE_NAME=Image \
    --entrypoint /usr/local/bin/openchimed "$image" >/dev/null
answers oc-image-root "the daemon run as root"
cert=$(podman exec oc-image-root cat /data/cert.pem)
podman stop oc-image-root >/dev/null
podman rm oc-image-root >/dev/null

(umask 077; echo a-client-secret > "$W/sso.secret")
podman run -d --name oc-image-check -p 127.0.0.1:18080:8080 -v oc-image-a:/data -v "$W/sso.secret:/etc/openchime/oidc-1.secret:ro" \
    -e OPENCHIME_WORKSPACE_NAME=Image \
    -e "OPENCHIME_OIDC_CONNECT_1=label=Acme SSO;issuer=https://127.0.0.1:9;secret_file=/etc/openchime/oidc-1.secret;client_id=acme" "$image" >/dev/null
answers oc-image-check "the image on a volume root wrote"
[ "$(uids oc-image-check)" = "10001 10001 10001 10001" ] || fail "not every process is the account's: $(uids oc-image-check)"
left=$(podman exec oc-image-check find /data ! -user 10001)
[ -z "$left" ] || fail "still not the account's: $left"
[ "$(podman exec oc-image-check cat /data/cert.pem)" = "$cert" ] || fail "the volume's certificate is not the one it had"
[ "$(podman exec oc-image-check stat -c '%u %a' /etc/openchime/oidc-1.secret)" = "0 600" ] || fail "the mounted secret was changed"
podman healthcheck run oc-image-check || fail "the health check does not say it is well"
podman rm -f oc-image-check >/dev/null
ok "$image starts on a volume root wrote, as an account that is not root, and answers /healthz"

podman run -d --name oc-image-check -p 127.0.0.1:18080:443 -v oc-image-b:/data -e OPENCHIME_HEALTH_PORT=0 -e OPENCHIME_PORT=443 "$image" >/dev/null
for _ in $(seq 1 300); do
    if curl -sk -o /dev/null https://127.0.0.1:18080/; then served=1; break; fi
    sleep 0.2
done
[ -n "${served:-}" ] || { podman logs oc-image-check 2>&1 | tail -30 >&2; fail "the image does not serve on port 443"; }
[ "$(uids oc-image-check)" = "10001 10001 10001 10001" ] || fail "not every process is the account's: $(uids oc-image-check)"
podman healthcheck run oc-image-check || fail "with no health port the health check is not content"
ok "$image starts on a new volume, serves on port 443, and has no health port to ask"
