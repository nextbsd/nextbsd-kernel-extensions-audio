/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Authors: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *	    Ranjani Sridharan <ranjani.sridharan@linux.intel.com>
 *
 * Modified for NextBSD, 2026: the IPC3 transport. Message send and reply
 * (sof_ipc3_tx_msg(), ipc3_wait_tx_done() and sof_ipc3_get_reply() in Linux
 * sound/soc/sof/ipc3.c, cnl_ipc_send_msg() in intel/cnl.c,
 * hda_dsp_ipc_get_reply() in intel/hda-ipc.c), fw_ready and its extended
 * data (ipc3_fw_ready(), ipc3_fw_parse_ext_data(), ipc3_get_windows() and
 * sof_ipc3_validate_fw_version() in ipc3.c), the receive path
 * (sof_ipc3_rx_msg() and sof_ipc3_do_rx_work()) and the extended manifest
 * of the image (sof_ipc3_fw_parse_ext_man() in ipc3-loader.c), all dual
 * GPL-2.0-only OR BSD-3-Clause and used here under BSD-3-Clause. Rewritten
 * for bus_space(9) and msleep(9): one message in flight, a sleeping sender
 * woken by the interrupt thread, and a firmware reboot as the recovery.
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
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/taskqueue.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_regs.h"
#include "sof_var.h"

/* The extended data after fw_ready: at most this many structures. */
#define	SOF_EXT_DATA_MAX	16
/* The longest single mailbox read. */
#define	SOF_IPC_MBOX_MAX_READ	0x1000

/*
 * Mailbox access. The SRAM windows are in BAR4 and are read and written
 * 32 bits at a time; a tail shorter than 4 bytes is padded.
 */
static bool
sof_mbox_ok(struct sof_softc *sc, bus_size_t off, size_t len)
{
	return (off >= SOF_DSP_MBOX_OFFSET && len <= SOF_IPC_MBOX_MAX_READ &&
	    off + len <= rman_get_size(sc->dsp_res));
}

void
sof_mbox_read(struct sof_softc *sc, bus_size_t off, void *buf, size_t len)
{
	uint8_t *p = buf;
	uint32_t v;
	size_t i;

	for (i = 0; i + 4 <= len; i += 4) {
		v = dsp_read4(sc, off + i);
		memcpy(p + i, &v, 4);
	}
	if (i < len) {
		v = dsp_read4(sc, off + i);
		memcpy(p + i, &v, len - i);
	}
}

static void
sof_mbox_write(struct sof_softc *sc, bus_size_t off, const void *buf,
    size_t len)
{
	const uint8_t *p = buf;
	uint32_t v;
	size_t i;

	for (i = 0; i + 4 <= len; i += 4) {
		memcpy(&v, p + i, 4);
		dsp_write4(sc, off + i, v);
	}
	if (i < len) {
		v = 0;
		memcpy(&v, p + i, len - i);
		dsp_write4(sc, off + i, v);
	}
}

/* A fixed-size string field from the firmware, not always terminated. */
static void
sof_fwstr(char *dst, size_t dstlen, const uint8_t *src, size_t srclen)
{
	size_t n;

	n = MIN(srclen, dstlen - 1);
	memcpy(dst, src, n);
	dst[n] = '\0';
}

void
sof_fw_version_string(const struct sof_ipc_fw_version *v, char *buf,
    size_t len)
{
	char tag[sizeof(v->tag) + 1];

	sof_fwstr(tag, sizeof(tag), v->tag, sizeof(v->tag));
	snprintf(buf, len, "SOF %u.%u.%u (%s, ABI %u.%u.%u)", v->major,
	    v->minor, v->micro, tag, SOF_ABI_VERSION_MAJOR(v->abi_version),
	    SOF_ABI_VERSION_MINOR(v->abi_version),
	    SOF_ABI_VERSION_PATCH(v->abi_version));
}

