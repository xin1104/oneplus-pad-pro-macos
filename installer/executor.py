# SPDX-License-Identifier: BSD-2-Clause-Patent
"""默认只读的安装、更新和恢复事务。"""

from contextlib import suppress
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from typing import Protocol

from tools import boot_hook
from . import baseline, boot_guard, boot_slot
from .esp_publish import PreWriteValidationError, clear_guard
from .baseline import evaluate_baseline_and_downgrade, inspect_stock_package, normalize_slot, parse_boot_header
from .host import HostTransport, prepare_esp
from .layout import (
    GPT, SECTOR, detect_layout, parse_gpt, plan_at_esp_lba, plan_layout,
    plan_verified_v2_at_esp_lba, pure_macos_esp_lba,
)
from .state import InstallState, atomic_write, file_sha256, save_json, sha256, work_lock

TRIPLET_A = ("init_boot_a", "vendor_boot_a", "boot_a")
TRIPLET_B = ("init_boot_b", "vendor_boot_b", "boot_b")
ALL_BOOT_PARTITIONS = (*TRIPLET_A, *TRIPLET_B)
TRIPLET = TRIPLET_A
GPT_FILES = ("gpt-primary.bin", "gpt-backup.bin")
BOOT_FILES = tuple(name + ".img" for name in TRIPLET)


def slot_triplet(slot):
    return TRIPLET_A if normalize_slot(slot) == "a" else TRIPLET_B


def slot_boot_partition(slot):
    return slot_triplet(slot)[-1]


def slot_boot_files(slot):
    return tuple(name + ".img" for name in slot_triplet(slot))


def manifest_slot(manifest):
    if "slot" in manifest:
        return normalize_slot(manifest["slot"])
    for slot in ("a", "b"):
        if f"boot_{slot}.img" in manifest.get("sha256", {}):
            return slot
    raise ValueError("备份清单缺少槽位信息")


def _check_manifest_slot(manifest, info):
    recorded = manifest_slot(manifest)
    live = normalize_slot(info.get("current_slot"))
    if live != recorded:
        raise ValueError(f"当前活动槽位 {live.upper()} 与备份记录的 {recorded.upper()} 槽不一致，"
                         f"请在原备份的 {recorded.upper()} 槽启动后重试")
    return recorded


class DeviceTransport(Protocol):
    def query(self) -> dict: ...
    def require_recovery(self) -> None: ...
    def mark_boot_slot_successful(self, slot: str, *, backup_dir: Path) -> bool: ...
    def read_gpt(self) -> tuple[bytes, bytes]: ...
    def write_gpt(self, primary: bytes, backup: bytes) -> None: ...
    def refresh(self, gpt: GPT) -> None: ...
    def partition_size(self, name: str) -> int: ...
    def read_partition(self, name: str) -> bytes: ...
    def dump_esp(self, path: Path) -> None: ...
    def write_partition(self, name: str, path: Path) -> None: ...
    def digest(self, name: str, size: int) -> str: ...
    def erase(self, name: str) -> None: ...
    def shrink(self, before: GPT, new_size: int) -> None: ...
    def trial_boot(self, image: Path) -> bool: ...
    def switch(self, target: str, no_reboot: bool) -> None: ...


def _need(ok, message):
    if not ok:
        raise ValueError(message)


def _opt(opts, name, default=None):
    return opts.get(name, default) if isinstance(opts, dict) else getattr(opts, name, default)


def _parse(info, raw):
    return parse_gpt(*raw, info["total_sectors"], info.get("sector_size", SECTOR))


def cmd_inspect(transport: DeviceTransport):
    info = transport.query()
    if info.get("mode") == "fastboot":
        if info.get("layout") == "installed_v2" and hasattr(transport, "fetch_guard"):
            info["guard"] = transport.fetch_guard()
    else:
        try:
            table = _parse(info, transport.read_gpt())
            info["layout"] = detect_layout(table)
            info["disk_guid"] = table.disk_guid
            if info["layout"] == "installed_v2":
                state = boot_guard.load(transport.read_partition("macos_nvram"))
                info["guard"] = vars(state)
        except (OSError, subprocess.SubprocessError, ValueError):
            if info.get("has_root") is False:
                _say("未获取 Android Root 权限，已跳过分区表与启动守卫深度读取")
            else:
                _say("分区读取失败，请检查 root 权限")
    ram_text = f"{info['ram_gib']} GiB" if info.get("ram_gib") is not None else "未知"
    storage_gib = info["storage_bytes"] / (1 << 30) if info.get("storage_bytes") else None
    storage_text = f"{storage_gib:.1f} GiB" if storage_gib is not None else "未知"
    unlocked_val = info.get("unlocked")
    unlocked_text = "已解锁" if unlocked_val is True else ("未解锁" if unlocked_val is False else "未知")
    layout_map = {
        "stock": "原厂布局（未安装 macOS）",
        "installed_v2": "双系统布局（含启动守卫分区）",
        "installed_legacy": "旧版双系统三分区布局",
    }
    layout_text = layout_map.get(info.get("layout"), info.get("layout") or "未知")
    guard_info = info.get("guard")
    if isinstance(guard_info, dict):
        guard_text = (f"引导={guard_info.get('launcher', 0)} 载荷={guard_info.get('boot_bin', 0)} "
                      f"macOS={guard_info.get('macos', 0)} Linux={guard_info.get('linux_os', 0)}")
    else:
        guard_text = "未启用"
    _say(f"连接模式: {info.get('mode') or '未知'}")
    _say(f"设备机型: {info.get('model') or '未知'} ({info.get('serial') or '未知'})")
    _say(f"内存存储: {ram_text} / {storage_text}")
    _say(f"引导状态: 槽位 {info.get('current_slot') or '未知'} · Bootloader {unlocked_text}")
    _say(f"分区布局: {layout_text}")
    _say(f"启动守卫: {guard_text}")
    if baseline.is_coloros17_or_newer(info):
        _say(f"基线提示: {baseline.COLOROS17_FASTBOOT_NOTICE}")
    return info


def cmd_baseline_check(transport: DeviceTransport, package_path=None):
    package = inspect_stock_package(package_path) if package_path else None
    if package:
        _say("分区", ", ".join(package.partitions) or "未知")
        for warning in package.warnings:
            _say(warning)
    info = transport.query()
    if package and info.get("rollback_index") is None and hasattr(transport, "rollback_index"):
        info["rollback_index"] = transport.rollback_index()
    result = evaluate_baseline_and_downgrade(info, package)
    _say(result.status, result.message)
    return result


def cmd_switch(transport: DeviceTransport, target, no_reboot=False):
    _need(target in ("android", "macos", "menu", "fastboot"), "无效启动目标")
    transport.switch(target, no_reboot)


def _preflight(info, *, expected_slot=None, allow_erased_metadata=False):
    checked = dict(info) if isinstance(info, dict) else info
    if (allow_erased_metadata and isinstance(checked, dict)
            and checked.get("ota_snapshot_unknown") and not checked.get("ota_snapshot_pending")):
        if checked.get("ota_unknown_reason") == "metadata_blank":
            checked["ota_snapshot_unknown"] = False
    result = evaluate_baseline_and_downgrade(checked)
    _need(result.ready, f"{result.status} {result.message}")
    if expected_slot is not None:
        _need(normalize_slot(info.get("current_slot")) == expected_slot, "事务期间活动槽位已改变")
    _need(info.get("serial") and info.get("sector_size", SECTOR) == SECTOR, "设备标识或扇区大小无效")
    threshold = 15 if info.get("charging") is True else 30
    _need(threshold <= (info.get("battery_percent") or 0) <= 100, f"电量至少需要 {threshold}%")


def _stock(data, supplied=None):
    boot = boot_hook.read_android_v4(data)
    if boot["hook"]:
        if boot["hook"][0]:
            data = boot_hook.restore(boot)
        elif supplied:
            data = boot_hook.read_regular(supplied, boot_hook.MAX_BYTES)
        else:
            raise ValueError("独立启动镜像需要 --stock-boot-backup")
        boot = boot_hook.read_android_v4(data)
    _need(not boot["hook"], "备份含有 Stage 0")
    boot_hook.inspect_android_kernel(boot["kernel"])
    return data


