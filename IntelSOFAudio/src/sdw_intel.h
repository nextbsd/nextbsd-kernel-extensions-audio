/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2015-2022 Intel Corporation
 *
 * Modified for NextBSD, 2026: the Intel SoundWire master (E39 T9), the
 * Intel shim and the Cadence MCP register maps and link state, from Linux
 * include/linux/soundwire/sdw_intel.h, drivers/soundwire/intel.h and
 * cadence_master.h/.c (dual GPL-2.0 OR BSD-3-Clause, used here under
 * BSD-3-Clause), rewritten for FreeBSD.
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


#ifndef _SDW_INTEL_H_
#define _SDW_INTEL_H_

#include <sys/_lock.h>
#include <sys/_mutex.h>
#include <sys/_task.h>
#include <sys/taskqueue.h>

#include "sdw.h"

/*
 * BAR4 (the DSP BAR) layout of cAVS 1.8 to 2.5 (CNL to ADL): the shim
 * shared by all links, the ALH, and one Cadence MCP per link.
 */
#define	SDW_SHIM_BASE			0x2c000
#define	SDW_ALH_BASE			0x2c800
#define	SDW_LINK_BASE			0x30000
#define	SDW_LINK_SIZE			0x10000

/* Shim registers, relative to SDW_SHIM_BASE. */
#define	SDW_SHIM_LCAP			0x000
#define	SDW_SHIM_LCAP_LCOUNT_MASK	0x7
#define	SDW_SHIM_LCAP_MLCS		(1u << 8)
#define	SDW_SHIM_LCTL			0x004
#define	SDW_SHIM_LCTL_SPA_SHIFT		0	/* bit per link */
#define	SDW_SHIM_LCTL_CPA_SHIFT		8
#define	SDW_SHIM_SYNC			0x00c
#define	SDW_SHIM_SYNC_SYNCPRD_MASK	0x7fff
#define	SDW_SHIM_SYNC_SYNCCPU		(1u << 15)
#define	SDW_SHIM_SYNC_CMDSYNC_SHIFT	16	/* bit per link */
#define	SDW_SHIM_SYNC_CMDSYNC_MASK	(0xfu << 16)
#define	SDW_SHIM_SYNC_SYNCGO		(1u << 24)
#define	SDW_SHIM_IOCTL(x)		(0x06c + 0x60 * (x))	/* 16 bit */
#define	SDW_SHIM_IOCTL_MIF		(1u << 0)
#define	SDW_SHIM_IOCTL_CO		(1u << 1)
#define	SDW_SHIM_IOCTL_COE		(1u << 2)
#define	SDW_SHIM_IOCTL_DO		(1u << 3)
#define	SDW_SHIM_IOCTL_DOE		(1u << 4)
#define	SDW_SHIM_IOCTL_BKE		(1u << 5)
#define	SDW_SHIM_IOCTL_WPDD		(1u << 6)
#define	SDW_SHIM_CTMCTL(x)		(0x06e + 0x60 * (x))	/* 16 bit */
#define	SDW_SHIM_CTMCTL_DACTQE		(1u << 0)
#define	SDW_SHIM_CTMCTL_DODS		(1u << 1)
#define	SDW_SHIM_CTMCTL_DOAIS_SHIFT	3
#define	SDW_SHIM_CTMCTL_DOAIS_MASK	(0x3u << 3)
#define	SDW_SHIM_WAKEEN			0x190	/* 16 bit */
#define	SDW_SHIM_WAKESTS		0x192	/* 16 bit */

/* The SSP (sync point) rate of the Cadence IP. */
#define	SDW_CADENCE_GSYNC_KHZ		4
#define	SDW_CADENCE_GSYNC_HZ		(SDW_CADENCE_GSYNC_KHZ * 1000)

