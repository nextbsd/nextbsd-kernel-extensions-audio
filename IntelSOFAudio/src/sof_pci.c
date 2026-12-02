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
 * sof(4): the Intel HD Audio controller in DSP mode (E39 T3).
 *
 * This is the newbus side: probe, the two BARs, the interrupt (MSI, a filter
 * plus an ithread), and the sysctl tree under dev.sof.N. The register
 * sequences are in sof_hda.c. The in-kernel hdac(4) leaves the device alone
 * when hw.snd.hdac.dsp_driver says so (nextbsd-kernel patch 0114); sof
 * probes at low priority, so hdac keeps any controller it wants.
 *
 * Phase 1 scope: the controller is initialised and the DSP's processing
 * pipe enabled at attach; core 0 is powered up and down once as a check.
 * Then a task boots the base firmware (T4) unless hw.sof.boot_fw=0; the
 * image is hw.sof.fw_name, by default intel/sof/sof-adl.ri, which
 * firmware(9) finds in the kext's Contents/Resources/firmware. The IPC3
 * layer (T5, sof_ipc.c) parses fw_ready; an IPC timeout or a DSP panic
 * queues the same task to reset the DSP and boot again.
 */

#define	SOF_FW_DEFAULT		"intel/sof/sof-adl.ri"
#define	SOF_FW_READY_WAIT_MS	1000

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/lock.h>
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

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/sound/pci/hda/hdac_reg.h>

#include "sof_regs.h"
#include "sof_var.h"

#define	SOF_VENDOR_INTEL	0x8086
#define	SOF_INTR_STORM_LIMIT	1000

static const struct sof_chip sof_chips[] = {
	{
		.device = 0x51c8,
		.desc = "Intel Alder Lake-P audio DSP",
		.cores = SOF_TGL_CORES,
		.init_core_mask = SOF_TGL_INIT_CORE_MASK,
		.host_cores_mask = SOF_TGL_HOST_CORES_MASK,
		.rom_init_timeout_us = SOF_TGL_ROM_INIT_TIMEOUT_US,
	},
};

/* For MODULE_PNP_INFO, so the kext's personality can be generated. */
static const struct sof_pnp {
	uint16_t	vendor;
	uint16_t	device;
	const char	*desc;
} sof_pnp[] = {
	{ SOF_VENDOR_INTEL, 0x51c8, "Intel Alder Lake-P audio DSP" },
};

static int	sof_probe(device_t);
static int	sof_attach(device_t);
static int	sof_detach(device_t);

static const struct sof_chip *
sof_find_chip(device_t dev)
{
	size_t i;

	if (pci_get_vendor(dev) != SOF_VENDOR_INTEL)
		return (NULL);
	for (i = 0; i < nitems(sof_chips); i++)
		if (sof_chips[i].device == pci_get_device(dev))
			return (&sof_chips[i]);
	return (NULL);
}

/*
 * The BIOS presents the controller as audio (0x0401) when the DSP is
 * enabled, and as plain HDA (0x0403) when it is not. Prog-if 0x80 on an
 * HDA class also means a DSP.
 */
static bool
sof_dsp_enabled(device_t dev)
{
	if (pci_get_class(dev) != PCIC_MULTIMEDIA)
		return (false);
	if (pci_get_subclass(dev) == PCIS_MULTIMEDIA_AUDIO)
		return (true);
	return (pci_get_subclass(dev) == PCIS_MULTIMEDIA_HDA &&
	    pci_get_progif(dev) == 0x80);
}

static int
sof_probe(device_t dev)
{
	const struct sof_chip *chip;

	chip = sof_find_chip(dev);
	if (chip == NULL || !sof_dsp_enabled(dev))
		return (ENXIO);
	device_set_desc(dev, chip->desc);
	return (BUS_PROBE_LOW_PRIORITY);
}

void
sof_intctl_update(struct sof_softc *sc, uint32_t mask, uint32_t val)
{
	uint32_t v;

	mtx_lock_spin(&sc->intr_mtx);
	v = hda_read4(sc, HDAC_INTCTL);
	hda_write4(sc, HDAC_INTCTL, (v & ~mask) | (val & mask));
	mtx_unlock_spin(&sc->intr_mtx);
}

/*
 * The filter claims the interrupt when the controller's global status is
 * set, masks GIE and leaves the work to the thread, which unmasks it.
 */
static int
sof_intr_filter(void *arg)
{
	struct sof_softc *sc = arg;
	uint32_t sts, v;

	sts = hda_read4(sc, HDAC_INTSTS);
	if (sts == 0xffffffff || (sts & HDAC_INTSTS_GIS) == 0) {
		sc->cnt_stray++;
		return (FILTER_STRAY);
	}
	mtx_lock_spin(&sc->intr_mtx);
	sc->cnt_intr++;
	v = hda_read4(sc, HDAC_INTCTL);
	hda_write4(sc, HDAC_INTCTL, v & ~HDAC_INTCTL_GIE);
	mtx_unlock_spin(&sc->intr_mtx);
	return (FILTER_SCHEDULE_THREAD);
}

