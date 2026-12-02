/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2015-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the SoundWire register map and bus types,
 * taken from Linux include/linux/soundwire/sdw_registers.h and sdw.h and
 * drivers/soundwire/bus.h (dual GPL-2.0 OR BSD-3-Clause, used here under
 * BSD-3-Clause), cut down to what enumeration and register access need and
 * rewritten for FreeBSD newbus, sx(9) and msleep(9).
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *  * Neither the name of Intel Corporation nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _SDW_H_
#define _SDW_H_

#include <sys/_lock.h>
#include <sys/_mutex.h>
#include <sys/_sx.h>
#include <sys/_task.h>
#include <sys/sysctl.h>

/*
 * Register addresses (SoundWire 1.2). Addresses below 0x8000 need no
 * paging; above, SCP_AddrPage1/2 carry address bits 30:23 and 22:15 and
 * bit 15 of the command address is set.
 */
#define	SDW_REGADDR			0x00007fffu
#define	SDW_SCP_ADDRPAGE2_SHIFT		15
#define	SDW_SCP_ADDRPAGE2_MASK		(0xffu << SDW_SCP_ADDRPAGE2_SHIFT)
#define	SDW_SCP_ADDRPAGE1_SHIFT		23
#define	SDW_SCP_ADDRPAGE1_MASK		(0xffu << SDW_SCP_ADDRPAGE1_SHIFT)
#define	SDW_REG_NO_PAGE			0x00008000u
#define	SDW_REG_OPTIONAL_PAGE		0x00010000u
#define	SDW_REG_MAX			0x48000000u

#define	SDW_DP0_INT			0x00
#define	SDW_DP0_INTMASK			0x01
#define	SDW_SCP_INT1			0x40
#define	SDW_SCP_INTMASK1		0x41
#define	SDW_SCP_INT1_PARITY		0x01
#define	SDW_SCP_INT1_BUS_CLASH		0x02
#define	SDW_SCP_INTSTAT2		0x42
#define	SDW_SCP_INTSTAT3		0x43
#define	SDW_SCP_CTRL			0x44
#define	SDW_SCP_STAT			0x44
#define	SDW_SCP_SYSTEMCTRL		0x45
#define	SDW_SCP_DEVNUMBER		0x46
#define	SDW_SCP_ADDRPAGE1		0x48
#define	SDW_SCP_ADDRPAGE2		0x49
#define	SDW_SCP_COMMIT			0x4c
#define	SDW_SCP_BUS_CLOCK_BASE		0x4d
#define	SDW_SCP_BASE_CLOCK_19200000_HZ	0x1
#define	SDW_SCP_BASE_CLOCK_24000000_HZ	0x2
#define	SDW_SCP_BASE_CLOCK_24576000_HZ	0x3
#define	SDW_SCP_BASE_CLOCK_22579200_HZ	0x4
#define	SDW_SCP_BASE_CLOCK_32000000_HZ	0x5
#define	SDW_SCP_DEVID_0			0x50	/* .. 0x55 */
#define	SDW_SCP_SDCA_INT1		0x58
#define	SDW_SCP_BUSCLOCK_SCALE_B0	0x62
#define	SDW_SCP_BUSCLOCK_SCALE_B1	0x72

#define	SDW_NUM_DEV_ID_REGISTERS	6
#define	SDW_ENUM_DEV_NUM		0
#define	SDW_BROADCAST_DEV_NUM		15
#define	SDW_MAX_DEVICES			11
#define	SDW_IGNORED_UNIQUE_ID		0xff
#define	SDW_DOUBLE_RATE_FACTOR		2
#define	SDW_FRAME_ROWS			24
#define	SDW_FRAME_COLS			8

