#!/usr/bin/env bash
# scripts/nightly/file_findings.sh [--now <seconds since 1970>]
#
# Files what the nightly run found (docs/details/CONTRIBUTING.md, "Security"):
#
#   1. downloads the newest nightly-sealed-<harness> and nightly-history-<harness>
#      artifacts of the public repository's nightly run;
#   2. unseals each with the private key (NIGHTLY_AGE_KEY, the identity's text);
#   3. groups the findings into bugs: one bug is one harness and the top three
#      frames of its sanitizer report, its signature the SHA-256 of those;
#   4. for each signature not already in one of the repository's security
#      advisories (draft or published), opens an issue titled "Security issue",
#      labelled security and needs-grooming, whose title and body name nothing
#      about it, and then a draft security advisory whose description starts
#      with the issue's OC-<n> and holds the signature, the harness, the
#      commit, the sanitizer report and the input (base64). The link between
#      the two is in the advisory alone.
#   5. fails, naming the age, when the newest history record is more than two
#      days older than --now (default: the clock), so a nightly run that has
#      stopped is noticed through the failed run's mail.
#
# NIGHTLY_REPO is the public repository (default openchime/openchime). AGE
# replaces `age` on PATH. It talks to GitHub through gh, with a token that can
# read the repository's artifacts and write its issues and advisories
# (GH_TOKEN).
#
# Needs: gh, age, python3.
# Run by: .github/workflows/nightly-findings.yml (the private repository).
# Tested by: scripts/test/suite/nightly.sh, against a stand-in gh and sealed
# fixtures.
set -euo pipefail
cd "$(dirname "$0")/../.."
now=$(date +%s)
while [ $# -gt 0 ]; do
    case "$1" in
        --now) now=${2:?--now takes seconds since 1970}; shift 2 ;;
        *) echo "usage: scripts/nightly/file_findings.sh [--now <seconds>]" >&2; exit 2 ;;
    esac
done
: "${NIGHTLY_AGE_KEY:?NIGHTLY_AGE_KEY holds the private key}"
repo=${NIGHTLY_REPO:-openchime/openchime}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
umask 077
printf '%s\n' "$NIGHTLY_AGE_KEY" > "$tmp/identity"

python3 -I - "$repo" "$tmp" "$now" "$(pwd)/scripts/nightly/unseal.sh" <<'PY'
import base64, hashlib, json, os, re, subprocess, sys, zipfile
repo, tmp, now, unseal = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]

def gh(*args, data=None):
    r = subprocess.run(["gh", *args], input=data, capture_output=True)
    if r.returncode != 0:
        sys.exit(f"file_findings: gh {' '.join(args[:2])} failed: {r.stderr.decode(errors='replace').strip()}")
    return r.stdout

# 1. The newest artifact of each name.
arts = json.loads(gh("api", f"repos/{repo}/actions/artifacts?per_page=100"))["artifacts"]
newest = {}
for a in arts:
    if a.get("expired"): continue
    n = a["name"]
    if (n.startswith("nightly-sealed-") or n.startswith("nightly-history-")) and \
       (n not in newest or a["created_at"] > newest[n]["created_at"]):
        newest[n] = a
def fetch(a, into):
    z = os.path.join(tmp, f"{a['id']}.zip")
    open(z, "wb").write(gh("api", f"repos/{repo}/actions/artifacts/{a['id']}/zip"))
    zipfile.ZipFile(z).extractall(into)

# The history: the newest record's time, and each harness's newest commit.
latest, commit_of = 0, {}
for n, a in newest.items():
    if n.startswith("nightly-history-"):
        d = os.path.join(tmp, "history", n)
        fetch(a, d)
        for f in os.listdir(d):
            for line in open(os.path.join(d, f), errors="replace"):
                try: r = json.loads(line)
                except ValueError: continue
                t = int(r.get("time", 0))
                latest = max(latest, t)
                h = r.get("harness", "")
                if h and t >= commit_of.get(h, (0, ""))[0]: commit_of[h] = (t, r.get("commit", ""))