static void
sof_intr_thread(void *arg)
{
	struct sof_softc *sc = arg;
	uint64_t handled;
	uint32_t adspis, adspis2, sts;
	int i;

	SOF_LOCK(sc);
	if (sc->detaching) {
		SOF_UNLOCK(sc);
		return;
	}
	handled = sc->cnt_ipc_ack + sc->cnt_ipc_rx + sc->cnt_cldma +
	    sc->cnt_sdw + sc->cnt_stream + sc->cnt_ctrl;
	sts = hda_read4(sc, HDAC_INTSTS);

	adspis = dsp_read4(sc, SOF_DSP_REG_ADSPIS);
	if (adspis != 0xffffffff) {
		if (adspis & SOF_DSP_ADSPIS_IPC)
			sof_dsp_ipc_irq(sc);
		if (adspis & SOF_DSP_ADSPIS_CL_DMA) {
			sc->cnt_cldma++;
			wakeup(&sc->cnt_cldma);
		}
	}

	/*
	 * SoundWire link interrupts come through ADSPIS2. The SoundWire bus
	 * (T9) registers sdw_intr and enables ADSPIC2.SNDW; until then the
	 * source stays masked.
	 */
	adspis2 = dsp_read4(sc, SOF_DSP_REG_ADSPIS2);
	if (adspis2 != 0xffffffff && (adspis2 & SOF_DSP_ADSPIS2_SNDW)) {
		sc->cnt_sdw++;
		if (sc->sdw_intr != NULL)
			sc->sdw_intr(sc->sdw_arg);
		else
			dsp_write4(sc, SOF_DSP_REG_ADSPIC2,
			    dsp_read4(sc, SOF_DSP_REG_ADSPIC2) &
			    ~SOF_DSP_ADSPIC2_SNDW);
	}

	/* Stream and controller status: no streams run yet (T4, T7). */
	if (sts != 0xffffffff) {
		for (i = 0; i < sc->nstreams; i++) {
			if ((sts & (1u << i)) == 0)
				continue;
			sc->cnt_stream++;
			hda_write1(sc, SOF_HDA_SD_BASE + i * SOF_HDA_SD_SIZE +
			    SOF_HDA_SD_STS, SOF_HDA_SD_STS_INT_MASK);
		}
		if (sts & HDAC_INTSTS_CIS) {
			sc->cnt_ctrl++;
			hda_write2(sc, HDAC_STATESTS,
			    HDAC_STATESTS_SDIWAKE_MASK);
			hda_write1(sc, HDAC_RIRBSTS,
			    HDAC_RIRBSTS_RINTFL | HDAC_RIRBSTS_RIRBOIS);
		}
	}

	/*
	 * A source this driver does not know about would raise the
	 * interrupt again as soon as GIE is back on. After
	 * SOF_INTR_STORM_LIMIT such rounds in a row, leave GIE off.
	 */
	if (sc->cnt_ipc_ack + sc->cnt_ipc_rx + sc->cnt_cldma + sc->cnt_sdw +
	    sc->cnt_stream + sc->cnt_ctrl == handled) {
		if (++sc->unhandled_run == SOF_INTR_STORM_LIMIT) {
			device_printf(sc->dev, "%d interrupts with nothing to "
			    "do (INTSTS 0x%08x ADSPIS 0x%08x ADSPIS2 0x%08x); "
			    "interrupts left off\n", SOF_INTR_STORM_LIMIT,
			    sts, adspis, adspis2);
			SOF_UNLOCK(sc);
			return;
		}
	} else
		sc->unhandled_run = 0;
	SOF_UNLOCK(sc);

	sof_intctl_update(sc, HDAC_INTCTL_GIE, HDAC_INTCTL_GIE);
}

static const char *
sof_core_state(uint32_t adspcs, uint32_t cm)
{
	if ((adspcs & SOF_DSP_ADSPCS_CPA(cm)) == 0)
		return ((adspcs & SOF_DSP_ADSPCS_SPA(cm)) ? "powering up" :
		    "off");
	if ((adspcs & SOF_DSP_ADSPCS_SPA(cm)) == 0)
		return ("powering down");
	if (adspcs & (SOF_DSP_ADSPCS_CRST(cm) | SOF_DSP_ADSPCS_CSTALL(cm)))
		return ("on, held in reset");
	return ("on, running");
}

static int
sof_sysctl_dsp_state(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	struct sbuf sb;
	uint32_t adspcs, status;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 128, req);
	SOF_LOCK(sc);
	if (sc->detaching) {
		SOF_UNLOCK(sc);
		sbuf_delete(&sb);
		return (ENXIO);
	}
	adspcs = dsp_read4(sc, SOF_DSP_REG_ADSPCS);
	sbuf_printf(&sb, "core0 %s (ADSPCS 0x%08x)",
	    sof_core_state(adspcs, 1), adspcs);
	/*
	 * SRAM window 0 is only read while core 0 has power. It reads all
	 * ones until the ROM runs.
	 */
	if (adspcs & SOF_DSP_ADSPCS_CPA(1)) {
		status = dsp_read4(sc, SOF_DSP_SRAM_ROM_STATUS);
		if (status == 0xffffffff)
			sbuf_printf(&sb, ", ROM status not readable");
		else
			sbuf_printf(&sb, ", ROM status 0x%08x (%s, %s, "
			    "wait %u)", status, sof_fsr_module_name(status),
			    sof_fsr_state_name(status),
			    (status & SOF_FSR_WAIT_STATE_MASK) >>
			    SOF_FSR_WAIT_STATE_SHIFT);
	}
	SOF_UNLOCK(sc);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

/* 1 = power core 0 up (held in reset and stalled), 0 = power it down. */
static int
sof_sysctl_core0_power(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	int error, val;

	SOF_LOCK(sc);
	val = (dsp_read4(sc, SOF_DSP_REG_ADSPCS) & SOF_DSP_ADSPCS_CPA(1)) ?
	    1 : 0;
	SOF_UNLOCK(sc);
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	SOF_LOCK(sc);
	if (sc->detaching)
		error = ENXIO;
	else if (val)
		error = sof_dsp_core_power_up(sc, 1);
	else
		error = sof_dsp_core_reset_power_down(sc, 1);
	SOF_UNLOCK(sc);
	return (error);
}

