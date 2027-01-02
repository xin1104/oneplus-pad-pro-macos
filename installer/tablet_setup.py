# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2404 内存安装器的本地事务和 Wi-Fi 下载入口。"""

import atexit
import argparse
from contextlib import ExitStack, closing, contextmanager, suppress
import hashlib
import inspect
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from types import SimpleNamespace

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from installer import (apple_inputs, assemble, baseline, boot_guard, boot_slot, device_firmware,
                       esp_publish, executor, f2fs_shrink, layout, macos_seed, prebuilt, root_policy)
from installer.state import atomic_write, file_sha256, work_lock

RUN = Path("/run/caihong")
DISK = Path("/dev/sda")
LABELS = Path("/dev/disk/by-partlabel")
INPUT = Path("/mnt/caihong-input")
ROOT = Path(__file__).resolve().parents[1]
MIB = 1 << 20
ACTIONS = ("install", "upgrade", "reinstall", "restore")


def _run(*args):
    return subprocess.run(args, check=True, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, text=True).stdout.strip()


def kernel_option(key, cmdline=None):
    text = Path("/proc/cmdline").read_text() if cmdline is None else cmdline
    return next((item.split("=", 1)[1] for item in text.split() if item.startswith(key + "=")), None)


def _normalize_inline_public_keys(raw_keys, *, require_signature: bool = False):
    if raw_keys is None:
        if require_signature:
            raise prebuilt.ComplianceError("启用强制验签时必须提供受信 Ed25519 公钥")
        return None
    if (not isinstance(raw_keys, list) or not raw_keys
            or not all(isinstance(k, str) and prebuilt._is_inline_pem_text(k) for k in raw_keys)):
        raise prebuilt.ComplianceError("平板端受信公钥必须为非空 PEM 文本列表")
    return list(raw_keys)


def wifi_config(ssid, psk=None, *, security=None):
    if not ssid or len(ssid.encode()) > 32:
        raise ValueError("需要有效的 Wi-Fi 名称")
    sec = (security or "").strip().lower()
    if sec not in ("", "open", "wpa2-psk", "wpa3-sae"):
        raise ValueError(f"不支持的 Wi-Fi 安全类型 {security!r}")
    if sec == "open" and psk:
        raise ValueError("开放网络不能同时设置 Wi-Fi 密码")
    if not psk:
        if sec in ("wpa2-psk", "wpa3-sae"):
            raise ValueError("加密 Wi-Fi 需要提供密码")
        auth = "key_mgmt=NONE"
    elif sec == "wpa3-sae":
        raw_pw = psk.encode()
        if not (8 <= len(raw_pw) <= 64) or any(b < 0x20 or b == 0x7F for b in raw_pw):
            raise ValueError("WPA3-SAE 密码长度需为 8 至 64 字节可打印字符")
        if re.fullmatch("[0-9a-fA-F]{64}", psk):
            raise ValueError("WPA3-SAE 不能使用 64 位十六进制密钥")
        # Hex preserves quotes, backslashes and UTF-8 in wpa_config_parse_string.
        auth = f'key_mgmt=SAE\n    ieee80211w=2\n    sae_password={raw_pw.hex()}'
    elif re.fullmatch("[0-9a-fA-F]{64}", psk):
        auth = "psk=" + psk
    elif 8 <= len(psk.encode()) <= 63 and not any(b < 0x20 or b == 0x7f for b in psk.encode()):
        auth = "psk=" + hashlib.pbkdf2_hmac("sha1", psk.encode(), ssid.encode(), 4096, 32).hex()
    else:
        raise ValueError("Wi-Fi 密码长度无效")
    return f"network={{\n ssid={ssid.encode().hex()}\n scan_ssid=1\n {auth}\n}}\n".encode()


_wifi_process = _dhcp_process = None
_wifi_lock = threading.RLock()


def _stop_wifi():
    global _wifi_process, _dhcp_process
    with _wifi_lock:
        for process in (_dhcp_process, _wifi_process):
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
        _wifi_process = _dhcp_process = None


atexit.register(_stop_wifi)


def _associated_ssid(interface, runner):
    link = runner(["iw", "dev", interface, "link"], capture_output=True, check=True, timeout=5)
    match = re.search(rb"(?m)^[ \t]*SSID: ?([^\r\n]*)", link.stdout)
    return re.sub(rb"\\x([0-9a-fA-F]{2})", lambda m: bytes.fromhex(m[1].decode()),
                  match[1]) if match else None


def _wifi_ready(ssid, runner, interface="wlan0"):
    with _wifi_lock:
        if any(p is None or p.poll() is not None for p in (_wifi_process, _dhcp_process)):
            return False
        if _associated_ssid(interface, runner) != ssid.encode():
            return False
        addresses = runner(["ip", "-4", "addr", "show", "dev", interface],
                           capture_output=True, check=True, timeout=5).stdout
        return bool(re.search(rb"(?m)^\s*inet\s+\d+\.\d+\.\d+\.\d+/", addresses))


def connect_wifi(ssid, psk=None, *, security=None, runner=subprocess.run, interface="wlan0",
                 directory=RUN, start=subprocess.Popen):
    """WCN7850 由基础系统加载。SSID 和密钥不经过 shell 或进程参数。"""
    global _wifi_process, _dhcp_process
    content = wifi_config(ssid, psk, security=security)
    directory.mkdir(parents=True, exist_ok=True)
    with _wifi_lock, tempfile.NamedTemporaryFile(dir=directory) as config:
        config.write(content)
        config.flush()
        _stop_wifi()
        # Keep a client alive through the download. Discard addresses from
        # the previous SSID before accepting a new lease.
        runner(["ip", "link", "set", interface, "up"], check=True, timeout=10)
        runner(["ip", "-4", "addr", "flush", "dev", interface], check=True, timeout=10)
        quiet = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            _wifi_process = start(["wpa_supplicant", "-D", "nl80211", "-i", interface,
                                   "-c", config.name], **quiet)
            _dhcp_process = start(["udhcpc", "-f", "-t", "15", "-A", "5", "-i", interface,
                                   "-s", "/etc/udhcpc.script"], **quiet)
            deadline = time.monotonic() + 90
            while time.monotonic() < deadline:
                if _wifi_process.poll() is not None or _dhcp_process.poll() is not None:
                    raise ValueError("无线认证或 DHCP 客户端已退出")
                if _wifi_ready(ssid, runner, interface):
                    return
                time.sleep(0.5)
            raise ValueError("无线接口未关联到指定网络或未取得地址")
        except BaseException:
            _stop_wifi()
            raise


def _read(path):
    try:
        return path.read_text().strip()
    except OSError:
        return ""


def _inspect_mounted_metadata_ota(root: Path) -> tuple[bool, bool]:
    """三态核查已挂载的 metadata 分区，返回 (pending, unknown)；任何 I/O 或结构异常均按未知阻断。"""
    try:
        list(root.iterdir())
        ota = root / "ota"
        if not ota.exists() and not ota.is_symlink():
            return False, False
        if ota.is_symlink() or not ota.is_dir():
            return False, True
        list(ota.iterdir())
        snapshots = ota / "snapshots"
        if snapshots.exists() or snapshots.is_symlink():
            if snapshots.is_symlink() or not snapshots.is_dir():
                return False, True
            files = [p.name for p in snapshots.iterdir()]
            pending, _ = baseline.inspect_ota_snapshot_state(snapshot_files=files)
            if pending:
                return True, False
        unknown = False
        for name in ("state", "merge_state"):
            path = ota / name
            if not path.exists() and not path.is_symlink():
                continue
            if path.is_symlink() or not path.is_file():
                return False, True
            with path.open("rb") as stream:
                raw = stream.read(4097)
            p_flag, u_flag = baseline.parse_ota_state_bytes(raw)
            if p_flag:
                return True, False
            if u_flag:
                unknown = True
        return False, unknown
    except OSError:
        return False, True


def _is_blank_zeroed_partition(node: Path, *, max_bytes: int = 128 * MIB) -> bool:
    """只读核查不可挂载的 metadata 分区是否整块全为零字节（例如上一事务已执行 blkdiscard 后中断重启）。"""
    try:
        with Path(node).open("rb") as stream:
            remaining = stream.seek(0, os.SEEK_END)
            if not 0 < remaining <= max_bytes:
                return False
            stream.seek(0)
            while remaining:
                chunk = stream.read(min(remaining, MIB))
                if not chunk or any(chunk):
                    return False
                remaining -= len(chunk)
            return not stream.read(1)
    except OSError:
        return False


def _metadata_ota_pending(root):
    pending, unknown = _inspect_mounted_metadata_ota(Path(root))
    return pending or unknown


def _active_cow(entry, sys_block):
    if "-cow" not in entry.name.lower() and entry.name.lower() != "cow":
        return False
    # 只有能确认映射没有使用者时才忽略遗留节点。
    try:
        name = entry.resolve().name
        if not entry.is_symlink() and not entry.is_block_device():
            return True
        if not re.fullmatch(r"dm-\d+", name) and entry.is_block_device() and hasattr(os, "major"):
            dev = entry.stat().st_rdev
            name = (Path("/sys/dev/block") / f"{os.major(dev)}:{os.minor(dev)}").resolve().name
        if re.fullmatch(r"dm-\d+", name):
            return any((sys_block / name / "holders").iterdir())
    except OSError:
        pass
    return True


def inspect_tablet_ota_snapshot_detailed(*, metadata_node=None, mapper_dir=Path("/dev/mapper"), runner=_run,
                                         sys_block=Path("/sys/class/block"),
                                         require_metadata: bool = False) -> tuple[bool, bool, str]:
    """返回 (ota_snapshot_pending, ota_snapshot_unknown, unknown_reason)，严格区分各未知来源。"""
    # devtmpfs need not create /dev/mapper aliases. Inspect the kernel's dm
    # inventory independently, including maps which have no userspace alias.
    try:
        for dm in Path(sys_block).iterdir():
            if not re.fullmatch(r"dm-\d+", dm.name):
                continue
            name = (dm / "dm/name").read_text().strip()
            if not name:
                return False, True, "dm_name_unknown"
            if "cow" in name.lower() and any((dm / "holders").iterdir()):
                return True, False, ""
    except (OSError, UnicodeError):
        if require_metadata or Path(sys_block).exists():
            return False, True, "dm_probe_failed"
    if mapper_dir is not None and Path(mapper_dir).exists():
        try:
            if any(_active_cow(entry, sys_block) for entry in Path(mapper_dir).iterdir()):
                return True, False, ""
        except OSError:
            return False, True, "mapper_error"
    if metadata_node is None:
        return False, bool(require_metadata), ("metadata_missing" if require_metadata else "")
    try:
        node = Path(metadata_node)
        if not node.exists() or not node.is_block_device():
            return False, bool(require_metadata), ("metadata_missing" if require_metadata else "")
        dev = _read(Path("/sys/class/block") / node.resolve().name / "dev")
        for row in _read(Path("/proc/self/mountinfo")).splitlines():
            fields = row.split()
            if len(fields) >= 5 and fields[2] == dev and fields[3] == "/":
                p_flag, u_flag = _inspect_mounted_metadata_ota(Path(fields[4]))
                return p_flag, u_flag, ("mounted_state_unknown" if u_flag else "")
    except OSError:
        return False, True, "metadata_stat_error"

    mountpoint = Path(tempfile.mkdtemp())
    try:
        for fs_type, opts in (("ext4", "ro,noload"), ("f2fs", "ro,norecovery")):
            try:
                runner("mount", "-t", fs_type, "-o", opts, node, mountpoint)
            except (OSError, subprocess.SubprocessError):
                continue
            try:
                p_flag, u_flag = _inspect_mounted_metadata_ota(mountpoint)
                return p_flag, u_flag, ("mounted_state_unknown" if u_flag else "")
            except OSError:
                return False, True, "mounted_state_unknown"
            finally:
                with suppress(OSError, subprocess.SubprocessError):
                    runner("umount", mountpoint)
        if _is_blank_zeroed_partition(node):
            return False, True, "metadata_blank"
        return False, True, "metadata_unmountable"
    finally:
        with suppress(OSError):
            mountpoint.rmdir()


def inspect_tablet_ota_snapshot(*, metadata_node=None, mapper_dir=Path("/dev/mapper"), runner=_run,
                                sys_block=Path("/sys/class/block"),
                                require_metadata: bool = False) -> tuple[bool, bool]:
    """返回 (ota_snapshot_pending, ota_snapshot_unknown)；metadata 缺失（真机）或无法挂载读取时按未知处理以保持只读。"""
    pending, unknown, _reason = inspect_tablet_ota_snapshot_detailed(
        metadata_node=metadata_node, mapper_dir=mapper_dir, runner=runner, sys_block=sys_block,
        require_metadata=require_metadata,
    )
    return pending, unknown


def detect_tablet_ota_snapshot(*, metadata_node=None, mapper_dir=Path("/dev/mapper"), runner=_run,
                               sys_block=Path("/sys/class/block"),
                               require_metadata: bool = False) -> bool:
    pending, unknown = inspect_tablet_ota_snapshot(
        metadata_node=metadata_node, mapper_dir=mapper_dir, runner=runner, sys_block=sys_block,
        require_metadata=require_metadata,
    )
    return pending or unknown


POWER_SUPPLY_ROOT = Path("/sys/class/power_supply")


def _probe_power_supply(power_root: Path = POWER_SUPPLY_ROOT, *, wait_seconds: float = 0.0) -> tuple[int | None, bool]:
    """探测电池电量与充电状态，兼容主线 Linux qcom-battmgr-bat / qcom-battmgr-usb 与下游 battery 节点。"""
    deadline = time.monotonic() + max(0.0, float(wait_seconds))
    while True:
        entries: list[Path] = []
        seen: set[str] = set()
        for preferred in ("qcom-battmgr-bat", "battery", "qcom-battmgr-usb", "qcom-battmgr-ac", "qcom-battmgr-wls"):
            entries.append(power_root / preferred)
            seen.add(preferred)
        if power_root.is_dir():
            with suppress(OSError):
                for item in sorted(power_root.iterdir(), key=lambda p: p.name):
                    if item.name not in seen:
                        entries.append(item)
                        seen.add(item.name)
        percent: int | None = None
        charging = False
        for entry in entries:
            name_low = entry.name.lower()
            # 跳过外设电池（如蓝牙键鼠/手写笔 scope=Device），防止外设低电误报为平板整机电量。
            if _read(entry / "scope").strip().lower() == "device":
                continue
            ps_type = _read(entry / "type").strip().lower()
            is_battery = ps_type == "battery" or (not ps_type and name_low in ("qcom-battmgr-bat", "battery"))
            if is_battery:
                if percent is None:
                    cap = _read(entry / "capacity").strip()
                    if cap.isdecimal() and 0 <= int(cap) <= 100:
                        percent = int(cap)
                if _read(entry / "status").strip() in ("Charging", "Full"):
                    charging = True
            if ps_type in ("usb", "mains", "wireless") or any(
                tag in name_low for tag in ("usb", "ac", "mains", "wls", "wireless")
            ):
                if _read(entry / "online").strip() == "1":
                    charging = True
        if percent is not None or time.monotonic() >= deadline:
            return percent, charging
        time.sleep(0.25)


