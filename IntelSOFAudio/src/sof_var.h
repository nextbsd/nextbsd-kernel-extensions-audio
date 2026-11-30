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

#ifndef _SOF_VAR_H_
#define _SOF_VAR_H_

#include <sys/_task.h>

/*
 * The softc of sof(4), the Intel audio DSP driver (E39). One instance per
 * HD Audio controller in DSP mode.
 */

struct sof_chip {
	uint16_t	 device;
	const char	*desc;
	uint32_t	 cores;
	uint32_t	 init_core_mask;
	uint32_t	 host_cores_mask;
	uint32_t	 rom_init_timeout_us;
};

typedef void sof_sdw_intr_t(void *);

enum sof_fw_state {
	SOF_FW_NONE,		/* not booted */
	SOF_FW_BOOTING,		/* boot task running */
	SOF_FW_ENTERED,		/* ROM handed over to the base firmware */
	SOF_FW_READY,		/* fw_ready received (T5 parses it) */
	SOF_FW_FAILED,
};

struct sof_softc {
	device_t		 dev;
	const struct sof_chip	*chip;

	/*
	 * mtx serialises everything but the interrupt filter: register
	 * sequences, the power state and the sysctls. The filter only reads
	 * INTSTS and clears GIE, under intr_mtx (a spin lock), which is also
	 * taken by every other INTCTL update.
	 */
	struct mtx		 mtx;
	struct mtx		 intr_mtx;

	struct resource		*hda_res;	/* BAR0 */
	int			 hda_rid;
	struct resource		*dsp_res;	/* BAR4 */
	int			 dsp_rid;
	struct resource		*irq_res;
	int			 irq_rid;
	void			*irq_cookie;
	bool			 msi;

	/* Extended capabilities in BAR0; 0 when absent. */
	bus_size_t		 pp_off;
	bus_size_t		 spib_off;
	bus_size_t		 drsm_off;
	bus_size_t		 gts_off;
	bus_size_t		 ml_off;

	uint16_t		 gcap;
	uint16_t		 codec_mask;	/* STATESTS after reset */
	int			 nstreams;	/* ISS + OSS + BSS */

	uint32_t		 cores_on;	/* cores this driver powered up */

	/* Firmware (T4). */
	char			 fw_name[64];	/* firmware(9) image name */
	size_t			 fw_size;
	enum sof_fw_state	 fw_state;
	int			 fw_error;
	struct task		 boot_task;
	uint32_t		 fw_ready_msg;
	bool			 detaching;
	int			 debug;

	/* IPC: the last messages seen in each direction. */
	uint32_t		 ipc_ack_seq;	/* bumped by each HIPCIDA DONE */
	uint32_t		 last_ida;
	uint32_t		 last_idr;
	uint32_t		 last_tdr;
	uint32_t		 last_tdd;
	uint32_t		 rom_status_last;

	/* SoundWire interrupt hook (ADSPIS2.SNDW), registered by T9's bus. */
	sof_sdw_intr_t		*sdw_intr;
	void			*sdw_arg;

	/* Counters, exported read-only. */
	uint64_t		 cnt_intr;	/* filter claimed (GIS set) */
	uint64_t		 cnt_stray;	/* filter saw nothing */
	uint64_t		 cnt_ipc_ack;	/* HIPCIDA DONE */
	uint64_t		 cnt_ipc_rx;	/* HIPCTDR BUSY */
	uint64_t		 cnt_cldma;
	uint64_t		 cnt_sdw;
	uint64_t		 cnt_stream;
	uint64_t		 cnt_ctrl;
	int			 unhandled_run;	/* interrupts in a row with nothing to do */
};

#define	SOF_LOCK(sc)		mtx_lock(&(sc)->mtx)
#define	SOF_UNLOCK(sc)		mtx_unlock(&(sc)->mtx)
#define	SOF_LOCK_ASSERT(sc)	mtx_assert(&(sc)->mtx, MA_OWNED)

#define	hda_read1(sc, o)	bus_read_1((sc)->hda_res, (o))
#define	hda_read2(sc, o)	bus_read_2((sc)->hda_res, (o))
#define	hda_read4(sc, o)	bus_read_4((sc)->hda_res, (o))
#define	hda_write1(sc, o, v)	bus_write_1((sc)->hda_res, (o), (v))
#define	hda_write2(sc, o, v)	bus_write_2((sc)->hda_res, (o), (v))
#define	hda_write4(sc, o, v)	bus_write_4((sc)->hda_res, (o), (v))
#define	dsp_read4(sc, o)	bus_read_4((sc)->dsp_res, (o))
#define	dsp_write4(sc, o, v)	bus_write_4((sc)->dsp_res, (o), (v))

/* sof_hda.c: the controller and DSP sequences (derived from Linux SOF). */
int	sof_poll(struct sof_softc *, struct resource *, bus_size_t, uint32_t,
	    uint32_t, int, uint32_t *);
int	sof_hda_init_chip(struct sof_softc *);
void	sof_hda_stop_chip(struct sof_softc *);
void	sof_hda_get_caps(struct sof_softc *);
void	sof_hda_ppcap_enable(struct sof_softc *, bool);
void	sof_hda_ppcap_int_enable(struct sof_softc *, bool);
int	sof_dsp_core_power_up(struct sof_softc *, uint32_t);
int	sof_dsp_core_power_down(struct sof_softc *, uint32_t);
int	sof_dsp_core_run(struct sof_softc *, uint32_t);
int	sof_dsp_core_reset_power_down(struct sof_softc *, uint32_t);
bool	sof_dsp_core_is_enabled(struct sof_softc *, uint32_t);
void	sof_dsp_ipc_int_enable(struct sof_softc *, bool);
void	sof_dsp_ipc_irq(struct sof_softc *);
int	sof_dsp_rom_init(struct sof_softc *, int, uint32_t *);
const char *sof_fsr_state_name(uint32_t);
const char *sof_fsr_module_name(uint32_t);

/* sof_loader.c: firmware boot through the code-loader stream. */
int	sof_boot_firmware(struct sof_softc *);
const char *sof_rom_error_name(uint32_t);

/* sof_pci.c */
void	sof_intctl_update(struct sof_softc *, uint32_t, uint32_t);

#endif /* _SOF_VAR_H_ */
