/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OPD2404 / SM8650 受控低址物理内存回收求解器与防护门禁（纯 freestanding C11）。
 *
 * 设计约束（对应 docs/opd2404-memory-reclaim-design.md）：
 *  1. 严格基于实机 ABL Entry FDT v17 求交与扣减，默认启用编译允许的全部 8 路回收
 *     （0xff + 启动期抽样校验 rw=1），支持 opd2404-reclaim-mask=0 一键关闭、零堆分配、全路径 fail-closed。
 *  2. 13 条 16 KiB 对齐固定硬保护区与 board.toml [payload.adt].owned_memory_outside_reserved
 *     完全一致，覆盖 HYP/XBL/AOP/UEFI_Log/SMEM/adsp_mhi/PvmFw/global_sync/tz_stat/qlink/
 *     PIL 非 MPSS(ZAP/Iris33/ADSP/camera/cvp/cdsp)/device_info/PadAudio/PadFastRpc/hwfence/
 *     Display_Reserved/tz_merged+TZApps 私有未授权段/llcc_lpi。
 *  3. 8 位候选掩码（opd2404-reclaim-mask=0x00..0xff，并兼容 opd2404-reclaim-kernel/mpss）：
 *     - bit0 (0x01): Kernel mid        [0xAC000000, 0xB6000000) (160.00 MiB，Stage 1 已实机验证)
 *     - bit1 (0x02): MPSS + DSM1/2     [0x86B00000, 0x9B000000) (325.00 MiB，需 FDT 显式 disabled)
 *     - bit2 (0x04): TZApps ABL 自由段 [0xD8800000, 0xF3800000) ∩ /memory (实机 284.31 MiB)
 *     - bit3 (0x08): QDSS reusable     [0x82800000, 0x84800000) (32.00 MiB，需 reusable 且无 no-map)
 *     - bit4 (0x10): DBI_Dump          [0xA6100000, 0xA7000000) (15.00 MiB)
 *     - bit5 (0x20): RSRV0             [0x816E0000, 0x81A00000) (3.125 MiB)
 *     - bit6 (0x40): Kernel head       [0xA8000000, 0xAC000000) (64.00 MiB)
 *     - bit7 (0x80): trust_ui/oem_vm   [0xF3800000, 0xFC800000) (144.00 MiB，需 reusable 且无 no-map)
 *     bit1/bit6 与扩展位 bit2/3/4/5/7 默认编译开启，并保留编译宏允许构建期显式传 0 按位锁死。
 *  4. 遇到 audio-pa=、opd2404-blackbox-pa=、memory-outside=0、outside-unused-pil=1、
 *     outside-splash-tail=1、非 Direct-UFS、PREV 回退槽、缺失或残缺 kept 表、畸形 FDT、
 *     或受控区间已与现有 outside 表重叠时，一律熔断返回 0 段。
 */
#ifndef OPD2404_PAD_MEMORY_RECLAIM_H
#define OPD2404_PAD_MEMORY_RECLAIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PAD_ENABLE_STAGE2_MPSS_RECLAIM
#define PAD_ENABLE_STAGE2_MPSS_RECLAIM 1
#endif

#ifndef PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM
#define PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM 1
#endif

#ifndef PAD_ENABLE_EXTENDED_RECLAIM_MASK
#define PAD_ENABLE_EXTENDED_RECLAIM_MASK 1
#endif

#define PAD_RECLAIM_GRANULE             0x4000ULL
#define PAD_RECLAIM_MAX_MEM             32U
#define PAD_RECLAIM_MAX_EXCL            256U
#define PAD_RECLAIM_MAX_WORK            64U
#define PAD_RECLAIM_MAX_OUT             16U
#define PAD_RECLAIM_MAX_OUTSIDE_SLOTS   64U
#define PAD_RECLAIM_MAX_FDT_DEPTH       16U
#define PAD_RECLAIM_MAX_FDT_BYTES       0x200000U
#define PAD_RECLAIM_REGION_COUNT        8U

/* 8 路候选位掩码 */
#define PAD_RECLAIM_BIT_KERNEL_MID      (1U << 0) /* 0x01 */
#define PAD_RECLAIM_BIT_MPSS            (1U << 1) /* 0x02 */
#define PAD_RECLAIM_BIT_TZAPPS_FREE     (1U << 2) /* 0x04 */
#define PAD_RECLAIM_BIT_QDSS            (1U << 3) /* 0x08 */
#define PAD_RECLAIM_BIT_DBI_DUMP        (1U << 4) /* 0x10 */
#define PAD_RECLAIM_BIT_RSRV0           (1U << 5) /* 0x20 */
#define PAD_RECLAIM_BIT_KERNEL_HEAD     (1U << 6) /* 0x40 */
#define PAD_RECLAIM_BIT_VM_CMA          (1U << 7) /* 0x80 */
#define PAD_RECLAIM_ALL_MASK            0xFFU
#define PAD_RECLAIM_EXTENDED_BITS       (PAD_RECLAIM_BIT_TZAPPS_FREE | PAD_RECLAIM_BIT_QDSS | \
                                         PAD_RECLAIM_BIT_DBI_DUMP | PAD_RECLAIM_BIT_RSRV0 | \
                                         PAD_RECLAIM_BIT_VM_CMA)

/* 受控候选域物理边界 */
#define PAD_RECLAIM_KERNEL_BASE         0xA8000000ULL
#define PAD_RECLAIM_KERNEL_END          0xB8000000ULL
#define PAD_RECLAIM_STAGE1_BASE         0xAC000000ULL
#define PAD_RECLAIM_STAGE1_END          0xB6000000ULL
#define PAD_RECLAIM_KERNEL_HEAD_BASE    0xA8000000ULL
#define PAD_RECLAIM_KERNEL_HEAD_END     0xAC000000ULL
#define PAD_RECLAIM_KERNEL_TAIL_BASE    0xB6000000ULL
#define PAD_RECLAIM_KERNEL_TAIL_END     0xB8000000ULL

/* Stage 2 逐节点严格双界包络（下界 + 上界，严防越入 SMEM/HYP 或 PIL/ZAP） */
#define PAD_RECLAIM_MPSS_ALL_BASE       0x86B00000ULL
#define PAD_RECLAIM_MPSS_ALL_END        0x9B000000ULL
#define PAD_RECLAIM_MPSS_DSM_BASE       0x86B00000ULL
#define PAD_RECLAIM_MPSS_DSM_END        0x8B400000ULL
#define PAD_RECLAIM_MPSS_DSM2_BASE      0x8B400000ULL
#define PAD_RECLAIM_MPSS_DSM2_END       0x8BC00000ULL
#define PAD_RECLAIM_MPSS_MEM_BASE       0x8BC00000ULL
#define PAD_RECLAIM_MPSS_MEM_END        0x9B000000ULL

/* 其余 5 路候选严格双界包络 */
#define PAD_RECLAIM_TZAPPS_ENV_BASE     0xD8800000ULL
#define PAD_RECLAIM_TZAPPS_ENV_END      0xF3800000ULL
#define PAD_RECLAIM_TZAPPS_FREE_BASE    0xE1BB0000ULL
#define PAD_RECLAIM_QDSS_BASE           0x82800000ULL
#define PAD_RECLAIM_QDSS_END            0x84800000ULL
#define PAD_RECLAIM_DBI_DUMP_BASE       0xA6100000ULL
#define PAD_RECLAIM_DBI_DUMP_END        0xA7000000ULL
#define PAD_RECLAIM_RSRV0_BASE          0x816E0000ULL
#define PAD_RECLAIM_RSRV0_END           0x81A00000ULL
#define PAD_RECLAIM_TRUST_UI_VM_BASE    0xF3800000ULL
#define PAD_RECLAIM_TRUST_UI_VM_END     0xF7C00000ULL
#define PAD_RECLAIM_OEM_VM_BASE         0xF7C00000ULL
#define PAD_RECLAIM_OEM_VM_END          0xFC800000ULL

/* FDT v17 常量 */
#define PAD_FDT_MAGIC                   0xD00DFEEDU
#define PAD_FDT_BEGIN_NODE              1U
#define PAD_FDT_END_NODE                2U
#define PAD_FDT_PROP                    3U
#define PAD_FDT_NOP                     4U
#define PAD_FDT_END                     9U

/* 独立 EFI 常量副本（避免绑定 UEFI 头文件，与 UEFI Spec 2.x 数值严格一致） */
#define PAD_EFI_RESERVED_MEMORY_TYPE    0U
#define PAD_EFI_MEMORY_WB               0x0000000000000008ULL
#define PAD_EFI_MEMORY_RUNTIME          0x8000000000000000ULL

typedef struct {
	uint64_t base;
	uint64_t size;
} PadPhysRange;

typedef struct {
	PadPhysRange fdt_mem[PAD_RECLAIM_MAX_MEM];   /* 512 B */
	PadPhysRange excl[PAD_RECLAIM_MAX_EXCL];     /* 4,096 B */
	PadPhysRange work_a[PAD_RECLAIM_MAX_WORK];   /* 1,024 B */
	PadPhysRange work_b[PAD_RECLAIM_MAX_WORK];   /* 1,024 B */
} PadReclaimScratch;                             /* 6,656 B */

