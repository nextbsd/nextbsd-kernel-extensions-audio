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
 *
 * NHLT decoder.  Written for NextBSD from the ACPICA table layout
 * (actbl2.h); see nhlt.h.
 */

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <string.h>
#endif

#include "nhlt.h"

#define	ACPI_HDR_LEN		36
#define	NHLT_EP_FIXED_LEN	19	/* Length .. VirtualBusId */
#define	NHLT_WFX_LEN		40	/* WAVEFORMATEXTENSIBLE */

struct cur {
	const uint8_t	*p;
	size_t		 len;
	size_t		 off;
	int		 bad;
};

static int
need(struct cur *c, size_t n)
{
	if (c->bad || c->off > c->len || c->len - c->off < n) {
		c->bad = 1;
		return (0);
	}
	return (1);
}

static uint8_t
rd8(struct cur *c)
{
	if (!need(c, 1))
		return (0);
	return (c->p[c->off++]);
}

static uint16_t
rd16(struct cur *c)
{
	uint16_t v;

	if (!need(c, 2))
		return (0);
	v = c->p[c->off] | (uint16_t)c->p[c->off + 1] << 8;
	c->off += 2;
	return (v);
}

static uint32_t
rd32(struct cur *c)
{
	uint32_t v;

	if (!need(c, 4))
		return (0);
	v = (uint32_t)c->p[c->off] | (uint32_t)c->p[c->off + 1] << 8 |
	    (uint32_t)c->p[c->off + 2] << 16 | (uint32_t)c->p[c->off + 3] << 24;
	c->off += 4;
	return (v);
}

static void
skip(struct cur *c, size_t n)
{
	if (need(c, n))
		c->off += n;
}

static int
array_mics(uint8_t array_type)
{
	switch (array_type & 0x0f) {
	case NHLT_ARRAY_LINEAR2_SMALL:
	case NHLT_ARRAY_LINEAR2_BIG:
		return (2);
	case NHLT_ARRAY_LINEAR4_GEO1:
	case NHLT_ARRAY_PLANAR4_LSHAPED:
	case NHLT_ARRAY_LINEAR4_GEO2:
		return (4);
	default:
		return (-1);
	}
}

static void
decode_devcfg(const uint8_t *cfg, uint32_t size, struct nhlt_endpoint *ep)
{
	ep->mic_count = -1;
	if (size >= 1) {
		ep->has_virtual_slot = 1;
		ep->virtual_slot = cfg[0];
	}
	if (size >= 2) {
		ep->has_config_type = 1;
		ep->config_type = cfg[1];
	}
	if (size >= 3 && ep->config_type == NHLT_CONFIG_MICARRAY) {
		ep->has_array_type = 1;
		ep->array_type = cfg[2];
		if ((cfg[2] & 0x0f) == NHLT_ARRAY_VENDOR) {
			if (size >= 4)
				ep->mic_count = cfg[3];
		} else
			ep->mic_count = array_mics(cfg[2]);
	}
}

static void
decode_endpoint(struct cur *c, size_t end, struct nhlt_endpoint *ep)
{
	struct nhlt_format *f;
	struct cur e;
	uint32_t i, n;

	/* Work inside the endpoint only. */
	e.p = c->p;
	e.len = end;
	e.off = c->off;
	e.bad = 0;

	ep->offset = (uint32_t)e.off;
	ep->length = rd32(&e);
	ep->link_type = rd8(&e);
	ep->instance_id = rd8(&e);
	ep->vendor_id = rd16(&e);
	ep->device_id = rd16(&e);
	ep->revision_id = rd16(&e);
	ep->subsystem_id = rd32(&e);
	ep->device_type = rd8(&e);
	ep->direction = rd8(&e);
	ep->virtual_bus_id = rd8(&e);
	ep->mic_count = -1;
	ep->ndevices = -1;

	/* Device-specific configuration. */
	ep->devcfg_size = rd32(&e);
	if (need(&e, ep->devcfg_size)) {
		decode_devcfg(e.p + e.off, ep->devcfg_size, ep);
		e.off += ep->devcfg_size;
	}

	/* Formats. */
	ep->nformats = rd8(&e);
	for (i = 0; i < ep->nformats && !e.bad; i++) {
		struct nhlt_format tmp;

		f = i < NHLT_MAX_FORMATS ? &ep->formats[i] : &tmp;
		if (!need(&e, NHLT_WFX_LEN))
			break;
		f->format_tag = rd16(&e);
		f->channels = rd16(&e);
		f->rate = rd32(&e);
		f->avg_bytes_per_sec = rd32(&e);
		f->block_align = rd16(&e);
		f->bits = rd16(&e);
		(void)rd16(&e);			/* cbSize */
		f->valid_bits = rd16(&e);
		f->channel_mask = rd32(&e);
		memcpy(f->subformat, e.p + e.off, 16);
		e.off += 16;
		f->blob_size = rd32(&e);
		f->blob_offset = (uint32_t)e.off;
		skip(&e, f->blob_size);
		if (e.bad)
			break;
		if (f->channels > ep->max_channels)
			ep->max_channels = f->channels;
		if (i < NHLT_MAX_FORMATS)
			ep->nformats_decoded = i + 1;
	}

	/* Optional DevicesInfo: only if the endpoint has bytes left. */
	if (!e.bad && e.off < ep->offset + (size_t)ep->length) {
		n = rd8(&e);
		if (!e.bad)
			ep->ndevices = (int)n;
	}
}

