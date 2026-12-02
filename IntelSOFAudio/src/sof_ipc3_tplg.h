/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the IPC3 wire format for topology, DAI
 * configuration, PCM streams and component controls, taken from Linux
 * include/sound/sof/topology.h, dai.h, dai-intel.h, stream.h and control.h
 * (dual GPL-2.0-only OR BSD-3-Clause) and include/uapi/sound/sof/header.h
 * ((GPL-2.0 WITH Linux-syscall-note) OR BSD-3-Clause), all used here under
 * BSD-3-Clause; cut down to what the static topology tables (T6) and the
 * host streams (T7) use, and rewritten with FreeBSD types. Every structure
 * is checked against the size Linux v6.12 gives it.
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

#ifndef _SOF_IPC3_TPLG_H_
#define _SOF_IPC3_TPLG_H_

#include "sof_ipc3.h"

/* Component types (enum sof_comp_type). */
#define	SOF_COMP_NONE			0
#define	SOF_COMP_HOST			1
#define	SOF_COMP_DAI			2
#define	SOF_COMP_VOLUME			5
#define	SOF_COMP_MIXER			6
#define	SOF_COMP_MUX			7
#define	SOF_COMP_SRC			8
#define	SOF_COMP_TONE			10
#define	SOF_COMP_BUFFER			12
#define	SOF_COMP_EQ_IIR			13
#define	SOF_COMP_EQ_FIR			14
#define	SOF_COMP_SELECTOR		17
#define	SOF_COMP_DEMUX			18
#define	SOF_COMP_ASRC			19
#define	SOF_COMP_DCBLOCK		20

/* Process types (enum sof_ipc_process_type). */
#define	SOF_PROCESS_NONE		0
#define	SOF_PROCESS_EQFIR		1
#define	SOF_PROCESS_EQIIR		2
#define	SOF_PROCESS_CHAN_SELECTOR	5
#define	SOF_PROCESS_MUX			6
#define	SOF_PROCESS_DEMUX		7
#define	SOF_PROCESS_DCBLOCK		8

/* Frame formats (enum sof_ipc_frame). */
#define	SOF_IPC_FRAME_S16_LE		0
#define	SOF_IPC_FRAME_S24_4LE		1
#define	SOF_IPC_FRAME_S32_LE		2
#define	SOF_IPC_FRAME_FLOAT		3

#define	SOF_IPC_BUFFER_INTERLEAVED	0

/* Stream direction (enum sof_ipc_stream_direction). */
#define	SOF_IPC_STREAM_PLAYBACK		0
#define	SOF_IPC_STREAM_CAPTURE		1

/* Memory capabilities of a buffer. */
#define	SOF_MEM_CAPS_RAM		0x001
#define	SOF_MEM_CAPS_DMA		0x020
#define	SOF_MEM_CAPS_CACHE		0x040

/* Scheduling time domain. */
#define	SOF_TIME_DOMAIN_DMA		0
#define	SOF_TIME_DOMAIN_TIMER		1

/* Volume ramps (enum sof_volume_ramp). */
#define	SOF_VOLUME_LINEAR		0
#define	SOF_VOLUME_LOG			1
#define	SOF_VOLUME_LINEAR_ZC		2
#define	SOF_VOLUME_LOG_ZC		3

#define	SOF_UUID_SIZE			16

/* SOF_IPC_TPLG_COMP_NEW: the common head of every component. */
struct sof_ipc_comp {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	id;
	uint32_t	type;		/* SOF_COMP_* */
	uint32_t	pipeline_id;
	uint32_t	core;
	uint32_t	ext_data_length;	/* the UUID after the component */
} __packed;

/* SOF_IPC_TPLG_BUFFER_NEW */
struct sof_ipc_buffer {
	struct sof_ipc_comp comp;
	uint32_t	size;		/* bytes */
	uint32_t	caps;		/* SOF_MEM_CAPS_* */
	uint32_t	flags;
	uint32_t	reserved;
} __packed;