/*
 * Writing 1 runs the ROM handshake (sof_dsp_rom_init()) with code-loader
 * stream tag 1 and no image, logs the ROM status, and powers core 0 down
 * again. Reading returns the last ROM status seen.
 */
static int
sof_sysctl_rom_init(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	sbintime_t t0;
	uint32_t status, seq0;
	int error, val, us;

	val = (int)sc->rom_status_last;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	SOF_LOCK(sc);
	if (sc->detaching) {
		SOF_UNLOCK(sc);
		return (ENXIO);
	}
	seq0 = sc->ipc_ack_seq;
	t0 = sbinuptime();
	error = sof_dsp_rom_init(sc, 1, &status);
	us = (int)((sbinuptime() - t0) / SBT_1US);
	sc->rom_status_last = status;
	if (error == 0) {
		device_printf(sc->dev, "ROM init: status 0x%08x (%s, %s, "
		    "wait %u) after %d us, %u IPC interrupt(s)\n", status,
		    sof_fsr_module_name(status), sof_fsr_state_name(status),
		    (status & SOF_FSR_WAIT_STATE_MASK) >>
		    SOF_FSR_WAIT_STATE_SHIFT, us, sc->ipc_ack_seq - seq0);
		sof_dsp_ipc_int_enable(sc, false);
		error = sof_dsp_core_reset_power_down(sc,
		    sc->chip->host_cores_mask);
	}
	SOF_UNLOCK(sc);
	return (error);
}

static const char *
sof_fw_state_name(enum sof_fw_state st)
{
	switch (st) {
	case SOF_FW_NONE:	return ("not booted");
	case SOF_FW_BOOTING:	return ("booting");
	case SOF_FW_ENTERED:	return ("FW_ENTERED, no fw_ready");
	case SOF_FW_READY:	return ("fw_ready");
	case SOF_FW_FAILED:	return ("failed");
	}
	return ("?");
}

/*
 * Boot the firmware and wait briefly for fw_ready. The caller has set
 * fw_state to SOF_FW_BOOTING, which makes detach refuse (EBUSY) until this
 * returns: firmware(9) may wait for the kld lock, which kldunload holds.
 */
static void
sof_boot(struct sof_softc *sc)
{
	sbintime_t t0, end;
	int error, ms;

	/* Whatever the old firmware held is gone. */
	sx_xlock(&sc->pcm_sx);
	sof_pcm_reset(sc);
	sof_tplg_reset(sc);
	sx_xunlock(&sc->pcm_sx);
	error = sof_boot_firmware(sc);
	SOF_LOCK(sc);
	if (error == 0) {
		t0 = sbinuptime();
		end = t0 + SOF_FW_READY_WAIT_MS * SBT_1MS;
		while (sc->fw_state == SOF_FW_BOOTING &&
		    sbinuptime() < end && !sc->detaching)
			msleep_sbt(&sc->fw_state, &sc->mtx, 0, "sofready",
			    10 * SBT_1MS, 0, 0);
		ms = (int)((sbinuptime() - t0) / SBT_1MS);
		switch (sc->fw_state) {
		case SOF_FW_READY:
			device_printf(sc->dev, "firmware running, fw_ready "
			    "after %d ms\n", ms);
			break;
		case SOF_FW_FAILED:
			/* fw_ready was malformed or the ABI is wrong. */
			error = sc->fw_error;
			device_printf(sc->dev, "firmware refused (error %d), "
			    "DSP powered down\n", error);
			sof_dsp_ipc_int_enable(sc, false);
			sof_dsp_core_reset_power_down(sc,
			    sc->chip->host_cores_mask);
			break;
		default:
			sc->fw_state = SOF_FW_ENTERED;
			device_printf(sc->dev, "no fw_ready within %d ms\n",
			    SOF_FW_READY_WAIT_MS);
			break;
		}
	} else
		sc->fw_state = SOF_FW_FAILED;
	sc->fw_error = error;
	wakeup(&sc->fw_state);
	SOF_UNLOCK(sc);
	if (error == 0 && sc->fw_state == SOF_FW_READY) {
		sof_trace_start(sc);
		sof_tplg_boot(sc);
		sof_sdw_start(sc);
	}
}

/*
 * The boot task: the first boot after attach, and the recovery after an
 * IPC timeout or a DSP panic (boot_reset), which resets the DSP first.
 */
static void
sof_boot_task(void *arg, int pending __unused)
{
	struct sof_softc *sc = arg;

	if (sc->boot_reset)
		sof_sdw_stop(sc);
	SOF_LOCK(sc);
	if (sc->boot_reset) {
		sc->boot_reset = false;
		sof_trace_stop(sc);
		sof_dsp_ipc_int_enable(sc, false);
		(void)sof_dsp_core_reset_power_down(sc,
		    sc->chip->host_cores_mask);
	}
	SOF_UNLOCK(sc);
	sof_boot(sc);
}

