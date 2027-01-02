# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Board patch staging and A750 vertex fetches, without a GPU or a macOS runtime."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from scripts import build_pad_native_metal_r3 as metal


OBJC = Path("objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm")
PATCHES = (
    "01-raw-integer-vfd-conversion.patch",
    "02-a750-fs-prefetch-and-fp16.patch",
    "03-shared-8bpp-linear-and-view-swizzle.patch",
    "04-hdr-opengl-iosurface-sync.patch",
    "05-xpc-compiler-for-external-llvm.patch",
    "06-a750-vsc-stencil-load-guard.patch",
    "07-core-image-compiler-fallback.patch",
    "08-stitch-cache-lru.patch",
)


def change(name, old, new):
    return f"--- a/{name}\n+++ b/{name}\n@@ -1 +1 @@\n-{old}\n+{new}\n"


class PatchPipeline(unittest.TestCase):
    def setUp(self):
        # The synthetic patches and fixtures compare raw LF bytes, including
        # on Windows hosts with a system-wide core.autocrlf=true.
        index = int(os.environ.get("GIT_CONFIG_COUNT", "0"))
        git_config = patch.dict(os.environ, {
            "GIT_CONFIG_COUNT": str(index + 1),
            f"GIT_CONFIG_KEY_{index}": "core.autocrlf",
            f"GIT_CONFIG_VALUE_{index}": "false",
        })
        git_config.start()
        self.addCleanup(git_config.stop)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.source = self.root / "source"
        self.source.mkdir()
        self.patches = self.root / "patches"
        self.patches.mkdir()

    def test_linux_arm64_and_default_x86_tool_paths(self):
        for triplet in ("aarch64-linux-gnu", "x86_64-linux-gnu"):
            with self.subTest(triplet=triplet), patch.object(metal, "linux_multiarch", return_value=triplet):
                env = metal.r3_environment()
                self.assertTrue(env["PAD_METAL_SDK"].endswith("/MacOSX27.2.sdk"))
                self.assertEqual(Path(env["LD_LIBRARY_PATH"].split(":")[0]),
                                 metal.WORK / "llvm-apt/sysroot/usr/lib" / triplet)
                self.assertEqual(env["PAD_METAL_LIBDIR"], env["LD_LIBRARY_PATH"].split(":")[0])

    def test_explicit_sdk_is_validated_and_recorded(self):
        sdk = self.root / "MacOSX27.3.sdk"
        with self.assertRaises(FileNotFoundError):
            metal.r3_environment(sdk)
        with patch.dict(os.environ, {"PAD_METAL_SDK": str(sdk)}):
            with self.assertRaises(FileNotFoundError):
                metal.r3_environment()
        for name in ("SDKSettings.json", "System/Library/PrivateFrameworks/IOGPU.framework/IOGPU.tbd"):
            (sdk / name).parent.mkdir(parents=True, exist_ok=True)
            (sdk / name).touch()
        self.assertEqual(metal.r3_environment(sdk)["PAD_METAL_SDK"], str(sdk.resolve()))
        with patch.dict(os.environ, {"PAD_METAL_SDK": str(sdk)}):
            self.assertEqual(metal.r3_environment()["PAD_METAL_SDK"], str(sdk.resolve()))

    def test_inventory_and_format(self):
        stack = metal.list_native_metal_patches()
        self.assertEqual(tuple(p.name for p in stack), PATCHES)
        for p in [*stack, metal.MESA_QUIRKS]:
            with self.subTest(patch=p.name):
                self.assertNotIn("\r", p.read_bytes().decode("utf-8"))
                stat = subprocess.check_output(["git", "apply", "--numstat", p], cwd=self.root)
                self.assertTrue(stat.strip())
        mesa = metal.MESA_QUIRKS.read_text(encoding="utf-8")
        for flag in ("alias_predication_quirk", "prefetch_sam_helpers_quirk", "flat_ei_quirk"):
            self.assertIn(f"{flag} = True", mesa)
            self.assertIn(f"props.{flag}", mesa)

    def test_private_copy_order_and_cleanup(self):
        (self.source / ".git").mkdir()
        (self.source / "target").mkdir()
        (self.source / "driver").write_bytes(b"original\n")
        (self.patches / "02.patch").write_bytes(change("driver", "middle", "patched").encode())
        (self.patches / "01.patch").write_bytes(change("driver", "original", "middle").encode())
        with patch.object(metal, "NATIVE_PATCH_DIR", self.patches), redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(ValueError, "compile failed"):
                with metal.staged_native_metal(self.source) as stage:
                    self.assertFalse((stage / ".git").exists())
                    self.assertFalse((stage / "target").exists())
                    self.assertEqual((stage / "driver").read_bytes(), b"patched\n")
                    raise ValueError("compile failed")
        self.assertFalse(stage.exists())
        self.assertEqual((self.source / "driver").read_bytes(), b"original\n")

    def test_check_only_partial_and_already_patched(self):
        # A nested staging directory must not cause git to silently skip paths.
        subprocess.run(["git", "init", "-q", self.root], check=True)
        a, b = self.source / "a", self.source / "b"
        a.write_bytes(b"old\n")
        b.write_bytes(b"old\n")
        p = self.patches / "two.patch"
        p.write_bytes((change("a", "old", "new") + change("b", "old", "new")).encode())
        with redirect_stdout(io.StringIO()):
            self.assertTrue(metal.apply_patch_once(self.source, p, check_only=True))
            self.assertEqual(a.read_bytes(), b"old\n")
            self.assertTrue(metal.apply_patch_once(self.source, p))
            self.assertFalse(metal.apply_patch_once(self.source, p))
            self.assertEqual(b.read_bytes(), b"new\n")
            a.write_bytes(b"old\n")
            with self.assertRaisesRegex(RuntimeError, "two.patch"):
                metal.apply_patch_once(self.source, p)
            self.assertEqual((a.read_bytes(), b.read_bytes()), (b"old\n", b"new\n"))

    def test_mesa_retries_interrupted_archive_build(self):
        (self.root / "build.ninja").touch()
        with (patch.object(metal, "MESA_MAC", self.root),
              patch.object(metal, "apply_patch_once", side_effect=[True, False]) as apply,
              patch.object(subprocess, "run", side_effect=[subprocess.CalledProcessError(1, "ninja"), None]) as run):
            with self.assertRaises(subprocess.CalledProcessError):
                metal.prepare_mesa({})
            metal.prepare_mesa({})
            apply.assert_called_with(metal.MESA_SRC, metal.MESA_QUIRKS)
            self.assertEqual(run.call_count, 2)
            for call in run.call_args_list:
                cmd = call.args[0]
                self.assertEqual(cmd[:3], ["ninja", "-C", self.root])
                self.assertIn("src/freedreno/ir3/libfreedreno_ir3.a", cmd)
                self.assertIn("src/freedreno/common/libfreedreno_common.a", cmd)
                self.assertTrue(call.kwargs["check"])


