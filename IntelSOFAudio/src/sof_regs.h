/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2017 Intel Corporation
 *
 * Modified for NextBSD, 2026: the register layout of the Intel HD Audio
 * controller in DSP mode (cAVS 1.8/2.x, Cannon Lake IPC layout), taken from
 * Linux sound/soc/sof/intel/hda.h (dual GPL-2.0-only OR BSD-3-Clause, used
 * here under BSD-3-Clause), cut down to what the NextBSD driver uses and
 * rewritten without the Linux BIT()/GENMASK() helpers.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *  * Neither the name of Intel Corporation nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _SOF_REGS_H_
#define _SOF_REGS_H_

/*
 * PCI configuration space.
 */
#define	SOF_PCI_TCSEL			0x44	/* traffic class select */
#define	SOF_PCI_TCSEL_MASK		0x07
#define	SOF_PCI_CGCTL			0x48	/* clock gating control */
#define	SOF_PCI_CGCTL_MISCBDCGE		0x40	/* misc. backbone clock gating */

/*
 * BAR0, the HD Audio controller. The standard registers (GCAP, GCTL, INTCTL,
 * ...) come from FreeBSD's hdac_reg.h; these are the Intel additions.
 */
#define	SOF_HDA_LLCH			0x14	/* first extended capability */
#define	SOF_HDA_VS_D0I3C		0x104a	/* 1 byte: D0i3 control */

/* Extended capability header. */
#define	SOF_HDA_CAP_ID_SHIFT		16
#define	SOF_HDA_CAP_ID_MASK		(0xfffu << SOF_HDA_CAP_ID_SHIFT)
#define	SOF_HDA_CAP_NEXT_MASK		0xffff
#define	SOF_HDA_MAX_CAPS		10

#define	SOF_HDA_GTS_CAP_ID		0x1	/* global time sync */
#define	SOF_HDA_ML_CAP_ID		0x2	/* multi-link */
#define	SOF_HDA_PP_CAP_ID		0x3	/* processing pipe (the DSP) */
#define	SOF_HDA_SPIB_CAP_ID		0x4	/* software position in buffer */
#define	SOF_HDA_DRSM_CAP_ID		0x5	/* DMA resume */

/* Processing pipe capability, relative to its header. */
#define	SOF_HDA_PP_PPCTL		0x04
#define	SOF_HDA_PP_PPSTS		0x08
#define	SOF_HDA_PPCTL_PIE		0x80000000u	/* DSP interrupt enable */
#define	SOF_HDA_PPCTL_GPROCEN		0x40000000u	/* global processing enable */

/* Stream descriptors: 0x80 + 0x20 * index, status at +3. */
#define	SOF_HDA_SD_BASE			0x80
#define	SOF_HDA_SD_SIZE			0x20
#define	SOF_HDA_SD_STS			0x03
#define	SOF_HDA_SD_STS_INT_MASK		0x1c	/* BCIS | FIFOE | DESE */

/*
 * BAR4, the DSP.
 */
#define	SOF_DSP_REG_ADSPCS		0x04	/* core control and status */
#define	SOF_DSP_REG_ADSPIC		0x08	/* interrupt control */
#define	SOF_DSP_REG_ADSPIS		0x0c	/* interrupt status */
#define	SOF_DSP_REG_ADSPIC2		0x10
#define	SOF_DSP_REG_ADSPIS2		0x14

#define	SOF_DSP_ADSPIC_IPC		0x00000001u
#define	SOF_DSP_ADSPIS_IPC		0x00000001u
#define	SOF_DSP_ADSPIC_CL_DMA		0x00000002u
#define	SOF_DSP_ADSPIS_CL_DMA		0x00000002u
#define	SOF_DSP_ADSPIC2_SNDW		0x00000020u
#define	SOF_DSP_ADSPIS2_SNDW		0x00000020u

/* ADSPCS fields: one bit per core in each byte. */
#define	SOF_DSP_ADSPCS_CRST(cm)		((uint32_t)(cm) << 0)	/* reset */
#define	SOF_DSP_ADSPCS_CSTALL(cm)	((uint32_t)(cm) << 8)	/* stall */
#define	SOF_DSP_ADSPCS_SPA(cm)		((uint32_t)(cm) << 16)	/* set power active */
#define	SOF_DSP_ADSPCS_CPA(cm)		((uint32_t)(cm) << 24)	/* current power active */