/* Cadence MCP registers, relative to the link's base. */
#define	CDNS_MCP_CONFIG			0x00
#define	CDNS_MCP_CONFIG_BUS_REL		(1u << 6)
#define	CDNS_IP_MCP_CONFIG		0x00	/* + ip_offset, 0 on cAVS */
#define	CDNS_IP_MCP_CONFIG_MMASTER	(1u << 7)
#define	CDNS_IP_MCP_CONFIG_SNIFFER	(1u << 5)
#define	CDNS_IP_MCP_CONFIG_CMD		(1u << 3)
#define	CDNS_IP_MCP_CONFIG_OP_MASK	0x7
#define	CDNS_IP_MCP_CONFIG_OP_NORMAL	0
#define	CDNS_MCP_CONTROL		0x04
#define	CDNS_MCP_CONTROL_CMD_RST	(1u << 7)
#define	CDNS_MCP_CONTROL_SOFT_RST	(1u << 6)
#define	CDNS_MCP_CONTROL_HW_RST		(1u << 4)
#define	CDNS_MCP_CONTROL_CLK_STOP_CLR	(1u << 2)
#define	CDNS_IP_MCP_CONTROL		0x04
#define	CDNS_IP_MCP_CONTROL_SW_RST	(1u << 5)
#define	CDNS_IP_MCP_CONTROL_CMD_ACCEPT	(1u << 1)
#define	CDNS_MCP_SSPSTAT		0x0c
#define	CDNS_MCP_FRAME_SHAPE		0x10
#define	CDNS_MCP_FRAME_SHAPE_INIT	0x14
#define	CDNS_MCP_FRAME_SHAPE_ROW_SHIFT	3
#define	CDNS_MCP_CONFIG_UPDATE		0x18
#define	CDNS_MCP_CONFIG_UPDATE_BIT	(1u << 0)
#define	CDNS_MCP_PHYCTRL		0x1c
#define	CDNS_MCP_SSP_CTRL0		0x20
#define	CDNS_MCP_SSP_CTRL1		0x28
#define	CDNS_MCP_CLK_CTRL0		0x30
#define	CDNS_MCP_CLK_CTRL1		0x38
#define	CDNS_MCP_CLK_MCLKD_MASK		0xff
#define	CDNS_MCP_STAT			0x40
#define	CDNS_MCP_STAT_CLK_STOP		(1u << 16)
#define	CDNS_MCP_INTSTAT		0x44
#define	CDNS_MCP_INTMASK		0x48
#define	CDNS_MCP_INT_IRQ		(1u << 31)
#define	CDNS_MCP_INT_RESERVED1		0x7ffe0000u
#define	CDNS_MCP_INT_WAKEUP		(1u << 16)
#define	CDNS_MCP_INT_SLAVE_MASK		(0xfu << 12)
#define	CDNS_MCP_INT_DPINT		(1u << 11)
#define	CDNS_MCP_INT_CTRL_CLASH		(1u << 10)
#define	CDNS_MCP_INT_DATA_CLASH		(1u << 9)
#define	CDNS_MCP_INT_PARITY		(1u << 8)
#define	CDNS_MCP_INT_CMD_ERR		(1u << 7)
#define	CDNS_MCP_INT_RESERVED2		0x00000070u
#define	CDNS_MCP_INT_RX_NE		(1u << 3)
#define	CDNS_MCP_INT_RX_WL		(1u << 2)
#define	CDNS_MCP_INT_TXE		(1u << 1)
#define	CDNS_MCP_INT_TXF		(1u << 0)
#define	CDNS_MCP_INT_RESERVED	(CDNS_MCP_INT_RESERVED1 | CDNS_MCP_INT_RESERVED2)
#define	CDNS_MCP_SLAVE_STAT		0x50
#define	CDNS_MCP_SLAVE_INTSTAT0		0x54
#define	CDNS_MCP_SLAVE_INTSTAT1		0x58
#define	CDNS_MCP_SLAVE_INTSTAT_NPRESENT	(1u << 0)
#define	CDNS_MCP_SLAVE_INTSTAT_ATTACHED	(1u << 1)
#define	CDNS_MCP_SLAVE_INTSTAT_ALERT	(1u << 2)
#define	CDNS_MCP_SLAVE_INTSTAT_RESERVED	(1u << 3)
#define	CDNS_MCP_SLAVE_STATUS_BITS	0xfu
#define	CDNS_MCP_SLAVE_STATUS_NUM	4
#define	CDNS_MCP_SLAVE_INTMASK0		0x5c
#define	CDNS_MCP_SLAVE_INTMASK1		0x60
#define	CDNS_MCP_SLAVE_INTMASK0_MASK	0xffffffffu
#define	CDNS_MCP_SLAVE_INTMASK1_MASK	0x0000ffffu
#define	CDNS_MCP_PORT_INTSTAT		0x64
#define	CDNS_MCP_FIFOLEVEL		0x78
#define	CDNS_MCP_FIFOSTAT		0x7c
#define	CDNS_MCP_RX_FIFO_AVAIL		0x3f
#define	CDNS_IP_MCP_CMD_BASE		0x80	/* commands and responses */
#define	CDNS_MCP_CMD_LEN		8
#define	CDNS_MCP_CMD_WORD_LEN		4
#define	CDNS_MCP_CMD_SSP_TAG		(1u << 31)
#define	CDNS_MCP_CMD_COMMAND_SHIFT	28
#define	CDNS_MCP_CMD_DEV_ADDR_SHIFT	24
#define	CDNS_MCP_CMD_REG_ADDR_SHIFT	8
#define	CDNS_MCP_CMD_READ		2
#define	CDNS_MCP_CMD_WRITE		3
#define	CDNS_MCP_RESP_RDATA(r)		(((r) >> 8) & 0xff)
#define	CDNS_MCP_RESP_ACK		(1u << 0)
#define	CDNS_MCP_RESP_NACK		(1u << 1)
#define	CDNS_SCP_RX_FIFOLEVEL		2

