#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""在 Linux 交叉编译、签名并暂存状态栏启动切换工具及内置 macOS 在线升级脚本。"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import zipfile

if __package__:
    from . import build_pad_boot_switch as build
else:
    import build_pad_boot_switch as build

SRC = build.ROOT / "userland/pad-companion/PadCompanion.m"
UPDATE_ENTRY = build.ROOT / "userland/pad-companion/pad-update.py"
DIAG_SRC = build.ROOT / "userland/pad-companion/pad-diag.sh"
IDENT = "org.opd2404.companion"
BINARY = "bin/pad-companion"
PLIST = "Library/LaunchAgents/org.opd2404.companion.plist"
UPDATE_BIN = "bin/pad-update"
DIAG_BIN = "bin/pad-diag.sh"
# 保留 DIAG_BIN 以兼容历史 v0.6.80 归档校验；新构建与发布流程不再将 DIAG_BIN 写入 pad-companion/report.json。
OPTIONAL_RESOURCES = (UPDATE_BIN, DIAG_BIN)

# 构建单文件自包含 bin/pad-update 所需的纯标准库源码文件清单
_UPDATE_BUNDLE_FILES = (
    "VERSION",
    "board.toml",
    "pins/upstream-sources.lock.toml",
    "installer/__init__.py",
    "installer/_toml.py",
    "installer/_zstd.py",
    "installer/apple_inputs.py",
    "installer/assemble.py",
    "installer/baseline.py",
    "installer/boot_guard.py",
    "installer/device_firmware.py",
    "installer/layout.py",
    "installer/macos_online_update.py",
    "installer/macos_seed.py",
    "installer/maintenance.py",
    "installer/prebuilt.py",
    "installer/root_policy.py",
    "installer/state.py",
    "scripts/__init__.py",
    "scripts/build_pad_audio_hal.py",
    "scripts/build_pad_baa_compat.py",
    "scripts/build_pad_boot_switch.py",
    "scripts/build_pad_companion.py",
    "scripts/build_pad_osk.py",
    "scripts/build_pad_powerd.py",
    "scripts/build_pad_rotated.py",
    "scripts/build_pad_torch.py",
    "scripts/build_pad_video_service.py",
    "scripts/build_pad_wifi_service.py",
    "scripts/pad_adt_identity.py",
    "scripts/pad_device_identity.py",
    "scripts/prelink_pad_kernel.py",
    "scripts/stage_pad_dualmode.py",
    "toolchain/__init__.py",
    "toolchain/macho_signature.py",
    "tools/__init__.py",
    "tools/apple_aea.py",
    "tools/boot_hook.py",
    "tools/build_installer_img.py",
)