static int
sof_sysctl_fw_state(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	char buf[96];

	SOF_LOCK(sc);
	if (sc->fw_state == SOF_FW_FAILED)
		snprintf(buf, sizeof(buf), "failed (error %d)", sc->fw_error);
	else
		strlcpy(buf, sof_fw_state_name(sc->fw_state), sizeof(buf));
	SOF_UNLOCK(sc);
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

/* Writing 1 powers core 0 down and boots the firmware again. */
static int
sof_sysctl_boot(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	int error, val;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	if (sc->detaching || sc->fw_state == SOF_FW_BOOTING)
		return (EBUSY);
	sof_sdw_stop(sc);
	SOF_LOCK(sc);
	if (sc->detaching || sc->fw_state == SOF_FW_BOOTING ||
	    sc->ipc_tx_busy) {
		SOF_UNLOCK(sc);
		return (EBUSY);
	}
	sof_trace_stop(sc);
	sof_dsp_ipc_int_enable(sc, false);
	error = sof_dsp_core_reset_power_down(sc, sc->chip->host_cores_mask);
	if (error != 0) {
		SOF_UNLOCK(sc);
		return (error);
	}
	sc->fw_state = SOF_FW_BOOTING;
	SOF_UNLOCK(sc);
	sof_boot(sc);
	return (sc->fw_error);
}

/* The firmware's version line, from fw_ready. */
static int
sof_sysctl_fw_version(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	char buf[96];

	SOF_LOCK(sc);
	if (sc->fw_ready.hdr.size != 0)
		sof_fw_version_string(&sc->fw_ready.version, buf, sizeof(buf));
	else
		strlcpy(buf, "none", sizeof(buf));
	SOF_UNLOCK(sc);
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

/* fw_ready in full: version, build, flags, mailboxes and windows. */
static int
sof_sysctl_fw_info(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	const struct sof_ipc_fw_ready *r = &sc->fw_ready;
	const struct sof_ipc_window_elem *e;
	static const char *const rname[SOF_IPC_REGION_COUNT] = {
		"downbox", "upbox", "trace", "debug", "stream", "regs",
		"exception",
	};
	struct sbuf sb;
	char buf[96];
	uint32_t i;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 1024, req);
	SOF_LOCK(sc);
	if (r->hdr.size == 0) {
		sbuf_printf(&sb, "no fw_ready yet");
		goto out;
	}
	sof_fw_version_string(&r->version, buf, sizeof(buf));
	sbuf_printf(&sb, "\n%s, build %u, %.12s %.10s, src hash 0x%08x, "
	    "flags 0x%jx", buf, r->version.build, r->version.date,
	    r->version.time, r->version.src_hash, (uintmax_t)r->flags);
	sbuf_printf(&sb, "\nfw_ready boxes: dsp 0x%x+0x%x, host 0x%x+0x%x",
	    r->dspbox_offset, r->dspbox_size, r->hostbox_offset,
	    r->hostbox_size);
	sbuf_printf(&sb, "\nextended data types 0x%x, %u windows:",
	    sc->fw_ext_types, sc->fw_window.num_windows);
	for (i = 0; i < sc->fw_window.num_windows &&
	    i < SOF_IPC_MAX_ELEMS; i++) {
		e = &sc->fw_window.window[i];
		sbuf_printf(&sb, "\n  %-9s window %u offset 0x%05x size "
		    "0x%05x flags 0x%x -> BAR4 0x%jx",
		    e->type < SOF_IPC_REGION_COUNT ? rname[e->type] : "?",
		    e->id, e->offset, e->size, e->flags,
		    (uintmax_t)(SOF_SRAM_WINDOW_OFFSET(e->id) + e->offset));
	}
	if (sc->xman_have & SOF_XMAN_VERSION) {
		sof_fw_version_string(&sc->xman_version, buf, sizeof(buf));
		sbuf_printf(&sb, "\nextended manifest: %s, debug ABI "
		    "0x%08x, IPC max %u, memory scan %u", buf,
		    sc->xman_dbg_abi, sc->xman_ipc_msg_size,
		    sc->xman_mem_scan);
	}
out:
	SOF_UNLOCK(sc);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

/*
 * The test message: a PM message carries a struct sof_ipc_pm_ctx (as
 * Linux's context IPCs do), anything else is a bare command header.
 */
static int
sof_ipc_test_one(struct sof_softc *sc, uint32_t cmd, int *fw_errorp)
{
	struct sof_ipc_pm_ctx ctx;
	uint8_t reply[SOF_IPC_MSG_MAX_SIZE];
	size_t len, rlen;

	memset(&ctx, 0, sizeof(ctx));
	ctx.hdr.cmd = cmd;
	len = (cmd & SOF_GLB_TYPE_MASK) == SOF_IPC_GLB_PM_MSG ?
	    sizeof(ctx) : sizeof(ctx.hdr);
	ctx.hdr.size = (uint32_t)len;
	rlen = sizeof(reply);
	return (sof_ipc_tx(sc, &ctx, len, reply, &rlen, fw_errorp));
}

/*
 * Write N: send the test message (dev.sof.N.ipc_test_cmd) N times and
 * report replies, firmware errors, timeouts and latency. Stops at the first
 * timeout, which reboots the firmware.
 */
static int
sof_sysctl_ipc_test(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	sbintime_t t0;
	uint64_t sum;
	int error, val, i, ok, fwerr, nfwerr, lastfw, tmo, other, us;
	int min, max;
	uint32_t cmd;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val < 1 || val > 1000000)
		return (EINVAL);
	cmd = sc->ipc_test_cmd;
	ok = nfwerr = tmo = other = lastfw = 0;
	min = INT_MAX;
	max = 0;
	sum = 0;
	error = 0;
	for (i = 0; i < val; i++) {
		t0 = sbinuptime();
		error = sof_ipc_test_one(sc, cmd, &fwerr);
		us = (int)((sbinuptime() - t0) / SBT_1US);
		if (error == 0 || error == EIO) {
			if (error == 0)
				ok++;
			else {
				nfwerr++;
				lastfw = fwerr;
			}
			sum += us;
			min = MIN(min, us);
			max = MAX(max, us);
			error = 0;
			continue;
		}
		if (error == ETIMEDOUT)
			tmo++;
		else
			other++;
		break;
	}
	SOF_LOCK(sc);
	snprintf(sc->ipc_test_result, sizeof(sc->ipc_test_result),
	    "0x%08x x%d: %d ok, %d firmware errors (last %d), %d timeouts, "
	    "%d other (%d); %d/%ju/%d us", cmd, val, ok, nfwerr, lastfw, tmo,
	    other, error, ok + nfwerr ? min : 0,
	    ok + nfwerr ? (uintmax_t)(sum / (ok + nfwerr)) : 0, max);
	device_printf(sc->dev, "ipc test %s\n", sc->ipc_test_result);
	SOF_UNLOCK(sc);
	return (error);
}

/*
 * Write 1: stall core 0 and send the test message, which then times out;
 * the timeout path logs it and reboots the firmware.
 */
static int
sof_sysctl_ipc_force_timeout(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	int error, val, fwerr;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	SOF_LOCK(sc);
	if (sc->detaching || sc->fw_state != SOF_FW_READY) {
		SOF_UNLOCK(sc);
		return (ENXIO);
	}
	device_printf(sc->dev, "stalling core 0 to force an IPC timeout\n");
	dsp_write4(sc, SOF_DSP_REG_ADSPCS, dsp_read4(sc, SOF_DSP_REG_ADSPCS) |
	    SOF_DSP_ADSPCS_CSTALL(1));
	SOF_UNLOCK(sc);
	error = sof_ipc_test_one(sc, sc->ipc_test_cmd, &fwerr);
	return (error == ETIMEDOUT ? 0 : (error == 0 ? EAGAIN : error));
}

/*
 * Write "cmd [word ...]" (numbers in C notation): send that message, the
 * size computed, and keep the reply's words in ipc_test_result. A
 * debugging aid for T6 and later.
 */
static int
sof_sysctl_ipc_send(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	uint32_t msg[SOF_IPC_MSG_MAX_SIZE / 4], reply[16];
	char buf[256], *p, *end;
	size_t n, rlen, i, off;
	int error, fwerr;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	memset(msg, 0, sizeof(msg));
	n = 1;	/* msg[0] is the size */
	for (p = buf; *p != '\0' && n < nitems(msg); n++) {
		while (*p == ' ' || *p == '\t' || *p == '\n')
			p++;
		if (*p == '\0')
			break;
		msg[n] = (uint32_t)strtoul(p, &end, 0);
		if (end == p)
			return (EINVAL);
		p = end;
	}
	if (n < 2)
		return (EINVAL);
	msg[0] = (uint32_t)(n * 4);
	rlen = sizeof(reply);
	memset(reply, 0, sizeof(reply));
	error = sof_ipc_tx(sc, msg, n * 4, reply, &rlen, &fwerr);
	SOF_LOCK(sc);
	off = snprintf(sc->ipc_test_result, sizeof(sc->ipc_test_result),
	    "0x%08x: error %d (firmware %d), reply", msg[1], error, fwerr);
	for (i = 0; i < rlen / 4 && off < sizeof(sc->ipc_test_result); i++)
		off += snprintf(sc->ipc_test_result + off,
		    sizeof(sc->ipc_test_result) - off, " %08x", reply[i]);
	SOF_UNLOCK(sc);
	return (error == EIO ? 0 : error);
}

/* Write 1: decode whatever the exception window holds. */
static int
sof_sysctl_oops(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	int error, val;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	SOF_LOCK(sc);
	if (sc->detaching ||
	    (dsp_read4(sc, SOF_DSP_REG_ADSPCS) & SOF_DSP_ADSPCS_CPA(1)) == 0)
		error = ENXIO;
	else
		sof_dsp_dump_oops(sc, sc->region_off[SOF_IPC_REGION_EXCEPTION]);
	SOF_UNLOCK(sc);
	return (error);
}

static int
sof_sysctl_regs(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	struct sbuf sb;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 512, req);
	SOF_LOCK(sc);
	if (sc->detaching) {
		SOF_UNLOCK(sc);
		sbuf_delete(&sb);
		return (ENXIO);
	}
	sbuf_printf(&sb, "\nGCAP 0x%04x GCTL 0x%08x STATESTS 0x%04x "
	    "INTCTL 0x%08x INTSTS 0x%08x D0I3C 0x%02x",
	    hda_read2(sc, HDAC_GCAP), hda_read4(sc, HDAC_GCTL),
	    hda_read2(sc, HDAC_STATESTS), hda_read4(sc, HDAC_INTCTL),
	    hda_read4(sc, HDAC_INTSTS), hda_read1(sc, SOF_HDA_VS_D0I3C));
	if (sc->pp_off != 0)
		sbuf_printf(&sb, "\nPPCTL 0x%08x PPSTS 0x%08x",
		    hda_read4(sc, sc->pp_off + SOF_HDA_PP_PPCTL),
		    hda_read4(sc, sc->pp_off + SOF_HDA_PP_PPSTS));
	sbuf_printf(&sb, "\nADSPCS 0x%08x ADSPIC 0x%08x ADSPIS 0x%08x "
	    "ADSPIC2 0x%08x ADSPIS2 0x%08x",
	    dsp_read4(sc, SOF_DSP_REG_ADSPCS), dsp_read4(sc, SOF_DSP_REG_ADSPIC),
	    dsp_read4(sc, SOF_DSP_REG_ADSPIS), dsp_read4(sc, SOF_DSP_REG_ADSPIC2),
	    dsp_read4(sc, SOF_DSP_REG_ADSPIS2));
	sbuf_printf(&sb, "\nHIPCTDR 0x%08x HIPCTDA 0x%08x HIPCTDD 0x%08x",
	    dsp_read4(sc, SOF_CNL_REG_HIPCTDR), dsp_read4(sc, SOF_CNL_REG_HIPCTDA),
	    dsp_read4(sc, SOF_CNL_REG_HIPCTDD));
	sbuf_printf(&sb, "\nHIPCIDR 0x%08x HIPCIDA 0x%08x HIPCIDD 0x%08x "
	    "HIPCCTL 0x%08x",
	    dsp_read4(sc, SOF_CNL_REG_HIPCIDR), dsp_read4(sc, SOF_CNL_REG_HIPCIDA),
	    dsp_read4(sc, SOF_CNL_REG_HIPCIDD), dsp_read4(sc, SOF_CNL_REG_HIPCCTL));
	if (dsp_read4(sc, SOF_DSP_REG_ADSPCS) & SOF_DSP_ADSPCS_CPA(1))
		sbuf_printf(&sb, "\nROM status 0x%08x ROM error 0x%08x",
		    dsp_read4(sc, SOF_DSP_SRAM_ROM_STATUS),
		    dsp_read4(sc, SOF_DSP_SRAM_ROM_ERROR));
	SOF_UNLOCK(sc);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

static void
sof_sysctl_init(struct sof_softc *sc)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *kids;

	ctx = &sc->sysctl_ctx;
	sysctl_ctx_init(ctx);
	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));

	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "dsp_state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_dsp_state, "A", "DSP core 0 power state");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "core0_power",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_core0_power, "I",
	    "DSP core 0 power (1 = up, held in reset; 0 = down)");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "rom_init",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_rom_init, "I",
	    "Write 1 to run the ROM handshake without an image; "
	    "reads the last ROM status");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "fw_state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_fw_state, "A", "Firmware state");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "boot",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_boot, "I", "Write 1 to boot the firmware again");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "fw_version",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_fw_version, "A", "Firmware version and ABI (fw_ready)");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "fw_info",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_fw_info, "A", "fw_ready, its windows and the manifest");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "ipc_timeout_ms", CTLFLAG_RW,
	    &sc->ipc_timeout_ms, 0, "IPC reply timeout");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "ipc_recover", CTLFLAG_RW,
	    &sc->ipc_recover, 0,
	    "Reboot the firmware after an IPC timeout or a DSP panic");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "ipc_test_cmd", CTLFLAG_RW,
	    &sc->ipc_test_cmd, 0, "Command word of the test message");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "ipc_test",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_ipc_test, "I", "Write N to send the test message N times");
	SYSCTL_ADD_STRING(ctx, kids, OID_AUTO, "ipc_test_result", CTLFLAG_RD,
	    sc->ipc_test_result, 0, "Result of the last ipc_test");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "ipc_force_timeout",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_ipc_force_timeout, "I",
	    "Write 1 to stall core 0 and time an IPC out");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "ipc_last_us", CTLFLAG_RD,
	    &sc->ipc_last_us, 0, "Round trip of the last IPC");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "ipc_max_us", CTLFLAG_RD,
	    &sc->ipc_max_us, 0, "Longest IPC round trip");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "ipc_tx", CTLFLAG_RD,
	    &sc->cnt_ipc_tx, 0, "IPC messages sent");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "ipc_timeouts", CTLFLAG_RD,
	    &sc->cnt_ipc_timeout, 0, "IPC timeouts");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "ipc_errors", CTLFLAG_RD,
	    &sc->cnt_ipc_error, 0, "IPC replies with an error");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "ipc_stray_replies", CTLFLAG_RD,
	    &sc->cnt_ipc_stray_reply, 0, "Replies with no message in flight");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "panics", CTLFLAG_RD,
	    &sc->cnt_panic, 0, "DSP panics");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "recoveries", CTLFLAG_RD,
	    &sc->cnt_recover, 0, "Firmware reboots after a timeout or panic");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "ipc_send",
	    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_ipc_send, "A",
	    "Write \"cmd [word ...]\" to send one message; see ipc_test_result");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "oops",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_oops, "I",
	    "Write 1 to print the FW status and the exception window decoded");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "dtrace", CTLFLAG_RW,
	    &sc->dtrace_enable, 0,
	    "DMA trace at the next boot (hw.sof.dtrace)");
	SYSCTL_ADD_BOOL(ctx, kids, OID_AUTO, "dtrace_running", CTLFLAG_RD,
	    &sc->dtrace_running, 0, "DMA trace running");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "dtrace_positions", CTLFLAG_RD,
	    &sc->cnt_trace, 0, "DMA trace position updates");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "dtrace_bytes", CTLFLAG_RD,
	    &sc->dtrace_written, 0, "DMA trace bytes written by the DSP");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "dtrace_lost", CTLFLAG_RD,
	    &sc->dtrace_lost, 0, "DMA trace bytes overwritten before read");
	SYSCTL_ADD_STRING(ctx, kids, OID_AUTO, "fw_name", CTLFLAG_RD,
	    sc->fw_name, 0, "Firmware image (hw.sof.fw_name)");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "regs",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_regs, "A", "Controller, DSP and IPC registers");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "debug", CTLFLAG_RW,
	    &sc->debug, 0, "Debug logging level");
	SYSCTL_ADD_U16(ctx, kids, OID_AUTO, "codec_mask", CTLFLAG_RD,
	    &sc->codec_mask, 0, "HDA codecs present after reset (STATESTS)");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "intr", CTLFLAG_RD,
	    &sc->cnt_intr, 0, "Interrupts claimed");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "intr_stray", CTLFLAG_RD,
	    &sc->cnt_stray, 0, "Interrupts not for this device");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "ipc_ack", CTLFLAG_RD,
	    &sc->cnt_ipc_ack, 0, "IPC replies from the DSP (HIPCIDA DONE)");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "ipc_rx", CTLFLAG_RD,
	    &sc->cnt_ipc_rx, 0, "IPC messages from the DSP (HIPCTDR BUSY)");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "intr_sdw", CTLFLAG_RD,
	    &sc->cnt_sdw, 0, "SoundWire interrupts");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "intr_stream", CTLFLAG_RD,
	    &sc->cnt_stream, 0, "Stream interrupts");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "ipc_last_reply", CTLFLAG_RD,
	    &sc->last_ida, 0, "Last HIPCIDA seen");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "ipc_last_msg", CTLFLAG_RD,
	    &sc->last_tdr, 0, "Last HIPCTDR seen");
}

