// pitch a.raw rateA b.raw rateB: b's sound against a's (raw 16-bit stereo, as retrorun's --wav writes it):
// its pitch in semitones, from the shift that best lines up their long-term log-frequency spectra; its
// loudness in dB; and how alike the spectra are once lined up (correlation, 1 the same).
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

enum { N = 4096, BINS = 6 * 48 + 24 };

static void fft(double complex* x, int n) {
	for (int i = 1, j = 0; i < n; ++i) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) { double complex t = x[i]; x[i] = x[j]; x[j] = t; }
	}
	for (int len = 2; len <= n; len <<= 1) {
		double complex w = cexp(-2 * M_PI * I / len);
		for (int i = 0; i < n; i += len) {
			double complex u = 1;
			for (int k = 0; k < len / 2; ++k, u *= w) {
				double complex a = x[i + k], b = x[i + k + len / 2] * u;
				x[i + k] = a + b, x[i + k + len / 2] = a - b;
			}
		}
	}
}

static int spectrum(const char* path, double rate, double* out, double* rms) {
	FILE* f = fopen(path, "rb");
	*rms = 0;
	if (!f) return 0;
	fseek(f, 0, SEEK_END);
	long n = ftell(f) / 4;
	rewind(f);
	short* s = malloc(n * 4 + 4);
	n = (long) fread(s, 4, n, f);
	fclose(f);
	double* m = calloc(N / 2 + 1, sizeof(double));
	double complex* x = malloc(sizeof(double complex) * N);
	double sum = 0;
	for (long i = 0; i < n; ++i) { double v = (s[2 * i] + s[2 * i + 1]) / 65536.0; sum += v * v; }
	*rms = sqrt(sum / (n ? n : 1));
	int windows = 0;
	for (long at = 0; at + N <= n; at += N / 2, ++windows) {
		for (int i = 0; i < N; ++i) x[i] = (s[2 * (at + i)] + s[2 * (at + i) + 1]) / 65536.0 * (0.5 - 0.5 * cos(2 * M_PI * i / N));
		fft(x, N);
		for (int i = 0; i <= N / 2; ++i) m[i] += cabs(x[i]);
	}
	for (int b = 0; b < BINS; ++b) {
		double fr = 100 * pow(2, b / 48.0) * N / rate;
		int i = (int) fr;
		double t = fr - i, v = i + 1 <= N / 2 ? m[i] * (1 - t) + m[i + 1] * t : 0;
		out[b] = log(v / (windows ? windows : 1) + 1e-6);
	}
	free(s), free(m), free(x);
	return windows >= 4 && *rms > 1e-4;
}

int main(int argc, char** argv) {
	double a[BINS], b[BINS], ra, rb;
	if (argc < 5) return 2;
	if (!spectrum(argv[1], atof(argv[2]), a, &ra) | !spectrum(argv[3], atof(argv[4]), b, &rb)) {
		printf("silent %.5f %.5f\n", ra, rb);
		return 0;
	}
	double best = -2;
	int bestShift = 0;
	for (int shift = -48; shift <= 48; ++shift) {
		double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
		int k = 0;
		for (int i = 0; i < BINS; ++i) {
			int j = i + shift;
			if (j < 0 || j >= BINS) continue;
			double p = a[j], q = b[i];
			sx += p, sy += q, sxx += p * p, syy += q * q, sxy += p * q, ++k;
		}
		double c = (k * sxy - sx * sy) / sqrt((k * sxx - sx * sx) * (k * syy - sy * sy));
		if (c > best) best = c, bestShift = shift;
	}
	printf("pitch %+.2f loud %+.1f alike %.3f\n", -bestShift / 4.0, 20 * log10(rb / ra), best);
	return 0;
}
