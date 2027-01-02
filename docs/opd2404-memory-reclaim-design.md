<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# OPD2404 保留物理内存回收设计方案与实机验收记录

- **目标机型与仓库基线**：OnePlus Pad Pro (`OPD2404` / `SM8650`，原生 16 KiB macOS 27.3 `26C62`，当前代码基线 `dev` @ `e34539e`)。
  - **12 GiB SKU 实机基线与现状**：回收关闭基线 `hw.memsize == hw.memsize_usable == 11,237,015,552 B`（`10,716.45 MiB` / `10.465 GiB`）；在 12 GiB 实机上已通过 8 路全开实验验证（`opd2404-reclaim-mask=0xff opd2404-reclaim-rw=1`），实测净增 **`+1,027.44 MiB`**（`12,314,361,856 B` / `11.469 GiB`），并完成 8 GiB 不可压缩内存压测、后摄实时开流与 386.5 秒 S2idle M3b D4 深睡睡醒闭环（详见第 9–10 节）。
  - **跨 SKU 适用边界**：**目前仅 12 GiB SKU 完成实机功能验证**；8 / 16 GiB 尚未实机验证；**24 GiB SKU 暂未验证/未支持**——上游 `DarwinBoot.c`（`DarwinDynamicHighWindowSize(..., 0x400000000ULL, ...)`）当前仍将自动高址窗口上限硬钳制在 16 GiB（[darwinboot-opd2404-window.patch](../firmware/patches/darwinboot-opd2404-window.patch) 仅放宽了解析器上限至 30 GiB），超出 `gPhysBase` 的高址尾段会被 XNU `arm_vm_outside_init()` 跳过，24 GiB 需另案统一自动窗口上限或验证 `window-auto=0`。
- **当前实现路线与文档口径说明**：
  - **现行落地路线（XNU 侧受控接管，见第 9–10 节）**：当前仓库实际合入的是 **XNU `ml_adopt_outside_memory()` 接管路径**（[opd2404-memory-reclaim.patch](../patches/xnu/opd2404-memory-reclaim.patch) + [KernelSupport.c](../package/KernelSupport.c) + [PadMemoryReclaim.h](../package/PadMemoryReclaim.h)）配合 13 条 / `208 B` 的 `/chosen/darwinboot-memory-outside-kept` 内核硬防火墙（[board.toml](../board.toml)）。
  - **历史方案快照说明**：下文 **第 1–8 节**为早期 UEFI `DarwinBoot` 交接期方案设计及 Codex 首轮审查的历史快照；[PadMemoryReclaim.h](../package/PadMemoryReclaim.h) 中保留的 EFI 原始表校验与最终 `outside` 表过滤辅助函数（`pad_reclaim_validate_raw_reserved`、`pad_reclaim_filter_outside_table`）当前**仅在主机端单元测试（[pad_memory_reclaim.c](../tests/pad_memory_reclaim.c)）中使用，未接入实机 `DarwinBoot` EBS 循环**，不作为 EFI 集成验收证据。
- **默认启用策略与安全熔断边界**：
  - 仓库源码**默认开启 8 路保留内存回收（`0xff`，`+1,027.44 MiB`）与启动期抽样物理读写校验（`rw=1`）**（`PAD_ENABLE_STAGE2_MPSS_RECLAIM=1`、`PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM=1`、`PAD_ENABLE_EXTENDED_RECLAIM_MASK=1`，仍允许构建期显式传 `0` 按位锁定）；用户无需修改 `unixnu.toml` 即可开箱受益；
  - 支持 **`opd2404-reclaim-mask=0` 一键关闭回收**（零额外映射快速返回）及 `opd2404-reclaim-rw=0` 关闭抽样校验；同时保留全路径硬熔断（`PREV` 槽自动禁用 `reason=7`、缺少或残缺 13 条 `kept` 表 `reason=8`、非 Direct-UFS `reason=6`、`audio-pa` / `opd2404-blackbox-pa` `reason=4`、`memory-outside=0` / 互斥旧开关 `reason=5`、畸形 FDT `reason=9`）；
  - 正式发布包审计（[installer/prebuilt.py](../installer/prebuilt.py)）持续**严格禁止** `audio-pa`、`opd2404-blackbox-pa` 并校验 13 条 `darwinboot-memory-outside-kept`；对 `opd2404-reclaim-*` 允许省略（默认开启）、允许显式 `0`（一键关闭）及合法掩码/模式值（拒绝越界或畸形值）；
  - 现行固定硬保护表为 **13 条 / `208 B` / 合计 `366.125 MiB`**（16 KiB 对齐、升序、互不重叠，SHA-256 `5aa9fa0f092777366f21ee29fd57b3a663035d695fa54e259af44e2b9aec0e70`），与实机 19 段现存 `outside` 区间零重叠。
  - **剩余未验证边界**：同一构建下手动/自动 `PREV` 选槽（`reclaim_reason=7`）配对实测、跨 SKU（8 / 16 / 24 GiB）与非 Direct-UFS 边界、多日长稳与专项安全评估仍待后续补齐（遇到任意异常可通过 `opd2404-reclaim-mask=0` 一键回退或由 `PREV` 槽自动熔断兜底）。

### 实机只读基线摘要（2027-01-02，未开启回收前）
- 高址主窗口 `0x880000000..0xB00000000`（`10,240 MiB`）扣除 2 段 ABL 空洞 `0x8AF900000+7 MiB`、`0x8B7F00000+129 MiB`（共 `136 MiB`）= `10,104 MiB`。
- 低址 `darwinboot-memory-outside` 上报 19 段 `612.515625 MiB`，16 KiB 向内对齐后有效 18 段 `39,197` 页（`612.453125 MiB`），XNU 拒收 `0` 页；`outside-bs`（UEFI FD/Stack/FV + `DXE_Heap`）与 `PadRam06`（`0xD7C00000+4 MiB`）均已回收。
- `PadA750SlabPool` 常驻 `1,536 MiB`（`768 × 2 MiB`），开机 46 分钟实测 `BoLiveMiB = 1,219 MiB`、`BoPeakMiB = 1,803 MiB`，说明不宜靠大幅砍 GPU 池腾内存，物理内存回收是真实净收益来源。

---

> **历史方案快照声明（第 1–8 节）**：以下第 1–8 节记录早期基于 UEFI `DarwinBoot` 交接期 + `PadProbeResetDxe` 采样的设计论证与 Codex 首轮审查结论，供追溯参考。当前仓库实际落地的方案已收敛为 **XNU 侧受控接管（[opd2404-memory-reclaim.patch](../patches/xnu/opd2404-memory-reclaim.patch) + [KernelSupport.c](../package/KernelSupport.c)）+ 13 条 / `208 B` 硬保护表**，现行实现细节与实机验收见第 9–10 节；`PadMemoryReclaim.h` 中的 EFI 辅助函数当前仅在主机端单元测试中使用。

## 1. 第一性原理架构选型：为什么不静态切分 `MemoryMapLib.c`（历史 UEFI 方案快照）

