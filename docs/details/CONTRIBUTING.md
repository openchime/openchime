# OpenChime — Contributing & Workflow

The branch, commit, and CI policy for this repo.

**Contributions from outside** are pull requests against `staging`. Each is
reviewed; one that is taken is included in the next release candidate, with its
author kept and their `Signed-off-by` beside the maintainer's, and its pull
request is then closed, since its change reaches `staging` with that candidate.
No automated check runs on a pull request on `openchime/openchime`: the checks
under "CI" run where the maintainers integrate a change, so build it
(`make build`, below) before opening one.
Most of this document is the maintainers' own workflow; an outside contributor
needs "Before a pull request" and "Commits" (and "Adding a setting" for a new
setting).

## Branches & merging

- **`staging` is the integration branch.** All feature work lands on `staging`
  through a pull request.
- **`main` is what was released, and nothing else.** The path is feature →
  `staging` → release-candidate → release. A contributor's
  part ends at the merge into `staging`; the maintainers start every step
  after it by hand ("Releases", below). `main` is a line of snapshot commits
  the release pipeline writes, and only fast-forwards; `staging` holds the
  real commits. `main` never takes a pull request.
- **Every feature has exactly one GitHub issue**, and its branch is named for
  it: `feature/oc-<issue number>-<short-kebab-description>`, cut from a clean,
  current `staging` ("Starting a feature").
- **A fix to an issue that has not shipped is that issue's own:** a further
  pull request under the same number (`OC-<n>: …`, on a new
  `feature/oc-<n>-…` branch), a release grading's gaps included, with the
  issue back at `in-review` while it is open. A new issue is filed only for
  something already shipped; one filed to carry a fix to an unshipped issue
  splits one change across two numbers.
- **Land by pull request to `staging`,** squashed to a **single** house-format
  commit whose subject names the issue. The issue **closes when its release
  ships**: the release reads the issue from each shipped commit's subject, and
  from the documentation it carries onto `main`, and closes it with a comment
  naming the release, removing its workflow label (`in-review`,
  `pending-deployment`) as it does. A merge does not close it — merged
  is not shipped. The PR body stays **empty**: the issue and the commit already
  say everything ("Before a pull request").
- **Merge with a squash merge** once the required check passes ("CI") — no
  merge commits, history stays linear. What stands between a change and
  `staging` is the suite, run on its pull request (below). Delete the branch, local
  and remote, after.
- **Documentation and workflow changes take the same path**: a branch, a pull
  request into `staging`, the same checks. A documentation-only change (`*.md`
  and `docs/`, except [`docs/details/CONFIG.md`](./CONFIG.md), which follows the daemon's settings,
  and [`docs/details/LICENSING.md`](./LICENSING.md); the one rule is `tools/policy/docs_only.sh`) can be
  pushed without a build, and once merged can be put on `main` by the
  maintainers without a release (`promote.yml`); anything else, workflows
  included, goes out with the next release.
- **Sign off every commit** (`git commit -s`) — the DCO applies to every path
  into the tree, including a cherry-pick.
- **One logical change per branch.**

## Starting a feature

Stop at the first check that fails and fix the cause; nothing here stashes,
resets or works around a dirty state.

1. `git config core.hooksPath` prints `.githooks` (if not, run
   `git config core.hooksPath .githooks`: the pre-push hook is what holds a
   push to a tree tested locally).
2. `git fetch origin --prune`; `git status --porcelain` prints nothing.
3. Local `staging` is not ahead of or diverged from `origin/staging`; bring it
   current with `git checkout staging && git pull --ff-only origin staging`.
4. The issue, on `openchime/openchime`: `gh issue view <n> -R openchime/openchime`
   for an existing one (not closed). For new work, search first —
   `gh issue list -R openchime/openchime --state open --search "<words>"` —
   and only then create one: a title stating what is wrong or missing as a
   fact, a body saying what it costs and citing `REQ-N` / `ARCH-N`, and an
   existing label pair where one fits (`win32`, `daemon`, `testing`,
   `packaging-release` × `missing-feature`, `defect`, `verification-gap`).
   `gh issue list` shows 30 by default and the tracker holds more:
   `gh issue list -R openchime/openchime --state open --limit 500` lists them
   all (add `--label <name>` or `--search "<words>"` to filter).
