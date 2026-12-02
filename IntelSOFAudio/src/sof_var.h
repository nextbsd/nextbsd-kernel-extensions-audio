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
#include <sys/_lock.h>
#include <sys/_sx.h>
#include <sys/sysctl.h>

#include "sof_ipc3.h"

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
	SOF_FW_READY,		/* fw_ready received and accepted */
	SOF_FW_FAILED,
};

/* A DMA buffer: one physically contiguous segment. */
struct sof_dma {
	bus_dma_tag_t	 tag;
	bus_dmamap_t	 map;
	void		*vaddr;
	bus_addr_t	 paddr;
	bus_size_t	 size;
};

/* A host stream (T7). */
#define	SOF_PCM_SLOTS		4

struct sof_pcm {
	bool			 open;		/* buffers allocated */
	bool			 prepared;	/* descriptor set, PCM_PARAMS sent */
	bool			 running;
	bool			 paused;
	uint32_t		 tidx;		/* PCM index in the topology */
	uint32_t		 dir;		/* SOF_IPC_STREAM_* */
	uint32_t		 comp_id;	/* the host component */
	int			 index;		/* HDA stream descriptor */
	int			 tag;
	struct sof_dma		 buf;
	struct sof_dma		 bdl;
	uint32_t		 bufsize;
	uint32_t		 period_bytes;
	uint32_t		 frame_bytes;
	uint32_t		 rate;
	uint32_t		 channels;
	uint32_t		 frame_fmt;
	uint32_t		 posn_offset;	/* in the stream window */
	/* From the position messages. */
	uint64_t		 nposn;
	uint64_t		 bytes;		/* moved since start */
	uint64_t		 bytes_first;
	uint32_t		 posn_last;	/* host_posn, in the buffer */
	sbintime_t		 t_first;
	sbintime_t		 t_last;
	/* From DPIB, sampled by the tone test. */
	uint64_t		 dpib_bytes;
	uint32_t		 dpib_last;
	sbintime_t		 dpib_t0;
	sbintime_t		 dpib_t1;
	uint32_t		 xruns;
	uint32_t		 starts;
	uint32_t		 ipc_errors;
	bool			 ext_buf;	/* buf belongs to sound(4) */
	/* Called from the interrupt thread after each position message. */
	void			(*period_cb)(void *);
	void			*period_arg;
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
	/*
	 * The driver's own sysctls, freed first in detach: that waits for
	 * running handlers, so none touches the softc after detach.
	 */
	struct sysctl_ctx_list	 sysctl_ctx;
	uint32_t		 fw_ready_msg;
	bool			 boot_reset;	/* the boot task resets the DSP first */
	bool			 detaching;
	int			 debug;

	/* The image's extended manifest (sof_fw_parse_ext_man()). */
	uint32_t		 xman_have;	/* SOF_XMAN_* */
	struct sof_ipc_fw_version xman_version;
	struct sof_ipc_cc_version xman_cc;
	struct sof_ipc_window	 xman_window;
	uint32_t		 xman_dbg_abi;
	uint32_t		 xman_ipc_msg_size;
	uint32_t		 xman_mem_scan;

	/* fw_ready and its extended data (T5). */
	struct sof_ipc_fw_ready	 fw_ready;
	struct sof_ipc_window	 fw_window;
	struct sof_ipc_cc_version fw_cc;
	bool			 fw_have_cc;
	uint32_t		 fw_ext_types;	/* bit per SOF_IPC_EXT_* seen */
	bus_size_t		 region_off[SOF_IPC_REGION_COUNT];	/* BAR4 */
	uint32_t		 region_size[SOF_IPC_REGION_COUNT];
	bus_size_t		 host_box;	/* downlink: our messages, replies */
	bus_size_t		 dsp_box;	/* uplink: the DSP's messages */

	/* IPC3 transport: one message in flight. */
	bool			 ipc_tx_busy;
	bool			 ipc_tx_done;
	uint32_t		 ipc_tx_cmd;
	sbintime_t		 ipc_tx_t0;
	int			 ipc_tx_error;	/* errno for the sender */
	int32_t			 ipc_fw_error;	/* the reply's error field */
	uint8_t			 ipc_reply[SOF_IPC_MSG_MAX_SIZE];
	size_t			 ipc_reply_len;
	size_t			 ipc_reply_max;
	int			 ipc_timeout_ms;
	int			 ipc_recover;	/* reboot the firmware on timeout/panic */
	int			 ipc_last_us;
	int			 ipc_max_us;
	uint32_t		 last_rx_cmd;
	uint32_t		 panic_code;
	uint32_t		 ipc_test_cmd;
	char			 ipc_test_result[128];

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

