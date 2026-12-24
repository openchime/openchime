# OpenChime — Writing Tests

How a test in `tests/test/` (and `libs/<name>/tests/test/`) is written. The
suites, where each runs and what they cover are [TESTING.md](TESTING.md); the
layout is [STRUCTURE.md](../STRUCTURE.md) §6. This document is the rule a new
test is held to, and a review asks of every change to a test.

## 1. The rule

**A test drives the code's steps itself and checks what the code did.** It feeds
the code its input, moves a clock it holds, runs the work on its own thread, and
then asserts on what came out: a status, a frame, a row, a file, what a stub
recorded. It never waits for the code to get round to it.

So a test in the test suite does not:

- sleep, nap, poll, retry, or wait on a condition (`usleep`, `nanosleep`,
  `sleep`, a loop around a read with a timeout, a "wait until");
- read the real clock, or depend on the date it runs on;
- stop waiting after a time or a number of tries, or accept a range where the
  value is known;
- start a thread or a process (`pthread_create`, `ocs_thread_create`, `fork`,
  `system`), or a worker, a writer or a loop that starts one (the clock's own
  suite, `clock`, is again the exception: settling an advance waits for the
  threads it woke, which only a second thread can show);
- open a network connection, except a socket pair it holds both ends of, or a
  loopback socket that is itself under test (the connect, a listener) or that
  the test pumps on its own thread (the call relay's UDP);
- repeat work for volume (a thousand frames, two hundred thousand random
  operations, a flood) when a handful of chosen inputs make the same point;
- depend on how fast or loaded the host is;
- depend on what an earlier test left behind.

`tools/policy/structure.sh` fails on the calls it can see (§6). The rest is
review.

A test that cannot be written this way is not a test-suite test: it goes to the
nightly suite (§5), or the code gets a seam (§3) so that it can.

## 2. The form

```c
/* What the behaviour is, in a sentence or two: the rule under test, not the
 * steps. */
static void test_retry_backs_off(void) {
    ...
    CHECK(...);
}

int run_widget_tests(void) {
    printf("test_widget: ...\n");
    /* setup the whole suite needs, if any */
    test_retry_backs_off();
    test_...();
    return failures;
}
```

- A suite is one file, `<suite>.c`, with one entry point,
  `int run_<suite>_tests(void)`. The runner sets up what every test shares and
  calls the tests; it checks nothing a test could.
- A test is `static void test_<what>(void)`, named for the behaviour. A
  function the runner calls that checks something is a test, and has that form.
  A helper that checks is called from tests, and is not named `test_`.
- **Each test owns its state.** It makes what it needs (a fresh database from
  the template, a fresh seam, its own accounts) and frees it. Two tests never
  depend on running in an order.
- A test asserts what the code did, never what its source, configuration or
  documents say: no test reads, searches or parses a source file, a
  configuration file or a document.
- Small inputs. The size that shows the rule, not a size that shows the host:
  a 100-pixel image, five messages seeded with one `INSERT`, a two-frame
  backlog, a 1.5-second recording.
- Exact expectations. A held clock and fixed inputs make results exact: assert
  the exact count, the exact due time, the exact interval -- not a band.

## 3. The seams

Code that runs on its own threads, waits on time or talks to the network has a
seam beside its threaded path: a way for a test to run it on the test's thread,
one step at a time. The daemon and the clients use the threaded path; the seam
is only for tests, and both run the same code. Use the seam that exists; add one
(§4) where there is none.

| What | The seam | Where |
|---|---|---|
| Time | One clock for everything that reads the time -- the writer, the loop, the workers, the clients: `ocs_clock_hold(mono_ms, wall_ms)` at a fixed instant, then `ocs_clock_advance(ms)` / `ocs_clock_set_wall(ms)`; `ocs_clock_hold_wall(wall_ms)` holds the dates alone where real threads need real timers (the nightly suite); `ocs_clock_release()` at the end. The media clock (below) is the only other | `ocs/clock.h` |
| The media clock | `ocv_media_clock_hold`, `ocv_media_clock_advance_us` | `ocv/media.h` |
| The database writer | `ocd_dbwriter_seam_start_inline(path)` (or `.inline_mode = 1` in `ocd_dbwriter_boot`), then `ocd_dbwriter_seam_run(w)` does every queued job; the blocking helpers run it themselves. Its time is the one clock (above) | `ocd/dbwriter.h` |
| Password checks | `ocd_authpool_start(0, ...)` + `ocd_authpool_seam_step`; the inline writer uses it. Tests sign up accounts at the lowest Argon2id memory | `ocd/authpool.h` |
| The daemon's loop | The netloop seam: `ocd_netloop_seam_open` (many connections), `_feed_to`, `_output_of`, `_take_of`, `_hangup`, `_tick` (the timed sweeps on the held clock), `_relay` (the call relay pumped), `_open_http` (raw HTTP), `_connect` (a source address through admission), `_hold_written` | `ocd/netloop.h` |
| Signing in | `ocd_dbwriter_seam_mint_token` (a sign-in's token without the page or the password); `oc_test_mint_signin` in `testsignin.h` | `ocd/dbwriter.h` |
| A background worker | `<worker>_new(...)` makes it without its thread; `<worker>_step(w, now)` does its due work and says when it is next due. Certificates, invite mail, central invites, address report, release notes, relay keys, push, outgoing webhooks, summaries, speech, read-aloud, export, call recording, link previews | each worker's header |
| The transfer pool, previews | `ocd_xferpool_start(bs, 0)` + `ocd_xferpool_step` | `ocd/xferpool.h` |
| The blob cache | `ocd_blobstore_open_stepped` + `ocd_blobstore_cache_step(bs, now)` | `ocd/blobstore.h` |
| Outgoing HTTPS | `ocd_https_seam_set_hook(fn, ctx)` answers every request the daemon makes; `tests/test/fakehttp.h` records them and gives canned answers. The client's reading of a response: `ocd_https_resp_complete`, `ocd_https_resp_parse` | `ocd/https_client.h` |
| S3 | `ocd_blob_s3_seam_set_dialer`; `tests/test/s3peer.h` is an S3 peer in memory | `ocd/blob_backend.h` |
| The I/O loop | `ocd_ioloop_start(0, ...)` + `ocd_ioloop_step` | `ocd/ioloop.h` |
| Resolving, connecting | `ocn_connect_any_ops`; the client's `oca_resolve_set_resolver`; the call engine's `occ_call_set_resolver` | `ocn/sock.h`, `oca/resolve.h`, `occ/engine.h` |
| TLS | Both ends over a `socketpair` on one thread, with the committed keys and certificates in `testpki.h` | `tests/test/testpki.h` |
| The client's connection | `oca_client_seam_start_stepped` / `oca_net_seam_start_stepped`; `oca_net_step_feed` (bytes in), `oca_client_step`, `oca_net_step_take` (bytes out); the certificate decision `oca_net_cert_verdict` | `oca/client.h`, `oca/net.h` |
| The browser sign-in listener | `oca_loopback_take` + `oca_loopback_page` (a request as bytes, no socket: what the stepped client uses); `oca_loopback_handle` (a connection, the tunnel included) with `oca_loopback_set_waiter` | `oca/signin.h` |
| Recorder, player | `ocv_recorder_open_stepped` + `ocv_recorder_step`; `ocv_player_open_stepped` + `ocv_player_step` | `ocv/recorder.h`, `ocv/player.h` |
| VP9 encoders | `ocm_vp9enc_set_threads(1)` | `ocm/codec.h` |
| Dictation | `ocvo_dictate_start_stepped` (no capture thread: the microphone opened, nothing taken) | `ocvo/dictate.h` |
| Keys | Committed test keys (`testpki.h`, the suites' own); never generate a key a test does not test the generation of | the suite folder |

A seam that skips a safety check -- TLS, a password, the network, an address
check -- exists only in the test builds, and its name says so: it has `_seam`
in it (`ocd_netloop_seam_open`, `ocd_dbwriter_seam_run`,
`ocd_authpool_seam_step`, `ocd_dbwriter_seam_mint_token`,
`ocd_https_seam_set_hook`, `ocd_blob_s3_seam_set_dialer`,
`ocd_netloop_seam_oauth_documents`). It is under `#ifdef OC_TEST_SEAMS`, which
the test, nightly, ThreadSanitizer, AddressSanitizer and fuzzing builds define
and nothing that ships does; where shipped code asks it something, the header's
`#else` gives the shipped answer as a constant. `tools/dist/no_test_seams.sh`
fails a release whose archives define any symbol with `_seam` in it.

Times: hold the clock at a fixed instant the test names, not at the real time
the test happens to run, so nothing depends on the date.

## 4. Adding a seam

When the code under test has no seam, add one rather than wait for it:

- **Split the loop.** A thread's body becomes a function that does one turn
  (`<x>_turn`, or the worker's `step`); the thread calls it in its loop, and the
  test calls it directly. Everything the turn needs is in the object, not in the
  thread's locals.
- **Make without the thread.** `<x>_new` makes the object; `<x>_start` is
  `_new` and the thread. A `step` on an object with a thread does nothing.
- **Pass time in.** A step takes `now`, or reads the held clock; it returns when
  it is next due, so a test can assert the schedule.
- **Inject what is outside.** A resolver, a connect, a dialer, an HTTP hook, a
  sender: a struct of functions or one function and a context, NULL meaning the
  real one.
- **One seam per thing.** Before adding one, look for one already there (the
  table above); extend it rather than add a second way in.
- The seam is named and commented for what it is (`..._stepped`, `..._step`,
  "a test's ..."), declared in the module's header, and adds nothing to the
  threaded path's behaviour.

## 5. Which suite

| The test | Suite |
|---|---|
| Any behaviour of the code, driven as above | `tests/test/` (`make test`, on every pull request) |
| The programs as a person runs them: the harness builds of the daemon and the graphical client, driven through a session, their frames compared with baseline frames | `tests/nightly/` (`make test-rc`, [TESTING.md](./TESTING.md) §2.2c) |
| Coverage-guided input to a decoder or a state machine; the test suite under the sanitizers | `tests/fuzzing/` (`make test-nightly`; their known inputs in `make test-rc`) |

A nightly test drives programs, so it waits on what they say -- a readiness
word, a command's answer, the daemon's barrier -- and never on a time. It waits
once, with no limit, and looks once ([TESTING.md](./TESTING.md) §2.3a, "One
wait, one look").

## 6. What the guard checks

`tools/policy/structure.sh` fails a change when, in a test-suite file
(`tests/test/` or `libs/*/tests/test/`):

- a `test_` function is not `static void test_<what>(void)`, or the runner
  calls a function that checks and is not a test;
- a suite calls `sleep`, `usleep`, `nanosleep`, `pthread_create`,
  `ocs_thread_create`, `fork`, `system` or `popen`.

And when, in a file of the test or the nightly suite or of a library's:

- a time limit is set (`SO_RCVTIMEO`, `SO_SNDTIMEO`, `sqlite3_busy_timeout`,
  `pthread_cond_timedwait`, `alarm`), or `poll`, `select` or `epoll_wait` is
  given a time;
- a real clock is read (`time`, `gettimeofday`, `clock_gettime`,
  `ocs_clock_real_ns`), but for a runner's own progress lines;
- a loop repeats a step or a barrier up to a count until something is so.

## 7. Review checklist

- [ ] Each new or changed test is `static void test_<what>(void)` with a comment
      saying the behaviour, and owns its state.
- [ ] No wait, sleep, poll, retry, thread, process or real clock; the clock is
      held at a fixed instant.
- [ ] Inputs are the smallest that show the rule; expectations are exact.
- [ ] It asserts on what the code did -- not on a source, a configuration or a
      document.
- [ ] When a test is rewritten, every behaviour it asserted is still asserted:
      count its checks before and after, and say why any went.
- [ ] A seam it needed was added beside the threaded path (§4), once.
- [ ] It is in the right suite (§5), and runs in well under a second.