/* The 48-bit device ID: version, unique ID, manufacturer, part, class. */
#define	SDW_VERSION(a)		((uint8_t)(((a) >> 44) & 0xf))
#define	SDW_UNIQUE_ID(a)	((uint8_t)(((a) >> 40) & 0xf))
#define	SDW_MFG_ID(a)		((uint16_t)(((a) >> 24) & 0xffff))
#define	SDW_PART_ID(a)		((uint16_t)(((a) >> 8) & 0xffff))
#define	SDW_CLASS_ID(a)		((uint8_t)((a) & 0xff))

struct sdw_slave_id {
	uint16_t	mfg_id;
	uint16_t	part_id;
	uint8_t		class_id;
	uint8_t		unique_id;
	uint8_t		sdw_version;
};

/* Peripheral state, as PING frames report it (2 bits per device). */
enum sdw_slave_status {
	SDW_SLAVE_UNATTACHED = 0,
	SDW_SLAVE_ATTACHED = 1,
	SDW_SLAVE_ALERT = 2,
	SDW_SLAVE_RESERVED = 3,
};

/* What a command FIFO transfer came back with. */
enum sdw_command_response {
	SDW_CMD_OK = 0,
	SDW_CMD_IGNORED = 1,	/* nobody acknowledged */
	SDW_CMD_FAIL = 2,	/* NAK */
	SDW_CMD_TIMEOUT = 3,
	SDW_CMD_FAIL_OTHER = 4,
};

/* The errno of a command nobody acknowledged (Linux: -ENODATA). */
#define	SDW_ENOACK			ENOENT

#define	SDW_MSG_FLAG_READ		0
#define	SDW_MSG_FLAG_WRITE		1

struct sdw_msg {
	uint16_t	addr;		/* 16-bit command address */
	uint16_t	len;
	uint8_t		dev_num;
	uint8_t		addr_page1;
	uint8_t		addr_page2;
	uint8_t		flags;		/* SDW_MSG_FLAG_* */
	uint8_t		*buf;
	bool		ssp_sync;
	bool		page;		/* program SCP_AddrPage1/2 first */
};

/* Master properties: DisCo plus the Intel extensions (mipi_disco.c). */
struct sdw_master_prop {
	uint32_t	mclk_freq;		/* bus input clock */
	uint32_t	max_clk_freq;		/* bus clock */
	uint32_t	default_frame_rate;
	uint32_t	default_row;
	uint32_t	default_col;
	uint32_t	err_threshold;
	uint32_t	quirk_mask;		/* intel-quirk-mask */
	uint16_t	doais;
	uint16_t	dods;
	bool		dynamic_frame;
	bool		hw_disabled;
	bool		clk_stop_mode0;
	bool		clk_stop_mode1;
};

/* Peripheral properties from DisCo (sdw_slave_read_prop()). */
struct sdw_slave_prop {
	uint32_t	sw_if_rev;
	uint32_t	source_ports;
	uint32_t	sink_ports;
	bool		paging_support;
	bool		clk_stop_mode1;
	bool		simple_clk_stop;
	bool		high_phy;
	bool		bank_delay;
	bool		have_dp0;
};

struct sdw_bus;
struct sdw_regcache;

/* What the bus needs from a master (struct sdw_master_ops). */
struct sdw_master_ops {
	enum sdw_command_response (*xfer_msg)(struct sdw_bus *,
	    struct sdw_msg *);
	uint32_t (*read_ping_status)(struct sdw_bus *);
};

/* A peripheral the platform firmware describes, or one that showed up. */
struct sdw_slave {
	struct sdw_bus		*bus;
	device_t		 dev;		/* newbus child, or NULL */
	uint64_t		 adr;		/* ACPI _ADR */
	char			 acpi_name[8];	/* SWD0 ... */
	struct sdw_slave_id	 id;
	struct sdw_slave_prop	 prop;
	enum sdw_slave_status	 status;
	uint8_t			 dev_num;	/* 0 until assigned */
	uint8_t			 dev_num_sticky;
	bool			 described;	/* from ACPI */
	bool			 initialized;	/* sdw_initialize_slave() ran */
	uint32_t		 attach_count;
	uint32_t		 unattach_count;
	uint32_t		 init_errors;
	struct sdw_regcache	*cache;		/* sdw_regmap.c */
	char			 reg_result[128];
};

