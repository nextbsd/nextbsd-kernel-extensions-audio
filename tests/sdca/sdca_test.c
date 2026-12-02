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
 * sdca_test: SDCA control address encoding (common/sdw_sdca.h), E39 T10.
 *
 * The expected values are worked out by hand from the bit layout in
 * sdw_sdca.h, and the RT1316 and RT714 rows are addresses the XPS 13
 * 9320's codecs acknowledged (dev.sdw.N.reg, 2026-12-02).
 *
 *   cc -I common -o sdca_test tests/sdca/sdca_test.c && ./sdca_test
 */

#include <stdint.h>
#include <stdio.h>

#include "sdw_sdca.h"

static const struct {
	unsigned int	fn, ent, ctl, ch;
	uint32_t	want;
	const char	*why;
} cases[] = {
	{ 0, 0, 0, 0, 0x40000000, "base: bit 30 only" },
	{ 7, 0, 0, 0, 0x41c00000, "function 7: bits 24:22" },
	{ 0, 0x3f, 0, 0, 0x40001f80, "entity 0x3f: bits 12:7" },
	{ 0, 0x40, 0, 0, 0x40200000, "entity bit 6: bit 21" },
	{ 0, 0, 0x0f, 0, 0x40000078, "control 0xf: bits 6:3" },
	{ 0, 0, 0x30, 0, 0x40180000, "control bits 5:4: bits 20:19" },
	{ 0, 0, 0, 0x07, 0x40000007, "channel 7: bits 2:0" },
	{ 0, 0, 0, 0x38, 0x40038000, "channel bits 5:3: bits 17:15" },
	{ 4, 0, 1, 0, 0x41000008, "RT1316 function 4 entity 0 commit mask" },
	{ 4, 0x21, 2, 1, 0x41001091, "RT1316 entity 0x21 control 2 ch 1" },
	{ 4, 0x31, 0x10, 2, 0x41081882, "RT1316 entity 0x31 control 0x10" },
	{ 4, 0x03, 2, 1, 0x41000191, "RT1316 entity 3 volume ch 1 (MBQ)" },
	{ 2, 0, 0x10, 0, 0x40880000, "RT714 function 2 entity 0 status" },
	{ 2, 0x06, 1, 2, 0x4080030a, "RT714 entity 6 control 1 ch 2" },
};

int
main(void)
{
	uint32_t got;
	unsigned int i;
	int fail;

	fail = 0;
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		got = sdw_sdca_ctl(cases[i].fn, cases[i].ent, cases[i].ctl,
		    cases[i].ch);
		if (got != cases[i].want) {
			printf("FAIL %s: 0x%08x, want 0x%08x\n", cases[i].why,
			    got, cases[i].want);
			fail = 1;
		} else
			printf("ok   %s: 0x%08x\n", cases[i].why, got);
	}
	if (sdw_sdca_mbq(0x41000191) != 0x41002191) {
		printf("FAIL MBQ of 0x41000191: 0x%08x\n",
		    sdw_sdca_mbq(0x41000191));
		fail = 1;
	} else
		printf("ok   MBQ address of 0x41000191: 0x41002191\n");
	if (sdw_sdca_next(0x41000191) != 0x41004191) {
		printf("FAIL next of 0x41000191\n");
		fail = 1;
	} else
		printf("ok   next address of 0x41000191: 0x41004191\n");
	return (fail);
}