static void
sof_cc_string(const struct sof_ipc_cc_version *cc, char *buf, size_t len)
{
	char name[sizeof(cc->name) + 1], optim[sizeof(cc->optim) + 1];
	char desc[sizeof(cc->desc) + 1];

	sof_fwstr(name, sizeof(name), cc->name, sizeof(cc->name));
	sof_fwstr(optim, sizeof(optim), cc->optim, sizeof(cc->optim));
	sof_fwstr(desc, sizeof(desc), cc->desc, sizeof(cc->desc));
	snprintf(buf, len, "%s %u.%u.%u%s %s", name, cc->major, cc->minor,
	    cc->micro, desc, optim);
}

/*
 * The extended manifest in front of the image (sof_ipc3_fw_parse_ext_man()).
 * Returns the offset of the image the DSP gets, 0 when there is no manifest,
 * or -1 when the manifest is malformed. What it finds is kept in the softc
 * and compared with fw_ready.
 */
ssize_t
sof_fw_parse_ext_man(struct sof_softc *sc, const uint8_t *data, size_t size)
{
	struct sof_ext_man_header head;
	struct sof_ext_man_elem_header eh;
	struct sof_ext_man_fw_version fv;
	struct sof_ext_man_cc_version cv;
	struct sof_ext_man_dbg_abi da;
	struct sof_config_elem ce;
	char vbuf[64], cbuf[96];
	const uint8_t *p;
	size_t remaining, i, n;

	sc->xman_have = 0;
	if (size < sizeof(head))
		return (0);
	memcpy(&head, data, sizeof(head));
	if (head.magic != SOF_EXT_MAN_MAGIC_NUMBER)
		return (0);
	if (head.full_size >= size || head.header_size < sizeof(head) ||
	    head.header_size > head.full_size) {
		device_printf(sc->dev, "%s: bad extended manifest (size %u, "
		    "header %u)\n", sc->fw_name, head.full_size,
		    head.header_size);
		return (-1);
	}
	if ((head.header_version >> 24) != SOF_EXT_MAN_VERSION_MAJOR) {
		device_printf(sc->dev, "%s: extended manifest version 0x%x, "
		    "expected %u.x\n", sc->fw_name, head.header_version,
		    SOF_EXT_MAN_VERSION_MAJOR);
		return (-1);
	}

	p = data + head.header_size;
	remaining = head.full_size - head.header_size;
	while (remaining > sizeof(eh)) {
		memcpy(&eh, p, sizeof(eh));
		if (eh.size < sizeof(eh) || eh.size > remaining) {
			device_printf(sc->dev, "%s: bad extended manifest "
			    "element type %u size %u\n", sc->fw_name, eh.type,
			    eh.size);
			return (-1);
		}
		switch (eh.type) {
		case SOF_EXT_MAN_ELEM_FW_VERSION:
			if (eh.size < sizeof(fv))
				break;
			memcpy(&fv, p, sizeof(fv));
			sc->xman_version = fv.version;
			sc->xman_have |= SOF_XMAN_VERSION;
			break;
		case SOF_EXT_MAN_ELEM_WINDOW:
			n = MIN(eh.size - sizeof(eh), sizeof(sc->xman_window));
			memset(&sc->xman_window, 0, sizeof(sc->xman_window));
			memcpy(&sc->xman_window, p + sizeof(eh), n);
			sc->xman_have |= SOF_XMAN_WINDOW;
			break;
		case SOF_EXT_MAN_ELEM_CC_VERSION:
			if (eh.size < sizeof(cv))
				break;
			memcpy(&cv, p, sizeof(cv));
			sc->xman_cc = cv.cc_version;
			sc->xman_have |= SOF_XMAN_CC;
			break;
		case SOF_EXT_MAN_ELEM_DBG_ABI:
			if (eh.size < sizeof(da))
				break;
			memcpy(&da, p, sizeof(da));
			sc->xman_dbg_abi = da.dbg_abi.abi_dbg_version;
			sc->xman_have |= SOF_XMAN_DBG_ABI;
			break;
		case SOF_EXT_MAN_ELEM_CONFIG_DATA:
			for (i = sizeof(eh); i + sizeof(ce) <= eh.size;
			    i += sizeof(ce)) {
				memcpy(&ce, p + i, sizeof(ce));
				if (ce.token == SOF_EXT_MAN_CONFIG_IPC_MSG_SIZE)
					sc->xman_ipc_msg_size = ce.value;
				else if (ce.token ==
				    SOF_EXT_MAN_CONFIG_MEMORY_USAGE_SCAN)
					sc->xman_mem_scan = ce.value;
			}
			sc->xman_have |= SOF_XMAN_CONFIG;
			break;
		case SOF_EXT_MAN_ELEM_PLATFORM_CONFIG_DATA:
			/* cAVS platforms carry nothing the driver needs. */
			break;
		default:
			if (sc->debug > 0)
				device_printf(sc->dev, "%s: extended manifest "
				    "element type %u size %u ignored\n",
				    sc->fw_name, eh.type, eh.size);
			break;
		}
		remaining -= eh.size;
		p += eh.size;
	}
	if (remaining != 0) {
		device_printf(sc->dev, "%s: extended manifest is inconsistent "
		    "(%zu bytes left)\n", sc->fw_name, remaining);
		return (-1);
	}

	if (sc->xman_have & SOF_XMAN_VERSION)
		sof_fw_version_string(&sc->xman_version, vbuf, sizeof(vbuf));
	else
		strlcpy(vbuf, "no version", sizeof(vbuf));
	if (sc->xman_have & SOF_XMAN_CC)
		sof_cc_string(&sc->xman_cc, cbuf, sizeof(cbuf));
	else
		strlcpy(cbuf, "no compiler", sizeof(cbuf));
	device_printf(sc->dev, "%s: extended manifest %u.%u.%u, %u bytes: "
	    "%s, %s, debug ABI 0x%08x, IPC max %u bytes\n", sc->fw_name,
	    head.header_version >> 24, (head.header_version >> 12) & 0xfff,
	    head.header_version & 0xfff, head.full_size, vbuf, cbuf,
	    sc->xman_dbg_abi, sc->xman_ipc_msg_size);
	return (head.full_size);
}

