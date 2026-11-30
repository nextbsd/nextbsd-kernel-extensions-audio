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
 * ACPI table sources; see acpitab.h.  /dev/mem is only ever opened
 * read-only.
 */

#include <sys/types.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "acpitab.h"

#define	SDT_HDR_LEN	36
#define	MAX_TBL_LEN	(16u * 1024 * 1024)

static uint32_t
le32(const uint8_t *p)
{
	return ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	    (uint32_t)p[3] << 24);
}

#ifdef __FreeBSD__
static uint64_t
le64(const uint8_t *p)
{
	return ((uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32);
}
#endif

static int
pread_all(int fd, void *buf, size_t len, uint64_t off)
{
	ssize_t r;

	r = pread(fd, buf, len, (off_t)off);
	return (r == (ssize_t)len ? 0 : -1);
}

static void
add_tbl(struct acpi_tbls *ts, const char *sig, uint64_t addr, uint8_t *data,
    uint32_t len)
{
	struct acpi_tbl *t;

	ts->t = realloc(ts->t, (ts->n + 1) * sizeof(*ts->t));
	if (ts->t == NULL) {
		fprintf(stderr, "sdwacpi: out of memory\n");
		exit(2);
	}
	t = &ts->t[ts->n++];
	memset(t, 0, sizeof(*t));
	memcpy(t->sig, sig, 4);
	t->addr = addr;
	t->data = data;
	t->len = len;
}

#ifdef __FreeBSD__
static uint8_t *
read_phys_table(int fd, uint64_t addr, uint32_t *lenp)
{
	uint8_t hdr[SDT_HDR_LEN], *buf;
	uint32_t len;

	if (pread_all(fd, hdr, sizeof(hdr), addr) != 0)
		return (NULL);
	len = le32(hdr + 4);
	if (len < SDT_HDR_LEN || len > MAX_TBL_LEN)
		return (NULL);
	if ((buf = malloc(len)) == NULL)
		return (NULL);
	if (pread_all(fd, buf, len, addr) != 0) {
		free(buf);
		return (NULL);
	}
	*lenp = len;
	return (buf);
}

#endif

int
acpitab_live(struct acpi_tbls *ts, struct memsrc *ms, char *err, size_t errlen)
{
#ifdef __FreeBSD__
	u_long rsdp_addr;
	size_t sz;
	uint8_t rsdp[36], *root, *tbl, *facp;
	uint64_t root_addr, a, dsdt;
	uint32_t root_len, len, i, n, esz;
	int fd, xsdt;

	memset(ts, 0, sizeof(*ts));
	ts->live = 1;
	sz = sizeof(rsdp_addr);
	if (sysctlbyname("machdep.acpi_root", &rsdp_addr, &sz, NULL, 0) != 0 ||
	    rsdp_addr == 0) {
		snprintf(err, errlen, "machdep.acpi_root: %s", strerror(errno));
		return (-1);
	}
	if ((fd = open("/dev/mem", O_RDONLY)) < 0) {
		snprintf(err, errlen, "/dev/mem: %s", strerror(errno));
		return (-1);
	}
	ms->fd = fd;
	if (pread_all(fd, rsdp, sizeof(rsdp), rsdp_addr) != 0 ||
	    memcmp(rsdp, "RSD PTR ", 8) != 0) {
		snprintf(err, errlen, "no RSDP at 0x%lx", rsdp_addr);
		return (-1);
	}
	xsdt = rsdp[15] >= 2 && le64(rsdp + 24) != 0;
	root_addr = xsdt ? le64(rsdp + 24) : le32(rsdp + 16);
	esz = xsdt ? 8 : 4;
	if ((root = read_phys_table(fd, root_addr, &root_len)) == NULL) {
		snprintf(err, errlen, "cannot read %s at 0x%jx",
		    xsdt ? "XSDT" : "RSDT", (uintmax_t)root_addr);
		return (-1);
	}
	add_tbl(ts, xsdt ? "XSDT" : "RSDT", root_addr, root, root_len);
	n = (root_len - SDT_HDR_LEN) / esz;
	facp = NULL;
	len = 0;
	for (i = 0; i < n; i++) {
		a = xsdt ? le64(root + SDT_HDR_LEN + i * 8) :
		    le32(root + SDT_HDR_LEN + i * 4);
		if ((tbl = read_phys_table(fd, a, &len)) == NULL)
			continue;
		add_tbl(ts, (char *)tbl, a, tbl, len);
		if (memcmp(tbl, "FACP", 4) == 0)
			facp = tbl;
	}
	if (facp != NULL) {
		uint32_t flen = le32(facp + 4);

		dsdt = 0;
		if (flen >= 148)
			dsdt = le64(facp + 140);
		if (dsdt == 0 && flen >= 44)
			dsdt = le32(facp + 40);
		if (dsdt != 0 && (tbl = read_phys_table(fd, dsdt, &len)) != NULL)
			add_tbl(ts, "DSDT", dsdt, tbl, len);
	}
	if (acpitab_find(ts, "DSDT") == NULL) {
		snprintf(err, errlen, "no DSDT found");
		return (-1);
	}
	return (0);
#else
	(void)ts;
	(void)ms;
	snprintf(err, errlen, "live tables need FreeBSD/NextBSD; use -D");
	return (-1);
#endif
}

/* Natural order: ssdt2.dat before ssdt10.dat. */
static int
natcmp(const void *pa, const void *pb)
{
	const char *a = *(const char * const *)pa;
	const char *b = *(const char * const *)pb;

	while (*a != '\0' && *b != '\0') {
		if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
			unsigned long x = strtoul(a, (char **)&a, 10);
			unsigned long y = strtoul(b, (char **)&b, 10);

			if (x != y)
				return (x < y ? -1 : 1);
			continue;
		}
		if (*a != *b)
			return ((unsigned char)*a - (unsigned char)*b);
		a++;
		b++;
	}
	return ((unsigned char)*a - (unsigned char)*b);
}

