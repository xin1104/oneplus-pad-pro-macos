# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile isolated production fragments, using the existing camera/PM fixture boundaries."""
import ast
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PKG = ROOT / "package"


def fixture(name):
    tree = ast.parse((ROOT / "tests" / name).read_text())
    return {node.targets[0].id: node.value.value for node in tree.body
            if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name)
            and isinstance(node.value, ast.Constant) and isinstance(node.value.value, str)}


def section(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a + len(start))]


def template(name, **parts):
    code = (HERE / (name + ".cpp.in")).read_text()
    for key, part in parts.items():
        marker = "// @" + key + "@"
        if code.count(marker) != 1:
            raise ValueError(marker)
        code = code.replace(marker, part)
    if "// @" in code:
        raise ValueError("Unresolved source fragment in " + name)
    return code


def sleep():
    source = (PKG / "PadSleep.cpp").read_text()
    blocks = [
        ("constexpr uint32_t kGpioCount", "constexpr IOOptionBits kWakeEventSource"),
        ("enum PadWakeSource", "OSSharedPtr<IOMemoryMap> gTlmmMap"),
        ("uint32_t gSavedIntrCfg", "volatile uint32_t gStartOnce"),
        ("volatile uint32_t gHallRawAtSleep", "uint32_t gPdcVer"),
        ("inline bool pinUsable", "inline volatile uint32_t *tlmmReg"),
    ]
    board = "".join(section(source, *bounds) for bounds in blocks)
    actions = section(source, "void sleepPrepare()", "const armcpu_sleep_board gBoard")
    actions = re.sub(r"__asm__ volatile\([^;]*\);", ";", actions)
    rpm = (PKG / "PadRpmhVote.cpp").read_text()
    core = section(rpm, "constexpr unsigned kMaxTracked", "IOLock *gDbLock")
    core += section(rpm, "static uint32_t mergeBcmLocked", 'extern "C" bool opd2404_rpmh_lookup')
    camera = (PKG / "PadCamera.cpp").read_text()
    votes = section(camera, "gCam.votesPending = true;", "// 2. Map MMIO")
    release = section(camera, "static bool releaseUnclockedVotesLocked()", "static bool initSubsysLocked()")
    gbif = section((PKG / "PadA750Cp.inc").read_text(), "constexpr uint32_t kGbifCxConfig",
                   "if (wr(PAD_CP_RBBM_INT_0_MASK")
    actions += source[source.index('extern "C" bool opd2404_sleep_can_wait()'):]
    pm = (PKG / "PadPmicGlink.cpp").read_text()
    gpu = (PKG / "PadA750Dcvs.inc").read_text()
    clients = section(gpu, "static bool padGpuCanCollapse()", "// Only the governor submits HFI votes.")
    pause = section(pm, "static void confirmGlinkPause(", "void phase(")
    alt = section(pm, "static bool portReady()", "// The official oplus_ap_init_adsp_gague")
    deferred = section(pm, "struct DeferredAltmode {", "struct Session {")
    for key in ('extern "C" bool opd2404_glink_system_sleep(', 'extern "C" int opd2404_adsp_audio_send('):
        clients += section(pm, key, "\n}") + "\n}\n"
    interest = section(source, "bool prepareClients()", "// ArmCpu keeps only")
    usb = (PKG / "PadUsbDwc3.cpp").read_text()
    role = section(usb, "static bool gUsbBlocked;", "// Mainline Linux drivers/usb/dwc3/")
    role += section(usb, "static uint32_t gRoleEpoch;", "static void wantRole(")
    role += section(usb, "static bool enterRole(", "static unsigned hostRetryMs(")
    role += section(usb, 'extern "C" bool qcom_ucsi_can_pause(', 'extern "C" bool qcom_ucsi_polling(')
    mock = fixture("test_pad_power_watchdog.py")["SLEEP_MOCK"].replace(
        "static bool opd2404_gop_asleep() { return true; }",
        "static bool gGopAsleep = true;\nstatic bool opd2404_gop_asleep() { return gGopAsleep; }",
    )
    return template("sleep", INTEREST=interest, ROLE=role, CLIENTS=clients, BOARD=board, RELEASE=release,
                    DEFERRED=deferred, ALT=alt, PAUSE=pause, MOCK=mock,
                    ACTIONS=actions, RPM=core, VOTES=votes, GBIF=gbif)


def camera():
    src = (PKG / "PadCamera.cpp").read_text()
    f = fixture("test_camera_frame_ownership.py")
    body = (f["PREAMBLE"] + section(src, "struct CaptureStats {", "static uint32_t gStarted;")
            + f["STUBS"] + section(src, "static void streamCaptureLoop(", "static bool bringUpSubsysForProbe(")
            + section(src, 'extern "C" bool opd2404_camera_is_present(', 'extern "C" int opd2404_camera_capture_test(')
            + f["SCENARIOS"].split('    if (!strcmp(scenario, "normal"))')[0])
    uvc = (PKG / "PadVirtualUvc.cpp").read_text()
    # Keep the actual HC entry points, queue, cancellation, worker and gated completion.
    members = (section(uvc, "    IOLock          *qLock", "    UvcProbeCommit   probeState")
               + section(uvc, "    bool             streamerRunning", "    bool init(")
               + section(uvc, "    static IOReturn completeReqAction(", "    static void ctrlCompleterEntry(")
               + section(uvc, "    IOReturn HC_IO_GATED(", "    IOReturn HC_ENABLE_STREAMS_GATED(")
               + section(uvc, "    bool popBulkReqLocked(", "\n};"))
    prefix, main = body.split("int main(", 1)
    return template("camera", CAMERA=prefix, MAIN="int main(" + main,
                    QUEUE=section(uvc, "struct QueuedReq {", "static uint32_t gUvcStarted;"),
                    UVC=members.replace(" override", ""))


