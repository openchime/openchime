/*
 * The test harness's line to its driver (docs/details/TESTING.md, "The UI
 * harness"). With `--harness <port>` the client connects to <port> on the
 * driver's address (`--harness-host`, an IPv4 address, 127.0.0.1 unless
 * given), the driver listening there; sends `hello <token>`; and then takes one JSON
 * command per line and answers each with one JSON line, a frame's pixels
 * following as a binary payload of the length the line states.
 *
 * This file is the transport and the JSON reading only. What each command
 * does is the client's, because it is the client's state it changes.
 */
#ifndef OCG_HARNESS_H
#define OCG_HARNESS_H

#include <stddef.h>
#include <stdint.h>

/* Only in the harness build (OC_HARNESS, tools/make/libs.mk): what ships has
 * no driven mode. */
#ifdef OC_HARNESS

/* Connect to the driver at `host` (an IPv4 address, NULL for 127.0.0.1) on
 * `port` and introduce ourselves with `token`. 0, or -1 when it cannot be
 * reached. The client dials out: nothing listens in a driven client. */
int  ocg_harness_dial(const char *host, int port, const char *token);
/* The next command line, NUL-terminated without its newline, blocking until
 * one arrives. Its length, or -1 when the driver has gone. */
int  ocg_harness_read_line(char *buf, size_t cap);
/* One answer line (a newline is added), then `bin_len` bytes of `bin` when
 * there are any. 0, or -1 when the driver has gone. */
int  ocg_harness_reply(const char *line, const void *bin, size_t bin_len);
void ocg_harness_close(void);
#ifdef __EMSCRIPTEN__
/* Whether a driver is on this page (harness.web.c). */
int  ocg_harness_page_driven(void);
uint64_t ocg_harness_page_wall_ms(void);   /* the run's time, which the driver holds */
#endif

/* A parsed command: its members by name. Values are copied out. */
typedef struct ocg_harness_cmd ocg_harness_cmd;
ocg_harness_cmd *ocg_harness_cmd_parse(const char *json);
void     ocg_harness_cmd_free(ocg_harness_cmd *c);
/* A string member into `out`; 1 when present. */
int      ocg_harness_cmd_str(const ocg_harness_cmd *c, const char *key, char *out, size_t cap);
/* A number member; 1 when present. */
int      ocg_harness_cmd_num(const ocg_harness_cmd *c, const char *key, double *out);

/* `s` as the inside of a JSON string, into `out` (always terminated). */
void     ocg_harness_json_escape(const char *s, char *out, size_t cap);

#endif /* OC_HARNESS */

#endif