_Static_assert(sizeof(PadPhysRange) == 16U, "PadPhysRange must be 16 bytes");
_Static_assert(sizeof(PadReclaimScratch) == 6656U, "PadReclaimScratch must be 6656 bytes");

typedef enum {
	PAD_RECLAIM_REASON_OFF = 0,
	PAD_RECLAIM_REASON_OK = 1,
	PAD_RECLAIM_REASON_BAD_BOOT_ARG = 2,
	PAD_RECLAIM_REASON_LOCKED_BY_BUILD = 3,
	PAD_RECLAIM_REASON_UNSAFE_OVERRIDE_ARG = 4,
	PAD_RECLAIM_REASON_CONFLICT_SWITCH = 5,
	PAD_RECLAIM_REASON_NON_DIRECT_UFS = 6,
	PAD_RECLAIM_REASON_PREV_SLOT = 7,
	PAD_RECLAIM_REASON_MISSING_KEPT = 8,
	PAD_RECLAIM_REASON_BAD_FDT = 9,
	PAD_RECLAIM_REASON_OVERLAP_EXISTING = 10,
	PAD_RECLAIM_REASON_OUT_OF_MEMORY = 11,
	PAD_RECLAIM_REASON_EMPTY_RESULT = 12,
	PAD_RECLAIM_REASON_SPAN_OUT_OF_BOUNDS = 13,
	PAD_RECLAIM_REASON_RAW_MAP_REJECT = 14,
	PAD_RECLAIM_REASON_CAPACITY_EXHAUSTED = 15,
} PadReclaimReason;

typedef struct {
	uint32_t kernel_mode; /* 兼容旧参: 0=off, 1=Stage1, 2=Stage3 */
	uint32_t mpss_mode;   /* 兼容旧参: 0=off, 1=Stage2 */
	uint32_t mask;        /* 统一 8 位候选掩码 (bit0..bit7) */
	bool     rw_check;    /* opd2404-reclaim-rw=1: 接管前逐 4 KiB 颗粒物理读写回读清零校验 */
	bool     memory_outside_disabled;
	bool     unsafe_override_seen;
	bool     conflict_switch_seen;
	bool     bad_arg_seen;
	bool     locked_by_build;
} PadReclaimBootPolicy;

typedef struct {
	uint32_t kernel_mode;
	uint32_t mpss_mode;
	uint32_t reclaim_mask;
	bool     rw_check;
	bool     used_prev_slot;
	bool     direct_ufs;
	bool     ramdisk_present;
	bool     payload_disk_verified;
	uint64_t fdt_pa;
	const uint8_t *fdt_bytes;
	size_t   fdt_size;
	const uint8_t *kept_bytes;
	size_t   kept_size;
	const PadPhysRange *existing_outside;
	size_t   existing_outside_count;
	const PadPhysRange *extra_excludes;
	size_t   extra_exclude_count;
	uint64_t span_low;  /* 允许纳入的外部内存总物理下界（如 0x80000000） */
	uint64_t span_high; /* 允许纳入的外部内存总物理上界（如 0x100000000） */
} PadReclaimInput;

typedef struct {
	PadReclaimReason reason;
	uint32_t requested_mask;
	uint32_t fdt_mem_count;
	uint32_t fdt_excl_count;
	uint32_t fdt_rsv_nodes;
	uint32_t fdt_dynamic_nodes;
	uint32_t mpss_disabled_mask;  /* bit0=mpss_mem, bit1=dsm, bit2=dsm2 */
	uint32_t reusable_found_mask; /* bit0=qdss, bit1=trust_ui_vm, bit2=oem_vm */
	uint32_t candidate_count;
	uint64_t candidate_bytes;
	PadPhysRange candidates[PAD_RECLAIM_MAX_OUT];
	uint8_t  candidate_region[PAD_RECLAIM_MAX_OUT]; /* 0..7 对应 bit 编号 */
} PadReclaimResult;

typedef struct {
	uint32_t type;
	uint64_t physical_start;
	uint64_t number_of_pages;
	uint64_t attribute;
} PadEfiMemDescView;

/* 与 board.toml [payload.adt].owned_memory_outside_reserved 完全一致的 13 条固定保护区 */
static const PadPhysRange kPadFixedKeepouts[] = {
	{ 0x80000000ULL, 0x01200000ULL }, /* 1. HYP (gunyah_hyp + cpusys_vm) */
	{ 0x81A00000ULL, 0x00200000ULL }, /* 2. XBL_DT + XBL_Ramdump */
	{ 0x81C00000ULL, 0x000F8000ULL }, /* 3. AOP/cmd-db + PadReserved00 + UEFI_Log/Stage0 + PadReserved01 */
	{ 0x81D00000ULL, 0x00220000ULL }, /* 4. SMEM (2 MiB) + adsp_mhi_region (128 KiB) */
	{ 0x824A0000ULL, 0x00360000ULL }, /* 5. PvmFw + global_sync + tz_stat */
	{ 0x84800000ULL, 0x00200000ULL }, /* 6. qlink_logging_region */
	{ 0x9B000000ULL, 0x08180000ULL }, /* 7. PIL 非 MPSS 活跃子系统 (q6_mpss_dtb/ZAP/Iris33/ADSP/camera/cvp/cdsp) */
	{ 0xA4F00000ULL, 0x00008000ULL }, /* 8. device_info_mem (PadReserved14) */
	{ 0xB7000000ULL, 0x00050000ULL }, /* 9. PadAudio ADSP 32-bit DMA */
	{ 0xB7080000ULL, 0x00040000ULL }, /* 10. PadFastRpc sensorspd DMA */
	{ 0xD4E20000ULL, 0x02DE0000ULL }, /* 11. hwfence-shmem + Display_Reserved */
	{ 0xD8000000ULL, 0x09BB0000ULL }, /* 12. tz_merged + TZApps TZ 私有未授权段 (..0xE1BB0000) */
	{ 0xFF800000ULL, 0x00600000ULL }, /* 13. llcc_lpi_region (PadReserved13) */
};

#define PAD_FIXED_KEEPOUT_COUNT (sizeof(kPadFixedKeepouts) / sizeof(kPadFixedKeepouts[0]))

static inline void
pad_reclaim_zero(void *dst, size_t len)
{
	uint8_t *p = (uint8_t *)dst;
	for (size_t i = 0; i < len; i++) {
		p[i] = 0U;
	}
}

static inline uint32_t
pad_reclaim_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static inline uint64_t
pad_reclaim_be64(const uint8_t *p)
{
	return ((uint64_t)pad_reclaim_be32(p) << 32) | (uint64_t)pad_reclaim_be32(p + 4);
}

static inline uint64_t
pad_reclaim_le64(const uint8_t *p)
{
	return ((uint64_t)p[0]) |
	       ((uint64_t)p[1] << 8) |
	       ((uint64_t)p[2] << 16) |
	       ((uint64_t)p[3] << 24) |
	       ((uint64_t)p[4] << 32) |
	       ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) |
	       ((uint64_t)p[7] << 56);
}

static inline void
pad_reclaim_put_le64(uint8_t *p, uint64_t v)
{
	for (unsigned int i = 0; i < 8U; i++) {
		p[i] = (uint8_t)((v >> (i * 8U)) & 0xFFU);
	}
}

static inline bool
pad_reclaim_streq(const char *a, const char *b)
{
	while (*a && *b && *a == *b) {
		a++;
		b++;
	}
	return (*a == '\0' && *b == '\0');
}

static inline bool
pad_reclaim_strprefix(const char *s, const char *prefix)
{
	while (*prefix) {
		if (*s != *prefix) {
			return false;
		}
		s++;
		prefix++;
	}
	return true;
}

static inline bool
pad_reclaim_mem_node_name(const char *name)
{
	return pad_reclaim_streq(name, "memory") || pad_reclaim_strprefix(name, "memory@");
}

static inline bool
pad_reclaim_node_matches_base(const char *name, const char *base)
{
	if (!pad_reclaim_strprefix(name, base)) {
		return false;
	}
	size_t n = 0;
	while (base[n]) {
		n++;
	}
	return name[n] == '\0' || name[n] == '@';
}

static inline bool
pad_reclaim_add_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
	if (b > UINT64_MAX - a) {
		return true;
	}
	*out = a + b;
	return false;
}

static inline bool
pad_reclaim_ranges_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size)
{
	uint64_t a_end = 0, b_end = 0;
	if (a_size == 0 || b_size == 0) {
		return false;
	}
	if (pad_reclaim_add_overflow(a_base, a_size, &a_end) ||
	    pad_reclaim_add_overflow(b_base, b_size, &b_end)) {
		return true;
	}
	return a_base < b_end && b_base < a_end;
}

static inline bool
pad_reclaim_append_range(PadPhysRange *arr, size_t *count, size_t cap, uint64_t base, uint64_t size)
{
	uint64_t end = 0;
	if (size == 0) {
		return true;
	}
	if (pad_reclaim_add_overflow(base, size, &end)) {
		return false;
	}
	if (*count >= cap) {
		return false;
	}
	arr[*count].base = base;
	arr[*count].size = size;
	(*count)++;
	return true;
}

