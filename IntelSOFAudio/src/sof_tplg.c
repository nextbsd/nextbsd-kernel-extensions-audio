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

/*
 * Static topologies (E39 T6): replay the generated tables (sof_tplg_*.c)
 * over IPC3 once the firmware runs, and free them again.
 *
 * hw.sof.tplg picks the table ("sdw", the XPS 13 9320's SoundWire layout,
 * or "nocodec", the SSP loopback test fixture of T7). hw.sof.tplg_autoload
 * (default 1) sets up every PCM of it after each fw_ready; the sysctl
 * dev.sof.N.tplg_setup does it by hand.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <sys/rman.h>

#include "sof_regs.h"
#include "sof_var.h"
#include "sof_tplg.h"

static const struct sof_tplg *const sof_tplgs[] = {
	&sof_tplg_adl_rt1316_l12_rt714_l0,
	&sof_tplg_adl_nocodec,
};

const struct sof_tplg *
sof_tplg_find(const char *name)
{
	size_t i;

	for (i = 0; i < nitems(sof_tplgs); i++)
		if (strcmp(sof_tplgs[i]->name, name) == 0)
			return (sof_tplgs[i]);
	return (NULL);
}

static const char *
sof_tplg_dir_name(uint32_t dir)
{
	return (dir == SOF_IPC_STREAM_PLAYBACK ? "playback" : "capture");
}

/*
 * SOF_IPC_PM_CORE_ENABLE (sof_ipc3_set_core_state()): the firmware powers
 * the secondary cores itself on cAVS 2.5; the host only manages core 0.
 */
static int
sof_tplg_cores(struct sof_softc *sc, uint32_t mask)
{
	struct sof_ipc_pm_core_config m;
	struct sof_ipc_reply r;
	size_t rlen;
	int error, fwerr;

	mask |= 1;	/* the primary core is always on */
	if (mask == sc->fw_cores)
		return (0);
	memset(&m, 0, sizeof(m));
	m.hdr.size = sizeof(m);
	m.hdr.cmd = SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_CORE_ENABLE;
	m.enable_mask = mask;
	rlen = sizeof(r);
	error = sof_ipc_tx(sc, &m, sizeof(m), &r, &rlen, &fwerr);
	if (error != 0) {
		device_printf(sc->dev, "tplg: PM_CORE_ENABLE 0x%x failed: "
		    "error %d, firmware %d\n", mask, error, fwerr);
		return (error);
	}
	sc->fw_cores = mask;
	return (0);
}

/* The cores the PCMs that are set up need. */
static uint32_t
sof_tplg_cores_needed(struct sof_softc *sc)
{
	uint32_t i, mask;

	mask = 1;
	for (i = 0; i < sc->tplg->npcms; i++)
		if (sc->tplg_up & (1u << i))
			mask |= sc->tplg->pcms[i].core_mask;
	return (mask);
}

/*
 * Send a list of messages in order. With `stop' the first failure ends the
 * list; without it (freeing) every message is tried. Returns the first
 * error and the index it happened at.
 */
static int
sof_tplg_send(struct sof_softc *sc, const char *tag,
    const struct sof_tplg_msg *list, uint32_t n, bool stop, uint32_t *failed)
{
	struct sof_ipc_reply r;
	char name[48];
	size_t rlen;
	uint32_t i;
	int error, first, fwerr;

	first = 0;
	*failed = n;
	for (i = 0; i < n; i++) {
		rlen = sizeof(r);
		error = sof_ipc_tx(sc, list[i].msg, list[i].msg->size, &r, &rlen,
		    &fwerr);
		if (error != 0)
			device_printf(sc->dev, "tplg: %s %u/%u %s: %s (0x%08x, "
			    "%u bytes) failed: error %d, firmware %d\n", tag,
			    i + 1, n, list[i].what,
			    sof_ipc_cmd_name(list[i].msg->cmd, name, sizeof(name)), list[i].msg->cmd,
			    list[i].msg->size, error, fwerr);
		else if (sc->debug > 0)
			device_printf(sc->dev, "tplg: %s %u/%u %s: %s (0x%08x, "
			    "%u bytes) ok\n", tag, i + 1, n, list[i].what,
			    sof_ipc_cmd_name(list[i].msg->cmd, name, sizeof(name)), list[i].msg->cmd,
			    list[i].msg->size);
		if (error == 0)
			continue;
		if (first == 0) {
			first = error;
			*failed = i;
		}
		if (stop || error == ENXIO || error == ETIMEDOUT)
			break;
	}
	return (first);
}

