/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OPD2404 低址内存回收求解器与防护门禁主机端 C 单元/对抗测试。
 * 支持两种编译宏组合：
 *  - 默认模式（Stage 2/3 及扩展位默认均为 1，无参数即默认开启 8 路 0xff + rw=1）
 *  - 显式锁定模式（-DPAD_ENABLE_STAGE2_MPSS_RECLAIM=0 -DPAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM=0 -DPAD_ENABLE_EXTENDED_RECLAIM_MASK=0）
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../package/PadMemoryReclaim.h"

/* ---------------- 极简 FDT v17 构造器（测试专用） ---------------- */

typedef struct {
	uint8_t  rsv[256];
	size_t   rsv_len;
	uint8_t  strct[16384];
	size_t   strct_len;
	char     strs[4096];
	size_t   strs_len;
} FdtBuilder;

static void fdt_be32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)(v);
}

static void fdt_be64(uint8_t *p, uint64_t v) {
	fdt_be32(p, (uint32_t)(v >> 32));
	fdt_be32(p + 4, (uint32_t)v);
}

static void fdt_init(FdtBuilder *b) {
	memset(b, 0, sizeof(*b));
}

static void fdt_add_memreserve(FdtBuilder *b, uint64_t addr, uint64_t size) {
	assert(b->rsv_len + 16 <= sizeof(b->rsv));
	fdt_be64(b->rsv + b->rsv_len, addr);
	fdt_be64(b->rsv + b->rsv_len + 8, size);
	b->rsv_len += 16;
}

static uint32_t fdt_add_string(FdtBuilder *b, const char *s) {
	size_t slen = strlen(s) + 1;
	for (size_t i = 0; i < b->strs_len; ) {
		if (strcmp(b->strs + i, s) == 0) {
			return (uint32_t)i;
		}
		i += strlen(b->strs + i) + 1;
	}
	assert(b->strs_len + slen <= sizeof(b->strs));
	uint32_t off = (uint32_t)b->strs_len;
	memcpy(b->strs + off, s, slen);
	b->strs_len += slen;
	return off;
}

static void fdt_push_u32(FdtBuilder *b, uint32_t v) {
	assert(b->strct_len + 4 <= sizeof(b->strct));
	fdt_be32(b->strct + b->strct_len, v);
	b->strct_len += 4;
}

static void fdt_begin_node(FdtBuilder *b, const char *name) {
	fdt_push_u32(b, PAD_FDT_BEGIN_NODE);
	size_t n = strlen(name) + 1;
	size_t aligned = (n + 3) & ~3U;
	assert(b->strct_len + aligned <= sizeof(b->strct));
	memset(b->strct + b->strct_len, 0, aligned);
	memcpy(b->strct + b->strct_len, name, n);
	b->strct_len += aligned;
}

static void fdt_end_node(FdtBuilder *b) {
	fdt_push_u32(b, PAD_FDT_END_NODE);
}

static void fdt_prop(FdtBuilder *b, const char *name, const void *val, uint32_t len) {
	uint32_t noff = fdt_add_string(b, name);
	fdt_push_u32(b, PAD_FDT_PROP);
	fdt_push_u32(b, len);
	fdt_push_u32(b, noff);
	size_t aligned = (len + 3U) & ~3U;
	assert(b->strct_len + aligned <= sizeof(b->strct));
	if (aligned) {
		memset(b->strct + b->strct_len, 0, aligned);
	}
	if (len) {
		memcpy(b->strct + b->strct_len, val, len);
	}
	b->strct_len += aligned;
}

static void fdt_prop_u32(FdtBuilder *b, const char *name, uint32_t v) {
	uint8_t buf[4];
	fdt_be32(buf, v);
	fdt_prop(b, name, buf, 4);
}

static void fdt_prop_u64(FdtBuilder *b, const char *name, uint64_t v) {
	uint8_t buf[8];
	fdt_be64(buf, v);
	fdt_prop(b, name, buf, 8);
}

static void fdt_prop_str(FdtBuilder *b, const char *name, const char *s) {
	fdt_prop(b, name, s, (uint32_t)(strlen(s) + 1));
}

