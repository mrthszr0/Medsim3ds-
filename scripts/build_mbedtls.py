#!/usr/bin/env python3
"""Builds static mbedTLS v2.28.x TLS 1.2 library for Nintendo 3DS (devkitARM).
Auto-discovers arm-none-eabi-gcc/ar/ranlib without depending on shell PATH!
"""
import concurrent.futures
import glob
import os
import shutil
import subprocess
import sys


def find_tool(name: str) -> str:
    candidates = []
    devkitarm = os.environ.get("DEVKITARM", "")
    devkitpro = os.environ.get("DEVKITPRO", "/opt/devkitpro")
    if devkitarm:
        candidates.append(os.path.join(devkitarm, "bin", name))
    candidates.append(os.path.join(devkitpro, "devkitARM", "bin", name))
    candidates.append(os.path.join("/opt/devkitpro/devkitARM/bin", name))
    w = shutil.which(name)
    if w:
        candidates.append(w)
    for c in candidates:
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    raise FileNotFoundError(
        f"Could not find {name}. Checked: {candidates}. "
        f"DEVKITPRO={devkitpro!r} DEVKITARM={devkitarm!r} PATH={os.environ.get('PATH')!r}"
    )


def main() -> int:
    root = os.getcwd()
    lib_dir = os.path.join(root, "third_party", "mbedtls", "library")
    inc_mbed = os.path.join(root, "third_party", "mbedtls", "include")
    inc_user = os.path.join(root, "include")
    out_dir = os.path.join(root, "third_party", "mbedtls", "build_3ds")
    os.makedirs(out_dir, exist_ok=True)

    gcc = find_tool("arm-none-eabi-gcc")
    ar = find_tool("arm-none-eabi-ar")
    ranlib = find_tool("arm-none-eabi-ranlib")
    print(f"[mbedTLS] Using gcc={gcc}")
    print(f"[mbedTLS] Using ar={ar}")

    devkitpro = os.environ.get("DEVKITPRO", "/opt/devkitpro")
    libctru_inc = os.path.join(devkitpro, "libctru", "include")

    c_files = sorted(glob.glob(os.path.join(lib_dir, "*.c")))
    if not c_files:
        print(f"ERROR: No .c files found in {lib_dir}", file=sys.stderr)
        return 1
    print(f"[mbedTLS] Compiling {len(c_files)} C files for Nintendo 3DS (ARMv6K)...")

    base_flags = [
        gcc, "-c", "-O2", "-w",
        "-march=armv6k", "-mtune=mpcore", "-mfloat-abi=hard", "-mtp=soft",
        "-ffunction-sections", "-fdata-sections",
        "-D__3DS__",
        '-DMBEDTLS_USER_CONFIG_FILE="mbedtls_3ds_config.h"',
        f"-I{inc_user}",
        f"-I{inc_mbed}",
        f"-I{lib_dir}",
    ]
    if os.path.isdir(libctru_inc):
        base_flags.append(f"-I{libctru_inc}")

    def compile_one(src: str):
        base = os.path.splitext(os.path.basename(src))[0]
        obj = os.path.join(out_dir, base + ".o")
        cmd = base_flags + [src, "-o", obj]
        res = subprocess.run(cmd, capture_output=True, text=True)
        return (src, obj, res.returncode, res.stderr)

    objs = []
    workers = max(1, (os.cpu_count() or 2))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        for src, obj, rc, err in ex.map(compile_one, c_files):
            if rc != 0:
                print(f"ERROR compiling {src}:\n{err}", file=sys.stderr)
                return rc
            objs.append(obj)

    archive = os.path.join(out_dir, "libmbedtls_all.a")
    if os.path.exists(archive):
        os.remove(archive)
    res_ar = subprocess.run([ar, "rcs", archive] + objs, capture_output=True, text=True)
    if res_ar.returncode != 0:
        print(f"ERROR archiving {archive}:\n{res_ar.stderr}", file=sys.stderr)
        return res_ar.returncode

    res_rl = subprocess.run([ranlib, archive], capture_output=True, text=True)
    if res_rl.returncode != 0:
        print(f"ERROR running ranlib:\n{res_rl.stderr}", file=sys.stderr)
        return res_rl.returncode

    sz = os.path.getsize(archive)
    print(f"[mbedTLS] Built {archive} ({sz:,} bytes, {len(objs)} objects) successfully!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