static int
sof_tplg_pcm_free_locked(struct sof_softc *sc, uint32_t idx)
{
	const struct sof_tplg_pcm *p = &sc->tplg->pcms[idx];
	char tag[64];
	uint32_t failed;
	int error;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if ((sc->tplg_up & (1u << idx)) == 0)
		return (0);
	snprintf(tag, sizeof(tag), "%s %s free", p->name,
	    sof_tplg_dir_name(p->dir));
	error = sof_tplg_send(sc, tag, p->free, p->nfree, false, &failed);
	sc->tplg_up &= ~(1u << idx);
	(void)sof_tplg_cores(sc, sof_tplg_cores_needed(sc));
	if (error == 0)
		device_printf(sc->dev, "tplg %s: %s %s freed (%u messages)\n",
		    sc->tplg->name, p->name, sof_tplg_dir_name(p->dir), p->nfree);
	return (error);
}

static int
sof_tplg_pcm_setup_locked(struct sof_softc *sc, uint32_t idx)
{
	const struct sof_tplg_pcm *p = &sc->tplg->pcms[idx];
	sbintime_t t0;
	char tag[64];
	uint32_t failed, ok;
	int error;

	sx_assert(&sc->pcm_sx, SA_XLOCKED);
	if (sc->tplg_up & (1u << idx))
		return (0);
	error = sof_tplg_cores(sc, sof_tplg_cores_needed(sc) | p->core_mask);
	if (error != 0)
		return (error);
	snprintf(tag, sizeof(tag), "%s %s", p->name, sof_tplg_dir_name(p->dir));
	t0 = sbinuptime();
	error = sof_tplg_send(sc, tag, p->setup, p->nsetup, true, &failed);
	if (error == 0) {
		sc->tplg_up |= 1u << idx;
		device_printf(sc->dev, "tplg %s: %s %s set up: %u messages "
		    "accepted in %ju us (host comp %u, cores 0x%x)\n",
		    sc->tplg->name, p->name, sof_tplg_dir_name(p->dir),
		    p->nsetup, (uintmax_t)((sbinuptime() - t0) / SBT_1US),
		    p->host_comp_id, p->core_mask);
		return (0);
	}
	ok = failed;
	device_printf(sc->dev, "tplg %s: %s %s: message %u (%s) refused after "
	    "%u accepted; freeing\n", sc->tplg->name, p->name,
	    sof_tplg_dir_name(p->dir), failed + 1,
	    failed < p->nsetup ? p->setup[failed].what : "?", ok);
	if (error != ENXIO && error != ETIMEDOUT) {
		/* Free whatever the firmware may hold; errors are expected. */
		sc->tplg_up |= 1u << idx;
		(void)sof_tplg_pcm_free_locked(sc, idx);
	} else
		(void)sof_tplg_cores(sc, sof_tplg_cores_needed(sc));
	return (error);
}

int
sof_tplg_pcm_setup(struct sof_softc *sc, uint32_t idx)
{
	int error;

	if (sc->tplg == NULL || idx >= sc->tplg->npcms)
		return (EINVAL);
	sx_xlock(&sc->pcm_sx);
	error = sof_tplg_pcm_setup_locked(sc, idx);
	sx_xunlock(&sc->pcm_sx);
	return (error);
}

int
sof_tplg_pcm_free(struct sof_softc *sc, uint32_t idx)
{
	int error;

	if (sc->tplg == NULL || idx >= sc->tplg->npcms)
		return (EINVAL);
	sx_xlock(&sc->pcm_sx);
	error = sof_tplg_pcm_free_locked(sc, idx);
	sx_xunlock(&sc->pcm_sx);
	return (error);
}

/* Set up every PCM of the table; the first error is returned. */
int
sof_tplg_setup_all(struct sof_softc *sc)
{
	uint32_t i;
	int error, e;

	if (sc->tplg == NULL)
		return (ENOENT);
	error = 0;
	sx_xlock(&sc->pcm_sx);
	for (i = 0; i < sc->tplg->npcms; i++) {
		e = sof_tplg_pcm_setup_locked(sc, i);
		if (e != 0 && error == 0)
			error = e;
		if (e == ENXIO || e == ETIMEDOUT)
			break;
	}
	sx_xunlock(&sc->pcm_sx);
	return (error);
}

