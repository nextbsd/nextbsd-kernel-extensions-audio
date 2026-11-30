/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: IPC logging and the DSP oops dump. The
 * command names follow ipc3_log_header() and sof_ipc3_dump_payload() in
 * Linux sound/soc/sof/ipc3.c; the panic reasons sof_print_oops_and_stack()
 * in core.c; the oops, panic info and stack reads hda_dsp_get_registers()
 * in intel/hda-dsp.c; the register and stack printout and the exception
 * causes xtensa_dsp_oops() and xtensa_stack() in xtensa/core.c; all dual
 * GPL-2.0-only OR BSD-3-Clause and used here under BSD-3-Clause. Rewritten
 * for device_printf(9), with dev.sof.N.debug selecting the detail:
 *
 *   0  errors only: firmware error replies, timeouts, panics
 *   1  one line per message, raw command words
 *   2  every message decoded, with sizes, errors and round-trip times
 *   3  as 2, plus the payloads and the DMA trace position updates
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
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_regs.h"
#include "sof_var.h"

/* Bytes of payload dumped at debug level 3. */
#define	SOF_DUMP_MAX		128
/* Stack words dumped after an oops (HDA_DSP_STACK_DUMP_SIZE). */
#define	SOF_STACK_WORDS		32
/* An oops larger than this is bogus (EXCEPT_MAX_HDR_SIZE). */
#define	SOF_OOPS_MAX		0x400
#define	SOF_OOPS_MAX_AREGS	64

struct sof_name {
	uint32_t	 id;
	const char	*name;
};

static const struct sof_name sof_tplg_names[] = {
	{ SOF_IPC_TPLG_COMP_NEW, "COMP_NEW" },
	{ SOF_IPC_TPLG_COMP_FREE, "COMP_FREE" },
	{ SOF_IPC_TPLG_COMP_CONNECT, "COMP_CONNECT" },
	{ SOF_IPC_TPLG_PIPE_NEW, "PIPE_NEW" },
	{ SOF_IPC_TPLG_PIPE_FREE, "PIPE_FREE" },
	{ SOF_IPC_TPLG_PIPE_CONNECT, "PIPE_CONNECT" },
	{ SOF_IPC_TPLG_PIPE_COMPLETE, "PIPE_COMPLETE" },
	{ SOF_IPC_TPLG_BUFFER_NEW, "BUFFER_NEW" },
	{ SOF_IPC_TPLG_BUFFER_FREE, "BUFFER_FREE" },
	{ 0, NULL }
};

static const struct sof_name sof_pm_names[] = {
	{ SOF_IPC_PM_CTX_SAVE, "CTX_SAVE" },
	{ SOF_IPC_PM_CTX_RESTORE, "CTX_RESTORE" },
	{ SOF_IPC_PM_CTX_SIZE, "CTX_SIZE" },
	{ SOF_IPC_PM_CLK_SET, "CLK_SET" },
	{ SOF_IPC_PM_CLK_GET, "CLK_GET" },
	{ SOF_IPC_PM_CLK_REQ, "CLK_REQ" },
	{ SOF_IPC_PM_CORE_ENABLE, "CORE_ENABLE" },
	{ SOF_IPC_PM_GATE, "GATE" },
	{ 0, NULL }
};

static const struct sof_name sof_comp_names[] = {
	{ SOF_IPC_COMP_SET_VALUE, "SET_VALUE" },
	{ SOF_IPC_COMP_GET_VALUE, "GET_VALUE" },
	{ SOF_IPC_COMP_SET_DATA, "SET_DATA" },
	{ SOF_IPC_COMP_GET_DATA, "GET_DATA" },
	{ SOF_IPC_COMP_NOTIFICATION, "NOTIFICATION" },
	{ 0, NULL }
};

static const struct sof_name sof_stream_names[] = {
	{ SOF_IPC_STREAM_PCM_PARAMS, "PCM_PARAMS" },
	{ SOF_IPC_STREAM_PCM_PARAMS_REPLY, "PCM_REPLY" },
	{ SOF_IPC_STREAM_PCM_FREE, "PCM_FREE" },
	{ SOF_IPC_STREAM_TRIG_START, "TRIG_START" },
	{ SOF_IPC_STREAM_TRIG_STOP, "TRIG_STOP" },
	{ SOF_IPC_STREAM_TRIG_PAUSE, "TRIG_PAUSE" },
	{ SOF_IPC_STREAM_TRIG_RELEASE, "TRIG_RELEASE" },
	{ SOF_IPC_STREAM_TRIG_DRAIN, "TRIG_DRAIN" },
	{ SOF_IPC_STREAM_TRIG_XRUN, "TRIG_XRUN" },
	{ SOF_IPC_STREAM_POSITION, "POSITION" },
	{ SOF_IPC_STREAM_VORBIS_PARAMS, "VORBIS_PARAMS" },
	{ SOF_IPC_STREAM_VORBIS_FREE, "VORBIS_FREE" },
	{ 0, NULL }
};