	/* SoundWire (T8, T9): the links, as intelsdwN children. */
	struct intelsdw_softc	*sdw_links[4];	/* under mtx */
	struct sx		 sdw_shim_lock;	/* the shared shim */
	uint32_t		 sdw_shim_mask;	/* links powered up */
	uint32_t		 sdw_link_mask;	/* links to bring up */
	uint32_t		 sdw_declared;	/* links ACPI declares */
	int			 sdw_enable;	/* hw.sof.sdw */
	char			 sdw_cycle_result[160];
	char			 sdw_stream_result[512];
	char			 spk_test_result[768];
	int			 speaker_enable;	/* hw.sof.speaker */

	/* Counters, exported read-only. */
	uint64_t		 cnt_intr;	/* filter claimed (GIS set) */
	uint64_t		 cnt_stray;	/* filter saw nothing */
	uint64_t		 cnt_ipc_ack;	/* HIPCIDA DONE */
	uint64_t		 cnt_ipc_rx;	/* HIPCTDR BUSY */
	uint64_t		 cnt_ipc_tx;
	uint64_t		 cnt_ipc_timeout;
	uint64_t		 cnt_ipc_error;	/* replies with error < 0 */
	uint64_t		 cnt_ipc_stray_reply;
	uint64_t		 cnt_panic;
	uint64_t		 cnt_recover;
	uint64_t		 cnt_trace;	/* DMA trace position updates */

	/* Trace (T19): /dev/sofN/{etrace,trace,fw_version} and the DMA trace. */
	struct cdev		*cdev_etrace;
	struct cdev		*cdev_trace;
	struct cdev		*cdev_fwver;
	int			 dtrace_enable;	/* hw.sof.dtrace */
	bool			 dtrace_running;
	struct sof_dma		 dtrace_buf;
	struct sof_dma		 dtrace_bdl;
	uint32_t		 dtrace_size;
	uint32_t		 dtrace_host_off;	/* DSP's write offset */
	uint32_t		 dtrace_read_off;	/* the reader's */
	uint64_t		 dtrace_written;	/* bytes, from the positions */
	uint64_t		 dtrace_read;
	uint64_t		 dtrace_lost;
	uint32_t		 dtrace_overflow;	/* DSP-side, last report */
	bool			 dtrace_open;

	/*
	 * Static topology (T6). pcm_sx serialises topology and stream
	 * operations, which sleep in sof_ipc_tx().
	 */
	struct sx		 pcm_sx;
	const struct sof_tplg	*tplg;
	uint32_t		 tplg_up;	/* bit per PCM set up in the DSP */
	uint32_t		 fw_cores;	/* PM_CORE_ENABLE mask in force */
	int			 tplg_autoload;

	/* Host streams (T7), under pcm_sx. */
	struct sof_pcm		 pcm[SOF_PCM_SLOTS];
	uint8_t			*pcm_snap;	/* the last tone test's capture */
	size_t			 pcm_snap_len;
	char			 pcm_test_result[512];
	struct sof_dma		*pcm_ext_buf;	/* for the next sof_pcm_open() */
	uint64_t		 cnt_posn_stray;
	uint64_t		 cnt_cldma;
	uint64_t		 cnt_sdw;
	uint64_t		 cnt_stream;
	uint64_t		 cnt_ctrl;
	int			 unhandled_run;	/* interrupts in a row with nothing to do */
};

#define	SOF_XMAN_VERSION	0x01
#define	SOF_XMAN_WINDOW		0x02
#define	SOF_XMAN_CC		0x04
#define	SOF_XMAN_DBG_ABI	0x08
#define	SOF_XMAN_CONFIG		0x10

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
int	sof_dma_alloc(struct sof_softc *, struct sof_dma *, bus_size_t);
void	sof_dma_free(struct sof_dma *);
int	sof_stream_prepare(struct sof_softc *, int, int, struct sof_dma *,
	    bus_size_t, struct sof_dma *, uint16_t, bool);
void	sof_stream_run(struct sof_softc *, int);
int	sof_stream_stop(struct sof_softc *, int);
void	sof_stream_release(struct sof_softc *, int, bool);
int	sof_boot_firmware(struct sof_softc *);
const char *sof_rom_error_name(uint32_t);

/* sof_ipc.c: the IPC3 transport, fw_ready, the extended manifest. */
ssize_t	sof_fw_parse_ext_man(struct sof_softc *, const uint8_t *, size_t);
void	sof_fw_version_string(const struct sof_ipc_fw_version *, char *,
	    size_t);
void	sof_mbox_read(struct sof_softc *, bus_size_t, void *, size_t);
int	sof_ipc_tx(struct sof_softc *, const void *, size_t, void *, size_t *,
	    int *);
