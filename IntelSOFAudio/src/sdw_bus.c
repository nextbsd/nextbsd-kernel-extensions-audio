/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2015-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the SoundWire bus core, from Linux
 * drivers/soundwire/bus.c, slave.c and stream.c (dual GPL-2.0 OR
 * BSD-3-Clause, used here under BSD-3-Clause): message transfer with
 * SCP paging, device number assignment, the peripheral status state
 * machine and peripheral initialisation (bus clock base and scale, the
 * initial clash and parity status). The Linux device model, completions
 * and mutexes are replaced by newbus children, sx(9) and the master's
 * taskqueue; the runtime PM and clock stop paths are not ported yet.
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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include "sdw.h"
#include "sdw_adr.h"

/* Frame shapes (SoundWire 1.2 table 87/88 indices). */
static const int sdw_rows[SDW_FRAME_ROWS] = {
	48, 50, 60, 64, 75, 80, 125, 147, 96, 100, 120, 128, 150, 160, 250,
	0, 192, 200, 240, 256, 72, 144, 90, 180,
};
static const int sdw_cols[SDW_FRAME_COLS] = { 2, 4, 6, 8, 10, 12, 14, 16 };

int
sdw_find_row_index(int row)
{
	int i;

	for (i = 0; i < SDW_FRAME_ROWS; i++)
		if (sdw_rows[i] == row)
			return (i);
	return (0);
}

int
sdw_find_col_index(int col)
{
	int i;

	for (i = 0; i < SDW_FRAME_COLS; i++)
		if (sdw_cols[i] == col)
			return (i);
	return (0);
}

const char *
sdw_status_name(enum sdw_slave_status st)
{
	switch (st) {
	case SDW_SLAVE_UNATTACHED:	return ("UNATTACHED");
	case SDW_SLAVE_ATTACHED:	return ("ATTACHED");
	case SDW_SLAVE_ALERT:		return ("ALERT");
	default:			return ("RESERVED");
	}
}

/* Two bits per device in the master's PING status register. */
void
sdw_ping_status_to_array(uint32_t val,
    enum sdw_slave_status status[SDW_MAX_DEVICES + 1])
{
	int i;

	for (i = 0; i <= SDW_MAX_DEVICES; i++, val >>= 2)
		status[i] = (enum sdw_slave_status)(val & 0x3);
}

int
sdw_bus_init(struct sdw_bus *bus, device_t dev, int link,
    const struct sdw_master_ops *ops)
{
	bus->dev = dev;
	bus->link_id = link;
	bus->ops = ops;
	sx_init(&bus->msg_lock, "sdw msg");
	sx_init(&bus->bus_lock, "sdw bus");
	/* Device number 0 is for enumeration; numbers start at 1. */
	bus->assigned = 1u << SDW_ENUM_DEV_NUM;
	bus->curr_dr_freq = bus->prop.max_clk_freq * SDW_DOUBLE_RATE_FACTOR;
	sdw_bus_reset_params(bus);
	return (0);
}

/* After a bus reset: bank 0 is active, nothing streams. */
void
sdw_bus_reset_params(struct sdw_bus *bus)
{
	memset(&bus->params, 0, sizeof(bus->params));
	bus->params.curr_dr_freq = bus->curr_dr_freq;
	bus->params.row = bus->prop.default_row;
	bus->params.col = bus->prop.default_col;
	bus->params.curr_bank = 0;
	bus->params.next_bank = 1;
	bus->nstreams = 0;
}

void
sdw_bus_fini(struct sdw_bus *bus)
{
	sx_destroy(&bus->bus_lock);
	sx_destroy(&bus->msg_lock);
}

/*
 * A peripheral from platform firmware (_ADR), or, with name NULL, one that
 * enumerated without a description. Returns NULL when the table is full.
 */
