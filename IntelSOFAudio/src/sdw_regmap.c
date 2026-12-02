/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Joseph Maloney
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * A minimal regmap for SoundWire peripherals (E39 T10), written from the
 * MIPI SoundWire 1.2 and SDCA 1.0 specifications. Linux's regmap-sdw and
 * regmap-sdw-mbq are GPL-only and were not used.
 *
 * - Registers are 8 bits wide with 32-bit addresses. Addresses at or
 *   above 0x8000 are reached through SCP_AddrPage1/2, which sdw_bus.c
 *   programs for every paged transfer.
 * - SDCA control addresses (function, entity, control, channel) are built
 *   by common/sdw_sdca.h, which tests/sdca checks.
 * - A multi-byte quantity (MBQ) is written most significant byte first,
 *   each through the control's MBQ address, and committed by the write
 *   of the least significant byte to the control's own address. A read
 *   of the control's address returns the least significant byte and
 *   latches the rest, which the MBQ address then returns, next byte up.
 * - Writes are remembered in a small cache, so the codec drivers can put
 *   a peripheral back after it lost power (T16).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include "sdw.h"
#include "sdw_sdca.h"

MALLOC_DEFINE(M_SDWREG, "sdwregmap", "SoundWire register cache");

#define	SDW_REGCACHE_SIZE	64

struct sdw_regcache_ent {
	uint32_t	reg;
	uint8_t		val;
};

struct sdw_regcache {
	int			n;
	struct sdw_regcache_ent	ent[SDW_REGCACHE_SIZE];
};

static void
sdw_regcache_put(struct sdw_slave *s, uint32_t reg, uint8_t val)
{
	struct sdw_regcache *c;
	int i;

	if (s->cache == NULL) {
		s->cache = malloc(sizeof(*s->cache), M_SDWREG,
		    M_NOWAIT | M_ZERO);
		if (s->cache == NULL)
			return;
	}
	c = s->cache;
	for (i = 0; i < c->n; i++)
		if (c->ent[i].reg == reg) {
			c->ent[i].val = val;
			return;
		}
	if (c->n < SDW_REGCACHE_SIZE) {
		c->ent[c->n].reg = reg;
		c->ent[c->n].val = val;
		c->n++;
	}
}

int
sdw_regmap_read(struct sdw_slave *s, uint32_t reg, uint8_t *val)
{
	if (s->dev_num == 0 || s->status != SDW_SLAVE_ATTACHED)
		return (ENXIO);
	return (sdw_read(s, reg, val));
}

int
sdw_regmap_write(struct sdw_slave *s, uint32_t reg, uint8_t val)
{
	int error;

	if (s->dev_num == 0 || s->status != SDW_SLAVE_ATTACHED)
		return (ENXIO);
	error = sdw_write(s, reg, val);
	if (error == 0)
		sdw_regcache_put(s, reg, val);
	return (error);
}

/* An MBQ control of `size' bytes (1 to 4): low byte, then upwards. */
int
sdw_regmap_mbq_read(struct sdw_slave *s, uint32_t reg, int size,
    uint32_t *val)
{
	uint8_t b;
	int error, i;

	if (size < 1 || size > 4)
		return (EINVAL);
	error = sdw_regmap_read(s, reg, &b);
	if (error != 0)
		return (error);
	*val = b;
	for (i = 1; i < size; i++) {
		error = sdw_regmap_read(s, sdw_sdca_mbq(reg), &b);
		if (error != 0)
			return (error);
		*val |= (uint32_t)b << (8 * i);
	}
	return (0);
}

/* High bytes through the MBQ address first; the low byte commits. */
int
sdw_regmap_mbq_write(struct sdw_slave *s, uint32_t reg, int size,
    uint32_t val)
{
	int error, i;

	if (size < 1 || size > 4)
		return (EINVAL);
	for (i = size - 1; i > 0; i--) {
		error = sdw_regmap_write(s, sdw_sdca_mbq(reg),
		    (uint8_t)(val >> (8 * i)));
		if (error != 0)
			return (error);
	}
	return (sdw_regmap_write(s, reg, (uint8_t)val));
}

