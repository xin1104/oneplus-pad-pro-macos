# SPDX-License-Identifier: BSD-2-Clause-Patent
"""为 OPD2404 生成带 newc 覆盖层的 Android v2 / v4 临时启动镜像。"""

from __future__ import annotations

import argparse
import gzip
import hashlib
from pathlib import Path, PurePosixPath
import stat
import struct
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
if not __package__:
    sys.path.insert(0, str(ROOT))
from installer import _toml as tomllib

PAGE = 4096
HEADER = 1580
HEADER_V4 = 1584
HEADER_V2 = 1660
V2_KERNEL_ADDR = 0x00008000
V2_RAMDISK_ADDR = 0x05000000
V2_SECOND_ADDR = 0x00F00000
V2_TAGS_ADDR = 0x00000100
V2_DTB_ADDR = 0x04000000
# 匹配 ColorOS 16 / Android 16 (2026-08)，防止 ABL 因 os_version 为 0 拒绝引导。
V2_OS_VERSION = (16 << 25) | ((2026 - 2000) << 4) | 8
SUMS = "PREBUILT-SHA256SUMS"
UPSTREAM_LOCK = "pins/upstream-sources.lock.toml"
# 只收录运行时依赖，避免把主机工具、工作记录和设备配置带进镜像。
RUNTIME = {
    "installer": ("__init__", "_toml", "_zstd", "apple_inputs", "assemble", "baseline", "boot_guard", "boot_slot",
                  "device_firmware", "esp_publish", "executor", "f2fs_shrink", "host", "layout", "macos_online_update",
                  "macos_seed", "maintenance",
                  "nvram_store", "prebuilt", "root_policy", "state",
                  "tablet_server", "tablet_setup", "usb_transport", "wizard_controller"),
    "scripts": ("pad_adt_identity", "pad_device_identity", "pad_install", "prelink_pad_kernel",
                "stage_pad_dualmode", "build_pad_baa_compat", "build_pad_boot_switch", "build_pad_companion",
                "build_pad_osk", "build_pad_wifi_service", "build_pad_powerd", "build_pad_torch",
                "build_pad_rotated", "build_pad_audio_hal", "build_pad_video_service"),
    "toolchain": ("macho_signature",),
    "tools": ("boot_hook", "apple_aea", "build_installer_img"),
}
HANDOFF_KEYS = {"pad.f2fs_shrunk", "pad.wifi_sha256", "pad.android_api", "pad.os_version", "pad.source_model",
                "pad.project_id", "pad.firmware_sha256", "pad.template_sha256", "pad.serial",
                "pad.battery_percent", "pad.charging"}
PRIVATE_PARTS = {".git", "__pycache__", "evidence", "private", "device.local.json", "device.json", "local.toml"}


def _private(path):
    return any(part.lower() in PRIVATE_PARTS for part in path.parts)


def _check_member_dest(dest):
    path = PurePosixPath(dest)
    if (not dest or str(path) != dest or path.is_absolute() or ".." in path.parts or not path.name
            or "\\" in dest or ":" in dest or "\0" in dest or dest == "TRAILER!!!" or _private(path)):
        raise ValueError(f"覆盖层目标路径无效 {dest!r}")
    return path


def _add_binary(files, spec):
    # Windows 盘符中的冒号属于主机路径。归档只记录目标路径。
    spec = str(spec)
    split = spec.find(":", len(Path(spec).drive))
    source = Path(spec if split < 0 else spec[:split])
    dest = "bin/" + source.name if split < 0 else spec[split + 1:].removeprefix("/")
    path = _check_member_dest(dest)
    if (not source.is_file() or source.is_symlink() or _private(source.resolve())
            or not source.stat().st_size):
        raise ValueError("附加程序需要非空普通文件且禁止私有路径")
    if (dest in files or dest == "opt/caihong/" + SUMS or any(str(p) in files for p in path.parents)
            or dest.startswith("opt/caihong/" + SUMS + "/")
            or any(name.startswith(dest + "/") for name in files)):
        raise ValueError(f"附加程序路径冲突 {dest}")
    files[dest] = (0o755, source.read_bytes())


