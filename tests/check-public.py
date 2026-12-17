#!/usr/bin/env python3
"""Reject private material, meta commentary, and malformed commit messages.

Usage:
  check-public.py
  check-public.py --message-file .git/COMMIT_EDITMSG
  check-public.py --message "scx_fcp: Add a policy"
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ALLOWLIST = {
    "AGENTS.md",
    "tests/check-public.py",
    "tests/check-commit-msg.py",
    ".githooks/commit-msg",
}
FORBIDDEN_PATHS = [
    re.compile(r"(^|/)(paper|team|literature|gap|meetings)/"),
    re.compile(r"(^|/)(TEAM|RESEARCH_PLAN|STATUS)\.md$"),
    re.compile(r"(^|/)code/prototype/"),
    re.compile(r"draft-cplus|paper\.html"),
    re.compile(r"(^|/)DONE$"),
    re.compile(r"(^|/)tree\.txt$"),
    re.compile(r"(^|/)tmp_"),
    re.compile(r"---"),
    re.compile(r"(^|/)(?:C[1-9][aAbB]?|W[1-4]|M[0-9]|v[0-9]+-spec)(?:/|\.md$)"),
    re.compile(r"(?:-opt|-tmp|-bak)(?:/|$)"),
    re.compile(r"\.tex$"),
]
METADATA_FILES = {"env.txt", "summary.txt", "summary-stats.txt", "summary.md"}
METADATA_TEXT = [
    re.compile(r"(?:^|\s)(?:C[1-9][aAbB]?|W[1-4]|M[0-9])(?:\b|[-/])"),
    re.compile(r"\b(?:c1|c2|c3|w4)\b", re.IGNORECASE),
    re.compile(r"(?m)^host=Linux\s+\S+"),
    re.compile(r"\b(?:ngerr|scx-opt)\b"),
    re.compile(r"(?m)^###\s+\?\s*$"),
]
FORBIDDEN_TEXT = re.compile(
    r"ICPADS|HPCC|C\+ paper|private paper|internal research|fresh public root|"
    r"AI-generated|ChatGPT|Claude|coauthor|do not submit|/home/ngerr/|Linux MSI|"
    r"paper\.html|draft-cplus|"
    r"\bMilestone\s+[0-9]+\b|\bpass(?:ed)?\s+gate\b|\bstop\s+trigger\b|\bv2-spec\b|"
    r"\bthis is (?:a|an) [^.\n]{1,40}, not\b|\bnot merely\b|"
    r"\b(?:pivotal|groundbreaking|delve|tapestry|game-changer|dramatically)\b|"
    r"\bWave\s+[A-Z0-9]\b",
    re.IGNORECASE,
)
MESSAGE_TEXT = re.compile(
    r"ICPADS|HPCC|C\+ paper|private paper|internal research|fresh public root|"
    r"manuscript|venue|submission|AI-generated|ChatGPT|Claude|coauthor|"
    r"do not submit|paper draft|"
    r"\bMilestone\s+[0-9]+\b|\bpass(?:ed)?\s+gate\b|\bstop\s+trigger\b|"
    r"\bcheckpoint\b|\bv2-spec\b|"
    r"\b(?:cleanup|tighten|misc|various|restore|address(?:es)? review|as requested)\b|"
    r"\bthis is (?:a|an) [^.\n]{1,40}, not\b|\bnot merely\b|"
    r"\b(?:pivotal|groundbreaking|delve|tapestry|game-changer|dramatically)\b|"
    r"\bWave\s+[A-Z0-9]\b",
    re.IGNORECASE,
)
MESSAGE_INTERNAL_CODES = re.compile(r"\b(?:M[0-9]|C[1-4][aAbB]?|W[1-4])\b")
SUBJECT_RE = re.compile(r"^(Revert \".*\"|[a-z0-9][a-z0-9_./-]*: [A-Z0-9].*)$")
MERGE_SUBJECT_RE = re.compile(
    r"^Merge (?:pull request|branch|remote-tracking branch|tag|commit)\b"
)
BODY_SKIP_RE = re.compile(r"^https?://")


def git_files() -> list[str]:
    out = subprocess.check_output(["git", "-C", str(ROOT), "ls-files", "-z"])
    return [p for p in out.decode().split("\0") if p]


def check_files() -> list[str]:
    errors = []
    for name in git_files():
        if name in ALLOWLIST:
            continue
        for pat in FORBIDDEN_PATHS:
            if pat.search(name):
                errors.append(f"{name}: forbidden path pattern {pat.pattern}")
        path = ROOT / name
        try:
            text = path.read_text(errors="replace")
        except OSError:
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            m = FORBIDDEN_TEXT.search(line)
            if m:
                errors.append(f"{name}:{lineno}: forbidden text {m.group(0)!r}")
        if Path(name).name in METADATA_FILES:
            for lineno, line in enumerate(text.splitlines(), 1):
                for pat in METADATA_TEXT:
                    m = pat.search(line)
                    if m:
                        errors.append(
                            f"{name}:{lineno}: forbidden metadata {m.group(0)!r}"
                        )
    return errors


def check_message(text: str) -> list[str]:
    errors = []
    lines = text.splitlines()
    if not lines or not lines[0].strip():
        return ["commit message: empty subject"]
    subject = lines[0].rstrip()
    if MERGE_SUBJECT_RE.match(subject):
        return []
    if len(subject) > 72:
        errors.append(f"commit message: subject is {len(subject)} chars (max 72)")
    if subject.endswith("."):
        errors.append("commit message: subject must not end with a period")
    if not SUBJECT_RE.match(subject):
        errors.append(
            "commit message: subject must look like 'subsystem: Imperative summary'"
        )
    for lineno, line in enumerate(lines[1:], 2):
        if len(line) > 72 and not BODY_SKIP_RE.match(line):
            errors.append(
                f"commit message:{lineno}: body line is {len(line)} chars (max 72)"
            )
    m = MESSAGE_TEXT.search(text)
    if m:
        errors.append(f"commit message: forbidden phrase {m.group(0)!r}")
    mc = MESSAGE_INTERNAL_CODES.search(text)
    if mc:
        errors.append(f"commit message: internal plan/cell label {mc.group(0)!r}")
    return errors


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--message-file")
    ap.add_argument("--message")
    args = ap.parse_args()

    errors = check_files()
    if args.message_file:
        errors += check_message(Path(args.message_file).read_text(errors="replace"))
    elif args.message is not None:
        errors += check_message(args.message)

    if errors:
        print("public-tree check failed:", file=sys.stderr)
        print("\n".join(f"  {e}" for e in errors), file=sys.stderr)
        return 1
    print("public-tree check: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
