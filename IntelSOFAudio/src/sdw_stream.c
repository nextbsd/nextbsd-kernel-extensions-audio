/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2015-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: SoundWire streams (E39 T8), from Linux
 * drivers/soundwire/stream.c and generic_bandwidth_allocation.c (dual
 * GPL-2.0 OR BSD-3-Clause / GPL-2.0-only OR BSD-3-Clause, used here under
 * BSD-3-Clause): the stream state machine (prepare, enable, disable,
 * deprepare), port programming in the alternate register bank, the
 * multi-link bank switch, and the generic frame and bandwidth allocation.
 * Cut down to one port per master and per peripheral, one stream per
 * link, and one bus clock (the DisCo default), which is what the XPS 13
 * 9320's speaker and microphone streams need.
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
#include <sys/sx.h>

#include "sdw.h"

#define	SDW_FRAME_CTRL_BITS	48	/* control word bits per frame */

void
sdw_stream_init(struct sdw_stream *st, const char *name, int dir,
    uint32_t rate, uint32_t bps, uint32_t ch)
{
	memset(st, 0, sizeof(*st));
	st->name = name;
	st->direction = dir;
	st->rate = rate;
	st->bps = bps;
	st->ch = ch;
	st->state = SDW_STREAM_ALLOCATED;
}

/* sdw_stream_add_master(): one master port per link. */
int
sdw_stream_add_master(struct sdw_stream *st, struct sdw_bus *bus, int port,
    uint32_t ch_mask)
{
	struct sdw_master_runtime *m;

	if (st->nm >= SDW_STREAM_MAX_MASTERS)
		return (ENOSPC);
	m = &st->m_rt[st->nm++];
	memset(m, 0, sizeof(*m));
	m->bus = bus;
	m->ch_count = __builtin_popcount(ch_mask);
	m->port.num = port;
	m->port.ch_mask = ch_mask;
	st->state = SDW_STREAM_CONFIGURED;
	return (0);
}

/* sdw_stream_add_slave(): a peripheral port on a master already added. */
int
sdw_stream_add_slave(struct sdw_stream *st, struct sdw_bus *bus,
    struct sdw_slave *s, int port, uint32_t ch_mask)
{
	struct sdw_master_runtime *m;
	struct sdw_dpn_prop *dp;
	int i;

	for (i = 0; i < st->nm; i++)
		if (st->m_rt[i].bus == bus)
			break;
	if (i == st->nm)
		return (ENOENT);
	m = &st->m_rt[i];
	if (m->ns >= SDW_STREAM_MAX_SLAVES || port < 1 ||
	    port >= SDW_MAX_PORTS)
		return (EINVAL);
	/* sdw_slave_port_is_valid_range() and the DisCo port list. */
	if (((st->direction == SDW_DATA_DIR_TX ? s->prop.sink_ports :
	    s->prop.source_ports) & (1u << port)) == 0) {
		device_printf(bus->dev, "device %u has no %s port %d\n",
		    s->dev_num, st->direction == SDW_DATA_DIR_TX ? "sink" :
		    "source", port);
		return (EINVAL);
	}
	dp = &s->prop.dpn[port];
	if (dp->present && dp->max_ch != 0 &&
	    (__builtin_popcount(ch_mask) < dp->min_ch ||
	    __builtin_popcount(ch_mask) > dp->max_ch))
		return (EINVAL);
	m->s_rt[m->ns].slave = s;
	m->s_rt[m->ns].port.num = port;
	m->s_rt[m->ns].port.ch_mask = ch_mask;
	m->ns++;
	return (0);
}

