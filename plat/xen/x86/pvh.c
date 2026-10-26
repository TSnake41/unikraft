/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Andrei Stan <andreistan2003@gmail.com>.
 * Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <uk/arch/limits.h>
#include <uk/arch/types.h>
#include <uk/arch/x86_64.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/lcpu.h>
#include <uk/paging.h>
#include <uk/print.h>
#include <uk/plat/common/bootinfo.h>
#include <uk/plat/common/memory.h>
#include <uk/reloc.h>

#include <xen/xen.h>
#include <xen/features.h>
#include <xen/memory.h>
#include <xen/version.h>
#include <xen/hvm/hvm_op.h>
#include <xen/hvm/params.h>
#include <xen/arch-x86/cpuid.h>
#include <xen/arch-x86/hvm/start_info.h>

#include <common/events.h>
#include <common/hypervisor.h>
#include <xen-x86/hypercall.h>
#include <xen-x86/setup.h>

/* Vector used by Xen to notify pending events (same as Linux) */
#define XEN_PVH_CALLBACK_VECTOR		0xf3
/* IRQ numbers start after the 32 exception vectors */
#define XEN_PVH_CALLBACK_IRQ		(XEN_PVH_CALLBACK_VECTOR - 32)

#define pvh_crash(msg, ...)	UK_CRASH("PVH: " msg "\n", ##__VA_ARGS__)

void _ukplat_entry(struct ukplat_bootinfo *bi);

shared_info_t *HYPERVISOR_shared_info;
start_info_t *HYPERVISOR_start_info;

static start_info_t pvh_start_info;
static __u8 shared_info_page[__PAGE_SIZE] __align(__PAGE_SIZE);

/* The kernel image is identity-mapped by the boot page table and by the
 * page table set up by the paging API
 */
#define kernel_vaddr_to_paddr(vaddr)	((__paddr_t)(vaddr))

static __u32 xen_cpuid_base(void)
{
	__u32 base, eax, ebx, ecx, edx;

	for (base = XEN_CPUID_FIRST_LEAF;
	     base < XEN_CPUID_FIRST_LEAF + 0x10000; base += 0x100) {
		uk_arch_x86_64_cpuid(base, 0, &eax, &ebx, &ecx, &edx);
		if (ebx == XEN_CPUID_SIGNATURE_EBX &&
		    ecx == XEN_CPUID_SIGNATURE_ECX &&
		    edx == XEN_CPUID_SIGNATURE_EDX &&
		    eax - base >= 2)
			return base;
	}

	return 0;
}

static void hypercall_page_init(void)
{
	__u32 base, eax, ebx, ecx, edx;

	base = xen_cpuid_base();
	if (unlikely(!base))
		pvh_crash("Not running on Xen");

	/* Leaf 2 returns the MSR used to register the hypercall page */
	uk_arch_x86_64_cpuid(base + 2, 0, &eax, &ebx, &ecx, &edx);
	uk_arch_x86_64_wrmsrl(ebx, kernel_vaddr_to_paddr(hypercall_page));
}

static int hvm_get_parameter(int idx, __u64 *value)
{
	struct xen_hvm_param xhv = {
		.domid = DOMID_SELF,
		.index = idx,
	};
	int rc;

	rc = HYPERVISOR_hvm_op(HVMOP_get_param, &xhv);
	if (unlikely(rc))
		return rc;

	*value = xhv.value;
	return 0;
}

static int hvm_set_parameter(int idx, __u64 value)
{
	struct xen_hvm_param xhv = {
		.domid = DOMID_SELF,
		.index = idx,
		.value = value,
	};

	return HYPERVISOR_hvm_op(HVMOP_set_param, &xhv);
}

static int xen_has_feature(unsigned int feature)
{
	struct xen_feature_info fi = {
		.submap_idx = feature / 32,
	};

	if (unlikely(HYPERVISOR_xen_version(XENVER_get_features, &fi)))
		return 0;

	return !!(fi.submap & (1U << (feature % 32)));
}

