/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2015-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the Intel SoundWire master glue (E39 T9),
 * from Linux drivers/soundwire/intel.c, intel_auxdevice.c,
 * intel_bus_common.c and intel_init.c (dual GPL-2.0 OR BSD-3-Clause, used
 * here under BSD-3-Clause), and the SoundWire hooks of
 * sound/soc/sof/intel/hda.c (dual GPL-2.0-only OR BSD-3-Clause): link
 * power through the shim, the shim's hand-over to the Cadence IP, multi-
 * link sync and bus start. Each link is a newbus device, intelsdwN, child
 * of sof(4); its peripherals are children of it.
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
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_regs.h"
#include "sof_var.h"
#include "sdw_intel.h"
#include "sdw_adr.h"

/* Polls of the PING status after start, for a missed attach interrupt. */
#define	SDW_INTEL_ATTACH_POLLS	20

static uint32_t
shim_read4(struct intelsdw_softc *sc, bus_size_t off)
{
	return (bus_read_4(sc->sof->dsp_res, sc->shim + off));
}

static void
shim_write4(struct intelsdw_softc *sc, bus_size_t off, uint32_t v)
{
	bus_write_4(sc->sof->dsp_res, sc->shim + off, v);
}

static uint16_t
shim_read2(struct intelsdw_softc *sc, bus_size_t off)
{
	return (bus_read_2(sc->sof->dsp_res, sc->shim + off));
}

static void
shim_write2(struct intelsdw_softc *sc, bus_size_t off, uint16_t v)
{
	bus_write_2(sc->sof->dsp_res, sc->shim + off, v);
}

/* intel_wait_bit(): 10 tries 50-100 us apart. */
static int
shim_wait(struct intelsdw_softc *sc, bus_size_t off, uint32_t mask,
    uint32_t want)
{
	int i;

	for (i = 0; i < 10; i++) {
		if ((shim_read4(sc, off) & mask) == want)
			return (0);
		DELAY(100);
	}
	return (EAGAIN);
}

static void
shim_ioctl(struct intelsdw_softc *sc, uint16_t v)
{
	shim_write2(sc, SDW_SHIM_IOCTL(sc->link), v);
	DELAY(15);
}

/* intel_shim_glue_to_master_ip(): hand the I/Os to the Cadence IP. */
static void
intelsdw_shim_glue_to_master_ip(struct intelsdw_softc *sc)
{
	uint16_t v;

	v = shim_read2(sc, SDW_SHIM_IOCTL(sc->link));
	v &= ~SDW_SHIM_IOCTL_DOE;
	shim_ioctl(sc, v);
	v &= ~SDW_SHIM_IOCTL_DO;
	shim_ioctl(sc, v);
	v |= SDW_SHIM_IOCTL_MIF;
	shim_ioctl(sc, v);
	v &= ~(SDW_SHIM_IOCTL_BKE | SDW_SHIM_IOCTL_COE);
	shim_ioctl(sc, v);
}

/* intel_shim_master_ip_to_glue(): and back to the glue logic. */
static void
intelsdw_shim_master_ip_to_glue(struct intelsdw_softc *sc)
{
	uint16_t v;

	v = shim_read2(sc, SDW_SHIM_IOCTL(sc->link));
	v |= SDW_SHIM_IOCTL_BKE | SDW_SHIM_IOCTL_COE;
	shim_ioctl(sc, v);
	v &= ~SDW_SHIM_IOCTL_MIF;
	shim_ioctl(sc, v);
}

/* intel_shim_init(): glue setup, hand-over, then the AC timing. */
static void
intelsdw_shim_init(struct intelsdw_softc *sc)
{
	uint16_t v, act;

	v = SDW_SHIM_IOCTL_BKE;
	shim_ioctl(sc, v);
	v |= SDW_SHIM_IOCTL_WPDD;
	shim_ioctl(sc, v);
	v |= SDW_SHIM_IOCTL_DO;
	shim_ioctl(sc, v);
	v |= SDW_SHIM_IOCTL_DOE;
	shim_ioctl(sc, v);
	intelsdw_shim_glue_to_master_ip(sc);

	act = shim_read2(sc, SDW_SHIM_CTMCTL(sc->link));
	act &= ~SDW_SHIM_CTMCTL_DOAIS_MASK;
	act |= 0x1 << SDW_SHIM_CTMCTL_DOAIS_SHIFT;
	act |= SDW_SHIM_CTMCTL_DACTQE | SDW_SHIM_CTMCTL_DODS;
	shim_write2(sc, SDW_SHIM_CTMCTL(sc->link), act);
	DELAY(15);
}

