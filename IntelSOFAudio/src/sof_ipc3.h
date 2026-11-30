/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the IPC3 wire format the driver uses, taken
 * from Linux include/sound/sof/header.h, info.h, pm.h, stream.h, trace.h,
 * xtensa.h, ext_manifest.h (dual GPL-2.0-only OR BSD-3-Clause) and
 * include/uapi/sound/sof/abi.h ((GPL-2.0 WITH Linux-syscall-note) OR
 * BSD-3-Clause), all used here under BSD-3-Clause; cut down to the
 * transport, fw_ready, the extended manifest and the DSP oops, and
 * rewritten with FreeBSD types.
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

#ifndef _SOF_IPC3_H_
#define _SOF_IPC3_H_

/*
 * The firmware ABI the driver (and the T6 tables) were written against:
 * sof-bin v2.2.6, Linux v6.12. A different major refuses the firmware.
 */
#define	SOF_ABI_MAJOR			3
#define	SOF_ABI_MINOR			23
#define	SOF_ABI_PATCH			1
#define	SOF_ABI_VERSION_MAJOR(v)	(((v) >> 24) & 0xff)
#define	SOF_ABI_VERSION_MINOR(v)	(((v) >> 12) & 0xfff)
#define	SOF_ABI_VERSION_PATCH(v)	((v) & 0xfff)

/*
 * The 32-bit command word at the start of every message: 0xGCCCNNNN, the
 * global type G, the command type C and a 16-bit id N.
 */
#define	SOF_GLB_TYPE_SHIFT		28
#define	SOF_GLB_TYPE_MASK		(0xfu << SOF_GLB_TYPE_SHIFT)
#define	SOF_GLB_TYPE(x)			((uint32_t)(x) << SOF_GLB_TYPE_SHIFT)
#define	SOF_CMD_TYPE_SHIFT		16
#define	SOF_CMD_TYPE_MASK		(0xfffu << SOF_CMD_TYPE_SHIFT)
#define	SOF_CMD_TYPE(x)			((uint32_t)(x) << SOF_CMD_TYPE_SHIFT)

#define	SOF_IPC_GLB_REPLY		SOF_GLB_TYPE(0x1)
#define	SOF_IPC_GLB_COMPOUND		SOF_GLB_TYPE(0x2)
#define	SOF_IPC_GLB_TPLG_MSG		SOF_GLB_TYPE(0x3)
#define	SOF_IPC_GLB_PM_MSG		SOF_GLB_TYPE(0x4)
#define	SOF_IPC_GLB_COMP_MSG		SOF_GLB_TYPE(0x5)
#define	SOF_IPC_GLB_STREAM_MSG		SOF_GLB_TYPE(0x6)
#define	SOF_IPC_FW_READY		SOF_GLB_TYPE(0x7)
#define	SOF_IPC_GLB_DAI_MSG		SOF_GLB_TYPE(0x8)
#define	SOF_IPC_GLB_TRACE_MSG		SOF_GLB_TYPE(0x9)
#define	SOF_IPC_GLB_GDB_DEBUG		SOF_GLB_TYPE(0xa)
#define	SOF_IPC_GLB_TEST_MSG		SOF_GLB_TYPE(0xb)
#define	SOF_IPC_GLB_PROBE		SOF_GLB_TYPE(0xc)
#define	SOF_IPC_GLB_DEBUG		SOF_GLB_TYPE(0xd)

/* Topology. */
#define	SOF_IPC_TPLG_COMP_NEW		SOF_CMD_TYPE(0x001)
#define	SOF_IPC_TPLG_COMP_FREE		SOF_CMD_TYPE(0x002)
#define	SOF_IPC_TPLG_COMP_CONNECT	SOF_CMD_TYPE(0x003)
#define	SOF_IPC_TPLG_PIPE_NEW		SOF_CMD_TYPE(0x010)
#define	SOF_IPC_TPLG_PIPE_FREE		SOF_CMD_TYPE(0x011)
#define	SOF_IPC_TPLG_PIPE_CONNECT	SOF_CMD_TYPE(0x012)
#define	SOF_IPC_TPLG_PIPE_COMPLETE	SOF_CMD_TYPE(0x013)
#define	SOF_IPC_TPLG_BUFFER_NEW		SOF_CMD_TYPE(0x020)
#define	SOF_IPC_TPLG_BUFFER_FREE	SOF_CMD_TYPE(0x021)

