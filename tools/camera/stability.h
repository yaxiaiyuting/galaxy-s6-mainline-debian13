// SPDX-License-Identifier: GPL-2.0-only
/* Adjacent-frame motion on the GRBG rear preview. No image data leaves the process. */
#ifndef G9209_STABILITY_H
#define G9209_STABILITY_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>

enum { ROI = 96, SEARCH = 9, STEP = 3, BORDER = 12, SIDE = 2 * SEARCH + 1 };
struct roi { uint16_t g[ROI][ROI]; };

/* Both greens share the centre of each 2x2 window. Sample every pixel
 * instead of jumping two pixels between equal-phase Bayer sites.
 */
static int green_roi(struct roi *dst, const uint16_t *raw, int width, int height)
{
	int ox = (width - ROI) / 2, oy = (height - ROI) / 2, clipped = 0;

	for (int y = 0; y < ROI; y++) {
		for (int x = 0; x < ROI; x++) {
			int parity = (ox + oy + x + y) & 1;
			const uint16_t *p = raw + (oy + y) * width + ox + x;
			unsigned a = p[parity], b = p[width + 1 - parity];
			if (a > 1023 || b > 1023)
				return 0;
			if (a >= 1016 || b >= 1016)
				clipped++;
			dst->g[y][x] = (a + b + 1) / 2;
		}
	}
	return clipped * 10 < ROI * ROI;
}

/* Normalized correlation removes constant offsets and global gain. Require
 * a unique interior peak. A repetitive stripe cannot constrain both axes.
 */
static int displacement(const struct roi *a, const struct roi *b, double *dx, double *dy)
{
	double score[SIDE][SIDE], best = -2;
	int bx = 0, by = 0;
	const int count = (ROI - 2 * BORDER) / STEP, n = count * count;
	int64_t sa = 0, aa = 0;

	for (int y = BORDER; y < ROI - BORDER; y += STEP) {
		for (int x = BORDER; x < ROI - BORDER; x += STEP) {
			int av = a->g[y][x];
			sa += av;
			aa += av * av;
		}
	}
	int64_t va = n * aa - sa * sa;
	if (sa < 96 * n || va < 144 * n * n)
		return 0;
	for (int j = 0; j < SIDE; j++) {
		for (int i = 0; i < SIDE; i++) {
			int64_t sb = 0, bb = 0, ab = 0;
			for (int y = BORDER; y < ROI - BORDER; y += STEP) {
				for (int x = BORDER; x < ROI - BORDER; x += STEP) {
					int bv = b->g[y + j - SEARCH][x + i - SEARCH];
					sb += bv;
					bb += bv * bv;
					ab += a->g[y][x] * bv;
				}
			}
			int64_t vb = n * bb - sb * sb;
			double corr = sb < 96 * n || vb < 144 * n * n ? -1 :
				(n * ab - sa * sb) / sqrt((double)va * vb);
			score[j][i] = corr;
			if (corr > best) {
				best = corr;
				bx = i;
				by = j;
			}
		}
	}
	if (!bx || !by || bx == SIDE - 1 || by == SIDE - 1 || best < 0.88)
		return 0;
	for (int j = 0; j < SIDE; j++)
		for (int i = 0; i < SIDE; i++)
			if ((abs(i - bx) > 2 || abs(j - by) > 2) && score[j][i] > best - 0.04)
				return 0;
	/* A tilted target couples the two components. Fit one local 2-D
	 * quadratic instead of interpolating the rows and columns separately.
	 */
	double gx = (score[by][bx + 1] - score[by][bx - 1]) * .5;
	double gy = (score[by + 1][bx] - score[by - 1][bx]) * .5;
	double xx = 2 * best - score[by][bx + 1] - score[by][bx - 1];
	double yy = 2 * best - score[by + 1][bx] - score[by - 1][bx];
	double xy = (score[by + 1][bx - 1] + score[by - 1][bx + 1] -
		     score[by + 1][bx + 1] - score[by - 1][bx - 1]) * .25;
	double det = xx * yy - xy * xy;
	if (det <= 1e-6)
		return 0;
	double sx = (gx * yy - gy * xy) / det, sy = (gy * xx - gx * xy) / det;
	if (fabs(sx) > 1 || fabs(sy) > 1)
		return 0;
	*dx = bx - SEARCH + sx;
	*dy = by - SEARCH + sy;
	return 1;
}

#endif
