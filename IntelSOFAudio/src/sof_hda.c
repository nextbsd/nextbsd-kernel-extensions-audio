/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2017-2018 Intel Corporation
 *
 * Authors: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *	    Ranjani Sridharan <ranjani.sridharan@linux.intel.com>
 *	    Rander Wang <rander.wang@intel.com>
 *          Keyon Jie <yang.jie@linux.intel.com>
 *
 * Modified for NextBSD, 2026: the HD Audio controller reset and capability
 * walk (Linux sound/soc/sof/intel/hda-ctrl.c), DSP core power, reset and
 * run (hda-dsp.c), the Cannon Lake IPC doorbell acknowledgement (cnl.c) and
 * the ROM init handshake (cl_dsp_init() in hda-loader.c), all dual
 * GPL-2.0-only OR BSD-3-Clause and used here under BSD-3-Clause. Rewritten
 * for FreeBSD bus_space(9) and msleep(9); the Linux snd_hdac_* core (GPL)
 * is not used.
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
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include <dev/pci/pcivar.h>
#include <dev/sound/pci/hda/hdac_reg.h>

#include "sof_regs.h"
#include "sof_var.h"

/*
 * Poll a 32-bit register until (value & mask) == want, sleeping
 * SOF_DSP_REG_POLL_INTERVAL_US between reads, for at most timeout_us.
 * The softc lock is held on entry and dropped while sleeping.
 */
int
sof_poll(struct sof_softc *sc, struct resource *res, bus_size_t off,
    uint32_t mask, uint32_t want, int timeout_us, uint32_t *valp)
{
	sbintime_t end;
	uint32_t v;

	SOF_LOCK_ASSERT(sc);
	end = sbinuptime() + (sbintime_t)timeout_us * SBT_1US;
	for (;;) {
		v = bus_read_4(res, off);
		if ((v & mask) == want)
			break;
		if (sbinuptime() >= end) {
			if (valp != NULL)
				*valp = v;
			return (ETIMEDOUT);
		}
		msleep_sbt(sc, &sc->mtx, 0, "sofpoll",
		    SOF_DSP_REG_POLL_INTERVAL_US * SBT_1US, 0, 0);
	}
	if (valp != NULL)
		*valp = v;
	return (0);
}

static void
sof_dsp_update4(struct sof_softc *sc, bus_size_t off, uint32_t mask,
    uint32_t val)
{
	uint32_t v;

	v = dsp_read4(sc, off);
	dsp_write4(sc, off, (v & ~mask) | (val & mask));
}

static void
sof_hda_misc_clock_gating(struct sof_softc *sc, bool enable)
{
	uint32_t v;

	v = pci_read_config(sc->dev, SOF_PCI_CGCTL, 4);
	if (enable)
		v |= SOF_PCI_CGCTL_MISCBDCGE;
	else
		v &= ~SOF_PCI_CGCTL_MISCBDCGE;
	pci_write_config(sc->dev, SOF_PCI_CGCTL, v, 4);
}

/* Enter (reset = true) or leave the controller reset (GCTL.CRST). */
static int
sof_hda_link_reset(struct sof_softc *sc, bool reset)
{
	uint32_t gctl, want;
	int error;

	want = reset ? 0 : HDAC_GCTL_CRST;
	gctl = hda_read4(sc, HDAC_GCTL);
	hda_write4(sc, HDAC_GCTL, (gctl & ~HDAC_GCTL_CRST) | want);
	error = sof_poll(sc, sc->hda_res, HDAC_GCTL, HDAC_GCTL_CRST, want,
	    SOF_HDA_CTRL_RESET_TIMEOUT_US, &gctl);
	if (error != 0)
		device_printf(sc->dev, "failed to %s the HDA controller, "
		    "GCTL 0x%08x\n", reset ? "reset" : "start", gctl);
	return (error);
}

static void
sof_hda_clear_stream_status(struct sof_softc *sc)
{
	int i;

	for (i = 0; i < sc->nstreams; i++)
		hda_write1(sc, SOF_HDA_SD_BASE + i * SOF_HDA_SD_SIZE +
		    SOF_HDA_SD_STS, SOF_HDA_SD_STS_INT_MASK);
}

