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
 * Host streams (E39 T7): PCM data between host memory and the DSP's
 * pipelines through HD Audio host DMA in decoupled mode.
 *
 * A stream is one HDA stream descriptor with a buffer and a BDL, given to
 * the firmware's host component by stream tag in SOF_IPC_STREAM_PCM_PARAMS.
 * The sequences follow Linux sound/soc/sof/intel/hda-stream.c, hda-pcm.c
 * and sound/soc/sof/ipc3-pcm.c (dual GPL-2.0-only OR BSD-3-Clause; the
 * steps are restated here, nothing is copied): program the descriptor,
 * PCM_PARAMS, start the host DMA and then TRIG_START; TRIG_STOP and then
 * stop the DMA; PCM_FREE and release the descriptor.
 *
 * Positions come three ways: the firmware's SOF_IPC_STREAM_POSITION
 * messages (one per host period), the stream window at the offset the
 * PCM_PARAMS reply gives, and the controller's DPIB and LPIB registers.
 *
 * dev.sof.N.pcm_test runs the T7 checks on a topology with a playback and
 * a capture PCM of the same id (hw.sof.tplg=nocodec, SSP2 in loopback):
 *   "tone <s>"   a 1 kHz tone out, the loopback in, for <s> seconds; the
 *                captured buffer is then in dev.sof.N.pcm_capture
 *   "cycle <n>"  <n> start/stop cycles of both streams
 *   "pause <n>"  <n> pause/release cycles of both streams while they run
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include <dev/sound/pci/hda/hdac_reg.h>

#include "sof_regs.h"
#include "sof_var.h"
#include "sof_tplg.h"

MALLOC_DEFINE(M_SOFPCM, "sofpcm", "sof(4) PCM test data");

/* Stream descriptor registers, relative to the descriptor. */
#define	SD_CTL			0x00
#define	SD_LPIB			0x04
#define	SD_CTL_RUN		0x00000002u

/* DPIB: the DMA position in buffer, per stream, outside the descriptors. */
#define	SOF_HDA_DPIB(i)		(0x1084 + 0x20 * (i))

/* HDA stream format: 48 kHz base, bits per sample, channels - 1. */
#define	SOF_HDA_FMT_BITS_16	(1 << 4)
#define	SOF_HDA_FMT_BITS_24	(3 << 4)
#define	SOF_HDA_FMT_BITS_32	(4 << 4)

/* The test streams: 4 periods of 32 ms, S32_LE stereo at 48 kHz. */
#define	SOF_PCM_TEST_PERIOD	12288	/* 1536 frames: 32 cycles of 1 kHz */
#define	SOF_PCM_TEST_PERIODS	4

/* sin(2 pi k / 48) * 2^30 for k = 0..12; the rest by symmetry. */
static const int32_t sof_sine_q30[13] = {
	0, 140151432, 277904834, 410903207, 536870912, 653652607, 759250125,
	851856663, 929887697, 992008094, 1037154959, 1064555814, 1073741824,
};

static int32_t
sof_sine48(int k)
{
	k %= 48;
	if (k < 12)
		return (sof_sine_q30[k]);
	if (k < 24)
		return (sof_sine_q30[24 - k]);
	if (k < 36)
		return (-sof_sine_q30[k - 24]);
	return (-sof_sine_q30[48 - k]);
}

static const char *
sof_pcm_dir_name(uint32_t dir)
{
	return (dir == SOF_IPC_STREAM_PLAYBACK ? "playback" : "capture");
}

static uint32_t
sof_pcm_sample_bytes(uint32_t frame_fmt, uint32_t *valid, uint16_t *hdafmt)
{
	switch (frame_fmt) {
	case SOF_IPC_FRAME_S16_LE:
		*valid = 2;
		*hdafmt = SOF_HDA_FMT_BITS_16;
		return (2);
	case SOF_IPC_FRAME_S24_4LE:
		*valid = 3;
		*hdafmt = SOF_HDA_FMT_BITS_24;
		return (4);
	default:
		*valid = 4;
		*hdafmt = SOF_HDA_FMT_BITS_32;
		return (4);
	}
}

/* A stream message with only the host component id: triggers, PCM_FREE. */
static int
sof_pcm_stream_msg(struct sof_softc *sc, struct sof_pcm *p, uint32_t type)
{
	struct sof_ipc_stream m;
	struct sof_ipc_reply r;
	size_t rlen;
	int error, fwerr;

	memset(&m, 0, sizeof(m));
	m.hdr.size = sizeof(m);
	m.hdr.cmd = SOF_IPC_GLB_STREAM_MSG | type;
	m.comp_id = p->comp_id;
	rlen = sizeof(r);
	error = sof_ipc_tx(sc, &m, sizeof(m), &r, &rlen, &fwerr);
	if (error != 0) {
		p->ipc_errors++;
		device_printf(sc->dev, "pcm %s comp %u: 0x%08x failed: error "
		    "%d, firmware %d\n", sof_pcm_dir_name(p->dir), p->comp_id,
		    m.hdr.cmd, error, fwerr);
	}
	return (error);
}