/*
 * One SoundWire bus (one link). The master driver embeds it, fills in
 * link_id, prop and ops, and calls sdw_bus_init().
 */
struct sdw_bus {
	device_t		 dev;		/* the master */
	int			 link_id;
	const struct sdw_master_ops *ops;
	struct sdw_master_prop	 prop;
	uint32_t		 curr_dr_freq;	/* double-rate bus frequency */
	struct sx		 msg_lock;	/* one message at a time */
	struct sx		 bus_lock;	/* slaves, numbering */
	struct sdw_slave	 slaves[SDW_MAX_DEVICES];
	int			 nslaves;
	uint32_t		 assigned;	/* bit per device number in use */
	uint64_t		 cnt_xfer;
	uint64_t		 cnt_xfer_err;
	uint64_t		 cnt_status;
	int			 debug;
};

/* sdw_bus.c: the bus core (T8). */
int	sdw_bus_init(struct sdw_bus *, device_t, int,
	    const struct sdw_master_ops *);
void	sdw_bus_fini(struct sdw_bus *);
struct sdw_slave *sdw_bus_add_slave(struct sdw_bus *, uint64_t,
	    const char *);
int	sdw_transfer(struct sdw_bus *, struct sdw_msg *);
int	sdw_read(struct sdw_slave *, uint32_t, uint8_t *);
int	sdw_write(struct sdw_slave *, uint32_t, uint8_t);
int	sdw_nread(struct sdw_slave *, uint32_t, size_t, uint8_t *);
int	sdw_nwrite(struct sdw_slave *, uint32_t, size_t, const uint8_t *);
int	sdw_update(struct sdw_slave *, uint32_t, uint8_t, uint8_t);
int	sdw_handle_slave_status(struct sdw_bus *,
	    enum sdw_slave_status[SDW_MAX_DEVICES + 1]);
void	sdw_ping_status_to_array(uint32_t,
	    enum sdw_slave_status[SDW_MAX_DEVICES + 1]);
const char *sdw_status_name(enum sdw_slave_status);
int	sdw_find_row_index(int);
int	sdw_find_col_index(int);
void	sdw_bus_sysctl(struct sdw_bus *, struct sysctl_ctx_list *,
	    struct sysctl_oid_list *);

/* sdw_acpi.c: DisCo from ACPI. */
int	sdw_acpi_link_prop(device_t, int, struct sdw_master_prop *);
int	sdw_acpi_add_slaves(device_t, struct sdw_bus *);
int	sdw_acpi_link_mask(device_t, uint32_t *, uint32_t *);

/* sdw_regmap.c: register access the way SoundWire and SDCA define it (T10). */
int	sdw_regmap_read(struct sdw_slave *, uint32_t, uint8_t *);
int	sdw_regmap_write(struct sdw_slave *, uint32_t, uint8_t);
int	sdw_regmap_mbq_read(struct sdw_slave *, uint32_t, int, uint32_t *);
int	sdw_regmap_mbq_write(struct sdw_slave *, uint32_t, int, uint32_t);
int	sdw_regmap_sync(struct sdw_slave *);
void	sdw_regmap_sysctl(struct sdw_slave *, struct sysctl_ctx_list *,
	    struct sysctl_oid_list *);
void	sdw_regmap_detach(struct sdw_slave *);

/* Newbus instance variables of a peripheral (sdw0 ...). */
enum {
	SDW_IVAR_LINK,
	SDW_IVAR_MFG,
	SDW_IVAR_PART,
	SDW_IVAR_CLASS,
	SDW_IVAR_UNIQUE,
	SDW_IVAR_DEVNUM,
	SDW_IVAR_STATUS,
	SDW_IVAR_SLAVE,		/* struct sdw_slave * */
};

#endif /* _SDW_H_ */
