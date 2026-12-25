#!/usr/bin/env bash
# Firmware manifest signing and verification (docs/PQC.md "发布资产签名").
#
# Covers the full offline path without a GitHub release:
#   sign -> verify -> tamper detection -> TypeScript client agreement
#
# The test uses a throwaway key pair in a temp dir. The pinned release key in
# web/src/services/firmware/firmwarePublicKey.json is only read, never needed
# for signing here.
#
#     tools/test_firmware_manifest.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-fw-manifest.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

if [[ -x "$ROOT/.venv/bin/python" ]]; then
  PYTHON="$ROOT/.venv/bin/python"
else
  PYTHON="${PYTHON:-python3}"
fi

"$PYTHON" - <<'PY' || { echo "error: firmware signing needs cryptography >= 50 (ML-DSA-65)" >&2; exit 1; }
from cryptography.hazmat.primitives.asymmetric import mldsa
PY

DATA="$BUILD_DIR/data"
mkdir -p "$DATA" "$BUILD_DIR/release"

# Two fake board images; content is irrelevant, only its hash matters.
head -c 4096 /dev/urandom > "$DATA/ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin"
head -c 8192 /dev/urandom > "$DATA/ToothBridgeFirmware_8MB_MBEDTLS.bin"

"$PYTHON" "$ROOT/tools/firmware_signing_key.py" init \
  --private-key "$BUILD_DIR/key.json" \
  --public-key "$BUILD_DIR/public.json" > /dev/null

fingerprint="$("$PYTHON" -c "import json,sys;print(json.load(open(sys.argv[1]))['sha256'])" "$BUILD_DIR/public.json")"