/* PM. */
#define	SOF_IPC_PM_CTX_SAVE		SOF_CMD_TYPE(0x001)
#define	SOF_IPC_PM_CTX_RESTORE		SOF_CMD_TYPE(0x002)
#define	SOF_IPC_PM_CTX_SIZE		SOF_CMD_TYPE(0x003)
#define	SOF_IPC_PM_CLK_SET		SOF_CMD_TYPE(0x004)
#define	SOF_IPC_PM_CLK_GET		SOF_CMD_TYPE(0x005)
#define	SOF_IPC_PM_CLK_REQ		SOF_CMD_TYPE(0x006)
#define	SOF_IPC_PM_CORE_ENABLE		SOF_CMD_TYPE(0x007)
#define	SOF_IPC_PM_GATE			SOF_CMD_TYPE(0x008)

/* Component runtime configuration. */
#define	SOF_IPC_COMP_SET_VALUE		SOF_CMD_TYPE(0x001)
#define	SOF_IPC_COMP_GET_VALUE		SOF_CMD_TYPE(0x002)
#define	SOF_IPC_COMP_SET_DATA		SOF_CMD_TYPE(0x003)
#define	SOF_IPC_COMP_GET_DATA		SOF_CMD_TYPE(0x004)
#define	SOF_IPC_COMP_NOTIFICATION	SOF_CMD_TYPE(0x005)

/* DAI. */
#define	SOF_IPC_DAI_CONFIG		SOF_CMD_TYPE(0x001)
#define	SOF_IPC_DAI_LOOPBACK		SOF_CMD_TYPE(0x002)

/* Stream. */
#define	SOF_IPC_STREAM_PCM_PARAMS	SOF_CMD_TYPE(0x001)
#define	SOF_IPC_STREAM_PCM_PARAMS_REPLY	SOF_CMD_TYPE(0x002)
#define	SOF_IPC_STREAM_PCM_FREE		SOF_CMD_TYPE(0x003)
#define	SOF_IPC_STREAM_TRIG_START	SOF_CMD_TYPE(0x004)
#define	SOF_IPC_STREAM_TRIG_STOP	SOF_CMD_TYPE(0x005)
#define	SOF_IPC_STREAM_TRIG_PAUSE	SOF_CMD_TYPE(0x006)
#define	SOF_IPC_STREAM_TRIG_RELEASE	SOF_CMD_TYPE(0x007)
#define	SOF_IPC_STREAM_TRIG_DRAIN	SOF_CMD_TYPE(0x008)
#define	SOF_IPC_STREAM_TRIG_XRUN	SOF_CMD_TYPE(0x009)
#define	SOF_IPC_STREAM_POSITION		SOF_CMD_TYPE(0x00a)
#define	SOF_IPC_STREAM_VORBIS_PARAMS	SOF_CMD_TYPE(0x010)
#define	SOF_IPC_STREAM_VORBIS_FREE	SOF_CMD_TYPE(0x011)

/* Probes. */
#define	SOF_IPC_PROBE_INIT		SOF_CMD_TYPE(0x001)
#define	SOF_IPC_PROBE_DEINIT		SOF_CMD_TYPE(0x002)
#define	SOF_IPC_PROBE_DMA_ADD		SOF_CMD_TYPE(0x003)
#define	SOF_IPC_PROBE_DMA_INFO		SOF_CMD_TYPE(0x004)
#define	SOF_IPC_PROBE_DMA_REMOVE	SOF_CMD_TYPE(0x005)
#define	SOF_IPC_PROBE_POINT_ADD		SOF_CMD_TYPE(0x006)
#define	SOF_IPC_PROBE_POINT_INFO	SOF_CMD_TYPE(0x007)
#define	SOF_IPC_PROBE_POINT_REMOVE	SOF_CMD_TYPE(0x008)

/* Trace. */
#define	SOF_IPC_TRACE_DMA_PARAMS	SOF_CMD_TYPE(0x001)
#define	SOF_IPC_TRACE_DMA_POSITION	SOF_CMD_TYPE(0x002)
#define	SOF_IPC_TRACE_DMA_PARAMS_EXT	SOF_CMD_TYPE(0x003)
#define	SOF_IPC_TRACE_FILTER_UPDATE	SOF_CMD_TYPE(0x004)
#define	SOF_IPC_TRACE_DMA_FREE		SOF_CMD_TYPE(0x005)

/* Debug and test. */
#define	SOF_IPC_DEBUG_MEM_USAGE		SOF_CMD_TYPE(0x001)
#define	SOF_IPC_TEST_IPC_FLOOD		SOF_CMD_TYPE(0x001)

/* The largest message in either mailbox direction. */
#define	SOF_IPC_MSG_MAX_SIZE		384

struct sof_ipc_hdr {
	uint32_t	size;
} __packed;

struct sof_ipc_cmd_hdr {
	uint32_t	size;		/* of the whole message */
	uint32_t	cmd;		/* SOF_IPC_GLB_* | SOF_IPC_*_* */
} __packed;

struct sof_ipc_reply {
	struct sof_ipc_cmd_hdr hdr;
	int32_t		error;		/* negative errno */
} __packed;