struct sdw_slave *
sdw_bus_add_slave(struct sdw_bus *bus, uint64_t adr, const char *name)
{
	struct sdw_slave *s;

	if (bus->nslaves >= SDW_MAX_DEVICES)
		return (NULL);
	s = &bus->slaves[bus->nslaves++];
	memset(s, 0, sizeof(*s));
	s->bus = bus;
	s->adr = adr;
	s->described = name != NULL;
	if (name != NULL)
		strlcpy(s->acpi_name, name, sizeof(s->acpi_name));
	s->id.sdw_version = SDW_VERSION(adr);
	s->id.unique_id = SDW_UNIQUE_ID(adr);
	s->id.mfg_id = SDW_MFG_ID(adr);
	s->id.part_id = SDW_PART_ID(adr);
	s->id.class_id = SDW_CLASS_ID(adr);
	/* SDCA (class 1) needs 32-bit register addresses, so paging. */
	if (s->id.class_id != 0)
		s->prop.paging_support = true;
	s->status = SDW_SLAVE_UNATTACHED;
	return (s);
}

/*
 * The unique ID only tells apart identical parts on one link; with a
 * single part of a kind it is ignored, as Linux does for ACPI peripherals.
 */
static bool
sdw_unique_id_matters(struct sdw_bus *bus, const struct sdw_slave *s)
{
	int i, n;

	for (i = n = 0; i < bus->nslaves; i++)
		if (bus->slaves[i].described &&
		    bus->slaves[i].id.mfg_id == s->id.mfg_id &&
		    bus->slaves[i].id.part_id == s->id.part_id)
			n++;
	return (n > 1);
}

static bool
sdw_compare_devid(struct sdw_bus *bus, const struct sdw_slave *s,
    const struct sdw_slave_id *id)
{
	if (s->id.mfg_id != id->mfg_id || s->id.part_id != id->part_id ||
	    s->id.class_id != id->class_id)
		return (false);
	return (!sdw_unique_id_matters(bus, s) ||
	    s->id.unique_id == id->unique_id);
}

static struct sdw_slave *
sdw_get_slave(struct sdw_bus *bus, int dev_num)
{
	int i;

	for (i = 0; i < bus->nslaves; i++)
		if (bus->slaves[i].dev_num == dev_num)
			return (&bus->slaves[i]);
	return (NULL);
}

/*
 * sdw_fill_msg(): addresses at or above 0x8000 go through SCP_AddrPage1/2
 * (always above 0x10000; between, only for peripherals that page).
 */
static int
sdw_fill_msg(struct sdw_msg *msg, struct sdw_slave *s, uint32_t addr,
    size_t count, uint8_t dev_num, uint8_t flags, uint8_t *buf)
{
	memset(msg, 0, sizeof(*msg));
	msg->addr = (uint16_t)addr;
	msg->len = (uint16_t)count;
	msg->dev_num = dev_num;
	msg->flags = flags;
	msg->buf = buf;
	if (addr < SDW_REG_NO_PAGE)
		return (0);
	if (addr >= SDW_REG_MAX)
		return (EINVAL);
	if (addr < SDW_REG_OPTIONAL_PAGE && s != NULL &&
	    !s->prop.paging_support)
		return (0);
	if (dev_num == SDW_ENUM_DEV_NUM || dev_num == SDW_BROADCAST_DEV_NUM ||
	    s == NULL || !s->prop.paging_support)
		return (EINVAL);
	msg->addr_page1 = (addr & SDW_SCP_ADDRPAGE1_MASK) >>
	    SDW_SCP_ADDRPAGE1_SHIFT;
	msg->addr_page2 = (addr & SDW_SCP_ADDRPAGE2_MASK) >>
	    SDW_SCP_ADDRPAGE2_SHIFT;
	msg->addr |= 0x8000;
	msg->page = true;
	return (0);
}

/* find_response_code(): IGNORED is SDW_ENOACK (no device answered). */
static int
sdw_response_errno(enum sdw_command_response r)
{
	switch (r) {
	case SDW_CMD_OK:	return (0);
	case SDW_CMD_IGNORED:	return (SDW_ENOACK);
	case SDW_CMD_TIMEOUT:	return (ETIMEDOUT);
	default:		return (EIO);
	}
}