/* Generic configuration after struct sof_ipc_comp. */
struct sof_ipc_comp_config {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	periods_sink;
	uint32_t	periods_source;
	uint32_t	reserved1;
	uint32_t	frame_fmt;	/* SOF_IPC_FRAME_* */
	uint32_t	xrun_action;
	uint32_t	reserved[2];
} __packed;

struct sof_ipc_comp_host {
	struct sof_ipc_comp comp;
	struct sof_ipc_comp_config config;
	uint32_t	direction;	/* SOF_IPC_STREAM_* */
	uint32_t	no_irq;
	uint32_t	dmac_config;
} __packed;

struct sof_ipc_comp_dai {
	struct sof_ipc_comp comp;
	struct sof_ipc_comp_config config;
	uint32_t	direction;
	uint32_t	dai_index;
	uint32_t	type;		/* SOF_DAI_* */
	uint32_t	reserved;
} __packed;

struct sof_ipc_comp_mixer {
	struct sof_ipc_comp comp;
	struct sof_ipc_comp_config config;
} __packed;

struct sof_ipc_comp_volume {
	struct sof_ipc_comp comp;
	struct sof_ipc_comp_config config;
	uint32_t	channels;
	uint32_t	min_value;	/* Q1.16 linear gain */
	uint32_t	max_value;
	uint32_t	ramp;		/* SOF_VOLUME_* */
	uint32_t	initial_ramp;	/* ms */
} __packed;

/* An effect or other processing component; its data follows. */
struct sof_ipc_comp_process {
	struct sof_ipc_comp comp;
	struct sof_ipc_comp_config config;
	uint32_t	size;		/* bytes of data after the struct */
	uint32_t	type;		/* SOF_PROCESS_* */
	uint32_t	reserved[7];
} __packed;

/* SOF_IPC_TPLG_COMP_FREE, _BUFFER_FREE, _PIPE_FREE */
struct sof_ipc_free {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	id;
} __packed;

/* SOF_IPC_TPLG_PIPE_NEW */
struct sof_ipc_pipe_new {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	comp_id;	/* the pipeline's own component id */
	uint32_t	pipeline_id;
	uint32_t	sched_id;	/* the component that schedules it */
	uint32_t	core;
	uint32_t	period;		/* us */
	uint32_t	priority;
	uint32_t	period_mips;
	uint32_t	frames_per_sched;
	uint32_t	xrun_limit_usecs;
	uint32_t	time_domain;	/* SOF_TIME_DOMAIN_* */
} __packed;

/* SOF_IPC_TPLG_PIPE_COMPLETE */
struct sof_ipc_pipe_ready {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	comp_id;
} __packed;

/* SOF_IPC_TPLG_COMP_CONNECT */
struct sof_ipc_pipe_comp_connect {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	source_id;
	uint32_t	sink_id;
} __packed;

/*
 * DAI configuration (dai.h, dai-intel.h).
 */
#define	SOF_DAI_INTEL_NONE		0
#define	SOF_DAI_INTEL_SSP		1
#define	SOF_DAI_INTEL_DMIC		2
#define	SOF_DAI_INTEL_HDA		3
#define	SOF_DAI_INTEL_ALH		4

#define	SOF_DAI_FMT_I2S			1
#define	SOF_DAI_FMT_DSP_A		4
#define	SOF_DAI_FMT_DSP_B		5
#define	SOF_DAI_FMT_PDM			6
#define	SOF_DAI_FMT_CONT		(1 << 4)
#define	SOF_DAI_FMT_NB_NF		(0 << 8)
#define	SOF_DAI_FMT_NB_IF		(2 << 8)
#define	SOF_DAI_FMT_IB_NF		(3 << 8)
#define	SOF_DAI_FMT_IB_IF		(4 << 8)
#define	SOF_DAI_FMT_CBP_CFP		(0 << 12)
#define	SOF_DAI_FMT_CBC_CFP		(2 << 12)
#define	SOF_DAI_FMT_CBP_CFC		(3 << 12)
#define	SOF_DAI_FMT_CBC_CFC		(4 << 12)