/*
 * intel_link_power_up(): the first link up sets the sync period (the
 * 4 kHz SSP from the IP clock: 38.4 MHz on ICL and later) and powers up
 * every enabled link at once; each link then sets up its own shim.
 */
static int
intelsdw_link_power_up(struct intelsdw_softc *sc)
{
	struct sof_softc *sof = sc->sof;
	uint32_t mclk, syncprd, sync, lctl, cpa;
	int error;

	mclk = sc->bus.prop.mclk_freq;
	if (mclk % 6000000 != 0 && mclk % 2400000 == 0)
		syncprd = 38400 / SDW_CADENCE_GSYNC_KHZ - 1;
	else if (mclk % 6000000 == 0)
		syncprd = 24000 / SDW_CADENCE_GSYNC_KHZ - 1;
	else {
		device_printf(sc->dev, "unsupported IP clock %u Hz\n", mclk);
		return (EINVAL);
	}

	sx_xlock(&sof->sdw_shim_lock);
	if (sof->sdw_shim_mask == 0) {
		sync = shim_read4(sc, SDW_SHIM_SYNC);
		sync = (sync & ~SDW_SHIM_SYNC_SYNCPRD_MASK) | syncprd;
		sync |= SDW_SHIM_SYNC_SYNCCPU;
		shim_write4(sc, SDW_SHIM_SYNC, sync);

		lctl = shim_read4(sc, SDW_SHIM_LCTL);
		lctl |= sof->sdw_link_mask << SDW_SHIM_LCTL_SPA_SHIFT;
		cpa = sof->sdw_link_mask << SDW_SHIM_LCTL_CPA_SHIFT;
		shim_write4(sc, SDW_SHIM_LCTL, lctl);
		error = shim_wait(sc, SDW_SHIM_LCTL, cpa, cpa);
		if (error != 0) {
			device_printf(sc->dev, "links did not power up: LCTL "
			    "0x%08x\n", shim_read4(sc, SDW_SHIM_LCTL));
			sx_xunlock(&sof->sdw_shim_lock);
			return (error);
		}
		/* SyncCPU clears once a link is active. */
		error = shim_wait(sc, SDW_SHIM_SYNC, SDW_SHIM_SYNC_SYNCCPU, 0);
		if (error != 0) {
			device_printf(sc->dev, "SHIM_SYNC did not settle: "
			    "0x%08x\n", shim_read4(sc, SDW_SHIM_SYNC));
			sx_xunlock(&sof->sdw_shim_lock);
			return (error);
		}
		device_printf(sc->dev, "links 0x%x powered up: LCTL 0x%08x, "
		    "SYNC 0x%08x (SYNCPRD %u)\n", sof->sdw_link_mask,
		    shim_read4(sc, SDW_SHIM_LCTL), shim_read4(sc, SDW_SHIM_SYNC),
		    syncprd);
	}
	sof->sdw_shim_mask |= 1u << sc->link;
	mtx_lock(&sc->mtx);
	sc->link_up = true;
	mtx_unlock(&sc->mtx);
	intelsdw_shim_init(sc);
	sx_xunlock(&sof->sdw_shim_lock);
	return (0);
}

/* intel_link_power_down(): the last link down powers them all off. */
static int
intelsdw_link_power_down(struct intelsdw_softc *sc)
{
	struct sof_softc *sof = sc->sof;
	uint32_t lctl, cpa;
	int error;

	error = 0;
	sx_xlock(&sof->sdw_shim_lock);
	mtx_lock(&sc->mtx);
	sc->link_up = false;
	mtx_unlock(&sc->mtx);
	if ((sof->sdw_shim_mask & (1u << sc->link)) == 0) {
		sx_xunlock(&sof->sdw_shim_lock);
		return (0);
	}
	intelsdw_shim_master_ip_to_glue(sc);
	sof->sdw_shim_mask &= ~(1u << sc->link);
	if (sof->sdw_shim_mask == 0) {
		lctl = shim_read4(sc, SDW_SHIM_LCTL);
		lctl &= ~(sof->sdw_link_mask << SDW_SHIM_LCTL_SPA_SHIFT);
		cpa = sof->sdw_link_mask << SDW_SHIM_LCTL_CPA_SHIFT;
		shim_write4(sc, SDW_SHIM_LCTL, lctl);
		error = shim_wait(sc, SDW_SHIM_LCTL, cpa, 0);
		if (error != 0)
			device_printf(sc->dev, "links did not power down: LCTL "
			    "0x%08x\n", shim_read4(sc, SDW_SHIM_LCTL));
	}
	sx_xunlock(&sof->sdw_shim_lock);
	return (error);
}

