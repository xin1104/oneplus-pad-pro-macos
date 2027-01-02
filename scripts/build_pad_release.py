#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""组装、审计 OPD2404 发布目录，只有显式指定 --publish 才调用 GitHub CLI。"""

import argparse
import io
import json
from pathlib import Path, PurePosixPath
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
if __name__ == "__main__":
    sys.path.insert(0, str(ROOT))

from installer import prebuilt
from installer.assemble import PRELINK_FILES, derive_device_identity, validate_prelink_inputs
from installer.prebuilt import ComplianceError
from scripts import build_pad_baa_compat, build_pad_companion, pad_adt_identity, stage_pad_dualmode as stage
from tools.build_installer_img import RUNTIME, extract_ramdisk_file, inspect_installer_img

PROFILE = "profiles/os/macos-27.3-26C5035r/profile.toml"
KIT = "kits/XnuPrelink"
HOST_TOOLS = {"mkapfs", "apfsck", "lzfse"}


def _audit_name(name):
    prebuilt.audit_member_name(name)
    if any(p.casefold() in {"private", "firmware", ".git", "__pycache__", ".env"}
           for p in PurePosixPath(name).parts):
        raise ComplianceError(f"禁止发布 {name}")


def _copy(source, target):
    source = Path(source)
    _audit_name(source.name)
    if source.is_symlink() or not source.is_file():
        raise ComplianceError(f"需要普通文件 {source}")
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(source, target)


def _audit_adt(boot, *, require_outside_kept=True):
    data = (boot / "kernel.macho.adt").read_bytes()
    offsets = json.loads((boot / "identity-offsets.json").read_bytes())
    prebuilt.audit_adt_template(data, offsets, require_outside_kept=require_outside_kept)