def device_info(*, allow_erased_metadata: bool = False):
    cmdline_text = _read(RUN / "abl-cmdline")
    args = dict(item.split("=", 1) for item in cmdline_text.split() if "=" in item)
    serial = args.get("androidboot.serialno") or args.get("oplusboot.serialno")
    try:
        slot = baseline.parse_active_slot_from_cmdline(cmdline_text, strict=True)
    except ValueError:
        slot = ""
    device_firmware.verify_panel_selection(cmdline_text)
    fields = [token.split("=", 1) for token in cmdline_text.split() if "=" in token]
    models = {v for k, v in fields if k == "androidboot.model" and v}
    socs = {v for k, v in fields if k in ("androidboot.soc_model", "oplusboot.soc_model") and v}
    # The installer's own DT describes the target, not the physical SKU.
    # Use it to reject a contradiction, never to manufacture an OPD2404 identity.
    dt = (_read(Path("/proc/device-tree/model")) + " " + _read(Path("/proc/device-tree/compatible"))).upper()
    dt_models = set(re.findall(r"OPD[0-9]{4}", dt))
    dt_socs = set(re.findall(r"QCOM,(SM[0-9]{4})", dt))
    if any(not baseline.supported_soc(soc) for soc in socs | dt_socs):
        raise ValueError("平板 SoC 与 SM8650 配置不一致")
    disk = Path("/sys/class/block/sda")
    ram = re.search(r"MemTotal:\s+(\d+)", _read(Path("/proc/meminfo")))
    flags = (item.split("=", 1) for item in cmdline_text.split() if "=" in item)
    is_live_tablet = DISK.is_block_device() and (RUN / "abl-cmdline").is_file()
    metadata = LABELS / "metadata"
    ota_pending, ota_unknown, ota_reason = inspect_tablet_ota_snapshot_detailed(
        metadata_node=metadata, require_metadata=is_live_tablet,
    )
    handed_off = {}
    if is_live_tablet:
        cmdline = _read(Path("/proc/cmdline"))
        for key in ("android_api", "os_version", "wifi_sha256", "source_model", "firmware_sha256",
                    "project_id", "template_sha256", "battery_percent", "charging"):
            values = [arg.partition("=")[2] for arg in cmdline.split() if arg.partition("=")[0] == "pad." + key]
            if values:
                if len(values) != 1 or not values[0]:
                    raise ValueError("平板启动参数缺值或重复")
                handed_off[key] = values[0]
    if "battery_percent" in handed_off:
        raw_bp = handed_off["battery_percent"]
        if not raw_bp.isdecimal() or not (0 <= int(raw_bp) <= 100):
            raise ValueError("安装器电量交接记录无效")
    if "charging" in handed_off and handed_off["charging"] not in ("0", "1"):
        raise ValueError("安装器充电状态交接记录无效")
    live_pct, live_chg = _probe_power_supply(wait_seconds=4.0 if is_live_tablet else 0.0)
    if live_pct is None and "battery_percent" in handed_off:
        live_pct = int(handed_off["battery_percent"])
        live_chg = live_chg or (handed_off.get("charging") == "1")
    properties = {}
    for key in device_firmware.PROJECT_PROPS:
        with suppress(FileNotFoundError):
            properties[key] = (Path("/proc/device-tree") / key).read_bytes()
    project = device_firmware.resolve_project(
        cmdline_text + " pad.project_id=" + handed_off.get("project_id", ""), properties)
    if project and project not in layout.CFG["supported_project_ids"]:
        raise ValueError("设备项目号与板级配置不匹配")
    source = handed_off.get("source_model")
    if source:
        models.add(source)
    # Only ignore a shared board name if the host measured that same
    # model + compatible pair in the DTB of the exact installer image.
    template = handed_off.get("template_sha256")
    if template and source and dt_models.issubset(layout.CFG["supported_models"]):
        identity = device_firmware.dt_identity(Path("/proc/device-tree/model").read_bytes(),
                                               Path("/proc/device-tree/compatible").read_bytes())
        if identity == template:
            dt_models.clear()
    if len(models) > 1 or (models and (not models.issubset(layout.CFG["supported_models"])
                                      or (dt_models and models != dt_models))):
        raise ValueError("启动参数中的机型与本机识别结果不一致")
    model = next(iter(models), "")
    if is_live_tablet and not model:
        raise ValueError("缺少本机型号或电脑端已核验的机型交接记录")
    version = baseline.android_version_fields({
        "ro.build.version.sdk": args.get("androidboot.build.version.sdk") or args.get("oplusboot.build.version.sdk"),
        "ro.build.version.release": args.get("androidboot.build.version.release") or args.get("oplusboot.build.version.release"),
    })
    supplied = baseline.android_version_fields({"ro.build.version.sdk": handed_off.get("android_api"),
                                                "ro.build.version.release": handed_off.get("os_version")})
    for key, value in supplied.items():
        if value is not None:
            if version.get(key) and version[key] != value:
                raise ValueError("Android 基线与安装器交接记录冲突")
            version[key] = value
    return dict(serial=serial, model=model, current_slot=slot, soc=next(iter(socs), None), project_id=project, **version,
                source_model=model or None, wifi_sha256=handed_off.get("wifi_sha256"),
                firmware_sha256=handed_off.get("firmware_sha256"),
                ota_snapshot_pending=ota_pending,
                ota_snapshot_unknown=ota_unknown,
                ota_unknown_reason=ota_reason,
                ota_metadata_blank=(ota_reason == "metadata_blank"),
                unlocked=baseline.flash_unlocked(flags),
                battery_percent=live_pct,
                charging=live_chg,
                sector_size=int(_read(disk / "queue/logical_block_size") or 0),
                total_sectors=int(_read(disk / "size") or 0) * 512 // layout.SECTOR,
                ram_gib=baseline.ram_class(int(ram[1]) << 10) if ram else 0)


def _sync_fs():
    if hasattr(os, "sync"):
        os.sync()


def plan_install_layout(table, data_gib=None, android_gib=None, *, pure_macos=False):
    if layout.detect_layout(table) != "stock":
        raise ValueError("首次安装需要原厂布局")
    if pure_macos:
        return layout.plan_layout(table, pure_macos=True).gpt
    # 分区规划器接受整 GiB 总预算，预留启动、计数和根分区。
    extra = sum(item[2] for item in layout.TAIL[:-1])
    total = data_gib + (extra + layout.GIB - 1) // layout.GIB if data_gib else None
    return layout.plan_layout(table, macos_gib=total, android_gib=android_gib).gpt


def is_pure_macos_layout(table) -> bool:
    """判断已安装的双系统 GPT 是否为纯 macOS 单系统布局（4 GiB Android 占位）。"""
    try:
        return (layout.detect_layout(table) == "installed_v2"
                and table.by_name("unixnu-boot").first_lba == layout.pure_macos_esp_lba(table))
    except (KeyError, ValueError):
        return False


def checked_layout(info, table, action, data_gib=None, android_gib=None, *, pure_macos=False):
    detected = layout.detect_layout(table)
    allow_blank_metadata = bool(
        detected == "installed_v2"
        and isinstance(info, dict)
        and info.get("ota_unknown_reason") == "metadata_blank"
        and not info.get("ota_snapshot_pending")
        and (action == "restore" or (action in ("upgrade", "reinstall") and is_pure_macos_layout(table)))
    )
    executor._preflight(info, allow_erased_metadata=allow_blank_metadata)
    if action not in ACTIONS:
        raise ValueError("未知操作")
    if pure_macos:
        if action != "install":
            raise ValueError("纯 macOS 单系统布局仅适用于首次安装")
        if android_gib is not None and android_gib != layout.MIN_PURE_MACOS_ANDROID_GIB:
            raise ValueError("纯 macOS 单系统布局不支持自定义 Android 分区大小")
        android_gib = None
    if data_gib is not None and (action != "install" or type(data_gib) is not int
                                 or data_gib < layout.CFG["min_data_gib"]):
        raise ValueError("首次安装的 Data 分区至少需要 32 GiB")
    if android_gib is not None and (action != "install" or type(android_gib) is not int
                                    or android_gib < layout.CFG["min_android_gib"]):
        raise ValueError("首次安装的 Android 数据分区至少需要 24 GiB")
    if action == "install":
        if detected == "installed_legacy":
            raise ValueError("检测到旧版三分区双系统布局（缺少 macos_nvram 启动守卫分区），请连接电脑备份数据并先恢复原厂布局后再重新安装")
        return plan_install_layout(table, data_gib, android_gib, pure_macos=pure_macos)
    if detected == "installed_legacy":
        raise ValueError("检测到旧版三分区双系统布局（缺少 macos_nvram 启动守卫分区），请使用电脑端命令行恢复原厂布局后再安装新版双系统")
    if detected != "installed_v2":
        raise ValueError("需要已安装的双系统布局")
    return table


RESTORE_RECEIPT = "::/EFI/CAIHONG/backup/restore.json"


def _restore_receipt(before, after, info, slot, manifest):
    return dict(format="opd2404-restore-gpt-v1", serial=info["serial"], slot=slot,
                disk_guid=before.disk_guid, before=executor._gpt_hash(before),
                after=executor._gpt_hash(after), installed_backup=before.backup.hex(),
                verified_manifest=manifest, stage="boot_verified_data_erased")


def _interrupted_restore(info, raw, record):
    # Only the precise window after the secondary GPT was replaced and before
    # the primary changed is resumable. Normal stock media never enter here.
    if (not isinstance(record, dict) or info.get("ota_unknown_reason") != "metadata_blank"
            or info.get("ota_snapshot_pending") or not isinstance(record.get("installed_backup"), str)
            or len(record["installed_backup"]) != len(raw[1]) * 2):
        raise ValueError("恢复检查点或 metadata 状态不符")
    before = executor._parse(info, (raw[0], bytes.fromhex(record["installed_backup"])))
    if (layout.detect_layout(before) != "installed_v2" or before.backup == raw[1]
            or record.get("format") != "opd2404-restore-gpt-v1"
            or record.get("serial") != info["serial"] or record.get("disk_guid") != before.disk_guid
            or record.get("slot") != baseline.normalize_slot(info["current_slot"])
            or record.get("stage") != "boot_verified_data_erased"
            or record.get("before") != executor._gpt_hash(before)):
        raise ValueError("恢复检查点与本机、槽位或主 GPT 不匹配")
    return before


def read_layout_for_restore(disk, info, raw):
    try:
        return executor._parse(info, raw), None
    except ValueError:
        if not isinstance(disk, LocalDisk) or info.get("ota_unknown_reason") != "metadata_blank":
            raise
    with tempfile.TemporaryDirectory(dir=RUN) as tmp:
        dest = Path(tmp) / "restore.json"
        node = disk.node("unixnu-boot")
        _run("mcopy", "-i", node, RESTORE_RECEIPT, dest)
        if dest.stat().st_size > 2 * len(raw[1]) + 4096:
            raise ValueError("恢复检查点过大")
        record = json.loads(dest.read_bytes())
        before = _interrupted_restore(info, raw, record)
        disk.check_esp_mapping(before)
        for name in executor.GPT_FILES:
            _run("mcopy", "-i", node, "::/EFI/CAIHONG/backup/" + name, Path(tmp) / name)
        target = executor._parse(info, tuple((Path(tmp) / name).read_bytes() for name in executor.GPT_FILES))
        if (layout.detect_layout(target) != "stock" or target.disk_guid != before.disk_guid
                or raw[1] != target.backup or executor._gpt_hash(target) != record.get("after")):
            raise ValueError("备 GPT 与恢复检查点目标不符")
    return before, record


INSTALL_RECEIPT_FORMAT = executor.INSTALL_RECEIPT_FORMAT
INSTALL_RECEIPT = executor.INSTALL_RECEIPT


def verify_tablet_install(disk, info, table):
    if not callable(getattr(disk, "check_esp_mapping", None)):
        raise ValueError("无法核实已安装启动卷映射")
    node = disk.check_esp_mapping(table)
    executor.require_install_commit(node, disk, table, info, require_hook=True)


def read_interrupted_install(disk, info, raw):
    """No new partition labels exist yet. Locate the staged ESP via the old layout."""
    before, target = layout.interrupted_install_tables(*raw, info["total_sectors"])
    with tempfile.TemporaryDirectory(dir=RUN) as temp:
        folder = Path(temp)
        with _loop(target.by_name("unixnu-boot"), read_only=True) as node:
            receipt = folder / "install.json"
            _run("mcopy", "-i", node, INSTALL_RECEIPT, receipt)
            if not 0 < receipt.stat().st_size <= 16384:
                raise ValueError("安装检查点长度无效")
            record = json.loads(receipt.read_bytes())
            if (not isinstance(record, dict) or record.get("format") not in ("opd2404-install-gpt-v1", INSTALL_RECEIPT_FORMAT)
                    or record.get("action") != "install" or record.get("serial") != info["serial"]
                    or record.get("slot") != baseline.normalize_slot(info["current_slot"])
                    or type(record.get("keep_android_data")) is not bool
                    or record.get("original_gpt") != executor._gpt_hash(before)
                    or record.get("planned_gpt") != executor._gpt_hash(target)):
                raise ValueError("新装检查点与本机、活动槽位或磁盘布局不符")
            for name in ("manifest.json", *executor.GPT_FILES, *executor.slot_boot_files(record["slot"])):
                _run("mcopy", "-i", node, "::/EFI/CAIHONG/backup/" + name, folder / name)
        if executor._external_gpt_plan(disk, folder, record) != (before, target):
            raise ValueError("新装检查点与原厂备份不一致")
    with _loop(target.by_name("macos_nvram"), read_only=True) as guard:
        size = target.by_name("macos_nvram").size_bytes
        with guard.open("rb") as source:
            if source.read(size) != boot_guard.initial_image(size):
                raise ValueError("新装启动计数区已经变化")
    return before, target, record


def recover_install_gpt(expected):
    """Explicitly confirmed GPT repair only. Never erase or hook boot here."""
    disk = LocalDisk()
    with work_lock(RUN):
        boot_slot.check_restart(RUN, allow_install_pending=True)
        if _run("blockdev", "--getro", DISK) != "1":
            raise ValueError("提交前磁盘必须只读")
        before, target, record = read_interrupted_install(disk, disk.query(), disk.read_gpt())
        if not expected or record != expected:
            raise ValueError("确认期间新装检查点发生变化")
        disk.require_recovery()
        (RUN / boot_slot.RELOCK).touch(exist_ok=False)
        repaired = False
        try:
            _run("blockdev", "--setrw", DISK)
            live = disk.query()
            executor._preflight(live, expected_slot=record["slot"])
            if live["serial"] != record["serial"]:
                raise ValueError("提交前设备发生变化")
            executor._apply(disk, before, target, mixed_only=True)
            repaired = True
        finally:
            _sync_fs()
            _run("blockdev", "--setro", DISK)
            if _run("blockdev", "--getro", DISK) != "1":
                raise RuntimeError("修复后磁盘只读锁回读失败")
            (RUN / boot_slot.RELOCK).unlink()
            if repaired:
                boot_slot.clear_install_pending(root=RUN)


def _verify_esp_backup(node, folder, slot):
    with tempfile.TemporaryDirectory(dir=RUN) as tmp:
        for name in ("manifest.json", *executor.GPT_FILES, *executor.slot_boot_files(slot)):
            dest = Path(tmp) / name
            _run("mcopy", "-i", node, "::/EFI/CAIHONG/backup/" + name, dest)
            if file_sha256(dest) != file_sha256(folder / name):
                raise ValueError(f"ESP 原厂备份回读不符 {name}")
            dest.unlink()