static void shared_info_init(void)
{
	struct xen_add_to_physmap xatp = {
		.domid = DOMID_SELF,
		.space = XENMAPSPACE_shared_info,
		.idx = 0,
		.gpfn = kernel_vaddr_to_paddr(shared_info_page) >>
			UK_PAGING_PAGE_SHIFT,
	};
	int rc;

	/* The RAM page backing `shared_info_page` is replaced by the
	 * shared info page
	 */
	rc = HYPERVISOR_memory_op(XENMEM_add_to_physmap, &xatp);
	if (unlikely(rc))
		pvh_crash("Failed to map shared info page: %d", rc);

	HYPERVISOR_shared_info = (shared_info_t *)shared_info_page;
}

/* PVH guests do not get a start info page: Fill one from HVM parameters so
 * that drivers can find the console and Xenstore rings like on PV
 */
static void start_info_init(void)
{
	__u64 val;
	int rc;

	HYPERVISOR_start_info = &pvh_start_info;
	memcpy(pvh_start_info.magic, "xen-3.0-x86_64",
	       sizeof("xen-3.0-x86_64"));
	pvh_start_info.shared_info =
		kernel_vaddr_to_paddr(HYPERVISOR_shared_info);

	rc = hvm_get_parameter(HVM_PARAM_STORE_PFN, &val);
	if (unlikely(rc))
		pvh_crash("Failed to get Xenstore ring: %d", rc);
	pvh_start_info.store_mfn = val;

	rc = hvm_get_parameter(HVM_PARAM_STORE_EVTCHN, &val);
	if (unlikely(rc))
		pvh_crash("Failed to get Xenstore event channel: %d", rc);
	pvh_start_info.store_evtchn = val;

	rc = hvm_get_parameter(HVM_PARAM_CONSOLE_PFN, &val);
	if (unlikely(rc))
		pvh_crash("Failed to get console ring: %d", rc);
	pvh_start_info.console.domU.mfn = val;

	rc = hvm_get_parameter(HVM_PARAM_CONSOLE_EVTCHN, &val);
	if (unlikely(rc))
		pvh_crash("Failed to get console event channel: %d", rc);
	pvh_start_info.console.domU.evtchn = val;
}

static void callback_vector_init(void)
{
	int rc;

	if (unlikely(!xen_has_feature(XENFEAT_hvm_callback_vector)))
		pvh_crash("Xen does not support event delivery via vector");

	rc = hvm_set_parameter(HVM_PARAM_CALLBACK_IRQ,
			       ((__u64)HVM_PARAM_CALLBACK_TYPE_VECTOR << 56) |
			       XEN_PVH_CALLBACK_VECTOR);
	if (unlikely(rc))
		pvh_crash("Failed to set event callback vector: %d", rc);
}

static int xen_pvh_upcall_handler(void *arg)
{
	struct uk_lcpu_except_irq_ctx *ctx = arg;

	if (uk_lcpu_except_irq_ctx_get_irq(ctx) != XEN_PVH_CALLBACK_IRQ)
		return UK_EVENT_NOT_HANDLED;

	/* Events are delivered directly by Xen, there is no EOI to send */
	do_hypervisor_callback(uk_lcpu_except_irq_ctx_get_regs(ctx));

	return UK_EVENT_HANDLED;
}

UK_EVENT_HANDLER(UK_LCPU_EXCEPT_EVENT_IRQ, xen_pvh_upcall_handler);

static inline void mrd_insert(struct ukplat_bootinfo *bi,
			      const struct ukplat_memregion_desc *mrd)
{
	int rc;

	if (unlikely(mrd->len == 0))
		return;

	rc = ukplat_memregion_list_insert(&bi->mrds, mrd);
	if (unlikely(rc < 0))
		pvh_crash("Cannot insert bootinfo memory region: %d", rc);
}

/* Boot information provided by Xen (start info, command line, module list,
 * memory map) is usually packed into the same pages. Collect the page ranges
 * and merge them before inserting them as reserved memory regions, as
 * memory regions of the same type must not overlap.
 */
#define PVH_RSVD_MAX	4

static struct {
	__paddr_t start;
	__paddr_t end;
} pvh_rsvd[PVH_RSVD_MAX];
static unsigned int pvh_rsvd_count;