static void fdt_prop_reg22(FdtBuilder *b, const char *name, uint64_t base, uint64_t size) {
	uint8_t buf[16];
	fdt_be64(buf, base);
	fdt_be64(buf + 8, size);
	fdt_prop(b, name, buf, 16);
}

static size_t fdt_finish(FdtBuilder *b, uint8_t *out, size_t cap, bool emit_end) {
	if (emit_end) {
		fdt_push_u32(b, PAD_FDT_END);
	}
	/* 0,0 结束 memreserve */
	uint8_t rsv_end[16];
	memset(rsv_end, 0, sizeof(rsv_end));
	size_t off_rsv = 40;
	size_t rsv_total = b->rsv_len + 16;
	size_t off_struct = (off_rsv + rsv_total + 7) & ~7U;
	size_t off_strings = off_struct + b->strct_len;
	size_t totalsize = off_strings + b->strs_len;
	assert(totalsize <= cap);
	memset(out, 0, totalsize);
	fdt_be32(out + 0, PAD_FDT_MAGIC);
	fdt_be32(out + 4, (uint32_t)totalsize);
	fdt_be32(out + 8, (uint32_t)off_struct);
	fdt_be32(out + 12, (uint32_t)off_strings);
	fdt_be32(out + 16, (uint32_t)off_rsv);
	fdt_be32(out + 20, 17);
	fdt_be32(out + 24, 16);
	fdt_be32(out + 28, 0);
	fdt_be32(out + 32, (uint32_t)b->strs_len);
	fdt_be32(out + 36, (uint32_t)b->strct_len);
	if (b->rsv_len) {
		memcpy(out + off_rsv, b->rsv, b->rsv_len);
	}
	memcpy(out + off_rsv + b->rsv_len, rsv_end, 16);
	memcpy(out + off_struct, b->strct, b->strct_len);
	memcpy(out + off_strings, b->strs, b->strs_len);
	return totalsize;
}

static size_t build_standard_kept(uint8_t *buf, size_t cap) {
	assert(PAD_FIXED_KEEPOUT_COUNT * 16 <= cap);
	for (size_t i = 0; i < PAD_FIXED_KEEPOUT_COUNT; i++) {
		pad_reclaim_put_le64(buf + i * 16, kPadFixedKeepouts[i].base);
		pad_reclaim_put_le64(buf + i * 16 + 8, kPadFixedKeepouts[i].size);
	}
	return PAD_FIXED_KEEPOUT_COUNT * 16;
}

typedef struct {
	bool mpss_disabled;
	bool dsm_disabled;
	bool dsm2_disabled;
	uint64_t mpss_base;
	uint64_t mpss_size;
	uint64_t dsm_base;
	uint64_t dsm_size;
	uint64_t dsm2_base;
	uint64_t dsm2_size;
	bool add_reusable_in_stage1;
	bool add_alloc_ranges_in_stage1;
	bool add_nonempty_rsv_ranges;
	bool add_bad_status;
	bool add_single_sided_initrd;
	uint64_t initrd_start;
	uint64_t initrd_end;
	bool bad_reg_remainder;
	bool omit_fdt_end;
} TestFdtOpts;

static TestFdtOpts default_fdt_opts(void) {
	TestFdtOpts o;
	memset(&o, 0, sizeof(o));
	o.mpss_disabled = true;
	o.dsm_disabled = true;
	o.dsm2_disabled = true;
	o.mpss_base = 0x8BC00000ULL;
	o.mpss_size = 0x0F400000ULL;
	o.dsm_base = 0x86B00000ULL;
	o.dsm_size = 0x04900000ULL;
	o.dsm2_base = 0x8B400000ULL;
	o.dsm2_size = 0x00800000ULL;
	o.initrd_start = 0xB7400000ULL;
	o.initrd_end = 0xB7800000ULL;
	return o;
}

