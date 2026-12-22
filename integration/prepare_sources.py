#!/usr/bin/env python3
"""Apply the unified pinned experimental patches; never reset or install."""
import argparse, pathlib, subprocess, sys, json, hashlib

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
ITEMS = [
    ("UMDK_Metax", "feb417a974c16f3fc7eefbc70a3716de5d19aff8", "umdk-gpu-queues.patch"),
    ("urma_driver_Metax", "722ac3b54c22490e5ae7957736836334684acd4c", "driver-gpu-queues.patch"),
]


def git(path, *args, check=True):
    return subprocess.run(["git", "-C", str(path), *args], check=check, text=True, capture_output=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--check", action="store_true")
    a = p.parse_args()
    manifest = json.loads((HERE / "patches" / "manifest.json").read_text(encoding="utf-8"))
    actions = []
    for name, sha, patchname in ITEMS:
        path = ROOT / name
        patch = HERE / "patches" / patchname
        head = git(path, "rev-parse", "HEAD").stdout.strip()
        if head != sha:
            raise RuntimeError(f"{name}: expected pinned HEAD {sha}, got {head}")
        if not patch.is_file():
            raise RuntimeError(f"missing patch: {patch}")
        rec = manifest[patchname]
        if rec["base_commit"] != sha or rec["repository"] != name or \
                hashlib.sha256(patch.read_bytes()).hexdigest() != rec["sha256"]:
            raise RuntimeError(f"{name}: patch manifest mismatch")
        if git(path, "apply", "--reverse", "--check", str(patch), check=False).returncode == 0:
            print(name + ": already applied")
            continue
        if git(path, "status", "--porcelain", "--untracked-files=all").stdout.strip():
            raise RuntimeError(f"{name}: local changes; preserve them and use a fresh clone")
        result = git(path, "apply", "--check", str(patch), check=False)
        if result.returncode:
            raise RuntimeError(result.stderr)
        actions.append((path, patch))
        print(name + ": patch check passed")
    if not a.check:
        for path, patch in actions:
            git(path, "apply", str(patch))
            print(path.name + ": applied")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, subprocess.CalledProcessError) as e:
        print("STOP:", e, file=sys.stderr)
        sys.exit(2)
