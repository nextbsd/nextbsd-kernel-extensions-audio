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
 * SoundWire DisCo properties from ACPI (E39 T8), read in the kernel.
 *
 * The controller is a child of the HD Audio device (\_SB.PC00.HDAS.SNDW,
 * _ADR 0x40000000). Its _DSD holds device properties (UUID daffd814-...)
 * and, through the hierarchical data extension (UUID dbb8e3e6-...), one
 * data package per link ("mipi-sdw-link-N-subproperties" -> "LNKN").
 * Each peripheral is a child device with a 64-bit _ADR (link, version,
 * unique ID, manufacturer, part, class) and DisCo properties of its own.
 * The names and the link rule are the ones T1's sdwacpi tool decodes
 * (common/sdw_adr.h, common/sdw_intel_acpi.c); this file walks the same
 * objects with ACPICA instead of an AML dump.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/sx.h>

#include <contrib/dev/acpica/include/acpi.h>
#include <dev/acpica/acpivar.h>

#include "sdw.h"
#include "sdw_adr.h"
#include "sdw_intel_acpi.h"

/* The two _DSD UUIDs in ACPI's byte order (ToUUID()). */
static const uint8_t sdw_uuid_props[16] = {
	0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
	0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01,
};
static const uint8_t sdw_uuid_hier[16] = {
	0xe6, 0xe3, 0xb8, 0xdb, 0x86, 0x58, 0xa6, 0x4b,
	0x87, 0x95, 0x13, 0x19, 0xf5, 0x2a, 0x96, 0x6b,
};

/* A _DSD-style package and the scope its references resolve in. */
struct sdw_dsd {
	ACPI_HANDLE	 scope;
	ACPI_BUFFER	 buf;		/* the package, ACPI_ALLOCATE_BUFFER */
	ACPI_OBJECT	*props;		/* the device properties package */
	ACPI_OBJECT	*hier;		/* the hierarchical data package */
};

static void
sdw_dsd_free(struct sdw_dsd *d)
{
	if (d->buf.Pointer != NULL)
		AcpiOsFree(d->buf.Pointer);
	memset(d, 0, sizeof(*d));
}

/* Split a package of {UUID, package} pairs into the two we know. */
static int
sdw_dsd_parse(struct sdw_dsd *d)
{
	ACPI_OBJECT *pkg, *u, *p;
	uint32_t i;

	pkg = d->buf.Pointer;
	if (pkg == NULL || pkg->Type != ACPI_TYPE_PACKAGE)
		return (EINVAL);
	for (i = 0; i + 1 < pkg->Package.Count; i += 2) {
		u = &pkg->Package.Elements[i];
		p = &pkg->Package.Elements[i + 1];
		if (u->Type != ACPI_TYPE_BUFFER || u->Buffer.Length != 16 ||
		    p->Type != ACPI_TYPE_PACKAGE)
			continue;
		if (memcmp(u->Buffer.Pointer, sdw_uuid_props, 16) == 0)
			d->props = p;
		else if (memcmp(u->Buffer.Pointer, sdw_uuid_hier, 16) == 0)
			d->hier = p;
	}
	return (d->props != NULL || d->hier != NULL ? 0 : ENOENT);
}

/* Evaluate `path' (a method like _DSD, or a data object) under `h'. */
static int
sdw_dsd_eval(ACPI_HANDLE h, const char *path, struct sdw_dsd *d)
{
	ACPI_STATUS st;

	memset(d, 0, sizeof(*d));
	d->scope = h;
	d->buf.Length = ACPI_ALLOCATE_BUFFER;
	st = AcpiEvaluateObject(h, __DECONST(char *, path), NULL, &d->buf);
	if (ACPI_FAILURE(st)) {
		d->buf.Pointer = NULL;
		return (ENOENT);
	}
	if (sdw_dsd_parse(d) != 0) {
		sdw_dsd_free(d);
		return (ENOENT);
	}
	return (0);
}

/* The value object of property `name', or NULL. */
static ACPI_OBJECT *
sdw_dsd_find(ACPI_OBJECT *props, const char *name)
{
	ACPI_OBJECT *e, *k;
	uint32_t i;

	if (props == NULL)
		return (NULL);
	for (i = 0; i < props->Package.Count; i++) {
		e = &props->Package.Elements[i];
		if (e->Type != ACPI_TYPE_PACKAGE || e->Package.Count != 2)
			continue;
		k = &e->Package.Elements[0];
		if (k->Type == ACPI_TYPE_STRING &&
		    strcmp(k->String.Pointer, name) == 0)
			return (&e->Package.Elements[1]);
	}
	return (NULL);
}