/*
 * The memory windows (ipc3_get_windows()): the two mailboxes, the debug,
 * stream, trace and exception regions, as BAR4 offsets.
 */
static int
sof_ipc_windows(struct sof_softc *sc)
{
	const struct sof_ipc_window *w = &sc->fw_window;
	const struct sof_ipc_window_elem *e;
	bus_size_t off;
	uint32_t i;

	memset(sc->region_off, 0, sizeof(sc->region_off));
	memset(sc->region_size, 0, sizeof(sc->region_size));
	if (w->num_windows == 0 || w->num_windows > SOF_IPC_MAX_ELEMS) {
		device_printf(sc->dev, "fw_ready: %u memory windows\n",
		    w->num_windows);
		return (EINVAL);
	}
	for (i = 0; i < w->num_windows; i++) {
		e = &w->window[i];
		off = SOF_SRAM_WINDOW_OFFSET(e->id) + e->offset;
		if (e->type >= SOF_IPC_REGION_COUNT ||
		    off + e->size > rman_get_size(sc->dsp_res)) {
			device_printf(sc->dev, "fw_ready: bad window %u: type "
			    "%u id %u offset 0x%x size 0x%x\n", i, e->type,
			    e->id, e->offset, e->size);
			return (EINVAL);
		}
		sc->region_off[e->type] = off;
		sc->region_size[e->type] = e->size;
	}
	if (sc->region_size[SOF_IPC_REGION_DOWNBOX] < SOF_IPC_MSG_MAX_SIZE ||
	    sc->region_size[SOF_IPC_REGION_UPBOX] < SOF_IPC_MSG_MAX_SIZE) {
		device_printf(sc->dev, "fw_ready: mailboxes too small (down "
		    "%u, up %u bytes)\n", sc->region_size[SOF_IPC_REGION_DOWNBOX],
		    sc->region_size[SOF_IPC_REGION_UPBOX]);
		return (EINVAL);
	}
	sc->host_box = sc->region_off[SOF_IPC_REGION_DOWNBOX];
	sc->dsp_box = sc->region_off[SOF_IPC_REGION_UPBOX];
	return (0);
}