/* sdw_intel_sync_arm(): this link joins the next SYNCGO. */
static void
intelsdw_sync_arm(struct intelsdw_softc *sc)
{
	sx_xlock(&sc->sof->sdw_shim_lock);
	shim_write4(sc, SDW_SHIM_SYNC, shim_read4(sc, SDW_SHIM_SYNC) |
	    (1u << (SDW_SHIM_SYNC_CMDSYNC_SHIFT + sc->link)));
	sx_xunlock(&sc->sof->sdw_shim_lock);
}

/* sdw_intel_sync_go(): commit armed links together; clears CMDSYNC. */
static void
intelsdw_sync_go(struct intelsdw_softc *sc)
{
	sx_xlock(&sc->sof->sdw_shim_lock);
	shim_write4(sc, SDW_SHIM_SYNC, shim_read4(sc, SDW_SHIM_SYNC) |
	    SDW_SHIM_SYNC_SYNCGO);
	sx_xunlock(&sc->sof->sdw_shim_lock);
}

/*
 * intel_start_bus(): with multi-link sync, arm, initialise the Cadence
 * IP, write CONFIG_UPDATE, SYNCGO, wait for the update; then interrupts
 * and the exit from bus reset, which makes the peripherals sync and
 * report on device 0.
 */
static int
intelsdw_start_bus(struct intelsdw_softc *sc)
{
	int error;

	intelsdw_sync_arm(sc);
	error = sdw_cdns_init(sc);
	if (error != 0) {
		device_printf(sc->dev, "Cadence init failed: %d\n", error);
		return (error);
	}
	sdw_cdns_config_update(sc);
	intelsdw_sync_go(sc);
	error = sdw_cdns_config_update_set_wait(sc);
	if (error != 0) {
		device_printf(sc->dev, "CONFIG_UPDATE still set\n");
		return (error);
	}
	error = sdw_cdns_enable_interrupt(sc, true);
	if (error != 0)
		return (error);
	error = sdw_cdns_exit_reset(sc);
	if (error != 0) {
		device_printf(sc->dev, "bus reset exit failed: %d\n", error);
		return (error);
	}
	sdw_cdns_check_self_clearing_bits(sc, "bus start", true,
	    INTEL_MASTER_RESET_ITERATIONS);
	return (0);
}

/*
 * After start, and again while a described peripheral is not there yet,
 * act on the PING status (the attach interrupt may come before ours is
 * wired, or not at all).
 */
static void
intelsdw_attach_poll(void *arg, int pending)
{
	struct intelsdw_softc *sc = arg;
	int i;
	bool missing;

	if (!sc->started)
		return;
	sdw_cdns_attach_task(sc, pending);
	missing = false;
	for (i = 0; i < sc->bus.nslaves; i++)
		if (sc->bus.slaves[i].described &&
		    sc->bus.slaves[i].status != SDW_SLAVE_ATTACHED)
			missing = true;
	if (missing && ++sc->attach_polls < SDW_INTEL_ATTACH_POLLS)
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->attach_task,
		    hz / 10);
}

/* intel_pre_bank_switch(): this link takes part in the next SYNCGO. */
static int
intelsdw_pre_bank_switch(struct sdw_bus *bus)
{
	struct intelsdw_softc *sc = __containerof(bus, struct intelsdw_softc,
	    bus);

	intelsdw_sync_arm(sc);
	return (0);
}

/*
 * intel_post_bank_switch(): called for every link of the stream; the
 * first one with CMDSYNC still armed sets SYNCGO for all of them.
 */