static void
sof_pcm_free_dma(struct sof_pcm *p)
{
	sof_dma_free(&p->bdl);
	if (!p->ext_buf)
		sof_dma_free(&p->buf);
	memset(&p->buf, 0, sizeof(p->buf));
}

/*
 * Open slot `slot' for PCM `tidx' of the topology: pick a stream
 * descriptor and allocate the buffer and its BDL. The topology's pipelines
 * must be set up. sof_pcm_start() prepares the stream.
 */
int
sof_pcm_open(struct sof_softc *sc, int slot, uint32_t tidx,
    uint32_t frame_fmt, uint32_t channels, uint32_t bufsize,
    uint32_t period_bytes)
{
	struct sof_pcm *p = &sc->pcm[slot];
	const struct sof_tplg_pcm *tp;
	uint32_t valid, sbytes;
	uint16_t hdafmt;
	int error;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (sc->tplg == NULL || tidx >= sc->tplg->npcms ||
	    (sc->tplg_up & (1u << tidx)) == 0)
		return (ENXIO);
	if (p->open)
		return (EBUSY);
	if (bufsize % period_bytes != 0 || bufsize < 2 * PAGE_SIZE)
		return (EINVAL);
	tp = &sc->tplg->pcms[tidx];

	memset(p, 0, sizeof(*p));
	p->tidx = tidx;
	p->dir = tp->dir;
	p->comp_id = tp->host_comp_id;
	p->rate = tp->rate;
	p->channels = channels;
	p->frame_fmt = frame_fmt;
	sbytes = sof_pcm_sample_bytes(frame_fmt, &valid, &hdafmt);
	p->frame_bytes = sbytes * channels;
	p->bufsize = bufsize;
	p->period_bytes = period_bytes;
	/*
	 * Descriptors: the first input stream carries the DMA trace and the
	 * first output stream loads the firmware, so slot n uses the
	 * (n + 1)th of its direction, with tag n + 2.
	 */
	if (p->dir == SOF_IPC_STREAM_PLAYBACK) {
		if (1 + slot >= HDAC_GCAP_OSS(sc->gcap))
			return (ENOSPC);
		p->index = HDAC_GCAP_ISS(sc->gcap) + 1 + slot;
	} else {
		if (1 + slot >= HDAC_GCAP_ISS(sc->gcap))
			return (ENOSPC);
		p->index = 1 + slot;
	}
	p->tag = 2 + slot;

	if (sc->pcm_ext_buf != NULL) {
		/* A buffer someone else owns (sound(4)'s), contiguous. */
		p->buf = *sc->pcm_ext_buf;
		p->ext_buf = true;
		error = 0;
	} else
		error = sof_dma_alloc(sc, &p->buf, bufsize);
	if (error == 0)
		error = sof_dma_alloc(sc, &p->bdl, PAGE_SIZE);
	if (error != 0) {
		sof_pcm_free_dma(p);
		return (error);
	}
	p->open = true;
	return (0);
}

/*
 * Program the stream descriptor (hda_dsp_stream_hw_params(): decouple,
 * reset, BDL, tag, length, format) and send PCM_PARAMS
 * (sof_ipc3_pcm_hw_params()), which gives the position's offset in the
 * stream window.
 */