/*
 * Bring the controller out of reset with its interrupt status clear and the
 * controller and global interrupts enabled (hda_dsp_ctrl_init_chip()). No
 * CORB/RIRB setup: in DSP mode the codecs are on SoundWire, and the HDMI
 * codec is a phase 2 job (T17).
 */
int
sof_hda_init_chip(struct sof_softc *sc)
{
	uint32_t gctl;
	int error;

	SOF_LOCK_ASSERT(sc);
	sof_hda_misc_clock_gating(sc, false);

	/* Clear the wake status if the controller is out of reset. */
	gctl = hda_read4(sc, HDAC_GCTL);
	if (gctl & HDAC_GCTL_CRST)
		hda_write2(sc, HDAC_STATESTS, HDAC_STATESTS_SDIWAKE_MASK);

	error = sof_hda_link_reset(sc, true);
	if (error != 0)
		goto out;
	DELAY(1000);
	error = sof_hda_link_reset(sc, false);
	if (error != 0)
		goto out;
	/* Codecs need up to 521 us to signal after reset; wait a bit more. */
	DELAY(1200);

	sc->codec_mask = hda_read2(sc, HDAC_STATESTS) &
	    HDAC_STATESTS_SDIWAKE_MASK;

	sof_hda_clear_stream_status(sc);
	hda_write2(sc, HDAC_STATESTS, sc->codec_mask);
	hda_write1(sc, HDAC_RIRBSTS, HDAC_RIRBSTS_RINTFL | HDAC_RIRBSTS_RIRBOIS);
	hda_write4(sc, HDAC_INTSTS, HDAC_INTSTS_CIS | HDAC_INTSTS_SIS_MASK);

	sof_intctl_update(sc, HDAC_INTCTL_CIE | HDAC_INTCTL_GIE,
	    HDAC_INTCTL_CIE | HDAC_INTCTL_GIE);
out:
	sof_hda_misc_clock_gating(sc, true);
	return (error);
}

/* Quiesce the controller: no interrupts, status cleared. */
void
sof_hda_stop_chip(struct sof_softc *sc)
{
	SOF_LOCK_ASSERT(sc);
	sof_intctl_update(sc, ~0u, 0);
	sof_hda_clear_stream_status(sc);
	hda_write2(sc, HDAC_STATESTS, HDAC_STATESTS_SDIWAKE_MASK);
	hda_write1(sc, HDAC_RIRBSTS, HDAC_RIRBSTS_RINTFL | HDAC_RIRBSTS_RIRBOIS);
	hda_write4(sc, HDAC_INTSTS, HDAC_INTSTS_CIS | HDAC_INTSTS_SIS_MASK);
}

/* Walk the extended capability list (hda_dsp_ctrl_get_caps()). */
void
sof_hda_get_caps(struct sof_softc *sc)
{
	bus_size_t size;
	uint32_t cap, off;
	int count;

	size = rman_get_size(sc->hda_res);
	off = hda_read4(sc, SOF_HDA_LLCH) & SOF_HDA_CAP_NEXT_MASK;
	for (count = 0; off != 0 && count <= SOF_HDA_MAX_CAPS; count++) {
		if (off + 4 > size) {
			device_printf(sc->dev, "capability offset 0x%x "
			    "outside BAR0\n", off);
			break;
		}
		cap = hda_read4(sc, off);
		if (cap == 0xffffffff)
			break;
		switch ((cap & SOF_HDA_CAP_ID_MASK) >> SOF_HDA_CAP_ID_SHIFT) {
		case SOF_HDA_PP_CAP_ID:
			sc->pp_off = off;
			break;
		case SOF_HDA_SPIB_CAP_ID:
			sc->spib_off = off;
			break;
		case SOF_HDA_DRSM_CAP_ID:
			sc->drsm_off = off;
			break;
		case SOF_HDA_GTS_CAP_ID:
			sc->gts_off = off;
			break;
		case SOF_HDA_ML_CAP_ID:
			sc->ml_off = off;
			break;
		default:
			if (sc->debug > 0)
				device_printf(sc->dev, "capability %u at "
				    "0x%x\n", (cap & SOF_HDA_CAP_ID_MASK) >>
				    SOF_HDA_CAP_ID_SHIFT, off);
			break;
		}
		off = cap & SOF_HDA_CAP_NEXT_MASK;
	}
}

