/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the firmware trace. The DMA trace host side
 * follows hda_dsp_trace_init(), hda_dsp_trace_prepare() and
 * hda_dsp_trace_trigger() in Linux sound/soc/sof/intel/hda-trace.c (dual
 * GPL-2.0-only OR BSD-3-Clause, used here under BSD-3-Clause), on a
 * capture stream decoupled for the DSP. The messages are those of
 * include/sound/sof/trace.h (dual, used under BSD-3-Clause); what the
 * firmware does with them is from the SOF firmware's src/trace/dma-trace.c
 * and src/ipc/ipc3/handler.c (BSD-3-Clause). The character devices and
 * their read side are NextBSD's own.
 *
 * Three devices per controller, for sof-logger (thesofproject/sof
 * tools/logger) with the firmware's .ldc dictionary:
 *
 *   /dev/sofN/etrace      the trace window in SRAM (Linux's debugfs
 *                         "etrace"); a snapshot, readable at any offset
 *   /dev/sofN/trace       the DMA trace: blocks until the DSP has written
 *                         more (Linux's debugfs "trace")
 *   /dev/sofN/fw_version  struct sof_ipc_fw_version from fw_ready, for
 *                         sof-logger's dictionary check (-v)
 *
 *   sof-logger -l sof-adl.ldc -v /dev/sof0/fw_version -i /dev/sof0/etrace
 *   sof-logger -l sof-adl.ldc -v /dev/sof0/fw_version -t -i /dev/sof0/trace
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
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include <dev/sound/pci/hda/hdac_reg.h>

#include "sof_regs.h"
#include "sof_var.h"

/* DMA_BUF_SIZE_FOR_TRACE on Linux: 16 pages. */
#define	SOF_DTRACE_SIZE		(16 * PAGE_SIZE)
/* The first input stream; input stream tags start at 1. */
#define	SOF_DTRACE_STREAM	0
#define	SOF_DTRACE_TAG		1
#define	SOF_TRACE_CHUNK		PAGE_SIZE

static d_open_t		sof_trace_open;
static d_close_t	sof_trace_close;
static d_read_t		sof_trace_read;
static d_read_t		sof_etrace_read;
static d_read_t		sof_fwver_read;

static struct cdevsw sof_trace_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	sof_trace_open,
	.d_close =	sof_trace_close,
	.d_read =	sof_trace_read,
	.d_name =	"sof_trace",
};

static struct cdevsw sof_etrace_cdevsw = {
	.d_version =	D_VERSION,
	.d_read =	sof_etrace_read,
	.d_name =	"sof_etrace",
};

static struct cdevsw sof_fwver_cdevsw = {
	.d_version =	D_VERSION,
	.d_read =	sof_fwver_read,
	.d_name =	"sof_fw_version",
};

static struct cdev *
sof_trace_mkdev(struct sof_softc *sc, struct cdevsw *sw, const char *name)
{
	struct make_dev_args args;
	struct cdev *cdev;

	make_dev_args_init(&args);
	args.mda_devsw = sw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0600;
	args.mda_si_drv1 = sc;
	if (make_dev_s(&args, &cdev, "sof%d/%s", device_get_unit(sc->dev),
	    name) != 0)
		return (NULL);
	return (cdev);
}

int
sof_trace_attach(struct sof_softc *sc)
{
	sc->dtrace_enable = 1;
	TUNABLE_INT_FETCH("hw.sof.dtrace", &sc->dtrace_enable);
	sc->cdev_etrace = sof_trace_mkdev(sc, &sof_etrace_cdevsw, "etrace");
	sc->cdev_trace = sof_trace_mkdev(sc, &sof_trace_cdevsw, "trace");
	sc->cdev_fwver = sof_trace_mkdev(sc, &sof_fwver_cdevsw, "fw_version");
	if (sc->cdev_etrace == NULL || sc->cdev_trace == NULL ||
	    sc->cdev_fwver == NULL) {
		device_printf(sc->dev, "cannot create the trace devices\n");
		sof_trace_detach(sc);
		return (ENXIO);
	}
	return (0);
}

/*
 * Detach, with `detaching' set: wake the readers and destroy the devices,
 * which waits for them. The DMA trace buffer is freed by sof_trace_stop()
 * once the DSP is down.
 */