/*
 * fw_ready (ipc3_fw_ready()): read the message and the extended data that
 * follows it from the uplink mailbox, check the ABI and set up the windows.
 * Called from the interrupt thread with the lock held.
 */
static int
sof_ipc_fw_ready(struct sof_softc *sc)
{
	struct sof_ipc_fw_ready *r = &sc->fw_ready;
	struct sof_ipc_ext_data_hdr eh;
	const struct sof_ipc_fw_version *v = &r->version;
	union {
		struct sof_ipc_window w;
		struct sof_ipc_cc_version cc;
		uint8_t b[512];
	} buf;
	char vbuf[64], cbuf[96];
	bus_size_t off;
	int error, n;

	SOF_LOCK_ASSERT(sc);
	sof_mbox_read(sc, SOF_DSP_MBOX_UPLINK_OFFSET, r, sizeof(*r));
	if ((r->hdr.cmd & SOF_GLB_TYPE_MASK) != SOF_IPC_FW_READY ||
	    r->hdr.size < sizeof(*r)) {
		device_printf(sc->dev, "fw_ready: bad message (cmd 0x%08x "
		    "size %u)\n", r->hdr.cmd, r->hdr.size);
		return (EINVAL);
	}
	sof_fw_version_string(v, vbuf, sizeof(vbuf));
	device_printf(sc->dev, "fw_ready: %s\n", vbuf);
	if (r->flags & SOF_IPC_INFO_BUILD)
		device_printf(sc->dev, "fw_ready: debug build %u, %.12s %.10s, "
		    "GDB %s, lock debug %s\n", v->build, v->date, v->time,
		    (r->flags & SOF_IPC_INFO_GDB) ? "on" : "off",
		    (r->flags & SOF_IPC_INFO_LOCKS) ? "on" : "off");

	/* sof_ipc3_validate_fw_version(): only the major must match. */
	if (SOF_ABI_VERSION_MAJOR(v->abi_version) != SOF_ABI_MAJOR) {
		device_printf(sc->dev, "fw_ready: firmware ABI %u.x, the "
		    "driver speaks %u.x: refusing it\n",
		    SOF_ABI_VERSION_MAJOR(v->abi_version), SOF_ABI_MAJOR);
		return (EPROGMISMATCH);
	}
	if (SOF_ABI_VERSION_MINOR(v->abi_version) > SOF_ABI_MINOR)
		device_printf(sc->dev, "fw_ready: firmware ABI %u.%u is newer "
		    "than the driver's %u.%u\n",
		    SOF_ABI_VERSION_MAJOR(v->abi_version),
		    SOF_ABI_VERSION_MINOR(v->abi_version), SOF_ABI_MAJOR,
		    SOF_ABI_MINOR);
	if ((sc->xman_have & SOF_XMAN_VERSION) &&
	    (sc->xman_version.major != v->major ||
	    sc->xman_version.minor != v->minor ||
	    sc->xman_version.micro != v->micro ||
	    sc->xman_version.abi_version != v->abi_version ||
	    sc->xman_version.src_hash != v->src_hash))
		device_printf(sc->dev, "fw_ready: version differs from the "
		    "image's extended manifest\n");

	/* ipc3_fw_parse_ext_data() */
	sc->fw_have_cc = false;
	memset(&sc->fw_window, 0, sizeof(sc->fw_window));
	off = SOF_DSP_MBOX_UPLINK_OFFSET + sizeof(*r);
	for (n = 0; n < SOF_EXT_DATA_MAX; n++) {
		if (!sof_mbox_ok(sc, off, sizeof(eh)))
			break;
		sof_mbox_read(sc, off, &eh, sizeof(eh));
		if (eh.hdr.cmd != SOF_IPC_FW_READY)
			break;
		if (eh.hdr.size < sizeof(eh) || eh.hdr.size > sizeof(buf) ||
		    !sof_mbox_ok(sc, off, eh.hdr.size)) {
			device_printf(sc->dev, "fw_ready: bad extended data "
			    "type %u size %u\n", eh.type, eh.hdr.size);
			break;
		}
		memset(&buf, 0, sizeof(buf));
		sof_mbox_read(sc, off, &buf, eh.hdr.size);
		switch (eh.type) {
		case SOF_IPC_EXT_WINDOW:
			memcpy(&sc->fw_window, &buf.w,
			    MIN(eh.hdr.size, sizeof(sc->fw_window)));
			if ((sc->xman_have & SOF_XMAN_WINDOW) &&
			    memcmp(&sc->fw_window, &sc->xman_window,
			    MIN(eh.hdr.size, sizeof(sc->fw_window))) != 0)
				device_printf(sc->dev, "fw_ready: windows "
				    "differ from the extended manifest\n");
			break;
		case SOF_IPC_EXT_CC_INFO:
			sc->fw_cc = buf.cc;
			sc->fw_have_cc = true;
			break;
		case SOF_IPC_EXT_UNUSED:
		case SOF_IPC_EXT_PROBE_INFO:
		case SOF_IPC_EXT_USER_ABI_INFO:
			break;
		default:
			device_printf(sc->dev, "fw_ready: unknown extended "
			    "data type %u size %u\n", eh.type, eh.hdr.size);
			break;
		}
		sc->fw_ext_types |= 1u << MIN(eh.type, 31);
		off += eh.hdr.size;
	}

	/* No windows in fw_ready: fall back to the manifest's (Linux does). */
	if (sc->fw_window.num_windows == 0 &&
	    (sc->xman_have & SOF_XMAN_WINDOW))
		sc->fw_window = sc->xman_window;
	error = sof_ipc_windows(sc);
	if (error != 0)
		return (error);

	if (sc->fw_have_cc) {
		sof_cc_string(&sc->fw_cc, cbuf, sizeof(cbuf));
		device_printf(sc->dev, "fw_ready: built with %s\n", cbuf);
	}
	device_printf(sc->dev, "fw_ready: mailbox down 0x%jx+0x%x, up "
	    "0x%jx+0x%x; debug 0x%jx+0x%x, stream 0x%jx+0x%x, trace 0x%jx+0x%x, "
	    "exception 0x%jx+0x%x\n",
	    (uintmax_t)sc->host_box, sc->region_size[SOF_IPC_REGION_DOWNBOX],
	    (uintmax_t)sc->dsp_box, sc->region_size[SOF_IPC_REGION_UPBOX],
	    (uintmax_t)sc->region_off[SOF_IPC_REGION_DEBUG],
	    sc->region_size[SOF_IPC_REGION_DEBUG],
	    (uintmax_t)sc->region_off[SOF_IPC_REGION_STREAM],
	    sc->region_size[SOF_IPC_REGION_STREAM],
	    (uintmax_t)sc->region_off[SOF_IPC_REGION_TRACE],
	    sc->region_size[SOF_IPC_REGION_TRACE],
	    (uintmax_t)sc->region_off[SOF_IPC_REGION_EXCEPTION],
	    sc->region_size[SOF_IPC_REGION_EXCEPTION]);
	return (0);
}

