/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Joseph Maloney
 *
 * Decoder for the ACPI NHLT (Non HD Audio Link Table).  The layout
 * follows ACPICA's actbl2.h (ACPI_TABLE_NHLT and friends); the table
 * is read byte by byte, little-endian, with bounds checks, so the
 * decoder needs no packed structures and no allocation.  It builds in
 * the kernel (with _KERNEL) and in userland.
 */

#ifndef _NHLT_H_
#define	_NHLT_H_

#ifdef _KERNEL
#include <sys/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define	NHLT_LINK_HDA		0
#define	NHLT_LINK_DSP		1
#define	NHLT_LINK_PDM		2	/* DMIC */
#define	NHLT_LINK_SSP		3
#define	NHLT_LINK_SLIMBUS	4
#define	NHLT_LINK_SDW		5
#define	NHLT_LINK_UAOL		6

#define	NHLT_DEVID_DMIC		0xae20
#define	NHLT_DEVID_BT		0xae30
#define	NHLT_DEVID_I2S		0xae34

#define	NHLT_DIR_RENDER		0
#define	NHLT_DIR_CAPTURE	1
#define	NHLT_DIR_RENDER_LOOPBACK 2
#define	NHLT_DIR_RENDER_FEEDBACK 3

#define	NHLT_CONFIG_GENERIC	0
#define	NHLT_CONFIG_MICARRAY	1

#define	NHLT_ARRAY_LINEAR2_SMALL	0xa
#define	NHLT_ARRAY_LINEAR2_BIG		0xb
#define	NHLT_ARRAY_LINEAR4_GEO1		0xc
#define	NHLT_ARRAY_PLANAR4_LSHAPED	0xd
#define	NHLT_ARRAY_LINEAR4_GEO2		0xe
#define	NHLT_ARRAY_VENDOR		0xf

#define	NHLT_MAX_ENDPOINTS	16
#define	NHLT_MAX_FORMATS	16

struct nhlt_format {
	uint16_t	format_tag;	/* 0xfffe = WAVE_FORMAT_EXTENSIBLE */
	uint16_t	channels;
	uint32_t	rate;
	uint32_t	avg_bytes_per_sec;
	uint16_t	block_align;
	uint16_t	bits;		/* container bits per sample */
	uint16_t	valid_bits;
	uint32_t	channel_mask;
	uint8_t		subformat[16];
	uint32_t	blob_size;	/* vendor (DSP) configuration blob */
	uint32_t	blob_offset;	/* offset of the blob in the table */
};

struct nhlt_endpoint {
	uint32_t	offset;		/* of the endpoint in the table */
	uint32_t	length;
	uint8_t		link_type;
	uint8_t		instance_id;
	uint16_t	vendor_id;
	uint16_t	device_id;
	uint16_t	revision_id;
	uint32_t	subsystem_id;
	uint8_t		device_type;
	uint8_t		direction;
	uint8_t		virtual_bus_id;

	uint32_t	devcfg_size;	/* device-specific config size */
	int		has_virtual_slot;
	uint8_t		virtual_slot;
	int		has_config_type;
	uint8_t		config_type;
	int		has_array_type;
	uint8_t		array_type;	/* raw byte; type is the low nibble */
	int		mic_count;	/* from the device config; -1 unknown */
	int		max_channels;	/* largest channel count in formats */

	unsigned int	nformats;	/* formats in the table */
	unsigned int	nformats_decoded;
	struct nhlt_format formats[NHLT_MAX_FORMATS];

	int		ndevices;	/* DevicesInfo entries; -1 absent */
};

struct nhlt_info {
	unsigned int	nendpoints;	/* EndpointsCount from the table */
	unsigned int	nendpoints_decoded;
	struct nhlt_endpoint endpoints[NHLT_MAX_ENDPOINTS];
	int		has_oed;
	uint32_t	oed_size;
	int		truncated;	/* table shorter than it claims */
};

/*
 * Decodes 'len' bytes of an NHLT table, header included.  Returns 0,
 * or an errno value if the buffer is not an NHLT table.  A table cut
 * short sets 'truncated' and keeps what was decoded.
 */
int		nhlt_decode(const uint8_t *tbl, size_t len,
		    struct nhlt_info *out);

/* Number of PDM (DMIC) capture endpoints; mics in *mics if not NULL. */
int		nhlt_dmic_endpoints(const struct nhlt_info *ni, int *mics);

const char	*nhlt_link_name(uint8_t link_type);
const char	*nhlt_dir_name(uint8_t dir);
const char	*nhlt_array_name(uint8_t array_type);

#endif /* !_NHLT_H_ */
