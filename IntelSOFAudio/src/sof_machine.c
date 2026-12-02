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
 * The machine layer (E39 T13): one SoundWire DAI link of the XPS 13 9320
 * end to end, from the DSP's host stream through its ALH DAIs to the
 * SoundWire streams and the codecs. It does for this one fixed layout what
 * ASoC, DAPM and Linux's machine driver do, in the order Linux's SOF and
 * SoundWire code takes (hw_params, prepare, trigger; sof-audio.c,
 * hda-dai.c, intel.c, stream.c):
 *
 *   open:  PDIs and ports on every link (sof_sdw_stream_open()), the ALH
 *          stream ids into the DSP's ALH DAIs (DAI_CONFIG, HW_PARAMS), the
 *          codecs powered up but muted, the SoundWire stream prepared, the
 *          host stream allocated;
 *   start: host DMA and TRIG_START, then the SoundWire channels enabled
 *          (a bank switch on all links at once), then the codecs unmuted;
 *   stop:  muted first, SoundWire disabled, TRIG_STOP;
 *   close: SoundWire deprepared, codecs powered down, DAI_CONFIG HW_FREE,
 *          host stream freed.
 *
 * The explicit mute order replaces DAPM's: the amps are never unmuted
 * without a running stream, to avoid pops.
 *
 * dev.sof.N.spk_test runs the speaker link with a test tone before pcm(4)
 * exists (T14): "tone <seconds> [left|right|both]" or "cycle <n>".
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

#include "sof_regs.h"
#include "sof_var.h"
#include "sof_tplg.h"
#include "sdw_intel.h"

struct sof_mach_stream {
	const struct sof_sdw_dai *dai;
	int			 slot;		/* sof_pcm slot */
	struct sdw_stream	 st;
	int			 alh[4];
	bool			 sdw_prepared;
	bool			 codecs_up;
	bool			 dai_configured;
	bool			 pcm_open;
	bool			 running;
};

size_t
sof_mach_stream_size(void)
{
	return (sizeof(struct sof_mach_stream));
}

/* The speaker stream of the test hook, and its result. */
static struct sof_mach_stream sof_spk_test_ms;

/*
 * Debugging control (dev.sof.N.spk_test_nosdw=1): start the DSP but leave
 * the SoundWire channels off, to see what the DSP does when nothing drains
 * its ALH DAIs.
 */
static int sof_spk_test_nosdw;

/* DAI_CONFIG of the ALH DAI on `link' (sof_ipc3_dai_config()). */
static int
sof_mach_dai_config(struct sof_softc *sc, const struct sof_sdw_dai *d,
    int link, int stream_id, uint8_t flags)
{
	struct sof_ipc_dai_config c;
	struct sof_ipc_reply r;
	size_t rlen;
	int error, fwerr;

	memset(&c, 0, sizeof(c));
	c.hdr.size = sizeof(c);
	c.hdr.cmd = SOF_IPC_GLB_DAI_MSG | SOF_IPC_DAI_CONFIG;
	c.type = SOF_DAI_INTEL_ALH;
	c.dai_index = (uint32_t)(link << 8 | d->pdi);
	c.flags = flags;
	c.alh.hdr.size = sizeof(c.alh);
	c.alh.stream_id = (uint32_t)stream_id;
	c.alh.rate = 48000;
	c.alh.channels = (uint32_t)d->ch;
	rlen = sizeof(r);
	error = sof_ipc_tx(sc, &c, sizeof(c), &r, &rlen, &fwerr);
	if (error != 0)
		device_printf(sc->dev, "%s: DAI_CONFIG of ALH 0x%x (stream "
		    "%d) failed: %d, firmware %d\n", d->name, c.dai_index,
		    stream_id, error, fwerr);
	return (error);
}

/* Every codec of the stream, through its driver's sdw_codec_ops. */
static int
sof_mach_codecs(struct sof_mach_stream *ms, int op)
{
	struct sdw_slave *s;
	int error, first, i, j;

	first = 0;
	for (i = 0; i < ms->st.nm; i++)
		for (j = 0; j < ms->st.m_rt[i].ns; j++) {
			s = ms->st.m_rt[i].s_rt[j].slave;
			if (s->codec_ops == NULL)
				continue;
			switch (op) {
			case 0:
				error = s->codec_ops->prepare(s->codec);
				break;
			case 1:
				error = s->codec_ops->mute(s->codec, false);
				break;
			case 2:
				error = s->codec_ops->mute(s->codec, true);
				break;
			default:
				error = s->codec_ops->deprepare(s->codec);
				break;
			}
			if (error != 0 && first == 0)
				first = error;
		}
	return (first);
}