def _align(n, unit=PAGE):
    return n + (-n % unit)


def _gzip_deterministic(data):
    compressed = gzip.compress(data, compresslevel=9, mtime=0)
    return compressed[:9] + b"\xff" + compressed[10:]


def _v2_id(kernel_payload, ramdisk, dtb_bytes):
    digest = hashlib.sha1()
    for part in (kernel_payload, ramdisk, b"", b"", dtb_bytes):
        digest.update(part)
        digest.update(struct.pack("<I", len(part)))
    return digest.digest()


def _read_v2_cmdline(header):
    part1 = bytes(header[64:576]).split(b"\0", 1)[0]
    part2 = bytes(header[608:1632]).split(b"\0", 1)[0]
    return (part1 + part2).decode("ascii")


def _write_v2_cmdline(header, text):
    if any(ch in text for ch in "\0\r\n"):
        raise ValueError("启动参数无效")
    try:
        raw = text.encode("ascii")
    except UnicodeEncodeError as exc:
        raise ValueError("v2 启动参数仅支持 ASCII 字符") from exc
    if len(raw) >= 1535:
        raise ValueError("启动参数过长")
    if len(raw) <= 511:
        header[64:576] = raw.ljust(512, b"\0")
        header[608:1632] = bytes(1024)
    else:
        # Android boot header v2 的 cmdline[512] 和 extra_cmdline[1024] 均须以 NUL 结尾，
        # 且优先在空格边界切分，避免 ABL 截断或插空格时拆坏跨界的 key=value 参数。
        if raw[511:512] == b" ":
            cut = 511
        else:
            split = raw.rfind(b" ", 0, 511)
            cut = split + 1 if split >= 0 else 511
        part1, part2 = raw[:cut], raw[cut:]
        if len(part2) > 1023:
            raise ValueError("启动参数过长")
        header[64:576] = part1.ljust(512, b"\0")
        header[608:1632] = part2.ljust(1024, b"\0")


def _validate_fdt_dtb(dtb_bytes: bytes, total_len: int | None = None) -> None:
    actual_len = len(dtb_bytes) if total_len is None else total_len
    if len(dtb_bytes) < 40 or actual_len < 40:
        raise ValueError("DTB 文件无效或过短")
    (magic, totalsize, off_struct, off_strings, off_rsvmap,
     _version, _last_comp, _boot_cpu, size_strings, size_struct) = struct.unpack_from(">10I", dtb_bytes, 0)
    if (magic != 0xD00DFEED or totalsize < 40 or totalsize > actual_len
            or off_rsvmap < 40 or off_rsvmap > totalsize
            or off_struct < 40 or off_struct > totalsize or off_struct + size_struct > totalsize
            or off_strings < 40 or off_strings > totalsize or off_strings + size_strings > totalsize):
        raise ValueError("DTB FDT 头无效或已截断")


def _newc(files):
    entries = {}
    for raw_name, (mode, data) in files.items():
        path = PurePosixPath(str(raw_name))
        name = str(path)
        if not name or name == "." or path.is_absolute() or ".." in path.parts or name == "TRAILER!!!":
            raise ValueError(f"归档路径无效 {raw_name!r}")
        if name in entries:
            raise ValueError(f"归档路径冲突 {name}")
        for parent in path.parents:
            parent_name = str(parent)
            if parent_name == ".":
                continue
            existing = entries.get(parent_name)
            if existing is not None and not stat.S_ISDIR(existing[0]):
                raise ValueError(f"归档文件与目录路径冲突 {parent_name}")
            entries[parent_name] = (stat.S_IFDIR | 0o755, b"")
        entries[name] = (stat.S_IFREG | mode, data)
    out = bytearray()
    for ino, (name, (mode, data)) in enumerate([*sorted(entries.items()), ("TRAILER!!!", (0, b""))], 1):
        raw = name.encode() + b"\0"
        numbers = (ino, mode, 0, 0, 2 if stat.S_ISDIR(mode) else 1, 0, len(data),
                   0, 0, 0, 0, len(raw), 0)
        out.extend(b"070701" + b"".join(b"%08x" % n for n in numbers) + raw)
        out.extend(bytes(-len(out) % 4))
        out.extend(data)
        out.extend(bytes(-len(out) % 4))
    return bytes(out) + bytes(-len(out) % 512)