| 对比维度 | 备选方案 A：静态切分 `MemoryMapLib.c` + 依赖 `MapBoardEntryFdtRam()` 动态映射 | **推荐方案 B：`MemoryMapLib.c` 保持原样 + `DarwinBoot` 交接期受控释放 + ADT 内核硬防火墙** |
|---|---|---|
| **SEC/PEI 早期 MMU 安全** | **有风险**：在 `MemoryMapLib.c` 挖空 `0xAC000000..0xB6000000` 后，若 ColorOS OTA 增大 `vendor_boot + init_boot` ramdisk 将 Entry FDT (`x0`) 挤至 `0xB6000000` 以下，`MapBoardEntryFdtRam()` 读 `FdtCheckHeader()` 前即触发 Translation Fault | **零风险**：整段 `0xA8000000..0xB8000000` 在整个 UEFI 生命周期保持 `Reserv` + `WRITE_BACK_XN` 映射，Entry FDT 与 `PAYLOAD_DISK` 漂移至任意位置均可读 |
| **UEFI 分配器污染风险** | **有风险**：`MapBoardEntryFdtRam()` 在 `ReadyToBoot` 触发，早于 UniXNU 菜单、`Fat.efi` 读内核、`StartChargerAdsp()`（`PILDxe`）及 `PadBootBridgeRecordDarwinAttempt()`；且现有 `MapBoardEntryFdtRam()` 未排除 `linux,initrd-*` | **零污染**：仅操作 `DarwinBoot` 私有 `Map` 副本与最终 `darwinboot-memory-outside` 输出表，绝不修改 UEFI 实时 GCD/内存池 |
| **`PAD_RAMDISK_ONLY` 兼容** | **冲突**：[PadInitrdDxe.c](../firmware/Platforms/OnePlus/caihongPkg/Drivers/PadInitrdDxe/PadInitrdDxe.c#L110) 强依赖按名查找 `"Kernel"` 且 `initrd` 完整落入其中 | **完全隔离**：`"Kernel"` 保持 256 MiB 原样；回收逻辑仅在 Direct-UFS 固件启用，`PAD_RAMDISK_ONLY` 编译期硬禁用 |
| **零重刷回退（含 `PREV` 槽）** | **不支持**：切分写死在 `boot.img`（UEFI），故障需重刷 `boot` 分区 | **原生支持**：默认关闭（`0`），由 `unixnu.toml` boot-arg 控制；且 `UsedPrev == TRUE` 时**代码强制关停全部回收**（弥补 `PREV` 仅换 `KernelPath` 沿用 `BootArgs` 的缺口） |
| **XNU 页表与元数据开销** | 低（复用已有 `0x80000000..0x100000000` outside 跨度） | **极低（< 1 MiB / 160 MiB）**：XNU 上游 `window-outside-memory-adoption.patch`（含 `#if __ARM_16K_PG__` 32 MiB twig 路径，见 [patches/xnu/series](../patches/xnu/series#L3-L6)；旧 `opd2404-outside-ram-virtual-range.patch` 已不在当前 series 中）已为 `[0x80000000, 0x100000000)` 分配了 `pp_attr_table`/`pv_head_table`/`vm_outside_valid`；新增接管仅需 `pmap_expand()` L3 叶子页表（约 `80 KiB`）与 `vm_page_create_canonical()` 的 `struct vm_page` zone 元数据（约 `500 KiB`），净回收率 > 99.5% |
| **主机离线单元测试** | 难（耦合 EDK2 `gDS`/`MapMemoryRegion`） | **极易**：纯 C 头文件 `PadMemoryReclaim.h` 可在主机端直接编译运行全量单元与对抗回归测试 |

**总体分层决策**：保留**方案 B**，严格按以下顺序分阶段放行：
1. **阶段 0（当前唯一推荐先上真机）**：[PadProbeResetDxe.c](../firmware/Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.c) 纯只读取证，0 字节内存变动。
2. **纵深防御（ADT 内核侧硬防火墙）**：完善 [board.toml](../board.toml)、[pad_adt_identity.py](../scripts/pad_adt_identity.py)、[build_pad_release.py](../scripts/build_pad_release.py)、[prebuilt.py](../installer/prebuilt.py)，全量覆盖所有固定低址物理内存与 `audio-pa` / `opd2404-blackbox-pa` 防护。
3. **阶段 1（Stage 0 证实 ABL 授权后再启）**：`PadMemoryReclaim.h` + `darwinboot-opd2404-memory-reclaim.patch`，仅开放 Direct-UFS 下的 `Kernel` 中段 `160 MiB`（Stage 2 `MPSS` 与 Stage 3 `Kernel` 前段默认编译期锁定关闭）。

---

## 2. 全链路启动时序、术语边界与硬件不变量

### 2.1 术语与上游机制精确定义（消除歧义）
- **`Inputs[DARWIN_INPUT_PAYLOAD_DISK]`**：由 Entry FDT `/chosen/linux,initrd-start..end` 定位（在 Direct-UFS 模式下是 ABL 加载的 Android `vendor_boot`+`init_boot` ramdisk，实机为 `0xB6C1C000+0x13E3600`）。
- **`Inputs[DARWIN_INPUT_INITRD]`**：由 `Request->Ramdisk` 传入的引导器 pool 缓冲（Direct-UFS 模式下为 `0`）。
- **`DARWIN_INPUT_VERIFIED`**：在 `DarwinBoot.c` 中表示**已通过 UEFI `BlockIo` 首尾扇区读取比对（`PAYLOAD_DISK`）或调用方内存归属确认（`INITRD`）**，**不是**密码学签名校验。Direct-UFS 下因为 `Request->Volume` 是 UFS FAT 分区而非该内存盘，`PAYLOAD_DISK` 仅置 `LOCATED (state=1)`、不置 `VERIFIED`。
- **上游 `CollectUnreleasedInputs()` 缺陷边界**：`DarwinBoot.c` 按 `ReleasePayloadDiskOutside && Verified`（意图位）而非 `DarwinReleaseOutsidePayload()` 是否真正成功来决定是否把 `PAYLOAD_DISK` 移出 `InputEx`；此外 `outside-unused-pil=1`、`outside-splash-tail=1` 与默认开启的 `outside-bs`（`EfiBootServicesCode/Data`、`EfiLoaderCode/Data`、`EfiConventionalMemory`）都能**独立于** `PadMemoryReclaim` 向 `darwinboot-memory-outside` 注入区间。因此必须在 **`darwinboot-memory-outside` 最终输出表上实施统一禁区过滤**（见 5.4 节）。

### 2.2 精确执行时序（生产宏：`PAD_DESKTOP_RELEASE=1, PAD_UFS_BOOT=1, PAD_PROBE_RESET=1, PAD_PROBE_HANDOFF_WATCHDOG=1, PAD_CHARGER_ADSP=1, PAD_KEEP_FIRMWARE_DISPLAY=1, PAD_PROBE_UFS_FAT=1, PAD_CAPTURED_RAM=0, PAD_RAMDISK_ONLY=0`）

```text
1. ABL 装载 boot_a (0xA8000000..~0xAA800070)、Entry FDT (0xB6A1B000+0x1142EF)、Android ramdisk (0xB6C1C000+0x13E3600)
   ↓
2. Stage 0 -> BootShim -> SecMain (mu-entry-fdt.patch):
   - 保存 x0 (Entry FDT PA) 到 gSiliciumEntryArgHobGuid
   - 按 MemoryMapLib.c 建立初始 MMU/GCD：Kernel 256 MiB = Reserv/WRITE_BACK_XN，DXE_Heap = Conv
   ↓
3. 高通 32 位 DXE 与 RuntimeServices 驱动在 DXE_Heap 完成初始化
   ↓
4. ReadyToBoot -> PadProbeResetDxe::ReportGop() -> MapBoardEntryFdtRam():
   - 按 Entry FDT 动态映射 13 段 Conv RAM（低址 9 段 160.125 MiB + 高址 4 段 10,104 MiB = 0x281820000）
   ↓
5. UniXNU 引导菜单 -> DarwinBoot::Boot() -> BootSlot(..., UsedPrev, &ReachedHandoff):
   - 读 kernel.macho / .adt / .trustcache / .gpuaddon / .vroot；分配高址 Window Head
   - LocateFirmwareFdt() + LocateInputs()
   - [新增 Step A] 先校验：Direct-UFS、!UsedPrev、boot-arg 开启、无冲突开关、ADT 含完整 darwinboot-memory-outside-kept；
     仅在确实开启回收时，于 EBS 循环前分配 PAD_RECLAIM_SCRATCH (6,656 B)，求得 CandidateRanges[16] 后立即 FreePool
   - [新增 Step B] 预览轮：记录 RawMapSize -> 严格校验原始表并原子批量注入 -> DarwinOutsideRangesEx()
     -> 统一最终表过滤（受控域禁区减去本轮批准集 + 全部硬保护/FDT/Inputs/GOP）-> DEBUG 落入 AdvancedLogger
   ↓
6. Watchdog->Prepare() (PadProbeResetDxe::PrepareWatchedHandoff()):
   - StartChargerAdsp() -> PILDxe->ProcessPilImageExt(L"FULL_ADSP")
   - DisarmWatchdog() (PAD_DESKTOP_RELEASE)
   - [Stage 0 扩展] LogEntryTreeMemory(): 只读转储 Entry FDT 与 post-StartChargerAdsp EFI MemoryMap，写完成标记
   - LogAppsSmmuStream(0x60) -> ReadPadUfsBoot() -> SavePadUfsLog() 写入 \EFI\UniXNU\opd2404-uefi.log
   （注意：SavePadUfsLog 为 pre-PadBootBridgeRecordDarwinAttempt / pre-EBS 快照，不是最终 EBS 内存图）
   ↓
7. *ReachedHandoff = TRUE -> PadBootBridgeRecordDarwinAttempt(UsedPrev)（仅记账一次；此处之后失败不再同轮回退 PREV，靠下次重启 NVRAM 计数切 PREV）
   ↓
8. ExitBootServices 重试循环 (Attempt = 0..2) 【硬约束：循环内零堆分配、零 Print 分配】
   - GetMemoryMap() 取最新原始图（注：Attempt >= 1 若 GetMemoryMap 失败直接 CpuDeadLoop）
   - RawMapSize = MapSize
   - DarwinDescribeInputs()（在未修改固件表上判定 Inputs 类型）
   - [新增 Step C] 栈上零分配重放：
     (1) 在 [0, RawMapSize) 上严格复核每段 CandidateRanges[i] 为连续、无重叠、非 EFI_MEMORY_RUNTIME、属性合规的 EfiReservedMemoryType，得到本轮实际批准集 ApprovedRanges[]
     (2) 按剩余字节 / 实际 Stride 原子预检容量，不足则整批放弃（ApprovedCount = 0）
     (3) 注入合成 Conv -> DarwinOutsideRangesEx() 生成 outside 表
     (4) 对最终 outside 表执行统一禁区过滤（扣除全局硬保护 + FDT + Inputs + GOP + (受控域 \ ApprovedRanges)），核对实际净增与无覆写
   - DescribeWindow() 写高址排除表 -> ExitBootServices() -> FlushHandoffMemory()（仅高址）-> DarwinEnter()
   ↓
9. XNU arm_vm_outside_init()：读 darwinboot-memory-outside，再强制扣除 darwinboot-memory-outside-kept（最多保留前 64 段）
   ↓
10. XNU ml_adopt_outside_memory()：逐页映射 WB + ml_memory_probe() 读探测（首拒跳过该 run 余段）-> vm_page_create_canonical()
```

### 2.3 缓存维护与 `ml_memory_probe()` 安全边界
1. **`DarwinBoot` 不得对 `outside` 回收区调用 `DarwinFlush()`**：现有 `DXE_Heap`（456 MiB）和 `PadRam00..08`（160 MiB）均不冲刷，XNU 在重开 MMU+D-Cache 后才访问 `outside` 页；若在 `DarwinEnter` 前对潜在受 XPU 保护区做 `dc civac`，将绕过 XNU 的 `ml_memory_probe()` 直接硬挂死。Stage 1 区间在 UEFI 期间全程未写入，不存在 UEFI 脏行。
2. **`ml_memory_probe()` 不能替代 Stage 0 实采与写压测**：`ml_memory_probe()` 仅执行单条只读 `ldr xzr, [va]`，且 `sleh.c` 只吞同步外部中止（`PLAT_ERR_SRC_SYNC`）；它无法捕获 XPU **写保护**触发的异步 `SError`，也无法发现非 CPU DMA 主设备占用。

---

## 3. Stage 0 设计：纯只读 Entry FDT 与 EFI MemoryMap 采样

### 3.1 修改文件与宏作用域修复
- [PadProbeResetDxe.c](../firmware/Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.c)
- **编译宏作用域修复（Codex P1-1）**：当前 `ReadFdtCells()` 位于 `#if PAD_KEEP_FIRMWARE_DISPLAY || PAD_DESKTOP_RELEASE`（[PadProbeResetDxe.c](../firmware/Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.c#L1329-L1348)），而 `LogEntryTreeMemory()` 位于更宽的 `#if PAD_PROBE_HANDOFF_WATCHDOG == 1`（[L1998](../firmware/Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.c#L1998)）。必须将 `ReadFdtCells()` 提至 `#if PAD_KEEP_FIRMWARE_DISPLAY || PAD_DESKTOP_RELEASE || PAD_PROBE_HANDOFF_WATCHDOG == 1`，避免只开 watchdog 探针的变体编译失败。

### 3.2 `MapBoardEntryFdtRam()` 补充只读明细（Stage 0 零行为变化）
- 在 `MapMemoryRegion()` 成功路径补充逐段日志：`OPD2404 FDT RAM: +0x%lx + 0x%lx\n`。
- 同步记录以下现有映射器边界缺口（Stage 0 仅只读观测、不改现有映射行为；留作后续加固项）：
  - 现有 `MapBoardEntryFdtRam()` 跳过 `reusable` 节点、忽略无 `reg` 的动态占位节点、未排除 `/chosen/linux,initrd-*`、未检查 `/memory` 的 `status` 与 `reg` 长度余数。Stage 0 日志将把这些状态全部暴露出来，供 Stage 1 决策门核查。

### 3.3 扩展 `LogEntryTreeMemory()`（纯只读 + 完整异常暴露 + 截断自检）
在保留原有 `OPD2404 entry memory: FDT=...` 行格式兼容的基础上，追加 5 段有界只读采样：

1. **`/memreserve/` 全量采样**：将现有硬上限从 `16` 提至 `64`，超出打印 `OPD2404 entry reserve: truncated total=%d`。
2. **`/chosen` initrd 双端完整校验**：分别读取 `linux,initrd-start`、`linux,initrd-end` 的存在性、宽度（4/8 B）与值，显式区分「双端有效 / 缺单端 / 长度非法 / `end <= start`」：
   `OPD2404 entry initrd: has=%u/%u len=%d/%d 0x%lx..0x%lx\n`
3. **`/memory` 全部节点**：检查 `status`（若非缺省/`okay` 则标明）、检查 `RootAddrCells`/`RootSizeCells` ∈ `{1, 2}` 及 `PropLen % StrideBytes == 0`（若有余数打印 `malformed_rem` 告警），上限 32 条 tuple：
   `OPD2404 entry mem[%u]: %a st=%a 0x%lx+0x%lx\n`
4. **`/reserved-memory` 全量解析**：
   - 先检查父节点 `/reserved-memory` 是否存在非空 `ranges`（若存在非空 `ranges` 即地址非恒等映射，必须打印告警并作为 Stage 1 拒绝条件）。
   - 遍历全部直接子节点（节点上限 `256`，总 tuple 输出上限 `384`，超限置 `Truncated = TRUE`）：
     - 输出紧凑标志 `fl=DRN`（`D`=disabled、`R`=reusable、`N`=no-map）及异常状态标记（`status` 既非缺省也非 `okay`/`disabled` 时标 `st=?`）。
     - 有 `reg` 且 `PropLen % StrideBytes == 0`：逐 tuple 打印 `OPD2404 entry rsv: %a 0x%lx+0x%lx fl=%c%c%c\n`；长度非整数倍时打印 `OPD2404 entry rsv-badreg: %a len=%d stride=%d\n`。
     - 无 `reg` 但有 `size`（动态 CMA/保留池）：打印 `size` 及 `alloc-ranges`（如有）：`OPD2404 entry rsv-dyn: %a size=0x%lx alloc=0x%lx+0x%lx fl=%c%c%c\n`。
5. **独立有界 EFI MemoryMap 快照（post-`StartChargerAdsp()`）**：
   - 在 `LogEntryTreeMemory()` 内独立执行有界 `gBS->GetMemoryMap()` 重试循环（最多 `8` 次，每次分配 `Size + 16 * Stride` 或 `Size + 1024`，校验 `Stride >= sizeof(EFI_MEMORY_DESCRIPTOR)` 与 `MapSize % Stride == 0`，所有退出路径保证 `FreePool`）。
   - 逐条输出 `< 0x100000000` 及 `>= 0x100000000` 描述符（上限 `256` 条，超限记 `Truncated`）：
     `OPD2404 efi-map[%u]: 0x%lx+0x%lx t=%u a=0x%lx\n`
6. **尾部完成标记与日志截断防护（Codex P1-1）**：
   - `SavePadUfsLog()`（[PadProbeResetDxe.c](../firmware/Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.c#L1908-L1937)）存在三点事实限制：
     1. 写满 `256 KiB` 时仅停止继续写入、**仍返回 `TRUE`**（前缀成功即报成功）；
     2. 引导期间 `ReadPadUfsBoot()` 会被调用多次并删旧重写 `opd2404-uefi.log`；
     3. `PcdAdvancedLoggerPages = 256`（1 MiB）不保证无覆盖或永不截断。
   - **防护设计**：
     - 在 `LogEntryTreeMemory()` 最末输出强完成标记：`OPD2404 entry dump: complete=1 mem=%u rsv=%u efi=%u trunc=%u\n`。
     - 同时在 `SavePadUfsLog()` 中统计未写入的剩余字节数（若因 `256 KiB` 上限提前终止，在日志末尾保留 `128 B` 写 `[TRUNCATED]\n` 标记或通过返回诊断计数记录）。
     - **Stage 0 验收硬门禁**：拉回 `opd2404-uefi.log` 后，必须看到 `OPD2404 entry dump: complete=1 ... trunc=0` 且无 `[TRUNCATED]`，才认可本次采集完整有效；同时知悉该文件为 `pre-PadBootBridgeRecordDarwinAttempt / pre-EBS` 快照，最终 XNU 实收结果始终以进入 macOS 后 `/device-tree/chosen` 核对为准。

---

## 4. 内核侧硬防火墙与正式包合规设计

### 4.1 全仓固定低址物理内存与可重定位 boot-arg 审计（已补齐 SMEM / AOP / blackbox / 固件保留区）

除上次审计出的 `PadAudio`/`PadFastRpc`/`ZAP`/`Iris33`/`Display_Reserved`/`UEFI_Log` 外，结合 Codex 交叉复核，核实以下**必选**物理地址与写入路径：
- **`SMEM`（`0x81D00000 + 0x200000`，2 MiB）**：被 [PadSleep.cpp](../package/PadSleep.cpp#L773)、[PadPmicGlink.cpp](../package/PadPmicGlink.cpp#L62)（[L1696](../package/PadPmicGlink.cpp#L1696)）、[PadChargerLink.cpp](../package/PadChargerLink.cpp#L12-L16) 直接物理映射，**必须纳入双表**。
- **`AOP / cmd-db`（`0x81C00000 + 0xA0000`）**：[PadCpuFreq.cpp](../package/PadCpuFreq.cpp#L117) 直接映射 `0x81C60000`，**必选纳入双表**。
- **`opd2404-blackbox-pa`（[KernelSupport.c](../package/KernelSupport.c#L1874-L1898), [L1926-L1933](../package/KernelSupport.c#L1926-L1933), [L2568](../package/KernelSupport.c#L2568)）**：XNU 启动时通过 `ml_io_map(pa, 0x1000)` 映射任意 4 KiB 对齐物理地址，**立即清零 `magic` 并在崩溃时写回**；与 [PadAudio.cpp](../package/PadAudio.cpp#L495-L503) 的 `audio-pa` 同属任意物理地址覆写入口。
  - **统一禁令**：在 `DarwinBoot` 中，**只要命令行出现 `audio-pa=` 或 `opd2404-blackbox-pa=`，立即熔断禁用全部回收模式（Kernel 与 MPSS 全关）**；并在 [installer/prebuilt.py](../installer/prebuilt.py#L692-L721) `audit_kernel_args()` 中将 `audio-pa`、`opd2404-blackbox-pa` 加入正式发布包禁止覆盖列表（未验收阶段同步禁止在正式发布配置中开启非零 `opd2404-reclaim-*`）。

### 4.2 双表一致的固定保护清单（现行 13 条 / 208 B，全部 16 KiB 对齐、升序、无重叠）

以下 **13 条合并区间（`208 B`，合计 `366.125 MiB`，SHA-256 `5aa9fa0f092777366f21ee29fd57b3a663035d695fa54e259af44e2b9aec0e70`）**同时写入（并由 [test_pad_memory_reclaim.py](../tests/test_pad_memory_reclaim.py) 执行 C 头文件 ↔ `board.toml` ↔ ADT 生成结果的逐字节相等与 SHA-256 断言）：
1. [board.toml](../board.toml) `[payload.adt]` `owned_memory_outside_reserved` -> `/chosen/darwinboot-memory-outside-kept`（XNU 侧硬防火墙，`13 × 16 = 208 B`；与实机 19 段现存 `outside` 区间零重叠，不会导致 XNU 64 段拆分溢出）；
2. [PadMemoryReclaim.h](../package/PadMemoryReclaim.h) 静态 `kPadFixedKeepouts[]`（求解器硬保护表）。

> **相较早期草稿的演进说明**：在实机 Stage 0 Entry FDT 与 8 路全开实测（含相机开流与 386.5 秒 S2idle D4 睡醒闭环）验证后，原草稿中合并锁定的 `RSRV0` (`0x816E0000+0x320000`)、`QDSS` (`0x82800000+0x2000000`)、`DBI_Dump` (`0xA6100000+0xF00000`) 以及 `TZApps` 自由段/`trust_ui_vm + oem_vm` (`0xE1BB0000..0xFC800000`) 已从静态硬保护表中拆出，交由 8 位受控掩码（bit 2/3/4/5/7，默认开启并支持 `opd2404-reclaim-mask=0` 一键关闭及编译宏传 `0` 锁定）按实时 FDT 条件管理；下表为当前仓库生效的 13 条精确硬保护表。

| 序号 | 物理区间 (`BASE:SIZE`) | 覆盖对象与源码依据 |
|---:|---|---|
| 1 | `0x80000000:0x01200000` | `HYP`（`gunyah_hyp` + `cpusys_vm`，[MemoryMapLib.c](../firmware/Platforms/OnePlus/caihongPkg/Library/MemoryMapLib/MemoryMapLib.c#L9)） |
| 2 | `0x81A00000:0x00200000` | `XBL_DT` + `XBL_Ramdump`（`RSRV0` `0x816E0000+0x320000` 交由受控掩码 bit 5 管理） |
| 3 | `0x81C00000:0x000F8000` | `AOP`/`cmd-db` + `PadReserved00` + `UEFI_Log`/Stage 0 mailbox + `PadReserved01`（向 16 KiB 上对齐至 `0x81CF8000`，精确止于现存 `PadRam00 0x81CF8000` 起址） |
| 4 | `0x81D00000:0x00220000` | `SMEM` (`0x81D00000+0x200000`) + `adsp_mhi_region` (`0x81F00000+0x20000`)，精确止于 `0x81F20000`（现存 `PadRam01` 起址） |
| 5 | `0x824A0000:0x00360000` | `PvmFw` + `global_sync` + `tz_stat`（`QDSS` `0x82800000+0x2000000` 交由受控掩码 bit 3 管理） |
| 6 | `0x84800000:0x00200000` | `qlink_logging_region`（精确止于 `PadRam02 0x84A00000` 起址） |
| 7 | `0x9B000000:0x08180000` | `PIL_Reserved` 非 MPSS 全部活跃子系统（`q6_mpss_dtb`、`ZAP 0x9B09A000`、`Iris33 0x9BB00000+8M`、`ADSP 0x9DE80000+`、`camera/cvp/cdsp`，止于 `PadRam03 0xA3180000`） |
| 8 | `0xA4F00000:0x00008000` | `device_info_mem` (`PadReserved14`，止于 `PadRam04 0xA4F08000`；`DBI_Dump` `0xA6100000+0xF00000` 交由受控掩码 bit 4 管理） |
| 9 | `0xB7000000:0x00050000` | `PadAudio` ADSP 32-bit DMA 缓冲（320 KiB，显式独立条目） |
| 10 | `0xB7080000:0x00040000` | `PadFastRpc` `sensorspd` DMA 缓冲（256 KiB，显式独立条目） |
| 11 | `0xD4E20000:0x02DE0000` | `hwfence-shmem` (`0xD4E23000`，向 16K 下对齐至 `0xD4E20000`) + `Display_Reserved` (`0xD5100000..0xD7C00000`)，止于 `PadRam06 0xD7C00000` |
| 12 | `0xD8000000:0x09BB0000` | `tz_merged` + `TZApps` TZ 私有未授权段（`0xD8000000..0xE1BB0000`；自由段与 `reusable` VM 池交由受控掩码 bit 2 / bit 7 管理） |
| 13 | `0xFF800000:0x00600000` | `llcc_lpi_region` (`PadReserved13`，止于 `PadRam08 0xFFE00000`) |

> **核验**：上面 13 条区间（`208 B`）全部精确避开实机全部 19 段现存 `darwinboot-memory-outside`（误差 0 字节），且均满足 16 KiB 对齐（第 3 条 `0x81C00000..0x81CF8000` 完整覆盖 `PadReserved01` 并无缝接 `PadRam00 0x81CF8000`；第 8 条 `0xA4F00000:0x8000` 为 32 KiB 整数倍；第 11 条 `0xD4E20000` 正好接 `PadRam05` 终点 `0xD4E20000`）。此外 `Kernel` 尾部 `0xB6000000..0xB8000000` 始终硬排除，且任何启动期故障均可通过 `opd2404-reclaim-mask=0` 一键关闭或由 `PREV` 槽自动熔断回退。

### 4.3 发布/打包/OTA 链路同步修订（封闭 Codex P1-4）
1. [board.toml](../board.toml#L113-L119) `[payload.adt]`：写入上述 13 条 `owned_memory_outside_reserved`。
2. [pad_adt_identity.py](../scripts/pad_adt_identity.py#L269-L288)：
   - 修改 `_upsert_node_prop()` 返回 `bool`（`True` = 发生字节修改，`False` = 已完全一致未改）。
   - 新增 `add_board_outside_kept(data) -> bool`：从 `board.toml` 固定表打包 `<QQ` 并写入 `/chosen/darwinboot-memory-outside-kept`，显式返回是否变更。
3. [build_pad_release.py](../scripts/build_pad_release.py#L54-L73) `_stage_boot()`：
   - 保持先对输入旧模板做基础结构校验，再执行 `clear_display_notch_properties` + `add_board_outside_kept` + `add_board_project_version`；只要任一返回 `True` 就 `adt_changed = True`，重算 `identity-offsets.json` 并执行最终 `_audit_adt(boot)`。
4. [installer/prebuilt.py](../installer/prebuilt.py#L692-L860)：
   - `audit_kernel_args()`：正式包禁止 `audio-pa`、`opd2404-blackbox-pa`，以及未获发布放行前的非零 `opd2404-reclaim-kernel` / `opd2404-reclaim-mpss`。
   - `audit_adt_runtime()`：强校验 `/chosen/darwinboot-memory-outside-kept` 存在、长度为 16 的正整数倍、覆盖上述全部必选固定物理保护区（`SMEM`、`AOP`、`UEFI_Log`、`ZAP`、`Iris33`、`PadAudio`、`PadFastRpc`、`Display_Reserved` 等），且校验 `dram-base` / `dram-size` / `darwinboot-memory-size` 包络有效。
5. [installer/macos_online_update.py](../installer/macos_online_update.py#L116-L125)：
   - `_INHERITED_CHOSEN_EXACT` 继承旧机 `dram-base`/`dram-size`/`darwinboot-memory-size` 而**不继承** `darwinboot-memory-outside-kept`（新版模板始终下发最新防护表）；合并后由 `audit_adt_runtime()` 统一校验。

---

## 5. Stage 1 设计：`DarwinBoot` 交接期受控回收（已封闭全部 4 组 P0）

### 5.1 文件变更清单
| 文件 | 变更 | 职责 |
|---|---|---|
| `firmware/Platforms/OnePlus/caihongPkg/Include/PadMemoryReclaim.h` | **新增** | 纯 C 回收求解器、原始 EFI Map 严格校验器、最终 `outside` 表统一禁区过滤器、ADT `kept` 表校验器 |
| `firmware/patches/darwinboot-opd2404-memory-reclaim.patch` | **新增** | 挂接 `DarwinBoot.c`（位于 `darwinboot-opd2404-prev-slot.patch` 之后）及 `DarwinBoot.inf`（列出 `PadMemoryReclaim.h`） |
| [prepare_pad_firmware.py](../scripts/prepare_pad_firmware.py) | **微调** | `DARWIN_PATCHES` 追加新补丁；`main()` 与 `--verify-patches` 均检查并暂存 `PadMemoryReclaim.h`（及 `PadHandoffWatchdog.h`），补齐头文件存在性审计 |
| [caihong.dsc](../firmware/Platforms/OnePlus/caihongPkg/caihong.dsc) | **微调** | 向 `DarwinBoot.inf` 透传 `-DPAD_RAMDISK_ONLY=$(PAD_RAMDISK_ONLY) -DPAD_UFS_BOOT=$(PAD_UFS_BOOT) -DPAD_ENABLE_STAGE2_MPSS_RECLAIM=$(PAD_ENABLE_STAGE2_MPSS_RECLAIM) -DPAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM=$(PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM)`（后两项默认 **`0`**） |
| `tests/pad_memory_reclaim.c` + `tests/test_pad_memory_reclaim.py` | **新增** | 主机端编译并运行全量单元/对抗/EBS 重试测试（纳入仓库测试集） |
| [MemoryMapLib.c](../firmware/Platforms/OnePlus/caihongPkg/Library/MemoryMapLib/MemoryMapLib.c) | **不修改** | 全程保持原样 |

### 5.2 门控、编译锁与硬熔断（封闭 P0-2 / P0-3 / P0-4）

| 参数 / 开关 | 允许值 | 生效条件 | 默认值 |
|---|---|---|---|
| `opd2404-reclaim-kernel` | `0` / `1` / `2` | `1` = Stage 1 `[0xAC000000, 0xB6000000)`；`2` = Stage 3 `[0xA8000000, 0xB6000000)`（**须额外满足编译宏 `PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM == 1`**） | **`0`** |
| `opd2404-reclaim-mpss` | `0` / `1` | `1` = Stage 2 禁用 MPSS + DSM（**须额外满足编译宏 `PAD_ENABLE_STAGE2_MPSS_RECLAIM == 1`**） | **`0`** |

**九重硬熔断（任一触发即 `CandidateCount = 0`，不分配 `Scratch`，并记录明确 `Reason` 码）**：
1. **默认关闭**：两个参数均缺省或为 `0`（零堆分配、零行为变化）。
2. **仅限 Direct-UFS（P0-2）**：`PAD_RAMDISK_ONLY == 1` 或 `PAD_UFS_BOOT == 0` 编译期禁用；运行期再查 `Request->Ramdisk != NULL` 或 `(Inputs[DARWIN_INPUT_PAYLOAD_DISK].State & DARWIN_INPUT_VERIFIED) != 0` 即熔断（防止 `PadInitrdDxe` 修改 HOB 指向 pool 副本或 RAM 盘被当成普通 Direct-UFS）。
3. **`PREV` 槽强制禁用（P0-4）**：`UsedPrev == TRUE` 时无条件熔断（`PadReclaimPrevSlotRollback`），即使 `unixnu.toml` 中仍写着 `opd2404-reclaim-kernel=1`，切入 `PREV` 槽也保证以 100% 原始内存布局启动。
4. **旧 ADT / 残缺 `kept` 表强制禁用（P0-4）**：通过 `FindOutsideKeptTable(Tree, TreeSize, &KeptOff, &KeptLen)` 校验本次加载的 ADT 必须携带 `/chosen/darwinboot-memory-outside-kept` 且完整覆盖全部必选内核固定保护区；缺失或残缺即熔断（`PadReclaimMissingKept`）。
5. **与上游回收开关互斥（P0-2）**：若 `ReleaseOutsideUnusedPil`（`outside-unused-pil=1`）或 `ReleaseOutsideSplashTail`（`outside-splash-tail=1`）任一开启，即熔断（`PadReclaimConflictSwitch`）。
6. **`memory-outside=0` 或无 `darwinboot-memory-outside` 表**：熔断。
7. **任意 `audio-pa=` 或 `opd2404-blackbox-pa=` 参数存在（P0-3）**：无论目标区间是 Kernel 还是 MPSS，立即全盘熔断（`PadReclaimUnsafeOverrideArg`）。
8. **参数语法异常 / 冲突 / 编译锁未开**：非法值、重复冲突值或请求 Stage 2/3 但对应编译锁为 `0` -> 熔断（`PadReclaimBadBootArg` / `PadReclaimLockedByBuild`）。
9. **Entry FDT 异常 / 不可验证 grant（P1-1）**：FDT 缺省/损坏/非 v17/缺 `FDT_END`/cell 宽非 `{1,2}`、`/reserved-memory` 存在非空 `ranges`、单端 `initrd`、`/memory` 或 `/reserved-memory` 出现畸形 `reg` 余数或非 `{okay, disabled}` 未知 `status`、容量溢出 -> 全部 fail closed。

### 5.3 求解器数据结构与 Stage 2 严格双界约束（封闭 P0-3 / P1-2）

```c
#define PAD_RECLAIM_MAX_MEM   32U
#define PAD_RECLAIM_MAX_EXCL  256U
#define PAD_RECLAIM_MAX_WORK  64U
#define PAD_RECLAIM_MAX_OUT   16U
#define PAD_RECLAIM_GRANULE   SIZE_16KB

typedef struct {
  DARWIN_PHYS_RANGE  FdtMem[PAD_RECLAIM_MAX_MEM];   // 512 B
  DARWIN_PHYS_RANGE  Excl[PAD_RECLAIM_MAX_EXCL];    // 4,096 B
  DARWIN_PHYS_RANGE  WorkA[PAD_RECLAIM_MAX_WORK];   // 1,024 B
  DARWIN_PHYS_RANGE  WorkB[PAD_RECLAIM_MAX_WORK];   // 1,024 B
} PAD_RECLAIM_SCRATCH;                              // 精确 6,656 字节 (6.5 KiB)
```

- **初始化与零空闲分配**：在 `BootSlot()` 顶部即 `ZeroMem(&PadReclaimDiag, sizeof(PadReclaimDiag))`；只有通过第 5.2 节前 8 条轻量熔断、确实需要求解时才 `AllocateZeroPool(sizeof(PAD_RECLAIM_SCRATCH))`；若分配失败置 `PadReclaimDiag.Reason = PadReclaimOutOfMemory` 且 `CandidateCount = 0`；求解完毕**在进入 `ExitBootServices` 循环前立即 `FreePool(Scratch)`**。
- **Stage 2 逐节点严格双界（下界 + 上界）约束（P0-3）**：
  - 绝不只检上界 `<= 0x9B000000`（防止异常或偏移的 FDT `reg` 越入 `SMEM`/`HYP`）；每个 `status="disabled"` 的节点必须完整落在其精确硬包络内，越界即 fail closed：
    - `mpss_dsm_region` ⊆ `[0x86B00000, 0x8B400000)`
    - `mpss_dsm_region_2` ⊆ `[0x8B400000, 0x8BC00000)`
    - `mpss_region` / `mpss_mem` ⊆ `[0x8BC00000, 0x9B000000)`
  - 且必须观测到 `mpss_region`/`mpss_mem` 本身 `status="disabled"` 后，才允许带入两个 DSM 节点。
- **保守排除**：在 `Excl[]` 中扣除 Entry FDT 自身、`/chosen/linux,initrd-*`（如有）、全部 `/memreserve/`、全部**非 `status="disabled"`** 的 `/reserved-memory`（**包含 `reusable`**）、GOP 帧缓冲、高址窗口、第 4.2 节全部 13 条固定硬保护区，以及 Stage 1 下的 `Kernel` 尾部 `0xB6000000..0xB8000000` 与前段 `0xA8000000..0xAC000000`。最后与 Entry FDT `/memory`（仅 `status` 缺省或 `"okay"` 的低址 bank）求交集，并按 16 KiB 向内对齐输出至 `CandidateRanges[16]`。

### 5.4 原始 EFI Map 严格复核 + 原子批量注入 + 最终 `outside` 表统一过滤（封闭 P0-1 / P0-2 / P1-2）

本节在**预览轮**和 **`ExitBootServices` 重试循环每一轮（Attempt 0..2）**执行完全相同的零堆分配栈上逻辑：

1. **保存原始图边界**：在刚完成 `GetMemoryMap()` 且尚未追加任何合成描述符前，记 `RawMapSize = MapSize`。
2. **原始图严格复核 `PadValidateRawReserved(Map, RawMapSize, Stride, First, Last)`**：
   - 不使用 `DarwinRangeType()`（因其只看首个匹配、不查 `EFI_MEMORY_RUNTIME`、不查重叠）。
   - 完整扫描 `[0, RawMapSize)`：
     - 若**任何**原始描述符与 `[First, Last)` 有交集且满足以下任一条件，立即拒绝该段：
       - `Type != EfiReservedMemoryType`；
       - `(Attribute & EFI_MEMORY_RUNTIME) != 0`；
       - 对 Stage 1 (`Kernel`) 额外要求 `(Attribute & EFI_MEMORY_WB) != 0`（确认其仍为原始缓存属性而非被改映射为设备/MMIO）；
       - 两个原始描述符在 `[First, Last)` 内存在重叠。
     - 再按游标法验证这些合法的 `EfiReservedMemoryType` 描述符**无缝连续覆盖**整个 `[First, Last)`。
   - 仅将通过全部复核的区间写入本轮局部栈数组 `Approved[16]`（`ApprovedCount`）。
3. **原子整批容量预检（按实际 `Stride` 计算）**：
   - 计算所需新描述符总数 `NeededDescs`（每段在低址窗口外需 1 个描述符，跨窗口最多 2 个）。
   - 检查 `Stride >= sizeof(EFI_MEMORY_DESCRIPTOR) && MapSize <= Capacity && (Capacity - MapSize) / Stride >= NeededDescs`。
   - **容量不足时整批撤回**（`ApprovedCount = 0`，不部分注入）。
4. **注入合成 `Conv` 并生成 `outside` 表**：
   - 仅对 `Approved[0..ApprovedCount-1]` 调用 `DarwinAddOutsideConventional()`（追加合成 `EfiConventionalMemory` 到 `Map[RawMapSize..]`）。
   - 运行 `DarwinOutsideRangesEx()`（注意：**绝不把 `CandidateRanges` 或 `Approved` 塞进 `Exclude` 参数**，因为 `MemoryWindow.h` 中每个 run 的 `SegStart[16]` 分片上限仅 16，当前仅留给最多 2 个 `InputEx`）。
5. **最终 `darwinboot-memory-outside` 表统一禁区过滤 `PadFilterOutsideTable()`（最关键的一道闸！）**：
   - 直接对 `TreeAddress + OutsideOffset` 中刚写出的最多 `64` 对 `(Base, Size)` 执行原地无堆分配过滤：
     - **受控域禁区集合** = `(Kernel 0xA8000000..0xB8000000 \ Approved)` ∪ `(MPSS+DSM 0x86B00000..0x9B000000 \ Approved)`。
     - **全局必扣集合** = 13 条固定硬保护区 ∪ Entry FDT 自身 ∪ 全部已定位 `Inputs[0..1]`（含未验签 `PAYLOAD_DISK`）∪ GOP 帧缓冲。
   - 将上述两集合从 `outside` 表中逐段扣除、16 KiB 向内对齐、升序重排并清零尾部空槽，重新统计 `OutsideCount`、`OutsideBytes`。
   - **效果**：即使 `StartChargerAdsp()` 或 `PadBootBridgeRecordDarwinAttempt()` 在 `0xAC000000..0xB6000000` 内割出一个 16 KiB `BsData`/`Loader`/`Conv` 孤岛，因为该段已被步骤 2 排除出 `Approved`，步骤 5 也会把该孤岛从 `outside-bs` 的结果里彻底裁掉，**彻底杜绝 P0-1 漏网问题**！
   - 同时核对过滤后 `Approved` 范围内的实际净增字节与预期一致（记录于预览日志 `net_added=0x%lx`），无静默覆写或满 64 槽截断。
6. **关于 `dxe-hole` 日志的预期说明（Codex P2）**：
   - `DarwinBoot.c` 预览轮中的 `dxe-hole` 循环仍会扫描到原始 `EfiReservedMemoryType` 的 `"Kernel"` 描述符（因合成描述符是追加而非原地覆盖），因此日志中仍可能出现原 `Kernel` 描述符记录，属正常现象；判断回收是否生效以 `OPD2404 reclaim:` 与 `outside range 0xac000000 + 0xa000000` 行为准。

---

## 6. 风险矩阵与缓解策略

| 编号 | 风险场景 | 严重度 | 缓解与硬兜底 |
|---|---|---|---|
| R1 | ABL Entry FDT 未授出 `0xAC000000..0xB6000000` 或藏有厂商私有 `/reserved-memory` / 非空 `ranges` / 动态池 | **高** | Stage 0 先只读实采（校验 `complete=1 trunc=0`）；Stage 1 强制 `/memory` 交集 + 扣除全部非 `disabled` 保留节点（含 `reusable`）+ 非空 `ranges`/畸形 FDT 熔断 |
| R2 | `StartChargerAdsp()` 等在 `Kernel` 内产生 `BsData`/`Loader` 孤岛，借 `outside-bs` 绕过合成复核 | **极高** | 保留 `RawMapSize` 做全量原始图重叠/`EFI_MEMORY_RUNTIME`/属性校验 + 最终 `outside` 表对 `(受控域 \ Approved)` 做统一扣除 |
| R3 | `outside-unused-pil=1` / `outside-splash-tail=1` / `PAD_RAMDISK_ONLY` 绕过保护 | **极高** | 仅允许 Direct-UFS（编译 + 运行期双检），与旧开关互斥，且最终 `outside` 表统一扣除全局硬保护/FDT/Inputs/GOP |
| R4 | `audio-pa=` 或 `opd2404-blackbox-pa=` 覆盖可写物理页 | **极高** | `DarwinBoot` 见任一参数全盘熔断回收；`installer/prebuilt.py` 正式包审计明令禁止 |
| R5 | 回收异常触发 `PREV` 回退时，旧槽沿用带回收参数的 `unixnu.toml` 再次进坑 | **极高** | `UsedPrev == TRUE` 强制关回收；旧 ADT 缺完整 `darwinboot-memory-outside-kept` 也强制关回收 |
| R6 | Stage 2 (`MPSS`) 虽然 DTS `disabled`，但 XBL/TZ 仍设 XPU 写保护（`ml_memory_probe` 读探测拦不住） | **极高** | 编译锁 `PAD_ENABLE_STAGE2_MPSS_RECLAIM=0` + 逐节点严格双界包络 + 独立开关 + 强制写压测与 S2idle 验收 |
| R7 | `ExitBootServices` 重试循环堆分配导致 `EBS FAIL(Exhausted)` | **极高** | `Scratch`（6,656 B）仅在开启回收且进入 EBS 循环前分配并立即释放；EBS 循环内零分配 + 原子容量预检 |
| R8 | 24 GiB SKU 高址超过 `DarwinDynamicHighWindowSize` 16 GiB 截断 | **中** | 明确声明当前设计不宣称 24 GiB 全量兼容，24 GiB 需另案统一自动高窗上限或验证 `window-auto=0` |

---

## 7. 离线测试计划与实机分阶段验收标准

### 7.1 离线验证（刷机前 100% 必须通过）
1. **主机 C 单元测试（`tests/pad_memory_reclaim.c` + `tests/test_pad_memory_reclaim.py`）**：
   - 默认关闭（无参数 / `=0`）：确认零 `Scratch` 分配、0 改动。
   - Direct-UFS 正常 Stage 1（`opd2404-reclaim-kernel=1`）：精确产出 `[0xAC000000, 0xB6000000)`，总 `outside` 段数 <= 64。
   - **P0-1 专项对抗**：在 `[0xAC000000, 0xB6000000)` 中注入 16 KiB `EfiBootServicesData` 孤岛、注入 `EFI_MEMORY_RUNTIME` 位、注入重叠描述符 -> 验证不仅跳过合成，且最终 `outside` 表（在 `outside-bs=1` 下）**也不含该 16 KiB 孤岛**！
   - **P0-2 专项对抗**：`outside-unused-pil=1` / `outside-splash-tail=1` 互斥熔断；`Request->Ramdisk != NULL` / `VERIFIED PAYLOAD_DISK` 熔断；`FDT` 或 `initrd` 下移至 `0xB5800000` 自动裁剪；单端 `initrd` 熔断。
   - **P0-3 专项对抗**：`audio-pa=`、`opd2404-blackbox-pa=` 熔断全部模式；Stage 2 在编译锁 `=0` 时熔断；编译锁 `=1` 时，`mpss_region` 越界下探 `0x81D00000` (`SMEM`) 或上探 `0x9B09A000` (`ZAP`) 均被逐节点双界拒绝。
   - **P0-4 专项对抗**：`UsedPrev == TRUE` 强制关回收；缺少或残缺 `darwinboot-memory-outside-kept` 的旧 ADT 强制关回收。
   - **EBS 重试循环专项（P1-2）**：模拟 Attempt 0 返回 `EFI_INVALID_PARAMETER` -> Attempt 1 重新 `GetMemoryMap()` 从干净 `RawMapSize` 全量重放 -> 模拟末轮类型被改 / `Capacity` 不足（验证按实际 `Stride` 整批撤回）-> 校验 `PadBootBridgeRecordDarwinAttempt` 仅记账一次。
   - **畸形 FDT 专项（P1-1）**：缺 `FDT_END`、非空 `/reserved-memory` `ranges`、异常 `status="fail"`、`reg` 余数、`>256` 保留节点、动态 `reusable` 节点 -> 全部 fail closed。
2. **补丁、暂存与发布审计（P1-4）**：
   - `scripts/prepare_pad_firmware.py --verify-patches` 校验全部补丁 + `PadMemoryReclaim.h` 暂存完整；并在可检出 `sources/UniXNU` 环境补充真实编译验证（无源码检出时在报告中明确标注仅完成格式校验）。
   - `tests/test_release_and_rootfs_builder.py`、`tests/test_ram_storage_tier_matrix.py`、`tests/test_pad_text_fixups.py`、`tests/test_prebuilt_compliance.py`、`tests/test_github_online_update.py` 全通过，覆盖 `add_board_outside_kept` 变与不变两条路径、偏移重算、OTA 继承及 `audio-pa`/`opd2404-blackbox-pa` 禁令。

### 7.2 实机分阶段验收标准（严格门控，未过即止）
1. **阶段 0（仅刷 Stage 0 只读采样固件，boot-arg 全 `0`）**：
   - 核对 `hw.memsize` 仍精确为 `11,237,015,552 B`（0 字节变动）。
   - 拉取 `/Volumes/UNIXNUPAD/EFI/UniXNU/opd2404-uefi.log`，必须确认末尾存在 `OPD2404 entry dump: complete=1 ... trunc=0` 且无 `[TRUNCATED]`。
   - 逐行核验本机真实 ABL Entry FDT `/memory`、`/reserved-memory`、`/memreserve/`、`/chosen` initrd 及 post-`StartChargerAdsp` EFI Map，形成正式授权结论后再决定是否进入阶段 1。
2. **阶段 1（ADT 含完整 13 条 `darwinboot-memory-outside-kept` + `unixnu.toml` 开启 `opd2404-reclaim-kernel=1`）**：
   - 核对最终实收：`/device-tree/chosen` 的 `darwinboot-memory-outside` 与 `darwinboot-memory-outside-kept` 精确匹配预期；`hw.memsize` 增长 `+160 MiB`（`11,404,787,712 B`），且 XNU 启动日志显示 `memory outside the span: ... pages adopted, 0 refused`（且 `memory-outside-report` 未设）。
   - 核对随 `max_mem` 联动参数：`vm.compressor_pool_size` 与 `kern.maxvnodes` 随新容量平滑增长，`PadMemoryTiers.h` 仍落在 12 GiB 档位（`SlabPoolSlabs = 768`）。
   - **真实物理页覆盖与写压测**：仅普通匿名 `malloc` 不保证命中 `[0xAC000000, 0xB6000000)`，须通过大内存写-读校验压测迫使系统总活跃/锁定页跨过原 `10.46 GiB` 阈值（并检查空闲页耗尽至低水位、覆盖新页写入与回读校验，结合 `vm_stat`/内核诊断确认无 SError/panic）。
   - **全子系统 + S2idle 睡醒回归**：验证 `PadAudio`（`pa=0xb7000000`）、`PadFastRpc`（IMU/ALS/Hall）、`SMEM`（充电/PMIC GLINK）、`Iris33` 硬解、Wi-Fi、4K 外接 DP 双屏、`hw.opd2404_ufs_reset`（`failed=0, cache_lost=0`）、`hw.opd2404_gpu_fault_reset == 0`，以及 S2idle 休眠前后对比 `hw.opd2404_s2idle_diag`（`fault=0` 且 `q_tot` 正常递增、`q_fail=0`）。
   - **双路回退实测**：同时验证 (a) 菜单手动选 `PREV` 槽启动时 `OPD2404 reclaim` 强制关闭、`hw.memsize` 回到 `11,237,015,552 B`；(b) 模拟自动切回 `PREV` 槽路径同样关闭回收。
3. **阶段 2 / 阶段 3（独立立项，禁止与阶段 1 混测）**：
   - 阶段 2（`MPSS` `325 MiB`）与阶段 3（`Kernel` 前段 `+64 MiB`）各自通过独立编译锁解锁，单独重复全部写压测、S2idle 与双路回退验收。

---

## 8. 联合 Codex 独立审查决议汇总

本方案已由独立只读 Codex 工作线程对照 `oneplus-pad-pro-macos-0683` 全部源码及内存合成的 8 个 `DarwinBoot` 补丁完成对抗审查，所有问题均已逐行核实并吸收修订：

| 级别 | Codex 审查发现 | 源码核实结果 | 本版方案修订落点 |
|---|---|---|---|
| **P0-1** | `DarwinRangeType` 不查 `EFI_MEMORY_RUNTIME`/重叠；`outside-bs` 会独立吞入 `Kernel` 内 16 KiB `BsData`/`Loader` 孤岛 | **完全成立** | 第 5.4 节：保留 `RawMapSize` 做全量原始图校验 + 在最终 `outside` 表对 `(受控域 \ Approved)` 执行统一扣除 |
| **P0-2** | `PAYLOAD_DISK`/`INITRD`/`VERIFIED` 语义混淆；`CollectUnreleasedInputs`、`outside-unused-pil=1`、`outside-splash-tail=1` 与 `PAD_RAMDISK_ONLY` (`PadInitrdDxe`) 可绕过新排除 | **完全成立** | 第 2.1、5.2、5.4 节：修正术语；硬限 Direct-UFS（禁用 `PAD_RAMDISK_ONLY`）；互斥旧开关；全源统一最终表过滤 |
| **P0-3** | 漏 `opd2404-blackbox-pa`（写回 4K）、漏 `SMEM` (`0x81D00000+2M`)、`AOP` 及完整固件区；Stage 2 缺下界约束与编译锁；`prebuilt.py` 缺参数禁令 | **完全成立** | 第 4.1、4.2、4.3、5.2、5.3 节：`audio-pa` + `opd2404-blackbox-pa` 双熔断且纳入 `prebuilt.py` 禁令；补齐 13 条双表保护含 `SMEM`/`AOP`/固件区；Stage 2 逐节点精确双界 + Stage 2/3 独立编译锁 |
| **P0-4** | `darwinboot-opd2404-prev-slot.patch` 仅换 `KernelPath` 不换 `BootArgs`，`ReachedHandoff` 置真后无同轮 `PREV` | **完全成立** | 第 5.2、7.2 节：`UsedPrev == TRUE` 强制关回收；旧 ADT 缺完整 `kept` 表强制关回收；补齐手动与自动 `PREV` 回退验证 |
| **P1-1** | `ReadFdtCells` 宏范围窄于 `LogEntryTreeMemory`；`SavePadUfsLog` 截断仍返 `TRUE` 且为 pre-EBS 快照；FDT 异常状态/非空 `ranges`/单端 initrd 需明确处理 | **完全成立** | 第 3.1、3.3、5.2 节：提升宏守卫；增加 `complete=1 trunc=0` 尾标与截断告警；全量暴露并拒绝异常 FDT 结构 |
| **P1-2** | `PAD_RECLAIM_SCRATCH` 实为 `6,656 B`；默认关闭不应分配；按实际 `Stride` 整批预检；补齐 EBS 重试测试 | **完全成立** | 第 5.3、5.4、7.1 节：修正大小、默认零分配、按实际 `Stride` 原子预检撤回、新增 EBS `INVALID_PARAMETER` 重放用例 |
| **P1-3** | `DarwinDynamicHighWindowSize` 仍限 16 GiB 影响 24 GiB SKU；XNU 仍有 L3 页表与 `vm_page` 小额开销；匿名分配不保证命中低址新页 | **完全成立** | 头部范围声明、第 1、7.2 节：收窄 24 GiB 宣称；精确给出 `<1 MiB` 元数据开销；强化覆盖率与 `s2idle_diag` (`q_tot`/`q_fail`) 验收 |
| **P1-4** | `build_pad_release.py` 先审旧再改、`_upsert_node_prop` 无返回值；`prepare_pad_firmware.py --verify-patches` 不复制头文件也不编译 | **完全成立** | 第 4.3、5.1、7.1 节：补 `bool` 返回值与重算/终审链路；扩展 `--verify-patches` 暂存核验并明确编译检查边界 |
| **P2** | `dxe-hole` 日志仍报原描述符；`opd2404-outside-ram-virtual-range.patch` 已由上游 `window-outside-memory-adoption.patch` 替代 | **完全成立** | 第 1、5.4 节：修正引用并注明 `dxe-hole` 日志预期 |

---

## 9. Stage 0 实机 Entry FDT 取证与 Stage 1 实机验收记录（2027-01-02）

因本轮平板通过 Wi-Fi SSH 连接且未接 USB fastboot 线、本机未缓存 `boot_a` 固件重打包输入，Stage 0 与 Stage 1 在严格遵守同等安全门禁前提下，采用**纯 XNU + ADT 原子 ESP 热替换路径**完成实机取证与落地（`EFI/PREV/UniXNU` 全程保持未修改的原厂内核 `e8158010...` 作为零回收兜底回退）。

### 9.1 Stage 0 实机 ABL Entry FDT 实采结论

通过 `hw.opd2404_entry_fdt` 只读抓取实机物理地址 `0xB6A1B000` 处的完整 ABL Entry FDT（`1,131,247 B`，v17，`sha256=12e0e0a05b3cd166...`，`/memreserve/` 0 条，`/reserved-memory` 56 个子节点，`ranges` 为空）：

| 候选物理区间 | 大小 | ABL `/memory` 覆盖 | 实机 `/reserved-memory` 状态 | 结论 |
|---|---:|---:|---|---|
| `Kernel mid` (`0xAC000000..0xB6000000`) | `160.00 MiB` | `160.00 MiB` | 0 个活跃保留节点重叠（FDT `0xB6A1B000..0xB6B2F2EF` 与 initrd `0xB6C1C000..0xB7FFF47C` 均位于 `0xB6000000..0xB8000000` 尾部） | **Stage 1 已实机验证通过** |
| `mpss_dsm_region` (`0x86B00000..0x8B400000`) | `73.00 MiB` | `73.00 MiB` | `status="disabled"` | **Stage 2 待独立立项**（仍需实机验证 XPU 写保护，编译锁默认 `0`） |
| `mpss_dsm_region_2` (`0x8B400000..0x8BC00000`) | `8.00 MiB` | `8.00 MiB` | `status="disabled"` | **Stage 2 待独立立项**（同上） |
| `mpss_region` (`0x8BC00000..0x9B000000`) | `244.00 MiB` | `244.00 MiB` | `status="disabled"` | **Stage 2 待独立立项**（同上，三段合计 **`325.00 MiB`**） |
| `Kernel head` (`0xA8000000..0xAC000000`) | `64.00 MiB` | `64.00 MiB` | 0 个活跃保留节点重叠 | **Stage 3 暂不启用**（需另采 UEFI `GetMemoryMap` 确认无 Runtime 驻留，编译锁默认 `0`） |
| `TZApps_Reserved` (`0xD8800000..0xF3800000`) | `432.00 MiB` | `284.31 MiB`（`0xE1BB0000..0xF3800000`） | `0xD8800000..0xE1BB0000`（`147.69 MiB`）不在 `/memory`；`0xF3800000..0xFC800000` 为 `trust_ui_vm`/`oem_vm` | **保持硬锁定**（防 QTEE/TZ XPU 异常） |
| `PIL` 非 MPSS (`0x9B000000..0xA3180000`) | `129.50 MiB` | `0.00 MiB` | 15 个活跃 `no-map` 子系统节点（ZAP/Iris33/ADSP/Camera/CDSP 等） | **永久禁止** |
| 高址 DDR 洞 0/1 (`0x8AF900000+7M`, `0x8B7F00000+129M`) | `136.00 MiB` | `0.00 MiB` | 不在 ABL `/memory` 内 | **永久禁止** |

> **真实 FDT 发现与修正**：实机 `/reserved-memory` 含 15 个无固定 `reg` 的 Linux 动态池节点（如 `qseecom_region`、`non_secure_display_region`、`linux,cma`、`debug_kinfo_region`、`ramoops_region`），携带全 32/64 位通配 `alloc-ranges`（`0x0+0xffffffff` 等）；在 macOS 下 Linux 不会启动，故求解器按 Devicetree 规范仅排除带固定 `reg` 的活跃保留节点（包含 `reusable`），并对动态节点做只读计数审计。

### 9.2 Stage 1 实机落地与压测验收结果

- **代码与配置落点**（独立工作树 `exp/opd2404-memory-reclaim`）：
  - [board.toml](../board.toml)、[pad_adt_identity.py](../scripts/pad_adt_identity.py)、[build_pad_release.py](../scripts/build_pad_release.py)、[prebuilt.py](../installer/prebuilt.py)：完成 13 条 `/chosen/darwinboot-memory-outside-kept`（208 B）生成、旧模板自动迁移与偏移重算、正式包禁止 `audio-pa` / `opd2404-blackbox-pa` 与实验回收参数。
  - [PadMemoryReclaim.h](../package/PadMemoryReclaim.h)、[KernelSupport.c](../package/KernelSupport.c)、[opd2404-memory-reclaim.patch](../patches/xnu/opd2404-memory-reclaim.patch)：在 `ml_adopt_outside_memory()` 内完成实时 Entry FDT 只读安全映射（`io_map(..., VM_WIMG_WCOMB, VM_PROT_READ, true)` + `ml_memory_probe` + 立即 `ml_io_unmap`）、全门禁校验与 `pmap_adopt_outside_page()` 纳管。
  - [pad_memory_reclaim.c](../tests/pad_memory_reclaim.c)、[test_pad_memory_reclaim.py](../tests/test_pad_memory_reclaim.py)：覆盖默认关闭、Stage 1/2/3 编译锁、P0-1~P0-4 全部对抗场景、实机 Entry FDT 样本求解及 ADT/补丁格式校验。
- **实机 A/B 指标对比**（Stage 1 内核 `734fa72c939b8efb...` + 13 条 `kept` ADT + `opd2404-reclaim-kernel=1`）：
  - `hw.memsize` / `hw.memsize_usable`：`11,237,015,552 B`（`10,716.45 MiB` / `10.465 GiB`）→ **`11,404,787,712 B`（`10,876.45 MiB` / `10.622 GiB`）**，精确净增 **`+160.00 MiB`（`+167,772,160 B`）**。
  - `hw.opd2404_outside_memory`：`adopted_pages=49437`（`39197 + 10240`），**`refused_pages=0`**，`reclaim_reason=1`，`reclaim_cands=1`，`reclaim_adopted=10240`，`reclaim_refused=0`，`reclaim_rsv=56`，`reclaim_dyn=15`，`mpss_mask=0x7`。
  - `kern.maxvnodes`：`169,825` → **`172,385`**（`+2,560`）；`CaihongGpuMemory.SlabPoolSlabs` 保持 **`768`**（12 GiB 档位）。
  - **不可压缩物理页写-读全量校验压测**：在平板运行原生 ARM64 C 压测程序填充 **7,680 MiB（7.5 GiB，491,520 个 16 KiB 页 / 1,006,632,960 个 64 位 SplitMix64 伪随机字）**，压测峰值将系统空闲页压至 `Pages free: 905`（仅剩 `14.1 MiB` 空闲，覆盖新纳管低址页），全量回读校验 **`errors=0`**、无 SError / 无 panic。
  - **全子系统与回退基线核查**：`PadAudio`（`pa=0xb7000000, stage=60, errors=0`）、`PadChargerLink`/SMEM（`stage=3, up=1, pd_mv=9000, fastchg=1`）、`Iris33`（`err=0, fault=0, passes=145`）、`UFS`（`failed=0, cache_lost=0`）、`GPU`（`fault_reset=0`）、`s2idle_diag`（`fault=0, q_fail=0`）全部正常；`EFI/PREV/UniXNU` 哈希与操作前一致未变动。
  - **未验证项说明**：该 Stage 1 轮次尚未触发整机 S2idle 睡醒循环（后续已在第 10.4 节 `0xff` 全开条件下补齐 386.5 秒 S2idle M3b D4 睡醒复核），且尚未实测手动/自动选择 `PREV` 槽回退（注：首次使用未含 `kept` 表的旧 ADT 启动时实证的是 `reclaim_reason=8`，即 `PAD_RECLAIM_REASON_MISSING_KEPT`；而 `PREV` 槽强制禁用对应的错误码为 `reclaim_reason=7`，即 `PAD_RECLAIM_REASON_PREV_SLOT`，二者不可混为一谈，手动/自动 `PREV` 选槽配对实测仍待后续补齐）。

---

## 10. 一次性 8 路全量减法实测验收记录（`0xff` + `rw=1`，2027-01-02）

在 Stage 1 验证稳定后，进一步实现 **8 位候选减法掩码（`opd2404-reclaim-mask=0x00..0xff`）**、**启动期抽样物理读写回读清零校验（`opd2404-reclaim-rw=1`）** 以及 **EARLY_BOOT 早期 PSCI 复位钩子**，并将 `board.toml` / `kPadFixedKeepouts` 精细化为 13 条严格贴合实机活跃固件边界的 16 KiB 对齐硬保护区（仍 100% 锁定 HYP/XBL/AOP/UEFI_Log/SMEM/adsp_mhi/PvmFw/global_sync/tz_stat/qlink/PIL 非 MPSS/device_info/PadAudio/PadFastRpc/hwfence/Display_Reserved/tz_merged+TZApps 私有未授权段/llcc_lpi）。

> **`opd2404-reclaim-rw=1` 抽样范围与统计口径说明**（对照 [opd2404-memory-reclaim.patch](../patches/xnu/opd2404-memory-reclaim.patch#L48-L86)）：
> - 每 16 KiB 页在 4 个 4 KiB 偏移（`uint64_t` 下标 `0, 512, 1024, 1536`）各写入地址相关模式（`pat0`/`pat1`）并执行 `dc civac` + `dsb sy` 回读比对，随后仅对这 **4 个 64-bit 字（合计 `32 B` / 16 KiB 页，抽样覆盖率 `0.1953125%`）** 清零并执行 `dc cvac` + `dsb sy`；该选项为轻量抽样校验，不等价于每页 16 KiB 全字节覆写或整页清零。
> - 一旦某页抽样回读失配，当前段循环立即 `break`，并将**当前出错页连同该段所有剩余未测页**一并计入 `seg_rwerr`（`atop(rends[r] - pa)`）；因此非零 `rw_err` 表示“自首错页起本段被跳过未纳管的总页数”，不能解释为逐页独立检测到的错误次数。

### 10.1 一次性 `0xff` 启动与逐区域实测结果

在平板部署单一测试内核（`fa2e176cb6391a5d...` + 精细化 13 条 `kept` ADT `92127fcfd527b51b...` + `opd2404-reclaim-mask=0xff opd2404-reclaim-rw=1`），**28.6 秒一次性上线成功，无需任何减法，8 路候选全部 0 拒绝、0 物理读写错误**：

| Bit | 掩码 | 候选区间 | 实机物理范围 | 实测纳管页数 | 净增容量 | 拒绝 / RW 错 | FDT 依据 |
|---:|:---:|---|---|---:|---:|---:|---|
| 0 | `0x01` | `Kernel mid` | `0xAC000000..0xB6000000` | `10,240` | `160.0000 MiB` | `0 / 0` | `/memory` 内，0 活跃保留 |
| 1 | `0x02` | `MPSS + DSM1 + DSM2` | `0x86B00000..0x9B000000` | `20,800` | `325.0000 MiB` | `0 / 0` | 3 节点全 `status="disabled"` |
| 2 | `0x04` | `TZApps` ABL 自由段 | `0xE1BB0000..0xF3800000` | `18,196` | `284.3125 MiB` | `0 / 0` | `[0xD8800000,0xF3800000) ∩ /memory` 动态切出 |
| 3 | `0x08` | `QDSS` (`qdss_region`) | `0x82800000..0x84800000` | `2,048` | `32.0000 MiB` | `0 / 0` | `reusable`、`shared-dma-pool`、无 `no-map` |
| 4 | `0x10` | `DBI_Dump` | `0xA6100000..0xA7000000` | `960` | `15.0000 MiB` | `0 / 0` | `/memory` 内，0 活跃保留 |
| 5 | `0x20` | `RSRV0` | `0x816E0000..0x81A00000` | `200` | `3.1250 MiB` | `0 / 0` | `/memory` 内，0 活跃保留 |
| 6 | `0x40` | `Kernel head` | `0xA8000000..0xAC000000` | `4,096` | `64.0000 MiB` | `0 / 0` | `/memory` 内，UEFI 0 条 RtData |
| 7 | `0x80` | `trust_ui_vm + oem_vm` | `0xF3800000..0xFC800000` | `9,216` | `144.0000 MiB` | `0 / 0` | 双节点 `reusable`、`shared-dma-pool`、无 `no-map` |
| **合计** | **`0xff`** | **全部 8 路** | — | **`65,756`** | **`1,027.4375 MiB`** | **`0 / 0`** | **`reclaim_reason=1, mpss=0x7, reusable=0x7`** |

### 10.2 整机内存变化与剩余保留账本（12 GiB 机型）

- `hw.memsize` / `hw.memsize_usable`：`11,237,015,552 B`（`10,716.45 MiB` / **`10.465 GiB`**）→ **`12,314,361,856 B`**（`11,743.89 MiB` / **`11.469 GiB`**），净增 **`+1,027.44 MiB`（`+1.003 GiB`）**。
- `hw.opd2404_outside_memory`：`adopted_pages=104953`（`39197 + 65756`），`refused_pages=0`，`reclaim_rw_err=0`。
- `kern.maxvnodes`：`169,825` → **`186,264`**（`+16,439`）；`vm.compressor_pool_size` = `5,297,405,952 B`；`CaihongGpuMemory.SlabPoolSlabs` 保持 `768`（12 GiB 档位）。
- **剩余不可释放/硬保护保留合计仅 `544.1 MiB`（`0.531 GiB`）**：高址 DDR ABL 洞 `136 MiB` + PIL 非 MPSS 活跃固件 `129.5 MiB` + TZApps TZ 私有未授权段 `155.7 MiB` + Display/hwfence `45.9 MiB` + Kernel 尾部（FDT/initrd/PadAudio/PadFastRpc）`32 MiB` + HYP `22.9 MiB` + llcc_lpi `6 MiB` + XBL/AOP/SMEM/PvmFw/qlink/UEFI RtData `~16.1 MiB`。

### 10.3 8.0 GiB 满压校验与子系统状态

- **不可压缩全量压测**：运行原生 ARM64 C 程序填充 **8,192 MiB（`8.00 GiB`，`524,288` 个 16 KiB 页 / `1,073,741,824` 个 64 位 SplitMix64 伪随机字）**，全程驱动 XNU 压缩池（`1,086,449` 次压缩）与 Swap（`799,796` 次换出 / `592,926` 次换入）；全量回读校验 **`errors=0`**，无 SError、无 panic、无 Jetsam 崩溃（注：用户态 8 GiB 分配与换入换出不能单独证明每个低址物理页 100% 逐页命中）。
- **全子系统零故障**：UFS（`failed=0, cache_lost=0`）、GPU（`fault_reset=0`）、Audio（`stage=60, pa=0xb7000000, errors=0`）、SMEM/快充（`stage=3, up=1, rx=14742, pd_mv=9000`）、Iris33（`err=0, fault=0, passes=2678`）、Camera（`stage=13, err=0, front/rear present=1`）、Wi-Fi（`stage=4, err=0, linked=1, stalls=0`）、Bluetooth（`stage=6, error=0, recov=0`）、`s2idle_diag`（`fault=0, q_fail=0`）；`EFI/PREV/UniXNU` 保持原厂未变动。

### 10.4 后摄实时开流与 386.5 秒 S2idle M3b D4 深度休眠睡醒闭环（2027-01-02）

在同一 12 GiB 实机与 `0xff` + `rw=1`（`11.469 GiB`，`adopted_pages=104953`、`reclaim_adopted=65756`、`refused=0`、`rw_err=0`）启动周期内，进一步完成相机开流回归与真实 S2idle M3b Cluster D4 深度休眠睡醒闭环验证：

- **休眠前相机开流与硬件抓帧**：
  - 后摄 `SC1320CS` 内核实时开流 `hw.opd2404_camera_test=10` 连续 2 轮共 **50 帧**（每轮 25 帧 1280×720 YUY2，`rc=0`，耗时 `975.7 ms` / `979.2 ms`，两轮帧 `sha256=076d315d12913de3` 与 `d651fe1fda68a27d` 实时刷新，GT9772 CDAF 扫焦正常）；
  - 前后双摄底层硬件抓帧诊断 `sel=1/2/3/4` 全部 `rc=0, wr_fail=0`，无 SMMU/VFE 故障（注：前摄 `sel=11` 返回 25 帧 warmup 占位帧已确认为既有 `PadCamera.cpp` CSID 轮询状态机问题，非内存回收回归；用户态 AVFoundation 抓帧因锁屏且未授权 TCC 未执行）。
- **386.5 秒 S2idle M3b Cluster D4 深度休眠睡醒实测**：
  - 拔掉 USB-C 充电线后完成 **`386.547 s`（6 分 26.5 秒）** 真实深睡（`kern.sleeptime=11:30:19` → `kern.waketime=11:36:45`，`pmset Total Sleep/Wakes: 0 -> 2`）；
  - 深度睡眠计数器增量：**`s2_depth d4` 冷态进入 `39` 次、`0 denied`**（`att=39, cold=39, warm=0, denied=0`），**`s2_depth c4` 冷态进入 `53` 次、`0 err`**（`att=53, cold=53, warm=0, err=0`），`s2_depth cyc=2`、`bcast/ticks/spur=38/38/0`、`sec_fb/boot_fb/drains/ppi27=0/0/0/0`；
  - `s2_ctrl` 故障计数器全 0（`fault=0 prep_fail=0 q=(tot=39,fail=0) wdt_err=0 storm=0 rescue=0 late=0x0`）；
  - 电源键一次直唤未重启（`wake_intid=513, pwr_wakes=1, direct=1`，`blackbox state=clean reboot_reason=0 panic_code=0`，`hw.memsize=12314361856` 与 `reclaim_adopted=65756/refused=0/rw_err=0` 保持不变）。
- **睡醒后内存完整性复测**：
  - 运行 `1.5 GiB`（`1536 MiB` / `201,326,592` 个 `uint64_t`）不可压缩 `splitmix64` 写回读校验（写 `0.276 s` / 校 `0.162 s`），**`errors=0`**。
- **睡醒后相机复抓与全子系统复核**：
  - 睡醒后执行 `hw.opd2404_camera_test=10` 复抓 **25 帧** `rc=0`（`975.5 ms`，`power: parks=1 vetoes=0 sleep_prepared=0`，新帧 `sha256=2cb8f3f1e1b70a3e`，非零字节 `81.17%`）；
  - GPU（`fault_reset=0`）、DPU（`DPU_SLEEP down=2 up=1 to=0/0`、`RPMH_VOTE ok=338 fail=0`）、UFS（`async ops=797712 errs=0`）、Audio（`errors=0 timeouts=0`）、SMEM（`adsp cnt 127261 -> 180107`）、Wi-Fi、Bluetooth、USB/xHCI/Charger、Watchdog 与 Blackbox 全部零故障。

### 10.5 仓库默认启用策略、一键回退与剩余未验证项

- **仓库默认启用策略**：[package/PadMemoryReclaim.h](../package/PadMemoryReclaim.h) 默认开启全部 8 路回收（`PAD_ENABLE_STAGE2_MPSS_RECLAIM=1`、`PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM=1`、`PAD_ENABLE_EXTENDED_RECLAIM_MASK=1`，仍保留 `#ifndef` 允许构建期显式传 `0` 锁定）；在 Direct-UFS、非 `PREV` 槽、13 条 `darwinboot-memory-outside-kept` 完整且无冲突参数时，不传任何 reclaim boot-args 即默认启用 `0xff`（`+1,027.44 MiB`）+ `rw=1` 抽样校验。
- **一键关闭与硬熔断兜底**：在 `unixnu.toml` 中追加 `opd2404-reclaim-mask=0` 即可一键关闭全部回收（零额外映射快速返回）；`UsedPrev == TRUE`（`reason=7`）、旧 ADT 缺失/残缺 13 条 `kept` 表（`reason=8`）、非 Direct-UFS（`reason=6`）、`audio-pa` / `opd2404-blackbox-pa`（`reason=4`）、`memory-outside=0` / 互斥旧开关（`reason=5`）仍 100% 硬熔断。[installer/prebuilt.py](../installer/prebuilt.py) 持续禁止 `audio-pa` / `opd2404-blackbox-pa` 并校验 `opd2404-reclaim-*` 参数合法性（允许省略默认开启、允许 `0` 关闭与合法掩码，拒绝越界/畸形值）。
- **剩余待补充验证项**：
  1. **手动 / 自动 `PREV` 选槽配对实测**：在同一构建下补齐实际切入 `PREV` 槽触发 `reclaim_reason=7`（`PAD_RECLAIM_REASON_PREV_SLOT`）与正常槽的配对实测记录；
  2. **跨 SKU 与非 Direct-UFS 边界**：当前实机数据覆盖 12 GiB Direct-UFS，8 / 16 GiB 实机与 24 GiB 高址窗口支持及非 Direct-UFS 构建待后续补齐验证；
  3. **长稳与专项安全评估**：多日连续运行、多轮 S2idle 循环长稳测试及独立安全评估待后续补齐。
