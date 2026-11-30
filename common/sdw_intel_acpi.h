/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright(c) 2015-2021 Intel Corporation. */
/* Modified for NextBSD, 2026: see sdw_intel_acpi.c. */

#ifndef _SDW_INTEL_ACPI_H_
#define	_SDW_INTEL_ACPI_H_

#ifdef _KERNEL
#include <sys/types.h>
#else
#include <stdint.h>
#endif

#include "sdw_adr.h"

/*
 * What the firmware says about the controller, already read from
 * _DSD by the caller (userland: decompiled ASL; kernel: ACPICA).
 */
struct sdw_intel_ctrl_props {
	int		has_manager_list;	/* mipi-sdw-manager-list present */
	uint32_t	manager_list;
	int		has_master_count;	/* mipi-sdw-master-count present */
	uint32_t	master_count;
	/* Per link: subproperties present, and its intel-quirk-mask. */
	int		link_present[SDW_INTEL_MAX_LINKS];
	uint32_t	link_quirk_mask[SDW_INTEL_MAX_LINKS];
};

struct sdw_intel_links {
	uint32_t	count;		/* links the firmware declares */
	uint32_t	list;		/* bitmap of declared links */
	uint32_t	link_mask;	/* links to enable */
};

/*
 * Applies the link selection rule.  'override' is an optional user
 * mask (0 = none).  Returns 0, or an errno value when the firmware
 * description is unusable.
 */
int	sdw_intel_link_mask(const struct sdw_intel_ctrl_props *p,
	    uint32_t override, struct sdw_intel_links *out);

#endif /* !_SDW_INTEL_ACPI_H_ */