class LocalDisk:
    """适配已有事务的块设备接口，只允许校验过的标签和 GPT 范围。"""

    slot_backup_location = boot_slot.ESP_BACKUP_DIR
    readback_progress = None
    gpt_progress = None
    def query(self):
        return device_info()

    def require_recovery(self, mapped_dm=None):
        boot_slot.check_hold()
        if not DISK.is_block_device() or not (RUN / "abl-cmdline").is_file():
            raise RuntimeError("需要平板内存安装环境")
        entries = list(Path("/sys/class/block").glob("sd*"))
        any_partname_visible = any(
            any(line.startswith("PARTNAME=") for line in _read(item / "uevent").splitlines())
            for item in entries
        )
        for entry in entries:
            holders = list((entry / "holders").iterdir())
            uevent_lines = _read(entry / "uevent").splitlines()
            if any(line.startswith("PARTNAME=") for line in uevent_lines):
                is_userdata = "PARTNAME=userdata" in uevent_lines
            elif (LABELS / "userdata").exists():
                is_userdata = (LABELS / "userdata").resolve().name == entry.name
            elif not any_partname_visible and not LABELS.exists() and mapped_dm:
                # 仅在完全无 uevent PARTNAME 与 by-partlabel 的隔离合成单测夹具中按持有者关系匹配，绝不硬编码分区号
                dm_name = Path(mapped_dm).resolve().name
                is_userdata = len(holders) == 1 and holders[0].name == dm_name
            else:
                is_userdata = False
            if mapped_dm and is_userdata:
                # 只允许本次探测到的单层、等长且空闲的 userdata 映射。
                dm = Path(mapped_dm).resolve()
                size = _read(entry / "size")
                if (len(holders) != 1 or holders[0].name != dm.name
                        or any((holders[0] / "holders").iterdir())
                        or not size or _read(holders[0] / "size") != size):
                    raise RuntimeError("Android 数据映射已改变或仍在使用")
                # status 只查询目标类型和范围，不读取密钥表。
                status = _run("dmsetup", "status", mapped_dm)
                if not re.fullmatch(rf"0\s+{size}\s+(?:default-key|crypt)(?:[ \t]+.*)?", status):
                    raise RuntimeError("userdata 需要覆盖整个分区的单一加密映射")
            elif holders:
                raise RuntimeError(f"设备正在使用 {entry.name}")
            dev = _read(entry / "dev")
            if any(row.split()[2] == dev for row in Path("/proc/self/mountinfo").read_text().splitlines()):
                raise RuntimeError(f"设备已挂载 {entry.name}")

    def read_gpt(self):
        with DISK.open("rb") as stream:
            stream.seek(layout.SECTOR)
            first, last = layout.region_sizes(stream.read(layout.SECTOR))
            stream.seek(0)
            primary = stream.read(first * layout.SECTOR)
            stream.seek(-last * layout.SECTOR, os.SEEK_END)
            return primary, stream.read(last * layout.SECTOR)

    def write_gpt(self, primary, backup):
        with DISK.open("r+b") as stream:
            if (not primary or not backup or len(primary) % layout.SECTOR or len(backup) % layout.SECTOR
                    or len(primary) + len(backup) > stream.seek(0, os.SEEK_END)):
                raise ValueError("GPT 写入范围无效")
            for offset, whence, data in ((-len(backup), os.SEEK_END, backup), (0, os.SEEK_SET, primary)):
                label = "backup" if whence == os.SEEK_END else "primary"
                if self.gpt_progress:
                    self.gpt_progress(f"gpt_{label}_writing")
                stream.seek(offset, whence)
                if stream.write(data) != len(data):
                    raise OSError(f"GPT {label} 写入不完整")
                stream.flush()
                os.fsync(stream.fileno())
                stream.seek(offset, whence)
                if stream.read(len(data)) != data:
                    raise ValueError(f"GPT {label} 回读不符")
                if self.gpt_progress:
                    self.gpt_progress(f"gpt_{label}_verified")

    def refresh(self, table):
        _run("blockdev", "--rereadpt", DISK)
        u_idx = table.userdata_index
        for index, part in table.partitions.items():
            if index < u_idx:
                continue
            node = Path(f"/dev/sda{index}")
            for _ in range(50):
                if node.is_block_device():
                    break
                time.sleep(0.1)
            base = Path("/sys/class/block") / node.name
            if (not node.is_block_device() or int(_read(base / "start")) * 512 != part.first_lba * layout.SECTOR
                    or int(_read(base / "size")) * 512 != part.size_bytes
                    or "PARTNAME=" + part.name not in _read(base / "uevent").splitlines()):
                raise ValueError("分区刷新失败")
            link = LABELS / part.name
            link.unlink(missing_ok=True)
            link.symlink_to(node)

    def node(self, name):
        lun0_names = ("userdata", "unixnu-boot", "macos_nvram", "unixnu-root", "unixnu-data")
        if name not in (*executor.ALL_BOOT_PARTITIONS, "metadata", *lun0_names):
            raise ValueError("禁止访问该分区")
        node = (LABELS / name).resolve(strict=True)
        entry = Path("/sys/class/block") / node.name / "uevent"
        pattern = r"sda[1-9][0-9]*" if name in lun0_names else r"sd[a-z][1-9][0-9]*"
        if (not node.is_block_device() or not re.fullmatch(pattern, node.name)
                or "PARTNAME=" + name not in _read(entry).splitlines()):
            raise ValueError(f"分区标签不符 {name}")
        matches = [
            blk.name for blk in Path("/sys/class/block").glob("sd[a-z][0-9]*")
            if "PARTNAME=" + name in _read(blk / "uevent").splitlines()
        ]
        if len(matches) > 1:
            raise ValueError(f"存在重复的分区标签 {name}: {', '.join(sorted(matches))}")
        return node

    def partition_size(self, name):
        return int(_run("blockdev", "--getsize64", self.node(name)))

    def read_partition(self, name):
        if self.partition_size(name) > 256 * MIB:
            raise ValueError("启动分区容量异常")
        return self.node(name).read_bytes()

    def dump_esp(self, path):
        if self.partition_size("unixnu-boot") != layout.GIB:
            raise ValueError("启动分区容量异常")
        shutil.copyfile(self.node("unixnu-boot"), path)

    def write_existing_partition(self, name, old, new, *, reverse):
        if name == "unixnu-boot":
            esp_publish.publish(self.node(name), old, new, reverse=reverse)
        elif name == "macos_nvram":
            esp_publish.write_guard(self.node(name), (old if reverse else new).read_bytes(),
                                    expected_old=old.read_bytes(), expected_new=new.read_bytes(), reverse=reverse)
        else:
            raise ValueError("不支持的启动卷")

    def write_partition(self, name, path):
        if name in ("metadata", "userdata"):
            raise ValueError("禁止写入用户分区")
        with path.open("rb") as source, self.node(name).open("r+b") as dest:
            shutil.copyfileobj(source, dest, 4 * MIB)
            dest.flush()
            os.fsync(dest.fileno())

    def digest(self, name, size):
        digest = hashlib.sha256()
        total = size
        with self.node(name).open("rb") as source:
            while size:
                data = source.read(min(size, 4 * MIB))
                if not data:
                    raise ValueError("分区回读不完整")
                size -= len(data)
                digest.update(data)
                if self.readback_progress:
                    self.readback_progress(name, total - size)
        return digest.hexdigest()

    def check_update_mapping(self, table):
        self.check_esp_mapping(table)
        for name in ("macos_nvram", "unixnu-root"):
            part = table.by_name(name)
            node = self.node(name)
            if (node.name != f"sda{part.index}" or self.partition_size(name) != part.size_bytes
                    or int(_read(Path("/sys/class/block") / node.name / "start")) * 512 != part.first_lba * layout.SECTOR):
                raise ValueError(f"升级分区映射已变化 {name}")

    def check_esp_mapping(self, table):
        part = table.by_name("unixnu-boot")
        node = self.node("unixnu-boot")
        if (node.name != f"sda{part.index}" or part.size_bytes != layout.GIB
                or self.partition_size("unixnu-boot") != part.size_bytes
                or int(_read(Path("/sys/class/block") / node.name / "start")) * 512 != part.first_lba * layout.SECTOR):
            raise ValueError("恢复检查点所在的 ESP 范围不符")
        return node

    def prepare_restore_commit(self, before, after, folder, info, slot):
        if self.read_gpt() != executor._raw(before):
            raise ValueError("写入恢复检查点前 GPT 发生变化")
        node = self.check_esp_mapping(before)
        record = _restore_receipt(before, after, info, slot, file_sha256(folder / "manifest.json"))
        with tempfile.TemporaryDirectory(dir=RUN) as tmp:
            src = Path(tmp) / "restore.json"
            atomic_write(src, json.dumps(record, sort_keys=True).encode())
            _run("mcopy", "-o", "-i", node, src, RESTORE_RECEIPT)
            _sync_fs()
            saved = Path(tmp) / "readback.json"
            _run("mcopy", "-i", node, RESTORE_RECEIPT, saved)
            if saved.read_bytes() != src.read_bytes():
                raise ValueError("恢复检查点回读失败")
        _verify_esp_backup(node, folder, slot)

    def _zero_head(self, node: Path, size: int = MIB) -> None:
        """确定性清零分区头部（默认 1 MiB）并回读校验，消除 blkdiscard 不保证全零的旧文件系统头残留。"""
        if size <= 0:
            return
        with node.open("r+b") as stream:
            zero = bytes(min(size, MIB))
            remaining = size
            while remaining:
                n = stream.write(zero[:min(remaining, len(zero))])
                if not n:
                    raise OSError("分区头清零写入不完整")
                remaining -= n
            stream.flush()
            os.fsync(stream.fileno())
            stream.seek(0)
            checked = 0
            while checked < size:
                chunk = stream.read(min(size - checked, MIB))
                if not chunk or any(chunk):
                    raise RuntimeError("分区头清零回读失败")
                checked += len(chunk)

    def discard_installed_volume(self, table, name):
        # 只允许已确认恢复事务清空当前 v2 用户数据区，保留含备份的 ESP。
        if (name not in ("userdata", "unixnu-data", "unixnu-root")
                or layout.detect_layout(table) != "installed_v2"
                or self.read_gpt() != executor._raw(table)):
            raise ValueError("恢复清理前的原始布局不符")
        node = self.node(name)
        part = table.by_name(name)
        base = Path("/sys/class/block") / node.name
        if (node.name != f"sda{part.index}" or int(_read(base / "start")) * 512 != part.first_lba * layout.SECTOR
                or self.partition_size(name) != part.size_bytes):
            raise ValueError(f"恢复清理分区范围不符 {name}")
        _run("blkdiscard", node)
        self._zero_head(node, min(part.size_bytes, MIB))

    def erase(self, name):
        if name not in ("metadata", "userdata"):
            raise ValueError("禁止清除该分区")
        node = self.node(name)
        if name == "metadata":
            size = self.partition_size(name)
            if not 0 < size <= 128 * MIB:
                raise ValueError("metadata 容量不在可验证范围内")
            # Discard does not guarantee zeroes on readback. Only this small,
            # explicitly authorized partition is cleared deterministically.
            with node.open("r+b") as stream:
                zero = bytes(MIB)
                remaining = size
                while remaining:
                    n = stream.write(zero[:min(remaining, MIB)])
                    if not n:
                        raise OSError("metadata 写入不完整")
                    remaining -= n
                stream.flush()
                os.fsync(stream.fileno())
            if not _is_blank_zeroed_partition(node):
                raise RuntimeError("metadata 清空回读失败")
            return
        _run("blkdiscard", node)
        self._zero_head(node, min(self.partition_size(name), MIB))

    def _boot_mapping(self, slot):
        boot_slot.check_hold()
        if not DISK.is_block_device() or not (RUN / "abl-cmdline").is_file():
            raise RuntimeError("需要平板内存安装环境才能标记启动槽")
        slot = baseline.normalize_slot(slot)
        if baseline.parse_active_slot_from_cmdline(_read(RUN / "abl-cmdline"), strict=True) != slot:
            raise ValueError("活动槽位已改变")
        parent, sector, expected = boot_slot.resolve_sysfs_boot_partition(self.node("boot_" + slot))
        other, other_sector, inactive = boot_slot.resolve_sysfs_boot_partition(
            self.node("boot_b" if slot == "a" else "boot_a"))
        if parent.name == DISK.name:
            raise ValueError("引导盘不能与重分区主盘共用 LUN")
        if (parent, sector) != (other, other_sector) or not parent.is_block_device():
            raise ValueError("两槽引导盘映射不一致")
        return parent, sector, expected, inactive

    def describe_boot_slot(self, slot):
        parent, sector, expected, other = self._boot_mapping(slot)
        with closing(boot_slot.DirectSectorDisk(parent, sector, read_only=True)) as disk:
            return boot_slot.describe_slot(boot_slot.read_boot_pair(disk, slot, expected, other), expected[0])

    def verify_boot_success(self, slot):
        parent, sector, expected, other = self._boot_mapping(slot)
        with closing(boot_slot.DirectSectorDisk(parent, sector, read_only=True)) as disk:
            boot_slot.verify_success(boot_slot.read_boot_pair(disk, slot, expected, other), expected[0])

    def preflight_boot_slot(self, slot):
        parent, sector, expected, other = self._boot_mapping(slot)
        with closing(boot_slot.DirectSectorDisk(parent, sector, read_only=True)) as disk:
            return boot_slot.read_boot_pair(disk, slot, expected, other)

    def stage_boot_backup(self, slot, esp):
        boot_slot.save_copies_to_esp_image(esp, self.preflight_boot_slot(slot))

    def mark_boot_slot_successful(self, slot: str, *, backup_dir=None) -> bool:
        parent, sector, expected, other = self._boot_mapping(slot)
        esp = self.node("unixnu-boot")
        ro = _run("blockdev", "--getro", parent)
        if ro not in ("0", "1"):
            raise RuntimeError("无法核对引导盘只读状态")
        with boot_slot.hold_during_write(boot_slot.HOLD_PATH):
            try:
                if ro == "1":
                    _run("blockdev", "--setrw", parent)
                with closing(boot_slot.DirectSectorDisk(parent, sector)) as disk:
                    return boot_slot.mark_boot_slot(
                        disk, slot=slot, expected_part=expected, other_part=other,
                        backup_cb=lambda copies: boot_slot.save_copies_to_esp_image(esp, copies, verify_only=True),
                    )
            finally:
                if ro == "1":
                    try:
                        _run("blockdev", "--setro", parent)
                        if _run("blockdev", "--getro", parent) != "1":
                            raise RuntimeError("只读状态不符")
                    except BaseException as exc:
                        raise boot_slot.BootSlotDamagedError(
                            f"引导盘 {parent} 只读锁恢复失败，需核对双表，请勿重启或关机") from exc


@contextmanager
def _loop(part, *, offset=0, size=None, read_only=False):
    """只暴露目标 GPT 中的单一窗口，即使分区表尚未提交。"""
    size = part.size_bytes if size is None else size
    tail_names = {spec[0] for spec in layout.TAIL}
    if (part.name not in tail_names or part.index < 2
            or offset < 0 or size <= 0 or offset + size > part.size_bytes or (offset | size) % 512):
        raise ValueError("分区窗口范围无效")
    options = ["--read-only"] if read_only else []
    dev = _run("losetup", "--find", "--show", *options, "--offset",
               str(part.first_lba * layout.SECTOR + offset), "--sizelimit", str(size), DISK)
    try:
        if int(_run("blockdev", "--getsize64", dev)) != size:
            raise ValueError("窗口容量错误")
        yield Path(dev)
    finally:
        _run("losetup", "-d", dev)


def _stage_partition(part, source, digest):
    if (part.name not in ("unixnu-boot", "macos_nvram") or source.stat().st_size != part.size_bytes
            or file_sha256(source) != digest):
        raise ValueError("暂存分区或镜像校验失败")
    with _loop(part) as device:
        with source.open("rb") as stream, device.open("r+b") as dest:
            shutil.copyfileobj(stream, dest, 4 * MIB)
            dest.flush()
            os.fsync(dest.fileno())
        if file_sha256(device) != digest:
            raise ValueError(f"{part.name} 回读校验失败")


def _commit_boot(disk, boot, digest, stock, stock_digest, *, slot="a"):
    executor._commit_boot(disk, boot, digest, stock, stock_digest, slot=slot)


def _verify_roots(plan):
    """回读根分区中的三个窗口，确认暂存文件可以安全释放。"""
    if tuple(w.name for w in plan.windows) != tuple(apple_inputs.ROOT_COMPONENTS):
        raise ValueError("根窗口不完整")
    with plan.root_device.open("rb") as stream:
        for window in plan.windows:
            stream.seek(window.offset)
            remaining = window.size
            digest = hashlib.sha256()
            while remaining:
                chunk = stream.read(min(remaining, apple_inputs.CHUNK))
                if not chunk:
                    raise ValueError("根窗口回读不完整")
                digest.update(chunk)
                remaining -= len(chunk)
            if digest.hexdigest() != layout.BOARD["root"][window.name.lower() + "_image_sha256"]:
                raise ValueError(f"{window.name} 根窗口回读摘要错误")


def _seed(os_device, target, settings=None):
    macos_seed.format_and_seed_data(os_device, target, settings, runner=_run, run_dir=RUN)


def _read_aea_header_bytes(stream) -> bytes:
    """按 AEA1 头部定长字段读取 12 字节前缀与认证元数据区，不导入 GPL 工具模块。"""
    prefix = stream.read(12)
    if len(prefix) != 12:
        raise ValueError("未找到 AEA1 文件头")
    magic, _profile, auth_size = struct.unpack("<4sII", prefix)
    if magic != b"AEA1":
        raise ValueError("未找到 AEA1 文件头")
    if auth_size > (1 << 20):
        raise ValueError("AEA 元数据过大")
    auth = stream.read(auth_size)
    if len(auth) != auth_size:
        raise ValueError("AEA 元数据不完整")
    return prefix + auth


def _verify_archive_key(stream, *, key=None, proxy=None):
    header_bytes = _read_aea_header_bytes(stream)
    cmd = [sys.executable, str(ROOT / "tools/apple_aea.py"), "verify-key", "-", "-o", "-"]
    if proxy is not None:
        cmd.extend(["--proxy", "direct" if proxy in ("direct", "") else proxy])
    env = apple_inputs._proxy_env(proxy)
    with ExitStack() as stack:
        if key is not None:
            tmp_dir = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            key_path = tmp_dir / "fcs.pem"
            atomic_write(key_path, key)
            cmd.extend(["--key-file", str(key_path)])
        result = subprocess.run(cmd, input=header_bytes, capture_output=True, env=env, check=False)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout or b"").decode("utf-8", errors="replace").strip()
        raise ValueError(detail or "AEA 归档密钥验证失败")
    return result.stdout