def _full_read(t, name):
    data = t.read_partition(name)
    _need(data and len(data) == t.partition_size(name), f"{name} 读取不完整")
    return data


def _verify_backup_with_slot(t, folder, info, current):
    manifest = json.loads((folder / "manifest.json").read_text(encoding="utf-8"))
    slot = _check_manifest_slot(manifest, info)
    _need(manifest["serial"] == info["serial"] and manifest["disk_guid"] == current.disk_guid,
          "备份序列号或磁盘 GUID 不匹配")
    for name in GPT_FILES + slot_boot_files(slot):
        path = folder / name
        _need(path.is_file() and file_sha256(path) == manifest["sha256"].get(name), f"{name} 备份摘要不符")
    table = _parse(info, tuple((folder / name).read_bytes() for name in GPT_FILES))
    u_idx = table.userdata_index
    _need(table.disk_guid == current.disk_guid and detect_layout(table) == "stock"
          and current.userdata_index == u_idx
          and all((table.partitions[i].index, table.partitions[i].first_lba,
                   table.partitions[i].last_lba, table.partitions[i].name,
                   table.partitions[i].guid) ==
                  (current.partitions[i].index, current.partitions[i].first_lba,
                   current.partitions[i].last_lba, current.partitions[i].name,
                   current.partitions[i].guid)
                  for i in range(1, u_idx)),
          "原厂 GPT 不匹配")
    # A/B 分区类型 GUID 与活动槽属性标志在 Android 系统更新后会随槽位切换而改变。
    _need(all(table.partitions[i].raw == current.partitions[i].raw for i in range(1, u_idx)),
          "备份创建后平板曾执行 Android 系统更新，备份中的引导镜像与当前系统不配套，未执行任何写入")
    # Only userdata's last LBA may change in a legacy installation.
    kind = detect_layout(current)
    _need(current.userdata.raw[:40] == table.userdata.raw[:40]
          and current.userdata.raw[48:] == table.userdata.raw[48:]
          and current.last_usable_lba == table.last_usable_lba,
          "原厂 GPT 不匹配，userdata 起点、标识或范围已改变")
    if kind == "installed_v2":
        expected = plan_verified_v2_at_esp_lba(table, current.by_name("unixnu-boot").first_lba).gpt
        _need(_raw(current) == _raw(expected), "双系统 GPT 与原厂备份重建结果不匹配")
    elif kind == "stock":
        _need(_raw(current) == _raw(table), "原厂 GPT 已变化")
    for name in slot_triplet(slot):
        path = folder / (name + ".img")
        _need(0 < path.stat().st_size == t.partition_size(name), f"{name} 容量不符")
    init, vendor, boot = slot_boot_files(slot)
    for name, magic in ((init, b"ANDROID!"), (vendor, b"VNDRBOOT")):
        with (folder / name).open("rb") as stream:
            _need(stream.read(8) == magic, f"{name} 启动头无效")
    original = boot_hook.read_regular(folder / boot, boot_hook.MAX_BYTES)
    _need(_stock(original) == original, f"{boot} 备份含有 Stage 0")
    return table, manifest["sha256"], slot


def _verify_backup(t, folder, info, current):
    table, hashes, _ = _verify_backup_with_slot(t, folder, info, current)
    return table, hashes


def _check_versions(*records, require=False):
    """Boot v4 can omit its OS version or carry an Android 14+ GKI kernel major under GRF on Android 15/16."""
    system_majors = set()
    boot_majors = set()
    for rec in records:
        is_boot_header = "header_version" in rec
        boot_rel = rec.get("boot_os_version")
        if boot_rel is not None and not is_boot_header:
            parsed_boot = baseline.android_version_fields({"ro.build.version.release": boot_rel})
            if parsed_boot["os_version"]:
                b_major = int(str(parsed_boot["os_version"]).split(".")[0])
                _need(b_major >= 14, "启动镜像内核代数低于 SM8650 基线（至少需要 Android 14 GKI）")
                boot_majors.add(b_major)
        api = rec.get("android_api") or rec.get("api_level")
        release = rec.get("os_version") or rec.get("android_major")
        if not (api or release):
            continue
        if is_boot_header:
            parsed = baseline.android_version_fields({"ro.build.version.sdk": api,
                                                      "ro.build.version.release": release})
            major = (int(str(parsed["os_version"]).split(".")[0]) if parsed["os_version"]
                     else (int(parsed["android_api"]) - 20 if parsed["android_api"] in (34, 35, 36) else None))
            # SM8650 首发 Shipping API 为 34（Android 14 GKI 6.1 内核），在 ColorOS 15/16 下合法保留 GKI 14+ 启动头
            _need(major is None or major >= 14, "启动镜像内核代数低于 SM8650 基线（至少需要 Android 14 GKI）")
            if major is not None:
                boot_majors.add(major)
        else:
            baseline.check_android_version(dict(android_api=api, os_version=release))
            if release:
                system_majors.add(int(str(release).split(".")[0]))
            if api and int(api) in (34, 35, 36):
                system_majors.add(int(api) - 20)
    _need(len(system_majors) <= 1, "Android 系统版本与启动镜像或备份不配套")
    _need(len(boot_majors) <= 1, "Android 系统版本与启动镜像或备份不配套")
    if system_majors and boot_majors:
        sys_major = next(iter(system_majors))
        boot_major = next(iter(boot_majors))
        _need(14 <= boot_major <= sys_major, "Android 系统版本与启动镜像或备份不配套")
    _need(not require or system_majors or boot_majors or any(r.get("android_api") for r in records),
          "无法确认 Android 系统版本，请从原厂系统交接版本信息")


def verify_install_boot(info, stock):
    _check_versions(info, parse_boot_header(stock), require=True)


def _is_valid_android_init_boot(live: bytes, backup_len: int) -> bool:
    """校验当前 init_boot 仍保留原分区长度与合法 ANDROID! 引导头，排除分区损坏或擦空。"""
    return len(live) == backup_len and live[:8] == b"ANDROID!"


def verify_restore_source(t, folder, info, slot, hashes, *, force=False, supplied=None,
                          allow_modified_init_boot=False):
    # A normal installed Stage 0 image differs from the archived boot by design.
    # Compare its reconstructed stock bytes, including the original footer.
    if force:
        return
    manifest = json.loads((folder / "manifest.json").read_bytes())
    recorded = manifest.get("baseline") or {}
    _need(isinstance(recorded, dict), "原厂备份基线无效")
    init_name = f"init_boot_{slot}"
    boot_name = slot_boot_partition(slot)
    triplet = slot_triplet(slot)
    # 先校验 boot 与 vendor_boot 及版本/安全补丁/回滚索引，确保任何 Android OTA 变动仍无条件拦截。
    check_order = [n for n in triplet if n != init_name] + [n for n in triplet if n == init_name]
    for name in check_order:
        live = _full_read(t, name)
        if name == boot_name:
            live = _stock(live, supplied)
            header = parse_boot_header(live)
            normalized_rec = dict(recorded)
            if ("boot_os_version" not in normalized_rec
                    and normalized_rec.get("os_version") is not None
                    and normalized_rec.get("android_api") in (35, 36)
                    and str(normalized_rec["os_version"]).split(".")[0] == "14"
                    and str(header.get("os_version") or "").split(".")[0] == "14"):
                normalized_rec["boot_os_version"] = normalized_rec.pop("os_version")
            _check_versions(info, normalized_rec, header)
            for field in ("rollback_index", "security_patch"):
                # Compare like sources. A boot patch month can differ from the system patch day.
                expected, actual = recorded.get(field), header.get(field)
                if expected is not None and actual is not None:
                    _need(str(expected) == str(actual), f"备份 {field} 与原厂启动头不匹配")
                if field == "rollback_index" and expected is not None and info.get(field) is not None:
                    _need(str(info[field]) == str(expected), "Android 回滚索引与原厂备份不匹配")
        if sha256(live) == hashes[name + ".img"]:
            continue
        if name == init_name:
            backup_init_len = (folder / (name + ".img")).stat().st_size
            if allow_modified_init_boot:
                if _is_valid_android_init_boot(live, backup_init_len):
                    _say(f"检测到当前槽位的 {name} 已被改写（常见于刷入 Magisk/Root），"
                         "原厂 boot 与 vendor_boot 基线完全一致，继续执行")
                    continue
                raise ValueError(
                    f"当前槽位的 {name} 在安装后已被改写且缺少有效 ANDROID! 启动头（可能已损坏），"
                    "旧备份与现有 Android 底包不配套，已中止恢复"
                )
            raise ValueError(
                f"当前槽位的 {name} 在安装后已被改写（常见于刷入 Magisk/Root 或重刷 init_boot）；"
                "若确认未升级 Android 底包，请使用 --allow-modified-init-boot 放行恢复，"
                "旧备份与现有 Android 底包不配套，已中止恢复"
            )
        raise ValueError(f"当前槽位的 {name} 在安装后已被改写，旧备份与现有 Android 底包不配套，已中止恢复")


