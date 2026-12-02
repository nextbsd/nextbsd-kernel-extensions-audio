/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2015-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the Cadence SoundWire master IP (E39 T9),
 * from Linux drivers/soundwire/cadence_master.c (dual GPL-2.0 OR
 * BSD-3-Clause, used here under BSD-3-Clause): initialisation, the
 * command FIFO, the interrupt and peripheral status handling. Completions
 * and work items are replaced by msleep(9) and taskqueue(9); a response
 * that arrives without an interrupt is found by polling the interrupt
 * status. Clock stop, PDIs and data ports are not ported yet.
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
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/taskqueue.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_var.h"
#include "sdw_intel.h"

#define	bus_to_cdns(b)	__containerof((b), struct intelsdw_softc, bus)

uint32_t
cdns_readl(struct intelsdw_softc *sc, bus_size_t off)
{
	return (bus_read_4(sc->sof->dsp_res, sc->regs + off));
}

void
cdns_writel(struct intelsdw_softc *sc, bus_size_t off, uint32_t v)
{
	bus_write_4(sc->sof->dsp_res, sc->regs + off, v);
}

void
cdns_updatel(struct intelsdw_softc *sc, bus_size_t off, uint32_t mask,
    uint32_t val)
{
	cdns_writel(sc, off, (cdns_readl(sc, off) & ~mask) | val);
}

/* cdns_set_wait(): 10 tries 50-100 us apart. */
static int
cdns_set_wait(struct intelsdw_softc *sc, bus_size_t off, uint32_t mask,
    uint32_t value)
{
	int i;

	for (i = 0; i < 10; i++) {
		if ((cdns_readl(sc, off) & mask) == value)
			return (0);
		DELAY(100);
	}
	return (ETIMEDOUT);
}

/*
 * Changes to MCP_CONFIG, MCP_CONTROL, MCP_CMDCTRL and MCP_PHYCTRL take
 * effect when MCP_CONFIG_UPDATE is written; the bit clears itself.
 */
static int
cdns_config_update(struct intelsdw_softc *sc)
{
	int error;

	if (cdns_readl(sc, CDNS_MCP_STAT) & CDNS_MCP_STAT_CLK_STOP) {
		device_printf(sc->dev, "cannot update the configuration in "
		    "clock stop\n");
		return (EINVAL);
	}
	cdns_writel(sc, CDNS_MCP_CONFIG_UPDATE, CDNS_MCP_CONFIG_UPDATE_BIT);
	error = cdns_set_wait(sc, CDNS_MCP_CONFIG_UPDATE,
	    CDNS_MCP_CONFIG_UPDATE_BIT, 0);
	if (error != 0)
		device_printf(sc->dev, "configuration update timed out\n");
	return (error);
}

void
sdw_cdns_config_update(struct intelsdw_softc *sc)
{
	cdns_writel(sc, CDNS_MCP_CONFIG_UPDATE, CDNS_MCP_CONFIG_UPDATE_BIT);
}

int
sdw_cdns_config_update_set_wait(struct intelsdw_softc *sc)
{
	/* The hardware wants at least 300 us. */
	return (cdns_set_wait(sc, CDNS_MCP_CONFIG_UPDATE,
	    CDNS_MCP_CONFIG_UPDATE_BIT, 0));
}