/* Reboot the firmware from the boot task, unless recovery is off. */
static void
sof_ipc_schedule_recovery(struct sof_softc *sc, const char *why)
{
	SOF_LOCK_ASSERT(sc);
	sc->fw_state = SOF_FW_FAILED;
	sc->fw_error = EIO;
	if (sc->detaching || !sc->ipc_recover) {
		device_printf(sc->dev, "%s: firmware stopped (recovery "
		    "off)\n", why);
		return;
	}
	device_printf(sc->dev, "%s: resetting the DSP and booting the "
	    "firmware again\n", why);
	sc->cnt_recover++;
	sc->boot_reset = true;
	sc->fw_state = SOF_FW_BOOTING;
	taskqueue_enqueue(taskqueue_thread, &sc->boot_task);
}

/* Fail the message in flight, if any (panic, recovery, detach). */
static void
sof_ipc_abort_tx(struct sof_softc *sc, int error)
{
	SOF_LOCK_ASSERT(sc);
	if (sc->ipc_tx_busy && !sc->ipc_tx_done) {
		sc->ipc_tx_error = error;
		sc->ipc_tx_done = true;
		wakeup(&sc->ipc_tx_done);
	}
}

/*
 * A DSP panic: SOF_IPC_PANIC_MAGIC | code in HIPCTDR and the oops' offset
 * in window 0 in HIPCTDD.
 */
