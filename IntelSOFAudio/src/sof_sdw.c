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
