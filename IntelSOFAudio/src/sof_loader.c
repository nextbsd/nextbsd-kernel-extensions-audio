/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2018-2022 Intel Corporation
 *
 * Authors: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 *	    Ranjani Sridharan <ranjani.sridharan@linux.intel.com>
 *	    Rander Wang <rander.wang@intel.com>
 *          Keyon Jie <yang.jie@linux.intel.com>
 *
 * Modified for NextBSD, 2026: the code-loader boot of the base firmware
 * (hda_dsp_cl_boot_firmware(), hda_cl_prepare(), hda_cl_copy_fw(),
 * hda_cl_trigger() and hda_cl_cleanup() in Linux
 * sound/soc/sof/intel/hda-loader.c), the stream programming it uses
 * (hda_dsp_stream_hw_params(), hda_dsp_stream_reset(),
 * hda_dsp_stream_spib_config() and the BDL setup in hda-stream.c) and the
 * ROM error codes (hda.h), all dual GPL-2.0-only OR BSD-3-Clause and used here under
 * BSD-3-Clause. Rewritten for firmware(9), busdma(9) and bus_space(9).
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
#include <sys/endian.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include <dev/pci/pcivar.h>
#include <dev/sound/pci/hda/hdac_reg.h>

#include "sof_regs.h"
#include "sof_var.h"

/* One BDL entry, as the controller reads it. */
struct sof_bdle {
	uint32_t	addr_l;
	uint32_t	addr_h;
	uint32_t	size;
	uint32_t	ioc;
} __packed;

static void
sof_dma_cb(void *arg, bus_dma_segment_t *segs, int nseg, int error)
{
	bus_addr_t *pa = arg;

	if (error == 0 && nseg == 1)
		*pa = segs[0].ds_addr;
}

int
sof_dma_alloc(struct sof_softc *sc, struct sof_dma *d, bus_size_t size)
{
	bus_addr_t lowaddr;
	int error;

	memset(d, 0, sizeof(*d));
	d->size = roundup2(size, PAGE_SIZE);
	lowaddr = (sc->gcap & HDAC_GCAP_64OK) ? BUS_SPACE_MAXADDR :
	    BUS_SPACE_MAXADDR_32BIT;
	error = bus_dma_tag_create(bus_get_dma_tag(sc->dev), 128, 0, lowaddr,
	    BUS_SPACE_MAXADDR, NULL, NULL, d->size, 1, d->size, 0, NULL, NULL,
	    &d->tag);
	if (error != 0)
		return (error);
	error = bus_dmamem_alloc(d->tag, &d->vaddr,
	    BUS_DMA_NOWAIT | BUS_DMA_ZERO | BUS_DMA_COHERENT, &d->map);
	if (error != 0) {
		bus_dma_tag_destroy(d->tag);
		d->tag = NULL;
		return (error);
	}
	error = bus_dmamap_load(d->tag, d->map, d->vaddr, d->size, sof_dma_cb,
	    &d->paddr, BUS_DMA_NOWAIT);
	if (error != 0 || d->paddr == 0) {
		bus_dmamem_free(d->tag, d->vaddr, d->map);
		bus_dma_tag_destroy(d->tag);
		d->tag = NULL;
		return (error != 0 ? error : ENOMEM);
	}
	return (0);
}

void
sof_dma_free(struct sof_dma *d)
{
	if (d->tag == NULL)
		return;
	bus_dmamap_unload(d->tag, d->map);
	bus_dmamem_free(d->tag, d->vaddr, d->map);
	bus_dma_tag_destroy(d->tag);
	d->tag = NULL;
}

/* Stream descriptor registers, relative to the descriptor. */
#define	SD_CTL		0x00	/* 3 bytes CTL + 1 byte STS, as one dword */
#define	SD_STS		0x03
#define	SD_CBL		0x08
#define	SD_LVI		0x0c
#define	SD_FMT		0x12
#define	SD_BDLPL	0x18
#define	SD_BDLPU	0x1c

#define	SD_CTL_SRST		0x00000001u
#define	SD_CTL_RUN		0x00000002u
#define	SD_CTL_INT_MASK		0x0000001cu	/* IOCE | FEIE | DEIE */
#define	SD_CTL_TAG_SHIFT	20
#define	SD_CTL_TAG_MASK		(0xfu << SD_CTL_TAG_SHIFT)

#define	SOF_CL_STREAM_FORMAT	0x40
#define	SOF_STREAM_RUN_TIMEOUT_US	300
#define	SOF_STREAM_RESET_TIMEOUT_US	300
#define	SOF_BASEFW_TIMEOUT_US	3000000
#define	SOF_BDL_ENTRIES		(PAGE_SIZE / sizeof(struct sof_bdle))