/* Bits that clear themselves; complain about any that did not. */
void
sdw_cdns_check_self_clearing_bits(struct intelsdw_softc *sc, const char *what,
    bool initial_delay, int reset_iterations)
{
	uint32_t ip_ctl, ctl;
	int i;

	if (initial_delay)
		pause_sbt("cdnsclr", 1500 * SBT_1US, 0, 0);
	ip_ctl = cdns_readl(sc, sc->ip_offset + CDNS_IP_MCP_CONTROL);
	if (ip_ctl & CDNS_IP_MCP_CONTROL_SW_RST)
		device_printf(sc->dev, "%s: IP_MCP_CONTROL_SW_RST not "
		    "cleared\n", what);
	ctl = cdns_readl(sc, CDNS_MCP_CONTROL);
	if (ctl & (CDNS_MCP_CONTROL_CMD_RST | CDNS_MCP_CONTROL_SOFT_RST |
	    CDNS_MCP_CONTROL_CLK_STOP_CLR))
		device_printf(sc->dev, "%s: MCP_CONTROL 0x%08x has "
		    "self-clearing bits set\n", what, ctl);
	if (cdns_readl(sc, CDNS_MCP_CONFIG_UPDATE) & CDNS_MCP_CONFIG_UPDATE_BIT)
		device_printf(sc->dev, "%s: MCP_CONFIG_UPDATE not cleared\n",
		    what);
	for (i = 0; ctl & CDNS_MCP_CONTROL_HW_RST; i++) {
		if (i == reset_iterations) {
			device_printf(sc->dev, "%s: MCP_CONTROL_HW_RST not "
			    "cleared\n", what);
			break;
		}
		pause_sbt("cdnsrst", 1500 * SBT_1US, 0, 0);
		ctl = cdns_readl(sc, CDNS_MCP_CONTROL);
	}
}

/*
 * cdns_init_clock_ctrl() and sdw_cdns_init(): bus clock divider, the
 * initial frame shape, the SSP interval, command FIFO flush, command
 * accept mode, normal operation and, with multi-link sync, multi-master
 * mode. The changes are committed later by the caller.
 */
int
sdw_cdns_init(struct intelsdw_softc *sc)
{
	struct sdw_master_prop *prop = &sc->bus.prop;
	uint32_t val, divider, ssp;

	if (prop->max_clk_freq == 0 || prop->mclk_freq < prop->max_clk_freq)
		return (EINVAL);
	divider = prop->mclk_freq / prop->max_clk_freq - 1;
	cdns_updatel(sc, CDNS_MCP_CLK_CTRL0, CDNS_MCP_CLK_MCLKD_MASK, divider);
	cdns_updatel(sc, CDNS_MCP_CLK_CTRL1, CDNS_MCP_CLK_MCLKD_MASK, divider);
	/* Later frame shape changes go through a bank switch. */
	cdns_writel(sc, CDNS_MCP_FRAME_SHAPE_INIT,
	    (uint32_t)sdw_find_row_index(prop->default_row) <<
	    CDNS_MCP_FRAME_SHAPE_ROW_SHIFT |
	    (uint32_t)sdw_find_col_index(prop->default_col));
	ssp = prop->default_frame_rate / SDW_CADENCE_GSYNC_HZ;
	cdns_writel(sc, CDNS_MCP_SSP_CTRL0, ssp);
	cdns_writel(sc, CDNS_MCP_SSP_CTRL1, ssp);

	sdw_cdns_check_self_clearing_bits(sc, "cdns init", false, 0);

	sc->msg_count = cdns_readl(sc, CDNS_MCP_FIFOLEVEL);
	cdns_updatel(sc, CDNS_MCP_CONTROL, CDNS_MCP_CONTROL_CMD_RST,
	    CDNS_MCP_CONTROL_CMD_RST);
	cdns_updatel(sc, sc->ip_offset + CDNS_IP_MCP_CONTROL,
	    CDNS_IP_MCP_CONTROL_CMD_ACCEPT, CDNS_IP_MCP_CONTROL_CMD_ACCEPT);

	val = cdns_readl(sc, CDNS_MCP_CONFIG);
	val &= ~CDNS_MCP_CONFIG_BUS_REL;	/* no automatic bus release */
	cdns_writel(sc, CDNS_MCP_CONFIG, val);

	val = cdns_readl(sc, sc->ip_offset + CDNS_IP_MCP_CONFIG);
	val &= ~CDNS_IP_MCP_CONFIG_OP_MASK;
	val |= CDNS_IP_MCP_CONFIG_OP_NORMAL;
	val &= ~CDNS_IP_MCP_CONFIG_CMD;
	val &= ~CDNS_IP_MCP_CONFIG_SNIFFER;
	val |= CDNS_IP_MCP_CONFIG_MMASTER;	/* multi-link: gsync */
	cdns_writel(sc, sc->ip_offset + CDNS_IP_MCP_CONFIG, val);
	return (0);
}

