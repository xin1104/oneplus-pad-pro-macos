# SPDX-License-Identifier: BSD-2-Clause-Patent
"""符合内核驱动与发布审计真实二进制协议的最小合成测试夹具。"""

from __future__ import annotations

from functools import cache
import hashlib
import json
import plistlib
import struct

from installer import assemble, device_firmware, prebuilt


BOOT_TOML = (
    b'[boot]\ndefault = "xnu"\n[[entry]]\nid = "xnu"\ntype = "xnu"\n'
    b'args = "opd2404-a750-clock-observe=1 gpu-addon=1 '
    b'offline-key-events=1 aks=1 aks-sls=3 aks-data-identity=1 aks-keybag=1 acm_fastsim=1"\n'
)


def make_minimal_arm64_macho() -> bytes:
    """构造最小合法 64 位 ARM64 Mach-O（含 __TEXT + __LINKEDIT + 占位 LC_CODE_SIGNATURE）。"""
    page = 0x4000
    text_seg = struct.pack(
        "<II16sQQQQIIII",
        0x19,  # LC_SEGMENT_64
        72,
        b"__TEXT".ljust(16, b"\0"),
        0x100000000,
        page,
        0,
        page,
        5,
        5,
        0,
        0,
    )
    linkedit_seg = struct.pack(
        "<II16sQQQQIIII",
        0x19,
        72,
        b"__LINKEDIT".ljust(16, b"\0"),
        0x100004000,
        page,
        page,
        16,
        1,
        1,
        0,
        0,
    )
    sig_cmd = struct.pack("<IIII", 0x1D, 16, page, 16)
    cmds = text_seg + linkedit_seg + sig_cmd
    hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0x80000002, 2, 3, len(cmds), 0, 0)
    return (hdr + cmds).ljust(page, b"\0") + b"\0" * 16


def wifi_kernel():
    # Minimal header and linked-unit identifiers, with no executable payload.
    return (struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x80000002, 2, 0, 0, 0, 0)
            + b"".join(prebuilt.WIFI_KERNEL_MARKERS))


def zap_nodes(size=8192, *, enabled=True, no_map=True):
    region = {"phandle": struct.pack(">I", 17),
              "reg": struct.pack(">QQ", device_firmware.PAD_ZAP_PHYSICAL_BASE, size)}
    if no_map:
        region["no-map"] = b""
    return [("reserved-memory/memory@9b09a000", region),
            ("gpu@100000/zap-shader", {"memory-region": struct.pack(">I", 17),
                                       "status": b"okay\0" if enabled else b"disabled\0"})]


def installer_tools(directory, *, omit=()):
    from tools.build_installer_img import COMMON_TOOLS, INSTALL_TOOLS, SHELL_COMMANDS, INSTALL_COMMANDS
    tool = directory / "stub-arm64"
    tool.write_bytes(b"synthetic-tool:recover-gpt install_unverified recovery_hold act_reboot_android rollback_pending selected_ssid")
    commands = ["bin/" + name for name in SHELL_COMMANDS + INSTALL_COMMANDS]
    return [f"{tool}:{name}" for name in (*COMMON_TOOLS, *INSTALL_TOOLS, *commands) if name not in omit]


@cache
def _fixture_signer():
    from cryptography.hazmat.primitives.asymmetric import rsa
    return rsa.generate_private_key(public_exponent=65537, key_size=3072)


def make_policy_anchor():
    public = _fixture_signer().public_key().public_numbers()
    return b"VROOTKEY" + public.n.to_bytes(384, "big") + public.e.to_bytes(3, "big")