void	sof_ipc_reply(struct sof_softc *, uint32_t);
void	sof_ipc_rx(struct sof_softc *, uint32_t, uint32_t);
void	sof_ipc_drain(struct sof_softc *);

/* sof_debug.c: IPC logging, DSP panics, the firmware trace. */
const char *sof_ipc_glb_name(uint32_t);
const char *sof_ipc_cmd_name(uint32_t, char *, size_t);
const char *sof_panic_name(uint32_t);
void	sof_ipc_log_tx(struct sof_softc *, const void *, size_t);
void	sof_ipc_log_rx(struct sof_softc *, uint32_t, uint32_t);
void	sof_ipc_log_reply(struct sof_softc *, uint32_t,
	    const struct sof_ipc_reply *, const void *, size_t);
void	sof_dsp_dump_oops(struct sof_softc *, bus_size_t);

/* sof_trace.c: the trace devices and the DMA trace. */
int	sof_trace_attach(struct sof_softc *);
void	sof_trace_detach(struct sof_softc *);
void	sof_trace_start(struct sof_softc *);
void	sof_trace_stop(struct sof_softc *);
void	sof_trace_free(struct sof_softc *);
void	sof_trace_rx(struct sof_softc *, const struct sof_ipc_cmd_hdr *);

/* sof_tplg.c: the static topologies (T6). */
struct sof_tplg;
const struct sof_tplg *sof_tplg_find(const char *);
void	sof_tplg_attach(struct sof_softc *);
void	sof_tplg_detach(struct sof_softc *);
void	sof_tplg_reset(struct sof_softc *);
void	sof_tplg_boot(struct sof_softc *);
int	sof_tplg_pcm_setup(struct sof_softc *, uint32_t);
int	sof_tplg_pcm_free(struct sof_softc *, uint32_t);
int	sof_tplg_setup_all(struct sof_softc *);
int	sof_tplg_free_all(struct sof_softc *);

/* sof_pcm.c: host streams (T7). */
void	sof_pcm_attach(struct sof_softc *);
void	sof_pcm_detach(struct sof_softc *);
void	sof_pcm_reset(struct sof_softc *);
void	sof_pcm_rx(struct sof_softc *, const struct sof_ipc_cmd_hdr *);
int	sof_pcm_open(struct sof_softc *, int, uint32_t, uint32_t, uint32_t,
	    uint32_t, uint32_t);
int	sof_pcm_start(struct sof_softc *, int);
int	sof_pcm_stop(struct sof_softc *, int);
int	sof_pcm_pause(struct sof_softc *, int, bool);
int	sof_pcm_close(struct sof_softc *, int);

/* sof_sdw.c: the SoundWire links of the controller. */
struct intelsdw_softc;
struct sdw_stream;

/* One SoundWire DAI link of the machine. */
struct sof_sdw_dai {
	const char	*name;
	int		 dir;		/* SDW_DATA_DIR_* */
	uint32_t	 links;		/* bit per link */
	int		 pdi;		/* PDI = master port = ALH DAI id */
	uint16_t	 mfg;		/* the peripheral on each link */
	uint16_t	 part;
	int		 port;		/* its data port */
	int		 ch;		/* channels per link */
};
extern const struct sof_sdw_dai sof_sdw_dais[];

/* sof_machine.c: a DAI link's stream end to end (T13). */
struct sof_mach_stream;
int	sof_mach_open(struct sof_softc *, struct sof_mach_stream *,
	    const struct sof_sdw_dai *, int, uint32_t, uint32_t, uint32_t,
	    uint32_t);
int	sof_mach_start(struct sof_softc *, struct sof_mach_stream *);
int	sof_mach_stop(struct sof_softc *, struct sof_mach_stream *);
int	sof_mach_close(struct sof_softc *, struct sof_mach_stream *);
void	sof_mach_attach(struct sof_softc *);
size_t	sof_mach_stream_size(void);
const struct sof_sdw_dai *sof_mach_mic_dai(void);
uint32_t sof_pcm_dpib(struct sof_softc *, int);
void	sof_pcm_snapshot(struct sof_softc *, int);
extern const int sof_sdw_ndais;
int	sof_sdw_stream_open(struct sof_softc *, const struct sof_sdw_dai *,
	    struct sdw_stream *, int[4]);
void	sof_sdw_attach(struct sof_softc *);
void	sof_sdw_start(struct sof_softc *);
void	sof_sdw_stop(struct sof_softc *);
int	sof_sdw_detach(struct sof_softc *);

/* sof_pci.c */
void	sof_intctl_update(struct sof_softc *, uint32_t, uint32_t);

#endif /* _SOF_VAR_H_ */