static inline void
pad_reclaim_sort_and_merge(PadPhysRange *arr, size_t *count)
{
	const size_t n = *count;
	if (n <= 1U) {
		return;
	}
	for (size_t i = 1; i < n; i++) {
		PadPhysRange key = arr[i];
		size_t j = i;
		while (j > 0 && (arr[j - 1].base > key.base ||
		                 (arr[j - 1].base == key.base && arr[j - 1].size > key.size))) {
			arr[j] = arr[j - 1];
			j--;
		}
		arr[j] = key;
	}
	size_t out = 0;
	for (size_t i = 0; i < n; i++) {
		if (arr[i].size == 0) {
			continue;
		}
		if (out == 0) {
			arr[out++] = arr[i];
			continue;
		}
		uint64_t prev_end = arr[out - 1].base + arr[out - 1].size;
		uint64_t cur_end = arr[i].base + arr[i].size;
		if (arr[i].base <= prev_end) {
			if (cur_end > prev_end) {
				arr[out - 1].size = cur_end - arr[out - 1].base;
			}
		} else {
			arr[out++] = arr[i];
		}
	}
	*count = out;
}

static inline bool
pad_reclaim_range_covered(uint64_t req_base, uint64_t req_size,
                          const PadPhysRange *sorted_merged, size_t count)
{
	uint64_t target = 0;
	if (req_size == 0 || pad_reclaim_add_overflow(req_base, req_size, &target)) {
		return false;
	}
	uint64_t cur = req_base;
	for (size_t i = 0; i < count; i++) {
		uint64_t b = sorted_merged[i].base;
		uint64_t e = b + sorted_merged[i].size;
		if (e <= cur) {
			continue;
		}
		if (b > cur) {
			return false;
		}
		if (e >= target) {
			return true;
		}
		cur = e;
	}
	return cur >= target;
}

/* 校验 /chosen/darwinboot-memory-outside-kept 完整覆盖 13 条固定保护区 */
static inline bool
pad_reclaim_validate_kept_table(const uint8_t *kept_bytes, size_t kept_size)
{
	if (!kept_bytes || kept_size == 0 || (kept_size % 16U) != 0 ||
	    kept_size > PAD_RECLAIM_MAX_OUTSIDE_SLOTS * 16U) {
		return false;
	}
	PadPhysRange ranges[PAD_RECLAIM_MAX_OUTSIDE_SLOTS];
	size_t count = 0;
	for (size_t off = 0; off < kept_size; off += 16U) {
		uint64_t base = pad_reclaim_le64(kept_bytes + off);
		uint64_t size = pad_reclaim_le64(kept_bytes + off + 8U);
		uint64_t end = 0;
		if (base == 0 || size == 0 ||
		    (base & (PAD_RECLAIM_GRANULE - 1U)) != 0 ||
		    (size & (PAD_RECLAIM_GRANULE - 1U)) != 0 ||
		    pad_reclaim_add_overflow(base, size, &end)) {
			return false;
		}
		ranges[count].base = base;
		ranges[count].size = size;
		count++;
	}
	pad_reclaim_sort_and_merge(ranges, &count);
	for (size_t i = 0; i < PAD_FIXED_KEEPOUT_COUNT; i++) {
		if (!pad_reclaim_range_covered(kPadFixedKeepouts[i].base,
		                               kPadFixedKeepouts[i].size,
		                               ranges, count)) {
			return false;
		}
	}
	return true;
}

/* 启动参数解析与硬熔断门禁 */
static inline bool
pad_reclaim_token_eq(const char *tok, size_t tok_len, const char *lit)
{
	size_t i = 0;
	while (i < tok_len && lit[i] != '\0') {
		if (tok[i] != lit[i]) {
			return false;
		}
		i++;
	}
	return i == tok_len && lit[i] == '\0';
}

static inline bool
pad_reclaim_parse_u32_exact(const char *s, size_t len, uint32_t *out)
{
	if (len == 0 || len > 10U) {
		return false;
	}
	uint64_t val = 0;
	for (size_t i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return false;
		}
		val = val * 10ULL + (uint64_t)(s[i] - '0');
		if (val > 0xFFFFFFFFULL) {
			return false;
		}
	}
	*out = (uint32_t)val;
	return true;
}

static inline bool
pad_reclaim_parse_u32_auto(const char *s, size_t len, uint32_t *out)
{
	if (len >= 2U && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		if (len == 2U || len > 10U) {
			return false;
		}
		uint64_t val = 0;
		for (size_t i = 2U; i < len; i++) {
			char c = s[i];
			uint32_t d = 0;
			if (c >= '0' && c <= '9') {
				d = (uint32_t)(c - '0');
			} else if (c >= 'a' && c <= 'f') {
				d = 10U + (uint32_t)(c - 'a');
			} else if (c >= 'A' && c <= 'F') {
				d = 10U + (uint32_t)(c - 'A');
			} else {
				return false;
			}
			val = (val << 4) | d;
		}
		*out = (uint32_t)val;
		return true;
	}
	return pad_reclaim_parse_u32_exact(s, len, out);
}

static inline uint32_t
pad_reclaim_build_allowed_mask(void)
{
	uint32_t mask = PAD_RECLAIM_BIT_KERNEL_MID;
#if PAD_ENABLE_STAGE2_MPSS_RECLAIM
	mask |= PAD_RECLAIM_BIT_MPSS;
#endif
#if PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM
	mask |= PAD_RECLAIM_BIT_KERNEL_HEAD;
#endif
#if PAD_ENABLE_EXTENDED_RECLAIM_MASK
	mask |= PAD_RECLAIM_EXTENDED_BITS;
#endif
	return mask;
}

static inline bool
pad_reclaim_mask_locked_by_build(uint32_t mask)
{
	if ((mask & PAD_RECLAIM_BIT_MPSS) != 0U && !PAD_ENABLE_STAGE2_MPSS_RECLAIM) {
		return true;
	}
	if ((mask & PAD_RECLAIM_BIT_KERNEL_HEAD) != 0U && !PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM) {
		return true;
	}
	if ((mask & PAD_RECLAIM_EXTENDED_BITS) != 0U && !PAD_ENABLE_EXTENDED_RECLAIM_MASK) {
		return true;
	}
	return false;
}

static inline void
pad_reclaim_parse_boot_args(const char *boot_args, PadReclaimBootPolicy *out)
{
	pad_reclaim_zero(out, sizeof(*out));
	if (!boot_args) {
		return;
	}
	bool seen_kernel = false;
	bool seen_mpss = false;
	bool seen_mask = false;
	bool seen_rw = false;
	uint32_t raw_mask = 0;
	const char *p = boot_args;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (!*p) {
			break;
		}
		const char *start = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t tok_len = (size_t)(p - start);
		const char *eq = NULL;
		for (size_t i = 0; i < tok_len; i++) {
			if (start[i] == '=') {
				eq = start + i;
				break;
			}
		}
		size_t key_len = eq ? (size_t)(eq - start) : tok_len;
		const char *val = eq ? (eq + 1) : NULL;
		size_t val_len = eq ? (size_t)((start + tok_len) - val) : 0U;

		if (pad_reclaim_token_eq(start, key_len, "audio-pa") ||
		    pad_reclaim_token_eq(start, key_len, "opd2404-blackbox-pa")) {
			out->unsafe_override_seen = true;
		} else if (pad_reclaim_token_eq(start, key_len, "memory-outside")) {
			uint32_t v = 1U;
			if (!eq || !pad_reclaim_parse_u32_exact(val, val_len, &v) || v == 0U) {
				out->memory_outside_disabled = true;
			}
		} else if (pad_reclaim_token_eq(start, key_len, "outside-unused-pil") ||
		           pad_reclaim_token_eq(start, key_len, "outside-splash-tail")) {
			uint32_t v = 0U;
			if (!eq || !pad_reclaim_parse_u32_exact(val, val_len, &v) || v != 0U) {
				out->conflict_switch_seen = true;
			}
		} else if (pad_reclaim_token_eq(start, key_len, "opd2404-reclaim-kernel")) {
			uint32_t v = 0U;
			if (!eq || !pad_reclaim_parse_u32_exact(val, val_len, &v) || v > 2U) {
				out->bad_arg_seen = true;
			} else if (seen_kernel && out->kernel_mode != v) {
				out->bad_arg_seen = true;
			} else {
				seen_kernel = true;
				out->kernel_mode = v;
			}
		} else if (pad_reclaim_token_eq(start, key_len, "opd2404-reclaim-mpss")) {
			uint32_t v = 0U;
			if (!eq || !pad_reclaim_parse_u32_exact(val, val_len, &v) || v > 1U) {
				out->bad_arg_seen = true;
			} else if (seen_mpss && out->mpss_mode != v) {
				out->bad_arg_seen = true;
			} else {
				seen_mpss = true;
				out->mpss_mode = v;
			}
		} else if (pad_reclaim_token_eq(start, key_len, "opd2404-reclaim-mask")) {
			uint32_t v = 0U;
			if (!eq || !pad_reclaim_parse_u32_auto(val, val_len, &v) || (v & ~PAD_RECLAIM_ALL_MASK) != 0U) {
				out->bad_arg_seen = true;
			} else if (seen_mask && raw_mask != v) {
				out->bad_arg_seen = true;
			} else {
				seen_mask = true;
				raw_mask = v;
			}
		} else if (pad_reclaim_token_eq(start, key_len, "opd2404-reclaim-rw")) {
			uint32_t v = 0U;
			if (!eq || !pad_reclaim_parse_u32_exact(val, val_len, &v) || v > 1U) {
				out->bad_arg_seen = true;
			} else if (seen_rw && out->rw_check != (v != 0U)) {
				out->bad_arg_seen = true;
			} else {
				seen_rw = true;
				out->rw_check = (v != 0U);
			}
		}
	}
	if (out->bad_arg_seen) {
		out->mask = 0U;
		out->rw_check = false;
		out->locked_by_build = false;
		return;
	}
	uint32_t mask = 0U;
	if (!seen_mask && !seen_kernel && !seen_mpss) {
		/* 未显式指定回收参数时默认启用当前编译宏允许的全部位（默认 0xff 8 路） */
		mask = pad_reclaim_build_allowed_mask();
	} else {
		mask = raw_mask;
		if (out->kernel_mode == 1U) {
			mask |= PAD_RECLAIM_BIT_KERNEL_MID;
		} else if (out->kernel_mode == 2U) {
			mask |= PAD_RECLAIM_BIT_KERNEL_MID | PAD_RECLAIM_BIT_KERNEL_HEAD;
		}
		if (out->mpss_mode == 1U) {
			mask |= PAD_RECLAIM_BIT_MPSS;
		}
	}
	if (!seen_rw) {
		/* 开启回收时默认启用启动期抽样物理读写校验，允许显式 opd2404-reclaim-rw=0 关闭 */
		out->rw_check = (mask != 0U);
	}
	out->mask = mask;
	out->locked_by_build = pad_reclaim_mask_locked_by_build(mask);
}