static int
sof_pcm_prepare(struct sof_softc *sc, struct sof_pcm *p)
{
	const struct sof_tplg_pcm *tp = &sc->tplg->pcms[p->tidx];
	struct sof_ipc_pcm_params pp;
	struct sof_ipc_pcm_params_reply reply;
	uint32_t valid, sbytes;
	uint16_t hdafmt;
	size_t rlen;
	int error, fwerr;

	if (p->prepared)
		return (0);
	sbytes = sof_pcm_sample_bytes(p->frame_fmt, &valid, &hdafmt);
	SOF_LOCK(sc);
	error = sof_stream_prepare(sc, p->index, p->tag, &p->buf, p->bufsize,
	    &p->bdl, hdafmt | (p->channels - 1), false);
	SOF_UNLOCK(sc);
	if (error != 0) {
		device_printf(sc->dev, "pcm %s: stream %d did not prepare: "
		    "%d\n", sof_pcm_dir_name(p->dir), p->index, error);
		return (error);
	}

	memset(&pp, 0, sizeof(pp));
	pp.hdr.size = sizeof(pp);
	pp.hdr.cmd = SOF_IPC_GLB_STREAM_MSG | SOF_IPC_STREAM_PCM_PARAMS;
	pp.comp_id = p->comp_id;
	pp.params.hdr.size = sizeof(pp.params);
	/* cAVS host DMA works by stream tag; no page table is used. */
	pp.params.buffer.phy_addr = (uint32_t)p->buf.paddr;
	pp.params.buffer.pages = howmany(p->bufsize, PAGE_SIZE);
	pp.params.buffer.size = p->bufsize;
	pp.params.direction = p->dir;
	pp.params.frame_fmt = p->frame_fmt;
	pp.params.buffer_fmt = SOF_IPC_BUFFER_INTERLEAVED;
	pp.params.rate = p->rate;
	pp.params.stream_tag = p->tag;
	pp.params.channels = p->channels;
	pp.params.sample_valid_bytes = valid;
	pp.params.sample_container_bytes = sbytes;
	pp.params.host_period_bytes = p->period_bytes;
	rlen = sizeof(reply);
	memset(&reply, 0, sizeof(reply));
	error = sof_ipc_tx(sc, &pp, sizeof(pp), &reply, &rlen, &fwerr);
	if (error != 0 || rlen < sizeof(reply) ||
	    reply.posn_offset + sizeof(struct sof_ipc_stream_posn) >
	    sc->region_size[SOF_IPC_REGION_STREAM]) {
		p->ipc_errors++;
		device_printf(sc->dev, "pcm %s comp %u: PCM_PARAMS failed: "
		    "error %d, firmware %d, reply %zu bytes, posn_offset "
		    "0x%x\n", sof_pcm_dir_name(p->dir), p->comp_id, error,
		    fwerr, rlen, reply.posn_offset);
		SOF_LOCK(sc);
		sof_stream_release(sc, p->index, false);
		SOF_UNLOCK(sc);
		return (error != 0 ? error : EIO);
	}
	p->posn_offset = reply.posn_offset;
	p->prepared = true;
	if (sc->debug > 0 || p->starts == 0)
		device_printf(sc->dev, "pcm %s \"%s\": comp %u on stream %d tag "
		    "%d, %u bytes in %u periods, %u Hz %u ch format %u, "
		    "posn_offset 0x%x\n", sof_pcm_dir_name(p->dir), tp->name,
		    p->comp_id, p->index, p->tag, p->bufsize,
		    p->bufsize / p->period_bytes, p->rate, p->channels,
		    p->frame_fmt, p->posn_offset);
	return (0);
}

/*
 * PCM_FREE and release the descriptor (sof_pcm_stream_free()). IPC3 frees
 * the stream after every stop: the firmware refuses a second TRIG_START
 * (-EBUSY) until PCM_PARAMS has been sent again.
 */
static int
sof_pcm_unprepare(struct sof_softc *sc, struct sof_pcm *p)
{
	int error;

	if (!p->prepared)
		return (0);
	error = 0;
	if (sc->fw_state == SOF_FW_READY)
		error = sof_pcm_stream_msg(sc, p, SOF_IPC_STREAM_PCM_FREE);
	SOF_LOCK(sc);
	sof_stream_release(sc, p->index, false);
	SOF_UNLOCK(sc);
	p->prepared = false;
	return (error);
}

/*
 * START (sof_pcm_trigger(), hda_dsp_pcm_trigger()): prepare if needed,
 * start the host DMA, then TRIG_START.
 */
int
sof_pcm_start(struct sof_softc *sc, int slot)
{
	struct sof_pcm *p = &sc->pcm[slot];
	int error;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (!p->open)
		return (ENXIO);
	if (p->running)
		return (0);
	error = sof_pcm_prepare(sc, p);
	if (error != 0)
		return (error);
	SOF_LOCK(sc);
	p->nposn = 0;
	p->bytes = 0;
	p->posn_last = 0;
	p->t_first = p->t_last = 0;
	sof_stream_run(sc, p->index);
	error = sof_poll(sc, sc->hda_res, SOF_HDA_SD_BASE + p->index *
	    SOF_HDA_SD_SIZE + SD_CTL, SD_CTL_RUN, SD_CTL_RUN, 300, NULL);
	SOF_UNLOCK(sc);
	if (error == 0)
		error = sof_pcm_stream_msg(sc, p, SOF_IPC_STREAM_TRIG_START);
	if (error != 0) {
		SOF_LOCK(sc);
		(void)sof_stream_stop(sc, p->index);
		SOF_UNLOCK(sc);
		(void)sof_pcm_unprepare(sc, p);
		return (error);
	}
	p->running = true;
	p->starts++;
	return (0);
}

