"""Inspect and ad-hoc sign thin arm64e Mach-O binaries with explicit CodeDirectory page sizes."""
from __future__ import annotations

import hashlib
from pathlib import Path
import plistlib
import struct

DEFAULT_SIGN_PAGE_BYTES = 4096
DEFAULT_INSPECT_PAGE_BYTES = 16384

EMPTY_REQUIREMENTS_BLOB = struct.pack(">3I", 0xFADE0C01, 12, 0)
EMPTY_CMS_BLOB = struct.pack(">2I", 0xFADE0B01, 8)


def _der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes((n,))
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes((0x80 | len(raw),)) + raw


def _der_tlv(tag: int, body: bytes) -> bytes:
    return bytes((tag,)) + _der_len(len(body)) + body


def _der_encode_int(val: int) -> bytes:
    if val == 0:
        raw = b"\x00"
    elif val > 0:
        raw = val.to_bytes((val.bit_length() + 8) // 8, "big")
    else:
        nbytes = ((val + 1).bit_length() + 8) // 8
        raw = val.to_bytes(nbytes, "big", signed=True)
    return _der_tlv(0x02, raw)


def _der_encode_entitlement_dict(mapping: dict) -> bytes:
    """将字典编码为 Apple CoreEntitlements 规范上下文构造标签 0xB0，并按原始键名 UTF-8 字节序排序。"""
    entries = []
    for k, v in sorted(mapping.items(), key=lambda kv: str(kv[0]).encode("utf-8")):
        key_bytes = str(k).encode("utf-8")
        entries.append(_der_tlv(0x30, _der_tlv(0x0C, key_bytes) + _der_encode_entitlement_value(v)))
    return _der_tlv(0xB0, b"".join(entries))


def _der_encode_entitlement_value(val) -> bytes:
    if isinstance(val, bool):
        return _der_tlv(0x01, b"\xff" if val else b"\x00")
    if isinstance(val, int):
        return _der_encode_int(val)
    if isinstance(val, str):
        return _der_tlv(0x0C, val.encode("utf-8"))
    if isinstance(val, (list, tuple)):
        return _der_tlv(0x30, b"".join(_der_encode_entitlement_value(v) for v in val))
    if isinstance(val, dict):
        return _der_encode_entitlement_dict(val)
    raise TypeError(f"不支持的 Entitlement DER 值类型: {type(val).__name__}")


def encode_der_entitlements(entitlements_dict: dict) -> bytes:
    """将 Entitlements 字典编码为 Apple CoreEntitlements 规范 ASN.1 DER（[APPLICATION 16] { INT(1), CONT [16] }）。"""
    return _der_tlv(0x70, _der_encode_int(1) + _der_encode_entitlement_dict(entitlements_dict))


def resign_macho_adhoc(
    binary_path: Path,
    ident: str,
    *,
    entitlements_plist: Path | None = None,
    special_slots: dict[int, bytes] | None = None,
    main_binary: bool = True,
    code_page_bytes: int = DEFAULT_SIGN_PAGE_BYTES,
) -> bytes:
    """将 thin arm64e Mach-O 重签为 Apple codesign/rcodesign 标准兼容的 v0x20400 Ad-Hoc SuperBlob。

    补齐 ldid-metal 缺失的 __TEXT execSegBase/execSegLimit/execSegFlags(CS_EXECSEG_MAIN_BINARY)、
    CSSLOT_REQUIREMENTS (slot 2 / -2)、CSSLOT_DER_ENTITLEMENTS (slot 7 / -7) 及空 CMS 槽位，
    避免 macOS 27 Gatekeeper / syspolicyd 误报“.app 已损坏”。
    """
    path = Path(binary_path)
    raw = bytearray(path.read_bytes())
    if len(raw) < 32:
        raise ValueError("Mach-O 文件头不完整")
    magic, cpu, sub, kind, ncmds, sizeofcmds = struct.unpack_from("<6I", raw, 0)
    valid_kinds = (2,) if main_binary else (6, 8)
    if (magic, cpu) != (0xFEEDFACF, 0x100000C) or kind not in valid_kinds:
        raise ValueError("Mach-O 类型与待签名的 arm64/arm64e 程序或插件不符")

    at = 32
    end = 32 + sizeofcmds
    if end > len(raw):
        raise ValueError("Mach-O 加载命令越界")
    text_fileoff = 0
    text_filesize = 0
    linkedit_cmd_off = None
    linkedit_fileoff = 0
    cs_cmd_off = None
    cs_dataoff = None

    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", raw, at)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = bytes(raw[at + 8 : at + 24]).split(b"\0", 1)[0]
            _, _, fileoff, filesize = struct.unpack_from("<4Q", raw, at + 24)
            if segname == b"__TEXT":
                text_fileoff = fileoff
                text_filesize = filesize
            elif segname == b"__LINKEDIT":
                linkedit_cmd_off = at
                linkedit_fileoff = fileoff
        elif cmd == 0x1D:  # LC_CODE_SIGNATURE
            cs_cmd_off = at
            cs_dataoff, _ = struct.unpack_from("<2I", raw, at + 8)
        at += cmdsize

    if cs_cmd_off is None or cs_dataoff is None or linkedit_cmd_off is None:
        raise ValueError("Mach-O 缺少 LC_CODE_SIGNATURE 或 __LINKEDIT 段")
    if text_filesize == 0:
        raise ValueError("Mach-O 缺少有效的 __TEXT 段大小")

    code_limit = cs_dataoff
    del raw[code_limit:]

    slots_data: dict[int, bytes] = dict(special_slots or {})
    extra_blobs: list[tuple[int, bytes]] = [(2, EMPTY_REQUIREMENTS_BLOB)]
    slots_data[2] = EMPTY_REQUIREMENTS_BLOB

    if entitlements_plist is not None and Path(entitlements_plist).is_file():
        xml_bytes = Path(entitlements_plist).read_bytes()
        ent_dict = plistlib.loads(xml_bytes)
        if isinstance(ent_dict, dict) and ent_dict:
            xml_blob = struct.pack(">2I", 0xFADE7171, 8 + len(xml_bytes)) + xml_bytes
            der_body = encode_der_entitlements(ent_dict)
            der_blob = struct.pack(">2I", 0xFADE7172, 8 + len(der_body)) + der_body
            extra_blobs.append((5, xml_blob))
            extra_blobs.append((7, der_blob))
            slots_data[5] = xml_blob
            slots_data[7] = der_blob

    extra_blobs.append((0x10000, EMPTY_CMS_BLOB))

    if code_page_bytes not in (4096, 16384):
        raise ValueError("CodeDirectory 仅支持 4 KiB 或 16 KiB 签名页")
    page_size = code_page_bytes
    page_shift = page_size.bit_length() - 1
    n_code_slots = (code_limit + page_size - 1) // page_size
    n_special_slots = max(slots_data.keys()) if slots_data else 0

    ident_bytes = ident.encode("utf-8") + b"\x00"
    cd_header_len = 88
    ident_offset = cd_header_len
    hash_offset = ident_offset + len(ident_bytes) + n_special_slots * 32

    special_hashes = bytearray()
    for slot_idx in range(n_special_slots, 0, -1):
        payload = slots_data.get(slot_idx)
        special_hashes.extend(hashlib.sha256(payload).digest() if payload is not None else (b"\x00" * 32))

    cd_len = hash_offset + n_code_slots * 32
    sb_header_len = 12 + (1 + len(extra_blobs)) * 8
    sb_raw_len = sb_header_len + cd_len + sum(len(b) for _, b in extra_blobs)
    sb_pad = (-sb_raw_len) % 16
    new_cs_size = sb_raw_len + sb_pad

    struct.pack_into("<2I", raw, cs_cmd_off + 8, code_limit, new_cs_size)
    new_linkedit_filesize = (code_limit + new_cs_size) - linkedit_fileoff
    new_linkedit_vmsize = (new_linkedit_filesize + 0x3FFF) & ~0x3FFF
    struct.pack_into("<Q", raw, linkedit_cmd_off + 32, new_linkedit_vmsize)
    struct.pack_into("<Q", raw, linkedit_cmd_off + 48, new_linkedit_filesize)

    code_hashes = bytearray()
    for i in range(n_code_slots):
        chunk = raw[i * page_size : min((i + 1) * page_size, code_limit)]
        code_hashes.extend(hashlib.sha256(chunk).digest())

    exec_seg_flags = 0x1 if main_binary else 0x0  # CS_EXECSEG_MAIN_BINARY
    cd_header = struct.pack(
        ">9I4B4IQ3Q",
        0xFADE0C02,          # magic
        cd_len,              # length
        0x20400,             # version
        0x00000002,          # flags: CS_ADHOC
        hash_offset,         # hashOffset
        ident_offset,        # identOffset
        n_special_slots,     # nSpecialSlots
        n_code_slots,        # nCodeSlots
        code_limit,          # codeLimit
        32,                  # hashSize (SHA-256)
        2,                   # hashType (kSecCodeSignatureHashSHA256)
        0,                   # platform
        page_shift,          # log2 of the CodeDirectory page size
        0,                   # spare2
        0,                   # scatterOffset
        0,                   # teamOffset
        0,                   # spare3
        0,                   # codeLimit64
        text_fileoff,        # execSegBase
        text_filesize,       # execSegLimit
        exec_seg_flags,      # execSegFlags
    )
    assert len(cd_header) == cd_header_len
    cd_blob = cd_header + ident_bytes + bytes(special_hashes) + bytes(code_hashes)
    assert len(cd_blob) == cd_len

    all_blobs = [(0, cd_blob), *extra_blobs]
    offsets = []
    cur = sb_header_len
    for slot_id, blob in all_blobs:
        offsets.append((slot_id, cur))
        cur += len(blob)
    assert cur == sb_raw_len
    superblob = bytearray(struct.pack(">3I", 0xFADE0CC0, cur, len(all_blobs)))
    for slot_id, off in offsets:
        superblob.extend(struct.pack(">2I", slot_id, off))
    for _, blob in all_blobs:
        superblob.extend(blob)
    if sb_pad:
        superblob.extend(b"\x00" * sb_pad)
    assert len(superblob) == new_cs_size

    raw.extend(superblob)
    final_bytes = bytes(raw)
    path.write_bytes(final_bytes)
    return final_bytes


def inspect(path, identifier="org.unixnu.apfs_boot_util", subtypes=(0x80000002,), *, code_page_bytes=DEFAULT_INSPECT_PAGE_BYTES):
    if code_page_bytes not in (4096, 16384):
        raise ValueError("Unsupported CodeDirectory page size")
    data = path.read_bytes()
    magic, cpu, subtype, kind, count, size, flags, _ = struct.unpack_from("<8I", data)
    if (magic, cpu, kind) != (0xFEEDFACF, 0x100000C, 2) or subtype not in subtypes:
        raise ValueError("Require a stable-ABI arm64e MH_EXECUTE")
    at, signature, dylibs, deployment = 32, None, [], None
    for _ in range(count):
        command, length = struct.unpack_from("<II", data, at)
        if length < 8 or at + length > 32 + size:
            raise ValueError("Invalid Mach-O load command")
        if command == 0x1D:
            signature = struct.unpack_from("<II", data, at + 8)
        if command == 0x32:
            deployment = struct.unpack_from("<III", data, at + 8)
        if command == 0xC:
            name = at + struct.unpack_from("<I", data, at + 8)[0]
            dylibs.append(data[name:data.index(b"\0", name, at + length)].decode())
        at += length
    if dylibs != ["/usr/lib/libSystem.B.dylib"] or deployment is None or deployment[:2] != (1, 27 << 16):
        raise ValueError("Unexpected original library dependency or macOS deployment")
    if signature is None:
        raise ValueError("Executable has no real code signature")
    offset, size = signature
    encoded = data[offset:offset + size]
    magic, length, count = struct.unpack_from(">III", encoded)
    if magic != 0xFADE0CC0 or length > len(encoded) or 12 + count * 8 > length:
        raise ValueError("Invalid signature superblob")
    blobs = {}
    for index in range(count):
        slot, position = struct.unpack_from(">II", encoded, 12 + index * 8)
        blob_length = struct.unpack_from(">I", encoded, position + 4)[0]
        if position + blob_length > length or slot in blobs:
            raise ValueError("Invalid signature blob bounds")
        blobs[slot] = encoded[position:position + blob_length]
    cd = blobs[0]
    magic, length, version, flags, hashes, identity, special, slots, limit = struct.unpack_from(">9I", cd)
    hash_size, hash_type, platform, shift = cd[36:40]
    if (magic, length, hash_size, hash_type, shift) != (0xFADE0C02, len(cd), 32, 2, code_page_bytes.bit_length()-1):
        raise ValueError(f"Require SHA-256 and {code_page_bytes // 1024} KiB CodeDirectory pages")
    if not flags & 2 or limit != offset or slots != (limit + code_page_bytes - 1) // code_page_bytes:
        raise ValueError("Invalid ad-hoc signature flags or code extent")
    if hashes < special * 32 or hashes + slots * 32 > len(cd):
        raise ValueError("CodeDirectory hashes exceed the blob")
    for index in range(slots):
        actual = hashlib.sha256(data[index * code_page_bytes:min(limit, (index + 1) * code_page_bytes)]).digest()
        if actual != cd[hashes + index * 32:hashes + (index + 1) * 32]:
            raise ValueError(f"Code slot {index} does not authenticate the executable bytes")
    for slot in range(1, special + 1):
        actual = hashlib.sha256(blobs[slot]).digest() if slot in blobs else bytes(32)
        if actual != cd[hashes - slot * 32:hashes - (slot - 1) * 32]:
            raise ValueError(f"Special slot {slot} hash mismatch")
    name = cd[identity:cd.index(b"\0", identity)].decode()
    if name != identifier:
        raise ValueError("Unexpected executable signing identity")
    return dict(arm64e=True, cpu_subtype=hex(subtype), code_signature_page_size=code_page_bytes, adhoc=True, code_slots=slots,
                cdhash=hashlib.sha256(cd).digest()[:20].hex(), identifier=name,
                dylibs=dylibs, deployment=list(deployment), executable_sha256=hashlib.sha256(data).hexdigest(),
                executable_bytes=len(data), runtime_verified=False)