static void
sof_hda_ppctl_update(struct sof_softc *sc, uint32_t mask, uint32_t val)
{
	uint32_t v;

	v = hda_read4(sc, sc->pp_off + SOF_HDA_PP_PPCTL);
	hda_write4(sc, sc->pp_off + SOF_HDA_PP_PPCTL, (v & ~mask) | val);
}

void
sof_hda_ppcap_enable(struct sof_softc *sc, bool enable)
{
	sof_hda_ppctl_update(sc, SOF_HDA_PPCTL_GPROCEN,
	    enable ? SOF_HDA_PPCTL_GPROCEN : 0);
}

void
sof_hda_ppcap_int_enable(struct sof_softc *sc, bool enable)
{
	sof_hda_ppctl_update(sc, SOF_HDA_PPCTL_PIE,
	    enable ? SOF_HDA_PPCTL_PIE : 0);
}

/*
 * DSP cores (hda-dsp.c). ADSPCS has one bit per core in each of four
 * fields: CRST (reset), CSTALL, SPA (power requested), CPA (power active).
 */

static int
sof_dsp_core_reset_enter(struct sof_softc *sc, uint32_t cm)
{
	uint32_t v;
	int error;

	sof_dsp_update4(sc, SOF_DSP_REG_ADSPCS, SOF_DSP_ADSPCS_CRST(cm),
	    SOF_DSP_ADSPCS_CRST(cm));
	error = sof_poll(sc, sc->dsp_res, SOF_DSP_REG_ADSPCS,
	    SOF_DSP_ADSPCS_CRST(cm), SOF_DSP_ADSPCS_CRST(cm),
	    SOF_DSP_RESET_TIMEOUT_US, &v);
	if (error != 0)
		device_printf(sc->dev, "core mask 0x%x: reset enter failed, "
		    "ADSPCS 0x%08x\n", cm, v);
	return (error);
}

static int
sof_dsp_core_reset_leave(struct sof_softc *sc, uint32_t cm)
{
	uint32_t v;
	int error;

	sof_dsp_update4(sc, SOF_DSP_REG_ADSPCS, SOF_DSP_ADSPCS_CRST(cm), 0);
	error = sof_poll(sc, sc->dsp_res, SOF_DSP_REG_ADSPCS,
	    SOF_DSP_ADSPCS_CRST(cm), 0, SOF_DSP_RESET_TIMEOUT_US, &v);
	if (error != 0)
		device_printf(sc->dev, "core mask 0x%x: reset leave failed, "
		    "ADSPCS 0x%08x\n", cm, v);
	return (error);
}

static int
sof_dsp_core_stall_reset(struct sof_softc *sc, uint32_t cm)
{
	sof_dsp_update4(sc, SOF_DSP_REG_ADSPCS, SOF_DSP_ADSPCS_CSTALL(cm),
	    SOF_DSP_ADSPCS_CSTALL(cm));
	return (sof_dsp_core_reset_enter(sc, cm));
}

bool
sof_dsp_core_is_enabled(struct sof_softc *sc, uint32_t cm)
{
	uint32_t v;

	v = dsp_read4(sc, SOF_DSP_REG_ADSPCS);
	return ((v & SOF_DSP_ADSPCS_CPA(cm)) == SOF_DSP_ADSPCS_CPA(cm) &&
	    (v & SOF_DSP_ADSPCS_SPA(cm)) == SOF_DSP_ADSPCS_SPA(cm) &&
	    (v & SOF_DSP_ADSPCS_CRST(cm)) == 0 &&
	    (v & SOF_DSP_ADSPCS_CSTALL(cm)) == 0);
}

/* Power up the cores in cm; they come up held in reset and stalled. */
int
sof_dsp_core_power_up(struct sof_softc *sc, uint32_t cm)
{
	uint32_t v;
	int error;

	SOF_LOCK_ASSERT(sc);
	cm &= sc->chip->host_cores_mask;
	if (cm == 0)
		return (0);
	sof_dsp_update4(sc, SOF_DSP_REG_ADSPCS, SOF_DSP_ADSPCS_SPA(cm),
	    SOF_DSP_ADSPCS_SPA(cm));
	error = sof_poll(sc, sc->dsp_res, SOF_DSP_REG_ADSPCS,
	    SOF_DSP_ADSPCS_CPA(cm), SOF_DSP_ADSPCS_CPA(cm),
	    SOF_DSP_RESET_TIMEOUT_US, &v);
	if (error != 0) {
		device_printf(sc->dev, "core mask 0x%x: power up failed, "
		    "ADSPCS 0x%08x\n", cm, v);
		return (error);
	}
	sc->cores_on |= cm;
	return (0);
}