static void
sof_ipc_panic(struct sof_softc *sc, uint32_t tdr, uint32_t tdd)
{
	SOF_LOCK_ASSERT(sc);
	sc->cnt_panic++;
	sc->panic_code = tdr & SOF_IPC_PANIC_CODE_MASK;
	device_printf(sc->dev, "DSP panic 0x%03x (%s), oops at 0x%x, FW "
	    "status 0x%08x\n", sc->panic_code,
	    sof_panic_name(SOF_IPC_PANIC_MAGIC | sc->panic_code),
	    tdd & 0xffffff, dsp_read4(sc, SOF_DSP_SRAM_FW_STATUS));
	sof_dsp_dump_oops(sc, SOF_DSP_MBOX_OFFSET + (tdd & 0xffffff));
	sof_ipc_abort_tx(sc, EIO);
	if (sc->fw_state == SOF_FW_READY)
		sof_ipc_schedule_recovery(sc, "DSP panic");
}

/*
 * A message from the DSP (sof_ipc3_rx_msg(), sof_ipc3_do_rx_work()).
 * Called from the interrupt thread with the lock held, before HIPCTDR is
 * acknowledged.
 */
void
sof_ipc_rx(struct sof_softc *sc, uint32_t tdr, uint32_t tdd)
{
	struct sof_ipc_cmd_hdr hdr;
	uint32_t glb;
	int error;

	SOF_LOCK_ASSERT(sc);
	sc->cnt_ipc_rx++;
	if (((tdr & SOF_CNL_HIPCTDR_MSG_MASK) & SOF_IPC_PANIC_MAGIC_MASK) ==
	    SOF_IPC_PANIC_MAGIC) {
		sof_ipc_panic(sc, tdr, tdd);
		return;
	}

	if (sc->fw_state == SOF_FW_BOOTING) {
		/* Only fw_ready is expected, in the uplink mailbox. */
		if (((tdr & SOF_CNL_HIPCTDR_MSG_MASK) & SOF_GLB_TYPE_MASK) !=
		    SOF_IPC_FW_READY) {
			device_printf(sc->dev, "ipc: message 0x%08x during "
			    "boot ignored\n", tdr & SOF_CNL_HIPCTDR_MSG_MASK);
			return;
		}
		sc->fw_ready_msg = tdr;
		sof_ipc_log_rx(sc, SOF_IPC_FW_READY, sizeof(sc->fw_ready));
		error = sof_ipc_fw_ready(sc);
		sc->fw_error = error;
		sc->fw_state = error == 0 ? SOF_FW_READY : SOF_FW_FAILED;
		wakeup(&sc->fw_state);
		return;
	}
	if (sc->fw_state != SOF_FW_READY) {
		device_printf(sc->dev, "ipc: message 0x%08x with no firmware "
		    "running\n", tdr & SOF_CNL_HIPCTDR_MSG_MASK);
		return;
	}

	sof_mbox_read(sc, sc->dsp_box, &hdr, sizeof(hdr));
	if (hdr.size < sizeof(hdr) || hdr.size > SOF_IPC_MSG_MAX_SIZE) {
		device_printf(sc->dev, "ipc: message with bad size %u (cmd "
		    "0x%08x)\n", hdr.size, hdr.cmd);
		return;
	}
	sc->last_rx_cmd = hdr.cmd;
	sof_ipc_log_rx(sc, hdr.cmd, hdr.size);
	glb = hdr.cmd & SOF_GLB_TYPE_MASK;
	switch (glb) {
	case SOF_IPC_GLB_TRACE_MSG:
		sof_trace_rx(sc, &hdr);
		break;
	case SOF_IPC_GLB_STREAM_MSG:	/* position, xrun */
		sof_pcm_rx(sc, &hdr);
		break;
	case SOF_IPC_GLB_REPLY:
	case SOF_IPC_FW_READY:
	case SOF_IPC_GLB_COMPOUND:
	case SOF_IPC_GLB_TPLG_MSG:
	case SOF_IPC_GLB_PM_MSG:
	case SOF_IPC_GLB_COMP_MSG:	/* T15: control changes */
		break;
	default:
		device_printf(sc->dev, "ipc: unknown message 0x%08x\n",
		    hdr.cmd);
		break;
	}
}