static void
sof_release(struct sof_softc *sc)
{
	device_t dev = sc->dev;

	if (sc->irq_cookie != NULL) {
		bus_teardown_intr(dev, sc->irq_res, sc->irq_cookie);
		sc->irq_cookie = NULL;
	}
	if (sc->irq_res != NULL) {
		bus_release_resource(dev, SYS_RES_IRQ, sc->irq_rid,
		    sc->irq_res);
		sc->irq_res = NULL;
	}
	if (sc->msi) {
		pci_release_msi(dev);
		sc->msi = false;
	}
	if (sc->dsp_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, sc->dsp_rid,
		    sc->dsp_res);
		sc->dsp_res = NULL;
	}
	if (sc->hda_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, sc->hda_rid,
		    sc->hda_res);
		sc->hda_res = NULL;
	}
}

static int
sof_attach(device_t dev)
{
	struct sof_softc *sc = device_get_softc(dev);
	sbintime_t t0;
	uint32_t cs_off, cs_on, cs_down, rom, v;
	int boot, count, error, up_us;

	sc->dev = dev;
	sc->chip = sof_find_chip(dev);
	mtx_init(&sc->mtx, device_get_nameunit(dev), "sof", MTX_DEF);
	mtx_init(&sc->intr_mtx, device_get_nameunit(dev), "sof intctl",
	    MTX_SPIN);

	pci_enable_busmaster(dev);
	/* Clear TCSEL, as Linux does for some HDA codecs. */
	v = pci_read_config(dev, SOF_PCI_TCSEL, 1);
	pci_write_config(dev, SOF_PCI_TCSEL, v & ~SOF_PCI_TCSEL_MASK, 1);

	sc->hda_rid = PCIR_BAR(0);
	sc->hda_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->hda_rid, RF_ACTIVE);
	sc->dsp_rid = PCIR_BAR(4);
	sc->dsp_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->dsp_rid, RF_ACTIVE);
	if (sc->hda_res == NULL || sc->dsp_res == NULL) {
		device_printf(dev, "cannot map BAR%d\n",
		    sc->hda_res == NULL ? 0 : 4);
		error = ENXIO;
		goto fail;
	}
	if (rman_get_size(sc->dsp_res) < SOF_DSP_MBOX_UPLINK_OFFSET + 0x1000) {
		device_printf(dev, "BAR4 too small (%ju bytes)\n",
		    (uintmax_t)rman_get_size(sc->dsp_res));
		error = ENXIO;
		goto fail;
	}

	sc->gcap = hda_read2(sc, HDAC_GCAP);
	sc->nstreams = HDAC_GCAP_ISS(sc->gcap) + HDAC_GCAP_OSS(sc->gcap) +
	    HDAC_GCAP_BSS(sc->gcap);
	if (sc->nstreams > 30)
		sc->nstreams = 30;

	/* Nothing may interrupt before the handler is in place. */
	hda_write4(sc, HDAC_INTCTL, 0);

	count = 1;
	if (pci_msi_count(dev) >= 1 && pci_alloc_msi(dev, &count) == 0) {
		sc->msi = true;
		sc->irq_rid = 1;
	} else
		sc->irq_rid = 0;
	sc->irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &sc->irq_rid,
	    RF_ACTIVE | (sc->msi ? 0 : RF_SHAREABLE));
	if (sc->irq_res == NULL) {
		device_printf(dev, "cannot allocate the interrupt\n");
		error = ENXIO;
		goto fail;
	}
	error = bus_setup_intr(dev, sc->irq_res, INTR_TYPE_AV | INTR_MPSAFE,
	    sof_intr_filter, sof_intr_thread, sc, &sc->irq_cookie);
	if (error != 0) {
		device_printf(dev, "cannot set up the interrupt: %d\n", error);
		goto fail;
	}

	SOF_LOCK(sc);
	error = sof_hda_init_chip(sc);
	if (error != 0) {
		SOF_UNLOCK(sc);
		goto fail;
	}
	sof_hda_get_caps(sc);
	if (sc->pp_off == 0) {
		SOF_UNLOCK(sc);
		device_printf(dev, "no processing pipe capability: the DSP "
		    "is disabled\n");
		error = ENXIO;
		goto fail;
	}
	sof_hda_ppcap_enable(sc, true);
	sof_hda_ppcap_int_enable(sc, true);

	/* One power cycle of core 0, as a check; the core stays off. */
	cs_off = dsp_read4(sc, SOF_DSP_REG_ADSPCS);
	t0 = sbinuptime();
	error = sof_dsp_core_power_up(sc, sc->chip->init_core_mask);
	up_us = (int)((sbinuptime() - t0) / SBT_1US);
	cs_on = dsp_read4(sc, SOF_DSP_REG_ADSPCS);
	rom = error == 0 ? dsp_read4(sc, SOF_DSP_SRAM_ROM_STATUS) : 0;
	if (error == 0)
		error = sof_dsp_core_reset_power_down(sc,
		    sc->chip->init_core_mask);
	cs_down = dsp_read4(sc, SOF_DSP_REG_ADSPCS);
	SOF_UNLOCK(sc);

	device_printf(dev, "BAR0 %ju KB, BAR4 %ju KB, %s, GCAP 0x%04x "
	    "(%d in, %d out, %d bidir), codecs 0x%x\n",
	    (uintmax_t)rman_get_size(sc->hda_res) / 1024,
	    (uintmax_t)rman_get_size(sc->dsp_res) / 1024,
	    sc->msi ? "MSI" : "INTx", sc->gcap, HDAC_GCAP_ISS(sc->gcap),
	    HDAC_GCAP_OSS(sc->gcap), HDAC_GCAP_BSS(sc->gcap), sc->codec_mask);
	device_printf(dev, "capabilities: PP 0x%jx SPIB 0x%jx DRSM 0x%jx "
	    "GTS 0x%jx ML 0x%jx\n", (uintmax_t)sc->pp_off,
	    (uintmax_t)sc->spib_off, (uintmax_t)sc->drsm_off,
	    (uintmax_t)sc->gts_off, (uintmax_t)sc->ml_off);
	device_printf(dev, "core 0: ADSPCS 0x%08x, powered up in %d us "
	    "(0x%08x, ROM status 0x%08x), down again (0x%08x)%s\n",
	    cs_off, up_us, cs_on, rom, cs_down,
	    error != 0 ? ": FAILED" : "");
	if (error != 0)
		goto fail;

	sof_sysctl_init(sc);
	(void)sof_trace_attach(sc);
	sof_tplg_attach(sc);
	sof_pcm_attach(sc);
	sof_sdw_attach(sc);

	boot = 1;
	TUNABLE_INT_FETCH("hw.sof.boot_fw", &boot);
	strlcpy(sc->fw_name, SOF_FW_DEFAULT, sizeof(sc->fw_name));
	TUNABLE_STR_FETCH("hw.sof.fw_name", sc->fw_name, sizeof(sc->fw_name));
	sc->ipc_timeout_ms = SOF_IPC_TIMEOUT_MS;
	sc->ipc_recover = 1;
	sc->ipc_test_cmd = SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_CTX_SIZE;
	TASK_INIT(&sc->boot_task, 0, sof_boot_task, sc);
	if (boot) {
		sc->fw_state = SOF_FW_BOOTING;
		taskqueue_enqueue(taskqueue_thread, &sc->boot_task);
	}
	return (0);