static const struct sof_name sof_dai_names[] = {
	{ SOF_IPC_DAI_CONFIG, "CONFIG" },
	{ SOF_IPC_DAI_LOOPBACK, "LOOPBACK" },
	{ 0, NULL }
};

static const struct sof_name sof_trace_names[] = {
	{ SOF_IPC_TRACE_DMA_PARAMS, "DMA_PARAMS" },
	{ SOF_IPC_TRACE_DMA_POSITION, "DMA_POSITION" },
	{ SOF_IPC_TRACE_DMA_PARAMS_EXT, "DMA_PARAMS_EXT" },
	{ SOF_IPC_TRACE_FILTER_UPDATE, "FILTER_UPDATE" },
	{ SOF_IPC_TRACE_DMA_FREE, "DMA_FREE" },
	{ 0, NULL }
};

static const struct sof_name sof_test_names[] = {
	{ SOF_IPC_TEST_IPC_FLOOD, "IPC_FLOOD" },
	{ 0, NULL }
};

static const struct sof_name sof_debug_names[] = {
	{ SOF_IPC_DEBUG_MEM_USAGE, "MEM_USAGE" },
	{ 0, NULL }
};

static const struct sof_name sof_probe_names[] = {
	{ SOF_IPC_PROBE_INIT, "INIT" },
	{ SOF_IPC_PROBE_DEINIT, "DEINIT" },
	{ SOF_IPC_PROBE_DMA_ADD, "DMA_ADD" },
	{ SOF_IPC_PROBE_DMA_INFO, "DMA_INFO" },
	{ SOF_IPC_PROBE_DMA_REMOVE, "DMA_REMOVE" },
	{ SOF_IPC_PROBE_POINT_ADD, "POINT_ADD" },
	{ SOF_IPC_PROBE_POINT_INFO, "POINT_INFO" },
	{ SOF_IPC_PROBE_POINT_REMOVE, "POINT_REMOVE" },
	{ 0, NULL }
};

static const struct {
	const char		*name;
	const struct sof_name	*sub;
} sof_glb[16] = {
	[0x1] = { "GLB_REPLY", NULL },
	[0x2] = { "GLB_COMPOUND", NULL },
	[0x3] = { "GLB_TPLG_MSG", sof_tplg_names },
	[0x4] = { "GLB_PM_MSG", sof_pm_names },
	[0x5] = { "GLB_COMP_MSG", sof_comp_names },
	[0x6] = { "GLB_STREAM_MSG", sof_stream_names },
	[0x7] = { "FW_READY", NULL },
	[0x8] = { "GLB_DAI_MSG", sof_dai_names },
	[0x9] = { "GLB_TRACE_MSG", sof_trace_names },
	[0xa] = { "GLB_GDB_DEBUG", NULL },
	[0xb] = { "GLB_TEST_MSG", sof_test_names },
	[0xc] = { "GLB_PROBE", sof_probe_names },
	[0xd] = { "GLB_DEBUG", sof_debug_names },
};

const char *
sof_ipc_glb_name(uint32_t cmd)
{
	const char *n;

	n = sof_glb[(cmd & SOF_GLB_TYPE_MASK) >> SOF_GLB_TYPE_SHIFT].name;
	return (n != NULL ? n : "unknown GLB command");
}

/* "GLB_TPLG_MSG: COMP_NEW", or just the global type. */
static const char *
sof_ipc_cmd_name(uint32_t cmd, char *buf, size_t len)
{
	const struct sof_name *sub;
	uint32_t type;

	sub = sof_glb[(cmd & SOF_GLB_TYPE_MASK) >> SOF_GLB_TYPE_SHIFT].sub;
	if (sub == NULL)
		return (sof_ipc_glb_name(cmd));
	type = cmd & SOF_CMD_TYPE_MASK;
	for (; sub->name != NULL; sub++)
		if (sub->id == type)
			break;
	snprintf(buf, len, "%s: %s", sof_ipc_glb_name(cmd),
	    sub->name != NULL ? sub->name : "unknown type");
	return (buf);
}

