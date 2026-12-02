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
 * The SoundWire links of the audio controller (E39 T8, T9).
 *
 * At attach, the links ACPI declares and enables (sdw_acpi_link_mask())
 * become intelsdwN children of sof(4), N being the link number; each reads
 * its DisCo properties and adds its peripherals as sdwM children. The
 * links are started once the firmware runs, as Linux does in
 * hda_dsp_post_fw_run(); interrupts come through ADSPIS2.SNDW.
 * hw.sof.sdw=0 leaves SoundWire alone.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sysctl.h>
#include <sys/sx.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_regs.h"
#include "sof_var.h"
#include "sdw_intel.h"

/*
 * The SoundWire DAI links of the Dell XPS 13 9320 (SKU 0AF3), what Linux's
 * machine driver derives from its match table, written down: the speaker
 * stream goes to both RT1316s (links 1 and 2, sink port 1, two channels
 * each, aggregated), the microphone stream comes from the RT714 (link 0).
 * The PDI is the ALH DAI's id in the topology (ALH258 = link 1 PDI 2).
 */
const struct sof_sdw_dai sof_sdw_dais[] = {
	{ "speaker", SDW_DATA_DIR_TX, 0x6, 2, 0x025d, 0x1316, 1, 2 },
	{ "mic", SDW_DATA_DIR_RX, 0x1, 2, 0x025d, 0x0714, 6, 2 },
};
const int sof_sdw_ndais = nitems(sof_sdw_dais);

/*
 * Build the SoundWire stream of DAI link `d': for every link, the PDI
 * (shim channel map, ALH, Cadence port direction) and the master and
 * peripheral ports. alh[link] gets the ALH stream id for the DSP.
 */
int
sof_sdw_stream_open(struct sof_softc *sc, const struct sof_sdw_dai *d,
    struct sdw_stream *st, int alh[4])
{
	struct intelsdw_softc *l;
	struct sdw_slave *s;
	uint32_t mask;
	int error, i;

	sdw_stream_init(st, d->name, d->dir, 48000, 24, d->ch);
	mask = (1u << d->ch) - 1;
	for (i = 0; i < 4; i++) {
		alh[i] = -1;
		if ((d->links & (1u << i)) == 0)
			continue;
		l = sc->sdw_links[i];
		if (l == NULL || !l->started)
			return (ENXIO);
		s = intelsdw_find_slave(l, d->mfg, d->part);
		if (s == NULL || s->status != SDW_SLAVE_ATTACHED)
			return (ENXIO);
		alh[i] = intelsdw_pdi_configure(l, d->pdi, d->ch, d->dir);
		error = sdw_stream_add_master(st, &l->bus, d->pdi, mask);
		if (error == 0)
			error = sdw_stream_add_slave(st, &l->bus, s, d->port,
			    mask);
		if (error != 0)
			return (error);
	}
	return (0);
}

/* The active bank of each link, as master and peripheral see it. */
static void
sof_sdw_bank_report(struct sdw_stream *st, char *buf, size_t len)
{
	struct intelsdw_softc *l;
	size_t off;
	uint8_t scp;
	int i;

	off = 0;
	for (i = 0; i < st->nm && off < len; i++) {
		l = __containerof(st->m_rt[i].bus, struct intelsdw_softc, bus);
		scp = 0xff;
		(void)sdw_read(st->m_rt[i].s_rt[0].slave, SDW_SCP_STAT, &scp);
		off += snprintf(buf + off, len - off, "%slink %d master bank "
		    "%u device bank %u", i ? ", " : "", l->link,
		    (cdns_readl(l, CDNS_MCP_STAT) >> 20) & 1, (scp >> 6) & 1);
	}
}

/* Bank-dependent state of one link of a running stream, for the log. */
static void
sof_sdw_stream_report(struct sof_softc *sc, const struct sof_sdw_dai *d,
    struct sdw_stream *st, char *buf, size_t len)
{
	struct sdw_master_runtime *m;
	struct intelsdw_softc *l;
	struct sdw_slave *s;
	uint8_t scp, chen, hctrl;
	size_t off;
	int b, i;

	off = 0;
	for (i = 0; i < st->nm && off < len; i++) {
		m = &st->m_rt[i];
		l = __containerof(m->bus, struct intelsdw_softc, bus);
		s = m->s_rt[0].slave;
		b = m->bus->params.curr_bank;
		scp = chen = hctrl = 0;
		(void)sdw_read(s, SDW_SCP_STAT, &scp);
		(void)sdw_read(s, SDW_DPN_CHANNELEN(d->port, b), &chen);
		(void)sdw_read(s, SDW_DPN_HCTRL(d->port, b), &hctrl);
		off += snprintf(buf + off, len - off, "%slink %d bank %d: "
		    "MCP_STAT 0x%08x CH_EN 0x%x HCTRL 0x%03x; device %u "
		    "SCP_STAT 0x%02x DP%d ChannelEn 0x%02x HCtrl 0x%02x",
		    i ? "; " : "", l->link, b, cdns_readl(l, CDNS_MCP_STAT),
		    cdns_readl(l, CDNS_DPN_CH_EN(d->pdi, b)),
		    cdns_readl(l, CDNS_DPN_HCTRL(d->pdi, b)), s->dev_num, scp,
		    d->port, chen, hctrl);
	}
}