def awdl():
    src = (PKG / "PadWifiAwdl.cpp").read_text()
    frames = section(src, "constexpr unsigned kQueueSlots", "struct RadioBuffers")
    receive = section(src, 'extern "C" int opd2404_ath12k_awdl_rx(', 'extern "C" void opd2404_ath12k_awdl_tsf(')
    return template("awdl", QUEUE=frames, RX=receive)


def dp():
    src = (PKG / "PadDp.cpp").read_text()
    regs = "\n".join(re.findall(r"^constexpr uint32_t kDp(?:Audio|Sdp|MainlinkLevels|StateCtrl).*?;",
                                src, re.M))
    audio = (section(src, "bool dpHardwareBlocked() {", "\n}") + "\n}\n"
             + section(src, "uint8_t linkRateToBwCode(", "uint32_t bwCodeToLinkRate(")
             + section(src, "bool opd2404_dp_is_ready(void) {", "unsigned opd2404_dp_get_edid(")
             + section(src, "uint8_t dpSdpG0(", "void dpWorker("))
    audio += section(src, "bool opd2404_dp_audio_is_available(", "void opd2404_dp_audio_set_force(")
    change = (section(src, "bool dpQuietLocked()", "bool dpProgramStream(")
              + section(src, "bool dpDpuStartLocked(", "// Bridges can lose lock") + "return true; }")
    driver = (PKG / "PadAudio.cpp").read_text()
    def part(start, end):
        return section(driver, start, end)

    state = (part("    bool controlPending =", "    struct { uint32_t length;")
             + part("    struct OutStreamSync {", "    uint32_t token =")
             + part("    bool dpReady =", "    int64_t dpBaseLead")
             + part("    volatile int32_t dpStage =", "    // USB-C Analog Headset telemetry"))
    graph = (part("bool runCommand(", "// GENI I2C Hub")
             + part("bool stopGraphs(", "void syncCapture(")
             + part("bool stopInput()", "void startInput(")
             + part("bool stopOutput()", "void startOutput(")
             + part("bool stopHphOutput()", "void startHphOutput(")
             + part("bool submitDpPeriod(", "void refreshDpAvailability("))
    answer = part("void handleAnswer(const PadArAnswer &a, uint64_t rxHost)\n{",
                  " else if (a.opcode == PAD_AR_OP_WRITE_DONE && a.src_port == PAD_AR_IID_HPH_SHMEM)") + "\n}"
    quiet = (part("bool requestQuiet(", "void playStartupTone(")
             + part('extern "C" bool opd2404_audio_system_sleep(', 'extern "C" IOBufferMemoryDescriptor *'))
    return template("dp", REGS=regs, AUDIO=audio, CHANGE=change, STATE=state, GRAPH=graph,
                    CONSTANTS=part("constexpr uint32_t kQuietDp", "// SM8650 (OPD2404) LPASS"),
                    ANSWER=answer, QUIET=quiet)


def wifi():
    src = (PKG / "PadWifiRuntime.cpp").read_text()
    msi = section(src, "void msiIrq(void *) {", "void maybeActivateMsiMode()")
    msi += "\n" + section(src, 'extern "C" bool opd2404_wifi_wow_check_and_clear_msi(void) {', "static LeaseProgress leaseSnapshot()")
    msi = re.sub(r'__asm__ volatile\([^;]*\);', ';', msi)
    msi = msi.replace('extern "C" bool opd2404_wifi_wow_check_and_clear_msi(void)',
                      'static bool opd2404_wifi_wow_check_and_clear_msi(void)')
    return template("wifi", MSI=msi)


def render(name):
    return {"dp": dp, "camera": camera, "sleep": sleep, "awdl": awdl, "wifi": wifi}[name]()


def run(name, sanitize=False, source=None):
    source = source if source is not None else render(name)
    with tempfile.TemporaryDirectory(prefix="opd-pad-sim-") as folder:
        exe = Path(folder) / name
        if sanitize == "tsan":
            flags = ["-fsanitize=thread", "-fno-sanitize-recover=all"]
        elif sanitize:
            flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        else:
            flags = []
        compiler = shutil.which("clang++") or shutil.which("g++") or shutil.which("c++") or "clang++"
        if sys.platform == "darwin":
            flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
            if sanitize:
                san_override = os.getenv("PAD_SIM_SANITIZE_CXX")
                if san_override:
                    compiler = san_override
                elif Path("/opt/homebrew/opt/llvm/bin/clang++").exists():
                    compiler = "/opt/homebrew/opt/llvm/bin/clang++"
        cmd = [os.getenv("CXX", compiler), "-std=c++17", "-pthread", "-O1", "-Wno-address",
               *flags, "-I", PKG, "-x", "c++", "-", "-o", exe]
        subprocess.run(cmd, input=source, text=True, check=True, timeout=90)
        result = {}
        for arg in (["0", "1", "2"] if name == "camera" else ["all"]):
            out = subprocess.check_output([exe, arg], text=True, timeout=30)
            values = dict(field.split("=") for field in out.split())
            if not values:
                raise ValueError("Missing native checks")
            result[arg] = {key: int(value, 0) for key, value in values.items()}
        return result["all"] if name != "camera" else result
