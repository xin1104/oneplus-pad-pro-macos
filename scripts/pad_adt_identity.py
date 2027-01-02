#!/usr/bin/env python3
"""Stage the OPD2404 ADT using the same ECID-based identity as install and OTA."""
from __future__ import annotations
import json
import re
import struct
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
from installer.assemble import APPLE_BASE32, apply_board_identity, derive_device_identity


def bound_board_serial(device_path=None):
    if device_path is not None and Path(device_path).resolve() != (ROOT / "device.json").resolve():
        info = json.loads(Path(device_path).read_bytes())
        raw_val = info.get("adb_serial")
    else:
        from scripts.pad_device_identity import resolve_serial
        raw_val = resolve_serial("adb", autodetect=False)
    if not raw_val:
        raise ValueError("No local tablet serial configured; run scripts/detect_pad_device.py --save or set OPD2404_SERIAL")
    raw = str(raw_val).strip()
    if not re.fullmatch(r"[0-9A-Za-z]{6,13}", raw):
        raise ValueError(f"Unexpected bound hardware serial {raw!r}")
    return derive_device_identity(raw)["board_serial"]


def encode_iodt_serial_number(serial):
    if not re.fullmatch(f"[{APPLE_BASE32}]{{10}}", serial):
        raise ValueError(f"Unexpected board serial format {serial!r}")
    return serial.encode("ascii") + b"\x00"


def _walk_adt(data, start, path=(), nodes=None):
    if start < 0 or start + 8 > len(data):
        raise ValueError("Truncated board ADT")
    count, children = struct.unpack_from("<II", data, start)
    pos = start + 8
    properties = {}
    for _ in range(count):
        if pos + 36 > len(data):
            raise ValueError("Truncated board ADT")
        key, length = struct.unpack_from("<32sI", data, pos)
        length &= 0x7FFFFFFF
        pos += 36
        padded = (length + 3) & ~3
        if pos + padded > len(data):
            raise ValueError("Truncated board ADT")
        try:
            key_name = key.rstrip(b"\0").decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ValueError("Invalid board ADT") from exc
        properties[key_name] = (pos, length)
        pos += padded
    props_end = pos
    name_prop = properties.get("name")
    try:
        name = bytes(data[name_prop[0]:name_prop[0] + name_prop[1]]).rstrip(b"\0").decode("utf-8") if name_prop else ""
    except UnicodeDecodeError as exc:
        raise ValueError("Invalid board ADT") from exc
    cur_path = (*path, name) if path or name != "device-tree" else ()
    for _ in range(children):
        pos = _walk_adt(data, pos, cur_path, nodes)[0]
    if nodes is not None and len(cur_path) <= 2:
        nodes[cur_path] = (start, count, props_end, properties)
    return pos, count, props_end, properties


def encode_empty_syscfg_v2():
    """Return a minimal valid 24-byte Apple SysCfg v2 header with zero entries.

    libMobileGestalt's copyDiagnosticDataSysCfg() reads IODeviceTree:/chosen
    property ``syscfg-v2-data`` first; when absent on non-VMM hardware, it
    synchronously blocks the caller's thread for 5 seconds waiting for an
    ``AppleDiagnosticDataAccessReadOnly`` IOKit service that does not exist on
    OPD2404. Providing a valid empty header (magic ``'SCfg'`` = 0x53436667,
    size 24, version 0x00020000, entry_count 0) preserves identical empty
    SysCfg semantics without fabricating Apple factory records and eliminates
    the 5-second main-thread stall on every app and Settings extension launch.
    """
    return struct.pack("<6I", 0x53436667, 24, 24, 0x00020000, 0, 0)