/* STOP: TRIG_STOP first, then the host DMA, then PCM_FREE. */
int
sof_pcm_stop(struct sof_softc *sc, int slot)
{
	struct sof_pcm *p = &sc->pcm[slot];
	int error, e;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (!p->open || !p->running)
		return (0);
	error = sof_pcm_stream_msg(sc, p, SOF_IPC_STREAM_TRIG_STOP);
	SOF_LOCK(sc);
	e = sof_stream_stop(sc, p->index);
	SOF_UNLOCK(sc);
	p->running = p->paused = false;
	if (error == 0)
		error = e;
	e = sof_pcm_unprepare(sc, p);
	return (error != 0 ? error : e);
}

/*
 * PAUSE_PUSH / PAUSE_RELEASE: only the IPC. With the DSP in the path the
 * host DMA keeps running (hda_dsp_stream_trigger() leaves it alone).
 */
int
sof_pcm_pause(struct sof_softc *sc, int slot, bool pause)
{
	struct sof_pcm *p = &sc->pcm[slot];
	int error;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (!p->open || !p->running || p->paused == pause)
		return (p->running ? 0 : ENXIO);
	error = sof_pcm_stream_msg(sc, p, pause ? SOF_IPC_STREAM_TRIG_PAUSE :
	    SOF_IPC_STREAM_TRIG_RELEASE);
	if (error == 0)
		p->paused = pause;
	return (error);
}

int
sof_pcm_close(struct sof_softc *sc, int slot)
{
	struct sof_pcm *p = &sc->pcm[slot];
	int error, e;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (!p->open)
		return (0);
	error = sof_pcm_stop(sc, slot);
	e = sof_pcm_unprepare(sc, p);
	sof_pcm_free_dma(p);
	p->open = false;
	return (error != 0 ? error : e);
}

/*
 * SOF_IPC_GLB_STREAM_MSG from the DSP (ipc3_stream_message()): a position
 * after each host period, or an xrun. The position is read from the uplink
 * mailbox, where the message itself is. Interrupt thread, lock held.
 */
void
sof_pcm_rx(struct sof_softc *sc, const struct sof_ipc_cmd_hdr *hdr)
{
	struct sof_ipc_stream_posn posn;
	struct sof_pcm *p;
	uint32_t type, id, delta;
	int i;

	SOF_LOCK_ASSERT(sc);
	type = hdr->cmd & SOF_CMD_TYPE_MASK;
	id = hdr->cmd & 0xffff;
	if (type != SOF_IPC_STREAM_POSITION &&
	    type != SOF_IPC_STREAM_TRIG_XRUN)
		return;
	if (hdr->size < sizeof(posn))
		return;
	sof_mbox_read(sc, sc->dsp_box, &posn, sizeof(posn));
	for (i = 0, p = NULL; i < SOF_PCM_SLOTS; i++)
		if (sc->pcm[i].prepared && sc->pcm[i].comp_id == id) {
			p = &sc->pcm[i];
			break;
		}
	if (p == NULL) {
		sc->cnt_posn_stray++;
		return;
	}
	if (type == SOF_IPC_STREAM_TRIG_XRUN) {
		p->xruns++;
		device_printf(sc->dev, "pcm %s comp %u: xrun of %d bytes at "
		    "comp %u\n", sof_pcm_dir_name(p->dir), id, posn.xrun_size,
		    posn.xrun_comp_id);
		return;
	}
	/* host_posn is where the DMA is in the buffer; it wraps. */
	if (posn.host_posn >= p->bufsize)
		return;
	if (p->nposn == 0) {
		p->t_first = sbinuptime();
		p->bytes_first = p->bytes;
	} else {
		delta = (uint32_t)posn.host_posn >= p->posn_last ?
		    (uint32_t)posn.host_posn - p->posn_last :
		    p->bufsize - p->posn_last + (uint32_t)posn.host_posn;
		if (delta == 0)
			delta = p->bufsize;
		p->bytes += delta;
	}
	p->t_last = sbinuptime();
	p->posn_last = (uint32_t)posn.host_posn;
	if (p->period_cb != NULL)
		p->period_cb(p->period_arg);
	p->nposn++;
	if (sc->debug >= 3)
		device_printf(sc->dev, "pcm %s comp %u: host %ju dai %ju\n",
		    sof_pcm_dir_name(p->dir), id, (uintmax_t)posn.host_posn,
		    (uintmax_t)posn.dai_posn);
	wakeup(p);
}