/* 区间集合运算：dst = a \ excl */
static inline bool
pad_reclaim_subtract_one(const PadPhysRange *in, size_t in_count,
                         uint64_t sub_base, uint64_t sub_size,
                         PadPhysRange *out, size_t *out_count, size_t out_cap)
{
	uint64_t sub_end = 0;
	if (sub_size == 0) {
		if (in_count > out_cap) {
			return false;
		}
		for (size_t i = 0; i < in_count; i++) {
			out[i] = in[i];
		}
		*out_count = in_count;
		return true;
	}
	if (pad_reclaim_add_overflow(sub_base, sub_size, &sub_end)) {
		return false;
	}
	size_t n = 0;
	for (size_t i = 0; i < in_count; i++) {
		uint64_t b = in[i].base;
		uint64_t e = b + in[i].size;
		if (e <= sub_base || b >= sub_end) {
			if (!pad_reclaim_append_range(out, &n, out_cap, b, in[i].size)) {
				return false;
			}
			continue;
		}
		if (b < sub_base) {
			if (!pad_reclaim_append_range(out, &n, out_cap, b, sub_base - b)) {
				return false;
			}
		}
		if (e > sub_end) {
			if (!pad_reclaim_append_range(out, &n, out_cap, sub_end, e - sub_end)) {
				return false;
			}
		}
	}
	*out_count = n;
	return true;
}

static inline bool
pad_reclaim_intersect_lists(const PadPhysRange *a, size_t a_count,
                            const PadPhysRange *b, size_t b_count,
                            PadPhysRange *out, size_t *out_count, size_t out_cap)
{
	size_t n = 0;
	for (size_t i = 0; i < a_count; i++) {
		uint64_t ab = a[i].base;
		uint64_t ae = ab + a[i].size;
		for (size_t j = 0; j < b_count; j++) {
			uint64_t bb = b[j].base;
			uint64_t be = bb + b[j].size;
			uint64_t lo = (ab > bb) ? ab : bb;
			uint64_t hi = (ae < be) ? ae : be;
			if (lo < hi) {
				if (!pad_reclaim_append_range(out, &n, out_cap, lo, hi - lo)) {
					return false;
				}
			}
		}
	}
	pad_reclaim_sort_and_merge(out, &n);
	*out_count = n;
	return true;
}

/* FDT v17 只读严格解析器（零动态内存） */
typedef struct {
	bool     valid_status_seen;
	bool     is_disabled;
	bool     is_memory_node;
	bool     is_chosen_node;
	bool     is_rsv_root;
	bool     is_rsv_child;
	bool     has_reg;
	bool     has_size;
	bool     has_alloc_ranges;
	bool     has_reusable;
	bool     has_no_map;
	bool     has_initrd_start;
	bool     has_initrd_end;
	uint64_t initrd_start;
	uint64_t initrd_end;
	uint32_t addr_cells;
	uint32_t size_cells;
	bool     has_addr_cells;
	bool     has_size_cells;
	const char *name;
	const uint8_t *reg_ptr;
	uint32_t reg_len;
	const uint8_t *alloc_ptr;
	uint32_t alloc_len;
} PadFdtNodeFrame;

static inline bool
pad_reclaim_read_fdt_cells(const uint8_t *p, uint32_t cells, uint64_t *out)
{
	if (cells == 1U) {
		*out = (uint64_t)pad_reclaim_be32(p);
		return true;
	}
	if (cells == 2U) {
		*out = pad_reclaim_be64(p);
		return true;
	}
	return false;
}

static inline bool
pad_reclaim_parse_fdt_tuples(const uint8_t *ptr, uint32_t len, uint32_t ac, uint32_t sc,
                             PadPhysRange *dst, size_t *dst_count, size_t dst_cap)
{
	if ((ac != 1U && ac != 2U) || (sc != 1U && sc != 2U)) {
		return false;
	}
	uint32_t stride = (ac + sc) * 4U;
	if (len == 0U || (len % stride) != 0U) {
		return false;
	}
	for (uint32_t off = 0; off < len; off += stride) {
		uint64_t base = 0, size = 0;
		if (!pad_reclaim_read_fdt_cells(ptr + off, ac, &base) ||
		    !pad_reclaim_read_fdt_cells(ptr + off + ac * 4U, sc, &size)) {
			return false;
		}
		if (size == 0) {
			continue;
		}
		if (!pad_reclaim_append_range(dst, dst_count, dst_cap, base, size)) {
			return false;
		}
	}
	return true;
}

static inline bool
pad_reclaim_check_mpss_node(const char *name, const uint8_t *reg_ptr, uint32_t reg_len,
                            uint32_t ac, uint32_t sc,
                            PadPhysRange *out_range, uint32_t *out_bit)
{
	uint64_t env_lo = 0, env_hi = 0;
	uint32_t bit = 0;
	if (pad_reclaim_node_matches_base(name, "mpss_dsm_region_2")) {
		env_lo = PAD_RECLAIM_MPSS_DSM2_BASE;
		env_hi = PAD_RECLAIM_MPSS_DSM2_END;
		bit = 4U;
	} else if (pad_reclaim_node_matches_base(name, "mpss_dsm_region")) {
		env_lo = PAD_RECLAIM_MPSS_DSM_BASE;
		env_hi = PAD_RECLAIM_MPSS_DSM_END;
		bit = 2U;
	} else if (pad_reclaim_node_matches_base(name, "mpss_region") ||
	           pad_reclaim_node_matches_base(name, "mpss_mem")) {
		env_lo = PAD_RECLAIM_MPSS_MEM_BASE;
		env_hi = PAD_RECLAIM_MPSS_MEM_END;
		bit = 1U;
	} else {
		return false;
	}
	uint32_t stride = (ac + sc) * 4U;
	if (!reg_ptr || reg_len != stride) {
		return false;
	}
	uint64_t base = 0, size = 0, end = 0;
	if (!pad_reclaim_read_fdt_cells(reg_ptr, ac, &base) ||
	    !pad_reclaim_read_fdt_cells(reg_ptr + ac * 4U, sc, &size) ||
	    size == 0 || pad_reclaim_add_overflow(base, size, &end)) {
		return false;
	}
	if (base < env_lo || end > env_hi) {
		return false;
	}
	out_range->base = base;
	out_range->size = size;
	*out_bit = bit;
	return true;
}

static inline bool
pad_reclaim_check_reusable_node(const char *name, bool has_reusable, bool has_no_map,
                                const uint8_t *reg_ptr, uint32_t reg_len,
                                uint32_t ac, uint32_t sc,
                                PadPhysRange *out_range, uint32_t *out_bit)
{
	if (!has_reusable || has_no_map) {
		return false;
	}
	uint64_t env_lo = 0, env_hi = 0;
	uint32_t bit = 0;
	if (pad_reclaim_node_matches_base(name, "qdss_region")) {
		env_lo = PAD_RECLAIM_QDSS_BASE;
		env_hi = PAD_RECLAIM_QDSS_END;
		bit = 1U;
	} else if (pad_reclaim_node_matches_base(name, "trust_ui_vm_region")) {
		env_lo = PAD_RECLAIM_TRUST_UI_VM_BASE;
		env_hi = PAD_RECLAIM_TRUST_UI_VM_END;
		bit = 2U;
	} else if (pad_reclaim_node_matches_base(name, "oem_vm_region")) {
		env_lo = PAD_RECLAIM_OEM_VM_BASE;
		env_hi = PAD_RECLAIM_OEM_VM_END;
		bit = 4U;
	} else {
		return false;
	}
	uint32_t stride = (ac + sc) * 4U;
	if (!reg_ptr || reg_len != stride) {
		return false;
	}
	uint64_t base = 0, size = 0, end = 0;
	if (!pad_reclaim_read_fdt_cells(reg_ptr, ac, &base) ||
	    !pad_reclaim_read_fdt_cells(reg_ptr + ac * 4U, sc, &size) ||
	    size == 0 || pad_reclaim_add_overflow(base, size, &end)) {
		return false;
	}
	if (base < env_lo || end > env_hi) {
		return false;
	}
	out_range->base = base;
	out_range->size = size;
	*out_bit = bit;
	return true;
}