def add_board_syscfg_v2(data):
    """Ensure /chosen publishes a valid empty syscfg-v2-data header."""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    blob = encode_empty_syscfg_v2()
    nodes = {}
    end = _walk_adt(data, 0, (), nodes)[0]
    if end != len(data):
        raise ValueError("Unexpected ADT length before syscfg-v2-data insertion")
    chosen = nodes.get(("chosen",))
    if chosen is None:
        raise ValueError("Missing /chosen node in board ADT")
    start, count, props_end, properties = chosen
    if "syscfg-v2-data" in properties:
        off, length = properties["syscfg-v2-data"]
        if bytes(data[off:off + length]) != blob:
            raise ValueError("Existing ADT syscfg-v2-data differs from expected empty header")
        return blob
    packed = struct.pack("<32sI", b"syscfg-v2-data", len(blob)) + blob + bytes(-len(blob) % 4)
    struct.pack_into("<I", data, start, count + 1)
    data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after syscfg-v2-data insertion")
    return blob


def encode_iodt_soc_name(soc_name):
    if not soc_name or not all(32 <= ord(ch) < 127 for ch in soc_name) or len(soc_name) > 63:
        raise ValueError(f"Unexpected board SoC name {soc_name!r}")
    return soc_name.encode("ascii") + b"\x00"


def add_board_soc_name(data, *, soc_name="Qualcomm Snapdragon 8 Gen 3"):
    """Ensure /product publishes the genuine OPD2404 SM8650 SoC name.

    XNU bsd/dev/arm64/sysctl.c:sysctl_load_brand_string() reads
    IODeviceTree:/product property ``product-soc-name`` into
    ``machdep.cpu.brand_string``, which AppleSystemInfo / About This Mac /
    SPHardwareDataType report as the hardware Chip name instead of "Unknown".
    """
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    blob = encode_iodt_soc_name(soc_name)
    nodes = {}
    end = _walk_adt(data, 0, (), nodes)[0]
    if end != len(data):
        raise ValueError("Unexpected ADT length before product-soc-name insertion")
    product = nodes.get(("product",))
    if product is None:
        raise ValueError("Missing /product node in board ADT")
    start, count, props_end, properties = product
    if "product-soc-name" in properties:
        off, length = properties["product-soc-name"]
        if bytes(data[off:off + length]) != blob:
            raise ValueError("Existing ADT product-soc-name differs from board SoC name")
        return soc_name
    packed = struct.pack("<32sI", b"product-soc-name", len(blob)) + blob + bytes(-len(blob) % 4)
    struct.pack_into("<I", data, start, count + 1)
    data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after product-soc-name insertion")
    return soc_name


def add_board_serial_number(data, *, serial=None):
    """Older direct-boot builders use this entry point with the ECID already present."""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    if serial is None:
        return apply_board_identity(data)["board_serial"]
    blob = encode_iodt_serial_number(serial)
    end, count, props_end, properties = _walk_adt(data, 0)
    if end != len(data):
        raise ValueError("Unexpected ADT length before serial-number insertion")
    if "serial-number" in properties:
        off, length = properties["serial-number"]
        if bytes(data[off:off + length]) != blob:
            raise ValueError("Existing ADT serial-number differs from bound board serial")
        return serial
    packed = struct.pack("<32sI", b"serial-number", len(blob)) + blob + bytes(-len(blob) % 4)
    struct.pack_into("<I", data, 0, count + 1)
    data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after serial-number insertion")
    return serial