static void
sdw_fill_params(struct sdw_port_runtime *p, uint16_t si, uint16_t off,
    uint8_t hstart, uint8_t hstop, uint32_t bps)
{
	memset(&p->tp, 0, sizeof(p->tp));
	p->tp.blk_grp_ctrl_valid = false;
	p->tp.sample_interval = si;
	p->tp.offset1 = off & 0xff;
	p->tp.offset2 = off >> 8;
	p->tp.hstart = hstart;
	p->tp.hstop = hstop;
	p->tp.blk_pkg_mode = 0;		/* SDW_BLK_PKG_PER_PORT */
	p->pp.bps = bps;
	p->pp.flow_mode = 0;		/* isochronous */
	p->pp.data_mode = 0;		/* normal */
}

/*
 * sdw_compute_params(): the bus clock is the DisCo default and must carry
 * the payload with the control word (sdw_select_row_col()); the stream's
 * group of columns ends at the last column (hstop = col - 1) and is as
 * wide as its payload needs (sdw_compute_group_params()); the master
 * port's block starts at bit 1 and each peripheral port follows the
 * channels before it, or starts there again when every peripheral takes
 * all channels ("mirror mode", sdw_compute_slave_ports()).
 */
int
sdw_compute_params(struct sdw_bus *bus, struct sdw_stream *st)
{
	struct sdw_bus_params *bp = &bus->params;
	struct sdw_master_runtime *m;
	uint32_t frame_bits, full_bw, payload, hwidth, sample_int, slave_ch;
	int hstart, hstop, port_bo, i, j;

	for (i = 0; i < st->nm; i++)
		if (st->m_rt[i].bus == bus)
			break;
	if (i == st->nm)
		return (ENOENT);
	m = &st->m_rt[i];

	bp->curr_dr_freq = bus->prop.max_clk_freq * SDW_DOUBLE_RATE_FACTOR;
	bp->row = bus->prop.default_row;
	bp->col = bus->prop.default_col;
	frame_bits = bp->row * bp->col;
	if (frame_bits == 0 || bp->curr_dr_freq % st->rate != 0)
		return (EINVAL);	/* no asynchronous mode */
	if (bp->curr_dr_freq - (bp->curr_dr_freq / frame_bits) *
	    SDW_FRAME_CTRL_BITS < bp->bandwidth)
		return (ENOSPC);

	sample_int = bp->curr_dr_freq / st->rate;
	full_bw = bp->curr_dr_freq / st->rate;
	payload = st->bps * m->ch_count;
	hwidth = (bp->col * payload + full_bw - 1) / full_bw;
	if (hwidth > bp->col - 1)
		return (ENOSPC);
	hstop = bp->col - 1;
	hstart = hstop - hwidth + 1;
	port_bo = 1;

	sdw_fill_params(&m->port, sample_int, port_bo, hstart, hstop,
	    st->bps);
	slave_ch = 0;
	for (j = 0; j < m->ns; j++) {
		sdw_fill_params(&m->s_rt[j].port, sample_int, port_bo, hstart,
		    hstop, st->bps);
		port_bo += st->bps * __builtin_popcount(m->s_rt[j].port.ch_mask);
		slave_ch += __builtin_popcount(m->s_rt[j].port.ch_mask);
		if (st->direction == SDW_DATA_DIR_TX &&
		    m->ch_count == slave_ch) {
			port_bo = 1;
			slave_ch = 0;
		}
	}
	if (bus->debug > 0)
		device_printf(bus->dev, "stream %s: frame %ux%u at %u Hz, "
		    "sample interval %u, columns %d-%d, %u bits per sample, "
		    "%u channels\n", st->name, bp->row, bp->col,
		    bp->curr_dr_freq, sample_int, hstart, hstop, st->bps,
		    m->ch_count);
	return (0);
}

