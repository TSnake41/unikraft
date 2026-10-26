/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Andrei Stan <andreistan2003@gmail.com>.
 * Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/config.h>
#include <uk/arch/limits.h>
#include <uk/asm.h>
#include <uk/reloc.h>
#include <uk/lcpu/start.h>
#include <xen/elfnote.h>

/* See XEN_HVM_START_MAGIC_VALUE in xen/arch-x86/hvm/start_info.h */
#define PVH_START_MAGIC_VALUE	0x336ec578

#define ELFNOTE(name, type, desc)					\
	.pushsection .note.name, "a", @note				;\
	.align 4							;\
	.long 2f - 1f		/* namesz */				;\
	.long 4f - 3f		/* descsz */				;\
	.long type		/* type   */				;\
1:	.asciz #name		/* name   */				;\
2:	.align 4							;\
3:	desc			/* desc   */				;\
4:	.align 4							;\
	.popsection

ELFNOTE(Xen, XEN_ELFNOTE_GUEST_OS, .asciz "Unikraft")
ELFNOTE(Xen, XEN_ELFNOTE_XEN_VERSION, .asciz "xen-3.0")
/* NOTE: XEN_ELFNOTE_PHYS32_ENTRY is emitted by the linker script */

/**
 * Stack used by the relocator and the CPU initialization code
 */
.section .bss
.align 16
.space 4096
pvh_bootstack:

/**
 * Hypercall page, filled by Xen once its guest physical address is written
 * to the MSR advertised by the Xen CPUID leaves.
 */
.section .text
.align __PAGE_SIZE
.globl hypercall_page
hypercall_page:
	.fill __PAGE_SIZE, 1, 0xcc	/* int3 until Xen fills the page */

/**
 * 32-bit PVH entry function
 *
 * EBX contains the physical address of the `struct hvm_start_info`.
 * Protected mode enabled, paging disabled, flat 4GiB CS (execute/read) and
 * DS, ES, SS (read/write) segments, TR is a 32-bit TSS. Interrupts disabled.
 */
.code32
.section .text.32.boot
ENTRY(_libxenplat_start)
	cmpl	$PVH_START_MAGIC_VALUE, (%ebx)
	jne	no_pvh

	/* The image is loaded by Xen at its link-time address */
	movl	$0x00100000, %edi
	movl	$0x00000000, %esi
	movl	$0x00100000, %edx
	do_uk_reloc32	0

	ur_mov	pvh_bootstack, %edi, 4, _phys
	ur_mov	uk_plat_native_sstackp, %esi, 4, _phys
	movl	%edi, (%esi)

	ur_mov	pvh_entry, %edi, 4, _phys
	ur_mov	uk_plat_native_sentry, %esi, 4, _phys
	movl	%edi, (%esi)

	ur_mov	uk_plat_native_sarg, %esi, 4, _phys
	movl	%ebx, (%esi)

	ur_mov	lcpu_start32, %ebx, 4, _phys
	jmp	*%ebx

no_pvh:
	cli
1:
	hlt
	jmp	1b
END(_libxenplat_start)
