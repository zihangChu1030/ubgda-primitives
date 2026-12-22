#!/usr/bin/env bash
# Offline verification for the integration branch. No target GPU/UDMA required
# beyond pinned UMDK headers for compiling the host probe.
set -uo pipefail
int_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
repo_root="$(cd -- "$int_dir/.." && pwd)"
variants=(put_value get signal_add wait quiet flush wait_signal put_tail_add)
fail=0
for v in "${variants[@]}"; do
  d="$int_dir/primitives/$v"
  printf '\n=== [%s] CPU codec tests ===\n' "$v"
  if ! make -C "$d" test UMDK_ROOT="$repo_root/UMDK_Metax"; then
    printf 'FAIL: %s CPU codec tests\n' "$v" >&2
    fail=1
  fi
  printf '\n=== [%s] source check ===\n' "$v"
  if ! (cd "$d" && python3 check_source.py); then
    printf 'FAIL: %s check_source.py\n' "$v" >&2
    fail=1
  fi
done
if [[ -e "$repo_root/UMDK_Metax/.git" ]]; then
  printf '\n=== unified provider patch metadata check ===\n'
  if ! python3 "$int_dir/prepare_sources.py" --check; then
    printf 'FAIL: unified provider patch check\n' >&2
    fail=1
  fi
  printf '\n=== unified host probe build (compile+link) ===\n'
  if ! make -C "$int_dir" -f Makefile clean >/dev/null ||
     ! make -C "$int_dir" -f Makefile host UMDK_ROOT="$repo_root/UMDK_Metax"; then
    printf 'FAIL: integrated host probe build\n' >&2
    fail=1
  fi
else
  printf '\nSKIP: UMDK_Metax submodule is not initialized; host probe and provider patch check skipped.\n'
fi
if [[ "$fail" -ne 0 ]]; then
  printf '\nOFFLINE_CHECK: FAIL\n' >&2
  exit 1
fi
printf '\nOFFLINE_CHECK: PASS (8 variants CPU tests/source checks + integrated host probe if UMDK present)\n'