static int
intelsdw_post_bank_switch(struct sdw_bus *bus)
{
	struct intelsdw_softc *sc = __containerof(bus, struct intelsdw_softc,
	    bus);

	sx_xlock(&sc->sof->sdw_shim_lock);
	if (shim_read4(sc, SDW_SHIM_SYNC) & SDW_SHIM_SYNC_CMDSYNC_MASK)
		shim_write4(sc, SDW_SHIM_SYNC, shim_read4(sc, SDW_SHIM_SYNC) |
		    SDW_SHIM_SYNC_SYNCGO);
	sx_xunlock(&sc->sof->sdw_shim_lock);
	return (0);
}

/*
 * intel_pdi_shim_configure(), intel_pdi_alh_configure() and
 * sdw_cdns_config_stream(): PDI `pdi' of this link carries `ch' channels
 * in direction `dir'. Returns the ALH stream id the DSP's ALH DAI must
 * use (bulk PDIs 0 and 1 come first, so PCM PDIs skip two ids).
 */
int
intelsdw_pdi_configure(struct intelsdw_softc *sc, int pdi, int ch, int dir)
{
	uint32_t conf, alh;
	uint16_t map;
	int id;

	id = sc->link * 16 + pdi + 3;
	if (pdi >= 2)
		id += 2;
	map = (uint16_t)(id << SDW_SHIM_PCMSYCM_STREAM_SHIFT |
	    (ch - 1) << SDW_SHIM_PCMSYCM_HCHN_SHIFT);
	if (dir == SDW_DATA_DIR_RX)
		map |= SDW_SHIM_PCMSYCM_DIR;
	shim_write2(sc, SDW_SHIM_PCMSYCHM(sc->link, pdi), map);

	alh = SDW_ALH_BASE + SDW_ALH_STRMZCFG(id);
	conf = bus_read_4(sc->sof->dsp_res, alh);
	conf &= ~(SDW_ALH_STRMZCFG_DMAT_MASK | SDW_ALH_STRMZCFG_CHN_MASK);
	conf |= SDW_ALH_STRMZCFG_DMAT_VAL |
	    (uint32_t)(ch - 1) << SDW_ALH_STRMZCFG_CHN_SHIFT;
	bus_write_4(sc->sof->dsp_res, alh, conf);

	sdw_cdns_config_stream(sc, pdi, ch, dir);
	if (sc->bus.debug > 0)
		device_printf(sc->dev, "PDI %d: %d channels %s, ALH stream "
		    "%d (PCMSYCHM 0x%04x, STRMZCFG 0x%08x)\n", pdi, ch,
		    dir == SDW_DATA_DIR_RX ? "in" : "out", id, map, conf);
	return (id);
}

/* The described peripheral with this manufacturer and part, if any. */
struct sdw_slave *
intelsdw_find_slave(struct intelsdw_softc *sc, uint16_t mfg, uint16_t part)
{
	int i;

	for (i = 0; i < sc->bus.nslaves; i++)
		if (sc->bus.slaves[i].id.mfg_id == mfg &&
		    sc->bus.slaves[i].id.part_id == part)
			return (&sc->bus.slaves[i]);
	return (NULL);
}

static const struct sdw_master_ops intelsdw_ops = {
	.xfer_msg = cdns_xfer_msg,
	.read_ping_status = cdns_read_ping_status,
	.xfer_msg_defer = cdns_xfer_msg_defer,
	.xfer_defer_wait = cdns_xfer_defer_wait,
	.set_bus_conf = cdns_bus_conf,
	.pre_bank_switch = intelsdw_pre_bank_switch,
	.post_bank_switch = intelsdw_post_bank_switch,
	.dpn_set_port_params = cdns_port_params,
	.dpn_set_transport_params = cdns_transport_params,
	.dpn_port_enable_ch = cdns_port_enable,
};

/*
 * Bring the link up: power, shim, Cadence, bus start, interrupts through
 * ADSPIC2.SNDW, then the delayed status check. Called from sof(4) once
 * the firmware runs (hda_sdw_startup() is in Linux's post_fw_run).
 */