/* Data ports and PDIs. */
#define	CDNS_DP_SIZE			128
#define	CDNS_DPN_CONFIG(n, b)		(0x100 + 0x18 * (b) + CDNS_DP_SIZE * (n))
#define	CDNS_DPN_CH_EN(n, b)		(0x104 + 0x18 * (b) + CDNS_DP_SIZE * (n))
#define	CDNS_DPN_SAMPLE_CTRL(n, b)	(0x108 + 0x18 * (b) + CDNS_DP_SIZE * (n))
#define	CDNS_DPN_OFFSET_CTRL(n, b)	(0x10c + 0x18 * (b) + CDNS_DP_SIZE * (n))
#define	CDNS_DPN_HCTRL(n, b)		(0x110 + 0x18 * (b) + CDNS_DP_SIZE * (n))
#define	CDNS_DPN_CONFIG_BPM		(1u << 18)
#define	CDNS_DPN_CONFIG_BGC_SHIFT	16
#define	CDNS_DPN_CONFIG_BGC_MASK	(0x3u << 16)
#define	CDNS_DPN_CONFIG_WL_SHIFT	8
#define	CDNS_DPN_CONFIG_WL_MASK		(0x1fu << 8)
#define	CDNS_DPN_CONFIG_PORT_DAT_SHIFT	2
#define	CDNS_DPN_CONFIG_PORT_DAT_MASK	(0x3u << 2)
#define	CDNS_DPN_CONFIG_PORT_FLOW_MASK	0x3u
#define	CDNS_PORTCTRL(n)		(0x130 + 0x80 * (n))
#define	CDNS_PORTCTRL_TEST_FAILED	(1u << 1)
#define	CDNS_PORTCTRL_DIRN		(1u << 7)
#define	CDNS_PDI_CONFIG(n)		(0x1100 + 16 * (n))
#define	CDNS_PDI_CONFIG_SOFT_RESET	(1u << 24)
#define	CDNS_PDI_CONFIG_CHANNEL_SHIFT	8

/* Shim PCM stream capabilities and channel maps (16 bit). */
#define	SDW_SHIM_PCMSCAP(x)		(0x020 + 0x60 * (x))
#define	SDW_SHIM_PCMSYCHM(x, y)		(0x022 + 0x60 * (x) + 2 * (y))
#define	SDW_SHIM_PCMSYCHC(x, y)		(0x042 + 0x60 * (x) + 2 * (y))
#define	SDW_SHIM_PCMSYCM_HCHN_SHIFT	4
#define	SDW_SHIM_PCMSYCM_STREAM_SHIFT	8
#define	SDW_SHIM_PCMSYCM_DIR		(1u << 15)