def _walk_adt_all(data, start, path=(), nodes=None):
    """Walk all ADT nodes regardless of depth, recording (start, count, props_end, props)."""
    if start < 0 or start + 8 > len(data):
        raise ValueError("Truncated board ADT")
    count, children = struct.unpack_from("<II", data, start)
    pos = start + 8
    properties = {}
    for _ in range(count):
        if pos + 36 > len(data):
            raise ValueError("Truncated board ADT")
        key_raw, length = struct.unpack_from("<32sI", data, pos)
        length &= 0x7FFFFFFF
        prop_start = pos
        pos += 36
        padded = (length + 3) & ~3
        if pos + padded > len(data):
            raise ValueError("Truncated board ADT")
        try:
            key_name = key_raw.rstrip(b"\0").decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ValueError("Invalid board ADT") from exc
        properties[key_name] = (pos, length, prop_start, 36 + padded)
        pos += padded
    props_end = pos
    name_prop = properties.get("name")
    try:
        name = bytes(data[name_prop[0]:name_prop[0] + name_prop[1]]).rstrip(b"\0").decode("utf-8") if name_prop else ""
    except UnicodeDecodeError as exc:
        raise ValueError("Invalid board ADT") from exc
    cur_path = (*path, name) if path or name != "device-tree" else ()
    if nodes is not None:
        nodes[cur_path] = (start, count, props_end, properties)
    for _ in range(children):
        pos = _walk_adt_all(data, pos, cur_path, nodes)
    return pos


NOTCH_PRODUCT_U32_PROPS = (
    "partially-occluded-display",
    "has-round-cornered-mac-display",
    "artwork-device-subtype",
)


def clear_display_notch_properties(data):
    """原地清零 /product 下的 MacBook 刘海屏残留三键（以及非 /product 下的遮挡标志），保持 ADT 总长度和身份偏移不变。"""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    nodes = {}
    end = _walk_adt_all(data, 0, (), nodes)
    if end != len(data):
        raise ValueError("Unexpected ADT length during display notch cleanup")
    zero4 = b"\x00\x00\x00\x00"
    cleared = 0
    for path, (_start, _count, _props_end, props) in nodes.items():
        targets = NOTCH_PRODUCT_U32_PROPS if path == ("product",) else ("partially-occluded-display",)
        for prop_name in targets:
            if prop_name in props:
                off, length, _ps, _span = props[prop_name]
                if length == 4 and bytes(data[off:off + 4]) != zero4:
                    data[off:off + 4] = zero4
                    cleared += 1
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after clearing display notch properties")
    return cleared


def strip_occluded_display(data):
    """清零 /product 下的刘海屏残留三键，并移除非 /product 节点下的 partially-occluded-display。"""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    removed = clear_display_notch_properties(data)
    while True:
        nodes = {}
        end = _walk_adt_all(data, 0, (), nodes)
        if end != len(data):
            raise ValueError("Unexpected ADT length during partially-occluded-display scan")
        target = None
        for path, (node_start, count, _props_end, props) in nodes.items():
            if path == ("product",):
                continue
            if "partially-occluded-display" in props:
                _, _, prop_start, prop_span = props["partially-occluded-display"]
                target = (node_start, count, prop_start, prop_span)
                break
        if target is None:
            break
        node_start, count, prop_start, prop_span = target
        struct.pack_into("<I", data, node_start, count - 1)
        del data[prop_start:prop_start + prop_span]
        removed += 1
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after removing partially-occluded-display")
    return removed


def _upsert_node_prop(data, node_path, prop_name, blob):
    nodes = {}
    end = _walk_adt_all(data, 0, (), nodes)
    if end != len(data):
        raise ValueError(f"Unexpected ADT length before {prop_name} insertion")
    node = nodes.get(node_path)
    if node is None:
        raise ValueError(f"Missing {'/' + '/'.join(node_path)} node in board ADT")
    start, count, props_end, props = node
    packed = struct.pack("<32sI", prop_name.encode("ascii"), len(blob)) + blob + bytes(-len(blob) % 4)
    if prop_name in props:
        off, length, prop_start, prop_span = props[prop_name]
        if bytes(data[off:off + length]) == blob:
            return False
        data[prop_start:prop_start + prop_span] = packed
    else:
        struct.pack_into("<I", data, start, count + 1)
        data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError(f"Corrupted ADT after {prop_name} insertion")
    return True