static inline bool
pad_reclaim_parse_fdt(const uint8_t *fdt, size_t fdt_size,
                      PadReclaimScratch *scratch,
                      size_t *mem_count_out,
                      size_t *excl_count_out,
                      PadPhysRange mpss_nodes[3],
                      uint32_t *mpss_disabled_mask_out,
                      PadPhysRange reusable_nodes[3],
                      uint32_t *reusable_found_mask_out,
                      uint32_t *rsv_nodes_out,
                      uint32_t *dynamic_nodes_out)
{
	if (!fdt || fdt_size < 40U || fdt_size > PAD_RECLAIM_MAX_FDT_BYTES) {
		return false;
	}
	if (pad_reclaim_be32(fdt + 0) != PAD_FDT_MAGIC) {
		return false;
	}
	uint32_t totalsize = pad_reclaim_be32(fdt + 4);
	uint32_t off_struct = pad_reclaim_be32(fdt + 8);
	uint32_t off_strings = pad_reclaim_be32(fdt + 12);
	uint32_t off_rsvmap = pad_reclaim_be32(fdt + 16);
	uint32_t version = pad_reclaim_be32(fdt + 20);
	uint32_t last_comp = pad_reclaim_be32(fdt + 24);
	uint32_t size_strings = pad_reclaim_be32(fdt + 32);
	uint32_t size_struct = pad_reclaim_be32(fdt + 36);

	if (totalsize < 40U || totalsize > fdt_size || version < 17U || last_comp > 17U) {
		return false;
	}
	if ((off_struct & 3U) != 0U || (size_struct & 3U) != 0U || (off_rsvmap & 7U) != 0U) {
		return false;
	}
	if (off_struct < 40U || off_struct > totalsize || size_struct > totalsize - off_struct ||
	    off_strings < 40U || off_strings > totalsize || size_strings > totalsize - off_strings ||
	    off_rsvmap < 40U || off_rsvmap > totalsize) {
		return false;
	}

	size_t mem_count = 0;
	size_t excl_count = 0;
	uint32_t mpss_mask = 0;
	uint32_t reusable_mask = 0;
	uint32_t rsv_nodes = 0;
	uint32_t dynamic_nodes = 0;

	/* 1. 解析 /memreserve/ 表 */
	bool rsv_terminated = false;
	for (uint32_t off = off_rsvmap; off + 16U <= totalsize; off += 16U) {
		uint64_t addr = pad_reclaim_be64(fdt + off);
		uint64_t size = pad_reclaim_be64(fdt + off + 8U);
		if (addr == 0ULL && size == 0ULL) {
			rsv_terminated = true;
			break;
		}
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL, addr, size)) {
			return false;
		}
	}
	if (!rsv_terminated) {
		return false;
	}

	/* 2. 遍历 FDT 结构树 */
	PadFdtNodeFrame stack[PAD_RECLAIM_MAX_FDT_DEPTH];
	uint32_t depth = 0;
	uint32_t root_ac = 2U, root_sc = 2U;
	uint32_t rsv_ac = 2U, rsv_sc = 2U;
	bool saw_end = false;
	uint32_t pos = off_struct;
	const uint32_t struct_end = off_struct + size_struct;

	while (pos + 4U <= struct_end) {
		uint32_t token = pad_reclaim_be32(fdt + pos);
		pos += 4U;

		if (token == PAD_FDT_NOP) {
			continue;
		}
		if (token == PAD_FDT_END) {
			if (depth != 0U) {
				return false;
			}
			saw_end = true;
			break;
		}
		if (token == PAD_FDT_BEGIN_NODE) {
			if (depth >= PAD_RECLAIM_MAX_FDT_DEPTH) {
				return false;
			}
			const char *name = (const char *)(fdt + pos);
			uint32_t name_end = pos;
			while (name_end < struct_end && fdt[name_end] != 0U) {
				name_end++;
			}
			if (name_end >= struct_end) {
				return false;
			}
			pos = (name_end + 1U + 3U) & ~3U;
			if (pos > struct_end) {
				return false;
			}

			PadFdtNodeFrame *fr = &stack[depth];
			pad_reclaim_zero(fr, sizeof(*fr));
			fr->name = name;
			fr->addr_cells = 2U;
			fr->size_cells = 2U;
			if (depth == 1U) {
				if (pad_reclaim_mem_node_name(name)) {
					fr->is_memory_node = true;
				} else if (pad_reclaim_streq(name, "chosen")) {
					fr->is_chosen_node = true;
				} else if (pad_reclaim_streq(name, "reserved-memory")) {
					fr->is_rsv_root = true;
				}
			} else if (depth == 2U && stack[1].is_rsv_root) {
				fr->is_rsv_child = true;
				rsv_nodes++;
			}
			depth++;
			continue;
		}
		if (token == PAD_FDT_PROP) {
			if (depth == 0U || pos + 8U > struct_end) {
				return false;
			}
			uint32_t prop_len = pad_reclaim_be32(fdt + pos);
			uint32_t name_off = pad_reclaim_be32(fdt + pos + 4U);
			pos += 8U;
			uint32_t aligned_len = (prop_len + 3U) & ~3U;
			if (aligned_len < prop_len || prop_len > struct_end - pos || aligned_len > struct_end - pos) {
				return false;
			}
			if (name_off >= size_strings) {
				return false;
			}
			const char *pname = (const char *)(fdt + off_strings + name_off);
			uint32_t scan = name_off;
			while (scan < size_strings && fdt[off_strings + scan] != 0U) {
				scan++;
			}
			if (scan >= size_strings) {
				return false;
			}
			const uint8_t *pval = fdt + pos;
			pos += aligned_len;

			PadFdtNodeFrame *fr = &stack[depth - 1U];
			if (pad_reclaim_streq(pname, "#address-cells")) {
				if (prop_len != 4U) {
					return false;
				}
				uint32_t v = pad_reclaim_be32(pval);
				if (v != 1U && v != 2U) {
					if (depth == 1U || fr->is_rsv_root) {
						return false;
					}
				} else {
					fr->addr_cells = v;
					fr->has_addr_cells = true;
					if (depth == 1U) {
						root_ac = v;
					} else if (fr->is_rsv_root) {
						rsv_ac = v;
					}
				}
			} else if (pad_reclaim_streq(pname, "#size-cells")) {
				if (prop_len != 4U) {
					return false;
				}
				uint32_t v = pad_reclaim_be32(pval);
				if (v != 1U && v != 2U) {
					if (depth == 1U || fr->is_rsv_root) {
						return false;
					}
				} else {
					fr->size_cells = v;
					fr->has_size_cells = true;
					if (depth == 1U) {
						root_sc = v;
					} else if (fr->is_rsv_root) {
						rsv_sc = v;
					}
				}
			} else if (fr->is_rsv_root && pad_reclaim_streq(pname, "ranges")) {
				if (prop_len != 0U) {
					return false;
				}
			} else if (depth == 2U && pad_reclaim_streq(pname, "device_type")) {
				if (prop_len >= 7U && pval[prop_len - 1U] == 0U &&
				    pad_reclaim_streq((const char *)pval, "memory")) {
					fr->is_memory_node = true;
				}
			} else if ((fr->is_memory_node || fr->is_rsv_child) && pad_reclaim_streq(pname, "status")) {
				if (prop_len == 0U || pval[prop_len - 1U] != 0U) {
					return false;
				}
				const char *st = (const char *)pval;
				if (pad_reclaim_streq(st, "okay") || pad_reclaim_streq(st, "ok")) {
					fr->valid_status_seen = true;
					fr->is_disabled = false;
				} else if (pad_reclaim_streq(st, "disabled")) {
					fr->valid_status_seen = true;
					fr->is_disabled = true;
				} else {
					return false;
				}
			} else if ((fr->is_memory_node || fr->is_rsv_child) && pad_reclaim_streq(pname, "reg")) {
				fr->has_reg = true;
				fr->reg_ptr = pval;
				fr->reg_len = prop_len;
			} else if (fr->is_rsv_child && pad_reclaim_streq(pname, "size")) {
				fr->has_size = true;
			} else if (fr->is_rsv_child && pad_reclaim_streq(pname, "alloc-ranges")) {
				fr->has_alloc_ranges = true;
				fr->alloc_ptr = pval;
				fr->alloc_len = prop_len;
			} else if (fr->is_rsv_child && pad_reclaim_streq(pname, "reusable")) {
				fr->has_reusable = true;
			} else if (fr->is_rsv_child && pad_reclaim_streq(pname, "no-map")) {
				fr->has_no_map = true;
			} else if (fr->is_chosen_node && pad_reclaim_streq(pname, "linux,initrd-start")) {
				if (prop_len == 4U) {
					fr->initrd_start = (uint64_t)pad_reclaim_be32(pval);
				} else if (prop_len == 8U) {
					fr->initrd_start = pad_reclaim_be64(pval);
				} else {
					return false;
				}
				fr->has_initrd_start = true;
			} else if (fr->is_chosen_node && pad_reclaim_streq(pname, "linux,initrd-end")) {
				if (prop_len == 4U) {
					fr->initrd_end = (uint64_t)pad_reclaim_be32(pval);
				} else if (prop_len == 8U) {
					fr->initrd_end = pad_reclaim_be64(pval);
				} else {
					return false;
				}
				fr->has_initrd_end = true;
			}
			continue;
		}
		if (token == PAD_FDT_END_NODE) {
			if (depth == 0U) {
				return false;
			}
			depth--;
			PadFdtNodeFrame *fr = &stack[depth];

			if (fr->is_memory_node && !fr->is_disabled) {
				if (!fr->has_reg) {
					return false;
				}
				if (!pad_reclaim_parse_fdt_tuples(fr->reg_ptr, fr->reg_len,
				                                  root_ac, root_sc,
				                                  scratch->fdt_mem, &mem_count,
				                                  PAD_RECLAIM_MAX_MEM)) {
					return false;
				}
			} else if (fr->is_chosen_node) {
				if (fr->has_initrd_start != fr->has_initrd_end) {
					return false;
				}
				if (fr->has_initrd_start) {
					if (fr->initrd_end < fr->initrd_start) {
						return false;
					}
					if (fr->initrd_end > fr->initrd_start) {
						if (!pad_reclaim_append_range(scratch->excl, &excl_count,
						                              PAD_RECLAIM_MAX_EXCL,
						                              fr->initrd_start,
						                              fr->initrd_end - fr->initrd_start)) {
							return false;
						}
					}
				}
			} else if (fr->is_rsv_child) {
				if (!fr->is_disabled) {
					if (fr->has_reg) {
						PadPhysRange rr = { 0, 0 };
						uint32_t rbit = 0;
						if (pad_reclaim_check_reusable_node(fr->name, fr->has_reusable, fr->has_no_map,
						                                    fr->reg_ptr, fr->reg_len,
						                                    rsv_ac, rsv_sc, &rr, &rbit)) {
							uint32_t idx = (rbit == 1U) ? 0U : (rbit == 2U ? 1U : 2U);
							if ((reusable_mask & rbit) != 0U) {
								return false;
							}
							reusable_nodes[idx] = rr;
							reusable_mask |= rbit;
						} else {
							/* 其余全部活跃静态节点（含其他 reusable 节点或带 no-map 者）无条件排除 */
							if (!pad_reclaim_parse_fdt_tuples(fr->reg_ptr, fr->reg_len,
							                                  rsv_ac, rsv_sc,
							                                  scratch->excl, &excl_count,
							                                  PAD_RECLAIM_MAX_EXCL)) {
								return false;
							}
						}
					} else if (fr->has_size || fr->has_alloc_ranges) {
						dynamic_nodes++;
					}
				} else if (fr->has_reg) {
					PadPhysRange mpss_r = { 0, 0 };
					uint32_t bit = 0;
					if (pad_reclaim_check_mpss_node(fr->name, fr->reg_ptr, fr->reg_len,
					                                rsv_ac, rsv_sc, &mpss_r, &bit)) {
						uint32_t idx = (bit == 1U) ? 0U : (bit == 2U ? 1U : 2U);
						if ((mpss_mask & bit) != 0U) {
							return false;
						}
						mpss_nodes[idx] = mpss_r;
						mpss_mask |= bit;
					} else if (pad_reclaim_node_matches_base(fr->name, "mpss_dsm_region_2") ||
					           pad_reclaim_node_matches_base(fr->name, "mpss_dsm_region") ||
					           pad_reclaim_node_matches_base(fr->name, "mpss_region") ||
					           pad_reclaim_node_matches_base(fr->name, "mpss_mem")) {
						return false;
					}
				}
			}
			continue;
		}
		return false;
	}

	if (!saw_end || depth != 0U || mem_count == 0U) {
		return false;
	}

	pad_reclaim_sort_and_merge(scratch->fdt_mem, &mem_count);
	pad_reclaim_sort_and_merge(scratch->excl, &excl_count);
	*mem_count_out = mem_count;
	*excl_count_out = excl_count;
	*mpss_disabled_mask_out = mpss_mask;
	*reusable_found_mask_out = reusable_mask;
	*rsv_nodes_out = rsv_nodes;
	*dynamic_nodes_out = dynamic_nodes;
	return true;
}