static int
sdw_transfer_locked(struct sdw_bus *bus, struct sdw_msg *msg)
{
	uint32_t i;
	int error;

	sx_assert(&bus->msg_lock, SA_XLOCKED);
	error = EIO;
	for (i = 0; i <= bus->prop.err_threshold; i++) {
		error = sdw_response_errno(bus->ops->xfer_msg(bus, msg));
		if (error == 0 || error == SDW_ENOACK)
			break;
	}
	bus->cnt_xfer++;
	if (error != 0 && error != SDW_ENOACK) {
		bus->cnt_xfer_err++;
		device_printf(bus->dev, "%s of device %u addr 0x%04x len %u "
		    "failed: %d\n", msg->flags == SDW_MSG_FLAG_WRITE ? "write" :
		    "read", msg->dev_num, msg->addr, msg->len, error);
	}
	return (error);
}

/* A transfer by a caller that holds msg_lock (the bank switch). */
int
sdw_transfer_raw(struct sdw_bus *bus, struct sdw_msg *msg)
{
	return (sdw_transfer_locked(bus, msg));
}

int
sdw_transfer(struct sdw_bus *bus, struct sdw_msg *msg)
{
	int error;

	sx_xlock(&bus->msg_lock);
	error = sdw_transfer_locked(bus, msg);
	sx_xunlock(&bus->msg_lock);
	return (error);
}

/* n registers, split at page (32 KB window) boundaries. */
static int
sdw_ntransfer(struct sdw_slave *s, uint32_t addr, uint8_t flags,
    size_t count, uint8_t *val)
{
	struct sdw_msg msg;
	size_t size;
	int error;

	while (count > 0) {
		size = MIN(count, (SDW_REGADDR + 1) - (addr & SDW_REGADDR));
		error = sdw_fill_msg(&msg, s, addr, size, s->dev_num, flags,
		    val);
		if (error != 0)
			return (error);
		error = sdw_transfer(s->bus, &msg);
		if (error != 0)
			return (error);
		addr += size;
		val += size;
		count -= size;
	}
	return (0);
}

int
sdw_nread(struct sdw_slave *s, uint32_t addr, size_t count, uint8_t *val)
{
	return (sdw_ntransfer(s, addr, SDW_MSG_FLAG_READ, count, val));
}

int
sdw_nwrite(struct sdw_slave *s, uint32_t addr, size_t count,
    const uint8_t *val)
{
	return (sdw_ntransfer(s, addr, SDW_MSG_FLAG_WRITE, count,
	    __DECONST(uint8_t *, val)));
}

int
sdw_read(struct sdw_slave *s, uint32_t addr, uint8_t *val)
{
	return (sdw_nread(s, addr, 1, val));
}

int
sdw_write(struct sdw_slave *s, uint32_t addr, uint8_t val)
{
	return (sdw_nwrite(s, addr, 1, &val));
}

int
sdw_update(struct sdw_slave *s, uint32_t addr, uint8_t mask, uint8_t val)
{
	uint8_t v;
	int error;

	error = sdw_read(s, addr, &v);
	if (error != 0)
		return (error);
	return (sdw_write(s, addr, (v & ~mask) | (val & mask)));
}

/*
 * sdw_get_device_num() and sdw_assign_device_num(): the first free number
 * (Intel keeps 6..11 for wake-capable peripherals, which these are not),
 * written to SCP_DevNumber through device 0. A peripheral keeps its number
 * across re-enumeration.
 */
static int
sdw_assign_device_num(struct sdw_slave *s)
{
	struct sdw_bus *bus = s->bus;
	struct sdw_msg msg;
	uint8_t num;
	int error, i;

	if (s->dev_num_sticky == 0) {
		sx_xlock(&bus->bus_lock);
		for (i = 1; i < 6; i++)
			if ((bus->assigned & (1u << i)) == 0)
				break;
		if (i == 6) {
			sx_xunlock(&bus->bus_lock);
			return (ENOSPC);
		}
		bus->assigned |= 1u << i;
		sx_xunlock(&bus->bus_lock);
		s->dev_num_sticky = (uint8_t)i;
	}
	num = s->dev_num_sticky;
	error = sdw_fill_msg(&msg, NULL, SDW_SCP_DEVNUMBER, 1,
	    SDW_ENUM_DEV_NUM, SDW_MSG_FLAG_WRITE, &num);
	if (error == 0)
		error = sdw_transfer(bus, &msg);
	if (error != 0) {
		device_printf(bus->dev, "programming device number %u "
		    "failed: %d\n", num, error);
		return (error);
	}
	s->dev_num = num;
	return (0);
}