/* Write the cached registers back, in the order they were first set. */
int
sdw_regmap_sync(struct sdw_slave *s)
{
	struct sdw_regcache *c = s->cache;
	int error, i;

	if (c == NULL)
		return (0);
	for (i = 0; i < c->n; i++) {
		error = sdw_write(s, c->ent[i].reg, c->ent[i].val);
		if (error != 0)
			return (error);
	}
	return (0);
}

/*
 * dev.sdw.N.reg: write "<addr>" to read a register, "<addr> <value>" to
 * write it, "<addr> mbq <bytes> [<value>]" to read or write a multi-byte
 * control, or
 * "sdca <function> <entity> <control> <channel> [mbq <bytes>]" to read an
 * SDCA control by name. The result is in dev.sdw.N.reg_result.
 */
static int
sdw_regmap_sysctl_reg(SYSCTL_HANDLER_ARGS)
{
	struct sdw_slave *s = arg1;
	char buf[96], w[6][16];
	unsigned long a[6];
	uint32_t reg, v32;
	uint8_t v;
	int error, n, i, size;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	n = sscanf(buf, "%15s %15s %15s %15s %15s %15s", w[0], w[1], w[2],
	    w[3], w[4], w[5]);
	if (n < 1)
		return (EINVAL);
	for (i = 0; i < n; i++)
		a[i] = strtoul(w[i], NULL, 0);
	size = 0;
	if (strcmp(w[0], "sdca") == 0) {
		if (n != 5 && n != 7)
			return (EINVAL);
		reg = sdw_sdca_ctl(a[1], a[2], a[3], a[4]);
		if (n == 7) {
			if (strcmp(w[5], "mbq") != 0)
				return (EINVAL);
			size = (int)a[6];
		}
	} else {
		reg = (uint32_t)a[0];
		if (n == 4 && strcmp(w[1], "mbq") == 0) {
			size = (int)a[2];
			error = sdw_regmap_mbq_write(s, reg, size,
			    (uint32_t)a[3]);
			snprintf(s->reg_result, sizeof(s->reg_result),
			    "write 0x%08x (mbq %d) = 0x%0*lx: error %d", reg,
			    size, 2 * size, a[3], error);
			return (error);
		} else if (n == 3 && strcmp(w[1], "mbq") == 0)
			size = (int)a[2];
		else if (n == 2) {
			error = sdw_regmap_write(s, reg, (uint8_t)a[1]);
			snprintf(s->reg_result, sizeof(s->reg_result),
			    "write 0x%08x = 0x%02x: error %d", reg,
			    (unsigned)(uint8_t)a[1], error);
			return (error);
		} else if (n != 1)
			return (EINVAL);
	}
	if (size > 0) {
		error = sdw_regmap_mbq_read(s, reg, size, &v32);
		snprintf(s->reg_result, sizeof(s->reg_result),
		    "read 0x%08x (mbq %d) = 0x%0*x: error %d", reg, size,
		    2 * size, error == 0 ? v32 : 0, error);
	} else {
		error = sdw_regmap_read(s, reg, &v);
		snprintf(s->reg_result, sizeof(s->reg_result),
		    "read 0x%08x = 0x%02x: error %d", reg, error == 0 ? v : 0,
		    error);
	}
	return (error);
}

