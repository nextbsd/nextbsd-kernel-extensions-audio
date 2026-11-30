/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Joseph Maloney
 *
 * ACPI table sources for sdwacpi: physical memory (like acpidump(8))
 * or a directory of raw tables, plus a recorder for the NVS bytes that
 * method evaluation reads, so a saved dump replays offline.
 */

#ifndef _ACPITAB_H_
#define	_ACPITAB_H_

#include <stddef.h>
#include <stdint.h>

struct acpi_tbl {
	char		 sig[5];
	uint64_t	 addr;		/* physical address, 0 if from file */
	uint8_t		*data;
	uint32_t	 len;
	char		 file[64];	/* name used when saving */
};

struct acpi_tbls {
	struct acpi_tbl	*t;
	int		 n;
	int		 live;
};

struct memchunk {
	uint64_t	 addr;
	size_t		 len;
	uint8_t		*data;
};

struct memsrc {
	int		 fd;		/* /dev/mem, or -1 offline */
	struct memchunk	*c;		/* reads seen / loaded */
	int		 n, cap;
};

int	acpitab_live(struct acpi_tbls *, struct memsrc *, char *err, size_t);
int	acpitab_dir(struct acpi_tbls *, struct memsrc *, const char *dir,
	    char *err, size_t);
int	acpitab_save(const struct acpi_tbls *, const struct memsrc *,
	    const char *dir, char *err, size_t);
const struct acpi_tbl *acpitab_find(const struct acpi_tbls *, const char *sig);

/* Combined DSDT+SSDT AML, the way acpidump -d feeds iasl. */
uint8_t	*acpitab_combined_aml(const struct acpi_tbls *, size_t *len);

/* asl_memread_t over a memsrc. */
int	memsrc_read(void *ctx, uint64_t addr, void *buf, size_t len);

#endif /* !_ACPITAB_H_ */
