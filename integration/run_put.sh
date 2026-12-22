#!/usr/bin/env bash
# Integrated UBGDA experiment; never loads or replaces a driver.
# Select the primitive with GPUP_OP (default: put).
set -euo pipefail
int_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "$int_dir/.." && pwd)"
cd "$int_dir"
mode="${1:-}"; role="${2:-}"; dev="${3:-}"; eid="${4:-}"
if [[ "$mode" != create && "$mode" != run ]] ||
   [[ "$role" != receiver && "$role" != sender ]] ||
   [[ -z "$dev" || -z "$eid" ]]; then
  printf 'Usage: bash integration/run_put.sh create|run receiver DEV EID\n       bash integration/run_put.sh create|run sender DEV EID RECEIVER_IP\n' >&2
  exit 2
fi
if [[ "${GPUQ_EXPERIMENTAL:-}" != 1 ]]; then
  printf 'Set GPUQ_EXPERIMENTAL=1 after reading integration/VERIFY_ALL.md and the selected PROBE.md.\n' >&2
  exit 2
fi
if [[ "$mode" == run && "${GPUP_ENABLE_MMIO:-}" != 1 ]]; then
  printf 'Set GPUP_ENABLE_MMIO=1 to run the GPU MMIO experiment.\n' >&2
  exit 2
fi
export GPUP_OP="${GPUP_OP:-put}"
export MACA_PATH="${MACA_PATH:-/opt/maca}"
if [[ "$role" == sender ]]; then
  probe_runtime="${GPUQ_RUNTIME:-$repo_root/.build/gpu-queues-runtime}"
  test -f "$probe_runtime/liburma.so.0"
  test -f "$probe_runtime/urma/liburma-udma.so"
  test -n "${5:-}"
  export LD_LIBRARY_PATH="$probe_runtime:$MACA_PATH/lib:$MACA_PATH/lib64:$MACA_PATH/mxgpu_llvm/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  test -f "$int_dir/gpu_put_probe"
fi
probe_log="gpup_${GPUP_OP}_${role}_${mode}_$(date +%Y%m%d-%H%M%S).log"
{
  date -Is
  hostname
  uname -r
  git -C "$repo_root" rev-parse HEAD 2>/dev/null || true
  if [[ -f "$MACA_PATH/Version.txt" ]]; then cat "$MACA_PATH/Version.txt"; fi
  modinfo -F version metax 2>/dev/null || true
  printf 'op=%s depth=%s window=1024 src_offset=%s dst_offset=%s bytes=%s queues=%s batch=%s\n' \
    "${GPUP_OP}" "${GPUQ_DEPTH:-1024}" "${GPUP_SRC_OFFSET:-0}" "${GPUP_DST_OFFSET:-0}" "${GPUP_BYTES:-64}" "${GPUP_QUEUES:-2}" "${GPUP_BATCH:-4}"
  ldd ./gpu_put_probe
  args=("$mode" write_bw -b -d "$dev" --eid_idx "$eid" -p 0 -s 1024)
  if [[ "$role" == sender ]]; then args+=(--server "$5"); fi
  ./gpu_put_probe "${args[@]}"
} 2>&1 | tee "$probe_log"
