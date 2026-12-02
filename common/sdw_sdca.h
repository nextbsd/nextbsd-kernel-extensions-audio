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

#ifndef _SDW_SDCA_H_
#define _SDW_SDCA_H_

/*
 * SDCA control addresses (SDCA 1.0, 7.1.3), shared by the kernel's regmap
 * (IntelSOFAudio/src/sdw_regmap.c) and its unit test (tests/sdca).
 *
 * Bit 30 is set; the function number is in bits 24:22; the entity number
 * is split into bit 21 (its bit 6) and bits 12:7 (its bits 5:0); the
 * control selector into bits 20:19 (its bits 5:4) and bits 6:3 (its bits
 * 3:0); the channel number into bits 17:15 (its bits 5:3) and bits 2:0
 * (its bits 2:0). Bit 13 selects the MBQ register of a multi-byte control,
 * bit 14 the "next" value of a dual-ranked one.
 */

#define	SDW_SDCA_CTL_BASE	(1u << 30)
#define	SDW_SDCA_MBQ		(1u << 13)
#define	SDW_SDCA_NEXT		(1u << 14)

static inline uint32_t
sdw_sdca_ctl(unsigned int fn, unsigned int ent, unsigned int ctl,
    unsigned int ch)
{
	return (SDW_SDCA_CTL_BASE |
	    (fn & 0x7) << 22 |
	    (ent & 0x40) << 15 | (ent & 0x3f) << 7 |
	    (ctl & 0x30) << 15 | (ctl & 0x0f) << 3 |
	    (ch & 0x38) << 12 | (ch & 0x07));
}

static inline uint32_t
sdw_sdca_mbq(uint32_t reg)
{
	return (reg | SDW_SDCA_MBQ);
}

static inline uint32_t
sdw_sdca_next(uint32_t reg)
{
	return (reg | SDW_SDCA_NEXT);
}

#endif /* !_SDW_SDCA_H_ */