/* The six SCP_DevId registers, read from the device now. */
static int
sdw_regmap_sysctl_devid(SYSCTL_HANDLER_ARGS)
{
	struct sdw_slave *s = arg1;
	uint8_t id[SDW_NUM_DEV_ID_REGISTERS];
	char buf[96];
	int error;

	error = sdw_nread(s, SDW_SCP_DEVID_0, sizeof(id), id);
	if (error != 0 || s->dev_num == 0)
		snprintf(buf, sizeof(buf), "not readable (error %d)",
		    error != 0 ? error : ENXIO);
	else
		snprintf(buf, sizeof(buf), "%02x %02x %02x %02x %02x %02x: "
		    "version %u unique %u mfg %04x part %04x class %02x",
		    id[0], id[1], id[2], id[3], id[4], id[5], id[0] >> 4,
		    id[0] & 0xf, id[1] << 8 | id[2], id[3] << 8 | id[4], id[5]);
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static const char *
sdca_function_type_name(uint32_t t)
{
	switch (t) {
	case 0x01:	return ("SmartAmp");
	case 0x02:	return ("SimpleAmp");
	case 0x03:	return ("SmartMic");
	case 0x04:	return ("SimpleMic");
	case 0x05:	return ("SpeakerMic");
	case 0x06:	return ("UAJ");
	case 0x07:	return ("RJ");
	case 0x08:	return ("SimpleJack");
	case 0x0a:	return ("HID");
	default:	return ("vendor or reserved");
	}
}

/*
 * The SDCA functions the peripheral has. A function is there when one of
 * its entity 0 controls answers: Commit_Group_Mask (0x01) or the
 * function status (0x10); the parts on the XPS 13 9320 predate SDCA 1.0
 * and have no identification controls (0x04 to 0x08), which are read
 * when they answer.
 */
static int
sdw_regmap_sysctl_sdca(SYSCTL_HANDLER_ARGS)
{
	static const struct {
		uint8_t		 ctl;
		int		 size;
		const char	*name;
	} ent0[] = {
		{ 0x01, 1, "commit group mask" },
		{ 0x04, 1, "SDCA version" },
		{ 0x05, 1, "type" },
		{ 0x06, 2, "manufacturer" },
		{ 0x07, 2, "function id" },
		{ 0x08, 1, "version" },
		{ 0x10, 1, "status" },
	};
	struct sdw_slave *s = arg1;
	struct sbuf sb;
	unsigned int fn, i;
	uint32_t v;
	int error, found, present;

	sbuf_new_for_sysctl(&sb, NULL, 512, req);
	if (s->id.class_id == 0)
		sbuf_printf(&sb, "not an SDCA peripheral");
	else if (s->status != SDW_SLAVE_ATTACHED)
		sbuf_printf(&sb, "not attached");
	else {
		found = 0;
		for (fn = 0; fn < 8; fn++) {
			present = 0;
			for (i = 0; i < nitems(ent0); i++) {
				if (sdw_regmap_mbq_read(s, sdw_sdca_ctl(fn, 0,
				    ent0[i].ctl, 0), ent0[i].size, &v) != 0)
					continue;
				if (present++ == 0)
					sbuf_printf(&sb, "\nfunction %u:", fn);
				sbuf_printf(&sb, " %s 0x%0*x", ent0[i].name,
				    2 * ent0[i].size, v);
				if (ent0[i].ctl == 0x05)
					sbuf_printf(&sb, " (%s)",
					    sdca_function_type_name(v));
			}
			if (present)
				found++;
		}
		if (found == 0)
			sbuf_printf(&sb, "no SDCA function answered");
	}
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

void
sdw_regmap_sysctl(struct sdw_slave *s, struct sysctl_ctx_list *ctx,
    struct sysctl_oid_list *kids)
{
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "reg",
	    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, s, 0,
	    sdw_regmap_sysctl_reg, "A",
	    "Write \"<addr> [<value>|mbq <n> [<value>]]\" or \"sdca <fn> <entity> "
	    "<control> <channel> [mbq <n>]\"; see reg_result");
	SYSCTL_ADD_STRING(ctx, kids, OID_AUTO, "reg_result", CTLFLAG_RD,
	    s->reg_result, 0, "Result of the last reg access");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "devid",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, s, 0,
	    sdw_regmap_sysctl_devid, "A", "SCP_DevId_0..5, read live");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "sdca_functions",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, s, 0,
	    sdw_regmap_sysctl_sdca, "A", "SDCA functions, read live");
}

void
sdw_regmap_detach(struct sdw_slave *s)
{
	free(s->cache, M_SDWREG);
	s->cache = NULL;
}