/*
 * open: tidx is the topology PCM the DAI link feeds; the host stream uses
 * sof_pcm slot `slot'.
 */
int
sof_mach_open(struct sof_softc *sc, struct sof_mach_stream *ms,
    const struct sof_sdw_dai *d, int slot, uint32_t tidx, uint32_t fmt,
    uint32_t bufsize, uint32_t period)
{
	int error, i;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	memset(ms, 0, sizeof(*ms));
	if (d->dir == SDW_DATA_DIR_TX && !sc->speaker_enable) {
		/* hw.sof.speaker=0: the amps are never powered or unmuted. */
		return (EPERM);
	}
	ms->dai = d;
	ms->slot = slot;
	error = sof_sdw_stream_open(sc, d, &ms->st, ms->alh);
	if (error != 0)
		goto fail;
	for (i = 0; i < 4; i++) {
		if (ms->alh[i] < 0)
			continue;
		error = sof_mach_dai_config(sc, d, i, ms->alh[i],
		    SOF_DAI_CONFIG_FLAGS_HW_PARAMS);
		if (error != 0)
			goto fail;
		ms->dai_configured = true;
	}
	error = sof_mach_codecs(ms, 0);
	ms->codecs_up = true;
	if (error != 0)
		goto fail;
	error = sdw_prepare_stream(&ms->st);
	if (error != 0)
		goto fail;
	ms->sdw_prepared = true;
	error = sof_pcm_open(sc, slot, tidx, fmt, 2, bufsize, period);
	if (error != 0)
		goto fail;
	ms->pcm_open = true;
	return (0);
fail:
	device_printf(sc->dev, "%s: open failed: %d\n", d->name, error);
	(void)sof_mach_close(sc, ms);
	return (error);
}

int
sof_mach_start(struct sof_softc *sc, struct sof_mach_stream *ms)
{
	int error;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (!ms->pcm_open || ms->running)
		return (ms->running ? 0 : ENXIO);
	error = sof_pcm_start(sc, ms->slot);
	if (error != 0)
		return (error);
	if (sof_spk_test_nosdw && ms == &sof_spk_test_ms) {
		ms->running = true;
		return (0);
	}
	error = sdw_enable_stream(&ms->st);
	if (error != 0) {
		(void)sof_pcm_stop(sc, ms->slot);
		return (error);
	}
	ms->running = true;
	if (ms->dai->dir == SDW_DATA_DIR_TX)
		(void)sof_mach_codecs(ms, 1);
	return (0);
}

int
sof_mach_stop(struct sof_softc *sc, struct sof_mach_stream *ms)
{
	int error, e;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (!ms->running)
		return (0);
	(void)sof_mach_codecs(ms, 2);
	error = ms->st.state == SDW_STREAM_ENABLED ?
	    sdw_disable_stream(&ms->st) : 0;
	e = sof_pcm_stop(sc, ms->slot);
	ms->running = false;
	return (error != 0 ? error : e);
}

int
sof_mach_close(struct sof_softc *sc, struct sof_mach_stream *ms)
{
	int error, e, i;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	error = sof_mach_stop(sc, ms);
	if (ms->sdw_prepared) {
		e = sdw_deprepare_stream(&ms->st);
		if (e != 0 && error == 0)
			error = e;
		ms->sdw_prepared = false;
	}
	if (ms->codecs_up) {
		(void)sof_mach_codecs(ms, 3);
		ms->codecs_up = false;
	}
	if (ms->dai_configured && sc->fw_state == SOF_FW_READY) {
		for (i = 0; i < 4; i++)
			if (ms->alh[i] >= 0)
				(void)sof_mach_dai_config(sc, ms->dai, i,
				    ms->alh[i], SOF_DAI_CONFIG_FLAGS_HW_FREE);
		ms->dai_configured = false;
	}
	if (ms->pcm_open) {
		e = sof_pcm_close(sc, ms->slot);
		if (e != 0 && error == 0)
			error = e;
		ms->pcm_open = false;
	}
	return (error);
}

