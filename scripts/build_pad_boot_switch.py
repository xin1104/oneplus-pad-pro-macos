#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""在 Linux 交叉编译、签名并核验 OPD2404 的启动切换工具。"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from toolchain.macho_signature import (  # noqa: E402
    DEFAULT_SIGN_PAGE_BYTES,
    EMPTY_CMS_BLOB,
    EMPTY_REQUIREMENTS_BLOB,
    encode_der_entitlements,
    resign_macho_adhoc,
)
SRC = ROOT / "userland/boot-switch/boot-switch.c"
IDENT = "org.opd2404.boot-switch"
BINARY = "bin/boot-switch"
PLIST = "Library/LaunchDaemons/org.opd2404.boot-healthy.plist"
BOOTD = "Library/LaunchDaemons/org.opd2404.bootd.plist"


def write_bundle_code_resources(contents_dir: Path) -> Path:
    """为 macOS .app/.bundle 生成标准 Contents/_CodeSignature/CodeResources 密封清单。"""
    contents = Path(contents_dir)
    files_v1: dict[str, bytes] = {}
    files_v2: dict[str, dict[str, bytes]] = {}
    skip_top = {"Info.plist", "PkgInfo", "MacOS", "_CodeSignature"}
    for item in sorted(contents.rglob("*")):
        if not item.is_file() or item.is_symlink():
            continue
        rel = item.relative_to(contents).as_posix()
        top = rel.split("/", 1)[0]
        if top in skip_top:
            continue
        body = item.read_bytes()
        h1 = hashlib.sha1(body).digest()
        h2 = hashlib.sha256(body).digest()
        files_v1[rel] = h1
        files_v2[rel] = {"hash": h1, "hash2": h2}
    code_resources = {
        "files": files_v1,
        "files2": files_v2,
        "rules": {
            "^Resources/": True,
            "^Resources/.*\\.lproj/": {"optional": True, "weight": 1000.0},
            "^Resources/.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
            "^Resources/Base\\.lproj/": {"weight": 1010.0},
            "^version.plist$": True,
        },
        "rules2": {
            ".*\\.dSYM($|/)": {"weight": 11.0},
            "^(.*/)?\\.DS_Store$": {"omit": True, "weight": 2000.0},
            "^(Frameworks|SharedFrameworks|PlugIns|Plug-ins|XPCServices|Helpers|MacOS|Library/(Automator|Spotlight|LoginItems))/": {
                "nested": True,
                "weight": 10.0,
            },
            "^.*": True,
            "^Info\\.plist$": {"omit": True, "weight": 20.0},
            "^PkgInfo$": {"omit": True, "weight": 20.0},
            "^Resources/": {"weight": 20.0},
            "^Resources/.*\\.lproj/": {"optional": True, "weight": 1000.0},
            "^Resources/.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
            "^Resources/Base\\.lproj/": {"weight": 1010.0},
            "^[^/]+$": {"nested": True, "weight": 10.0},
            "^embedded\\.provisionprofile$": {"weight": 20.0},
            "^version\\.plist$": {"weight": 20.0},
        },
    }
    seal = contents / "_CodeSignature/CodeResources"
    seal.parent.mkdir(parents=True, exist_ok=True)
    seal.write_bytes(plistlib.dumps(code_resources))
    return seal


