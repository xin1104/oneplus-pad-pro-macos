#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-compile and sign arm64e libunixnu_baa_compat.dylib & libunixnu_ids_compat.dylib on Linux."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))
from toolchain.macho_signature import DEFAULT_SIGN_PAGE_BYTES, resign_macho_adhoc  # noqa: E402
WORK = ROOT / ".cache/pad-metal-linux"
DEFAULT_OUT = ROOT / "out/power-caihong/baa-compat"

LIBS = (
    {
        "name": "libunixnu_baa_compat.dylib",
        "rel": "lib/libunixnu_baa_compat.dylib",
        "ident": "org.unixnu.baa-compat",
        "src": ROOT / "package/baa-compat/BaaCompat.mm",
        "frameworks": ("Foundation", "CoreFoundation"),
        "weak_frameworks": ("DeviceIdentity",),
        "private_frameworks": True,
        "require_interpose": True,
    },
    {
        "name": "libunixnu_ids_compat.dylib",
        "rel": "lib/libunixnu_ids_compat.dylib",
        "ident": "org.unixnu.ids-compat",
        "src": ROOT / "package/ids-compat/IdsCompat.mm",
        "frameworks": ("Foundation", "CoreFoundation", "Security"),
        "weak_frameworks": (),
        "private_frameworks": False,
        "require_interpose": False,
    },
)


def verify_dylib_and_cdhash(binary: Path, expected_ident: str) -> dict:
    """Validate arm64e MH_DYLIB, zero static initializers, and SHA-256 CodeDirectory."""
    data = binary.read_bytes()
    if len(data) < 32:
        raise ValueError(f"Truncated Mach-O header: {binary}")
    magic, cpu, sub, kind, count = struct.unpack_from("<5I", data)
    # MH_MAGIC_64, CPU_TYPE_ARM64, arm64e subtype, MH_DYLIB (6)
    if (magic, cpu, kind) != (0xFEEDFACF, 0x0100000C, 6) or sub not in (0x80000002, 0x81000002):
        raise ValueError(
            f"Unexpected arm64e dylib header for {binary.name}: "
            f"magic={hex(magic)} cpu={hex(cpu)} sub={hex(sub)} kind={kind}"
        )
    at = 32
    offset = length = 0
    has_interpose = False
    for _ in range(count):
        if at + 8 > len(data):
            raise ValueError(f"Truncated load command in {binary.name}")
        cmd, size = struct.unpack_from("<2I", data, at)
        if size < 8 or at + size > len(data):
            raise ValueError(f"Invalid load command size in {binary.name}")
        if cmd == 0x1D:  # LC_CODE_SIGNATURE
            if size < 16:
                raise ValueError(f"Truncated LC_CODE_SIGNATURE in {binary.name}")
            offset, length = struct.unpack_from("<2I", data, at + 8)
        elif cmd == 0x19:  # LC_SEGMENT_64
            if size < 72:
                raise ValueError(f"Truncated LC_SEGMENT_64 in {binary.name}")
            nsects = struct.unpack_from("<I", data, at + 64)[0]
            if 72 + 80 * nsects > size:
                raise ValueError(f"Truncated section table in {binary.name}")
            sec_at = at + 72
            for _ in range(nsects):
                sectname = data[sec_at : sec_at + 16].split(b"\0", 1)[0].decode(errors="ignore")
                if sectname in ("__mod_init_func", "__init_offsets"):
                    raise ValueError(
                        f"Forbidden static initializer section {sectname} in {binary.name}"
                    )
                if sectname == "__interpose":
                    has_interpose = True
                sec_at += 80
        at += size
    if not offset or length < 12 or offset + length > len(data):
        raise ValueError(f"Missing or invalid LC_CODE_SIGNATURE in {binary.name}")
    packed = data[offset : offset + length]
    smagic, send, entries = struct.unpack_from(">3I", packed)
    if smagic != 0xFADE0CC0 or not 12 + 8 * entries <= send <= len(packed):
        raise ValueError(f"Invalid signature superblob in {binary.name}")
    cd = None
    for slot, pos in struct.iter_unpack(">2I", packed[12 : 12 + 8 * entries]):
        if slot == 0:
            if pos < 12 + 8 * entries or pos + 8 > send:
                raise ValueError(f"Invalid CodeDirectory offset in {binary.name}")
            size = struct.unpack_from(">I", packed, pos + 4)[0]
            if size < 40 or pos + size > send:
                raise ValueError(f"Truncated CodeDirectory in {binary.name}")
            cd = packed[pos : pos + size]
            break
    if not cd:
        raise ValueError(f"Missing CodeDirectory in {binary.name}")
    cmagic, csize, _, flags, hashes, ident_off, _specials, pages, limit = struct.unpack_from(">9I", cd)
    name = cd[ident_off : cd.index(b"\0", ident_off)].decode()
    hash_size, hash_type, _, page_shift = cd[36:40]
    page_size = 1 << page_shift
    if (cmagic, csize, limit, name) != (0xFADE0C02, len(cd), offset, expected_ident) or not (flags & 2):
        raise ValueError(f"Unexpected CodeDirectory for {name} (expected {expected_ident})")
    if hash_size != 32 or hash_type != 2:
        raise ValueError(f"Expected SHA-256 CodeDirectory in {binary.name} (hashSize={hash_size}, hashType={hash_type})")
    if pages != (limit + page_size - 1) // page_size or hashes + pages * hash_size > csize:
        raise ValueError(f"Invalid CodeDirectory page count or hash table in {binary.name}")
    for i in range(pages):
        start = hashes + hash_size * i
        want = hashlib.sha256(data[i * page_size : min((i + 1) * page_size, limit)]).digest()
        if cd[start : start + hash_size] != want:
            raise ValueError(f"Code page {i} hash mismatch in {binary.name}")
    return {
        "ident": expected_ident,
        "cdhash": hashlib.sha256(cd).hexdigest()[:40],
        "sha256": hashlib.sha256(data).hexdigest(),
        "bytes": len(data),
        "cpu_subtype": hex(sub),
        "code_directory_page_bytes": page_size,
        "mod_init_func": 0,
        "init_offsets": 0,
        "has_interpose": has_interpose,
    }