const char *
sof_panic_name(uint32_t code)
{
	static const char *const names[] = {
		"out of memory", "work subsystem init failed",
		"IPC subsystem init failed", "arch init failed",
		"platform init failed", "scheduler init failed",
		"runtime exception", "deadlock", "stack overflow",
		"can't enter idle", "invalid wait state", "assertion failed",
	};
	uint32_t c;

	if ((code & SOF_IPC_PANIC_MAGIC_MASK) != SOF_IPC_PANIC_MAGIC)
		return ("not a panic code");
	c = code & SOF_IPC_PANIC_CODE_MASK;
	return (c < nitems(names) ? names[c] : "unknown panic code");
}

/* 16 bytes per line, as 32-bit words (sof_ipc3_dump_payload()). */
static void
sof_hexdump(struct sof_softc *sc, const char *what, const void *data,
    size_t len)
{
	const uint8_t *p = data;
	uint32_t w[4];
	size_t i, n;

	if (len > SOF_DUMP_MAX)
		len = SOF_DUMP_MAX;
	for (i = 0; i < len; i += 16) {
		memset(w, 0, sizeof(w));
		n = MIN(16, len - i);
		memcpy(w, p + i, n);
		device_printf(sc->dev, "  %s +0x%03zx: %08x %08x %08x %08x\n",
		    what, i, w[0], w[1], w[2], w[3]);
	}
}

static bool
sof_ipc_quiet(struct sof_softc *sc, uint32_t cmd)
{
	/* Trace position updates arrive every few ms: level 3 only. */
	return (cmd == (SOF_IPC_GLB_TRACE_MSG | SOF_IPC_TRACE_DMA_POSITION) &&
	    sc->debug < 3);
}

void
sof_ipc_log_tx(struct sof_softc *sc, const void *msg, size_t len)
{
	struct sof_ipc_cmd_hdr hdr;
	char buf[48];

	if (sc->debug < 1)
		return;
	memcpy(&hdr, msg, sizeof(hdr));
	if (sc->debug == 1) {
		device_printf(sc->dev, "ipc tx: 0x%08x, %zu bytes\n", hdr.cmd,
		    len);
		return;
	}
	if (sof_ipc_quiet(sc, hdr.cmd))
		return;
	device_printf(sc->dev, "ipc tx: 0x%08x %s, %zu bytes\n", hdr.cmd,
	    sof_ipc_cmd_name(hdr.cmd, buf, sizeof(buf)), len);
	if (sc->debug >= 3 && len > sizeof(hdr))
		sof_hexdump(sc, "tx", (const uint8_t *)msg + sizeof(hdr),
		    len - sizeof(hdr));
}

/* A message from the DSP; `size' bytes are in the uplink mailbox. */
void
sof_ipc_log_rx(struct sof_softc *sc, uint32_t cmd, uint32_t size)
{
	uint8_t buf[SOF_DUMP_MAX];
	char name[48];
	size_t n;

	if (sc->debug < 1)
		return;
	if (sc->debug == 1) {
		device_printf(sc->dev, "ipc rx: 0x%08x, %u bytes\n", cmd, size);
		return;
	}
	if (sof_ipc_quiet(sc, cmd))
		return;
	device_printf(sc->dev, "ipc rx: 0x%08x %s, %u bytes\n", cmd,
	    sof_ipc_cmd_name(cmd, name, sizeof(name)), size);
	if (sc->debug >= 3 && size > sizeof(struct sof_ipc_cmd_hdr) &&
	    sc->dsp_box != 0) {
		n = MIN(size, sizeof(buf));
		sof_mbox_read(sc, sc->dsp_box, buf, n);
		sof_hexdump(sc, "rx", buf + sizeof(struct sof_ipc_cmd_hdr),
		    n - sizeof(struct sof_ipc_cmd_hdr));
	}
}

/*
 * The reply to `cmd'. Errors are always logged; the rest from level 1.
 * `data' holds `len' bytes of the reply.
 */