def verify_macho_cdhash(data, expected_ident, *, special_slots=None, require_execseg=False, bundle=False):
    """校验 thin arm64e 主程序或指定的 MH_BUNDLE 插件的 CodeDirectory。"""
    if len(data) < 32:
        raise ValueError("Mach-O 文件头不完整")
    magic, cpu, sub, kind, count, size = struct.unpack_from("<6I", data)
    if (magic, cpu, kind) != (0xFEEDFACF, 0x100000C, 8 if bundle else 2) or sub not in (2, 0x80000002, 0x81000002):
        raise ValueError("arm64e Mach-O 类型与预期不符")
    at, end = 32, 32 + size
    if end > len(data):
        raise ValueError("Mach-O 加载命令越界")
    signature = None
    text_filesize = 0
    for _ in range(count):
        if at + 8 > end:
            raise ValueError("Mach-O 加载命令缺失")
        cmd, length = struct.unpack_from("<2I", data, at)
        if length < 8 or length % 8 or at + length > end:
            raise ValueError("Mach-O 加载命令长度错误")
        if cmd == 0x19 and length >= 72:
            segname = data[at + 8 : at + 24].split(b"\0", 1)[0]
            if segname == b"__TEXT":
                _, _, _, text_filesize = struct.unpack_from("<4Q", data, at + 24)
        elif cmd == 0x1D:
            if length != 16 or signature is not None:
                raise ValueError("LC_CODE_SIGNATURE 无效")
            signature = struct.unpack_from("<2I", data, at + 8)
        at += length
    if at != end or signature is None:
        raise ValueError("签名命令缺失或命令表长度错误")
    offset, length = signature
    if offset < end or length < 12 or offset + length > len(data):
        raise ValueError("签名范围无效")
    blob = data[offset:offset + length]
    magic, size, entries = struct.unpack_from(">3I", blob)
    table_end = 12 + entries * 8
    if magic != 0xFADE0CC0 or not table_end <= size <= length:
        raise ValueError("无效的签名 SuperBlob")
    cd = None
    has_requirements_slot = False
    der_ent_blob = None
    for slot, pos in struct.iter_unpack(">2I", blob[12:table_end]):
        if pos < table_end or pos + 8 > size:
            raise ValueError("签名索引越界")
        tag, n = struct.unpack_from(">2I", blob, pos)
        if n < 8 or pos + n > size:
            raise ValueError("签名子块越界")
        if slot == 0:
            if cd is not None or tag != 0xFADE0C02 or n < 44:
                raise ValueError("主 CodeDirectory 无效")
            cd = blob[pos:pos + n]
        elif slot == 2 and tag == 0xFADE0C01:
            has_requirements_slot = True
        elif slot == 7 and tag == 0xFADE7172:
            der_ent_blob = blob[pos:pos + n]
    if der_ent_blob is not None:
        der_payload = der_ent_blob[8:]
        if len(der_payload) < 6 or der_payload[0] != 0x70:
            raise ValueError("DER entitlements 容器标签无效")
        len_byte = der_payload[1]
        if len_byte < 0x80:
            inner_off, inner_len = 2, len_byte
        else:
            len_n = len_byte & 0x7F
            if len_n == 0 or 2 + len_n > len(der_payload):
                raise ValueError("DER entitlements 容器标签无效")
            inner_off = 2 + len_n
            inner_len = int.from_bytes(der_payload[2:inner_off], "big")
        if (inner_off + inner_len != len(der_payload)
                or der_payload[inner_off:inner_off + 4] != b"\x02\x01\x01\xb0"):
            raise ValueError("DER entitlements 容器标签无效")
    if cd is None:
        raise ValueError("缺少主 CodeDirectory")
    cd_version = struct.unpack_from(">I", cd, 8)[0]
    flags, hashes, ident, specials, pages, limit = struct.unpack_from(">6I", cd, 12)
    if not flags & 2 or limit != offset or cd[36:38] != b"\x20\x02" or not 12 <= cd[39] <= 16:
        raise ValueError("需要 SHA-256 临时签名及完整代码范围")
    exec_seg_limit = 0
    exec_seg_flags = 0
    if cd_version >= 0x20400 and len(cd) >= 88:
        _, exec_seg_limit, exec_seg_flags = struct.unpack_from(">3Q", cd, 64)
    if require_execseg:
        if cd_version < 0x20400 or len(cd) < 88:
            raise ValueError("Bundle 签名需要 CodeDirectory v0x20400+")
        if text_filesize and exec_seg_limit != text_filesize:
            raise ValueError(f"CodeDirectory execSegLimit ({exec_seg_limit}) 与 __TEXT ({text_filesize}) 不匹配")
        if bool(exec_seg_flags & 0x1) == bundle:
            raise ValueError("CodeDirectory 的 CS_EXECSEG_MAIN_BINARY 标志与 Mach-O 类型不符")
        if not has_requirements_slot:
            raise ValueError("SuperBlob 缺少 CSSLOT_REQUIREMENTS (slot 2)")
    page_size = 1 << cd[39]
    strings_end = hashes - specials * 32
    if not 44 <= ident < strings_end or hashes + pages * 32 > len(cd):
        raise ValueError("CodeDirectory 偏移越界")
    if not cd[ident:strings_end].startswith(expected_ident.encode() + b"\0"):
        raise ValueError("签名标识不匹配")
    if pages != (limit + page_size - 1) // page_size:
        raise ValueError("签名未覆盖全部代码页")
    for i in range(pages):
        start = hashes + 32 * i
        page = data[i * page_size:min((i + 1) * page_size, limit)]
        if cd[start:start + 32] != hashlib.sha256(page).digest():
            raise ValueError(f"代码页 {i} 的 SHA-256 不匹配")
    if special_slots:
        if specials < max(special_slots.keys()):
            raise ValueError("CodeDirectory 缺少必需的 Bundle 特殊槽位")
        for slot_idx, slot_bytes in special_slots.items():
            pos = hashes - 32 * slot_idx
            if pos < 44 or cd[pos:pos + 32] != hashlib.sha256(slot_bytes).digest():
                raise ValueError(f"CodeDirectory 特殊槽位 -{slot_idx} SHA-256 不匹配")
    result = dict(cdhash=hashlib.sha256(cd).hexdigest()[:40],
                  sha256=hashlib.sha256(data).hexdigest(), bytes=len(data),
                  code_directory_page_bytes=page_size)
    if require_execseg:
        result.update(identifier=expected_ident, version=cd_version,
                      exec_seg_limit=exec_seg_limit, exec_seg_flags=exec_seg_flags)
    return result