static bool
sdw_dsd_u32(const struct sdw_dsd *d, const char *name, uint32_t *v)
{
	ACPI_OBJECT *o;

	o = sdw_dsd_find(d->props, name);
	if (o == NULL)
		return (false);
	if (o->Type == ACPI_TYPE_INTEGER) {
		*v = (uint32_t)o->Integer.Value;
		return (true);
	}
	/* A one-element package, as some tables write lists. */
	if (o->Type == ACPI_TYPE_PACKAGE && o->Package.Count >= 1 &&
	    o->Package.Elements[0].Type == ACPI_TYPE_INTEGER) {
		*v = (uint32_t)o->Package.Elements[0].Integer.Value;
		return (true);
	}
	return (false);
}

static bool
sdw_dsd_bool(const struct sdw_dsd *d, const char *name)
{
	uint32_t v;

	return (sdw_dsd_u32(d, name, &v) && v != 0);
}

/* The largest integer of a property that is an integer or a list. */
static bool
sdw_dsd_max(const struct sdw_dsd *d, const char *name, uint32_t *v)
{
	ACPI_OBJECT *o;
	uint32_t i;
	bool found;

	o = sdw_dsd_find(d->props, name);
	if (o == NULL)
		return (false);
	if (o->Type == ACPI_TYPE_INTEGER) {
		*v = (uint32_t)o->Integer.Value;
		return (true);
	}
	if (o->Type != ACPI_TYPE_PACKAGE)
		return (false);
	found = false;
	for (i = 0; i < o->Package.Count; i++) {
		if (o->Package.Elements[i].Type != ACPI_TYPE_INTEGER)
			continue;
		if (!found || o->Package.Elements[i].Integer.Value > *v)
			*v = (uint32_t)o->Package.Elements[i].Integer.Value;
		found = true;
	}
	return (found);
}

/* Follow hierarchical reference `name' to its data package. */
static int
sdw_dsd_child(const struct sdw_dsd *d, const char *name, struct sdw_dsd *c)
{
	ACPI_OBJECT *o;

	memset(c, 0, sizeof(*c));
	if (d->hier == NULL)
		return (ENOENT);
	o = sdw_dsd_find(d->hier, name);
	if (o == NULL || o->Type != ACPI_TYPE_STRING)
		return (ENOENT);
	return (sdw_dsd_eval(d->scope, o->String.Pointer, c));
}

/* The SoundWire controller: child SNDW of the HD Audio device. */
static int
sdw_acpi_ctrl(device_t pci, ACPI_HANDLE *hp)
{
	ACPI_HANDLE hda;

	hda = acpi_get_handle(pci);
	if (hda == NULL)
		return (ENXIO);
	if (ACPI_FAILURE(AcpiGetHandle(hda, "SNDW", hp)))
		return (ENOENT);
	return (0);
}

/*
 * The links to bring up: declared by mipi-sdw-master-count (or the manager
 * list), minus links whose intel-quirk-mask has BUS_DISABLE, as T1's
 * sdw_intel_link_mask() decides. *declared gets the declared ones.
 */
int
sdw_acpi_link_mask(device_t pci, uint32_t *mask, uint32_t *declared)
{
	struct sdw_intel_ctrl_props p;
	struct sdw_intel_links links;
	struct sdw_dsd d, l;
	char name[40];
	ACPI_HANDLE h;
	uint32_t v;
	int error, i;

	error = sdw_acpi_ctrl(pci, &h);
	if (error != 0)
		return (error);
	error = sdw_dsd_eval(h, "_DSD", &d);
	if (error != 0)
		return (error);
	memset(&p, 0, sizeof(p));
	if (sdw_dsd_u32(&d, SDW_PROP_MANAGER_LIST, &v)) {
		p.has_manager_list = 1;
		p.manager_list = v;
	}
	if (sdw_dsd_u32(&d, SDW_PROP_MASTER_COUNT, &v)) {
		p.has_master_count = 1;
		p.master_count = v;
	}
	for (i = 0; i < SDW_INTEL_MAX_LINKS; i++) {
		snprintf(name, sizeof(name), SDW_PROP_LINK_FMT, i);
		if (sdw_dsd_child(&d, name, &l) != 0)
			continue;
		p.link_present[i] = 1;
		if (sdw_dsd_u32(&l, SDW_INTEL_PROP_QUIRK_MASK, &v))
			p.link_quirk_mask[i] = v;
		sdw_dsd_free(&l);
	}
	sdw_dsd_free(&d);
	error = sdw_intel_link_mask(&p, 0, &links);
	if (error != 0)
		return (error);
	*mask = links.link_mask;
	*declared = links.list;
	return (0);
}

