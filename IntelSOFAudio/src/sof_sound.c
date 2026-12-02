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
 * pcm(4) on the SOF SoundWire links (E39 T14): /dev/dspN for the XPS 13
 * 9320's speakers and microphones. One playback and one capture channel,
 * 48 kHz, S16_LE/S24_LE/S32_LE stereo; the sound(4) feeders convert other
 * rates and formats.
 *
 * sound(4)'s DMA buffer is the host stream's buffer (sof_pcm.c). sound(4)
 * calls the channel methods with its channel lock held, so a trigger only
 * records what is wanted and a task does the work, which sleeps (IPC, the
 * amps' power-up, the SoundWire bank switches; sof_machine.c). Each
 * position message from the firmware (one per block) schedules a task that
 * calls chn_intr() outside our locks; getptr reads the stream's DPIB.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#ifdef HAVE_KERNEL_OPTION_HEADERS
#include "opt_snd.h"
#endif
#include <dev/sound/pcm/sound.h>

#include "sof_regs.h"
#include "sof_var.h"
#include "sof_tplg.h"
#include "sdw.h"

#include "channel_if.h"

#define	SOFSND_PLAY_SLOT	2	/* sof_pcm slots of the channels */
#define	SOFSND_REC_SLOT		3
#define	SOFSND_BUFSZ		65536
#define	SOFSND_BLK_MIN		1024
#define	SOFSND_BLKCNT_DEF	4

static uint32_t sofsnd_fmts[] = {
	SND_FORMAT(AFMT_S16_LE, 2, 0),
	SND_FORMAT(AFMT_S24_LE, 2, 0),
	SND_FORMAT(AFMT_S32_LE, 2, 0),
	0
};
static struct pcmchan_caps sofsnd_caps = { 48000, 48000, sofsnd_fmts, 0 };

struct sofsnd_chan {
	struct sofsnd_softc	*sc;
	int			 dir;		/* PCMDIR_* */
	int			 slot;
	void			*ms;		/* struct sof_mach_stream */
	struct sof_dma		 dma;		/* the buffer sound(4) uses */
	struct snd_dbuf		*b;
	struct pcm_channel	*c;
	uint32_t		 fmt;
	uint32_t		 blksz;
	uint32_t		 blkcnt;
	bool			 want_run;	/* what the last trigger asked */
	uint32_t		 trig_gen;	/* bumped by each trigger */
	uint32_t		 done_gen;	/* the trigger the task acted on */
	bool			 running;	/* what the task did */
	struct task		 run_task;
	struct task		 intr_task;
	uint64_t		 starts;
	uint64_t		 failures;
	uint64_t		 periods;
};

struct sofsnd_softc {
	device_t		 dev;
	struct sof_softc	*sof;
	struct mtx		 mtx;		/* want_run */
	struct sofsnd_chan	 play;
	struct sofsnd_chan	 rec;
};

/* The firmware's position message (interrupt thread): a block is done. */
static void
sofsnd_period(void *arg)
{
	struct sofsnd_chan *ch = arg;

	ch->periods++;
	taskqueue_enqueue(taskqueue_swi, &ch->intr_task);
}

static void
sofsnd_intr_task(void *arg, int pending __unused)
{
	struct sofsnd_chan *ch = arg;

	if (ch->running)
		chn_intr(ch->c);
}

static uint32_t
sofsnd_frame_fmt(uint32_t fmt)
{
	switch (AFMT_ENCODING(fmt)) {
	case AFMT_S32_LE:
		return (SOF_IPC_FRAME_S32_LE);
	case AFMT_S24_LE:
		return (SOF_IPC_FRAME_S24_4LE);
	default:
		return (SOF_IPC_FRAME_S16_LE);
	}
}

/* Start or stop the channel's DAI link to match the last trigger. */
static void
sofsnd_run_task(void *arg, int pending __unused)
{
	struct sofsnd_chan *ch = arg;
	struct sofsnd_softc *sc = ch->sc;
	struct sof_softc *sof = sc->sof;
	const struct sof_sdw_dai *dai;
	struct sof_pcm *p;
	uint32_t tidx, i, dir;
	bool want;
	int error;

	mtx_lock(&sc->mtx);
	want = ch->want_run;
	ch->done_gen = ch->trig_gen;
	mtx_unlock(&sc->mtx);
	if (want == ch->running)
		return;
	dir = ch->dir == PCMDIR_PLAY ? SOF_IPC_STREAM_PLAYBACK :
	    SOF_IPC_STREAM_CAPTURE;
	dai = ch->dir == PCMDIR_PLAY ? &sof_sdw_dais[0] : sof_mach_mic_dai();
	sx_xlock(&sof->pcm_sx);
	if (want) {
		error = ENOENT;
		tidx = 0;
		for (i = 0; sof->tplg != NULL && i < sof->tplg->npcms; i++)
			if (sof->tplg->pcms[i].dir == dir) {
				tidx = i;
				error = 0;
				break;
			}
		if (error == 0 && sof->fw_state != SOF_FW_READY)
			error = ENXIO;
		if (error == 0) {
			sof->pcm_ext_buf = &ch->dma;
			error = sof_mach_open(sof, ch->ms, dai, ch->slot, tidx,
			    sofsnd_frame_fmt(ch->fmt), ch->blksz * ch->blkcnt,
			    ch->blksz);
			sof->pcm_ext_buf = NULL;
		}
		if (error == 0) {
			p = &sof->pcm[ch->slot];
			p->period_cb = sofsnd_period;
			p->period_arg = ch;
			ch->running = true;
			error = sof_mach_start(sof, ch->ms);
			if (error != 0) {
				ch->running = false;
				(void)sof_mach_close(sof, ch->ms);
			}
		}
		if (error != 0 && ch->failures++ < 5) {
			device_printf(sc->dev, "%s start failed: %d\n",
			    ch->dir == PCMDIR_PLAY ? "playback" : "capture",
			    error);
		} else if (error == 0)
			ch->starts++;
	} else {
		ch->running = false;
		(void)sof_mach_close(sof, ch->ms);
	}
	sx_xunlock(&sof->pcm_sx);
	/*
	 * A trigger may have come in meanwhile; a start that failed waits
	 * for the next trigger instead of being retried.
	 */
	mtx_lock(&sc->mtx);
	if (ch->trig_gen != ch->done_gen && ch->want_run != ch->running)
		taskqueue_enqueue(taskqueue_thread, &ch->run_task);
	mtx_unlock(&sc->mtx);
}

static void *
sofsnd_chan_init(kobj_t obj, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct sofsnd_softc *sc = devinfo;
	struct sofsnd_chan *ch;
	int error;

	ch = dir == PCMDIR_PLAY ? &sc->play : &sc->rec;
	ch->sc = sc;
	ch->dir = dir;
	ch->b = b;
	ch->c = c;
	ch->fmt = SND_FORMAT(AFMT_S16_LE, 2, 0);
	ch->blkcnt = SOFSND_BLKCNT_DEF;
	ch->blksz = SOFSND_BUFSZ / ch->blkcnt;
	TASK_INIT(&ch->run_task, 0, sofsnd_run_task, ch);
	TASK_INIT(&ch->intr_task, 0, sofsnd_intr_task, ch);
	/*
	 * The buffer allocated at attach (one contiguous segment, as the
	 * BDL builder needs, anywhere the controller can reach).
	 */
	error = sndbuf_setup(b, ch->dma.vaddr, SOFSND_BUFSZ);
	if (error != 0) {
		device_printf(sc->dev, "sndbuf_setup failed: %d\n", error);
		return (NULL);
	}
	return (ch);
}

static int
sofsnd_chan_setformat(kobj_t obj, void *data, uint32_t format)
{
	struct sofsnd_chan *ch = data;
	int i;

	for (i = 0; sofsnd_fmts[i] != 0; i++)
		if (format == sofsnd_fmts[i]) {
			ch->fmt = format;
			return (0);
		}
	return (EINVAL);
}

static uint32_t
sofsnd_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	return (48000);
}