static inline size_t
pad_reclaim_seed_for_bit(uint32_t bit_idx,
                         const PadPhysRange mpss_nodes[3], uint32_t mpss_mask,
                         const PadPhysRange reusable_nodes[3], uint32_t reusable_mask,
                         PadPhysRange out[3])
{
	size_t n = 0;
	switch (bit_idx) {
	case 0U: /* Kernel mid */
		out[n].base = PAD_RECLAIM_STAGE1_BASE;
		out[n].size = PAD_RECLAIM_STAGE1_END - PAD_RECLAIM_STAGE1_BASE;
		n++;
		break;
	case 1U: /* MPSS + DSM1/2 */
		if ((mpss_mask & 1U) == 0U) {
			return 0U;
		}
		for (uint32_t idx = 0; idx < 3U; idx++) {
			if ((mpss_mask & (1U << idx)) != 0U) {
				out[n++] = mpss_nodes[idx];
			}
		}
		break;
	case 2U: /* TZApps ABL-granted free half (动态与 /memory 求交) */
		out[n].base = PAD_RECLAIM_TZAPPS_ENV_BASE;
		out[n].size = PAD_RECLAIM_TZAPPS_ENV_END - PAD_RECLAIM_TZAPPS_ENV_BASE;
		n++;
		break;
	case 3U: /* QDSS reusable */
		if ((reusable_mask & 1U) != 0U) {
			out[n++] = reusable_nodes[0];
		}
		break;
	case 4U: /* DBI_Dump */
		out[n].base = PAD_RECLAIM_DBI_DUMP_BASE;
		out[n].size = PAD_RECLAIM_DBI_DUMP_END - PAD_RECLAIM_DBI_DUMP_BASE;
		n++;
		break;
	case 5U: /* RSRV0 */
		out[n].base = PAD_RECLAIM_RSRV0_BASE;
		out[n].size = PAD_RECLAIM_RSRV0_END - PAD_RECLAIM_RSRV0_BASE;
		n++;
		break;
	case 6U: /* Kernel head */
		out[n].base = PAD_RECLAIM_KERNEL_HEAD_BASE;
		out[n].size = PAD_RECLAIM_KERNEL_HEAD_END - PAD_RECLAIM_KERNEL_HEAD_BASE;
		n++;
		break;
	case 7U: /* trust_ui_vm + oem_vm reusable */
		if ((reusable_mask & 2U) != 0U) {
			out[n++] = reusable_nodes[1];
		}
		if ((reusable_mask & 4U) != 0U) {
			out[n++] = reusable_nodes[2];
		}
		break;
	default:
		break;
	}
	return n;
}

