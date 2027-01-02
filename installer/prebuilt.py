# SPDX-License-Identifier: BSD-2-Clause-Patent
"""可复现的板级预构建包、发布清单与本地合规检查。"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, suppress
import base64
import errno as _errno
import hashlib
import http.client
import json
import os
import plistlib
from pathlib import Path, PurePosixPath, PureWindowsPath
import re
import shutil
import ssl
import stat
import struct
import subprocess
import tarfile
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from xml.parsers.expat import ExpatError

from . import _toml as tomllib
from . import root_policy
from .state import atomic_write, file_sha256, stream_sha256

MANIFEST_FORMAT = 1
MANIFEST_NAME = "prebuilt-manifest.json"
SIGNATURE_NAME = "prebuilt-manifest.sig"
SUMS_NAME = "PREBUILT-SHA256SUMS"
INSTALLER_NAME = "installer.img"
DEFAULT_RELEASE_BASE = "https://github.com/xin1104/oneplus-pad-pro-macos/releases/download"
ARCHIVE_NAMES = {
    "boot": "caihong-prebuilt-boot.tar.zst",
    "kernel": "caihong-prebuilt-kernel.tar.zst",
    "userland": "caihong-prebuilt-userland.tar.zst",
    "host_tools": "caihong-prebuilt-host-tools.tar.zst",
}

FORBIDDEN_SUBSTRINGS = (
    "kernelcollection", "boot.fat", "boot.img", "unixnu-root", "unixnu-data",
    "esp.fat", "apple.trustcache", "graphics.trustcache", "macosx", "iphoneos",
    "kernel_debug_kit", "command_line_tools", "cltools", "libclang_rt.cc_kext",
    "corefp", "fairplay", "device.json", "device.local.json", "local.toml",
    "evidence/", "amss.bin", "regdb.bin", "board-2.bin", "wcn7850/", "adreno750/",
    "novatek/", "identity.bin",
)
FORBIDDEN_SUFFIXES = (".dmg", ".ipsw", ".xip", ".pkg", ".aea", ".fcs.pem", ".mbn", ".mdt")
FORBIDDEN_KERNEL_MARKERS = (
    b"libclang_rt.cc_kext", b"LLVM_PROFILE_FILE", b"___llvm_profile_register_function",
    b"lprofGetHostName", b"com.apple.kec.corecrypto",
)


class ComplianceError(ValueError):
    """发布材料包含受限输入或不安全路径。"""


def audit_member_name(rel_posix_path):
    name = str(rel_posix_path)
    path = PurePosixPath(name)
    if (not path.parts or path.is_absolute() or PureWindowsPath(name).drive
            or path.as_posix() != name or re.search(r'[\\:\x00-\x1f<>|"?*]', name)
            or any(p.endswith((" ", ".")) or re.fullmatch(
                r"(?i)(con|prn|aux|nul|com[1-9]|lpt[1-9])(\..*)?", p) for p in path.parts)):
        raise ComplianceError(f"不安全的成员名 {name!r}")
    lower = name.casefold()
    if (any(s in lower + "/" for s in FORBIDDEN_SUBSTRINGS)
            or any(p.endswith(FORBIDDEN_SUFFIXES) for p in lower.split("/"))):
        raise ComplianceError(f"禁止发布 {name}")


# The pinned 10eccf9 OS profile contains the name of a required prelink root.
# Only this exact text object is metadata. All executable inputs remain subject
# to the full marker scan, even when renamed or embedded in an archive.
PRELINK_PROFILE = "prelink/profiles/os/macos-27.3-26C5035r/profile.toml"
PROFILE_SHA256 = "6b1c6b053d768fb5a7d992f713fe115195f7d6cc4eb6bb922802fe423bfbbe80"


def _scan(stream, name, kind):
    if kind != "kernel" and not any(s in name.casefold() for s in ("mach.", "kernel")):
        return
    if kind == "kernel" and name == PRELINK_PROFILE:
        raw = stream.read(65537)
        if len(raw) > 65536:
            raise ComplianceError("预链接配置过大")
        try:
            roots = tomllib.loads(raw.decode("utf-8"))["kernel"]["prelink"]["roots"]
        except (ValueError, KeyError, TypeError) as exc:
            raise ComplianceError("预链接配置无效") from exc
        if not isinstance(roots, list) or not all(isinstance(root, str) for root in roots):
            raise ComplianceError("预链接根列表无效")
        if "com.apple.kec.corecrypto" in roots:
            if hashlib.sha256(raw).hexdigest() != PROFILE_SHA256:
                raise ComplianceError("预链接配置与已核对的 UniXNU 配置不一致")
            return
        if any(marker in raw for marker in FORBIDDEN_KERNEL_MARKERS):
            raise ComplianceError("预链接配置包含受限标记")
        return
    tail = b""
    overlap = max(map(len, FORBIDDEN_KERNEL_MARKERS)) - 1
    while block := stream.read(1 << 20):
        data = tail + block
        for marker in FORBIDDEN_KERNEL_MARKERS:
            if marker in data:
                raise ComplianceError(f"{name} 含受限内核标记 {marker.decode()}")
        tail = data[-overlap:]


def _link(name, target):
    # 归档内的链接只允许指向同目录或子目录，禁止跨平台路径别名。
    audit_member_name(target)
    audit_member_name((PurePosixPath(name).parent / target).as_posix())


def _tree(directory):
    root = Path(directory)
    if root.is_symlink() or not root.is_dir():
        raise ComplianceError(f"暂存目录无效 {root}")
    for folder, dirs, files in os.walk(root, onerror=_raise_walk_error):
        for entry in dirs + files:
            path = Path(folder) / entry
            if getattr(path, "is_junction", lambda: False)():
                raise ComplianceError(f"禁止目录联接 {path}")
            yield path.relative_to(root).as_posix(), path


def _raise_walk_error(error):
    raise error


def _check_items(items, kind):
    if isinstance(items, (str, os.PathLike)):
        items = _tree(items)
    elif isinstance(items, Mapping):
        items = items.items()
    rows = []
    for item in items:
        if isinstance(item, (str, os.PathLike)):
            name, source = Path(item).name, item
        else:
            name, source = item
        if isinstance(name, Path) and isinstance(source, str):
            source, name = name, source
        name, path = str(name), Path(source)
        audit_member_name(name)
        mode = path.lstat().st_mode
        info = tarfile.TarInfo(name)
        if stat.S_ISLNK(mode):
            info.type, info.mode = tarfile.SYMTYPE, 0o777
            info.linkname = path.readlink().as_posix()
            _link(name, info.linkname)
        elif stat.S_ISDIR(mode):
            info.type, info.mode = tarfile.DIRTYPE, 0o755
        elif stat.S_ISREG(mode):
            executable = mode & 0o111 or (kind == "userland" and (
                "/Contents/MacOS/" in name
                or (name.startswith("addon/lib/") and name.endswith(".dylib"))
                or (os.name == "nt" and name in {
                    "addon/" + WIFI_SUPPLICANT[0], "addon/bin/pad-diag.sh",
                    "pad-companion/bin/pad-companion", "pad-companion/bin/pad-update",
                })))
            info.mode = 0o755 if executable else 0o644
            info.size = path.stat().st_size
            with path.open("rb") as stream:
                _scan(stream, name, kind)
        else:
            raise ComplianceError(f"禁止特殊文件 {name}")
        rows.append((info, path))
    _check_layout([info for info, _ in rows])
    return sorted(rows, key=lambda row: row[0].name)


def _check_layout(members):
    paths = {}
    for info in members:
        audit_member_name(info.name)
        key = info.name.casefold()
        if key in paths:
            raise ComplianceError(f"重复成员 {info.name}")
        paths[key] = info
        if info.issym():
            _link(info.name, info.linkname)
        elif info.type not in (tarfile.REGTYPE, tarfile.AREGTYPE, tarfile.DIRTYPE):
            raise ComplianceError(f"禁止特殊成员 {info.name}")
        if info.size < 0 or (not info.isfile() and info.size) or info.sparse is not None:
            raise ComplianceError(f"非法成员大小或稀疏文件 {info.name}")
    for key in paths:
        for parent in PurePosixPath(key).parents:
            ancestor = paths.get(str(parent))
            if ancestor and not ancestor.isdir():
                raise ComplianceError(f"禁止通过非目录成员写入 {key}")


def audit_prebuilt_tree(directory, *, kind=None):
    _check_items(directory, kind)


_ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"
_ZSTD_MAX_RAW_BLOCK = 128 * 1024
DEFAULT_MAX_DECOMPRESSED_BYTES = 512 << 20
KIND_MAX_DECOMPRESSED_BYTES = {
    "boot": 512 << 20,
    "userland": 512 << 20,
    "host_tools": 512 << 20,
    "kernel": 1024 << 20,
}


def _copy_bounded(src, dst, max_bytes):
    total = 0
    while True:
        remaining = max_bytes - total
        chunk = src.read(min(1 << 20, remaining + 1))
        if not chunk:
            break
        total += len(chunk)
        if total > max_bytes:
            raise ComplianceError(f"预构建归档解压输出超过上限 {max_bytes} 字节")
        dst.write(chunk)
    return total


def _zstd_raw_encode(raw, output):
    """RFC 8878 Raw_Block 帧兜底，供缺少 zstd/3.14 的最小环境生成标准 .zst。"""
    output.write(_ZSTD_MAGIC)
    output.write(b"\x00\x40")  # FHD=0 (流式无校验), Window_Descriptor=0x40 (256 KiB >= 128 KiB 最大块)
    chunk = raw.read(_ZSTD_MAX_RAW_BLOCK)
    if not chunk:
        output.write((1).to_bytes(3, "little"))
        return
    while True:
        nxt = raw.read(_ZSTD_MAX_RAW_BLOCK)
        last = 1 if not nxt else 0
        header = last | (0 << 1) | (len(chunk) << 3)
        output.write(header.to_bytes(3, "little"))
        output.write(chunk)
        if last:
            break
        chunk = nxt


def _zstd_raw_decode(raw, output, *, max_bytes=DEFAULT_MAX_DECOMPRESSED_BYTES):
    """保留旧入口，并统一归档解压上限与格式错误的异常类型。"""
    from ._zstd import decompress_stream

    try:
        decompress_stream(raw, output, max_bytes=max_bytes)
    except ValueError as exc:
        raise ComplianceError(str(exc)) from exc


def _zstd(source, dest, *, decode=False, max_bytes=DEFAULT_MAX_DECOMPRESSED_BYTES):
    cli = shutil.which("zstd")
    if cli:
        flags = ["-d"] if decode else ["-9", "-T1"]
        if decode:
            proc = subprocess.Popen([cli, "-q", "-c", *flags, "--", str(source)], stdout=subprocess.PIPE)
            try:
                with dest.open("wb") as output:
                    _copy_bounded(proc.stdout, output, max_bytes)
                rc = proc.wait()
                if rc != 0:
                    raise subprocess.CalledProcessError(rc, proc.args)
            except BaseException:
                proc.kill()
                proc.wait()
                raise
            finally:
                if proc.stdout is not None:
                    proc.stdout.close()
        else:
            with dest.open("wb") as output:
                subprocess.run([cli, "-q", "-c", *flags, "--", str(source)], stdout=output, check=True)
        return
    try:
        from compression import zstd
        reader = lambda stream: zstd.open(stream, "rb")
        writer = lambda stream: zstd.open(stream, "wb", level=9)
    except ImportError:
        try:
            import zstandard
        except ImportError:
            with source.open("rb") as raw, dest.open("wb") as output:
                if decode:
                    _zstd_raw_decode(raw, output, max_bytes=max_bytes)
                else:
                    _zstd_raw_encode(raw, output)
            return
        reader = zstandard.ZstdDecompressor().stream_reader
        writer = zstandard.ZstdCompressor(level=9).stream_writer
    with source.open("rb") as raw, dest.open("wb") as output:
        if decode:
            with reader(raw) as stream:
                _copy_bounded(stream, output, max_bytes)
        else:
            with writer(output) as stream:
                shutil.copyfileobj(raw, stream, 1 << 20)


def pack_archive(items, dest_zst, *, kind=None):
    """输入可为暂存目录、{归档路径: 源路径} 或相应的二元组序列。"""
    rows = _check_items(items, kind)
    dest = Path(dest_zst)
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as temp:
        raw, packed = Path(temp) / "raw.tar", Path(temp) / "packed.zst"
        with tarfile.open(raw, "w", format=tarfile.PAX_FORMAT) as archive:
            for info, path in rows:
                if info.isfile():
                    with path.open("rb") as source:
                        archive.addfile(info, source)
                else:
                    archive.addfile(info)
        _zstd(raw, packed)
        digest = file_sha256(packed)
        packed.replace(dest)
    return digest


@contextmanager
def _audited(archive_path, kind):
    if kind is None and Path(archive_path).name == ARCHIVE_NAMES["kernel"]:
        kind = "kernel"
    max_bytes = KIND_MAX_DECOMPRESSED_BYTES.get(kind, DEFAULT_MAX_DECOMPRESSED_BYTES)
    with tempfile.TemporaryDirectory() as temp:
        raw = Path(temp) / "raw.tar"
        _zstd(Path(archive_path), raw, decode=True, max_bytes=max_bytes)
        with tarfile.open(raw, "r:") as archive:
            members = archive.getmembers()
            _check_layout(members)
            for info in members:
                if info.isfile():
                    with archive.extractfile(info) as stream:
                        _scan(stream, info.name, kind)
            yield archive, members


def audit_prebuilt_archive(archive_path, *, kind=None):
    with _audited(archive_path, kind):
        pass


WIFI_ABI = "opd2404-wifi-v3"
WIFI_KERNEL_MARKERS = tuple(f"{WIFI_ABI}-{unit}".encode() + b"\0" for unit in
                            ("mainline", "control", "ethernet", "net", "runtime", "sleep")) + (
                                b"opd2404_first_darwin\0", b"pad-attempt\0")


def wifi_kernel_identity(stream):
    """Measure the native Mach-O, including the independent linked board units."""
    missing = set(WIFI_KERNEL_MARKERS)
    digest = hashlib.sha256()
    overlap = max(map(len, missing)) - 1
    tail = b""
    header = stream.read(32)
    if (len(header) != 32 or header[:8] != b"\xcf\xfa\xed\xfe\x0c\0\0\x01"
            or header[8] != 2 or header[12:16] != b"\x02\0\0\0"):
        raise ComplianceError("无线内核需要 arm64e Mach-O 可执行文件")
    digest.update(header)
    while block := stream.read(1 << 20):
        digest.update(block)
        data = tail + block
        missing = {marker for marker in missing if marker not in data}
        tail = data[-overlap:]
    if missing:
        raise ComplianceError("请用当前无线栈重建内核，缺少 " +
                              ", ".join(sorted(m[:-1].decode() for m in missing)))
    return dict(abi=WIFI_ABI, sha256=digest.hexdigest())


def measure_kernel(directory):
    natives = [p for p in Path(directory).rglob("mach.*") if p.is_file()]
    if len(natives) != 1 or natives[0].is_symlink():
        raise ComplianceError("内核包需要唯一的原生 mach.* 文件")
    with natives[0].open("rb") as source:
        return wifi_kernel_identity(source)


WIFI_SUPPLICANT = (
    "bin/unixnu-wpa_supplicant", "etc/wifi/wpa_supplicant.conf",
    "Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist",
)
BOARD_PACKAGES = ("boot-switch", "pad-companion", "pad-osk", "wifi-service")
BAA_COMPAT_SPECS = (
    ("lib/libunixnu_baa_compat.dylib", "org.unixnu.baa-compat"),
    ("lib/libunixnu_ids_compat.dylib", "org.unixnu.ids-compat"),
)
BAA_COMPAT_LIBS = tuple(rel for rel, _ident in BAA_COMPAT_SPECS)
METAL_BUNDLE = "GPUBundles/NativeAdrenoMetal.bundle"
METAL_MARKER = "GPUBundles/NativeAdrenoMetal.publish"
METAL_BINARY = "Contents/MacOS/NativeAdrenoMetal"
METAL_IDENT = "org.blu-sharky.NativeAdrenoMetal"
METAL_ARCH = "route3-native-metal-a750"
UPSTREAM_LOCK = Path(__file__).resolve().parents[1] / "pins/upstream-sources.lock.toml"


def _is_hex(value, length):
    return isinstance(value, str) and len(value) == length and re.fullmatch("[0-9a-f]+", value) is not None


def native_metal_expectations(lock_path=None, *, required=True):
    """只读随仓库、安装镜像或解包后的 pad-update 分发的源码锁，不依赖构建主机。"""
    path = Path(lock_path) if lock_path is not None else UPSTREAM_LOCK
    try:
        with path.open("rb") as stream:
            lock = tomllib.load(stream)
        version = lock["schema_version"]
        commits = [lock["sources"][key]["commit"] for key in ("nativemetal", "mesa")]
        if type(version) is not int or version != 1 or not all(_is_hex(c, 40) for c in commits):
            raise ValueError("版本或提交格式无效")
    except (OSError, ValueError, TypeError, KeyError) as exc:
        if not required and isinstance(exc, FileNotFoundError):
            return {}
        raise ComplianceError(f"无法读取 NativeMetal/Mesa 源码锁 {path}：{exc}") from exc
    return dict(expected_commit=commits[0], expected_mesa_commit=commits[1])


def validate_components_manifest(components):
    """在打包和读取清单时使用相同的字段约束，保留其他组件的扩展空间。"""
    if not isinstance(components, dict):
        raise ComplianceError("发布清单 components 必须为字典")
    if "native_metal" not in components:
        return
    item = components["native_metal"]
    if (not isinstance(item, dict) or item.get("architecture") != METAL_ARCH
            or not isinstance(item.get("repository"), str) or not item["repository"].strip()
            or item.get("dirty") is not False or not isinstance(item.get("cache_build"), str)):
        raise ComplianceError("发布清单 native_metal 的架构、仓库、dirty 或 cache_build 无效")
    for key in ("commit", "mesa_commit", "cdhash"):
        if not _is_hex(item.get(key), 40):
            raise ComplianceError(f"发布清单 native_metal.{key} 必须为 40 位小写十六进制")
    for key in ("binary_sha256", "info_plist_sha256", "gpu_build_sha256",
                "code_resources_sha256", "bundle_files_sha256"):
        if not _is_hex(item.get(key), 64):
            raise ComplianceError(f"发布清单 native_metal.{key} 必须为 64 位小写十六进制")


def _metal_metadata(raw, expected_commit, expected_mesa_commit):
    """签名有效仍需拒绝实验构建、旧短哈希或宿主机路径。"""
    meta = json.loads(raw)
    if not isinstance(meta, dict) or {"native_metal_source", "native_metal_upstream"} & meta.keys():
        raise ComplianceError("gpu-build.json 格式无效或含旧版源码路径、短哈希字段")
    if meta.get("native_metal_dirty") is not False or meta.get("native_metal_pinned") is not True:
        raise ComplianceError("NativeMetal 源码必须干净且已锁定 (dirty=false, pinned=true)")
    if not isinstance(meta.get("native_metal_repository"), str) or not meta["native_metal_repository"].strip():
        raise ComplianceError("gpu-build.json 缺少 native_metal_repository")
    for key, expected in (("native_metal_commit", expected_commit), ("mesa_revision", expected_mesa_commit)):
        if not _is_hex(meta.get(key), 40) or (expected is not None and meta[key] != expected):
            raise ComplianceError(f"gpu-build.json 的 {key} 格式错误或与源码锁不符")
    for key, size in (("native_metal_tree", 40), ("cargo_lock_sha256", 64)):
        if key in meta and not _is_hex(meta[key], size):
            raise ComplianceError(f"gpu-build.json 的 {key} 格式错误")
    return meta


def _check_plugin_report(report, meta, component, files):
    """逐项比对构建报告，不允许漏报、多报或替换 bundle 成员。"""
    if not isinstance(report, dict):
        path = Path(report)
        if path.is_symlink() or not path.is_file():
            raise ComplianceError(f"缺少有效的 plugin-build.json {path}")
        report = json.loads(path.read_bytes())
    if not isinstance(report, dict) or not isinstance(report.get("plugin"), dict):
        raise ComplianceError("plugin-build.json 的 plugin 无效")
    plugin = report["plugin"]
    if (plugin.get("cdhash") != component["cdhash"] or plugin.get("sha256") != component["binary_sha256"]
            or report.get("native_metal_commit") != component["commit"] or report.get("files") != files):
        raise ComplianceError("plugin-build.json 的签名、源码提交或 files 与实测结果不一致")
    for key in ("info_plist_sha256", "gpu_build_sha256", "code_resources_sha256"):
        if key in report and report[key] != component[key]:
            raise ComplianceError(f"plugin-build.json 的 {key} 与实测结果不一致")
    for key in ("native_metal_repository", "native_metal_tree", "native_metal_dirty", "native_metal_pinned",
                "mesa_revision", "cargo_lock_sha256", "binary_uuid", "cross_lto", "cache_build",
                "precompiled_seed_entries"):
        if key in report and (report[key] != meta.get(key) or type(report[key]) is not type(meta.get(key))):
            raise ComplianceError(f"plugin-build.json 的 {key} 与签名资源不一致")


def _measure_metal_files(bundle):
    """逐个读取普通文件，对资源同时核验 CodeResources 中的两种摘要。"""
    paths = {}
    for name, path in _tree(bundle):
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise ComplianceError(f"NativeMetal 禁止链接或特殊文件 {name}")
        if name.casefold() == "contents/macos/libvulkan_freedreno.dylib":
            raise ComplianceError("NativeMetal 混入已淘汰的 libvulkan_freedreno.dylib")
        if path.is_file():
            paths[name] = path
    required = (METAL_BINARY, "Contents/Info.plist", "Contents/Resources/gpu-build.json",
                "Contents/_CodeSignature/CodeResources")
    for name in required:
        if name not in paths:
            raise ComplianceError(f"NativeMetal 缺少普通文件 {name}")
    binary, info, gpu, seal = (paths[name].read_bytes() for name in required)
    plist = plistlib.loads(info)
    if (not isinstance(plist, dict) or plist.get("CFBundleIdentifier") != METAL_IDENT
            or plist.get("CFBundleExecutable") != "NativeAdrenoMetal"):
        raise ComplianceError("NativeMetal 的 Info.plist 标识或主程序无效")
    resources = plistlib.loads(seal)
    names = {name.removeprefix("Contents/") for name in paths if name.startswith("Contents/Resources/")}
    if (not isinstance(resources, dict) or any(not isinstance(resources.get(key), dict)
            or resources[key].keys() != names for key in ("files", "files2"))):
        raise ComplianceError("NativeMetal CodeResources 资源清单与实际文件集合不一致")
    files = {"Contents/Info.plist": hashlib.sha256(info).hexdigest(),
             "Contents/_CodeSignature/CodeResources": hashlib.sha256(seal).hexdigest()}
    for name in names:
        rel = "Contents/" + name
        body = gpu if name == "Resources/gpu-build.json" else paths[rel].read_bytes()
        h1, h2 = hashlib.sha1(body).digest(), hashlib.sha256(body).digest()
        entry = resources["files2"][name]
        if (resources["files"][name] != h1 or not isinstance(entry, dict)
                or entry.get("hash") != h1 or entry.get("hash2") != h2):
            raise ComplianceError(f"NativeMetal CodeResources 摘要不符 {name}")
        files[rel] = h2.hex()
    for name in paths.keys() - files.keys() - {METAL_BINARY}:
        files[name] = file_sha256(paths[name])
    return binary, info, gpu, seal, files


def native_metal_files_sha256(files):
    """按相对 POSIX 路径排序，用无空白的 UTF-8 JSON 明确路径和摘要的边界。"""
    canonical = json.dumps(files, sort_keys=True, ensure_ascii=False, separators=(",", ":")).encode()
    return hashlib.sha256(canonical).hexdigest()


def verify_native_metal_bundle(bundle_or_addon_root, *, publish_marker=None, plugin_report=None,
                               expected_commit=None, expected_mesa_commit=None) -> dict:
    """核验整个插件及代码页、特殊槽位，返回只由实测内容决定的发布组件。"""
    from scripts.build_pad_boot_switch import verify_macho_cdhash

    root = Path(bundle_or_addon_root)
    bundle = root if root.name == "NativeAdrenoMetal.bundle" else root / METAL_BUNDLE
    try:
        for directory in (root, bundle.parent, bundle):
            if directory.is_symlink() or getattr(directory, "is_junction", lambda: False)():
                raise ComplianceError(f"NativeMetal 禁止链接目录 {directory}")
        if publish_marker is not None:
            marker = Path(publish_marker)
            if marker.is_symlink() or not marker.is_file() or not marker.stat().st_size:
                raise ComplianceError("缺少有效的 NativeAdrenoMetal.publish 激活标记")
        binary, info, gpu, seal, files = _measure_metal_files(bundle)
        signed = verify_macho_cdhash(binary, METAL_IDENT, bundle=True, require_execseg=False,
                                     special_slots={1: info, 3: seal})
        meta = _metal_metadata(gpu, expected_commit, expected_mesa_commit)
        files[METAL_BINARY] = signed["sha256"]
        component = dict(
            architecture=METAL_ARCH, repository=meta["native_metal_repository"],
            commit=meta["native_metal_commit"], mesa_commit=meta["mesa_revision"], dirty=False,
            cdhash=signed["cdhash"], binary_sha256=signed["sha256"],
            info_plist_sha256=files["Contents/Info.plist"],
            gpu_build_sha256=files["Contents/Resources/gpu-build.json"],
            code_resources_sha256=files["Contents/_CodeSignature/CodeResources"],
            bundle_files_sha256=native_metal_files_sha256(files),
            cache_build=meta.get("cache_build", ""),
        )
        validate_components_manifest({"native_metal": component})
        if plugin_report is not None:
            _check_plugin_report(plugin_report, meta, component, files)
        return component
    except ComplianceError:
        raise
    except (OSError, ValueError, TypeError, ExpatError, plistlib.InvalidFileException) as exc:
        raise ComplianceError(f"NativeMetal 插件校验失败：{exc}") from exc


def supplicant_cdhash(addon):
    from scripts.build_pad_boot_switch import verify_macho_cdhash

    binary, config, job = (Path(addon) / name for name in WIFI_SUPPLICANT)
    ident = "org.unixnu.wifi.supplicant"
    try:
        image = binary.read_bytes()
        cdhash = verify_macho_cdhash(image, ident)["cdhash"]
        if b"opd2404-join-akm-v1" not in image or (WIFI_ABI + "-supplicant").encode() not in image:
            raise ValueError("请重建无线插件以匹配当前驱动和显式 WPA2、SAE 选择")
        daemon = plistlib.loads(job.read_bytes())
        body = config.read_text(encoding="utf-8")
    except (OSError, ValueError, plistlib.InvalidFileException) as exc:
        raise ComplianceError(f"unixnu-wpa_supplicant 程序、配置或启动任务无效 {exc}") from exc
    if os.name != "nt" and not binary.stat().st_mode & 0o111:
        raise ComplianceError("无线认证程序缺少可执行权限")
    program = "/private/var/ngpu/" + WIFI_SUPPLICANT[0]
    args = daemon.get("ProgramArguments") if isinstance(daemon, dict) else None
    expected = [program, "-Dsheng", "-ien0", "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf", "-q", "-s"]
    if (args != expected
            or daemon.get("Program", program) != program or daemon.get("Label") != ident
            or daemon.get("RunAtLoad") is not True or daemon.get("KeepAlive") is not True
            or not re.search(r"(?m)^\s*ap_scan\s*=\s*1\s*$", body)):
        raise ComplianceError("无线认证程序启动参数或配置与板级运行环境不符")
    return cdhash


LEGACY_ACCOUNT_JOB = "Library/LaunchDaemons/org.unixnu.securetoken-disable.plist"


def verify_baa_compat_addon(addon_dir, listed_hashes, *, required=False):
    """校验 addon/lib/libunixnu_{baa,ids}_compat.dylib 存在性、非链接普通文件、执行位、零静态构造器与 CDHash。"""
    from scripts.build_pad_baa_compat import verify_dylib_and_cdhash

    addon = Path(addon_dir)
    present = [
        rel for rel, _ident in BAA_COMPAT_SPECS
        if (addon / rel).exists() or (addon / rel).is_symlink()
    ]
    if not required and not present:
        return {}
    listed = {h.lower() for h in listed_hashes}
    results = {}
    for rel, ident in BAA_COMPAT_SPECS:
        path = addon / rel
        if (not path.is_file() or path.is_symlink() or not path.stat().st_size
                or any(p.is_symlink() for p in path.parents if p.is_relative_to(addon))):
            raise ComplianceError(f"正式用户态归档缺少有效兼容动态库 {rel}")
        if os.name != "nt" and not (path.stat().st_mode & 0o111):
            raise ComplianceError(f"兼容动态库缺少可执行权限 {rel}")
        try:
            meta = verify_dylib_and_cdhash(path, ident)
        except (OSError, ValueError, struct.error) as exc:
            raise ComplianceError(f"兼容动态库签名无效 {rel}: {exc}") from exc
        if meta["cdhash"].lower() not in listed:
            raise ComplianceError(f"兼容动态库 {rel} 的 CDHash 未收录在 cdhashes.json 中")
        results[rel] = meta
    return results


def require_board_userland(directory, *, require_audio_hal=False, require_video_service=False,
                           require_baa_compat=False):
    from scripts.stage_pad_dualmode import (LEGACY_COMPANION_APP, audio, stage_companion_into_addon,
                                            stage_wifi_service_into_addon, verify_media_bundle, video)

    base = Path(directory)
    if (base / "addon" / LEGACY_ACCOUNT_JOB).exists():
        raise ComplianceError("用户态包包含旧版全账户修改任务，请重建插件")
    for folder in ("addon", "pad-companion"):
        legacy = base / folder / LEGACY_COMPANION_APP
        if legacy.exists() or legacy.is_symlink():
            raise ComplianceError("用户态包包含旧版 PadCompanion.app，请重建插件")
    for rel in ["cdhashes.json", *(f"addon/{p}" for p in WIFI_SUPPLICANT),
                *(f"{p}/report.json" for p in BOARD_PACKAGES)]:
        path = base / rel
        if not path.is_file() or path.is_symlink() or not path.stat().st_size:
            raise ComplianceError(f"正式用户态归档缺少必需文件 {rel}")
    digest = supplicant_cdhash(base / "addon")
    stage_wifi_service_into_addon({}, [], base / "wifi-service", required=True)
    try:
        companion = stage_companion_into_addon({}, [], base / "pad-companion", required=True)
    except (OSError, ValueError, plistlib.InvalidFileException) as exc:
        raise ComplianceError(f"pad-companion 程序或启动任务无效 {exc}") from exc
    hashes = json.loads((base / "cdhashes.json").read_bytes())
    if not isinstance(hashes, list) or not all(
            isinstance(h, str) and re.fullmatch(r"[0-9a-fA-F]{40}", h) for h in hashes):
        raise ComplianceError("用户态归档 cdhashes.json 格式无效")
    listed = {h.lower() for h in hashes}
    if digest not in listed:
        raise ComplianceError("无线认证程序签名未收录在 cdhashes.json 中")
    if companion["cdhash"].lower() not in listed:
        raise ComplianceError("pad-companion 签名未收录在 cdhashes.json 中")
    addon = base / "addon"
    for spec, required in ((audio, require_audio_hal), (video, require_video_service)):
        bundle = addon / spec.BUNDLE_REL
        if not required and not bundle.exists() and not bundle.is_symlink():
            continue
        paths = [addon / name for name in (spec.BINARY, spec.PLIST, spec.SEAL)]
        for path in paths:
            if (not path.is_file() or path.is_symlink() or not path.stat().st_size or
                    any(p.is_symlink() for p in path.parents if p.is_relative_to(addon))):
                raise ComplianceError(f"媒体插件缺少有效文件 {path.relative_to(addon)}")
        try:
            cdhash = verify_media_bundle(spec, *(path.read_bytes() for path in paths))
        except (OSError, ValueError) as exc:
            raise ComplianceError(f"{spec.BUNDLE_REL} 签名无效 {exc}") from exc
        if cdhash not in listed:
            raise ComplianceError(f"{spec.BUNDLE_REL} 的 CDHash 未收录在 cdhashes.json 中")
    verify_baa_compat_addon(addon, listed, required=require_baa_compat)


_AKS_OPTIONS = {"offline-key-events": 1, "aks": 1, "aks-sls": 3, "aks-data-identity": 1, "aks-keybag": 1}
_AKS_DEFAULTS = {"no-effaceable-storage": 1, **_AKS_OPTIONS}
_AUTH_BOOT_OPTIONS = {"offline-key-events": 1, "aks": 1, "aks-sls": 3, "acm_fastsim": 1}


_FORBIDDEN_RELEASE_BOOT_KEYS = (
    "wifi-aj",
    "pad-attempt",
    "opd2404-panic-to-android",
    "opd2404-autoverify-sec",
    "audio-pa",
    "opd2404-blackbox-pa",
)
_RECLAIM_BOOT_KEY_LIMITS = {
    "opd2404-reclaim-kernel": (2, False),
    "opd2404-reclaim-mpss": (1, False),
    "opd2404-reclaim-mask": (0xFF, True),
    "opd2404-reclaim-rw": (1, False),
}


def _audit_reclaim_boot_value(key, value, *, has_value=True):
    max_val, allow_hex = _RECLAIM_BOOT_KEY_LIMITS[key]
    if not has_value or isinstance(value, bool):
        raise ComplianceError(f"正式启动参数 {key} 取值无效")
    if isinstance(value, int):
        parsed = value
    elif isinstance(value, str):
        raw = value.strip()
        if not raw:
            raise ComplianceError(f"正式启动参数 {key} 取值无效")
        if allow_hex and re.fullmatch(r"0[xX][0-9a-fA-F]+", raw):
            parsed = int(raw, 16)
        elif re.fullmatch(r"[0-9]+", raw):
            parsed = int(raw, 10)
        else:
            raise ComplianceError(f"正式启动参数 {key} 取值无效: {value!r}")
    else:
        raise ComplianceError(f"正式启动参数 {key} 取值无效: {value!r}")
    if parsed < 0 or parsed > max_val:
        raise ComplianceError(f"正式启动参数 {key} 超出允许范围 (0..{max_val:#x}): {value!r}")


def audit_kernel_args(value):
    if isinstance(value, dict):
        for key, entry in value.items():
            if re.fullmatch(r"text-fixup(?:[0-9]+|s)?", key):
                raise ComplianceError("正式包的指令修正只能来自板级 ADT 清单")
            if key in _FORBIDDEN_RELEASE_BOOT_KEYS:
                raise ComplianceError(f"正式启动配置禁止 {key}")
            if key in _RECLAIM_BOOT_KEY_LIMITS:
                _audit_reclaim_boot_value(key, entry)
            if key == "kern.maxvnodes" or (key == "sleep-disabled" and entry != 1):
                raise ComplianceError(f"正式启动配置冲突 {key}")
            if key in _AKS_DEFAULTS and (type(entry) is not int or entry != _AKS_DEFAULTS[key]):
                raise ComplianceError(f"正式启动配置冲突 {key}")
            audit_kernel_args(entry)
    elif isinstance(value, list):
        for entry in value:
            audit_kernel_args(entry)
    elif isinstance(value, str):
        for word in re.split(r"[\s\x00]+", value):
            key, sep, option = word.partition("=")
            if re.fullmatch(r"text-fixup(?:[0-9]+|s)?", key):
                raise ComplianceError("正式包的指令修正只能来自板级 ADT 清单")
            if key in _FORBIDDEN_RELEASE_BOOT_KEYS:
                raise ComplianceError(f"正式启动参数禁止 {key}")
            if key in _RECLAIM_BOOT_KEY_LIMITS:
                _audit_reclaim_boot_value(key, option, has_value=bool(sep))
            if key == "kern.maxvnodes":
                raise ComplianceError("正式启动参数禁止覆盖动态 vnode 缓存大小")
            expected = {"sleep-disabled": "1", "ethernet": "1", "opd2404-wifi-pcie": "4",
                        "opd2404-a750-clock-observe": "1", "gpu-addon": "1", "wifi-fw": "1",
                        **_AKS_DEFAULTS, "acm_fastsim": 1}
            if key in expected and option != str(expected[key]):
                raise ComplianceError(f"正式启动参数冲突 {key}")


def audit_boot_config(text, *, allow_legacy_rollback: bool = False):
    """核对实际传给 XNU 的参数，确保默认入口与可选内核入口一致。"""
    if "\r" in text or text.startswith("\ufeff"):
        raise ComplianceError("unixnu.toml 必须使用无 BOM 的 LF 换行符")
    try:
        config = tomllib.loads(text)
    except (ValueError, TypeError) as exc:
        raise ComplianceError("无法解析 unixnu.toml") from exc
    audit_kernel_args(config)
    boot, entries = config.get("boot"), config.get("entry")
    if (not isinstance(boot, dict) or not isinstance(entries, list) or
            not all(isinstance(e, dict) and isinstance(e.get("id"), str) and e["id"] for e in entries)):
        raise ComplianceError("unixnu.toml 缺少引导入口")
    kernel = [e for e in entries if e.get("type") == "xnu"]
    if (len({e["id"] for e in entries}) != len(entries) or
            boot.get("default") not in {e["id"] for e in kernel}):
        raise ComplianceError("默认引导入口必须唯一且指向 XNU")
    for entry in kernel:
        if not allow_legacy_rollback:
            raw_path = entry.get("path", "Payloads/kernel.macho")
            if not isinstance(raw_path, str) or not raw_path.strip() or "\0" in raw_path:
                raise ComplianceError("正式引导入口 XNU path 无效")
            rel = raw_path.strip().lstrip("/\\").replace("\\", "/")
            parts = []
            for part in rel.split("/"):
                if not part or part == ".":
                    continue
                if part == "..":
                    if not parts:
                        raise ComplianceError("正式引导入口 XNU path 越界")
                    parts.pop()
                else:
                    parts.append(part)
            if "/".join(parts) != "Payloads/kernel.macho":
                raise ComplianceError(f"正式引导入口 XNU path 必须指向 Payloads/kernel.macho，实为 {raw_path!r}")
        args = entry.get("args")
        if not isinstance(args, str) or "\0" in args:
            raise ComplianceError("XNU 引导入口缺少有效的启动参数")
        tokens = args.split()
        if not allow_legacy_rollback:
            if tokens.count("opd2404-a750-clock-observe=1") != 1:
                raise ComplianceError("正式引导入口必须启用 opd2404-a750-clock-observe=1")
            if tokens.count("gpu-addon=1") != 1:
                raise ComplianceError("每个 XNU 入口必须且只能启用一次 gpu-addon=1")
            for key, value in _AUTH_BOOT_OPTIONS.items():
                req_tok = f"{key}={value}"
                if tokens.count(req_tok) != 1:
                    raise ComplianceError(f"正式引导入口必须且只能包含一次 {req_tok}")
        else:
            if tokens.count("gpu-addon=1") > 1:
                raise ComplianceError("XNU 入口重复指定 gpu-addon=1")
        for key, value in _AKS_OPTIONS.items():
            if tokens.count(f"{key}={value}") > 1:
                raise ComplianceError(f"正式引导入口重复指定 {key}")
        if tokens.count("wifi-fw=1") > 1:
            raise ComplianceError("无线固件选择参数重复")
        if "opd2404-a750-bo=1" in tokens and "opd2404-a750-client-vm=1" in tokens:
            raise ComplianceError("禁止同时启用互斥的 opd2404-a750-bo=1 与 opd2404-a750-client-vm=1")
        if "armcpu-spi-ipi=1" in tokens:
            if "armcpu-self-ipi=1" not in tokens:
                raise ComplianceError("启用 armcpu-spi-ipi=1 时必须同时启用 armcpu-self-ipi=1")
            cpu_vals = [t.partition("=")[2] for t in tokens if t.startswith("cpus=")]
            if cpu_vals and (len(cpu_vals) != 1 or not cpu_vals[0].isdecimal() or int(cpu_vals[0]) < 2):
                raise ComplianceError("启用 armcpu-spi-ipi=1 的多核引导不能将 cpus 限制在单核")
        if len(args.encode("utf-8")) > 1000:
            raise ComplianceError("XNU 启动参数超过 1000 字节")
        if not args.isascii() or len(args) + len(" pad-attempt=1") >= 1024 or any(
                ord(c) < 32 for c in args):
            raise ComplianceError("Darwin 启动参数无效或没有为固件交接标志预留空间")
    return text


def _range_covered(req_base: int, req_size: int, intervals: list[tuple[int, int]]) -> bool:
    cur = req_base
    target = req_base + req_size
    for base, end in intervals:
        if end <= cur:
            continue
        if base > cur:
            return False
        if end >= target:
            return True
        cur = end
    return cur >= target


def audit_adt_outside_kept(data, *, nodes=None):
    """核验 /chosen/darwinboot-memory-outside-kept 完整覆盖板级固定保护区并符合 16 KiB 对齐。"""
    from .assemble import BOARD, _walk_adt

    if nodes is None:
        nodes = {}
        if _walk_adt(data, 0, (), nodes)[0] != len(data):
            raise ComplianceError("ADT 长度不匹配")
    chosen = nodes.get(("chosen",), (None, None, None, {}))[3]
    meta = chosen.get("darwinboot-memory-outside-kept")
    if not meta:
        raise ComplianceError("正式 ADT 缺少 /chosen/darwinboot-memory-outside-kept 低址硬保护表")
    off, size = meta
    if size <= 0 or (size % 16) != 0 or size > 64 * 16:
        raise ComplianceError(f"正式 ADT /chosen/darwinboot-memory-outside-kept 长度非法 ({size})")
    parsed: list[tuple[int, int]] = []
    for idx in range(0, size, 16):
        base, length = struct.unpack_from("<QQ", data, off + idx)
        if base <= 0 or length <= 0 or (base & 0x3FFF) != 0 or (length & 0x3FFF) != 0:
            raise ComplianceError(f"正式 ADT /chosen/darwinboot-memory-outside-kept 含未按 16 KiB 对齐的区间 {base:#x}+{length:#x}")
        end = base + length
        if end > (1 << 64):
            raise ComplianceError(f"正式 ADT /chosen/darwinboot-memory-outside-kept 区间溢出 {base:#x}+{length:#x}")
        parsed.append((base, end))
    parsed.sort()
    merged: list[tuple[int, int]] = []
    for base, end in parsed:
        if merged and base <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], end))
        else:
            merged.append((base, end))
    specs = BOARD.get("payload", {}).get("adt", {}).get("owned_memory_outside_reserved")
    if not specs:
        raise ComplianceError("board.toml 缺少 payload.adt.owned_memory_outside_reserved")
    for item in specs:
        base_s, sep, size_s = str(item).partition(":")
        if not sep:
            raise ComplianceError(f"board.toml owned_memory_outside_reserved 格式无效 {item!r}")
        req_base, req_size = int(base_s.strip(), 0), int(size_s.strip(), 0)
        if not _range_covered(req_base, req_size, merged):
            raise ComplianceError(
                f"正式 ADT /chosen/darwinboot-memory-outside-kept 未完整覆盖必选保护区 {req_base:#x}+{req_size:#x}"
            )
    dram_base_meta = chosen.get("dram-base")
    dram_size_meta = chosen.get("dram-size")
    win_size_meta = chosen.get("darwinboot-memory-size")
    if dram_base_meta and dram_size_meta and win_size_meta:
        if dram_base_meta[1] != 8 or dram_size_meta[1] != 8 or win_size_meta[1] != 8:
            raise ComplianceError("正式 ADT DRAM 包络字段宽度非法")
        dram_base = int.from_bytes(data[dram_base_meta[0]:dram_base_meta[0] + 8], "little")
        dram_size = int.from_bytes(data[dram_size_meta[0]:dram_size_meta[0] + 8], "little")
        win_size = int.from_bytes(data[win_size_meta[0]:win_size_meta[0] + 8], "little")
        if dram_base == 0 or dram_size == 0 or win_size == 0 or win_size > dram_size:
            raise ComplianceError("正式 ADT DRAM 包络字段值非法")


def audit_adt_runtime(data, *, nodes=None, require_outside_kept: bool = True):
    """空白模板和继承本机身份后的设备树必须使用相同的启动策略。"""
    from .assemble import _walk_adt, audit_text_fixups

    if nodes is None:
        nodes = {}
        if _walk_adt(data, 0, (), nodes)[0] != len(data):
            raise ComplianceError("ADT 长度不匹配")
    try:
        audit_text_fixups(data, nodes=nodes)
    except ValueError as exc:
        raise ComplianceError(str(exc)) from exc
    if require_outside_kept:
        audit_adt_outside_kept(data, nodes=nodes)
    defaults = nodes.get(("defaults",), (None, None, None, {}))[3]
    required = {"sleep-disabled": 1, **_AKS_DEFAULTS, "opd2404-wifi-pcie": 4}
    pos, size = defaults.get("opd2404-panel-120hz", (0, 0))
    if ("product",) in nodes and size == 4 and int.from_bytes(data[pos:pos + size], "little") == 1:
        required["opd2404-dpu-scanout"] = 2
    for key, value in required.items():
        off, size = defaults.get(key, (0, 0))
        if size != 4 or int.from_bytes(data[off:off + size], "little") != value:
            raise ComplianceError(f"正式 ADT 需要 /defaults/{key}={value}（u32）")
    if "kern.maxvnodes" in defaults:
        raise ComplianceError("正式 ADT 禁止覆盖 XNU 动态 vnode 缓存大小")


def audit_adt_template(data: bytes, offsets: dict, *, require_outside_kept: bool = True) -> None:
    """强制验证模板 kernel.macho.adt 为完整结构化 Apple Device Tree，且身份/内存/蓝牙属性精确对齐。"""
    from .assemble import _encode_identity_field, _walk_adt, derive_device_identity

    fields = derive_device_identity("template")
    if not isinstance(offsets, dict) or offsets.keys() != fields.keys():
        raise ComplianceError("ADT 身份字段与板级定义不符")
    used = set()
    for name, sample in fields.items():
        width = len(_encode_identity_field(name, sample))
        if not isinstance(offsets[name], list) or not offsets[name]:
            raise ComplianceError(f"缺少 ADT 身份槽位 {name}")
        for start in offsets[name]:
            if type(start) is not int or start < 0 or start + width > len(data):
                raise ComplianceError(f"ADT 身份槽位越界 {name}")
            slot = range(start, start + width)
            if any(data[start:start + width]) or not used.isdisjoint(slot):
                raise ComplianceError(f"ADT 身份槽位未清零或重叠 {name}")
            used.update(slot)

    nodes = {}
    try:
        consumed = _walk_adt(data, 0, (), nodes)[0]
    except (ValueError, UnicodeDecodeError) as exc:
        raise ComplianceError(f"模板 kernel.macho.adt 不是有效的 Apple Device Tree: {exc}") from exc
    if consumed != len(data) or () not in nodes or ("chosen",) not in nodes or ("arm-io", "bluetooth") not in nodes:
        raise ComplianceError("模板 kernel.macho.adt 未被完整消费或缺少根节点、/chosen、/arm-io/bluetooth 必需节点")

    audit_adt_runtime(data, nodes=nodes, require_outside_kept=require_outside_kept)
    chosen_props = nodes[("chosen",)][3]
    if any("wifi-aj" in node[3] for node in nodes.values()):
        raise ComplianceError("正式 ADT 禁止启用诊断自动加入 wifi-aj")
    for node in nodes.values():
        for key in ("boot-args", "bootargs", "kernel-args"):
            if key in node[3]:
                start, size = node[3][key]
                audit_kernel_args(data[start:start + size].decode("utf-8"))
    for forbidden in (
        "opd2404-nt36532-fw", "opd2404-nt36532-probe-fw", "opd2404-a750-gmu-fw",
        "opd2404-a750-sqe-fw", "opd2404-a750-zap-fw", "opd2404-bt-rampatch",
        "opd2404-bt-nvm", "opd2404-sensor-registry", "opd2404-rtc-calibration",
    ):
        if forbidden in chosen_props:
            raise ComplianceError(f"模板 ADT 禁止内嵌本机固件或单机校准属性 {forbidden}")

    for mem_prop, exact_len in (
        ("dram-base", 8),
        ("dram-size", 8),
        ("darwinboot-memory-size", 8),
        ("random-seed", 256),
    ):
        if mem_prop not in chosen_props or chosen_props[mem_prop][1] != exact_len:
            raise ComplianceError(f"模板 ADT /chosen 缺少 {mem_prop} 或宽度不为 {exact_len} 字节")

    if ("chosen", "asmb") not in nodes:
        raise ComplianceError("模板 ADT 缺少 /chosen/asmb 启动安全策略节点（需合并 OS profile）")
    asmb_props = nodes[("chosen", "asmb")][3]
    if asmb_props.get("lp-sip0", (0, 0))[1] != 8 or asmb_props.get("lp-sip1", (0, 0))[1] != 4:
        raise ComplianceError("模板 ADT /chosen/asmb 缺少合法宽度的 lp-sip0 或 lp-sip1")
    for req_str in ("crypto-hash-method", "osenvironment"):
        s_off, s_len = chosen_props.get(req_str, (0, 0))
        if s_len <= 1 or not data[s_off:s_off + s_len].rstrip(b"\0"):
            raise ComplianceError(f"模板 ADT /chosen 缺少必需启动属性 {req_str}")
    if "amfi-only-platform-code" in chosen_props:
        a_off, a_len = chosen_props["amfi-only-platform-code"]
        if a_len != 4 or int.from_bytes(data[a_off:a_off + a_len], "little") != 0:
            raise ComplianceError("正式 macOS 模板 ADT 必须将 /chosen/amfi-only-platform-code 设为 0")
    if ("product",) in nodes:
        prod_props = nodes[("product",)][3]
        if "fdr-product-type" not in prod_props or "artwork-device-idiom" not in prod_props:
            raise ComplianceError("模板 ADT /product 缺少 macOS 产品标识属性（需合并 OS profile）")

    expected_targets = {
        "board_serial": ([ ((), ("serial-number",)) ], False),
        "mlb": ([ (("chosen",), ("mlb-serial-number", "mlb")) ], False),
        "system_uuid": ([ (("chosen",), ("system-uuid", "system-id")) ], False),
        "unique_chip_id": ([ (("chosen",), ("unique-chip-id",)) ], True),
        "wifi_mac": ([ (("chosen",), ("mac-address-wifi0",)) ], True),
        "bt_mac": ([
            (("chosen",), ("mac-address-bluetooth0",)),
            (("arm-io", "bluetooth"), ("local-mac-address",)),
        ], True),
    }

    for field_name, (required_locations, exact_width) in expected_targets.items():
        width = len(_encode_identity_field(field_name, fields[field_name]))
        actual_offsets = set(offsets[field_name])
        expected_offsets = set()
        for node_path, prop_candidates in required_locations:
            node_props = nodes.get(node_path, (0, 0, 0, {}))[3]
            matched = [p for p in prop_candidates if p in node_props]
            if len(matched) != 1:
                raise ComplianceError(f"模板 ADT 节点 {node_path or '/'} 缺少或重复定义身份属性 {prop_candidates[0]}")
            matched_prop = matched[0]
            p_off, p_len = node_props[matched_prop]
            valid_len = (p_len == width) if exact_width else (p_len in (width, width + 1))
            if not valid_len or any(data[p_off:p_off + p_len]):
                raise ComplianceError(f"模板 ADT 属性 {matched_prop} 未完整清零或长度不合法 ({p_len} != {width})")
            expected_offsets.add(p_off)
        if actual_offsets != expected_offsets or len(offsets[field_name]) != len(expected_offsets):
            raise ComplianceError(
                f"identity-offsets.json 字段 {field_name} 与真实 ADT 属性偏移不一致"
            )


def extract_archive(archive_path, dest_root, *, kind=None):
    root = Path(dest_root)
    with _audited(archive_path, kind) as (archive, members):
        root.mkdir(parents=True, exist_ok=True)
        if root.is_symlink() or getattr(root, "is_junction", lambda: False)():
            raise ComplianceError("目标根目录禁止链接")
        for info in members:
            path = root
            for part in PurePosixPath(info.name).parts:
                path /= part
                if path.is_symlink() or getattr(path, "is_junction", lambda: False)():
                    raise ComplianceError(f"目标路径已有链接 {path}")
            if info.issym() and not (path.parent / info.linkname).resolve().is_relative_to(root.resolve()):
                raise ComplianceError(f"链接越界 {info.name}")
        for info in members:
            path = root / info.name
            path.parent.mkdir(parents=True, exist_ok=True)
            if info.isdir():
                path.mkdir(exist_ok=True)
            elif info.issym():
                path.symlink_to(info.linkname)
            else:
                with path.open("xb") as out, archive.extractfile(info) as src:
                    shutil.copyfileobj(src, out, 1 << 20)
                path.chmod(0o755 if info.mode & 0o111 else 0o644)


_SEMVER_NUMBER = r"(?:0|[1-9][0-9]*)"
_SEMVER_IDENT = rf"(?:{_SEMVER_NUMBER}|[0-9]*[A-Za-z-][0-9A-Za-z-]*)"
_SEMVER_RE = re.compile(
    rf"^{_SEMVER_NUMBER}\.{_SEMVER_NUMBER}\.{_SEMVER_NUMBER}"
    rf"(?:-{_SEMVER_IDENT}(?:\.{_SEMVER_IDENT})*)?"
    rf"(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?\Z"
)


def _version(version):
    if not version:
        value = (Path(__file__).resolve().parents[1] / "VERSION").read_text().strip()
    elif isinstance(version, str):
        value = version
    else:
        raise ValueError("发布版本无效")
    value = value.removeprefix("v")
    if not _SEMVER_RE.fullmatch(value):
        raise ValueError("发布版本无效")
    return value


def _is_inline_pem_text(text: str) -> bool:
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        return line.startswith("-----BEGIN ")
    return False


def _strip_pem_leading_comments(raw: bytes) -> bytes:
    lines = raw.splitlines(keepends=True)
    idx = 0
    while idx < len(lines):
        stripped = lines[idx].strip()
        if not stripped or stripped.startswith(b"#"):
            idx += 1
            continue
        break
    return b"".join(lines[idx:]) if idx < len(lines) else raw


def _load_pem_bytes(value: bytes | str | os.PathLike) -> bytes:
    if isinstance(value, (os.PathLike,)):
        return _strip_pem_leading_comments(Path(value).read_bytes())
    if isinstance(value, str):
        if _is_inline_pem_text(value):
            return _strip_pem_leading_comments(value.encode("utf-8"))
        return _strip_pem_leading_comments(Path(value).read_bytes())
    if isinstance(value, (bytes, bytearray)):
        return _strip_pem_leading_comments(bytes(value))
    raise ComplianceError("密钥参数类型无效")


def _parse_sig_envelope(signature_bytes: bytes) -> dict:
    try:
        envelope = json.loads(signature_bytes.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ComplianceError("发布清单签名文件格式无效") from exc
    if not isinstance(envelope, dict):
        raise ComplianceError("发布清单签名必须为 JSON 对象")
    if type(envelope.get("schema_version")) is not int or envelope.get("schema_version") != 1:
        raise ComplianceError("发布清单签名 schema_version 不受支持")
    if envelope.get("algorithm") != "ed25519":
        raise ComplianceError("发布清单签名算法不受支持")
    key_id = envelope.get("key_id")
    if not isinstance(key_id, str) or not key_id or len(key_id) > 128:
        raise ComplianceError("发布清单签名 key_id 无效")
    digest = envelope.get("manifest_sha256")
    if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ComplianceError("发布清单签名摘要格式无效")
    sig_b64 = envelope.get("signature")
    if not isinstance(sig_b64, str) or not sig_b64:
        raise ComplianceError("发布清单缺少签名内容")
    try:
        raw_sig = base64.b64decode(sig_b64.encode("ascii"), validate=True)
    except (UnicodeEncodeError, ValueError) as exc:
        raise ComplianceError("发布清单签名 Base64 解码失败") from exc
    if len(raw_sig) != 64:
        raise ComplianceError("Ed25519 签名长度必须为 64 字节")
    return envelope


def sign_manifest_bytes(manifest_bytes: bytes, private_key_pem: bytes | str | os.PathLike,
                        *, key_id: str = "default") -> bytes:
    """使用 Ed25519 私钥对 prebuilt-manifest.json 原始字节生成伴生签名。"""
    if not isinstance(manifest_bytes, (bytes, bytearray)):
        raise ComplianceError("待签名清单必须为字节串")
    if not isinstance(key_id, str) or not key_id or len(key_id) > 128:
        raise ComplianceError("签名 key_id 无效")
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    from cryptography.hazmat.primitives.serialization import load_pem_private_key

    key = load_pem_private_key(_load_pem_bytes(private_key_pem), password=None)
    if not isinstance(key, Ed25519PrivateKey):
        raise ComplianceError("签名私钥必须为 Ed25519 类型")
    data = bytes(manifest_bytes)
    sig = key.sign(data)
    envelope = {
        "schema_version": 1,
        "algorithm": "ed25519",
        "key_id": key_id,
        "manifest_sha256": hashlib.sha256(data).hexdigest(),
        "signature": base64.b64encode(sig).decode("ascii"),
    }
    return (json.dumps(envelope, indent=2, sort_keys=True) + "\n").encode("utf-8")


_ED25519_P = (1 << 255) - 19
_ED25519_L = (1 << 252) + 27742317777372353535851937790883648493
_ED25519_D = (-121665 * pow(121666, -1, _ED25519_P)) % _ED25519_P
_ED25519_I = pow(2, (_ED25519_P - 1) // 4, _ED25519_P)
_ED25519_BY = (4 * pow(5, -1, _ED25519_P)) % _ED25519_P
_ED25519_BX = 15112221349535400772501151409588531511454012693041857206046113283949847762202
_ED25519_B = (_ED25519_BX, _ED25519_BY, 1, (_ED25519_BX * _ED25519_BY) % _ED25519_P)
_ED25519_SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")


def _ed25519_point_add(p1: tuple[int, int, int, int],
                       p2: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    """RFC 8032 Section 5.1.4 扩展齐次坐标统一点加公式。"""
    p = _ED25519_P
    x1, y1, z1, t1 = p1
    x2, y2, z2, t2 = p2
    a = ((y1 - x1) * (y2 - x2)) % p
    b = ((y1 + x1) * (y2 + x2)) % p
    c = (2 * _ED25519_D * t1 * t2) % p
    d = (2 * z1 * z2) % p
    e = (b - a) % p
    f = (d - c) % p
    g = (d + c) % p
    h = (b + a) % p
    return ((e * f) % p, (g * h) % p, (f * g) % p, (e * h) % p)


def _ed25519_scalarmult(point: tuple[int, int, int, int], scalar: int) -> tuple[int, int, int, int]:
    """纯整数双倍-相加标量乘法。"""
    result = (0, 1, 1, 0)
    addend = point
    k = scalar
    while k > 0:
        if k & 1:
            result = _ed25519_point_add(result, addend)
        addend = _ed25519_point_add(addend, addend)
        k >>= 1
    return result


def _ed25519_decode_point(raw: bytes) -> tuple[int, int, int, int] | None:
    """严格按 RFC 8032 解码 32 字节压缩公钥或签名点 R。"""
    if len(raw) != 32:
        return None
    p = _ED25519_P
    y = int.from_bytes(raw, "little") & ((1 << 255) - 1)
    if y >= p:
        return None
    sign = raw[31] >> 7
    y2 = (y * y) % p
    u = (y2 - 1) % p
    v = (_ED25519_D * y2 + 1) % p
    v3 = (v * v * v) % p
    v7 = (v3 * v3 * v) % p
    x = (u * v3 * pow((u * v7) % p, (p - 5) // 8, p)) % p
    vx2 = (v * x * x) % p
    if vx2 == u:
        pass
    elif vx2 == (-u) % p:
        x = (x * _ED25519_I) % p
    else:
        return None
    if x == 0 and sign == 1:
        return None
    if (x & 1) != sign:
        x = (-x) % p
    return (x, y, 1, (x * y) % p)


def _ed25519_point_equal(p1: tuple[int, int, int, int],
                         p2: tuple[int, int, int, int]) -> bool:
    p = _ED25519_P
    return ((p1[0] * p2[2] - p2[0] * p1[2]) % p == 0
            and (p1[1] * p2[2] - p2[1] * p1[2]) % p == 0)


def _ed25519_extract_raw_public_key(pem_bytes: bytes) -> bytes | None:
    """从 PEM SubjectPublicKeyInfo 中严格提取 32 字节原始 Ed25519 公钥（容忍头尾注释行，拒绝多密钥块）。"""
    lines = [line.strip() for line in pem_bytes.splitlines() if line.strip()]
    begins = [i for i, line in enumerate(lines) if line == b"-----BEGIN PUBLIC KEY-----"]
    ends = [i for i, line in enumerate(lines) if line == b"-----END PUBLIC KEY-----"]
    if len(begins) != 1 or len(ends) != 1 or ends[0] <= begins[0] + 1:
        return None
    try:
        der = base64.b64decode(b"".join(lines[begins[0] + 1:ends[0]]), validate=True)
    except ValueError:
        return None
    if len(der) != 44 or not der.startswith(_ED25519_SPKI_PREFIX):
        return None
    return der[12:]


def _ed25519_verify_pure(pub_bytes: bytes, raw_sig: bytes, msg: bytes) -> bool:
    """纯 Python 标准库 RFC 8032 Ed25519 验签（兼容缺少 cryptography 且仅含 LibreSSL 的环境）。"""
    if len(pub_bytes) != 32 or len(raw_sig) != 64:
        return False
    a_pt = _ed25519_decode_point(pub_bytes)
    r_pt = _ed25519_decode_point(raw_sig[:32])
    s = int.from_bytes(raw_sig[32:], "little")
    if a_pt is None or r_pt is None or s >= _ED25519_L:
        return False
    identity = (0, 1, 1, 0)
    # 拒绝小阶扭点公钥与 R 点，杜绝全零/小阶伪造签名绕过。
    if (_ed25519_point_equal(_ed25519_scalarmult(a_pt, 8), identity)
            or _ed25519_point_equal(_ed25519_scalarmult(r_pt, 8), identity)):
        return False
    k = int.from_bytes(hashlib.sha512(raw_sig[:32] + pub_bytes + msg).digest(), "little") % _ED25519_L
    lhs = _ed25519_scalarmult(_ED25519_B, s)
    rhs = _ed25519_point_add(r_pt, _ed25519_scalarmult(a_pt, k))
    return _ed25519_point_equal(lhs, rhs)


def _verify_ed25519_pure_candidates(data: bytes, raw_sig: bytes,
                                    candidates: Sequence[bytes | str | os.PathLike]) -> bool:
    for item in candidates:
        try:
            pem_bytes = _load_pem_bytes(item)
        except Exception:
            continue
        raw_pub = _ed25519_extract_raw_public_key(pem_bytes)
        if raw_pub is None:
            continue
        if _ed25519_verify_pure(raw_pub, raw_sig, data):
            return True
    return False


def verify_manifest_signature(manifest_bytes: bytes, signature_bytes: bytes,
                              public_keys: Mapping[str, bytes | str] | Sequence[bytes | str] | bytes | str) -> dict:
    """验证 prebuilt-manifest.json 的 Ed25519 伴生签名与摘要一致性。"""
    data = bytes(manifest_bytes)
    envelope = _parse_sig_envelope(bytes(signature_bytes))
    actual_sha = hashlib.sha256(data).hexdigest()
    if envelope["manifest_sha256"] != actual_sha:
        raise ComplianceError("发布清单签名中的 SHA-256 与实际清单不匹配")
    raw_sig = base64.b64decode(envelope["signature"].encode("ascii"), validate=True)

    candidates: list[bytes | str | os.PathLike] = []
    if isinstance(public_keys, Mapping):
        matched = public_keys.get(envelope["key_id"])
        if matched is None:
            raise ComplianceError(f"未找到匹配的受信公钥 key_id={envelope['key_id']}")
        candidates = [matched]
    elif isinstance(public_keys, (bytes, bytearray, str, os.PathLike)):
        candidates = [public_keys]
    elif isinstance(public_keys, Sequence):
        candidates = list(public_keys)
    else:
        raise ComplianceError("受信公钥集合格式无效")
    if not candidates:
        raise ComplianceError("未提供任何受信 Ed25519 公钥")

    try:
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
        from cryptography.hazmat.primitives.serialization import load_pem_public_key
    except ImportError:
        if _verify_ed25519_pure_candidates(data, raw_sig, candidates):
            return envelope
        raise ComplianceError("发布清单 Ed25519 签名验证失败")

    for item in candidates:
        try:
            pub = load_pem_public_key(_load_pem_bytes(item))
        except Exception:
            continue
        if not isinstance(pub, Ed25519PublicKey):
            continue
        try:
            pub.verify(raw_sig, data)
            return envelope
        except InvalidSignature:
            continue
    raise ComplianceError("发布清单 Ed25519 签名验证失败")


def _replace_dir_atomic(staged_dir: Path, output: Path) -> None:
    """将同父目录已完成全部校验的暂存目录原子切换至最终发布目录，失败不毁坏原有发布。"""
    parent = output.parent
    if not output.exists():
        staged_dir.rename(output)
    else:
        backup = parent / f".{output.name}.bak-{os.urandom(6).hex()}"
        output.rename(backup)
        try:
            staged_dir.rename(output)
        except BaseException:
            if not output.exists() and backup.exists():
                with suppress(OSError):
                    backup.rename(output)
            raise
        shutil.rmtree(backup, ignore_errors=True)
    if os.name == "posix":
        with suppress(OSError):
            dir_fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(dir_fd)
            finally:
                os.close(dir_fd)


def pack_release(stage_dirs, output_dir, *, version=None, components=None, installer_img=None,
                 signing_key_pem=None, key_id="default", verify_cb=None):
    if not stage_dirs or set(stage_dirs) - ARCHIVE_NAMES.keys():
        raise ValueError("缺少暂存目录或包类型未知")
    if components is None:
        components = {}
    validate_components_manifest(components)
    if "native_metal" in components and "userland" not in stage_dirs:
        raise ComplianceError("声明 native_metal 必须提供用户态归档")
    output = Path(output_dir)
    if output.is_symlink():
        raise ValueError("发布目录禁止符号链接")
    if output.exists() and not output.is_dir():
        raise ValueError("发布目标已存在且不是目录")
    output.parent.mkdir(parents=True, exist_ok=True)
    output_resolved = output.resolve()
    for stage in stage_dirs.values():
        if output_resolved.is_relative_to(Path(stage).resolve()):
            raise ValueError("发布目录不能位于暂存树内")
    manifest = dict(format=MANIFEST_FORMAT, version=_version(version), components=components, archives={})
    sums = {}
    staging = Path(tempfile.mkdtemp(prefix=f".{output.name}.stage-", dir=output.parent))
    try:
        for kind, stage in sorted(stage_dirs.items()):
            name = ARCHIVE_NAMES[kind]
            if staging.resolve().is_relative_to(Path(stage).resolve()):
                raise ValueError("发布目录不能位于暂存树内")
            sums[name] = pack_archive(stage, staging / name, kind=kind)
            manifest["archives"][kind] = dict(filename=name, size=(staging / name).stat().st_size,
                                              sha256=sums[name])
            if kind == "kernel":
                manifest["archives"][kind]["wireless"] = measure_kernel(stage)
        if installer_img is not None:
            path = staging / INSTALLER_NAME
            shutil.copyfile(installer_img, path)
            sums[path.name] = file_sha256(path)
            manifest["installer"] = dict(filename=path.name, size=path.stat().st_size, sha256=sums[path.name])
        payload_bytes = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
        (staging / MANIFEST_NAME).write_bytes(payload_bytes)
        sums[MANIFEST_NAME] = file_sha256(staging / MANIFEST_NAME)
        sig_bytes = None
        if signing_key_pem is not None:
            sig_bytes = sign_manifest_bytes(payload_bytes, signing_key_pem, key_id=key_id)
            (staging / SIGNATURE_NAME).write_bytes(sig_bytes)
        atomic_write(staging / SUMS_NAME, "".join(f"{sums[n]}  {n}\n" for n in sorted(sums)).encode())
        if output.exists():
            if any(path.name not in sums for path in output.glob("*.tar.zst")) or (
                    installer_img is None and (output / INSTALLER_NAME).exists()) or (
                    sig_bytes is None and (output / SIGNATURE_NAME).exists()):
                raise ValueError("发布目录包含其他版本的多余产物")
        if verify_cb is not None:
            verify_cb(staging)
        _replace_dir_atomic(staging, output)
    finally:
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
    return manifest


def _parse_sums(data):
    sums = {}
    allowed = {MANIFEST_NAME, INSTALLER_NAME, *ARCHIVE_NAMES.values()}
    for line in data.decode("ascii").splitlines():
        digest, _, name = line.partition("  ")
        if name not in allowed or name in sums or not re.fullmatch("[0-9a-f]{64}", digest):
            raise ValueError("SHA-256 清单格式错误或文件重复")
        sums[name] = digest
    if MANIFEST_NAME not in sums:
        raise ValueError("缺少发布清单摘要")
    return sums


def _checked_manifest(path, sums):
    if path.is_symlink() or file_sha256(path) != sums[MANIFEST_NAME]:
        raise ValueError("发布清单 SHA-256 不匹配")
    manifest = json.loads(path.read_bytes())
    if not isinstance(manifest, dict):
        raise ComplianceError("发布清单必须为字典")
    validate_components_manifest(manifest.get("components", {}))
    version = manifest.get("version")
    if not isinstance(version, str) or not version or _version(version) != version:
        raise ValueError("发布清单版本为空或格式不符")
    if (manifest.get("format") != MANIFEST_FORMAT or not manifest.get("archives")
            or not isinstance(manifest["archives"], dict)):
        raise ValueError("发布清单格式无效")
    if "native_metal" in manifest.get("components", {}) and "userland" not in manifest["archives"]:
        raise ComplianceError("发布清单声明 native_metal 但缺少用户态归档")
    assets = {}
    for kind, entry in manifest["archives"].items():
        if kind not in ARCHIVE_NAMES:
            raise ValueError(f"未知包类型 {kind}")
        assets[ARCHIVE_NAMES[kind]] = entry
    if "installer" in manifest:
        assets[INSTALLER_NAME] = manifest["installer"]
    if set(sums) != {*assets, MANIFEST_NAME}:
        raise ValueError("两份发布清单的文件列表不一致")
    for name, entry in assets.items():
        if (not isinstance(entry, dict) or entry.get("filename") != name
                or entry.get("sha256") != sums[name]
                or type(entry.get("size")) is not int or entry["size"] < 0):
            raise ValueError(f"发布清单记录不一致 {name}")
    return manifest, assets


def _verify_release_files(root, *, online_update=False, public_keys=None, require_signature=False):
    for name in (SUMS_NAME, MANIFEST_NAME):
        path = root / name
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"发布清单缺失或类型无效 {name}")
    sums = _parse_sums((root / SUMS_NAME).read_bytes())
    manifest_path = root / MANIFEST_NAME
    manifest, assets = _checked_manifest(manifest_path, sums)
    sig_path = root / SIGNATURE_NAME
    if sig_path.exists() or sig_path.is_symlink():
        if sig_path.is_symlink() or not sig_path.is_file():
            raise ComplianceError(f"发布清单签名类型无效 {SIGNATURE_NAME}")
        sig_bytes = sig_path.read_bytes()
        manifest_bytes = manifest_path.read_bytes()
        if public_keys is not None:
            verify_manifest_signature(manifest_bytes, sig_bytes, public_keys)
        else:
            envelope = _parse_sig_envelope(sig_bytes)
            if envelope.get("manifest_sha256") and envelope["manifest_sha256"] != hashlib.sha256(manifest_bytes).hexdigest():
                raise ComplianceError("发布清单签名中的 SHA-256 与实际清单不匹配")
    elif require_signature:
        raise ComplianceError(f"缺少必需的发布清单签名 {SIGNATURE_NAME}")
    if require_signature and public_keys is None:
        raise ComplianceError("启用强制验签时必须提供受信 Ed25519 公钥")
    if online_update:
        # 两份清单仍须完整一致。只允许本地省略在线升级不会读取的产物、允许可选伴生签名文件，
        # 并忽略与在线更新三件套无关的普通残留断点文件（如首次安装中断遗留的 installer.img.partial）。
        required = {ARCHIVE_NAMES[k] for k in ("boot", "kernel", "userland")}
        non_ota_assets = set(assets) - required
        ignored_partials = {
            asset + suffix
            for asset in non_ota_assets
            for suffix in (".partial", ".chunks.partial", ".partial.chunks.json")
        }
        files = {
            p.name for p in root.iterdir()
            if not (p.name in ignored_partials and p.is_file() and not p.is_symlink())
        } - {SUMS_NAME, MANIFEST_NAME, SIGNATURE_NAME}
        if not required <= files <= assets.keys():
            raise ValueError("发布目录与清单不符或缺少必需归档")
    else:
        files = {p.name for p in root.iterdir() if p.name.lower().endswith(".tar.zst") or p.name == INSTALLER_NAME}
        if files != set(assets):
            raise ValueError("发布目录与清单不符")
    for name in sorted(files):
        entry = assets[name]
        path = root / name
        if (path.is_symlink() or not path.is_file() or path.stat().st_size != entry["size"]
                or file_sha256(path) != sums[name]):
            raise ValueError(f"{name} SHA-256 校验失败")
    return manifest


def verify_update_dir(release_dir, *, public_keys=None, require_signature=False):
    """校验 pad-update 本地目录内的所有文件，允许缺少安装镜像及主机工具。"""
    return _verify_release_files(Path(release_dir), online_update=True,
                                 public_keys=public_keys, require_signature=require_signature)


def verify_release_dir(release_dir, *, audit=True, public_keys=None, require_signature=False,
                       online_update: bool = False, require_all_packages: bool = False):
    root = Path(release_dir)
    manifest = _verify_release_files(
        root,
        online_update=online_update,
        public_keys=public_keys,
        require_signature=require_signature,
    )
    headers = []
    if audit:
        if "installer" in manifest and (not online_update or (root / INSTALLER_NAME).exists()):
            from tools.build_installer_img import inspect_installer_img
            inspect_installer_img(root / INSTALLER_NAME, action="install", expected_version=manifest["version"])
        for kind, entry in manifest["archives"].items():
            archive_file = root / entry["filename"]
            if online_update and kind not in ("boot", "kernel", "userland") and not archive_file.exists():
                continue
            if kind == "boot":
                with _audited(archive_file, kind) as (archive, members):
                    by_name = {m.name: m for m in members if m.isfile()}
                    if "kernel.macho.adt" not in by_name or "identity-offsets.json" not in by_name:
                        raise ComplianceError("启动包必须同时包含 kernel.macho.adt 与 identity-offsets.json")
                    adt_bytes = archive.extractfile(by_name["kernel.macho.adt"]).read()
                    offsets = json.loads(archive.extractfile(by_name["identity-offsets.json"]).read())
                    audit_adt_template(adt_bytes, offsets)
                    if "unixnu.toml" not in by_name:
                        raise ComplianceError("启动包缺少 unixnu.toml")
                    audit_boot_config(archive.extractfile(by_name["unixnu.toml"]).read().decode())
                    policy = by_name.get("root-policies.bin")
                    if not policy or not 32 <= policy.size <= root_policy.MAX_POLICY:
                        raise ComplianceError("启动包缺少有效根策略")
                    try:
                        objects = root_policy.inspect_bundle(archive.extractfile(policy).read(), signed_headers=headers)
                    except ValueError as exc:
                        raise ComplianceError(str(exc)) from exc
                    for name in root_policy.NAMES:
                        filename = name + ".vroot"
                        table, expected = by_name.get(filename), objects.get(filename)
                        if not table and not expected:
                            continue
                        if not table or not expected or table.size != expected[0]:
                            raise ComplianceError(f"{name} 根哈希表缺失、冗余或长度错误")
                        with archive.extractfile(table) as stream:
                            if stream_sha256(stream).digest() != expected[1]:
                                raise ComplianceError(f"{name} 根哈希表摘要错误")
            elif kind == "userland":
                with _audited(archive_file, kind) as (archive, members), tempfile.TemporaryDirectory() as tmp:
                    # Verify the archived modes and bytes, even on a host whose
                    # native filesystem does not preserve Unix execute bits.
                    from scripts import build_pad_companion as companion, build_pad_wifi_service as service
                    from scripts.stage_pad_dualmode import audio, is_legacy_companion_path, video
                    if any(is_legacy_companion_path(m.name.partition("/")[2]) for m in members
                           if m.name.startswith(("addon/", "pad-companion/"))):
                        raise ComplianceError("用户态归档包含旧版 PadCompanion.app")
                    addon = [m.name[6:] for m in members if m.isfile() and m.name.startswith("addon/")]
                    if len(addon) > 4096 or any(".." in name or len(name.encode()) >= 160 for name in addon):
                        raise ComplianceError("用户态归档中的插件不符合内核数量或路径限制")
                    needed = {"cdhashes.json", *("addon/" + rel for rel in WIFI_SUPPLICANT),
                              *(pkg + "/report.json" for pkg in BOARD_PACKAGES),
                              "pad-companion/" + companion.BINARY, "pad-companion/" + companion.PLIST,
                              *("wifi-service/" + path for path in (service.BINARY, *service.RESOURCES))}
                    pad_update_member = "pad-companion/" + companion.UPDATE_BIN
                    addon_diag_member = "addon/" + companion.DIAG_BIN
                    if require_all_packages:
                        needed.add(pad_update_member)
                        needed.add(addon_diag_member)
                    optional = {"pad-companion/" + path for path in companion.OPTIONAL_RESOURCES}
                    for member in members:
                        if member.name == addon_diag_member and (member.issym() or not member.isfile()):
                            raise ComplianceError(f"归档中的诊断脚本必须为普通文件 {member.name}")
                    needed.update(m.name for m in members if m.name in optional or m.name == addon_diag_member)
                    # 在解包前检查归档原始类型、权限。Windows 文件系统会丢失 Unix 执行位。
                    declared = manifest.get("components", {}).get("native_metal")
                    prefix, marker = "addon/" + METAL_BUNDLE, "addon/" + METAL_MARKER
                    metal = [m for m in members if m.name in (prefix, marker) or m.name.startswith(prefix + "/")]
                    if metal or declared is not None:
                        needed.update((marker, prefix + "/" + METAL_BINARY))
                        for member in metal:
                            if member.issym():
                                raise ComplianceError(f"NativeMetal 归档禁止链接 {member.name}")
                            if member.isfile():
                                needed.add(member.name)
                    for spec in (audio, video):
                        prefix = "addon/" + spec.BUNDLE_REL
                        if any(m.name == prefix or m.name.startswith(prefix + "/") for m in members):
                            needed.update("addon/" + name for name in (spec.BINARY, spec.PLIST, spec.SEAL))
                    baa_targets = {"addon/" + rel for rel in BAA_COMPAT_LIBS}
                    baa_members = [m for m in members if m.name in baa_targets]
                    if baa_members:
                        for member in baa_members:
                            if member.issym() or not member.isfile():
                                raise ComplianceError(f"兼容动态库归档禁止链接或特殊文件 {member.name}")
                        needed.update(baa_targets)
                    selected = {m.name: m for m in members if m.isfile() and m.name in needed}
                    if selected.keys() != needed:
                        raise ComplianceError("正式用户态归档缺少必需文件 " + ", ".join(sorted(needed - selected.keys())))
                    if not selected["addon/" + WIFI_SUPPLICANT[0]].mode & 0o111:
                        raise ComplianceError("归档中的无线认证程序缺少可执行权限")
                    if not selected["pad-companion/" + companion.BINARY].mode & 0o111:
                        raise ComplianceError("归档中的 pad-companion 缺少可执行权限")
                    if pad_update_member in selected and not selected[pad_update_member].mode & 0o111:
                        raise ComplianceError("归档中的 pad-update 缺少可执行权限")
                    if addon_diag_member in selected and not selected[addon_diag_member].mode & 0o111:
                        raise ComplianceError("归档中的 pad-diag.sh 缺少可执行权限")
                    if baa_members:
                        for rel in BAA_COMPAT_LIBS:
                            if not selected["addon/" + rel].mode & 0o111:
                                raise ComplianceError(f"归档中的兼容动态库缺少可执行权限 addon/{rel}")
                    for name, member in selected.items():
                        if "/Contents/MacOS/" in name and member.mode != 0o755:
                            raise ComplianceError(f"归档中的媒体插件可执行权限错误 {name}")
                        dest = Path(tmp) / name
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        with archive.extractfile(member) as source, dest.open("wb") as out:
                            shutil.copyfileobj(source, out)
                        if os.name != "nt":
                            dest.chmod(member.mode & 0o755)
                    require_board_userland(tmp)
                    if metal or declared is not None:
                        measured = verify_native_metal_bundle(
                            Path(tmp) / "addon", publish_marker=Path(tmp) / marker,
                            **native_metal_expectations(required=False))
                        hashes = json.loads((Path(tmp) / "cdhashes.json").read_bytes())
                        if measured["cdhash"] not in {h.lower() for h in hashes}:
                            raise ComplianceError("NativeMetal 的 CDHash 未收录在 cdhashes.json 中")
                        if declared is not None and measured != declared:
                            raise ComplianceError("发布清单 native_metal 与用户态归档实测组件不一致")
            elif kind != "kernel":
                audit_prebuilt_archive(archive_file, kind=kind)
        if "kernel" in manifest["archives"]:
            # Audit wireless identity and the policy anchors in one opened archive.
            kernel = manifest["archives"]["kernel"]
            kernel_file = root / kernel["filename"]
            with _audited(kernel_file, "kernel") as (archive, members):
                native = [m for m in members if m.isfile() and PurePosixPath(m.name).name.startswith("mach.")]
                if len(native) != 1:
                    raise ComplianceError("归档需要唯一的 mach.* 目标内核")
                with archive.extractfile(native[0]) as stream:
                    if wifi_kernel_identity(stream) != kernel.get("wireless"):
                        raise ComplianceError("无线内核能力或原生内核摘要与清单不匹配")
                if headers:
                    try:
                        with archive.extractfile(native[0]) as stream:
                            root_policy.verify_kernel(headers, stream)
                    except ValueError as exc:
                        raise ComplianceError(str(exc)) from exc
    return manifest


class _StripCrossOriginAuthRedirect(urllib.request.HTTPRedirectHandler):
    """跨域重定向至对象存储 CDN 时主动剥离 Authorization 头，并强制拒绝 HTTPS->HTTP 降级。"""

    def __init__(self, *, allow_loopback_http: bool = True):
        super().__init__()
        self._allow_loopback_http = allow_loopback_http

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        old_parts = urllib.parse.urlsplit(req.full_url)
        new_parts = urllib.parse.urlsplit(newurl)
        if new_parts.scheme.lower() not in ("http", "https"):
            raise ValueError(f"拒绝重定向至不支持的协议: {newurl}")
        if (old_parts.scheme.lower() == "https" and new_parts.scheme.lower() != "https"
                and not (self._allow_loopback_http and new_parts.hostname in ("127.0.0.1", "::1"))):
            raise ValueError(f"拒绝从 HTTPS 重定向降级到 {new_parts.scheme.upper()}: {newurl}")
        new_req = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new_req is not None:
            if (old_parts.scheme.lower(), old_parts.netloc.lower()) != (
                new_parts.scheme.lower(),
                new_parts.netloc.lower(),
            ):
                new_req.headers.pop("Authorization", None)
                new_req.unredirected_hdrs.pop("Authorization", None)
        return new_req


def _parse_github_release_repo(release_base: str) -> tuple[str, str] | None:
    parsed = urllib.parse.urlsplit(release_base.rstrip("/"))
    if parsed.scheme != "https" or parsed.hostname != "github.com":
        return None
    m = re.fullmatch(r"/([A-Za-z0-9._-]+)/([A-Za-z0-9._-]+)/releases/download", parsed.path)
    return (m.group(1), m.group(2)) if m else None


def _resolve_github_token() -> str | None:
    for env_key in ("GITHUB_TOKEN", "GH_TOKEN"):
        val = os.environ.get(env_key, "").strip()
        if val and not any(c.isspace() for c in val):
            return val
    if shutil.which("gh"):
        try:
            proc = subprocess.run(
                ["gh", "auth", "token"],
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
            val = proc.stdout.strip()
            if proc.returncode == 0 and val and not any(c.isspace() for c in val):
                return val
        except (OSError, subprocess.SubprocessError):
            pass
    if shutil.which("git"):
        env = dict(os.environ, GIT_TERMINAL_PROMPT="0", GCM_INTERACTIVE="never")
        try:
            proc = subprocess.run(
                ["git", "credential", "fill"],
                input="protocol=https\nhost=github.com\n\n",
                capture_output=True,
                text=True,
                timeout=5,
                env=env,
                check=False,
            )
            if proc.returncode == 0:
                for line in proc.stdout.splitlines():
                    key, sep, val = line.partition("=")
                    val = val.strip()
                    if sep and key == "password" and val and not any(c.isspace() for c in val):
                        return val
        except (OSError, subprocess.SubprocessError):
            pass
    return None


def _build_github_api_opener(proxy=None):
    if proxy == "direct" or proxy == "":
        return urllib.request.build_opener(
            urllib.request.ProxyHandler({}),
            _StripCrossOriginAuthRedirect(allow_loopback_http=False),
        )
    proxies = {"http": proxy, "https": proxy} if proxy else None
    return urllib.request.build_opener(
        urllib.request.ProxyHandler(proxies),
        _StripCrossOriginAuthRedirect(allow_loopback_http=False),
    )


def _is_retryable_download_error(exc: BaseException) -> bool:
    """判断下载过程中的异常是否属于可安全重试的瞬时网络或服务端波动（排除本地磁盘错误）。"""
    if isinstance(exc, urllib.error.HTTPError):
        return exc.code in (408, 425, 429) or 500 <= exc.code < 600
    if isinstance(exc, urllib.error.URLError):
        return not isinstance(exc.reason, ValueError)
    if isinstance(exc, (http.client.HTTPException, TimeoutError, ConnectionError, ssl.SSLError)):
        return True
    if isinstance(exc, OSError):
        return exc.errno not in (
            _errno.ENOSPC, _errno.EDQUOT, _errno.EROFS,
            _errno.EACCES, _errno.EPERM, _errno.EISDIR,
            _errno.EIO, _errno.EFBIG, _errno.ENAMETOOLONG,
        )
    return False


def _format_retry_reason(exc: BaseException) -> str:
    if isinstance(exc, urllib.error.HTTPError):
        return f"HTTP {exc.code}"
    if isinstance(exc, urllib.error.URLError):
        return str(exc.reason or exc)[:120]
    text = str(exc).strip()
    return (text or exc.__class__.__name__)[:120]


def _retry_delay(base_delay: float, attempt: int, *, cap: float = 12.0) -> float:
    base = max(0.0, float(base_delay))
    if base <= 0.0:
        return 0.0
    return min(cap, base * (2.0 ** max(0, attempt)))


def _load_parallel_chunk_state(meta_path: Path, *, url: str, total_size: int, step: int, digest: str) -> set[int]:
    if not meta_path.is_file() or meta_path.is_symlink():
        return set()
    try:
        data = json.loads(meta_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return set()
    if (not isinstance(data, dict)
            or data.get("url") != url
            or data.get("total_size") != total_size
            or data.get("step") != step
            or data.get("digest") != digest):
        return set()
    done = data.get("done")
    if not isinstance(done, list):
        return set()
    return {int(x) for x in done if isinstance(x, int) and 0 <= x < total_size}


def _save_parallel_chunk_state(meta_path: Path, *, url: str, total_size: int, step: int, digest: str, done_starts: set[int]) -> None:
    payload = {
        "url": url,
        "total_size": total_size,
        "step": step,
        "digest": digest,
        "done": sorted(done_starts),
    }
    try:
        atomic_write(meta_path, (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8"))
    except OSError:
        pass


def download_file_parallel(
    url: str,
    dest: str | Path,
    *,
    digest: str,
    size: int | None = None,
    opener=None,
    proxy: str | None = None,
    workers: int = 4,
    chunk_bytes: int = 4 << 20,
    min_parallel_bytes: int = 8 << 20,
    timeout: int = 60,
    progress_cb=None,
    retry_cb=None,
    max_retries: int = 8,
    retry_base_delay: float = 1.0,
    extra_headers: dict[str, str] | None = None,
) -> Path:
    """多路 HTTP Range 并发分块下载器，支持分块级自动重试与持久化断点续传。"""
    from .apple_inputs import build_url_opener, record_http_date_header

    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme.lower() not in ("http", "https") or not parsed.netloc:
        raise ValueError("下载地址必须使用 HTTP(S)")
    if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest.lower()):
        raise ValueError("缺少有效的 64 位 SHA-256 期望摘要")
    digest = digest.lower()
    if size is not None and (type(size) is not int or size <= 0):
        raise ValueError("声明文件大小无效")
    retries = max(0, int(max_retries))
    dest_path = Path(dest)
    partial = dest_path.with_name(dest_path.name + ".partial")
    parallel_partial = dest_path.with_name(dest_path.name + ".chunks.partial")
    meta_path = dest_path.with_name(dest_path.name + ".partial.chunks.json")
    if (dest_path.is_symlink() or partial.is_symlink() or parallel_partial.is_symlink() or meta_path.is_symlink()
            or (partial.exists() and partial.stat().st_nlink > 1)
            or (parallel_partial.exists() and parallel_partial.stat().st_nlink > 1)):
        raise ValueError("下载目标禁止链接")
    dest_path.parent.mkdir(parents=True, exist_ok=True)
    if dest_path.is_file() and file_sha256(dest_path) == digest and (size is None or dest_path.stat().st_size == size):
        meta_path.unlink(missing_ok=True)
        parallel_partial.unlink(missing_ok=True)
        partial.unlink(missing_ok=True)
        if progress_cb and size is not None:
            progress_cb(dest_path.name, size, size)
        return dest_path

    active_opener = opener if opener is not None else build_url_opener(proxy)
    base_headers = {"Accept-Encoding": "identity", "User-Agent": "oneplus-pad-pro-macos"}
    if extra_headers:
        base_headers.update(extra_headers)

    def _stream_single() -> Path:
        digest_reset_used = False
        attempt = 0
        # 避免单流误把旧版并发预分配 .partial 当成顺序前缀续传
        if (partial.is_file() and meta_path.is_file() and not parallel_partial.exists()
                and size is not None and partial.stat().st_size == size
                and file_sha256(partial) != digest):
            partial.unlink(missing_ok=True)
            meta_path.unlink(missing_ok=True)
        while True:
            offset = partial.stat().st_size if partial.is_file() else 0
            if size is not None and offset == size:
                if file_sha256(partial) == digest:
                    meta_path.unlink(missing_ok=True)
                    parallel_partial.unlink(missing_ok=True)
                    partial.replace(dest_path)
                    if progress_cb:
                        progress_cb(dest_path.name, size, size)
                    return dest_path
                partial.unlink(missing_ok=True)
                offset = 0
            elif size is not None and offset > size:
                partial.unlink(missing_ok=True)
                offset = 0
            if offset > 0 and progress_cb and size is not None:
                progress_cb(dest_path.name, offset, size)
            hdrs = dict(base_headers)
            if offset:
                hdrs["Range"] = f"bytes={offset}-"
            req = urllib.request.Request(url, headers=hdrs)
            try:
                with active_opener.open(req, timeout=timeout) as reply:
                    record_http_date_header(reply.headers.get("Date"))
                    if reply.status == 200:
                        offset = 0
                    elif reply.status == 206 and offset:
                        content_range = reply.headers.get("Content-Range", "")
                        if size is not None and content_range != f"bytes {offset}-{size - 1}/{size}":
                            raise ValueError(f"{dest_path.name} 续传响应范围无效")
                    else:
                        raise ValueError(f"下载响应无效: HTTP {reply.status}")
                    done = offset
                    limit = size
                    with partial.open("ab" if offset else "wb") as stream:
                        while block := reply.read(256 << 10):
                            done += len(block)
                            if limit is not None and done > limit:
                                raise ValueError(f"{dest_path.name} 超过清单大小")
                            stream.write(block)
                            if progress_cb:
                                progress_cb(dest_path.name, done, limit)
                if size is not None and done != size:
                    raise http.client.IncompleteRead(b"", size - done)
                if file_sha256(partial) != digest:
                    partial.unlink(missing_ok=True)
                    if not digest_reset_used:
                        digest_reset_used = True
                        if retry_cb:
                            retry_cb(dest_path.name, 1, retries, 0.0, "SHA-256 校验失败，重新下载")
                        continue
                    raise ValueError(f"{dest_path.name} SHA-256 校验失败")
                meta_path.unlink(missing_ok=True)
                parallel_partial.unlink(missing_ok=True)
                partial.replace(dest_path)
                return dest_path
            except Exception as exc:
                if isinstance(exc, urllib.error.HTTPError):
                    exc.close()
                    if exc.code == 416 and offset:
                        if size is not None and offset == size and file_sha256(partial) == digest:
                            meta_path.unlink(missing_ok=True)
                            parallel_partial.unlink(missing_ok=True)
                            partial.replace(dest_path)
                            return dest_path
                        partial.unlink(missing_ok=True)
                        if attempt < retries:
                            attempt += 1
                            delay = _retry_delay(retry_base_delay, attempt - 1)
                            if retry_cb:
                                retry_cb(dest_path.name, attempt, retries, delay, "HTTP 416，重置断点")
                            if delay > 0:
                                time.sleep(delay)
                            continue
                if _is_retryable_download_error(exc) and attempt < retries:
                    attempt += 1
                    delay = _retry_delay(retry_base_delay, attempt - 1)
                    if retry_cb:
                        retry_cb(dest_path.name, attempt, retries, delay, _format_retry_reason(exc))
                    if delay > 0:
                        time.sleep(delay)
                    continue
                raise

    effective_workers = max(1, int(workers))
    if effective_workers <= 1:
        return _stream_single()

    total_size = size
    accepts_ranges = False
    has_saved_chunks = False
    step_probe = max(64 << 10, int(chunk_bytes))
    saved_src = parallel_partial if parallel_partial.is_file() else (partial if partial.is_file() else None)
    if saved_src is not None and meta_path.is_file() and not meta_path.is_symlink():
        probe_size = size if size is not None else saved_src.stat().st_size
        if probe_size > 0 and saved_src.stat().st_size == probe_size:
            has_saved_chunks = bool(_load_parallel_chunk_state(
                meta_path, url=url, total_size=probe_size,
                step=step_probe, digest=digest,
            ))
    head_err = None
    for head_attempt in range(min(3, retries + 1)):
        try:
            head_req = urllib.request.Request(url, headers=dict(base_headers), method="HEAD")
            with active_opener.open(head_req, timeout=timeout) as head_resp:
                record_http_date_header(head_resp.headers.get("Date"))
                accept_hdr = (head_resp.headers.get("Accept-Ranges") or "").lower()
                cl_hdr = (head_resp.headers.get("Content-Length") or "").strip()
                if "bytes" in accept_hdr and cl_hdr.isdecimal():
                    probed_size = int(cl_hdr)
                    if size is None or probed_size == size:
                        total_size = probed_size
                        accepts_ranges = probed_size >= max(1, int(min_parallel_bytes))
            head_err = None
            break
        except (OSError, ValueError, urllib.error.URLError, http.client.HTTPException, ssl.SSLError) as exc:
            head_err = exc
            if isinstance(exc, urllib.error.HTTPError):
                exc.close()
            if _is_retryable_download_error(exc) and head_attempt + 1 < min(3, retries + 1):
                delay = _retry_delay(retry_base_delay, head_attempt)
                if delay > 0:
                    time.sleep(delay)
                continue
            break

    if not accepts_ranges or total_size is None or total_size <= 0:
        if has_saved_chunks and head_err is not None and _is_retryable_download_error(head_err):
            # 保留已下载的有效分块断点，不因瞬时 HEAD 探测抖动退回单流销毁进度
            raise head_err
        return _stream_single()

    step = max(64 << 10, int(chunk_bytes))
    ranges = [(start, min(total_size - 1, start + step - 1)) for start in range(0, total_size, step)]
    if len(ranges) <= 1:
        return _stream_single()

    for digest_attempt in range(2):
        done_starts: set[int] = set()
        # 兼容迁移上一版本保存在 .partial 的预分配分块断点，运行期严格隔离到 .chunks.partial
        if (digest_attempt == 0 and not parallel_partial.exists()
                and partial.is_file() and partial.stat().st_size == total_size
                and meta_path.is_file()):
            legacy_done = _load_parallel_chunk_state(
                meta_path, url=url, total_size=total_size, step=step, digest=digest
            )
            if legacy_done:
                partial.replace(parallel_partial)
                done_starts = legacy_done
        if parallel_partial.is_file() and parallel_partial.stat().st_size == total_size:
            if not done_starts:
                done_starts = _load_parallel_chunk_state(
                    meta_path, url=url, total_size=total_size, step=step, digest=digest
                )
        else:
            meta_path.unlink(missing_ok=True)
            with parallel_partial.open("wb") as init_f:
                init_f.truncate(total_size)

        lock = threading.Lock()
        done_total = sum(min(total_size - 1, s + step - 1) - s + 1 for s in done_starts if s < total_size)
        if done_total > 0 and progress_cb:
            progress_cb(dest_path.name, done_total, total_size)

        pending_ranges = [span for span in ranges if span[0] not in done_starts]

        def _download_range(span: tuple[int, int]) -> None:
            nonlocal done_total
            start, end = span
            expected_len = end - start + 1
            for attempt in range(retries + 1):
                hdrs = dict(base_headers)
                hdrs["Range"] = f"bytes={start}-{end}"
                req = urllib.request.Request(url, headers=hdrs)
                try:
                    with active_opener.open(req, timeout=timeout) as reply:
                        record_http_date_header(reply.headers.get("Date"))
                        if reply.status != 206:
                            raise ValueError(f"并发分块下载未返回 206: HTTP {reply.status}")
                        want_cr = f"bytes {start}-{end}/{total_size}"
                        if reply.headers.get("Content-Range") != want_cr:
                            raise ValueError(f"并发分块 Content-Range 不匹配: {reply.headers.get('Content-Range')!r}")
                        buf = bytearray()
                        while block := reply.read(min(256 << 10, expected_len - len(buf) + 1)):
                            buf.extend(block)
                            if len(buf) > expected_len:
                                raise ValueError(f"{dest_path.name} 分块返回超长")
                        if len(buf) != expected_len:
                            raise http.client.IncompleteRead(bytes(buf), expected_len - len(buf))
                    with lock:
                        with parallel_partial.open("r+b") as out_f:
                            out_f.seek(start)
                            out_f.write(buf)
                        done_starts.add(start)
                        _save_parallel_chunk_state(
                            meta_path, url=url, total_size=total_size, step=step, digest=digest, done_starts=done_starts
                        )
                        done_total += expected_len
                        if progress_cb:
                            progress_cb(dest_path.name, done_total, total_size)
                    return
                except Exception as exc:
                    if isinstance(exc, urllib.error.HTTPError):
                        exc.close()
                    if _is_retryable_download_error(exc) and attempt < retries:
                        delay = _retry_delay(retry_base_delay, attempt)
                        if retry_cb:
                            retry_cb(dest_path.name, attempt + 1, retries, delay, _format_retry_reason(exc))
                        if delay > 0:
                            time.sleep(delay)
                        continue
                    raise

        if pending_ranges:
            with ThreadPoolExecutor(max_workers=min(effective_workers, len(pending_ranges))) as pool:
                list(pool.map(_download_range, pending_ranges))

        if parallel_partial.stat().st_size != total_size:
            parallel_partial.unlink(missing_ok=True)
            meta_path.unlink(missing_ok=True)
            if digest_attempt == 0:
                if retry_cb:
                    retry_cb(dest_path.name, 1, retries, 0.0, "并发下载总长度不符，重新下载")
                continue
            raise ValueError(f"{dest_path.name} 并发下载总长度不符")
        if file_sha256(parallel_partial) != digest:
            parallel_partial.unlink(missing_ok=True)
            meta_path.unlink(missing_ok=True)
            if digest_attempt == 0:
                if retry_cb:
                    retry_cb(dest_path.name, 1, retries, 0.0, "SHA-256 校验失败，重新下载")
                continue
            raise ValueError(f"{dest_path.name} SHA-256 校验失败")
        meta_path.unlink(missing_ok=True)
        partial.unlink(missing_ok=True)
        parallel_partial.replace(dest_path)
        return dest_path
    raise ValueError(f"{dest_path.name} SHA-256 校验失败")


def download_release(cache_dir, *, version=None, release_base=DEFAULT_RELEASE_BASE,
                     assets=None, proxy=None, timeout=60, progress_cb=None,
                     retry_cb=None, max_retries=8, retry_base_delay=1.0,
                     parallel_workers=1, parallel_chunk_bytes=4 << 20,
                     parallel_min_bytes=8 << 20, public_keys=None,
                     require_signature=False):
    from .apple_inputs import build_url_opener, record_http_date_header

    root = Path(cache_dir)
    root.mkdir(parents=True, exist_ok=True)
    version = _version(version)
    base = f"{release_base.rstrip('/')}/v{version}/"
    if urllib.parse.urlsplit(base).scheme not in ("http", "https"):
        raise ValueError("发布地址必须使用 HTTP(S)")
    retries = max(0, int(max_retries))
    opener = build_url_opener(proxy)
    api_assets: dict[str, str] | None = None
    api_token: str | None = None

    def make_request(name, extra_headers=None):
        headers = {"Accept-Encoding": "identity", "User-Agent": "oneplus-pad-pro-macos"}
        if extra_headers:
            headers.update(extra_headers)
        if api_assets is not None:
            url = api_assets.get(name)
            if not url:
                raise ValueError(f"发布中没有 {name}")
            headers["Authorization"] = f"Bearer {api_token}"
            headers["Accept"] = "application/octet-stream"
            return urllib.request.Request(url, headers=headers)
        return urllib.request.Request(base + name, headers=headers)

    def _open_small_with_retry(name: str, active_opener, *, max_len: int = 65536) -> bytes:
        for attempt in range(retries + 1):
            try:
                with active_opener.open(make_request(name), timeout=timeout) as response:
                    record_http_date_header(response.headers.get("Date"))
                    if response.status != 200:
                        raise ValueError("摘要下载失败")
                    cl_hdr = (response.headers.get("Content-Length") or "").strip()
                    data = response.read(max_len + 1)
                if len(data) > max_len:
                    raise ValueError("摘要文件过大")
                if cl_hdr.isdecimal() and len(data) != int(cl_hdr):
                    raise http.client.IncompleteRead(data, int(cl_hdr) - len(data))
                return data
            except Exception as exc:
                if isinstance(exc, urllib.error.HTTPError):
                    exc.close()
                if _is_retryable_download_error(exc) and attempt < retries:
                    delay = _retry_delay(retry_base_delay, attempt)
                    if retry_cb:
                        retry_cb(name, attempt + 1, retries, delay, _format_retry_reason(exc))
                    if delay > 0:
                        time.sleep(delay)
                    continue
                raise

    def fetch(name, digest, size=None):
        dest = root / name
        partial = root / (name + ".partial")
        parallel_partial = root / (name + ".chunks.partial")
        chunks_meta = root / (name + ".partial.chunks.json")
        if (dest.is_symlink() or partial.is_symlink() or parallel_partial.is_symlink() or chunks_meta.is_symlink()
                or (partial.exists() and partial.stat().st_nlink > 1)
                or (parallel_partial.exists() and parallel_partial.stat().st_nlink > 1)):
            raise ValueError("下载目标禁止链接")
        if dest.is_file() and file_sha256(dest) == digest and (size is None or dest.stat().st_size == size):
            chunks_meta.unlink(missing_ok=True)
            parallel_partial.unlink(missing_ok=True)
            partial.unlink(missing_ok=True)
            if progress_cb and size is not None:
                progress_cb(name, size, size)
            return dest
        offset = partial.stat().st_size if partial.is_file() else 0
        has_chunk_resume = (
            parallel_workers > 1
            and size is not None
            and api_assets is None
            and chunks_meta.is_file()
            and (
                (parallel_partial.is_file() and parallel_partial.stat().st_size == size)
                or (partial.is_file() and offset == size)
            )
        )
        if has_chunk_resume or (offset == 0 and parallel_workers > 1 and size is not None and api_assets is None):
            return download_file_parallel(
                base + name,
                dest,
                digest=digest,
                size=size,
                opener=opener,
                workers=parallel_workers,
                chunk_bytes=parallel_chunk_bytes,
                min_parallel_bytes=parallel_min_bytes,
                timeout=timeout,
                progress_cb=progress_cb,
                retry_cb=retry_cb,
                max_retries=retries,
                retry_base_delay=retry_base_delay,
            )
        # 若先前存在并发分块预分配的旧版 .partial 且本次退回单流下载，先清理防互污染。
        if (partial.is_file() and chunks_meta.is_file() and not parallel_partial.exists()
                and size is not None and offset == size and file_sha256(partial) != digest):
            partial.unlink(missing_ok=True)
            chunks_meta.unlink(missing_ok=True)
        def _commit_serial_partial():
            chunks_meta.unlink(missing_ok=True)
            parallel_partial.unlink(missing_ok=True)
            partial.replace(dest)

        digest_reset_used = False
        attempt = 0
        while True:
            offset = partial.stat().st_size if partial.is_file() else 0
            if offset and size is None and file_sha256(partial) == digest:
                _commit_serial_partial()
                return dest
            if size is not None and offset >= size:
                if offset == size and file_sha256(partial) == digest:
                    _commit_serial_partial()
                    if progress_cb and name != MANIFEST_NAME:
                        progress_cb(name, size, size)
                    return dest
                partial.unlink(missing_ok=True)
                offset = 0
            if offset > 0 and progress_cb and size is not None and name != MANIFEST_NAME:
                progress_cb(name, offset, size)
            extra = {"Range": f"bytes={offset}-"} if offset else None
            try:
                with opener.open(make_request(name, extra), timeout=timeout) as reply:
                    record_http_date_header(reply.headers.get("Date"))
                    if reply.status == 200:
                        offset = 0
                    elif reply.status == 206 and offset:
                        header = reply.headers.get("Content-Range", "")
                        if size is None:
                            total = header.rpartition("/")[2]
                            if not total.isdecimal() or int(total) > 4 << 20:
                                raise ValueError("清单续传大小无效")
                            size = int(total)
                        if (offset >= size or header != f"bytes {offset}-{size - 1}/{size}"
                                or reply.headers.get("Content-Length") != str(size - offset)):
                            raise ValueError("续传响应范围无效")
                    else:
                        raise ValueError("下载响应无效")
                    done = offset
                    report_size = None if name == MANIFEST_NAME else size
                    with partial.open("ab" if offset else "wb") as stream:
                        while block := reply.read(256 << 10):
                            done += len(block)
                            if done > (size if size is not None else 4 << 20):
                                raise ValueError(f"{name} 超过清单大小")
                            stream.write(block)
                            if progress_cb:
                                progress_cb(name, done, report_size)
                if size is not None and done != size:
                    raise http.client.IncompleteRead(b"", size - done)
                if file_sha256(partial) != digest:
                    partial.unlink(missing_ok=True)
                    if not digest_reset_used:
                        digest_reset_used = True
                        if retry_cb:
                            retry_cb(name, 1, retries, 0.0, "SHA-256 校验失败，重新下载")
                        continue
                    raise ValueError(f"{name} SHA-256 校验失败")
                _commit_serial_partial()
                return dest
            except Exception as exc:
                if isinstance(exc, urllib.error.HTTPError):
                    exc.close()
                    if exc.code == 416 and offset:
                        if size is not None and offset == size and file_sha256(partial) == digest:
                            _commit_serial_partial()
                            return dest
                        partial.unlink(missing_ok=True)
                        if attempt < retries:
                            attempt += 1
                            delay = _retry_delay(retry_base_delay, attempt - 1)
                            if retry_cb:
                                retry_cb(name, attempt, retries, delay, "HTTP 416，重置断点")
                            if delay > 0:
                                time.sleep(delay)
                            continue
                if _is_retryable_download_error(exc) and attempt < retries:
                    attempt += 1
                    delay = _retry_delay(retry_base_delay, attempt - 1)
                    if retry_cb:
                        retry_cb(name, attempt, retries, delay, _format_retry_reason(exc))
                    if delay > 0:
                        time.sleep(delay)
                    continue
                raise

    # SHA256SUMS 是发布入口，必须由可信发布源提供；私有 GitHub 仓库未公开时自动尝试复用本机 Git 凭据。
    try:
        raw = _open_small_with_retry(SUMS_NAME, opener, max_len=65536)
    except urllib.error.HTTPError as err:
        gh_repo = _parse_github_release_repo(release_base) if err.code in (401, 403, 404) else None
        token = _resolve_github_token() if gh_repo else None
        if not gh_repo or not token:
            raise
        api_opener = _build_github_api_opener(proxy)
        meta_url = f"https://api.github.com/repos/{gh_repo[0]}/{gh_repo[1]}/releases/tags/v{version}"
        release_meta = None
        for attempt in range(retries + 1):
            meta_req = urllib.request.Request(
                meta_url,
                headers={
                    "Authorization": f"Bearer {token}",
                    "Accept": "application/vnd.github+json",
                    "User-Agent": "oneplus-pad-pro-macos",
                },
            )
            try:
                with api_opener.open(meta_req, timeout=timeout) as meta_resp:
                    record_http_date_header(meta_resp.headers.get("Date"))
                    release_meta = json.loads(meta_resp.read(1 << 20))
                break
            except Exception as meta_exc:
                if isinstance(meta_exc, urllib.error.HTTPError):
                    meta_exc.close()
                if _is_retryable_download_error(meta_exc) and attempt < retries:
                    delay = _retry_delay(retry_base_delay, attempt)
                    if retry_cb:
                        retry_cb("release-metadata", attempt + 1, retries, delay, _format_retry_reason(meta_exc))
                    if delay > 0:
                        time.sleep(delay)
                    continue
                raise
        assets_list = release_meta.get("assets") if isinstance(release_meta, dict) else None
        if not isinstance(assets_list, list):
            raise ValueError("GitHub 发布元数据无效") from err
        api_assets = {
            item["name"]: item["url"]
            for item in assets_list
            if isinstance(item, dict)
            and isinstance(item.get("name"), str)
            and isinstance(item.get("url"), str)
            and item["url"].startswith("https://api.github.com/")
        }
        api_token = token
        opener = api_opener
        raw = _open_small_with_retry(SUMS_NAME, opener, max_len=65536)
    sums = _parse_sums(raw)
    existing_manifest = root / MANIFEST_NAME
    prev_manifest_sha = (
        file_sha256(existing_manifest)
        if existing_manifest.is_file() and not existing_manifest.is_symlink()
        else None
    )
    manifest_path = fetch(MANIFEST_NAME, sums[MANIFEST_NAME])
    manifest, entries = _checked_manifest(manifest_path, sums)
    if require_signature and public_keys is None:
        raise ComplianceError("启用强制验签时必须提供受信 Ed25519 公钥")
    if public_keys is not None or require_signature:
        sig_bytes = None
        if api_assets is not None and SIGNATURE_NAME not in api_assets:
            sig_bytes = None
        else:
            try:
                sig_bytes = _open_small_with_retry(SIGNATURE_NAME, opener, max_len=16384)
            except urllib.error.HTTPError as sig_err:
                if sig_err.code == 404 and not require_signature:
                    sig_bytes = None
                else:
                    raise ComplianceError(f"下载发布清单签名失败 HTTP {sig_err.code}") from sig_err
        if sig_bytes is None:
            if require_signature:
                raise ComplianceError(f"远端发布缺少必需的签名文件 {SIGNATURE_NAME}")
            # 远端无签名文件时主动清理缓存旧签名，避免残留旧版 .sig 干扰后续本地核验。
            (root / SIGNATURE_NAME).unlink(missing_ok=True)
        else:
            verify_manifest_signature(manifest_path.read_bytes(), sig_bytes, public_keys)
            atomic_write(root / SIGNATURE_NAME, sig_bytes)
    else:
        sig_path = root / SIGNATURE_NAME
        if sig_path.exists() or sig_path.is_symlink():
            stale = prev_manifest_sha != sums[MANIFEST_NAME]
            if not stale and sig_path.is_file() and not sig_path.is_symlink():
                try:
                    env = _parse_sig_envelope(sig_path.read_bytes())
                    stale = env.get("manifest_sha256") != sums[MANIFEST_NAME]
                except Exception:
                    stale = True
            else:
                stale = True
            if stale:
                sig_path.unlink(missing_ok=True)
    if manifest["version"] != version:
        raise ValueError("请求版本与发布清单不一致")
    if isinstance(assets, str):
        assets = [assets]
    requested = entries if assets is None else [ARCHIVE_NAMES.get(a, a) for a in assets]
    for name in requested:
        if name not in entries:
            raise ValueError(f"发布中没有 {name}")
        fetch(name, sums[name], entries[name]["size"])
    atomic_write(root / SUMS_NAME, raw)
    return manifest