static size_t build_test_fdt(uint8_t *out, size_t cap, TestFdtOpts o) {
	FdtBuilder b;
	fdt_init(&b);
	fdt_add_memreserve(&b, 0x81CE4000ULL, 0x10000ULL);
	fdt_begin_node(&b, "");
	fdt_prop_u32(&b, "#address-cells", 2);
	fdt_prop_u32(&b, "#size-cells", 2);

	fdt_begin_node(&b, "memory@80000000");
	fdt_prop_str(&b, "device_type", "memory");
	uint8_t memreg[32];
	fdt_be64(memreg + 0, 0x80000000ULL);
	fdt_be64(memreg + 8, 0x80000000ULL);
	fdt_be64(memreg + 16, 0x880000000ULL);
	fdt_be64(memreg + 24, 0x280000000ULL);
	if (o.bad_reg_remainder) {
		fdt_prop(&b, "reg", memreg, 20);
	} else {
		fdt_prop(&b, "reg", memreg, 32);
	}
	fdt_end_node(&b);

	fdt_begin_node(&b, "chosen");
	if (o.add_single_sided_initrd) {
		fdt_prop_u64(&b, "linux,initrd-start", o.initrd_start);
	} else if (o.initrd_end > o.initrd_start) {
		fdt_prop_u64(&b, "linux,initrd-start", o.initrd_start);
		fdt_prop_u64(&b, "linux,initrd-end", o.initrd_end);
	}
	fdt_end_node(&b);

	fdt_begin_node(&b, "reserved-memory");
	fdt_prop_u32(&b, "#address-cells", 2);
	fdt_prop_u32(&b, "#size-cells", 2);
	if (o.add_nonempty_rsv_ranges) {
		fdt_prop_u32(&b, "ranges", 1);
	} else {
		fdt_prop(&b, "ranges", NULL, 0);
	}

	fdt_begin_node(&b, "qdss_region@82800000");
	fdt_prop_reg22(&b, "reg", 0x82800000ULL, 0x02000000ULL);
	fdt_prop(&b, "reusable", NULL, 0);
	fdt_end_node(&b);

	fdt_begin_node(&b, "trust_ui_vm_region@f3800000");
	fdt_prop_reg22(&b, "reg", 0xF3800000ULL, 0x04400000ULL);
	fdt_prop(&b, "reusable", NULL, 0);
	fdt_end_node(&b);

	fdt_begin_node(&b, "oem_vm_region@f7c00000");
	fdt_prop_reg22(&b, "reg", 0xF7C00000ULL, 0x04C00000ULL);
	fdt_prop(&b, "reusable", NULL, 0);
	fdt_end_node(&b);

	fdt_begin_node(&b, "mpss_dsm_region@86b00000");
	fdt_prop_reg22(&b, "reg", o.dsm_base, o.dsm_size);
	fdt_prop_str(&b, "status", o.dsm_disabled ? "disabled" : "okay");
	fdt_end_node(&b);

	fdt_begin_node(&b, "mpss_dsm_region_2@8b400000");
	fdt_prop_reg22(&b, "reg", o.dsm2_base, o.dsm2_size);
	fdt_prop_str(&b, "status", o.dsm2_disabled ? "disabled" : "okay");
	fdt_end_node(&b);

	fdt_begin_node(&b, "mpss_mem@8bc00000");
	fdt_prop_reg22(&b, "reg", o.mpss_base, o.mpss_size);
	fdt_prop_str(&b, "status", o.mpss_disabled ? "disabled" : "okay");
	fdt_end_node(&b);

	fdt_begin_node(&b, "gpu_zap@9b09a000");
	fdt_prop_reg22(&b, "reg", 0x9B09A000ULL, 0x2000ULL);
	fdt_prop_str(&b, "status", "okay");
	fdt_end_node(&b);

	if (o.add_reusable_in_stage1) {
		fdt_begin_node(&b, "vendor_cma@b0000000");
		fdt_prop_reg22(&b, "reg", 0xB0000000ULL, 0x01000000ULL);
		fdt_prop(&b, "reusable", NULL, 0);
		fdt_end_node(&b);
	}
	if (o.add_alloc_ranges_in_stage1) {
		fdt_begin_node(&b, "linux_cma_dyn@0");
		fdt_prop_u64(&b, "size", 0x02000000ULL);
		fdt_prop_reg22(&b, "alloc-ranges", 0x0ULL, 0xFFFFFFFFULL);
		fdt_prop(&b, "reusable", NULL, 0);
		fdt_end_node(&b);
	}
	if (o.add_bad_status) {
		fdt_begin_node(&b, "mystery@a5000000");
		fdt_prop_reg22(&b, "reg", 0xA5000000ULL, 0x100000ULL);
		fdt_prop_str(&b, "status", "fail");
		fdt_end_node(&b);
	}

	fdt_end_node(&b); /* reserved-memory */
	fdt_end_node(&b); /* root */
	return fdt_finish(&b, out, cap, !o.omit_fdt_end);
}