/* SPIB capability: control at +4, per-stream SPIB at +8 + 8 * index. */
#define	SOF_SPIB_SPBFCCTL	0x04
#define	SOF_SPIB_SPIB(i)	(0x08 + 0x08 * (i))

static void
sof_hda_update4(struct sof_softc *sc, bus_size_t off, uint32_t mask,
    uint32_t val)
{
	uint32_t v;

	v = hda_read4(sc, off);
	hda_write4(sc, off, (v & ~mask) | (val & mask));
}

/* Stop the stream DMA and clear its interrupt enables, then its status. */
static int
sof_cl_stream_stop(struct sof_softc *sc, bus_size_t sd)
{
	int error;

	sof_hda_update4(sc, sd + SD_CTL, SD_CTL_RUN | SD_CTL_INT_MASK, 0);
	error = sof_poll(sc, sc->hda_res, sd + SD_CTL, SD_CTL_RUN, 0,
	    SOF_STREAM_RUN_TIMEOUT_US, NULL);
	hda_write1(sc, sd + SD_STS, SOF_HDA_SD_STS_INT_MASK);
	return (error);
}

/* hda_dsp_stream_reset(): pulse SRST and wait for both edges. */
static int
sof_cl_stream_reset(struct sof_softc *sc, bus_size_t sd)
{
	int error;

	sof_hda_update4(sc, sd + SD_CTL, SD_CTL_SRST, SD_CTL_SRST);
	error = sof_poll(sc, sc->hda_res, sd + SD_CTL, SD_CTL_SRST,
	    SD_CTL_SRST, SOF_STREAM_RESET_TIMEOUT_US * 10, NULL);
	if (error != 0)
		return (error);
	sof_hda_update4(sc, sd + SD_CTL, SD_CTL_SRST, 0);
	return (sof_poll(sc, sc->hda_res, sd + SD_CTL, SD_CTL_SRST, 0,
	    SOF_STREAM_RESET_TIMEOUT_US * 10, NULL));
}

/*
 * Program stream `index' with tag `tag' to move `len' bytes of `buf'
 * through the BDL in `bdl' (hda_dsp_stream_hw_params(), and
 * hda_dsp_stream_spib_config() when `spib' is set, as for the code
 * loader). The stream is decoupled: the DSP's DMA drives it.
 */
int
sof_stream_prepare(struct sof_softc *sc, int index, int tag,
    struct sof_dma *buf, bus_size_t len, struct sof_dma *bdl, uint16_t fmt,
    bool spib)
{
	struct sof_bdle *e;
	bus_size_t sd, off, chunk;
	int error, n;

	sd = SOF_HDA_SD_BASE + index * SOF_HDA_SD_SIZE;

	/* Decouple host and link DMA: the DSP consumes this stream. */
	sof_hda_update4(sc, sc->pp_off + SOF_HDA_PP_PPCTL, 1u << index,
	    1u << index);

	error = sof_cl_stream_stop(sc, sd);
	if (error == 0)
		error = sof_cl_stream_reset(sc, sd);
	if (error != 0) {
		device_printf(sc->dev, "code loader: stream %d did not stop "
		    "or reset, SD_CTL 0x%08x\n", index,
		    hda_read4(sc, sd + SD_CTL));
		return (error);
	}
	hda_write4(sc, sd + SD_BDLPL, 0);
	hda_write4(sc, sd + SD_BDLPU, 0);
	error = sof_cl_stream_stop(sc, sd);
	if (error != 0)
		return (error);

	/*
	 * The BDL: page-sized entries over the contiguous buffer, no IOC.
	 * HDA needs at least two entries, which any real image gives.
	 */
	e = bdl->vaddr;
	for (n = 0, off = 0; off < len; n++, off += chunk) {
		if (n == (int)SOF_BDL_ENTRIES)
			return (EFBIG);
		chunk = MIN(len - off, PAGE_SIZE);
		e[n].addr_l = htole32((uint32_t)(buf->paddr + off));
		e[n].addr_h = htole32((uint32_t)((uint64_t)(buf->paddr + off)
		    >> 32));
		e[n].size = htole32((uint32_t)chunk);
		e[n].ioc = 0;
	}
	if (n < 2)
		return (EINVAL);
	bus_dmamap_sync(bdl->tag, bdl->map, BUS_DMASYNC_PREWRITE);
	bus_dmamap_sync(buf->tag, buf->map, BUS_DMASYNC_PREWRITE);

	sof_hda_update4(sc, sd + SD_CTL, SD_CTL_TAG_MASK,
	    (uint32_t)tag << SD_CTL_TAG_SHIFT);
	hda_write4(sc, sd + SD_CBL, (uint32_t)len);
	hda_write2(sc, sd + SD_FMT, fmt);
	hda_write2(sc, sd + SD_LVI, (uint16_t)(n - 1));
	hda_write4(sc, sd + SD_BDLPL, (uint32_t)bdl->paddr);
	hda_write4(sc, sd + SD_BDLPU, (uint32_t)((uint64_t)bdl->paddr >> 32));
	sof_hda_update4(sc, sd + SD_CTL, SD_CTL_INT_MASK, SD_CTL_INT_MASK);

	/* SPIB: the DMA may read exactly `len' bytes. */
	if (spib) {
		sof_hda_update4(sc, sc->spib_off + SOF_SPIB_SPBFCCTL,
		    1u << index, 1u << index);
		hda_write4(sc, sc->spib_off + SOF_SPIB_SPIB(index),
		    (uint32_t)len);
	}
	return (0);
}