/* sdw_program_slave_port_params(), into the next bank. */
static int
sdw_program_slave_port(struct sdw_bus *bus, struct sdw_slave_runtime *sr)
{
	struct sdw_port_runtime *p = &sr->port;
	struct sdw_slave *s = sr->slave;
	struct sdw_dpn_prop *dp = &s->prop.dpn[p->num];
	int b = bus->params.next_bank, n = p->num, error;
	uint8_t type = dp->present ? dp->type : SDW_DPN_FULL;

	error = sdw_update(s, SDW_DPN_PORTCTRL(n), 0xf,
	    p->pp.data_mode << SDW_DPN_PORTCTRL_DATAMODE_SHIFT |
	    p->pp.flow_mode);
	if (error == 0 && !dp->read_only_wordlength)
		error = sdw_write(s, SDW_DPN_BLOCKCTRL1(n), p->pp.bps - 1);
	if (error == 0)
		error = sdw_write(s, SDW_DPN_SAMPLECTRL1(n, b),
		    (p->tp.sample_interval - 1) & 0xff);
	if (error == 0)
		error = sdw_write(s, SDW_DPN_OFFSETCTRL1(n, b), p->tp.offset1);
	if (error == 0 && p->tp.blk_grp_ctrl_valid)
		error = sdw_write(s, SDW_DPN_BLOCKCTRL2(n, b),
		    p->tp.blk_grp_ctrl);
	if (error != 0 || type == SDW_DPN_SIMPLE)
		return (error);
	/* REDUCED and FULL ports */
	error = sdw_write(s, SDW_DPN_OFFSETCTRL2(n, b), p->tp.offset2);
	if (error == 0)
		error = sdw_write(s, SDW_DPN_BLOCKCTRL3(n, b),
		    p->tp.blk_pkg_mode);
	if (error != 0 || type != SDW_DPN_FULL)
		return (error);
	error = sdw_write(s, SDW_DPN_SAMPLECTRL2(n, b),
	    ((p->tp.sample_interval - 1) >> 8) & 0xff);
	if (error == 0)
		error = sdw_write(s, SDW_DPN_HCTRL(n, b),
		    p->tp.hstart << SDW_DPN_HCTRL_HSTART_SHIFT | p->tp.hstop);
	if (error != 0)
		device_printf(bus->dev, "device %u port %d: transport "
		    "parameters not written: %d\n", s->dev_num, n, error);
	return (error);
}

/* sdw_program_port_params() and sdw_notify_config(). */
static int
sdw_program_params(struct sdw_master_runtime *m)
{
	struct sdw_bus *bus = m->bus;
	int error, i, b = bus->params.next_bank;

	for (i = 0; i < m->ns; i++) {
		error = sdw_program_slave_port(bus, &m->s_rt[i]);
		if (error != 0)
			return (error);
	}
	error = bus->ops->dpn_set_transport_params(bus, m->port.num,
	    &m->port.tp, b);
	if (error == 0)
		error = bus->ops->dpn_set_port_params(bus, m->port.num,
		    &m->port.pp, b);
	if (error == 0 && bus->ops->set_bus_conf != NULL)
		error = bus->ops->set_bus_conf(bus, &bus->params);
	return (error);
}

/* sdw_enable_disable_ports(), in the next bank. */
static int
sdw_enable_disable_ports(struct sdw_master_runtime *m, bool en)
{
	struct sdw_bus *bus = m->bus;
	int error, i, b = bus->params.next_bank;

	for (i = 0; i < m->ns; i++) {
		error = sdw_write(m->s_rt[i].slave,
		    SDW_DPN_CHANNELEN(m->s_rt[i].port.num, b),
		    en ? m->s_rt[i].port.ch_mask : 0);
		if (error != 0)
			return (error);
	}
	return (bus->ops->dpn_port_enable_ch(bus, m->port.num,
	    en ? m->port.ch_mask : 0, b));
}

/*
 * sdw_prep_deprep_slave_ports(): peripherals with the full channel
 * prepare state machine get DPn_PrepareCtrl and must clear
 * DPn_PrepareStatus within their timeout; the simplified state machine
 * needs nothing.
 */
