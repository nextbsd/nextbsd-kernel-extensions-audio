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
 * ossplay: play raw S16_LE PCM through an OSS device at a given rate and
 * channel count (E39 T14 tests; NextBSD has no audio player in base).
 *
 *   ossplay [-d /dev/dsp] [-r rate] [-c channels] file
 */

#include <sys/ioctl.h>
#include <sys/soundcard.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	const char *dev = "/dev/dsp";
	int ch = 2, fd, in, opt, rate = 48000, fmt = AFMT_S16_LE;
	char buf[8192];
	ssize_t n;

	while ((opt = getopt(argc, argv, "c:d:r:")) != -1) {
		switch (opt) {
		case 'c':
			ch = atoi(optarg);
			break;
		case 'd':
			dev = optarg;
			break;
		case 'r':
			rate = atoi(optarg);
			break;
		default:
			errx(64, "usage: ossplay [-d dev] [-r rate] [-c ch] file");
		}
	}
	if (optind != argc - 1)
		errx(64, "usage: ossplay [-d dev] [-r rate] [-c ch] file");
	if ((in = open(argv[optind], O_RDONLY)) < 0)
		err(66, "%s", argv[optind]);
	if ((fd = open(dev, O_WRONLY)) < 0)
		err(69, "%s", dev);
	if (ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) < 0 ||
	    ioctl(fd, SNDCTL_DSP_CHANNELS, &ch) < 0 ||
	    ioctl(fd, SNDCTL_DSP_SPEED, &rate) < 0)
		err(71, "%s: setting the format", dev);
	fprintf(stderr, "%s: S16_LE, %d channels, %d Hz\n", dev, ch, rate);
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(fd, buf, n) != n)
			err(74, "%s: write", dev);
	(void)ioctl(fd, SNDCTL_DSP_SYNC, NULL);
	close(fd);
	return (0);
}