/*
 * The master properties of link `link' (sdw_master_read_prop() and
 * sdw_master_read_intel_prop()).
 */
int
sdw_acpi_link_prop(device_t pci, int link, struct sdw_master_prop *prop)
{
	struct sdw_dsd d, l;
	char name[40];
	ACPI_HANDLE h;
	uint32_t v;
	int error;

	error = sdw_acpi_ctrl(pci, &h);
	if (error != 0)
		return (error);
	error = sdw_dsd_eval(h, "_DSD", &d);
	if (error != 0)
		return (error);
	snprintf(name, sizeof(name), SDW_PROP_LINK_FMT, link);
	error = sdw_dsd_child(&d, name, &l);
	sdw_dsd_free(&d);
	if (error != 0)
		return (error);

	memset(prop, 0, sizeof(*prop));
	/* Hardware defaults, as Linux uses when a property is missing. */
	prop->doais = 0x3;
	prop->dods = 0x1;
	if (sdw_dsd_u32(&l, SDW_INTEL_PROP_IP_CLOCK, &v))
		prop->mclk_freq = v / 2;  /* the BIOS gives twice the bus clock */
	(void)sdw_dsd_max(&l, SDW_PROP_CLOCK_FREQS, &prop->max_clk_freq);
	(void)sdw_dsd_u32(&l, SDW_PROP_FRAME_RATE, &prop->default_frame_rate);
	(void)sdw_dsd_u32(&l, SDW_PROP_FRAME_ROWS, &prop->default_row);
	(void)sdw_dsd_u32(&l, SDW_PROP_FRAME_COLS, &prop->default_col);
	(void)sdw_dsd_u32(&l, SDW_PROP_CMD_ERR_THRESHOLD, &prop->err_threshold);
	(void)sdw_dsd_u32(&l, SDW_INTEL_PROP_QUIRK_MASK, &prop->quirk_mask);
	if (sdw_dsd_u32(&l, SDW_INTEL_PROP_DOAIS, &v))
		prop->doais = (uint16_t)v;
	if (sdw_dsd_u32(&l, SDW_INTEL_PROP_DODS, &v))
		prop->dods = (uint16_t)v;
	prop->dynamic_frame = sdw_dsd_bool(&l, SDW_PROP_DYN_FRAME_SHAPE);
	prop->clk_stop_mode0 = sdw_dsd_bool(&l,
	    "mipi-sdw-clock-stop-mode0-supported");
	prop->clk_stop_mode1 = sdw_dsd_bool(&l,
	    "mipi-sdw-clock-stop-mode1-supported");
	prop->hw_disabled = (prop->quirk_mask &
	    SDW_INTEL_QUIRK_MASK_BUS_DISABLE) != 0;
	sdw_dsd_free(&l);
	return (0);
}

/*
 * sdw_slave_read_dpn(): the data port subproperties of every port in the
 * source and sink lists ("mipi-sdw-dp-N-sink-subproperties" ...).
 */