int
sof_dsp_core_power_down(struct sof_softc *sc, uint32_t cm)
{
	uint32_t v;
	int error;

	SOF_LOCK_ASSERT(sc);
	sof_dsp_update4(sc, SOF_DSP_REG_ADSPCS, SOF_DSP_ADSPCS_SPA(cm), 0);
	error = sof_poll(sc, sc->dsp_res, SOF_DSP_REG_ADSPCS,
	    SOF_DSP_ADSPCS_CPA(cm), 0, SOF_DSP_PD_TIMEOUT_US, &v);
	if (error != 0)
		device_printf(sc->dev, "core mask 0x%x: power down failed, "
		    "ADSPCS 0x%08x\n", cm, v);
	else
		sc->cores_on &= ~cm;
	return (error);
}

/* Take the cores out of reset and unstall them. */
int
sof_dsp_core_run(struct sof_softc *sc, uint32_t cm)
{
	int error;

	SOF_LOCK_ASSERT(sc);
	error = sof_dsp_core_reset_leave(sc, cm);
	if (error != 0)
		return (error);
	sof_dsp_update4(sc, SOF_DSP_REG_ADSPCS, SOF_DSP_ADSPCS_CSTALL(cm), 0);
	if (!sof_dsp_core_is_enabled(sc, cm)) {
		sof_dsp_core_stall_reset(sc, cm);
		device_printf(sc->dev, "core mask 0x%x: start failed, "
		    "ADSPCS 0x%08x\n", cm, dsp_read4(sc, SOF_DSP_REG_ADSPCS));
		return (EIO);
	}
	return (0);
}

/* Stall, reset and power down the cores in cm. */
int
sof_dsp_core_reset_power_down(struct sof_softc *sc, uint32_t cm)
{
	int error;

	SOF_LOCK_ASSERT(sc);
	cm &= sc->chip->host_cores_mask;
	if (cm == 0)
		return (0);
	error = sof_dsp_core_stall_reset(sc, cm);
	if (error != 0)
		return (error);
	error = sof_dsp_core_power_down(sc, cm);
	if (error != 0)
		return (error);
	if ((dsp_read4(sc, SOF_DSP_REG_ADSPCS) & SOF_DSP_ADSPCS_CPA(cm)) != 0)
		return (EIO);
	return (0);
}

/* IPC DONE and BUSY interrupts, and the IPC bit in ADSPIC. */
void
sof_dsp_ipc_int_enable(struct sof_softc *sc, bool enable)
{
	uint32_t m;

	m = SOF_CNL_HIPCCTL_DONE | SOF_CNL_HIPCCTL_BUSY;
	if (enable) {
		sof_dsp_update4(sc, SOF_CNL_REG_HIPCCTL, m, m);
		sof_dsp_update4(sc, SOF_DSP_REG_ADSPIC, SOF_DSP_ADSPIC_IPC,
		    SOF_DSP_ADSPIC_IPC);
	} else {
		sof_dsp_update4(sc, SOF_DSP_REG_ADSPIC, SOF_DSP_ADSPIC_IPC, 0);
		sof_dsp_update4(sc, SOF_CNL_REG_HIPCCTL, m, 0);
	}
}

/*
 * The IPC half of the interrupt thread (cnl_ipc_irq_thread()). There is no
 * IPC protocol yet (T5), so a reply is only recorded and a DSP-initiated
 * message only logged; both are acknowledged so the DSP can go on.
 */
