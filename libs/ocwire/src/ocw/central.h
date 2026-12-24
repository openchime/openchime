/*
 * Where a workspace reaches central (docs/details/AUTH.md §3): every path the
 * daemon calls the OpenChime API at, under the API's workspace prefix. The
 * origin is OPENCHIME_ENROLL_URL's; the paths are joined to it here and nowhere
 * else, so no other file spells one.
 */

#ifndef OCW_CENTRAL_H
#define OCW_CENTRAL_H

#define OCW_CENTRAL_WORKSPACE      "/v1/workspace"

/* Enrollment (AUTH.md §3.1). */
#define OCW_CENTRAL_ENROLL_CLAIM     OCW_CENTRAL_WORKSPACE "/machine/enroll/claim"
#define OCW_CENTRAL_ENROLL_CHALLENGE OCW_CENTRAL_WORKSPACE "/machine/enroll/challenge"
#define OCW_CENTRAL_ENROLL_CONFIRM   OCW_CENTRAL_WORKSPACE "/machine/enroll/confirm"

/* Signed machine requests: each signs the method and this path. */
#define OCW_CENTRAL_ADDRESS        OCW_CENTRAL_WORKSPACE "/machine/address"
#define OCW_CENTRAL_INVITE_NOTIFY  OCW_CENTRAL_WORKSPACE "/machine/invite/notify"
/* A managed box's activity: whether it is idle, and when it is next due to work. */
#define OCW_CENTRAL_ACTIVITY       OCW_CENTRAL_WORKSPACE "/machine/activity"
/* A notification email to send (EMAIL.md): its kind and fields, never text. */
#define OCW_CENTRAL_MAIL_NOTIFY    OCW_CENTRAL_WORKSPACE "/machine/mail/notify"
/* Mail central received (EMAIL.md §10): the key it encrypts to, one message, and what became of it. */
#define OCW_CENTRAL_MAIL_KEY      OCW_CENTRAL_WORKSPACE "/machine/mail/key"
#define OCW_CENTRAL_MAIL_FETCH    OCW_CENTRAL_WORKSPACE "/machine/mail/fetch"
#define OCW_CENTRAL_MAIL_ACK      OCW_CENTRAL_WORKSPACE "/machine/mail/ack"
#define OCW_CENTRAL_PUSH_NOTIFY    OCW_CENTRAL_WORKSPACE "/machine/push/notify"
/* Webhook forwarding (control plane's WEBHOOK-FORWARDING.md): the WebSocket a
 * firewalled workspace holds open for central to hand its webhooks down. */
#define OCW_CENTRAL_HOOKS_CONNECT  OCW_CENTRAL_WORKSPACE "/machine/hooks/connect"
#define OCW_CENTRAL_TLS_NAMES      OCW_CENTRAL_WORKSPACE "/machine/tls/names"
#define OCW_CENTRAL_TLS_CERTIFICATE OCW_CENTRAL_WORKSPACE "/machine/tls/certificate"
/* The invitations central queued for this workspace (ARCH-85): taken on a
 * lease, then reported, made or refused. */
#define OCW_CENTRAL_INVITATIONS_TAKE   OCW_CENTRAL_WORKSPACE "/machine/invitations/take"
#define OCW_CENTRAL_INVITATIONS_REPORT OCW_CENTRAL_WORKSPACE "/machine/invitations/report"

/* A build's release notes, followed by the build id; a signed GET. */
#define OCW_CENTRAL_RELEASE_BUILD  OCW_CENTRAL_WORKSPACE "/releases/build/"

/* The sign-in relay: its issuer is the origin followed by this, its keys at
 * <issuer>/jwks, a browser sent to <issuer>/authorize. */
#define OCW_CENTRAL_OIDC           OCW_CENTRAL_WORKSPACE "/oidc"

#endif