/*
 * The DSP has taken our message and written its reply into the downlink
 * mailbox (hda_dsp_ipc_get_reply(), sof_ipc3_get_reply()). Called from the
 * interrupt thread with the lock held, before HIPCIDA is acknowledged.
 */
void
sof_ipc_reply(struct sof_softc *sc, uint32_t ida)
{
	struct sof_ipc_reply r;
	uint32_t cmd;

	SOF_LOCK_ASSERT(sc);
	if (!sc->ipc_tx_busy || sc->ipc_tx_done) {
		sc->cnt_ipc_stray_reply++;
		device_printf(sc->dev, "ipc: reply 0x%08x with no message in "
		    "flight\n", ida & SOF_CNL_HIPCIDA_MSG_MASK);
		return;
	}
	cmd = sc->ipc_tx_cmd;
	if (cmd == (SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_CTX_SAVE) ||
	    cmd == (SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_GATE)) {
		/* The windows are off by now; the reply is implied. */
		r.hdr.cmd = SOF_IPC_GLB_REPLY;
		r.hdr.size = sizeof(r);
		r.error = 0;
		memcpy(sc->ipc_reply, &r, sizeof(r));
		sc->ipc_reply_len = sizeof(r);
		sc->ipc_tx_error = 0;
	} else {
		sof_mbox_read(sc, sc->host_box, &r, sizeof(r));
		sc->ipc_tx_error = 0;
		if (r.error < 0) {
			sc->ipc_reply_len = sizeof(r);
			memcpy(sc->ipc_reply, &r, sizeof(r));
			sc->ipc_tx_error = EIO;
		} else if (r.hdr.size < sizeof(r.hdr) ||
		    r.hdr.size > SOF_IPC_MSG_MAX_SIZE) {
			device_printf(sc->dev, "ipc: reply to 0x%08x has bad "
			    "size %u\n", cmd, r.hdr.size);
			sc->ipc_tx_error = EBADMSG;
			sc->ipc_reply_len = 0;
		} else {
			sc->ipc_reply_len = MIN(r.hdr.size,
			    sc->ipc_reply_max);
			if (sc->ipc_reply_len < sizeof(r))
				sc->ipc_reply_len = sizeof(r);
			sof_mbox_read(sc, sc->host_box, sc->ipc_reply,
			    sc->ipc_reply_len);
		}
	}
	sc->ipc_fw_error = r.error;
	sof_ipc_log_reply(sc, cmd, &r, sc->ipc_reply, sc->ipc_reply_len);
	sc->ipc_tx_done = true;
	wakeup(&sc->ipc_tx_done);
}

/*
 * Send one message and wait for the reply (sof_ipc3_tx_msg()). Messages are
 * serialised: one is in flight at a time. The reply, up to *reply_len bytes,
 * is copied to `reply'; *reply_len is set to its length.
 *
 * Returns 0, EIO when the firmware replied with an error (its errno in
 * *fw_errorp), ETIMEDOUT (the firmware is then rebooted), ENXIO when no
 * firmware runs, or EINVAL for a bad message. Sleeps; takes the lock.
 */