/* hda_dsp_stream_trigger(START): the stream's interrupt and RUN. */
void
sof_stream_run(struct sof_softc *sc, int index)
{
	sof_intctl_update(sc, 1u << index, 1u << index);
	sof_hda_update4(sc, SOF_HDA_SD_BASE + index * SOF_HDA_SD_SIZE + SD_CTL,
	    SD_CTL_RUN | SD_CTL_INT_MASK, SD_CTL_RUN | SD_CTL_INT_MASK);
}

/* hda_dsp_stream_trigger(STOP). */
int
sof_stream_stop(struct sof_softc *sc, int index)
{
	int error;

	error = sof_cl_stream_stop(sc,
	    SOF_HDA_SD_BASE + index * SOF_HDA_SD_SIZE);
	sof_intctl_update(sc, 1u << index, 0);
	return (error);
}

/* Release a stream: SPIB off, BDL and control cleared. */
void
sof_stream_release(struct sof_softc *sc, int index, bool spib)
{
	bus_size_t sd;

	sd = SOF_HDA_SD_BASE + index * SOF_HDA_SD_SIZE;
	if (spib) {
		sof_hda_update4(sc, sc->spib_off + SOF_SPIB_SPBFCCTL,
		    1u << index, 0);
		hda_write4(sc, sc->spib_off + SOF_SPIB_SPIB(index), 0);
	}
	hda_write4(sc, sd + SD_BDLPL, 0);
	hda_write4(sc, sd + SD_BDLPU, 0);
	hda_write4(sc, sd + SD_CTL, 0);
}

const char *
sof_rom_error_name(uint32_t err)
{
	switch (err) {
	case 0:			return ("none");
	case 40:		return ("CSE_ERROR");
	case 41:		return ("CSE_WRONG_RESPONSE");
	case 42:		return ("IMR_TO_SMALL");
	case 43:		return ("BASE_FW_NOT_FOUND");
	case 44:		return ("CSE_VALIDATION_FAILED");
	case 45:		return ("IPC_FATAL_ERROR");
	case 46:		return ("L2_CACHE_ERROR");
	case 47:		return ("LOAD_OFFSET_TO_SMALL");
	case 50:		return ("API_PTR_INVALID");
	case 51:		return ("BASEFW_INCOMPAT");
	case 0xbee00000:	return ("UNHANDLED_INTERRUPT");
	case 0xecc00000:	return ("MEMORY_HOLE_ECC");
	case 0xcafe0000:	return ("KERNEL_EXCEPTION");
	case 0xbeef0000:	return ("USER_EXCEPTION");
	case 0xdecaf000:	return ("UNEXPECTED_RESET");
	case 0x4c4c4e55:	return ("NULL_FW_ENTRY");
	default:		return ("unknown");
	}
}

/*
 * Boot the base firmware (hda_dsp_cl_boot_firmware(), cold boot, no IMR):
 * copy the image into a DMA buffer behind an output stream, run the ROM
 * handshake with that stream's tag, start the stream and wait for the ROM
 * to report FW_ENTERED, then stop and release the stream. On success the
 * firmware runs on core 0 and is about to send fw_ready (T5).
 *
 * Called from the boot task, never from attach: firmware(9) may need the
 * kld lock, which kldload holds while attach runs.
 */
