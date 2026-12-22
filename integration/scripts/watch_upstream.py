#!/usr/bin/env python3
"""Watch the upstream ubgda-primitives repo for newly pushed primitive branches.

Usage:
  python3 integration/scripts/watch_upstream.py            # fetch + report
  python3 integration/scripts/watch_upstream.py --no-fetch # report local origin/*
  python3 integration/scripts/watch_upstream.py --diff     # include full diffs

This script is read-only with respect to source files and never merges or
pushes. It compares remote feature branches against integration/manifest.json
and prints which branches are new or changed, with shortlog and diffstat.
"""
import argparse
import json
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
INT = HERE.parent
REPO = INT.parent


def run(*args):
    return subprocess.run(["git", "-C", str(REPO), *args], text=True,
                          capture_output=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-fetch", action="store_true")
    ap.add_argument("--diff", action="store_true",
                    help="print full diff for changed branches")
    args = ap.parse_args()
    manifest = json.loads((INT / "manifest.json").read_text(encoding="utf-8"))
    observed = manifest.get("observed_refs", {})
    if not args.no_fetch:
        r = run("fetch", "origin", "--prune")
        if r.returncode != 0:
            print("WARN: git fetch origin failed; using local remote-tracking refs", file=sys.stderr)
            if r.stderr.strip():
                print(r.stderr.strip(), file=sys.stderr)
    refs = run("for-each-ref", "--format=%(refname:short) %(objectname) %(subject)",
               "refs/remotes/origin")
    if refs.returncode != 0:
        print("ERROR: cannot list remote-tracking refs", file=sys.stderr)
        return 2
    branches = {}
    for line in refs.stdout.splitlines():
        parts = line.split(" ", 2)
        if len(parts) != 3:
            continue
        ref, sha, subject = parts
        if not ref.startswith("origin/feat/") and ref != "origin/main":
            continue
        branches[ref] = (sha, subject)
    changed = []
    for ref in sorted(branches):
        sha, subject = branches[ref]
        old = observed.get(ref)
        if old == sha:
            continue
        changed.append((ref, old, sha, subject))
    if not changed:
        print("UPSTREAM: no new/updated feature refs vs integration/manifest.json")
        print("Observed refs:", len(observed))
        return 0
    print("UPSTREAM CHANGES DETECTED (review required; nothing merged automatically):")
    for ref, old, sha, subject in changed:
        tag = "NEW" if not old else "UPDATED"
        print(f"\n[{tag}] {ref} {sha[:12]} {subject}")
        if old:
            print(f"  old: {old[:12]}")
            log = run("log", "--oneline", "--decorate", f"{old}..{sha}")
            if log.stdout.strip():
                print("  commits:")
                for l in log.stdout.strip().splitlines():
                    print("    " + l)
            stat = run("diff", "--stat", old, sha)
            if stat.stdout.strip():
                print("  diffstat:")
                for l in stat.stdout.strip().splitlines():
                    print("    " + l)
            if args.diff:
                d = run("diff", old, sha, "--", "operators/put")
                if d.stdout.strip():
                    print("  diff (operators/put):")
                    print(d.stdout)
        else:
            log = run("log", "--oneline", "--decorate", "-8", sha)
            if log.stdout.strip():
                print("  recent commits:")
                for l in log.stdout.strip().splitlines():
                    print("    " + l)
        print("  -> review; if reasonable, update the matching integration/primitives/<variant>,",
              "record the new commit in integration/manifest.json, and rerun integration/scripts/offline_check.sh")
    return 0


if __name__ == "__main__":
    sys.exit(main())