def parse_outside_kept_specs(specs):
    """解析并校验 16 KiB 对齐、升序且互不重叠的 (base, size) 低址保护区间清单。"""
    if not isinstance(specs, (list, tuple)) or not specs:
        raise ValueError("Missing owned_memory_outside_reserved entries")
    ranges = []
    prev_end = 0
    for item in specs:
        if isinstance(item, str):
            base_s, sep, size_s = item.partition(":")
            if not sep:
                raise ValueError(f"Invalid outside kept range {item!r}")
            base, size = int(base_s.strip(), 0), int(size_s.strip(), 0)
        elif isinstance(item, (list, tuple)) and len(item) == 2:
            base, size = int(item[0]), int(item[1])
        else:
            raise ValueError(f"Invalid outside kept range entry {item!r}")
        if base <= 0 or size <= 0 or (base & 0x3FFF) != 0 or (size & 0x3FFF) != 0:
            raise ValueError(f"Outside kept range must be positive and 16 KiB aligned: {base:#x}+{size:#x}")
        end = base + size
        if end > (1 << 64) or base < prev_end:
            raise ValueError(f"Outside kept ranges must be sorted and disjoint: {base:#x}+{size:#x}")
        ranges.append((base, size))
        prev_end = end
    return tuple(ranges)


def load_board_outside_kept_ranges(board_path=None):
    path = ROOT / "board.toml" if board_path is None else Path(board_path)
    board = tomllib.loads(path.read_text(encoding="utf-8"))
    specs = board.get("payload", {}).get("adt", {}).get("owned_memory_outside_reserved")
    return parse_outside_kept_specs(specs)


def pack_board_outside_kept(ranges=None):
    resolved = load_board_outside_kept_ranges() if ranges is None else parse_outside_kept_specs(ranges)
    return b"".join(struct.pack("<QQ", base, size) for base, size in resolved)


def add_board_outside_kept(data, *, ranges=None):
    """向设备树 /chosen 写入板级低址硬保护表 darwinboot-memory-outside-kept，返回是否发生字节变化。"""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    blob = pack_board_outside_kept(ranges)
    return _upsert_node_prop(data, ("chosen",), "darwinboot-memory-outside-kept", blob)


def read_board_outside_kept(data):
    """读取 ADT /chosen/darwinboot-memory-outside-kept 的 (base, size) 元组列表；不存在时返回 None。"""
    nodes = {}
    if _walk_adt_all(data, 0, (), nodes) != len(data):
        raise ValueError("Unexpected ADT length while reading darwinboot-memory-outside-kept")
    chosen = nodes.get(("chosen",))
    if not chosen or "darwinboot-memory-outside-kept" not in chosen[3]:
        return None
    off, length, _prop_start, _prop_span = chosen[3]["darwinboot-memory-outside-kept"]
    if length == 0 or (length % 16) != 0:
        raise ValueError(f"Invalid darwinboot-memory-outside-kept byte length: {length}")
    return tuple(
        struct.unpack_from("<QQ", data, off + idx)
        for idx in range(0, length, 16)
    )


def add_board_project_version(data, *, version=None):
    """向设备树 /chosen 注入当前项目版本号（读取仓库根目录 VERSION）。"""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    ver = (ROOT / "VERSION").read_text(encoding="utf-8").strip() if version is None else str(version).strip()
    ver = ver.removeprefix("v")
    if not ver or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]{0,62}", ver):
        raise ValueError(f"Unexpected project version {ver!r}")
    blob = ver.encode("ascii") + b"\x00"
    _upsert_node_prop(data, ("chosen",), "opd2404-project-version", blob)
    return ver


def read_board_project_version(data):
    """读取 ADT /chosen/opd2404-project-version 字符串；不存在时返回 None。"""
    nodes = {}
    if _walk_adt_all(data, 0, (), nodes) != len(data):
        raise ValueError("Unexpected ADT length while reading opd2404-project-version")
    chosen = nodes.get(("chosen",))
    if not chosen or "opd2404-project-version" not in chosen[3]:
        return None
    off, length, _prop_start, _prop_span = chosen[3]["opd2404-project-version"]
    raw = bytes(data[off:off + length]).rstrip(b"\x00")
    if not raw:
        return None
    return raw.decode("ascii")


