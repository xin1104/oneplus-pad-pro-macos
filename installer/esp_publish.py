# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline FAT32 staging for the board's existing 4 KiB ESP.

Only the EFI short entry in the existing root is the commit record. Build a
disjoint tree in free clusters, preserving identical files by digest. During
publication both trees have complete chains. No live filesystem is mounted.

Power-cut atomicity premise: relies on the target UFS 4 KiB physical sector
providing atomic single-4 KiB-sector writes and obeying fsync barriers.
"""
from contextlib import contextmanager
import hashlib
import mmap
import os
from pathlib import Path
import struct
import sys
import tempfile

from . import boot_guard

SECTOR = 4096
END = 0x0fffffff
BAD_CLUSTER = 0x0ffffff7
_BLKFLSBUF = 0x1261


class PreWriteValidationError(ValueError):
    """Raised before mutating any sector on the live partition."""


def require(condition, reason, *, prewrite=False):
    if not condition:
        raise (PreWriteValidationError if prewrite else ValueError)(reason)


@contextmanager
def mapped(path):
    with Path(path).open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
        yield data


def u16(data, at):
    return struct.unpack_from("<H", data, at)[0]


def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]


def link(data, offset, cluster):
    struct.pack_into("<H", data, offset + 20, cluster >> 16)
    struct.pack_into("<H", data, offset + 26, cluster & 65535)


def _pread_exact(fd, size, offset):
    chunks = []
    remaining = size
    pos = offset
    while remaining > 0:
        part = os.pread(fd, remaining, pos)
        if not part:
            break
        chunks.append(part)
        pos += len(part)
        remaining -= len(part)
    return b"".join(chunks)


def _pwrite_all(fd, offset, block):
    view = memoryview(block)
    written = 0
    while written < len(view):
        n = os.pwrite(fd, view[written:], offset + written)
        if n <= 0:
            raise OSError("启动卷写入不完整")
        written += n


def _flush_device(fd, live):
    os.fsync(fd)
    if sys.platform.startswith("linux") and Path(live).is_block_device():
        import fcntl
        fcntl.ioctl(fd, _BLKFLSBUF)


class Volume:
    def __init__(self, data):
        self.data = data
        require(15 * SECTOR <= len(data) <= 1 << 30 and data[510:512] == b"\x55\xaa"
                and data[82:90] == b"FAT32   " and u16(data, 11) == SECTOR
                and data[16] == 2 and not (u16(data, 40) & 128)
                and u32(data, 32) * SECTOR == len(data), "ESP 需要双表 4 KiB FAT32")
        sectors = data[13]
        require(sectors in (1, 2, 4, 8, 16, 32), "无效的 FAT32 簇大小")
        self.unit = SECTOR * sectors
        self.fat = u16(data, 14) * SECTOR
        self.size = u32(data, 36) * SECTOR
        self.start = self.fat + self.size * 2
        self.limit = 2 + (len(data) - self.start) // self.unit
        require(self.fat >= 2 * SECTOR and self.start < len(data) and
                3 <= self.limit <= self.size // 4, "FAT32 范围无效")
        self.root = u32(data, 44)
        self.refs = set()
        self.files = {}
        self.dirs = {}
        self.efi = None
        self.walk(self.root, True, 0, 0, False)
        require(self.efi is not None, "启动卷缺少 EFI 目录")

    def offset(self, c):
        return self.start + (c - 2) * self.unit

    def value(self, c, copy=0):
        return u32(self.data, self.fat + self.size * copy + c * 4) & END

    def walk(self, first, directory, length, depth, inside):
        require(depth <= 32, "FAT32 目录过深")
        chain = []
        c = first
        while True:
            require(2 <= c < self.limit and c not in self.refs, "FAT32 簇链越界、循环或交叉引用")
            self.refs.add(c)
            chain.append(c)
            nxt = self.value(c)
            require(nxt == self.value(c, 1), "活动 FAT32 簇链副本不一致")
            if nxt >= 0xffffff8:
                break
            c = nxt
        if not directory:
            require((len(chain) - 1) * self.unit < length <= len(chain) * self.unit, "FAT32 文件长度异常")
            if inside:
                h = hashlib.sha256()
                for c in chain:
                    pos = self.offset(c)
                    h.update(self.data[pos:pos + min(length, self.unit)])
                    length -= self.unit
                self.files[first] = (chain, h.digest())
            return
        if inside:
            self.dirs[first] = chain
        for c in chain:
            pos = self.offset(c)
            for at in range(pos, pos + self.unit, 32):
                if self.data[at] == 0:
                    return
                attr = self.data[at + 11]
                if self.data[at] == 0xe5 or attr & 8:
                    continue
                name = self.data[at:at + 11]
                if name in (b".          ", b"..         "):
                    continue
                child = u16(self.data, at + 20) * 65536 + u16(self.data, at + 26)
                size = u32(self.data, at + 28)
                is_dir = bool(attr & 16)
                efi = not depth and name.upper() == b"EFI        "
                if efi:
                    require(self.efi is None and is_dir, "EFI 入口重复或类型错误")
                    self.efi = (at, child)
                if not child and not is_dir and not size:
                    continue
                self.walk(child, is_dir, size, depth + 1, inside or efi)


def _is_reclaimable(vol, c):
    return c not in vol.refs and vol.value(c) != BAD_CLUSTER and vol.value(c, 1) != BAD_CLUSTER


def _plan_cluster_allocation(old, new):
    """Compute cluster assignments for staging `new` into reclaimable clusters of `old` without writing."""
    reuse = {}
    for chain, digest in old.files.values():
        reuse.setdefault(digest, []).append(chain)
    free = (c for c in range(2, old.limit) if _is_reclaimable(old, c))
    moved, copied, shared = {new.root: old.root}, [], set()

    def assign(chain, keep=None):
        dst = keep if keep is not None else [next(free, 0) for _ in chain]
        require(len(chain) == len(dst) and all(dst), "安全暂存空间不足，原启动卷未改写", prewrite=True)
        moved.update(zip(chain, dst))
        if keep is not None:
            shared.update(dst)
            return
        copied.extend(zip(chain, dst))

    for chain in new.dirs.values():
        assign(chain)
    for chain, digest in new.files.values():
        match = reuse.get(digest)
        assign(chain, match.pop() if match else None)
    return moved, copied, shared


def estimate_required_free_bytes(esp_path, candidate_files, *, dir_clusters=0):
    """Read-only estimate of reclaimable bytes required to stage `candidate_files` on `esp_path`.

    `candidate_files` is an iterable of `(size_bytes, sha256_or_none)` tuples representing
    regular files that will live under EFI/. Files whose SHA-256 matches an existing file
    in `esp_path` reuse those clusters (one-for-one) just like `prepare()`.
    """
    with mapped(esp_path) as raw:
        old = Volume(raw)
        reuse_counts = {}
        for _, digest in old.files.values():
            reuse_counts[digest] = reuse_counts.get(digest, 0) + 1
        needed_clusters = max(int(dir_clusters), 0)
        for size_bytes, digest in candidate_files:
            raw_digest = None
            if isinstance(digest, bytes) and len(digest) == 32:
                raw_digest = digest
            elif isinstance(digest, str) and len(digest) == 64:
                try:
                    raw_digest = bytes.fromhex(digest)
                except ValueError:
                    raw_digest = None
            if raw_digest is not None and reuse_counts.get(raw_digest, 0) > 0:
                reuse_counts[raw_digest] -= 1
                continue
            if size_bytes > 0:
                needed_clusters += (size_bytes + old.unit - 1) // old.unit
        return needed_clusters * old.unit


def preflight_volume(esp_path, *, required_free_bytes=0):
    """Read-only preflight before destructive storage steps (e.g. reinstall)."""
    with mapped(esp_path) as raw:
        vol = Volume(raw)
        if required_free_bytes > 0:
            avail = sum(1 for c in range(2, vol.limit) if _is_reclaimable(vol, c))
            needed = (required_free_bytes + vol.unit - 1) // vol.unit
            require(avail >= needed, "安全暂存空间不足，原启动卷未改写", prewrite=True)
        return vol.unit


def verify_staged_pair(previous, candidate):
    """Read-only check that `candidate` is a valid disjoint staged image derived from `previous`."""
    with mapped(previous) as old, mapped(candidate) as new:
        a, b = Volume(old), Volume(new)
        require((a.start, a.unit, a.fat, a.root, a.efi[0], len(old)) ==
                (b.start, b.unit, b.fat, b.root, b.efi[0], len(new)), "ESP 几何或入口改变", prewrite=True)
        for c in b.refs:
            if c in a.refs:
                require(a.value(c) == b.value(c), "在用 FAT 链被改写", prewrite=True)
            else:
                require(_is_reclaimable(a, c), "目标簇已被占用", prewrite=True)
        commit = a.efi[0] // SECTOR * SECTOR
        entry = bytearray(old[commit:commit + SECTOR])
        link(entry, a.efi[0] - commit, b.efi[1])
        require(entry == new[commit:commit + SECTOR], "非预期 EFI 根目录改动", prewrite=True)
        return a.unit


def prepare(previous, candidate):
    """Prepare a byte-exact target locally. Never modify either live partition."""
    previous, candidate = Path(previous), Path(candidate)
    require(not previous.samefile(candidate), "新旧 ESP 不能是同一文件")
    with mapped(previous) as a, mapped(candidate) as b:
        old, new = Volume(a), Volume(b)
        require(len(a) == len(b) and old.unit == new.unit, "ESP 容量或簇大小变化")
        fat = bytearray(a[old.fat:old.fat + old.size])
        # Reclaim unreachable non-bad orphan clusters left by a prior power cut
        # (e.g. during union/commit/clean) so repeated interruptions cannot exhaust ESP space.
        for c in range(2, old.limit):
            if _is_reclaimable(old, c):
                struct.pack_into("<I", fat, c * 4, 0)
        moved, copied, shared = _plan_cluster_allocation(old, new)
        for chain in list(new.dirs.values()) + [x[0] for x in new.files.values()]:
            dst = [moved[c] for c in chain]
            if any(c not in shared for c in dst):
                for i, c in enumerate(dst):
                    struct.pack_into("<I", fat, c * 4, dst[i + 1] if i + 1 < len(dst) else END)
        for chain in list(old.dirs.values()) + [x[0] for x in old.files.values()]:
            for c in chain:
                if c not in shared:
                    struct.pack_into("<I", fat, c * 4, 0)

        # Build rewritten directory blocks chain-by-chain so an early 0x00 EOD
        # terminates the entire directory chain identically to Volume.walk().
        rewritten_dirs = {}
        for chain in new.dirs.values():
            eod = False
            for src in chain:
                pos = new.offset(src)
                if eod:
                    rewritten_dirs[src] = bytes(new.unit)
                    continue
                block = bytearray(b[pos:pos + new.unit])
                for at in range(0, new.unit, 32):
                    if block[at] == 0:
                        eod = True
                        block[at:] = bytes(new.unit - at)
                        break
                    if block[at] == 0xe5 or block[at + 11] & 8:
                        continue
                    child = u16(block, at + 20) * 65536 + u16(block, at + 26)
                    if child:
                        require(child in moved, "目录引用了未分配的簇")
                        link(block, at, moved[child])
                rewritten_dirs[src] = bytes(block)

        with tempfile.NamedTemporaryFile(dir=candidate.parent, delete=False) as tmp:
            path = Path(tmp.name)
        try:
            with path.open("r+b") as f:
                # Don't map a writable tmpfs file: ENOSPC must be an ordinary
                # I/O error, not SIGBUS. The complete previous image stays intact.
                for pos in range(0, len(a), 1 << 20):
                    block = a[pos:pos + (1 << 20)]
                    if block.count(0) != len(block):
                        f.seek(pos)
                        f.write(block)
                f.truncate(len(a))
                for src, dst in copied:
                    block = rewritten_dirs[src] if src in rewritten_dirs else b[new.offset(src):new.offset(src) + new.unit]
                    f.seek(old.offset(dst))
                    f.write(block)
                f.seek(old.fat)
                f.write(fat)
                f.write(fat)
                for nr in (u16(a, 48), u16(a, 50) + u16(a, 48)):
                    pos = nr * SECTOR
                    if 0 < pos < old.fat and u32(a, pos) == 0x41615252 and u32(a, pos + 484) == 0x61417272:
                        f.seek(pos + 488)
                        f.write(b"\xff" * 8)  # invalidate cached free count and hint
                at = old.efi[0]
                entry = bytearray(a[at:at + 32])
                link(entry, 0, moved[new.efi[1]])
                f.seek(at)
                f.write(entry)
                f.flush()
                os.fsync(f.fileno())
            with mapped(path) as staged:
                check = Volume(staged)
                require(len(check.dirs) == len(new.dirs) and
                        sorted(x[1] for x in check.files.values()) == sorted(x[1] for x in new.files.values()),
                        "ESP 暂存目录复核失败")
            os.replace(path, candidate)
        finally:
            path.unlink(missing_ok=True)


def _verify_reverse_state(fd, old, new, a, b, union, commit, entry, dirty_set):
    """Refuse to write a single byte during rollback if any unknown out-of-band data exists."""
    require(_pread_exact(fd, SECTOR, len(old)) == b"", "回滚前 ESP 容量异常", prewrite=True)
    live_commit = _pread_exact(fd, SECTOR, commit)
    require(live_commit in (bytes(entry), old[commit:commit + SECTOR]),
            "无法识别 ESP 提交扇区，保留备份", prewrite=True)
    # Check both FAT mirrors contain only entries from old, new, or union (never out-of-band files).
    for mirror in (0, 1):
        fat_pos = a.fat + mirror * a.size
        live_fat = _pread_exact(fd, a.size, fat_pos)
        require(len(live_fat) == a.size, "回滚前 FAT 读取不完整", prewrite=True)
        for c in range(2, a.limit):
            val = u32(live_fat, c * 4) & END
            allowed = {a.value(c), a.value(c, 1), b.value(c), u32(union, c * 4) & END}
            require(val in allowed, "检测到事务外 ESP 改动，拒绝覆盖并保留备份", prewrite=True)
    # Check every non-FAT sector outside commit is strictly old (or old/new for planned dirty sectors).
    for pos in range(0, len(old), 1 << 20):
        n = min(len(old), pos + (1 << 20))
        actual = _pread_exact(fd, n - pos, pos)
        require(len(actual) == n - pos, "回滚前 ESP 读取不完整", prewrite=True)
        for at in range(pos, n, SECTOR):
            if at == commit or a.fat <= at < a.start:
                continue
            chunk = actual[at - pos:at - pos + SECTOR]
            if at in dirty_set:
                require(chunk in (old[at:at + SECTOR], new[at:at + SECTOR]),
                        "检测到事务外 ESP 改动，拒绝覆盖并保留备份", prewrite=True)
            else:
                require(chunk == old[at:at + SECTOR],
                        "检测到事务外 ESP 改动，拒绝覆盖并保留备份", prewrite=True)


def publish(live, previous, candidate, *, reverse=False, checkpoint=None):
    """A switch is one aligned sector. Rollback uses the union FAT in reverse."""
    with mapped(previous) as old, mapped(candidate) as new, Path(live).open("r+b", buffering=0) as disk:
        a, b = Volume(old), Volume(new)
        require((a.start, a.unit, a.fat, a.root, a.efi[0], len(old)) ==
                (b.start, b.unit, b.fat, b.root, b.efi[0], len(new)), "ESP 几何或入口改变", prewrite=True)
        fd = disk.fileno()
        commit = a.efi[0] // SECTOR * SECTOR
        union = bytearray(old[a.fat:a.fat + a.size])
        for c in b.refs:
            if c in a.refs:
                require(a.value(c) == b.value(c), "在用 FAT 链被改写", prewrite=True)
            else:
                require(_is_reclaimable(a, c), "目标簇已被占用", prewrite=True)
                struct.pack_into("<I", union, c * 4, b.value(c))
        # Only the EFI cluster pointer can change in the commit sector.
        entry = bytearray(old[commit:commit + SECTOR])
        link(entry, a.efi[0] - commit, b.efi[1])
        require(entry == new[commit:commit + SECTOR], "非预期 EFI 根目录改动", prewrite=True)
        target = old if reverse else new
        dirty = []
        for pos in range(0, len(old), SECTOR):
            left, right = old[pos:pos + SECTOR], new[pos:pos + SECTOR]
            if left != right and pos != commit and not a.fat <= pos < a.start:
                if pos >= a.start:
                    c = 2 + (pos - a.start) // a.unit
                    require(c in b.refs and c not in a.refs, "禁止覆盖在用数据", prewrite=True)
                else:
                    require(pos and u32(left, 0) == 0x41615252 and left[:488] == right[:488]
                            and left[496:] == right[496:], "禁止修改 ESP 引导扇区", prewrite=True)
                dirty.append(pos)
        if not reverse:
            require(_pread_exact(fd, SECTOR, len(old)) == b"" and
                    all(_pread_exact(fd, min(1 << 20, len(old) - pos), pos) == old[pos:pos + (1 << 20)]
                        for pos in range(0, len(old), 1 << 20)),
                    "写入前 ESP 已改变", prewrite=True)
        else:
            _verify_reverse_state(fd, old, new, a, b, union, commit, entry, set(dirty))

        def phase(name, records):
            for pos, block in records:
                if _pread_exact(fd, len(block), pos) == block:
                    continue
                _pwrite_all(fd, pos, block)
                if checkpoint:
                    checkpoint(name)
            _flush_device(fd, live)

        def payload():
            for pos in dirty:
                yield pos, target[pos:pos + SECTOR]

        def tables(final):
            for mirror in (1, 0):
                start = a.fat + mirror * a.size
                for delta in range(0, a.size, SECTOR):
                    pos = start + delta
                    yield pos, target[pos:pos + SECTOR] if final else union[delta:delta + SECTOR]

        if not reverse:
            phase("data", payload())
        phase("union", tables(False))
        for pos, block in tables(False):
            require(_pread_exact(fd, len(block), pos) == block, "FAT 预提交回读失败")
        # Check the whole destination including every reused file before publish.
        for pos in range(a.start, len(target), 1 << 20):
            n = min(len(target), pos + (1 << 20))
            actual = _pread_exact(fd, n - pos, pos)
            if pos <= commit < n or reverse:
                for at in range(pos, n, SECTOR):
                    if at != commit and (not reverse or 2 + (at - a.start) // a.unit in a.refs):
                        require(actual[at - pos:at - pos + SECTOR] == target[at:at + SECTOR], "EFI 数据回读失败")
            else:
                require(actual == target[pos:n], "EFI 数据回读失败")
        phase("commit", [(commit, target[commit:commit + SECTOR])])
        require(_pread_exact(fd, SECTOR, commit) == target[commit:commit + SECTOR], "EFI 入口提交失败")
        phase("clean", tables(True))
        if reverse:
            phase("restore", payload())


def clear_guard(data):
    require(len(data) >= 2 * SECTOR, "NVRAM 容量异常")
    current = boot_guard.load(data)
    fresh = boot_guard.clear(current)
    if fresh == current:
        return data
    at = fresh.slot * boot_guard.SLOT_BYTES
    return data[:at] + boot_guard.encode(fresh) + data[at + boot_guard.RECORD_BYTES:]


def write_guard(live, data, *, expected_old=None, expected_new=None, reverse=False):
    """Only the inactive guard slot may change on forward publish; preserve RTC, traces and preferences."""
    with Path(live).open("r+b", buffering=0) as disk:
        fd = disk.fileno()
        old = _pread_exact(fd, len(data) + 1, 0)
        require(len(old) == len(data) >= 2 * SECTOR, "NVRAM 容量异常", prewrite=True)
        if expected_old is not None and not reverse:
            require(old == expected_old, "写入前 NVRAM 已改变", prewrite=True)
        changed = [i for i in range(0, len(data), SECTOR) if old[i:i + SECTOR] != data[i:i + SECTOR]]
        if not changed:
            return
        require(len(changed) == 1 and changed[0] in (0, SECTOR), "仅允许写入单一启动计数槽", prewrite=True)
        pos = changed[0]
        require(old[pos + 64:pos + SECTOR] == data[pos + 64:pos + SECTOR], "启动计数槽其余内容变化", prewrite=True)
        if not reverse:
            cur = boot_guard.load(old)
            if cur.slot >= 0:
                require(pos == boot_guard.next_slot(cur) * SECTOR, "禁止覆盖活动启动计数槽", prewrite=True)
            require(boot_guard.decode(data[pos:pos + boot_guard.RECORD_BYTES]) is not None,
                    "启动计数记录无效", prewrite=True)
        elif expected_new is not None:
            require(len(expected_new) == len(data), "NVRAM 目标镜像容量异常", prewrite=True)
            planned = [i for i in range(0, len(data), SECTOR) if expected_new[i:i + SECTOR] != data[i:i + SECTOR]]
            require(planned == [pos], "回滚 NVRAM 改动超出计划槽位", prewrite=True)
            if old != expected_new:
                # Permit rollback of a torn/corrupt partial write in our planned slot,
                # but refuse to overwrite a valid out-of-band firmware record.
                require(boot_guard.decode(old[pos:pos + boot_guard.RECORD_BYTES]) is None,
                        "检测到事务外 NVRAM 改动，拒绝覆盖并保留备份", prewrite=True)
        _pwrite_all(fd, pos, data[pos:pos + SECTOR])
        _flush_device(fd, live)
        require(_pread_exact(fd, SECTOR, pos) == data[pos:pos + SECTOR], "启动计数回读失败")