/* Leave bus reset with a hardware-generated reset (4096 cycles). */
int
sdw_cdns_exit_reset(struct intelsdw_softc *sc)
{
	cdns_updatel(sc, CDNS_MCP_CONTROL, CDNS_MCP_CONTROL_HW_RST,
	    CDNS_MCP_CONTROL_HW_RST);
	return (cdns_config_update(sc));
}

/*
 * Peripheral state changes, bus clashes, parity and the RX FIFO watermark;
 * the peripheral status registers are cleared first.
 */
int
sdw_cdns_enable_interrupt(struct intelsdw_softc *sc, bool state)
{
	uint32_t mask, m0, m1, v;

	mask = m0 = m1 = 0;
	if (state) {
		m0 = CDNS_MCP_SLAVE_INTMASK0_MASK;
		m1 = CDNS_MCP_SLAVE_INTMASK1_MASK;
		mask = CDNS_MCP_INT_SLAVE_MASK | CDNS_MCP_INT_CTRL_CLASH |
		    CDNS_MCP_INT_DATA_CLASH | CDNS_MCP_INT_PARITY |
		    CDNS_MCP_INT_RX_WL | CDNS_MCP_INT_IRQ;
		v = cdns_readl(sc, CDNS_MCP_SLAVE_INTSTAT0);
		cdns_writel(sc, CDNS_MCP_SLAVE_INTSTAT0, v);
		v = cdns_readl(sc, CDNS_MCP_SLAVE_INTSTAT1);
		cdns_writel(sc, CDNS_MCP_SLAVE_INTSTAT1, v);
	}
	mtx_lock(&sc->mtx);
	sc->interrupt_enabled = state;
	mtx_unlock(&sc->mtx);
	if (!state)
		taskqueue_drain(taskqueue_thread, &sc->status_task);
	cdns_writel(sc, CDNS_MCP_SLAVE_INTMASK0, m0);
	cdns_writel(sc, CDNS_MCP_SLAVE_INTMASK1, m1);
	cdns_writel(sc, CDNS_MCP_INTMASK, mask);
	return (0);
}

/* cdns_read_response(): drain the RX FIFO into response_buf. */
static void
cdns_read_response(struct intelsdw_softc *sc)
{
	uint32_t n, i;

	mtx_assert(&sc->mtx, MA_OWNED);
	n = cdns_readl(sc, CDNS_MCP_FIFOSTAT) & CDNS_MCP_RX_FIFO_AVAIL;
	if (n > nitems(sc->response_buf))
		n = nitems(sc->response_buf);
	for (i = 0; i < n; i++)
		sc->response_buf[i] = cdns_readl(sc, sc->ip_offset +
		    CDNS_IP_MCP_CMD_BASE + i * CDNS_MCP_CMD_WORD_LEN);
	sc->nresp = n;
}

/*
 * sdw_cdns_irq(), from the sof(4) interrupt thread through the Intel glue.
 * Returns true if the link had something to say.
 */
