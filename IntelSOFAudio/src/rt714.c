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
 * rt714: the Realtek RT714 SoundWire microphone codec (E39 T12), written
 * from the MIPI SDCA specification: the part is driven through its
 * standard SDCA controls, which were mapped on the XPS 13 9320 with the
 * regmap. Linux's rt715-sdca driver is GPL-only and was not used.
 *
 * SDCA alone leaves the ADCs on the (unconnected) analog inputs, and port
 * 6 then carries white noise at about -79 dBFS. Four vendor registers,
 * read and written through MBQ as (nid << 20) | reg, route the DMICs:
 *   0x2000000  product number; bits 3:0 are the hardware revision;
 *   0x2000036  bits 6,4,2 (+ bit 0 on revision 1) turn GPIO 4/5/6 into
 *              the DMIC3/DMIC4 clock and data pins; 0x2000037 bit 6 too
 *              on revision 1;
 *   0x2000044  bit 0 triggers DFLL calibration (self-clearing);
 *   0x2000039  SoundWire input select: 0xa500 puts ADC 09/08 on port 6;
 *   0x6100000  ADC input muxes, 4 bits each: ADC 22 (bits 15:12, feeds
 *              ADC 09) and ADC 23 (bits 11:8, feeds ADC 08); 6 = DMIC3,
 *              7 = DMIC4. The laptop's two microphones are DMIC3/DMIC4, as
 *              in alsa-ucm-conf's rt715-sdca init.
 *
 * The microphone function is function 2. Its controls used here:
 *   power domain entities 0x11, 0x18, 0x23 and 0x36: REQUESTED_PS (0x01)
 *     and ACTUAL_PS (0x10); with 0x18 off the microphones read zero;
 *   feature units 0x02, 0x06 and 0x0a: MUTE (0x01) and the 16-bit
 *     CHANNEL_VOLUME (0x02, MBQ, Q7.8 dB), channels 1 and 2;
 *   clock sources 0x01, 0x04 and 0x08: SAMPLE_FREQ_INDEX (0x10, 9 = 48 kHz).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include "sdw.h"
#include "sdw_sdca.h"

#define	RT714_FUNC			2
#define	SDCA_CTL_REQUESTED_PS		0x01
#define	SDCA_CTL_ACTUAL_PS		0x10
#define	SDCA_CTL_FU_MUTE		0x01
#define	SDCA_CTL_FU_VOLUME		0x02
#define	SDCA_CTL_SAMPLE_FREQ_INDEX	0x10
#define	SDCA_PS0			0
#define	SDCA_PS3			3
#define	SDCA_RATE_48K			0x09

#define	RT714_VREG(nid, reg)		(((uint32_t)(nid) << 20) | (reg))
#define	RT714_PRODUCT_NUM		RT714_VREG(0x20, 0x00)
#define	RT714_AD_FUNC_EN		RT714_VREG(0x20, 0x36)
#define	RT714_REV_1			RT714_VREG(0x20, 0x37)
#define	RT714_SDW_INPUT_SEL		RT714_VREG(0x20, 0x39)
#define	RT714_DFLL_VAD			RT714_VREG(0x20, 0x44)
#define	RT714_ADC_MUX			RT714_VREG(0x61, 0x00)
#define	RT714_SDW_INPUT_PORT6		0xa500
#define	RT714_MUX_DMIC3			6
#define	RT714_MUX_DMIC4			7

static const uint8_t rt714_pde[] = { 0x11, 0x18, 0x23, 0x36 };
static const uint8_t rt714_fu[] = { 0x02, 0x06, 0x0a };
static const uint8_t rt714_cs[] = { 0x01, 0x04, 0x08 };

struct rt714_softc {
	device_t		 dev;
	struct sdw_slave	*s;
	int			 gain_db;
	bool			 powered;
	int			 ps_ms;
	uint32_t		 prepares;
	uint32_t		 errors;
};

static int
rt714_write(struct rt714_softc *sc, int ent, int ctl, int ch, uint8_t v)
{
	return (sdw_regmap_write(sc->s, sdw_sdca_ctl(RT714_FUNC, ent, ctl, ch),
	    v));
}

static int
rt714_read(struct rt714_softc *sc, int ent, int ctl, int ch, uint8_t *v)
{
	return (sdw_regmap_read(sc->s, sdw_sdca_ctl(RT714_FUNC, ent, ctl, ch),
	    v));
}