def _backup(t, folder, info, gpt, supplied):
    slot = normalize_slot(info.get("current_slot"))
    boot_part = slot_boot_partition(slot)
    manifest = folder / "manifest.json"
    if manifest.exists():
        _, hashes = _verify_backup(t, folder, info, gpt)
        for name in slot_triplet(slot):
            live = _full_read(t, name)
            if name == boot_part:
                live = _stock(live, supplied)
            _need(sha256(live) == hashes[name + ".img"], "原备份与当前固件不同，请更换工作目录")
        return
    _need(detect_layout(gpt) == "stock", "需要原厂 GPT 备份")
    hashes = {}
    for name, data in zip(GPT_FILES, (gpt.primary, gpt.backup)):
        atomic_write(folder / name, data)
        hashes[name] = sha256(data)
    for name in slot_triplet(slot):
        data = _full_read(t, name)
        if name == boot_part:
            data = _stock(data, supplied)
            _need(len(data) == t.partition_size(name), f"原厂 {name} 大小不匹配")
        atomic_write(folder / (name + ".img"), data)
        hashes[name + ".img"] = sha256(data)
    baseline_meta = {}
    with suppress(ValueError):
        hdr = parse_boot_header((folder / f"{boot_part}.img").read_bytes())
        if hdr.get("os_version") is not None:
            baseline_meta["boot_os_version"] = hdr["os_version"]
        for key in ("security_patch", "rollback_index"):
            if hdr.get(key) is not None:
                baseline_meta[key] = hdr[key]
    for prop_key in ("os_version", "security_patch", "android_api", "rollback_index"):
        if info.get(prop_key) is not None and prop_key not in baseline_meta:
            baseline_meta[prop_key] = info[prop_key]
    if ("os_version" not in baseline_meta and "android_api" not in baseline_meta
            and baseline_meta.get("boot_os_version") is not None):
        boot_rel = str(baseline_meta["boot_os_version"])
        if boot_rel.split(".")[0].isdecimal() and int(boot_rel.split(".")[0]) >= 15:
            baseline_meta["os_version"] = baseline_meta["boot_os_version"]
    manifest_payload = dict(serial=info["serial"], disk_guid=gpt.disk_guid, slot=slot, sha256=hashes)
    if baseline_meta:
        manifest_payload["baseline"] = baseline_meta
    save_json(manifest, manifest_payload, exclusive=True)


def _write(t, name, path, expected, *, full=True):
    size = path.stat().st_size
    capacity = t.partition_size(name)
    _need(0 < size <= capacity and (not full or size == capacity), f"{name} 镜像大小不符")
    _need(file_sha256(path) == expected, f"{name} 镜像已更改")
    t.write_partition(name, path)
    _need(t.digest(name, size) == expected, f"{name} 回读摘要不符")


def _commit_boot(disk, boot, digest, stock, stock_digest, *, slot="a"):
    part = slot_boot_partition(slot)
    _need(file_sha256(stock) == stock_digest, "原厂启动备份已改变")
    try:
        _write(disk, part, boot, digest)
    except BaseException:
        _write(disk, part, stock, stock_digest)
        raise


def _raw(table):
    return table.primary, table.backup


def _gpt_hash(table):
    return sha256(table.primary + table.backup)


def _apply(t, before, after, *, on_gpt_written=None, mixed_only=False):
    raw = t.read_gpt()
    if mixed_only:
        _need(raw == (before.primary, after.backup), "恢复写入前 GPT 发生变化")
    if raw != _raw(after):
        _need(raw in (_raw(before), (before.primary, after.backup)), "GPT 在执行期间变化")
        t.write_gpt(*_raw(after))
    _need(t.read_gpt() == _raw(after), "主备 GPT 回读不符")
    try:
        if on_gpt_written is not None:
            on_gpt_written()
    finally:
        t.refresh(after)
        _need(t.read_gpt() == _raw(after), "刷新后的 GPT 不匹配")


def _external_gpt_plan(t, folder, record):
    """Accept only the exact secondary-first transition described by this export."""
    info = t.query()
    t.require_recovery()
    action = record.get("action")
    _need(action in ("install", "restore") and info.get("serial") == record.get("serial")
          and record.get("slot") == normalize_slot(info["current_slot"]), "外置事务设备、槽位或操作不匹配")
    for key in ("model", "project_id"):
        live = info.get("source_model", info.get("model")) if key == "model" else info.get(key)
        _need(not record.get(key) or not live or str(live) == str(record[key]), "外置事务机型或项目号不匹配")
    _preflight(info, expected_slot=record["slot"], allow_erased_metadata=action == "restore")
    if action == "restore":
        _need(info.get("ota_unknown_reason") == "metadata_blank" and info.get("ota_snapshot_unknown")
              and not info.get("ota_snapshot_pending"), "恢复的 metadata 尚未确认全零")
    names = ("manifest.json", *GPT_FILES, *slot_boot_files(record["slot"]))
    _need(isinstance(record.get("files"), dict) and set(record["files"]) == set(names)
          and isinstance(record.get("stages"), list) and "backup_verified" in record["stages"],
          "外置事务备份未完成")
    for name in names:
        path, item = folder / name, record["files"][name]
        _need(not path.is_symlink() and path.is_file() and isinstance(item, dict)
              and type(item.get("size")) is int and 0 < path.stat().st_size == item["size"] <= 256 << 20
              and file_sha256(path) == item["sha256"], f"外置备份不完整 {name}")
    stock = _parse(info, tuple((folder / name).read_bytes() for name in GPT_FILES))
    _need(record.get("disk_guid") == stock.disk_guid and detect_layout(stock) == "stock", "外置原厂表不匹配")
    v2 = plan_verified_v2_at_esp_lba(stock, record.get("v2_esp_lba")).gpt
    before, target = (stock, v2) if action == "install" else (v2, stock)
    _need(record.get("original_gpt") == _gpt_hash(before) and record.get("planned_gpt") == _gpt_hash(target),
          "外置事务布局摘要不符")
    _, hashes = _verify_backup(t, folder, info, v2)
    for part in slot_triplet(record["slot"]):
        _need(t.digest(part, t.partition_size(part)) == hashes[part + ".img"], f"引导状态不匹配 {part}")
    _need(t.read_gpt() == (before.primary, target.backup), "仅支持事务中旧主表与新备份表精确匹配的中间状态")
    return before, target


def _say(*parts, sep=" "):
    text = sep.join(str(p) for p in parts)
    try:
        print(text)
    except UnicodeEncodeError:
        enc = getattr(sys.stdout, "encoding", None) or "ascii"
        safe = text.encode(enc, errors="replace").decode(enc, errors="replace")
        print(safe)