/*
 * Write "<speaker|mic> <n>": n times, build the DAI link's SoundWire
 * stream, prepare, enable, hold 100 ms, disable, deprepare. No DSP and no
 * codec setup: the ports carry silence. The state of the first cycle is
 * in dev.sof.N.sdw_stream_result.
 */
static int
sof_sysctl_sdw_stream_test(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	const struct sof_sdw_dai *d;
	struct sdw_stream st;
	char buf[64], name[16], rep[384], prep[96];
	int alh[4], error, i, n, ok;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (sscanf(buf, "%15s %d", name, &n) != 2 || n < 1 || n > 10000)
		return (EINVAL);
	d = NULL;
	for (i = 0; i < sof_sdw_ndais; i++)
		if (strcmp(sof_sdw_dais[i].name, name) == 0)
			d = &sof_sdw_dais[i];
	if (d == NULL)
		return (EINVAL);
	rep[0] = prep[0] = '\0';
	ok = 0;
	error = 0;
	sx_xlock(&sc->pcm_sx);
	for (i = 0; i < n && error == 0; i++) {
		error = sof_sdw_stream_open(sc, d, &st, alh);
		if (error == 0)
			error = sdw_prepare_stream(&st);
		if (error == 0 && i == 0)
			sof_sdw_bank_report(&st, prep, sizeof(prep));
		if (error == 0)
			error = sdw_enable_stream(&st);
		if (error == 0) {
			pause_sbt("sdwst", 100 * SBT_1MS, 0, 0);
			if (i == 0)
				sof_sdw_stream_report(sc, d, &st, rep,
				    sizeof(rep));
			error = sdw_disable_stream(&st);
		}
		if (st.state == SDW_STREAM_PREPARED ||
		    st.state == SDW_STREAM_DISABLED) {
			if (sdw_deprepare_stream(&st) != 0 && error == 0)
				error = EIO;
		}
		if (error == 0)
			ok++;
	}
	sx_xunlock(&sc->pcm_sx);
	snprintf(sc->sdw_stream_result, sizeof(sc->sdw_stream_result),
	    "%s x%d: %d cycles ok, error %d, ALH streams %d/%d/%d; after "
	    "prepare: %s; enabled: %s", name, n, ok, error, alh[0], alh[1],
	    alh[2], prep, rep);
	device_printf(sc->dev, "sdw stream test %s\n", sc->sdw_stream_result);
	return (error);
}

/* Every described peripheral of every started link is ATTACHED. */
static bool
sof_sdw_all_attached(struct sof_softc *sc, int *n)
{
	struct intelsdw_softc *l;
	uint32_t i;
	int j;
	bool all;

	all = true;
	*n = 0;
	for (i = 0; i < nitems(sc->sdw_links); i++) {
		if ((l = sc->sdw_links[i]) == NULL)
			continue;
		for (j = 0; j < l->bus.nslaves; j++) {
			if (!l->bus.slaves[j].described)
				continue;
			if (l->bus.slaves[j].status == SDW_SLAVE_ATTACHED)
				(*n)++;
			else
				all = false;
		}
	}
	return (all);
}

/*
 * Write N: power every link down and up again N times (the links share
 * one power control), waiting each time until all the peripherals are
 * enumerated again; the result is in dev.sof.N.sdw_cycle_result.
 */