fail:
	if (sc->irq_cookie != NULL && sc->hda_res != NULL)
		sof_intctl_update(sc, ~0u, 0);
	sof_release(sc);
	mtx_destroy(&sc->intr_mtx);
	mtx_destroy(&sc->mtx);
	return (error);
}

static int
sof_detach(device_t dev)
{
	struct sof_softc *sc = device_get_softc(dev);

	SOF_LOCK(sc);
	if (sc->fw_state == SOF_FW_BOOTING) {
		SOF_UNLOCK(sc);
		device_printf(dev, "firmware boot in progress, try again\n");
		return (EBUSY);
	}
	sc->detaching = true;
	sof_ipc_drain(sc);
	SOF_UNLOCK(sc);
	/* Waits for running handlers; they see `detaching' and return. */
	sysctl_ctx_free(&sc->sysctl_ctx);
	sof_trace_detach(sc);
	taskqueue_drain(taskqueue_thread, &sc->boot_task);
	(void)sof_sdw_detach(sc);
	sof_pcm_detach(sc);

	SOF_LOCK(sc);
	sof_trace_stop(sc);
	sof_dsp_ipc_int_enable(sc, false);
	dsp_write4(sc, SOF_DSP_REG_ADSPIC2, dsp_read4(sc, SOF_DSP_REG_ADSPIC2) &
	    ~SOF_DSP_ADSPIC2_SNDW);
	if (dsp_read4(sc, SOF_DSP_REG_ADSPCS) &
	    SOF_DSP_ADSPCS_SPA(sc->chip->host_cores_mask))
		sof_dsp_core_reset_power_down(sc, sc->chip->host_cores_mask);
	sof_hda_ppcap_int_enable(sc, false);
	sof_hda_ppcap_enable(sc, false);
	sof_hda_stop_chip(sc);
	SOF_UNLOCK(sc);

	/* The DSP is down: nothing writes into the trace buffer any more. */
	sof_trace_free(sc);
	sof_tplg_detach(sc);
	sof_release(sc);
	mtx_destroy(&sc->intr_mtx);
	mtx_destroy(&sc->mtx);
	return (0);
}

static device_method_t sof_methods[] = {
	DEVMETHOD(device_probe,		sof_probe),
	DEVMETHOD(device_attach,	sof_attach),
	DEVMETHOD(device_detach,	sof_detach),
	DEVMETHOD_END
};

static driver_t sof_driver = {
	"sof",
	sof_methods,
	sizeof(struct sof_softc),
};

DRIVER_MODULE(snd_sof, pci, sof_driver, NULL, NULL);
MODULE_DEPEND(snd_sof, firmware, 1, 1, 1);
MODULE_PNP_INFO("U16:vendor;U16:device;D:#", pci, snd_sof, sof_pnp,
    nitems(sof_pnp));
MODULE_VERSION(snd_sof, 1);