def build_overlay(root=ROOT, *, sums=None, extra_bin=(), version=None):
    root = Path(root).resolve()

    def read(name, base=root):
        path = base / name
        if path.is_symlink() or not path.resolve().is_relative_to(base):
            raise ValueError(f"覆盖层禁止外部链接 {name}")
        return path.read_bytes()

    init = read("boot/installer/init")
    dhcp = read("boot/installer/udhcpc.script")
    for script in (init, dhcp):
        if not script.startswith(b"#!/bin/sh\n") or b"\r" in script:
            raise ValueError("安装器脚本必须使用 /bin/sh 和 LF 换行")
    board = read("board.toml")
    spec = tomllib.loads(board.decode())["bootimg"]["image"]
    if (spec["header_version"], spec["pagesize"]) != (4, PAGE):
        raise ValueError("板级启动镜像配置不匹配")
    if version is None:
        version_bytes = read("VERSION")
    else:
        clean_ver = str(version).strip().removeprefix("v")
        if not clean_ver or any(c in clean_ver for c in "\0\r\n "):
            raise ValueError(f"安装器版本号无效 {version!r}")
        version_bytes = (clean_ver + "\n").encode("utf-8")
    # 精简的外部运行时树可能只带模块和板级配置，仍须嵌入构建器随附的源码锁。
    pin_root = root if (root / "pins").exists() else ROOT
    files = {"init": (0o755, init),
             "etc/udhcpc.script": (0o755, dhcp),
             "usr/share/udhcpc/default.script": (0o755, dhcp),
             "etc/installer-board": (0o644, BOARD_ENV),
             "opt/caihong/board.toml": (0o644, board),
             "opt/caihong/" + UPSTREAM_LOCK: (0o644, read(UPSTREAM_LOCK, pin_root)),
             "opt/caihong/VERSION": (0o644, version_bytes)}
    for folder, modules in RUNTIME.items():
        for module in modules:
            name = f"{folder}/{module}.py"
            files["opt/caihong/" + name] = (0o644, read(name))
    for spec in extra_bin:
        _add_binary(files, spec)
    if sums is not None:
        checksums = Path(sums).read_bytes()
    elif (root / SUMS).is_file():
        checksums = read(SUMS)
    else:
        # 发布清单包含最终镜像，打包前只能为内置文件生成独立摘要。
        checksums = "".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n"
                            for name, (_, data) in sorted(files.items())).encode()
    files["opt/caihong/" + SUMS] = (0o644, checksums)
    return _newc(files)


def _members(data, *, extract=None, links=False):
    """依次读取 Linux initramfs 中串接的原始或 gzip 压缩归档。"""
    pos = 0
    while pos < len(data):
        if data[pos] == 0:
            pos += 1
            continue
        if data[pos:pos+2] == b"\x1f\x8b":
            decoder = zlib.decompressobj(31)
            raw = decoder.decompress(data[pos:])
            if not decoder.eof or not raw:
                raise ValueError("压缩根文件系统不完整")
            yield from _members(raw, extract=extract, links=links)
            pos = len(data) - len(decoder.unused_data)
            continue
        start = pos
        while True:
            header = data[pos:pos+110]
            if len(header) != 110 or header[:6] not in (b"070701", b"070702"):
                raise ValueError("无效的 newc 文件头")
            fields = [int(header[i:i+8], 16) for i in range(6, 110, 8)]
            mode, size, length = fields[1], fields[6], fields[11]
            pos += 110
            end = pos + length
            if not length or end > len(data) or data[end-1] or b"\0" in data[pos:end-1]:
                raise ValueError("无效的 newc 路径")
            name = PurePosixPath(data[pos:end-1].decode("utf-8", "surrogateescape"))
            pos = start + _align(end - start, 4)
            if pos + size > len(data):
                raise ValueError("newc 文件截断")
            if name.is_absolute() or ".." in name.parts or _private(name):
                raise ValueError(f"根文件系统含私有路径 {name}")
            selected = str(name) in extract if isinstance(extract, set) else str(name) == extract
            payload = data[pos:pos + size] if selected or (links and stat.S_ISLNK(mode)) else size
            pos = start + _align(pos + size - start, 4)
            if str(name) == "TRAILER!!!":
                break
            yield str(name), (mode, payload)