int
intelsdw_startup(struct intelsdw_softc *sc)
{
	struct sof_softc *sof = sc->sof;
	int error;

	if (sc->started || sc->bus.prop.hw_disabled)
		return (0);
	sdw_bus_reset_params(&sc->bus);
	error = intelsdw_link_power_up(sc);
	if (error != 0)
		return (error);
	error = intelsdw_start_bus(sc);
	if (error != 0) {
		(void)sdw_cdns_enable_interrupt(sc, false);
		(void)intelsdw_link_power_down(sc);
		return (error);
	}
	sc->started = true;
	SOF_LOCK(sof);
	dsp_write4(sof, SOF_DSP_REG_ADSPIC2, dsp_read4(sof,
	    SOF_DSP_REG_ADSPIC2) | SOF_DSP_ADSPIC2_SNDW);
	SOF_UNLOCK(sof);
	sc->attach_polls = 0;
	taskqueue_enqueue_timeout(taskqueue_thread, &sc->attach_task,
	    SDW_INTEL_DELAYED_ENUMERATION_MS * hz / 1000 + 1);
	device_printf(sc->dev, "bus started: %u Hz bus clock from %u Hz, "
	    "frame %ux%u at %u Hz\n", sc->bus.prop.max_clk_freq,
	    sc->bus.prop.mclk_freq, sc->bus.prop.default_row,
	    sc->bus.prop.default_col, sc->bus.prop.default_frame_rate);
	return (0);
}

/* Stop the link: interrupts off, tasks drained, power down. */
void
intelsdw_shutdown(struct intelsdw_softc *sc)
{
	int i;

	if (!sc->started)
		return;
	sc->started = false;
	(void)sdw_cdns_enable_interrupt(sc, false);
	taskqueue_cancel_timeout(taskqueue_thread, &sc->attach_task, NULL);
	taskqueue_drain_timeout(taskqueue_thread, &sc->attach_task);
	taskqueue_drain(taskqueue_thread, &sc->status_task);
	(void)intelsdw_link_power_down(sc);
	for (i = 0; i < sc->bus.nslaves; i++) {
		sc->bus.slaves[i].status = SDW_SLAVE_UNATTACHED;
		sc->bus.slaves[i].dev_num = 0;
		sc->bus.slaves[i].initialized = false;
	}
}

/*
 * The SoundWire half of the sof(4) interrupt thread (hda_dsp_sdw_thread()),
 * with the sof lock held: every running link gets a look.
 */
void
intelsdw_intr(void *arg)
{
	struct sof_softc *sof = arg;
	int i;

	for (i = 0; i < SDW_INTEL_MAX_LINKS; i++)
		if (sof->sdw_links[i] != NULL)
			(void)sdw_cdns_irq(sof->sdw_links[i]);
}

/* Write 1: run the PING status check now. */
static int
intelsdw_sysctl_rescan(SYSCTL_HANDLER_ARGS)
{
	struct intelsdw_softc *sc = arg1;
	int error, val;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (!sc->started)
		return (ENXIO);
	sdw_cdns_attach_task(sc, 0);
	return (0);
}

static int
intelsdw_sysctl_regs(SYSCTL_HANDLER_ARGS)
{
	struct intelsdw_softc *sc = arg1;
	struct sbuf sb;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 512, req);
	sbuf_printf(&sb, "\nLCTL 0x%08x SYNC 0x%08x IOCTL 0x%04x CTMCTL "
	    "0x%04x", shim_read4(sc, SDW_SHIM_LCTL),
	    shim_read4(sc, SDW_SHIM_SYNC),
	    shim_read2(sc, SDW_SHIM_IOCTL(sc->link)),
	    shim_read2(sc, SDW_SHIM_CTMCTL(sc->link)));
	if (sc->link_up)
		sbuf_printf(&sb, "\nMCP_CONFIG 0x%08x CONTROL 0x%08x STAT "
		    "0x%08x INTSTAT 0x%08x INTMASK 0x%08x\nSLAVE_STAT 0x%08x "
		    "FRAME_SHAPE_INIT 0x%08x CLK_CTRL0 0x%08x SSP_CTRL0 0x%08x "
		    "FIFOLEVEL %u FIFOSTAT 0x%08x",
		    cdns_readl(sc, CDNS_MCP_CONFIG),
		    cdns_readl(sc, CDNS_MCP_CONTROL),
		    cdns_readl(sc, CDNS_MCP_STAT),
		    cdns_readl(sc, CDNS_MCP_INTSTAT),
		    cdns_readl(sc, CDNS_MCP_INTMASK),
		    cdns_readl(sc, CDNS_MCP_SLAVE_STAT),
		    cdns_readl(sc, CDNS_MCP_FRAME_SHAPE_INIT),
		    cdns_readl(sc, CDNS_MCP_CLK_CTRL0),
		    cdns_readl(sc, CDNS_MCP_SSP_CTRL0),
		    cdns_readl(sc, CDNS_MCP_FIFOLEVEL),
		    cdns_readl(sc, CDNS_MCP_FIFOSTAT));
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