/*
 * sdw_program_device_num(): read SCP_DevId_0..5 of whatever answers as
 * device 0, match it to a described peripheral and give it a number.
 * Repeats until nobody answers (SDW_ENOACK). Only one device can be numbered
 * per pass; the next one shows as ATTACHED on device 0 again.
 */
static int
sdw_program_device_num(struct sdw_bus *bus, bool *programmed)
{
	uint8_t buf[SDW_NUM_DEV_ID_REGISTERS];
	struct sdw_slave_id id;
	struct sdw_slave *s;
	struct sdw_msg msg;
	uint64_t addr;
	int count, error, i;
	bool found;

	*programmed = false;
	for (count = 0; count < SDW_MAX_DEVICES * 2; count++) {
		memset(buf, 0, sizeof(buf));
		error = sdw_fill_msg(&msg, NULL, SDW_SCP_DEVID_0,
		    SDW_NUM_DEV_ID_REGISTERS, SDW_ENUM_DEV_NUM,
		    SDW_MSG_FLAG_READ, buf);
		if (error == 0)
			error = sdw_transfer(bus, &msg);
		if (error == SDW_ENOACK)
			return (0);	/* no more devices on #0 */
		if (error != 0) {
			device_printf(bus->dev, "DevId read failed: %d\n",
			    error);
			return (error);
		}
		addr = (uint64_t)buf[5] | (uint64_t)buf[4] << 8 |
		    (uint64_t)buf[3] << 16 | (uint64_t)buf[2] << 24 |
		    (uint64_t)buf[1] << 32 | (uint64_t)buf[0] << 40;
		id.sdw_version = SDW_VERSION(addr);
		id.unique_id = SDW_UNIQUE_ID(addr);
		id.mfg_id = SDW_MFG_ID(addr);
		id.part_id = SDW_PART_ID(addr);
		id.class_id = SDW_CLASS_ID(addr);
		if (bus->debug > 0)
			device_printf(bus->dev, "device 0: DevId %02x %02x %02x "
			    "%02x %02x %02x\n", buf[0], buf[1], buf[2], buf[3],
			    buf[4], buf[5]);

		found = false;
		for (i = 0; i < bus->nslaves; i++) {
			s = &bus->slaves[i];
			if (!sdw_compare_devid(bus, s, &id))
				continue;
			found = true;
			/* Not before it has been seen UNATTACHED. */
			if (s->status != SDW_SLAVE_UNATTACHED)
				return (0);
			s->id = id;	/* what the device says, version too */
			error = sdw_assign_device_num(s);
			if (error != 0)
				return (error);
			device_printf(bus->dev, "%04x:%04x class %02x unique %u "
			    "version %u (%s) is device %u\n", id.mfg_id,
			    id.part_id, id.class_id, id.unique_id,
			    id.sdw_version, s->described ? s->acpi_name :
			    "not in ACPI", s->dev_num);
			*programmed = true;
			break;
		}
		if (!found) {
			/* Keep it visible even without a description. */
			s = sdw_bus_add_slave(bus, addr, NULL);
			device_printf(bus->dev, "%04x:%04x class %02x unique %u "
			    "is not described by ACPI\n", id.mfg_id, id.part_id,
			    id.class_id, id.unique_id);
			if (s == NULL)
				return (ENOSPC);
			s->id = id;
			error = sdw_assign_device_num(s);
			if (error != 0)
				return (error);
			*programmed = true;
		}
		if (*programmed)
			break;
	}
	return (0);
}

/*
 * sdw_slave_set_frequency(): SDCA (and some 1.2) peripherals need the bus
 * clock as a base (table 89) and a power-of-two scale (table 90).
 */