bool
sdw_cdns_irq(struct intelsdw_softc *sc)
{
	uint32_t st;

	mtx_lock(&sc->mtx);
	if (!sc->link_up) {
		mtx_unlock(&sc->mtx);
		return (false);
	}
	st = cdns_readl(sc, CDNS_MCP_INTSTAT);
	if ((st & CDNS_MCP_INT_RESERVED) || (st & CDNS_MCP_INT_IRQ) == 0) {
		mtx_unlock(&sc->mtx);
		return (false);
	}
	sc->cnt_intr++;
	if (st & CDNS_MCP_INT_RX_WL) {
		cdns_read_response(sc);
		sc->cnt_rx_wl++;
		sc->rx_seq++;
		wakeup(&sc->rx_seq);
	}
	if (st & CDNS_MCP_INT_PARITY) {
		if (sc->cnt_parity++ < 10)
			device_printf(sc->dev, "parity error\n");
	}
	if (st & (CDNS_MCP_INT_CTRL_CLASH | CDNS_MCP_INT_DATA_CLASH)) {
		if (sc->cnt_clash++ < 10)
			device_printf(sc->dev, "bus clash (%s word)\n",
			    (st & CDNS_MCP_INT_CTRL_CLASH) ? "control" :
			    "data");
	}
	if (st & CDNS_MCP_INT_SLAVE_MASK) {
		/* Mask them until the task has dealt with the change. */
		cdns_updatel(sc, CDNS_MCP_INTMASK, CDNS_MCP_INT_SLAVE_MASK, 0);
		st &= ~CDNS_MCP_INT_SLAVE_MASK;
		sc->cnt_slave_intr++;
		if (sc->interrupt_enabled)
			taskqueue_enqueue(taskqueue_thread, &sc->status_task);
	}
	cdns_writel(sc, CDNS_MCP_INTSTAT, st);
	mtx_unlock(&sc->mtx);
	return (true);
}

/*
 * Wait for the RX watermark: the interrupt normally delivers it; if it
 * has not after a tick, look at the interrupt status ourselves.
 */
static bool
cdns_wait_response(struct intelsdw_softc *sc, uint32_t seq)
{
	sbintime_t end;

	mtx_assert(&sc->mtx, MA_OWNED);
	end = sbinuptime() + CDNS_TX_TIMEOUT_MS * SBT_1MS;
	while (sc->rx_seq == seq) {
		msleep_sbt(&sc->rx_seq, &sc->mtx, 0, "cdnsrx", SBT_1MS, 0, 0);
		if (sc->rx_seq != seq)
			break;
		if (cdns_readl(sc, CDNS_MCP_INTSTAT) & CDNS_MCP_INT_RX_WL) {
			cdns_read_response(sc);
			cdns_writel(sc, CDNS_MCP_INTSTAT, CDNS_MCP_INT_RX_WL);
			sc->cnt_rx_polled++;
			sc->rx_seq++;
			break;
		}
		if (sbinuptime() >= end)
			return (false);
	}
	return (true);
}

/* cdns_fill_msg_resp() */
static enum sdw_command_response
cdns_fill_msg_resp(struct intelsdw_softc *sc, struct sdw_msg *msg, int count,
    int offset)
{
	int i, nack, noack;

	nack = noack = 0;
	for (i = 0; i < count; i++) {
		if ((sc->response_buf[i] & CDNS_MCP_RESP_ACK) == 0)
			noack = 1;
		if (sc->response_buf[i] & CDNS_MCP_RESP_NACK)
			nack = 1;
	}
	if (nack)
		return (SDW_CMD_FAIL);
	if (noack)
		return (SDW_CMD_IGNORED);
	if (msg->flags == SDW_MSG_FLAG_READ)
		for (i = 0; i < count; i++)
			msg->buf[i + offset] =
			    CDNS_MCP_RESP_RDATA(sc->response_buf[i]);
	return (SDW_CMD_OK);
}