def cmd_recover_gpt(t, opts):
    folder = Path(_opt(opts, "backup"))
    with work_lock(folder):
        record = json.loads((folder / "transaction.json").read_bytes())
        _need(isinstance(record, dict), "外置事务格式错误")
        before, target = _external_gpt_plan(t, folder, record)
        _say(f"已核对 {record['action']} 的中间状态，目标为 {detect_layout(target)}，不会继续安装或清除")
        if not _opt(opts, "execute", False):
            _say("只读预览，未写入分区表")
            return target
        _need(_external_gpt_plan(t, folder, record) == (before, target), "恢复期间磁盘状态发生变化")
        _apply(t, before, target, mixed_only=True)
        record["stages"].append("gpt_recovered")
        try:
            save_json(folder / "transaction.json", record)
        except OSError as exc:
            raise RuntimeError("GPT 已回读并刷新，电脑记录保存失败，请核对双表后再操作") from exc
        _say("已提交并复核两份 GPT，请继续核对分区和引导状态")
        return target


def _input(opts, key):
    value = _opt(opts, key)
    _need(value and Path(value).is_file() and Path(value).stat().st_size, f"缺少 --{key.replace('_', '-')}")
    return Path(value)


def _hook(opts, stock, target):
    data = boot_hook.hook_boot_image(android_path=stock, stage0_path=_input(opts, "stage0"),
                                     uefi_path=_input(opts, "uefi"), boot_bytes=stock.stat().st_size)
    _need(boot_hook.restore(boot_hook.read_android_v4(data)) == stock.read_bytes(),
          "挂接镜像未保留原始 Android")
    atomic_write(target, data)


class _Transaction:
    def __init__(self, t, opts, operation, work):
        self.t, self.opts, self.work = t, opts, work
        self.execute = _opt(opts, "execute", False) is True
        self.operation = operation
        self.info = t.query()
        self.state = InstallState.load(work)
        if self.state and (("complete" in self.state.completed_steps and self.state.operation != operation)
                           or self.state.completed_steps == ["preflight"]):
            self.state = None
        resuming_erased = bool(
            self.state
            and self.state.operation == operation
            and self.state.serial == self.info.get("serial")
            and "erase_metadata" in self.state.completed_steps
        )
        blank_restore = (operation == "restore-android" and _opt(opts, "erase_userdata") is True
                         and self.info.get("ota_unknown_reason") == "metadata_blank")
        blank_update = (operation == "update"
                        and self.info.get("ota_unknown_reason") == "metadata_blank"
                        and not self.info.get("ota_snapshot_pending"))
        _preflight(self.info, allow_erased_metadata=resuming_erased or blank_restore or blank_update)
        self.slot = normalize_slot(self.info["current_slot"])
        if self.execute:
            for directory in (work / "backup", _opt(opts, "backup")):
                if directory:
                    folder = Path(directory)
                    boot_slot.check_hold((folder.parent if folder.is_file() else folder) / "boot-lun-gpt/installer-hold")
            t.require_recovery()
        self.live = t.read_gpt()
        if self.state:
            s = self.state
            _need(s.operation == operation and s.serial == self.info["serial"], "工作目录属于其他事务")
            _need(s.details.get("slot", "a") == self.slot, "当前活动槽位与原事务不一致")
            # 只允许原表、目标表或已写完备份表而主表仍完整的中间状态。
            self.before = _parse(self.info, tuple(bytes.fromhex(x) for x in s.details["original_gpt"]))
            _need(s.disk_guid == self.before.disk_guid, "日志磁盘 GUID 不匹配")
        else:
            self.before = _parse(self.info, self.live)
        self.layout = detect_layout(self.before)
        self.blank_restore = blank_restore and self.layout == "installed_v2"
        if blank_restore:
            _need(self.blank_restore or resuming_erased, "空白 metadata 仅允许恢复已安装的双系统")
        is_pure_v2 = False
        if self.layout == "installed_v2":
            try:
                is_pure_v2 = self.before.by_name("unixnu-boot").first_lba == pure_macos_esp_lba(self.before)
            except (KeyError, ValueError):
                is_pure_v2 = False
        self.blank_update = blank_update and is_pure_v2
        if blank_update:
            _need(self.blank_update or resuming_erased, "空白 metadata 仅允许升级纯 macOS 布局")
        self.allow_erased_metadata = bool(resuming_erased or self.blank_restore or self.blank_update)

    def start(self, target, folder, inputs):
        manifest = str((folder / "manifest.json").resolve()) if folder else None
        proposed = InstallState(self.operation, self.info["serial"], self.before.disk_guid,
                                _gpt_hash(target), manifest, inputs)
        if (self.state and self.operation == "update" and "complete" in self.state.completed_steps
                and self.state.inputs != inputs):
            self.state = None
        if self.state:
            s = self.state
            _need((s.planned_gpt_sha256, s.backup_manifest, s.inputs) ==
                  (proposed.planned_gpt_sha256, manifest, inputs), "续跑参数或镜像摘要变化")
        else:
            self.state = proposed
            self.state.details["slot"] = self.slot
            self.state.details["original_gpt"] = [x.hex() for x in _raw(self.before)]
        allowed = [_raw(self.before)]
        if "partition" in self.state.completed_steps:
            allowed = [_raw(target)]
        elif self.state.details.get("writing_gpt"):
            allowed.extend([_raw(target), (self.before.primary, target.backup)])
        _need(self.live in allowed, "当前 GPT 与事务记录不符")
        self.step("preflight", lambda: None)

    def step(self, name, action):
        progress = getattr(self.t, "step_progress", None)
        if progress and name not in self.state.completed_steps and name not in ("preflight", "complete"):
            progress("tx_start:" + name)
        self.state.step(self.work, name, action)
        if progress and name not in ("preflight", "complete"):
            progress("tx:" + name)

    def mark_slot(self, slot, backup_dir=None):
        """Read actual boot data before repairing an old journal or committing a slot."""
        _need(normalize_slot(slot) == self.slot, "标记槽位与事务不符")
        part = slot_boot_partition(self.slot)
        name = f"mark_{part}_successful"
        done, details = self.state.completed_steps, self.state.details
        expected = details.get("prepare_boot") or self.state.inputs.get(f"{part}.img")
        _need(f"commit_{part}" in done and expected
              and self.t.digest(part, self.t.partition_size(part)) == expected,
              "启动镜像与事务记录不一致，拒绝标记")
        verified = name in done and details.get(name) in ("marked", "already_marked")
        if "complete" in done and verified and not details.get("slot_commit_pending"):
            # Completed transactions are read-only. Never trust a step name
            # alone, and never rewrite partitions to fix a stale completion.
            verify = getattr(self.t, "verify_boot_success", None)
            if verify:
                verify(self.slot)
            return details[name]

        marker = getattr(self.t, "mark_boot_slot_successful", None)
        _need(callable(marker), "当前传输未提供启动槽双表验证")
        pending = details.get("slot_commit_pending") or name in done or "complete" in done
        describe = getattr(self.t, "describe_boot_slot", None)
        if describe:
            live = describe(self.slot)
            location = getattr(self.t, "slot_backup_location", None) or str(Path(backup_dir) / "boot-lun-gpt")
            intent = details.setdefault("slot_intent", dict(live, backup=location))
            _need(live["before"] in (intent["before"], intent["after"])
                  and live["after"] == intent["after"], "引导盘与事务的原值和目标值均不符")

        # Invalidate skipped legacy results and persist both table digests
        # before any side effect. Preserve the boot commit and erase steps.
        done[:] = [step for step in done if step not in (name, "complete")]
        details["slot_commit_pending"] = True
        try:
            self.state.save(self.work)
        except BaseException:
            if not pending:
                details.pop("slot_commit_pending", None)
            raise
        try:
            changed = marker(self.slot, backup_dir=backup_dir)
            _need(type(changed) is bool, "启动槽未完成双表校验")
            if describe:
                _need(describe(self.slot)["before"] == intent["after"], "启动槽提交后双表与记录不匹配")
        except boot_slot.BootSlotDamagedError:
            raise
        except BaseException:
            # An interrupt can arrive after verified hardware I/O. Only an
            # unchanged original pair permits undo of the earlier partitions.
            unchanged = False
            if not pending:
                if not describe:
                    unchanged = True
                else:
                    try:
                        unchanged = describe(self.slot)["before"] == intent["before"]
                    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError):
                        unchanged = False
            if unchanged:
                details.pop("slot_commit_pending", None)
            details[name] = "failed"
            with suppress(OSError):
                self.state.save(self.work)
            raise
        details["boot_slot_changed"] = changed or (verified and details.get("boot_slot_changed", False))
        details[name] = "marked" if details["boot_slot_changed"] else "already_marked"
        done.append(name)
        details.pop("slot_commit_pending", None)
        self.state.save(self.work)
        return details[name]

    def partition(self, target, *, on_gpt_written=None):
        def apply():
            self.state.details["writing_gpt"] = True
            self.state.save(self.work)
            def _mark_written():
                self.state.details["gpt_written"] = True
                self.state.save(self.work)
                if on_gpt_written is not None:
                    on_gpt_written()
            _apply(self.t, self.before, target, on_gpt_written=_mark_written)
        self.step("partition", apply)

    def stage(self, key, path, action):
        def build():
            action()
            self.state.details[key] = file_sha256(path)
        self.step(key, build)
        digest = self.state.details[key]
        _need(file_sha256(path) == digest, f"{path.name} 暂存摘要不符")
        return digest

    def confirmed(self):
        if "complete" not in self.state.completed_steps:
            return self.finish()  # A legacy slot outcome was just repaired.
        _say(self.operation, "上次事务已完成，已复核分区表和引导文件，未重复写入")
        return self.state

    def check_outputs(self, esp_hash):
        _need(esp_hash and self.t.digest("unixnu-boot", self.t.partition_size("unixnu-boot")) == esp_hash,
              "历史记录与当前启动卷不符，需先核实已安装版本")
        guard = boot_guard.load(_full_read(self.t, "macos_nvram"))
        _need(guard.slot >= 0, "启动守卫无有效记录，请先检查当前安装")

    def finish(self):
        self.step("complete", lambda: None)
        with suppress(OSError, UnicodeEncodeError):
            _say(self.operation, "完成")
        return self.state