static int
intelsdw_probe(device_t dev)
{
	device_set_descf(dev, "Intel SoundWire link %d", device_get_unit(dev));
	return (BUS_PROBE_DEFAULT);
}

static int
intelsdw_attach(device_t dev)
{
	struct intelsdw_softc *sc = device_get_softc(dev);
	struct sysctl_oid_list *kids;
	struct sdw_slave *s;
	device_t child;
	int error, i, n;

	sc->dev = dev;
	sc->link = device_get_unit(dev);
	sc->sof = device_get_softc(device_get_parent(dev));
	sc->shim = SDW_SHIM_BASE;
	sc->regs = SDW_LINK_BASE + SDW_LINK_SIZE * sc->link;
	sc->ip_offset = 0;
	mtx_init(&sc->mtx, device_get_nameunit(dev), "intelsdw", MTX_DEF);
	TASK_INIT(&sc->status_task, 0, sdw_cdns_status_task, sc);
	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->attach_task, 0,
	    intelsdw_attach_poll, sc);

	error = sdw_acpi_link_prop(sc->sof->dev, sc->link, &sc->bus.prop);
	if (error != 0) {
		device_printf(dev, "no DisCo properties for link %d: %d\n",
		    sc->link, error);
		goto fail;
	}
	/* Intel ignores the BIOS error threshold: retries hide errors. */
	sc->bus.prop.err_threshold = 0;
	if (sc->bus.prop.max_clk_freq == 0 && sc->bus.prop.default_row != 0)
		sc->bus.prop.max_clk_freq = sc->bus.prop.default_frame_rate *
		    sc->bus.prop.default_row * sc->bus.prop.default_col /
		    SDW_DOUBLE_RATE_FACTOR;
	sdw_bus_init(&sc->bus, dev, sc->link, &intelsdw_ops);
	/* Hardware sync for every stream (hw_sync_min_links = 1). */
	sc->bus.multi_link = true;

	n = sdw_acpi_add_slaves(sc->sof->dev, &sc->bus);
	device_printf(dev, "IP clock %u Hz, bus %u Hz, frame %ux%u at %u Hz, "
	    "%d peripheral%s in ACPI%s\n", sc->bus.prop.mclk_freq,
	    sc->bus.prop.max_clk_freq, sc->bus.prop.default_row,
	    sc->bus.prop.default_col, sc->bus.prop.default_frame_rate,
	    n, n == 1 ? "" : "s",
	    sc->bus.prop.hw_disabled ? ", disabled by BIOS" : "");
	for (i = 0; i < sc->bus.nslaves; i++) {
		s = &sc->bus.slaves[i];
		device_printf(dev, "%s: _ADR 0x%016jx %04x:%04x %s class %02x "
		    "unique %u, source ports 0x%x sink ports 0x%x%s%s\n",
		    s->acpi_name, (uintmax_t)s->adr, s->id.mfg_id,
		    s->id.part_id, sdw_part_name(s->id.mfg_id, s->id.part_id) ?
		    sdw_part_name(s->id.mfg_id, s->id.part_id) : "?",
		    s->id.class_id, s->id.unique_id, s->prop.source_ports,
		    s->prop.sink_ports, s->prop.paging_support ? ", paging" : "",
		    s->prop.have_dp0 ? ", DP0" : "");
		child = device_add_child(dev, NULL, DEVICE_UNIT_ANY);
		if (child == NULL)
			continue;
		device_set_ivars(child, s);
		s->dev = child;
	}

	sysctl_ctx_init(&sc->sysctl_ctx);
	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	sdw_bus_sysctl(&sc->bus, &sc->sysctl_ctx, kids);
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "regs",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    intelsdw_sysctl_regs, "A", "Shim and Cadence registers");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "rescan",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    intelsdw_sysctl_rescan, "I", "Write 1 to act on the PING status");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "intr", CTLFLAG_RD,
	    &sc->cnt_intr, 0, "Interrupts handled");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "rx_irq", CTLFLAG_RD,
	    &sc->cnt_rx_wl, 0, "Command responses by interrupt");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "rx_polled",
	    CTLFLAG_RD, &sc->cnt_rx_polled, 0,
	    "Command responses found by polling");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "slave_intr",
	    CTLFLAG_RD, &sc->cnt_slave_intr, 0, "Peripheral status interrupts");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "timeouts",
	    CTLFLAG_RD, &sc->cnt_timeouts, 0, "Command timeouts");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "parity_errors",
	    CTLFLAG_RD, &sc->cnt_parity, 0, "Parity errors");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "bus_clashes",
	    CTLFLAG_RD, &sc->cnt_clash, 0, "Bus clashes");

	SOF_LOCK(sc->sof);
	sc->sof->sdw_links[sc->link] = sc;
	SOF_UNLOCK(sc->sof);
	bus_attach_children(dev);
	return (0);

