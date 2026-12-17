#!/usr/bin/env python3
# normalize_eol.py - enforce the line endings that .gitattributes declares.
#
# WHY THIS EXISTS
#   core.autocrlf=true only affects files git checks out or adds. When an AI
#   assistant or any external tool writes a file straight to disk, git never
#   touches it, so a *.cpp can land with CRLF even though .gitattributes says
#   eol=lf. The result: a file-level diff against a snapshot floods with
#   "every line changed", hiding the real edits. This tool makes the working
#   tree match .gitattributes again, in one command.
#
# DESIGN
#   .gitattributes is the single source of truth. We never reimplement its
#   glob rules here: `git check-attr eol` resolves them for us. Files whose
#   eol is "lf" are normalized to LF; "crlf" to CRLF; "unspecified"/"binary"
#   are left alone. Only line-ending bytes are ever rewritten.
#
# USAGE (run from anywhere; paths default to this script's parent repo)
#   python tools/build/normalize_eol.py --check          # report mismatches only
#   python tools/build/normalize_eol.py --fix            # rewrite mismatched files
#   python tools/build/normalize_eol.py --fix --quiet
#   python tools/build/normalize_eol.py --check --root E:/tmp/AI.Agent/Pecia/main
#
# EXIT CODES
#   --check: 0 = all files match, 1 = at least one mismatch.
#   --fix:   0 on success.
"""Enforce .gitattributes line endings across the working tree."""

import argparse
import os
import subprocess
import sys

# Directories that never hold tracked text we should touch.
SKIP_DIRS = {".git", "node_modules", "__pycache__", "target",
             "download_cache", "Testing", "CMakeFiles"}


def repo_root(explicit):
    if explicit:
        return os.path.abspath(explicit)
    # This file lives in <repo>/tools/build/normalize_eol.py
    return os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def git_attr_eol(root, rel_paths):
    """Return {rel_path: 'lf'|'crlf'|None} using git check-attr (batch)."""
    result = {}
    if not rel_paths:
        return result
    # git reports paths with forward slashes on every platform; keep keys in
    # that same canonical form so lookups never disagree about separators.
    canon = {p.replace(os.sep, "/"): p for p in rel_paths}
    # -z keeps paths with spaces/UTF-8 intact; --stdin avoids argv limits.
    payload = b"\0".join(p.replace(os.sep, "/").encode("utf-8")
                         for p in rel_paths) + b"\0"
    proc = subprocess.run(
        ["git", "check-attr", "eol", "--stdin", "-z"],
        input=payload, capture_output=True, cwd=root,
    )
    if proc.returncode != 0:
        raise RuntimeError("git check-attr failed: " +
                           proc.stderr.decode("utf-8", "replace"))
    # Output triples: path\0attribute\0value\0
    fields = proc.stdout.split(b"\0")
    for i in range(0, len(fields) - 2, 3):
        path = fields[i].decode("utf-8", "replace")
        if path not in canon:
            continue
        value = fields[i + 2].decode("utf-8", "replace").strip()
        result[canon[path]] = value if value in ("lf", "crlf") else None
    return result


def collect_files(root):
    """All candidate tracked-ish text files as repo-relative paths."""
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for name in filenames:
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, root)
            out.append(rel)
    return sorted(out)


def is_binary(data):
    # NUL byte in the first block is a reliable-enough binary marker.
    return b"\x00" in data[:8192]


def normalized_bytes(data, want):
    """Return (bytes, changed) for the requested eol style."""
    # First canonicalize everything to LF, then re-apply if needed.
    lf = data.replace(b"\r\n", b"\n")
    if want == "lf":
        out = lf
    else:  # crlf
        out = lf.replace(b"\n", b"\r\n")
    return out, out != data


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true",
                      help="report files whose line endings differ")
    mode.add_argument("--fix", action="store_true",
                      help="rewrite line endings to match .gitattributes")
    ap.add_argument("--root", default=None,
                    help="repo root (default: parent of this script's dir)")
    ap.add_argument("--quiet", action="store_true",
                    help="suppress per-file output, keep the summary")
    args = ap.parse_args()

    root = repo_root(args.root)
    if not os.path.isdir(os.path.join(root, ".git")) and \
       not os.path.isfile(os.path.join(root, ".gitattributes")):
        print("error: not a repo root: " + root, file=sys.stderr)
        return 2

    rel_paths = collect_files(root)
    eols = git_attr_eol(root, rel_paths)

    mismatches = []
    fixed = 0
    for rel in rel_paths:
        want = eols.get(rel)
        if not want:
            continue
        full = os.path.join(root, rel)
        try:
            with open(full, "rb") as f:
                data = f.read()
        except (OSError, PermissionError):
            continue
        if is_binary(data):
            continue
        out, changed = normalized_bytes(data, want)
        if not changed:
            continue
        mismatches.append((rel, want))
        if args.fix:
            with open(full, "wb") as f:
                f.write(out)
            fixed += 1

    if args.check:
        for rel, want in mismatches:
            if not args.quiet:
                print("MISMATCH %-6s %s" % (want, rel))
        if mismatches:
            print("line endings: %d file(s) differ from .gitattributes "
                  "(run with --fix)" % len(mismatches))
            return 1
        if not args.quiet:
            print("line endings: all files match .gitattributes")
        return 0

    # --fix
    for rel, want in mismatches:
        if not args.quiet:
            print("FIXED %-6s %s" % (want, rel))
    print("line endings: fixed %d file(s)" % fixed)
    return 0


if __name__ == "__main__":
    sys.exit(main())