def _stage_boot(boot, stage0, uefi, adt, identity_offsets, unixnu_toml, root_policies, *, version=None):
    for source, name in ((stage0, "stage0.bin"), (uefi, "uefi.bin"), (adt, "kernel.macho.adt"),
                         (identity_offsets, "identity-offsets.json"), (unixnu_toml, "unixnu.toml"),
                         (root_policies, "root-policies.bin")):
        _copy(source, boot / name)
    _audit_adt(boot, require_outside_kept=False)
    adt_path = boot / "kernel.macho.adt"
    adt_buf = bytearray(adt_path.read_bytes())
    adt_changed = bool(pad_adt_identity.clear_display_notch_properties(adt_buf))
    if pad_adt_identity.add_board_outside_kept(adt_buf):
        adt_changed = True
    if version:
        prev_ver = pad_adt_identity.read_board_project_version(adt_buf)
        new_ver = pad_adt_identity.add_board_project_version(adt_buf, version=version)
        if prev_ver != new_ver:
            adt_changed = True
    if adt_changed:
        new_offsets = pad_adt_identity.recompute_identity_offsets(adt_buf)
        adt_path.write_bytes(bytes(adt_buf))
        (boot / "identity-offsets.json").write_text(
            json.dumps(new_offsets, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
    _audit_adt(boot, require_outside_kept=True)
    prebuilt.audit_boot_config((boot / "unixnu.toml").read_bytes().decode("utf-8"))
    for table in Path(root_policies).parent.glob("*.vroot"):
        _copy(table, boot / table.name)
    try:
        prebuilt.root_policy.load(boot / "root-policies.bin")
    except ValueError as exc:
        raise ComplianceError(str(exc)) from exc


def _stage_kernel(dest, kernel, startup_json, unixnu_root):
    kernel = Path(kernel)
    _audit_name(kernel.name)
    if not kernel.name.startswith("mach."):
        raise ValueError("需要未预链接的 mach.* 原生内核")
    _copy(kernel, dest / kernel.name)
    prebuilt.measure_kernel(dest)
    _copy(startup_json, dest / "startup.o.json")
    core = Path(unixnu_root) if unixnu_root else ROOT / "sources/UniXNU"
    if not (core / PROFILE).is_file():
        raise ValueError("内核包需要配套 OS 配置，请指定 --unixnu-root")
    for rel in PRELINK_FILES:
        _copy(ROOT / "tools/xnuprelink" / rel, dest / "prelink" / KIT / rel)
    _copy(core / PROFILE, dest / "prelink" / PROFILE)
    validate_prelink_inputs(dest.parent)


def _verify_userland_metal(addon, listed):
    """发布时强制以本次源码锁和实际插件签名为准。"""
    expected = prebuilt.native_metal_expectations(ROOT / "pins/upstream-sources.lock.toml")
    measured = prebuilt.verify_native_metal_bundle(
        addon, publish_marker=addon / prebuilt.METAL_MARKER, **expected)
    if measured["cdhash"] not in listed:
        raise ComplianceError("发布用户态归档中 NativeAdrenoMetal 的 CDHash 未收录在 cdhashes.json 中")
    return measured


def _stage_userland(dest, addon, cdhashes, boot_switch, companion, osk, wifi_service=None,
                    powerd=None, torch=None, rotated=None, audio_hal=None, video_service=None,
                    gpu_bundle=None, baa_compat=None):
    addon = Path(addon)
    prebuilt.audit_prebuilt_tree(addon, kind="userland")
    replaced = tuple(spec.BUNDLE_REL + "/" for spec, source in
                     ((stage.audio, audio_hal), (stage.video, video_service)) if source)
    for source in addon.rglob("*"):
        name = source.relative_to(addon).as_posix()
        _audit_name(name)
        if len(name.encode()) >= 160:
            raise ComplianceError(f"NGPUADD2 插件路径过长 {name}")
        if source.is_symlink() or getattr(source, "is_junction", lambda: False)():
            raise ComplianceError(f"插件含链接 {name}")
        if gpu_bundle and (name in (prebuilt.METAL_BUNDLE, prebuilt.METAL_MARKER)
                           or name.startswith(prebuilt.METAL_BUNDLE + "/")):
            continue
        # 复用旧插件时，登录项、可执行文件、诊断脚本与显式传入的媒体插件均以本次校验的组件为准。
        if (stage.is_legacy_companion_path(name)
                or name in (build_pad_companion.PLIST, build_pad_companion.BINARY, build_pad_companion.DIAG_BIN)
                or name.startswith(replaced)):
            continue
        if source.is_file():
            _copy(source, dest / "addon" / name)
    # 预置固定 coreos 目录标记，确保旧版在线升级器首次升级即可激活系统名称只读视图。
    coreos_marker_dest = dest / "addon" / stage.COREOS_MARKER
    coreos_marker_dest.parent.mkdir(parents=True, exist_ok=True)
    coreos_marker_dest.write_bytes(b"1\n")
    coreos_marker_dest.chmod(0o644)
    # 将只读诊断脚本直接归入 addon/bin/，既保留 /private/var/ngpu/bin/pad-diag.sh（0o755），
    # 又保持 pad-companion/report.json 清单与 v0.6.65-v0.6.70 旧版在线更新器 100% 兼容。
    diag_source = None
    if companion:
        cand_diag = Path(companion) / build_pad_companion.DIAG_BIN
        if cand_diag.is_file() and not cand_diag.is_symlink():
            diag_source = cand_diag
    if diag_source is None and build_pad_companion.DIAG_SRC.is_file() and not build_pad_companion.DIAG_SRC.is_symlink():
        diag_source = build_pad_companion.DIAG_SRC
    if diag_source is not None:
        diag_dest = dest / "addon" / build_pad_companion.DIAG_BIN
        diag_dest.parent.mkdir(parents=True, exist_ok=True)
        diag_dest.write_bytes(diag_source.read_bytes().replace(b"\r\n", b"\n"))
        diag_dest.chmod(0o755)
    # Account setup is scoped to the new Data volume's seeded user.
    # Do not carry forward the legacy all-users launch daemon from an old addon.
    (dest / "addon" / prebuilt.LEGACY_ACCOUNT_JOB).unlink(missing_ok=True)
    # Reused addons can predate the current reconnect policy.
    job = dest / "addon" / prebuilt.WIFI_SUPPLICANT[-1]
    if job.is_file():
        daemon = plistlib.loads(job.read_bytes())
        daemon["ThrottleInterval"] = 1
        job.write_bytes(plistlib.dumps(daemon))
    _copy(cdhashes, dest / "cdhashes.json")
    hashes = json.loads((dest / "cdhashes.json").read_bytes())
    if not isinstance(hashes, list) or any(not isinstance(h, str) or not re.fullmatch(
            r"[0-9a-fA-F]{40}", h) for h in hashes):
        raise ValueError("cdhashes.json 需要包含 40 位十六进制摘要的列表")
    supplicant_hash = prebuilt.supplicant_cdhash(dest / "addon")
    if supplicant_hash not in {h.lower() for h in hashes}:
        hashes.append(supplicant_hash)
    media = {}
    stage.stage_media_into_addon(media, hashes, audio_hal, video_service)
    if gpu_bundle:
        stage.stage_native_metal_into_addon(media, hashes, gpu_bundle)
    if baa_compat:
        stage.stage_baa_compat_into_addon(media, hashes, baa_compat, required=True)
    for name, (mode, data) in media.items():
        _audit_name(name)
        target = dest / "addon" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        target.chmod(mode)
    for label, package, validate in (
            ("boot-switch", boot_switch, stage.stage_boot_switch_into_addon),
            ("pad-companion", companion, stage.stage_companion_into_addon),
            ("pad-osk", osk, stage.stage_osk_into_addon),
            ("wifi-service", wifi_service, stage.stage_wifi_service_into_addon),
            ("pad-powerd", powerd, stage.stage_powerd_into_addon),
            ("pad-torch", torch, stage.stage_torch_into_addon),
            ("pad-rotated", rotated, stage.stage_rotated_into_addon)):
        if not package:
            continue
        folder = dest / label
        # 只复制签名流程实际验证过的内容，排除构建目录的中间文件。
        verified = {}
        report = validate(verified, hashes, package, required=True)
        if label == "pad-companion" and build_pad_companion.DIAG_BIN in (report.get("files") or {}):
            raise ComplianceError(
                "发布 pad-companion/report.json 不得包含 bin/pad-diag.sh（破坏旧版在线升级兼容）"
            )
        folder.mkdir()
        summary = {key: report[key] for key in ("built", "files", "sha256", "cdhash")}
        if report.get("project_version"):
            summary["project_version"] = report["project_version"]
        if report.get("extra_binaries"):
            summary["extra_binaries"] = report["extra_binaries"]
        if report.get("extra_cdhashes"):
            summary["extra_cdhashes"] = report["extra_cdhashes"]
        (folder / "report.json").write_bytes(json.dumps(summary, sort_keys=True).encode())
        for name, (mode, data) in verified.items():
            _audit_name(name)
            if name.casefold() == "report.json" or len(name.encode()) >= 160:
                raise ComplianceError(f"签名插件路径无效 {name}")
            target = folder / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            target.chmod(mode)
        validate({}, [], folder, required=True)
    (dest / "cdhashes.json").write_text(json.dumps(hashes) + "\n", encoding="utf-8")
    prebuilt.require_board_userland(dest, require_audio_hal=bool(audio_hal),
                                    require_video_service=bool(video_service),
                                    require_baa_compat=True)
    return {"native_metal": _verify_userland_metal(dest / "addon", {h.lower() for h in hashes})}


REQUIRED_USERLAND_PACKAGES = (
    ("boot-switch", stage.stage_boot_switch_into_addon),
    ("pad-companion", stage.stage_companion_into_addon),
    ("pad-osk", stage.stage_osk_into_addon),
    ("wifi-service", stage.stage_wifi_service_into_addon),
)

OPTIONAL_USERLAND_PACKAGES = (
    ("pad-powerd", stage.stage_powerd_into_addon),
    ("pad-torch", stage.stage_torch_into_addon),
    ("pad-rotated", stage.stage_rotated_into_addon),
)


def _audit_image(image, *, expected_version=None):
    try:
        info = inspect_installer_img(image, action="install")
    except ValueError as exc:
        raise ComplianceError(str(exc)) from exc
    files = set(info["files"])
    for name in info["files"]:
        _audit_name(name)
    for folder, modules in RUNTIME.items():
        for module in modules:
            rel = f"opt/caihong/{folder}/{module}.py"
            if rel not in files:
                raise ComplianceError(f"发布安装镜像缺少运行时模块 /{rel}")
    try:
        raw_ver = extract_ramdisk_file(image, "opt/caihong/VERSION").decode("utf-8").strip()
    except (ValueError, UnicodeDecodeError) as exc:
        raise ComplianceError(f"发布安装镜像缺少有效的 /opt/caihong/VERSION: {exc}") from exc
    if not raw_ver:
        raise ComplianceError("发布安装镜像内置 VERSION 为空")
    img_version = prebuilt._version(raw_ver)
    if raw_ver != img_version:
        raise ComplianceError("发布安装镜像内置 VERSION 必须使用规范版本号")
    if expected_version is not None and img_version != prebuilt._version(expected_version):
        raise ComplianceError(
            f"发布安装镜像内置版本 {img_version!r} 与发布版本 {prebuilt._version(expected_version)!r} 不一致"
        )


def _say(message):
    try:
        print(message)
    except UnicodeEncodeError:
        enc = getattr(sys.stdout, "encoding", None) or "ascii"
        print(message.encode(enc, errors="replace").decode(enc, errors="replace"))


def _audit_userland_archive(archive_path, *, require_all_packages=False,
                            require_audio_hal=False, require_video_service=False,
                            kernel_path=None, expected_version=None):
    with tempfile.TemporaryDirectory() as tmp:
        dest = Path(tmp)
        prebuilt.extract_archive(archive_path, dest, kind="userland")
        prebuilt.require_board_userland(dest, require_audio_hal=require_audio_hal,
                                        require_video_service=require_video_service,
                                        require_baa_compat=require_all_packages)
        cdhashes_path = dest / "cdhashes.json"
        if not cdhashes_path.is_file():
            raise ComplianceError("发布用户态归档缺少 cdhashes.json")
        hashes = json.loads(cdhashes_path.read_bytes())
        if not isinstance(hashes, list) or any(
                not isinstance(h, str) or not re.fullmatch(r"[0-9a-fA-F]{40}", h) for h in hashes):
            raise ComplianceError("发布用户态归档 cdhashes.json 格式无效")
        hash_set = {h.lower() for h in hashes}
        addon = dest / "addon"
        for spec in build_pad_baa_compat.LIBS:
            dylib = addon / spec["rel"]
            if not dylib.exists():
                continue
            if not dylib.is_file() or dylib.is_symlink():
                raise ComplianceError(f"发布用户态归档需要普通文件 addon/{spec['rel']}")
            try:
                measured = build_pad_baa_compat.verify_dylib_and_cdhash(dylib, spec["ident"])
            except (ValueError, OSError) as exc:
                raise ComplianceError(f"发布用户态归档 {dylib.name} 签名无效，{exc}") from exc
            if measured["cdhash"].lower() not in hash_set:
                raise ComplianceError(f"发布用户态归档 {dylib.name} 的 CDHash 未收录在 cdhashes.json 中")
        native_metal = None
        if require_all_packages or (addon / prebuilt.METAL_BUNDLE).exists() or (addon / prebuilt.METAL_MARKER).exists():
            native_metal = _verify_userland_metal(addon, hash_set)
        for label, validate in REQUIRED_USERLAND_PACKAGES:
            folder = dest / label
            if not folder.is_dir():
                if require_all_packages:
                    raise ComplianceError(f"发布用户态归档缺少必需的签名组件 {label}")
                continue
            verified = {}
            report = validate(verified, hashes, folder, required=True)
            all_hashes = [report["cdhash"], *(report.get("extra_cdhashes") or ())]
            if any(h.lower() not in hash_set for h in all_hashes):
                raise ComplianceError(f"发布用户态组件 {label} 的 CDHash 未收录在 cdhashes.json 中")
        comp_dir = dest / "pad-companion"
        comp_report = comp_dir / "report.json"
        upd_bin = comp_dir / "bin/pad-update"
        if comp_report.is_file():
            comp_meta = json.loads(comp_report.read_text(encoding="utf-8"))
            if build_pad_companion.DIAG_BIN in (comp_meta.get("files") or {}):
                raise ComplianceError(
                    "发布 pad-companion/report.json 不得包含 bin/pad-diag.sh（破坏旧版在线升级兼容）"
                )
        diag_path = addon / build_pad_companion.DIAG_BIN
        if require_all_packages or diag_path.exists() or diag_path.is_symlink():
            if diag_path.is_symlink() or not diag_path.is_file():
                raise ComplianceError("发布用户态归档缺少必需的 addon/bin/pad-diag.sh 普通文件")
            diag_bytes = diag_path.read_bytes()
            if not diag_bytes or b"\r\n" in diag_bytes or not diag_bytes.startswith(b"#!/bin/sh\n"):
                raise ComplianceError("发布用户态归档 addon/bin/pad-diag.sh 格式无效（须为非空纯 LF #!/bin/sh 脚本）")
        if require_all_packages:
            if upd_bin.is_symlink() or not upd_bin.is_file() or not upd_bin.stat().st_size:
                raise ComplianceError("正式发布用户态归档缺少必需的 pad-companion/bin/pad-update")
        if expected_version is not None:
            exp_ver = prebuilt._version(expected_version)
            if comp_report.is_file():
                meta = json.loads(comp_report.read_text(encoding="utf-8"))
                raw_pv = meta.get("project_version")
                if raw_pv is not None:
                    try:
                        comp_ver = prebuilt._version(str(raw_pv))
                    except ValueError as exc:
                        raise ComplianceError(f"发布 pad-companion project_version 无效: {raw_pv!r}") from exc
                    if comp_ver != exp_ver:
                        raise ComplianceError(
                            f"发布 pad-companion 版本 {comp_ver!r} 与发布版本 {exp_ver!r} 不一致"
                        )
        if require_all_packages or upd_bin.is_file():
            if upd_bin.is_symlink() or not upd_bin.is_file() or not upd_bin.stat().st_size:
                raise ComplianceError("发布 pad-companion/bin/pad-update 无效")
            upd_bytes = upd_bin.read_bytes()
            zstart = upd_bytes.find(b"PK\x03\x04")
            if zstart < 0:
                raise ComplianceError("发布 pad-companion/bin/pad-update 不是有效的 zipapp")
            try:
                with zipfile.ZipFile(io.BytesIO(upd_bytes[zstart:])) as zf:
                    raw_uv = zf.read("VERSION").decode("utf-8").strip()
            except (KeyError, zipfile.BadZipFile, UnicodeDecodeError) as exc:
                raise ComplianceError(f"发布 pad-companion/bin/pad-update 缺少有效的 VERSION: {exc}") from exc
            try:
                upd_ver = prebuilt._version(raw_uv)
            except ValueError as exc:
                raise ComplianceError(f"发布 pad-update 内置 VERSION 无效: {raw_uv!r}") from exc
            if expected_version is not None:
                exp_ver = prebuilt._version(expected_version)
                if upd_ver != exp_ver:
                    raise ComplianceError(
                        f"发布 pad-update 内置版本 {upd_ver!r} 与发布版本 {exp_ver!r} 不一致"
                    )
        for label, validate in OPTIONAL_USERLAND_PACKAGES:
            folder = dest / label
            if not folder.is_dir():
                continue
            verified = {}
            report = validate(verified, hashes, folder, required=True)
            if report["cdhash"].lower() not in hash_set:
                raise ComplianceError(f"发布用户态可选组件 {label} 的 CDHash 未收录在 cdhashes.json 中")
        if kernel_path is not None and (dest / "addon" / stage.video.BUNDLE_REL).is_dir():
            try:
                stage.video.require_iris_host(kernel_path)
            except ValueError as exc:
                raise ComplianceError(str(exc)) from exc
        return native_metal


def verify_release(directory, *, require_audio_hal=False, require_video_service=False,
                   public_keys=None, require_signature=False):
    directory = Path(directory)
    allowed = {prebuilt.SUMS_NAME, prebuilt.MANIFEST_NAME, prebuilt.SIGNATURE_NAME,
               prebuilt.INSTALLER_NAME, *prebuilt.ARCHIVE_NAMES.values()}
    for path in directory.iterdir():
        if path.name not in allowed or path.is_symlink() or not path.is_file():
            raise ComplianceError(f"发布目录存在未授权文件 {path.name}")
    manifest = prebuilt.verify_release_dir(directory, audit=True,
                                           public_keys=public_keys,
                                           require_signature=require_signature,
                                           require_all_packages=True)
    if not {"boot", "kernel", "userland"} <= manifest["archives"].keys():
        raise ComplianceError("发布目录缺少引导、内核或用户态归档")
    if "native_metal" not in manifest.get("components", {}):
        raise ComplianceError("正式发布清单缺少 components.native_metal")
    with tempfile.TemporaryDirectory() as tmp:
        stage_root = Path(tmp)
        prebuilt.extract_archive(directory / manifest["archives"]["kernel"]["filename"],
                                 stage_root / "kernel", kind="kernel")
        _, _, kernel_mach = validate_prelink_inputs(stage_root)
        measured = _audit_userland_archive(
            directory / manifest["archives"]["userland"]["filename"],
            require_all_packages=True,
            require_audio_hal=require_audio_hal, require_video_service=require_video_service,
            kernel_path=kernel_mach,
            expected_version=manifest["version"],
        )
        if measured != manifest["components"]["native_metal"]:
            raise ComplianceError("正式发布清单 native_metal 与实测插件不一致")
    with prebuilt._audited(directory / manifest["archives"]["boot"]["filename"], "boot") as (tar, members):
        names = {m.name for m in members if m.isfile()}
        if not {"kernel.macho.adt", "identity-offsets.json"} <= names:
            raise ComplianceError("发布目录启动包缺少 kernel.macho.adt 或 identity-offsets.json")
        adt_member = next(m for m in members if m.isfile() and m.name == "kernel.macho.adt")
        adt_file = tar.extractfile(adt_member)
        if adt_file is None:
            raise ComplianceError("发布目录启动包无法读取 kernel.macho.adt")
        adt_bytes = adt_file.read()
        try:
            adt_ver_raw = pad_adt_identity.read_board_project_version(adt_bytes)
        except (ValueError, UnicodeDecodeError) as exc:
            raise ComplianceError(f"发布目录启动包 ADT 版本解析失败: {exc}") from exc
        if not adt_ver_raw:
            raise ComplianceError("发布目录启动包 ADT 缺少 /chosen/opd2404-project-version")
        try:
            adt_ver = prebuilt._version(adt_ver_raw)
        except ValueError as exc:
            raise ComplianceError(f"发布目录启动包 ADT 版本无效: {adt_ver_raw!r}") from exc
        if adt_ver != manifest["version"]:
            raise ComplianceError(
                f"发布目录启动包 ADT 版本 {adt_ver!r} 与发布版本 {manifest['version']!r} 不一致"
            )
    has_installer = "installer" in manifest
    if has_installer:
        _audit_image(directory / prebuilt.INSTALLER_NAME, expected_version=manifest["version"])
    return manifest


def _publish(directory, version, manifest):
    tag = "v" + version
    names = [prebuilt.SUMS_NAME, prebuilt.MANIFEST_NAME]
    if (Path(directory) / prebuilt.SIGNATURE_NAME).is_file():
        names.append(prebuilt.SIGNATURE_NAME)
    names.extend(entry["filename"] for entry in manifest["archives"].values())
    if "installer" in manifest:
        names.append(prebuilt.INSTALLER_NAME)
    assets = [str((directory / name).resolve()) for name in sorted(names)]
    gh = ["gh", "release"]
    is_prerelease = "-" in version.split("+", 1)[0]
    if subprocess.run([*gh, "view", tag], cwd=ROOT, stdout=subprocess.DEVNULL).returncode:
        cmd = [*gh, "create", tag, "--title", tag, "--generate-notes"]
        if is_prerelease:
            cmd.append("--prerelease")
        subprocess.run([*cmd, *assets], cwd=ROOT, check=True)
    else:
        subprocess.run([*gh, "upload", tag, *assets, "--clobber"], cwd=ROOT, check=True)


def _derive_ed25519_public_key_pem(private_key_pem) -> bytes:
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat, load_pem_private_key

    key = load_pem_private_key(prebuilt._load_pem_bytes(private_key_pem), password=None)
    if not isinstance(key, Ed25519PrivateKey):
        raise ComplianceError("签名私钥必须为 Ed25519 类型")
    return key.public_key().public_bytes(Encoding.PEM, PublicFormat.SubjectPublicKeyInfo)


def build_release(*, uefi, adt, identity_offsets, unixnu_toml, root_policies, kernel, startup_json,
                  userland_addon, cdhashes, stage0=None, build_stage0=False, cross_prefix="aarch64-linux-gnu-",
                  unixnu_root=None, boot_switch=None, companion=None, osk=None, wifi_service=None,
                  powerd=None, torch=None, rotated=None, host_tools=None, installer_img=None, version=None,
                  output=None, publish=False, audio_hal=None, video_service=None, gpu_bundle=None,
                  baa_compat=None,
                  signing_key=None, key_id="default", public_keys=None, require_signature=False):
    """返回已通过目录审计的 prebuilt-manifest；默认输出到 out/release/v<版本>。"""
    version = prebuilt._version(version)
    output = Path(output) if output else ROOT / "out/release" / ("v" + version)
    if bool(stage0) == bool(build_stage0):
        raise ValueError("请选择 --stage0 或 --build-stage0 之一")
    if installer_img:
        _audit_image(installer_img, expected_version=version)
    if output.exists() and any(output.iterdir()):
        verify_release(output)
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        if build_stage0:
            stage0 = work / "compiled/stage0.bin"
            subprocess.run(["make", "-C", ROOT / "boot/stage0", "CROSS=" + cross_prefix,
                            "CC=" + cross_prefix + "gcc", "OBJCOPY=" + cross_prefix + "objcopy",
                            "OBJDUMP=" + cross_prefix + "objdump", "TARGET_FLAGS=",
                            "OUT=" + str(stage0.parent)], check=True)
        stages = {kind: work / kind for kind in ("boot", "kernel", "userland")}
        _stage_boot(stages["boot"], stage0, uefi, adt, identity_offsets, unixnu_toml, root_policies,
                    version=version)
        _stage_kernel(stages["kernel"], kernel, startup_json, unixnu_root)
        userland_components = _stage_userland(
            stages["userland"], userland_addon, cdhashes, boot_switch, companion, osk, wifi_service,
            powerd=powerd, torch=torch, rotated=rotated, audio_hal=audio_hal,
            video_service=video_service, gpu_bundle=gpu_bundle, baa_compat=baa_compat)
        addon = stages["userland"] / "addon"
        has_audio = (addon / stage.audio.BUNDLE_REL).is_dir()
        has_video = (addon / stage.video.BUNDLE_REL).is_dir()
        if has_video:
            stage.video.require_iris_host(stages["kernel"] / Path(kernel).name)
        if host_tools:
            dest = stages["host_tools"] = work / "host_tools"
            for tool in Path(host_tools).iterdir():
                _audit_name(tool.name)
                if tool.name not in HOST_TOOLS:
                    raise ComplianceError(f"未知的主机工具 {tool.name}")
                _copy(tool, dest / tool.name)
                (dest / tool.name).chmod(0o755)
        # 普通归档默认只扫描文件名含 kernel 或 mach. 的条目。发布时也防止改名夹带。
        for kind, folder in stages.items():
            if kind != "kernel":
                prebuilt.audit_prebuilt_tree(folder, kind="kernel")
        verify_public_keys = public_keys
        verify_require_signature = require_signature
        if signing_key is not None and not verify_public_keys:
            verify_public_keys = {key_id: _derive_ed25519_public_key_pem(signing_key)}
            verify_require_signature = True
        verified_manifest = [None]

        def _verify_staged(staged_dir):
            verified_manifest[0] = verify_release(
                staged_dir,
                require_audio_hal=has_audio,
                require_video_service=has_video,
                public_keys=verify_public_keys,
                require_signature=verify_require_signature,
            )

        prebuilt.pack_release(stages, output, version=version, components=userland_components,
                              installer_img=installer_img,
                              signing_key_pem=signing_key, key_id=key_id,
                              verify_cb=_verify_staged)
    manifest = verified_manifest[0]
    if publish:
        _publish(output, version, manifest)
    return manifest


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-only", type=Path)
    parser.add_argument("--version")
    parser.add_argument("--cross-prefix", default="aarch64-linux-gnu-")
    parser.add_argument("--publish", action="store_true")
    parser.add_argument("--signing-key", type=Path, help="可选：Ed25519 私钥 PEM，用于签发 prebuilt-manifest.sig")
    parser.add_argument("--key-id", default="default", help="签发 prebuilt-manifest.sig 时写入的 key_id")
    parser.add_argument("--public-key", "--verify-public-key", action="append", type=Path, dest="public_keys",
                        help="可选：受信 Ed25519 公钥 PEM 路径（可重复指定）用于验签审计")
    parser.add_argument("--require-signature", action="store_true",
                        help="强制要求并校验 prebuilt-manifest.sig")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--stage0", type=Path)
    group.add_argument("--build-stage0", action="store_true")
    required = ("uefi", "adt", "identity-offsets", "unixnu-toml", "root-policies", "kernel",
                "startup-json", "userland-addon", "cdhashes")
    for name in (*required, "output", "unixnu-root", "boot-switch", "companion", "osk", "wifi-service",
                 "powerd", "torch", "rotated", "audio-hal", "video-service", "gpu-bundle", "baa-compat",
                 "host-tools", "installer-img"):
        parser.add_argument("--" + name, type=Path)
    options = vars(parser.parse_args(argv))
    directory = options.pop("verify_only")
    if directory:
        if options["publish"]:
            parser.error("--verify-only 与 --publish 互斥")
        manifest = verify_release(directory, public_keys=options["public_keys"],
                                  require_signature=options["require_signature"])
    else:
        for name in required:
            if not options[name.replace("-", "_")]:
                parser.error("缺少 --" + name)
        manifest = build_release(**options)
    _say(f"发布审计通过 v{manifest['version']}，共 {len(manifest['archives'])} 个归档")


if __name__ == "__main__":
    main()
