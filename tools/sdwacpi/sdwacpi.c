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
 * sdwacpi: print what the firmware tells the OS about Intel SoundWire
 * audio: the SNDW controller's _DSD (link count, link mask, per-link
 * properties), the peripherals' _ADR, the NHLT endpoints, and the
 * machine's DMI and PCI identity.  Text or JSON.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __FreeBSD__
#include <sys/ioctl.h>
#include <sys/pciio.h>
#include <kenv.h>
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "acpitab.h"
#include "asl.h"
#include "nhlt.h"
#include "sdw_adr.h"
#include "sdw_intel_acpi.h"

#define	SDWACPI_VERSION	"1.0"
#define	MAX_PERIPH	16

/* ---------------------------------------------------------------- */
/* Machine identity                                                   */

struct sysid {
	char	maker[128], product[128], family[128], sku[64];
	int	have_pci;
	char	pci_sel[64], pci_driver[32];
	unsigned vendor, device, subvendor, subdevice, cls, subcls, progif;
};

#ifdef __FreeBSD__
static void
kget(const char *name, char *buf, size_t len)
{
	if (kenv(KENV_GET, name, buf, (int)len) < 0)
		buf[0] = '\0';
}

static void
sysid_live(struct sysid *si)
{
	struct pci_conf_io pc;
	struct pci_conf conf[32];
	struct pci_match_conf pat;
	int fd;
	unsigned i, best;

	kget("smbios.system.maker", si->maker, sizeof(si->maker));
	kget("smbios.system.product", si->product, sizeof(si->product));
	kget("smbios.system.family", si->family, sizeof(si->family));
	kget("smbios.system.sku", si->sku, sizeof(si->sku));

	if ((fd = open("/dev/pci", O_RDONLY)) < 0)
		return;
	memset(&pat, 0, sizeof(pat));
	pat.pc_vendor = 0x8086;
	pat.pc_class = 0x04;		/* multimedia */
	pat.flags = PCI_GETCONF_MATCH_VENDOR | PCI_GETCONF_MATCH_CLASS;
	memset(&pc, 0, sizeof(pc));
	pc.pat_buf_len = sizeof(pat);
	pc.num_patterns = 1;
	pc.patterns = &pat;
	pc.match_buf_len = sizeof(conf);
	pc.matches = conf;
	if (ioctl(fd, PCIOCGETCONF, &pc) == 0 && pc.num_matches > 0) {
		/* Prefer an audio (0x01) or HDA (0x03) function. */
		best = 0;
		for (i = 0; i < pc.num_matches; i++)
			if (conf[i].pc_subclass == 0x01 ||
			    conf[i].pc_subclass == 0x03) {
				best = i;
				break;
			}
		si->have_pci = 1;
		snprintf(si->pci_sel, sizeof(si->pci_sel), "pci%d:%d:%d:%d",
		    conf[best].pc_sel.pc_domain, conf[best].pc_sel.pc_bus,
		    conf[best].pc_sel.pc_dev, conf[best].pc_sel.pc_func);
		si->vendor = conf[best].pc_vendor;
		si->device = conf[best].pc_device;
		si->subvendor = conf[best].pc_subvendor;
		si->subdevice = conf[best].pc_subdevice;
		si->cls = conf[best].pc_class;
		si->subcls = conf[best].pc_subclass;
		si->progif = conf[best].pc_progif;
		if (conf[best].pd_name[0] != '\0')
			snprintf(si->pci_driver, sizeof(si->pci_driver),
			    "%s%lu", conf[best].pd_name, conf[best].pd_unit);
	}
	close(fd);
}
#endif