def _install(tx):
    t, opts, work = tx.t, tx.opts, tx.work
    slot = normalize_slot(tx.info.get("current_slot"))
    boot_part = slot_boot_partition(slot)
    erase = bool(_opt(opts, "erase_userdata"))
    keep = bool(_opt(opts, "keep_android_data"))
    mode = _opt(opts, "boot_mode", "stage0")
    _need(mode in ("stage0", "tethered"), "启动方式无效")
    _need(not (erase and keep), "数据选项互斥")
    _need(tx.layout == "stock", "已安装，请使用 update 或先恢复 Android")
    plan = plan_layout(tx.before, macos_gib=_opt(opts, "macos_gib"), android_gib=_opt(opts, "android_gib"))
    _say("计划分区布局：")
    _say(*plan.summary_rows, sep="\n")
    data_action = ("保留 Android 数据（F2FS 缩容）" if keep
                   else "清空 Android 数据（擦除 userdata 与 metadata）" if erase
                   else "待指定（执行时需选择 --keep-android-data 或 --erase-userdata）")
    boot_label = (f"Stage 0 双系统常驻引导（跟随 {slot.upper()} 槽 {boot_part}）" if mode == "stage0"
                  else f"原厂 {boot_part} 托管引导（不改写 {boot_part}）")
    _say(f"Android 数据处理: {data_action}")
    _say(f"引导方式: {boot_label}")
    if not tx.execute:
        _need(tx.live in (_raw(tx.before), _raw(plan.gpt), (tx.before.primary, plan.new_backup)),
              "当前 GPT 与计划不符")
        _say("当前为只读预览，未写入任何分区；确认无误后添加 --execute 执行。")
        return plan
    _need(erase != keep, "执行需要 --erase-userdata 或 --keep-android-data")
    if erase and hasattr(t, "check_metadata_target"):
        t.check_metadata_target()
    paths = {k: _input(opts, k) for k in ("root_image", "data_image", "esp_image")}
    if mode == "stage0":
        _need(callable(getattr(t, "mark_boot_slot_successful", None)), "缺少启动槽标记能力")
        if hasattr(t, "preflight_boot_slot"):
            t.preflight_boot_slot(slot)
        paths.update(stage0=_input(opts, "stage0"), uefi=_input(opts, "uefi"))
    if _opt(opts, "stock_boot_backup"):
        paths["stock_boot_backup"] = _input(opts, "stock_boot_backup")
    for key, part_name in (("root_image", "unixnu-root"), ("data_image", "unixnu-data")):
        _need(paths[key].stat().st_size <= plan.gpt.by_name(part_name).size_bytes, f"{key} 超出分区")
    if hasattr(t, "validate_install_images"):
        t.validate_install_images(paths["root_image"], paths["data_image"], paths["esp_image"])
    hashes = {key: file_sha256(path) for key, path in paths.items()}
    folder = work / "backup"
    tx.start(plan.gpt, folder, dict(hashes, erase=erase, boot_mode=mode))
    if "complete" in tx.state.completed_steps:
        tx.check_outputs(tx.state.details.get("prepare_esp"))
        _need(t.digest("unixnu-root", paths["root_image"].stat().st_size) == hashes["root_image"],
              "已安装根卷内容与原镜像不符")
        if mode == "stage0":
            tx.mark_slot(slot, folder)
        return tx.confirmed()
    tx.step("backup", lambda: _backup(t, folder, tx.info, tx.before, paths.get("stock_boot_backup")))
    table, original = _verify_backup(t, folder, tx.info, tx.before)
    digest = file_sha256(folder / "manifest.json")
    _need(tx.state.details.setdefault("manifest_sha256", digest) == digest, "备份清单已更改")
    tx.state.save(work)
    _need(table == tx.before, "原 GPT 与备份不符")
    verify_install_boot(tx.info, (folder / f"{boot_part}.img").read_bytes())
    hooked = work / "hooked.img"
    if mode == "stage0":
        stock = folder / f"{boot_part}.img"
        boot_hash = tx.stage("prepare_boot", hooked, lambda: _hook(opts, stock, hooked))
    esp = work / "prepared-esp.img"
    esp_hash = tx.stage("prepare_esp", esp, lambda: prepare_esp(paths["esp_image"], esp, backup=folder))

    _need(t.read_gpt() == tx.live, "准备期间 GPT 已变化")
    erased_before_shrink = (not keep) and ("erase_metadata" in tx.state.completed_steps)
    live_before_shrink = t.query()
    _preflight(live_before_shrink, expected_slot=slot, allow_erased_metadata=erased_before_shrink)
    verify_restore_source(t, folder, live_before_shrink, slot, original, supplied=paths.get("stock_boot_backup"))
    if keep:
        tx.step("shrink", lambda: t.shrink(tx.before,
                                           plan.gpt.userdata.size_bytes))
    tx.partition(plan.gpt)
    tx.step("write_boot_esp", lambda: _write(t, "unixnu-boot", esp, esp_hash))

    def init_guard():
        path = work / "guard.img"
        data = boot_guard.initial_image(plan.gpt.by_name("macos_nvram").size_bytes)
        atomic_write(path, data)
        _write(t, "macos_nvram", path, sha256(data))

    tx.step("init_nvram", init_guard)
    # Keep the independently verified host backup until the new on-device
    # recovery copy is readable. Never discard the old, pre-resize userdata node.
    _need(t.read_gpt() == _raw(plan.gpt), "恢复分区写入后 GPT 发生变化")
    _need(t.digest("unixnu-boot", esp.stat().st_size) == esp_hash, "平板原厂备份回读失败")
    if erase:
        _need(t.partition_size("userdata") == plan.gpt.userdata.size_bytes, "userdata 映射未刷新")
        fresh = t.query()
        _need(fresh["serial"] == tx.info["serial"], "设备序列号已改变")
        _preflight(fresh, expected_slot=slot, allow_erased_metadata=erased_before_shrink)
        for name in ("userdata", "metadata"):
            tx.step("erase_" + name, lambda name=name: t.erase(name))
    for step, name, key in (("write_root", "unixnu-root", "root_image"),
                            ("write_data", "unixnu-data", "data_image")):
        tx.step(step, lambda name=name, key=key: _write(t, name, paths[key], hashes[key], full=False))
    if mode == "stage0":
        def trial():
            _need(t.trial_boot(hooked) is True, f"试启动未确认，保留原 {boot_part}")
            _need(t.read_gpt() == _raw(plan.gpt), "试启动后 GPT 不匹配")
        tx.step("trial_boot", trial)
        erased_meta = (not keep) and ("erase_metadata" in tx.state.completed_steps)
        live_before_commit = t.query()
        _preflight(live_before_commit, expected_slot=slot, allow_erased_metadata=erased_meta)
        _need(t.read_gpt() == _raw(plan.gpt), "提交前 GPT 不匹配")
        tx.step(f"commit_{boot_part}", lambda: _commit_boot(t, hooked, boot_hash, stock,
                                                           original[stock.name], slot=slot))
        tx.mark_slot(slot, folder)
    return tx.finish()


