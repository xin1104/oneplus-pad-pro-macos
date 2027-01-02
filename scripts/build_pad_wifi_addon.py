#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage WCN7850 firmware with the board's signed Metal runtime."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PREFIX = "firmware/ath12k/WCN7850/hw2.0"
PUBLIC = {
    "amss.bin": "43aadfd3df887f27de74020273aee484bac6a31dd53068f91baf2a9b094d6a68",
    "m3.bin": "0e72f44df7defc269fe92dcea25d4d409046c04b77d41c510c52879b3dfc1055",
    "Notice.txt": "515bf4c9d620a87458e4447fe01a0e9bc384d1c3e0037cc4c3d2037b1ff25525",
}
STOCK = {
    "board.bin": ("bdwlan.elf", "234d4007e2f8d77fc102c4ddbfb779bd1e980704848e6af033a174bff3f0f9bc"),
    "regdb.bin": ("regdb.bin", "b16bf3cd845604f74054c929ad75bd6e204f08396991097716f1145498315362"),
}

def build_station_binary(out):
    if str(ROOT) not in sys.path:
        sys.path.insert(0, str(ROOT))
    if str(ROOT / "scripts") not in sys.path:
        sys.path.insert(0, str(ROOT / "scripts"))
    from build_pad_native_metal_r3 import linux_multiarch
    multiarch = linux_multiarch()
    module = ROOT / "sources/UniXNU-sheng/drivers/Ath12kWifi"
    work = ROOT / ".cache/pad-metal-linux"
    llvm = work / "llvm-apt/sysroot/usr"
    sdk = os.environ.get("PAD_METAL_SDK") or str(work / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk")
    env = dict(os.environ, PATH=f"{work}/bin:{os.environ['PATH']}", PAD_METAL_BIN=str(work / "bin"),
               PAD_METAL_LLVM=str(llvm / "lib/llvm-24/bin"),
               PAD_METAL_SDK=sdk, UNIXNU_SDKROOT=sdk,
               LD_LIBRARY_PATH=f"{llvm}/lib/{multiarch}:{llvm}/lib/llvm-24/lib")
    binary = out / "unixnu-wpa_supplicant"
    # Upstream stages symlinks and rewrites its out/ directory. Give this
    # build a private tree, sharing only the locked source inputs.
    with tempfile.TemporaryDirectory(prefix="opd2404-wpa-", dir=out) as folder:
        adapter = Path(folder).resolve()
        for name in ("tools", "userspace"):
            shutil.copytree(module / name, adapter / name, ignore=shutil.ignore_patterns("__pycache__"))
        for name in ("deps", "include", "src", "shim"):
            (adapter / name).symlink_to(module / name, target_is_directory=True)
        for stem in ("nw_supplicant_frontend", "driver_sheng"):
            subprocess.run(["patch", "--batch", "--forward", "--fuzz=0",
                            adapter / "userspace" / (stem + ".c"),
                            ROOT / "patches/wifi" / (stem + ".patch")], check=True)
        subprocess.run([sys.executable, adapter / "tools/build-supplicant.py", "--target", "macos"],
                       env=env, check=True)
        shutil.copy2(adapter / "out/wpa-macos/bin/wpa_supplicant", binary)
    identifier = "org.unixnu.wifi.supplicant"
    entitlements = out / "supplicant-entitlements.plist"
    entitlements.write_bytes(plistlib.dumps({}))
    # 统一使用 ldid-metal（4 KiB 代码签名分页），与其余全部 macOS 用户态二进制及上游保持一致
    subprocess.run([work / "bin/ldid-metal", f"-S{entitlements}", "-Hsha256",
                    f"-I{identifier}", binary], env=env, check=True)
    if str(ROOT) not in sys.path:
        sys.path.insert(0, str(ROOT))
    from toolchain.macho_signature import DEFAULT_SIGN_PAGE_BYTES, inspect, resign_macho_adhoc
    from scripts.build_pad_boot_switch import verify_macho_cdhash
    resign_macho_adhoc(binary, identifier, entitlements_plist=entitlements,
                       code_page_bytes=DEFAULT_SIGN_PAGE_BYTES)
    verified = verify_macho_cdhash(binary.read_bytes(), identifier, require_execseg=True)
    if verified["code_directory_page_bytes"] != DEFAULT_SIGN_PAGE_BYTES:
        raise ValueError(f"unixnu-wpa_supplicant 签名页大小异常: {verified['code_directory_page_bytes']}")
    signature = inspect(binary, identifier, subtypes=(0x80000002, 0x81000002),
                        code_page_bytes=DEFAULT_SIGN_PAGE_BYTES)
    if verified["cdhash"] != signature["cdhash"]:
        raise ValueError("Station service CodeDirectory hashes disagree")
    return binary, signature


def station_service(out, owner_trust):
    binary, signature = build_station_binary(out)
    identifier = signature["identifier"]
    prior = ROOT / owner_trust["path"]
    if hashlib.sha256(prior.read_bytes()).hexdigest() != owner_trust["sha256"]:
        raise ValueError("The signed GPU runtime trust bundle differs from the recorded input")
    trust = out / "owner-trust.bundle"
    subprocess.run([sys.executable, ROOT / "sources/UniXNU/scripts/trust-append-module.py", prior, trust,
                    signature["cdhash"]], check=True)
    # The macOS addon installs Library entries on Data before launchd starts.
    job = dict(Label=identifier, ProgramArguments=["/private/var/ngpu/bin/unixnu-wpa_supplicant", "-Dsheng",
               "-ien0", "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf", "-q", "-s"],
               RunAtLoad=True, KeepAlive=True, ThrottleInterval=1, UserName="root", Umask=0o77,
               ProcessType="Interactive")
    entries = [("bin/unixnu-wpa_supplicant", 0o755, binary.read_bytes()),
               ("etc/wifi/wpa_supplicant.conf", 0o644, b"ap_scan=1\nsae_pwe=2\npmf=1\n"),
               (f"Library/LaunchDaemons/{identifier}.plist", 0o644, plistlib.dumps(job))]
    return entries, signature, {"path": str(trust.relative_to(ROOT)), "sha256": hashlib.sha256(trust.read_bytes()).hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path, required=True, help="Directory with the bound tablet's ODM files")
    parser.add_argument("--linux-firmware", type=Path, default=Path("/lib/firmware/ath12k/WCN7850/hw2.0"))
    parser.add_argument("--metal", type=Path, default=ROOT / "out/gpu-a750-inputs/linux-metal-guarded/build.json")
    parser.add_argument("--stock-amss", action="store_true", help="Use the bound tablet's selected kiwi/amss20.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "out/wifi-wcn7850/runtime")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    runtime = json.loads(args.metal.read_text())
    base = ROOT / runtime["addon"]["path"]
    if hashlib.sha256(base.read_bytes()).hexdigest() != runtime["addon"]["sha256"]:
        raise ValueError("The source addon differs from its build record")
    codec = runpy.run_path(str(ROOT / "sources/UniXNU/scripts/addon-add-dir.py"))
    existing = codec["read"](base)
    names = {name for name, _, _ in existing}
    entries = existing.copy()
    assets = {}
    stock = dict(STOCK)
    if args.stock_amss:
        stock["amss.bin"] = ("amss20.bin", "4d8b34c21ceef08924989b07227a73e345befcae871f876e492a5676481ecdbf")
    for name, checksum in {**PUBLIC, **{k: v[1] for k, v in stock.items()}}.items():
        body = ((args.stock / stock[name][0]).read_bytes() if name in stock else
                subprocess.check_output(["zstd", "-dc", args.linux_firmware / (name + ".zst")]))
        target = PREFIX + "/" + name
        if hashlib.sha256(body).hexdigest() != checksum or target in names:
            raise ValueError(f"Unexpected WCN7850 firmware input or duplicate addon path: {name}")
        entries.append((target, 0o644, body))
        assets[name] = {"sha256": checksum, "bytes": len(body)}
    service, signature, trust = station_service(out, runtime["owner_trust"])
    # Replace any previous disposable association on persistent Data.
    entries.append((PREFIX + "/join.txt", 0o600, b"\n\n"))
    if any(name in names for name, _, _ in service):
        raise ValueError("Duplicate station service entry in the source addon")
    entries.extend(service)
    addon = out / "addon.bin"
    codec["write"](addon, entries)
    if codec["read"](addon) != entries:
        raise ValueError("Wireless addon readback differs")
    runtime.update(firmware=assets, supplicant=signature, owner_trust=trust, addon={"path": str(addon.relative_to(ROOT)),
                                         "sha256": hashlib.sha256(addon.read_bytes()).hexdigest()})
    (out / "build.json").write_text(json.dumps(runtime, indent=2) + "\n")


if __name__ == "__main__":
    main()
