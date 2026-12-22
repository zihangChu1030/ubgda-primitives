#!/usr/bin/env bash
set -euo pipefail
probe_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
probe_root="$(cd -- "$probe_dir/../../.." && pwd)"
cd "$probe_dir"
mode="${1:-}";role="${2:-}";dev="${3:-}";eid="${4:-}"
if [[ "$mode" != create && "$mode" != run ]] || [[ "$role" != sender && "$role" != receiver ]] || [[ -z "$dev" || -z "$eid" ]]; then
 printf 'Usage: bash run.sh create|run receiver DEV EID\n       bash run.sh create|run sender DEV EID RECEIVER_IP\n' >&2;exit 2
fi
if [[ "${GPUQ_EXPERIMENTAL:-}" != 1 ]]; then
 printf 'Read README first, then export GPUQ_EXPERIMENTAL=1 explicitly.\n' >&2;exit 2
fi
export MACA_PATH="${MACA_PATH:-/opt/maca}"
if [[ "$role" == sender ]]; then
 probe_runtime="${GPUQ_RUNTIME:-$probe_root/.build/gpu-queues-runtime}"
 test -f "$probe_runtime/liburma.so.0"
 test -f "$probe_runtime/urma/liburma-udma.so"
 export LD_LIBRARY_PATH="$probe_runtime:$MACA_PATH/lib:$MACA_PATH/lib64:$MACA_PATH/mxgpu_llvm/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
 export GPUQ_BACKEND="$probe_dir/libgpu_queue_backend.so"
 test -f "$GPUQ_BACKEND"
 test -n "${5:-}"
fi
probe_log="gpuq_${role}_${mode}_$(date +%Y%m%d-%H%M%S).log"
{
 date -Is
 uname -r
 if [[ -f "$MACA_PATH/Version.txt" ]]; then cat "$MACA_PATH/Version.txt"; fi
 modinfo -F version metax 2>/dev/null || true
 printf 'depth=%s batch=%s rounds=%s\n' "${GPUQ_DEPTH:-1024}" "${GPUQ_BATCH:-1}" "${GPUQ_ROUNDS:-1}"
 ldd ./gpu_queue_probe
 args=("$mode" write_bw -b -d "$dev" --eid_idx "$eid" -p 0 -s 64)
 if [[ "$role" == sender ]]; then args+=(--server "$5"); fi
 ./gpu_queue_probe "${args[@]}"
} 2>&1 | tee "$probe_log"