/* A host buffer, by page table (stream.h). */
struct sof_ipc_host_buffer {
	struct sof_ipc_hdr hdr;
	uint32_t	phy_addr;
	uint32_t	pages;
	uint32_t	size;
	uint32_t	reserved[3];
} __packed;

/* PM context: SOF_IPC_PM_CTX_SAVE, _RESTORE and _SIZE (pm.h). */
struct sof_ipc_pm_ctx {
	struct sof_ipc_cmd_hdr hdr;
	struct sof_ipc_host_buffer buffer;
	uint32_t	num_elems;
	uint32_t	size;
	uint32_t	reserved[8];
	/* struct sof_ipc_pm_ctx_elem elems[] follow */
} __packed;

/* SOF_IPC_PM_CORE_ENABLE (pm.h). */
struct sof_ipc_pm_core_config {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	enable_mask;
} __packed;

/*
 * fw_ready, sent by the firmware at the end of its boot. Extended data
 * structures follow it in the same mailbox.
 */
struct sof_ipc_fw_version {
	struct sof_ipc_hdr hdr;
	uint16_t	major;
	uint16_t	minor;
	uint16_t	micro;
	uint16_t	build;
	uint8_t		date[12];
	uint8_t		time[10];
	uint8_t		tag[6];
	uint32_t	abi_version;
	uint32_t	src_hash;	/* matches the .ldc dictionary */
	uint32_t	reserved[3];
} __packed;

struct sof_ipc_fw_ready {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	dspbox_offset;	/* DSP-initiated messages */
	uint32_t	hostbox_offset;	/* host-initiated messages */
	uint32_t	dspbox_size;
	uint32_t	hostbox_size;
	struct sof_ipc_fw_version version;
	uint64_t	flags;		/* SOF_IPC_INFO_* */
	uint32_t	reserved[4];
} __packed;

#define	SOF_IPC_INFO_BUILD		0x01
#define	SOF_IPC_INFO_LOCKS		0x02
#define	SOF_IPC_INFO_LOCKSV		0x04
#define	SOF_IPC_INFO_GDB		0x08
#define	SOF_IPC_INFO_D3_PERSISTENT	0x10

#define	SOF_IPC_EXT_UNUSED		0
#define	SOF_IPC_EXT_WINDOW		1
#define	SOF_IPC_EXT_CC_INFO		2
#define	SOF_IPC_EXT_PROBE_INFO		3
#define	SOF_IPC_EXT_USER_ABI_INFO	4

struct sof_ipc_ext_data_hdr {
	struct sof_ipc_cmd_hdr hdr;	/* cmd is SOF_IPC_FW_READY */
	uint32_t	type;		/* SOF_IPC_EXT_* */
} __packed;

#define	SOF_IPC_REGION_DOWNBOX		0	/* host -> DSP mailbox */
#define	SOF_IPC_REGION_UPBOX		1	/* DSP -> host mailbox */
#define	SOF_IPC_REGION_TRACE		2
#define	SOF_IPC_REGION_DEBUG		3
#define	SOF_IPC_REGION_STREAM		4
#define	SOF_IPC_REGION_REGS		5
#define	SOF_IPC_REGION_EXCEPTION	6
#define	SOF_IPC_REGION_COUNT		7

#define	SOF_IPC_MAX_ELEMS		16

struct sof_ipc_window_elem {
	struct sof_ipc_hdr hdr;
	uint32_t	type;		/* SOF_IPC_REGION_* */
	uint32_t	id;		/* SRAM window */
	uint32_t	flags;
	uint32_t	size;
	uint32_t	offset;		/* in the window */
} __packed;

struct sof_ipc_window {
	struct sof_ipc_ext_data_hdr ext_hdr;
	uint32_t	num_windows;
	struct sof_ipc_window_elem window[SOF_IPC_MAX_ELEMS];
} __packed;

struct sof_ipc_cc_version {
	struct sof_ipc_ext_data_hdr ext_hdr;
	uint32_t	major;
	uint32_t	minor;
	uint32_t	micro;
	uint32_t	reserved[4];
	uint8_t		name[16];
	uint8_t		optim[4];
	uint8_t		desc[32];
} __packed;

struct sof_ipc_user_abi_version {
	struct sof_ipc_ext_data_hdr ext_hdr;
	uint32_t	abi_dbg_version;
} __packed;

/*
 * The extended manifest in front of an IPC3 image ("XMan"): host-side
 * metadata, a header and a list of elements.
 */
#define	SOF_EXT_MAN_MAGIC_NUMBER	0x6e614d58
#define	SOF_EXT_MAN_VERSION_MAJOR	1