static int
rt714_set_power(struct rt714_softc *sc, uint8_t ps)
{
	sbintime_t t0, end;
	unsigned int i;
	uint8_t v;
	int error;

	t0 = sbinuptime();
	for (i = 0; i < nitems(rt714_pde); i++) {
		error = rt714_write(sc, rt714_pde[i], SDCA_CTL_REQUESTED_PS, 0,
		    ps);
		if (error != 0)
			return (error);
	}
	end = t0 + SBT_1S;
	for (i = 0; i < nitems(rt714_pde); i++) {
		for (;;) {
			error = rt714_read(sc, rt714_pde[i], SDCA_CTL_ACTUAL_PS,
			    0, &v);
			if (error != 0)
				return (error);
			if (v == ps)
				break;
			if (sbinuptime() > end) {
				device_printf(sc->dev, "power domain 0x%02x "
				    "stays in PS%u, not PS%u\n", rt714_pde[i],
				    v, ps);
				return (ETIMEDOUT);
			}
			pause_sbt("rt714ps", SBT_1MS, 0, 0);
		}
	}
	sc->ps_ms = (int)sbttoms(sbinuptime() - t0);
	return (0);
}

static int
rt714_vreg_update(struct rt714_softc *sc, uint32_t reg, uint32_t mask,
    uint32_t val)
{
	uint32_t v;
	int error;

	error = sdw_regmap_mbq_read(sc->s, reg, 2, &v);
	if (error == 0 && (v & mask) != val)
		error = sdw_regmap_mbq_write(sc->s, reg, 2, (v & ~mask) | val);
	return (error);
}

/* DMIC3/DMIC4 through ADC 09/08 onto source port 6 (see the top). */
static int
rt714_route_dmics(struct rt714_softc *sc)
{
	uint32_t rev;
	int error;

	error = sdw_regmap_mbq_read(sc->s, RT714_PRODUCT_NUM, 2, &rev);
	if (error != 0)
		return (error);
	rev &= 0xf;
	if (rev == 0)
		error = rt714_vreg_update(sc, RT714_AD_FUNC_EN, 0x54, 0x54);
	else {
		error = rt714_vreg_update(sc, RT714_AD_FUNC_EN, 0x55, 0x55);
		if (error == 0)
			error = rt714_vreg_update(sc, RT714_REV_1, 0x40, 0x40);
	}
	if (error == 0)
		error = rt714_vreg_update(sc, RT714_DFLL_VAD, 0x1, 0x1);
	if (error == 0)
		error = sdw_regmap_mbq_write(sc->s, RT714_SDW_INPUT_SEL, 2,
		    RT714_SDW_INPUT_PORT6);
	if (error == 0)
		error = rt714_vreg_update(sc, RT714_ADC_MUX, 0xff00,
		    RT714_MUX_DMIC3 << 12 | RT714_MUX_DMIC4 << 8);
	return (error);
}

static int
rt714_mute(device_t dev, bool mute)
{
	struct rt714_softc *sc = device_get_softc(dev);
	unsigned int i;
	int ch, error;

	for (i = 0; i < nitems(rt714_fu); i++)
		for (ch = 1; ch <= 2; ch++) {
			error = rt714_write(sc, rt714_fu[i], SDCA_CTL_FU_MUTE,
			    ch, mute ? 1 : 0);
			if (error != 0) {
				sc->errors++;
				return (error);
			}
		}
	return (0);
}

/*
 * DMICs routed, 48 kHz, gain set, power domains to PS0, then unmuted:
 * capture is safe.
 */