/* The topology PCM of a direction. */
static int
sof_mach_tidx(struct sof_softc *sc, uint32_t dir, uint32_t *idx)
{
	uint32_t i;

	if (sc->tplg == NULL || strcmp(sc->tplg->name, "sdw") != 0)
		return (ENOENT);
	for (i = 0; i < sc->tplg->npcms; i++)
		if (sc->tplg->pcms[i].dir == dir) {
			*idx = i;
			return (0);
		}
	return (ENOENT);
}

/* The amps' state, live, for the test result. */
static void
sof_mach_codec_report(struct sof_mach_stream *ms, struct sbuf *sb)
{
	struct sdw_slave *s;
	char buf[160];
	int i, j;

	for (i = 0; i < ms->st.nm; i++)
		for (j = 0; j < ms->st.m_rt[i].ns; j++) {
			s = ms->st.m_rt[i].s_rt[j].slave;
			if (s->codec_ops == NULL)
				continue;
			(void)s->codec_ops->status(s->codec, buf, sizeof(buf));
			sbuf_printf(sb, "\n  %s: %s",
			    device_get_nameunit(s->codec), buf);
		}
}

/* Sum of the SoundWire error counters of the stream's links. */
static uint64_t
sof_mach_sdw_errors(struct sof_mach_stream *ms)
{
	struct intelsdw_softc *l;
	uint64_t n;
	int i;

	n = 0;
	for (i = 0; i < ms->st.nm; i++) {
		l = __containerof(ms->st.m_rt[i].bus, struct intelsdw_softc,
		    bus);
		n += l->bus.cnt_xfer_err + l->cnt_timeouts + l->cnt_parity +
		    l->cnt_clash;
	}
	return (n);
}

/* 1 kHz at -20 dBFS (0.1 of full scale), in S32_LE stereo. */
static void
sof_mach_fill_tone(struct sof_softc *sc, int slot, int chans)
{
	static const int32_t q[13] = {
		0, 140151432, 277904834, 410903207, 536870912, 653652607,
		759250125, 851856663, 929887697, 992008094, 1037154959,
		1064555814, 1073741824,
	};
	struct sof_pcm *p = &sc->pcm[slot];
	int32_t *b = p->buf.vaddr, v;
	uint32_t i, frames;
	int k;

	frames = p->bufsize / p->frame_bytes;
	for (i = 0; i < frames; i++) {
		k = i % 48;
		v = k < 12 ? q[k] : k < 24 ? q[24 - k] : k < 36 ? -q[k - 24] :
		    -q[48 - k];
		v = v / 5;	/* 2^30 / 5: 0.1 of 2^31 */
		b[2 * i] = (chans & 1) ? v : 0;
		b[2 * i + 1] = (chans & 2) ? v : 0;
	}
	bus_dmamap_sync(p->buf.tag, p->buf.map, BUS_DMASYNC_PREWRITE);
}