INSTALL_RECEIPT_FORMAT = "opd2404-install-gpt-v2"
INSTALL_RECEIPT = "::/EFI/CAIHONG/backup/install.json"


def require_install_commit(esp, t, table, info, *, require_hook=False):
    """GPT publication is not an install commit.

    The RAM installer stages its receipt in the ESP before publishing either
    GPT. The full, final active boot image is the commit marker. It is written
    only after both volumes, the backup, the guard and any requested erases.
    Never edit the live FAT just to advance a checkpoint.
    """
    slot = normalize_slot(info["current_slot"])
    part = slot_boot_partition(slot)
    folder = "::/EFI/CAIHONG/backup/"
    listing = subprocess.check_output(["mdir", "-b", "-i", esp, folder], stderr=subprocess.PIPE)
    names = {line.strip().rsplit(b"/", 1)[-1].lower() for line in listing.splitlines()}
    _need(b"manifest.json" in names, "无法核实安装卷原厂备份清单")
    if b"install.json" not in names:
        # Manual tethered installs can have unmodified boot. On the tablet,
        # even a completed upgrade without its original receipt must boot.
        if require_hook:
            _need(boot_hook.inspect_boot(_full_read(t, part))["hooked"],
                  "分区表已提交，清理结果和启动挂接尚未确认")
            t.verify_boot_success(slot)
        return
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "install.json"
        subprocess.run(["mcopy", "-i", esp, folder + path.name, path], check=True, capture_output=True)
        _need(0 < path.stat().st_size <= 16384, "安装检查点长度无效")
        record = json.loads(path.read_bytes())
        _need(isinstance(record, dict) and record.get("format") in
              ("opd2404-install-gpt-v1", INSTALL_RECEIPT_FORMAT)
              and record.get("action") == "install" and record.get("serial") == info["serial"]
              and record.get("disk_guid") == table.disk_guid and record.get("slot") == slot
              and record.get("planned_gpt") == _gpt_hash(table)
              and type(record.get("keep_android_data")) is bool,
              "新装检查点与设备、槽位或 GPT 不一致")
        manifest = Path(tmp) / "manifest.json"
        subprocess.run(["mcopy", "-i", esp, folder + manifest.name, manifest], check=True, capture_output=True)
        files = record.get("files", {})
        _need(file_sha256(manifest) == files["manifest.json"]["sha256"], "安装备份清单已变化")
        live = _full_read(t, part)
        # v1 lacks a final image digest. Verify the hook and its embedded stock
        # image against the on-volume factory backup as a compatibility check.
        _need(boot_hook.inspect_boot(live)["hooked"] and
              sha256(_stock(live)) == files[part + ".img"]["sha256"],
              "新装引导未提交，禁止普通升级，请先核实或恢复原厂")
        if record["format"] == INSTALL_RECEIPT_FORMAT:
            _need(record.get("commit_boot_sha256") == sha256(live),
                  "新装最终引导未提交或已变化，禁止普通升级")
        elif "boot_sha256" in record:
            _need(record["boot_sha256"] == sha256(live), "启动镜像与安装凭据不一致")
        t.verify_boot_success(slot)
        for name in ("unixnu-root", "unixnu-data", "macos_nvram"):
            _need(t.partition_size(name) == table.by_name(name).size_bytes, f"新装分区容量已变化 {name}")


def _update(tx):
    t, opts, work = tx.t, tx.opts, tx.work
    slot = normalize_slot(tx.info.get("current_slot"))
    boot_part = slot_boot_partition(slot)
    _need(tx.layout == "installed_v2", "更新需要带 macos_nvram 的安装布局")
    backup = _opt(opts, "backup")
    folder = Path(backup) if backup else work / "backup"
    manifest = folder if folder.is_file() else folder / "manifest.json"
    if backup or manifest.exists():
        _check_manifest_slot(json.loads(manifest.read_bytes()), tx.info)
    update_boot = bool(_opt(opts, "update_boot") or _opt(opts, "update_boot_a") or _opt(opts, "boot_image"))
    _say("保存 EFI/PREV/，更新 ESP 和启动计数" + (f"，更新 {boot_part}" if update_boot else ""))
    if not tx.execute:
        _say("只读预览")
        return tx.before
    paths = {"esp_image": _input(opts, "esp_image")}
    if update_boot:
        _need(callable(getattr(t, "mark_boot_slot_successful", None)), "缺少启动槽标记能力")
        if hasattr(t, "preflight_boot_slot"):
            t.preflight_boot_slot(slot)
        if _opt(opts, "boot_image"):
            paths["boot_image"] = _input(opts, "boot_image")
        else:
            paths.update(stage0=_input(opts, "stage0"), uefi=_input(opts, "uefi"))
    inputs = {key: file_sha256(p) for key, p in paths.items()}
    if _opt(opts, "esp_preassembled", False):
        inputs["previous_esp"] = _opt(opts, "previous_esp_digest")
    tx.start(tx.before, None, inputs)
    if "complete" in tx.state.completed_steps:
        tx.check_outputs(inputs["esp_image"] if "previous_esp" in inputs else tx.state.details.get("prepare_esp"))
        if update_boot:
            tx.mark_slot(slot, work / "backup")
        return tx.confirmed()
    # After a disconnected boot write the live image may be a partial
    # prefix. Validate the journaled source first. _commit_update verifies
    # every byte of the live image before allowing an undo.
    journal = tx.state.details
    if update_boot and (journal.get("writing_update") == f"commit_{boot_part}" or
                        f"commit_{boot_part}" in journal.get("undo_started", [])):
        original_boot = work / "previous-boot.img"
        _need("backup_boot" in tx.state.completed_steps and
              file_sha256(original_boot) == journal.get("backup_boot"), "原引导备份已改变")
        verify_install_boot(tx.info, _stock(original_boot.read_bytes()))
    else:
        verify_install_boot(tx.info, _stock(_full_read(t, boot_part)))
    t.refresh(tx.before)
    _need(t.read_gpt() == _raw(tx.before), "更新前 GPT 不匹配")
    if bool(_opt(opts, "esp_preassembled", False)):
        # 平板本地组装已在单次构建中写入 EFI/PREV 与 EFI/CAIHONG/backup，避免在 /run tmpfs 重复导出两份 1 GiB 镜像。
        esp = paths["esp_image"]
        digest = file_sha256(esp)
        previous = _input(opts, "previous_esp")
        saved = _opt(opts, "previous_esp_digest")
        _need(saved and file_sha256(previous) == saved, "升级前 ESP 备份发生变化")
    else:
        previous = work / "previous-esp.img"
        saved = tx.stage("backup_esp", previous, lambda: t.dump_esp(previous))
        esp = work / "prepared-esp.img"
        digest = tx.stage("prepare_esp", esp, lambda: prepare_esp(paths["esp_image"], esp, previous=previous))
        if hasattr(t, "esp_root_policy"):
            if ("write_boot_esp" not in tx.state.completed_steps and not journal.get("writing_update")
                    and not journal.get("rolling_back")):
                require_install_commit(previous, t, tx.before, tx.info)
            policy = t.esp_root_policy(esp)
            _need(policy == t.esp_root_policy(previous),
                  "升级镜像的根窗口与现有系统不一致")
            t.verify_root_contents(tx.before, policy)
    if update_boot:
        old = work / "previous-boot.img"
        original = tx.stage("backup_boot", old, lambda: atomic_write(old, _full_read(t, boot_part)))
        new = work / "new-boot.img"

        def build():
            stock = _stock(old.read_bytes())
            if "boot_image" in paths:
                image = boot_hook.read_regular(paths["boot_image"], boot_hook.MAX_BYTES)
                _need(boot_hook.inspect_boot(image)["hooked"] and _stock(image) == stock,
                      "更新镜像与当前 Android 不匹配")
                atomic_write(new, image)
            else:
                base = work / "android.img"
                atomic_write(base, stock)
                _hook(opts, base, new)

        updated = tx.stage("prepare_boot", new, build)
        _need(new.stat().st_size == old.stat().st_size, f"{boot_part} 容量不匹配")

    before_guard = work / "previous-guard.img"
    guard_digest = tx.stage("backup_guard", before_guard,
                            lambda: atomic_write(before_guard, _full_read(t, "macos_nvram")))
    guard = work / "guard.img"

    def prepare_guard():
        atomic_write(guard, clear_guard(before_guard.read_bytes()))

    cleared = tx.stage("prepare_guard", guard, prepare_guard)
    changes = [("write_boot_esp", "unixnu-boot", previous, saved, esp, digest),
               ("reset_guard", "macos_nvram", before_guard, guard_digest, guard, cleared)]
    if update_boot:
        changes.append((f"commit_{boot_part}", boot_part, old, original, new, updated))
    return _commit_update(tx, changes)


