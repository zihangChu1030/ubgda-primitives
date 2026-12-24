#!/usr/bin/env bash
# Build/check entry for the UCCL-EP UBGDA backend adapter.
set -euo pipefail
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "$here/.." && pwd)"
cd "$here"
mode="${1:-test}"
export MACA_PATH="${MACA_PATH:-/opt/maca}"
export CUCC_PATH="${CUCC_PATH:-$MACA_PATH/tools/cu-bridge}"
export CUDA_PATH="$CUCC_PATH" CUDA_HOME="$CUCC_PATH"
export MACA_CLANG_PATH="$MACA_PATH/mxgpu_llvm/bin"
export PATH="$CUCC_PATH/bin:$MACA_CLANG_PATH:$MACA_PATH/bin:$PATH"
export LD_LIBRARY_PATH="$MACA_PATH/lib:$MACA_PATH/lib64:$MACA_PATH/mxgpu_llvm/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
umdk_root="${UMDK_ROOT:-$repo_root/UMDK_Metax}"
case "$mode" in
 test)
  make test
  ;;
 host)
  make host UMDK_ROOT="$umdk_root"
  ldd ./moe_uccl_ep_probe | tee build_host_libraries.log
  if grep -q "not found" build_host_libraries.log; then exit 2; fi
  ;;
 backend)
  test -f "$MACA_PATH/include/mcr/mc_runtime.h"
  probe_gcc_lib="$(g++ -print-libgcc-file-name)"
  test -f "$probe_gcc_lib"
  probe_gcc_dir="$(dirname -- "$(readlink -f -- "$probe_gcc_lib")")"
  cat "$MACA_PATH/Version.txt"
  make -j1 backend MACA_PATH="$MACA_PATH" CUCC_PATH="$CUCC_PATH" \
   GPUC="$CUCC_PATH/bin/cucc --gcc-install-dir=$probe_gcc_dir" \
   GPU_CPPFLAGS="-I$CUCC_PATH/include -I$MACA_PATH/include -Iinclude" \
   GPU_LDFLAGS="-L$MACA_PATH/lib -L$MACA_PATH/lib64 -lmcruntime"
  ldd ./libubgda_moe_backend.so | tee build_backend_libraries.log
  if grep -q "not found" build_backend_libraries.log; then exit 2; fi
  ;;
 *) printf 'Usage: bash uccl_ep_backend/build.sh test|host|backend\n' >&2; exit 2;;
esac