static int
sof_sysctl_spk_test(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	struct sof_mach_stream *ms = &sof_spk_test_ms;
	char buf[64], cmd[16], which[16];
	uint64_t err0, ipc0;
	struct sbuf sb;
	uint32_t tidx;
	int error, n, chans, i, ok;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	which[0] = '\0';
	if (sscanf(buf, "%15s %d %15s", cmd, &n, which) < 2 || n < 1 ||
	    n > 100000)
		return (EINVAL);
	chans = strcmp(which, "left") == 0 ? 1 :
	    strcmp(which, "right") == 0 ? 2 : 3;
	if (sc->detaching || sc->fw_state != SOF_FW_READY)
		return (ENXIO);
	error = sof_mach_tidx(sc, SOF_IPC_STREAM_PLAYBACK, &tidx);
	if (error != 0)
		return (error);
	sbuf_new(&sb, NULL, 1024, SBUF_AUTOEXTEND);
	sx_xlock(&sc->pcm_sx);
	ipc0 = sc->cnt_ipc_error + sc->cnt_ipc_timeout;
	err0 = 0;
	ok = 0;
	if (strcmp(cmd, "tone") == 0) {
		error = sof_mach_open(sc, ms, &sof_sdw_dais[0], 0, tidx,
		    SOF_IPC_FRAME_S32_LE, 49152, 12288);
		if (error == 0) {
			err0 = sof_mach_sdw_errors(ms);
			sof_mach_fill_tone(sc, 0, chans);
			error = sof_mach_start(sc, ms);
		}
		for (i = 0; error == 0 && i < n; i++) {
			pause_sbt("spktone", SBT_1S, 0, 0);
			if (sc->detaching || sc->fw_state != SOF_FW_READY)
				error = ENXIO;
		}
		if (error == 0) {
			sbuf_printf(&sb, "tone %d s (%s), ALH streams %d/%d: ",
			    n, chans == 1 ? "left" : chans == 2 ? "right" :
			    "both", ms->alh[1], ms->alh[2]);
			sbuf_printf(&sb, "%ju positions, %ju bytes",
			    (uintmax_t)sc->pcm[0].nposn,
			    (uintmax_t)(sc->pcm[0].bytes -
			    sc->pcm[0].bytes_first));
			sof_mach_codec_report(ms, &sb);
		}
		(void)sof_mach_close(sc, ms);
	} else if (strcmp(cmd, "cycle") == 0) {
		error = sof_mach_open(sc, ms, &sof_sdw_dais[0], 0, tidx,
		    SOF_IPC_FRAME_S32_LE, 49152, 12288);
		if (error == 0) {
			err0 = sof_mach_sdw_errors(ms);
			sof_mach_fill_tone(sc, 0, 3);
		}
		for (i = 0; error == 0 && i < n; i++) {
			error = sof_mach_start(sc, ms);
			if (error == 0) {
				pause_sbt("spkcyc", 100 * SBT_1MS, 0, 0);
				if (sc->pcm[0].nposn < 2)
					error = EIO;
			}
			if (sof_mach_stop(sc, ms) != 0 && error == 0)
				error = EIO;
			if (error == 0)
				ok++;
		}
		sbuf_printf(&sb, "cycle %d: %d start/stop cycles done", n, ok);
		(void)sof_mach_close(sc, ms);
	} else
		error = EINVAL;
	sbuf_printf(&sb, "\n  IPC errors %ju, SoundWire errors %ju, xruns %u, "
	    "error %d", (uintmax_t)(sc->cnt_ipc_error + sc->cnt_ipc_timeout -
	    ipc0), (uintmax_t)(ms->st.nm ? sof_mach_sdw_errors(ms) - err0 : 0),
	    sc->pcm[0].xruns, error);
	sx_xunlock(&sc->pcm_sx);
	if (sbuf_finish(&sb) == 0) {
		strlcpy(sc->spk_test_result, sbuf_data(&sb),
		    sizeof(sc->spk_test_result));
		device_printf(sc->dev, "spk test: %s\n", sbuf_data(&sb));
	}
	sbuf_delete(&sb);
	return (error);
}

/*
 * The microphone link, with the capture port overridable for bring-up
 * (dev.sof.N.mic_port): the firmware tables describe every RT714 port the
 * same way, so the port the microphones use is found by trying.
 */
static int sof_mic_port = 4;
static struct sof_mach_stream sof_mic_test_ms;

const struct sof_sdw_dai *
sof_mach_mic_dai(void)
{
	static struct sof_sdw_dai d;

	d = sof_sdw_dais[1];
	d.port = sof_mic_port;
	return (&d);
}

/*
 * Write "rec <s>" to record the microphones for <s> seconds, or "loop
 * <s>" to play the speaker tone and record at the same time. The last
 * 128 ms (S32_LE stereo) land in dev.sof.N.pcm_capture.
 */
