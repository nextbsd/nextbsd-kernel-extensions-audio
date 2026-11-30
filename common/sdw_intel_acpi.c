// SPDX-License-Identifier: BSD-3-Clause
// Copyright(c) 2015-2021 Intel Corporation.
//
// Modified for NextBSD, 2026: the link selection rule of
// sdw_intel_scan_controller() and is_link_enabled() from Linux
// sound/hda/intel-sdw-acpi.c (dual GPL-2.0 OR BSD-3-Clause, used here
// under BSD-3-Clause), separated from the ACPI walk so that userland
// (tools/sdwacpi) and the kernel share it.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
//
//  * Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
//  * Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in
//    the documentation and/or other materials provided with the
//    distribution.
//  * Neither the name of Intel Corporation nor the names of its
//    contributors may be used to endorse or promote products derived
//    from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#include "sdw_intel_acpi.h"

static unsigned int
popcount32(uint32_t v)
{
	unsigned int n;

	for (n = 0; v != 0; v &= v - 1)
		n++;
	return (n);
}

static int
is_link_enabled(const struct sdw_intel_ctrl_props *p, unsigned int i)
{
	/* No mipi-sdw-link-N-subproperties child: not enabled. */
	if (!p->link_present[i])
		return (0);
	if (p->link_quirk_mask[i] & SDW_INTEL_QUIRK_MASK_BUS_DISABLE)
		return (0);
	return (1);
}

int
sdw_intel_link_mask(const struct sdw_intel_ctrl_props *p, uint32_t override,
    struct sdw_intel_links *out)
{
	unsigned int i;

	out->count = 0;
	out->list = 0;
	out->link_mask = 0;

	/* A manager list, when present, wins over the master count. */
	if (p->has_manager_list) {
		out->list = p->manager_list;
		out->count = popcount32(p->manager_list);
	} else if (p->has_master_count) {
		out->count = p->master_count;
		if (out->count > 32)
			return (EINVAL);
		out->list = out->count == 32 ? 0xffffffffu :
		    (1u << out->count) - 1;
	} else
		return (ENOENT);

	if (out->count > SDW_INTEL_MAX_LINKS)
		return (EINVAL);
	if (out->count == 0)
		return (ENODEV);

	for (i = 0; i < SDW_INTEL_MAX_LINKS; i++) {
		if ((out->list & (1u << i)) == 0)
			continue;
		if (override != 0 && (override & (1u << i)) == 0)
			continue;
		if (!is_link_enabled(p, i))
			continue;
		out->link_mask |= 1u << i;
	}
	return (0);
}