5. No branch already carries the issue:
   `git branch -a --list '*feature/oc-<n>-*'` prints nothing.
6. `git checkout -b feature/oc-<n>-<short-kebab-description> staging` — `oc`
   lowercase, the description a few words naming the change (the issue "The
   daemon exits 0, silently, when it cannot start" becomes
   `feature/oc-<n>-daemon-exit-nonzero`).
7. `make clean && make build`, so nothing built for other work is linked in
   (`clean` keeps the downloaded speech models).

Before writing code, read the `REQ-N` / `ARCH-N` entries the issue names and
the doc that owns the area. A frame layout change or a reassigned opcode bumps
`OCW_PROTOCOL_VERSION` ([PROTOCOL.md](./PROTOCOL.md) §2); a schema change is a new numbered
migration, never an edit to an existing one ([SCHEMA.md](./SCHEMA.md) §1).

## Before a pull request — the minimal set

Locally, a pull request needs exactly this:

1. `make build`. It builds everything -- the
   daemon, the Linux, Windows and web clients, the test binaries and the
   fuzzing harnesses -- and records the tree it built (`built: tree …
   recorded`). Zero warnings. Any change after it means running it again; a
   documentation-only change alone may skip it. No test is run here: the
   pull request runs them all, on GitHub's runner
   ([TESTING.md](./TESTING.md) §1).
2. One commit ahead of `origin/staging`, signed off, no body, its subject the
   pull request's title: `OC-<n>: <Capitalised imperative summary>`
   (`tools/policy/subject.sh "<subject>"` checks it as `pr-policy` will).
   To squash:

       git reset --soft $(git merge-base origin/staging HEAD)
       git commit -s -m "OC-<n>: <Capitalised imperative summary>"

3. `git status --porcelain` prints nothing; push. The pre-push hook refuses a
   tree `make build` did not build, and a
   subject `pr-policy` would refuse.
   `git push --force-with-lease` only when step 2 rewrote a branch already
   pushed.
4. `gh pr create --base staging --title "<the commit's subject>" --body ""`.

After a policy failure on the pull request (`pr policy`), fix it, run
step 1 again if anything but the title changed, and push once.

That is all locally. **Before every push, `make build`**; the pull request then
runs the whole suite (`pr-test.yml`), and the release-candidate runs it again
on the tip it cuts, comparing the end-to-end flows with the baseline, and builds
and checks what a release ships (`make dist`). A nightly run
(`make test-nightly`) fuzzes and runs the sanitizers on `openchime/openchime`,
gating nothing.

## Commits

- `OC-<issue>: Capitalised imperative summary` — **no trailing punctuation**, at
  most 72 characters once GitHub appends the pull request suffix on squash, and
  **no body** beyond the sign-off. The rule is `tools/policy/subject.sh`, and
  everything that checks a subject runs it: the pre-push hook on the branch's
  tip, `pr-policy` on the title, which the squash commits, and
  `tools/policy/commit_policy.sh` on the commits themselves, those since the
  last release in the release-candidate's gate and those `promote` puts on
  `main`, where it warns (a subject already on `staging` is fixed only by
  rewriting it).
- Cite decision ids inline where relevant: `ARCH-N`, `REQ-N`.
- **Every commit cites its issue**, in the subject prefix: `OC-N` is issue N on
  `openchime/openchime`, the project's public issue tracker, whose numbers are
  stable identifiers.
  `pr-policy` checks N is open there, and the release closes it.
  `tools/policy/refs.sh` refuses a tracker prefix with a number in any file.