static void reserve_range(__paddr_t addr, __sz len)
{
	__paddr_t start, end;
	unsigned int i;

	if (unlikely(!addr || !len))
		return;

	start = UK_PAGING_PAGE_ALIGN_DOWN(addr);
	end = UK_PAGING_PAGE_ALIGN_UP(addr + len);

	/* Merge with overlapping or adjacent ranges */
merge:
	for (i = 0; i < pvh_rsvd_count; i++) {
		if (start <= pvh_rsvd[i].end && pvh_rsvd[i].start <= end) {
			start = MIN(start, pvh_rsvd[i].start);
			end = MAX(end, pvh_rsvd[i].end);

			/* Remove it, the merged range is added below. As the
			 * merged range grew, it may now touch other ranges.
			 */
			pvh_rsvd[i] = pvh_rsvd[--pvh_rsvd_count];
			goto merge;
		}
	}

	if (unlikely(pvh_rsvd_count == PVH_RSVD_MAX))
		pvh_crash("Too many reserved boot information ranges");

	pvh_rsvd[pvh_rsvd_count].start = start;
	pvh_rsvd[pvh_rsvd_count].end = end;
	pvh_rsvd_count++;
}

static void reserve_ranges_insert(struct ukplat_bootinfo *bi)
{
	struct ukplat_memregion_desc mrd = {0};
	unsigned int i;

	for (i = 0; i < pvh_rsvd_count; i++) {
		mrd.pbase = pvh_rsvd[i].start;
		mrd.vbase = mrd.pbase; /* 1:1 mapping */
		mrd.pg_off = 0;
		mrd.len = pvh_rsvd[i].end - pvh_rsvd[i].start;
		mrd.pg_count = UK_PAGING_PAGE_COUNT(mrd.len);
		mrd.type = UKPLAT_MEMRT_RESERVED;
		mrd.flags = UKPLAT_MEMRF_READ;

		mrd_insert(bi, &mrd);
	}
}

static void memregion_add(struct ukplat_bootinfo *bi, __u64 addr, __u64 size,
			  __u32 type)
{
	struct ukplat_memregion_desc mrd = {0};
	__paddr_t start, end;

	start = MAX(addr, __PAGE_SIZE);
	end = addr + size;
	if (unlikely(end <= start || end - start < UK_PAGING_PAGE_SIZE))
		return;

	mrd.pbase = UK_PAGING_PAGE_ALIGN_DOWN(start);
	mrd.vbase = mrd.pbase; /* 1:1 mapping */
	mrd.pg_off = start - mrd.pbase;
	mrd.len = end - start;
	mrd.pg_count = UK_PAGING_PAGE_COUNT(mrd.pg_off + mrd.len);

	if (type == XEN_HVM_MEMMAP_TYPE_RAM) {
		mrd.type = UKPLAT_MEMRT_FREE;
		mrd.flags = UKPLAT_MEMRF_READ | UKPLAT_MEMRF_WRITE;

		/* Free memory regions have
		 * mrd.len == mrd.pg_count * UK_PAGING_PAGE_SIZE
		 */
		mrd.len = UK_PAGING_PAGE_ALIGN_UP(mrd.len + mrd.pg_off);
	} else {
		mrd.type = UKPLAT_MEMRT_RESERVED;
		mrd.flags = UKPLAT_MEMRF_READ;
	}

	mrd_insert(bi, &mrd);
}

static void pvh_init_memory(struct ukplat_bootinfo *bi,
			    struct hvm_start_info *si)
{
	struct hvm_memmap_table_entry *mm;
	struct xen_memory_map memmap;
	struct {
		__u64 addr;
		__u64 size;
		__u32 type;
	} __packed e820[64];
	__u32 i;
	int rc;

	if (si->version >= 1 && si->memmap_entries > 0) {
		mm = (struct hvm_memmap_table_entry *)si->memmap_paddr;
		reserve_range(si->memmap_paddr,
			      si->memmap_entries * sizeof(*mm));

		for (i = 0; i < si->memmap_entries; i++)
			memregion_add(bi, mm[i].addr, mm[i].size, mm[i].type);
		return;
	}