class UpdateRollbackError(RuntimeError):
    """The caller must retain undo files until the incomplete rollback is resolved."""



def _verify_interrupted_write(t, part, old, new, actual, *, writing, restoring):
    """Verify the full image against a sequential write and/or a partial undo.

    Only sectors that changed constrain the cut points. A forward copy can
    leave new/old, a reverse transaction old/new, both together old/new/old.
    Unknown bytes and out-of-order runs must never authorize a rollback.
    """
    _need((writing or restoring) and hasattr(t, "update_blocks"),
          f"{part} 缺少可核实的分段写入记录")
    stages = ([False] if restoring else []) + [True] + ([False] if writing else [])
    digest, stage, offset = hashlib.sha256(), 0, 0
    size = old.stat().st_size
    with old.open("rb") as before, new.open("rb") as after:
        for data in t.update_blocks(part, size):
            _need(data and len(data) % SECTOR == 0, f"{part} 分段未按扇区对齐")
            digest.update(data)
            a, b = before.read(len(data)), after.read(len(data))
            _need(len(data) == len(a) == len(b), f"{part} 分段长度不符")
            for pos in range(0, len(data), SECTOR):
                x, y, z = (block[pos:pos + SECTOR] for block in (a, b, data))
                if x == y == z:
                    continue
                # A short ADB pipe write can end within the last sector.
                # Permit only an exact splice, including across block boundaries.
                chunks = ((x, y, z),) if z in (x, y) else zip(x, y, z)
                for left, right, seen in chunks:
                    _need(seen in (left, right), f"{part} 在偏移 {offset + pos} 存在事务外数据")
                    if left != right and stages[stage] != (seen == right):
                        stage += 1
                        _need(stage < len(stages), f"{part} 残留不符合顺序写入或回滚记录")
            offset += len(data)
    _need(offset == size and digest.hexdigest() == actual, f"{part} 分段校验期间内容改变")


def _commit_update(tx, changes):
    """One undo set for both RAM and host upgrades, including partial writes."""
    t, state = tx.t, tx.state

    def write_change(part, old, saved, new, wanted, *, reverse=False):
        path, digest = (old, saved) if reverse else (new, wanted)
        safe = getattr(t, "write_existing_partition", None)
        if part not in ("unixnu-boot", "macos_nvram") or not callable(safe):
            return _write(t, part, path, digest)
        size = t.partition_size(part)
        if not (size == old.stat().st_size == new.stat().st_size and
                file_sha256(old) == saved and file_sha256(new) == wanted):
            raise PreWriteValidationError(f"{part} 提交前原件或目标已变化")
        safe(part, old, new, reverse=reverse)
        _need(t.digest(part, size) == digest, f"{part} 提交后回读摘要不符")

    def check_target():
        live = t.query()
        _preflight(
            live,
            expected_slot=tx.slot,
            allow_erased_metadata=getattr(tx, "allow_erased_metadata", False),
        )
        _need(live["serial"] == state.serial and t.read_gpt() == _raw(tx.before),
              "升级期间设备或 GPT 发生变化")
        t.require_recovery()
        if hasattr(t, "check_update_mapping"):
            t.check_update_mapping(tx.before)

    check_target()
    # Validate every undo source before the first write. An interrupted
    # transaction can be ahead of its journal by exactly the in-flight step.
    done = state.completed_steps
    details = state.details
    mark_step = f"mark_{slot_boot_partition(tx.slot)}_successful"
    committed = details.get("slot_commit_pending") or mark_step in done
    _need(not (committed and details.get("rolling_back")), "槽位状态与回滚日志冲突，需人工核实")
    residue = details.setdefault("rollback_residue", {})
    sources = {part: saved for _, part, _, saved, _, _ in changes}
    _need(details.setdefault("rollback_sources", sources) == sources, "恢复来源与原升级事务不符")
    undo = []
    for step, part, old, saved, new, wanted in changes:
        size = t.partition_size(part)
        _need(size == old.stat().st_size == new.stat().st_size and
              file_sha256(old) == saved and file_sha256(new) == wanted,
              f"{part} 镜像、备份或分区容量不匹配")
        actual = t.digest(part, size)
        _need(not committed or actual == wanted, f"槽位提交后 {part} 与目标不符，保留备份")
        if actual == saved:
            if step in done and saved != wanted:
                _need(details.get("rolling_back"), f"{part} 已提交内容发生变化")
                done.remove(step)
        else:
            writing_step = details.get("writing_update") == step
            restoring_step = step in details.get("undo_started", [])
            _need(step in done or writing_step, f"{part} 当前内容与升级事务不匹配")
            known = details.get("rolling_back") and residue.get(part) == actual
            if actual != wanted and (not known or hasattr(t, "update_blocks")):
                # A lost transport can prevent even a residue hash from being
                # recorded. Reconnect only to undo, never continue the update.
                _verify_interrupted_write(t, part, old, new, actual,
                                          writing=writing_step and step not in done,
                                          restoring=bool(details.get("rolling_back") and restoring_step))
                check_target()
                _need(file_sha256(old) == saved and file_sha256(new) == wanted,
                      f"{part} 核对期间恢复来源改变")
                details["rolling_back"] = True
                residue[part] = actual
                state.save(tx.work)
            undo.append((step, part, old, saved, new, wanted))
            if step not in done and actual == wanted:
                done.append(step)

    preserve = _opt(tx.opts, "prepare_undo")
    if preserve:
        state.save(tx.work)
        preserve(tx.work)
    writing = None
    resuming_undo = bool(details.get("rolling_back"))
    try:
        if resuming_undo:
            raise RuntimeError("上次升级回滚未完成，先恢复原版本")
        for step, part, old, saved, new, wanted in changes:
            if step in done or saved == wanted:
                tx.step(step, lambda: None)
                continue
            check_target()
            _need(t.digest(part, old.stat().st_size) == saved, f"写入前 {part} 已改变")
            details["writing_update"] = step
            state.save(tx.work)
            undo.append((step, part, old, saved, new, wanted))
            writing = step
            try:
                tx.step(step, lambda: write_change(part, old, saved, new, wanted))
            except BaseException as step_err:
                if isinstance(step_err, PreWriteValidationError):
                    # Rejected before mutating any sector: never roll back this untouched step.
                    undo.pop()
                    writing = None
                raise
            writing = None
        details.pop("writing_update", None)
        if slot_boot_partition(tx.slot) in sources:
            active = slot_boot_partition(tx.slot)
            wanted = next(item[-1] for item in changes if item[1] == active)
            _need(details.setdefault("prepare_boot", wanted) == wanted, "升级启动摘要与日志不一致")
            check_target()
            tx.mark_slot(tx.slot, tx.work / "backup")
        return tx.finish()
    except boot_slot.BootSlotDamagedError:
        # Leave the ESP (including boot-LUN backups) and all undo sources intact.
        raise
    except BaseException as error:
        if committed or details.get("slot_commit_pending") or mark_step in done:
            raise UpdateRollbackError(
                f"启动槽提交后事务尚未确认，已保留新分区和备份，请核实两表并重试原事务。{error}") from error
        details["rolling_back"] = True
        if "complete" in done:
            done.remove("complete")
        mark = f"mark_{slot_boot_partition(tx.slot)}_successful"
        if mark in done:
            done.remove(mark)
            details.pop(mark, None)
            details.pop("boot_slot_changed", None)
        failures = []
        # Even if the RAM journal is full, do not skip the actual recovery.
        with suppress(OSError):
            state.save(tx.work)
        for step, part, old, saved, new, wanted in reversed(undo):
            restoring = False
            try:
                check_target()
                size = t.partition_size(part)
                _need(size == old.stat().st_size and file_sha256(old) == saved,
                      f"{part} 备份已改变")
                actual = t.digest(part, size)
                if actual != saved:
                    _need(actual == wanted or step == writing or residue.get(part) == actual,
                          f"{part} 已被其他操作修改")
                    if step == writing and actual != wanted and hasattr(t, "update_blocks"):
                        _need(file_sha256(new) == wanted, f"{part} 原升级镜像已改变")
                        _verify_interrupted_write(t, part, old, new, actual, writing=True, restoring=False)
                        check_target()
                    if hasattr(t, "update_blocks"):
                        _need(t.digest(part, size) == actual, f"{part} 回滚前内容已改变")
                    started = details.setdefault("undo_started", [])
                    if step not in started:
                        started.append(step)
                    with suppress(OSError):
                        state.save(tx.work)
                    restoring = True
                    write_change(part, old, saved, new, wanted, reverse=True)
                residue.pop(part, None)
                if step in done:
                    done.remove(step)
            except BaseException as rollback_error:
                failures.append(f"{part} {rollback_error}")
                if not hasattr(t, "update_blocks") and (restoring or step == writing):
                    with suppress(Exception):
                        residue[part] = t.digest(part, old.stat().st_size)
            with suppress(OSError):
                state.save(tx.work)
        if not failures:
            details.pop("writing_update", None)
            details.pop("rolling_back", None)
            details.pop("undo_started", None)
            details.pop("rollback_residue", None)
            details.pop("slot_intent", None)
            release = _opt(tx.opts, "finish_undo")
            if release:
                release()
        try:
            state.save(tx.work)
        except OSError as save_error:
            if not failures:
                raise RuntimeError(f"分区已恢复，写入事务记录失败 {save_error}") from error
            failures.append(f"写入事务记录失败 {save_error}")
        if failures:
            raise UpdateRollbackError(f"升级失败 {error}，回滚未完成 " + "，".join(failures)) from error
        if resuming_undo:
            raise RuntimeError("原升级已中断，现已回滚并回读全部旧分区，本次未继续升级") from error
        raise