void
sof_dsp_ipc_irq(struct sof_softc *sc)
{
	uint32_t ida, idr, tdr, tdd;

	SOF_LOCK_ASSERT(sc);
	ida = dsp_read4(sc, SOF_CNL_REG_HIPCIDA);
	tdr = dsp_read4(sc, SOF_CNL_REG_HIPCTDR);
	tdd = dsp_read4(sc, SOF_CNL_REG_HIPCTDD);
	idr = dsp_read4(sc, SOF_CNL_REG_HIPCIDR);

	if (ida & SOF_CNL_HIPCIDA_DONE) {
		/* The DSP took our message; mask DONE, ack, unmask. */
		sof_dsp_update4(sc, SOF_CNL_REG_HIPCCTL, SOF_CNL_HIPCCTL_DONE, 0);
		sc->last_ida = ida;
		sc->last_idr = idr;
		sc->cnt_ipc_ack++;
		if (sc->debug > 0)
			device_printf(sc->dev, "ipc: reply 0x%08x to 0x%08x\n",
			    ida & SOF_CNL_HIPCIDA_MSG_MASK,
			    idr & SOF_CNL_HIPCIDR_MSG_MASK);
		dsp_write4(sc, SOF_CNL_REG_HIPCIDA, ida | SOF_CNL_HIPCIDA_DONE);
		sof_dsp_update4(sc, SOF_CNL_REG_HIPCCTL, SOF_CNL_HIPCCTL_DONE,
		    SOF_CNL_HIPCCTL_DONE);
		sc->ipc_ack_seq++;
		wakeup(&sc->ipc_ack_seq);
	}

	if (tdr & SOF_CNL_HIPCTDR_BUSY) {
		/* A message from the DSP: clear BUSY, then set DONE. */
		sc->last_tdr = tdr;
		sc->last_tdd = tdd;
		sc->cnt_ipc_rx++;
		if (sc->debug > 0)
			device_printf(sc->dev, "ipc: message 0x%08x ext "
			    "0x%08x\n", tdr & SOF_CNL_HIPCTDR_MSG_MASK,
			    tdd & SOF_CNL_HIPCTDD_MSG_MASK);
		if ((tdr & SOF_CNL_HIPCTDR_MSG_MASK & SOF_IPC_GLB_TYPE_MASK) ==
		    SOF_IPC_FW_READY &&
		    sc->fw_state == SOF_FW_BOOTING) {
			sc->fw_ready_msg = tdr;
			sc->fw_state = SOF_FW_READY;
			wakeup(&sc->fw_state);
		}
		dsp_write4(sc, SOF_CNL_REG_HIPCTDR, tdr | SOF_CNL_HIPCTDR_BUSY);
		sof_dsp_update4(sc, SOF_CNL_REG_HIPCTDA, SOF_CNL_HIPCTDA_DONE,
		    SOF_CNL_HIPCTDA_DONE);
	}
}

/*
 * The ROM handshake (cl_dsp_init(), steps 1-7, cold boot): power up the
 * host-managed cores, post ROM_CONTROL with PURGE_FW and the code-loader
 * stream tag, run the init core, wait for the ROM to acknowledge the IPC,
 * then wait for ROM status INIT_DONE. The ROM then waits for the image on
 * the code-loader stream (T4).
 *
 * Unlike Linux, the IPC interrupt is enabled before ROM_CONTROL is posted,
 * so the ROM's acknowledgement arrives through the interrupt thread, which
 * proves the interrupt path; if it does not arrive, the DONE bit is polled
 * as Linux does and the missing interrupt is reported.
 *
 * On failure the cores are reset and powered down. On success core 0 is
 * left running in the ROM; the caller powers it down or loads firmware.
 */