static PadReclaimInput base_input(const uint8_t *fdt, size_t fdt_len,
                                  const uint8_t *kept, size_t kept_len) {
	PadReclaimInput in;
	memset(&in, 0, sizeof(in));
	in.direct_ufs = true;
	in.fdt_pa = 0xB6A1B000ULL;
	in.fdt_bytes = fdt;
	in.fdt_size = fdt_len;
	in.kept_bytes = kept;
	in.kept_size = kept_len;
	in.span_low = 0x80000000ULL;
	in.span_high = 0x100000000ULL;
	return in;
}

int main(void) {
	uint8_t kept[512];
	size_t kept_len = build_standard_kept(kept, sizeof(kept));
	uint8_t fdt[16384];
	PadReclaimScratch scratch;
	PadReclaimResult res;

	/* 1. 无回收参数默认开启（默认编译启用 8 路 0xff = 65,756 页 + rw=1）与一键关闭校验 */
	size_t flen = build_test_fdt(fdt, sizeof(fdt), default_fdt_opts());
	PadReclaimInput in = base_input(fdt, flen, kept, kept_len);
	PadReclaimBootPolicy pol;
	pad_reclaim_parse_boot_args("-v serial=3", &pol);
	assert(!pol.bad_arg_seen && pol.rw_check);
	assert(pol.mask == pad_reclaim_build_allowed_mask());
	pad_reclaim_parse_boot_args("-v serial=3 opd2404-reclaim-rw=0", &pol);
	assert(!pol.bad_arg_seen && !pol.rw_check);
	assert(pol.mask == pad_reclaim_build_allowed_mask());
	pad_reclaim_parse_boot_args("-v opd2404-reclaim-mask=0", &pol);
	assert(!pol.bad_arg_seen && pol.mask == 0U && !pol.rw_check);

#if PAD_ENABLE_STAGE2_MPSS_RECLAIM && PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM && PAD_ENABLE_EXTENDED_RECLAIM_MASK
	assert(pad_reclaim_solve(&in, "-v serial=3", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.requested_mask == 0xFFU);
	assert(res.reusable_found_mask == 0x7U);
	assert(res.candidate_count == 8U);
	assert(res.candidate_bytes == (160ULL + 325ULL + 32ULL + 15ULL + 64ULL + 144ULL) * 1024ULL * 1024ULL +
	                              0x11C50000ULL + 0x00320000ULL);
	assert(res.candidate_bytes / PAD_RECLAIM_GRANULE == 65756ULL);
	for (uint32_t i = 0; i < 8U; i++) {
		assert(res.candidate_region[i] == (uint8_t)i);
	}
	assert(pad_reclaim_solve(&in, "", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.requested_mask == 0xFFU && res.candidate_count == 8U);
	assert(pad_reclaim_solve(&in, "-v opd2404-reclaim-rw=0", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.requested_mask == 0xFFU && res.candidate_count == 8U);
#elif !PAD_ENABLE_STAGE2_MPSS_RECLAIM && !PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM && !PAD_ENABLE_EXTENDED_RECLAIM_MASK
	assert(pad_reclaim_solve(&in, "-v serial=3", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.requested_mask == PAD_RECLAIM_BIT_KERNEL_MID);
	assert(res.candidate_count == 1U && res.candidate_bytes == 160ULL * 1024ULL * 1024ULL);
#endif

	/* 显式一键关闭（允许 scratch == NULL，零分配快速返回） */
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0", NULL, &res) == PAD_RECLAIM_REASON_OFF);
	assert(res.candidate_count == 0);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x00", NULL, &res) == PAD_RECLAIM_REASON_OFF);
	assert(res.candidate_count == 0);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=0", NULL, &res) == PAD_RECLAIM_REASON_OFF);
	assert(res.candidate_count == 0);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=0 opd2404-reclaim-mpss=0", NULL, &res) == PAD_RECLAIM_REASON_OFF);
	assert(res.candidate_count == 0);

	/* 默认开启路径下，硬熔断门禁（PREV / 缺 kept / 非 Direct-UFS / audio-pa / 冲突开关）必须 100% 拦截 */
	in.used_prev_slot = true;
	assert(pad_reclaim_solve(&in, "-v serial=3", &scratch, &res) == PAD_RECLAIM_REASON_PREV_SLOT);
	in.used_prev_slot = false;
	in.kept_bytes = NULL;
	in.kept_size = 0;
	assert(pad_reclaim_solve(&in, "-v serial=3", &scratch, &res) == PAD_RECLAIM_REASON_MISSING_KEPT);
	in.kept_bytes = kept;
	in.kept_size = kept_len;
	in.direct_ufs = false;
	assert(pad_reclaim_solve(&in, "-v serial=3", &scratch, &res) == PAD_RECLAIM_REASON_NON_DIRECT_UFS);
	in.direct_ufs = true;
	assert(pad_reclaim_solve(&in, "-v audio-pa=0xb7000000", &scratch, &res) == PAD_RECLAIM_REASON_UNSAFE_OVERRIDE_ARG);
	assert(pad_reclaim_solve(&in, "-v opd2404-blackbox-pa=0xac000000", &scratch, &res) == PAD_RECLAIM_REASON_UNSAFE_OVERRIDE_ARG);
	assert(pad_reclaim_solve(&in, "-v memory-outside=0", &scratch, &res) == PAD_RECLAIM_REASON_CONFLICT_SWITCH);

	/* 2. Stage 1 正常 Direct-UFS 求解 -> 精确 160 MiB [0xAC000000, 0xB6000000) */
	assert(pad_reclaim_solve(&in, "-v opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.candidate_count == 1);
	assert(res.candidates[0].base == 0xAC000000ULL);
	assert(res.candidates[0].size == 0x0A000000ULL);
	assert(res.candidate_bytes == 160ULL * 1024ULL * 1024ULL);

	/* 3. P0-1: 现有 outside 表与 Stage 1 重叠 -> 拒绝 */
	PadPhysRange overlap_ext[1] = { { 0xB0000000ULL, 0x4000ULL } };
	in.existing_outside = overlap_ext;
	in.existing_outside_count = 1;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_OVERLAP_EXISTING);
	in.existing_outside = NULL;
	in.existing_outside_count = 0;

	/* 4. P0-1: 原始 EFI Map 严格复核 + 最终 outside 表清除 16K BsData 孤岛 */
	PadEfiMemDescView clean_efi[2] = {
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xA8000000ULL, 0x8000ULL, PAD_EFI_MEMORY_WB },
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xB0000000ULL, 0x8000ULL, PAD_EFI_MEMORY_WB },
	};
	assert(pad_reclaim_validate_raw_efi_reserved(clean_efi, 2, 0xAC000000ULL, 0xB6000000ULL, true));

	/* 注入 16 KiB BsData 孤岛 */
	PadEfiMemDescView island_efi[3] = {
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xA8000000ULL, 0x8000ULL, PAD_EFI_MEMORY_WB },
		{ 4U /* EfiBootServicesData */, 0xB0000000ULL, 4U, PAD_EFI_MEMORY_WB },
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xB0004000ULL, 0x7FFCU, PAD_EFI_MEMORY_WB },
	};
	assert(!pad_reclaim_validate_raw_efi_reserved(island_efi, 3, 0xAC000000ULL, 0xB6000000ULL, true));

	/* 注入 EFI_MEMORY_RUNTIME、缺 WB、重叠、缺口 */
	PadEfiMemDescView runtime_efi[1] = {
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xA8000000ULL, 0x10000ULL, PAD_EFI_MEMORY_WB | PAD_EFI_MEMORY_RUNTIME },
	};
	assert(!pad_reclaim_validate_raw_efi_reserved(runtime_efi, 1, 0xAC000000ULL, 0xB6000000ULL, true));
	PadEfiMemDescView no_wb_efi[1] = {
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xA8000000ULL, 0x10000ULL, 0ULL },
	};
	assert(!pad_reclaim_validate_raw_efi_reserved(no_wb_efi, 1, 0xAC000000ULL, 0xB6000000ULL, true));
	PadEfiMemDescView overlap_efi[2] = {
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xA8000000ULL, 0x9000ULL, PAD_EFI_MEMORY_WB },
		{ PAD_EFI_RESERVED_MEMORY_TYPE, 0xB0000000ULL, 0x8000ULL, PAD_EFI_MEMORY_WB },
	};
	assert(!pad_reclaim_validate_raw_efi_reserved(overlap_efi, 2, 0xAC000000ULL, 0xB6000000ULL, true));

	/* 最终 outside 表过滤：即使 outside-bs=1 放进了 Kernel 内 16K BsData 孤岛和 SMEM，也必须被彻底裁掉 */
	uint8_t outside_tbl[PAD_RECLAIM_MAX_OUTSIDE_SLOTS * 16];
	memset(outside_tbl, 0, sizeof(outside_tbl));
	pad_reclaim_put_le64(outside_tbl + 0, 0x81CF8000ULL);
	pad_reclaim_put_le64(outside_tbl + 8, 0x8000ULL);        /* 合法 PadRam00 */
	pad_reclaim_put_le64(outside_tbl + 16, 0x81D00000ULL);
	pad_reclaim_put_le64(outside_tbl + 24, 0x200000ULL);     /* 非法 SMEM */
	pad_reclaim_put_le64(outside_tbl + 32, 0xB0000000ULL);
	pad_reclaim_put_le64(outside_tbl + 40, 0x4000ULL);       /* 未批准的 Kernel 内 BsData 孤岛 */
	size_t out_slots = 0;
	uint64_t out_bytes = 0;
	assert(pad_reclaim_filter_outside_table(outside_tbl, PAD_RECLAIM_MAX_OUTSIDE_SLOTS,
	                                        NULL, 0, NULL, 0, &out_slots, &out_bytes));
	assert(out_slots == 1);
	assert(out_bytes == 0x8000ULL);
	assert(pad_reclaim_le64(outside_tbl + 0) == 0x81CF8000ULL);
	assert(pad_reclaim_le64(outside_tbl + 16) == 0ULL);

	/* 5. P0-2: Direct-UFS / Ramdisk / Verified Payload / 互斥旧开关 / initrd 下移裁剪 */
	in.direct_ufs = false;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_NON_DIRECT_UFS);
	in.direct_ufs = true;
	in.ramdisk_present = true;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_NON_DIRECT_UFS);
	in.ramdisk_present = false;
	in.payload_disk_verified = true;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_NON_DIRECT_UFS);
	in.payload_disk_verified = false;

	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1 outside-unused-pil=1", &scratch, &res) == PAD_RECLAIM_REASON_CONFLICT_SWITCH);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1 outside-splash-tail=1", &scratch, &res) == PAD_RECLAIM_REASON_CONFLICT_SWITCH);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1 memory-outside=0", &scratch, &res) == PAD_RECLAIM_REASON_CONFLICT_SWITCH);

	TestFdtOpts shifted = default_fdt_opts();
	shifted.initrd_start = 0xB5800000ULL;
	shifted.initrd_end = 0xB6000000ULL;
	flen = build_test_fdt(fdt, sizeof(fdt), shifted);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.candidate_count == 1 && res.candidates[0].base == 0xAC000000ULL && res.candidates[0].size == 0x09800000ULL);

	/* 6. P0-3: audio-pa= / opd2404-blackbox-pa= 熔断全部模式 */
	flen = build_test_fdt(fdt, sizeof(fdt), default_fdt_opts());
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1 audio-pa=0xb7000000", &scratch, &res) == PAD_RECLAIM_REASON_UNSAFE_OVERRIDE_ARG);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1 opd2404-blackbox-pa=0xac000000", &scratch, &res) == PAD_RECLAIM_REASON_UNSAFE_OVERRIDE_ARG);

	/* 7. P0-4: PREV 回退槽与缺失/残缺 kept 表强制关回收 */
	in.used_prev_slot = true;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_PREV_SLOT);
	in.used_prev_slot = false;

	in.kept_bytes = NULL;
	in.kept_size = 0;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_MISSING_KEPT);
	/* 缺少最后 1 条（llcc_lpi）或缺少 SMEM -> 拒收 */
	in.kept_bytes = kept;
	in.kept_size = (PAD_FIXED_KEEPOUT_COUNT - 1) * 16;
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_MISSING_KEPT);
	in.kept_size = kept_len;

	/* 8. P1-1: 畸形 FDT / reusable / alloc-ranges / 冲突 boot-arg 全部严格处理 */
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1 opd2404-reclaim-kernel=0", &scratch, &res) == PAD_RECLAIM_REASON_BAD_BOOT_ARG);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=9", &scratch, &res) == PAD_RECLAIM_REASON_BAD_BOOT_ARG);

	TestFdtOpts reuse_o = default_fdt_opts();
	reuse_o.add_reusable_in_stage1 = true;
	flen = build_test_fdt(fdt, sizeof(fdt), reuse_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.candidate_count == 2);
	assert(res.candidates[0].base == 0xAC000000ULL && res.candidates[0].size == 0x04000000ULL);
	assert(res.candidates[1].base == 0xB1000000ULL && res.candidates[1].size == 0x05000000ULL);

	/* 模拟实机 Linux 动态 CMA 池（全 32 位通配 alloc-ranges、无固定 reg）：记录 dynamic_nodes，不误伤 160 MiB */
	TestFdtOpts alloc_o = default_fdt_opts();
	alloc_o.add_alloc_ranges_in_stage1 = true;
	flen = build_test_fdt(fdt, sizeof(fdt), alloc_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.fdt_dynamic_nodes == 1);
	assert(res.candidate_count == 1 && res.candidates[0].base == 0xAC000000ULL && res.candidates[0].size == 0x0A000000ULL);

	TestFdtOpts bad_o;
	bad_o = default_fdt_opts(); bad_o.add_nonempty_rsv_ranges = true;
	flen = build_test_fdt(fdt, sizeof(fdt), bad_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	bad_o = default_fdt_opts(); bad_o.add_bad_status = true;
	flen = build_test_fdt(fdt, sizeof(fdt), bad_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	bad_o = default_fdt_opts(); bad_o.add_single_sided_initrd = true;
	flen = build_test_fdt(fdt, sizeof(fdt), bad_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	bad_o = default_fdt_opts(); bad_o.bad_reg_remainder = true;
	flen = build_test_fdt(fdt, sizeof(fdt), bad_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	bad_o = default_fdt_opts(); bad_o.omit_fdt_end = true;
	flen = build_test_fdt(fdt, sizeof(fdt), bad_o);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	/* 9. Stage 2 / Stage 3 编译锁与逐节点严格双界包络 */
	flen = build_test_fdt(fdt, sizeof(fdt), default_fdt_opts());
	in = base_input(fdt, flen, kept, kept_len);
#if !PAD_ENABLE_STAGE2_MPSS_RECLAIM
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mpss=1", &scratch, &res) == PAD_RECLAIM_REASON_LOCKED_BY_BUILD);
#else
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mpss=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.candidate_bytes == 325ULL * 1024ULL * 1024ULL);

	/* DSM 下越界进入 SMEM -> fail closed */
	TestFdtOpts low_dsm = default_fdt_opts();
	low_dsm.dsm_base = 0x81D00000ULL;
	low_dsm.dsm_size = 0x04900000ULL;
	flen = build_test_fdt(fdt, sizeof(fdt), low_dsm);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mpss=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	/* MPSS 上越界进入 ZAP 0x9B09A000 -> fail closed */
	TestFdtOpts hi_mpss = default_fdt_opts();
	hi_mpss.mpss_size = 0x0F500000ULL;
	flen = build_test_fdt(fdt, sizeof(fdt), hi_mpss);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mpss=1", &scratch, &res) == PAD_RECLAIM_REASON_BAD_FDT);

	/* 仅 DSM disabled 而 mpss_mem 活跃 -> 不允许单放 DSM */
	TestFdtOpts active_mpss = default_fdt_opts();
	active_mpss.mpss_disabled = false;
	flen = build_test_fdt(fdt, sizeof(fdt), active_mpss);
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mpss=1", &scratch, &res) == PAD_RECLAIM_REASON_EMPTY_RESULT);
#endif

#if !PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM
	flen = build_test_fdt(fdt, sizeof(fdt), default_fdt_opts());
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=2", &scratch, &res) == PAD_RECLAIM_REASON_LOCKED_BY_BUILD);
#else
	flen = build_test_fdt(fdt, sizeof(fdt), default_fdt_opts());
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-kernel=2", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.candidate_count == 2);
	assert(res.candidate_bytes == 224ULL * 1024ULL * 1024ULL);
	assert(res.candidate_region[0] == 0U && res.candidates[0].base == 0xAC000000ULL && res.candidates[0].size == 0x0A000000ULL);
	assert(res.candidate_region[1] == 6U && res.candidates[1].base == 0xA8000000ULL && res.candidates[1].size == 0x04000000ULL);
#endif

	/* 10. 8 位减法掩码 + rw 校验参数 + 编译锁 + 逐位独立标注 */
	flen = build_test_fdt(fdt, sizeof(fdt), default_fdt_opts());
	in = base_input(fdt, flen, kept, kept_len);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x100", &scratch, &res) == PAD_RECLAIM_REASON_BAD_BOOT_ARG);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x01 opd2404-reclaim-rw=2", &scratch, &res) == PAD_RECLAIM_REASON_BAD_BOOT_ARG);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x01 opd2404-reclaim-mask=0x03", &scratch, &res) == PAD_RECLAIM_REASON_BAD_BOOT_ARG);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x01 opd2404-reclaim-rw=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.candidate_count == 1 && res.candidate_region[0] == 0U && res.candidate_bytes == 160ULL * 1024ULL * 1024ULL);

#if !PAD_ENABLE_EXTENDED_RECLAIM_MASK
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x04", &scratch, &res) == PAD_RECLAIM_REASON_LOCKED_BY_BUILD);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x08", &scratch, &res) == PAD_RECLAIM_REASON_LOCKED_BY_BUILD);
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0x80", &scratch, &res) == PAD_RECLAIM_REASON_LOCKED_BY_BUILD);
#elif PAD_ENABLE_STAGE2_MPSS_RECLAIM && PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM
	assert(pad_reclaim_solve(&in, "opd2404-reclaim-mask=0xff opd2404-reclaim-rw=1", &scratch, &res) == PAD_RECLAIM_REASON_OK);
	assert(res.requested_mask == 0xFFU);
	assert(res.reusable_found_mask == 0x7U);
	assert(res.candidate_count == 8U);
	assert(res.candidate_bytes == (160ULL + 325ULL + 32ULL + 15ULL + 64ULL + 144ULL) * 1024ULL * 1024ULL +
	                              0x11C50000ULL + 0x00320000ULL);
	for (uint32_t i = 0; i < 8U; i++) {
		assert(res.candidate_region[i] == (uint8_t)i);
	}
#endif

	printf("PAD_MEMORY_RECLAIM_C_TESTS_OK (s2=%d s3=%d ext=%d)\n",
	       PAD_ENABLE_STAGE2_MPSS_RECLAIM, PAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM,
	       PAD_ENABLE_EXTENDED_RECLAIM_MASK);
	return 0;
}
