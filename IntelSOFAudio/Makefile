# IntelSOFAudio.kext: sof(4), the Intel HD Audio controller in DSP mode (E39).
#
# Builds snd_sof.ko out of tree against a kernel SDK, as the local kexts of
# nextbsd-kernel-extensions do:
#
#   make SYSDIR=<sdk>/sys KERNBUILDDIR=<sdk>/obj

.PATH: ${.CURDIR}/src ${.CURDIR}/../common

KMOD=	snd_sof
SRCS=	sof_pci.c sof_hda.c sof_loader.c sof_ipc.c sof_debug.c \
	sof_trace.c sof_tplg.c sof_pcm.c sof_tplg_adl_sdw.c sof_tplg_adl_nocodec.c
# SoundWire (E39 T8-T10): the bus core, DisCo from ACPI, the Intel/Cadence
# master and the regmap; common/ is shared with tools/sdwacpi.
SRCS+=	rt1316.c rt714.c sof_machine.c sof_sound.c
SRCS+=	sof_sdw.c sdw_bus.c sdw_acpi.c sdw_cdns.c sdw_intel.c sdw_regmap.c sdw_stream.c \
	sdw_intel_acpi.c
SRCS+=	device_if.h bus_if.h pci_if.h acpi_if.h opt_acpi.h channel_if.h \
	mixer_if.h feeder_if.h opt_snd.h
CFLAGS+= -I${.CURDIR}/src -I${.CURDIR}/../common

.include <bsd.kmod.mk>