/* ALH stream configuration, relative to SDW_ALH_BASE. */
#define	SDW_ALH_STRMZCFG(x)		(4 * (x))
#define	SDW_ALH_STRMZCFG_DMAT_VAL	0x3
#define	SDW_ALH_STRMZCFG_DMAT_MASK	0xffu
#define	SDW_ALH_STRMZCFG_CHN_SHIFT	16
#define	SDW_ALH_STRMZCFG_CHN_MASK	(0xfu << 16)
#define	CDNS_TX_TIMEOUT_MS		500

/* Linux waits this long after starting the bus before checking it. */
#define	SDW_INTEL_DELAYED_ENUMERATION_MS	100
#define	INTEL_MASTER_RESET_ITERATIONS		10

struct sof_softc;

/* One link: the Intel glue and its Cadence MCP (struct sdw_intel). */
struct intelsdw_softc {
	device_t		 dev;
	struct sof_softc	*sof;
	int			 link;
	struct sdw_bus		 bus;
	bus_size_t		 shim;		/* BAR4 offsets */
	bus_size_t		 regs;
	uint32_t		 ip_offset;

	/*
	 * mtx guards the response buffer and the transfer handshake with
	 * the interrupt: the sender sleeps on rx_seq.
	 */
	struct mtx		 mtx;
	uint32_t		 response_buf[CDNS_MCP_CMD_LEN + 2];
	uint32_t		 nresp;
	uint32_t		 rx_seq;
	uint32_t		 msg_count;	/* FIFOLEVEL in force */
	bool			 link_up;
	bool			 interrupt_enabled;
	bool			 started;
	int			 attach_polls;

	uint32_t		 defer_seq;	/* rx_seq at the deferred send */
	struct task		 status_task;
	struct timeout_task	 attach_task;
	struct sysctl_ctx_list	 sysctl_ctx;

	uint64_t		 cnt_intr;
	uint64_t		 cnt_rx_wl;
	uint64_t		 cnt_rx_polled;	/* responses found without an irq */
	uint64_t		 cnt_slave_intr;
	uint64_t		 cnt_parity;
	uint64_t		 cnt_clash;
	uint64_t		 cnt_timeouts;
};

/* sdw_cdns.c: the Cadence MCP. */
uint32_t cdns_readl(struct intelsdw_softc *, bus_size_t);
void	cdns_writel(struct intelsdw_softc *, bus_size_t, uint32_t);
void	cdns_updatel(struct intelsdw_softc *, bus_size_t, uint32_t, uint32_t);
int	sdw_cdns_init(struct intelsdw_softc *);
void	sdw_cdns_config_update(struct intelsdw_softc *);
int	sdw_cdns_config_update_set_wait(struct intelsdw_softc *);
int	sdw_cdns_exit_reset(struct intelsdw_softc *);
int	sdw_cdns_enable_interrupt(struct intelsdw_softc *, bool);
void	sdw_cdns_check_self_clearing_bits(struct intelsdw_softc *,
	    const char *, bool, int);
bool	sdw_cdns_irq(struct intelsdw_softc *);
void	sdw_cdns_status_task(void *, int);
void	sdw_cdns_attach_task(void *, int);
enum sdw_command_response cdns_xfer_msg(struct sdw_bus *, struct sdw_msg *);
uint32_t cdns_read_ping_status(struct sdw_bus *);
int	cdns_xfer_msg_defer(struct sdw_bus *, struct sdw_msg *);
enum sdw_command_response cdns_xfer_defer_wait(struct sdw_bus *,
	    struct sdw_msg *);
int	cdns_bus_conf(struct sdw_bus *, struct sdw_bus_params *);
int	cdns_port_params(struct sdw_bus *, int, const struct sdw_port_params *,
	    int);
int	cdns_transport_params(struct sdw_bus *, int,
	    const struct sdw_transport_params *, int);
int	cdns_port_enable(struct sdw_bus *, int, uint32_t, int);
void	sdw_cdns_config_stream(struct intelsdw_softc *, int, int, int);

/* sdw_intel.c: the master. */
int	intelsdw_startup(struct intelsdw_softc *);
void	intelsdw_shutdown(struct intelsdw_softc *);
void	intelsdw_intr(void *);
int	intelsdw_pdi_configure(struct intelsdw_softc *, int, int, int);
struct sdw_slave *intelsdw_find_slave(struct intelsdw_softc *, uint16_t,
	    uint16_t);

#endif /* _SDW_INTEL_H_ */