def build_self_contained_pad_update(dest: Path, *, root: Path | None = None) -> bytes:
    """生成确定性的单文件自包含可执行 zipapp（#!/usr/bin/env python3），供运行中 macOS 直接升级。"""
    repo = Path(root) if root is not None else build.ROOT
    buf = io.BytesIO()
    buf.write(b"#!/usr/bin/env python3\n")
    fixed_time = (2026, 1, 1, 0, 0, 0)
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        entry_src = repo / "userland/pad-companion/pad-update.py"
        info = zipfile.ZipInfo("__main__.py", date_time=fixed_time)
        info.external_attr = 0o755 << 16
        zf.writestr(info, entry_src.read_bytes().replace(b"\r\n", b"\n"), compress_type=zipfile.ZIP_DEFLATED)
        for rel in sorted(_UPDATE_BUNDLE_FILES):
            src = repo / rel
            if not src.is_file():
                if rel.endswith("/__init__.py"):
                    data = b""
                else:
                    raise FileNotFoundError(f"打包 bin/pad-update 缺少文件: {rel}")
            else:
                data = src.read_bytes().replace(b"\r\n", b"\n")
            zi = zipfile.ZipInfo(rel, date_time=fixed_time)
            zi.external_attr = 0o644 << 16
            zf.writestr(zi, data, compress_type=zipfile.ZIP_DEFLATED)
    payload = buf.getvalue()
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(payload)
    os.chmod(dest, 0o755)
    return payload


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, default=build.ROOT / ".cache/pad-metal-linux")
    parser.add_argument("--output", type=Path, default=build.ROOT / "out/power-caihong/pad-companion")
    args = parser.parse_args()
    work, out = args.work.resolve(), args.output.resolve()
    binary = out / BINARY
    binary.parent.mkdir(parents=True, exist_ok=True)
    llvm = work / "llvm-apt/sysroot/usr"
    sdk = work / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    tools = work / "bin"
    llvm_bin = llvm / "lib/llvm-24/bin"
    env = dict(
        os.environ,
        PATH=f"{tools}:{os.environ['PATH']}",
        PAD_METAL_SDK=str(sdk),
        PAD_METAL_BIN=str(tools),
        PAD_METAL_LLVM=str(llvm_bin),
        LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib",
    )
    ver_file = build.ROOT / "VERSION"
    project_ver = ver_file.read_text(encoding="utf-8").strip() if ver_file.is_file() else "0.0.0"
    flags = (
        "-fobjc-arc", "-fblocks", "-Wno-deprecated-declarations", "-Wno-unused-parameter",
        f'-DOPD2404_PROJECT_VERSION="{project_ver}"',
        "-framework", "AppKit", "-framework", "Foundation", "-framework", "IOKit",
    )
    subprocess.run(
        [
            tools / "clang", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk,
            "-O2", "-Wall", "-Wextra", "-Werror", *flags, "-o", binary, SRC,
        ],
        env=env,
        check=True,
    )
    subprocess.run([llvm_bin / "llvm-strip", "-x", binary], env=env, check=True)
    entitlements = SRC.with_name("entitlements.plist")
    subprocess.run(
        [tools / "ldid-metal", f"-S{entitlements}", "-Hsha256", f"-I{IDENT}", binary],
        env=env,
        check=True,
    )
    build.resign_macho_adhoc(binary, IDENT, entitlements_plist=entitlements, main_binary=True)
    info = build.verify_macho_cdhash(
        binary.read_bytes(), IDENT, special_slots={2: build.EMPTY_REQUIREMENTS_BLOB}, require_execseg=True,
    )
    plist = out / PLIST
    plist.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(SRC.with_name(plist.name), plist)
    files = {BINARY: info["sha256"], PLIST: hashlib.sha256(plist.read_bytes()).hexdigest()}

    if (build.ROOT / "board.toml").is_file() and UPDATE_ENTRY.is_file():
        upd_bytes = build_self_contained_pad_update(out / UPDATE_BIN)
        files[UPDATE_BIN] = hashlib.sha256(upd_bytes).hexdigest()
    if DIAG_SRC.is_file():
        diag_dest = out / DIAG_BIN
        diag_dest.parent.mkdir(parents=True, exist_ok=True)
        diag_bytes = DIAG_SRC.read_bytes().replace(b"\r\n", b"\n")
        diag_dest.write_bytes(diag_bytes)
        os.chmod(diag_dest, 0o755)

    report = dict(built=True, target="macos27", binary=BINARY, source=SRC.relative_to(build.ROOT).as_posix(),
                  project_version=project_ver, **info, files=files)
    manifest = json.dumps(report, indent=2) + "\n"
    (out / "cdhashes.txt").write_bytes((info["cdhash"] + "\n").encode("ascii"))
    (out / "manifest.json").write_text(manifest, encoding="utf-8")
    # 发布工具沿用各板级组件统一的 report.json 入口。
    (out / "report.json").write_text(manifest, encoding="utf-8")
    print(f"pad-companion 构建完成，CDHash {info['cdhash']}")


if __name__ == "__main__":
    main()