/* _cdns_xfer_msg(): up to 8 commands in the FIFO, then the responses. */
static enum sdw_command_response
cdns_xfer_chunk(struct intelsdw_softc *sc, struct sdw_msg *msg, int cmd,
    int offset, int count)
{
	enum sdw_command_response r;
	uint32_t data, seq;
	uint16_t addr;
	int i;

	mtx_lock(&sc->mtx);
	if (sc->msg_count != (uint32_t)count) {
		cdns_writel(sc, CDNS_MCP_FIFOLEVEL, count);
		sc->msg_count = count;
	}
	seq = sc->rx_seq;
	addr = msg->addr + offset;
	for (i = 0; i < count; i++, addr++) {
		data = (uint32_t)msg->dev_num << CDNS_MCP_CMD_DEV_ADDR_SHIFT |
		    (uint32_t)cmd << CDNS_MCP_CMD_COMMAND_SHIFT |
		    (uint32_t)addr << CDNS_MCP_CMD_REG_ADDR_SHIFT;
		if (msg->flags == SDW_MSG_FLAG_WRITE)
			data |= msg->buf[i + offset];
		if (msg->ssp_sync)
			data |= CDNS_MCP_CMD_SSP_TAG;
		cdns_writel(sc, sc->ip_offset + CDNS_IP_MCP_CMD_BASE +
		    i * CDNS_MCP_CMD_WORD_LEN, data);
	}
	if (!cdns_wait_response(sc, seq)) {
		sc->cnt_timeouts++;
		device_printf(sc->dev, "transfer timed out: cmd %d device %u "
		    "addr 0x%04x len %u\n", cmd, msg->dev_num, msg->addr,
		    msg->len);
		cdns_read_response(sc);
		mtx_unlock(&sc->mtx);
		return (SDW_CMD_TIMEOUT);
	}
	r = cdns_fill_msg_resp(sc, msg, count, offset);
	mtx_unlock(&sc->mtx);
	return (r);
}

/* cdns_program_scp_addr(): SCP_AddrPage1 and 2, as two writes. */
static enum sdw_command_response
cdns_program_scp_addr(struct intelsdw_softc *sc, struct sdw_msg *msg)
{
	uint32_t base, data, seq;
	int i, nack, noack;

	mtx_lock(&sc->mtx);
	if (sc->msg_count != CDNS_SCP_RX_FIFOLEVEL) {
		cdns_writel(sc, CDNS_MCP_FIFOLEVEL, CDNS_SCP_RX_FIFOLEVEL);
		sc->msg_count = CDNS_SCP_RX_FIFOLEVEL;
	}
	seq = sc->rx_seq;
	base = sc->ip_offset + CDNS_IP_MCP_CMD_BASE;
	data = (uint32_t)msg->dev_num << CDNS_MCP_CMD_DEV_ADDR_SHIFT |
	    (uint32_t)CDNS_MCP_CMD_WRITE << CDNS_MCP_CMD_COMMAND_SHIFT;
	cdns_writel(sc, base, data | (uint32_t)SDW_SCP_ADDRPAGE1 <<
	    CDNS_MCP_CMD_REG_ADDR_SHIFT | msg->addr_page1);
	cdns_writel(sc, base + CDNS_MCP_CMD_WORD_LEN, data |
	    (uint32_t)SDW_SCP_ADDRPAGE2 << CDNS_MCP_CMD_REG_ADDR_SHIFT |
	    msg->addr_page2);
	if (!cdns_wait_response(sc, seq)) {
		sc->cnt_timeouts++;
		mtx_unlock(&sc->mtx);
		device_printf(sc->dev, "SCP page programming timed out\n");
		return (SDW_CMD_TIMEOUT);
	}
	nack = noack = 0;
	for (i = 0; i < 2; i++) {
		if ((sc->response_buf[i] & CDNS_MCP_RESP_ACK) == 0)
			noack = 1;
		if (sc->response_buf[i] & CDNS_MCP_RESP_NACK)
			nack = 1;
	}
	mtx_unlock(&sc->mtx);
	if (nack)
		return (SDW_CMD_FAIL);
	if (noack)
		return (SDW_CMD_IGNORED);
	return (SDW_CMD_OK);
}