# Check the actual files used by init, not just the overlay manifest.
UI_CAPABILITIES = (b"recover-gpt", b"install_unverified", b"recovery_hold", b"act_reboot_android",
                   b"rollback_pending", b"selected_ssid")
COMMON_TOOLS = ("bin/busybox", "usr/bin/python3.12", "bin/mcopy", "bin/mmd", "bin/mdir",
                "bin/losetup", "bin/blkdiscard", "bin/pad-installer-ui", "bin/reboot-bootloader",
                "bin/boot-switch", "bin/sgdisk", "bin/blkid", "bin/fsck.fat")
INSTALL_TOOLS = ("bin/pad-f2fs-online-shrink", "bin/mkapfs", "bin/apfsck", "bin/mke2fs",
                 "bin/fsck.f2fs", "bin/resize.f2fs", "bin/dmsetup", "bin/mkfs.fat",
                 "bin/zstd", "bin/lzfse", "bin/iw", "bin/wpa_supplicant", "bin/e2fsck", "bin/wipefs")


BOARD_ENV = b"DISK=/dev/sda\nSESSION_SECONDS=1800\n"
SHELL_COMMANDS = ("sh mount umount mkdir ln cat sed sleep sync stty watchdog blockdev dd gzip gunzip "
                  "sha256sum cp mv rm reboot poweroff insmod ip chown chmod env grep kill ps dmesg "
                  "touch mktemp find sort head tail tr wc cut readlink ls df free date awk stat python3").split()
INSTALL_COMMANDS = "mkfs.ext4 fsck.ext4 mdel mdeltree udhcpc".split()


def _resolve_command(files, links, path):
    parts = path.split("/")
    resolved = []
    followed = 0
    while parts:
        item = parts.pop(0)
        if item in ("", "."):
            continue
        if item == "..":
            if not resolved:
                raise ValueError(f"命令链接越出根目录 /{path}")
            resolved.pop()
            continue
        resolved.append(item)
        name = "/".join(resolved)
        mode, size = files.get(name, (0, 0))
        if stat.S_ISLNK(mode):
            followed += 1
            target = links[name].decode()
            if followed > 40 or not target or "\0" in target or target.endswith("/"):
                raise ValueError(f"无效或循环命令链接 /{name}")
            resolved.pop()
            if target.startswith("/"):
                resolved.clear()
            parts[:0] = target.split("/")
        elif parts and not (stat.S_ISDIR(mode) and mode & 0o111):
            return None
        elif not parts and stat.S_ISREG(mode) and size and mode & 0o111:
            return name
    return None


def _command_target(files, links, path):
    target = _resolve_command(files, links, path)
    aliases = {"python3": "usr/bin/python3.12", "mdel": "bin/mcopy", "mdeltree": "bin/mcopy",
               "mkfs.ext4": "bin/mke2fs", "fsck.ext4": "bin/e2fsck"}
    if target and target != path and target != aliases.get(path.rsplit("/", 1)[-1], "bin/busybox"):
        raise ValueError(f"安装命令 /{path} 指向不兼容的程序 /{target}")
    return target


def _check_commands(files, links, action):
    commands = SHELL_COMMANDS + ([] if action == "restore" else INSTALL_COMMANDS)
    for command in commands:
        for folder in (("bin",) if command == "sh" else ("sbin", "bin", "usr/sbin", "usr/bin")):
            path = folder + "/" + command
            if _command_target(files, links, path):
                break
        else:
            raise ValueError(f"安装镜像中无法执行命令 {command}")