/*
 * Blocks are whole pages' worth of 1 ms frames is not needed: the DSP's
 * host component copies by the millisecond whatever the block, but the
 * buffer must be at least two pages and a multiple of the block.
 */
static int
sofsnd_chan_setfragments(kobj_t obj, void *data, uint32_t blksz,
    uint32_t blkcnt)
{
	struct sofsnd_chan *ch = data;
	int error;

	blksz &= ~(uint32_t)127;		/* BDL alignment */
	if (blksz < SOFSND_BLK_MIN)
		blksz = SOFSND_BLK_MIN;
	if (blkcnt < 2)
		blkcnt = 2;
	while (blksz * blkcnt > ch->b->maxsize && blkcnt > 2)
		blkcnt >>= 1;
	while (blksz * blkcnt > ch->b->maxsize)
		blksz >>= 1;
	while (blksz * blkcnt < 2 * PAGE_SIZE)
		blkcnt <<= 1;
	if ((ch->b->blksz != blksz || ch->b->blkcnt != blkcnt) &&
	    (error = sndbuf_resize(ch->b, blkcnt, blksz)) != 0)
		return (error);
	ch->blksz = ch->b->blksz;
	ch->blkcnt = ch->b->blkcnt;
	return (0);
}

static uint32_t
sofsnd_chan_setblocksize(kobj_t obj, void *data, uint32_t blksz)
{
	struct sofsnd_chan *ch = data;

	(void)sofsnd_chan_setfragments(obj, data, blksz, ch->blkcnt);
	return (ch->blksz);
}