fail:
	mtx_destroy(&sc->mtx);
	return (error);
}

static int
intelsdw_detach(device_t dev)
{
	struct intelsdw_softc *sc = device_get_softc(dev);
	int error;

	error = bus_generic_detach(dev);
	if (error != 0)
		return (error);
	sx_xlock(&sc->sof->pcm_sx);
	intelsdw_shutdown(sc);
	sx_xunlock(&sc->sof->pcm_sx);
	SOF_LOCK(sc->sof);
	sc->sof->sdw_links[sc->link] = NULL;
	SOF_UNLOCK(sc->sof);
	sysctl_ctx_free(&sc->sysctl_ctx);
	sdw_bus_fini(&sc->bus);
	mtx_destroy(&sc->mtx);
	return (0);
}

static int
intelsdw_read_ivar(device_t bus, device_t child, int which, uintptr_t *res)
{
	struct sdw_slave *s = device_get_ivars(child);

	if (s == NULL)
		return (ENOENT);
	switch (which) {
	case SDW_IVAR_LINK:	*res = s->bus->link_id; break;
	case SDW_IVAR_MFG:	*res = s->id.mfg_id; break;
	case SDW_IVAR_PART:	*res = s->id.part_id; break;
	case SDW_IVAR_CLASS:	*res = s->id.class_id; break;
	case SDW_IVAR_UNIQUE:	*res = s->id.unique_id; break;
	case SDW_IVAR_DEVNUM:	*res = s->dev_num; break;
	case SDW_IVAR_STATUS:	*res = s->status; break;
	case SDW_IVAR_SLAVE:	*res = (uintptr_t)s; break;
	default:		return (ENOENT);
	}
	return (0);
}

static int
intelsdw_child_location(device_t bus, device_t child, struct sbuf *sb)
{
	struct sdw_slave *s = device_get_ivars(child);

	if (s != NULL)
		sbuf_printf(sb, "link=%d adr=0x%016jx acpi=%s", s->bus->link_id,
		    (uintmax_t)s->adr, s->acpi_name);
	return (0);
}

static int
intelsdw_child_pnpinfo(device_t bus, device_t child, struct sbuf *sb)
{
	struct sdw_slave *s = device_get_ivars(child);

	if (s != NULL)
		sbuf_printf(sb, "mfg=0x%04x part=0x%04x class=0x%02x "
		    "version=%u", s->id.mfg_id, s->id.part_id, s->id.class_id,
		    s->id.sdw_version);
	return (0);
}

/*
 * A codec driver loaded after its peripheral attached to the generic sdw
 * driver takes it over: detach the generic one and probe again (the
 * generic driver attaches again if the new one does not want it).
 */
static void
intelsdw_driver_added(device_t dev, driver_t *driver)
{
	device_t *kids;
	driver_t *d;
	int i, n;

	bus_generic_driver_added(dev, driver);
	if (strcmp(driver->name, "sdw") == 0 ||
	    device_get_children(dev, &kids, &n) != 0)
		return;
	for (i = 0; i < n; i++) {
		d = device_get_driver(kids[i]);
		if (d == NULL || strcmp(d->name, "sdw") != 0)
			continue;
		if (device_detach(kids[i]) == 0)
			(void)device_probe_and_attach(kids[i]);
	}
	free(kids, M_TEMP);
}