def _parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--work", type=Path, default=WORK, help="pad-metal-linux toolchain directory")
    ap.add_argument("--output", type=Path, default=DEFAULT_OUT, help="output directory")
    return ap.parse_args(argv)


def main(argv=None) -> None:
    args = _parse_args(argv)
    work = args.work.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    lib_dir = out / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)

    llvm = work / "llvm-apt/sysroot/usr"
    llvm_bin = llvm / "lib/llvm-24/bin"
    sdk = work / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    bindir = work / "bin"

    files: dict[str, str] = {}
    binaries: dict[str, dict] = {}
    with tempfile.TemporaryDirectory(dir=out, prefix=".baa-compat-stage-") as stage_str:
        stage = Path(stage_str)
        tmp_dir = stage / "tmp"
        tmp_dir.mkdir(parents=True, exist_ok=True)
        stage_lib_dir = stage / "lib"
        stage_lib_dir.mkdir(parents=True, exist_ok=True)
        env = dict(
            os.environ,
            TMPDIR=str(tmp_dir),
            PATH=f"{bindir}:{os.environ['PATH']}",
            PAD_METAL_SDK=str(sdk),
            PAD_METAL_BIN=str(bindir),
            PAD_METAL_LLVM=str(llvm_bin),
            LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib",
        )

        staged_dylibs: list[tuple[Path, Path]] = []
        for spec in LIBS:
            obj = stage / (spec["src"].stem + ".o")
            dylib = stage_lib_dir / spec["name"]
            compile_fw_flags = (
                ["-F", str(sdk / "System/Library/PrivateFrameworks")] if spec.get("private_frameworks") else []
            )
            subprocess.run(
                [
                    str(llvm_bin / "clang++"),
                    "-std=c++17",
                    "-target", "arm64e-apple-macos27.0",
                    "-isysroot", str(sdk),
                    *compile_fw_flags,
                    "-Os",
                    "-fobjc-arc",
                    "-fvisibility=hidden",
                    "-fstack-protector-strong",
                    "-Wall", "-Wextra", "-Werror",
                    "-c",
                    "-o", str(obj),
                    str(spec["src"]),
                ],
                env=env,
                check=True,
            )
            fw_flags = list(compile_fw_flags)
            for fw in spec["frameworks"]:
                fw_flags.extend(["-framework", fw])
            for fw in spec.get("weak_frameworks", ()):
                fw_flags.extend(["-weak_framework", fw])
            subprocess.run(
                [
                    str(llvm_bin / "clang++"),
                    "-target", "arm64e-apple-macos27.0",
                    f"--ld-path={llvm_bin / 'ld64.lld'}",
                    "-mlinker-version=1230.0",
                    "-isysroot", str(sdk),
                    "-dynamiclib",
                    "-install_name", f"/usr/lib/{spec['name']}",
                    "-fobjc-arc",
                    "-Wl,-fatal_warnings",
                    *fw_flags,
                    str(obj),
                    "-o", str(dylib),
                ],
                env=env,
                check=True,
            )
            subprocess.run(
                [str(bindir / "ldid-metal"), "-S", "-Hsha256", f"-I{spec['ident']}", str(dylib)],
                env=env,
                check=True,
            )
            resign_macho_adhoc(dylib, spec["ident"], main_binary=False,
                               code_page_bytes=DEFAULT_SIGN_PAGE_BYTES)
            meta = verify_dylib_and_cdhash(dylib, spec["ident"])
            if spec.get("require_interpose") and not meta["has_interpose"]:
                raise ValueError(f"Missing required __interpose section in {spec['name']}")
            files[spec["rel"]] = meta["sha256"]
            binaries[spec["rel"]] = meta
            staged_dylibs.append((dylib, lib_dir / spec["name"]))
            print(
                f"SUCCESS: {spec['name']} (arm64e, 0 __mod_init_func, 0 __init_offsets) "
                f"cdhash={meta['cdhash']} bytes={meta['bytes']} cd_page={meta['code_directory_page_bytes']}"
            )

        primary = binaries[LIBS[0]["rel"]]
        secondary = binaries[LIBS[1]["rel"]]
        report = {
            "built": True,
            "target": "macos27",
            "arch": "arm64e",
            "cdhash": primary["cdhash"],
            "sha256": primary["sha256"],
            "bytes": primary["bytes"],
            "extra_cdhashes": [secondary["cdhash"]],
            "binaries": binaries,
            "files": files,
        }
        staged_report = stage / "report.json"
        staged_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
        for src_dylib, dst_dylib in staged_dylibs:
            src_dylib.replace(dst_dylib)
        staged_report.replace(out / "report.json")


if __name__ == "__main__":
    main()