/* cdns_xfer_msg(): the bus's transfer op. */
enum sdw_command_response
cdns_xfer_msg(struct sdw_bus *bus, struct sdw_msg *msg)
{
	struct intelsdw_softc *sc = bus_to_cdns(bus);
	enum sdw_command_response r;
	int cmd, i;

	if (msg->page) {
		r = cdns_program_scp_addr(sc, msg);
		if (r != SDW_CMD_OK)
			return (r);
	}
	cmd = msg->flags == SDW_MSG_FLAG_READ ? CDNS_MCP_CMD_READ :
	    CDNS_MCP_CMD_WRITE;
	for (i = 0; i < msg->len / CDNS_MCP_CMD_LEN; i++) {
		r = cdns_xfer_chunk(sc, msg, cmd, i * CDNS_MCP_CMD_LEN,
		    CDNS_MCP_CMD_LEN);
		if (r != SDW_CMD_OK)
			return (r);
	}
	if (msg->len % CDNS_MCP_CMD_LEN == 0)
		return (SDW_CMD_OK);
	return (cdns_xfer_chunk(sc, msg, cmd, i * CDNS_MCP_CMD_LEN,
	    msg->len % CDNS_MCP_CMD_LEN));
}

/*
 * cdns_xfer_msg_defer(): put one command in the FIFO and return; the
 * SYNCGO that follows releases it, and cdns_xfer_defer_wait() collects
 * the response. The caller holds the bus's msg_lock throughout.
 */
int
cdns_xfer_msg_defer(struct sdw_bus *bus, struct sdw_msg *msg)
{
	struct intelsdw_softc *sc = bus_to_cdns(bus);
	uint32_t data;

	if (msg->len != 1 || msg->page)
		return (EINVAL);
	mtx_lock(&sc->mtx);
	if (sc->msg_count != 1) {
		cdns_writel(sc, CDNS_MCP_FIFOLEVEL, 1);
		sc->msg_count = 1;
	}
	sc->defer_seq = sc->rx_seq;
	data = (uint32_t)msg->dev_num << CDNS_MCP_CMD_DEV_ADDR_SHIFT |
	    (uint32_t)(msg->flags == SDW_MSG_FLAG_READ ? CDNS_MCP_CMD_READ :
	    CDNS_MCP_CMD_WRITE) << CDNS_MCP_CMD_COMMAND_SHIFT |
	    (uint32_t)msg->addr << CDNS_MCP_CMD_REG_ADDR_SHIFT;
	if (msg->flags == SDW_MSG_FLAG_WRITE)
		data |= msg->buf[0];
	if (msg->ssp_sync)
		data |= CDNS_MCP_CMD_SSP_TAG;
	cdns_writel(sc, sc->ip_offset + CDNS_IP_MCP_CMD_BASE, data);
	mtx_unlock(&sc->mtx);
	return (0);
}

enum sdw_command_response
cdns_xfer_defer_wait(struct sdw_bus *bus, struct sdw_msg *msg)
{
	struct intelsdw_softc *sc = bus_to_cdns(bus);
	enum sdw_command_response r;

	mtx_lock(&sc->mtx);
	if (!cdns_wait_response(sc, sc->defer_seq)) {
		sc->cnt_timeouts++;
		mtx_unlock(&sc->mtx);
		device_printf(sc->dev, "bank switch command timed out\n");
		return (SDW_CMD_TIMEOUT);
	}
	r = cdns_fill_msg_resp(sc, msg, 1, 0);
	mtx_unlock(&sc->mtx);
	return (r);
}

/* cdns_bus_conf(): the clock divider of the next bank. */
int
cdns_bus_conf(struct sdw_bus *bus, struct sdw_bus_params *p)
{
	struct intelsdw_softc *sc = bus_to_cdns(bus);
	uint32_t div;

	if (p->curr_dr_freq == 0)
		return (EINVAL);
	div = bus->prop.mclk_freq * SDW_DOUBLE_RATE_FACTOR / p->curr_dr_freq;
	cdns_updatel(sc, p->next_bank ? CDNS_MCP_CLK_CTRL1 : CDNS_MCP_CLK_CTRL0,
	    CDNS_MCP_CLK_MCLKD_MASK, div - 1);
	return (0);
}