static int
sof_sysctl_sdw_cycle(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	sbintime_t t0, end;
	uint32_t i;
	int error, val, c, ok, n, ms, worst, total;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val < 1 || val > 10000)
		return (EINVAL);
	if (sc->detaching || sc->fw_state != SOF_FW_READY)
		return (ENXIO);
	ok = worst = total = 0;
	n = 0;
	for (c = 0; c < val && !sc->detaching; c++) {
		sx_xlock(&sc->pcm_sx);
		for (i = 0; i < nitems(sc->sdw_links); i++)
			if (sc->sdw_links[i] != NULL)
				intelsdw_shutdown(sc->sdw_links[i]);
		t0 = sbinuptime();
		for (i = 0; i < nitems(sc->sdw_links); i++)
			if (sc->sdw_links[i] != NULL)
				(void)intelsdw_startup(sc->sdw_links[i]);
		sx_xunlock(&sc->pcm_sx);
		end = t0 + 3 * SBT_1S;
		while (!sof_sdw_all_attached(sc, &n) && sbinuptime() < end)
			pause_sbt("sdwcyc", 5 * SBT_1MS, 0, 0);
		ms = (int)sbttoms(sbinuptime() - t0);
		if (sof_sdw_all_attached(sc, &n)) {
			ok++;
			total += ms;
			worst = MAX(worst, ms);
		} else
			device_printf(sc->dev, "sdw cycle %d: %d peripherals "
			    "attached after %d ms\n", c + 1, n, ms);
	}
	snprintf(sc->sdw_cycle_result, sizeof(sc->sdw_cycle_result),
	    "%d power cycles of links 0x%x: %d re-enumerated all %d "
	    "peripherals (%d ms on average, %d ms at worst), %d did not",
	    c, sc->sdw_link_mask, ok, n, ok ? total / ok : 0, worst, c - ok);
	device_printf(sc->dev, "%s\n", sc->sdw_cycle_result);
	return (ok == c ? 0 : EIO);
}

void
sof_sdw_attach(struct sof_softc *sc)
{
	uint32_t i;
	int error;

	sx_init(&sc->sdw_shim_lock, "sof sdw shim");
	sc->sdw_enable = 1;
	TUNABLE_INT_FETCH("hw.sof.sdw", &sc->sdw_enable);
	if (!sc->sdw_enable)
		return;
	error = sdw_acpi_link_mask(sc->dev, &sc->sdw_link_mask,
	    &sc->sdw_declared);
	if (error != 0) {
		device_printf(sc->dev, "no SoundWire in ACPI (%d)\n", error);
		return;
	}
	device_printf(sc->dev, "SoundWire: links 0x%x declared, 0x%x "
	    "enabled\n", sc->sdw_declared, sc->sdw_link_mask);
	for (i = 0; i < nitems(sc->sdw_links); i++)
		if (sc->sdw_link_mask & (1u << i))
			(void)device_add_child(sc->dev, "intelsdw", i);
	bus_attach_children(sc->dev);
	sc->sdw_arg = sc;
	sc->sdw_intr = intelsdw_intr;
	SYSCTL_ADD_PROC(&sc->sysctl_ctx,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev)), OID_AUTO,
	    "sdw_cycle", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_sdw_cycle, "I",
	    "Write N to power the SoundWire links down and up N times");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev)), OID_AUTO,
	    "sdw_cycle_result", CTLFLAG_RD, sc->sdw_cycle_result, 0,
	    "Result of the last sdw_cycle");
	sof_mach_attach(sc);
	SYSCTL_ADD_PROC(&sc->sysctl_ctx,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev)), OID_AUTO,
	    "sdw_stream_test", CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE,
	    sc, 0, sof_sysctl_sdw_stream_test, "A",
	    "Write \"speaker|mic <n>\" to run a SoundWire stream n times");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev)), OID_AUTO,
	    "sdw_stream_result", CTLFLAG_RD, sc->sdw_stream_result, 0,
	    "Result of the last sdw_stream_test");
}

/* After fw_ready: bring every link up. Errors are logged per link. */
void
sof_sdw_start(struct sof_softc *sc)
{
	uint32_t i;

	sx_xlock(&sc->pcm_sx);
	for (i = 0; i < nitems(sc->sdw_links); i++)
		if (sc->sdw_links[i] != NULL)
			(void)intelsdw_startup(sc->sdw_links[i]);
	sx_xunlock(&sc->pcm_sx);
}

/*
 * Before the DSP is reset (recovery, dev.sof.N.boot): the links do not
 * survive it, so stop them; sof_sdw_start() brings them back after
 * fw_ready and the peripherals enumerate again.
 */
void
sof_sdw_stop(struct sof_softc *sc)
{
	uint32_t i;

	sx_xlock(&sc->pcm_sx);
	for (i = 0; i < nitems(sc->sdw_links); i++)
		if (sc->sdw_links[i] != NULL)
			intelsdw_shutdown(sc->sdw_links[i]);
	sx_xunlock(&sc->pcm_sx);
}

int
sof_sdw_detach(struct sof_softc *sc)
{
	int error;

	error = bus_generic_detach(sc->dev);
	if (error == 0)
		error = device_delete_children(sc->dev);
	SOF_LOCK(sc);
	sc->sdw_intr = NULL;
	dsp_write4(sc, SOF_DSP_REG_ADSPIC2, dsp_read4(sc, SOF_DSP_REG_ADSPIC2) &
	    ~SOF_DSP_ADSPIC2_SNDW);
	SOF_UNLOCK(sc);
	sx_destroy(&sc->sdw_shim_lock);
	return (error);
}
