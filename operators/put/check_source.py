#!/usr/bin/env python3
"""Integrity checks, not hardware or target-build verification."""
from pathlib import Path
import ast,hashlib,json
d=Path(__file__).resolve().parent
for p in d.glob("*.py"): ast.parse(p.read_text(encoding="utf-8"),filename=str(p))
manifest=json.loads((d/"patches/manifest.json").read_text())
for name,record in manifest.items():
 assert hashlib.sha256((d/"patches"/name).read_bytes()).hexdigest()==record["sha256"],name
gpu=(d/"gpu_queue_backend.cu").read_text()
assert "mcHostRegister" not in gpu and "IoMemory" not in gpu
assert "poll_kernel" in gpu and "__threadfence_system" in gpu
assert "GPUQ_CTL 14u" in (d/"gpu_queue_api.h").read_text()
print("PASS_SOURCE_INTEGRITY; target compilation and hardware remain separate")