sign() {
  "$PYTHON" "$ROOT/tools/sign_firmware.py" sign \
    --tag fw-v0.0.1-test \
    --private-key "$BUILD_DIR/key.json" \
    --public-key "$BUILD_DIR/public.json" \
    --out-dir "$BUILD_DIR/release" \
    "$DATA"/ToothBridgeFirmware_*.bin > /dev/null
  cp "$DATA"/*.bin "$BUILD_DIR/release/"
}

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# 1. Round trip.
sign
"$PYTHON" "$ROOT/tools/sign_firmware.py" verify \
  --public-key "$BUILD_DIR/public.json" \
  --expected-fingerprint "$fingerprint" \
  "$BUILD_DIR/release" > /dev/null || fail "signature round trip"
echo "PASS sign/verify round trip"

# 2. Manifest fields the browser relies on.
"$PYTHON" - "$BUILD_DIR/release/manifest.json" <<'PY' || fail "manifest fields"
import json, sys
doc = json.load(open(sys.argv[1]))
assert doc["version"] == 1, doc["version"]
assert doc["tag"] == "fw-v0.0.1-test", doc["tag"]
files = {b["file"]: b for b in doc["boards"]}
assert files["ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin"]["flashSize"] == "4MB"
assert files["ToothBridgeFirmware_8MB_MBEDTLS.bin"]["flashSize"] == "8MB"
assert files["ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin"]["board"] == "4MB_MBEDTLS_LED48"
assert files["ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin"]["label"] == "4MB MBEDTLS LED48"
assert files["ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin"]["size"] == 4096
for board in doc["boards"]:
    assert len(board["sha256"]) == 64 and board["sha256"].islower()
PY
echo "PASS manifest fields"

# 3. A modified manifest must fail verification.
cp -r "$BUILD_DIR/release" "$BUILD_DIR/tampered-manifest"
"$PYTHON" - "$BUILD_DIR/tampered-manifest/manifest.json" <<'PY'
import json, sys
path = sys.argv[1]
doc = json.load(open(path))
doc["boards"][0]["size"] += 1
json.dump(doc, open(path, "w"))
PY
if "$PYTHON" "$ROOT/tools/sign_firmware.py" verify \
  --public-key "$BUILD_DIR/public.json" "$BUILD_DIR/tampered-manifest" > /dev/null 2>&1; then
  fail "modified manifest accepted"
fi
echo "PASS modified manifest rejected"

# 4. A modified binary must fail verification.
cp -r "$BUILD_DIR/release" "$BUILD_DIR/tampered-binary"
printf 'x' >> "$BUILD_DIR/tampered-binary/ToothBridgeFirmware_8MB_MBEDTLS.bin"
if "$PYTHON" "$ROOT/tools/sign_firmware.py" verify \
  --public-key "$BUILD_DIR/public.json" "$BUILD_DIR/tampered-binary" > /dev/null 2>&1; then
  fail "modified binary accepted"
fi
echo "PASS modified binary rejected"

# 5. A missing binary must fail verification.
cp -r "$BUILD_DIR/release" "$BUILD_DIR/missing-binary"
rm "$BUILD_DIR/missing-binary/ToothBridgeFirmware_8MB_MBEDTLS.bin"
if "$PYTHON" "$ROOT/tools/sign_firmware.py" verify \
  --public-key "$BUILD_DIR/public.json" "$BUILD_DIR/missing-binary" > /dev/null 2>&1; then
  fail "missing binary accepted"
fi
echo "PASS missing binary rejected"

# 5b. Shape constraints the browser applies. Each case is signed *after* the
#     offending change, so the signature itself is valid: the only thing that
#     can reject it is the constraint under test. verify() and sign() both run
#     check_manifest_shape(), so a shape the client refuses never gets published.
sign_shaped() {
  local name="$1" mutate="$2"
  "$PYTHON" - "$ROOT/tools" "$BUILD_DIR" "$name" "$mutate" <<'PY'
import base64, importlib.util, json, sys
from pathlib import Path

tools, build, name, mutate = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4]
spec = importlib.util.spec_from_file_location("sign_firmware", tools / "sign_firmware.py")
sf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sf)

doc = json.loads((build / "release" / "manifest.json").read_text())
exec(mutate, {"doc": doc})
signature = sf.load_private_key(build / "key.json").sign(sf.canonical_bytes(doc))
out = build / name
out.mkdir(parents=True, exist_ok=True)
(out / "manifest.json").write_text(sf.format_manifest(doc))
(out / "manifest.json.sig").write_text(base64.b64encode(signature).decode() + "\n")
for board in doc["boards"]:
    # A mutated entry may not name a real asset; the gate under test runs
    # before any file is opened, so the copy is best effort.
    source = build / "release" / board["file"].split("/")[-1]
    if source.is_file():
        (out / board["file"]).write_bytes(source.read_bytes())
PY
  if "$PYTHON" "$ROOT/tools/sign_firmware.py" verify \
    --public-key "$BUILD_DIR/public.json" "$BUILD_DIR/$name" > /dev/null 2>&1; then
    fail "manifest shape accepted: $name"
  fi
}

# The tag is a URL path segment and the release workflow passes $GITHUB_REF_NAME
# through unchanged: `fw-v1.0.0+build` and `fw-v1/hotfix` are legal git tags that
# the browser rejects. A release signed with one of them makes every later
# `npm run build` exit 1 until a conforming tag is published. (B06-R1)
i=0
for tag in '"fw-v1.0.0+build/1"' '"fw-v1/hotfix"' '"v1.0.0"' '"fw-v1.0.0-"' '"fw-v1.0.0/../x"'; do
  i=$((i + 1))
  sign_shaped "tag-$i" "doc['tag'] = $tag"
done
# The remaining validateManifest() constraints. Nothing downstream would catch
# these: the release job reports PASS and the release is published.
sign_shaped "version" "doc['version'] = 2"
sign_shaped "version-float" "doc['version'] = 1.0"
sign_shaped "no-boards" "doc['boards'] = []"
sign_shaped "file-path" "doc['boards'][0]['file'] = '../../etc/shadow'"
sign_shaped "file-prefix" "doc['boards'][0]['file'] = 'firmware.bin'"
sign_shaped "sha256-short" "doc['boards'][0]['sha256'] = 'abc'"
sign_shaped "size-zero" "doc['boards'][0]['size'] = 0"
sign_shaped "size-float" "doc['boards'][0]['size'] = 4096.0"
sign_shaped "flash-size" "doc['boards'][0]['flashSize'] = '4'"
sign_shaped "missing-field" "del doc['boards'][0]['label']"
sign_shaped "duplicate-board" "doc['boards'][1]['file'] = doc['boards'][0]['file']"

if "$PYTHON" "$ROOT/tools/sign_firmware.py" verify \
  --public-key "$BUILD_DIR/public.json" "$BUILD_DIR/extra-field" > /dev/null 2>&1; then
  fail "unknown manifest field accepted"
fi
echo "PASS manifest shape gate rejects what the browser rejects"

# A non-ASCII value cannot be canonicalized at all: json.dumps would escape it
# and JSON.stringify would not, so the signed bytes would depend on the side.
if "$PYTHON" - "$ROOT/tools" > /dev/null 2>&1 <<'PY'
import importlib.util, sys
from pathlib import Path
spec = importlib.util.spec_from_file_location("sign_firmware", Path(sys.argv[1]) / "sign_firmware.py")
sf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sf)
sf.canonical_bytes({"label": "4MB 主板"})
PY
then
  fail "non-ASCII canonical form accepted"
fi
echo "PASS unknown field and non-ASCII value rejected"

# 6. The browser's canonical bytes must match the signer's. If they drift, the
#    app rejects every genuine release.
if ! command -v node >/dev/null 2>&1; then
  echo "SKIP TypeScript canonical form (node not found)"
  echo "Firmware manifest: PASS"
  exit 0
fi
cat > "$BUILD_DIR/check.mjs" <<'MJS'
import { readFileSync } from "node:fs";

import {
    parseManifest,
    verifyManifestSignature,
    verifyBinary,
    canonicalManifestBytes,
} from "PACKAGE/src/services/firmware/manifest.ts";

const dir = process.argv[2];
const publicKeyPath = process.argv[3];
const manifest = parseManifest(readFileSync(`${dir}/manifest.json`, "utf8"));
const signature = readFileSync(`${dir}/manifest.json.sig`, "utf8");
const key = JSON.parse(readFileSync(publicKeyPath, "utf8"));

await verifyManifestSignature(manifest, signature, key);
for (const board of manifest.boards) {
    await verifyBinary(new Uint8Array(readFileSync(`${dir}/${board.file}`)), board);
}
console.log(`TS-CANONICAL ${Buffer.from(canonicalManifestBytes(manifest)).toString("hex")}`);

// Tampering must be caught on this side too.
const edited = { ...manifest, boards: manifest.boards.map((b, i) => (i === 0 ? { ...b, size: b.size + 1 } : b)) };
try {
    await verifyManifestSignature(edited, signature, key);
    console.error("TS accepted an edited manifest");
    process.exit(1);
} catch {
    console.log("TS-REJECTED edited manifest");
}
MJS
sed -i "s#PACKAGE#$ROOT/web#g" "$BUILD_DIR/check.mjs"

check_output="$(cd "$ROOT/web" && node "$BUILD_DIR/check.mjs" "$BUILD_DIR/release" "$BUILD_DIR/public.json")"
grep -q "^TS-CANONICAL " <<< "$check_output" || fail "TypeScript verification"
grep -q "^TS-REJECTED " <<< "$check_output" || fail "TypeScript tamper detection"

# 6b. The tag charset is duplicated on purpose (Python release gate, browser
#     parser). A one-sided change is exactly what B06-R1 was: the release
#     reports PASS and every later app build exits 1. Compare the two patterns
#     over one tag matrix instead of trusting that they were copied right.
cat > "$BUILD_DIR/tags.mjs" <<'MJS'
import { FIRMWARE_TAG_PATTERN } from "PACKAGE/src/services/firmware/manifest.ts";

const tags = [
    "fw-v1.0.0", "fw-v1.0.0-rc1", "fw-v1.0.0+build.7", "fw-v1.0.0-rc1+build.7",
    "fw-v1.0.0-", "fw-v1.0.0+build/1", "fw-v1/hotfix", "v1.0.0", "fw-v1.0",
    "..", "fw-v1.0.0+", "fw-v1.0.0 ", "fw-v1.0.0\n",
];
for (const tag of tags) console.log(`${FIRMWARE_TAG_PATTERN.test(tag) ? 1 : 0} ${JSON.stringify(tag)}`);
MJS
sed -i "s#PACKAGE#$ROOT/web#g" "$BUILD_DIR/tags.mjs"
cat > "$BUILD_DIR/tags.py" <<'PY'
import importlib.util, json, sys
spec = importlib.util.spec_from_file_location("sign_firmware", sys.argv[1] + "/sign_firmware.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
tags = [
    "fw-v1.0.0", "fw-v1.0.0-rc1", "fw-v1.0.0+build.7", "fw-v1.0.0-rc1+build.7",
    "fw-v1.0.0-", "fw-v1.0.0+build/1", "fw-v1/hotfix", "v1.0.0", "fw-v1.0",
    "..", "fw-v1.0.0+", "fw-v1.0.0 ", "fw-v1.0.0\n",
]
for tag in tags:
    print(f"{1 if module.TAG_PATTERN.match(tag) else 0} {json.dumps(tag)}")
PY
ts_tags="$(cd "$ROOT/web" && node "$BUILD_DIR/tags.mjs")"
py_tags="$("$PYTHON" "$BUILD_DIR/tags.py" "$ROOT/tools")"
if [[ "$ts_tags" != "$py_tags" ]]; then
  diff <(echo "$py_tags") <(echo "$ts_tags") >&2 || true
  fail "tag pattern differs between sign_firmware.py and manifest.ts"
fi
echo "PASS tag charset agrees (Python signer == TypeScript verifier)"

# 7. Compare canonical forms byte for byte: the signer's signed bytes vs the
#    browser's canonical bytes.
"$PYTHON" - "$ROOT/tools" "$BUILD_DIR/release/manifest.json" "$BUILD_DIR/python.bin" <<'PY'
import importlib.util, json, sys
spec = importlib.util.spec_from_file_location("sign_firmware", sys.argv[1] + "/sign_firmware.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
manifest = json.load(open(sys.argv[2]))
open(sys.argv[3], "wb").write(module.canonical_bytes(manifest))
PY
ts_hex="$(grep "^TS-CANONICAL " <<< "$check_output" | awk '{print $2}')"
python_hex="$("$PYTHON" -c "import sys;print(open(sys.argv[1],'rb').read().hex())" "$BUILD_DIR/python.bin")"
if [[ "$ts_hex" != "$python_hex" ]]; then
  fail "canonical manifest bytes differ between signer and browser"
fi
echo "PASS canonical bytes agree (Python signer == TypeScript verifier)"

echo "Firmware manifest: PASS"