struct sof_ext_man_header {
	uint32_t	magic;
	uint32_t	full_size;	/* header + elements + padding */
	uint32_t	header_size;
	uint32_t	header_version;	/* MMmmmppp */
} __packed;

#define	SOF_EXT_MAN_ELEM_FW_VERSION		0
#define	SOF_EXT_MAN_ELEM_WINDOW			1
#define	SOF_EXT_MAN_ELEM_CC_VERSION		2
#define	SOF_EXT_MAN_ELEM_DBG_ABI		4
#define	SOF_EXT_MAN_ELEM_CONFIG_DATA		5
#define	SOF_EXT_MAN_ELEM_PLATFORM_CONFIG_DATA	6

struct sof_ext_man_elem_header {
	uint32_t	type;		/* SOF_EXT_MAN_ELEM_* */
	uint32_t	size;		/* including this header */
} __packed;

struct sof_ext_man_fw_version {
	struct sof_ext_man_elem_header hdr;
	struct sof_ipc_fw_version version;
	uint32_t	flags;
} __packed;

struct sof_ext_man_window {
	struct sof_ext_man_elem_header hdr;
	struct sof_ipc_window ipc_window;
} __packed;

struct sof_ext_man_cc_version {
	struct sof_ext_man_elem_header hdr;
	struct sof_ipc_cc_version cc_version;
} __packed;

struct sof_ext_man_dbg_abi {
	struct sof_ext_man_elem_header hdr;
	struct sof_ipc_user_abi_version dbg_abi;
} __packed;

#define	SOF_EXT_MAN_CONFIG_EMPTY		0
#define	SOF_EXT_MAN_CONFIG_IPC_MSG_SIZE		1
#define	SOF_EXT_MAN_CONFIG_MEMORY_USAGE_SCAN	2

struct sof_config_elem {
	uint32_t	token;
	uint32_t	value;
} __packed;

/*
 * Panics: the DSP sends SOF_IPC_PANIC_MAGIC | code in HIPCTDR, and the
 * offset of the oops in window 0 in HIPCTDD.
 */
#define	SOF_IPC_PANIC_MAGIC		0x0dead000u
#define	SOF_IPC_PANIC_MAGIC_MASK	0x0ffff000u
#define	SOF_IPC_PANIC_CODE_MASK		0x00000fffu


/* The panic record after the oops (trace.h). */
#define	SOF_TRACE_FILENAME_SIZE		32

struct sof_ipc_panic_info {
	struct sof_ipc_hdr hdr;
	uint32_t	code;		/* SOF_IPC_PANIC_* */
	uint8_t		filename[SOF_TRACE_FILENAME_SIZE];
	uint32_t	linenum;
} __packed;

/* The DSP oops in the exception window (header.h, xtensa.h). */
struct sof_ipc_dsp_oops_arch_hdr {
	uint32_t	arch;
	uint32_t	totalsize;	/* of the oops, up to the panic info */
} __packed;

struct sof_ipc_dsp_oops_plat_hdr {
	uint32_t	configidhi;
	uint32_t	configidlo;
	uint32_t	numaregs;
	uint32_t	stackoffset;
	uint32_t	stackptr;
} __packed;

struct sof_ipc_dsp_oops_xtensa {
	struct sof_ipc_dsp_oops_arch_hdr arch_hdr;
	struct sof_ipc_dsp_oops_plat_hdr plat_hdr;
	uint32_t	exccause;
	uint32_t	excvaddr;
	uint32_t	ps;
	uint32_t	epc1;
	uint32_t	epc2;
	uint32_t	epc3;
	uint32_t	epc4;
	uint32_t	epc5;
	uint32_t	epc6;
	uint32_t	epc7;
	uint32_t	eps2;
	uint32_t	eps3;
	uint32_t	eps4;
	uint32_t	eps5;
	uint32_t	eps6;
	uint32_t	eps7;
	uint32_t	depc;
	uint32_t	intenable;
	uint32_t	interrupt;
	uint32_t	sar;
	uint32_t	debugcause;
	uint32_t	windowbase;
	uint32_t	windowstart;
	uint32_t	excsave1;
	/* uint32_t ar[numaregs] follow */
} __packed;

/* DMA trace (trace.h). */
struct sof_ipc_dma_trace_params_ext {
	struct sof_ipc_cmd_hdr hdr;
	struct sof_ipc_host_buffer buffer;
	uint32_t	stream_tag;
	uint64_t	timestamp_ns;	/* monotonic, for the log timestamps */
	uint32_t	reserved[8];
} __packed;

struct sof_ipc_dma_trace_posn {
	struct sof_ipc_reply rhdr;
	uint32_t	host_offset;	/* where the DSP will write next */
	uint32_t	overflow;	/* bytes the DSP dropped */
	uint32_t	messages;
} __packed;

#endif /* _SOF_IPC3_H_ */
