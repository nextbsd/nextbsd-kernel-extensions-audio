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
 * rt1316: the Realtek RT1316 SoundWire smart amplifier (E39 T11), written
 * from the MIPI SDCA specification only: the part is driven through its
 * standard SDCA controls, which were mapped on the XPS 13 9320 with the
 * regmap (dev.sdw.N.reg). Linux's rt1316-sdw.c is GPL-only and was not
 * used, and no vendor-specific registers are written.
 *
 * The SmartAmp function is function 4. Its controls used here:
 *   power domain entities 0x31-0x34: REQUESTED_PS (control 0x01) and
 *     ACTUAL_PS (control 0x10); PS0 is on, PS3 off;
 *   feature unit 0x03: MUTE (control 0x01) and the 16-bit CHANNEL_VOLUME
 *     (control 0x02, MBQ, Q7.8 dB), channels 1 and 2;
 *   clock source 0x21: SAMPLE_FREQ_INDEX (control 0x10), 9 = 48 kHz.
 *
 * The amp stays muted at a moderate gain (hw.rt1316.volume_db, default
 * -6 dB) until the machine layer unmutes it with the stream running, and
 * is muted and powered down again when the stream stops.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include "sdw.h"
#include "sdw_sdca.h"

#define	RT1316_FUNC			4
#define	RT1316_FU			0x03
#define	RT1316_CS			0x21
#define	SDCA_CTL_REQUESTED_PS		0x01
#define	SDCA_CTL_ACTUAL_PS		0x10
#define	SDCA_CTL_FU_MUTE		0x01
#define	SDCA_CTL_FU_VOLUME		0x02
#define	SDCA_CTL_SAMPLE_FREQ_INDEX	0x10
#define	SDCA_PS0			0
#define	SDCA_PS3			3
#define	SDCA_RATE_48K			0x09

static const uint8_t rt1316_pde[] = { 0x31, 0x32, 0x33, 0x34 };

struct rt1316_softc {
	device_t		 dev;
	struct sdw_slave	*s;
	int			 volume_db;
	bool			 powered;
	bool			 muted;
	uint32_t		 prepares;
	int			 ps_ms;		/* last power state change */
	uint32_t		 errors;
	char			 last[160];
};

static int
rt1316_ctl_write(struct rt1316_softc *sc, int ent, int ctl, int ch,
    uint8_t v)
{
	return (sdw_regmap_write(sc->s, sdw_sdca_ctl(RT1316_FUNC, ent, ctl,
	    ch), v));
}

static int
rt1316_ctl_read(struct rt1316_softc *sc, int ent, int ctl, int ch,
    uint8_t *v)
{
	return (sdw_regmap_read(sc->s, sdw_sdca_ctl(RT1316_FUNC, ent, ctl,
	    ch), v));
}

/*
 * Every power domain to `ps', then wait until they are all there; the
 * amp takes a few hundred ms to reach PS0, so allow a second.
 */
static int
rt1316_set_power(struct rt1316_softc *sc, uint8_t ps)
{
	sbintime_t t0, end;
	unsigned int i;
	uint8_t v;
	int error;

	t0 = sbinuptime();
	for (i = 0; i < nitems(rt1316_pde); i++) {
		error = rt1316_ctl_write(sc, rt1316_pde[i],
		    SDCA_CTL_REQUESTED_PS, 0, ps);
		if (error != 0)
			return (error);
	}
	end = t0 + SBT_1S;
	for (i = 0; i < nitems(rt1316_pde); i++) {
		for (;;) {
			error = rt1316_ctl_read(sc, rt1316_pde[i],
			    SDCA_CTL_ACTUAL_PS, 0, &v);
			if (error != 0)
				return (error);
			if (v == ps)
				break;
			if (sbinuptime() > end) {
				device_printf(sc->dev, "power domain 0x%02x "
				    "stays in PS%u, not PS%u\n", rt1316_pde[i],
				    v, ps);
				return (ETIMEDOUT);
			}
			pause_sbt("rt1316ps", SBT_1MS, 0, 0);
		}
	}
	sc->ps_ms = (int)sbttoms(sbinuptime() - t0);
	return (0);
}