def _inspect_members(data, *, action=None, expected_version=None):
    modules = {f"opt/caihong/{folder}/{name}.py" for folder, names in RUNTIME.items() for name in names}
    scripts = {"init": "init", "etc/udhcpc.script": "udhcpc.script",
               "usr/share/udhcpc/default.script": "udhcpc.script"}
    files, contents, links = {}, {}, {}
    configs = {"opt/caihong/board.toml": (ROOT / "board.toml").read_bytes(),
               "opt/caihong/" + UPSTREAM_LOCK: (ROOT / UPSTREAM_LOCK).read_bytes(),
               "etc/installer-board": BOARD_ENV}
    ui = "bin/pad-installer-ui"
    for name, (mode, value) in _members(data, extract=modules | scripts.keys() | configs.keys() | {ui, "opt/caihong/VERSION"}, links=True):
        if stat.S_ISLNK(mode):
            links[name] = value
        if name in configs or name == "opt/caihong/VERSION":
            contents[name] = value
            value = len(value)
        if name == ui:
            contents[ui] = all(token in value for token in UI_CAPABILITIES)
            value = len(value)
        if name in scripts:
            contents[name] = value
            value = len(value)
        if name in modules:
            try:
                code = compile(value, name, "exec", dont_inherit=True)
                module = PurePosixPath(name).stem
                if module != "__init__" and not code.co_names:
                    raise ValueError("运行时模块没有定义")
                if module == "build_pad_wifi_service" and not {"BINARY", "IDENT", "RESOURCES"} <= set(code.co_names):
                    raise ValueError("无线服务缺少组件定义")
            except (SyntaxError, ValueError) as exc:
                raise ValueError(f"安装器模块无法解析 /{name}") from exc
            contents[name] = value
            value = len(value)
        files[name] = mode, value
    if expected_version is not None and contents.get("opt/caihong/VERSION", b"").decode().strip() != expected_version:
        raise ValueError("安装镜像内置版本与发布版本不一致")
    board = tomllib.loads(contents.get("opt/caihong/board.toml", b"").decode()).get("board", {})
    if not isinstance(board, dict) or (board.get("name"), board.get("soc")) != ("opd2404", "SM8650"):
        raise ValueError("安装镜像板型与 OPD2404 不一致")
    if ui in contents and not contents[ui]:
        raise ValueError("平板安装界面缺少新装断电恢复、备份保护或原厂重启入口，请重建静态程序")
    # The public version alone does not identify the installer/driver ABI.
    # Check the effective bytes after all concatenated overlays were applied.
    for name in sorted(modules | scripts.keys()):
        if name in scripts:
            path = ROOT / "boot/installer" / scripts[name]
            if ROOT == Path("/opt/caihong"):
                path = Path("/") / name
        else:
            path = ROOT / name.removeprefix("opt/caihong/")
        mode = files.get(name, (0, 0))[0]
        if (not stat.S_ISREG(mode) or (name in scripts and not mode & 0o111) or
                contents.get(name, b"").replace(b"\r\n", b"\n") != path.read_bytes().replace(b"\r\n", b"\n")):
            raise ValueError(f"安装器覆盖层缺少或不匹配当前运行时模块 /{name}，请重建镜像")
    for name, expected in configs.items():
        if (not stat.S_ISREG(files.get(name, (0, 0))[0]) or
                contents.get(name, b"").replace(b"\r\n", b"\n") != expected.replace(b"\r\n", b"\n")):
            raise ValueError(f"安装镜像板级配置不一致 /{name}")
    if action is not None:
        _check_commands(files, links, action)
    return files


