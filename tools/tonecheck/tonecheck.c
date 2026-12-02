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
 * tonecheck: how well a recording matches a sine tone (E39 T7).
 *
 *   tonecheck [-f freq] [-r rate] [-c channels] [-m min] file
 *
 * The file is raw S32_LE interleaved PCM, as sysctl -b dev.sof.N.pcm_capture
 * writes it. For each channel the tone of the given frequency is fitted by
 * least squares (its amplitude and phase), and the correlation between the
 * recording and that fit is printed: 1.0 is a clean tone, noise or silence
 * brings it towards 0. With -m, the exit status is 1 unless every channel's
 * correlation is at least <min>.
 */

#include <err.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	double freq = 1000.0, rate = 48000.0, min = -1.0;
	double a, b, sx, sxx, w, x, amp, corr, mean;
	int32_t *buf;
	size_t n, cap, frames, i;
	int ch, c, opt, fail;
	FILE *f;

	ch = 2;
	while ((opt = getopt(argc, argv, "c:f:m:r:")) != -1) {
		switch (opt) {
		case 'c':
			ch = atoi(optarg);
			break;
		case 'f':
			freq = atof(optarg);
			break;
		case 'm':
			min = atof(optarg);
			break;
		case 'r':
			rate = atof(optarg);
			break;
		default:
			errx(64, "usage: tonecheck [-f freq] [-r rate] "
			    "[-c channels] [-m min] file");
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 1 || ch < 1)
		errx(64, "usage: tonecheck [-f freq] [-r rate] [-c channels] "
		    "[-m min] file");
	if ((f = fopen(argv[0], "rb")) == NULL)
		err(66, "%s", argv[0]);
	cap = 1 << 20;
	if ((buf = malloc(cap * sizeof(*buf))) == NULL)
		err(71, NULL);
	n = 0;
	while ((i = fread(buf + n, sizeof(*buf), cap - n, f)) > 0) {
		n += i;
		if (n == cap) {
			cap *= 2;
			if ((buf = realloc(buf, cap * sizeof(*buf))) == NULL)
				err(71, NULL);
		}
	}
	fclose(f);
	frames = n / ch;
	/* A whole number of cycles, so sin and cos are orthogonal. */
	frames -= frames % (size_t)(rate / freq);
	if (frames == 0)
		errx(65, "%s: too short", argv[0]);
	printf("%s: %zu frames, %d channels, %.0f Hz tone at %.0f Hz\n",
	    argv[0], frames, ch, freq, rate);

	fail = 0;
	w = 2.0 * M_PI * freq / rate;
	for (c = 0; c < ch; c++) {
		mean = 0;
		for (i = 0; i < frames; i++)
			mean += buf[i * ch + c];
		mean /= frames;
		a = b = sxx = 0;
		for (i = 0; i < frames; i++) {
			x = buf[i * ch + c] - mean;
			a += x * sin(w * i);
			b += x * cos(w * i);
			sxx += x * x;
		}
		/* The fit's energy is (a^2 + b^2) * 2 / N. */
		sx = (a * a + b * b) * 2.0 / frames;
		amp = 2.0 * sqrt(a * a + b * b) / frames;
		corr = sxx > 0 ? sqrt(sx / sxx) : 0;
		printf("channel %d: amplitude %.4f FS (%.1f dBFS), phase %.1f "
		    "deg, rms %.4f FS, correlation %.6f\n", c,
		    amp / 2147483648.0,
		    amp > 0 ? 20 * log10(amp / 2147483648.0) : -999.0,
		    atan2(b, a) * 180 / M_PI,
		    sqrt(sxx / frames) / 2147483648.0, corr);
		if (min >= 0 && corr < min)
			fail = 1;
	}
	free(buf);
	return (fail);
}