def make_root_policy(*, external_dir=None, image_size=4096):
    """Ephemeral, process-local fixture. Only the synthetic kernel trusts it."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding
    import hashlib
    from uuid import UUID
    from installer import root_policy
    data = bytearray(32 + len(root_policy.NAMES) * 16)
    for index, name in enumerate(root_policy.NAMES):
        root = assemble.BOARD["root"]
        blocks = (image_size + 4095) // 4096
        table = bytes([index + 1]) * (32 * blocks)
        entry = struct.pack("<8s4I2Q16s32s32s32sQ", b"VROOT01", 1, 160, 4096, 0, image_size, blocks,
                            UUID(root[name.lower() + "_volume_uuid"]).bytes,
                            bytes.fromhex(root[name.lower() + "_image_sha256"]),
                            hashlib.sha256(table).digest(), hashlib.sha256(make_policy_anchor()).digest(), 1)
        entry += _fixture_signer().sign(entry, padding.PKCS1v15(), hashes.SHA256())
        if external_dir is None:
            entry += table
        else:
            (external_dir / (name + ".vroot")).write_bytes(table)
        struct.pack_into("<QQ", data, 32 + index * 16, len(data), len(entry))
        data.extend(entry)
    struct.pack_into("<8sQQQ", data, 0, b"VROOTB01", 1, 3, len(data))
    return bytes(data)


def make_supplicant(addon, *, interval=1):
    binary, config, daemon = (addon / name for name in prebuilt.WIFI_SUPPLICANT)
    for path in (binary, config, daemon):
        path.parent.mkdir(parents=True, exist_ok=True)
    from unittest.mock import patch
    from scripts import build_pad_boot_switch as switch
    from tests.test_boot_handoff_policy import signed_fixture

    ident = "org.unixnu.wifi.supplicant"
    with patch.object(switch, "IDENT", ident):
        content, digest = signed_fixture(b"opd2404-join-akm-v1;opd2404-wifi-v3-supplicant")
    binary.write_bytes(content)
    binary.chmod(0o755)
    config.write_bytes(b"ap_scan=1\n")
    daemon.write_bytes(plistlib.dumps(dict(
        Label=ident, ThrottleInterval=interval, RunAtLoad=True, KeepAlive=True,
        ProgramArguments=["/private/var/ngpu/bin/unixnu-wpa_supplicant", "-Dsheng", "-ien0",
                          "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf", "-q", "-s"])))
    return digest


def make_gpu_bundle(addon):
    """生成带真实资源封印、签名特殊槽和完整代码页摘要的合成 MH_BUNDLE。"""
    from scripts import build_pad_boot_switch as switch
    from scripts.upstream_pins import load_upstream_lock

    sources = load_upstream_lock()
    nm = sources["nativemetal"]
    contents = addon / prebuilt.METAL_BUNDLE / "Contents"
    gpu_bin = contents / "MacOS/NativeAdrenoMetal"
    gpu_bin.parent.mkdir(parents=True, exist_ok=True)
    raw = bytearray(make_minimal_arm64_macho())
    struct.pack_into("<I", raw, 12, 8)
    gpu_bin.write_bytes(raw)
    gpu_bin.chmod(0o755)
    info = plistlib.dumps(dict(CFBundleIdentifier=prebuilt.METAL_IDENT,
                               CFBundleExecutable=gpu_bin.name, CFBundlePackageType="BNDL"))
    (contents / "Info.plist").write_bytes(info)
    uuid = "12" * 16
    meta = dict(native_metal_commit=nm["commit"], native_metal_tree=nm["tree"],
                native_metal_repository=nm["repository"], native_metal_dirty=False, native_metal_pinned=True,
                mesa_revision=sources["mesa"]["commit"], cross_lto=True, binary_uuid=uuid,
                cargo_lock_sha256=hashlib.sha256(b"synthetic Cargo.lock").hexdigest(),
                cache_build=f"r3-a750-{nm['commit'][:12]}-{uuid[:16]}", precompiled_seed_entries=0)
    (contents / "Resources").mkdir(exist_ok=True)
    (contents / "Resources/gpu-build.json").write_bytes(json.dumps(meta, sort_keys=True).encode())
    seal = switch.write_bundle_code_resources(contents).read_bytes()
    slots = {1: info, 3: seal}
    signed = switch.resign_macho_adhoc(gpu_bin, prebuilt.METAL_IDENT, special_slots=slots, main_binary=False)
    (addon / prebuilt.METAL_MARKER).write_bytes(b"1\n")
    return switch.verify_macho_cdhash(signed, prebuilt.METAL_IDENT, special_slots=slots, bundle=True)["cdhash"]


def make_minimal_arm64_dylib(*, include_interpose: bool = False) -> bytes:
    """构造最小合法 64 位 ARM64e MH_DYLIB（按需包含 __DATA_CONST,__interpose 节）。"""
    page = 0x4000
    text_seg = struct.pack(
        "<II16sQQQQIIII",
        0x19,  # LC_SEGMENT_64
        72,
        b"__TEXT".ljust(16, b"\0"),
        0x0,
        page,
        0,
        page,
        5,
        5,
        0,
        0,
    )
    extra = b""
    ncmds = 3
    linkedit_vm = page
    if include_interpose:
        interpose_sect = struct.pack(
            "<16s16sQQIIIIIIII",
            b"__interpose".ljust(16, b"\0"),
            b"__DATA_CONST".ljust(16, b"\0"),
            page,
            0,
            0,
            3,
            0,
            0,
            0,
            0,
            0,
            0,
        )
        data_const_seg = struct.pack(
            "<II16sQQQQIIII",
            0x19,
            72 + len(interpose_sect),
            b"__DATA_CONST".ljust(16, b"\0"),
            page,
            page,
            0,
            0,
            3,
            3,
            1,
            0,
        ) + interpose_sect
        extra = data_const_seg
        ncmds = 4
        linkedit_vm = page * 2
    linkedit_seg = struct.pack(
        "<II16sQQQQIIII",
        0x19,
        72,
        b"__LINKEDIT".ljust(16, b"\0"),
        linkedit_vm,
        page,
        page,
        16,
        1,
        1,
        0,
        0,
    )
    sig_cmd = struct.pack("<IIII", 0x1D, 16, page, 16)
    cmds = text_seg + extra + linkedit_seg + sig_cmd
    hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0x80000002, 6, ncmds, len(cmds), 0, 0)
    return (hdr + cmds).ljust(page, b"\0") + b"\0" * 16


def make_baa_compat_libs(addon) -> list[str]:
    """生成带真实 arm64e MH_DYLIB 头与 Ad-Hoc SHA-256 CodeDirectory 的最小合成 BAA/IDS 兼容库。"""
    from scripts import build_pad_boot_switch as switch
    from scripts import build_pad_baa_compat as baa

    hashes = []
    for rel, ident in prebuilt.BAA_COMPAT_SPECS:
        path = addon / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        raw = make_minimal_arm64_dylib(include_interpose=(ident == "org.unixnu.baa-compat"))
        path.write_bytes(raw)
        path.chmod(0o755)
        switch.resign_macho_adhoc(path, ident, main_binary=False)
        hashes.append(baa.verify_dylib_and_cdhash(path, ident)["cdhash"])
    return hashes


def make_board_userland(root):
    from scripts import build_pad_boot_switch, build_pad_companion, build_pad_osk, build_pad_wifi_service
    from tests.test_osk_and_bare_tablet_seed import signed_package

    supplicant = make_supplicant(root / "addon")
    gpu_cdhash = make_gpu_bundle(root / "addon")
    baa_hashes = make_baa_compat_libs(root / "addon")
    diag_bin = root / "addon" / build_pad_companion.DIAG_BIN
    diag_bin.parent.mkdir(parents=True, exist_ok=True)
    diag_bin.write_bytes(b"#!/bin/sh\necho ok\n")
    diag_bin.chmod(0o755)
    modules = (build_pad_boot_switch, build_pad_companion, build_pad_osk, build_pad_wifi_service)
    hashes = [signed_package(module, root / name)
              for name, module in zip(prebuilt.BOARD_PACKAGES, modules, strict=True)]
    (root / "cdhashes.json").write_text(
        json.dumps(hashes + [supplicant, gpu_cdhash, *baa_hashes]), encoding="utf-8"
    )


def pack_adt_prop(name: str, val: bytes) -> bytes:
    return struct.pack("<32sI", name.encode("ascii"), len(val)) + val + bytes(-len(val) % 4)


def make_valid_adt_template(*, chip_id_bytes: bytes | None = None) -> tuple[bytes, dict[str, list[int]]]:
    """构造完整可遍历的结构化 Apple Device Tree 模板（含 root、/chosen、/arm-io/bluetooth）与 6 项清零偏移表。"""
    tpl = assemble.derive_device_identity("template")
    ecid = bytes(8) if chip_id_bytes is None else chip_id_bytes
    root_props = [
        ("name", b"device-tree\0"),
        ("serial-number", bytes(len(tpl["board_serial"])) + b"\0"),
    ]
    chosen_props = [
        ("name", b"chosen\0"),
        ("osenvironment", b"main\0"),
        ("crypto-hash-method", b"sha2-384\0"),
        ("amfi-only-platform-code", struct.pack("<I", 0)),
        ("mac-address-wifi0", bytes(6)),
        ("mac-address-bluetooth0", bytes(6)),
        ("mlb-serial-number", bytes(len(tpl["mlb"])) + b"\0"),
        ("system-uuid", bytes(len(tpl["system_uuid"])) + b"\0"),
        ("unique-chip-id", ecid),
        ("dram-base", struct.pack("<Q", 0x80000000)),
        ("dram-size", struct.pack("<Q", 0xB80000000)),
        ("darwinboot-memory-size", struct.pack("<Q", 0x380000000)),
        ("random-seed", bytes(256)),
    ]
    fixups = assemble.BOARD["payload"]["text_fixups"]
    if fixups:
        chosen_props.append(("text-fixups", b"".join(row.encode("ascii") + b"\0" for row in fixups)))
    kept_specs = assemble.BOARD.get("payload", {}).get("adt", {}).get("owned_memory_outside_reserved")
    if kept_specs:
        kept_blob = b"".join(
            struct.pack("<QQ", int(item.split(":", 1)[0], 0), int(item.split(":", 1)[1], 0))
            for item in kept_specs
        )
        chosen_props.append(("darwinboot-memory-outside-kept", kept_blob))
    asmb_props = [
        ("name", b"asmb\0"),
        ("lp-sip0", struct.pack("<Q", 0)),
        ("lp-sip1", struct.pack("<I", 1)),
    ]
    armio_props = [("name", b"arm-io\0")]
    bt_props = [
        ("name", b"bluetooth\0"),
        ("local-mac-address", bytes(6)),
    ]

    adt = bytearray()
    offsets: dict[str, list[int]] = {"bt_mac": []}
    # root node (3 children: chosen, arm-io, defaults)
    adt.extend(struct.pack("<II", len(root_props), 3))
    for key, val in root_props:
        val_off = len(adt) + 36
        adt.extend(pack_adt_prop(key, val))
        if key == "serial-number":
            offsets["board_serial"] = [val_off]
    # /chosen (1 child: asmb)
    adt.extend(struct.pack("<II", len(chosen_props), 1))
    for key, val in chosen_props:
        val_off = len(adt) + 36
        adt.extend(pack_adt_prop(key, val))
        if key == "mac-address-wifi0":
            offsets["wifi_mac"] = [val_off]
        elif key == "mac-address-bluetooth0":
            offsets["bt_mac"].append(val_off)
        elif key == "mlb-serial-number":
            offsets["mlb"] = [val_off]
        elif key == "system-uuid":
            offsets["system_uuid"] = [val_off]
        elif key == "unique-chip-id":
            offsets["unique_chip_id"] = [val_off]
    # /chosen/asmb (0 children)
    adt.extend(struct.pack("<II", len(asmb_props), 0))
    for key, val in asmb_props:
        adt.extend(pack_adt_prop(key, val))
    # /arm-io (1 child: bluetooth)
    adt.extend(struct.pack("<II", len(armio_props), 1))
    for key, val in armio_props:
        adt.extend(pack_adt_prop(key, val))
    # /arm-io/bluetooth (0 children)
    adt.extend(struct.pack("<II", len(bt_props), 0))
    for key, val in bt_props:
        val_off = len(adt) + 36
        adt.extend(pack_adt_prop(key, val))
        if key == "local-mac-address":
            offsets["bt_mac"].append(val_off)
    defaults = {"no-effaceable-storage": 1, "offline-key-events": 1, "aks": 1,
                "aks-sls": 3, "aks-data-identity": 1, "aks-keybag": 1}
    adt.extend(struct.pack("<II", 3 + len(defaults), 0))
    for key, value in defaults.items():
        adt.extend(pack_adt_prop(key, struct.pack("<I", value)))
    adt.extend(pack_adt_prop("sleep-disabled", struct.pack("<I", 1)))
    adt.extend(pack_adt_prop("name", b"defaults\0"))
    adt.extend(pack_adt_prop("opd2404-wifi-pcie", struct.pack("<I", 4)))
    return bytes(adt), offsets


def make_valid_nt36532_fw(*, seed: int = 1, total_bytes: int = 69632) -> bytes:
    """构造满足 NvtProtocol nvt_fw_parse 分段表与 ILM/DLM 约束的最小合规 NT36532 触控固件。"""
    if total_bytes < 69632:
        total_bytes = 69632
    buf = bytearray(total_bytes)
    header_end = 0x40  # 0x30..0x40 含 1 个 Info 段
    ilm_off, ilm_size = 0x40, 0x8000
    dlm_off, dlm_size = 0x8040, 0x8000
    info_off, info_size = 0x10040, 0x40
    struct.pack_into("<III", buf, 0, ilm_off, 0x000000, ilm_size)
    struct.pack_into("<III", buf, 12, dlm_off, 0x100000, dlm_size)
    struct.pack_into("<II", buf, 0x18, 0xA6B863AE, 0xDF14AD7E)
    # Info-0 record at 0x30: <sram_addr, size, bin_addr, crc>
    struct.pack_into("<IIII", buf, 0x30, 0x1159F8, info_size, info_off, 0x12345678 ^ seed)
    pattern = bytes(((i + seed) & 0xFF) or 1 for i in range(256))
    buf[header_end:header_end + 4096] = (pattern * 16)[:4096]
    buf[dlm_off:dlm_off + 256] = pattern
    device_firmware.validate_nt36532_firmware(bytes(buf))
    return bytes(buf)


def make_valid_gmu_fw(*, hfi_version: int = device_firmware.SUPPORTED_GMU_HFI_VERSION) -> bytes:
    """构造满足 AdrenoFirmwarePlanGmu 块链与 DTCM HFI 版本字偏移的合规 Adreno 750 GMU 固件。"""
    icache_payload = b"\x01\x02\x03\x04" * 4096  # 16 KiB @ 0x4000
    dtcm_payload = bytearray(0x4000)              # 16 KiB @ 0x10004000
    dtcm_payload[0:4] = b"DTCM"
    struct.pack_into("<I", dtcm_payload, 0xFFC * 4, hfi_version)
    blob = (
        struct.pack("<IIII", 0x4000, len(icache_payload), 0, 0)
        + icache_payload
        + struct.pack("<IIII", 0x10004000, len(dtcm_payload), 0, 0)
        + bytes(dtcm_payload)
    )
    if hfi_version == device_firmware.SUPPORTED_GMU_HFI_VERSION:
        device_firmware.validate_a750_gmu_firmware(blob)
    return blob


def make_valid_sqe_fw(*, header_word: int = 0, body_bytes: int = 4096) -> bytes:
    """构造满足 PadA750GpuDma 4 字节对齐与微码范围约束的合规 Adreno 750 SQE 固件（真机前 4 字节前导字为 0）。"""
    blob = struct.pack("<I", header_word) + (b"\x5a\xa5\x12\x34" * (body_bytes // 4))
    device_firmware.validate_a750_sqe_firmware(blob)
    return blob


def make_valid_zap_fw() -> bytes:
    """构造满足 PadA750Zap 小端 ELF32 MBN、哈希段与重定位加载段约束的合规 ZAP 固件。"""
    buf = bytearray(8192)
    phoff = 52
    phentsize = 32
    phnum = 3
    # ELF32 LE header
    buf[0:7] = b"\x7fELF\x01\x01\x01"
    struct.pack_into("<HHIIIIIHHHHHH", buf, 16, 2, 189, 1, 0x80000000, phoff, 0, 0, 52, phentsize, phnum, 0, 0, 0)
    # ph0: ELF + program header metadata segment (type=0, offset=0, filesz=256)
    struct.pack_into("<8I", buf, phoff + 0 * 32, 0, 0, 0, 0, 256, 0, 0, 4)
    # ph1: Qualcomm MBN hash segment (flags bits 26:24 == 2)
    struct.pack_into("<8I", buf, phoff + 1 * 32, 0, 256, 0, 0, 256, 0, 2 << 24, 4)
    # ph2: Relocatable PT_LOAD segment (type=1, offset=4096, paddr=0x80000000, filesz=4096, memsz=8192, flag bit 27)
    struct.pack_into("<8I", buf, phoff + 2 * 32, 1, 4096, 0x80000000, 0x80000000, 4096, 8192, (1 << 27) | 5, 4096)
    buf[256:512] = b"\xaa" * 256
    buf[4096:8192] = b"\x55" * 4096
    device_firmware.validate_a750_zap_firmware(bytes(buf))
    return bytes(buf)
