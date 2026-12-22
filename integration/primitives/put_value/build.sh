#!/usr/bin/env bash
# Run as a child process; do not source in a login shell.
set -euo pipefail
probe_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
probe_root="$(cd -- "$probe_dir/../../.." && pwd)"
cd "$probe_dir"
mode="${1:-host}"
export MACA_PATH="${MACA_PATH:-/opt/maca}"
export CUCC_PATH="${CUCC_PATH:-$MACA_PATH/tools/cu-bridge}"
export CUDA_PATH="$CUCC_PATH" CUDA_HOME="$CUCC_PATH"
export MACA_CLANG_PATH="$MACA_PATH/mxgpu_llvm/bin"
export PATH="$CUCC_PATH/bin:$MACA_CLANG_PATH:$MACA_PATH/bin:$PATH"
export LD_LIBRARY_PATH="$MACA_PATH/lib:$MACA_PATH/lib64:$MACA_PATH/mxgpu_llvm/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
case "$mode" in
 host)
  make -j1 host UMDK_ROOT="$probe_root/UMDK_Metax"
  ldd ./gpu_queue_probe | tee build_host_libraries.log
  ldd ./gpu_put_probe | tee -a build_host_libraries.log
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
   GPU_CPPFLAGS="-I$CUCC_PATH/include -I$MACA_PATH/include" \
   GPU_LDFLAGS="-L$MACA_PATH/lib -L$MACA_PATH/lib64 -lmcruntime"
  ldd ./libgpu_queue_backend.so | tee build_backend_libraries.log
  ldd ./libgpu_put_backend.so | tee -a build_backend_libraries.log
  if grep -q "not found" build_backend_libraries.log; then exit 2; fi
  ;;
 provider)
  python3 prepare_sources.py
  probe_build="$probe_root/.build/gpu-queues-umdk"
  cmake -S "$probe_root/UMDK_Metax/src" -B "$probe_build" \
   -DBUILD_ALL=disable -DBUILD_URMA=enable -DBUILD_DEBUG=off
  cmake --build "$probe_build" --target BETA_UDMA_SO --parallel 2
  python3 stage_runtime.py "$probe_build" "$probe_root/.build/gpu-queues-runtime"
  ;;
 driver)
  python3 prepare_sources.py
  probe_kdir="${KDIR:-/lib/modules/$(uname -r)/build}"
  probe_symvers="${METAX_MODULE_SYMVERS:-/lib/modules/$(uname -r)/extra/Module.symvers}"
  test -d "$probe_kdir"
  test -f "$probe_kdir/Module.symvers"
  test -f "$probe_symvers"
  for probe_symbol in ummu_sva_matt_map_phys_sg ummu_sva_matt_unmap_phys_sg; do
   if ! grep -qw "$probe_symbol" "$probe_kdir/Module.symvers"; then
    printf 'STOP: matching kernel export missing: %s\n' "$probe_symbol" >&2
    exit 2
   fi
  done
  for probe_symbol in metax_p2p_acquire_mem metax_p2p_get_mem; do
   grep -qw "$probe_symbol" "$probe_symvers" || {
    printf 'STOP: MetaX symbols missing: %s\n' "$probe_symbol" >&2; exit 2;
   }
  done
  make -C "$probe_root/urma_driver_Metax" -j2 KDIR="$probe_kdir" METAX_MODULE_SYMVERS="$probe_symvers"
  printf '\nBuild only. Nothing was installed/unloaded/reloaded.\n'
  find "$probe_root/urma_driver_Metax/urma/hw/udma" -maxdepth 1 -name '*.ko' -print
  ;;
 test) make test ;;
 *) printf 'Usage: bash build.sh host|backend|provider|driver|test\n' >&2;exit 2;;
esac