#define	SOF_DAI_CONFIG_FLAGS_NONE	0x0
#define	SOF_DAI_CONFIG_FLAGS_HW_PARAMS	0x1
#define	SOF_DAI_CONFIG_FLAGS_HW_FREE	0x2
#define	SOF_DAI_CONFIG_FLAGS_PAUSE	0x4

#define	SOF_DAI_INTEL_SSP_QUIRK_LBM	(1 << 6)	/* internal loopback */

struct sof_ipc_dai_ssp_params {
	struct sof_ipc_hdr hdr;
	uint16_t	reserved1;
	uint16_t	mclk_id;
	uint32_t	mclk_rate;
	uint32_t	fsync_rate;
	uint32_t	bclk_rate;
	uint32_t	tdm_slots;
	uint32_t	rx_slots;
	uint32_t	tx_slots;
	uint32_t	sample_valid_bits;
	uint16_t	tdm_slot_width;
	uint16_t	reserved2;
	uint32_t	mclk_direction;
	uint16_t	frame_pulse_width;
	uint16_t	tdm_per_slot_padding_flag;
	uint32_t	clks_control;
	uint32_t	quirks;
	uint32_t	bclk_delay;
} __packed;

struct sof_ipc_dai_hda_params {
	struct sof_ipc_hdr hdr;
	uint32_t	link_dma_ch;
	uint32_t	rate;
	uint32_t	channels;
} __packed;

struct sof_ipc_dai_alh_params {
	struct sof_ipc_hdr hdr;
	uint32_t	stream_id;
	uint32_t	rate;
	uint32_t	channels;
	uint32_t	reserved[13];
} __packed;

/*
 * The DMIC parameters are the largest member of the union and so set the
 * message size; the driver has no DMIC DAI yet, so they are only room.
 */
#define	SOF_IPC_DAI_DMIC_PARAMS_SIZE	164

struct sof_ipc_dai_config {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	type;		/* SOF_DAI_* */
	uint32_t	dai_index;
	uint16_t	format;		/* SOF_DAI_FMT_* */
	uint8_t		group_id;
	uint8_t		flags;		/* SOF_DAI_CONFIG_FLAGS_* */
	uint32_t	reserved[8];
	union {
		struct sof_ipc_dai_ssp_params ssp;
		struct sof_ipc_dai_hda_params hda;
		struct sof_ipc_dai_alh_params alh;
		uint8_t	dmic[SOF_IPC_DAI_DMIC_PARAMS_SIZE];
	};
} __packed;

/*
 * Streams (stream.h).
 */
#define	SOF_IPC_MAX_CHANNELS		8

struct sof_ipc_stream_params {
	struct sof_ipc_hdr hdr;
	struct sof_ipc_host_buffer buffer;
	uint32_t	direction;	/* SOF_IPC_STREAM_* */
	uint32_t	frame_fmt;	/* SOF_IPC_FRAME_* */
	uint32_t	buffer_fmt;
	uint32_t	rate;
	uint16_t	stream_tag;
	uint16_t	channels;
	uint16_t	sample_valid_bytes;
	uint16_t	sample_container_bytes;
	uint32_t	host_period_bytes;
	uint16_t	no_stream_position;
	uint8_t		cont_update_posn;
	uint8_t		reserved0;
	int16_t		ext_data_length;
	uint8_t		reserved[2];
	uint16_t	chmap[SOF_IPC_MAX_CHANNELS];
} __packed;

/* SOF_IPC_STREAM_PCM_PARAMS */
struct sof_ipc_pcm_params {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	comp_id;	/* the host component */
	uint32_t	flags;
	uint32_t	reserved[2];
	struct sof_ipc_stream_params params;
} __packed;

/* ... and its reply: where the position lives in the stream window. */
struct sof_ipc_pcm_params_reply {
	struct sof_ipc_reply rhdr;
	uint32_t	comp_id;
	uint32_t	posn_offset;
} __packed;