int
nhlt_decode(const uint8_t *tbl, size_t len, struct nhlt_info *out)
{
	struct cur c;
	uint32_t tlen, eplen;
	unsigned int i;
	size_t end;

	memset(out, 0, sizeof(*out));
	if (len < ACPI_HDR_LEN + 1 || memcmp(tbl, "NHLT", 4) != 0)
		return (EINVAL);

	tlen = (uint32_t)tbl[4] | (uint32_t)tbl[5] << 8 |
	    (uint32_t)tbl[6] << 16 | (uint32_t)tbl[7] << 24;
	if (tlen < len)
		len = tlen;
	else if (tlen > len)
		out->truncated = 1;

	c.p = tbl;
	c.len = len;
	c.off = ACPI_HDR_LEN;
	c.bad = 0;

	out->nendpoints = rd8(&c);
	for (i = 0; i < out->nendpoints; i++) {
		if (!need(&c, NHLT_EP_FIXED_LEN))
			break;
		eplen = (uint32_t)c.p[c.off] | (uint32_t)c.p[c.off + 1] << 8 |
		    (uint32_t)c.p[c.off + 2] << 16 |
		    (uint32_t)c.p[c.off + 3] << 24;
		if (eplen < NHLT_EP_FIXED_LEN || eplen > c.len - c.off) {
			c.bad = 1;
			break;
		}
		end = c.off + eplen;
		if (i < NHLT_MAX_ENDPOINTS) {
			decode_endpoint(&c, end, &out->endpoints[i]);
			out->nendpoints_decoded = i + 1;
		}
		c.off = end;
	}
	if (c.bad)
		out->truncated = 1;
	else if (c.len - c.off >= 4) {
		out->has_oed = 1;
		out->oed_size = rd32(&c);
	}
	return (0);
}

int
nhlt_dmic_endpoints(const struct nhlt_info *ni, int *mics)
{
	const struct nhlt_endpoint *ep;
	unsigned int i;
	int n, m;

	n = 0;
	m = -1;
	for (i = 0; i < ni->nendpoints_decoded; i++) {
		ep = &ni->endpoints[i];
		if (ep->link_type != NHLT_LINK_PDM ||
		    ep->direction != NHLT_DIR_CAPTURE)
			continue;
		n++;
		if (ep->mic_count > m)
			m = ep->mic_count;
		else if (ep->mic_count < 0 && ep->max_channels > m)
			m = ep->max_channels;
	}
	if (mics != NULL)
		*mics = m;
	return (n);
}

const char *
nhlt_link_name(uint8_t t)
{
	switch (t) {
	case NHLT_LINK_HDA:	return ("HDA");
	case NHLT_LINK_DSP:	return ("DSP");
	case NHLT_LINK_PDM:	return ("PDM (DMIC)");
	case NHLT_LINK_SSP:	return ("SSP (I2S)");
	case NHLT_LINK_SLIMBUS:	return ("SLIMbus");
	case NHLT_LINK_SDW:	return ("SoundWire");
	case NHLT_LINK_UAOL:	return ("UAOL");
	default:		return ("unknown");
	}
}

const char *
nhlt_dir_name(uint8_t d)
{
	switch (d) {
	case NHLT_DIR_RENDER:		return ("render");
	case NHLT_DIR_CAPTURE:		return ("capture");
	case NHLT_DIR_RENDER_LOOPBACK:	return ("render+loopback");
	case NHLT_DIR_RENDER_FEEDBACK:	return ("render feedback");
	default:			return ("unknown");
	}
}

const char *
nhlt_array_name(uint8_t a)
{
	switch (a & 0x0f) {
	case NHLT_ARRAY_LINEAR2_SMALL:	return ("linear 2-mic, small");
	case NHLT_ARRAY_LINEAR2_BIG:	return ("linear 2-mic, big");
	case NHLT_ARRAY_LINEAR4_GEO1:	return ("linear 4-mic, geometry 1");
	case NHLT_ARRAY_PLANAR4_LSHAPED: return ("planar 4-mic, L-shaped");
	case NHLT_ARRAY_LINEAR4_GEO2:	return ("linear 4-mic, geometry 2");
	case NHLT_ARRAY_VENDOR:		return ("vendor-defined");
	default:			return ("unknown");
	}
}
