/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
/* Taken from Mini-OS */

#include <stdint.h>
#include <stddef.h>
#include <uk/print.h>
#include <xen/xen.h>
#include <xen/grant_table.h>
#include <common/hypervisor.h>
#include <xen-x86/mm.h>
#include <xen-x86/hypercall.h>
#include <xen/memory.h>
#include <uk/assert.h>
#include <uk/essentials.h>


#ifdef XEN_PARAVIRT
grant_entry_v1_t *gnttab_arch_init(int grant_frames_num)
{
	grant_entry_v1_t *gnte = NULL;
	struct gnttab_setup_table setup;
	unsigned long frames[grant_frames_num];
	int rc;

	setup.dom = DOMID_SELF;
	setup.nr_frames = grant_frames_num;
	set_xen_guest_handle(setup.frame_list, frames);

	rc = HYPERVISOR_grant_table_op(GNTTABOP_setup_table, &setup, 1);
	if (rc) {
		uk_pr_err("Hypercall error: %d\n", rc);
		goto out;
	}
	if (setup.status != GNTST_okay) {
		uk_pr_err("Hypercall status: %d\n", setup.status);
		goto out;
	}

	gnte = map_frames(frames, grant_frames_num, ukplat_memallocator_get());

out:
	return gnte;
}
#else /* !XEN_PARAVIRT */
/* NOTE: Must be in sync with NR_GRANT_FRAMES */
#define PVH_MAX_GRANT_FRAMES	4

/* Guest-physical frames where the grant table frames get mapped. Their
 * original backing RAM pages are given back to the hypervisor.
 */
static grant_entry_v1_t gnttab_frames[PVH_MAX_GRANT_FRAMES]
	[UK_PAGING_PAGE_SIZE / sizeof(grant_entry_v1_t)]
	__align(UK_PAGING_PAGE_SIZE);

grant_entry_v1_t *gnttab_arch_init(int grant_frames_num)
{
	struct xen_add_to_physmap xatp;
	int i, rc;

	UK_ASSERT(grant_frames_num <= PVH_MAX_GRANT_FRAMES);

	for (i = 0; i < grant_frames_num; i++) {
		xatp.domid = DOMID_SELF;
		xatp.size = 0;
		xatp.space = XENMAPSPACE_grant_table;
		xatp.idx = i;
		xatp.gpfn = virt_to_pfn(gnttab_frames[i]);

		rc = HYPERVISOR_memory_op(XENMEM_add_to_physmap, &xatp);
		if (rc) {
			uk_pr_err("Failed to map grant frame %d: %d\n", i, rc);
			return NULL;
		}
	}

	return gnttab_frames[0];
}
#endif /* !XEN_PARAVIRT */