- **No file cites an issue number — a commit message is the only place one
  belongs.** Not source, not scripts, not the workflows, not the documents.
  Comments explain themselves, or cite a `REQ-N` / `ARCH-N`: [REQUIREMENTS.md](../REQUIREMENTS.md) and
  [ARCHITECTURE.md](../ARCHITECTURE.md) are stable documents living in this repository, and their ids
  identify rather than position. An issue number in a file is a pointer with no
  integrity — it rots the moment the issue is closed, renamed, merged or
  superseded, and nothing in the file can tell the reader that it has.

  Instead of pointing at an issue, say the thing: "the daemon exits 0 when it
  cannot start, which systemd reads as success". The prose survives the tracker.

  **This is enforced.** `tools/policy/refs.sh` fails on a hash followed by
  digits and on a tracker URL ending in a number. Both suites run it before
  their tests, and `pr-policy` over every pull request's tree.
  A bare link to the tracker carrying no number is fine — and note the rule
  applies to this file too, which is why the patterns above are described rather
  than written out.
- **Never** add a `Co-Authored-By:` or any attribution trailer naming Claude /
  Anthropic. The attribution scan (`tools/policy/attribution_scan.sh`)
  checks author, committer, and message on every pull request (a step of
  `pr-policy`, so a match fails the required check `pr policy`), over the commits since
  the last release in the release-candidate's gate, and over what `promote` puts on
  `main`, and **rejects** matches: the pull request cannot merge, and the
  release-candidate or the promotion is refused. `main` is never force-pushed, and
  `staging` only in this one case: a violation on `staging` (the squash
  GitHub commits can add a trailer the title never had). An admin rewrites
  `staging` from the commit before it, keeping every later commit (an
  interactive rebase that rewords or drops only that commit), and pushes it
  with `git push --force-with-lease`, relaxing `staging`'s protection for that
  push alone. No release-candidate of the violating commit can be made, so it
  cannot reach `main`; documentation already promoted from rewritten commits is still
  recognised by its patch-id.

## Adding a setting

A daemon setting is one row in `libs/openchimed/src/ocd/config.table.c`: its name, kind, range
or values, default, class (operator, managed, or development) and one line of
meaning. Nothing else: the loader reads it from the row, [CONFIG.md](./CONFIG.md)'s reference
and `tools/packaging/openchimed.env` are what `build/openchimed
--config-reference` and `--config-env` print from it (replace them with that
output when a row changes), and `openchimed --check-config` reports it. No
`getenv` appears outside the loader, and no name the registry does not know
appears anywhere. A client setting goes through
`libs/ocsys/src/ocs/env.c` and a `CLIENT` row, so the name is known. A test input is a
`CFG_DEV` row named `OPENCHIME_DEV_*`, read through `ocs_env_dev` on a client: it
does nothing unless `OPENCHIME_MODE=development` ([CONFIG.md](./CONFIG.md) "Mode").

## Keeping CI small

One suite, defined once (`.github/workflows/suite.yml`), and nothing else runs a
test ([TESTING.md](./TESTING.md) §1): on every pull request into `staging`, and
once per release-candidate on the staging tip. The
suites are under `tests/` ([STRUCTURE.md](../STRUCTURE.md) §6); the release's artifact checks are
`tools/dist/` and the nightly suite's drivers `tools/nightly/`; the make
targets call them, and the workflows call only the targets. No test runs on a person's machine, in a release or in a
promotion. The release's check of what it published is release verification,
not a test: `tools/release/smoke.sh`, which runs every check in
`tools/release/smoke/`.

A compile error is found locally, not in CI: `make build` runs before the
commit, and `.githooks/pre-push` refuses a
tree it did not build (a documentation-only change excepted). The hooks are on once per
clone: `git config core.hooksPath .githooks` ("Starting a feature"). A pull
request is pushed once its work is complete, since each push runs the suite.
The suite's jobs have no timeout ([TESTING.md](./TESTING.md) §1): a hang is a broken test, and is seen as one.

## Billed minutes

GitHub bills every job rounded up to a whole minute, plus its set-up. So each workflow has the fewest jobs its environments allow: `release-candidate.yml` runs `test`, `stage` and `publish`, and `test` the suite's parts, a job each, since two of them on one runner would share its ports and wait on each other; `release.yml` runs `prepare`, `deploy` and `finish`, and `unreserve` only after a failure; `pr-policy.yml` and `promote.yml` run one job each. There is no dry run: `prepare` refuses before anything changes.

The same eight rules hold in all three repositories, in these words:

1. **Build once, reuse by key.** What one job builds, a later job or run reuses by a key of what it was built from; nothing is built twice.
2. **The release repeats no work the release-candidate did.** It checks what it was given, by digest, and publishes it.
3. **No duplicate checks.** One step owns each check, and no other step repeats it.
4. **Tools are pinned binaries in a cache.** An `apt` install is only for a package the runner image lacks, and says why on the line before (`# apt: …`).
5. **A part of the suite stops at its first failure.** A failed run bills no further than the failure.
6. **Every network step has a timeout.** Every step that reaches the network, and every job but the suite's, has `timeout-minutes`; an advisory step has one attempt and a minute.
7. **The same job shape in all three.** No job is merged across environments.
8. **The suite prints its parts' times**, so where the time goes is in its log.

## CI

Two workflows run on a pull request, and nothing runs on a push.
`pr-test.yml` runs the suite ([TESTING.md](./TESTING.md) §1), every part on a
runner of its own and every flow's frames captured twice, the two compared; its
last job, `pr test`, passes only when all of them did.
`pr-policy.yml` runs the policy checks, not tests: the pull request's title
(`tools/policy/subject.sh`) and empty body, that the title names an open
issue, the tree's issue references (`tools/policy/refs.sh`, from the base
branch), and the attribution scan, all steps of one job, `pr policy`, the
other required check on `staging`; the branch need not be up to date to merge.

The suite runs again in the **release-candidate** (`release-candidate.yml`),
dispatched by hand on `staging` for its tip once the maintainers have graded
it and approved it:

    gh workflow run release-candidate.yml --ref staging

It runs three stages:

| Job | Environment | What it does |
|---|---|---|
| `test` (`test.yml`) | none | On `ubuntu-24.04`. The gate, then the suite's jobs (below), and beside them the Linux client's `.deb`, `.rpm` and Flatpak for amd64 and arm64, built and checked (`make dist PART=linux-client`) on Ubuntu 24.04, the client's floor, and handed to `stage`. |
| `stage` | `release` | On `ubuntu-24.04`, whose glibc 2.39 is the release binary's floor. Reports the release credentials; builds what a release ships — both daemons with their data and packages, the images and their manifest list, and the Windows clients with their installer and MSIX — each built and checked by `make dist` (PART=packages, image, windows); takes the Linux client's packages from `test` as they are; stores the daemon trees and packages, the client's packages, the Windows binaries and the images by commit, in the signed manifest. |
| `publish` | `release` | Reads the stored build back and verifies it, tags the commit `release-N-rcK`, tags the image, publishes the prerelease, and copies all of it to the public repository. |

The gate refuses any ref but staging's tip, a commit already released or
already a release-candidate, and one `main` cannot take next; it checks the
commits since the last release (the attribution scan refuses; the commit
policy warns). Then:

- **the suite** ([TESTING.md](./TESTING.md) §1): the commit built once, then each
  part on a runner of its own, the flows against the baseline; each job checks
  that nothing was written outside `build/`.
- **`make dist PART=linux-client`**, for `ARCH=x86_64` and then `ARCH=aarch64` —
  the Linux client's `.deb`, `.rpm` and Flatpak, under the number a release
  of the build takes, and their checks; arm64 cross-compiled on the same
  x86 runner against pinned sysroots, with no emulation and no arm64
  package installed ([TESTING.md](./TESTING.md)).

Only when all of them pass does `stage` build anything. It compiles the release
with Ubuntu 24.04's gcc 12, and the arm64 daemon with Ubuntu's gcc 12 cross packages
on the same x86 runner (`make ARCH=aarch64`); no compiler is fetched for
either. Everything runs on Linux,
the Windows packaging included (NSIS, makemsix). Every vendored library and
toolchain is cached by the script that builds it, one cache per library keyed
by its version, its own script and the compiler that builds it, so a change to
one script rebuilds that library alone; a cache is saved as soon as the step
that builds it has run, and a cache unused for seven days is evicted. The
Linux client's pinned build inputs are cached the same way, by the files that
pin them: the Freedesktop SDK and runtime with the sysroot over each
architecture's SDK, one cache keyed by
`tools/packaging/linux_client/freedesktop_runtime.conf` and its script, and the
Ubuntu 24.04 arm64 sysroot with the packages it is unpacked from, keyed by
`tools/build/sysroot_ubuntu_arm64.list` and its script ([VENDORS.md](./VENDORS.md) §2).
`tools/manual/toolchains.sh` says, when run by hand, whether a pinned toolchain is
behind upstream.

