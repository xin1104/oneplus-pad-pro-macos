# SPDX-License-Identifier: BSD-2-Clause-Patent
"""File-only power cuts. A cut falls BETWEEN durable 4 KiB writes, never on hardware."""
from pathlib import Path
import os
import shutil
import struct
import tempfile
import unittest

from installer import boot_guard, esp_publish as pub


def image(path, payload, *, identical=b"backup", size=32):
    # Reduced FAT32 geometry, with the same 4096-byte sectors as the board.
    s = 4096
    data = bytearray(s*size)
    data[510:512]=b"\x55\xaa"
    data[82:90]=b"FAT32   "
    struct.pack_into("<HBHB",data,11,s,1,8,2)
    struct.pack_into("<IIHHIHH",data,32,size,1,0,0,2,1,6)
    for i in (1,7):
        struct.pack_into("<I",data,i*s,0x41615252)
        struct.pack_into("<I",data,i*s+484,0x61417272)
    for i in (8,9):
        struct.pack_into("<7I",data,i*s,0xffffff8,0xfffffff,0xfffffff,0xfffffff,5,0xfffffff,0xfffffff)
    def entry(c,slot,name,attr,n,length=0):
        pos=(8+c)*s+slot*32
        data[pos:pos+11]=name.ljust(11,b' ')
        data[pos+11]=attr
        struct.pack_into("<HI",data,pos+26,n,length)
    entry(2,0,b"EFI",16,3)
    entry(3,0,b".",16,3)
    entry(3,1,b"..",16,0)
    entry(3,2,b"KERNEL  BIN",32,4,2*s)
    entry(3,3,b"STOCK   IMG",32,6,len(identical))
    data[12*s:14*s]=bytes([payload])*2*s
    data[14*s:14*s+len(identical)]=identical
    path.write_bytes(data)


def visible(path, index=0):
    # Independent firmware-style lookup, not the publisher's FAT reader.
    raw=path.read_bytes()
    u16=lambda pos: struct.unpack_from("<H",raw,pos)[0]
    clus=lambda entry_pos: (u16(entry_pos+20)<<16)|u16(entry_pos+26)
    cluster=lambda c: (c+8)*4096
    efi=clus(cluster(2))
    a=clus(cluster(efi)+64)
    b=struct.unpack_from("<I",raw,(8+index)*4096+a*4)[0]&0xfffffff
    backup=clus(cluster(efi)+96)
    assert raw[cluster(backup):cluster(backup)+6]==b"backup"
    return raw[cluster(a):cluster(a)+4096]+raw[cluster(b):cluster(b)+4096]


class Cut(BaseException):
    pass