void
sof_ipc_log_reply(struct sof_softc *sc, uint32_t cmd,
    const struct sof_ipc_reply *r, const void *data, size_t len)
{
	char name[48];
	int us;

	if (sc->debug < 1 && r->error >= 0)
		return;
	if (sof_ipc_quiet(sc, cmd))
		return;
	if (sc->debug <= 1) {
		device_printf(sc->dev, "ipc reply to 0x%08x: 0x%08x, %u bytes, "
		    "error %d\n", cmd, r->hdr.cmd, r->hdr.size, r->error);
		return;
	}
	us = (int)((sbinuptime() - sc->ipc_tx_t0) / SBT_1US);
	device_printf(sc->dev, "ipc reply to 0x%08x %s: %s, %u bytes, error %d, "
	    "%d us\n", cmd, sof_ipc_cmd_name(cmd, name, sizeof(name)),
	    sof_ipc_glb_name(r->hdr.cmd), r->hdr.size, r->error, us);
	if (sc->debug >= 3 && data != NULL && len > sizeof(*r))
		sof_hexdump(sc, "reply", (const uint8_t *)data + sizeof(*r),
		    len - sizeof(*r));
}

/*
 * From 4.4.1.5 table 4-64, Exception Causes, of the Xtensa Instruction Set
 * Architecture Reference Manual (xtensa_exception_causes[]).
 */
static const struct sof_name sof_xtensa_causes[] = {
	{ 0, "IllegalInstructionCause: illegal instruction" },
	{ 1, "SyscallCause: SYSCALL instruction" },
	{ 2, "InstructionFetchErrorCause: physical address or data error "
	    "during instruction fetch" },
	{ 3, "LoadStoreErrorCause: physical address or data error during "
	    "load or store" },
	{ 4, "Level1InterruptCause: level-1 interrupt" },
	{ 5, "AllocaCause: MOVSP with the caller's registers not in the "
	    "register file" },
	{ 6, "IntegerDivideByZeroCause: divisor is zero" },
	{ 8, "PrivilegedCause: privileged operation with CRING != 0" },
	{ 9, "LoadStoreAlignmentCause: unaligned load or store" },
	{ 12, "InstrPIFDataErrorCause: PIF data error during instruction "
	    "fetch" },
	{ 13, "LoadStorePIFDataErrorCause: PIF data error during load or "
	    "store" },
	{ 14, "InstrPIFAddrErrorCause: PIF address error during instruction "
	    "fetch" },
	{ 15, "LoadStorePIFAddrErrorCause: PIF address error during load or "
	    "store" },
	{ 16, "InstTLBMissCause: instruction TLB refill error" },
	{ 17, "InstTLBMultiHitCause: multiple instruction TLB entries "
	    "matched" },
	{ 18, "InstFetchPrivilegeCause: instruction fetch below CRING" },
	{ 20, "InstFetchProhibitedCause: instruction fetch from a page that "
	    "does not permit it" },
	{ 24, "LoadStoreTLBMissCause: TLB refill error for a load or store" },
	{ 25, "LoadStoreTLBMultiHitCause: multiple TLB entries matched for a "
	    "load or store" },
	{ 26, "LoadStorePrivilegeCause: load or store below CRING" },
	{ 28, "LoadProhibitedCause: load from a page that does not permit "
	    "loads" },
	{ 32, "Coprocessor0Disabled" },
	{ 33, "Coprocessor1Disabled" },
	{ 34, "Coprocessor2Disabled" },
	{ 35, "Coprocessor3Disabled" },
	{ 36, "Coprocessor4Disabled" },
	{ 37, "Coprocessor5Disabled" },
	{ 38, "Coprocessor6Disabled" },
	{ 39, "Coprocessor7Disabled" },
	{ 0, NULL }
};

/*
 * The DSP oops (hda_dsp_dump(), sof_print_oops_and_stack()): the panic
 * code and trace point from window 0, then the Xtensa registers, the panic
 * record (file and line), the stack and the AR registers from the
 * exception window. `off' is where the DSP said the oops is; the window
 * from fw_ready wins when there is one, as on Linux.
 */