void
sof_trace_detach(struct sof_softc *sc)
{
	SOF_LOCK(sc);
	wakeup(&sc->dtrace_host_off);
	SOF_UNLOCK(sc);
	if (sc->cdev_trace != NULL)
		destroy_dev(sc->cdev_trace);
	if (sc->cdev_etrace != NULL)
		destroy_dev(sc->cdev_etrace);
	if (sc->cdev_fwver != NULL)
		destroy_dev(sc->cdev_fwver);
	sc->cdev_trace = sc->cdev_etrace = sc->cdev_fwver = NULL;
}

/*
 * Start the DMA trace after fw_ready: prepare the stream
 * (hda_dsp_trace_init(), _prepare()), send SOF_IPC_TRACE_DMA_PARAMS_EXT,
 * then start the host side (hda_dsp_trace_trigger(START)); the firmware
 * wants its gateway configured before the host starts (dma_trace_enable()).
 * The DSP then copies its log into the buffer and reports each copy with
 * DMA_POSITION. Called from the boot path without the lock; sleeps.
 */
void
sof_trace_start(struct sof_softc *sc)
{
	struct sof_ipc_dma_trace_params_ext p;
	struct sof_ipc_reply r;
	struct timespec ts;
	size_t rlen;
	int error, fwerr;

	if (!sc->dtrace_enable)
		return;
	SOF_LOCK(sc);
	if (sc->dtrace_buf.tag == NULL) {
		SOF_UNLOCK(sc);
		error = sof_dma_alloc(sc, &sc->dtrace_buf, SOF_DTRACE_SIZE);
		if (error == 0)
			error = sof_dma_alloc(sc, &sc->dtrace_bdl, PAGE_SIZE);
		SOF_LOCK(sc);
		if (error != 0) {
			device_printf(sc->dev, "dtrace: no DMA memory (%d)\n",
			    error);
			goto fail;
		}
	}
	if (sc->detaching || sc->fw_state != SOF_FW_READY) {
		SOF_UNLOCK(sc);
		return;
	}
	sc->dtrace_size = SOF_DTRACE_SIZE;
	sc->dtrace_host_off = sc->dtrace_read_off = 0;
	sc->dtrace_written = sc->dtrace_read = 0;
	memset(sc->dtrace_buf.vaddr, 0, sc->dtrace_size);
	bus_dmamap_sync(sc->dtrace_buf.tag, sc->dtrace_buf.map,
	    BUS_DMASYNC_PREREAD);
	error = sof_stream_prepare(sc, SOF_DTRACE_STREAM, SOF_DTRACE_TAG,
	    &sc->dtrace_buf, sc->dtrace_size, &sc->dtrace_bdl, 0, false);
	if (error != 0) {
		device_printf(sc->dev, "dtrace: stream setup failed (%d)\n",
		    error);
		goto fail;
	}
	sc->dtrace_running = true;
	SOF_UNLOCK(sc);

	memset(&p, 0, sizeof(p));
	p.hdr.size = sizeof(p);
	p.hdr.cmd = SOF_IPC_GLB_TRACE_MSG | SOF_IPC_TRACE_DMA_PARAMS_EXT;
	p.buffer.hdr.size = sizeof(p.buffer);
	/*
	 * cAVS firmware takes the stream tag and the size; it is built
	 * without host page tables, so the address is informational.
	 */
	p.buffer.phy_addr = (uint32_t)sc->dtrace_buf.paddr;
	p.buffer.pages = sc->dtrace_size / PAGE_SIZE;
	p.buffer.size = sc->dtrace_size;
	p.stream_tag = SOF_DTRACE_TAG;
	nanouptime(&ts);
	p.timestamp_ns = (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
	rlen = sizeof(r);
	error = sof_ipc_tx(sc, &p, sizeof(p), &r, &rlen, &fwerr);
	if (error != 0) {
		device_printf(sc->dev, "dtrace: DMA_PARAMS_EXT failed: %d "
		    "(firmware %d)\n", error, fwerr);
		SOF_LOCK(sc);
		goto fail;
	}
	SOF_LOCK(sc);
	if (sc->dtrace_running)
		sof_stream_run(sc, SOF_DTRACE_STREAM);
	SOF_UNLOCK(sc);
	device_printf(sc->dev, "dtrace: %u KB on input stream %d (tag %d), "
	    "/dev/sof%d/trace\n", sc->dtrace_size / 1024, SOF_DTRACE_STREAM,
	    SOF_DTRACE_TAG, device_get_unit(sc->dev));
	return;

fail:
	SOF_LOCK_ASSERT(sc);
	if (sc->dtrace_running) {
		(void)sof_stream_stop(sc, SOF_DTRACE_STREAM);
		sof_stream_release(sc, SOF_DTRACE_STREAM, false);
		sc->dtrace_running = false;
	}
	SOF_UNLOCK(sc);
}

/*
 * Stop the host side of the DMA trace. Called with the lock held, once
 * the DSP is reset or about to be (recovery, reboot, detach): the DSP's
 * channel dies with it. The buffer is kept for the next boot; detach
 * frees it after the DSP is powered down (sof_trace_free()).
 */
void
sof_trace_stop(struct sof_softc *sc)
{
	SOF_LOCK_ASSERT(sc);
	if (!sc->dtrace_running)
		return;
	(void)sof_stream_stop(sc, SOF_DTRACE_STREAM);
	sof_stream_release(sc, SOF_DTRACE_STREAM, false);
	sc->dtrace_running = false;
	wakeup(&sc->dtrace_host_off);
}

void
sof_trace_free(struct sof_softc *sc)
{
	sof_dma_free(&sc->dtrace_bdl);
	sof_dma_free(&sc->dtrace_buf);
}

/*
 * DMA_POSITION: the DSP has copied up to host_offset. Called from the
 * interrupt thread with the lock held.
 */
void
sof_trace_rx(struct sof_softc *sc, const struct sof_ipc_cmd_hdr *hdr)
{
	struct sof_ipc_dma_trace_posn posn;
	uint32_t delta;

	SOF_LOCK_ASSERT(sc);
	if ((hdr->cmd & SOF_CMD_TYPE_MASK) != SOF_IPC_TRACE_DMA_POSITION ||
	    hdr->size < sizeof(posn))
		return;
	sof_mbox_read(sc, sc->dsp_box, &posn, sizeof(posn));
	sc->cnt_trace++;
	if (!sc->dtrace_running || posn.host_offset >= sc->dtrace_size)
		return;
	delta = posn.host_offset >= sc->dtrace_host_off ?
	    posn.host_offset - sc->dtrace_host_off :
	    sc->dtrace_size - sc->dtrace_host_off + posn.host_offset;
	sc->dtrace_written += delta;
	sc->dtrace_host_off = posn.host_offset;
	if (posn.overflow != 0 && posn.overflow != sc->dtrace_overflow &&
	    sc->debug > 0)
		device_printf(sc->dev, "dtrace: the DSP dropped %u bytes\n",
		    posn.overflow);
	sc->dtrace_overflow = posn.overflow;
	wakeup(&sc->dtrace_host_off);
}

static int
sof_trace_open(struct cdev *dev, int oflags __unused, int devtype __unused,
    struct thread *td __unused)
{
	struct sof_softc *sc = dev->si_drv1;
	int error;

	SOF_LOCK(sc);
	if (sc->detaching)
		error = ENXIO;
	else if (sc->dtrace_open)
		error = EBUSY;
	else {
		sc->dtrace_open = true;
		error = 0;
	}
	SOF_UNLOCK(sc);
	return (error);
}

static int
sof_trace_close(struct cdev *dev, int fflag __unused, int devtype __unused,
    struct thread *td __unused)
{
	struct sof_softc *sc = dev->si_drv1;

	SOF_LOCK(sc);
	sc->dtrace_open = false;
	SOF_UNLOCK(sc);
	return (0);
}

/*
 * Read the DMA trace from where the last read stopped, sleeping until the
 * DSP has written more. A reader that falls a whole buffer behind skips to
 * the DSP's position; the bytes lost are counted.
 */
static int
sof_trace_read(struct cdev *dev, struct uio *uio, int ioflag)
{
	struct sof_softc *sc = dev->si_drv1;
	uint8_t *bounce;
	ssize_t resid0;
	size_t n;
	int error;

	bounce = malloc(SOF_TRACE_CHUNK, M_DEVBUF, M_WAITOK);
	resid0 = uio->uio_resid;
	error = 0;
	SOF_LOCK(sc);
	while (uio->uio_resid > 0) {
		if (sc->detaching) {
			error = ENXIO;
			break;
		}
		if (sc->dtrace_written - sc->dtrace_read > sc->dtrace_size) {
			sc->dtrace_lost += sc->dtrace_written -
			    sc->dtrace_read;
			sc->dtrace_read = sc->dtrace_written;
			sc->dtrace_read_off = sc->dtrace_host_off;
		}
		if (sc->dtrace_written == sc->dtrace_read) {
			/* Return what was read; else wait for more. */
			if (uio->uio_resid != resid0)
				break;
			if (ioflag & O_NONBLOCK) {
				error = EWOULDBLOCK;
				break;
			}
			error = msleep(&sc->dtrace_host_off, &sc->mtx, PCATCH,
			    "softrc", hz);
			if (error == EWOULDBLOCK) {
				error = 0;
				continue;
			}
			if (error != 0)
				break;
			continue;
		}
		n = MIN(sc->dtrace_written - sc->dtrace_read,
		    sc->dtrace_size - sc->dtrace_read_off);
		n = MIN(n, SOF_TRACE_CHUNK);
		n = MIN(n, (size_t)uio->uio_resid);
		bus_dmamap_sync(sc->dtrace_buf.tag, sc->dtrace_buf.map,
		    BUS_DMASYNC_POSTREAD);
		memcpy(bounce, (uint8_t *)sc->dtrace_buf.vaddr +
		    sc->dtrace_read_off, n);
		bus_dmamap_sync(sc->dtrace_buf.tag, sc->dtrace_buf.map,
		    BUS_DMASYNC_PREREAD);
		sc->dtrace_read += n;
		sc->dtrace_read_off = (sc->dtrace_read_off + n) %
		    sc->dtrace_size;
		SOF_UNLOCK(sc);
		error = uiomove(bounce, n, uio);
		SOF_LOCK(sc);
		if (error != 0)
			break;
	}
	SOF_UNLOCK(sc);
	free(bounce, M_DEVBUF);
	return (error);
}

/* Read a snapshot of the trace window at the file offset. */
static int
sof_etrace_read(struct cdev *dev, struct uio *uio, int ioflag __unused)
{
	struct sof_softc *sc = dev->si_drv1;
	uint8_t *bounce;
	size_t n;
	off_t off;
	int error;

	bounce = malloc(SOF_TRACE_CHUNK, M_DEVBUF, M_WAITOK);
	error = 0;
	SOF_LOCK(sc);
	while (uio->uio_resid > 0) {
		if (sc->detaching) {
			error = ENXIO;
			break;
		}
		off = uio->uio_offset;
		/* Only while the firmware runs: the window needs core 0. */
		if (sc->fw_state != SOF_FW_READY ||
		    sc->region_size[SOF_IPC_REGION_TRACE] == 0 || off < 0 ||
		    off >= sc->region_size[SOF_IPC_REGION_TRACE])
			break;
		n = MIN(sc->region_size[SOF_IPC_REGION_TRACE] - off,
		    SOF_TRACE_CHUNK);
		n = MIN(n, (size_t)uio->uio_resid);
		n &= ~(size_t)3;
		if (n == 0)
			break;
		sof_mbox_read(sc, sc->region_off[SOF_IPC_REGION_TRACE] + off,
		    bounce, n);
		SOF_UNLOCK(sc);
		error = uiomove(bounce, n, uio);
		SOF_LOCK(sc);
		if (error != 0)
			break;
	}
	SOF_UNLOCK(sc);
	free(bounce, M_DEVBUF);
	return (error);
}

static int
sof_fwver_read(struct cdev *dev, struct uio *uio, int ioflag __unused)
{
	struct sof_softc *sc = dev->si_drv1;
	struct sof_ipc_fw_version v;
	int error;

	SOF_LOCK(sc);
	if (sc->fw_ready.hdr.size == 0) {
		SOF_UNLOCK(sc);
		return (0);
	}
	v = sc->fw_ready.version;
	SOF_UNLOCK(sc);
	if (uio->uio_offset < 0 || uio->uio_offset >= (off_t)sizeof(v))
		return (0);
	error = uiomove((uint8_t *)&v + uio->uio_offset,
	    MIN(sizeof(v) - uio->uio_offset, (size_t)uio->uio_resid), uio);
	return (error);
}