int
sof_boot_firmware(struct sof_softc *sc)
{
	const struct firmware *fw;
	struct sof_dma buf, bdl;
	sbintime_t t0;
	ssize_t off;
	size_t len;
	uint32_t err, status;
	int error, i, index, tag, ms;

	memset(&buf, 0, sizeof(buf));
	memset(&bdl, 0, sizeof(bdl));

	fw = firmware_get(sc->fw_name);
	if (fw == NULL) {
		device_printf(sc->dev, "cannot load firmware %s\n",
		    sc->fw_name);
		return (ENOENT);
	}
	/* The extended manifest is for the host; the DSP gets the rest. */
	off = sof_fw_parse_ext_man(sc, fw->data, fw->datasize);
	if (off < 0) {
		firmware_put(fw, FIRMWARE_UNLOAD);
		return (EFTYPE);
	}
	len = fw->datasize - off;
	if (len < 2 * PAGE_SIZE || len > SOF_BDL_ENTRIES * PAGE_SIZE) {
		device_printf(sc->dev, "%s: bad image size %zu\n",
		    sc->fw_name, fw->datasize);
		firmware_put(fw, FIRMWARE_UNLOAD);
		return (EFTYPE);
	}
	error = sof_dma_alloc(sc, &buf, len);
	if (error == 0)
		error = sof_dma_alloc(sc, &bdl, PAGE_SIZE);
	if (error != 0) {
		device_printf(sc->dev, "cannot allocate DMA memory: %d\n",
		    error);
		firmware_put(fw, FIRMWARE_UNLOAD);
		goto out_free;
	}
	memcpy(buf.vaddr, (const uint8_t *)fw->data + off, len);
	sc->fw_size = fw->datasize;
	firmware_put(fw, FIRMWARE_UNLOAD);

	/* The first output stream; output stream tags start at 1. */
	index = HDAC_GCAP_ISS(sc->gcap);
	tag = 1;

	SOF_LOCK(sc);
	if (sc->detaching) {
		error = ENXIO;
		goto out_unlock;
	}
	error = sof_stream_prepare(sc, index, tag, &buf, len, &bdl,
	    SOF_CL_STREAM_FORMAT, true);
	if (error != 0)
		goto out_cleanup;

	t0 = sbinuptime();
	for (i = 0; i < SOF_FW_BOOT_ATTEMPTS; i++) {
		error = sof_dsp_rom_init(sc, tag, &status);
		if (error == 0)
			break;
	}
	if (error != 0) {
		device_printf(sc->dev, "ROM init failed after %d attempts\n",
		    SOF_FW_BOOT_ATTEMPTS);
		goto out_cleanup;
	}

	/* hda_cl_trigger(START), then wait for FW_ENTERED. */
	sof_intctl_update(sc, 1u << index, 1u << index);
	sof_hda_update4(sc, SOF_HDA_SD_BASE + index * SOF_HDA_SD_SIZE + SD_CTL,
	    SD_CTL_RUN | SD_CTL_INT_MASK, SD_CTL_RUN | SD_CTL_INT_MASK);
	error = sof_poll(sc, sc->dsp_res, SOF_DSP_SRAM_ROM_STATUS,
	    SOF_FSR_STATE_MASK, SOF_FSR_STATE_FW_ENTERED,
	    SOF_BASEFW_TIMEOUT_US, &status);
	ms = (int)((sbinuptime() - t0) / SBT_1MS);
	(void)sof_cl_stream_stop(sc,
	    SOF_HDA_SD_BASE + index * SOF_HDA_SD_SIZE);
	sof_intctl_update(sc, 1u << index, 0);

	if (error == 0) {
		device_printf(sc->dev, "loaded %s (%zu bytes), ROM status "
		    "FW_ENTERED after %d ms\n", sc->fw_name, sc->fw_size, ms);
	} else {
		err = dsp_read4(sc, SOF_DSP_SRAM_ROM_ERROR);
		device_printf(sc->dev, "%s (%zu bytes) did not start: ROM "
		    "status 0x%08x (%s, %s, wait %u%s), ROM error 0x%08x (%s) "
		    "after %d ms\n", sc->fw_name, sc->fw_size, status,
		    sof_fsr_module_name(status), sof_fsr_state_name(status),
		    (status & SOF_FSR_WAIT_STATE_MASK) >>
		    SOF_FSR_WAIT_STATE_SHIFT,
		    (status & SOF_FSR_HALTED) ? ", halted" : "", err,
		    sof_rom_error_name(err), ms);
		sof_dsp_ipc_int_enable(sc, false);
		sof_dsp_core_reset_power_down(sc, sc->chip->host_cores_mask);
	}

out_cleanup:
	sof_stream_release(sc, index, true);
out_unlock:
	SOF_UNLOCK(sc);
out_free:
	sof_dma_free(&bdl);
	sof_dma_free(&buf);
	return (error);
}