static int
sdw_prep_deprep_ports(struct sdw_master_runtime *m, bool prep)
{
	struct sdw_slave_runtime *sr;
	struct sdw_dpn_prop *dp;
	sbintime_t end;
	uint8_t v;
	int error, i;

	for (i = 0; i < m->ns; i++) {
		sr = &m->s_rt[i];
		dp = &sr->slave->prop.dpn[sr->port.num];
		if (!dp->present || dp->simple_ch_prep_sm)
			continue;
		error = sdw_write(sr->slave, SDW_DPN_PREPARECTRL(sr->port.num),
		    prep ? sr->port.ch_mask : 0);
		if (error != 0)
			return (error);
		end = sbinuptime() + MAX(dp->ch_prep_timeout, 10) * SBT_1MS;
		for (;;) {
			error = sdw_read(sr->slave,
			    SDW_DPN_PREPARESTATUS(sr->port.num), &v);
			if (error != 0)
				return (error);
			if ((v & sr->port.ch_mask) == 0 || !prep)
				break;
			if (sbinuptime() > end) {
				device_printf(m->bus->dev, "device %u port %d: "
				    "channel prepare timed out (0x%02x)\n",
				    sr->slave->dev_num, sr->port.num, v);
				return (ETIMEDOUT);
			}
			pause_sbt("sdwprep", SBT_1MS, 0, 0);
		}
	}
	return (0);
}

/*
 * sdw_bank_switch() and do_bank_switch(): write SCP_FrameCtrl of the next
 * bank to every peripheral (broadcast) with the SSP tag. With multi-link
 * sync the masters queue the write (pre_bank_switch arms CMDSYNC), the
 * first post_bank_switch sets SYNCGO for all of them together, and each
 * master then collects its response.
 */
static int
sdw_do_bank_switch(struct sdw_stream *st)
{
	struct sdw_msg msg[SDW_STREAM_MAX_MASTERS];
	uint8_t buf[SDW_STREAM_MAX_MASTERS];
	enum sdw_command_response r;
	struct sdw_bus *bus;
	int error, i, ret;

	error = 0;
	for (i = 0; i < st->nm; i++) {
		bus = st->m_rt[i].bus;
		sx_xlock(&bus->msg_lock);
		buf[i] = (uint8_t)(sdw_find_col_index(bus->params.col) |
		    sdw_find_row_index(bus->params.row) << 3);
		memset(&msg[i], 0, sizeof(msg[i]));
		msg[i].addr = bus->params.next_bank ? SDW_SCP_FRAMECTRL_B1 :
		    SDW_SCP_FRAMECTRL_B0;
		msg[i].len = 1;
		msg[i].dev_num = SDW_BROADCAST_DEV_NUM;
		msg[i].flags = SDW_MSG_FLAG_WRITE;
		msg[i].buf = &buf[i];
		msg[i].ssp_sync = true;
		if (bus->multi_link) {
			ret = bus->ops->pre_bank_switch(bus);
			if (ret == 0)
				ret = bus->ops->xfer_msg_defer(bus, &msg[i]);
		} else
			ret = sdw_transfer_raw(bus, &msg[i]);
		if (ret != 0 && error == 0)
			error = ret;
	}
	for (i = 0; i < st->nm; i++) {
		bus = st->m_rt[i].bus;
		if (bus->multi_link && error == 0) {
			ret = bus->ops->post_bank_switch(bus);
			if (ret == 0) {
				r = bus->ops->xfer_defer_wait(bus, &msg[i]);
				ret = r == SDW_CMD_OK || r == SDW_CMD_IGNORED ?
				    0 : (r == SDW_CMD_TIMEOUT ? ETIMEDOUT : EIO);
			}
			if (ret != 0 && error == 0) {
				device_printf(bus->dev, "bank switch to bank "
				    "%d failed: %d\n", bus->params.next_bank,
				    ret);
				error = ret;
			}
		}
		if (error == 0) {
			bus->params.curr_bank = !bus->params.curr_bank;
			bus->params.next_bank = !bus->params.next_bank;
		}
		sx_xunlock(&bus->msg_lock);
	}
	return (error);
}