static int
rt1316_mute(device_t dev, bool mute)
{
	struct rt1316_softc *sc = device_get_softc(dev);
	int ch, error;

	for (ch = 1; ch <= 2; ch++) {
		error = rt1316_ctl_write(sc, RT1316_FU, SDCA_CTL_FU_MUTE, ch,
		    mute ? 1 : 0);
		if (error != 0) {
			sc->errors++;
			return (error);
		}
	}
	sc->muted = mute;
	return (0);
}

/*
 * Before the stream: muted, gain set, 48 kHz, power domains to PS0.
 */
static int
rt1316_prepare(device_t dev)
{
	struct rt1316_softc *sc = device_get_softc(dev);
	uint32_t vol;
	int ch, error;

	error = rt1316_mute(dev, true);
	vol = (uint32_t)(sc->volume_db * 256) & 0xffff;	/* Q7.8 dB */
	for (ch = 1; ch <= 2 && error == 0; ch++)
		error = sdw_regmap_mbq_write(sc->s, sdw_sdca_ctl(RT1316_FUNC,
		    RT1316_FU, SDCA_CTL_FU_VOLUME, ch), 2, vol);
	if (error == 0)
		error = rt1316_ctl_write(sc, RT1316_CS,
		    SDCA_CTL_SAMPLE_FREQ_INDEX, 0, SDCA_RATE_48K);
	if (error == 0)
		error = rt1316_set_power(sc, SDCA_PS0);
	if (error != 0) {
		sc->errors++;
		device_printf(dev, "prepare failed: %d\n", error);
		return (error);
	}
	sc->powered = true;
	sc->prepares++;
	return (0);
}

static int
rt1316_deprepare(device_t dev)
{
	struct rt1316_softc *sc = device_get_softc(dev);
	int error;

	error = rt1316_mute(dev, true);
	if (error == 0)
		error = rt1316_set_power(sc, SDCA_PS3);
	if (error != 0)
		sc->errors++;
	sc->powered = false;
	return (error);
}

/* The amp's state, read back from the device now. */
static int
rt1316_status(device_t dev, char *buf, size_t len)
{
	struct rt1316_softc *sc = device_get_softc(dev);
	uint8_t ps[nitems(rt1316_pde)], m1, m2, rate;
	uint32_t v1, v2;
	unsigned int i;
	int error;

	error = 0;
	for (i = 0; i < nitems(rt1316_pde) && error == 0; i++)
		error = rt1316_ctl_read(sc, rt1316_pde[i], SDCA_CTL_ACTUAL_PS,
		    0, &ps[i]);
	if (error == 0)
		error = rt1316_ctl_read(sc, RT1316_FU, SDCA_CTL_FU_MUTE, 1, &m1);
	if (error == 0)
		error = rt1316_ctl_read(sc, RT1316_FU, SDCA_CTL_FU_MUTE, 2, &m2);
	if (error == 0)
		error = sdw_regmap_mbq_read(sc->s, sdw_sdca_ctl(RT1316_FUNC,
		    RT1316_FU, SDCA_CTL_FU_VOLUME, 1), 2, &v1);
	if (error == 0)
		error = sdw_regmap_mbq_read(sc->s, sdw_sdca_ctl(RT1316_FUNC,
		    RT1316_FU, SDCA_CTL_FU_VOLUME, 2), 2, &v2);
	if (error == 0)
		error = rt1316_ctl_read(sc, RT1316_CS,
		    SDCA_CTL_SAMPLE_FREQ_INDEX, 0, &rate);
	if (error != 0) {
		snprintf(buf, len, "not readable (%d)", error);
		return (error);
	}
	snprintf(buf, len, "power PS%u/PS%u/PS%u/PS%u, mute %u/%u, volume "
	    "%d/%d dB, rate index %u", ps[0], ps[1], ps[2], ps[3], m1, m2,
	    (int16_t)v1 / 256, (int16_t)v2 / 256, rate);
	return (0);
}

