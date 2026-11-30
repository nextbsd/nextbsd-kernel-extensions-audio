# sdwacpi: SoundWire/_DSD/NHLT dump tool (E39 T1).
#
#   make                build ./sdwacpi
#   make check DUMP=dir replay a saved dump (sdwacpi -s dir) and diff it
#                       against tests/data/xps9320/acpi
#
# Works with BSD make and GNU make.

CC?=		cc
CFLAGS?=	-O2 -g
CFLAGS+=	-Wall -Wextra -Wno-unused-parameter -I../../common
PROG=		sdwacpi
SRCS=		sdwacpi.c asl.c acpitab.c ../../common/nhlt.c \
		../../common/sdw_intel_acpi.c
HDRS=		asl.h acpitab.h ../../common/nhlt.h ../../common/sdw_adr.h \
		../../common/sdw_intel_acpi.h
TESTDATA=	../../tests/data/xps9320/acpi

all: ${PROG}

${PROG}: ${SRCS} ${HDRS}
	${CC} ${CFLAGS} -o ${PROG} ${SRCS}

check: ${PROG}
	sh ../../tests/sdwacpi-check.sh ./${PROG} ${TESTDATA} ${DUMP}

clean:
	rm -f ${PROG}

.PHONY: all check clean