int
sof_tplg_free_all(struct sof_softc *sc)
{
	uint32_t i;
	int error, e;

	if (sc->tplg == NULL)
		return (ENOENT);
	error = 0;
	sx_xlock(&sc->pcm_sx);
	for (i = sc->tplg->npcms; i-- > 0;) {
		e = sof_tplg_pcm_free_locked(sc, i);
		if (e != 0 && error == 0)
			error = e;
	}
	sx_xunlock(&sc->pcm_sx);
	return (error);
}

/*
 * The firmware was (re)booted: nothing is set up in it any more. Called
 * before each boot, then sof_tplg_boot() replays the table if asked to.
 */
void
sof_tplg_reset(struct sof_softc *sc)
{
	sc->tplg_up = 0;
	sc->fw_cores = 1;
}

void
sof_tplg_boot(struct sof_softc *sc)
{
	if (sc->tplg == NULL || !sc->tplg_autoload)
		return;
	(void)sof_tplg_setup_all(sc);
}

/* Write 1: set every PCM up; 0: free them. Reads the set-up mask. */
static int
sof_sysctl_tplg_setup(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	int error, val;

	val = (int)sc->tplg_up;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (sc->detaching)
		return (ENXIO);
	if (val == 0)
		return (sof_tplg_free_all(sc));
	if (val == 1)
		return (sof_tplg_setup_all(sc));
	return (EINVAL);
}

/*
 * The table's widgets, one per line as tools/tplg2c.py --list prints them,
 * with the state of each PCM after them.
 */
static int
sof_sysctl_tplg_widgets(SYSCTL_HANDLER_ARGS)
{
	struct sof_softc *sc = arg1;
	const struct sof_tplg *t = sc->tplg;
	const struct sof_tplg_widget *w;
	struct sbuf sb;
	uint32_t i;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 2048, req);
	if (t == NULL) {
		sbuf_printf(&sb, "no topology");
		goto out;
	}
	sbuf_printf(&sb, "\n# %s: %s (%s)", t->name, t->file, t->source);
	for (i = 0; i < t->nwidgets; i++) {
		w = &t->widgets[i];
		sbuf_printf(&sb, "\n%u %s %s pipeline %u", w->comp_id, w->type,
		    w->name, w->pipeline_id);
	}
	for (i = 0; i < t->npcms; i++)
		sbuf_printf(&sb, "\n# PCM %u %s %s: %s, host comp %u, %u "
		    "messages", t->pcms[i].pcm_id, t->pcms[i].name,
		    sof_tplg_dir_name(t->pcms[i].dir),
		    (sc->tplg_up & (1u << i)) ? "set up" : "not set up",
		    t->pcms[i].host_comp_id, t->pcms[i].nsetup);
out:
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

void
sof_tplg_attach(struct sof_softc *sc)
{
	struct sysctl_oid_list *kids;
	char name[16];

	sx_init(&sc->pcm_sx, "sof pcm");
	strlcpy(name, "sdw", sizeof(name));
	TUNABLE_STR_FETCH("hw.sof.tplg", name, sizeof(name));
	sc->tplg = sof_tplg_find(name);
	if (sc->tplg == NULL && strcmp(name, "none") != 0)
		device_printf(sc->dev, "hw.sof.tplg: no topology \"%s\"\n",
		    name);
	sc->tplg_autoload = 1;
	TUNABLE_INT_FETCH("hw.sof.tplg_autoload", &sc->tplg_autoload);
	sof_tplg_reset(sc);

	kids = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, kids, OID_AUTO, "tplg",
	    CTLFLAG_RD, sc->tplg != NULL ? __DECONST(char *, sc->tplg->name) :
	    "none", 0, "Static topology (hw.sof.tplg)");
	SYSCTL_ADD_INT(&sc->sysctl_ctx, kids, OID_AUTO, "tplg_autoload",
	    CTLFLAG_RW, &sc->tplg_autoload, 0,
	    "Set the topology up after each fw_ready");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "tplg_setup",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_tplg_setup, "I",
	    "Write 1 to set every PCM's pipelines up, 0 to free them; "
	    "reads the mask of PCMs set up");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, kids, OID_AUTO, "tplg_widgets",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    sof_sysctl_tplg_widgets, "A", "The topology's widgets");
}

void
sof_tplg_detach(struct sof_softc *sc)
{
	sx_destroy(&sc->pcm_sx);
}