# 2. Unseal.
found = os.path.join(tmp, "found")
for n, a in sorted(newest.items()):
    if not n.startswith("nightly-sealed-"): continue
    h = n[len("nightly-sealed-"):]
    d = os.path.join(tmp, "sealed", h)
    fetch(a, d)
    for f in os.listdir(d):
        if f.endswith(".age"):
            subprocess.run([unseal, os.path.join(d, f), os.path.join(tmp, "identity"),
                            os.path.join(found, h)], check=True)

# 3. Group: each input with its report, the report's top three frames.
FRAME = re.compile(r"^\s*#([0-2]) 0x[0-9a-f]+ in (\S+)")
def frames(text):
    out = {}
    for line in text.splitlines():
        m = FRAME.match(line)
        if m and m.group(1) not in out: out[m.group(1)] = m.group(2)
        if len(out) == 3: break
    return [out[k] for k in sorted(out)]

bugs = {}
for h in sorted(os.listdir(found)) if os.path.isdir(found) else []:
    d = os.path.join(found, h)
    log = open(os.path.join(d, "run.log"), errors="replace").read() if os.path.exists(os.path.join(d, "run.log")) else ""
    # Each report ends with the line naming the input it wrote.
    reports = {}
    chunk = []
    for line in log.splitlines():
        chunk.append(line)
        m = re.search(r"Test unit written to (\S+)", line)
        if m:
            reports[os.path.basename(m.group(1))] = "\n".join(chunk[-200:])
            chunk = []
    if h == "threads" and os.path.exists(os.path.join(d, "report.txt")):
        text = open(os.path.join(d, "report.txt"), errors="replace").read()
        items = [("report.txt", text, b"")]
    else:
        items = []
        for f in sorted(os.listdir(d)):
            if re.match(r"(replay-)?(crash|timeout|oom|leak|slow-unit)-", f):
                items.append((f, reports.get(f, ""), open(os.path.join(d, f), "rb").read()))
    for name, text, data in items:
        sig = hashlib.sha256((h + "\n" + "\n".join(frames(text))).encode()).hexdigest()
        bugs.setdefault(sig, {"harness": h, "report": text, "input": data, "name": name})

# 4. File the new ones.
known = set()
adv = json.loads(gh("api", f"repos/{repo}/security-advisories?per_page=100"))
for a in adv:
    known.update(re.findall(r"Signature: ([0-9a-f]{64})", a.get("description") or ""))
filed = 0
for sig, b in sorted(bugs.items()):
    if sig in known: continue
    issue = json.loads(gh("api", "-X", "POST", f"repos/{repo}/issues", "--input", "-", data=json.dumps({
        "title": "Security issue",
        "body": "Details are held privately until the fix ships.",
        "labels": ["security", "needs-grooming"]}).encode()))
    n = issue["number"]
    desc = (f"OC-{n}\n\nSignature: {sig}\nHarness: {b['harness']}\nCommit: {commit_of.get(b['harness'], (0, 'unknown'))[1]}\n"
            f"Input file: {b['name']}\n\n"
            f"Sanitizer report:\n```\n{b['report'][-20000:]}\n```\n\n"
            f"Input (base64):\n```\n{base64.b64encode(b['input']).decode()}\n```\n")
    gh("api", "-X", "POST", f"repos/{repo}/security-advisories", "--input", "-", data=json.dumps({
        "summary": f"OC-{n}", "description": desc,
        "vulnerabilities": [{"package": {"ecosystem": "other", "name": "openchime"}}]}).encode())
    filed += 1
print(f"file_findings: {len(bugs)} bug(s) found, {filed} newly filed")

# 5. Staleness, from the history read above.
age_days = (now - latest) / 86400 if latest else None
if age_days is None or age_days > 2:
    sys.exit(f"file_findings: the newest nightly record is "
             f"{'missing' if age_days is None else f'{age_days:.1f} days old'}: the nightly run has stopped")
PY