/* Frames per second in mHz: `bytes' moved between t0 and t1. */
static uint64_t
sof_pcm_rate_mhz(const struct sof_pcm *p, uint64_t bytes, sbintime_t t0,
    sbintime_t t1)
{
	uint64_t us;

	if (t1 <= t0 || bytes == 0)
		return (0);
	us = sbttous(t1 - t0);
	return (bytes / p->frame_bytes * 1000000000ull / us);
}

static intmax_t
sof_pcm_ppm(const struct sof_pcm *p, uint64_t mhz)
{
	if (mhz == 0)
		return (0);
	return (((int64_t)mhz - (int64_t)p->rate * 1000) * 1000 /
	    (int64_t)p->rate);
}

static void
sof_pcm_report(struct sof_softc *sc, struct sbuf *sb, int slot)
{
	struct sof_pcm *p = &sc->pcm[slot];
	uint64_t r, rd;
	uint32_t dpib, lpib;

	SOF_LOCK(sc);
	dpib = hda_read4(sc, SOF_HDA_DPIB(p->index));
	lpib = hda_read4(sc, SOF_HDA_SD_BASE + p->index * SOF_HDA_SD_SIZE +
	    SD_LPIB);
	SOF_UNLOCK(sc);
	r = p->nposn < 2 ? 0 :
	    sof_pcm_rate_mhz(p, p->bytes - p->bytes_first, p->t_first,
	    p->t_last);
	rd = sof_pcm_rate_mhz(p, p->dpib_bytes, p->dpib_t0, p->dpib_t1);
	sbuf_printf(sb, "%s: %ju positions in %ju.%03ju s, %ju bytes: "
	    "%ju.%03ju Hz (%+jd ppm); DPIB %ju bytes in %ju.%03ju s: "
	    "%ju.%03ju Hz (%+jd ppm); now DPIB %u LPIB %u; xruns %u",
	    sof_pcm_dir_name(p->dir), (uintmax_t)p->nposn,
	    (uintmax_t)(sbttoms(p->t_last - p->t_first) / 1000),
	    (uintmax_t)(sbttoms(p->t_last - p->t_first) % 1000),
	    (uintmax_t)(p->bytes - p->bytes_first),
	    (uintmax_t)(r / 1000), (uintmax_t)(r % 1000), sof_pcm_ppm(p, r),
	    (uintmax_t)p->dpib_bytes,
	    (uintmax_t)(sbttoms(p->dpib_t1 - p->dpib_t0) / 1000),
	    (uintmax_t)(sbttoms(p->dpib_t1 - p->dpib_t0) % 1000),
	    (uintmax_t)(rd / 1000), (uintmax_t)(rd % 1000), sof_pcm_ppm(p, rd),
	    dpib, lpib, p->xruns);
}

/*
 * Follow DPIB, which wraps every buffer: called often enough (every 10 ms
 * for a 128 ms buffer) it counts the bytes the host DMA moved.
 */
static void
sof_pcm_dpib_sample(struct sof_softc *sc, struct sof_pcm *p, bool first)
{
	uint32_t d;

	SOF_LOCK(sc);
	d = hda_read4(sc, SOF_HDA_DPIB(p->index));
	SOF_UNLOCK(sc);
	if (d >= p->bufsize)
		return;
	if (first) {
		p->dpib_bytes = 0;
		p->dpib_t0 = sbinuptime();
	} else
		p->dpib_bytes += d >= p->dpib_last ? d - p->dpib_last :
		    p->bufsize - p->dpib_last + d;
	p->dpib_last = d;
	p->dpib_t1 = sbinuptime();
}

/* Where the host DMA of `slot' is in its buffer (DPIB), lock-free. */
uint32_t
sof_pcm_dpib(struct sof_softc *sc, int slot)
{
	struct sof_pcm *p = &sc->pcm[slot];
	uint32_t d;

	if (!p->prepared)
		return (0);
	d = hda_read4(sc, SOF_HDA_DPIB(p->index));
	return (d < p->bufsize ? d : 0);
}

/* The PCM index of the topology with this id and direction. */
static int
sof_pcm_find(struct sof_softc *sc, uint32_t dir, uint32_t *idx)
{
	uint32_t i;

	if (sc->tplg == NULL)
		return (ENOENT);
	for (i = 0; i < sc->tplg->npcms; i++)
		if (sc->tplg->pcms[i].dir == dir) {
			*idx = i;
			return (0);
		}
	return (ENOENT);
}

/* Wait until slot's stream has given `n' more positions. */
static int
sof_pcm_wait_posn(struct sof_softc *sc, int slot, uint64_t n, int ms)
{
	struct sof_pcm *p = &sc->pcm[slot];
	sbintime_t end;
	uint64_t want;

	end = sbinuptime() + ms * SBT_1MS;
	SOF_LOCK(sc);
	want = p->nposn + n;
	while (p->nposn < want && sbinuptime() < end && !sc->detaching)
		msleep_sbt(p, &sc->mtx, 0, "sofposn", 10 * SBT_1MS, 0, 0);
	SOF_UNLOCK(sc);
	return (p->nposn >= want ? 0 : ETIMEDOUT);
}