/* 核心求解入口：执行全部门控、Entry FDT 解析、逐位求交与扣减、16 KiB 向内对齐与区段标注 */
static inline PadReclaimReason
pad_reclaim_solve(const PadReclaimInput *in,
                  const char *boot_args,
                  PadReclaimScratch *scratch,
                  PadReclaimResult *res)
{
	pad_reclaim_zero(res, sizeof(*res));
	if (!in) {
		res->reason = PAD_RECLAIM_REASON_BAD_BOOT_ARG;
		return res->reason;
	}

	PadReclaimBootPolicy pol;
	pad_reclaim_parse_boot_args(boot_args, &pol);

	uint32_t mask = 0U;
	if (boot_args != NULL) {
		mask = pol.mask;
	} else {
		mask = in->reclaim_mask;
		if (in->kernel_mode == 1U) {
			mask |= PAD_RECLAIM_BIT_KERNEL_MID;
		} else if (in->kernel_mode == 2U) {
			mask |= PAD_RECLAIM_BIT_KERNEL_MID | PAD_RECLAIM_BIT_KERNEL_HEAD;
		} else if (in->kernel_mode > 2U) {
			res->reason = PAD_RECLAIM_REASON_BAD_BOOT_ARG;
			return res->reason;
		}
		if (in->mpss_mode == 1U) {
			mask |= PAD_RECLAIM_BIT_MPSS;
		} else if (in->mpss_mode > 1U) {
			res->reason = PAD_RECLAIM_REASON_BAD_BOOT_ARG;
			return res->reason;
		}
	}

	if (pol.bad_arg_seen || (mask & ~PAD_RECLAIM_ALL_MASK) != 0U) {
		res->reason = PAD_RECLAIM_REASON_BAD_BOOT_ARG;
		return res->reason;
	}
	res->requested_mask = mask;
	if (mask == 0U) {
		res->reason = PAD_RECLAIM_REASON_OFF;
		return res->reason;
	}
	if (pol.locked_by_build || pad_reclaim_mask_locked_by_build(mask)) {
		res->reason = PAD_RECLAIM_REASON_LOCKED_BY_BUILD;
		return res->reason;
	}
	if (in->used_prev_slot) {
		res->reason = PAD_RECLAIM_REASON_PREV_SLOT;
		return res->reason;
	}
	if (!in->direct_ufs || in->ramdisk_present || in->payload_disk_verified) {
		res->reason = PAD_RECLAIM_REASON_NON_DIRECT_UFS;
		return res->reason;
	}
	if (pol.unsafe_override_seen) {
		res->reason = PAD_RECLAIM_REASON_UNSAFE_OVERRIDE_ARG;
		return res->reason;
	}
	if (pol.memory_outside_disabled || pol.conflict_switch_seen) {
		res->reason = PAD_RECLAIM_REASON_CONFLICT_SWITCH;
		return res->reason;
	}
	if (!pad_reclaim_validate_kept_table(in->kept_bytes, in->kept_size)) {
		res->reason = PAD_RECLAIM_REASON_MISSING_KEPT;
		return res->reason;
	}
	if (!scratch) {
		res->reason = PAD_RECLAIM_REASON_OUT_OF_MEMORY;
		return res->reason;
	}
	pad_reclaim_zero(scratch, sizeof(*scratch));

	size_t fdt_mem_count = 0;
	size_t excl_count = 0;
	PadPhysRange mpss_nodes[3];
	PadPhysRange reusable_nodes[3];
	pad_reclaim_zero(mpss_nodes, sizeof(mpss_nodes));
	pad_reclaim_zero(reusable_nodes, sizeof(reusable_nodes));
	uint32_t mpss_mask = 0, reusable_mask = 0, rsv_nodes = 0, dynamic_nodes = 0;
	if (!pad_reclaim_parse_fdt(in->fdt_bytes, in->fdt_size, scratch,
	                           &fdt_mem_count, &excl_count,
	                           mpss_nodes, &mpss_mask,
	                           reusable_nodes, &reusable_mask,
	                           &rsv_nodes, &dynamic_nodes)) {
		res->reason = PAD_RECLAIM_REASON_BAD_FDT;
		return res->reason;
	}
	res->fdt_mem_count = (uint32_t)fdt_mem_count;
	res->fdt_rsv_nodes = rsv_nodes;
	res->fdt_dynamic_nodes = dynamic_nodes;
	res->mpss_disabled_mask = mpss_mask;
	res->reusable_found_mask = reusable_mask;

	/* 未被本轮掩码选中的 reusable 节点必须保持在排除集内 */
	if ((reusable_mask & 1U) != 0U && (mask & PAD_RECLAIM_BIT_QDSS) == 0U) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              reusable_nodes[0].base, reusable_nodes[0].size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	if ((reusable_mask & 2U) != 0U && (mask & PAD_RECLAIM_BIT_VM_CMA) == 0U) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              reusable_nodes[1].base, reusable_nodes[1].size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	if ((reusable_mask & 4U) != 0U && (mask & PAD_RECLAIM_BIT_VM_CMA) == 0U) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              reusable_nodes[2].base, reusable_nodes[2].size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}

	/* 检查现有 outside 表不得与任一本轮请求候选域重叠（防 P0-1 孤岛/双采） */
	for (uint32_t b = 0; b < PAD_RECLAIM_REGION_COUNT; b++) {
		if ((mask & (1U << b)) == 0U) {
			continue;
		}
		PadPhysRange seeds[3];
		size_t sn = pad_reclaim_seed_for_bit(b, mpss_nodes, mpss_mask, reusable_nodes, reusable_mask, seeds);
		for (size_t i = 0; i < in->existing_outside_count; i++) {
			for (size_t j = 0; j < sn; j++) {
				if (pad_reclaim_ranges_overlap(in->existing_outside[i].base,
				                               in->existing_outside[i].size,
				                               seeds[j].base, seeds[j].size)) {
					res->reason = PAD_RECLAIM_REASON_OVERLAP_EXISTING;
					return res->reason;
				}
			}
		}
	}

	/* 补齐硬排除集合：Entry FDT、Kernel 尾部、未启用的 Kernel 前段、13 条固定保护、kept 表、额外排除、既有 outside */
	if (in->fdt_pa != 0ULL && in->fdt_size > 0U) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              in->fdt_pa, (uint64_t)in->fdt_size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
	                              PAD_RECLAIM_KERNEL_TAIL_BASE,
	                              PAD_RECLAIM_KERNEL_TAIL_END - PAD_RECLAIM_KERNEL_TAIL_BASE)) {
		res->reason = PAD_RECLAIM_REASON_BAD_FDT;
		return res->reason;
	}
	if ((mask & PAD_RECLAIM_BIT_KERNEL_HEAD) == 0U) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              PAD_RECLAIM_KERNEL_HEAD_BASE,
		                              PAD_RECLAIM_KERNEL_HEAD_END - PAD_RECLAIM_KERNEL_HEAD_BASE)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	for (size_t i = 0; i < PAD_FIXED_KEEPOUT_COUNT; i++) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              kPadFixedKeepouts[i].base, kPadFixedKeepouts[i].size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	for (size_t off = 0; off < in->kept_size; off += 16U) {
		uint64_t kb = pad_reclaim_le64(in->kept_bytes + off);
		uint64_t ks = pad_reclaim_le64(in->kept_bytes + off + 8U);
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL, kb, ks)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	for (size_t i = 0; i < in->extra_exclude_count; i++) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              in->extra_excludes[i].base, in->extra_excludes[i].size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	for (size_t i = 0; i < in->existing_outside_count; i++) {
		if (!pad_reclaim_append_range(scratch->excl, &excl_count, PAD_RECLAIM_MAX_EXCL,
		                              in->existing_outside[i].base, in->existing_outside[i].size)) {
			res->reason = PAD_RECLAIM_REASON_BAD_FDT;
			return res->reason;
		}
	}
	pad_reclaim_sort_and_merge(scratch->excl, &excl_count);
	res->fdt_excl_count = (uint32_t)excl_count;

	/* 逐位独立求解与标注（保证每位互不混并，单路拒绝不影响其余 7 路观测） */
	size_t out_count = 0;
	uint64_t total_bytes = 0;
	for (uint32_t b = 0; b < PAD_RECLAIM_REGION_COUNT; b++) {
		if ((mask & (1U << b)) == 0U) {
			continue;
		}
		PadPhysRange seeds[3];
		size_t sn = pad_reclaim_seed_for_bit(b, mpss_nodes, mpss_mask, reusable_nodes, reusable_mask, seeds);
		if (sn == 0U) {
			continue;
		}
		for (size_t i = 0; i < sn; i++) {
			scratch->work_a[i] = seeds[i];
		}
		size_t cur_count = 0;
		if (!pad_reclaim_intersect_lists(scratch->work_a, sn,
		                                 scratch->fdt_mem, fdt_mem_count,
		                                 scratch->work_b, &cur_count, PAD_RECLAIM_MAX_WORK)) {
			res->reason = PAD_RECLAIM_REASON_OUT_OF_MEMORY;
			return res->reason;
		}
		PadPhysRange *src = scratch->work_b;
		PadPhysRange *dst = scratch->work_a;
		for (size_t i = 0; i < excl_count && cur_count > 0U; i++) {
			size_t next_count = 0;
			if (!pad_reclaim_subtract_one(src, cur_count,
			                              scratch->excl[i].base, scratch->excl[i].size,
			                              dst, &next_count, PAD_RECLAIM_MAX_WORK)) {
				res->reason = PAD_RECLAIM_REASON_OUT_OF_MEMORY;
				return res->reason;
			}
			PadPhysRange *tmp = src;
			src = dst;
			dst = tmp;
			cur_count = next_count;
		}
		pad_reclaim_sort_and_merge(src, &cur_count);
		for (size_t i = 0; i < cur_count; i++) {
			uint64_t raw_b = src[i].base;
			uint64_t raw_e = raw_b + src[i].size;
			uint64_t aligned_b = (raw_b + (PAD_RECLAIM_GRANULE - 1U)) & ~(PAD_RECLAIM_GRANULE - 1U);
			uint64_t aligned_e = raw_e & ~(PAD_RECLAIM_GRANULE - 1U);
			if (aligned_b >= aligned_e) {
				continue;
			}
			if (in->span_high > in->span_low) {
				if (aligned_b < in->span_low || aligned_e > in->span_high) {
					res->reason = PAD_RECLAIM_REASON_SPAN_OUT_OF_BOUNDS;
					res->candidate_count = 0U;
					res->candidate_bytes = 0ULL;
					return res->reason;
				}
			}
			if (out_count >= PAD_RECLAIM_MAX_OUT) {
				res->reason = PAD_RECLAIM_REASON_OUT_OF_MEMORY;
				res->candidate_count = 0U;
				res->candidate_bytes = 0ULL;
				return res->reason;
			}
			res->candidates[out_count].base = aligned_b;
			res->candidates[out_count].size = aligned_e - aligned_b;
			res->candidate_region[out_count] = (uint8_t)b;
			total_bytes += (aligned_e - aligned_b);
			out_count++;
		}
	}

	if (out_count == 0U) {
		res->reason = PAD_RECLAIM_REASON_EMPTY_RESULT;
		return res->reason;
	}
	res->candidate_count = (uint32_t)out_count;
	res->candidate_bytes = total_bytes;
	res->reason = PAD_RECLAIM_REASON_OK;
	return res->reason;
}

/*
 * P0-1 原始 EFI MemoryMap 严格复核（零堆分配）：
 *  - 仅扫描 RawMapSize 内的原始描述符；
 *  - 拒绝与 [first, last) 相交的任何非 EfiReservedMemoryType、EFI_MEMORY_RUNTIME、
 *    缺 EFI_MEMORY_WB（require_wb=true 时）、或互相重叠的描述符；
 *  - 验证合法描述符无缝连续覆盖整个 [first, last)。
 */