static int
sof_sysctl_mic_test(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	struct sof_mach_stream *mic = &sof_mic_test_ms;
	struct sof_mach_stream *spk = &sof_spk_test_ms;
	char buf[64], cmd[16];
	uint32_t ptidx, ctidx;
	uint64_t ipc0;
	struct sbuf sb;
	int error, n, i;
	bool loop;

	buf[0] = '\0';
	error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (sscanf(buf, "%15s %d", cmd, &n) != 2 || n < 1 || n > 3600)
		return (EINVAL);
	if (strcmp(cmd, "rec") == 0)
		loop = false;
	else if (strcmp(cmd, "loop") == 0)
		loop = true;
	else
		return (EINVAL);
	if (sc->detaching || sc->fw_state != SOF_FW_READY)
		return (ENXIO);
	if (sof_mach_tidx(sc, SOF_IPC_STREAM_CAPTURE, &ctidx) != 0 ||
	    sof_mach_tidx(sc, SOF_IPC_STREAM_PLAYBACK, &ptidx) != 0)
		return (ENOENT);
	sbuf_new(&sb, NULL, 1024, SBUF_AUTOEXTEND);
	sx_xlock(&sc->pcm_sx);
	ipc0 = sc->cnt_ipc_error + sc->cnt_ipc_timeout;
	error = sof_mach_open(sc, mic, sof_mach_mic_dai(), 1, ctidx,
	    SOF_IPC_FRAME_S32_LE, 49152, 12288);
	if (error == 0 && loop) {
		error = sof_mach_open(sc, spk, &sof_sdw_dais[0], 0, ptidx,
		    SOF_IPC_FRAME_S32_LE, 49152, 12288);
		if (error == 0)
			sof_mach_fill_tone(sc, 0, 3);
	}
	if (error == 0) {
		memset(sc->pcm[1].buf.vaddr, 0, sc->pcm[1].bufsize);
		error = sof_mach_start(sc, mic);
	}
	if (error == 0 && loop)
		error = sof_mach_start(sc, spk);
	for (i = 0; error == 0 && i < n; i++) {
		pause_sbt("mictest", SBT_1S, 0, 0);
		if (sc->detaching || sc->fw_state != SOF_FW_READY)
			error = ENXIO;
	}
	if (error == 0) {
		/* Stop capture first, so its buffer ends with sound. */
		(void)sof_mach_stop(sc, mic);
		sof_pcm_snapshot(sc, 1);
		sbuf_printf(&sb, "%s %d s, microphone port %d, ALH stream %d: "
		    "%ju capture positions, %ju bytes", cmd, n, sof_mic_port,
		    mic->alh[0], (uintmax_t)sc->pcm[1].nposn,
		    (uintmax_t)(sc->pcm[1].bytes - sc->pcm[1].bytes_first));
		if (loop)
			sbuf_printf(&sb, "; %ju playback positions",
			    (uintmax_t)sc->pcm[0].nposn);
		sof_mach_codec_report(mic, &sb);
		if (loop)
			sof_mach_codec_report(spk, &sb);
	}
	if (loop)
		(void)sof_mach_close(sc, spk);
	(void)sof_mach_close(sc, mic);
	sbuf_printf(&sb, "\n  IPC errors %ju, capture xruns %u, error %d",
	    (uintmax_t)(sc->cnt_ipc_error + sc->cnt_ipc_timeout - ipc0),
	    sc->pcm[1].xruns, error);
	sx_xunlock(&sc->pcm_sx);
	if (sbuf_finish(&sb) == 0) {
		strlcpy(sc->spk_test_result, sbuf_data(&sb),
		    sizeof(sc->spk_test_result));
		device_printf(sc->dev, "mic test: %s\n", sbuf_data(&sb));
	}
	sbuf_delete(&sb);
	return (error);
}

void
sof_mach_attach(struct sof_softc *sc)
{
	struct sysctl_oid_list *kids;

	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	sc->speaker_enable = 1;
	TUNABLE_INT_FETCH("hw.sof.speaker", &sc->speaker_enable);
	SYSCTL_ADD_INT(&sc->sysctl_ctx, kids, OID_AUTO, "speaker", CTLFLAG_RW,
	    &sc->speaker_enable, 0,
	    "0: never start the speaker link (silent testing; hw.sof.speaker)");
	/* pcm(4) on the speaker link (T14, sof_sound.c). */
	(void)device_add_child(sc->dev, "pcm", DEVICE_UNIT_ANY);
	bus_attach_children(sc->dev);
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "spk_test",
	    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_spk_test, "A",
	    "Write \"tone <s> [left|right|both]\" or \"cycle <n>\" to play "
	    "a 1 kHz test tone through the speakers");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "mic_test",
	    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_mic_test, "A",
	    "Write \"rec <s>\" or \"loop <s>\" (tone out, microphones in); "
	    "the capture is in pcm_capture, the result in spk_test_result");
	SYSCTL_ADD_INT(&sc->sysctl_ctx, kids, OID_AUTO, "mic_port",
	    CTLFLAG_RW, &sof_mic_port, 0, "RT714 data port of the microphones");
	SYSCTL_ADD_INT(&sc->sysctl_ctx, kids, OID_AUTO, "spk_test_nosdw",
	    CTLFLAG_RW, &sof_spk_test_nosdw, 0,
	    "Debug: run spk_test with the SoundWire channels off");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, kids, OID_AUTO, "spk_test_result",
	    CTLFLAG_RD, sc->spk_test_result, 0, "Result of the last spk_test");
}
