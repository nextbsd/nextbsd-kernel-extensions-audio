/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Joseph Maloney
 *
 * SoundWire peripheral addressing as described by the MIPI DisCo
 * specification for SoundWire: the 64-bit ACPI _ADR of a peripheral
 * below an Intel SoundWire controller, and the properties the
 * firmware publishes in _DSD.  Header-only so that both the userland
 * sdwacpi tool and the kernel (SoundWire.kext) can include it.
 */

#ifndef _SDW_ADR_H_
#define	_SDW_ADR_H_

#ifdef _KERNEL
#include <sys/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

/*
 * Peripheral _ADR layout (DisCo for SoundWire, "Peripheral Device
 * Address"):
 *   63..52  reserved
 *   51..48  link (controller-relative link ID)
 *   47..44  SoundWire version (1 = 1.0, 2 = 1.1, 3 = 1.2, ...)
 *   43..40  unique ID (tells identical parts on one link apart)
 *   39..24  MIPI manufacturer ID
 *   23..8   part ID
 *    7..0   class ID (0 = no class, 1 = SDCA)
 */
struct sdw_adr {
	uint8_t		link;
	uint8_t		version;
	uint8_t		unique_id;
	uint16_t	mfg_id;
	uint16_t	part_id;
	uint8_t		class_id;
};

static inline void
sdw_adr_decode(uint64_t adr, struct sdw_adr *a)
{
	a->link = (adr >> 48) & 0xf;
	a->version = (adr >> 44) & 0xf;
	a->unique_id = (adr >> 40) & 0xf;
	a->mfg_id = (adr >> 24) & 0xffff;
	a->part_id = (adr >> 8) & 0xffff;
	a->class_id = adr & 0xff;
}

/*
 * The Intel SoundWire controller is the HDAS child (or grandchild)
 * whose 32-bit _ADR has link type 4 in bits 31..28; firmware uses
 * 0x40000000.
 */
#define	SDW_INTEL_CTRL_ADR		0x40000000u
#define	SDW_INTEL_ADR_LINK_TYPE(adr)	(((adr) >> 28) & 0xf)
#define	SDW_INTEL_LINK_TYPE		4
#define	SDW_INTEL_MAX_LINKS		4	/* cAVS 2.5 (TGL/ADL/RPL) */

/* "intel-quirk-mask" bits in mipi-sdw-link-N-subproperties. */
#define	SDW_INTEL_QUIRK_MASK_BUS_DISABLE	(1u << 1)

/* _DSD UUIDs (ACPI device properties and hierarchical data extension). */
#define	ACPI_DSD_UUID_PROPERTIES	"daffd814-6eba-4d8c-8a91-bc9bbf4aa301"
#define	ACPI_DSD_UUID_HIERARCHY		"dbb8e3e6-5886-4ba6-8795-1319f52a966b"

/* Property names from the DisCo specification and Intel's extensions. */
#define	SDW_PROP_SW_IF_REV		"mipi-sdw-sw-interface-revision"
#define	SDW_PROP_MASTER_COUNT		"mipi-sdw-master-count"
#define	SDW_PROP_MANAGER_LIST		"mipi-sdw-manager-list"
#define	SDW_PROP_LINK_FMT		"mipi-sdw-link-%u-subproperties"
#define	SDW_PROP_CLOCK_FREQS		"mipi-sdw-clock-frequencies-supported"
#define	SDW_PROP_FRAME_RATE		"mipi-sdw-default-frame-rate"
#define	SDW_PROP_FRAME_ROWS		"mipi-sdw-default-frame-row-size"
#define	SDW_PROP_FRAME_COLS		"mipi-sdw-default-frame-col-size"
#define	SDW_PROP_DYN_FRAME_SHAPE	"mipi-sdw-dynamic-frame-shape"
#define	SDW_PROP_CMD_ERR_THRESHOLD	"mipi-sdw-command-error-threshold"
#define	SDW_PROP_SOURCE_PORTS		"mipi-sdw-source-port-list"
#define	SDW_PROP_SINK_PORTS		"mipi-sdw-sink-port-list"
#define	SDW_INTEL_PROP_QUIRK_MASK	"intel-quirk-mask"
#define	SDW_INTEL_PROP_IP_CLOCK		"intel-sdw-ip-clock"
#define	SDW_INTEL_PROP_AUTO_CLKSTOP	"intel-autonomous-clock-stop"
#define	SDW_INTEL_PROP_DOAIS		"intel-sdw-doais"
#define	SDW_INTEL_PROP_DODS		"intel-sdw-dods"

/* MIPI manufacturer IDs and parts seen on Intel SoundWire laptops. */
#define	SDW_MFG_REALTEK		0x025d
#define	SDW_MFG_MAXIM		0x019f
#define	SDW_MFG_CIRRUS		0x01fa

static inline const char *
sdw_mfg_name(uint16_t mfg)
{
	switch (mfg) {
	case SDW_MFG_REALTEK:	return ("Realtek");
	case SDW_MFG_MAXIM:	return ("Maxim");
	case SDW_MFG_CIRRUS:	return ("Cirrus Logic");
	default:		return (NULL);
	}
}

/* Returns a short part name, or NULL when the part is unknown. */
static inline const char *
sdw_part_name(uint16_t mfg, uint16_t part)
{
	if (mfg == SDW_MFG_REALTEK) {
		switch (part) {
		case 0x0711:	return ("RT711");
		case 0x0712:	return ("RT712");
		case 0x0713:	return ("RT713");
		case 0x0714:	return ("RT714");
		case 0x0715:	return ("RT715");
		case 0x0722:	return ("RT722");
		case 0x1308:	return ("RT1308");
		case 0x1316:	return ("RT1316");
		case 0x1318:	return ("RT1318");
		}
	}
	return (NULL);
}

#endif /* !_SDW_ADR_H_ */