static uint8_t *
read_file(const char *path, size_t *lenp)
{
	uint8_t *buf;
	size_t cap, len;
	ssize_t r;
	int fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		return (NULL);
	cap = 65536;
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
	if (buf != NULL)
		buf[len] = '\0';
	*lenp = len;
	return (buf);
}

static void
load_nvs(struct memsrc *ms, const char *path)
{
	char line[8192], *p, *ep;
	struct memchunk *c;
	FILE *f;
	size_t k;

	if ((f = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (line[0] == '#')
			continue;
		if (ms->n == ms->cap) {
			ms->cap = ms->cap ? ms->cap * 2 : 16;
			ms->c = realloc(ms->c, ms->cap * sizeof(*ms->c));
		}
		c = &ms->c[ms->n];
		c->addr = strtoull(line, &ep, 0);
		c->len = strtoul(ep, &p, 0);
		if (p == ep || c->len == 0 || c->len > 4096)
			continue;
		c->data = calloc(1, c->len);
		while (*p == ' ')
			p++;
		for (k = 0; k < c->len && isxdigit((unsigned char)p[0]) &&
		    isxdigit((unsigned char)p[1]); k++, p += 2) {
			char hx[3] = { p[0], p[1], '\0' };

			c->data[k] = (uint8_t)strtoul(hx, NULL, 16);
		}
		if (k == c->len)
			ms->n++;
	}
	fclose(f);
}

int
acpitab_dir(struct acpi_tbls *ts, struct memsrc *ms, const char *dir,
    char *err, size_t errlen)
{
	struct dirent *de;
	char **names, path[1024];
	uint8_t *buf;
	size_t len, nn, cap, k;
	DIR *d;

	memset(ts, 0, sizeof(*ts));
	ms->fd = -1;
	if ((d = opendir(dir)) == NULL) {
		snprintf(err, errlen, "%s: %s", dir, strerror(errno));
		return (-1);
	}
	names = NULL;
	nn = cap = 0;
	while ((de = readdir(d)) != NULL) {
		const char *dot = strrchr(de->d_name, '.');

		if (dot == NULL || (strcmp(dot, ".dat") != 0 &&
		    strcmp(dot, ".aml") != 0))
			continue;
		if (strcmp(de->d_name, "combined.aml") == 0)
			continue;
		if (nn == cap) {
			cap = cap ? cap * 2 : 32;
			names = realloc(names, cap * sizeof(*names));
		}
		names[nn++] = strdup(de->d_name);
	}
	closedir(d);
	if (nn > 0)
		qsort(names, nn, sizeof(*names), natcmp);
	for (k = 0; k < nn; k++) {
		snprintf(path, sizeof(path), "%s/%s", dir, names[k]);
		if ((buf = read_file(path, &len)) == NULL || len < 8)
			continue;
		/* FACS has no length-checked SDT header; keep it anyway. */
		if (len >= SDT_HDR_LEN && le32(buf + 4) < len &&
		    le32(buf + 4) >= SDT_HDR_LEN)
			len = le32(buf + 4);
		add_tbl(ts, (char *)buf, 0, buf, (uint32_t)len);
		snprintf(ts->t[ts->n - 1].file, sizeof(ts->t[0].file), "%s",
		    names[k]);
	}
	snprintf(path, sizeof(path), "%s/nvs.txt", dir);
	load_nvs(ms, path);
	if (acpitab_find(ts, "DSDT") == NULL) {
		snprintf(err, errlen, "%s: no DSDT (dsdt.dat) found", dir);
		return (-1);
	}
	return (0);
}

const struct acpi_tbl *
acpitab_find(const struct acpi_tbls *ts, const char *sig)
{
	int i;

	for (i = 0; i < ts->n; i++)
		if (memcmp(ts->t[i].sig, sig, 4) == 0)
			return (&ts->t[i]);
	return (NULL);
}

uint8_t *
acpitab_combined_aml(const struct acpi_tbls *ts, size_t *lenp)
{
	const struct acpi_tbl *dsdt;
	uint8_t *buf, sum;
	size_t len, k;
	int i;

	if ((dsdt = acpitab_find(ts, "DSDT")) == NULL)
		return (NULL);
	len = dsdt->len;
	for (i = 0; i < ts->n; i++)
		if (memcmp(ts->t[i].sig, "SSDT", 4) == 0 &&
		    ts->t[i].len > SDT_HDR_LEN)
			len += ts->t[i].len - SDT_HDR_LEN;
	if ((buf = malloc(len)) == NULL)
		return (NULL);
	memcpy(buf, dsdt->data, dsdt->len);
	k = dsdt->len;
	for (i = 0; i < ts->n; i++)
		if (memcmp(ts->t[i].sig, "SSDT", 4) == 0 &&
		    ts->t[i].len > SDT_HDR_LEN) {
			memcpy(buf + k, ts->t[i].data + SDT_HDR_LEN,
			    ts->t[i].len - SDT_HDR_LEN);
			k += ts->t[i].len - SDT_HDR_LEN;
		}
	buf[4] = len & 0xff;
	buf[5] = (len >> 8) & 0xff;
	buf[6] = (len >> 16) & 0xff;
	buf[7] = (len >> 24) & 0xff;
	buf[9] = 0;
	sum = 0;
	for (k = 0; k < len; k++)
		sum += buf[k];
	buf[9] = (uint8_t)(0x100 - sum);
	*lenp = len;
	return (buf);
}

int
memsrc_read(void *ctx, uint64_t addr, void *buf, size_t len)
{
	struct memsrc *ms = ctx;
	struct memchunk *c;
	int i;

	for (i = 0; i < ms->n; i++) {
		c = &ms->c[i];
		if (addr >= c->addr && addr + len <= c->addr + c->len) {
			memcpy(buf, c->data + (addr - c->addr), len);
			return (0);
		}
	}
	if (ms->fd < 0)
		return (-1);
	if (pread_all(ms->fd, buf, len, addr) != 0)
		return (-1);
	/* Remember it, so -s can save what the evaluation read. */
	if (ms->n == ms->cap) {
		ms->cap = ms->cap ? ms->cap * 2 : 16;
		ms->c = realloc(ms->c, ms->cap * sizeof(*ms->c));
	}
	c = &ms->c[ms->n++];
	c->addr = addr;
	c->len = len;
	c->data = malloc(len);
	memcpy(c->data, buf, len);
	return (0);
}

static int
write_file(const char *path, const void *data, size_t len)
{
	FILE *f;

	if ((f = fopen(path, "w")) == NULL)
		return (-1);
	if (len > 0 && fwrite(data, len, 1, f) != 1) {
		fclose(f);
		return (-1);
	}
	return (fclose(f));
}

int
acpitab_save(const struct acpi_tbls *ts, const struct memsrc *ms,
    const char *dir, char *err, size_t errlen)
{
	char path[1024], name[16];
	int i, j, nssdt, dup;
	size_t k;
	FILE *f;

	nssdt = 0;
	for (i = 0; i < ts->n; i++) {
		const struct acpi_tbl *t = &ts->t[i];
		char sig[5];

		for (j = 0; j < 4; j++)
			sig[j] = tolower((unsigned char)t->sig[j]);
		sig[4] = '\0';
		if (memcmp(t->sig, "SSDT", 4) == 0)
			snprintf(name, sizeof(name), "ssdt%d.dat", ++nssdt);
		else {
			dup = 0;
			for (j = 0; j < i; j++)
				if (memcmp(ts->t[j].sig, t->sig, 4) == 0)
					dup++;
			if (dup)
				snprintf(name, sizeof(name), "%s%d.dat", sig,
				    dup + 1);
			else
				snprintf(name, sizeof(name), "%s.dat", sig);
		}
		snprintf(path, sizeof(path), "%s/%s", dir, name);
		if (write_file(path, t->data, t->len) != 0) {
			snprintf(err, errlen, "%s: %s", path, strerror(errno));
			return (-1);
		}
	}
	snprintf(path, sizeof(path), "%s/nvs.txt", dir);
	if ((f = fopen(path, "w")) == NULL) {
		snprintf(err, errlen, "%s: %s", path, strerror(errno));
		return (-1);
	}
	fprintf(f, "# physical-address length hex-bytes: memory that "
	    "sdwacpi read while evaluating _INI\n");
	for (i = 0; i < ms->n; i++) {
		fprintf(f, "0x%jx %zu ", (uintmax_t)ms->c[i].addr,
		    ms->c[i].len);
		for (k = 0; k < ms->c[i].len; k++)
			fprintf(f, "%02x", ms->c[i].data[k]);
		fprintf(f, "\n");
	}
	fclose(f);
	return (0);
}
