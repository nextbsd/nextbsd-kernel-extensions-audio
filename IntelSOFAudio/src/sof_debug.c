/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: IPC logging and DSP panic reporting, after
 * Linux sound/soc/sof/ipc3.c (ipc3_log_header()) and the panic codes of
 * include/sound/sof/trace.h, both dual GPL-2.0-only OR BSD-3-Clause and
 * used here under BSD-3-Clause. dev.sof.N.debug selects the detail.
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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/lock.h>
#include <sys/mutex.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_regs.h"
#include "sof_var.h"

const char *
sof_ipc_glb_name(uint32_t cmd)
{
	static const char *const names[16] = {
		"0", "GLB_REPLY", "GLB_COMPOUND", "GLB_TPLG_MSG", "GLB_PM_MSG",
		"GLB_COMP_MSG", "GLB_STREAM_MSG", "FW_READY", "GLB_DAI_MSG",
		"GLB_TRACE_MSG", "GLB_GDB_DEBUG", "GLB_TEST_MSG", "GLB_PROBE",
		"GLB_DEBUG", "0xe", "0xf",
	};

	return (names[(cmd & SOF_GLB_TYPE_MASK) >> SOF_GLB_TYPE_SHIFT]);
}

const char *
sof_panic_name(uint32_t code)
{
	static const char *const names[] = {
		"MEM", "WORK", "IPC", "ARCH", "PLATFORM", "TASK", "EXCEPTION",
		"DEADLOCK", "STACK", "IDLE", "WFI", "ASSERT",
	};
	uint32_t c;

	if ((code & SOF_IPC_PANIC_MAGIC_MASK) != SOF_IPC_PANIC_MAGIC)
		return ("not a panic");
	c = code & SOF_IPC_PANIC_CODE_MASK;
	return (c < nitems(names) ? names[c] : "unknown");
}

void
sof_ipc_log_tx(struct sof_softc *sc, const void *msg, size_t len)
{
	struct sof_ipc_cmd_hdr hdr;

	if (sc->debug < 1)
		return;
	memcpy(&hdr, msg, sizeof(hdr));
	device_printf(sc->dev, "ipc tx: 0x%08x %s, %zu bytes\n", hdr.cmd,
	    sof_ipc_glb_name(hdr.cmd), len);
}

void
sof_ipc_log_rx(struct sof_softc *sc, uint32_t cmd, uint32_t size)
{
	if (sc->debug < 1)
		return;
	device_printf(sc->dev, "ipc rx: 0x%08x %s, %u bytes\n", cmd,
	    sof_ipc_glb_name(cmd), size);
}

void
sof_ipc_log_reply(struct sof_softc *sc, uint32_t cmd,
    const struct sof_ipc_reply *r)
{
	if (sc->debug < 1 && r->error >= 0)
		return;
	device_printf(sc->dev, "ipc reply to 0x%08x %s: 0x%08x, %u bytes, "
	    "error %d\n", cmd, sof_ipc_glb_name(cmd), r->hdr.cmd, r->hdr.size,
	    r->error);
}

void
sof_dsp_dump_oops(struct sof_softc *sc, bus_size_t off __unused)
{
	device_printf(sc->dev, "FW status 0x%08x, trace point 0x%08x\n",
	    dsp_read4(sc, SOF_DSP_SRAM_FW_STATUS),
	    dsp_read4(sc, SOF_DSP_SRAM_FW_TRACEP));
}

void
sof_trace_rx(struct sof_softc *sc, const struct sof_ipc_cmd_hdr *hdr __unused)
{
	sc->cnt_trace++;
}