static const struct sdw_codec_ops rt1316_ops = {
	.prepare = rt1316_prepare,
	.mute = rt1316_mute,
	.deprepare = rt1316_deprepare,
	.status = rt1316_status,
};

static int
rt1316_sysctl_status(SYSCTL_HANDLER_ARGS)
{
	struct rt1316_softc *sc = arg1;
	char buf[160];

	if (sc->s->status != SDW_SLAVE_ATTACHED)
		strlcpy(buf, "not attached", sizeof(buf));
	else
		(void)rt1316_status(sc->dev, buf, sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

/* Write 1: power up (muted), 0: power down. Reads 1 when powered. */
static int
rt1316_sysctl_power(SYSCTL_HANDLER_ARGS)
{
	struct rt1316_softc *sc = arg1;
	int error, val;

	val = sc->powered;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (sc->s->status != SDW_SLAVE_ATTACHED)
		return (ENXIO);
	return (val ? rt1316_prepare(sc->dev) : rt1316_deprepare(sc->dev));
}

static int
rt1316_probe(device_t dev)
{
	struct sdw_slave *s = device_get_ivars(dev);

	if (s == NULL || s->id.mfg_id != 0x025d || s->id.part_id != 0x1316)
		return (ENXIO);
	device_set_descf(dev, "Realtek RT1316 SoundWire amplifier (link %d)",
	    s->bus->link_id);
	return (BUS_PROBE_DEFAULT);
}

static int
rt1316_attach(device_t dev)
{
	struct rt1316_softc *sc = device_get_softc(dev);
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *kids;

	sc->dev = dev;
	sc->s = device_get_ivars(dev);
	sc->volume_db = -6;
	TUNABLE_INT_FETCH("hw.rt1316.volume_db", &sc->volume_db);
	if (sc->volume_db > 0)
		sc->volume_db = 0;
	if (sc->volume_db < -60)
		sc->volume_db = -60;
	sc->muted = true;
	ctx = device_get_sysctl_ctx(dev);
	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "amp",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rt1316_sysctl_status, "A", "Power, mute, volume and rate, live");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "power",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    rt1316_sysctl_power, "I", "Write 1 to power up (muted), 0 down");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "volume_db", CTLFLAG_RW,
	    &sc->volume_db, 0, "Gain for the next stream (dB, -60..0)");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "power_ms", CTLFLAG_RD,
	    &sc->ps_ms, 0, "Time the last power state change took");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "prepares", CTLFLAG_RD,
	    &sc->prepares, 0, "Streams prepared");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "errors", CTLFLAG_RD,
	    &sc->errors, 0, "Register access errors");
	sdw_regmap_sysctl(sc->s, ctx, kids);
	sc->s->codec = dev;
	sc->s->codec_ops = &rt1316_ops;
	return (0);
}

static int
rt1316_detach(device_t dev)
{
	struct rt1316_softc *sc = device_get_softc(dev);

	sc->s->codec_ops = NULL;
	sc->s->codec = NULL;
	sdw_regmap_detach(sc->s);
	return (0);
}

static device_method_t rt1316_methods[] = {
	DEVMETHOD(device_probe,		rt1316_probe),
	DEVMETHOD(device_attach,	rt1316_attach),
	DEVMETHOD(device_detach,	rt1316_detach),
	DEVMETHOD_END
};

static driver_t rt1316_driver = {
	"rt1316amp",
	rt1316_methods,
	sizeof(struct rt1316_softc),
};

DRIVER_MODULE(rt1316amp, intelsdw, rt1316_driver, NULL, NULL);