def recompute_identity_offsets(data):
    """重新计算 ADT 中 6 类身份占位字段的字节偏移表，与 audit_adt_template 保持一致。"""
    nodes = {}
    if _walk_adt_all(data, 0, (), nodes) != len(data):
        raise ValueError("Unexpected ADT length while recomputing identity offsets")
    mapping = {
        "board_serial": [((), ("serial-number",))],
        "mlb": [(("chosen",), ("mlb-serial-number", "mlb"))],
        "system_uuid": [(("chosen",), ("system-uuid", "system-id"))],
        "unique_chip_id": [(("chosen",), ("unique-chip-id",))],
        "wifi_mac": [(("chosen",), ("mac-address-wifi0",))],
        "bt_mac": [
            (("chosen",), ("mac-address-bluetooth0",)),
            (("arm-io", "bluetooth"), ("local-mac-address",)),
        ],
    }
    offsets = {}
    for field_name, locations in mapping.items():
        found = []
        for node_path, prop_candidates in locations:
            node = nodes.get(node_path)
            if node is None:
                raise ValueError(f"Missing {'/' + '/'.join(node_path) or '/'} node for identity field {field_name}")
            props = node[3]
            matched = [p for p in prop_candidates if p in props]
            if not matched:
                raise ValueError(
                    f"Missing identity property {prop_candidates} under {'/' + '/'.join(node_path) or '/'}"
                )
            for prop_name in matched:
                found.append(props[prop_name][0])
        offsets[field_name] = sorted(found)
    return offsets


SM8650_CPU_CLUSTERS = (2, 3, 2, 1)  # 2x A520 (E) + 3x A720 + 2x A720 + 1x X4 (P)


def add_board_cpu_topology(data, *, clusters=SM8650_CPU_CLUSTERS):
    """向设备树补齐 SM8650 CPU 簇核心拓扑属性（2 效能核 + 6 性能核，2+3+2+1 四簇布局）。"""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    cluster_tuple = tuple(int(c) for c in clusters)
    if not cluster_tuple or any(c <= 0 for c in cluster_tuple):
        raise ValueError("Invalid CPU cluster counts")
    eff_cores = cluster_tuple[0]
    perf_cores = sum(cluster_tuple[1:])
    cluster_blob = struct.pack(f"<{len(cluster_tuple)}I", *cluster_tuple)
    topo_str = "+".join(str(c) for c in cluster_tuple).encode("ascii") + b"\x00"
    _upsert_node_prop(data, ("chosen",), "opd2404-cpu-cluster-counts", cluster_blob)
    _upsert_node_prop(data, ("chosen",), "opd2404-cpu-eff-cores", struct.pack("<I", eff_cores))
    _upsert_node_prop(data, ("chosen",), "opd2404-cpu-perf-cores", struct.pack("<I", perf_cores))
    _upsert_node_prop(data, ("chosen",), "opd2404-cpu-cluster-topology", topo_str)
    nodes = {}
    _walk_adt_all(data, 0, (), nodes)
    if ("cpus",) in nodes:
        _upsert_node_prop(data, ("cpus",), "cluster-core-counts", cluster_blob)
    return {
        "clusters": cluster_tuple,
        "eff_cores": eff_cores,
        "perf_cores": perf_cores,
        "total_cores": sum(cluster_tuple),
    }


def apply_board_adt_enhancements(data, *, version=None):
    """统一执行平板 ADT 增强：清除刘海遮挡残留、写入低址硬保护表、注入项目版本、补齐 CPU 簇拓扑。"""
    removed = strip_occluded_display(data)
    kept_changed = add_board_outside_kept(data)
    ver = add_board_project_version(data, version=version)
    topo = add_board_cpu_topology(data)
    return {
        "removed_occluded": removed,
        "outside_kept_changed": kept_changed,
        "project_version": ver,
        "cpu_topology": topo,
    }