static inline bool
pad_reclaim_validate_raw_efi_reserved(const PadEfiMemDescView *descs, size_t desc_count,
                                      uint64_t first, uint64_t last, bool require_wb)
{
	if (!descs || desc_count == 0U || last <= first) {
		return false;
	}
	uint64_t cursor = first;
	for (size_t i = 0; i < desc_count; i++) {
		uint64_t b = descs[i].physical_start;
		uint64_t len = descs[i].number_of_pages * 0x1000ULL;
		uint64_t e = 0;
		if (descs[i].number_of_pages == 0U || len / 0x1000ULL != descs[i].number_of_pages ||
		    pad_reclaim_add_overflow(b, len, &e)) {
			return false;
		}
		if (e <= first || b >= last) {
			continue;
		}
		if (descs[i].type != PAD_EFI_RESERVED_MEMORY_TYPE) {
			return false;
		}
		if ((descs[i].attribute & PAD_EFI_MEMORY_RUNTIME) != 0ULL) {
			return false;
		}
		if (require_wb && (descs[i].attribute & PAD_EFI_MEMORY_WB) == 0ULL) {
			return false;
		}
		for (size_t j = i + 1U; j < desc_count; j++) {
			uint64_t jb = descs[j].physical_start;
			uint64_t jlen = descs[j].number_of_pages * 0x1000ULL;
			uint64_t je = 0;
			if (descs[j].number_of_pages == 0U || jlen / 0x1000ULL != descs[j].number_of_pages ||
			    pad_reclaim_add_overflow(jb, jlen, &je)) {
				return false;
			}
			uint64_t lo = (b > jb) ? b : jb;
			uint64_t hi = (e < je) ? e : je;
			if (lo < first) {
				lo = first;
			}
			if (hi > last) {
				hi = last;
			}
			if (lo < hi) {
				return false;
			}
		}
	}
	while (cursor < last) {
		bool advanced = false;
		for (size_t i = 0; i < desc_count; i++) {
			uint64_t b = descs[i].physical_start;
			uint64_t e = b + descs[i].number_of_pages * 0x1000ULL;
			if (b <= cursor && e > cursor) {
				cursor = (e < last) ? e : last;
				advanced = true;
				break;
			}
		}
		if (!advanced) {
			return false;
		}
	}
	return true;
}

/*
 * P0-1 / P0-2 最终 outside 表统一禁区过滤（原地无堆分配）：
 *  - 将全部受控候选域减去 Approved 后的禁区 + 13 条固定硬保护 + 全局运行态排除，
 *    从 darwinboot-memory-outside 表的 64 槽中全部扣除、16 KiB 向内对齐并清空尾部空槽。
 */
static inline bool
pad_reclaim_filter_outside_table(uint8_t *table_bytes, size_t max_slots,
                                 const PadPhysRange *approved, size_t approved_count,
                                 const PadPhysRange *global_excludes, size_t global_exclude_count,
                                 size_t *out_slot_count, uint64_t *out_total_bytes)
{
	if (!table_bytes || max_slots == 0U || max_slots > PAD_RECLAIM_MAX_OUTSIDE_SLOTS) {
		return false;
	}
	PadPhysRange cur_a[PAD_RECLAIM_MAX_OUTSIDE_SLOTS];
	PadPhysRange cur_b[PAD_RECLAIM_MAX_OUTSIDE_SLOTS];
	size_t cur_count = 0;

	for (size_t i = 0; i < max_slots; i++) {
		uint64_t b = pad_reclaim_le64(table_bytes + i * 16U);
		uint64_t s = pad_reclaim_le64(table_bytes + i * 16U + 8U);
		if (b == 0ULL && s == 0ULL) {
			continue;
		}
		if (!pad_reclaim_append_range(cur_a, &cur_count, PAD_RECLAIM_MAX_OUTSIDE_SLOTS, b, s)) {
			return false;
		}
	}
	pad_reclaim_sort_and_merge(cur_a, &cur_count);

	/* 构造全部受控候选域禁区 = ControlledDomain \ Approved */
	PadPhysRange dom_a[PAD_RECLAIM_MAX_WORK];
	PadPhysRange dom_b[PAD_RECLAIM_MAX_WORK];
	size_t dom_count = 0;
	(void)pad_reclaim_append_range(dom_a, &dom_count, PAD_RECLAIM_MAX_WORK,
	                               PAD_RECLAIM_RSRV0_BASE, PAD_RECLAIM_RSRV0_END - PAD_RECLAIM_RSRV0_BASE);
	(void)pad_reclaim_append_range(dom_a, &dom_count, PAD_RECLAIM_MAX_WORK,
	                               PAD_RECLAIM_QDSS_BASE, PAD_RECLAIM_QDSS_END - PAD_RECLAIM_QDSS_BASE);
	(void)pad_reclaim_append_range(dom_a, &dom_count, PAD_RECLAIM_MAX_WORK,
	                               PAD_RECLAIM_MPSS_ALL_BASE, PAD_RECLAIM_MPSS_ALL_END - PAD_RECLAIM_MPSS_ALL_BASE);
	(void)pad_reclaim_append_range(dom_a, &dom_count, PAD_RECLAIM_MAX_WORK,
	                               PAD_RECLAIM_DBI_DUMP_BASE, PAD_RECLAIM_DBI_DUMP_END - PAD_RECLAIM_DBI_DUMP_BASE);
	(void)pad_reclaim_append_range(dom_a, &dom_count, PAD_RECLAIM_MAX_WORK,
	                               PAD_RECLAIM_KERNEL_BASE, PAD_RECLAIM_KERNEL_END - PAD_RECLAIM_KERNEL_BASE);
	(void)pad_reclaim_append_range(dom_a, &dom_count, PAD_RECLAIM_MAX_WORK,
	                               PAD_RECLAIM_TZAPPS_FREE_BASE, PAD_RECLAIM_OEM_VM_END - PAD_RECLAIM_TZAPPS_FREE_BASE);
	PadPhysRange *dsrc = dom_a;
	PadPhysRange *ddst = dom_b;
	for (size_t i = 0; i < approved_count && dom_count > 0U; i++) {
		size_t next_n = 0;
		if (!pad_reclaim_subtract_one(dsrc, dom_count,
		                              approved[i].base, approved[i].size,
		                              ddst, &next_n, PAD_RECLAIM_MAX_WORK)) {
			return false;
		}
		PadPhysRange *t = dsrc;
		dsrc = ddst;
		ddst = t;
		dom_count = next_n;
	}

	PadPhysRange *src = cur_a;
	PadPhysRange *dst = cur_b;
	/* 1. 扣除 (受控域 \ Approved) */
	for (size_t i = 0; i < dom_count && cur_count > 0U; i++) {
		size_t next_n = 0;
		if (!pad_reclaim_subtract_one(src, cur_count, dsrc[i].base, dsrc[i].size,
		                              dst, &next_n, PAD_RECLAIM_MAX_OUTSIDE_SLOTS)) {
			return false;
		}
		PadPhysRange *t = src;
		src = dst;
		dst = t;
		cur_count = next_n;
	}
	/* 2. 扣除 13 条固定硬保护区 */
	for (size_t i = 0; i < PAD_FIXED_KEEPOUT_COUNT && cur_count > 0U; i++) {
		size_t next_n = 0;
		if (!pad_reclaim_subtract_one(src, cur_count,
		                              kPadFixedKeepouts[i].base, kPadFixedKeepouts[i].size,
		                              dst, &next_n, PAD_RECLAIM_MAX_OUTSIDE_SLOTS)) {
			return false;
		}
		PadPhysRange *t = src;
		src = dst;
		dst = t;
		cur_count = next_n;
	}
	/* 3. 扣除全局运行态排除（Entry FDT、Inputs、GOP 等） */
	for (size_t i = 0; i < global_exclude_count && cur_count > 0U; i++) {
		size_t next_n = 0;
		if (!pad_reclaim_subtract_one(src, cur_count,
		                              global_excludes[i].base, global_excludes[i].size,
		                              dst, &next_n, PAD_RECLAIM_MAX_OUTSIDE_SLOTS)) {
			return false;
		}
		PadPhysRange *t = src;
		src = dst;
		dst = t;
		cur_count = next_n;
	}

	/* 16 KiB 向内对齐并回写，尾部清零 */
	size_t written = 0;
	uint64_t total = 0;
	pad_reclaim_zero(table_bytes, max_slots * 16U);
	for (size_t i = 0; i < cur_count; i++) {
		uint64_t b = (src[i].base + (PAD_RECLAIM_GRANULE - 1U)) & ~(PAD_RECLAIM_GRANULE - 1U);
		uint64_t e = (src[i].base + src[i].size) & ~(PAD_RECLAIM_GRANULE - 1U);
		if (b >= e) {
			continue;
		}
		if (written >= max_slots) {
			return false;
		}
		pad_reclaim_put_le64(table_bytes + written * 16U, b);
		pad_reclaim_put_le64(table_bytes + written * 16U + 8U, e - b);
		total += (e - b);
		written++;
	}
	if (out_slot_count) {
		*out_slot_count = written;
	}
	if (out_total_bytes) {
		*out_total_bytes = total;
	}
	return true;
}

#endif /* OPD2404_PAD_MEMORY_RECLAIM_H */
