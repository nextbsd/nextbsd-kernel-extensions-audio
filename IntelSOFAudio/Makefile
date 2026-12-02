# IntelSOFAudio.kext: sof(4), the Intel HD Audio controller in DSP mode (E39).
#
# Builds snd_sof.ko out of tree against a kernel SDK, as the local kexts of
# nextbsd-kernel-extensions do:
#
#   make SYSDIR=<sdk>/sys KERNBUILDDIR=<sdk>/obj

.PATH: ${.CURDIR}/src

KMOD=	snd_sof
SRCS=	sof_pci.c sof_hda.c sof_loader.c sof_ipc.c sof_debug.c \
	sof_trace.c sof_tplg.c sof_pcm.c sof_tplg_adl_sdw.c sof_tplg_adl_nocodec.c
SRCS+=	device_if.h bus_if.h pci_if.h
CFLAGS+= -I${.CURDIR}/src

.include <bsd.kmod.mk>