/* cdns_port_params(): word length, flow and data mode. */
int
cdns_port_params(struct sdw_bus *bus, int port,
    const struct sdw_port_params *p, int bank)
{
	struct intelsdw_softc *sc = bus_to_cdns(bus);
	uint32_t v;

	v = cdns_readl(sc, CDNS_DPN_CONFIG(port, bank));
	v &= ~(CDNS_DPN_CONFIG_WL_MASK | CDNS_DPN_CONFIG_PORT_FLOW_MASK |
	    CDNS_DPN_CONFIG_PORT_DAT_MASK);
	v |= (p->bps - 1) << CDNS_DPN_CONFIG_WL_SHIFT |
	    p->flow_mode | (uint32_t)p->data_mode <<
	    CDNS_DPN_CONFIG_PORT_DAT_SHIFT;
	cdns_writel(sc, CDNS_DPN_CONFIG(port, bank), v);
	return (0);
}

/* cdns_transport_params(): grouping, packing, offsets, columns, interval. */
int
cdns_transport_params(struct sdw_bus *bus, int port,
    const struct sdw_transport_params *t, int bank)
{
	struct intelsdw_softc *sc = bus_to_cdns(bus);
	uint32_t v;

	v = cdns_readl(sc, CDNS_DPN_CONFIG(port, bank));
	v &= ~(CDNS_DPN_CONFIG_BGC_MASK | CDNS_DPN_CONFIG_BPM);
	v |= (uint32_t)t->blk_grp_ctrl << CDNS_DPN_CONFIG_BGC_SHIFT;
	if (t->blk_pkg_mode)
		v |= CDNS_DPN_CONFIG_BPM;
	cdns_writel(sc, CDNS_DPN_CONFIG(port, bank), v);
	cdns_writel(sc, CDNS_DPN_OFFSET_CTRL(port, bank),
	    t->offset1 | (uint32_t)t->offset2 << 8);
	cdns_writel(sc, CDNS_DPN_HCTRL(port, bank),
	    t->hstop | (uint32_t)t->hstart << 4 | (uint32_t)t->lane_ctrl << 8);
	cdns_writel(sc, CDNS_DPN_SAMPLE_CTRL(port, bank),
	    t->sample_interval - 1);
	return (0);
}

/* cdns_port_enable(): the channels of the next bank. */
int
cdns_port_enable(struct sdw_bus *bus, int port, uint32_t ch_mask, int bank)
{
	cdns_writel(bus_to_cdns(bus), CDNS_DPN_CH_EN(port, bank), ch_mask);
	return (0);
}

/*
 * sdw_cdns_config_stream(): the port's direction and the PDI that feeds
 * it (PDI n drives data port n), with its channels.
 */
void
sdw_cdns_config_stream(struct intelsdw_softc *sc, int pdi, int ch, int dir)
{
	cdns_updatel(sc, CDNS_PORTCTRL(pdi), CDNS_PORTCTRL_DIRN |
	    CDNS_PORTCTRL_TEST_FAILED, dir == SDW_DATA_DIR_RX ?
	    CDNS_PORTCTRL_DIRN : 0);
	cdns_writel(sc, CDNS_PDI_CONFIG(pdi), (uint32_t)pdi |
	    CDNS_PDI_CONFIG_SOFT_RESET |
	    ((1u << ch) - 1) << CDNS_PDI_CONFIG_CHANNEL_SHIFT);
}

uint32_t
cdns_read_ping_status(struct sdw_bus *bus)
{
	return (cdns_readl(bus_to_cdns(bus), CDNS_MCP_SLAVE_STAT));
}

/*
 * cdns_update_slave_status(): one status per device from the latched
 * interrupt status, or from the last PING when the latch is ambiguous.
 */