/* Open slot 0 (playback) and 1 (capture) for the tests, a tone in 0. */
static int
sof_pcm_test_open(struct sof_softc *sc)
{
	uint32_t pi, ci, i, frames;
	int32_t *s;
	int error;

	if ((error = sof_pcm_find(sc, SOF_IPC_STREAM_PLAYBACK, &pi)) != 0 ||
	    (error = sof_pcm_find(sc, SOF_IPC_STREAM_CAPTURE, &ci)) != 0)
		return (error);
	error = sof_pcm_open(sc, 0, pi, SOF_IPC_FRAME_S32_LE, 2,
	    SOF_PCM_TEST_PERIOD * SOF_PCM_TEST_PERIODS, SOF_PCM_TEST_PERIOD);
	if (error != 0)
		return (error);
	error = sof_pcm_open(sc, 1, ci, SOF_IPC_FRAME_S32_LE, 2,
	    SOF_PCM_TEST_PERIOD * SOF_PCM_TEST_PERIODS, SOF_PCM_TEST_PERIOD);
	if (error != 0) {
		(void)sof_pcm_close(sc, 0);
		return (error);
	}
	/*
	 * 1 kHz, left at -6 dBFS and right at -12 dBFS, so a swap shows. The
	 * buffer holds a whole number of cycles and plays in a loop.
	 */
	s = sc->pcm[0].buf.vaddr;
	frames = sc->pcm[0].bufsize / sc->pcm[0].frame_bytes;
	for (i = 0; i < frames; i++) {
		s[2 * i] = sof_sine48(i);
		s[2 * i + 1] = sof_sine48(i) / 2;
	}
	memset(sc->pcm[1].buf.vaddr, 0, sc->pcm[1].bufsize);
	bus_dmamap_sync(sc->pcm[0].buf.tag, sc->pcm[0].buf.map,
	    BUS_DMASYNC_PREWRITE);
	bus_dmamap_sync(sc->pcm[1].buf.tag, sc->pcm[1].buf.map,
	    BUS_DMASYNC_PREREAD);
	return (0);
}

/* Capture first, so nothing played is missed. */
static int
sof_pcm_test_start(struct sof_softc *sc)
{
	int error;

	error = sof_pcm_start(sc, 1);
	if (error == 0) {
		error = sof_pcm_start(sc, 0);
		if (error != 0)
			(void)sof_pcm_stop(sc, 1);
	}
	return (error);
}

/*
 * Capture first, so its buffer ends with the tone rather than the silence
 * after playback stops.
 */
static int
sof_pcm_test_stop(struct sof_softc *sc)
{
	int e1, e2;

	e1 = sof_pcm_stop(sc, 1);
	e2 = sof_pcm_stop(sc, 0);
	return (e1 != 0 ? e1 : e2);
}

static int
sof_pcm_test_tone(struct sof_softc *sc, int secs, struct sbuf *sb)
{
	struct sof_pcm *c;
	sbintime_t end;
	uint8_t *snap;
	int error, i;

	error = sof_pcm_test_open(sc);
	if (error != 0)
		return (error);
	error = sof_pcm_test_start(sc);
	/* Let both settle a period, then follow DPIB every 10 ms. */
	if (error == 0 && (sof_pcm_wait_posn(sc, 0, 1, 500) != 0 ||
	    sof_pcm_wait_posn(sc, 1, 1, 500) != 0))
		error = EIO;
	end = sbinuptime() + secs * SBT_1S;
	for (i = 0; error == 0; i++) {
		if (i > 0) {
			if (sbinuptime() >= end)
				break;
			pause_sbt("softone", 10 * SBT_1MS, 0, C_PREL(1));
		}
		if (sc->detaching || sc->fw_state != SOF_FW_READY) {
			error = ENXIO;
			break;
		}
		sof_pcm_dpib_sample(sc, &sc->pcm[0], i == 0);
		sof_pcm_dpib_sample(sc, &sc->pcm[1], i == 0);
		if (sc->debug > 0 && i % 100 == 0)
			device_printf(sc->dev, "pcm test: %d s, %ju/%ju "
			    "positions\n", i / 100, (uintmax_t)sc->pcm[0].nposn,
			    (uintmax_t)sc->pcm[1].nposn);
	}
	if (error == 0) {
		sbuf_printf(sb, "tone %d s\n", secs);
		sof_pcm_report(sc, sb, 0);
		sbuf_printf(sb, "\n");
		sof_pcm_report(sc, sb, 1);
	}
	(void)sof_pcm_test_stop(sc);

	/* Keep what came back for dev.sof.N.pcm_capture. */
	c = &sc->pcm[1];
	if (error == 0) {
		snap = malloc(c->bufsize, M_SOFPCM, M_WAITOK);
		bus_dmamap_sync(c->buf.tag, c->buf.map, BUS_DMASYNC_POSTREAD);
		memcpy(snap, c->buf.vaddr, c->bufsize);
		SOF_LOCK(sc);
		free(sc->pcm_snap, M_SOFPCM);
		sc->pcm_snap = snap;
		sc->pcm_snap_len = c->bufsize;
		SOF_UNLOCK(sc);
	}
	(void)sof_pcm_close(sc, 0);
	(void)sof_pcm_close(sc, 1);
	return (error);
}