	/* Older toolstacks do not provide a memory map in the start info.
	 * Ask the hypervisor for it.
	 */
	memmap.nr_entries = ARRAY_SIZE(e820);
	set_xen_guest_handle(memmap.buffer, e820);
	rc = HYPERVISOR_memory_op(XENMEM_memory_map, &memmap);
	if (unlikely(rc))
		pvh_crash("Failed to get memory map: %d", rc);

	for (i = 0; i < memmap.nr_entries; i++)
		memregion_add(bi, e820[i].addr, e820[i].size, e820[i].type);
}

static void pvh_init_modules(struct ukplat_bootinfo *bi,
			     struct hvm_start_info *si)
{
	struct ukplat_memregion_desc mrd = {0};
	struct hvm_modlist_entry *mods;
	__u32 i;

	if (!si->nr_modules || !si->modlist_paddr)
		return;

	mods = (struct hvm_modlist_entry *)si->modlist_paddr;
	reserve_range(si->modlist_paddr, si->nr_modules * sizeof(*mods));

	for (i = 0; i < si->nr_modules; i++) {
		if (unlikely(!mods[i].size))
			continue;

		mrd.pbase = UK_PAGING_PAGE_ALIGN_DOWN(mods[i].paddr);
		mrd.vbase = mrd.pbase; /* 1:1 mapping */
		mrd.pg_off = mods[i].paddr - mrd.pbase;
		mrd.len = mods[i].size;
		mrd.pg_count = UK_PAGING_PAGE_COUNT(mrd.pg_off + mrd.len);
		mrd.type = UKPLAT_MEMRT_INITRD;
		mrd.flags = UKPLAT_MEMRF_READ;
#ifdef CONFIG_UKPLAT_MEMRNAME
		if (mods[i].cmdline_paddr)
			strncpy(mrd.name, (char *)mods[i].cmdline_paddr,
				sizeof(mrd.name) - 1);
		else
			strncpy(mrd.name, "initrd", sizeof(mrd.name) - 1);
#endif /* CONFIG_UKPLAT_MEMRNAME */

		mrd_insert(bi, &mrd);
	}
}

static void pvh_init_cmdline(struct ukplat_bootinfo *bi,
			     struct hvm_start_info *si)
{
	if (!si->cmdline_paddr)
		return;

	bi->cmdline = si->cmdline_paddr;
	bi->cmdline_len = strlen((const char *)si->cmdline_paddr);
	reserve_range(si->cmdline_paddr, bi->cmdline_len + 1);
}

/**
 * PVH entry point called after lcpu initialization. We enter with the
 * 1:1 boot page table set. Physical and virtual addresses thus match for all
 * regions in the mapped range.
 */
void pvh_entry(struct hvm_start_info *si)
{
	struct ukplat_bootinfo *bi;

	/* Hypercalls must be available as early as possible, e.g., for the
	 * emergency console
	 */
	hypercall_page_init();

	bi = ukplat_bootinfo_get();
	if (unlikely(!bi))
		pvh_crash("Incompatible or corrupted bootinfo");

	/* We have to call this here as the very early do_uk_reloc32 relocator
	 * does not also relocate the UKPLAT_MEMRT_KERNEL mrd's like its C
	 * equivalent, do_uk_reloc, does.
	 */
	do_uk_reloc_kmrds(0, 0);

	memcpy(bi->bootloader, "Xen", sizeof("Xen"));
	memcpy(bi->bootprotocol, "PVH", sizeof("PVH"));

	reserve_range((__paddr_t)si, sizeof(*si));
	pvh_init_cmdline(bi, si);
	pvh_init_modules(bi, si);
	pvh_init_memory(bi, si);
	reserve_ranges_insert(bi);

	shared_info_init();
	xen_time_boot_init();
	start_info_init();

	/* Set up events. The callback vector is only used after interrupts
	 * get enabled, which happens after the CPU exception table is set up.
	 */
	init_events();
	callback_vector_init();

	_ukplat_entry(bi);
}