def fetch_apple(ipsw, directory, action, proxy=None, *, host=False, progress=None, before_roots=None, event_cb=None):
    """主机缓存原始成员。平板联网时先在内存中取齐并校验引导输入，准备暂存卷后再流式解密根镜像。"""
    files = {}
    target_dir = Path(directory)
    with ExitStack() as stack:
        fetcher = stack.enter_context(apple_inputs.IpswFetcher(ipsw, cache_dir=target_dir, proxy=proxy))
        # 打开 IPSW 后立即确认本次所需的全部引导与根组件条目均存在于归档清单中
        required_members = list(assemble.BOOT_INPUTS)
        if action in ("install", "reinstall"):
            required_members.extend(apple_inputs.ROOT_COMPONENTS)
        for key in required_members:
            fetcher.member(key)
        total_items = len(required_members)
        item_index = 0
        current_item_cb = None
        # 按 ZIP 成员的实际压缩字节累计，跳过目录和重复请求的流量。
        if (progress or event_cb) and fetcher.remote:
            sizes = {key: fetcher.zip.getinfo(fetcher.member(key)).compress_size for key in required_members}
            total = sum(sizes.values())
            completed = 0

            def _on_stream_progress(n):
                if progress:
                    progress(completed + n, total)
                if current_item_cb:
                    current_item_cb(n)

            fetcher.stream.progress = _on_stream_progress
        for component in assemble.BOOT_INPUTS:
            item_index += 1
            member_path = fetcher.member(component)
            info = fetcher.zip.getinfo(member_path)
            member_filename = member_path.rsplit("/", 1)[-1]
            transfer_bytes = info.compress_size if fetcher.remote else info.file_size
            before_fetched = fetcher.stats.get("bytes_fetched", 0)
            if event_cb:
                event_cb("start", item_index, total_items, component, member_filename, transfer_bytes, info.file_size)
                if fetcher.remote:
                    current_item_cb = (
                        lambda n, idx=item_index, comp=component, fname=member_filename, total_b=transfer_bytes:
                        event_cb("progress", idx, total_items, comp, fname, min(n, total_b), total_b)
                    )
            try:
                source = fetcher.extract_member(component)
            finally:
                current_item_cb = None
            files[component] = source
            if event_cb:
                fetched_delta = fetcher.stats.get("bytes_fetched", 0) - before_fetched
                event_cb("done", item_index, total_items, component, source.name, transfer_bytes, info.file_size,
                         cached=(fetcher.remote and fetched_delta == 0))
            if (progress or event_cb) and fetcher.remote:
                completed += sizes[component]
        if action in ("install", "reinstall"):
            keys = {}
            if not host and before_roots is not None:
                # 与将要复制到暂存卷的 apple 目录分离，密钥仅存于本次内存工作目录。
                key_dir = Path(stack.enter_context(tempfile.TemporaryDirectory(dir=target_dir.parent)))
                sizes_total = 0
                for name in apple_inputs.ROOT_COMPONENTS:
                    info = fetcher.zip.getinfo(fetcher.member(name))
                    if info.file_size <= 0:
                        raise ValueError(f"根组件为空 {name}")
                    sizes_total += info.file_size
                    if info.filename.lower().endswith(".aea"):
                        with fetcher.zip.open(info) as stream:
                            key = _verify_archive_key(stream, proxy=proxy)
                        keys[name] = key_dir / (name + ".pem")
                        atomic_write(keys[name], key)
                if sizes_total > layout.CFG["root_gib"] << 30:
                    raise ValueError("根组件总长度超出板级容量")
            if before_roots is not None:
                new_dir = before_roots()
                if new_dir is not None:
                    target_dir = Path(new_dir)
                    fetcher.cache_dir = target_dir
                    for comp in assemble.BOOT_INPUTS:
                        migrated = target_dir / files[comp].name
                        if migrated.is_file():
                            files[comp] = migrated
            for name in apple_inputs.ROOT_COMPONENTS:
                item_index += 1
                member_path = fetcher.member(name)
                info = fetcher.zip.getinfo(member_path)
                member_filename = member_path.rsplit("/", 1)[-1]
                transfer_bytes = info.compress_size if fetcher.remote else info.file_size
                before_fetched = fetcher.stats.get("bytes_fetched", 0)
                if event_cb:
                    event_cb("start", item_index, total_items, name, member_filename, transfer_bytes, info.file_size)
                    if fetcher.remote:
                        current_item_cb = (
                            lambda n, idx=item_index, comp=name, fname=member_filename, total_b=transfer_bytes:
                            event_cb("progress", idx, total_items, comp, fname, min(n, total_b), total_b)
                        )
                digest = layout.BOARD["root"][name.lower() + "_image_sha256"]
                dest = name + ".raw.dmg"
                try:
                    if not host:
                        files[dest] = fetcher.extract_to_file_or_window(
                            name, target_dir / dest, expected_sha256=digest, key_file=keys.get(name))
                    elif member_path.lower().endswith(".aea"):
                        source = fetcher.extract_member(name)
                        current_item_cb = None
                        if event_cb:
                            fetched_delta = fetcher.stats.get("bytes_fetched", 0) - before_fetched
                            event_cb("done", item_index, total_items, name, source.name, transfer_bytes, info.file_size,
                                     cached=(fetcher.remote and fetched_delta == 0))
                            event_cb("key", item_index, total_items, name, source.name, 0, 0)
                        key = target_dir / (name + ".pem")
                        subprocess.run([sys.executable, ROOT / "tools/apple_aea.py", "fetch-key",
                                        source, "-o", key], env=apple_inputs._proxy_env(proxy), check=True)
                        header = target_dir / (name + ".header")
                        with source.open("rb") as stream:
                            atomic_write(header, _read_aea_header_bytes(stream))
                        files[header.name] = header
                        files[name + ".aea"] = source
                        files[key.name] = key
                    else:
                        files[dest] = fetcher.extract_member(name, expected_sha256=digest)
                finally:
                    current_item_cb = None
                if event_cb and not (host and member_path.lower().endswith(".aea")):
                    fetched_delta = fetcher.stats.get("bytes_fetched", 0) - before_fetched
                    event_cb("done", item_index, total_items, name, dest, transfer_bytes, info.file_size,
                             cached=(fetcher.remote and fetched_delta == 0))
                if (progress or event_cb) and fetcher.remote:
                    completed += sizes[name]
    return files


def _prepare_roots(cache, *, key_dir=None):
    for name in apple_inputs.ROOT_COMPONENTS:
        digest = layout.BOARD["root"][name.lower() + "_image_sha256"]
        archive = cache / (name + ".aea")
        output = cache / (name + ".raw.dmg")
        if archive.exists():
            key = (key_dir or cache) / (name + ".pem")
            subprocess.run([sys.executable, ROOT / "tools/apple_aea.py", "decrypt", archive,
                            "--key-file", key, "--expected-sha256", digest, "-o", output], check=True)
            key.unlink()
            archive.unlink()
        if file_sha256(output) != digest:
            raise ValueError(f"{name} 明文摘要错误")


def _policies(stage, cache):
    # 使用与预构建内核信任锚配套的已签名头和外部哈希表。
    source = stage / "boot/root-policies.bin"
    objects = root_policy.load(source)
    shutil.copyfile(source, cache / source.name)
    for name in apple_inputs.ROOT_COMPONENTS:
        table = source.parent / (name + ".vroot")
        if table.is_file():
            shutil.copyfile(table, cache / table.name)
    return objects


def unpack_install_assets(release, manifest, stage):
    """主机预缩容与平板首次写入共享同一组离线发布检查。"""
    from tools import boot_hook
    from scripts.stage_pad_dualmode import (
        stage_boot_switch_into_addon, stage_companion_into_addon,
        stage_osk_into_addon, stage_powerd_into_addon, stage_rotated_into_addon,
        stage_torch_into_addon, stage_wifi_service_into_addon,
    )

    for kind in ("kernel", "userland", "boot"):
        entry = manifest["archives"].get(kind) or {}
        if not entry.get("filename"):
            raise ValueError(f"发布包不完整，缺少 {kind} 归档")
        prebuilt.extract_archive(release / entry["filename"], stage / kind, kind=kind)
    if not (ROOT / layout.BOARD["kernel"]["prelink"]["tool"]).is_file():
        raise ValueError("基础系统缺少预链接工具")
    assemble.validate_prelink_inputs(stage)
    userland = stage / "userland"
    prebuilt.require_board_userland(userland)
    cdhashes = json.loads((userland / "cdhashes.json").read_bytes())
    listed = {h.lower() for h in cdhashes}
    for name, verifier in (
        ("boot-switch", stage_boot_switch_into_addon),
        ("pad-companion", stage_companion_into_addon),
        ("pad-osk", stage_osk_into_addon),
        ("wifi-service", stage_wifi_service_into_addon),
    ):
        verified = {}
        report = verifier(verified, cdhashes, userland / name, required=True)
        if not verified or report["cdhash"].lower() not in listed:
            raise ValueError(f"用户态组件 {name} 缺少签名摘要")
    for name, verifier in (
        ("pad-powerd", stage_powerd_into_addon),
        ("pad-torch", stage_torch_into_addon),
        ("pad-rotated", stage_rotated_into_addon),
    ):
        if (userland / name).is_dir():
            verified = {}
            report = verifier(verified, cdhashes, userland / name, required=True)
            if not verified or report["cdhash"].lower() not in listed:
                raise ValueError(f"可选用户态组件 {name} 缺少签名摘要")
    boot = stage / "boot"
    for name in ("stage0.bin", "uefi.bin", "unixnu.toml", "kernel.macho.adt", "identity-offsets.json"):
        if not (boot / name).is_file():
            raise ValueError(f"启动包缺少 {name}")
    prebuilt.audit_boot_config((boot / "unixnu.toml").read_text(encoding="utf-8"))
    boot_hook.validate_stage0_template(boot_hook.read_regular(boot / "stage0.bin", boot_hook.STAGE0_LIMIT))
    boot_hook.read_uefi_input(boot_hook.read_regular(boot / "uefi.bin", boot_hook.MAX_BYTES))
    return cdhashes


UNDO_LIMITS = {"previous-esp.fat": 2 << 30, "previous-guard.img": 256 << 20,
               "previous-boot.img": 256 << 20, "install-state.json": 4 << 20}


def undo_directory():
    found = [d for d in RUN.glob("upgrade-undo-*") if d.is_dir() and not d.is_symlink()
             and re.fullmatch(r"upgrade-undo-[a-z0-9_]{8}", d.name)]
    retained = RUN / boot_slot.UNDO_DIR
    if retained.is_dir() and not retained.is_symlink():
        found.append(retained)
    if len(found) > 1:
        raise ValueError("存在多份升级回滚记录，请保持供电")
    return found[0] if found else None


def disk_lock_status():
    try:
        return {"1": "readonly", "0": "writable"}.get(_run("blockdev", "--getro", DISK), "unknown")
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError):
        return "unknown"