class Interruption(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.old,self.new,self.live=[Path(tmp.name)/n for n in ("old","new","live")]
        image(self.old,65)
        image(self.new,66)
        shutil.copyfile(self.old,self.live)

    def test_every_sector_forward_reverse_and_retry(self):
        pub.prepare(self.old,self.new)
        expected=(b"A"*8192,b"B"*8192)
        self.assertEqual(visible(self.new),expected[1])
        for reverse in (False,True):
            for point in range(100):
                shutil.copyfile(self.new if reverse else self.old,self.live)
                seen=[]
                def cut(phase):
                    seen.append(phase)
                    self.assertIn(visible(self.live),expected)
                    self.assertEqual(visible(self.live,1),visible(self.live))
                    if len(seen)==point+1: raise Cut
                try:
                    pub.publish(self.live,self.old,self.new,reverse=reverse,checkpoint=cut)
                except Cut:
                    # A subsequent boot sees only one complete EFI tree.
                    self.assertIn(visible(self.live),expected)
                    pub.publish(self.live,self.old,self.new,reverse=True)
                    self.assertEqual(self.live.read_bytes(),self.old.read_bytes())
                else:
                    self.assertIn("commit",seen)
                    self.assertEqual(self.live.read_bytes(),(self.old if reverse else self.new).read_bytes())
                    print("reverse",reverse,"cut points",point)
                    break
            else: self.fail("unbounded write sequence")

    def test_corrupt_chain_no_space_and_foreign_write(self):
        for fault in ("loop","no-space","cross-link"):
            image(self.old,65,size=15 if fault=="no-space" else 32)
            image(self.new,66,size=self.old.stat().st_size//4096)
            raw=bytearray(self.old.read_bytes())
            if fault=="loop":
                for j in (8,9): struct.pack_into("<I",raw,j*4096+16,4)
            if fault=="cross-link":struct.pack_into("<H",raw,11*4096+96+26,4)
            self.old.write_bytes(raw)
            with self.assertRaises(ValueError):pub.prepare(self.old,self.new)
            self.assertEqual(self.old.read_bytes(),raw)
        image(self.old,65)
        image(self.new,66)
        pub.prepare(self.old,self.new)
        shutil.copyfile(self.old,self.live)
        with self.live.open("r+b") as f:
            f.seek(4096*12)
            f.write(b"X")
        bad=self.live.read_bytes()
        with self.assertRaises(ValueError):pub.publish(self.live,self.old,self.new)
        self.assertEqual(bad,self.live.read_bytes())

    def test_guard_preserves_non_guard_sectors(self):
        old=boot_guard.encode(boot_guard.BootGuard(macos=2,sequence=4294967295)).ljust(8192,b'\0')+b'R'*8192
        self.live.write_bytes(old)
        new=pub.clear_guard(old)
        self.assertEqual(new[:4096],old[:4096])
        self.assertEqual(new[8192:],old[8192:])
        self.assertEqual(boot_guard.load(new).sequence,0)
        for i in range(64):
            state=boot_guard.load(old[:4096]+new[4096:4096+i]+old[4096+i:])
            self.assertIn(state,(boot_guard.load(old),boot_guard.load(new)))
        pub.write_guard(self.live,new)
        self.assertEqual(self.live.read_bytes(),new)
        with self.assertRaises(ValueError):pub.write_guard(self.live,new[:-1]+b'Z')
        self.assertEqual(self.live.read_bytes(),new)

    def test_commit_update_undo_uses_same_publisher(self):
        from installer import executor, layout, tablet_setup
        from installer.state import file_sha256
        from tests.test_installer_transactions import MemoryDevice
        from types import SimpleNamespace
        from unittest.mock import patch
        pub.prepare(self.old,self.new)
        t=MemoryDevice()
        before=layout.parse_gpt(*t.raw,t.info["total_sectors"])
        nv=self.live.parent/"nv"
        nv.write_bytes(boot_guard.encode(boot_guard.BootGuard(macos=1,sequence=3)).ljust(8192,b"\0"))
        saved=nv.with_suffix(".old")
        desired=nv.with_suffix(".new")
        saved.write_bytes(nv.read_bytes())
        desired.write_bytes(pub.clear_guard(nv.read_bytes()))
        locations={"unixnu-boot":self.live,"macos_nvram":nv}
        t.node=locations.__getitem__
        t.partition_size=lambda p:t.node(p).stat().st_size
        t.digest=lambda p,n:file_sha256(t.node(p))
        t.write_existing_partition=tablet_setup.LocalDisk.write_existing_partition.__get__(t)
        changes=[(label,part,old,file_sha256(old),new,file_sha256(new))
                 for label,part,old,new in (("write_boot_esp","unixnu-boot",self.old,self.new),
                                            ("reset_guard","macos_nvram",saved,desired))]
        def transaction():
            state=SimpleNamespace(serial=t.info["serial"],details={},completed_steps=[],save=lambda _:None)
            def step(label,run):
                run()
                state.completed_steps.append(label)
            return SimpleNamespace(t=t,state=state,opts={},before=before,slot="a",work=self.live.parent,
                                   step=step,finish=lambda:True)
        original=pub.write_guard
        def fail(path,data,**kwargs):
            original(path,data,**kwargs)
            if data==desired.read_bytes():raise OSError("after guard")
        with patch.object(pub,"write_guard",fail), self.assertRaisesRegex(OSError,"after guard"):
            executor._commit_update(transaction(),changes)
        self.assertEqual(self.live.read_bytes(),self.old.read_bytes())
        self.assertEqual(nv.read_bytes(),saved.read_bytes())
        self.assertTrue(executor._commit_update(transaction(),changes))
        self.assertEqual(self.live.read_bytes(),self.new.read_bytes())
        self.assertEqual(nv.read_bytes(),desired.read_bytes())
        self.assertEqual(t.events,[])

    def test_out_of_band_file_never_corrupted_by_rollback(self):
        from installer import executor, layout, tablet_setup
        from installer.state import file_sha256
        from tests.test_installer_transactions import MemoryDevice
        from types import SimpleNamespace
        pub.prepare(self.old,self.new)
        # Inject an out-of-band file OTHER.BIN at cluster 10 inside EFI after prepare(),
        # keeping the root commit sector unchanged.
        def inject_other_bin(path):
            raw=bytearray(path.read_bytes())
            s=4096
            pos=(8+3)*s+4*32
            raw[pos:pos+11]=b"OTHER   BIN"
            raw[pos+11]=32
            struct.pack_into("<HI",raw,pos+26,10,s)
            for fat_sec in (8,9):
                struct.pack_into("<I",raw,fat_sec*s+10*4,0x0fffffff)
            raw[(8+10)*s:(8+11)*s]=b"Z"*s
            path.write_bytes(raw)
            return bytes(raw)

        # 1) Direct forward rejection + reverse rejection must leave live byte-for-byte intact.
        shutil.copyfile(self.old,self.live)
        mutated=inject_other_bin(self.live)
        with self.assertRaises(pub.PreWriteValidationError):
            pub.publish(self.live,self.old,self.new,reverse=False)
        self.assertEqual(self.live.read_bytes(),mutated)
        with self.assertRaises(pub.PreWriteValidationError):
            pub.publish(self.live,self.old,self.new,reverse=True)
        self.assertEqual(self.live.read_bytes(),mutated)
        # Volume still cleanly parses OTHER.BIN without bad FAT chains.
        vol=pub.Volume(mutated)
        self.assertIn(10,vol.refs)

        # 2) Real executor._commit_update() racing AFTER outer digest check & undo registration,
        # right before publish() runs.
        shutil.copyfile(self.old,self.live)
        t=MemoryDevice()
        before=layout.parse_gpt(*t.raw,t.info["total_sectors"])
        locations={"unixnu-boot":self.live}
        t.node=locations.__getitem__
        t.partition_size=lambda p:t.node(p).stat().st_size
        t.digest=lambda p,n:file_sha256(t.node(p))
        real_write=tablet_setup.LocalDisk.write_existing_partition.__get__(t)
        injected={"snap":None,"reverse_called":False}
        def racing_write(name,old,new,*,reverse):
            if not reverse and injected["snap"] is None:
                injected["snap"]=inject_other_bin(self.live)
            elif reverse:
                injected["reverse_called"]=True
            return real_write(name,old,new,reverse=reverse)
        t.write_existing_partition=racing_write
        changes=[("write_boot_esp","unixnu-boot",self.old,file_sha256(self.old),self.new,file_sha256(self.new))]
        state=SimpleNamespace(serial=t.info["serial"],details={},completed_steps=[],save=lambda _:None)
        def step(label,run):
            run()
            state.completed_steps.append(label)
        tx=SimpleNamespace(t=t,state=state,opts={},before=before,slot="a",work=self.live.parent,
                           step=step,finish=lambda:True)
        with self.assertRaises(pub.PreWriteValidationError):
            executor._commit_update(tx,changes)
        self.assertFalse(injected["reverse_called"])
        self.assertEqual(self.live.read_bytes(),injected["snap"])
        self.assertIn(10,pub.Volume(self.live.read_bytes()).refs)

    def test_tight_esp_repeated_cuts_reclaim_orphan_clusters(self):
        # Tight ESP with just enough free space for one staging copy: 10 clusters
        # reserved/FAT + root(2) + efi(3) + kernel(4,5) + stock(6) + staging(7,8,9) = 18 sectors.
        image(self.old,65,size=18)
        shutil.copyfile(self.old,self.live)
        for i in range(8):
            prev=self.live.with_name(f"prev_{i}")
            cand=self.live.with_name(f"cand_{i}")
            shutil.copyfile(self.live,prev)
            image(cand,66+(i%20),size=18)
            pub.prepare(prev,cand)
            cut_phase="union" if i%2==0 else "clean"
            def fail(step,target=cut_phase):
                if step==target: raise Cut
            with self.assertRaises(Cut):
                pub.publish(self.live,prev,cand,checkpoint=fail)
        # Final clean retry succeeds with zero leaked orphan clusters and matching FATs.
        prev=self.live.with_name("prev_final")
        cand=self.live.with_name("cand_final")
        shutil.copyfile(self.live,prev)
        image(cand,90,size=18)
        pub.prepare(prev,cand)
        pub.publish(self.live,prev,cand)
        self.assertEqual(visible(self.live),b"Z"*8192)
        self.assertEqual(visible(self.live,1),b"Z"*8192)
        raw=self.live.read_bytes()
        self.assertEqual(raw[8*4096:9*4096],raw[9*4096:10*4096])

    def test_guard_rejects_active_slot_overwrite_and_concurrent_update(self):
        old=boot_guard.encode(boot_guard.BootGuard(macos=2,sequence=4294967295)).ljust(8192,b"\0")+b"R"*8192
        new=pub.clear_guard(old)
        # Short buffer must be rejected by clear_guard.
        with self.assertRaises(ValueError):
            pub.clear_guard(old[:4096])
        # Simulate firmware writing a newer sequence into the inactive slot (slot 1)
        # after our snapshot was taken; forward publish must refuse.
        newer=old[:4096]+boot_guard.encode(boot_guard.BootGuard(macos=3,sequence=0)).ljust(4096,b"\0")+old[8192:]
        self.live.write_bytes(newer)
        with self.assertRaises(pub.PreWriteValidationError):
            pub.write_guard(self.live,new,expected_old=old,reverse=False)
        self.assertEqual(self.live.read_bytes(),newer)
        # Even without expected_old, overwriting the active slot (slot 1 now active) is forbidden.
        with self.assertRaises(pub.PreWriteValidationError):
            pub.write_guard(self.live,new,reverse=False)
        self.assertEqual(self.live.read_bytes(),newer)
        # Reverse rollback must also refuse to overwrite a valid out-of-band firmware record.
        with self.assertRaises(pub.PreWriteValidationError):
            pub.write_guard(self.live,old,expected_new=new,reverse=True)
        self.assertEqual(self.live.read_bytes(),newer)
        # Reverse rollback DOES recover a torn/invalid partial write in the planned slot.
        torn=old[:4096]+new[4096:4096+16]+old[4096+16:]
        self.live.write_bytes(torn)
        pub.write_guard(self.live,old,expected_new=new,reverse=True)
        self.assertEqual(self.live.read_bytes(),old)

    def test_multicluster_dir_early_eod_zeroes_trailing_cluster(self):
        # Build a candidate whose EFI directory spans 2 clusters (3 -> 7) with early 0x00 EOD in
        # cluster 3 and stale garbage with an invalid cluster pointer in cluster 7.
        image(self.old,65,size=32)
        image(self.new,66,size=32)
        raw=bytearray(self.new.read_bytes())
        s=4096
        for fat_sec in (8,9):
            struct.pack_into("<I",raw,fat_sec*s+3*4,7)
            struct.pack_into("<I",raw,fat_sec*s+7*4,0x0fffffff)
        # Put a bogus entry pointing to unallocated cluster 99 in cluster 7 (after EOD in cluster 3).
        pos=(8+7)*s
        raw[pos:pos+11]=b"STALE   BIN"
        raw[pos+11]=32
        struct.pack_into("<HI",raw,pos+26,99,4096)
        self.new.write_bytes(raw)
        pub.prepare(self.old,self.new)
        shutil.copyfile(self.old,self.live)
        pub.publish(self.live,self.old,self.new)
        self.assertEqual(visible(self.live),b"B"*8192)
        staged=self.live.read_bytes()
        vol=pub.Volume(staged)
        efi_chain=vol.dirs[vol.efi[1]]
        self.assertEqual(len(efi_chain),2)
        tail_off=vol.offset(efi_chain[1])
        self.assertEqual(staged[tail_off:tail_off+s],bytes(s))

    def test_reopen_after_cut_without_ram_journal(self):
        pub.prepare(self.old,self.new)
        for phase in ("data","union","commit","clean"):
            shutil.copyfile(self.old,self.live)
            def fail(step):
                if step==phase: raise Cut
            with self.assertRaises(Cut):pub.publish(self.live,self.old,self.new,checkpoint=fail)
            candidate=self.live.with_name("restart")
            image(candidate,67)
            previous=self.live.with_name("snapshot")
            shutil.copyfile(self.live,previous)
            pub.prepare(previous,candidate)
            pub.publish(self.live,previous,candidate)
            self.assertEqual(visible(self.live),b"C"*8192)
            self.assertEqual(visible(self.live,1),b"C"*8192)

    def test_write_reordering_and_fsync_barrier_power_loss(self):
        from unittest.mock import patch
        pub.prepare(self.old, self.new)
        expected = (b"A" * 8192, b"B" * 8192)
        for reverse in (False, True):
            shutil.copyfile(self.new if reverse else self.old, self.live)
            durable = bytearray(self.live.read_bytes())
            volatile = {}
            real_pwrite = os.pwrite
            real_fsync = os.fsync
            checked_subsets = 0
            crash_path = self.live.with_name("reordered_crash.img")

            def check_reordered_subsets():
                nonlocal checked_subsets
                if not volatile:
                    return
                keys = sorted(volatile)
                subsets = [
                    [],
                    keys[:1],
                    keys[-1:],
                    keys[::2],
                    keys[1::2],
                    keys[:-1],
                    keys,
                ]
                for sub in subsets:
                    img = bytearray(durable)
                    for off in sub:
                        blk = volatile[off]
                        img[off:off + len(blk)] = blk
                    crash_path.write_bytes(img)
                    v0 = visible(crash_path, 0)
                    v1 = visible(crash_path, 1)
                    self.assertIn(v0, expected)
                    self.assertEqual(v0, v1)
                    checked_subsets += 1

            def tracking_pwrite(fd, data, offset):
                volatile[offset] = bytes(data)
                return real_pwrite(fd, data, offset)

            def tracking_fsync(fd):
                check_reordered_subsets()
                for off, blk in volatile.items():
                    durable[off:off + len(blk)] = blk
                volatile.clear()
                return real_fsync(fd)

            with patch.object(os, "pwrite", tracking_pwrite), patch.object(os, "fsync", tracking_fsync):
                pub.publish(self.live, self.old, self.new, reverse=reverse)
            self.assertGreater(checked_subsets, 10)
            self.assertEqual(self.live.read_bytes(), (self.old if reverse else self.new).read_bytes())

    def test_short_write_loop_and_io_fsync_failures(self):
        from unittest.mock import patch
        pub.prepare(self.old, self.new)
        # 1) Partial pwrite (1024 B per call) must loop cleanly via _pwrite_all.
        shutil.copyfile(self.old, self.live)
        real_pwrite = os.pwrite
        short_calls = 0

        def partial_pwrite(fd, data, offset):
            nonlocal short_calls
            short_calls += 1
            return real_pwrite(fd, bytes(data)[:1024], offset)

        with patch.object(os, "pwrite", partial_pwrite):
            pub.publish(self.live, self.old, self.new)
        self.assertGreaterEqual(short_calls, 20)
        self.assertEqual(self.live.read_bytes(), self.new.read_bytes())

        # 2) Zero-byte pwrite and fsync EIO must fail loudly and remain recoverable via reverse=True.
        shutil.copyfile(self.old, self.live)
        calls = 0

        def zero_on_third(fd, data, offset):
            nonlocal calls
            calls += 1
            if calls == 3:
                return 0
            return real_pwrite(fd, data, offset)

        with patch.object(os, "pwrite", zero_on_third), self.assertRaises(OSError):
            pub.publish(self.live, self.old, self.new)
        pub.publish(self.live, self.old, self.new, reverse=True)
        self.assertEqual(self.live.read_bytes(), self.old.read_bytes())

        shutil.copyfile(self.old, self.live)
        fsync_calls = 0
        real_fsync = os.fsync

        def fail_second_fsync(fd):
            nonlocal fsync_calls
            fsync_calls += 1
            if fsync_calls == 2:
                raise OSError("simulated fsync EIO")
            return real_fsync(fd)

        with patch.object(os, "fsync", fail_second_fsync), self.assertRaisesRegex(OSError, "fsync EIO"):
            pub.publish(self.live, self.old, self.new)
        pub.publish(self.live, self.old, self.new, reverse=True)
        self.assertEqual(self.live.read_bytes(), self.old.read_bytes())

    def test_high_cluster_above_65535_and_torn_commit_refusal(self):
        # Build a sparse 4 KiB FAT32 volume with >65536 clusters where all clusters
        # below 65540 are marked reserved/occupied, forcing staged EFI into 0x10004+ (high 16-bit word != 0).
        s = 4096
        fat_sectors = 65  # 65 * 1024 = 66560 FAT entries
        reserved = 8
        data_start_sec = reserved + fat_sectors * 2  # sector 138
        total_clusters = 65550  # clusters 2..65551
        total_sectors = data_start_sec + total_clusters

        def make_high_image(path, payload):
            with path.open("w+b") as f:
                f.truncate(total_sectors * s)
                boot = bytearray(s)
                boot[510:512] = b"\x55\xaa"
                boot[82:90] = b"FAT32   "
                struct.pack_into("<HBHB", boot, 11, s, 1, reserved, 2)
                struct.pack_into("<IIHHIHH", boot, 32, total_sectors, fat_sectors, 0, 0, 2, 1, 6)
                f.seek(0)
                f.write(boot)
                fsinfo = bytearray(s)
                struct.pack_into("<I", fsinfo, 0, 0x41615252)
                struct.pack_into("<I", fsinfo, 484, 0x61417272)
                for sec in (1, 7):
                    f.seek(sec * s)
                    f.write(fsinfo)
                fat = bytearray(fat_sectors * s)
                # Mark clusters 7..65539 as bad (0x0ffffff7) so prepare() MUST allocate at >= 65540 (0x10004).
                struct.pack_into("<7I", fat, 0, 0x0ffffff8, 0x0fffffff, 0x0fffffff, 0x0fffffff, 5, 0x0fffffff, 0x0fffffff)
                bad_fill = struct.pack("<I", 0x0ffffff7) * (65540 - 7)
                fat[7 * 4:65540 * 4] = bad_fill
                for copy in (0, 1):
                    f.seek((reserved + copy * fat_sectors) * s)
                    f.write(fat)

                def write_entry(clus, slot, name, attr, target_clus, length=0):
                    pos = (data_start_sec + clus - 2) * s + slot * 32
                    ent = bytearray(32)
                    ent[0:11] = name.ljust(11, b" ")
                    ent[11] = attr
                    struct.pack_into("<H", ent, 20, target_clus >> 16)
                    struct.pack_into("<HI", ent, 26, target_clus & 0xffff, length)
                    f.seek(pos)
                    f.write(ent)

                write_entry(2, 0, b"EFI", 16, 3)
                write_entry(3, 0, b".", 16, 3)
                write_entry(3, 1, b"..", 16, 0)
                write_entry(3, 2, b"KERNEL  BIN", 32, 4, 2 * s)
                write_entry(3, 3, b"STOCK   IMG", 32, 6, 6)
                f.seek((data_start_sec + 4 - 2) * s)
                f.write(bytes([payload]) * 2 * s)
                f.seek((data_start_sec + 6 - 2) * s)
                f.write(b"backup")

        hi_old = self.live.with_name("hi_old.img")
        hi_new = self.live.with_name("hi_new.img")
        hi_live = self.live.with_name("hi_live.img")
        make_high_image(hi_old, 65)
        make_high_image(hi_new, 66)
        pub.prepare(hi_old, hi_new)
        with pub.mapped(hi_new) as raw_new:
            vol_new = pub.Volume(raw_new)
            self.assertGreaterEqual(vol_new.efi[1], 65540)
            self.assertGreater(vol_new.efi[1] >> 16, 0)
        shutil.copyfile(hi_old, hi_live)
        pub.publish(hi_live, hi_old, hi_new)
        with pub.mapped(hi_live) as raw_live:
            vol_live = pub.Volume(raw_live)
            self.assertEqual(vol_live.efi[1], vol_new.efi[1])
        pub.publish(hi_live, hi_old, hi_new, reverse=True)
        with pub.mapped(hi_live) as raw_back:
            self.assertEqual(pub.Volume(raw_back).efi[1], 3)

        # Simulate a torn commit sector: high 16-bit word (+20) updated to 1 while low word (+26) stays 3 -> 0x10003.
        with hi_live.open("r+b") as f:
            commit_off = data_start_sec * s
            f.seek(commit_off + 20)
            f.write(struct.pack("<H", 1))
        with hi_live.open("rb") as f:
            f.seek(data_start_sec * s)
            torn_commit = f.read(s)
        with self.assertRaises(pub.PreWriteValidationError):
            pub.publish(hi_live, hi_old, hi_new, reverse=True)
        # Confirm reverse rollback did not modify the torn commit sector.
        with hi_live.open("rb") as f:
            f.seek(data_start_sec * s)
            after_commit = f.read(s)
        self.assertEqual(after_commit, torn_commit)

    def test_reinstall_preflight_blocks_insufficient_esp_before_root_write(self):
        import hashlib
        from unittest.mock import patch
        from installer import tablet_setup

        # Tight ESP with 15 sectors: 8 reserved + 2 FAT + root(2) + efi(3) + kernel(4,5) + stock(6)
        # leaves 0 free clusters, while 32-sector ESP has 17 free clusters.
        tight_esp = self.live.with_name("tight_boot.fat")
        image(tight_esp, 65, size=15)

        # 1) Direct estimator accounts for SHA-256 content reuse + cluster alignment + dir clusters.
        existing_kernel_sha = hashlib.sha256(b"A" * 8192).hexdigest()
        existing_backup_sha = hashlib.sha256(b"backup").hexdigest()
        reused_bytes = pub.estimate_required_free_bytes(
            tight_esp,
            [(8192, existing_kernel_sha), (6, existing_backup_sha)],
            dir_clusters=2,
        )
        self.assertEqual(reused_bytes, 2 * 4096)
        changed_bytes = pub.estimate_required_free_bytes(
            tight_esp,
            [(8192, hashlib.sha256(b"B" * 8192).hexdigest()), (6, existing_backup_sha)],
            dir_clusters=2,
        )
        self.assertEqual(changed_bytes, 4 * 4096)
        with self.assertRaises(pub.PreWriteValidationError):
            pub.preflight_volume(tight_esp, required_free_bytes=changed_bytes)

        # 2) Upper-layer Setup.prepare_storage() must reject tight reinstall ESP BEFORE
        # _unlock(), scratch_start, or root_write_start are ever reached.
        work = self.live.parent / "reinstall_work"
        cache = work / "cache"
        backup = work / "backup"
        work.mkdir()
        cache.mkdir()
        backup.mkdir()
        shutil.copyfile(tight_esp, work / "boot.fat")
        new_kernel = work / "kernel.macho"
        new_kernel.write_bytes(b"B" * 8192)
        backup_file = backup / "boot_a.img"
        backup_file.write_bytes(b"new-backup-payload")

        rt = tablet_setup.TabletRuntime()
        rt.action = "reinstall"
        rt.disk = tablet_setup.LocalDisk()
        rt.work = work
        rt.cache = cache
        rt.backup = backup
        rt.prepared = {"kernel.macho": (new_kernel, hashlib.sha256(new_kernel.read_bytes()).hexdigest())}
        stages = []
        unlocked = {"called": False}
        rt.preflight_release_and_environment = lambda **kw: None
        rt._require_recovery = lambda: None
        rt._record_stage = lambda s: stages.append(s)

        def fail_if_unlocked():
            unlocked["called"] = True
            raise AssertionError("_unlock() must not run when ESP free space preflight fails")

        rt._unlock = fail_if_unlocked
        with self.assertRaises(pub.PreWriteValidationError):
            rt.prepare_storage()
        self.assertFalse(unlocked["called"])
        self.assertNotIn("scratch_start", stages)
        self.assertNotIn("root_write_start", stages)
        self.assertIsNone(rt.preflight_esp_digest)

        # 3) With sufficient free clusters (including boot-LUN backup headroom), preflight passes
        # and records preflight_esp_digest; verify_staged_pair validates the staged pair.
        roomy_esp = self.live.with_name("roomy_boot.fat")
        image(roomy_esp, 65, size=96)
        cand_esp = self.live.with_name("roomy_cand.fat")
        image(cand_esp, 66, size=96)
        pub.prepare(roomy_esp, cand_esp)
        self.assertEqual(pub.verify_staged_pair(roomy_esp, cand_esp), 4096)
        shutil.copyfile(roomy_esp, work / "boot.fat")
        stop_at_unlock = RuntimeError("reached unlock safely")
        rt._unlock = lambda: (_ for _ in ()).throw(stop_at_unlock)
        with self.assertRaises(RuntimeError) as ctx:
            rt.prepare_storage()
        self.assertIs(ctx.exception, stop_at_unlock)
        self.assertEqual(rt.preflight_esp_digest, hashlib.sha256(roomy_esp.read_bytes()).hexdigest())

        # _apply() must reject if previous_esp diverges from preflight_esp_digest before commit.
        rt.assembled = True
        rt.windows = tablet_setup.ExitStack()
        rt.disk.require_recovery = lambda: None
        rt.previous_esp = roomy_esp
        rt.previous_esp_digest = hashlib.sha256(roomy_esp.read_bytes()).hexdigest()
        rt.preflight_esp_digest = "0" * 64
        with patch.object(tablet_setup.boot_slot, "check_hold", lambda: None), \
             self.assertRaises(pub.PreWriteValidationError):
            rt._apply()
