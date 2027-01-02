# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run board media code on a host without IOKit or a DSP."""
from pathlib import Path
import platform
import shutil
import subprocess
import sysconfig
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HAL = ROOT / "drivers/PadAudioHal/PadAudioPlugIn.c"
CC = shutil.which("clang") or shutil.which("cc")
CXX = shutil.which("c++") or shutil.which("clang++")


@unittest.skipUnless(CC, "C compiler required")
class PlaybackTests(unittest.TestCase):
    def run_c(self, code, *flags):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "playback"
            subprocess.run([CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "package"), "-x", "c", "-", *flags, "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=5)

    def test_zero_timestamp_periods_and_dma_recovery(self):
        self.run_c(r"""
            #include <assert.h>
            #include "PadAudioClock.h"
            int main(void) {
                _Static_assert(sizeof(PadAudioClockEntry) == 48, "control page ABI");
                const uint64_t p = 4096 * 500, a = 12345;
                PadAudioClockEntry ce = {2, 1, 11, a, 4096, a+p+320, 1};
                PadAudioClkSnapshot s = {0, a}, dma = padAudioDmaStamp(&ce, a);
                assert(dma.host == ce.host_time);
                assert(!padAudioAdvance(s, dma, 0, a+p-1, p).sample);
                s = padAudioAdvance(s, dma, 0, a+p+400, p);
                assert(s.sample == 4096 && s.host == dma.host);
                // Missing next interrupt must not hold the previous stamp for two periods.
                s = padAudioAdvance(s, dma, 0, dma.host+p, p);
                assert(s.sample == 8192 && s.host == dma.host+p);
                ce.seq = 3;
                assert(!padAudioDmaStamp(&ce, a).host);
                s = padAudioAdvance(s, padAudioDmaStamp(&ce, a), 0, s.host+30*p, p);
                assert(s.sample == 32*4096);
                ce.seq = 4;
                ce.wrap_count = 2;
                assert(!padAudioDmaStamp(&ce, a).host);
                ce.wrap_count = 1;
                assert(!padAudioDmaStamp(&ce, a+1).host);
                // A delayed, then a future DMA observation cannot roll back the HAL.
                const uint64_t h = s.host;
                ce.host_time = h+p;
                s = padAudioAdvance(s, padAudioDmaStamp(&ce, a), 0, h+p, p);
                assert(s.sample == 33*4096 && s.host == h+p);
                ce.host_time = h+4*p;
                s = padAudioAdvance(s, padAudioDmaStamp(&ce, a), 32*4096, h+2*p, p);
                assert(s.sample == 34*4096 && s.host == h+2*p);
                assert(padAudioAdvance(s, dma, 0, h, p).host == s.host);
                assert(padAudioAdvance(s, dma, 0, h+3*p, 0).host == s.host);
                // A past DMA stamp can project a target beyond now. Use the
                // available headroom, bounded by 2000 ppm, on every period.
                PadAudioClkSnapshot late = {s.sample, s.host + 10000};
                assert(padAudioAdvance(s, late, 0, s.host+p, p).host == s.host+p);
                assert(padAudioAdvance(s, late, 0, s.host+p+123, p).host == s.host+p+123);
                assert(padAudioAdvance(s, late, 0, s.host+p+9000, p).host == s.host+p+p/500);
                late.host = s.host + 100;
                assert(padAudioAdvance(s, late, 0, s.host+p+123, p).host == s.host+p+100);
                // Long gap at 19.2 MHz, no per-wrap catch-up loop.
                const uint64_t t = 4096*400, n = UINT64_C(1)<<32;
                s = padAudioAdvance(s, dma, 0, s.host+n*t, t);
                assert(s.sample == (n+34)*4096);
                return 0;
            }
        """)

    def test_mic_safety_covers_batched_capture(self):
        # Compile the HAL reply with the pinned Sheng period and the board's output margin.
        src = HAL.read_text(encoding="utf-8")
        reply = src.split("case kAudioDevicePropertySafetyOffset:", 1)[1].split("case ", 1)[0]
        abi = (ROOT / "package/PadAudioAbi.h").read_text(encoding="utf-8")
        margin = next(line for line in abi.splitlines()
                      if line.startswith("#define PAD_AUDIO_SAFETY_OFFSET_FRAMES "))
        self.run_c(margin + r"""
            #include <assert.h>
            #define SHENG_AUDIO_PERIOD_FRAMES 480u
            #define REPLY(type, value) offset[isMic] = (value)
            int main(void) {
                unsigned offset[2] = {0};
                for (unsigned isMic = 0; isMic < 2; ++isMic) {
        """ + reply + r"""
                }
                assert(offset[0] == 192u);
                // Sweep the request end across a DMA period. The producer publishes
                // whole periods, here delayed by one extra period after capture.
                const unsigned p = SHENG_AUDIO_PERIOD_FRAMES;
                for (unsigned end = 512; end < 512 + p; ++end) {
                    unsigned published = (end + offset[1] - p) / p * p;
                    assert(end <= published);
                }
                assert(offset[1] <= 2 * p);
                return 0;
            }
        """)

    def test_only_enumerate_mapped_inputs(self):
        src = HAL.read_text(encoding="utf-8")
        ids = src[src.index("enum {\n    kPlugIn"):src.index("kMaxObject     = 21,")]
        avail = src[src.index("static int dpAvailable("):src.index("static void *dpWatchThread(")]
        objects = src[src.index("static UInt32 objects("):src.index("static CFStringRef dpDeviceName(")]
        self.run_c(r"""
            #include <assert.h>
            #include <stdatomic.h>
            typedef unsigned UInt32, AudioObjectID, AudioObjectPropertyScope;
            enum { kAudioObjectPlugInObject=1, kAudioObjectPropertyScopeInput,
                   kAudioObjectPropertyScopeOutput, ShengAudioInputReady=8 };
            static atomic_int gMicAdvertised, gDpAdvertised, gHphAdvertised;
            static struct Control { unsigned state; } control;
            static _Atomic(struct Control *) gControl;
            static int *gIn;
        """ + ids + "};\n" + avail + objects + r"""
            int main(void) {
                AudioObjectID devices[4] = {0};
                int ring = 0;
                for (unsigned flags = 0; flags < 32; ++flags) {
                    gControl = (flags & 1) ? &control : 0;
                    gIn = (flags & 2) ? &ring : 0;
                    control.state = (flags & 4) ? ShengAudioInputReady : 0;
                    gDpAdvertised = !!(flags & 8);
                    gHphAdvertised = !!(flags & 16);
                    gMicAdvertised = micMapped();
                    unsigned n = objects(kPlugIn, 0, devices);
                    unsigned i = 0;
                    assert(devices[i++] == kDevice);
                    if ((flags & 7) == 7) assert(devices[i++] == kMicDevice);
                    if (flags & 8) assert(devices[i++] == kDpDevice);
                    if (flags & 16) assert(devices[i++] == kHphDevice);
                    assert(i == n);
                }
            }
        """)

    def test_hal_late_attach_multiple_clients_and_restart(self):
        # Compile the actual callbacks. Only CoreAudio types, hardware calls,
        # and the Mach counter are substituted.
        src = HAL.read_text(encoding="utf-8")
        callbacks = (src[src.index("static void syncInput("):src.index("static int dpAvailable(")]
                     + src[src.index("static void setClock("):src.index("static OSStatus WillDoIOOperation(")])
        selector = src.index(" && a->mSelector == kAudioStreamPropertyIsActive)")
        setter = src[src.rindex("    if (", 0, selector):src.index("static OSStatus SetPropertyData(", selector)]
        getter = src[src.index("case kAudioStreamPropertyIsActive:"):src.index("case kAudioStreamPropertyDirection:")]
        flags = [] if platform.system() == "Windows" else ["-pthread"]
        if sysconfig.get_platform() == "win-amd64" or platform.machine().lower() in ("x86_64", "amd64"):
            flags.append("-mcx16")
        if platform.system() == "Linux":
            flags.append("-latomic")
        self.run_c(r"""
            #include <assert.h>
            #ifdef _WIN32
            #include <windows.h>
            typedef SRWLOCK pthread_mutex_t;
            #define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
            #define pthread_mutex_lock AcquireSRWLockExclusive
            #define pthread_mutex_unlock ReleaseSRWLockExclusive
            #else
            #include <pthread.h>
            #endif
            #include <stdbool.h>
            #include <stdatomic.h>
            #include "PadAudioClock.h"
            typedef void *AudioServerPlugInDriverRef;
            typedef unsigned AudioObjectID, UInt32;
            typedef uint64_t UInt64;
            typedef double Float64;
            typedef int OSStatus;
            enum { PadAudioClkSpeaker, PadAudioClkDp, PadAudioClkHph, PadAudioClkMic, PadAudioClkCount };
            enum { kDevice=2, kDpDevice=6, kHphDevice=9, kMicDevice=19, kAudioHardwareBadObjectError,
                   kAudioHardwareNotRunningError, kZeroPeriod=PAD_AUDIO_ZTS_PERIOD_FRAMES };
            enum { KERN_SUCCESS, ShengAudioStartOutput, ShengAudioStopOutput, ShengAudioStartInput,
                   ShengAudioStopInput, PadAudioStartDpOutput, PadAudioStopDpOutput,
                   PadAudioStartHphOutput, PadAudioStopHphOutput, ShengAudioInputReady };
            static struct Control { unsigned state; } control;
            static _Atomic(struct Control *) gControl;
            static int16_t *gIn;
            static uint64_t now;
            static _Atomic uint64_t gLocalAnchor[PadAudioClkCount];
            static PadAudioClockEntry gClk[PadAudioClkCount];
            static PadAudioClkSnapshot gLastValidClk[PadAudioClkCount];
            static _Atomic uint64_t gSpeakerOffset = UINT64_MAX;
            static _Atomic uint64_t gMicOffset = UINT64_MAX;
            static atomic_uint gIoUsers, gMicIoUsers, gDpIoUsers, gHphIoUsers;
            enum { kInStream, kOutStream, kDpOutStream, kHphOutStream, kAudioStreamPropertyIsActive,
                   kAudioHardwareBadPropertySizeError, kAudioHardwareUnknownPropertyError };
            typedef struct { unsigned mSelector; } Address;
            static struct Host {
                void (*PropertiesChanged)(struct Host *, AudioObjectID, UInt32, const Address *);
            } *gHost;
        """ + src[src.index("static atomic_bool gInputActive"):src.index("static AudioServerPlugInHostRef gHost")] + r"""
            static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
            static const double gHostTicksPerFrame = 500;
            static int gWatchStarted = 1, calls[10], fail;
            static uint64_t mach_absolute_time(void) { return now; }
            static int call(unsigned op) {
                ++calls[op];
                if (op == ShengAudioStartOutput) gClk[PadAudioClkSpeaker].anchor_host = now;
                if (op == ShengAudioStartInput) gClk[PadAudioClkMic].anchor_host = now;
                return fail;
            }
            static int connectService(void) { assert(0); return -1; }
            static int dpAvailable(void) { return 0; }
            static int hphAvailable(void) { return 0; }
        """ + callbacks + r"""
            static OSStatus setActive(AudioObjectID o, UInt32 size, UInt32 value) {
                const Address addr = {kAudioStreamPropertyIsActive}, *a = &addr;
                const void *data = &value;
        """ + setter + r"""
            #define REPLY(type, value) return (value)
            static UInt32 isActive(AudioObjectID o) {
                switch (kAudioStreamPropertyIsActive) {
        """ + getter + r"""
                }
            }
            int main(void) {
                uint64_t host, seed;
                double sample;
                now = 1000;
                assert(!StartIO(NULL,kDevice,1));
                assert(StartIO(NULL,kDpDevice,1) == kAudioHardwareNotRunningError);
                now += 24000000;
                assert(!GetZeroTimeStamp(NULL,kDevice,1,&sample,&host,&seed));
                assert(sample == 11*4096 && seed == 1000 && host <= now);
                control.state = ShengAudioInputReady; // capture mapping unavailable
                assert(!setActive(kInStream,4,1));
                gControl = &control;
                fail = 1;
                attachSpeaker();
                assert(gSpeakerOffset == UINT64_MAX);
                fail = 0;
                attachSpeaker();
                assert(gSpeakerOffset == 48000);
                assert(!StartIO(NULL,kDevice,2));
                attachSpeaker();
                assert(calls[ShengAudioStartOutput] == 2 && !calls[ShengAudioStartInput]);
                assert(!setActive(kInStream,4,0));
                assert(!StopIO(NULL,kDevice,1) && !calls[ShengAudioStopOutput]);
                now += 4096*500;
                gClk[PadAudioClkSpeaker] = (PadAudioClockEntry){2,1,2,now-4096*500,4096,now,1};
                assert(!GetZeroTimeStamp(NULL,kDevice,2,&sample,&host,&seed));
                assert(sample == 12*4096 && seed == 1000 && host == 1000+12*4096*500);
                assert(!StopIO(NULL,kDevice,2) && calls[ShengAudioStopOutput] == 1);
                assert(GetZeroTimeStamp(NULL,kDevice,2,&sample,&host,&seed) == kAudioHardwareNotRunningError);

                // 独立麦克风设备 kMicDevice 启动绝不触发 ShengAudioStartOutput
                assert(StartIO(NULL,kMicDevice,10) == kAudioHardwareNotRunningError);
                assert(!gMicIoUsers && !calls[ShengAudioStartInput]);
                int16_t input[2];
                gIn = input;
                assert(!isActive(kInStream) && isActive(kOutStream));
                assert(setActive(kInStream,1,1) == kAudioHardwareBadPropertySizeError);
                assert(!setActive(kOutStream,4,1) && !isActive(kInStream));
                const int spkBeforeMic = calls[ShengAudioStartOutput];
                assert(!StartIO(NULL,kMicDevice,10));
                assert(calls[ShengAudioStartOutput] == spkBeforeMic);
                assert(!calls[ShengAudioStartInput]); // kInStream 尚未激活
                control.state = 0;
                assert(!setActive(kInStream,4,1) && isActive(kInStream));
                assert(!calls[ShengAudioStartInput]);
                control.state = ShengAudioInputReady;
                attachMic();
                assert(gInputStarted && calls[ShengAudioStartInput] == 1);
                assert(calls[ShengAudioStartOutput] == spkBeforeMic);

                // 扬声器中途启停不得影响独立麦克风时钟槽 PadAudioClkMic
                uint64_t micSeed0 = 0, micHost0 = 0, micHost1 = 0;
                double micSample0 = 0, micSample1 = 0;
                now += 4096*500;
                assert(!GetZeroTimeStamp(NULL,kMicDevice,10,&micSample0,&micHost0,&micSeed0));
                assert(micSample0 == 4096);
                assert(!StartIO(NULL,kDevice,11));
                assert(!StopIO(NULL,kDevice,11));
                now += 4096*500;
                assert(!GetZeroTimeStamp(NULL,kMicDevice,10,&micSample1,&micHost1,&seed));
                assert(seed == micSeed0 && micSample1 == 8192 && micHost1 > micHost0);

                assert(!setActive(kInStream,4,0) && !isActive(kInStream) && !gInputStarted);
                assert(calls[ShengAudioStopInput] == 1);
                assert(!setActive(kInStream,4,1) && gInputStarted && calls[ShengAudioStartInput] == 2);
                assert(!StopIO(NULL,kMicDevice,10) && calls[ShengAudioStopInput] == 2 && !gInputStarted);
                assert(GetZeroTimeStamp(NULL,kMicDevice,10,&micSample1,&micHost1,&seed) == kAudioHardwareNotRunningError);
                return 0;
            }
        """, *flags)

    @unittest.skipUnless(CXX, "C++ compiler required")
    def test_kernel_dma_publisher_uses_current_epoch_and_recovers_after_gap(self):
        src = (ROOT / "package/PadAudio.cpp").read_text(encoding="utf-8")
        state = src[src.index("    struct OutStreamSync {"):src.index("    uint32_t token = 100")]
        methods = src[src.index("void clkStartSession("):src.index("// Perceptual mid/low-volume")]
        code = r"""
            #include <cassert>
            #include "PadAudioClock.h"
            enum { PadAudioClkSpeaker = 0, PadAudioClkCount = 3 };
            struct Control { uint64_t ticks_per_frame_q32 = 500ull << 32; } control;
            PadAudioClockEntry clocks[PadAudioClkCount]{};
            struct AudioState {
                Control *ctl = &control;
                PadAudioClockEntry *clk = clocks;
                unsigned resyncs = 0;
                int lock = 0;
        """ + state + r"""
            } gAudio;
            uint64_t now = 1000;
            uint64_t mach_absolute_time() { return now; }
            uint64_t framesSinceAt(uint64_t a, uint64_t b) { return (b-a)/500; }
            void IOLockLock(int) {}
            void IOLockUnlock(int) {}
        """ + methods + r"""
            int main() {
                auto &st = gAudio.outSync[0];
                clkStartSession(0);
                resetOutStreamSync(0,false);
                onOutputDmaTick(0,3840,now+3840*500);
                assert(!clocks[0].active);
                onOutputDmaTick(0,4320,now+4320*500);
                auto first = padAudioDmaStamp(clocks,now);
                assert(first.sample == 4096 && first.host == now+4096*500);
                onOutputDmaTick(0,8640,now+8640*500+240000);
                auto second = padAudioDmaStamp(clocks,now);
                assert(second.sample == 8192 && second.host > first.host);
                assert(second.host <= now+8192*500+4096);
                st.dmaLatched = true;
                noteWriteDonePacing(0,second.host);
                noteWriteDonePacing(0,second.host+8192*500);
                assert(!st.dmaLatched && !st.prevDmaHost && gAudio.resyncs == 1);
                now = second.host+9000*500;
                clkStartSession(0);
                onOutputDmaTick(0,17000,now+1000);
                assert(!clocks[0].active && !clocks[0].wrap_count);
                resetOutStreamSync(0,true);
                onOutputDmaTick(0,4000,now+4000*500);
                onOutputDmaTick(0,4480,now+4480*500);
                assert(padAudioDmaStamp(clocks,now).sample == 4096 && clocks[0].seed == 2);
                return 0;
            }
        """
        self.run_cpp(code)

    @unittest.skipUnless(CXX, "C++ compiler required")
    def test_lost_speaker_completions_and_external_ring_relatch(self):
        src = (ROOT / "package/PadAudio.cpp").read_text(encoding="utf-8")
        state = src[src.index("    struct OutStreamSync {"):src.index("    int64_t baseLead")]
        latch = src[src.index("void latchOutput("):src.index("// Expands 480 stereo")]
        # Substitute the DSP write, then exercise the actual submission accounting,
        # watchdog, completion filter and all three output pumps.
        speaker = src[src.index("    gAudio.sentPeriods ="):src.index("// Track STOP by subgraph")]
        dp = src[src.index("void pumpDpOutput()"):src.index("bool stopDpOutput()")]
        hph = src[src.index("void pumpHphOutput()"):src.index("bool setHphCodecPower(")]
        self.run_cpp(r"""
            #include <cassert>
            #include <cstdint>
            #include <cstring>
            enum { PadAudioClkSpeaker, PadAudioClkDp, PadAudioClkHph, PadAudioClkCount };
            enum { ShengAudioOutputRunning=1, PadAudioDpRunning=2, PadAudioHphRunning=4 };
            constexpr unsigned kRate=48000, kSlots=8, kInFlight=4, kRingFrames=65536;
            constexpr unsigned PAD_AUDIO_OUT_READ_LAG_INIT=1440, kPeriodFrames=480;
            struct AudioState {
                alignas(4) int16_t out[2*kRingFrames], dpOut[2*kRingFrames], hphOut[2*kRingFrames];
                int32_t *outQ28 = nullptr;
                unsigned resyncs=0, sentPeriods=0, dpInFlight=0, hphInFlight=0;
                uint64_t dpNext=0, hphNext=0;
                bool dpRunning=true, hphRunning=true, dpFault=false;
        """ + state + r"""
            } gAudio;
            uint64_t now=1000;
            bool fail=false;
            uint64_t mach_absolute_time() { return now; }
            uint64_t framesSinceAt(uint64_t a, uint64_t b) { return b > a ? (b-a)/500 : 0; }
            void resetOutStreamSync(unsigned, bool) { assert(false); }
            void onOutputDmaTick(unsigned, uint64_t, uint64_t) {}
            bool submitDpPeriod(uint64_t, uint64_t, bool, bool, bool) { return false; }
            bool submitHphPeriod(uint64_t, uint64_t, bool, bool, bool) { return false; }
        """ + latch + r"""
            bool submitSpeakerPeriod(uint64_t seqId, uint64_t, bool, bool, bool) {
                const auto slot = seqId % kSlots;
                assert(!gAudio.speakerPending[slot]);
                if (fail) return false;
        """ + speaker + dp + hph + r"""
            int main() {
                auto &st = gAudio.outSync[PadAudioClkSpeaker];
                st.activeAnchor = st.lastPubHost = now;
                gAudio.running = true;
                gAudio.want = ShengAudioOutputRunning | PadAudioDpRunning | PadAudioHphRunning;
                serviceSpeakerOutput();
                assert(gAudio.inFlight == 4 && gAudio.next == 4 && gAudio.lastSpeakerSubmitHost == now);
                now += 24000*500-1;
                serviceSpeakerOutput();
                assert(!gAudio.resyncs && gAudio.next == 4);
                ++now;
                serviceSpeakerOutput();
                assert(gAudio.resyncs == 1 && gAudio.inFlight == 4 && gAudio.next == 8);
                assert(st.activeAnchor == 1000 && st.lastPubHost == 1000 && !st.dmaLatched);
                assert(completeSpeakerPeriod(4) && !completeSpeakerPeriod(4));
                st.lastWriteDoneHost = now;
                pumpSpeakerOutput(); // token 8 now owns token 0's slot
                assert(st.dmaLatched && !st.fadeInPending && st.readFrame == 24000-1440+480);
                assert(!completeSpeakerPeriod(0) && gAudio.inFlight == 4);
                now += 23000*500;
                assert(completeSpeakerPeriod(5));
                st.lastWriteDoneHost = now;
                fail = true;
                pumpSpeakerOutput();
                now += 1000*500;
                serviceSpeakerOutput();
                assert(gAudio.inFlight == 3 && gAudio.resyncs == 1);
                now += 23000*500;
                serviceSpeakerOutput();
                assert(!gAudio.inFlight && !st.dmaLatched && !st.prevDmaHost && st.fadeInPending);
                fail = false;
                serviceSpeakerOutput();
                assert(gAudio.inFlight == 4 && gAudio.resyncs == 2 && gAudio.lastSpeakerSubmitHost == now);
                for (unsigned i=PadAudioClkDp; i<=PadAudioClkHph; ++i) {
                    auto &ext = gAudio.outSync[i];
                    auto ring = i == PadAudioClkDp ? gAudio.dpOut : gAudio.hphOut;
                    memset(ring, 1, sizeof(gAudio.dpOut));
                    ext.activeAnchor = 1000;
                    ext.readFrame = kRingFrames-3;
                    now = 1000+(kRingFrames+2+PAD_AUDIO_OUT_READ_LAG_INIT)*500;
                    if (i == PadAudioClkDp) pumpDpOutput(); else pumpHphOutput();
                    assert(ext.dmaLatched && ext.readFrame == kRingFrames+2);
                    for (unsigned j=0; j<2*kRingFrames; ++j)
                        assert((ring[j] == 0) == (j < 4 || j >= 2*(kRingFrames-3)));
                }
            }
        """)

    def test_audio_dsp_auto_spin_premute_silence_and_mic_12db_gain(self):
        harness = r"""
            #include <assert.h>
            #include <stdint.h>
            #include <stdlib.h>
            #include <string.h>
            #include "PadAudioDsp.h"
            int main(void) {
                PadAudioDsp dsp;
                pad_audio_dsp_init(&dsp);
                assert(dsp.params.spin_deg == -1);
                PadAudioDspParams p = dsp.params;
                p.preset = PAD_DSP_PRESET_CINEMA;
                pad_audio_dsp_set_params(&dsp, &p);
                assert(dsp.params.spin_deg == -1);

                int32_t in_q28[480 * 2];
                int32_t out_tdm[480 * 8];
                for (int i = 0; i < 480; ++i) {
                    in_q28[2 * i] = (1 << 26);
                    in_q28[2 * i + 1] = -(1 << 26);
                }
                /* 预静音状态下首次播放不得漏出任何非零采样 */
                PadAudioDspRuntime rt = { 1000u, 0, 1u, 500u, 1u, 90 };
                pad_audio_dsp_process_speaker(&dsp, in_q28, out_tdm, 480u, &rt, 1, 0);
                for (int i = 0; i < 480 * 8; ++i) {
                    assert(out_tdm[i] == 0);
                }
                /* 音量归零（如左右声道同时归零折算）首次播放同样保持全零 */
                pad_audio_dsp_reset_filters(&dsp);
                rt.mute = 0u;
                rt.volume_milli = 0u;
                pad_audio_dsp_process_speaker(&dsp, in_q28, out_tdm, 480u, &rt, 1, 0);
                for (int i = 0; i < 480 * 8; ++i) {
                    assert(out_tdm[i] == 0);
                }
                /* 麦克风预静音首帧全零；+12 dB (in_gain_milli=1000) 相对 0 dB (500) 接近 4x 不饱和在 +6 dB */
                int16_t mic[480 * 2];
                for (int i = 0; i < 480; ++i) {
                    mic[2 * i] = 1000;
                    mic[2 * i + 1] = -1000;
                }
                pad_audio_dsp_process_mic(&dsp, mic, 480u, &rt);
                for (int i = 0; i < 480 * 2; ++i) {
                    assert(mic[i] == 0);
                }
                p.mic_hpf = 0;
                p.mic_ns = 0;
                pad_audio_dsp_set_params(&dsp, &p);
                pad_audio_dsp_reset_filters(&dsp);
                for (int i = 0; i < 480; ++i) {
                    mic[2 * i] = 2000;
                    mic[2 * i + 1] = 2000;
                }
                rt.in_mute = 0u;
                rt.in_gain_milli = 500u;
                pad_audio_dsp_process_mic(&dsp, mic, 480u, &rt);
                int32_t ref_0db = abs((int)mic[200]);
                pad_audio_dsp_reset_filters(&dsp);
                for (int i = 0; i < 480; ++i) {
                    mic[2 * i] = 2000;
                    mic[2 * i + 1] = 2000;
                }
                rt.in_gain_milli = 1000u;
                pad_audio_dsp_process_mic(&dsp, mic, 480u, &rt);
                int32_t boost_12db = abs((int)mic[200]);
                assert(ref_0db >= 1900 && ref_0db <= 2100);
                assert(boost_12db >= 7500 && boost_12db <= 8200);
                /* 扬声器持续运行期间，麦克风独立停录->预静音->重启采集（仅调 reset_mic）首周期必须全零 */
                pad_audio_dsp_reset_mic(&dsp);
                for (int i = 0; i < 480; ++i) {
                    mic[2 * i] = 4000;
                    mic[2 * i + 1] = -4000;
                }
                rt.in_mute = 1u;
                rt.in_gain_milli = 500u;
                pad_audio_dsp_process_mic(&dsp, mic, 480u, &rt);
                for (int i = 0; i < 480 * 2; ++i) {
                    assert(mic[i] == 0);
                }
                return 0;
            }
        """
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "dsp_test"
            src = Path(tmp) / "dsp_test.c"
            src.write_text(harness, encoding="utf-8")
            subprocess.run([CC, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2",
                            "-I", ROOT / "package", src, ROOT / "package/PadAudioDsp.c", "-o", exe],
                           check=True)
            subprocess.run([exe], check=True, timeout=5)

    def run_cpp(self, code):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "publisher"
            subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                            "-I", ROOT / "package", "-x", "c++", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=5)