class TabletRuntime:
    stage_sink = None
    progress_barrier = None

    def __init__(self):
        self.disk = LocalDisk()
        self.session = None
        self.writable = False
        self.assembled = False
        self.keep_android_data = True
        self.mapped_dm = None
        self.pre_shrunk_volume = None
        self.metadata_erased = False
        self.lock_failure = None
        self.prepared = {}
        self.prepared_esp_entries = []
        self.prepared_esp_dirs = 0
        self.preflight_esp_digest = None
        self.previous_esp = None
        self.previous_esp_digest = None
        self.fw_blobs = None
        self.persistent_stages: list[str] = []
        self.failure = None
        self.read_only = None
        self.reference_utc = None
        self.reference_utc_anchor: tuple[float, float] | None = None
        self.action = None
        self.params = None
        self.device = None
        self.slot = None
        self.before = None
        self.after = None
        self.work = None
        self.backup = None
        self._use_online_release_cache = False
        self._created_install_pending = False

    def _set_reference_utc(self, utc_value) -> None:
        self.reference_utc = utc_value
        if isinstance(utc_value, (int, float)) and utc_value >= device_firmware.EARLIEST_VALID_UTC:
            self.reference_utc_anchor = (float(utc_value), time.monotonic())
        elif utc_value is None:
            self.reference_utc_anchor = None

    def _current_reference_utc(self) -> int | None:
        if self.reference_utc_anchor is not None:
            base_utc, base_mono = self.reference_utc_anchor
            return int(base_utc + max(0.0, time.monotonic() - base_mono))
        return int(self.reference_utc) if isinstance(self.reference_utc, (int, float)) else None

    def _record_stage(self, stage_name: str) -> None:
        if stage_name not in self.persistent_stages:
            self.persistent_stages.append(stage_name)
        self._persist_session_journal()
        if self.stage_sink:
            try:
                self.stage_sink(stage_name)
            except Exception:
                # Notifications are advisory. Storage/verification errors still propagate.
                self.stage_sink = None
                self.progress_lost = True

    def _prepare_undo(self, work):
        # Reserve all four links *before* the first destructive write.
        dest = RUN / boot_slot.UNDO_DIR
        dest.mkdir(mode=0o700)
        try:
            for name in boot_slot.UNDO_FILES:
                path = self.previous_esp if name == "previous-esp.fat" else work / name
                os.link(path, dest / name)
                # Reserve the transfer receipts before writing a partition.
                # A full tmpfs must still allow exporting the retained backup.
                (dest / (name + ".sent")).write_bytes(bytes(64))
            (dest / "pending").touch()
        except BaseException:
            self._drop_undo()
            raise

    @staticmethod
    def _drop_undo():
        dest = RUN / boot_slot.UNDO_DIR
        for name in boot_slot.UNDO_FILES:
            (dest / name).unlink(missing_ok=True)
            (dest / (name + ".sent")).unlink(missing_ok=True)
        (dest / "pending").unlink(missing_ok=True)
        dest.rmdir()

    @contextmanager
    def undo_access(self):
        if self.session is not None:
            raise ValueError("请先关闭写盘事务")
        with work_lock(RUN):
            folder = undo_directory()
            if not folder:
                raise ValueError("当前安装器没有保留升级前镜像")
            # A disk relock error must not make the only RAM copy inaccessible.
            # This endpoint reads only the retained files, never a device node.
            files = {}
            for name, limit in UNDO_LIMITS.items():
                path = folder / name
                if path.is_symlink() or not path.is_file() or not 0 < path.stat().st_size <= limit:
                    raise ValueError(f"保留的升级前镜像不完整 {name}")
                files[name] = {"size": path.stat().st_size}
            state = json.loads((folder / "install-state.json").read_bytes())
            if (state.get("operation") != "update" or not state.get("serial")
                    or state.get("details", {}).get("slot") not in ("a", "b")):
                raise ValueError("升级前镜像缺少有效的设备或槽位标识")
            yield folder, dict(directory=folder.name, serial=state["serial"], disk_guid=state["disk_guid"],
                               slot=state["details"]["slot"], files=files)

    def recovery_index(self):
        if not self.session or self.writable or self.assembled:
            raise ValueError("仅允许在只读预检后导出本次原厂备份")
        return self._backup_index()

    def _backup_index(self):
        names = ("manifest.json", *executor.GPT_FILES, *executor.slot_boot_files(self.slot))
        files = {name: {"size": (self.backup / name).stat().st_size,
                        "sha256": file_sha256(self.backup / name)} for name in names}
        return dict(action=self.action, serial=self.device["serial"], slot=self.slot,
                    wifi_sha256=self.device.get("wifi_sha256"),
                    firmware_sha256=self.device.get("firmware_sha256"),
                    model=self.device.get("source_model"), project_id=self.device.get("project_id"),
                    disk_guid=self.before.disk_guid, original_gpt=executor._gpt_hash(self.before),
                    planned_gpt=executor._gpt_hash(self.after), files=files,
                    v2_esp_lba=(self.after if self.action == "install" else self.before)
                    .by_name("unixnu-boot").first_lba)

    def _sync_executor_stages(self) -> None:
        if self.work is None:
            return
        state_file = self.work / "transaction/install-state.json"
        if not state_file.is_file():
            return
        with suppress(OSError, ValueError, TypeError):
            raw_state = json.loads(state_file.read_bytes())
            if not isinstance(raw_state, dict) or not isinstance(raw_state.get("details", {}), dict):
                return
            details = raw_state.get("details") or {}
            if details.get("gpt_written") and "gpt_committed" not in self.persistent_stages:
                if "gpt_written" not in self.persistent_stages:
                    self.persistent_stages.append("gpt_written")
            for step in raw_state.get("completed_steps") or ():
                if step in ("preflight", "complete"):
                    continue
                tag = f"tx:{step}"
                if tag not in self.persistent_stages:
                    self.persistent_stages.append(tag)

    def _backup_readable_on_esp(self) -> bool:
        """仅在实际确认 unixnu-boot 分区已生效且内含可读原厂备份清单时返回 True。"""
        stages = set(self.persistent_stages)
        if self.action in ("upgrade", "reinstall", "restore"):
            has_esp_part = "tx:partition" not in stages
        else:
            has_esp_part = "esp_and_nvram_staged" in stages and bool(stages & {"gpt_committed", "gpt_written", "tx:partition"})
        if not has_esp_part:
            return False
        if isinstance(self.disk, LocalDisk):
            with suppress(Exception):
                esp_node = self.disk.node("unixnu-boot")
                with tempfile.TemporaryDirectory(dir=RUN) as tmp:
                    for name in ("manifest.json", *executor.GPT_FILES, *executor.slot_boot_files(self.slot)):
                        dest = Path(tmp) / name
                        subprocess.run(["mcopy", "-i", str(esp_node), "::/EFI/CAIHONG/backup/" + name, dest],
                                       capture_output=True, timeout=45, check=True)
                        if file_sha256(dest) != file_sha256(self.backup / name):
                            return False
                        dest.unlink()
                    return True
            return False
        return True

    def _persist_session_journal(self, *, failed_error: str | None = None) -> None:
        if failed_error and not self.failure:
            self.failure = failed_error
        if not self.persistent_stages and not self.failure:
            return
        # 未取得工作锁的并发竞争请求不得覆写正在运行事务的共享诊断日志。
        if self.session is None and not self.writable and not self.persistent_stages:
            return
        # 恢复重试在尚未产生新写盘阶段前（含刚解锁尚未写入暂存区即异常中止时）提前失败，
        # 不得用空 stages 覆写既有未完结事务的写盘日志，避免丢失暂存区安全恢复资格。
        if not self.persistent_stages and boot_slot.has_install_pending(root=RUN):
            existing_path = RUN / "last-transaction.json"
            if existing_path.is_file():
                try:
                    existing = json.loads(existing_path.read_text(encoding="utf-8"))
                except Exception:
                    existing = None
                if isinstance(existing, dict) and existing.get("stages"):
                    return
        payload = {
            "action": self.action,
            "serial": (self.device or {}).get("serial"),
            "slot": self.slot,
            "disk_guid": getattr(self.before, "disk_guid", None),
            "stages": list(self.persistent_stages),
            "metadata_erased": bool(self.metadata_erased),
            "updated_utc": int(time.time()),
        }
        payload["read_only"] = self.read_only
        payload["progress_lost"] = getattr(self, "progress_lost", False)
        if self.failure:
            payload["error"] = self.failure
        if self.lock_failure:
            payload["lock_error"] = self.lock_failure
        if hasattr(self.before, "primary") and hasattr(self.before, "backup"):
            payload["original_gpt"] = [
                hashlib.sha256(self.before.primary).hexdigest(),
                hashlib.sha256(self.before.backup).hexdigest(),
            ]
        elif getattr(self, "initial_gpt", None):
            payload["original_gpt"] = [hashlib.sha256(data).hexdigest() for data in self.initial_gpt]
        if hasattr(self.after, "primary") and hasattr(self.after, "backup"):
            payload["planned_gpt"] = executor._gpt_hash(self.after)
        if self.persistent_stages:
            payload["gpt_readback"] = "unavailable"
            with suppress(OSError, ValueError, RuntimeError, subprocess.SubprocessError):
                payload["gpt_readback"] = [hashlib.sha256(data).hexdigest() for data in self.disk.read_gpt()]
        with suppress(OSError):
            RUN.mkdir(parents=True, exist_ok=True)
            atomic_write(RUN / "last-transaction.json", json.dumps(payload, ensure_ascii=False, indent=2).encode("utf-8"))

    def format_stage_note(self) -> str:
        self._sync_executor_stages()
        if not self.persistent_stages:
            return ""
        stages = tuple(self.persistent_stages)
        stage_Set = set(stages)
        if "scratch_start" in stage_Set and "scratch_staged" not in stage_Set:
            backup_hint = "暂存文件系统格式化已开始，原盘可能已部分改写，请勿当作未写盘"
        elif "shrink_start" in stage_Set and "userdata_shrunk" not in stage_Set:
            backup_hint = "F2FS 检查或缩容已开始，须核对实际卷容量和文件系统状态"
        elif self._backup_readable_on_esp():
            backup_hint = "原厂备份已核实位于 unixnu-boot 分区 EFI/CAIHONG/backup/"
        elif any(s.startswith("gpt_") for s in stages) and "gpt_committed" not in stages:
            backup_hint = "GPT 写入已开始，主备表可能不一致，请先核对两份回读与恢复备份"
        elif not (stage_Set & {"gpt_committed", "gpt_written", "tx:partition", "boot_committed"}):
            if "scratch_staged" in stage_Set and "userdata_shrunk" not in stage_Set:
                backup_hint = "原厂分区表与 Android 引导分区尚未改动，但原 userdata 尾部暂存区间已写入数据（unixnu-boot 备份分区尚未提交）"
            elif "userdata_shrunk" in stage_Set:
                backup_hint = "原厂分区表与 Android 引导分区尚未改动，Android userdata 文件系统已完成缩容（unixnu-boot 备份分区尚未提交）"
            else:
                backup_hint = "原厂分区表与引导分区尚未提交（unixnu-boot 备份分区尚未生效）"
        else:
            backup_hint = "分区表已发生变更，但未能确认 unixnu-boot 分区内的备份可读，请先检查 /run/caihong/last-transaction.json"
        protection = "已核实磁盘只读" if self.read_only else "磁盘只读状态尚未确认"
        return f"（中止前已执行的写盘阶段: {', '.join(stages)}，{protection}，{backup_hint}）"

    def wrap_failure(self, exc: Exception) -> Exception:
        note = self.format_stage_note()
        self._persist_session_journal(failed_error=str(exc))
        if not note:
            return exc
        if isinstance(exc, subprocess.SubprocessError):
            base = f"外部工具执行失败: {exc}"
        else:
            base = str(exc)
        cleaned = base.replace("，已保持只读以保护数据", "")
        if note in cleaned:
            return exc
        message = f"{cleaned}{note}"
        with suppress(Exception):
            exc.add_note(note)
        if type(exc) in (ValueError, RuntimeError, f2fs_shrink.F2fsShrinkError, f2fs_shrink.F2fsMetadataLockedError):
            wrapped = type(exc)(message)
        else:
            wrapped = RuntimeError(message)
        wrapped.__cause__ = exc
        return wrapped

    def _recovery_status(self, *, probe_disk: bool = True) -> dict:
        undo = None
        with suppress(ValueError):
            undo = undo_directory()
        try:
            boot_slot.check_restart(RUN)
            blocked = False
        except (RuntimeError, OSError):
            blocked = True
        if isinstance(self.disk, LocalDisk):
            if probe_disk:
                disk_lock = disk_lock_status()
            elif self.read_only and not self.writable and not (RUN / boot_slot.RELOCK).exists():
                disk_lock = "readonly"
            elif self.writable:
                disk_lock = "writable"
            else:
                disk_lock = "unknown"
        else:
            disk_lock = "readonly" if not self.writable else "writable"
        return {
            "disk_lock": disk_lock,
            "rollback_pending": bool(undo is not None and not (undo / "exported").is_file()),
            "install_pending": boot_slot.has_install_pending(root=RUN),
            "reboot_blocked": blocked,
            "fastboot_recovery_allowed": bool(
                blocked
                and disk_lock == "readonly"
                and self._journal_allows_safe_recovery(reboot_mode="fastboot", probe_disk=probe_disk)
            ),
        }

    def info(self, *, allow_erased_metadata: bool = False):
        if isinstance(self.disk, LocalDisk):
            info = device_info(allow_erased_metadata=allow_erased_metadata)
        else:
            info = self.disk.query()
        info["setup_status"] = _read(RUN / "setup-status")
        info.update(self._recovery_status())
        return info

    def _lock_read_only(self):
        try:
            self._sync_executor_stages()
            if self.writable:
                _sync_fs()
                _run("blockdev", "--setro", DISK)
                if _run("blockdev", "--getro", DISK) != "1":
                    raise RuntimeError("磁盘只读锁回读失败")
                (RUN / boot_slot.RELOCK).unlink(missing_ok=True)
                self.writable = False
                self.read_only = True
                self.lock_failure = None
                undo = undo_directory()
                if undo is None or (undo / "exported").is_file():
                    boot_slot.clear_reboot_block(root=RUN)
                if (self._safe_scratch_only_abort()
                        and (undo is None or (undo / "exported").is_file())
                        and not (RUN / boot_slot.REBOOT_BLOCK).exists()):
                    # reinstall 未触碰 Android userdata，仅复用已有 unixnu-data 作暂存；GPT 与只读锁确认后可安全解挂。
                    if self.action == "reinstall":
                        boot_slot.clear_install_pending(root=RUN)
                if (getattr(self, "_created_install_pending", False)
                        and self._zero_persistent_write_abort()
                        and (undo is None or (undo / "exported").is_file())
                        and not (RUN / boot_slot.REBOOT_BLOCK).exists()):
                    boot_slot.clear_install_pending(root=RUN)
                    self._created_install_pending = False
                if (getattr(self, "_rollback_clean", False)
                        and (undo is None or (undo / "exported").is_file())
                        and not (RUN / boot_slot.REBOOT_BLOCK).exists()):
                    boot_slot.clear_install_pending(root=RUN)
                    self._rollback_clean = False
        except Exception as exc:
            self.read_only = False
            self.lock_failure = str(exc)
            boot_slot.set_reboot_block(f"内置闪存只读回锁失败: {exc}", root=RUN)
            self._persist_session_journal(failed_error=str(exc))
            raise
        finally:
            self._persist_session_journal()

    def close(self):
        if self.session is None:
            if self.writable:
                # A previous close may have released the session before relock
                # succeeded. Never acknowledge a retry without a fresh readback.
                with work_lock(RUN):
                    self._lock_read_only()
            return
        try:
            try:
                self._sync_executor_stages()
            finally:
                self.windows.close()
        finally:
            try:
                self._lock_read_only()
            finally:
                if isinstance(self.disk, LocalDisk):
                    self.disk.gpt_progress = None
                    self.disk.step_progress = None
                self.session.close()
                self.session = None
                self.stage_sink = None
                self.progress_barrier = None
                self.params = None
                self.seed_settings = {}
                self.prepared = {}
                self.prepared_esp_entries = []
                self.prepared_esp_dirs = 0
                self.preflight_esp_digest = None
                self.previous_esp = None
                self.previous_esp_digest = None
                self.fw_blobs = None
                self.assembled = False
                self.metadata_erased = False
                self._created_install_pending = False
                self._use_online_release_cache = False

    def _zero_persistent_write_abort(self) -> bool:
        """核实本次事务建 install-pending 后尚未进入任何持久化写入阶段，且只读回锁与 GPT 逐字节一致。"""
        if not self.read_only or self.persistent_stages or self.initial_gpt is None or self.metadata_erased:
            return False
        try:
            return self.disk.read_gpt() == self.initial_gpt
        except Exception:
            return False

    def _safe_scratch_only_abort(self) -> bool:
        """核实中止仅发生在暂存区阶段（未缩容、未改 GPT、未写引导/根镜像），且只读回锁与 GPT 逐字节一致。"""
        if not self.read_only or not self.persistent_stages or self.initial_gpt is None:
            return False
        allowed = {"backup_verified", "scratch_start", "scratch_staged"}
        if not set(self.persistent_stages).issubset(allowed):
            return False
        try:
            return self.disk.read_gpt() == self.initial_gpt
        except Exception:
            return False

    def _journal_allows_safe_recovery(
        self,
        *,
        target_action: str | None = None,
        reboot_mode: str | None = None,
        probe_disk: bool = True,
    ) -> bool:
        """允许在仅暂存区中止且盘已只读、无 undo、GPT 未变时安全切回 fastboot 或重新执行 install/restore。"""
        if not boot_slot.has_install_pending(root=RUN) or (RUN / boot_slot.REBOOT_BLOCK).exists():
            return False
        undo = undo_directory()
        if undo is not None and not (undo / "exported").is_file():
            return False
        journal_path = RUN / "last-transaction.json"
        if not journal_path.is_file():
            return False
        try:
            journal = json.loads(journal_path.read_text(encoding="utf-8"))
        except Exception:
            return False
        if not isinstance(journal, dict) or journal.get("read_only") is not True:
            return False
        stages = set(journal.get("stages") or ())
        if not stages or not stages.issubset({"backup_verified", "scratch_start", "scratch_staged"}):
            return False
        if isinstance(self.disk, LocalDisk):
            if probe_disk:
                if disk_lock_status() != "readonly":
                    return False
            elif not self.read_only or self.writable:
                return False
        try:
            raw_gpt = self.disk.read_gpt()
            if not isinstance(raw_gpt, (list, tuple)) or len(raw_gpt) != 2:
                return False
            current_gpt = [hashlib.sha256(data).hexdigest() for data in raw_gpt]
        except Exception:
            return False
        original_gpt = journal.get("original_gpt")
        if isinstance(original_gpt, (list, tuple)):
            if (len(original_gpt) != 2
                    or not all(isinstance(item, str) and bool(item.strip()) for item in original_gpt)):
                return False
            if list(original_gpt) != current_gpt:
                return False
        elif isinstance(original_gpt, str):
            live_obj = SimpleNamespace(primary=raw_gpt[0], backup=raw_gpt[1])
            if not re.fullmatch(r"[0-9a-f]{64}", original_gpt) or original_gpt != executor._gpt_hash(live_obj):
                return False
        else:
            return False
        if journal.get("gpt_readback") != current_gpt:
            return False
        if getattr(self, "initial_gpt", None):
            initial_hashes = [hashlib.sha256(data).hexdigest() for data in self.initial_gpt]
            if initial_hashes != current_gpt:
                return False
        if reboot_mode is not None:
            return reboot_mode == "fastboot"
        if target_action in ("install", "restore"):
            return True
        if target_action == "reinstall":
            return journal.get("action") == "reinstall"
        return False

    def check_reboot(self, *, mode: str | None = None):
        if mode == "fastboot" and self._journal_allows_safe_recovery(reboot_mode="fastboot"):
            boot_slot.check_restart(RUN, allow_install_pending=True)
            return
        boot_slot.check_restart(RUN)
        undo = undo_directory()
        if undo and not (undo / "exported").is_file():
            raise RuntimeError("请先使用 export-undo 取回升级前镜像")
        if undo and disk_lock_status() != "readonly":
            raise RuntimeError("升级前镜像已导出，但内置闪存只读状态仍未确认，请保持供电")

    def acquire_reboot_lock(self):
        return work_lock(RUN)

    def prepare_reboot(self, mode):
        if mode in ("android", "macos"):
            table = executor._parse(self.info(), self.disk.read_gpt())
            if layout.detect_layout(table) == "stock" and mode != "android":
                raise ValueError("恢复原厂后只能进入 Android")

    def execute_reboot_locked(self, mode):
        self.check_reboot(mode=mode)
        _sync_fs()
        if mode == "fastboot":
            _run("reboot-bootloader")
        else:
            if mode in ("android", "macos"):
                table = executor._parse(self.info(), self.disk.read_gpt())
                if layout.detect_layout(table) == "stock":
                    if mode != "android":
                        raise ValueError("恢复原厂后只能进入 Android")
                else:
                    _run("boot-switch", "set-next", mode)
            _run("reboot", "-f")

    def reboot(self, mode):
        with work_lock(RUN):
            self.execute_reboot_locked(mode)

    def _begin(self, params):
        action = params.get("action") if isinstance(params, dict) else None
        allow_scratch_recovery = bool(
            action in ACTIONS and self._journal_allows_safe_recovery(target_action=action)
        )
        if allow_scratch_recovery and action == "install" and params.get("erase_userdata") is not True:
            allow_scratch_recovery = False
        boot_slot.check_restart(RUN, allow_install_pending=allow_scratch_recovery)
        if action not in ACTIONS or self.writable or self.session is not None or params.get("confirmed") is not True:
            raise ValueError("需要明确确认安装事务")
        self._set_reference_utc(params.get("host_utc"))
        self.seed_settings = {}
        if action in ("install", "reinstall"):
            seed_raw = {
                "user": params.get("account_user", macos_seed.DEFAULT_USER),
                "password": params.get("account_password", macos_seed.DEFAULT_PASSWORD),
                "auto_login": params.get("auto_login", True),
                "language": params.get("language", macos_seed.DEFAULT_LANGUAGE),
            }
            if params.get("serial"):
                seed_raw["device_serial"] = params["serial"]
            if "time_zone" in params and params["time_zone"]:
                seed_raw["time_zone"] = params["time_zone"]
            if params.get("wifi_ssid"):
                seed_raw["wifi_ssid"] = params["wifi_ssid"]
                seed_raw["wifi_psk"] = params.get("wifi_psk") or ""
                seed_raw["wifi_security"] = params.get("wifi_security") or ""
            self.seed_settings = macos_seed.normalize_settings(seed_raw)
        pure_macos = bool(params.get("pure_macos", False))
        erase = params.get("erase_userdata", False)
        keep = params.get("keep_android_data", erase is not True)
        if type(erase) is not bool or type(keep) is not bool or keep == erase:
            raise ValueError("请明确选择保留或清空 Android 数据")
        if pure_macos and (action != "install" or keep):
            raise ValueError("纯 macOS 单系统布局需要首次安装并清空 Android 数据")
        if action == "restore" and not erase:
            raise ValueError("恢复需要确认清空数据")
        if action == "upgrade" and erase:
            raise ValueError("升级不允许清空 Android 数据")
        self.pure_macos = pure_macos
        self.keep_android_data = keep
        self.mapped_dm = None
        self.pre_shrunk_volume = None
        self.metadata_erased = False
        self.persistent_stages = []
        self.progress_lost = False
        self.prepared = {}
        self.prepared_esp_entries = []
        self.prepared_esp_dirs = 0
        self.preflight_esp_digest = None
        self.previous_esp = None
        self.previous_esp_digest = None
        self.fw_blobs = None
        self.lock_failure = None
        self._rollback_clean = False
        self._created_install_pending = False
        self.failure = None
        self.read_only = None
        if isinstance(self.disk, LocalDisk):
            self.disk.gpt_progress = self._record_stage
            self.disk.step_progress = self._record_stage
        session = ExitStack()
        self.windows = ExitStack()
        session.enter_context(work_lock(RUN))
        self.session = session
        allow_scratch_recovery = self._journal_allows_safe_recovery(target_action=action)
        if allow_scratch_recovery and action == "install" and params.get("erase_userdata") is not True:
            allow_scratch_recovery = False
        boot_slot.check_restart(RUN, allow_install_pending=allow_scratch_recovery)
        if undo_directory():
            raise RuntimeError("存在未结束的升级事务，请先用 export-undo 导出备份并核实磁盘")
        self.work = Path(self.session.enter_context(tempfile.TemporaryDirectory(dir=RUN)))
        self.backup = self.work / "backup"
        self.backup.mkdir()
        self.action = action
        self.params = params.copy()
        self.device = self.info()
        if params.get("serial") != self.device["serial"]:
            raise ValueError("平板序列号不匹配")
        self.initial_gpt = self.disk.read_gpt()
        self.resume_receipt = None
        if action == "restore":
            self.before, self.resume_receipt = read_layout_for_restore(self.disk, self.device, self.initial_gpt)
        else:
            self.before = executor._parse(self.device, self.initial_gpt)
        data_gib, android_gib = params.get("data_gib"), params.get("android_gib")
        self.after = checked_layout(self.device, self.before, action, data_gib, android_gib,
                                    pure_macos=self.pure_macos)
        if action == "reinstall" and erase:
            raise ValueError("仅重装 macOS 不允许清空 Android 数据")
        if _run("blockdev", "--getro", DISK) != "1":
            raise ValueError("安装前磁盘必须只读")
        self.read_only = True
        if erase and isinstance(self.disk, LocalDisk) and not 0 < self.disk.partition_size("metadata") <= 128 * MIB:
            raise ValueError("metadata 容量不在可验证范围内，已保持只读")
        if action == "install" and keep:
            self.userdata_node = self.disk.node("userdata")
            if isinstance(self.disk, LocalDisk):
                expected_name = f"sda{self.before.userdata_index}"
                sys_ud = Path("/sys/class/block") / self.userdata_node.name
                if (self.userdata_node.name != expected_name
                        or int(_read(sys_ud / "start") or -1) * 512 != self.before.userdata.first_lba * layout.SECTOR
                        or int(_read(sys_ud / "size") or -1) * 512 != self.before.userdata.size_bytes):
                    raise ValueError("userdata 块设备范围与主盘 GPT 不一致")
            volume = f2fs_shrink.probe_f2fs_volume(self.userdata_node)
            self.pre_shrunk_volume = volume if volume.pre_shrunk_encrypted else None
            self.mapped_dm = volume.mapped_dm
            bounds = f2fs_shrink.compute_safe_android_bounds(
                self.before.total_sectors, volume,
                userdata_first_lba=self.before.userdata.first_lba,
                last_usable_lba=self.before.last_usable_lba,
            )
            if android_gib is None and data_gib is None:
                default = (bounds.default_android_bytes + layout.GIB - 1) // layout.GIB
                self.after = checked_layout(self.device, self.before, action, android_gib=default)
            target = self.after.userdata.size_bytes
            if volume.pre_shrunk_encrypted:
                if not max(bounds.min_android_bytes, volume.total_bytes) <= target <= bounds.max_android_bytes:
                    raise f2fs_shrink.F2fsShrinkError("目标容量超出预缩容后的安全分配范围")
            elif not bounds.min_android_bytes <= target <= volume.total_bytes:
                raise f2fs_shrink.F2fsShrinkError("目标容量超出 Android 数据卷的安全缩容范围")
        self._require_recovery()
        if action == "install":
            self.slot = baseline.normalize_slot(self.device.get("current_slot"))
            executor._backup(self.disk, self.backup, self.device, self.before, None)
            executor._verify_backup(self.disk, self.backup, self.device, self.before)
            if erase:
                self.disk.node("metadata")
        else:
            esp = self.work / "boot.fat"
            if isinstance(self.disk, LocalDisk):
                self.disk.check_esp_mapping(self.before)
            self.disk.dump_esp(esp)
            if action in ("upgrade", "reinstall") and isinstance(self.disk, LocalDisk):
                executor.require_install_commit(esp, self.disk, self.before, self.device, require_hook=True)
            prefix = "::/EFI/CAIHONG/backup/"
            _run("mcopy", "-i", esp, prefix + "manifest.json", self.backup)
            manifest = json.loads((self.backup / "manifest.json").read_bytes())
            self.slot = executor._check_manifest_slot(manifest, self.device)
            for name in (*executor.GPT_FILES, *executor.slot_boot_files(self.slot)):
                _run("mcopy", "-i", esp, prefix + name, self.backup)
            original, backup_hashes = executor._verify_backup(self.disk, self.backup, self.device, self.before)
            if action == "restore":
                self.after = original
                force = bool(params.get("allow_mismatched_baseline", False))
                allow_init_boot = bool(params.get("allow_modified_init_boot", True))
                executor.verify_restore_source(
                    self.disk, self.backup, self.device, self.slot, backup_hashes,
                    force=force, allow_modified_init_boot=allow_init_boot,
                )
                if self.resume_receipt:
                    self._verify_restore_commit()
                if isinstance(self.disk, LocalDisk) and not self.resume_receipt and not shutil.which("blkdiscard"):
                    raise ValueError("恢复前缺少 blkdiscard")
        if action != "restore":
            boot_name = executor.slot_boot_partition(self.slot)
            stock = (self.backup / (boot_name + ".img")).read_bytes()
            executor.verify_install_boot(self.device, stock)
            if action in ("upgrade", "reinstall"):
                # 升级与重装 macOS 不改写 init_boot，只要原厂 boot 与 vendor_boot 吻合即可放行被 Root 改写的 init_boot。
                executor.verify_restore_source(
                    self.disk, self.backup, self.device, self.slot, backup_hashes,
                    allow_modified_init_boot=True,
                )
            if isinstance(self.disk, LocalDisk):
                self.disk.preflight_boot_slot(self.slot)
        if action != "restore" and self._needs_hardware():
            fw = self.work / "firmware"
            self.fw_blobs = device_firmware.verify_required_firmware(
                slot=self.slot, labels_dir=LABELS, linux_fw_dir=fw)
            device_firmware.copy_verified_addon(self.backup / "addon", fw, self.slot)
            if isinstance(self.disk, LocalDisk):
                device_firmware.verify_live_fdt_zap_compatibility(
                    Path("/sys/firmware/fdt").read_bytes(), self.fw_blobs["opd2404-a750-zap-fw"])
                expected = self.device.get("wifi_sha256")
                summary = self.device.get("firmware_sha256")
                if self.pre_shrunk_volume and not (summary and expected):
                    raise ValueError("缺少在线预缩容的固件交接记录，请重新从 Android 启动安装器")
                if expected or summary:
                    wifi = self.backup / "addon/firmware/ath12k/WCN7850/hw2.0"
                    files = {name: (wifi / name).read_bytes() for name in device_firmware.WIFI_FIRMWARE}
                    for opt in device_firmware.OPTIONAL_WIFI_FIRMWARE:
                        opt_path = wifi / opt
                        if opt_path.is_file():
                            files[opt] = opt_path.read_bytes()
                    addon = self.backup / "addon" / device_firmware.VPU_ADDON
                    vpu = addon.read_bytes() if addon.is_file() else None
                    if summary and device_firmware.firmware_digest(self.fw_blobs, files, vpu) != summary:
                        raise ValueError("平板触控、图形、视频或无线固件与在线检查记录不一致")
                    if device_firmware.wifi_digest(files) != expected:
                        raise ValueError("平板选用的无线固件与本次预缩容记录不一致")
        # 仅在显式平板在线拉包路径启用会话外受控缓存（RUN/release-cache/v<ver>），避免 host-usb --wifi-ssid 与上传目录分裂。
        use_online_cache = bool(params.get("online_release_cache")) or bool(getattr(self, "_use_online_release_cache", False))
        safe_ver = re.sub(r"[^0-9A-Za-z._-]+", "_", str(params.get("version") or "unknown"))
        self.release = (RUN / "release-cache" / f"v{safe_ver}") if (use_online_cache and action != "restore") else (self.work / "release")
        self.cache = self.work / "apple"
        self.release.mkdir(parents=True, exist_ok=True)
        self.cache.mkdir()

    def _needs_hardware(self):
        return isinstance(self.disk, LocalDisk) or any(
            (LABELS / p).exists() for p in ("super", f"dtbo_{self.slot}", f"modem_{self.slot}"))

    def _require_recovery(self):
        if self.mapped_dm:
            self.disk.require_recovery(mapped_dm=self.mapped_dm)
        else:
            self.disk.require_recovery()

    def _verify_restore_commit(self):
        current = self.info()
        executor._preflight(current, expected_slot=self.slot, allow_erased_metadata=True)
        live = self.disk.read_gpt()
        before = _interrupted_restore(current, live, self.resume_receipt)
        after, hashes = executor._verify_backup(self.disk, self.backup, current, before)
        expected = _restore_receipt(before, after, current, self.slot, file_sha256(self.backup / "manifest.json"))
        if (live != self.initial_gpt or live != (self.before.primary, self.after.backup)
                or expected != self.resume_receipt or executor._raw(after) != executor._raw(self.after)):
            raise ValueError("无法确认上次恢复的写入边界")
        for name in executor.slot_triplet(self.slot):
            if self.disk.digest(name, self.disk.partition_size(name)) != hashes[name + ".img"]:
                raise ValueError(f"恢复检查点引导摘要不符 {name}")

    def _unlock(self):
        current = self.info(allow_erased_metadata=self.metadata_erased)
        allow_blank_metadata = bool(
            layout.detect_layout(self.before) == "installed_v2"
            and current.get("ota_unknown_reason") == "metadata_blank"
            and not current.get("ota_snapshot_pending")
            and (self.action == "restore"
                 or (self.action in ("upgrade", "reinstall") and is_pure_macos_layout(self.before)))
        )
        executor._preflight(
            current,
            expected_slot=self.slot,
            allow_erased_metadata=(self.metadata_erased or allow_blank_metadata),
        )
        for field in ("serial", "source_model", "project_id", "android_api", "os_version", "wifi_sha256", "firmware_sha256"):
            if self.device.get(field) != current.get(field):
                raise ValueError(f"平板身份或交接信息已改变 {field}")
        if self.disk.read_gpt() != self.initial_gpt:
            raise ValueError("磁盘布局已改变")
        if not self.writable:
            # Downloads and prelink can take minutes. Check the current source
            # and both boot-slot mappings again before relaxing the read-only lock.
            if self.action != "restore" and isinstance(self.disk, LocalDisk):
                _, hashes = executor._verify_backup(self.disk, self.backup, current, self.before)
                executor.verify_restore_source(
                    self.disk, self.backup, current, self.slot, hashes,
                    allow_modified_init_boot=True,
                )
                self.disk.preflight_boot_slot(self.slot)
            # 即使工具在切换后返回错误，也必须进入只读锁回流程；并建立独立 install-pending 事务锁。
            had_install_pending = boot_slot.has_install_pending(root=RUN)
            (RUN / boot_slot.RELOCK).touch(exist_ok=False)
            boot_slot.set_install_pending(f"action={self.action} slot={self.slot}", root=RUN)
            if not had_install_pending:
                self._created_install_pending = True
            self.read_only = False
            self.writable = True
            _run("blockdev", "--setrw", DISK)

    def preflight_release_and_environment(self, *, check_boot_inputs: bool = False):
        """在打开磁盘写权限或格式化任何暂存区前，完整校验发布包、用户态签名模块、内核预链接套件与本机设备树内存布局。"""
        if self.action == "restore":
            return
        req_sig = bool(self.params.get("require_signature", False)) if isinstance(self.params, dict) else False
        pub_keys = _normalize_inline_public_keys(
            self.params.get("public_keys") if isinstance(self.params, dict) else None,
            require_signature=req_sig,
        )
        if pub_keys is not None or req_sig:
            manifest = prebuilt.verify_release_dir(
                self.release,
                audit=True,
                public_keys=pub_keys,
                require_signature=req_sig,
            )
        else:
            manifest = prebuilt.verify_release_dir(self.release, audit=True)
        if isinstance(self.disk, LocalDisk) and manifest["version"] != (ROOT / "VERSION").read_text().strip():
            raise ValueError("安装器与目标发布包版本不一致")
        if (manifest["version"] != self.params["version"]
                or not {"boot", "kernel", "userland"} <= manifest["archives"].keys()):
            raise ValueError("发布包不完整或版本不符")
        tools = ["losetup", "mount", "umount", "mkfs.fat", "mcopy", "mmd", "mdir", "mdeltree"]
        if self.action in ("install", "reinstall"):
            tools.extend(["mkfs.ext4", "mkapfs", "apfsck"])
            if self.action == "install":
                if not self.keep_android_data:
                    tools.append("blkdiscard")
                elif self.pre_shrunk_volume is None:
                    tools.extend(["fsck.f2fs", "resize.f2fs"])
            if self.mapped_dm:
                tools.append("dmsetup")
        for tool in tools:
            if not shutil.which(tool):
                raise ValueError(f"基础系统缺少 {tool}")
        require_dev = self._needs_hardware()
        with tempfile.TemporaryDirectory(dir=self.work) as tmp:
            stage = Path(tmp)
            unpack_install_assets(self.release, manifest, stage)
            if require_dev:
                device_firmware.require_wifi_firmware(self.backup / "addon")
            adt_raw = (stage / "boot/kernel.macho.adt").read_bytes()
            offsets_raw = json.loads((stage / "boot/identity-offsets.json").read_bytes())
            prebuilt.audit_adt_template(adt_raw, offsets_raw)
            adt_probe = bytearray(adt_raw)
            nodes_probe = {}
            if assemble._walk_adt(adt_probe, 0, (), nodes_probe)[0] != len(adt_probe) or ("chosen",) not in nodes_probe:
                raise ValueError("模板 kernel.macho.adt 结构无效")
            assemble._apply_live_memory_envelope(
                adt_probe,
                nodes_probe[("chosen",)][3],
                require_hw=require_dev,
            )
            if self.action in ("install", "reinstall"):
                objects = _policies(stage, self.cache)
                declared = self.params.get("root_uploads") or {}
                for name in root_policy.NAMES:
                    raw = declared.get("apple/" + name + ".raw.dmg")
                    if raw and raw["size"] != objects[name][0]:
                        raise ValueError(f"{name} 明文长度与根策略不一致")

            if check_boot_inputs:
                from types import SimpleNamespace
                from tools.boot_hook import hook_boot_image

                boot_files = assemble._apple_files(self.cache, "upgrade")
                inputs = SimpleNamespace(inputs=boot_files, seed_settings=self.seed_settings,
                                         require_device_inputs=require_dev,
                                         root_device=None, boot_device=None)
                if (self.backup / "addon").is_dir():
                    shutil.copytree(self.backup / "addon", stage / "vendor/addon", symlinks=True)
                assemble._compose(inputs, stage)
                assemble._prelink(inputs, stage)
                if self.action in ("install", "reinstall"):
                    root_policy.load(self.cache / "root-policies.bin", kernel=stage / "kernel.macho")
                filename = f"boot_{self.slot}.img"
                stock = self.backup / filename
                image = hook_boot_image(stage0_path=stage / "boot/stage0.bin",
                                        uefi_path=stage / "boot/uefi.bin", android_path=stock,
                                        boot_bytes=stock.stat().st_size)
                if len(image) != stock.stat().st_size or executor._stock(image) != stock.read_bytes():
                    raise ValueError("临时启动镜像无法还原本机原厂 boot")
                (stage / filename).write_bytes(image)
                prepared = self.work / "prepared"
                prepared.mkdir()
                for name in ("kernel.macho", "trustcache", "addon.bin", filename):
                    source = stage / name
                    if not source.stat().st_size:
                        raise ValueError(f"只读组装输出为空 {name}")
                    self.prepared[name] = (source.replace(prepared / name), file_sha256(prepared / name))
                self.prepared_manifest = manifest
                self.prepared_inputs = {key: file_sha256(path) for key, path in boot_files.items()}
                esp_entries = []
                esp_dirs = 0
                boot_efi_dir = stage / "boot/EFI"
                if boot_efi_dir.is_dir():
                    for item in boot_efi_dir.rglob("*"):
                        if item.is_dir():
                            esp_dirs += 1
                        elif item.is_file():
                            esp_entries.append((item.stat().st_size, file_sha256(item)))
                unixnu_toml = stage / "boot/unixnu.toml"
                if unixnu_toml.is_file():
                    esp_entries.append((unixnu_toml.stat().st_size, file_sha256(unixnu_toml)))
                fw_extra = sum(len(blob) for blob in self.fw_blobs.values()) if self.fw_blobs else 0
                esp_entries.append((len(adt_raw) + fw_extra, None))
                vroot_policy = self.cache / "root-policies.bin"
                if vroot_policy.is_file():
                    esp_entries.append((vroot_policy.stat().st_size, file_sha256(vroot_policy)))
                self.prepared_esp_entries = esp_entries
                self.prepared_esp_dirs = esp_dirs

    def _estimate_reinstall_esp_free_bytes(self, esp_snapshot):
        """Estimate reclaimable bytes needed in `esp_snapshot` before any destructive reinstall write."""
        entries = list(getattr(self, "prepared_esp_entries", ()))
        for name in ("kernel.macho", "trustcache", "addon.bin"):
            item = self.prepared.get(name)
            if item:
                path, digest = item
                if Path(path).is_file():
                    entries.append((Path(path).stat().st_size, digest))
        if self.backup and Path(self.backup).is_dir():
            for item in Path(self.backup).iterdir():
                if item.is_file():
                    entries.append((item.stat().st_size, file_sha256(item)))
        # Reserve headroom for stage_boot_backup(slot, esp) (4 GPT/boot-LUN sector-*.bin files,
        # ~40-72 KiB total) and minor ADT property/RTC header growth before _apply() runs.
        entries.extend([(24 * 1024, None)] * 4)
        # Reserve clusters for EFI, EFI/UniXNU[/Payloads], EFI/CAIHONG[/backup[/boot-lun-gpt]]
        # plus any subdirectories carried by the release boot archive.
        dir_clusters = max(8, int(getattr(self, "prepared_esp_dirs", 0)) + 8)
        return esp_publish.estimate_required_free_bytes(
            esp_snapshot, entries, dir_clusters=dir_clusters)

    def prepare_storage(self, *, check_boot_inputs: bool = False):
        """收到第一份大镜像前完成全部发布包、签名组件、设备树内存图与引导输入核验，避免因缺少安装依赖提前缩容或改写数据。"""
        if self.action not in ("install", "reinstall") or self.cache.parent == INPUT:
            return
        # All entry points (including a USB root window) must satisfy the
        # same check. Resolve IPSW receipts and aliases in preflight.
        self.preflight_release_and_environment(check_boot_inputs=True)
        self._require_recovery()
        if self.action == "install" and self.keep_android_data and self.pre_shrunk_volume is not None:
            volume = self.pre_shrunk_volume
            original = self.before.userdata.size_bytes
            target = self.after.userdata.size_bytes
            f2fs_shrink.verify_pre_shrunk_volume(
                self.userdata_node, (volume.total_bytes, volume.used_bytes, volume.raw_head_sha256),
                partition_bytes=original)
            if not volume.total_bytes <= target <= original:
                raise f2fs_shrink.F2fsShrinkError("预缩容容量与目标分区不符")
        if self.action == "reinstall" and isinstance(self.disk, LocalDisk):
            esp_snapshot = self.work / "boot.fat"
            if esp_snapshot.is_file():
                required_free = self._estimate_reinstall_esp_free_bytes(esp_snapshot)
                esp_publish.preflight_volume(esp_snapshot, required_free_bytes=required_free)
                self.preflight_esp_digest = file_sha256(esp_snapshot)
        self._unlock()
        if self.action == "install" and self.keep_android_data and self.pre_shrunk_volume is None:
            target = self.after.userdata.size_bytes
            self._record_stage("shrink_start")
            volume = f2fs_shrink.shrink_f2fs_volume(self.userdata_node, target)
            if volume.mapped_dm != self.mapped_dm or volume.total_bytes > target:
                raise f2fs_shrink.F2fsShrinkError("缩容回读与计划不符")
            self._record_stage("userdata_shrunk")
            if self.mapped_dm:
                # 刷新分区表前释放旧范围，避免映射继续覆盖 macOS 分区。
                _run("dmsetup", "remove", self.mapped_dm)
                self.mapped_dm = None
                self.disk.require_recovery()
        # 只借用未来的 Data，禁用块级 discard，根窗口回读完成后单独关闭暂存挂载及其 loop。
        self.scratch = self.windows.enter_context(ExitStack())
        self.scratch_device = self.scratch.enter_context(_loop(self.after.by_name("unixnu-data")))
        self._record_stage("scratch_start")
        _run("mkfs.ext4", "-F", "-q", "-m", "0", "-E", "nodiscard", self.scratch_device)
        self._record_stage("scratch_staged")
        INPUT.mkdir(parents=True, exist_ok=True)
        _run("mount", "-t", "ext4", "-o", "nodev,nosuid", self.scratch_device, INPUT)
        self.scratch.callback(_run, "umount", INPUT)
        apple_inputs._guard_target(INPUT)
        self.cache = shutil.copytree(self.cache, INPUT / "apple")

    def _check_root_uploads(self):
        declared = self.params.get("root_uploads")
        if not isinstance(declared, dict) or len(declared) != len(apple_inputs.ROOT_COMPONENTS):
            raise ValueError("缺少完整的根组件上传清单，请更新电脑安装器")
        lengths = []
        for component in apple_inputs.ROOT_COMPONENTS:
            raw, encrypted = (f"apple/{component}" + ext for ext in (".raw.dmg", ".aea"))
            if (raw in declared) == (encrypted in declared):
                raise ValueError(f"根组件必须只声明一种格式 {component}")
            entry = declared[raw if raw in declared else encrypted]
            if (not isinstance(entry, dict) or type(entry.get("size")) is not int or entry["size"] <= 0
                    or not re.fullmatch("[0-9a-f]{64}", str(entry.get("sha256", "")))):
                raise ValueError(f"根组件长度或摘要无效 {component}")
            lengths.append(entry["size"])
            if raw in declared:
                if entry["sha256"] != layout.BOARD["root"][component.lower() + "_image_sha256"]:
                    raise ValueError(f"根组件摘要与板级配置不一致 {component}")
            else:
                key = (self.work / (component + ".pem")).read_bytes()
                with (self.work / (component + ".header")).open("rb") as stream:
                    _verify_archive_key(stream, key=key)
                    if stream.tell() >= entry["size"] or stream.read(1):
                        raise ValueError(f"AEA 组件头长度无效 {component}")
        # Encrypted sizes describe the scratch space. The policy independently
        # supplies the plaintext and table sizes for the final root windows.
        if all(name.endswith(".raw.dmg") for name in declared):
            root_policy.window_end(lengths)
        if sum(lengths) > layout.CFG["root_gib"] << 30:
            raise ValueError("根组件总长度超过板级容量")
        return declared

    def upload_path(self, name, offset, size, *, digest=None):
        if not self.session or self.assembled or self.action == "restore":
            raise ValueError("当前事务未开放上传")
        release = (prebuilt.MANIFEST_NAME, prebuilt.SUMS_NAME, prebuilt.SIGNATURE_NAME,
                   prebuilt.INSTALLER_NAME, *prebuilt.ARCHIVE_NAMES.values())
        if name in ("release/" + n for n in release) and offset is None and not self.writable:
            return self.release / Path(name).name
        if name in ("apple/" + n for n in assemble.BOOT_INPUTS) and offset is None and not self.writable:
            return self.cache / Path(name).name
        if self.action in ("install", "reinstall") and name.startswith("apple/"):
            for component in apple_inputs.ROOT_COMPONENTS:
                if name in (f"apple/{component}.pem", f"apple/{component}.header"):
                    limit = (1 << 16) if name.endswith(".pem") else (1 << 20) + 12
                    if self.writable or offset is not None or not 0 < size <= limit:
                        raise ValueError("密钥或 AEA 头只能在只读阶段整文件上传")
                    return self.work / Path(name).name
                if name in (f"apple/{component}.raw.dmg", f"apple/{component}.aea"):
                    declared = self._check_root_uploads()
                    if (offset != 0 or declared.get(name) != {"size": size, "sha256": digest}
                            or (self.cache / Path(name).name).exists()):
                        raise ValueError("根组件上传与已确认清单不一致或重复上传")
                    self.prepare_storage()
                    path = self.cache / Path(name).name
                    apple_inputs._guard_target(path)
                    with path.open("a+b") as stream:
                        if stream.tell() < offset + size:
                            stream.truncate(offset + size)
                    return path
        raise ValueError("上传目标不在本次安装计划内")

    def _assemble(self):
        if self.action == "restore":
            raise ValueError("恢复无需组装")
        install = self.action in ("install", "reinstall")
        devices = {}
        if install:
            if not self.writable or self.cache.parent != INPUT:
                raise ValueError("尚未接收根镜像")
            _prepare_roots(self.cache, key_dir=self.work)
            devices["root_device"] = self.windows.enter_context(_loop(self.after.by_name("unixnu-root")))
            devices["data_device"] = self.scratch_device
        require_dev = self._needs_hardware()
        plan = assemble.plan_assembly(self.release, self.cache, self.work,
                                      mode="install" if install else "upgrade",
                                      serial=self.device["serial"], firmware_dir=self.backup,
                                      seed_settings=self.seed_settings, slot=self.slot,
                                      require_device_inputs=require_dev,
                                      reference_utc=self._current_reference_utc(),
                                      reference_utc_anchor=self.reference_utc_anchor, **devices)
        if isinstance(self.disk, LocalDisk) and plan.manifest["version"] != (ROOT / "VERSION").read_text().strip():
            raise ValueError("安装镜像与发布版本不匹配")
        if plan.manifest["version"] != self.params["version"]:
            raise ValueError("发布版本不匹配")
        if install:
            if (not self.prepared or self.prepared_manifest != plan.manifest
                    or any(file_sha256(plan.inputs[k]) != h for k, h in self.prepared_inputs.items())):
                raise ValueError("只读组装之后引导输入或归档发生变化")
            for source, expected in self.prepared.values():
                if file_sha256(source) != expected:
                    raise ValueError(f"只读组装输出损坏 {source.name}")
        with ExitStack() as stack:
            local = assemble._LocalRunner(plan, stack)

            def step(name, current):
                if install and name == "extract_vendor_firmware":
                    # 厂商文件和引导备份已在只读组装中消费。
                    return
                if install and name in ("prelink_kernel", "compose_addon_and_trustcache"):
                    files = ("kernel.macho",) if name == "prelink_kernel" else ("addon.bin", "trustcache")
                    for filename in files:
                        self.prepared[filename][0].replace(local.stage / filename)
                elif install and name == "hook_boot_a":
                    part = executor.slot_boot_partition(self.slot)
                    filename = part + ".img"
                    self.prepared[filename][0].replace(local.candidate(part, self.work / filename))
                    local.outputs["boot_image"] = local.outputs[part]
                elif name == "stamp_adt_and_vroot" and self.fw_blobs is not None:
                    assemble._stamp(current, local.stage, verified_fw=self.fw_blobs)
                elif name == "stage_root_windows":
                    self._record_stage("root_write_start")
                    local(name, current)
                elif name == "seed_data_volume":
                    _verify_roots(current)
                    objects = root_policy.load(self.cache / "root-policies.bin")
                    root_policy.check_windows(current.root_device, objects)
                    self._record_stage("root_verified")
                    self.scratch.close()
                    os_window = current.windows[0]
                    with (_loop(self.after.by_name("unixnu-data")) as data,
                          _loop(self.after.by_name("unixnu-root"), offset=os_window.offset,
                                size=os_window.size, read_only=True) as system):
                        self._record_stage("data_seed_start")
                        _seed(system, data, settings=current.seed_settings)
                    self._record_stage("data_seeded")
                else:
                    local(name, current)

            assemble.run_assembly(plan, runner=step)
            if self.action in ("upgrade", "reinstall"):
                # Preserve the already verified dump without a second 1 GiB
                # copy. Publishing replaces boot.fat with a different inode.
                if isinstance(self.disk, LocalDisk):
                    self.disk.check_update_mapping(self.before)
                    if self.action == "upgrade":
                        policy = root_policy.load(local.stage / "root.vroot", check_tables=False)
                        root_policy.check_windows(self.disk.node("unixnu-root"), policy, verify_images=True)
                self.previous_esp = self.work / "previous-esp.fat"
                os.link(self.work / "boot.fat", self.previous_esp)
                self.previous_esp_digest = file_sha256(self.previous_esp)
            local.publish()
        boot = self.work / f"boot_{self.slot}.img"
        if (boot.stat().st_size != (self.backup / boot.name).stat().st_size
                or executor._stock(boot.read_bytes()) != (self.backup / boot.name).read_bytes()):
            raise ValueError("启动镜像与原厂备份不符")
        esp = self.work / "boot.fat"
        for directory in ("::/EFI/CAIHONG", "::/EFI/CAIHONG/backup"):
            if subprocess.run(["mdir", "-i", esp, directory], capture_output=True).returncode:
                _run("mmd", "-i", esp, directory)
        for item in self.backup.iterdir():
            if item.is_file():
                _run("mcopy", "-o", "-i", esp, item, "::/EFI/CAIHONG/backup/")
        if self.action == "install" and isinstance(self.disk, LocalDisk):
            receipt = dict(self._backup_index(), format=INSTALL_RECEIPT_FORMAT,
                           stages=["backup_verified"], keep_android_data=self.keep_android_data,
                           commit_boot_sha256=file_sha256(boot))
            marker = self.work / "install.json"
            atomic_write(marker, json.dumps(receipt, sort_keys=True).encode())
            _run("mcopy", "-o", "-i", esp, marker, INSTALL_RECEIPT)
            copied = self.work / "install-readback.json"
            _run("mcopy", "-i", esp, INSTALL_RECEIPT, copied)
            if copied.read_bytes() != marker.read_bytes():
                raise ValueError("安装检查点回读不符")
        # A digest of the FAT image alone does not prove the backup is readable.
        if isinstance(self.disk, LocalDisk):
            self.disk.stage_boot_backup(self.slot, esp)
            if self.action in ("upgrade", "reinstall"):
                esp_publish.prepare(self.previous_esp, esp)
            _verify_esp_backup(esp, self.backup, self.slot)
        self.hashes = {p.name: file_sha256(p) for p in (boot, esp)}
        self.assembled = True

    def _apply(self):
        boot_slot.check_hold()
        if self.action != "restore" and not self.assembled:
            raise ValueError("请先完成组装")
        self.windows.close()
        self.disk.require_recovery()
        if self.action == "reinstall" and isinstance(self.disk, LocalDisk):
            esp_snapshot = self.work / "boot.fat"
            if self.previous_esp and self.previous_esp.is_file():
                prev_digest = file_sha256(self.previous_esp)
                if self.previous_esp_digest and prev_digest != self.previous_esp_digest:
                    raise esp_publish.PreWriteValidationError("提交前旧 ESP 原件摘要已变化")
                if self.preflight_esp_digest and prev_digest != self.preflight_esp_digest:
                    raise esp_publish.PreWriteValidationError("提交前旧 ESP 与预检快照不一致")
                if esp_snapshot.is_file():
                    esp_publish.verify_staged_pair(self.previous_esp, esp_snapshot)
            elif esp_snapshot.is_file():
                required_free = self._estimate_reinstall_esp_free_bytes(esp_snapshot)
                esp_publish.preflight_volume(esp_snapshot, required_free_bytes=required_free)
        self._unlock()
        opts = dict(execute=True, work=self.work / "transaction", backup=self.backup,
                    keep_android_data=self.keep_android_data, erase_userdata=not self.keep_android_data)
        if self.action == "restore":
            if self.resume_receipt:
                # No discard and no boot rewrite on this path, even on retry.
                self._verify_restore_commit()
                self._record_stage("restore_gpt_resume")
                executor._apply(self.disk, self.before, self.after,
                                on_gpt_written=lambda: self._record_stage("gpt_written"))
                self._record_stage("gpt_committed")
            else:
                tx_params = self.params if isinstance(self.params, dict) else {}
                restore_opts = dict(
                    opts,
                    allow_mismatched_baseline=bool(tx_params.get("allow_mismatched_baseline", False)),
                    allow_modified_init_boot=bool(tx_params.get("allow_modified_init_boot", True)),
                    on_restore_start=lambda: self._record_stage("restore_start"),
                )
                executor.cmd_restore_android(self.disk, restore_opts)
            boot_slot.clear_install_pending(root=RUN)
            self._record_stage("restore_committed")
            return
        esp = self.work / "boot.fat"
        boot_part = executor.slot_boot_partition(self.slot)
        boot = self.work / f"{boot_part}.img"
        if any(file_sha256(p) != self.hashes[p.name] for p in (esp, boot)):
            raise ValueError("待提交的启动镜像发生变化")
        if self.action in ("upgrade", "reinstall"):
            # Reinstall has already seeded macOS volumes. Only its boot
            # publication belongs to this rollback set; never unlock the
            # reboot guard for a partial reinstall of the OS or Data volume.
            executor._verify_backup(self.disk, self.backup, self.device, self.before)
            if self.disk.read_gpt() != executor._raw(self.before):
                raise ValueError("提交启动镜像前 GPT 发生变化")
            retained = RUN / boot_slot.UNDO_DIR
            self._record_stage(self.action + "_start")
            try:
                executor.cmd_update(self.disk, dict(opts, esp_image=esp, boot_image=boot, esp_preassembled=True,
                                                    prepare_undo=self._prepare_undo,
                                                    finish_undo=self._drop_undo,
                                                    previous_esp=self.previous_esp,
                                                    previous_esp_digest=self.previous_esp_digest))
            except (executor.UpdateRollbackError, boot_slot.BootSlotDamagedError) as exc:
                # Keep the pre-write log even if tmpfs is too full to refresh it.
                if retained.is_dir():
                    boot_slot.set_reboot_block(f"升级回滚未完成，已保留内存备份 {retained}", root=RUN)
                    with suppress(OSError):
                        atomic_write(retained / "install-state.json",
                                     (opts["work"] / "install-state.json").read_bytes())
                    raise RuntimeError(f"请勿重启，先用 export-undo 导出 {retained}。{exc}") from exc
                raise
            except Exception:
                # 升级失败但已干净回滚（未保留 upgrade-undo 且无紧急阻断锁），待只读回锁核验通过后清除 install-pending。
                if self.action == "upgrade" and not retained.is_dir() and not (RUN / boot_slot.REBOOT_BLOCK).exists():
                    self._rollback_clean = True
                raise
            if retained.is_dir():
                self._drop_undo()
            boot_slot.clear_install_pending(root=RUN)
            self._record_stage(self.action + "_committed")
            return
        tx = executor._Transaction(self.disk, opts, "install", opts["work"])
        if tx.slot != self.slot:
            raise ValueError("事务期间活动槽位已改变")
        tx.start(self.after, self.backup, self.hashes)
        _, original = executor._verify_backup(self.disk, self.backup, self.device, self.before)
        guard = self.work / "guard.img"
        nvram_part = self.after.by_name("macos_nvram")
        boot_esp_part = self.after.by_name("unixnu-boot")
        atomic_write(guard, boot_guard.initial_image(nvram_part.size_bytes))
        # 先把含完整原厂备份的启动卷落到目标范围，再发布指向该范围的 GPT。
        tx.step("write_boot_esp", lambda: _stage_partition(boot_esp_part, esp,
                                                          self.hashes[esp.name]))
        tx.step("init_nvram", lambda: _stage_partition(nvram_part, guard,
                                                       file_sha256(guard)))
        self._record_stage("esp_and_nvram_staged")
        tx.partition(self.after, on_gpt_written=lambda: self._record_stage("gpt_written"))
        self._record_stage("gpt_committed")
        if getattr(self, "progress_lost", False) or (self.progress_barrier and not self.progress_barrier()):
            self.progress_lost = True
            raise RuntimeError("GPT 已提交并回读，USB 进度发送中断，已停止后续擦除与引导写入")
        if not self.keep_android_data:
            for name in ("userdata", "metadata"):
                def _do_erase(target_name=name):
                    self.disk.erase(target_name)
                    self._record_stage(f"{target_name}_erased")
                    if target_name == "metadata":
                        self.metadata_erased = True
                        tx.state.details["metadata_erased"] = True
                        tx.state.save(tx.work)
                tx.step("erase_" + name, _do_erase)
            if "erase_metadata" in tx.state.completed_steps:
                self.metadata_erased = True
        executor._preflight(
            self.info(allow_erased_metadata=self.metadata_erased),
            expected_slot=self.slot,
            allow_erased_metadata=self.metadata_erased,
        )
        if self.disk.read_gpt() != executor._raw(self.after):
            raise ValueError("提交启动镜像前 GPT 发生变化")
        tx.step(f"commit_{boot_part}", lambda: _commit_boot(self.disk, boot, self.hashes[boot.name],
                                                          self.backup / boot.name, original[boot.name],
                                                          slot=self.slot))
        self._record_stage("boot_committed")
        outcome = tx.mark_slot(self.slot, self.backup)
        self._record_stage("boot_slot_" + outcome)
        tx.finish()
        boot_slot.clear_install_pending(root=RUN)

    def _same_transaction_params(self, incoming: dict) -> bool:
        if not isinstance(incoming, dict) or self.params is None:
            return False
        ignore = {"host_utc"}
        left = {k: v for k, v in incoming.items() if k not in ignore}
        right = {k: v for k, v in self.params.items() if k not in ignore}
        return left == right

    def execute(self, verb, params):
        try:
            if verb == "lock-disk":
                self.close()
                if (RUN / boot_slot.RELOCK).exists():
                    with work_lock(RUN):
                        self.writable = True
                        self._lock_read_only()
                return {"ok": True, **self._recovery_status(probe_disk=False)}
            elif verb == "unlock-disk":
                self._begin(params)
            elif verb == "wifi-setup" and not self.session:
                if (params.get("action") not in ACTIONS or params.get("confirmed") is not True
                        or params.get("serial") != self.info()["serial"]):
                    raise ValueError("未确认本机安装请求")
                wifi_config(params.get("wifi_ssid"), params.get("wifi_psk"),
                            security=params.get("wifi_security"))
                _normalize_inline_public_keys(
                    params.get("public_keys"),
                    require_signature=bool(params.get("require_signature", False)),
                )
                with work_lock(RUN):
                    if _read(RUN / "setup-status") in ("starting", "running") or (RUN / "setup.json").exists():
                        raise RuntimeError("平板正在安装")
                    # 内核参数启动的协调器等待 USB 交接。其余情况启动独立进程。
                    wifi_params = dict(params)
                    if wifi_params.get("action") != "restore":
                        wifi_params["online_release_cache"] = True
                    atomic_write(RUN / "setup-status", b"starting\n")
                    wrote_setup_json = False
                    try:
                        if (RUN / "waiting").exists():
                            atomic_write(RUN / "setup.json", json.dumps(wifi_params).encode())
                            wrote_setup_json = True
                            return {"started": True}
                        with (RUN / "setup.log").open("ab") as log:
                            child = subprocess.Popen([sys.executable, __file__, "--stdin"], stdin=subprocess.PIPE,
                                                     stdout=log, stderr=log, start_new_session=True)
                            child.stdin.write(json.dumps(wifi_params).encode())
                            child.stdin.close()
                        return {"started": True}
                    except BaseException:
                        if wrote_setup_json:
                            (RUN / "setup.json").unlink(missing_ok=True)
                        atomic_write(RUN / "setup-status", b"failed\n")
                        raise
            elif not self.session or not self._same_transaction_params(params):
                raise ValueError("事务参数不匹配")
            elif verb == "run-assemble" and not self.assembled:
                if params.get("host_utc") is not None:
                    self._set_reference_utc(params["host_utc"])
                    self.params["host_utc"] = params["host_utc"]
                self._assemble()
            elif verb == "run-apply":
                self._apply()
                self.close()
            else:
                raise ValueError("事务步骤无效")
            return {"ok": True}
        except Exception as exc:
            try:
                wrapped = self.wrap_failure(exc)
            finally:
                try:
                    self.close()
                except Exception as cleanup:
                    raise RuntimeError(f"{exc}，清理失败，须核实磁盘只读状态 {cleanup}") from exc
            if isinstance(wrapped, BaseException) and wrapped is not exc:
                raise wrapped from exc
            raise
        except BaseException:
            self.close()
            raise