def inspect_installer_img(path, *, action=None, expected_version=None):
    path = Path(path)
    total_size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(PAGE)
        if len(header) != PAGE or header[:8] != b"ANDROID!":
            raise ValueError("Android 启动镜像头无效")
        version, = struct.unpack_from("<I", header, 40)
        if version == 4:
            kernel, ramdisk, _, length = struct.unpack_from("<4I", header, 8)
            if length not in (HEADER, HEADER_V4) or not kernel or not ramdisk:
                raise ValueError("需要带内核和根文件系统的 v4 镜像")
            signature, = struct.unpack_from("<I", header, HEADER)
            offset = PAGE + _align(kernel)
            if total_size != offset + _align(ramdisk) + _align(signature):
                raise ValueError("镜像长度或页对齐错误")
            stream.seek(offset)
            files = _inspect_members(stream.read(ramdisk), action=action, expected_version=expected_version)
            result = dict(header_version=version, header_size=length, page_size=PAGE,
                          kernel_size=kernel, ramdisk_size=ramdisk, files=sorted(files))
        elif version == 2:
            kernel, _, ramdisk, _, second, _, _, page_size = struct.unpack_from("<8I", header, 8)
            recovery_dtbo_size, = struct.unpack_from("<I", header, 1632)
            header_size, dtb_size = struct.unpack_from("<II", header, 1644)
            if (page_size != PAGE or header_size != HEADER_V2 or not kernel or not ramdisk
                    or second or recovery_dtbo_size or not dtb_size):
                raise ValueError("需要带内核、根文件系统和 DTB 的 v2 镜像")
            ramdisk_offset = PAGE + _align(kernel)
            dtb_offset = ramdisk_offset + _align(ramdisk)
            if total_size != dtb_offset + _align(dtb_size):
                raise ValueError("v2 镜像长度或页对齐错误")
            stream.seek(dtb_offset)
            _validate_fdt_dtb(stream.read(40), dtb_size)
            stream.seek(ramdisk_offset)
            files = _inspect_members(stream.read(ramdisk), action=action, expected_version=expected_version)
            result = dict(header_version=2, header_size=header_size, page_size=PAGE,
                          kernel_size=kernel, ramdisk_size=ramdisk, dtb_size=dtb_size,
                          files=sorted(files))
        else:
            raise ValueError("仅支持 Android v2 或 v4 启动镜像")
    for name in ("init", "opt/caihong/board.toml"):
        mode, size = files.get(name, (0, 0))
        if not stat.S_ISREG(mode) or not size or (name == "init" and not mode & 0o111):
            raise ValueError(f"缺少有效的 /{name}")
    ver_mode, ver_size = files.get("opt/caihong/VERSION", (0, 0))
    if not stat.S_ISREG(ver_mode) or not ver_size:
        raise ValueError("安装器覆盖层缺少有效的 /opt/caihong/VERSION")
    for folder, modules in RUNTIME.items():
        for module in modules:
            rel = f"opt/caihong/{folder}/{module}.py"
            mode, size = files.get(rel, (0, 0))
            if not stat.S_ISREG(mode) or not size:
                raise ValueError(f"安装器覆盖层缺少运行时模块 /{rel}")
    if action is not None:
        cmdline = _read_v2_cmdline(header) if version == 2 else header[44:1580].split(b"\0", 1)[0].decode()
        if any(arg.partition("=")[0] in HANDOFF_KEYS for arg in cmdline.split()):
            raise ValueError("基础镜像不得预置本次设备检查参数")
        required = COMMON_TOOLS + (() if action == "restore" else INSTALL_TOOLS)
        for name in required:
            mode, size = files.get(name, (0, 0))
            if not stat.S_ISREG(mode) or not (size and mode & 0o111):
                raise ValueError(f"安装镜像缺少有效的可执行工具 /{name}")
    return result


def extract_ramdisk_file(image_path: Path, target_name: str) -> bytes:
    info = inspect_installer_img(image_path)
    target_name = target_name.lstrip("/")
    with Path(image_path).open("rb") as stream:
        stream.seek(PAGE + _align(info["kernel_size"]))
        data = stream.read(info["ramdisk_size"])
    result = None
    for name, (mode, payload) in _members(data, extract=target_name):
        if name == target_name:
            result = payload if stat.S_ISREG(mode) else None
    if result is None:
        raise ValueError(f"镜像缺少文件 /{target_name}")
    return result