**A failure there holds back the release-candidate.** Find the commit, fix it
on a branch like any other change, and dispatch the release-candidate again on
the new tip.

**A flaky test is a bug** ([TESTING.md](./TESTING.md) §2.3a). A test that gives a different
result on the same code gets an issue when it is first seen, and is fixed or
removed before the next merge to `staging`. A failed run, local or in CI, is
never re-run to get a pass, and a pass on a re-run counts for nothing.

See [TESTING.md](./TESTING.md) for the suite.

**A library the daemon links needs its licence notice.** A component added to
the daemon's build under `build/deps/` needs an `emit` line in
`tools/packaging/licenses.sh`, under the same `TTS`, `STT` or `SUM` condition the
build uses, so the notice travels with every binary that links it, in all
eight combinations. `LICENSES_LIST=1 tools/packaging/licenses.sh` lists the
texts it would include, to compare with what the build links.

**Every network call retries a failed connection.** Every workflow sets `BASH_ENV` to `.github/net-retry.bash`, so every bash step, and every bash script it runs, gets it: `git`, `gh` and `ssh-keyscan` (GitHub); `skopeo`, `docker`, `buildah` and `flyctl` (Fly's registry, API and builder); `curl`; and `dotnet restore`, while `rclone`, `npm` and NuGet are told through their own settings to retry harder and give up on a stall. Each attempt is bounded, so a stalled connection fails instead of hanging, and a call that failed in the connection (a timeout, a dropped, reset or refused connection, a 5xx) is retried with backoff, up to four times. A real refusal, such as a rejected push, a missing ref or image, a 4xx or a failed health check, fails at once.

**The nightly** ([TESTING.md](./TESTING.md) §2.2b) runs in `nightly.yml` on
`openchime/openchime`, on its free runners, at 02:17 UTC and when dispatched:
one job a shard of `make test-nightly` (`make test-nightly SHARD=list` names
them): `SHARD=<harness>`, five hours of fuzzing each, since every harness's
hours together are longer than one job may run, and `SHARD=threads` and
`SHARD=memory`, the sanitizer passes; each on `main`, what is released,
restoring the last night's corpus and history from the repository's Actions
artifacts and uploading them again, kept 90 days. The release-candidate
replays the corpora it grows (`make test-rc`). It gates nothing and runs only
there (`github.repository`), not in the private repository. The end-to-end
proof's baseline frames are kept by their manifest's hash in a bucket of their
own, which the `BASELINE_BUCKET` variable names, apart from the release's
buckets ([TESTING.md](./TESTING.md) §2.2c). They are captured only by `test-baseline.yml`,
started by hand on `staging` for its tip, named as its `commit` input, which
runs the suite's `capture` (`make test-baseline`) on the runner with `BASELINE_S3_WRITE_ACCESS_KEY` and
`BASELINE_S3_WRITE_SECRET_KEY`, the one key that may write the bucket's
`baseline/`; the release-candidate reads them with `BASELINE_S3_ACCESS_KEY` and
`BASELINE_S3_SECRET_KEY`, a read-only key. `nightly-findings.yml` runs in the private repository at 05:17
UTC and files what the night found ("Security", below), with two secrets:
`NIGHTLY_AGE_KEY`, the private key for `tools/nightly/nightly.pub`, and
`NIGHTLY_ADVISORY_TOKEN`, a token that can read `openchime/openchime`'s
artifacts and write its issues and security advisories.

## Releases

The maintainers cut releases; a contributor does nothing for one. A
release-candidate runs the suite on the `staging` tip, builds and stores
what a release ships, by commit, and tags it `release-N-rcK`, published as a
prerelease; a release takes one release-candidate and publishes the same
binaries, numbered N, to apt, dnf, the Linux client's Flatpak repository,
the container registries and the GitHub release (the tarballs, the Linux
client's Flatpak bundles, the Windows installer, and the Pulse API's
description, `openapi.json` and `asyncapi.json`, which the release-candidate
writes with `make dist PART=api-spec`; [API.md](./API.md) §12), appends a `Release N`
snapshot to `main`, closes the issues it shipped, those of the
documentation it carries included, removes the workflow label each one
carries, `parked` included (from one closed already too; only its type stays), and sends the list of them, each as filed,
to the control plane for the release notes (`release-candidate.yml`,
`release.yml`; its `finish` job sends to the
address the `CONTROL_PLANE_URL` repository variable names). Each release-candidate, release and
promotion is then copied to the public repository (`openchime/openchime`): its
`staging`, the tag, the GitHub release and `main`, fast-forward only. Between releases, `promote.yml`
appends `Documentation` snapshots to `main`. No compiler and no test runs
after the release-candidate. A build is identified by its commit and a release by its number;
[UPGRADING.md](./UPGRADING.md) says how the two relate and how a self-hoster
upgrades. A change that alters what an operator must do on upgrade adds a
section to [UPGRADING.md](./UPGRADING.md) in the same pull request.

A release takes one release-candidate, by its tag:

    gh workflow run release.yml --ref release-N-rcK

| Job | Environment | What it does |
|---|---|---|
| `prepare` | `release` | Refuses any ref but a release-candidate's tag; resolves it to its commit and number; checks every credential and the public tracker's token; fetches the stored build and verifies it; checks the number is the next one and that `main` can take the commit; then, last, reserves the number as the `release-N` tag. |
| `deploy` | `release` | Publishes the packages the release-candidate wrapped under N (the daemon's `.deb`, `.rpm` and tarballs, and the Linux client's `.deb`, `.rpm` and Flatpak bundles; `prepare` refuses a build wrapped under another number), builds the Windows installer and MSIX (signed when configured), moves `main`, publishes the apt and dnf repositories, with the daemon and the client side by side, and the client's Flatpak repository to both buckets, the GitHub release (the tarballs, the Flatpak bundles, the Windows installer, `openapi.json` and `asyncapi.json`) and the images, then verifies what it published (`tools/release/smoke.sh`). |
| `finish` | `release` | Closes the shipped issues and removes their workflow labels, sends the release notes, removes the release-candidates of N, and copies `main`, `staging`, the tag and the release to the public repository; a failure in any part is reported and the rest still run. |
| `unreserve` | `release` | Only after a failure before anything was published: returns the number. |

There is no dry run. Everything a release must be is checked in `prepare`
before the number is reserved, so a release that cannot go ahead stops there
with nothing changed; one that fails later, before the apt index is written,
gives its number back, and one that fails after it is finished by re-running
its failed jobs. The Store's `.msix` is the run's `windows-x64` artifact.

## Security

Report a vulnerability privately, through GitHub's private vulnerability
reporting on [`openchime/openchime`](https://github.com/openchime/openchime/security)
("Report a vulnerability"), not in a public issue. Once its fix is ready it
gets a plainly worded `OC` issue, which the fixing commit cites.

**What the nightly finds** ([TESTING.md](./TESTING.md) §2.2b) is filed the same way,
without anyone reading a public log. The public repository's nightly run
seals what it finds with `age` to a key whose private half only the private
repository holds; there, `nightly-findings.yml` opens it each morning, groups
the findings by harness and the top of the stack, and for each one not filed
before opens an issue on `openchime/openchime` titled "Security issue",
labelled `security`, that says nothing more, and a draft security advisory
holding the report and the input, whose summary names the issue. Only the
advisory links the two. The issue is groomed and fixed like any other; the
details become public when the advisory is published, once the fix ships. The
same workflow fails, and so mails the maintainers, when the newest nightly
record is more than two days old.

## Cross-repo

- This public repo holds the daemon, the client app-core, the wire protocol, and
  the shared **requirements/specs** (`REQ-N`) + architecture (`ARCH-N`). The
  federated services' **implementation** lives elsewhere: **share the
  contract, keep the implementation**.
- A federated service sometimes needs something of the daemon; that lands here
  as ordinary `ARCH-N` / `REQ-N` items (e.g. a max-registered-users cap, and
  the daemon's outbound client for enrollment and push).