static void
sysid_load(struct sysid *si, const char *dir)
{
	char path[1024], line[512], *v, *nl;
	FILE *f;

	snprintf(path, sizeof(path), "%s/system.txt", dir);
	if ((f = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		if ((v = strchr(line, '=')) == NULL)
			continue;
		*v++ = '\0';
		if ((nl = strchr(v, '\n')) != NULL)
			*nl = '\0';
#define	S(k, f) if (strcmp(line, k) == 0) snprintf(si->f, sizeof(si->f), "%s", v)
#define	U(k, f) if (strcmp(line, k) == 0) { si->f = (unsigned)strtoul(v, NULL, 0); si->have_pci = 1; }
		S("dmi.maker", maker);
		S("dmi.product", product);
		S("dmi.family", family);
		S("dmi.sku", sku);
		S("pci.sel", pci_sel);
		S("pci.driver", pci_driver);
		U("pci.vendor", vendor);
		U("pci.device", device);
		U("pci.subvendor", subvendor);
		U("pci.subdevice", subdevice);
		U("pci.class", cls);
		U("pci.subclass", subcls);
		U("pci.progif", progif);
#undef S
#undef U
	}
	fclose(f);
}

static int
sysid_save(const struct sysid *si, const char *dir)
{
	char path[1024];
	FILE *f;

	snprintf(path, sizeof(path), "%s/system.txt", dir);
	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	/* No serial number or UUID: the dump may be published. */
	fprintf(f, "dmi.maker=%s\ndmi.product=%s\ndmi.family=%s\ndmi.sku=%s\n",
	    si->maker, si->product, si->family, si->sku);
	if (si->have_pci)
		fprintf(f, "pci.sel=%s\npci.driver=%s\npci.vendor=0x%04x\n"
		    "pci.device=0x%04x\npci.subvendor=0x%04x\n"
		    "pci.subdevice=0x%04x\npci.class=0x%02x\n"
		    "pci.subclass=0x%02x\npci.progif=0x%02x\n",
		    si->pci_sel, si->pci_driver, si->vendor, si->device,
		    si->subvendor, si->subdevice, si->cls, si->subcls,
		    si->progif);
	return (fclose(f));
}

static const char *
pci_class_desc(const struct sysid *si)
{
	if (si->cls != 0x04)
		return ("not a multimedia device");
	switch (si->subcls) {
	case 0x01:
		return ("multimedia audio: DSP enabled (SOF/SoundWire/DMIC)");
	case 0x03:
		return ("HD Audio: legacy HDA mode");
	default:
		return ("multimedia");
	}
}

/* ---------------------------------------------------------------- */
/* _DSD helpers                                                       */

static struct aobj *
get_dsd(struct asl *a, struct anode *dev, char *err, size_t errlen)
{
	struct anode *n;

	if ((n = asl_child(dev, "_DSD")) == NULL) {
		snprintf(err, errlen, "no _DSD");
		return (NULL);
	}
	return (asl_eval(a, n, err, errlen));
}

/* The package that follows 'uuid' in a _DSD-format package. */
static struct aobj *
dsd_section(struct aobj *dsd, const char *uuid)
{
	size_t i;

	if (dsd == NULL || dsd->t != AO_PKG)
		return (NULL);
	for (i = 0; i + 1 < dsd->n; i++)
		if (dsd->el[i]->t == AO_UUID && strcmp(dsd->el[i]->s, uuid) == 0 &&
		    dsd->el[i + 1]->t == AO_PKG)
			return (dsd->el[i + 1]);
	return (NULL);
}

static struct aobj *
dsd_lookup(struct aobj *dsd, const char *uuid, const char *key)
{
	struct aobj *sec, *kv;
	size_t i;

	if ((sec = dsd_section(dsd, uuid)) == NULL)
		return (NULL);
	for (i = 0; i < sec->n; i++) {
		kv = sec->el[i];
		if (kv->t == AO_PKG && kv->n == 2 && kv->el[0]->t == AO_STR &&
		    strcmp(kv->el[0]->s, key) == 0)
			return (kv->el[1]);
	}
	return (NULL);
}

static struct aobj *
prop(struct aobj *dsd, const char *key)
{
	return (dsd_lookup(dsd, ACPI_DSD_UUID_PROPERTIES, key));
}

static int
prop_int(struct aobj *dsd, const char *key, uint64_t *v)
{
	struct aobj *o = prop(dsd, key);

	if (o == NULL || o->t != AO_INT)
		return (0);
	*v = o->i;
	return (1);
}

/* A hierarchical-data child: its name, and the package it names. */
static struct aobj *
subnode(struct asl *a, struct anode *dev, struct aobj *dsd, const char *key,
    const char **namep)
{
	struct aobj *o;
	struct anode *n;
	char err[256];

	o = dsd_lookup(dsd, ACPI_DSD_UUID_HIERARCHY, key);
	if (o == NULL || o->t != AO_STR)
		return (NULL);
	if (namep != NULL)
		*namep = o->s;
	if ((n = asl_lookup(a, dev, o->s)) == NULL)
		return (NULL);
	return (asl_eval(a, n, err, sizeof(err)));
}

/*
 * Intel audio endpoint descriptors of a peripheral: "intel-endpoints-num",
 * then per endpoint an "intel-endpoint-descriptor-N" child whose
 * "intel-endpoint-formats" child lists "wfx-N" WAVEFORMATEXTENSIBLE
 * packages: { { tag, channels, rate, avg bytes/s, block align, bits,
 * cbSize }, valid bits, channel mask, subformat GUID }.
 */
struct wfx {
	uint64_t	tag, channels, rate, bits, valid_bits, channel_mask;
	int		ok;
};

static void
decode_wfx(struct aobj *w, struct wfx *x)
{
	struct aobj *h;

	memset(x, 0, sizeof(*x));
	if (w == NULL || w->t != AO_PKG || w->n < 3 || w->el[0]->t != AO_PKG)
		return;
	h = w->el[0];
	if (h->n < 6)
		return;
	x->tag = h->el[0]->i;
	x->channels = h->el[1]->i;
	x->rate = h->el[2]->i;
	x->bits = h->el[5]->i;
	x->valid_bits = w->el[1]->i;
	x->channel_mask = w->el[2]->i;
	x->ok = 1;
}

typedef void (*ep_cb_t)(void *ctx, unsigned idx, const char *objname,
    struct aobj *epd, unsigned nfmt, const char *fmtname[],
    struct wfx fmt[]);

#define	MAX_EP_FORMATS	8

static uint64_t
walk_endpoints(struct asl *a, struct anode *dev, struct aobj *dsd, ep_cb_t cb,
    void *ctx)
{
	struct aobj *epd, *efm, *sec, *kv, *w;
	struct anode *wn;
	const char *epname, *fmtname[MAX_EP_FORMATS];
	struct wfx fmt[MAX_EP_FORMATS];
	char key[64], err[128];
	uint64_t n, k;
	unsigned nf;
	size_t j;

	if (!prop_int(dsd, "intel-endpoints-num", &n))
		return (0);
	for (k = 0; k < n && k < 16; k++) {
		snprintf(key, sizeof(key), "intel-endpoint-descriptor-%ju",
		    (uintmax_t)k);
		epname = NULL;
		epd = subnode(a, dev, dsd, key, &epname);
		nf = 0;
		efm = epd != NULL ? subnode(a, dev, epd,
		    "intel-endpoint-formats", NULL) : NULL;
		sec = dsd_section(efm, ACPI_DSD_UUID_PROPERTIES);
		for (j = 0; sec != NULL && j < sec->n && nf < MAX_EP_FORMATS;
		    j++) {
			kv = sec->el[j];
			if (kv->t != AO_PKG || kv->n != 2 ||
			    kv->el[0]->t != AO_STR || kv->el[1]->t != AO_STR)
				continue;
			wn = asl_lookup(a, dev, kv->el[1]->s);
			w = wn != NULL ? asl_eval(a, wn, err, sizeof(err)) :
			    NULL;
			fmtname[nf] = kv->el[0]->s;
			decode_wfx(w, &fmt[nf]);
			nf++;
		}
		cb(ctx, (unsigned)k, epname, epd, nf, fmtname, fmt);
	}
	return (n);
}

static void
ep_text(void *ctx, unsigned idx, const char *objname, struct aobj *epd,
    unsigned nfmt, const char *fmtname[], struct wfx fmt[])
{
	FILE *o = ctx;
	uint64_t type = 0, dir = 0;
	unsigned j;
	int ht, hd;

	if (epd == NULL) {
		fprintf(o, "        endpoint %u: no intel-endpoint-descriptor-%u "
		    "in the firmware\n", idx, idx);
		return;
	}
	ht = prop_int(epd, "intel-endpoint-type", &type);
	hd = prop_int(epd, "intel-endpoint-direction", &dir);
	fprintf(o, "        endpoint %u (%s):", idx, objname ? objname : "?");
	if (ht)
		fprintf(o, " intel-endpoint-type %ju", (uintmax_t)type);
	if (hd)
		fprintf(o, ", intel-endpoint-direction %ju", (uintmax_t)dir);
	fprintf(o, "\n");
	for (j = 0; j < nfmt; j++) {
		if (!fmt[j].ok) {
			fprintf(o, "          %s: undecodable\n", fmtname[j]);
			continue;
		}
		fprintf(o, "          %s: %ju ch, %ju Hz, %ju-bit container, "
		    "%ju valid bits, channel mask 0x%jx\n", fmtname[j],
		    (uintmax_t)fmt[j].channels, (uintmax_t)fmt[j].rate,
		    (uintmax_t)fmt[j].bits, (uintmax_t)fmt[j].valid_bits,
		    (uintmax_t)fmt[j].channel_mask);
	}
}

struct ep_json {
	FILE	*o;
	int	 n;
};

static void jstr(FILE *, const char *);
static void jprops(FILE *, struct aobj *, const char *);

static void
ep_json(void *ctx, unsigned idx, const char *objname, struct aobj *epd,
    unsigned nfmt, const char *fmtname[], struct wfx fmt[])
{
	struct ep_json *ej = ctx;
	FILE *o = ej->o;
	unsigned j;

	fprintf(o, "%s\n       {\"index\": %u, \"object\": ",
	    ej->n++ ? "," : "", idx);
	jstr(o, objname);
	fprintf(o, ", \"properties\": ");
	jprops(o, epd, "       ");
	fprintf(o, ",\n        \"formats\": [");
	for (j = 0; j < nfmt; j++) {
		fprintf(o, "%s{\"name\": ", j ? ", " : "");
		jstr(o, fmtname[j]);
		if (fmt[j].ok)
			fprintf(o, ", \"channels\": %ju, \"rate\": %ju, "
			    "\"bits\": %ju, \"valid_bits\": %ju, "
			    "\"channel_mask\": \"0x%jx\"",
			    (uintmax_t)fmt[j].channels, (uintmax_t)fmt[j].rate,
			    (uintmax_t)fmt[j].bits,
			    (uintmax_t)fmt[j].valid_bits,
			    (uintmax_t)fmt[j].channel_mask);
		fprintf(o, "}");
	}
	fprintf(o, "]}");
}

/* ---------------------------------------------------------------- */
/* Gathered facts                                                     */

struct linkinfo {
	int		 present;
	const char	*objname;
	struct aobj	*props;		/* LNKn package (_DSD format) */
	uint32_t	 quirk;
	int		 has_quirk;
};

struct periph {
	struct anode	*node;
	uint64_t	 adr;
	struct sdw_adr	 a;
	struct aobj	*dsd;
	int		 sta_known;
	uint64_t	 sta;
};

struct facts {
	struct asl	*asl;
	const char	*source;	/* "live" or the directory */
	int		 live;
	int		 static_only;
	struct sysid	 si;

	struct anode	*sndw;
	char		 sndw_path[256];
	uint64_t	 sndw_adr;
	char		 ini_status[512];
	int		 ini_ok;
	struct aobj	*dsd;
	int		 has_swrev;
	uint64_t	 swrev;
	struct sdw_intel_ctrl_props props;
	struct sdw_intel_ctrl_props props_static;
	int		 have_static;
	struct sdw_intel_links links;
	int		 links_err;
	struct linkinfo	 link[SDW_INTEL_MAX_LINKS];
	uint32_t	 populated;

	int		 nperiph;
	struct periph	 periph[MAX_PERIPH];

	const struct acpi_tbl *nhlt_tbl;
	int		 have_nhlt;
	struct nhlt_info nhlt;
};

static void
find_sndw_cb(struct anode *n, void *arg)
{
	struct facts *f = arg;
	struct anode *adr, *p;
	int near_hdas;

	if (f->sndw != NULL || n->kind != AN_DEVICE)
		return;
	if ((adr = asl_child(n, "_ADR")) == NULL || adr->kind != AN_NAME ||
	    adr->obj == NULL || adr->obj->t != AO_INT)
		return;
	if (SDW_INTEL_ADR_LINK_TYPE(adr->obj->i) != SDW_INTEL_LINK_TYPE ||
	    adr->obj->i != SDW_INTEL_CTRL_ADR)
		return;
	/* SNDW is a child or grandchild of HDAS. */
	near_hdas = 0;
	p = n->parent;
	if (p != NULL && strcmp(p->name, "HDAS") == 0)
		near_hdas = 1;
	else if (p != NULL && p->parent != NULL &&
	    strcmp(p->parent->name, "HDAS") == 0)
		near_hdas = 1;
	if (!near_hdas)
		return;
	f->sndw = n;
	f->sndw_adr = adr->obj->i;
}

static void
read_ctrl_props(struct asl *a, struct facts *f, struct sdw_intel_ctrl_props *p,
    struct linkinfo *li)
{
	char key[64];
	uint64_t v;
	unsigned i;

	memset(p, 0, sizeof(*p));
	if (prop_int(f->dsd, SDW_PROP_MANAGER_LIST, &v)) {
		p->has_manager_list = 1;
		p->manager_list = (uint32_t)v;
	}
	if (prop_int(f->dsd, SDW_PROP_MASTER_COUNT, &v)) {
		p->has_master_count = 1;
		p->master_count = (uint32_t)v;
	}
	for (i = 0; i < SDW_INTEL_MAX_LINKS; i++) {
		struct aobj *lp;
		const char *name = NULL;

		snprintf(key, sizeof(key), SDW_PROP_LINK_FMT, i);
		lp = subnode(a, f->sndw, f->dsd, key, &name);
		if (li != NULL) {
			memset(&li[i], 0, sizeof(li[i]));
			li[i].objname = name;
			li[i].props = lp;
		}
		if (lp == NULL)
			continue;
		p->link_present[i] = 1;
		if (prop_int(lp, SDW_INTEL_PROP_QUIRK_MASK, &v))
			p->link_quirk_mask[i] = (uint32_t)v;
		if (li != NULL) {
			li[i].present = 1;
			li[i].quirk = p->link_quirk_mask[i];
			li[i].has_quirk = prop(lp, SDW_INTEL_PROP_QUIRK_MASK) !=
			    NULL;
		}
	}
}

static void
run_ini(struct asl *a, struct facts *f)
{
	struct anode *c, *ini;
	struct aobj *r;
	char err[256], path[256];
	size_t off;
	int nrun;

	off = 0;
	nrun = 0;
	f->ini_ok = 1;
	/* The controller first, then its children, as ACPI does. */
	for (c = f->sndw; c != NULL;
	    c = c == f->sndw ? f->sndw->child : c->next) {
		if (c != f->sndw && c->kind != AN_DEVICE)
			continue;
		if ((ini = asl_child(c, "_INI")) == NULL ||
		    ini->kind != AN_METHOD)
			continue;
		asl_path(ini, path, sizeof(path));
		err[0] = '\0';
		r = asl_eval(a, ini, err, sizeof(err));
		nrun++;
		if (r == NULL) {
			f->ini_ok = 0;
			off += snprintf(f->ini_status + off,
			    sizeof(f->ini_status) - off, "%s%s failed: %s",
			    off ? "; " : "", path, err);
		} else
			off += snprintf(f->ini_status + off,
			    sizeof(f->ini_status) - off, "%s%s evaluated",
			    off ? "; " : "", path);
		if (off >= sizeof(f->ini_status))
			break;
	}
	if (nrun == 0)
		snprintf(f->ini_status, sizeof(f->ini_status), "no _INI");
}

static int
gather(struct asl *a, struct facts *f, struct acpi_tbls *ts, int have_mem)
{
	struct anode *c, *n;
	struct periph *p;
	char err[256];

	f->asl = a;
	asl_walk(a, find_sndw_cb, f);
	if (f->sndw != NULL) {
		asl_path(f->sndw, f->sndw_path, sizeof(f->sndw_path));

		/* Firmware defaults, before any _INI patches them. */
		f->dsd = get_dsd(a, f->sndw, err, sizeof(err));
		read_ctrl_props(a, f, &f->props_static, NULL);
		f->have_static = 1;

		if (f->static_only)
			snprintf(f->ini_status, sizeof(f->ini_status),
			    "not evaluated (-n): static values");
		else if (!have_mem)
			snprintf(f->ini_status, sizeof(f->ini_status),
			    "not evaluated: no NVS memory (offline dump "
			    "without nvs.txt): static values");
		else
			run_ini(a, f);

		f->dsd = get_dsd(a, f->sndw, err, sizeof(err));
		f->has_swrev = prop_int(f->dsd, SDW_PROP_SW_IF_REV, &f->swrev);
		read_ctrl_props(a, f, &f->props, f->link);
		f->links_err = sdw_intel_link_mask(&f->props, 0, &f->links);

		for (c = f->sndw->child; c != NULL && f->nperiph < MAX_PERIPH;
		    c = c->next) {
			if (c->kind != AN_DEVICE)
				continue;
			n = asl_child(c, "_ADR");
			if (n == NULL || n->kind != AN_NAME || n->obj == NULL ||
			    n->obj->t != AO_INT)
				continue;
			p = &f->periph[f->nperiph++];
			p->node = c;
			p->adr = n->obj->i;
			sdw_adr_decode(p->adr, &p->a);
			p->dsd = get_dsd(a, c, err, sizeof(err));
			if ((n = asl_child(c, "_STA")) != NULL) {
				struct aobj *o = asl_eval(a, n, err,
				    sizeof(err));

				if (o != NULL && o->t == AO_INT) {
					p->sta_known = 1;
					p->sta = o->i;
				}
			}
			if (!p->sta_known || (p->sta & 1))
				f->populated |= 1u << p->a.link;
		}
	}

	f->nhlt_tbl = acpitab_find(ts, "NHLT");
	if (f->nhlt_tbl != NULL &&
	    nhlt_decode(f->nhlt_tbl->data, f->nhlt_tbl->len, &f->nhlt) == 0)
		f->have_nhlt = 1;
	return (0);
}

/* ---------------------------------------------------------------- */
/* Text output                                                        */

static void
fmt_mask(uint32_t m, char *buf, size_t len, const char *pfx)
{
	size_t off;
	unsigned i;

	off = 0;
	buf[0] = '\0';
	for (i = 0; i < 32 && off < len; i++)
		if (m & (1u << i))
			off += snprintf(buf + off, len - off, "%s%s%u",
			    off ? " " : "", pfx, i);
	if (off == 0)
		snprintf(buf, len, "none");
}

static void
print_value(FILE *o, struct aobj *v)
{
	size_t i;

	if (v == NULL) {
		fprintf(o, "(missing)");
		return;
	}
	switch (v->t) {
	case AO_INT:
		if (v->i < 10)
			fprintf(o, "%ju", (uintmax_t)v->i);
		else
			fprintf(o, "%ju (0x%jx)", (uintmax_t)v->i,
			    (uintmax_t)v->i);
		break;
	case AO_STR:
		fprintf(o, "\"%s\"", v->s);
		break;
	case AO_UUID:
		fprintf(o, "ToUUID(%s)", v->s);
		break;
	case AO_REF:
		fprintf(o, "%s", v->s);
		break;
	case AO_BUF:
		fprintf(o, "buffer[%zu]", v->blen);
		break;
	case AO_PKG:
		fprintf(o, "[");
		for (i = 0; i < v->n; i++) {
			if (i)
				fprintf(o, ", ");
			print_value(o, v->el[i]);
		}
		fprintf(o, "]");
		break;
	default:
		fprintf(o, "?");
	}
}

static void
print_props(FILE *o, struct aobj *dsd, const char *indent)
{
	struct aobj *sec, *kv;
	size_t i;

	if ((sec = dsd_section(dsd, ACPI_DSD_UUID_PROPERTIES)) == NULL)
		return;
	for (i = 0; i < sec->n; i++) {
		kv = sec->el[i];
		if (kv->t != AO_PKG || kv->n != 2 || kv->el[0]->t != AO_STR)
			continue;
		fprintf(o, "%s%-46s ", indent, kv->el[0]->s);
		print_value(o, kv->el[1]);
		fprintf(o, "\n");
	}
}

static const char *
sdw_version_name(uint8_t v)
{
	switch (v) {
	case 1:	return ("1.0");
	case 2:	return ("1.1");
	case 3:	return ("1.2");
	case 4:	return ("1.3");
	default: return ("?");
	}
}

static void
print_text(FILE *o, struct facts *f)
{
	char m1[128], m2[128];
	unsigned i, j;
	int dmic, mics;

	fprintf(o, "sdwacpi %s: SoundWire, _DSD and NHLT from ACPI (%s)\n\n",
	    SDWACPI_VERSION, f->source);

	fprintf(o, "System\n");
	fprintf(o, "  vendor    %s\n", f->si.maker[0] ? f->si.maker : "?");
	fprintf(o, "  product   %s\n", f->si.product[0] ? f->si.product : "?");
	fprintf(o, "  SKU       %s\n", f->si.sku[0] ? f->si.sku : "?");
	if (f->si.have_pci) {
		fprintf(o, "  audio     %s  %04x:%04x  subsystem %04x:%04x  "
		    "driver %s\n", f->si.pci_sel, f->si.vendor, f->si.device,
		    f->si.subvendor, f->si.subdevice,
		    f->si.pci_driver[0] ? f->si.pci_driver : "none");
		fprintf(o, "  class     0x%02x%02x (prog-if 0x%02x): %s\n",
		    f->si.cls, f->si.subcls, f->si.progif, pci_class_desc(&f->si));
	} else
		fprintf(o, "  audio     no Intel multimedia PCI function found\n");

	fprintf(o, "\nSoundWire controller\n");
	if (f->sndw == NULL) {
		fprintf(o, "  none: no HDAS child with _ADR 0x40000000\n");
	} else {
		fprintf(o, "  device    %s  _ADR 0x%08jx\n", f->sndw_path,
		    (uintmax_t)f->sndw_adr);
		fprintf(o, "  _INI      %s\n", f->ini_status);
		if (f->has_swrev)
			fprintf(o, "  %-46s 0x%08jx\n", SDW_PROP_SW_IF_REV,
			    (uintmax_t)f->swrev);
		if (f->props.has_manager_list)
			fprintf(o, "  %-46s 0x%x\n", SDW_PROP_MANAGER_LIST,
			    f->props.manager_list);
		if (f->props.has_master_count) {
			fprintf(o, "  %-46s %u", SDW_PROP_MASTER_COUNT,
			    f->props.master_count);
			if (f->have_static && f->props_static.has_master_count &&
			    f->props_static.master_count !=
			    f->props.master_count)
				fprintf(o, "  (table default %u)",
				    f->props_static.master_count);
			fprintf(o, "\n");
		}
		if (f->links_err != 0)
			fprintf(o, "  link mask: unusable firmware description "
			    "(%s)\n", strerror(f->links_err));
		else {
			fmt_mask(f->links.link_mask, m1, sizeof(m1), "");
			fprintf(o, "  link mask 0x%x  (links: %s)\n",
			    f->links.link_mask, m1);
			fprintf(o, "            declared links 0x%x minus links "
			    "whose intel-quirk-mask has BUS_DISABLE (bit 1)\n",
			    f->links.list);
		}
		fmt_mask(f->populated, m2, sizeof(m2), "");
		fprintf(o, "  peripherals on links 0x%x  (links: %s)\n",
		    f->populated, m2);

		for (i = 0; i < SDW_INTEL_MAX_LINKS; i++) {
			struct linkinfo *li = &f->link[i];

			if (!li->present)
				continue;
			fprintf(o, "\n  link %u (%s)%s\n", i,
			    li->objname ? li->objname : "?",
			    f->links.link_mask & (1u << i) ? "" :
			    "  [not enabled]");
			if (f->have_static &&
			    f->props_static.link_quirk_mask[i] != li->quirk)
				fprintf(o, "    (intel-quirk-mask table "
				    "default 0x%x)\n",
				    f->props_static.link_quirk_mask[i]);
			print_props(o, li->props, "    ");
		}
	}

	fprintf(o, "\nSoundWire peripherals\n");
	if (f->nperiph == 0)
		fprintf(o, "  none\n");
	for (i = 0; i < (unsigned)f->nperiph; i++) {
		struct periph *p = &f->periph[i];
		const char *mn = sdw_mfg_name(p->a.mfg_id);
		const char *pn = sdw_part_name(p->a.mfg_id, p->a.part_id);
		uint64_t src = 0, snk = 0;
		int hs, hk;

		fprintf(o, "  %s  link %u  _ADR 0x%016jx\n", p->node->name,
		    p->a.link, (uintmax_t)p->adr);
		fprintf(o, "        %04x:%04x  %s %s  SoundWire %s (version "
		    "%u)  unique ID %u  class 0x%02x%s\n", p->a.mfg_id,
		    p->a.part_id, mn ? mn : "unknown vendor",
		    pn ? pn : "unknown part", sdw_version_name(p->a.version),
		    p->a.version, p->a.unique_id, p->a.class_id,
		    p->a.class_id == 1 ? " (SDCA)" : "");
		hs = prop_int(p->dsd, SDW_PROP_SOURCE_PORTS, &src);
		hk = prop_int(p->dsd, SDW_PROP_SINK_PORTS, &snk);
		fmt_mask((uint32_t)src, m1, sizeof(m1), "DP");
		fmt_mask((uint32_t)snk, m2, sizeof(m2), "DP");
		if (hs || hk)
			fprintf(o, "        source ports 0x%jx (%s)  sink "
			    "ports 0x%jx (%s)\n", (uintmax_t)src, m1,
			    (uintmax_t)snk, m2);
		if (p->sta_known)
			fprintf(o, "        _STA 0x%jx\n", (uintmax_t)p->sta);
		walk_endpoints(f->asl, p->node, p->dsd, ep_text, o);
	}

	fprintf(o, "\nNHLT\n");
	if (f->nhlt_tbl == NULL)
		fprintf(o, "  no NHLT table\n");
	else if (!f->have_nhlt)
		fprintf(o, "  NHLT present (%u bytes) but not decodable\n",
		    f->nhlt_tbl->len);
	else {
		struct nhlt_info *ni = &f->nhlt;

		fprintf(o, "  %u bytes, %u endpoint(s)%s\n", f->nhlt_tbl->len,
		    ni->nendpoints, ni->truncated ? "  [truncated]" : "");
		for (i = 0; i < ni->nendpoints_decoded; i++) {
			struct nhlt_endpoint *ep = &ni->endpoints[i];

			fprintf(o, "  endpoint %u: %s, %s, vendor %04x device "
			    "%04x rev %04x subsystem 0x%08x\n", i,
			    nhlt_link_name(ep->link_type),
			    nhlt_dir_name(ep->direction), ep->vendor_id,
			    ep->device_id, ep->revision_id, ep->subsystem_id);
			fprintf(o, "        instance %u  device type %u  virtual "
			    "bus %u  device config %u bytes\n",
			    ep->instance_id, ep->device_type,
			    ep->virtual_bus_id, ep->devcfg_size);
			if (ep->has_array_type)
				fprintf(o, "        mic array type 0x%02x (%s): "
				    "%d microphone(s)\n", ep->array_type,
				    nhlt_array_name(ep->array_type),
				    ep->mic_count);
			else if (ep->has_config_type)
				fprintf(o, "        config type %u (%s)\n",
				    ep->config_type, ep->config_type ==
				    NHLT_CONFIG_MICARRAY ? "mic array" :
				    "generic");
			for (j = 0; j < ep->nformats_decoded; j++) {
				struct nhlt_format *fm = &ep->formats[j];

				fprintf(o, "        format %u: %u ch, %u Hz, "
				    "%u-bit container, %u valid bits, channel "
				    "mask 0x%x, blob %u bytes\n", j,
				    fm->channels, fm->rate, fm->bits,
				    fm->valid_bits, fm->channel_mask,
				    fm->blob_size);
			}
			if (ep->nformats > ep->nformats_decoded)
				fprintf(o, "        (%u formats, %u shown)\n",
				    ep->nformats, ep->nformats_decoded);
		}
		if (ni->has_oed)
			fprintf(o, "  OED config %u bytes\n", ni->oed_size);
		dmic = nhlt_dmic_endpoints(ni, &mics);
		fprintf(o, "  DMIC capture endpoints: %d", dmic);
		if (dmic > 0)
			fprintf(o, " (%d microphones)", mics);
		fprintf(o, "\n");
	}

	fprintf(o, "\nSummary\n");
	fprintf(o, "  %s %s (SKU %s), audio %04x:%04x class 0x%02x%02x\n",
	    f->si.maker, f->si.product, f->si.sku, f->si.vendor, f->si.device,
	    f->si.cls, f->si.subcls);
	if (f->sndw != NULL)
		fprintf(o, "  SoundWire link mask 0x%x, peripherals on links "
		    "0x%x\n", f->links.link_mask, f->populated);
	for (i = 0; i < (unsigned)f->nperiph; i++) {
		struct periph *p = &f->periph[i];
		const char *pn = sdw_part_name(p->a.mfg_id, p->a.part_id);

		fprintf(o, "  link %u: %04x:%04x %s (unique ID %u)\n",
		    p->a.link, p->a.mfg_id, p->a.part_id, pn ? pn : "?",
		    p->a.unique_id);
	}
	if (f->have_nhlt) {
		dmic = nhlt_dmic_endpoints(&f->nhlt, &mics);
		fprintf(o, "  NHLT: %u endpoint(s), %d DMIC endpoint(s)",
		    f->nhlt.nendpoints, dmic);
		if (dmic > 0)
			fprintf(o, ", %d microphones", mics);
		for (i = 0; i < f->nhlt.nendpoints_decoded; i++)
			fprintf(o, "%s%s %s %04x", i ? ", " : "; ",
			    nhlt_link_name(f->nhlt.endpoints[i].link_type),
			    nhlt_dir_name(f->nhlt.endpoints[i].direction),
			    f->nhlt.endpoints[i].device_id);
		fprintf(o, "\n");
	} else
		fprintf(o, "  NHLT: none\n");
}

/* ---------------------------------------------------------------- */
/* JSON output                                                        */

static void
jstr(FILE *o, const char *s)
{
	fputc('"', o);
	for (; s != NULL && *s != '\0'; s++) {
		if (*s == '"' || *s == '\\')
			fprintf(o, "\\%c", *s);
		else if ((unsigned char)*s < 0x20)
			fprintf(o, "\\u%04x", (unsigned char)*s);
		else
			fputc(*s, o);
	}
	fputc('"', o);
}

static void
jvalue(FILE *o, struct aobj *v)
{
	size_t i;

	if (v == NULL) {
		fprintf(o, "null");
		return;
	}
	switch (v->t) {
	case AO_INT:
		fprintf(o, "%ju", (uintmax_t)v->i);
		break;
	case AO_STR:
	case AO_UUID:
	case AO_REF:
		jstr(o, v->s);
		break;
	case AO_BUF:
		fprintf(o, "\"");
		for (i = 0; i < v->blen; i++)
			fprintf(o, "%02x", v->buf[i]);
		fprintf(o, "\"");
		break;
	case AO_PKG:
		fprintf(o, "[");
		for (i = 0; i < v->n; i++) {
			if (i)
				fprintf(o, ", ");
			jvalue(o, v->el[i]);
		}
		fprintf(o, "]");
		break;
	default:
		fprintf(o, "null");
	}
}

static void
jprops(FILE *o, struct aobj *dsd, const char *indent)
{
	struct aobj *sec, *kv;
	size_t i;
	int first;

	fprintf(o, "{");
	first = 1;
	if ((sec = dsd_section(dsd, ACPI_DSD_UUID_PROPERTIES)) != NULL)
		for (i = 0; i < sec->n; i++) {
			kv = sec->el[i];
			if (kv->t != AO_PKG || kv->n != 2 ||
			    kv->el[0]->t != AO_STR)
				continue;
			fprintf(o, "%s\n%s  ", first ? "" : ",", indent);
			jstr(o, kv->el[0]->s);
			fprintf(o, ": ");
			jvalue(o, kv->el[1]);
			first = 0;
		}
	if (first)
		fprintf(o, "}");
	else
		fprintf(o, "\n%s}", indent);
}

static void
jhex(FILE *o, const char *key, uint64_t v, int width, int comma)
{
	fprintf(o, "\"%s\": \"0x%0*jx\"%s", key, width, (uintmax_t)v,
	    comma ? ", " : "");
}

static void
print_json(FILE *o, struct facts *f)
{
	unsigned i, j;
	int dmic, mics;

	fprintf(o, "{\n  \"tool\": \"sdwacpi\", \"version\": \"%s\",\n"
	    "  \"source\": ", SDWACPI_VERSION);
	jstr(o, f->source);
	fprintf(o, ",\n  \"system\": {\"vendor\": ");
	jstr(o, f->si.maker);
	fprintf(o, ", \"product\": ");
	jstr(o, f->si.product);
	fprintf(o, ", \"family\": ");
	jstr(o, f->si.family);
	fprintf(o, ", \"sku\": ");
	jstr(o, f->si.sku);
	fprintf(o, "},\n  \"pci\": ");
	if (f->si.have_pci) {
		fprintf(o, "{\"selector\": ");
		jstr(o, f->si.pci_sel);
		fprintf(o, ", \"id\": \"%04x:%04x\", \"subsystem\": "
		    "\"%04x:%04x\", \"class\": \"0x%02x%02x\", \"progif\": "
		    "\"0x%02x\", \"dsp\": %s, \"driver\": ", f->si.vendor,
		    f->si.device, f->si.subvendor, f->si.subdevice, f->si.cls,
		    f->si.subcls, f->si.progif,
		    f->si.cls == 4 && f->si.subcls == 1 ? "true" : "false");
		if (f->si.pci_driver[0])
			jstr(o, f->si.pci_driver);
		else
			fprintf(o, "null");
		fprintf(o, "}");
	} else
		fprintf(o, "null");

	fprintf(o, ",\n  \"soundwire\": ");
	if (f->sndw == NULL)
		fprintf(o, "null");
	else {
		fprintf(o, "{\n    \"device\": ");
		jstr(o, f->sndw_path);
		fprintf(o, ", ");
		jhex(o, "adr", f->sndw_adr, 8, 1);
		fprintf(o, "\"ini\": ");
		jstr(o, f->ini_status);
		fprintf(o, ", \"ini_ok\": %s,\n    ",
		    f->ini_ok ? "true" : "false");
		if (f->props.has_master_count)
			fprintf(o, "\"master_count\": %u, ",
			    f->props.master_count);
		if (f->props_static.has_master_count)
			fprintf(o, "\"master_count_table_default\": %u, ",
			    f->props_static.master_count);
		if (f->props.has_manager_list)
			jhex(o, "manager_list", f->props.manager_list, 1, 1);
		if (f->links_err == 0) {
			jhex(o, "declared_links", f->links.list, 1, 1);
			jhex(o, "link_mask", f->links.link_mask, 1, 1);
		} else
			fprintf(o, "\"link_mask\": null, ");
		jhex(o, "peripheral_links", f->populated, 1, 0);
		fprintf(o, ",\n    \"controller_properties\": ");
		jprops(o, f->dsd, "    ");
		fprintf(o, ",\n    \"links\": [");
		for (i = 0, j = 0; i < SDW_INTEL_MAX_LINKS; i++) {
			struct linkinfo *li = &f->link[i];

			if (!li->present)
				continue;
			fprintf(o, "%s\n      {\"link\": %u, \"object\": ",
			    j++ ? "," : "", i);
			jstr(o, li->objname);
			fprintf(o, ", \"enabled\": %s, ",
			    f->links.link_mask & (1u << i) ? "true" : "false");
			jhex(o, "quirk_mask", li->quirk, 1, 1);
			jhex(o, "quirk_mask_table_default",
			    f->props_static.link_quirk_mask[i], 1, 0);
			fprintf(o, ",\n       \"properties\": ");
			jprops(o, li->props, "       ");
			fprintf(o, "}");
		}
		fprintf(o, "\n    ]\n  }");
	}

	fprintf(o, ",\n  \"peripherals\": [");
	for (i = 0; i < (unsigned)f->nperiph; i++) {
		struct periph *p = &f->periph[i];
		const char *mn = sdw_mfg_name(p->a.mfg_id);
		const char *pn = sdw_part_name(p->a.mfg_id, p->a.part_id);
		char path[256];

		asl_path(p->node, path, sizeof(path));
		fprintf(o, "%s\n    {\"device\": ", i ? "," : "");
		jstr(o, path);
		fprintf(o, ", ");
		jhex(o, "adr", p->adr, 16, 1);
		fprintf(o, "\"link\": %u, \"version\": %u, \"unique_id\": %u, ",
		    p->a.link, p->a.version, p->a.unique_id);
		jhex(o, "mfg_id", p->a.mfg_id, 4, 1);
		jhex(o, "part_id", p->a.part_id, 4, 1);
		jhex(o, "class_id", p->a.class_id, 2, 1);
		fprintf(o, "\"id\": \"%04x:%04x\", \"vendor\": ", p->a.mfg_id,
		    p->a.part_id);
		if (mn) jstr(o, mn); else fprintf(o, "null");
		fprintf(o, ", \"part\": ");
		if (pn) jstr(o, pn); else fprintf(o, "null");
		if (p->sta_known)
			fprintf(o, ", \"sta\": %ju", (uintmax_t)p->sta);
		fprintf(o, ",\n     \"properties\": ");
		jprops(o, p->dsd, "     ");
		{
			struct ep_json ej = { o, 0 };

			fprintf(o, ",\n     \"endpoints\": [");
			walk_endpoints(f->asl, p->node, p->dsd, ep_json, &ej);
			fprintf(o, "%s]", ej.n ? "\n     " : "");
		}
		fprintf(o, "}");
	}
	fprintf(o, "\n  ],\n  \"nhlt\": ");
	if (!f->have_nhlt)
		fprintf(o, "null");
	else {
		struct nhlt_info *ni = &f->nhlt;

		dmic = nhlt_dmic_endpoints(ni, &mics);
		fprintf(o, "{\"length\": %u, \"endpoint_count\": %u, "
		    "\"truncated\": %s, \"dmic_endpoints\": %d, "
		    "\"dmic_microphones\": %d, \"oed_size\": %u,\n"
		    "    \"endpoints\": [", f->nhlt_tbl->len, ni->nendpoints,
		    ni->truncated ? "true" : "false", dmic, mics,
		    ni->oed_size);
		for (i = 0; i < ni->nendpoints_decoded; i++) {
			struct nhlt_endpoint *ep = &ni->endpoints[i];

			fprintf(o, "%s\n      {\"index\": %u, \"link_type\": %u, "
			    "\"link\": ", i ? "," : "", i, ep->link_type);
			jstr(o, nhlt_link_name(ep->link_type));
			fprintf(o, ", \"direction\": ");
			jstr(o, nhlt_dir_name(ep->direction));
			fprintf(o, ", ");
			jhex(o, "vendor_id", ep->vendor_id, 4, 1);
			jhex(o, "device_id", ep->device_id, 4, 1);
			jhex(o, "revision_id", ep->revision_id, 4, 1);
			jhex(o, "subsystem_id", ep->subsystem_id, 8, 1);
			fprintf(o, "\"instance_id\": %u, \"device_type\": %u, "
			    "\"virtual_bus_id\": %u, \"device_config_size\": "
			    "%u, ", ep->instance_id, ep->device_type,
			    ep->virtual_bus_id, ep->devcfg_size);
			if (ep->has_config_type)
				fprintf(o, "\"config_type\": %u, ",
				    ep->config_type);
			if (ep->has_array_type)
				jhex(o, "array_type", ep->array_type, 2, 1);
			fprintf(o, "\"mic_count\": %d, \"max_channels\": %d,\n"
			    "       \"formats\": [", ep->mic_count,
			    ep->max_channels);
			for (j = 0; j < ep->nformats_decoded; j++) {
				struct nhlt_format *fm = &ep->formats[j];

				fprintf(o, "%s\n         {\"channels\": %u, "
				    "\"rate\": %u, \"bits\": %u, "
				    "\"valid_bits\": %u, ", j ? "," : "",
				    fm->channels, fm->rate, fm->bits,
				    fm->valid_bits);
				jhex(o, "channel_mask", fm->channel_mask, 1, 1);
				fprintf(o, "\"blob_size\": %u}", fm->blob_size);
			}
			fprintf(o, "]}");
		}
		fprintf(o, "\n    ]}");
	}
	fprintf(o, "\n}\n");
}

/* ---------------------------------------------------------------- */
/* ASL source                                                         */

static char *
slurp(const char *path, size_t *lenp)
{
	char *buf;
	size_t cap, len;
	ssize_t r;
	int fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		return (NULL);
	cap = 1 << 20;
	len = 0;
	buf = malloc(cap + 1);
	while (buf != NULL && (r = read(fd, buf + len, cap - len)) > 0) {
		len += (size_t)r;
		if (len == cap) {
			cap *= 2;
			buf = realloc(buf, cap + 1);
		}
	}
	close(fd);
	if (buf == NULL)
		return (NULL);
	buf[len] = '\0';
	*lenp = len;
	return (buf);
}

static int
write_all(const char *path, const void *data, size_t len)
{
	FILE *f;
	int r;

	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	r = fwrite(data, len, 1, f) == 1 ? 0 : -1;
	if (fclose(f) != 0)
		r = -1;
	return (r);
}

/* Builds the combined AML in 'dir' and runs iasl -d on it. */
static char *
disassemble(const struct acpi_tbls *ts, const char *dir, size_t *lenp)
{
	char aml[1024], prefix[1024], dsl[1024], log[1024];
	uint8_t *buf;
	size_t len;
	pid_t pid;
	int st, fd;

	if ((buf = acpitab_combined_aml(ts, &len)) == NULL)
		return (NULL);
	snprintf(aml, sizeof(aml), "%s/combined.aml", dir);
	snprintf(prefix, sizeof(prefix), "%s/combined", dir);
	snprintf(dsl, sizeof(dsl), "%s/combined.dsl", dir);
	snprintf(log, sizeof(log), "%s/iasl.log", dir);
	if (write_all(aml, buf, len) != 0) {
		fprintf(stderr, "sdwacpi: %s: %s\n", aml, strerror(errno));
		return (NULL);
	}
	free(buf);
	if ((pid = fork()) < 0)
		return (NULL);
	if (pid == 0) {
		if ((fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
		}
		execlp("iasl", "iasl", "-d", "-p", prefix, aml, (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0) {
		fprintf(stderr, "sdwacpi: iasl -d failed (see %s)\n", log);
		return (NULL);
	}
	return (slurp(dsl, lenp));
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: sdwacpi [-jn] [-D dir] [-a file.asl] [-s dir]\n"
	    "  (default)    read ACPI tables from this machine (/dev/mem, "
	    "read-only)\n"
	    "  -D dir       read raw tables (*.dat), nvs.txt and system.txt "
	    "from dir\n"
	    "  -a file      use this iasl/acpidump -dt ASL instead of running "
	    "iasl\n"
	    "  -s dir       save raw tables, combined AML/ASL, nvs.txt and "
	    "system.txt\n"
	    "  -j           JSON output\n"
	    "  -n           do not evaluate _INI (table defaults only)\n");
	exit(1);
}

int
main(int argc, char **argv)
{
	struct acpi_tbls ts;
	struct memsrc ms;
	struct facts f;
	struct asl *a;
	const char *dir, *aslfile, *savedir;
	char err[512], tmpdir[] = "/tmp/sdwacpi.XXXXXX", *text;
	const char *workdir;
	size_t len;
	int ch, json, have_mem;

	dir = aslfile = savedir = NULL;
	json = 0;
	memset(&f, 0, sizeof(f));
	memset(&ms, 0, sizeof(ms));
	ms.fd = -1;
	while ((ch = getopt(argc, argv, "a:D:jns:h")) != -1) {
		switch (ch) {
		case 'a': aslfile = optarg; break;
		case 'D': dir = optarg; break;
		case 'j': json = 1; break;
		case 'n': f.static_only = 1; break;
		case 's': savedir = optarg; break;
		default: usage();
		}
	}
	if (optind != argc)
		usage();

	if (dir != NULL) {
		if (acpitab_dir(&ts, &ms, dir, err, sizeof(err)) != 0) {
			fprintf(stderr, "sdwacpi: %s\n", err);
			return (1);
		}
		f.source = dir;
		sysid_load(&f.si, dir);
		have_mem = ms.n > 0;
	} else {
		if (acpitab_live(&ts, &ms, err, sizeof(err)) != 0) {
			fprintf(stderr, "sdwacpi: %s\n", err);
			return (1);
		}
		f.source = "live";
		f.live = 1;
#ifdef __FreeBSD__
		sysid_live(&f.si);
#endif
		have_mem = 1;
	}

	if (savedir != NULL) {
		if (mkdir(savedir, 0755) != 0 && errno != EEXIST) {
			fprintf(stderr, "sdwacpi: %s: %s\n", savedir,
			    strerror(errno));
			return (1);
		}
		workdir = savedir;
	} else {
		if (aslfile == NULL && mkdtemp(tmpdir) == NULL) {
			fprintf(stderr, "sdwacpi: mkdtemp: %s\n",
			    strerror(errno));
			return (1);
		}
		workdir = tmpdir;
	}

	if (aslfile != NULL)
		text = slurp(aslfile, &len);
	else
		text = disassemble(&ts, workdir, &len);
	if (text == NULL) {
		fprintf(stderr, "sdwacpi: no ASL to read\n");
		return (1);
	}

	a = asl_parse(text, len);
	if (have_mem)
		asl_set_memread(a, memsrc_read, &ms);
	gather(a, &f, &ts, have_mem);

	if (savedir != NULL) {
		if (acpitab_save(&ts, &ms, savedir, err, sizeof(err)) != 0 ||
		    sysid_save(&f.si, savedir) != 0) {
			fprintf(stderr, "sdwacpi: save: %s\n", err);
			return (1);
		}
	} else if (aslfile == NULL) {
		/* Tidy the private temp dir (fixed names only). */
		char p[1100];
		static const char *names[] = { "combined.aml", "combined.dsl",
		    "iasl.log", NULL };
		int k;

		for (k = 0; names[k] != NULL; k++) {
			snprintf(p, sizeof(p), "%s/%s", tmpdir, names[k]);
			unlink(p);
		}
		rmdir(tmpdir);
	}

	if (json)
		print_json(stdout, &f);
	else
		print_text(stdout, &f);
	return (f.sndw == NULL && !f.have_nhlt ? 2 : 0);
}
