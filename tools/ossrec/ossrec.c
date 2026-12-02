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
 * ossrec: record S16_LE from an OSS device and print the level of every
 * window (E39 T12/T14 tests): RMS and peak per channel in dBFS, so a noise
 * floor and changes in level can be seen without listening.
 *
 *   ossrec [-d /dev/dsp] [-r rate] [-c channels] [-s seconds]
 *          [-w window_ms] [-o file.raw]
 */

#include <sys/ioctl.h>
#include <sys/soundcard.h>

#include <err.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static double
db(double v)
{
	return (v > 0 ? 20 * log10(v / 32768.0) : -999.0);
}

int
main(int argc, char **argv)
{
	const char *dev = "/dev/dsp", *out = NULL;
	int ch = 2, fd, ofd = -1, opt, rate = 48000, secs = 5, win_ms = 100;
	int fmt = AFMT_S16_LE, c, w, nwin;
	int16_t *buf;
	size_t frames, i, got;
	ssize_t n;
	double sum[8], peak[8], tot[8], minr[8], maxr[8], r;

	while ((opt = getopt(argc, argv, "c:d:o:r:s:w:")) != -1) {
		switch (opt) {
		case 'c': ch = atoi(optarg); break;
		case 'd': dev = optarg; break;
		case 'o': out = optarg; break;
		case 'r': rate = atoi(optarg); break;
		case 's': secs = atoi(optarg); break;
		case 'w': win_ms = atoi(optarg); break;
		default:
			errx(64, "usage: ossrec [-d dev] [-r rate] [-c ch] "
			    "[-s s] [-w ms] [-o file]");
		}
	}
	if (ch < 1 || ch > 8 || win_ms < 10)
		errx(64, "bad arguments");
	if ((fd = open(dev, O_RDONLY)) < 0)
		err(69, "%s", dev);
	if (ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) < 0 ||
	    ioctl(fd, SNDCTL_DSP_CHANNELS, &ch) < 0 ||
	    ioctl(fd, SNDCTL_DSP_SPEED, &rate) < 0)
		err(71, "%s: setting the format", dev);
	if (out != NULL && (ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC,
	    0644)) < 0)
		err(73, "%s", out);
	frames = (size_t)rate * win_ms / 1000;
	if ((buf = malloc(frames * ch * sizeof(*buf))) == NULL)
		err(71, NULL);
	nwin = secs * 1000 / win_ms;
	printf("%s: S16_LE, %d channels, %d Hz, %d windows of %d ms\n", dev,
	    ch, rate, nwin, win_ms);
	for (c = 0; c < ch; c++) {
		tot[c] = 0;
		minr[c] = 1e9;
		maxr[c] = 0;
	}
	for (w = 0; w < nwin; w++) {
		for (got = 0; got < frames * ch * sizeof(*buf); got += n) {
			n = read(fd, (char *)buf + got,
			    frames * ch * sizeof(*buf) - got);
			if (n <= 0)
				err(74, "%s: read", dev);
		}
		if (ofd >= 0 && write(ofd, buf, got) != (ssize_t)got)
			err(74, "%s: write", out);
		for (c = 0; c < ch; c++)
			sum[c] = peak[c] = 0;
		for (i = 0; i < frames; i++)
			for (c = 0; c < ch; c++) {
				r = buf[i * ch + c];
				sum[c] += r * r;
				if (fabs(r) > peak[c])
					peak[c] = fabs(r);
			}
		printf("%6.1f s", (w + 1) * win_ms / 1000.0);
		for (c = 0; c < ch; c++) {
			r = sqrt(sum[c] / frames);
			tot[c] += sum[c];
			if (r < minr[c])
				minr[c] = r;
			if (r > maxr[c])
				maxr[c] = r;
			printf("  ch%d rms %6.1f dBFS peak %6.1f", c, db(r),
			    db(peak[c]));
		}
		printf("\n");
	}
	for (c = 0; c < ch; c++)
		printf("ch%d: rms %.1f dBFS overall, windows from %.1f to %.1f "
		    "dBFS\n", c, db(sqrt(tot[c] / ((double)frames * nwin))),
		    db(minr[c]), db(maxr[c]));
	close(fd);
	return (0);
}
