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

#ifndef _SOF_TPLG_H_
#define _SOF_TPLG_H_

#include "sof_ipc3_tplg.h"

/*
 * Static topologies (E39 T6). The firmware's pipelines for one machine are
 * kept as data, generated once from a pinned .tplg by tools/tplg2c.py, and
 * replayed over IPC3 after fw_ready. There is no topology parser in the
 * kernel.
 *
 * A table holds every widget the generator kept (for the widget list and
 * the logs) and, per PCM direction, the IPC messages that set its
 * pipelines up in the order Linux sends them for a dynamic pipeline:
 * PIPE_NEW, COMP_NEW/BUFFER_NEW (and DAI_CONFIG after each DAI), the
 * COMP_CONNECTs, then PIPE_COMPLETE; and the messages that free it again.
 */

struct sof_tplg_widget {
	const char	*name;		/* the topology's widget name */
	const char	*type;		/* its DAPM type: AIF_IN, PGA, ... */
	const char	*sname;		/* its stream name, or "" */
	uint32_t	 comp_id;
	uint32_t	 pipeline_id;
	uint32_t	 core;
};

/* One IPC message: what it is for, and the message itself. */
struct sof_tplg_msg {
	const char	*what;
	const struct sof_ipc_cmd_hdr *msg;
};

/* One direction of one PCM. */
struct sof_tplg_pcm {
	const char	*name;		/* the PCM's name in the topology */
	uint32_t	 pcm_id;
	uint32_t	 dir;		/* SOF_IPC_STREAM_* */
	uint32_t	 host_comp_id;	/* PCM_PARAMS and triggers go here */
	uint32_t	 core_mask;	/* DSP cores its components run on */
	uint32_t	 rate;		/* the only rate the topology allows */
	uint32_t	 channels;
	uint32_t	 formats;	/* bit per SOF_IPC_FRAME_* */
	const struct sof_tplg_msg *setup;
	uint32_t	 nsetup;
	const struct sof_tplg_msg *free;
	uint32_t	 nfree;
};

struct sof_tplg {
	const char	*name;		/* short name, hw.sof.tplg */
	const char	*file;		/* the .tplg it came from */
	const char	*source;	/* its release and checksum */
	const struct sof_tplg_widget *widgets;
	uint32_t	 nwidgets;
	const struct sof_tplg_pcm *pcms;
	uint32_t	 npcms;
};

/* The generated tables. */
extern const struct sof_tplg sof_tplg_adl_rt1316_l12_rt714_l0;
extern const struct sof_tplg sof_tplg_adl_nocodec;

#endif /* _SOF_TPLG_H_ */