def _pack_extra_files(extra_files):
    normalized = {}
    for dest, item in extra_files.items():
        clean = str(dest).removeprefix("/")
        path = _check_member_dest(clean)
        if not isinstance(item, tuple) or len(item) != 2:
            raise ValueError(f"附加文件项格式无效 {dest!r}")
        mode, data = item
        if not isinstance(data, (bytes, bytearray)) or not data:
            raise ValueError(f"附加文件内容无效 {dest!r}")
        if (clean in normalized or any(str(p) in normalized for p in path.parents)
                or any(name.startswith(clean + "/") for name in normalized)):
            raise ValueError(f"附加文件路径冲突 {clean}")
        normalized[clean] = (int(mode) & 0o777, bytes(data))
    if not normalized:
        return b""
    return _gzip_deterministic(_newc(normalized))


def clone_with_extra_cmdline(image_path: Path, output_path: Path, extra_cmdline: str = "", *,
                             extra_files=None) -> Path:
    info = inspect_installer_img(image_path)
    if not isinstance(extra_cmdline, str) or any(c in extra_cmdline for c in "\0\r\n"):
        raise ValueError("附加启动参数无效")
    extra_text = extra_cmdline.strip()
    extra_slice = _pack_extra_files(extra_files) if extra_files else b""
    if not extra_text and not extra_slice:
        raise ValueError("附加启动参数和附加文件不能同时为空")
    source, output = Path(image_path), Path(output_path)
    if output.exists() and output.samefile(source):
        raise ValueError("临时镜像不得覆盖原镜像")
    raw = source.read_bytes()
    header = bytearray(raw[:PAGE])
    version = info["header_version"]
    kernel_size = info["kernel_size"]
    ramdisk_size = info["ramdisk_size"]
    kernel_payload = raw[PAGE:PAGE + kernel_size]
    ramdisk_offset = PAGE + _align(kernel_size)
    ramdisk = raw[ramdisk_offset:ramdisk_offset + ramdisk_size]
    if extra_slice:
        ramdisk = ramdisk + bytes(-len(ramdisk) % 4) + extra_slice
    existing = (bytes(header[44:1580]).split(b"\0", 1)[0].decode()
                if version == 4 else _read_v2_cmdline(header))
    if version == 2 and any(arg.startswith("pad.source_model=") for arg in extra_text.split()):
        from installer import device_firmware
        start = ramdisk_offset + _align(ramdisk_size)
        tree = raw[start:start + info["dtb_size"]]
        nodes = dict(device_firmware._iter_fdt_nodes(tree))
        root = nodes.get("/", {})
        if root.get("model") and root.get("compatible"):
            template = device_firmware.dt_identity(root["model"], root["compatible"])
            extra_text += " pad.template_sha256=" + template
    keys = [arg.partition("=")[0] for arg in (existing + " " + extra_text).split()]
    if any(keys.count(key) > 1 for key in HANDOFF_KEYS):
        raise ValueError("启动参数包含重复的预缩容凭证或设备信息")
    if version == 4:
        cmdline = (existing + " " + extra_text).strip().encode() if extra_text else existing.encode()
        if len(cmdline) >= 1536:
            raise ValueError("启动参数过长")
        header[44:44 + 1536] = cmdline.ljust(1536, b"\0")
        struct.pack_into("<I", header, 12, len(ramdisk))
        sig_size, = struct.unpack_from("<I", header, HEADER)
        sig_offset = ramdisk_offset + _align(ramdisk_size)
        signature = raw[sig_offset:sig_offset + sig_size] if sig_size else b""
        sections = (header, kernel_payload, ramdisk, *([signature] if sig_size else []))
    else:
        cmdline = (existing + " " + extra_text).strip() if extra_text else existing
        _write_v2_cmdline(header, cmdline)
        struct.pack_into("<I", header, 16, len(ramdisk))
        dtb_size = info["dtb_size"]
        dtb_offset = ramdisk_offset + _align(ramdisk_size)
        dtb_bytes = raw[dtb_offset:dtb_offset + dtb_size]
        header[576:596] = _v2_id(kernel_payload, ramdisk, dtb_bytes)
        sections = (header, kernel_payload, ramdisk, dtb_bytes)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as stream:
        for part in sections:
            stream.write(part)
            stream.write(bytes(-len(part) % PAGE))
    inspect_installer_img(output)
    return output