def setup_wifi(params, *, runtime=None, runner=subprocess.run, connected=False, progress=None):
    runtime = runtime or TabletRuntime()
    proxy = params.get("proxy") or kernel_option("pad.http_proxy")
    action = params["action"]
    if action in ("install", "reinstall") and params.get("wifi_ssid"):
        macos_seed.format_wifi_profile(params["wifi_ssid"], params.get("wifi_psk"), params.get("wifi_security"))
    try:
        if action != "restore" and connected and params.get("wifi_ssid"):
            connected = _wifi_ready(params["wifi_ssid"], runner)
        if action != "restore" and not connected:
            connect_wifi(params.get("wifi_ssid"), params.get("wifi_psk"),
                         security=params.get("wifi_security"), runner=runner)
        if isinstance(runtime, TabletRuntime):
            runtime._use_online_release_cache = (action != "restore")
        runtime.execute("unlock-disk", params)
        if action != "restore":
            downloads = {}
            total = None
            resumed_bytes = sum(
                p.stat().st_size
                for p in runtime.release.glob("*.partial")
                if p.is_file() and not p.is_symlink() and not p.name.endswith(".chunks.partial")
            )

            def release_progress(name, done, size):
                nonlocal total
                if name == prebuilt.MANIFEST_NAME or size is None:
                    return
                if total is None:
                    manifest_file = runtime.release / prebuilt.MANIFEST_NAME
                    if not manifest_file.is_file():
                        return
                    try:
                        manifest = json.loads(manifest_file.read_bytes())
                    except (OSError, ValueError):
                        return
                    total = sum(entry["size"] for entry in manifest["archives"].values())
                    total += manifest.get("installer", {}).get("size", 0)
                downloads[name] = done
                done_sum = sum(downloads.values())
                if resumed_bytes > 0:
                    try:
                        progress(0, done_sum, total, resumed=min(resumed_bytes, done_sum))
                    except TypeError:
                        progress(0, done_sum, total)
                else:
                    progress(0, done_sum, total)

            req_sig = bool(params.get("require_signature", False))
            pub_keys = _normalize_inline_public_keys(
                params.get("public_keys"),
                require_signature=req_sig,
            )
            dl_kwargs = dict(
                version=params["version"],
                release_base=params.get("release_base", prebuilt.DEFAULT_RELEASE_BASE),
                proxy=proxy,
                progress_cb=release_progress if progress else None,
            )
            if pub_keys is not None:
                dl_kwargs["public_keys"] = pub_keys
            if req_sig:
                dl_kwargs["require_signature"] = True
            try:
                sig = inspect.signature(prebuilt.download_release).parameters
                if ("parallel_workers" in sig
                        or any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.values())):
                    dl_kwargs["parallel_workers"] = int(params.get("parallel_workers", 4))
            except (TypeError, ValueError):
                pass
            prebuilt.download_release(runtime.release, **dl_kwargs)
            runtime.preflight_release_and_environment(check_boot_inputs=False)
            if progress:
                progress(1)

            def _prepare_before_roots():
                runtime.prepare_storage(check_boot_inputs=True)
                return runtime.cache

            fetch_kwargs = {}
            if action in ("install", "reinstall"):
                fetch_kwargs["before_roots"] = _prepare_before_roots
            if progress:
                progress(2)
                fetch_apple(params.get("ipsw"), runtime.cache, action, proxy,
                            progress=lambda done, total: progress(2, done, total),
                            **fetch_kwargs)
                progress(3)
            else:
                fetch_apple(params.get("ipsw"), runtime.cache, action, proxy, **fetch_kwargs)
            if action in ("install", "reinstall") and runtime.cache.parent != INPUT:
                runtime.prepare_storage(check_boot_inputs=True)
            assemble_params = dict(params)
            live_utc = apple_inputs.latest_network_utc() or int(time.time())
            if live_utc >= device_firmware.EARLIEST_VALID_UTC:
                assemble_params["host_utc"] = live_utc
            runtime.execute("run-assemble", assemble_params)
        if progress:
            progress(4)
            if action == "restore":
                # 恢复完全离线，按三个原厂引导分区的实际回读量计进度。
                verified = {}
                total_bytes = sum((runtime.backup / name).stat().st_size
                                  for name in executor.slot_boot_files(runtime.slot))

                def readback(name, done):
                    verified[name] = done
                    progress(4, sum(verified.values()), total_bytes)

                runtime.disk.readback_progress = readback
        runtime.execute("run-apply", params)
    except Exception as exc:
        wrapped = runtime.wrap_failure(exc)
        if isinstance(wrapped, BaseException) and wrapped is not exc:
            raise wrapped from exc
        raise
    finally:
        if progress and action == "restore":
            runtime.disk.readback_progress = None
        primary = sys.exception()
        try:
            try:
                runtime.close()
            finally:
                if action != "restore":
                    _stop_wifi()
        except Exception as cleanup:
            if primary is not None:
                raise RuntimeError(f"{primary}，锁盘清理失败 {cleanup}") from primary
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stdin", action="store_true")
    parser.add_argument("--proxy")
    parser.add_argument("--wifi-ssid")
    parser.add_argument("--wifi-psk")
    parser.add_argument("--wifi-security", choices=("open", "wpa2-psk", "wpa3-sae"))
    parser.add_argument("--config", type=Path, default=RUN / "setup.json")
    args = parser.parse_args()
    try:
        if args.stdin:
            params = json.load(sys.stdin)
        elif args.config.is_file():
            params = json.loads(args.config.read_bytes())
        elif args.wifi_ssid or kernel_option("pad.wifi_ssid"):
            params = dict(action=kernel_option("pad.action") or "install",
                          confirmed=kernel_option("pad.apply") == "1",
                          erase_userdata=kernel_option("pad.erase_userdata") == "1",
                          wifi_ssid=kernel_option("pad.wifi_ssid"),
                          wifi_security=kernel_option("pad.wifi_security"))
        else:
            marker = RUN / "waiting"
            marker.touch()
            try:
                while not args.config.is_file():
                    time.sleep(0.25)
                params = json.loads(args.config.read_bytes())
                args.config.unlink()
            finally:
                marker.unlink(missing_ok=True)
        for key in ("proxy", "wifi_ssid", "wifi_psk", "wifi_security"):
            if getattr(args, key):
                params[key] = getattr(args, key)
        params.setdefault("version", (ROOT / "VERSION").read_text().strip())
        params.setdefault("serial", device_info()["serial"])
        if params.get("action") != "restore":
            params.setdefault("online_release_cache", True)
    except Exception:
        atomic_write(RUN / "setup-status", b"failed\n")
        raise
    from installer.tablet_server import heartbeat
    done = threading.Event()

    def watch():
        while not done.wait(10):
            heartbeat()

    threading.Thread(target=watch, daemon=True).start()
    atomic_write(RUN / "setup-status", b"running\n")
    try:
        setup_wifi(params)
        atomic_write(RUN / "setup-status", b"complete\n")
    except Exception:
        atomic_write(RUN / "setup-status", b"failed\n")
        raise
    finally:
        done.set()


if __name__ == "__main__":
    main()