int
sof_dsp_rom_init(struct sof_softc *sc, int stream_tag, uint32_t *statusp)
{
	const struct sof_chip *chip = sc->chip;
	sbintime_t end;
	uint32_t hdr, ida, seq, status;
	int error;

	SOF_LOCK_ASSERT(sc);
	*statusp = 0;

	/* Step 1: power up the host-managed cores. */
	error = sof_dsp_core_power_up(sc, chip->host_cores_mask);
	if (error != 0)
		goto fail;

	/* IPC interrupts on, so the ROM's DONE raises one. */
	sof_dsp_ipc_int_enable(sc, true);

	/* Step 2: ROM_CONTROL. */
	hdr = SOF_CNL_HIPCIDR_BUSY | SOF_DSP_ROM_IPC_CONTROL |
	    SOF_DSP_ROM_IPC_PURGE_FW |
	    ((uint32_t)(stream_tag - 1) << SOF_DSP_ROM_IPC_STREAM_SHIFT);
	seq = sc->ipc_ack_seq;
	dsp_write4(sc, SOF_CNL_REG_HIPCIDR, hdr);

	/* Step 3: run the init core. */
	error = sof_dsp_core_run(sc, chip->init_core_mask);
	if (error != 0)
		goto fail;

	/* Step 4: wait for the ROM's DONE, through the interrupt thread. */
	end = sbinuptime() + (sbintime_t)SOF_DSP_INIT_TIMEOUT_US * SBT_1US;
	while (sc->ipc_ack_seq == seq && sbinuptime() < end)
		msleep_sbt(&sc->ipc_ack_seq, &sc->mtx, 0, "sofrom",
		    SOF_DSP_REG_POLL_INTERVAL_US * SBT_1US, 0, 0);
	if (sc->ipc_ack_seq == seq) {
		ida = dsp_read4(sc, SOF_CNL_REG_HIPCIDA);
		if ((ida & SOF_CNL_HIPCIDA_DONE) == 0) {
			device_printf(sc->dev, "ROM did not acknowledge "
			    "ROM_CONTROL, HIPCIDA 0x%08x\n", ida);
			error = ETIMEDOUT;
			goto fail;
		}
		device_printf(sc->dev, "ROM acknowledged ROM_CONTROL but no "
		    "interrupt arrived\n");
		dsp_write4(sc, SOF_CNL_REG_HIPCIDA, ida | SOF_CNL_HIPCIDA_DONE);
	}

	/* Step 5: power down cores no longer needed (none on cAVS 2.5). */
	error = sof_dsp_core_reset_power_down(sc,
	    chip->host_cores_mask & ~chip->init_core_mask);
	if (error != 0)
		goto fail;

	/* Step 7: wait for ROM init. */
	error = sof_poll(sc, sc->dsp_res, SOF_DSP_SRAM_ROM_STATUS,
	    SOF_FSR_STATE_MASK, SOF_FSR_STATE_INIT_DONE,
	    chip->rom_init_timeout_us, &status);
	*statusp = status;
	if (error != 0) {
		device_printf(sc->dev, "ROM init timed out, ROM status "
		    "0x%08x (%s, %s), ROM error 0x%08x\n", status,
		    sof_fsr_module_name(status), sof_fsr_state_name(status),
		    dsp_read4(sc, SOF_DSP_SRAM_ROM_ERROR));
		goto fail;
	}
	return (0);

fail:
	sof_dsp_ipc_int_enable(sc, false);
	sof_dsp_core_reset_power_down(sc, chip->host_cores_mask);
	return (error);
}

const char *
sof_fsr_module_name(uint32_t status)
{
	switch ((status & SOF_FSR_MODULE_MASK) >> SOF_FSR_MODULE_SHIFT) {
	case 0x0:	return ("ROM");
	case 0x1:	return ("ROM_BYP");
	case 0x2:	return ("BASE_FW");
	case 0x3:	return ("LP_BOOT");
	case 0x4:	return ("BRNGUP");
	case 0x5:	return ("ROM_EXT");
	default:	return ("unknown module");
	}
}

/* State names for the ROM module, the one this driver meets first. */
const char *
sof_fsr_state_name(uint32_t status)
{
	switch (status & SOF_FSR_STATE_MASK) {
	case 0x00:	return ("INIT");
	case 0x01:	return ("INIT_DONE");
	case 0x02:	return ("CSE_MANIFEST_LOADED");
	case 0x03:	return ("FW_MANIFEST_LOADED");
	case 0x04:	return ("FW_FW_LOADED");
	case 0x05:	return ("FW_ENTERED");
	case 0x06:	return ("VERIFY_FEATURE_MASK");
	case 0x07:	return ("GET_LOAD_OFFSET");
	case 0x08:	return ("FETCH_ROM_EXT");
	case 0x09:	return ("FETCH_ROM_EXT_DONE");
	case 0x10:	return ("CSE_IMR_REQUEST");
	case 0x11:	return ("CSE_IMR_GRANTED");
	case 0x12:	return ("CSE_VALIDATE_IMAGE_REQUEST");
	case 0x13:	return ("CSE_IMAGE_VALIDATED");
	case 0x20:	return ("CSE_IPC_IFACE_INIT");
	case 0x21:	return ("CSE_IPC_RESET_PHASE_1");
	case 0x22:	return ("CSE_IPC_OPERATIONAL_ENTRY");
	case 0x23:	return ("CSE_IPC_OPERATIONAL");
	case 0x24:	return ("CSE_IPC_DOWN");
	default:	return ("unknown state");
	}
}
