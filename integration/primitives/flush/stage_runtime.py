#!/usr/bin/env python3
"""Stage private liburma + UDMA provider; never change /usr/lib64."""
import pathlib,shutil,sys
build=pathlib.Path(sys.argv[1]).resolve();dest=pathlib.Path(sys.argv[2]).resolve()
items=[("liburma.so.0","liburma.so*",""),("liburma_common.so.0","liburma_common.so*",""),
       ("liburma-udma.so","liburma-udma.so*","urma")]
for soname,pattern,sub in items:
 candidates=sorted({p.resolve() for p in build.rglob(pattern) if p.is_file()})
 if len(candidates)!=1: raise SystemExit(f"Expected one {pattern}, got {candidates}")
 folder=dest/sub;folder.mkdir(parents=True,exist_ok=True)
 target=folder/soname;shutil.copy2(candidates[0],target)
 if soname.endswith(".so.0"):shutil.copy2(candidates[0],folder/soname[:-2])
 print("STAGED",target)