static int
rt714_prepare(device_t dev)
{
	struct rt714_softc *sc = device_get_softc(dev);
	unsigned int i;
	uint32_t vol;
	int ch, error;

	error = rt714_route_dmics(sc);
	for (i = 0; i < nitems(rt714_cs) && error == 0; i++)
		error = rt714_write(sc, rt714_cs[i], SDCA_CTL_SAMPLE_FREQ_INDEX,
		    0, SDCA_RATE_48K);
	vol = (uint32_t)(sc->gain_db * 256) & 0xffff;
	for (i = 0; i < nitems(rt714_fu) && error == 0; i++)
		for (ch = 1; ch <= 2 && error == 0; ch++)
			error = sdw_regmap_mbq_write(sc->s,
			    sdw_sdca_ctl(RT714_FUNC, rt714_fu[i],
			    SDCA_CTL_FU_VOLUME, ch), 2, vol);
	if (error == 0)
		error = rt714_set_power(sc, SDCA_PS0);
	if (error == 0)
		error = rt714_mute(dev, false);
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
rt714_deprepare(device_t dev)
{
	struct rt714_softc *sc = device_get_softc(dev);
	int error;

	error = rt714_mute(dev, true);
	if (error == 0)
		error = rt714_set_power(sc, SDCA_PS3);
	if (error != 0)
		sc->errors++;
	sc->powered = false;
	return (error);
}

/* Capture has nothing to pop: mute stays as prepare left it. */
static int
rt714_stream_mute(device_t dev, bool mute)
{
	return (0);
}

static int
rt714_status(device_t dev, char *buf, size_t len)
{
	struct rt714_softc *sc = device_get_softc(dev);
	uint8_t ps[nitems(rt714_pde)], m[nitems(rt714_fu)];
	unsigned int i;
	int error;

	error = 0;
	for (i = 0; i < nitems(rt714_pde) && error == 0; i++)
		error = rt714_read(sc, rt714_pde[i], SDCA_CTL_ACTUAL_PS, 0,
		    &ps[i]);
	for (i = 0; i < nitems(rt714_fu) && error == 0; i++)
		error = rt714_read(sc, rt714_fu[i], SDCA_CTL_FU_MUTE, 1, &m[i]);
	if (error != 0) {
		snprintf(buf, len, "not readable (%d)", error);
		return (error);
	}
	snprintf(buf, len, "power PS%u/PS%u/PS%u/PS%u, mute %u/%u/%u, gain %d "
	    "dB", ps[0], ps[1], ps[2], ps[3], m[0], m[1], m[2], sc->gain_db);
	return (0);
}

static const struct sdw_codec_ops rt714_ops = {
	.prepare = rt714_prepare,
	.mute = rt714_stream_mute,
	.deprepare = rt714_deprepare,
	.status = rt714_status,
};

static int
rt714_sysctl_status(SYSCTL_HANDLER_ARGS)
{
	struct rt714_softc *sc = arg1;
	char buf[128];

	if (sc->s->status != SDW_SLAVE_ATTACHED)
		strlcpy(buf, "not attached", sizeof(buf));
	else
		(void)rt714_status(sc->dev, buf, sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static int
rt714_sysctl_power(SYSCTL_HANDLER_ARGS)
{
	struct rt714_softc *sc = arg1;
	int error, val;

	val = sc->powered;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (sc->s->status != SDW_SLAVE_ATTACHED)
		return (ENXIO);
	return (val ? rt714_prepare(sc->dev) : rt714_deprepare(sc->dev));
}

static int
rt714_probe(device_t dev)
{
	struct sdw_slave *s = device_get_ivars(dev);

	if (s == NULL || s->id.mfg_id != 0x025d || s->id.part_id != 0x0714)
		return (ENXIO);
	device_set_descf(dev, "Realtek RT714 SoundWire microphone codec "
	    "(link %d)", s->bus->link_id);
	return (BUS_PROBE_DEFAULT);
}

static int
rt714_attach(device_t dev)
{
	struct rt714_softc *sc = device_get_softc(dev);
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *kids;

	sc->dev = dev;
	sc->s = device_get_ivars(dev);
	sc->gain_db = 0;
	TUNABLE_INT_FETCH("hw.rt714.gain_db", &sc->gain_db);
	if (sc->gain_db > 30)
		sc->gain_db = 30;
	if (sc->gain_db < -30)
		sc->gain_db = -30;
	ctx = device_get_sysctl_ctx(dev);
	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "codec",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rt714_sysctl_status, "A", "Power, mute and gain, live");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "power",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    rt714_sysctl_power, "I", "Write 1 to power up, 0 down");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "gain_db", CTLFLAG_RW,
	    &sc->gain_db, 0, "Microphone gain for the next stream (dB)");
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "power_ms", CTLFLAG_RD,
	    &sc->ps_ms, 0, "Time the last power state change took");
	SYSCTL_ADD_U32(ctx, kids, OID_AUTO, "errors", CTLFLAG_RD,
	    &sc->errors, 0, "Register access errors");
	sdw_regmap_sysctl(sc->s, ctx, kids);
	sc->s->codec = dev;
	sc->s->codec_ops = &rt714_ops;
	return (0);
}

static int
rt714_detach(device_t dev)
{
	struct rt714_softc *sc = device_get_softc(dev);

	sc->s->codec_ops = NULL;
	sc->s->codec = NULL;
	sdw_regmap_detach(sc->s);
	return (0);
}

static device_method_t rt714_methods[] = {
	DEVMETHOD(device_probe,		rt714_probe),
	DEVMETHOD(device_attach,	rt714_attach),
	DEVMETHOD(device_detach,	rt714_detach),
	DEVMETHOD_END
};

static driver_t rt714_driver = {
	"rt714mic",
	rt714_methods,
	sizeof(struct rt714_softc),
};

DRIVER_MODULE(rt714mic, intelsdw, rt714_driver, NULL, NULL);
