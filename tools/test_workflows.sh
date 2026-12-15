#!/usr/bin/env bash
# Structural checks on the release workflows (B06-R2 / B12-O3, PH-15).
#
# These are the constraints that cannot be verified by running the workflow:
# every action must be pinned to a commit, every release workflow must deny
# write by default and grant it only to the release job, the signing job must
# not inherit a writable token, and the dependencies of the job that holds
# FIRMWARE_SIGNING_KEY must be hash-pinned. All of them are cheap and invisible
# in a diff once they regress, so they get a check instead of a comment.
#
#     tools/test_workflows.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WF="$ROOT/.github/workflows"
fail() { echo "FAIL: $*" >&2; exit 1; }

# 1. Every `uses:` is a 40-hex commit, with the human-readable version beside it.
#    A tag or branch is code that changes without a commit: it runs with what-
#    ever permissions the job has, including the signing key's job.
uses_total=$(grep -rhc "uses:" "$WF"/*.yml | awk '{s+=$1} END {print s+0}')
uses_pinned=$(grep -rh "uses:" "$WF"/*.yml | grep -c "@[0-9a-f]\{40\}" || true)
[[ "$uses_total" -gt 0 ]] || fail "no uses: lines found"
[[ "$uses_total" -eq "$uses_pinned" ]] \
  || fail "$((uses_total - uses_pinned)) of $uses_total uses: lines are not pinned to a 40-hex SHA"
uncommented=$(grep -rh "uses:" "$WF"/*.yml | grep -c "@[0-9a-f]\{40\} # " || true)
[[ "$uses_total" -eq "$uncommented" ]] \
  || fail "every SHA pin needs a trailing '# vX.Y.Z' so the next bump is reviewable"

# 2. Both release workflows deny by default and grant write to release only.
for wf in firmware-release.yml desktop-release.yml; do
  python3 - "$WF/$wf" <<'PY' || fail "$wf permissions"
import sys
import yaml

doc = yaml.safe_load(open(sys.argv[1]))
top = doc.get("permissions")
if top != {"contents": "read"}:
    sys.exit(f"top-level permissions must be contents: read, got {top!r}")
for name, job in doc["jobs"].items():
    perms = job.get("permissions")
    if name == "release":
        if perms != {"contents": "write"}:
            sys.exit(f'release job must ask for contents: write, got {perms!r}')
    elif perms is not None:
        sys.exit(f"job {name} should inherit the read-only default, not {perms!r}")
PY
done

# 3-5. Signing-side checks on firmware-release.yml.
python3 - "$WF/firmware-release.yml" <<'PY' || fail "firmware-release.yml signing job"
import sys
import yaml

doc = yaml.safe_load(open(sys.argv[1]))
sign = doc["jobs"]["sign"]

# 3. The signing job is behind the protected environment.
if sign.get("environment") != "firmware-release":
    sys.exit("sign job must run in the firmware-release environment")

# 4. The sign job installs from the lock file with hashes required; a version
#    pin alone still accepts a re-uploaded wheel with the same version.
runs = "\n".join(str(step.get("run", "")) for step in sign["steps"])
if "--require-hashes -r tools/firmware-signing-lock.txt" not in runs:
    sys.exit("sign job must install with --require-hashes from firmware-signing-lock.txt")

# 5. The signing job's tag check runs before the signature is produced.
names = [step.get("name", "") for step in sign["steps"]]
if "Check the tag can be published" not in names:
    sys.exit("sign job must validate the tag before signing")
if names.index("Check the tag can be published") > names.index("Sign manifest"):
    sys.exit("tag validation must run before Sign manifest")
PY

# 6. Every lock file entry carries at least one hash; pip would otherwise fall
#    back to the index for that package.
python3 - "$ROOT/tools/firmware-signing-lock.txt" <<'PY' || fail "signing lock hashes"
import re
import sys

text = open(sys.argv[1]).read()
entries = re.findall(
    r"^([A-Za-z0-9_.-]+==[^\s\\]+)[^\n]*\n((?:[ \t]+--hash=[^\n]*\n?)*)",
    text,
    re.MULTILINE,
)
if not entries:
    sys.exit("no pinned requirements found")
for name, block in entries:
    if len(re.findall(r"--hash=sha256:", block)) < 2:
        sys.exit(f"{name} needs more than one hash to cover the runner platforms")
print(f"signing lock: {len(entries)} pinned requirement(s), "
      f"{len(re.findall(r'--hash=sha256:', text))} hash(es)")
PY

# 7. Dependabot keeps the pins moving; without it a SHA pin means "frozen
#    forever", which is its own supply-chain problem.
[[ -f "$ROOT/.github/dependabot.yml" ]] || fail "no dependabot.yml for github-actions"
grep -q "package-ecosystem: github-actions" "$ROOT/.github/dependabot.yml" \
  || fail "dependabot.yml does not cover github-actions"

echo "workflows: PASS ($uses_pinned pinned action refs)"