static int
sof_pcm_test_cycle(struct sof_softc *sc, int n, struct sbuf *sb)
{
	uint64_t err0;
	int error, i, ok, noposn;

	error = sof_pcm_test_open(sc);
	if (error != 0)
		return (error);
	err0 = sc->cnt_ipc_error + sc->cnt_ipc_timeout;
	ok = noposn = 0;
	for (i = 0; i < n; i++) {
		error = sof_pcm_test_start(sc);
		if (error != 0)
			break;
		/* Each direction must move: two positions (64 ms). */
		if (sof_pcm_wait_posn(sc, 0, 2, 500) != 0 ||
		    sof_pcm_wait_posn(sc, 1, 2, 500) != 0)
			noposn++;
		error = sof_pcm_test_stop(sc);
		if (error != 0)
			break;
		ok++;
	}
	sbuf_printf(sb, "cycle %d: %d start/stop cycles done, %d without "
	    "positions, %ju IPC errors or timeouts, %u + %u xruns", n, ok,
	    noposn, (uintmax_t)(sc->cnt_ipc_error + sc->cnt_ipc_timeout -
	    err0), sc->pcm[0].xruns, sc->pcm[1].xruns);
	(void)sof_pcm_close(sc, 0);
	(void)sof_pcm_close(sc, 1);
	if (error == 0 && noposn != 0)
		error = EIO;
	return (error);
}

/*
 * Pause and release both streams `n' times while they run: positions must
 * stop while paused (at most one already in flight) and come back after.
 */
static int
sof_pcm_test_pause(struct sof_softc *sc, int n, struct sbuf *sb)
{
	uint64_t err0, before[2];
	int error, i, j, ok, moved, stuck;

	error = sof_pcm_test_open(sc);
	if (error != 0)
		return (error);
	err0 = sc->cnt_ipc_error + sc->cnt_ipc_timeout;
	ok = moved = stuck = 0;
	error = sof_pcm_test_start(sc);
	for (i = 0; error == 0 && i < n; i++) {
		for (j = 0; j < 2; j++)
			if ((error = sof_pcm_pause(sc, j, true)) != 0)
				break;
		if (error != 0)
			break;
		/* Let a message in flight land, then watch for 200 ms. */
		pause_sbt("sofpaus", 40 * SBT_1MS, 0, 0);
		before[0] = sc->pcm[0].nposn;
		before[1] = sc->pcm[1].nposn;
		pause_sbt("sofpaus", 200 * SBT_1MS, 0, 0);
		if (sc->pcm[0].nposn != before[0] ||
		    sc->pcm[1].nposn != before[1])
			moved++;
		for (j = 1; j >= 0; j--)
			if ((error = sof_pcm_pause(sc, j, false)) != 0)
				break;
		if (error != 0)
			break;
		if (sof_pcm_wait_posn(sc, 0, 2, 500) != 0 ||
		    sof_pcm_wait_posn(sc, 1, 2, 500) != 0)
			stuck++;
		ok++;
	}
	(void)sof_pcm_test_stop(sc);
	sbuf_printf(sb, "pause %d: %d pause/release cycles done, positions "
	    "moved while paused %d times, did not resume %d times, %ju IPC "
	    "errors or timeouts, %u + %u xruns", n, ok, moved, stuck,
	    (uintmax_t)(sc->cnt_ipc_error + sc->cnt_ipc_timeout - err0),
	    sc->pcm[0].xruns, sc->pcm[1].xruns);
	(void)sof_pcm_close(sc, 0);
	(void)sof_pcm_close(sc, 1);
	if (error == 0 && (moved != 0 || stuck != 0))
		error = EIO;
	return (error);
}