static device_method_t intelsdw_methods[] = {
	DEVMETHOD(device_probe,		intelsdw_probe),
	DEVMETHOD(device_attach,	intelsdw_attach),
	DEVMETHOD(device_detach,	intelsdw_detach),
	DEVMETHOD(bus_read_ivar,	intelsdw_read_ivar),
	DEVMETHOD(bus_child_location,	intelsdw_child_location),
	DEVMETHOD(bus_child_pnpinfo,	intelsdw_child_pnpinfo),
	DEVMETHOD(bus_print_child,	bus_generic_print_child),
	DEVMETHOD(bus_driver_added,	intelsdw_driver_added),
	DEVMETHOD_END
};

static driver_t intelsdw_driver = {
	"intelsdw",
	intelsdw_methods,
	sizeof(struct intelsdw_softc),
};

DRIVER_MODULE(intelsdw, sof, intelsdw_driver, NULL, NULL);

/*
 * sdwN: a peripheral with no codec driver yet. It attaches at the lowest
 * priority, so the RT1316 and RT714 drivers (T11, T12) can take over, and
 * shows what the bus knows in dev.sdw.N.
 */
static int
sdwdev_probe(device_t dev)
{
	struct sdw_slave *s = device_get_ivars(dev);
	const char *mfg, *part;

	if (s == NULL)
		return (ENXIO);
	mfg = sdw_mfg_name(s->id.mfg_id);
	part = sdw_part_name(s->id.mfg_id, s->id.part_id);
	device_set_descf(dev, "%s %s SoundWire peripheral (%04x:%04x class "
	    "%02x)", mfg != NULL ? mfg : "unknown", part != NULL ? part : "",
	    s->id.mfg_id, s->id.part_id, s->id.class_id);
	return (BUS_PROBE_GENERIC);
}

static int
sdwdev_sysctl_status(SYSCTL_HANDLER_ARGS)
{
	struct sdw_slave *s = arg1;
	char buf[32];

	strlcpy(buf, sdw_status_name(s->status), sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static int
sdwdev_sysctl_id(SYSCTL_HANDLER_ARGS)
{
	struct sdw_slave *s = arg1;
	char buf[64];

	snprintf(buf, sizeof(buf), "%04x:%04x class %02x unique %u v%u",
	    s->id.mfg_id, s->id.part_id, s->id.class_id, s->id.unique_id,
	    s->id.sdw_version);
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static int
sdwdev_attach(device_t dev)
{
	struct sdw_slave *s = device_get_ivars(dev);
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *kids;

	ctx = device_get_sysctl_ctx(dev);
	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "status",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, s, 0,
	    sdwdev_sysctl_status, "A", "Bus status");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "id",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, s, 0,
	    sdwdev_sysctl_id, "A", "Device ID (from ACPI until enumerated)");
	SYSCTL_ADD_U8(ctx, kids, OID_AUTO, "dev_num", CTLFLAG_RD,
	    &s->dev_num, 0, "Device number on the link");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "link", CTLFLAG_RD,
	    &s->bus->link_id, 0, "Link");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "adr", CTLFLAG_RD,
	    &s->adr, 0, "ACPI _ADR");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "attach_count", CTLFLAG_RD,
	    &s->attach_count, 0, "Times it attached");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "source_ports", CTLFLAG_RD,
	    &s->prop.source_ports, 0, "DisCo source port list");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "sink_ports", CTLFLAG_RD,
	    &s->prop.sink_ports, 0, "DisCo sink port list");
	sdw_regmap_sysctl(s, ctx, kids);
	return (0);
}

static int
sdwdev_detach(device_t dev)
{
	struct sdw_slave *s = device_get_ivars(dev);

	sdw_regmap_detach(s);
	return (0);
}

static device_method_t sdwdev_methods[] = {
	DEVMETHOD(device_probe,		sdwdev_probe),
	DEVMETHOD(device_attach,	sdwdev_attach),
	DEVMETHOD(device_detach,	sdwdev_detach),
	DEVMETHOD_END
};

static driver_t sdwdev_driver = {
	"sdw",
	sdwdev_methods,
	0,
};

DRIVER_MODULE(sdw, intelsdw, sdwdev_driver, NULL, NULL);