int
sof_ipc_tx(struct sof_softc *sc, const void *msg, size_t len, void *reply,
    size_t *reply_len, int *fw_errorp)
{
	struct sof_ipc_cmd_hdr hdr;
	sbintime_t t0, end;
	uint32_t idr;
	int error, us;

	if (len < sizeof(hdr) || len > SOF_IPC_MSG_MAX_SIZE)
		return (EINVAL);
	memcpy(&hdr, msg, sizeof(hdr));
	if (hdr.size != len)
		return (EINVAL);
	if (fw_errorp != NULL)
		*fw_errorp = 0;

	SOF_LOCK(sc);
	while (sc->ipc_tx_busy && !sc->detaching)
		msleep(&sc->ipc_tx_busy, &sc->mtx, 0, "sofipcq", 0);
	if (sc->detaching || sc->fw_state != SOF_FW_READY) {
		SOF_UNLOCK(sc);
		return (ENXIO);
	}

	/* The previous message must have been taken. */
	idr = dsp_read4(sc, SOF_CNL_REG_HIPCIDR);
	if (idr & SOF_CNL_HIPCIDR_BUSY) {
		device_printf(sc->dev, "ipc: doorbell busy (HIPCIDR 0x%08x) "
		    "before 0x%08x\n", idr, hdr.cmd);
		SOF_UNLOCK(sc);
		return (EBUSY);
	}

	sc->ipc_tx_busy = true;
	sc->ipc_tx_done = false;
	sc->ipc_tx_cmd = hdr.cmd;
	sc->ipc_tx_error = 0;
	sc->ipc_reply_len = 0;
	sc->ipc_reply_max = MIN(reply_len != NULL ? *reply_len : 0,
	    sizeof(sc->ipc_reply));
	sc->cnt_ipc_tx++;
	sof_ipc_log_tx(sc, msg, len);

	/* cnl_ipc_send_msg(): the message in the mailbox, then BUSY. */
	sof_mbox_write(sc, sc->host_box, msg, len);
	t0 = sbinuptime();
	sc->ipc_tx_t0 = t0;
	dsp_write4(sc, SOF_CNL_REG_HIPCIDR, SOF_CNL_HIPCIDR_BUSY);

	end = t0 + (sbintime_t)sc->ipc_timeout_ms * SBT_1MS;
	while (!sc->ipc_tx_done && !sc->detaching && sbinuptime() < end)
		msleep_sbt(&sc->ipc_tx_done, &sc->mtx, 0, "sofipc", end,
		    SBT_1MS, C_ABSOLUTE);
	us = (int)((sbinuptime() - t0) / SBT_1US);

	if (sc->ipc_tx_done) {
		error = sc->ipc_tx_error;
		if (error == 0 && reply != NULL && reply_len != NULL) {
			*reply_len = MIN(*reply_len, sc->ipc_reply_len);
			memcpy(reply, sc->ipc_reply, *reply_len);
		} else if (reply_len != NULL)
			*reply_len = 0;
		if (error == EIO) {
			sc->cnt_ipc_error++;
			if (fw_errorp != NULL)
				*fw_errorp = sc->ipc_fw_error;
		}
		sc->ipc_last_us = us;
		if (us > sc->ipc_max_us)
			sc->ipc_max_us = us;
	} else if (sc->detaching) {
		error = ENXIO;
	} else {
		sc->cnt_ipc_timeout++;
		device_printf(sc->dev, "ipc: 0x%08x (%s) timed out after %d "
		    "ms: HIPCIDR 0x%08x HIPCIDA 0x%08x HIPCTDR 0x%08x, FW "
		    "status 0x%08x\n", hdr.cmd, sof_ipc_glb_name(hdr.cmd),
		    sc->ipc_timeout_ms, dsp_read4(sc, SOF_CNL_REG_HIPCIDR),
		    dsp_read4(sc, SOF_CNL_REG_HIPCIDA),
		    dsp_read4(sc, SOF_CNL_REG_HIPCTDR),
		    dsp_read4(sc, SOF_DSP_SRAM_FW_STATUS));
		error = ETIMEDOUT;
		if (reply_len != NULL)
			*reply_len = 0;
		sof_ipc_schedule_recovery(sc, "IPC timeout");
	}
	sc->ipc_tx_busy = false;
	wakeup(&sc->ipc_tx_busy);
	SOF_UNLOCK(sc);
	return (error);
}

/* Detach: fail the message in flight and wait until its sender is gone. */
void
sof_ipc_drain(struct sof_softc *sc)
{
	SOF_LOCK_ASSERT(sc);
	sof_ipc_abort_tx(sc, ENXIO);
	wakeup(&sc->ipc_tx_busy);
	while (sc->ipc_tx_busy)
		msleep(&sc->ipc_tx_busy, &sc->mtx, 0, "sofipcd", hz / 10);
}