static int
sofsnd_chan_trigger(kobj_t obj, void *data, int go)
{
	struct sofsnd_chan *ch = data;
	struct sofsnd_softc *sc = ch->sc;

	if (!PCMTRIG_COMMON(go))
		return (0);
	mtx_lock(&sc->mtx);
	ch->want_run = go == PCMTRIG_START;
	ch->trig_gen++;
	mtx_unlock(&sc->mtx);
	taskqueue_enqueue(taskqueue_thread, &ch->run_task);
	return (0);
}

static uint32_t
sofsnd_chan_getptr(kobj_t obj, void *data)
{
	struct sofsnd_chan *ch = data;
	uint32_t ptr;

	if (!ch->running)
		return (0);
	ptr = sof_pcm_dpib(ch->sc->sof, ch->slot);
	return (ptr - ptr % ch->b->align);
}

static struct pcmchan_caps *
sofsnd_chan_getcaps(kobj_t obj, void *data)
{
	return (&sofsnd_caps);
}

static kobj_method_t sofsnd_chan_methods[] = {
	KOBJMETHOD(channel_init,		sofsnd_chan_init),
	KOBJMETHOD(channel_setformat,		sofsnd_chan_setformat),
	KOBJMETHOD(channel_setspeed,		sofsnd_chan_setspeed),
	KOBJMETHOD(channel_setblocksize,	sofsnd_chan_setblocksize),
	KOBJMETHOD(channel_setfragments,	sofsnd_chan_setfragments),
	KOBJMETHOD(channel_trigger,		sofsnd_chan_trigger),
	KOBJMETHOD(channel_getptr,		sofsnd_chan_getptr),
	KOBJMETHOD(channel_getcaps,		sofsnd_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(sofsnd_chan);

static int
sofsnd_probe(device_t dev)
{
	device_set_desc(dev, "Intel SOF SoundWire");
	return (BUS_PROBE_DEFAULT);
}

static void
sofsnd_chan_free(struct sofsnd_chan *ch)
{
	sof_dma_free(&ch->dma);
	free(ch->ms, M_DEVBUF);
	ch->ms = NULL;
}

static int
sofsnd_chan_alloc(struct sofsnd_softc *sc, struct sofsnd_chan *ch, int slot)
{
	ch->slot = slot;
	ch->ms = malloc(sof_mach_stream_size(), M_DEVBUF, M_WAITOK | M_ZERO);
	if (sof_dma_alloc(sc->sof, &ch->dma, SOFSND_BUFSZ) != 0) {
		device_printf(sc->dev, "no %d-byte DMA buffer\n",
		    SOFSND_BUFSZ);
		sofsnd_chan_free(ch);
		return (ENOMEM);
	}
	return (0);
}

#define	SOFSND_COUNTER(dev, ch, name, field, desc)			\
	SYSCTL_ADD_U64(device_get_sysctl_ctx(dev),			\
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,	\
	    name, CTLFLAG_RD, &(ch)->field, 0, desc)

static int
sofsnd_attach(device_t dev)
{
	struct sofsnd_softc *sc;
	char status[SND_STATUSLEN];

	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->dev = dev;
	sc->sof = device_get_softc(device_get_parent(dev));
	mtx_init(&sc->mtx, "sofsnd", NULL, MTX_DEF);
	if (sofsnd_chan_alloc(sc, &sc->play, SOFSND_PLAY_SLOT) != 0 ||
	    sofsnd_chan_alloc(sc, &sc->rec, SOFSND_REC_SLOT) != 0)
		goto fail;
	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE);
	pcm_init(dev, sc);
	pcm_addchan(dev, PCMDIR_PLAY, &sofsnd_chan_class, sc);
	pcm_addchan(dev, PCMDIR_REC, &sofsnd_chan_class, sc);
	snprintf(status, sizeof(status), "on %s (speakers: RT1316 x2 on "
	    "SoundWire links 1+2; microphones: RT714 on link 0)",
	    device_get_nameunit(device_get_parent(dev)));
	if (pcm_register(dev, status) != 0)
		goto fail;
	device_set_ivars(dev, sc);
	SOFSND_COUNTER(dev, &sc->play, "sof_play_starts", starts,
	    "Playback stream starts");
	SOFSND_COUNTER(dev, &sc->play, "sof_play_failures", failures,
	    "Playback starts that failed");
	SOFSND_COUNTER(dev, &sc->play, "sof_play_periods", periods,
	    "Playback blocks the DSP reported done");
	SOFSND_COUNTER(dev, &sc->rec, "sof_rec_starts", starts,
	    "Capture stream starts");
	SOFSND_COUNTER(dev, &sc->rec, "sof_rec_failures", failures,
	    "Capture starts that failed");
	SOFSND_COUNTER(dev, &sc->rec, "sof_rec_periods", periods,
	    "Capture blocks the DSP reported done");
	return (0);
fail:
	sofsnd_chan_free(&sc->play);
	sofsnd_chan_free(&sc->rec);
	mtx_destroy(&sc->mtx);
	free(sc, M_DEVBUF);
	return (ENXIO);
}

static void
sofsnd_chan_stop(struct sofsnd_softc *sc, struct sofsnd_chan *ch)
{
	if (ch->ms == NULL)
		return;
	taskqueue_drain(taskqueue_thread, &ch->run_task);
	taskqueue_drain(taskqueue_swi, &ch->intr_task);
	if (ch->running) {
		sx_xlock(&sc->sof->pcm_sx);
		ch->running = false;
		(void)sof_mach_close(sc->sof, ch->ms);
		sx_xunlock(&sc->sof->pcm_sx);
	}
}

static int
sofsnd_detach(device_t dev)
{
	struct sofsnd_softc *sc = device_get_ivars(dev);
	int error;

	error = pcm_unregister(dev);
	if (error != 0)
		return (error);
	if (sc != NULL) {
		sofsnd_chan_stop(sc, &sc->play);
		sofsnd_chan_stop(sc, &sc->rec);
		sofsnd_chan_free(&sc->play);
		sofsnd_chan_free(&sc->rec);
		mtx_destroy(&sc->mtx);
		free(sc, M_DEVBUF);
	}
	return (0);
}

static device_method_t sofsnd_methods[] = {
	DEVMETHOD(device_probe,		sofsnd_probe),
	DEVMETHOD(device_attach,	sofsnd_attach),
	DEVMETHOD(device_detach,	sofsnd_detach),
	DEVMETHOD_END
};

static driver_t sofsnd_driver = {
	"pcm",
	sofsnd_methods,
	PCM_SOFTC_SIZE,
};

DRIVER_MODULE(sofsnd, sof, sofsnd_driver, NULL, NULL);
MODULE_DEPEND(snd_sof, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);