static int
sof_sysctl_pcm_test(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	struct sbuf sb;
	char buf[64], cmd[16];
	int error, n;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	n = 0;
	cmd[0] = '\0';
	if (sscanf(buf, "%15s %d", cmd, &n) != 2 || n < 1 || n > 100000)
		return (EINVAL);
	if (sc->detaching || sc->fw_state != SOF_FW_READY)
		return (ENXIO);
	sbuf_new(&sb, NULL, 512, SBUF_AUTOEXTEND);
	sx_xlock(&sc->pcm_sx);
	if (strcmp(cmd, "tone") == 0)
		error = sof_pcm_test_tone(sc, n, &sb);
	else if (strcmp(cmd, "cycle") == 0)
		error = sof_pcm_test_cycle(sc, n, &sb);
	else if (strcmp(cmd, "pause") == 0)
		error = sof_pcm_test_pause(sc, n, &sb);
	else
		error = EINVAL;
	sx_xunlock(&sc->pcm_sx);
	if (sbuf_finish(&sb) == 0) {
		if (sbuf_len(&sb) > 0)
			device_printf(sc->dev, "pcm test: %s\n", sbuf_data(&sb));
		strlcpy(sc->pcm_test_result, sbuf_data(&sb),
		    sizeof(sc->pcm_test_result));
	}
	sbuf_delete(&sb);
	return (error);
}

/* Keep slot's buffer as it is now for dev.sof.N.pcm_capture. */
void
sof_pcm_snapshot(struct sof_softc *sc, int slot)
{
	struct sof_pcm *c = &sc->pcm[slot];
	uint8_t *snap;
	size_t len;

	len = c->bufsize;
	snap = malloc(len, M_SOFPCM, M_WAITOK);
	bus_dmamap_sync(c->buf.tag, c->buf.map, BUS_DMASYNC_POSTREAD);
	memcpy(snap, c->buf.vaddr, len);
	SOF_LOCK(sc);
	free(sc->pcm_snap, M_SOFPCM);
	sc->pcm_snap = snap;
	sc->pcm_snap_len = len;
	SOF_UNLOCK(sc);
}

/* The capture buffer of the last tone test, raw S32_LE stereo. */
static int
sof_sysctl_pcm_capture(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	uint8_t *copy;
	size_t len;
	int error;

	SOF_LOCK(sc);
	len = sc->pcm_snap_len;
	SOF_UNLOCK(sc);
	if (len == 0)
		return (SYSCTL_OUT(req, NULL, 0));
	copy = malloc(len, M_SOFPCM, M_WAITOK);
	SOF_LOCK(sc);
	if (sc->pcm_snap == NULL || sc->pcm_snap_len != len) {
		SOF_UNLOCK(sc);
		free(copy, M_SOFPCM);
		return (EAGAIN);
	}
	memcpy(copy, sc->pcm_snap, len);
	SOF_UNLOCK(sc);
	error = SYSCTL_OUT(req, copy, len);
	free(copy, M_SOFPCM);
	return (error);
}

/*
 * The DSP is going down or was rebooted: stop the host DMA and forget the
 * streams. The caller holds pcm_sx.
 */
void
sof_pcm_reset(struct sof_softc *sc)
{
	struct sof_pcm *p;
	int i;

	for (i = 0; i < SOF_PCM_SLOTS; i++) {
		p = &sc->pcm[i];
		if (!p->open)
			continue;
		if (p->prepared) {
			SOF_LOCK(sc);
			(void)sof_stream_stop(sc, p->index);
			sof_stream_release(sc, p->index, false);
			SOF_UNLOCK(sc);
		}
		sof_pcm_free_dma(p);
		p->open = p->running = p->prepared = false;
	}
}

void
sof_pcm_attach(struct sof_softc *sc)
{
	struct sysctl_oid_list *kids;

	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "pcm_test",
	    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_pcm_test, "A",
	    "Write \"tone <seconds>\", \"cycle <n>\" or \"pause <n>\" to "
	    "test the host streams on a loopback topology");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, kids, OID_AUTO, "pcm_test_result",
	    CTLFLAG_RD, sc->pcm_test_result, 0, "Result of the last pcm_test");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "pcm_capture",
	    CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_pcm_capture, "",
	    "Capture buffer of the last tone test (S32_LE, 2 channels)");
	SYSCTL_ADD_U64(&sc->sysctl_ctx, kids, OID_AUTO, "pcm_posn_stray",
	    CTLFLAG_RD, &sc->cnt_posn_stray, 0,
	    "Stream messages for no open stream");
}

void
sof_pcm_detach(struct sof_softc *sc)
{
	sx_xlock(&sc->pcm_sx);
	sof_pcm_reset(sc);
	sx_xunlock(&sc->pcm_sx);
	free(sc->pcm_snap, M_SOFPCM);
	sc->pcm_snap = NULL;
}