def _restore(tx):
    t, opts = tx.t, tx.opts
    _need(_opt(opts, "backup"), "请指定 --backup")
    folder = Path(_opt(opts, "backup"))
    table, hashes, target_slot = _verify_backup_with_slot(t, folder, tx.info, tx.before)
    triplet = slot_triplet(target_slot)
    force = _opt(opts, "allow_mismatched_baseline") is True
    allow_modified_init_boot = _opt(opts, "allow_modified_init_boot") is True
    verify_restore_source(t, folder, tx.info, target_slot, hashes, force=force,
                          allow_modified_init_boot=allow_modified_init_boot)
    _say(f"恢复 {'、'.join(triplet)}，恢复 GPT，清除 userdata 和 metadata")
    if not tx.execute:
        _say("只读预览")
        return table
    _need(_opt(opts, "erase_userdata") is True, "恢复需要 --erase-userdata")
    if hasattr(t, "check_metadata_target"):
        t.check_metadata_target()
    tx.start(table, folder, dict(manifest=file_sha256(folder / "manifest.json")))
    if "complete" in tx.state.completed_steps:
        for name in triplet:
            _need(t.digest(name, t.partition_size(name)) == hashes[name + ".img"],
                  f"历史恢复记录与 {name} 不符，禁止重复清除")
        return tx.confirmed()
    erased_meta = "erase_metadata" in tx.state.completed_steps
    live_restore = t.query()
    _need(live_restore["serial"] == tx.info["serial"], "恢复设备序列号已改变")
    _need(t.read_gpt() == tx.live, "恢复前 GPT 发生变化")
    _preflight(live_restore, expected_slot=target_slot,
               allow_erased_metadata=erased_meta or tx.blank_restore)
    verify_restore_source(t, folder, live_restore, target_slot, hashes, force=force,
                          allow_modified_init_boot=allow_modified_init_boot)
    on_restore_start = _opt(opts, "on_restore_start")
    if callable(on_restore_start):
        on_restore_start()
    for name in triplet:
        filename = name + ".img"
        if "restore_" + name in tx.state.completed_steps:
            _need(t.digest(name, t.partition_size(name)) == hashes[filename], f"{name} 恢复后发生变化")
        else:
            tx.step("restore_" + name, lambda name=name, filename=filename: _write(t, name, folder / filename, hashes[filename]))
    # 全部实体恢复通道（平板 LocalDisk 与主机 HostTransport）统一先清零旧缩容文件系统头
    # 与加密元数据并复核原厂引导备份，最后再原子提交原厂 GPT。
    discard = getattr(t, "discard_installed_volume", None)
    if discard and tx.layout in ("installed_v2", "installed_legacy"):
        targets = ("userdata", "unixnu-root", "unixnu-data") if tx.layout == "installed_v2" else ("userdata",)
        for name in targets:
            tx.step("erase_" + name, lambda name=name: discard(tx.before, name))
        tx.step("erase_metadata", lambda: t.erase("metadata"))
        prepare = getattr(t, "prepare_restore_commit", None)
        if prepare and tx.layout == "installed_v2":
            tx.step("restore_checkpoint", lambda: prepare(tx.before, table, folder, tx.info, target_slot))
        for name in triplet:
            _need(t.digest(name, t.partition_size(name)) == hashes[name + ".img"],
                  f"提交原厂 GPT 前 {name} 引导校验不符")
        tx.partition(table)
    else:
        tx.partition(table)
        for name in ("userdata", "metadata"):
            tx.step("erase_" + name, lambda name=name: t.erase(name))
    return tx.finish()


def _run(t, opts, operation, action):
    work = Path(_opt(opts, "work", "out/install"))
    if _opt(opts, "execute") is True:
        with work_lock(work):
            return action(_Transaction(t, opts, operation, work))
    return action(_Transaction(t, opts, operation, work))


def cmd_install(transport: DeviceTransport, opts):
    return _run(transport, opts, "install", _install)


def cmd_update(transport: DeviceTransport, opts):
    return _run(transport, opts, "update", _update)


def cmd_restore_android(transport: DeviceTransport, opts):
    return _run(transport, opts, "restore-android", _restore)