static void
sdw_acpi_dpn(const struct sdw_dsd *d, struct sdw_slave *s)
{
	struct sdw_dpn_prop *dp;
	struct sdw_dsd p;
	char name[48];
	uint32_t ports, v;
	int n;

	ports = s->prop.source_ports | s->prop.sink_ports;
	for (n = 1; n < SDW_MAX_PORTS; n++) {
		if ((ports & (1u << n)) == 0)
			continue;
		snprintf(name, sizeof(name), "mipi-sdw-dp-%d-%s-subproperties",
		    n, (s->prop.sink_ports & (1u << n)) ? "sink" : "source");
		if (sdw_dsd_child(d, name, &p) != 0)
			continue;
		dp = &s->prop.dpn[n];
		dp->present = true;
		if (sdw_dsd_u32(&p, "mipi-sdw-data-port-type", &v))
			dp->type = (uint8_t)v;
		dp->simple_ch_prep_sm = sdw_dsd_bool(&p,
		    "mipi-sdw-simplified-channel-prepare-sm");
		dp->read_only_wordlength = sdw_dsd_bool(&p,
		    "mipi-sdw-read-only-wordlength");
		(void)sdw_dsd_u32(&p, "mipi-sdw-imp-def-dpn-interrupts-supported",
		    &dp->imp_def_interrupts);
		(void)sdw_dsd_u32(&p, "mipi-sdw-port-channelprepare-timeout",
		    &dp->ch_prep_timeout);
		(void)sdw_dsd_u32(&p, "mipi-sdw-min-channel-number",
		    &dp->min_ch);
		(void)sdw_dsd_u32(&p, "mipi-sdw-max-channel-number",
		    &dp->max_ch);
		sdw_dsd_free(&p);
	}
}

struct sdw_acpi_walk {
	struct sdw_bus	*bus;
	int		 found;
};

/* One peripheral: _ADR on this link, then its DisCo properties. */
static ACPI_STATUS
sdw_acpi_slave_cb(ACPI_HANDLE h, UINT32 level, void *arg, void **ret)
{
	struct sdw_acpi_walk *w = arg;
	struct sdw_slave *s;
	struct sdw_dsd d;
	struct sdw_adr a;
	ACPI_BUFFER nb, ab;
	ACPI_OBJECT ao;
	char name[8];

	ab.Length = sizeof(ao);
	ab.Pointer = &ao;
	if (ACPI_FAILURE(AcpiEvaluateObject(h, "_ADR", NULL, &ab)) ||
	    ao.Type != ACPI_TYPE_INTEGER)
		return (AE_OK);
	sdw_adr_decode(ao.Integer.Value, &a);
	if ((int)a.link != w->bus->link_id || a.mfg_id == 0)
		return (AE_OK);
	memset(name, 0, sizeof(name));
	nb.Length = sizeof(name);
	nb.Pointer = name;
	(void)AcpiGetName(h, ACPI_SINGLE_NAME, &nb);
	s = sdw_bus_add_slave(w->bus, ao.Integer.Value, name);
	if (s == NULL)
		return (AE_OK);
	w->found++;
	if (sdw_dsd_eval(h, "_DSD", &d) == 0) {
		(void)sdw_dsd_u32(&d, SDW_PROP_SW_IF_REV, &s->prop.sw_if_rev);
		(void)sdw_dsd_u32(&d, SDW_PROP_SOURCE_PORTS,
		    &s->prop.source_ports);
		(void)sdw_dsd_u32(&d, SDW_PROP_SINK_PORTS, &s->prop.sink_ports);
		/* SDCA peripherals page whatever DisCo says (sdw_bus.c). */
		if (sdw_dsd_bool(&d, "mipi-sdw-paging-support"))
			s->prop.paging_support = true;
		s->prop.clk_stop_mode1 = sdw_dsd_bool(&d,
		    "mipi-sdw-clock-stop-mode1-supported");
		s->prop.simple_clk_stop = sdw_dsd_bool(&d,
		    "mipi-sdw-simplified-clockstopprepare-sm-supported");
		s->prop.high_phy = sdw_dsd_bool(&d, "mipi-sdw-highPHY-capable");
		s->prop.bank_delay = sdw_dsd_bool(&d,
		    "mipi-sdw-bank-delay-support");
		s->prop.have_dp0 = d.hier != NULL &&
		    sdw_dsd_find(d.hier, "mipi-sdw-dp-0-subproperties") != NULL;
		sdw_acpi_dpn(&d, s);
		sdw_dsd_free(&d);
	}
	return (AE_OK);
}

/* Add every peripheral ACPI describes on the bus's link. */
int
sdw_acpi_add_slaves(device_t pci, struct sdw_bus *bus)
{
	struct sdw_acpi_walk w;
	ACPI_HANDLE h;
	int error;

	error = sdw_acpi_ctrl(pci, &h);
	if (error != 0)
		return (error);
	w.bus = bus;
	w.found = 0;
	(void)AcpiWalkNamespace(ACPI_TYPE_DEVICE, h, 1, sdw_acpi_slave_cb,
	    NULL, &w, NULL);
	return (w.found);
}