static int
sdw_slave_set_frequency(struct sdw_slave *s)
{
	struct sdw_bus *bus = s->bus;
	uint32_t mclk, curr, scale;
	uint8_t base, idx;
	int error;

	if (s->id.class_id == 0)
		return (0);
	mclk = bus->prop.mclk_freq;
	curr = bus->curr_dr_freq >> 1;
	if (mclk == 0 || curr == 0)
		return (EINVAL);
	if (19200000 % mclk == 0) {
		mclk = 19200000;
		base = SDW_SCP_BASE_CLOCK_19200000_HZ;
	} else if (22579200 % mclk == 0) {
		mclk = 22579200;
		base = SDW_SCP_BASE_CLOCK_22579200_HZ;
	} else if (24576000 % mclk == 0) {
		mclk = 24576000;
		base = SDW_SCP_BASE_CLOCK_24576000_HZ;
	} else if (32000000 % mclk == 0) {
		mclk = 32000000;
		base = SDW_SCP_BASE_CLOCK_32000000_HZ;
	} else if (96000000 % mclk == 0) {
		mclk = 24000000;
		base = SDW_SCP_BASE_CLOCK_24000000_HZ;
	} else
		return (EINVAL);
	if (mclk % curr != 0)
		return (EINVAL);
	scale = mclk / curr;
	idx = (uint8_t)(fls(scale) - 1);
	if ((1u << idx) != scale || idx > 6)
		return (EINVAL);
	idx++;
	error = sdw_write(s, SDW_SCP_BUS_CLOCK_BASE, base);
	if (error == 0)
		error = sdw_write(s, SDW_SCP_BUSCLOCK_SCALE_B0, idx);
	if (error == 0)
		error = sdw_write(s, SDW_SCP_BUSCLOCK_SCALE_B1, idx);
	if (error == 0 && bus->debug > 0)
		device_printf(bus->dev, "device %u: bus clock base %u, scale "
		    "%u (mclk %u, bus %u)\n", s->dev_num, base, idx, mclk,
		    curr);
	return (error);
}

/*
 * sdw_initialize_slave(): clock base and scale; clear a bus clash or
 * parity error latched before the interrupt masks are set (the Intel
 * master asks for both). Interrupt masks are left to the codec drivers.
 */
static int
sdw_initialize_slave(struct sdw_slave *s)
{
	uint8_t v;
	int error;

	error = sdw_slave_set_frequency(s);
	if (error != 0)
		return (error);
	error = sdw_read(s, SDW_SCP_INT1, &v);
	if (error != 0)
		return (error);
	if (v & (SDW_SCP_INT1_BUS_CLASH | SDW_SCP_INT1_PARITY)) {
		if (s->bus->debug > 0)
			device_printf(s->bus->dev, "device %u: clearing "
			    "initial SCP_INT1 0x%02x\n", s->dev_num, v);
		error = sdw_write(s, SDW_SCP_INT1, v &
		    (SDW_SCP_INT1_BUS_CLASH | SDW_SCP_INT1_PARITY));
	}
	return (error);
}

static void
sdw_set_status(struct sdw_slave *s, enum sdw_slave_status st)
{
	if (s->status == st)
		return;
	if (st == SDW_SLAVE_ATTACHED && s->status == SDW_SLAVE_UNATTACHED)
		s->attach_count++;
	if (st == SDW_SLAVE_UNATTACHED) {
		s->unattach_count++;
		s->initialized = false;
	}
	if (s->bus->debug > 0 || st != SDW_SLAVE_ALERT)
		device_printf(s->bus->dev, "device %u (%04x:%04x): %s -> %s\n",
		    s->dev_num, s->id.mfg_id, s->id.part_id,
		    sdw_status_name(s->status), sdw_status_name(st));
	s->status = st;
}

/*
 * sdw_handle_slave_status(): first note who fell off the bus, then number
 * a device 0 if one is there (and stop: the numbered device will report
 * ATTACHED in a later status change), then bring newly ATTACHED devices
 * up. Called from the master's status task.
 */