@unittest.skipUnless((metal.DRV / OBJC).is_file(), "set UNIXNU_NATIVE_METAL to the NativeMetal checkout")
class NativeMetal(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with redirect_stdout(io.StringIO()):
            cls.tree = cls.enterClassContext(metal.staged_native_metal(metal.DRV))
        cls.objc = (cls.tree / OBJC).read_text(encoding="utf-8")

    def test_idempotent_on_real_source(self):
        with redirect_stdout(io.StringIO()):
            for p in metal.list_native_metal_patches():
                with self.subTest(patch=p.name):
                    self.assertFalse(metal.apply_patch_once(self.tree, p))

    def test_core_image_service_route(self):
        src = self.objc
        helper = src[src.index("- (id<MTLLibrary>)_nmV2LinkAppleImageFilters:"):
                     src.index("- (id<MTLLibrary>)newLibraryWithCIFilters:")]
        self.assertIn("class_respondsToSelector(base, link)", helper)
        self.assertIn("newFunctionWithDescriptor:desc error:&why", helper)
        self.assertIn("newFunctionWithName:name", helper)
        self.assertIn("NMV2_LOCK(fn)", helper)
        self.assertEqual(helper.count("fn->_constantValuesSnapshot"), 1)
        self.assertIn("const bool specialized = constants ||", helper)
        self.assertIn("desc.constantValues = constants ?:", helper)
        self.assertIn('sel_registerName("bitCodeOffset")', helper)
        self.assertIn('sel_registerName("libraryData")', helper)
        self.assertIn("[appleFn isKindOfClass:[NMV2Function class]]", helper)
        self.assertIn("objc_msgSendSuper", helper)
        self.assertIn("&sup, link, native, info, &why", helper)
        self.assertIn("_nmV2WrapAppleLibrary:linked", helper)
        route = src[src.index("- (id<MTLLibrary>)newLibraryWithCIFilters:"):
                    src.index("- (id<MTLLibrary>)newLibraryWithImageFilterFunctionsSPI:")]
        self.assertLess(route.index("invalid argument array"), route.index("if (unavailable)"))
        self.assertLess(route.index("if (unavailable)"), route.index("_nmV2LinkAppleImageFilters:"))
        self.assertLess(route.index("_nmV2LinkAppleImageFilters:"), route.index("if (!metallib"))
        self.assertIn("if (resolving)", route)

    def test_only_missing_compiler_handles_select_fallback(self):
        src = self.objc
        compiler = src[src.index("static NSData *nm_v2_mtlcompiler_codegen("):]
        compiler = compiler[:compiler.index("\n}")]
        self.assertIn("if (unavailable) *unavailable = missing;", compiler)
        self.assertIn("__block bool missingSlot = false;", compiler)
        self.assertRegex(compiler, r"if \(!slotService\) \{\s+missingSlot = true;\s+message =")
        self.assertEqual(compiler.count("missingSlot = true;"), 1)
        self.assertLess(compiler.index("missingSlot = true;"), compiler.index("sBuild(slotService,"))
        self.assertIn("if (unavailable) *unavailable = missingSlot;", compiler)
        self.assertIn('if (!called && !message) message = @"MTLCompiler did not answer";', compiler)
        self.assertNotIn('containsString:@"codegen service unavailable"', src)
        self.assertIn("nm_v2_mtlcompiler_codegen(5u, request, &warnings, &failure, &unavailable)", src)
        msl_calls = [line for line in src.splitlines() if "nm_v2_mtlcompiler_codegen(13u," in line]
        self.assertTrue(msl_calls and all("&serviceUnavailable)" in line for line in msl_calls))

    @unittest.skipUnless(sys.platform == "darwin" and os.environ.get("OPD2404_METAL_HOST_TEST"),
                         "requires NativeMetal host runtime tests built from the staged AIR-enabled source")
    def test_core_image_request5_runtime(self):
        # The compiler mode is initialized once per process. The host fixture
        # compiles two real stitchable functions and checks ciKernelMain's type.
        for force in ("0", "1"):
            with self.subTest(force=force):
                env = dict(os.environ, NATIVE_METAL_FORCE_XPC_COMPILER=force,
                           NMV2_OBJC_TEST_FILTER="test_imagefilter_request5_links_ci_kernel_main")
                result = subprocess.run([env["OPD2404_METAL_HOST_TEST"]], env=env, text=True,
                                        capture_output=True, timeout=60, check=True)
                self.assertIn("PASS: image-filter request 5 links ciKernelMain", result.stdout)

    def test_stitch_cache(self):
        self.assertEqual(self.objc.count("->_stitchedLibCache.clear();"), 2)
        self.assertIn("NMV2StitchCache::CompilerScope compiling;\n        sBuild(slotService,", self.objc)
        self.assertIn("st->_stitchedLibCache.get(key, build)", self.objc)
        self.assertNotIn("_stitchedLibCache removeAllObjects", self.objc)
        compiler = shutil.which("c++") or shutil.which("clang++") or shutil.which("cl")
        if not compiler:
            self.skipTest("C++17 compiler required")
        source = Path(__file__).resolve().with_name("pad_stitch_cache.cpp")
        includes = (self.tree / OBJC).parent
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ("stitch.exe" if os.name == "nt" else "stitch")
            if Path(compiler).stem.lower() == "cl":
                command = [compiler, "/nologo", "/std:c++17", "/EHsc", f"/I{includes}", source, f"/Fe:{exe}"]
            else:
                command = [compiler, "-std=c++17", "-fno-exceptions", "-pthread", "-I", includes, source, "-o", exe]
            subprocess.run(command, cwd=tmp, check=True)
            subprocess.run([exe], cwd=tmp, check=True, timeout=15)

    def test_shader_and_surface_routes(self):
        self.assertIn("if (![self _ensureGlirCompiled:nil]) return @[];", self.objc)
        self.assertIn("if (si.attributeIndex != a || !si.isActive) continue;", self.objc)
        self.assertIn("parsedAttrs[ai].dst_regid & 0x1000u", self.objc)
        self.assertIn("ij_write_disable = (r.fs_ij_regid[0]", self.objc)
        self.assertIn("srBpp >= 2u", self.objc.split("const BOOL isSharedSrTiled =", 1)[1].split(";")[0])
        self.assertIn("parentFmt == NM_FMT_R8_UNORM && viewFmt == NM_FMT_A8_UNORM", self.objc)
        self.assertIn("parentFmt == NM_FMT_A8_UNORM && viewFmt == NM_FMT_R8_UNORM", self.objc)
        self.assertIn("rawMtlFmt == 540u", self.objc)
        self.assertIn("rawMtlFmt == 543u", self.objc)
        self.assertEqual(self.objc.count("if (dispatchCsc)"), 2)  # direct and shadow
        self.assertIn("!wrapRgb && !rawHdr420", self.objc)
        self.assertIn("vsFn->_glirBitcodeType == 3u", self.objc)
        self.assertIn("!_hasExternalIosurfaceWrite || presents || _gpuFenceRetired", self.objc)
        air = (self.tree / "cpp/air-to-nir/src/air_to_nir_cabi.cpp").read_text(encoding="utf-8")
        self.assertIn("scan_consts(fn.local_constants)", air)
        self.assertEqual(air.count("+ir3quirks+f16subnorm+mesa-"), 8)

    @unittest.skipUnless(sys.platform in ("linux", "darwin") and shutil.which("clang++"), "Linux or macOS clang++ required")
    def test_real_vfd_packets(self):
        # Use the driver's format classifiers and actual PM4 writer. The stub
        # supplies the Metal type constants normally provided by the macOS SDK.
        start = self.objc.index("static inline bool nm_v2_float_stage_input(")
        end = self.objc.index("static inline uint32_t nm_v2_map_vertex_format(", start)
        code = r"""
#include <cassert>
#include "pm4_a740/ib_writer.hpp"
using namespace nm::pm4;
using MTLDataType = unsigned;
enum { MTLDataTypeFloat=3, MTLDataTypeFloat4=6, MTLDataTypeHalf=16, MTLDataTypeHalf4=19 };
""" + self.objc[start:end] + r"""
int main() {
    for (unsigned t = 0; t <= 32; ++t)
        assert(nm_v2_float_stage_input(t) == ((t >= 3 && t <= 6) || (t >= 16 && t <= 19)));
    for (auto fmt : {NM_VTX_FMT_SHORT2, NM_VTX_FMT_USHORT2, NM_VTX_FMT_USHORT4,
                     NM_VTX_FMT_UINT, NM_VTX_FMT_CHAR4, NM_VTX_FMT_USHORT2_NORM,
                     NM_VTX_FMT_FLOAT2, NM_VTX_FMT_HALF2}) {
        const bool raw = fmt != NM_VTX_FMT_USHORT2_NORM && fmt != NM_VTX_FMT_FLOAT2 && fmt != NM_VTX_FMT_HALF2;
        assert(nm_v2_raw_vertex_integer(fmt) == raw);
        for (unsigned flag : {0u, 0x1000u, 0x2000u}) {
            IbLimits lim{};
            lim.chip_id = NM_ADRENO750_CHIP_ID;
            lim.emit_ib1_preamble = false;
            IbWriter w(lim);
            assert(w.ensure_budget(256, 0, 0, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
            NmVertexInputPayload vi{};
            vi.binding_count = vi.attr_count = 1;
            vi.bindings[0] = {0x105000000ULL, 256, 16, 0};
            vi.attrs[0] = {0, 0, unsigned(fmt), 0x304u | flag};
            auto rc = emit_vertex_input_state(w, vi);
            if (flag == 0x2000u || (flag && !raw)) {
                assert(rc == NM_EMIT_ERR_INVALID_ARGUMENT);
                continue;
            }
            assert(rc == NM_EMIT_OK);
            SegmentedBatch out;
            assert(w.finish(out) == NM_EMIT_OK);
            unsigned seen = 0;
            for (size_t i = 0; i < out.words.size();) {
                const uint32_t h = out.words[i++];
                if ((h >> 28) != 4) break;
                const uint32_t reg = (h >> 8) & 0x3ffffu;
                if (reg == REG_A6XX_VFD_FETCH_INSTR_INSTR(0)) {
                    assert(bool(out.words.at(i) & A6XX_VFD_FETCH_INSTR_INSTR_FLOAT) == (flag || !raw));
                    seen |= 1;
                }
                if (reg == REG_A6XX_VFD_DEST_CNTL_INSTR(0)) {
                    const auto dest = A6XX_VFD_DEST_CNTL_INSTR(0, .writemask = 3u, .regid = 4u);
                    assert(out.words.at(i) == dest.value);
                    seen |= 2;
                }
                i += h & 0x7fu;
            }
            assert(seen == 3);
        }
    }
}
"""
        pm4 = self.tree / "cpp/pm4-a740"
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "fetch"
            subprocess.run(["clang++", "-std=c++20", "-ffunction-sections",
                            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
                            "-I", self.tree / "schema/include", "-I", pm4 / "include",
                            "-isystem", pm4 / "third_party/mesa-registers/generated",
                            pm4 / "src/ib_writer.cpp", pm4 / "src/sysmem_3d.cpp",
                            "-x", "c++", "-", "-o", exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