def build_signed(description, package, src, ident, executable, resources, flags=()):
    """两个用户态程序共用交叉工具链、签名校验和发布清单格式。"""
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--work", type=Path, default=ROOT / ".cache/pad-metal-linux")
    parser.add_argument("--output", type=Path, default=ROOT / "out/power-caihong" / package)
    args = parser.parse_args()
    work, out = args.work.resolve(), args.output.resolve()
    binary = out / executable
    binary.parent.mkdir(parents=True, exist_ok=True)
    llvm = work / "llvm-apt/sysroot/usr"
    sdk = work / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    tools = work / "bin"
    llvm_bin = llvm / "lib/llvm-24/bin"
    env = dict(os.environ, PATH=f"{tools}:{os.environ['PATH']}", PAD_METAL_SDK=str(sdk),
               PAD_METAL_BIN=str(tools), PAD_METAL_LLVM=str(llvm_bin),
               LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib")
    subprocess.run([tools / "clang", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk,
                    "-O2", "-Wall", "-Wextra", "-Werror", *flags, "-o", binary, src], env=env, check=True)
    subprocess.run([llvm_bin / "llvm-strip", "-x", binary], env=env, check=True)
    ent = src.with_name("entitlements.plist")
    subprocess.run([tools / "ldid-metal", f"-S{ent}",
                    "-Hsha256", f"-I{ident}", binary], env=env, check=True)
    ldid_bin = tools / "ldid-metal"
    real_signer = ldid_bin.is_file() and binary.is_file() and b"__LINKEDIT" in binary.read_bytes()[:4096]
    if real_signer:
        resign_macho_adhoc(binary, ident, entitlements_plist=ent if ent.is_file() else None)
    info = verify_macho_cdhash(binary.read_bytes(), ident, require_execseg=real_signer)
    files = {executable: info["sha256"]}
    for name in resources:
        dest = out / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src.with_name(dest.name), dest)
        files[name] = hashlib.sha256(dest.read_bytes()).hexdigest()
    report = dict(built=True, target="macos27", source=src.relative_to(ROOT).as_posix(), **info, files=files)
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{package} 构建完成，CDHash {info['cdhash']}")


def main():
    build_signed(__doc__, "boot-switch", SRC, IDENT, BINARY, (PLIST, BOOTD))


if __name__ == "__main__":
    main()
