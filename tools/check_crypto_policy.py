#!/usr/bin/env python3
"""Crypto policy guard for ToothBridge (PQC_PLAN.md, batch 0).

Fails when first-party code introduces MD5, SHA-1, or RSA keys shorter than
2048 bits. Existing uses that predate the policy are grandfathered in
.github/crypto-policy-allowlist.json with an explicit maximum match count, so
adding another use inside an already-allowed file still fails the check.

Also fails when a tracked sdkconfig turns on CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS,
the switch that prints raw ECDH shared secrets and session salts to the UART log.

Exit codes:
    0  no new weak-crypto use
    1  violation(s) found
    2  the guard itself could not run (bad allowlist, missing root)

Usage:
    python3 tools/check_crypto_policy.py [--verbose]
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import tomllib
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ALLOWLIST_PATH = ROOT / ".github" / "crypto-policy-allowlist.json"

# First-party code. Vendored code (esp-cryptoauthlib submodule, managed
# components), generated protobuf bindings, build output and node_modules are
# skipped: the policy governs code this project writes, not what it links.
SCAN_ROOTS = (
    "firmware/components",
    "firmware/main",
    "src-tauri/src",
    "web/src",
    "web/scripts",
    "tools",
    "shared",
)

EXCLUDED_DIRS = {
    ".git",
    ".venv",
    "__pycache__",
    "build",
    "dev-dist",
    "dist",
    "esp-cryptoauthlib",
    "managed_components",
    "node_modules",
    "target",
}

EXCLUDED_FILES = {
    "toothpacket.pb.c",
    "toothpacket.pb.h",
    "toothpacket_pb.js",
    "toothpacket_pb.d.ts",
    # This file necessarily contains the rule patterns themselves.
    "check_crypto_policy.py",
}

CODE_SUFFIXES = {
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".h",
    ".hpp",
    ".ino",
    ".js",
    ".jsx",
    ".mjs",
    ".cjs",
    ".ts",
    ".tsx",
    ".rs",
    ".py",
    ".sh",
}


@dataclass(frozen=True)
class Rule:
    rule_id: str
    description: str
    pattern: re.Pattern[str]


# A token match, not a substring: "md5" in "md5sum" is caught, "sha256" and
# "SHA-256" are not caught by the SHA-1 rule.
RULES = (
    Rule(
        "md5",
        "MD5 is collision-broken; use SHA-256 (truncate to 128 bits if a short tag is needed)",
        re.compile(r"(?i)(?<![a-z0-9])md5(?![a-z0-9])|evp_md5|md5_|_md5\b"),
    ),
    Rule(
        "sha1",
        "SHA-1 is collision-broken; use SHA-256",
        re.compile(r"(?i)(?<![a-z0-9])sha[-_ ]?1(?![0-9a-z])|evp_sha1|sha1_|_sha1\b"),
    ),
)

# RSA shorter than 2048 bits: "RSA" and a small size on the same line, or an
# API call that spells the modulus length without naming RSA.
RSA_CONTEXT = re.compile(r"(?i)(?<![a-z0-9])rsa(?![a-z0-9])|rsa[-_]?(1024|512|1536)\b")
RSA_SMALL_KEY = re.compile(r"(?i)(?<![0-9])(512|1024|1536)(?![0-9])")
RSA_MODULUS_OPTION = re.compile(r"(?i)moduluslength\s*[:=]\s*(512|1024|1536)\b")
RSA_RULE = Rule(
    "rsa-small",
    "RSA below 2048 bits is below the project floor; use at least RSA-2048 or an ECC/PQC algorithm",
    RSA_MODULUS_OPTION,
)


def iter_source_files() -> list[Path]:
    files: list[Path] = []
    for root_name in SCAN_ROOTS:
        root = ROOT / root_name
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if not path.is_file():
                continue
            # Vendored third-party code is out of scope, like the
            # esp-cryptoauthlib submodule: PQClean ML-KEM and its KAT harness.
            parts = path.relative_to(ROOT).parts
            if parts[:4] in (("firmware", "components", "pqc", "mlkem768"),
                             ("firmware", "components", "pqc", "common")):
                continue
            if parts[:2] == ("tools", "mlkem_test"):
                continue
            if path.name in EXCLUDED_FILES:
                continue
            if path.suffix not in CODE_SUFFIXES:
                continue
            if any(part in EXCLUDED_DIRS or part.startswith("build_") for part in path.parts):
                continue
            # Skip symlinks that escape the repository or point at dependencies.
            try:
                path.resolve().relative_to(ROOT)
            except ValueError:
                continue
            files.append(path)
    return files


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    rule_id: str
    snippet: str


def scan() -> list[Finding]:
    findings: list[Finding] = []
    for path in iter_source_files():
        rel = path.relative_to(ROOT).as_posix()
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError as exc:
            print(f"warning: cannot read {rel}: {exc}", file=sys.stderr)
            continue
        for number, line in enumerate(lines, start=1):
            for rule in RULES:
                if rule.pattern.search(line):
                    findings.append(Finding(rel, number, rule.rule_id, line.strip()))
            if RSA_MODULUS_OPTION.search(line) or (
                RSA_CONTEXT.search(line) and RSA_SMALL_KEY.search(line)
            ):
                findings.append(Finding(rel, number, RSA_RULE.rule_id, line.strip()))
    return findings


UNSAFE_LOG_OPTION = "CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS"
UNSAFE_LOG_ENABLED = re.compile(rf"^\s*{UNSAFE_LOG_OPTION}\s*=\s*y\b")


def scan_tauri_security_config() -> list[Finding]:
    """Fail if Tauri CSP is disabled or keyring drops macOS apple-native."""
    findings: list[Finding] = []
    tauri_conf = ROOT / "src-tauri" / "tauri.conf.json"
    if tauri_conf.is_file():
        try:
            data = json.loads(tauri_conf.read_text(encoding="utf-8"))
            if data.get("app", {}).get("security", {}).get("csp") is None:
                findings.append(Finding("src-tauri/tauri.conf.json", 1, "tauri-csp-disabled", '"csp": null'))
        except (OSError, json.JSONDecodeError):
            pass
    cargo_toml = ROOT / "src-tauri" / "Cargo.toml"
    if cargo_toml.is_file():
        text = cargo_toml.read_text(encoding="utf-8", errors="replace")
        try:
            doc = tomllib.loads(text)
        except tomllib.TOMLDecodeError:
            findings.append(Finding("src-tauri/Cargo.toml", 1, "cargo-toml-invalid", "invalid TOML"))
        else:
            dependencies = doc.get("dependencies", {})
            keyring = dependencies.get("keyring") if isinstance(dependencies, dict) else None
            features = keyring.get("features") if isinstance(keyring, dict) else None
            if not isinstance(features, list) or "apple-native" not in features:
                line_no = 1
                snippet = "keyring dependency missing apple-native feature"
                for number, line in enumerate(text.splitlines(), start=1):
                    if line.strip().startswith("keyring"):
                        line_no = number
                        snippet = line.strip()
                        break
                findings.append(Finding("src-tauri/Cargo.toml", line_no, "keyring-missing-macos", snippet))
    return findings


def scan_unsafe_log_switch() -> list[Finding]:
    """Fail when a tracked sdkconfig turns on the raw-secret log switch.

    The switch is meant to be flipped locally while a byte-level comparison is
    the only way to find a mismatch. `firmware/sdkconfig` and the defaults
    files are tracked, so enabling it there would ship session keys to every
    build made from this tree. There is no allowlist escape for this rule.
    """
    findings: list[Finding] = []
    paths = [ROOT / "firmware" / "sdkconfig"]
    paths.extend(sorted((ROOT / "firmware").glob("sdkconfig.defaults*")))
    for path in paths:
        if not path.is_file():
            continue
        rel = path.relative_to(ROOT).as_posix()
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError as exc:
            print(f"warning: cannot read {rel}: {exc}", file=sys.stderr)
            continue
        for number, line in enumerate(lines, start=1):
            if UNSAFE_LOG_ENABLED.match(line):
                findings.append(Finding(rel, number, "unsafe-secret-log", line.strip()))
    return findings


def load_allowlist() -> dict[str, dict[str, object]]:
    """Return {(path, rule_id): entry}."""
    try:
        raw = json.loads(ALLOWLIST_PATH.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}
    except json.JSONDecodeError as exc:
        print(f"error: invalid allowlist {ALLOWLIST_PATH}: {exc}", file=sys.stderr)
        raise SystemExit(2)

    entries: dict[str, dict[str, object]] = {}
    for entry in raw.get("allow", []):
        try:
            key = (entry["path"], entry["rule"])
            max_matches = int(entry.get("max_matches", 1))
        except (KeyError, TypeError, ValueError) as exc:
            print(f"error: malformed allowlist entry {entry!r}: {exc}", file=sys.stderr)
            raise SystemExit(2)
        if max_matches < 0:
            print(f"error: negative max_matches in allowlist entry {entry!r}", file=sys.stderr)
            raise SystemExit(2)
        entries[key] = {**entry, "max_matches": max_matches}
    return entries


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--verbose", action="store_true", help="print every allowed match too")
    args = parser.parse_args()

    if not (ROOT / "shared").is_dir():
        print(f"error: {ROOT} does not look like the ToothBridge repository", file=sys.stderr)
        return 2

    allowlist = load_allowlist()
    findings = scan()

    tauri_issues = scan_tauri_security_config()
    if tauri_issues:
        print("Tauri security policy violation(s):\n", file=sys.stderr)
        for finding in tauri_issues:
            print(f"  {finding.path}:{finding.line}: [{finding.rule_id}] {finding.snippet}", file=sys.stderr)
        return 1

    unsafe = scan_unsafe_log_switch()
    if unsafe:
        print(f"{UNSAFE_LOG_OPTION} is enabled in a tracked config:\n", file=sys.stderr)
        for finding in unsafe:
            print(f"  {finding.path}:{finding.line}: {finding.snippet}", file=sys.stderr)
        print(
            "\nThat switch writes the ECDH shared secret and the session salt to "
            "the UART log. Keep it in a local, untracked copy of sdkconfig.",
            file=sys.stderr,
        )
        return 1

    counts: dict[tuple[str, str], int] = {}
    violations: list[Finding] = []
    for finding in findings:
        key = (finding.path, finding.rule_id)
        counts[key] = counts.get(key, 0) + 1
        entry = allowlist.get(key)
        allowed = int(entry["max_matches"]) if entry else 0
        if counts[key] > allowed:
            violations.append(finding)
        elif args.verbose:
            print(f"allowed ({counts[key]}/{allowed}) {finding.path}:{finding.line}: {finding.rule_id}")

    # Keep the allowlist honest: an entry whose file vanished or whose match
    # count dropped should be tightened. A stale entry is a warning, not a
    # failure, so editing a comment does not break CI.
    for key, entry in sorted(allowlist.items()):
        found = counts.get(key, 0)
        if found < int(entry["max_matches"]):
            print(
                f"warning: allowlist entry {key[0]} ({key[1]}) allows "
                f"{entry['max_matches']} match(es), found {found}; tighten or remove it",
                file=sys.stderr,
            )

    if violations:
        print("Weak cryptography found in first-party code:\n", file=sys.stderr)
        descriptions = {rule.rule_id: rule.description for rule in (*RULES, RSA_RULE)}
        for finding in violations:
            print(f"  {finding.path}:{finding.line}: [{finding.rule_id}] {finding.snippet}", file=sys.stderr)
            print(f"      {descriptions[finding.rule_id]}", file=sys.stderr)
        print(
            "\nIf this is existing code that predates the policy, add it to "
            f"{ALLOWLIST_PATH.relative_to(ROOT)} with a reason.\n"
            "If this is new code, replace the algorithm (see docs/PQC_PLAN.md).",
            file=sys.stderr,
        )
        return 1

    print(f"crypto policy: ok ({len(findings)} grandfathered match(es), 0 new)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