def installer_cmdline(text: str) -> str:
    """保留串口和其他内核参数，统一平板控制台的接管和熄屏设置。"""
    if any(c in text for c in "\0\r\n"):
        raise ValueError("安装器启动参数无效")
    args = text.split()
    end = args.index("--") if "--" in args else len(args)
    keep = [arg for arg in args[:end] if not (
        arg.startswith("consoleblank=") or arg in ("fbcon=defer", "fbcon=nodefer", "console=null") or
        (arg.startswith("console=tty") and arg[11:].partition(",")[0].isdigit()))]
    return " ".join([*keep, "console=tty0", "fbcon=nodefer", "consoleblank=0", *args[end:]])


def build_installer_img(kernel, output, *, dtb=None, base_ramdisk=None, root=ROOT,
                        gzip_overlay=False, sums=None, cmdline=None, extra_bin=(),
                        header_version=4, version=None):
    if header_version not in (2, 4):
        raise ValueError("仅支持生成 Android v2 或 v4 镜像")
    image = Path(kernel).read_bytes()
    if cmdline is None:
        cmdline = installer_cmdline("")
    if not image or b"\0" in cmdline.encode() or len(cmdline.encode()) >= 1536:
        raise ValueError("内核为空或启动参数无效")
    ramdisk = Path(base_ramdisk).read_bytes() if base_ramdisk else b""
    if ramdisk:
        dict(_members(ramdisk))
    overlay = build_overlay(root, sums=sums, extra_bin=extra_bin, version=version)
    if gzip_overlay:
        overlay = _gzip_deterministic(overlay)
    ramdisk += bytes(-len(ramdisk) % 4) + overlay
    header = bytearray(PAGE)
    if header_version == 4:
        if dtb:
            image += Path(dtb).read_bytes()
        struct.pack_into("<8s4I16xI1536sI", header, 0, b"ANDROID!", len(image), len(ramdisk),
                         0, HEADER_V4, 4, cmdline.encode(), 0)
        sections = (header, image, ramdisk)
    else:
        if not dtb:
            raise ValueError("Android v2 镜像必须提供独立的 DTB 文件")
        dtb_bytes = Path(dtb).read_bytes()
        _validate_fdt_dtb(dtb_bytes)
        kernel_payload = image if image[:2] == b"\x1f\x8b" else _gzip_deterministic(image)
        struct.pack_into("<8s10I", header, 0, b"ANDROID!", len(kernel_payload), V2_KERNEL_ADDR,
                         len(ramdisk), V2_RAMDISK_ADDR, 0, V2_SECOND_ADDR, V2_TAGS_ADDR,
                         PAGE, 2, V2_OS_VERSION)
        _write_v2_cmdline(header, cmdline)
        header[576:596] = _v2_id(kernel_payload, ramdisk, dtb_bytes)
        struct.pack_into("<IIQ", header, 1644, HEADER_V2, len(dtb_bytes), V2_DTB_ADDR)
        sections = (header, kernel_payload, ramdisk, dtb_bytes)
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as stream:
        for part in sections:
            stream.write(part)
            stream.write(bytes(-len(part) % PAGE))
    return inspect_installer_img(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--dtb", type=Path)
    parser.add_argument("--base-ramdisk", type=Path)
    parser.add_argument("--output", "-o", type=Path, default=Path("installer.img"))
    parser.add_argument("--gzip", action="store_true", dest="gzip_overlay")
    parser.add_argument("--sums", type=Path)
    parser.add_argument("--extra-bin", action="append", default=[], metavar="HOST_PATH[:DEST_PATH]",
                        help="额外打包的可执行文件，可重复指定，默认放入 /bin")
    parser.add_argument("--cmdline", default="")
    parser.add_argument("--header-version", type=int, choices=(2, 4), default=4,
                        help="Android 启动镜像头版本（默认 4，真机主线安装器请使用 2）")
    args = parser.parse_args()
    args.cmdline = installer_cmdline(args.cmdline)
    build_installer_img(**vars(args))
    print(f"已生成 {args.output}")


if __name__ == "__main__":
    main()
