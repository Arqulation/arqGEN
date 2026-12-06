// framecmp dir first last step window: dir/a%05d.ppm (arqGEN) against dir/r%05d.ppm (a reference core).
// Each of ours is matched with the reference's nearest-looking frame within window frames either way (the
// two may boot at different speeds), both shrunk to 64x48 and compared by correlation (blind to the two
// cores' different colour levels). Prints the share of ours that match, the mean unlikeness (0-100), how
// many of ours are black where the reference's aren't, and the frame that matches worst.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 64, H = 48 };
typedef struct { int ok; float px[W * H * 3]; float light; } Frame;

static void load(const char* path, Frame* f) {
	f->ok = 0;
	FILE* in = fopen(path, "rb");
	if (!in) return;
	int w, h, max;
	if (fscanf(in, "P6 %d %d %d", &w, &h, &max) != 3) { fclose(in); return; }
	fgetc(in);
	unsigned char* d = malloc((size_t) w * h * 3);
	if (fread(d, 3, (size_t) w * h, in) != (size_t) w * h) { free(d); fclose(in); return; }
	fclose(in);
	static float sum[W * H * 3];
	static int count[W * H];
	memset(sum, 0, sizeof(sum)), memset(count, 0, sizeof(count));
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) {
			int c = (y * H / h) * W + x * W / w;
			for (int k = 0; k < 3; ++k) sum[c * 3 + k] += d[(y * w + x) * 3 + k];
			count[c]++;
		}
	f->light = 0;
	for (int c = 0; c < W * H; ++c)
		for (int k = 0; k < 3; ++k) f->light += f->px[c * 3 + k] = count[c] ? sum[c * 3 + k] / count[c] : 0;
	f->light /= W * H * 3;
	f->ok = 1;
	free(d);
}

static float diff(const Frame* a, const Frame* b) {
	double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
	int n = W * H * 3;
	for (int i = 0; i < n; ++i) {
		double x = a->px[i], y = b->px[i];
		sa += x, sb += y, saa += x * x, sbb += y * y, sab += x * y;
	}
	double va = saa / n - (sa / n) * (sa / n), vb = sbb / n - (sb / n) * (sb / n);
	if (va < 16 || vb < 16) {
		float d = fabsf((float) (sa / n - sb / n));
		return d / 2.55f > 12 ? d / 2.55f : (va < 16 && vb < 16 ? 0 : 50);
	}
	double c = (sab / n - (sa / n) * (sb / n)) / sqrt(va * vb);
	return (float) (100 * (1 - c) / 2);
}

int main(int argc, char** argv) {
	if (argc < 6) return 2;
	const char* dir = argv[1];
	int first = atoi(argv[2]), last = atoi(argv[3]), step = atoi(argv[4]), window = atoi(argv[5]);
	int n = (last - first) / step + 1;
	Frame* a = malloc(sizeof(Frame) * n);
	Frame* r = malloc(sizeof(Frame) * n);
	char path[4096];
	for (int i = 0; i < n; ++i) {
		snprintf(path, sizeof(path), "%s/a%05d.ppm", dir, first + i * step), load(path, &a[i]);
		snprintf(path, sizeof(path), "%s/r%05d.ppm", dir, first + i * step), load(path, &r[i]);
	}
	int matched = 0, counted = 0, black = 0, worstFrame = -1;
	float total = 0, worst = -1;
	for (int i = 0; i < n; ++i) {
		if (!a[i].ok) continue;
		float best = 1e9;
		int nearBright = 0;
		for (int j = i - window / step; j <= i + window / step; ++j) {
			if (j < 0 || j >= n || !r[j].ok) continue;
			float d = diff(&a[i], &r[j]);
			if (d < best) best = d;
			if (r[j].light > 8) nearBright = 1;
		}
		if (best > 1e8) continue;
		counted++, total += best;
		if (best < 8) matched++;
		if (a[i].light < 2 && nearBright && best >= 8) black++;
		if (best > worst) worst = best, worstFrame = first + i * step;
	}
	if (!counted) { printf("nopicture\n"); return 0; }
	printf("match %.0f%% diff %.1f black %d worst %d\n", 100.0 * matched / counted, total / counted, black, worstFrame);
	return 0;
}