/* IPC doorbells, Cannon Lake layout (CNL, TGL, ADL). */
#define	SOF_CNL_IPC_BASE		0xc0
#define	SOF_CNL_REG_HIPCTDR		(SOF_CNL_IPC_BASE + 0x00)	/* DSP -> host request */
#define	SOF_CNL_REG_HIPCTDA		(SOF_CNL_IPC_BASE + 0x04)	/* host's ack of it */
#define	SOF_CNL_REG_HIPCTDD		(SOF_CNL_IPC_BASE + 0x08)	/* its extension */
#define	SOF_CNL_REG_HIPCIDR		(SOF_CNL_IPC_BASE + 0x10)	/* host -> DSP request */
#define	SOF_CNL_REG_HIPCIDA		(SOF_CNL_IPC_BASE + 0x14)	/* DSP's ack of it */
#define	SOF_CNL_REG_HIPCIDD		(SOF_CNL_IPC_BASE + 0x18)	/* its extension */
#define	SOF_CNL_REG_HIPCCTL		(SOF_CNL_IPC_BASE + 0x28)

#define	SOF_CNL_HIPCIDR_BUSY		0x80000000u
#define	SOF_CNL_HIPCIDR_MSG_MASK	0x7fffffffu
#define	SOF_CNL_HIPCIDA_DONE		0x80000000u
#define	SOF_CNL_HIPCIDA_MSG_MASK	0x7fffffffu
#define	SOF_CNL_HIPCTDR_BUSY		0x80000000u
#define	SOF_CNL_HIPCTDR_MSG_MASK	0x7fffffffu
#define	SOF_CNL_HIPCTDA_DONE		0x80000000u
#define	SOF_CNL_HIPCTDD_MSG_MASK	0x7fffffffu
#define	SOF_CNL_HIPCCTL_DONE		0x00000002u
#define	SOF_CNL_HIPCCTL_BUSY		0x00000001u

/* SRAM windows. Window 0 holds the ROM/firmware status "registers". */
#define	SOF_SRAM_WINDOW_OFFSET(x)	(0x80000 + (x) * 0x20000)
#define	SOF_DSP_MBOX_OFFSET		SOF_SRAM_WINDOW_OFFSET(0)
#define	SOF_DSP_SRAM_ROM_STATUS		(SOF_DSP_MBOX_OFFSET + 0x0)
#define	SOF_DSP_SRAM_ROM_ERROR		(SOF_DSP_MBOX_OFFSET + 0x4)
#define	SOF_DSP_MBOX_UPLINK_OFFSET	0x81000
/* Once the firmware runs, the same registers hold its status. */
#define	SOF_DSP_SRAM_FW_STATUS		(SOF_DSP_MBOX_OFFSET + 0x4)
#define	SOF_DSP_SRAM_FW_TRACEP		(SOF_DSP_MBOX_OFFSET + 0x8)

/* ROM IPC: the first message the host sends to the ROM. */
#define	SOF_DSP_ROM_IPC_CONTROL		0x01000000u
#define	SOF_DSP_ROM_IPC_PURGE_FW	0x00004000u
#define	SOF_DSP_ROM_IPC_STREAM_SHIFT	9

/* ROM/firmware status register (FSR) fields. */
#define	SOF_FSR_STATE_MASK		0x00ffffffu
#define	SOF_FSR_WAIT_STATE_MASK		0x0f000000u
#define	SOF_FSR_WAIT_STATE_SHIFT	24
#define	SOF_FSR_MODULE_MASK		0x70000000u
#define	SOF_FSR_MODULE_SHIFT		28
#define	SOF_FSR_HALTED			0x80000000u

#define	SOF_FSR_STATE_INIT		0x0
#define	SOF_FSR_STATE_INIT_DONE		0x1
#define	SOF_FSR_STATE_FW_ENTERED	0x5

/* ROM init attempts before giving up. */
#define	SOF_FW_BOOT_ATTEMPTS		3

/* Timeouts and poll interval, from Linux. */
#define	SOF_DSP_REG_POLL_INTERVAL_US	500
#define	SOF_DSP_RESET_TIMEOUT_US	50000
#define	SOF_DSP_PD_TIMEOUT_US		50000
#define	SOF_DSP_INIT_TIMEOUT_US		500000
#define	SOF_IPC_TIMEOUT_MS		500
#define	SOF_HDA_CTRL_RESET_TIMEOUT_US	100000

/* Tiger Lake / Alder Lake (cAVS 2.5): four cores, the host manages core 0. */
#define	SOF_TGL_CORES			4
#define	SOF_TGL_INIT_CORE_MASK		0x1
#define	SOF_TGL_HOST_CORES_MASK		0x1
#define	SOF_TGL_ROM_INIT_TIMEOUT_US	300000

#endif /* _SOF_REGS_H_ */