void
sof_dsp_dump_oops(struct sof_softc *sc, bus_size_t off)
{
	struct sof_ipc_dsp_oops_xtensa x;
	struct sof_ipc_panic_info pi;
	const struct sof_name *c;
	uint32_t stack[SOF_STACK_WORDS], ar[4];
	uint32_t status, tracep, i, n;
	char file[SOF_TRACE_FILENAME_SIZE + 1];

	SOF_LOCK_ASSERT(sc);
	status = dsp_read4(sc, SOF_DSP_SRAM_FW_STATUS);
	tracep = dsp_read4(sc, SOF_DSP_SRAM_FW_TRACEP);
	if ((status & SOF_IPC_PANIC_MAGIC_MASK) != SOF_IPC_PANIC_MAGIC) {
		device_printf(sc->dev, "oops: unexpected fault 0x%08x, trace "
		    "point 0x%08x\n", status, tracep);
		return;
	}
	device_printf(sc->dev, "oops: reason: %s (0x%x), trace point "
	    "0x%08x\n", sof_panic_name(status),
	    status & SOF_IPC_PANIC_CODE_MASK, tracep);

	if (sc->region_size[SOF_IPC_REGION_EXCEPTION] != 0) {
		if (off != sc->region_off[SOF_IPC_REGION_EXCEPTION] &&
		    sc->debug > 0)
			device_printf(sc->dev, "oops: DSP said 0x%jx, the "
			    "exception window is at 0x%jx\n", (uintmax_t)off,
			    (uintmax_t)sc->region_off[SOF_IPC_REGION_EXCEPTION]);
		off = sc->region_off[SOF_IPC_REGION_EXCEPTION];
	}
	if (off + SOF_OOPS_MAX + sizeof(pi) + sizeof(stack) >
	    rman_get_size(sc->dsp_res)) {
		device_printf(sc->dev, "oops: offset 0x%jx is outside BAR4\n",
		    (uintmax_t)off);
		return;
	}
	sof_mbox_read(sc, off, &x, sizeof(x));
	if (x.arch_hdr.totalsize > SOF_OOPS_MAX ||
	    x.arch_hdr.totalsize < sizeof(x)) {
		device_printf(sc->dev, "oops: bogus size 0x%x\n",
		    x.arch_hdr.totalsize);
		return;
	}
	sof_mbox_read(sc, off + x.arch_hdr.totalsize, &pi, sizeof(pi));
	sof_mbox_read(sc, off + x.arch_hdr.totalsize + sizeof(pi), stack,
	    sizeof(stack));
	memcpy(file, pi.filename, sizeof(pi.filename));
	file[sizeof(pi.filename)] = '\0';
	device_printf(sc->dev, "oops: panic at %s:%u\n", file, pi.linenum);

	for (c = sof_xtensa_causes; c->name != NULL; c++)
		if (c->id == x.exccause)
			break;
	device_printf(sc->dev, "oops: exception cause %u: %s\n", x.exccause,
	    c->name != NULL ? c->name : "unknown");
	device_printf(sc->dev, "EXCCAUSE 0x%08x EXCVADDR 0x%08x PS       0x%08x "
	    "SAR     0x%08x\n", x.exccause, x.excvaddr, x.ps, x.sar);
	device_printf(sc->dev, "EPC1     0x%08x EPC2     0x%08x EPC3     0x%08x "
	    "EPC4    0x%08x\n", x.epc1, x.epc2, x.epc3, x.epc4);
	device_printf(sc->dev, "EPC5     0x%08x EPC6     0x%08x EPC7     0x%08x "
	    "DEPC    0x%08x\n", x.epc5, x.epc6, x.epc7, x.depc);
	device_printf(sc->dev, "EPS2     0x%08x EPS3     0x%08x EPS4     0x%08x "
	    "EPS5    0x%08x\n", x.eps2, x.eps3, x.eps4, x.eps5);
	device_printf(sc->dev, "EPS6     0x%08x EPS7     0x%08x INTENABL 0x%08x "
	    "INTERRU 0x%08x\n", x.eps6, x.eps7, x.intenable, x.interrupt);

	device_printf(sc->dev, "stack dump from 0x%08x\n", x.plat_hdr.stackptr);
	for (i = 0; i < SOF_STACK_WORDS; i += 4)
		device_printf(sc->dev, "0x%08x: %08x %08x %08x %08x\n",
		    x.plat_hdr.stackptr + i * 4, stack[i], stack[i + 1],
		    stack[i + 2], stack[i + 3]);

	/* The AR registers follow the fixed part of the oops. */
	n = MIN(x.plat_hdr.numaregs, SOF_OOPS_MAX_AREGS);
	if (sizeof(x) + n * 4 > x.arch_hdr.totalsize)
		n = (x.arch_hdr.totalsize - sizeof(x)) / 4;
	if (n == 0)
		return;
	device_printf(sc->dev, "AR registers:\n");
	for (i = 0; i + 4 <= n; i += 4) {
		sof_mbox_read(sc, off + sizeof(x) + i * 4, ar, sizeof(ar));
		device_printf(sc->dev, "0x%02x: %08x %08x %08x %08x\n", i * 4,
		    ar[0], ar[1], ar[2], ar[3]);
	}
}