/* SOF_IPC_STREAM_PCM_FREE and the triggers. */
struct sof_ipc_stream {
	struct sof_ipc_cmd_hdr hdr;
	uint32_t	comp_id;
} __packed;

/* SOF_IPC_STREAM_POSITION */
struct sof_ipc_stream_posn {
	struct sof_ipc_reply rhdr;
	uint32_t	comp_id;
	uint32_t	flags;
	uint32_t	wallclock_hz;
	uint32_t	timestamp_ns;
	uint64_t	host_posn;	/* bytes the host DMA moved */
	uint64_t	dai_posn;	/* bytes the DAI moved */
	uint64_t	comp_posn;
	uint64_t	wallclock;
	uint64_t	timestamp;
	uint32_t	xrun_comp_id;
	int32_t		xrun_size;
} __packed;

/*
 * Component controls (control.h).
 */
#define	SOF_CTRL_TYPE_VALUE_CHAN_GET	0
#define	SOF_CTRL_TYPE_VALUE_CHAN_SET	1
#define	SOF_CTRL_CMD_VOLUME		0
#define	SOF_CTRL_CMD_SWITCH		2

struct sof_ipc_ctrl_value_chan {
	uint32_t	channel;
	uint32_t	value;
} __packed;

struct sof_ipc_ctrl_data {
	struct sof_ipc_reply rhdr;
	uint32_t	comp_id;
	uint32_t	type;		/* SOF_CTRL_TYPE_* */
	uint32_t	cmd;		/* SOF_CTRL_CMD_* */
	uint32_t	index;
	struct sof_ipc_host_buffer buffer;
	uint32_t	num_elems;
	uint32_t	elems_remaining;
	uint32_t	msg_index;
	uint32_t	reserved[6];
	/* struct sof_ipc_ctrl_value_chan chanv[num_elems] follow */
} __packed;

/* The header of a binary control's data, as the topology stores it. */
#define	SOF_ABI_MAGIC			0x00464f53	/* "SOF\0" */

struct sof_abi_hdr {
	uint32_t	magic;
	uint32_t	type;
	uint32_t	size;		/* bytes of data after the header */
	uint32_t	abi;
	uint32_t	reserved[4];
} __packed;

/* Q1.16 linear gain of 0 dB. */
#define	SOF_VOL_ZERO_DB			0x10000

_Static_assert(sizeof(struct sof_ipc_comp) == 28, "sof_ipc_comp");
_Static_assert(sizeof(struct sof_ipc_comp_config) == 36, "comp_config");
_Static_assert(sizeof(struct sof_ipc_comp_host) == 76, "comp_host");
_Static_assert(sizeof(struct sof_ipc_comp_dai) == 80, "comp_dai");
_Static_assert(sizeof(struct sof_ipc_comp_mixer) == 64, "comp_mixer");
_Static_assert(sizeof(struct sof_ipc_comp_volume) == 84, "comp_volume");
_Static_assert(sizeof(struct sof_ipc_comp_process) == 100, "comp_process");
_Static_assert(sizeof(struct sof_ipc_buffer) == 44, "buffer");
_Static_assert(sizeof(struct sof_ipc_pipe_new) == 48, "pipe_new");
_Static_assert(sizeof(struct sof_ipc_dai_ssp_params) == 60, "ssp");
_Static_assert(sizeof(struct sof_ipc_dai_alh_params) == 68, "alh");
_Static_assert(sizeof(struct sof_ipc_dai_config) == 216, "dai_config");
_Static_assert(sizeof(struct sof_ipc_stream_params) == 84, "stream_params");
_Static_assert(sizeof(struct sof_ipc_pcm_params) == 108, "pcm_params");
_Static_assert(sizeof(struct sof_ipc_pcm_params_reply) == 20, "pcm_reply");
_Static_assert(sizeof(struct sof_ipc_stream_posn) == 76, "stream_posn");
_Static_assert(sizeof(struct sof_ipc_ctrl_data) == 92, "ctrl_data");

#endif /* _SOF_IPC3_TPLG_H_ */