/* _sdw_prepare_stream() */
int
sdw_prepare_stream(struct sdw_stream *st)
{
	struct sdw_master_runtime *m;
	int error, i;

	if (st->state != SDW_STREAM_CONFIGURED &&
	    st->state != SDW_STREAM_DEPREPARED)
		return (EINVAL);
	for (i = 0; i < st->nm; i++) {
		m = &st->m_rt[i];
		if (m->bus->prop.max_clk_freq % st->rate != 0)
			return (EINVAL);
		m->bus->params.bandwidth += st->rate * m->ch_count * st->bps;
		error = sdw_compute_params(m->bus, st);
		if (error == 0)
			error = sdw_program_params(m);
		if (error != 0) {
			m->bus->params.bandwidth -= st->rate * m->ch_count *
			    st->bps;
			device_printf(m->bus->dev, "stream %s: parameters "
			    "failed: %d\n", st->name, error);
			return (error);
		}
		m->bus->nstreams++;
	}
	error = sdw_do_bank_switch(st);
	if (error != 0)
		return (error);
	for (i = 0; i < st->nm; i++) {
		error = sdw_prep_deprep_ports(&st->m_rt[i], true);
		if (error != 0)
			return (error);
	}
	st->state = SDW_STREAM_PREPARED;
	return (0);
}

/*
 * _sdw_enable_stream(): the parameters again into the next bank (it is
 * the bank used before the last switch), the channels on, switch.
 */
int
sdw_enable_stream(struct sdw_stream *st)
{
	int error, i;

	if (st->state != SDW_STREAM_PREPARED &&
	    st->state != SDW_STREAM_DISABLED)
		return (EINVAL);
	for (i = 0; i < st->nm; i++) {
		error = sdw_program_params(&st->m_rt[i]);
		if (error == 0)
			error = sdw_enable_disable_ports(&st->m_rt[i], true);
		if (error != 0)
			return (error);
	}
	error = sdw_do_bank_switch(st);
	if (error == 0)
		st->state = SDW_STREAM_ENABLED;
	return (error);
}

/*
 * _sdw_disable_stream(): channels off in the next bank, switch, then off
 * in the bank that was current too.
 */
int
sdw_disable_stream(struct sdw_stream *st)
{
	int error, i;

	if (st->state != SDW_STREAM_ENABLED)
		return (EINVAL);
	for (i = 0; i < st->nm; i++) {
		error = sdw_enable_disable_ports(&st->m_rt[i], false);
		if (error != 0)
			return (error);
	}
	st->state = SDW_STREAM_DISABLED;
	for (i = 0; i < st->nm; i++) {
		error = sdw_program_params(&st->m_rt[i]);
		if (error != 0)
			return (error);
	}
	error = sdw_do_bank_switch(st);
	if (error != 0)
		return (error);
	for (i = 0; i < st->nm; i++) {
		error = sdw_enable_disable_ports(&st->m_rt[i], false);
		if (error != 0)
			return (error);
	}
	return (0);
}

/* _sdw_deprepare_stream() */
int
sdw_deprepare_stream(struct sdw_stream *st)
{
	struct sdw_master_runtime *m;
	int error, i;

	if (st->state != SDW_STREAM_PREPARED &&
	    st->state != SDW_STREAM_DISABLED)
		return (EINVAL);
	for (i = 0; i < st->nm; i++) {
		m = &st->m_rt[i];
		error = sdw_prep_deprep_ports(m, false);
		if (error != 0)
			return (error);
		m->bus->params.bandwidth -= st->rate * m->ch_count * st->bps;
		m->bus->nstreams--;
		error = sdw_program_params(m);
		if (error != 0)
			return (error);
	}
	st->state = SDW_STREAM_DEPREPARED;
	return (sdw_do_bank_switch(st));
}
