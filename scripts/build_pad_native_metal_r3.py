#!/usr/bin/env python3
"""Build Route 3 native Metal -> Adreno 750 (0x43051401) driver for OPD2404 macOS 27.3 (arm64e).

Architecture (zero metal2vulkan, zero Vulkan/Turnip runtime, zero libLLVM, zero RustPacBoundary):
  - objc/NativeAdrenoMetalV2 : arm64e Objective-C++ IOGPUMetalDevice plugin
  - cpp/air-to-nir           : Direct Apple AIR -> Mesa NIR -> Adreno 750 IR3 compiler + Format-v3 cache
  - rust/native-metal-v2-ffi : Checked C ABI bridge + metal-plan + backend-xnu-adreno
                               (PAC-authenticated via toolchain/pad_rust_arm64e.cpp)
  - cpp/pm4-a740             : Adreno 750 (a7xx_gen3) PM4 command-stream emitter (GMEM + UBWC4 + Sysmem)
  - Mesa                     : Compiler-only static archives (libfreedreno_ir3.a + libnir.a + util; NO Vulkan ICD)
"""
import argparse
import concurrent.futures
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import sysconfig
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_pad_boot_switch import resign_macho_adhoc, write_bundle_code_resources
from build_pad_guarded_metal import sha, signed_plugin, write_json
from build_pad_turnip_tiles import BUNDLE, ROOT, WORK, tool_environment
from pad_recorded_bridge import machine_authentication
from upstream_pins import DEFAULT_LOCKFILE, verify_locked_checkout

DRV = Path(os.environ.get("UNIXNU_NATIVE_METAL", str(ROOT.parent / "NativeMetal"))).resolve()
NATIVE_PATCH_DIR = ROOT / "patches/native-metal"
MESA_QUIRKS = ROOT / "patches/mesa/opd2404-a7xx-ir3-quirks.patch"
MESA_SRC = WORK / "upstream-20261126-stage/.cache/mesa-work"
MESA_MAC = WORK / "r3-mesa-macos27"
STAGE = WORK / "native-metal-r3-build"
OUT = ROOT / "out/gpu-a750-inputs/linux-native-metal-r3"

INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleExecutable</key>
\t<string>NativeAdrenoMetal</string>
\t<key>CFBundleIdentifier</key>
\t<string>org.blu-sharky.NativeAdrenoMetal</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
\t<key>CFBundleShortVersionString</key>
\t<string>3</string>
\t<key>CFBundleVersion</key>
\t<string>3</string>
\t<key>LSMinimumSystemVersion</key>
\t<string>27.0</string>
\t<key>NSPrincipalClass</key>
\t<string>NativeAdrenoMetalDevice</string>
</dict>
</plist>
"""

MESA_COMPILER_LIBS = [
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/freedreno/fdl/libfreedreno_layout.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
]


def list_native_metal_patches() -> list[Path]:
    patches = sorted(NATIVE_PATCH_DIR.glob("*.patch"))
    if not patches:
        raise FileNotFoundError(f"No NativeMetal patches in {NATIVE_PATCH_DIR}")
    return patches


def apply_patch_once(tree: Path, patch: Path, *, check_only: bool = False) -> bool:
    """Accept an exact forward or reverse match. Reject partial applications."""
    # git apply otherwise silently skips paths when tree is below a parent repo.
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(tree.resolve().parent))
    cmd = ["git", "apply"]
    patch = patch.resolve()
    check = subprocess.run([*cmd, "--check", patch], cwd=tree, env=env, capture_output=True)
    if check.returncode:
        reverse = subprocess.run([*cmd, "--reverse", "--check", patch], cwd=tree, env=env, capture_output=True)
        if reverse.returncode:
            raise RuntimeError(f"Cannot apply {patch.name} in {tree}\n{check.stderr.decode(errors='replace')}")
        print(f"Already applied: {patch.name}", flush=True)
        return False
    if not check_only:
        subprocess.run([*cmd, patch], cwd=tree, env=env, check=True)
    print(f"{'Checked' if check_only else 'Applied'}: {patch.name}", flush=True)
    return True


@contextmanager
def staged_native_metal(source: Path):
    """Compile all three languages from one disposable, patched snapshot."""
    with tempfile.TemporaryDirectory(prefix="opd2404-native-metal-") as tmp:
        tree = Path(tmp) / "NativeMetal"
        if tree.resolve().is_relative_to(source.resolve()):
            raise ValueError("Choose a temporary directory outside the NativeMetal source")
        shutil.copytree(source, tree, ignore=shutil.ignore_patterns(".git", "target", "__pycache__"))
        for patch in list_native_metal_patches():
            apply_patch_once(tree, patch)
        yield tree


def prepare_mesa(env: dict) -> None:
    """Keep IR3 and the generated device properties in the same Mesa build."""
    if not (MESA_MAC / "build.ninja").is_file():
        raise FileNotFoundError(f"Missing configured Mesa build: {MESA_MAC}")
    apply_patch_once(MESA_SRC, MESA_QUIRKS)
    # Ninja also handles an interrupted rebuild or an already patched checkout
    # whose archives predate the quirk flags. Only build the compiler dependencies.
    subprocess.run(["ninja", "-C", MESA_MAC, *MESA_COMPILER_LIBS], env=env, check=True)


def source_revision(source: Path) -> str:
    if not (source / ".git").exists():
        return "unknown"
    return subprocess.check_output(["git", "-C", source, "rev-parse", "HEAD"], text=True).strip()


def compile_parallel(jobs: list[tuple[list[str], Path]], env: dict) -> None:
    def _run(job: tuple[list[str], Path]) -> None:
        cmd, out_obj = job
        out_obj.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(cmd, env=env, check=True)

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as pool:
        futs = [pool.submit(_run, j) for j in jobs]
        for f in futs:
            f.result()


def linux_multiarch() -> str:
    # The build host runs LLVM tools. The GPU target is always Darwin arm64e.
    triplet = sysconfig.get_config_var("MULTIARCH")
    if triplet in ("aarch64-linux-gnu", "x86_64-linux-gnu"):
        return triplet
    if sys.platform == "linux":
        raise RuntimeError(f"Unsupported Linux build host: {triplet!r}")
    return "x86_64-linux-gnu"  # Existing non-Linux inspection and test fixtures.


def r3_environment(sdk: Path | None = None) -> dict:
    multiarch = linux_multiarch()
    env = tool_environment(multiarch=multiarch)
    env["PAD_METAL_LIBDIR"] = str(Path(env["PAD_METAL_LLVM"]).parents[1] / multiarch)
    chosen = sdk if sdk is not None else (Path(os.environ["PAD_METAL_SDK"]) if os.environ.get("PAD_METAL_SDK") else None)
    if chosen is not None:
        chosen = chosen.resolve(strict=True)
        for rel in ("SDKSettings.json", "System/Library/PrivateFrameworks/IOGPU.framework/IOGPU.tbd"):
            if not (chosen / rel).is_file():
                raise FileNotFoundError(chosen / rel)
        env["PAD_METAL_SDK"] = str(chosen)
    return env


def ensure_pac_tool(env: dict) -> Path:
    llvm = Path(env["PAD_METAL_LLVM"])
    headers = llvm.parent / "include"
    libs = Path(env["PAD_METAL_LIBDIR"])
    work = STAGE / "arm64e-ir"
    work.mkdir(parents=True, exist_ok=True)
    source = ROOT / "toolchain/pad_rust_arm64e.cpp"
    compiler = work / "pad-rust-arm64e"
    if not compiler.exists() or compiler.stat().st_mtime < source.stat().st_mtime:
        subprocess.run(
            ["g++", "-std=c++17", "-O2", "-I", str(headers), str(source),
             "-L", str(libs), f"-Wl,-rpath-link,{libs}", "-l:libLLVM-24.so", "-o", str(compiler)],
            env=env, check=True,
        )
    return compiler


def build_rust_authenticated(env: dict, cross_lto: bool = True, *, cargo_locked: bool = True, driver: Path | None = None) -> tuple[Path, dict]:
    """锁定 Rust 依赖图，并记录实际参与构建的 Cargo.lock。"""
    source_root = Path(driver) if driver is not None else DRV
    llvm = Path(env["PAD_METAL_LLVM"])
    rust_env = dict(
        env,
        PATH=f"{WORK}/bin:/root/.cargo/bin:{env['PATH']}",
        RUSTUP_HOME=str(WORK / "rustup"),
        CARGO_HOME=str(WORK / "cargo"),
        CARGO_NET_OFFLINE="true",
        SDKROOT=env["PAD_METAL_SDK"],
        CC_arm64e_apple_darwin=str(WORK / "bin/clang"),
        CXX_arm64e_apple_darwin=str(WORK / "bin/clang++"),
        AR_arm64e_apple_darwin=str(WORK / "bin/llvm-ar"),
        MACOSX_DEPLOYMENT_TARGET="27.0",
        RUSTC_BOOTSTRAP="1",
    )
    cargo = shutil.which("cargo", path=rust_env["PATH"]) or "/root/.cargo/bin/cargo"
    target_dir = STAGE / "rust-target"
    manifest = source_root / "rust/native-metal-v2-ffi/Cargo.toml"
    candidates = (manifest.parent / "Cargo.lock", source_root / "Cargo.lock", source_root / "rust/Cargo.lock")
    lock = next((path for path in candidates if path.is_file()), None)
    if cargo_locked and lock is None:
        raise ValueError("NativeMetal 缺少 Cargo.lock，无法执行 --locked 构建")
    lock_sha = sha(lock) if lock else None

    print("[1/5] Building Rust native-metal-v2-ffi (arm64e-apple-darwin, llvm-bc)...", flush=True)
    subprocess.run(
        [
            cargo, "+1.98.0", "-Z", "build-std=std,panic_unwind", "rustc", "--release",
            *(["--locked"] if cargo_locked else []),
            "--manifest-path", str(manifest),
            "--target", "arm64e-apple-darwin",
            "--target-dir", str(target_dir),
            "--lib", "--", "--emit=llvm-bc", "-Csave-temps",
        ],
        check=True,
        env=rust_env,
    )

    if cargo_locked and sha(lock) != lock_sha:
        raise ValueError("构建期间 Cargo.lock 发生变化")
    if not cargo_locked:
        lock_sha = next((sha(path) for path in candidates if path.is_file()), None)
    raw_archive = target_dir / "arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
    if not raw_archive.is_file():
        raise FileNotFoundError(f"Missing Rust staticlib: {raw_archive}")

    mode_str = "cross-lang LTO bitcode" if cross_lto else "native objects"
    print(f"[2/5] Running pad-rust-arm64e LLVM IR PAC authentication ({mode_str})...", flush=True)
    pac_tool = ensure_pac_tool(env)
    work = STAGE / "arm64e-ir"
    work.mkdir(parents=True, exist_ok=True)
    deps_dir = target_dir / "arm64e-apple-darwin/release/deps"
    members = subprocess.check_output([llvm / "llvm-ar", "t", str(raw_archive)], env=env, text=True).splitlines()
    if not members:
        raise ValueError("Empty Rust static archive")

    compiled = []
    rows = []
    for idx, member in enumerate(members):
        if Path(member).name != member:
            raise ValueError(f"Unsafe archive member name: {member}")
        stem = Path(member).stem
        bc_path = deps_dir / f"{stem}.bc"
        if bc_path.is_file():
            input_ir = bc_path
        else:
            raw_obj = work / f"member-{idx}.raw.o"
            with raw_obj.open("wb") as f:
                subprocess.run([llvm / "llvm-ar", "p", str(raw_archive), member], env=env, check=True, stdout=f)
            input_ir = work / f"member-{idx}.input.bc"
            dump = subprocess.run(
                [llvm / "llvm-objcopy", "--dump-section", f"__LLVM,__bitcode={input_ir}",
                 str(raw_obj), str(work / f"member-{idx}.stripped.o")],
                env=env, capture_output=True, text=True,
            )
            if dump.returncode != 0 or not input_ir.is_file() or input_ir.stat().st_size == 0:
                # 仅放行 Rust 1.98 生成的微型纯叶子分配器跳板（<= 4 KiB 且零任何间接调用指令）。
                raw_size = raw_obj.stat().st_size
                insns = machine_authentication(llvm, raw_obj, env)
                if (
                    raw_size > 4096
                    or insns.get("blr", 0) != 0
                    or insns.get("blraa", 0) != 0
                    or insns.get("blraaz", 0) != 0
                ):
                    raise ValueError(
                        f"Missing __LLVM,__bitcode in non-leaf Rust member {member} "
                        f"({raw_size} B, insns={insns})"
                    )
                rows.append(dict(member=member, passthrough_leaf_shim=True, machine_code=insns))
                compiled.append(raw_obj)
                continue

        signed_bc = work / f"member-{idx}.auth.bc"
        out_obj = work / (f"member-{idx}.lto.o" if cross_lto else f"member-{idx}.o")
        inputs = dict(
            member=member,
            ir=sha(input_ir),
            compiler=sha(pac_tool),
            llc="cross-lto" if cross_lto else sha(llvm / "llc"),
            opt="O3",
        )
        receipt = work / f"member-{idx}-{'lto' if cross_lto else 'compile'}.json"
        cached = json.loads(receipt.read_bytes()) if receipt.is_file() else {}
        if cached.get("inputs") != inputs or not out_obj.is_file() or sha(out_obj) != cached.get("object_sha256"):
            counts = subprocess.check_output([str(pac_tool), str(input_ir), str(signed_bc)], env=env, text=True)
            m = re.fullmatch(r"Signed function addresses (\d+), authenticated indirect calls (\d+)\n", counts)
            if not m:
                raise ValueError(f"Unexpected pad-rust-arm64e output for {member}: {counts!r}")
            if cross_lto:
                shutil.copyfile(signed_bc, out_obj)
            else:
                subprocess.run(
                    [llvm / "llc", "-O=3", "-filetype=obj", "-relocation-model=pic", str(signed_bc), "-o", str(out_obj)],
                    env=env, check=True,
                )
            cached = dict(
                member=member,
                inputs=inputs,
                signed_addresses=int(m[1]),
                authenticated_calls=int(m[2]),
                signed_ir_sha256=sha(signed_bc),
                object_sha256=sha(out_obj),
            )
            write_json(receipt, cached)
        if not cross_lto:
            insns = machine_authentication(llvm, out_obj, env)
            cached["machine_code"] = insns
        rows.append(cached)
        compiled.append(out_obj)

    if not cross_lto and not any(
        r["machine_code"].get("blraaz", 0) > 0 and r["machine_code"].get("retab", 0) > 0 for r in rows
    ):
        raise ValueError("Expected authenticated blraaz/retab instructions in Rust arm64e archive")

    archive_name = "libnative_metal_v2_ffi_authenticated_lto.a" if cross_lto else "libnative_metal_v2_ffi_authenticated.a"
    final_archive = work / archive_name
    staged = work / f"{archive_name}.new"
    staged.unlink(missing_ok=True)
    subprocess.run([llvm / "llvm-ar", "rcsD", str(staged), *[str(c) for c in compiled]], check=True, env=env)
    staged.replace(final_archive)
    return final_archive, dict(
        mode="cross-lang-lto" if cross_lto else "native-obj",
        cargo_lock_sha256=lock_sha,
        raw_archive_sha256=sha(raw_archive),
        authenticated_archive_sha256=sha(final_archive),
        modules=rows,
    )


def build_cpp_libs(env: dict, driver: Path, cross_lto: bool = True) -> tuple[Path, Path]:
    cxx = str(Path(env["PAD_METAL_BIN"]) / "clang++")
    ar = str(Path(env["PAD_METAL_LLVM"]) / "llvm-ar")
    sdk = env["PAD_METAL_SDK"]

    base_flags = [
        cxx,
        "-target", "arm64e-apple-macos27.0",
        "-mtune=cortex-x4",
        "-isysroot", sdk,
        "-std=c++20", "-O3", "-g", "-DNDEBUG=1",
        "-fno-exceptions", "-fno-rtti",
        "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-Wno-missing-field-initializers",
    ]

    print("[3/5] Compiling pm4-a740 and air-to-nir (arm64e-apple-macos27.0)...", flush=True)
    pm4_dir = driver / "cpp/pm4-a740"
    pm4_objs = []
    jobs = []
    pm4_lto_flags = ["-flto"] if cross_lto else []
    for name in (
        "descriptors_a740.cpp",
        "emitter.cpp",
        "gmem_a740.cpp",
        "ib_writer.cpp",
        "sysmem_3d.cpp",
        "ubwc_a740.cpp",
    ):
        obj = STAGE / ("obj/pm4-lto" if cross_lto else "obj/pm4") / f"{Path(name).stem}.o"
        pm4_objs.append(obj)
        cmd = base_flags + pm4_lto_flags + [
            "-O3",
            "-I", str(driver / "schema/include"),
            "-I", str(pm4_dir / "include"),
            "-isystem", str(pm4_dir / "third_party/mesa-registers/generated"),
            "-c", str(pm4_dir / "src" / name),
            "-o", str(obj),
        ]
        jobs.append((cmd, obj))

    air_dir = driver / "cpp/air-to-nir"
    air_objs = []
    air_mesa_flags = [
        "-fno-exceptions",
        "-DNM_AIR_HAS_MESA=1",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1",
        "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1",
        "-DHAVE_TIMESPEC_GET=1",
        "-DHAVE_STRUCT_TIMESPEC=1",
        "-Wno-deprecated-declarations",
        "-Wno-c99-designator",
        "-Wno-nested-anon-types",
        "-Wno-gnu-anonymous-struct",
        "-I", str(air_dir / "include"),
        "-I", str(air_dir / "src"),
        "-isystem", str(MESA_SRC / "include"),
        "-isystem", str(MESA_SRC / "src"),
        "-isystem", str(MESA_SRC / "src/compiler"),
        "-isystem", str(MESA_SRC / "src/compiler/nir"),
        "-isystem", str(MESA_SRC / "src/freedreno"),
        "-isystem", str(MESA_SRC / "src/freedreno/common"),
        "-isystem", str(MESA_SRC / "src/freedreno/ir3"),
        "-isystem", str(MESA_MAC / "src"),
        "-isystem", str(MESA_MAC / "src/compiler"),
        "-isystem", str(MESA_MAC / "src/compiler/nir"),
        "-isystem", str(MESA_MAC / "src/freedreno/ir3"),
        "-isystem", str(MESA_MAC / "src/freedreno/isa"),
    ]
    for name in (
        "mtlb_parser.cpp",
        "bitcode_reader.cpp",
        "air_metadata.cpp",
        "air_to_nir.cpp",
        "ir3_pipeline.cpp",
        "air_to_nir_cabi.cpp",
        "air_cache.cpp",
    ):
        obj = STAGE / "obj/air" / f"{Path(name).stem}.o"
        air_objs.append(obj)
        cmd = base_flags + air_mesa_flags + [
            "-c", str(air_dir / "src" / name),
            "-o", str(obj),
        ]
        jobs.append((cmd, obj))

    compile_parallel(jobs, env)

    pm4_lib = STAGE / "libpm4_a740.a"
    air_lib = STAGE / "libair_to_nir.a"
    pm4_lib.unlink(missing_ok=True)
    air_lib.unlink(missing_ok=True)
    subprocess.run([ar, "rcsD", str(pm4_lib), *[str(o) for o in pm4_objs]], env=env, check=True)
    subprocess.run([ar, "rcsD", str(air_lib), *[str(o) for o in air_objs]], env=env, check=True)
    return pm4_lib, air_lib


def gpu_build_metadata(nm_pin, mesa_revision, cargo_lock_sha256, bin_uuid, seed_count, cross_lto):
    """只向签名资源写入可跨主机复核的源码身份和构建参数。"""
    return dict(
        architecture="Route 3 NativeMetal (Zero m2v, Zero Vulkan/Turnip)",
        target="macos27", chip_id="0x43051401", board="opd2404",
        compiler=f"air-to-nir-v40-a750+ir3quirks+f16subnorm+mesa-{mesa_revision[:12] if mesa_revision else 'unknown'}",
        mesa_revision=mesa_revision,
        native_metal_repository=nm_pin["repository"],
        native_metal_commit=nm_pin["commit"],
        native_metal_tree=nm_pin["tree"],
        native_metal_dirty=bool(nm_pin["dirty"]),
        native_metal_pinned=bool(nm_pin["pinned"]),
        cargo_lock_sha256=cargo_lock_sha256,
        cross_lto=bool(cross_lto),
        patches={p.name: sha(p) for p in [*list_native_metal_patches(), MESA_QUIRKS]},
        binary_uuid=bin_uuid,
        cache_build=f"r3-a750-{nm_pin['commit'][:12]}-{bin_uuid[:16]}",
        precompiled_seed_entries=seed_count,
    )


def link_and_audit(env: dict, rust_lib: Path, pm4_lib: Path, air_lib: Path, rust_rec: dict,
                   *, nm_pin: dict, mesa_revision: str | None,
                   seed_cache: Path | None = None, cross_lto: bool = True,
                   driver: Path | None = None) -> None:
    source_root = Path(driver) if driver is not None else DRV
    cxx = str(Path(env["PAD_METAL_BIN"]) / "clang++")
    sdk = Path(env["PAD_METAL_SDK"])
    llvm = Path(env["PAD_METAL_LLVM"])
    signer = str(WORK / "bin/ldid-metal")

    for rel in MESA_COMPILER_LIBS:
        p = MESA_MAC / rel
        if not p.is_file():
            raise FileNotFoundError(f"Missing Mesa compiler static lib: {p}")

    lto_tag = " + Cross-Lang LTO" if cross_lto else ""
    print(f"[4/5] Compiling NativeAdrenoMetalV2.mm and linking zero-Vulkan arm64e bundle{lto_tag}...", flush=True)
    objc_obj = STAGE / ("obj/NativeAdrenoMetalV2.lto.o" if cross_lto else "obj/NativeAdrenoMetalV2.o")
    objc_obj.parent.mkdir(parents=True, exist_ok=True)
    objc_cmd = [
        cxx,
        "-target", "arm64e-apple-macos27.0",
        "-mtune=cortex-x4",
        "-isysroot", str(sdk),
        "-std=c++20", "-O3", "-g", "-DNDEBUG=1",
        "-fno-exceptions", "-fno-objc-exceptions", "-fno-rtti",
        "-fobjc-arc",
        "-DNM_V2_HAS_AIR_COMPILER=1",
        "-DNM_V2_HAS_AIR_CACHE=1",
        "-Wno-deprecated-declarations",
        "-Wno-unused-parameter",
        "-Wno-missing-field-initializers",
        "-I", str(source_root / "schema/include"),
        "-I", str(source_root / "cpp/pm4-a740/include"),
        "-I", str(source_root / "cpp/air-to-nir/include"),
        "-I", str(source_root / "objc/NativeAdrenoMetalV2"),
    ]
    if cross_lto:
        objc_cmd.append("-flto")
    objc_cmd += [
        "-c", str(source_root / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
        "-o", str(objc_obj),
    ]
    subprocess.run(objc_cmd, env=env, check=True)

    out_bin_raw = STAGE / "NativeAdrenoMetal.raw"
    linkmap_path = STAGE / "NativeAdrenoMetal.map"
    link_cmd = [
        cxx,
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", str(sdk),
        "-bundle",
        "-Wl,-dead_strip",
        f"-Wl,-map,{linkmap_path}",
    ]
    if cross_lto:
        link_cmd += [
            "-Wl,--lto-O3",
            "-Wl,--lto-CGO3",
            "-Wl,-unexported_symbol,_nm_v2_*",
            "-Wl,-unexported_symbol,_nm_pm4_a740_*",
        ]
    link_cmd += [
        str(objc_obj),
        str(rust_lib),
        str(pm4_lib),
        str(air_lib),
        *[str(MESA_MAC / rel) for rel in MESA_COMPILER_LIBS],
        "-lobjc", "-lc++", "-lz", "-lm",
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-framework", "IOKit",
        "-F", str(sdk / "System/Library/PrivateFrameworks"),
        "-framework", "IOGPU",
        "-o", str(out_bin_raw),
    ]
    subprocess.run(link_cmd, env=env, check=True)

    print("[5/5] Auditing PAC, zero-Vulkan, zero-m2v, and signing bundle...", flush=True)
    linkmap = linkmap_path.read_text(errors="replace")
    forbidden_map = (
        "libvulkan_freedreno", "metal2vulkan", "RustPacBoundary", "_nmb_pac_call_x",
        "vkCreateDevice", "vkCreateInstance", "tu_device", "tu_cmd_buffer",
    )
    for bad in forbidden_map:
        if bad in linkmap:
            raise ValueError(f"Forbidden legacy/Vulkan/unauthenticated symbol in linkmap: {bad}")

    nm_out = subprocess.check_output([llvm / "llvm-nm", "-u", str(out_bin_raw)], env=env, text=True)
    for bad_sym in ("_vkCreate", "_vkGetInstanceProcAddr", "_metal2vulkan", "_nmb_pac_call"):
        if bad_sym in nm_out:
            raise ValueError(f"Forbidden undefined symbol in final binary: {bad_sym}")

    pac_counts = machine_authentication(llvm, out_bin_raw, env)
    if pac_counts.get("blraaz", 0) == 0 or pac_counts.get("retab", 0) == 0:
        raise ValueError(f"Expected authenticated blraaz/retab instructions in final binary: {pac_counts}")
    print(f"  Final binary PAC audit OK: {pac_counts}", flush=True)

    if OUT.exists():
        shutil.rmtree(OUT)
    bundle = OUT / "staging" / BUNDLE
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    res_dir = contents / "Resources"
    macos_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)

    binary = macos_dir / "NativeAdrenoMetal"
    shutil.copyfile(out_bin_raw, binary)
    subprocess.run([str(llvm / "llvm-strip"), "-x", str(binary)], check=True, env=env)
    binary.chmod(0o755)

    (contents / "Info.plist").write_bytes(INFO_PLIST.encode("utf-8"))
    uuid_text = subprocess.check_output([str(llvm / "llvm-dwarfdump"), "--uuid", str(binary)], text=True, env=env)
    bin_uuid = re.search(r"UUID:\s+([0-9A-Fa-f-]{36})", uuid_text)[1].replace("-", "").lower()

    seed_count = 0
    if seed_cache and seed_cache.is_dir():
        dst_seed = res_dir / "air-cache"
        shutil.copytree(seed_cache, dst_seed)
        seed_count = sum(1 for p in dst_seed.rglob("*") if p.is_file())

    build_meta = gpu_build_metadata(nm_pin, mesa_revision, rust_rec["cargo_lock_sha256"],
                                    bin_uuid, seed_count, cross_lto)
    write_json(res_dir / "gpu-build.json", build_meta)
    seal = write_bundle_code_resources(contents)
    subprocess.run(
        [signer, "-S", "-Hsha256", "-Iorg.blu-sharky.NativeAdrenoMetal",
         f"-E1:{contents / 'Info.plist'}", f"-E3:{seal}", str(binary)],
        check=True, env=env,
    )
    # With no certificate, ldid can still emit an Apple certificate requirement.
    # Use the same ad-hoc bundle signature and resource slots as the board HAL.
    resign_macho_adhoc(binary, "org.blu-sharky.NativeAdrenoMetal", main_binary=False,
                       special_slots={1: (contents / "Info.plist").read_bytes(), 3: seal.read_bytes()})
    plugin_info = signed_plugin(binary, contents)
    publish_marker = bundle.parent / "NativeAdrenoMetal.publish"
    publish_marker.write_bytes(b"1\n")
    publish_marker.chmod(0o644)

    files = {path.relative_to(bundle).as_posix(): sha(path)
             for path in sorted(bundle.rglob("*")) if path.is_file()}
    record = dict(
        build_meta,
        architecture="route3-native-metal-a750",
        sdk=sdk.name,
        host_multiarch=linux_multiarch(),
        zero_vulkan=True,
        zero_m2v=True,
        pac_counts=pac_counts,
        rust_authenticated=rust_rec,
        plugin=plugin_info,
        turnip=None,
        gpu_build_sha256=files["Contents/Resources/gpu-build.json"],
        info_plist_sha256=files["Contents/Info.plist"],
        code_resources_sha256=files["Contents/_CodeSignature/CodeResources"],
        files=files,
    )
    write_json(OUT / "plugin-build.json", record)
    print(f"SUCCESS: Route 3 NativeAdrenoMetal built at {OUT}", flush=True)
    print(f"  NativeAdrenoMetal cdhash = {plugin_info['cdhash']} ({plugin_info['bytes']} bytes)", flush=True)
    print(f"  Zero Vulkan / Zero m2v / Zero blr / Zero xpaci verified!", flush=True)


def main(argv=None) -> None:
    global DRV
    ap = argparse.ArgumentParser()
    ap.add_argument("--lockfile", type=Path, default=DEFAULT_LOCKFILE)
    ap.add_argument("--allow-unpinned", action="store_true", help="仅供本地实验，保留实际源码身份")
    ap.add_argument("--source", type=Path, default=None,
                    help="Path to shared NativeMetal source tree (default: UNIXNU_NATIVE_METAL or ../NativeMetal)")
    ap.add_argument("--verify-patches", action="store_true",
                    help="Check the ordered stack on a temporary copy and inspect Mesa if present, without building")
    ap.add_argument("--sdk", type=Path, help="Explicit macOS SDK with IOGPU (default: MacOSX27.2.sdk)")
    ap.add_argument("--seed-cache", type=Path, default=None,
                    help="Optional precompiled A750 Format-v3 air-cache directory to embed in Resources/air-cache")
    ap.add_argument("--no-cross-lto", action="store_true",
                    help="Disable cross-language LLVM LTO across ObjC++/Rust/pm4-a740")
    args = ap.parse_args(argv)
    if args.source is not None:
        DRV = args.source.resolve()
    nm_pin = verify_locked_checkout("nativemetal", DRV, lock_path=args.lockfile,
                                    allow_unpinned=args.allow_unpinned)
    if not (DRV / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").is_file():
        raise FileNotFoundError(
            f"Shared NativeMetal source not found at {DRV}; set --source or UNIXNU_NATIVE_METAL"
        )
    if args.verify_patches:
        with staged_native_metal(DRV):
            if MESA_SRC.is_dir():
                apply_patch_once(MESA_SRC, MESA_QUIRKS, check_only=True)
            else:
                print(f"Mesa source absent, skipped IR3 check: {MESA_SRC}")
        print("NativeMetal patch verification passed.")
        return
    # C++ 编译直接引用 Mesa 源码头文件。实验用无 Git 快照不能冒充锁定提交。
    mesa_revision = None
    if (MESA_SRC / ".git").exists() or not args.allow_unpinned:
        mesa_pin = verify_locked_checkout("mesa", MESA_SRC, lock_path=args.lockfile,
                                          allow_unpinned=args.allow_unpinned)
        mesa_revision = mesa_pin["commit"]
    for path in (STAGE, OUT, MESA_SRC, MESA_MAC):
        resolved = path.resolve()
        if resolved.is_relative_to(DRV) or DRV.is_relative_to(resolved):
            raise ValueError(f"Build path {resolved} overlaps NativeMetal source {DRV}")
    cross_lto = not args.no_cross_lto
    print(f"Using shared NativeMetal source: {DRV} (cross_lto={cross_lto})", flush=True)
    with staged_native_metal(DRV) as driver:
        env = r3_environment(args.sdk)
        print(f"Host libraries: {env['PAD_METAL_LIBDIR']}, SDK: {env['PAD_METAL_SDK']}", flush=True)
        prepare_mesa(env)
        STAGE.mkdir(parents=True, exist_ok=True)
        rust_lib, rust_rec = build_rust_authenticated(env, cross_lto=cross_lto,
                                                      cargo_locked=nm_pin["cargo_locked"],
                                                      driver=driver)
        pm4_lib, air_lib = build_cpp_libs(env, driver, cross_lto=cross_lto)
        link_and_audit(env, rust_lib, pm4_lib, air_lib, rust_rec,
                       nm_pin=nm_pin, mesa_revision=mesa_revision,
                       seed_cache=args.seed_cache, cross_lto=cross_lto,
                       driver=driver)


if __name__ == "__main__":
    main()