int
sdw_handle_slave_status(struct sdw_bus *bus,
    enum sdw_slave_status status[SDW_MAX_DEVICES + 1])
{
	struct sdw_slave *s;
	enum sdw_slave_status prev;
	bool programmed;
	int error, i;

	bus->cnt_status++;
	for (i = 1; i <= SDW_MAX_DEVICES; i++) {
		if ((bus->assigned & (1u << i)) == 0)
			continue;
		s = sdw_get_slave(bus, i);
		if (s != NULL && status[i] == SDW_SLAVE_UNATTACHED &&
		    s->status != SDW_SLAVE_UNATTACHED)
			sdw_set_status(s, SDW_SLAVE_UNATTACHED);
	}

	if (status[0] == SDW_SLAVE_ATTACHED) {
		(void)sdw_program_device_num(bus, &programmed);
		if (programmed)
			return (0);
	}

	error = 0;
	for (i = 1; i <= SDW_MAX_DEVICES; i++) {
		if ((bus->assigned & (1u << i)) == 0)
			continue;
		s = sdw_get_slave(bus, i);
		if (s == NULL)
			continue;
		switch (status[i]) {
		case SDW_SLAVE_UNATTACHED:
			if (s->status != SDW_SLAVE_UNATTACHED)
				sdw_set_status(s, SDW_SLAVE_UNATTACHED);
			break;
		case SDW_SLAVE_ALERT:
			/* Alerts belong to the codec drivers (T11, T12). */
			sdw_set_status(s, SDW_SLAVE_ALERT);
			break;
		case SDW_SLAVE_ATTACHED:
			if (s->status == SDW_SLAVE_ATTACHED)
				break;
			prev = s->status;
			sdw_set_status(s, SDW_SLAVE_ATTACHED);
			if (prev == SDW_SLAVE_ALERT)
				break;
			error = sdw_initialize_slave(s);
			if (error != 0) {
				s->init_errors++;
				device_printf(bus->dev, "device %u: "
				    "initialisation failed: %d\n", i, error);
			} else
				s->initialized = true;
			break;
		default:
			break;
		}
	}
	return (error);
}

/*
 * The bus's sysctls, under the master's node: the peripherals in a table
 * and the transfer counters.
 */
static int
sdw_sysctl_slaves(SYSCTL_HANDLER_ARGS)
{
	struct sdw_bus *bus = arg1;
	struct sdw_slave *s;
	const char *part;
	struct sbuf sb;
	int error, i;

	sbuf_new_for_sysctl(&sb, NULL, 512, req);
	sx_slock(&bus->bus_lock);
	for (i = 0; i < bus->nslaves; i++) {
		s = &bus->slaves[i];
		part = sdw_part_name(s->id.mfg_id, s->id.part_id);
		sbuf_printf(&sb, "\n%-4s %04x:%04x %-6s class %02x unique %u "
		    "v%u device %u %-10s attached %u times%s%s",
		    s->described ? s->acpi_name : "-", s->id.mfg_id,
		    s->id.part_id, part != NULL ? part : "?", s->id.class_id,
		    s->id.unique_id, s->id.sdw_version, s->dev_num,
		    sdw_status_name(s->status), s->attach_count,
		    s->initialized ? "" : ", not initialised",
		    s->prop.paging_support ? ", paging" : "");
	}
	sx_sunlock(&bus->bus_lock);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

void
sdw_bus_sysctl(struct sdw_bus *bus, struct sysctl_ctx_list *ctx,
    struct sysctl_oid_list *kids)
{
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "peripherals",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, bus, 0,
	    sdw_sysctl_slaves, "A", "Peripherals on this link");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "xfers", CTLFLAG_RD,
	    &bus->cnt_xfer, 0, "Command transfers");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "xfer_errors", CTLFLAG_RD,
	    &bus->cnt_xfer_err, 0, "Failed command transfers");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "status_changes", CTLFLAG_RD,
	    &bus->cnt_status, 0, "Peripheral status updates handled");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "debug", CTLFLAG_RW,
	    &bus->debug, 0, "Debug logging");
}