static void
cdns_update_slave_status(struct intelsdw_softc *sc, uint64_t intstat)
{
	enum sdw_slave_status status[SDW_MAX_DEVICES + 1];
	uint32_t mask, ping;
	int i, n;
	bool any;

	ping = cdns_readl(sc, CDNS_MCP_SLAVE_STAT);
	any = false;
	for (i = 0; i <= SDW_MAX_DEVICES; i++) {
		mask = (intstat >> (i * CDNS_MCP_SLAVE_STATUS_NUM)) &
		    CDNS_MCP_SLAVE_STATUS_BITS;
		n = 0;
		status[i] = SDW_SLAVE_UNATTACHED;
		if (mask != 0) {
			any = true;
			if (mask & CDNS_MCP_SLAVE_INTSTAT_RESERVED) {
				status[i] = SDW_SLAVE_RESERVED;
				n++;
			}
			if (mask & CDNS_MCP_SLAVE_INTSTAT_ATTACHED) {
				status[i] = SDW_SLAVE_ATTACHED;
				n++;
			}
			if (mask & CDNS_MCP_SLAVE_INTSTAT_ALERT) {
				status[i] = SDW_SLAVE_ALERT;
				n++;
			}
			if (mask & CDNS_MCP_SLAVE_INTSTAT_NPRESENT) {
				status[i] = SDW_SLAVE_UNATTACHED;
				n++;
			}
		}
		if (n != 1)
			status[i] = (enum sdw_slave_status)((ping >> (i * 2)) &
			    0x3);
	}
	if (any)
		(void)sdw_handle_slave_status(&sc->bus, status);
}

/*
 * cdns_update_slave_status_work(): clear the latches, handle the change,
 * and as long as something still answers as device 0, enumerate again:
 * a second device 0 does not change the (ANDed) status.
 */
void
sdw_cdns_status_task(void *arg, int pending __unused)
{
	struct intelsdw_softc *sc = arg;
	uint32_t s0, s1;
	uint64_t intstat;
	int retry;

	cdns_writel(sc, CDNS_MCP_INTSTAT, CDNS_MCP_INT_SLAVE_MASK);
	s0 = cdns_readl(sc, CDNS_MCP_SLAVE_INTSTAT0);
	s1 = cdns_readl(sc, CDNS_MCP_SLAVE_INTSTAT1);
	cdns_writel(sc, CDNS_MCP_SLAVE_INTSTAT0, s0);
	cdns_writel(sc, CDNS_MCP_SLAVE_INTSTAT1, s1);
	intstat = (uint64_t)s1 << 32 | s0;
	if (sc->bus.debug > 0)
		device_printf(sc->dev, "peripheral status change 0x%016jx\n",
		    (uintmax_t)intstat);
	for (retry = 0;; retry++) {
		cdns_update_slave_status(sc, intstat);
		if ((cdns_readl(sc, CDNS_MCP_SLAVE_STAT) & 0x3) !=
		    SDW_SLAVE_ATTACHED)
			break;
		if (retry >= SDW_MAX_DEVICES) {
			device_printf(sc->dev, "device 0 still attached after "
			    "%d passes\n", retry);
			break;
		}
		intstat = CDNS_MCP_SLAVE_INTSTAT_ATTACHED;
	}
	mtx_lock(&sc->mtx);
	if (sc->interrupt_enabled)
		cdns_updatel(sc, CDNS_MCP_INTMASK, CDNS_MCP_INT_SLAVE_MASK,
		    CDNS_MCP_INT_SLAVE_MASK);
	mtx_unlock(&sc->mtx);
}

/*
 * cdns_check_attached_status_dwork(): after bus start, act on the PING
 * status in case the attach happened before the interrupts were on.
 */
void
sdw_cdns_attach_task(void *arg, int pending __unused)
{
	struct intelsdw_softc *sc = arg;
	enum sdw_slave_status status[SDW_MAX_DEVICES + 1];
	uint32_t ping;

	ping = cdns_readl(sc, CDNS_MCP_SLAVE_STAT);
	device_printf(sc->dev, "PING status 0x%08x after bus start\n", ping);
	sdw_ping_status_to_array(ping, status);
	(void)sdw_handle_slave_status(&sc->bus, status);
}
