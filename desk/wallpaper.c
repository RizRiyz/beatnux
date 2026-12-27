/* Mainframe's wallpaper (desk/wallpaper.h). */
/* drawing every pixel: speed over size here (the rest of Mainframe is -Os) */
#pragma GCC optimize("O2")
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ui.h"
#include "wallpaper.h"
#include "src/libs/tjpgd/tjpgd.h"
#include "src/libs/lodepng/lodepng.h"

#define W	WALL_W
#define H	WALL_H

static const char *const builtins[] = { "Dots", "Peaks", "Waves", "Glow" };
#define NBUILTIN	(int)(sizeof(builtins) / sizeof(builtins[0]))

const char *wall_get(char *buf, size_t n)
{
	return pref_get("wallpaper", WALL_DEFAULT, buf, n);
}

static int is_picture(const char *name)
{
	const char *dot = strrchr(name, '.');

	return name[0] != '.' && dot &&
	       (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".png"));
}

static int cmp_name(const void *a, const void *b)
{
	return strcasecmp(a, b);
}

int wall_choices(char (*out)[WALL_NAME], int max)
{
	int n = 0, first;
	DIR *d;
	struct dirent *e;

	snprintf(out[n++], WALL_NAME, "none");
	for (int i = 0; i < NBUILTIN && n < max; i++)
		snprintf(out[n++], WALL_NAME, "%s", builtins[i]);
	first = n;
	if ((d = opendir(WALL_DIR))) {
		while ((e = readdir(d)) && n < max)
			if (is_picture(e->d_name) && strlen(e->d_name) < WALL_NAME - 5)
				snprintf(out[n++], WALL_NAME, "pic:%s", e->d_name);
		closedir(d);
	}
	qsort(out + first, n - first, WALL_NAME, cmp_name);
	return n;
}

const char *wall_label(const char *choice)
{
	if (!strcmp(choice, "none"))
		return "None";
	if (!strncmp(choice, "pic:", 4)) {	/* the file's name without .jpg */
		static char name[WALL_NAME];
		snprintf(name, sizeof(name), "%s", choice + 4);
		char *dot = strrchr(name, '.');
		if (dot && dot != name)
			*dot = 0;
		return name;
	}
	return choice;
}

/* ---- colours: floats 0-1, then RGB565 with ordered dithering (no bands) ---- */

struct c3 {
	float r, g, b;
};

static struct c3 col(lv_color_t c)
{
	return (struct c3){ c.red / 255.0f, c.green / 255.0f, c.blue / 255.0f };
}

static struct c3 mix(struct c3 a, struct c3 b, float t)
{
	if (t <= 0)
		return a;
	if (t >= 1)
		return b;
	return (struct c3){ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t };
}

static float clamp01(float v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

static float smooth(float t)
{
	t = clamp01(t);
	return t * t * (3 - 2 * t);
}

/* the accent turned round the colour wheel by deg: a second colour that goes with it */
static struct c3 turn(struct c3 c, float deg)
{
	float mx = fmaxf(c.r, fmaxf(c.g, c.b)), mn = fminf(c.r, fminf(c.g, c.b)), d = mx - mn, h = 0;
	float s = mx > 0 ? d / mx : 0, v = mx;

	if (d > 0)
		h = mx == c.r ? fmodf((c.g - c.b) / d + 6, 6) : mx == c.g ? (c.b - c.r) / d + 2 : (c.r - c.g) / d + 4;
	h = fmodf(h * 60 + deg + 360, 360) / 60;
	float f = h - floorf(h), p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
	switch ((int)h % 6) {
	case 0: return (struct c3){ v, t, p };
	case 1: return (struct c3){ q, v, p };
	case 2: return (struct c3){ p, v, t };
	case 3: return (struct c3){ p, q, v };
	case 4: return (struct c3){ t, p, v };
	default: return (struct c3){ v, p, q };
	}
}

static const uint8_t bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

/* ---- the built-ins: drawn in the theme's colours ---- */

static struct c3 bg, acc, acc2, deep;
static float k;			/* how strong the colours are: less on the light theme */
static int light;

static void colours(void)
{
	bg = col(UI_BG);
	acc = col(UI_ACCENT);
	acc2 = turn(acc, 40);
	light = bg.r + bg.g + bg.b > 1.5f;
	k = light ? 0.75f : 1;
	deep = light ? mix(acc, (struct c3){ 0, 0, 0 }, 0.45f) : mix(bg, (struct c3){ 0, 0, 0 }, 0.55f);
}

/* For each pixel only integers: Beatnux's programs use soft floats, so a float
 * costs tens of cycles.  Colours are 0-65535 a channel, amounts 0-256. */
struct ci {
	int r, g, b;
};

static struct ci ci(struct c3 c)
{
	return (struct ci){ (int)(clamp01(c.r) * 65535), (int)(clamp01(c.g) * 65535), (int)(clamp01(c.b) * 65535) };
}

static inline struct ci imix(struct ci a, struct ci b, int t)
{
	if (t <= 0)
		return a;
	if (t >= 256)
		return b;
	return (struct ci){ a.r + (((b.r - a.r) * t) >> 8), a.g + (((b.g - a.g) * t) >> 8), a.b + (((b.b - a.b) * t) >> 8) };
}

static inline uint16_t i565(struct ci c, int x, int y)
{
	int t = bayer[y & 3][x & 3] * 4096 + 2048;	/* the dither, 0-65535 */
	int r = (c.r * 31 + t) >> 16, g = (c.g * 63 + t) >> 16, b = (c.b * 31 + t) >> 16;

	return (uint16_t)(r << 11 | g << 5 | b);
}

static int amount(float a)	/* a strength 0-1 on this theme, 0-256 */
{
	return (int)(clamp01(a * k) * 256);
}

/* a soft round light: 256 at its middle, 0 from r out */
static inline int glow_at(int x, int y, int cx, int cy, int r2)
{
	int d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);

	if (d2 >= r2)
		return 0;
	int q = 256 - (d2 << 8) / r2;	/* (d2 < r2 <= 320^2: fits 32 bits) */
	return (q * q) >> 8;
}

/* how much of a pixel lies below an edge at e256 (in 1/256 pixels) */
static inline int below(int y, int e256)
{
	int c = y * 256 + 128 - e256;
	return c < 0 ? 0 : c > 256 ? 256 : c;
}

/* mountains far to near, a sky lighter at the horizon and a sun */
static void draw_peaks(uint16_t *out)
{
	static int ridge[3][W];
	static struct ci sky[H];
	struct c3 horizon = mix(bg, acc2, 0.42f * k);
	struct ci sun = ci(mix(acc2, (struct c3){ 1, 1, 1 }, light ? 0.1f : 0.25f)), layer[3];
	const int sx = W * 72 / 100, sy = H * 36 / 100, sr = 20;

	for (int j = 0; j < 3; j++) {
		layer[j] = ci(mix(horizon, deep, 0.38f + 0.3f * j));
		for (int x = 0; x < W; x++) {
			float f = 0.013f + 0.007f * j, p = 1.3f + 2.1f * j;
			float n = 0.55f * sinf(x * f + p) + 0.3f * sinf(x * f * 2.3f + p * 1.7f) + 0.15f * sinf(x * f * 5.1f + p * 0.6f);
			ridge[j][x] = (int)((H * (0.52f + 0.13f * j) - (34 - 7 * j) * n) * 256);
		}
	}
	for (int y = 0; y < H; y++)
		sky[y] = ci(mix(mix(bg, acc, 0.06f * k), horizon, smooth(y / (H * 0.66f))));
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			struct ci c = sky[y];
			if (y * 256 < ridge[0][x] + 256) {	/* the sky shows here */
				int g = glow_at(x, y, sx, sy, 80 * 80), d2 = (x - sx) * (x - sx) + (y - sy) * (y - sy);
				c = imix(c, sun, (g * 77) >> 8);
				if (d2 < (sr + 1) * (sr + 1))
					c = imix(c, sun, (int)(clamp01(sr - sqrtf((float)d2) + 0.5f) * 256));
			}
			for (int j = 0; j < 3; j++)
				c = imix(c, layer[j], below(y, ridge[j][x]));
			out[y * W + x] = i565(c, x, y);
		}
}

/* bands of waves rising from the bottom */
static void draw_waves(uint16_t *out)
{
	static int edge[4][W];
	static struct ci sky[H];
	struct ci band[4], dark = ci(deep);
	int fade[72];

	for (int i = 0; i < 4; i++) {
		band[i] = ci(mix(bg, i & 1 ? acc2 : acc, (0.14f + 0.11f * i) * k));
		for (int x = 0; x < W; x++)
			edge[i][x] = (int)((H * (0.36f + 0.15f * i) + 11 * sinf(x * 0.017f + i * 1.7f) + 6 * sinf(x * 0.043f + i * 0.9f + 1)) * 256);
	}
	for (int d = 0; d < 72; d++)
		fade[d] = (int)(0.35f * smooth(d / 70.0f) * 256);
	for (int y = 0; y < H; y++)
		sky[y] = ci(mix(mix(bg, acc, 0.05f * k), bg, y / (float)H));
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			struct ci c = sky[y];
			for (int i = 0; i < 4; i++) {
				int cov = below(y, edge[i][x]);
				if (cov) {
					int d = (y * 256 - edge[i][x]) >> 8;
					c = imix(c, imix(band[i], dark, fade[d < 0 ? 0 : d > 71 ? 71 : d]), cov);
				}
			}
			out[y * W + x] = i565(c, x, y);
		}
}

/* two soft lights in the corners */
static void draw_glow(uint16_t *out)
{
	struct ci b = ci(bg), a1 = ci(acc), a2 = ci(acc2);
	int s1 = amount(0.75f), s2 = amount(0.55f), r1 = W * 95 / 100, r2 = W * 70 / 100;

	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			struct ci c = imix(b, a1, (glow_at(x, y, W * 8 / 100, H * 105 / 100, r1 * r1) * s1) >> 8);
			c = imix(c, a2, (glow_at(x, y, W * 96 / 100, -H * 8 / 100, r2 * r2) * s2) >> 8);
			out[y * W + x] = i565(c, x, y);
		}
}

/* a grid of dots over a slant of colour */
static void draw_dots(uint16_t *out)
{
	const int step = 14;
	struct ci b = ci(bg), a1 = ci(acc), a2 = ci(acc2);
	int s2 = amount(0.25f), r2 = W * 75 / 100, s1 = amount(0.16f), d0 = amount(0.45f), d1 = amount(0.45f);

	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			int u = x * 256 / W, v = y * 256 / H;	/* 0-256 across, down */
			struct ci c = imix(b, a1, (s1 * (u * 6 + v * 4) / 10) >> 8);
			c = imix(c, a2, (glow_at(x, y, W, H, r2 * r2) * s2) >> 8);
			int dx2 = 2 * (x % step) - step + 1, dy2 = 2 * (y % step) - step + 1;	/* twice the offset */
			int r2x = 2 * 307 + (u * 7 / 5);	/* twice the radius, in 1/256: 1.2-1.9 px */
			int d2 = dx2 * dx2 + dy2 * dy2;
			if (d2 * 65536 < (r2x + 512) * (r2x + 512)) {
				float cov = clamp01((r2x / 256.0f - sqrtf((float)d2)) / 2 + 0.5f);
				c = imix(c, imix(b, a1, d0 + ((d1 * (u + v) / 2) >> 8)), (int)(cov * 256));
			}
			out[y * W + x] = i565(c, x, y);
		}
}

/* ---- pictures: scaled to fill the screen (the middle kept), into the cache ---- */

struct cache_head {
	char magic[4];		/* "BWL1" */
	uint16_t w, h;
	int64_t mtime, size;	/* the picture's, to see it changed */
	char name[WALL_NAME];
};

/* where each picture pixel lands: area averaging when shrinking, the nearest
 * picture pixel when growing (a small picture) */
struct sink {
	unsigned iw, ih;
	float s;		/* screen pixels per picture pixel */
	int *colmap, *rowmap;	/* picture column/row -> screen column/row, -1: cut */
	uint32_t *sum;		/* r, g, b, count for each screen pixel */
	int bgr;		/* the pixels come blue first (LVGL's tjpgd) */
	int bpp;		/* bytes a pixel: 3, or 4 (the 4th, alpha, is not used) */
};

static int sink_open(struct sink *k, unsigned iw, unsigned ih)
{
	float s = fmaxf((float)W / iw, (float)H / ih);
	float ox = (iw * s - W) / 2, oy = (ih * s - H) / 2;

	memset(k, 0, sizeof(*k));
	k->iw = iw;
	k->ih = ih;
	k->bpp = 3;
	k->s = s;
	k->colmap = malloc(iw * sizeof(int));
	k->rowmap = malloc(ih * sizeof(int));
	k->sum = calloc((size_t)W * H * 4, sizeof(uint32_t));
	if (!k->colmap || !k->rowmap || !k->sum)
		return -1;
	for (unsigned x = 0; x < iw; x++) {
		int d = (int)floorf((x + 0.5f) * s - ox);
		k->colmap[x] = d >= 0 && d < W ? d : -1;
	}
	for (unsigned y = 0; y < ih; y++) {
		int d = (int)floorf((y + 0.5f) * s - oy);
		k->rowmap[y] = d >= 0 && d < H ? d : -1;
	}
	return 0;
}

static void sink_close(struct sink *k)
{
	free(k->colmap);
	free(k->rowmap);
	free(k->sum);
}

/* a block of picture pixels, RGB888 */
static void sink_feed(struct sink *k, unsigned x0, unsigned y0, unsigned w, unsigned h, const uint8_t *rgb, size_t stride)
{
	for (unsigned y = 0; y < h; y++) {
		int dy = k->rowmap[y0 + y];
		if (dy < 0)
			continue;
		const uint8_t *p = rgb + y * stride;
		for (unsigned x = 0; x < w; x++, p += k->bpp) {
			int dx = k->colmap[x0 + x];
			if (dx < 0)
				continue;
			uint32_t *s = &k->sum[(dy * W + dx) * 4];
			s[0] += p[k->bgr ? 2 : 0], s[1] += p[1], s[2] += p[k->bgr ? 0 : 2], s[3]++;
		}
	}
}

/* the screen's pixels, RGB888; growing, the empty ones from the nearest filled */
static void sink_result(struct sink *k, uint8_t *out)
{
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			int sx = x, sy = y;
			uint32_t *s = &k->sum[(y * W + x) * 4];
			if (!s[3] && k->s > 1) {	/* the picture pixel this falls in */
				float ox = (k->iw * k->s - W) / 2, oy = (k->ih * k->s - H) / 2;
				unsigned px = (unsigned)((x + 0.5f + ox) / k->s), py = (unsigned)((y + 0.5f + oy) / k->s);
				px = px >= k->iw ? k->iw - 1 : px;
				py = py >= k->ih ? k->ih - 1 : py;
				sx = k->colmap[px];
				sy = k->rowmap[py];
				s = sx >= 0 && sy >= 0 ? &k->sum[(sy * W + sx) * 4] : s;
			}
			uint8_t *o = out + (y * W + x) * 3;
			for (int c = 0; c < 3; c++)
				o[c] = s[3] ? (uint8_t)(s[c] / s[3]) : 0;
		}
}

/* JPEG: tjpgd, block by block (any size, little memory); baseline only */
static size_t jpeg_in(JDEC *jd, uint8_t *buf, size_t n)
{
	FILE *f = jd->device;

	if (!buf)
		return fseek(f, (long)n, SEEK_CUR) ? 0 : n;
	return fread(buf, 1, n, f);
}

static struct sink *jpeg_sink;

static int jpeg_out(JDEC *jd, void *bitmap, JRECT *r)
{
	(void)jd;
	sink_feed(jpeg_sink, r->left, r->top, r->right - r->left + 1, r->bottom - r->top + 1, bitmap,
		  (size_t)(r->right - r->left + 1) * 3);
	return 1;
}

static int load_jpeg(const char *path, uint8_t *out, char *why, size_t n)
{
	FILE *f = fopen(path, "rb");
	void *pool = malloc(16384);
	JDEC jd;
	struct sink k;
	JRESULT r;
	int ret = -1;

	if (!f || !pool) {
		snprintf(why, n, "Cannot open it");
		goto out;
	}
	r = jd_prepare(&jd, jpeg_in, pool, 16384, f);
	if (r != JDR_OK) {
		snprintf(why, n, r == JDR_FMT3 ? "Progressive JPEG: save it as baseline" : "Not a JPEG it can read");
		goto out;
	}
	if (sink_open(&k, jd.width, jd.height)) {
		snprintf(why, n, "Out of memory");
		sink_close(&k);
		goto out;
	}
	k.bgr = 1;
	jpeg_sink = &k;
	r = jd_decomp(&jd, jpeg_out, 0);
	if (r == JDR_OK) {
		sink_result(&k, out);
		ret = 0;
	} else
		snprintf(why, n, "The JPEG is damaged");
	sink_close(&k);
out:
	if (f)
		fclose(f);
	free(pool);
	return ret;
}

/* PNG: lodepng, the whole picture at once (4 bytes a pixel), so not too big */
#define PNG_MAX_PIXELS	(1280u * 800u)

static int load_png(const char *path, uint8_t *out, char *why, size_t n)
{
	unsigned char *data = NULL, *rgb = NULL;
	size_t size = 0;
	unsigned w, h;
	LodePNGState st;
	struct sink k;
	int ret = -1;

	/* (read here: LVGL's lodepng opens files through lv_fs, which has no drives) */
	FILE *f = fopen(path, "rb");
	struct stat fs;
	if (!f || fstat(fileno(f), &fs) || fs.st_size > 16 << 20 || !(data = malloc(fs.st_size ? fs.st_size : 1)) ||
	    fread(data, 1, fs.st_size, f) != (size_t)fs.st_size) {
		snprintf(why, n, "Cannot read it");
		if (f)
			fclose(f);
		free(data);
		return -1;
	}
	fclose(f);
	size = fs.st_size;
	lodepng_state_init(&st);
	if (lodepng_inspect(&w, &h, &st, data, size))
		snprintf(why, n, "Not a PNG it can read");
	else if ((unsigned long long)w * h > PNG_MAX_PIXELS)
		snprintf(why, n, "PNG too big: up to 1280 x 800");
	/* (LVGL's lodepng gives an lv_draw_buf_t: RGBA rows of header.stride bytes) */
	else if (lodepng_decode32(&rgb, &w, &h, data, size) || !rgb)
		snprintf(why, n, "The PNG is damaged");
	else if (sink_open(&k, w, h)) {
		snprintf(why, n, "Out of memory");
		sink_close(&k);
	} else {
		lv_draw_buf_t *b = (lv_draw_buf_t *)rgb;
		k.bpp = 4;
		sink_feed(&k, 0, 0, w, h, b->data, b->header.stride);
		sink_result(&k, out);
		sink_close(&k);
		ret = 0;
	}
	lodepng_state_cleanup(&st);
	if (rgb)
		lv_draw_buf_destroy((lv_draw_buf_t *)rgb);
	free(data);
	return ret;
}

static int picture_path(const char *choice, char *path, size_t n, struct stat *st)
{
	if (strncmp(choice, "pic:", 4) || strchr(choice + 4, '/') || !is_picture(choice + 4))
		return -1;
	snprintf(path, n, "%s/%s", WALL_DIR, choice + 4);
	return stat(path, st) ? -1 : 0;
}

/* the cache holds this picture as it is now: its pixels into out (RGB888) */
static int cache_read(const char *choice, const struct stat *st, uint8_t *out)
{
	struct cache_head hd;
	FILE *f = fopen(WALL_CACHE, "rb");
	int ok;

	if (!f)
		return -1;
	ok = fread(&hd, sizeof(hd), 1, f) == 1 && !memcmp(hd.magic, "BWL1", 4) && hd.w == W && hd.h == H &&
	     hd.mtime == (int64_t)st->st_mtime && hd.size == (int64_t)st->st_size &&
	     !strncmp(hd.name, choice, sizeof(hd.name)) && fread(out, (size_t)W * H * 3, 1, f) == 1;
	fclose(f);
	return ok ? 0 : -1;
}

int wall_prepare(const char *choice, char *why, size_t n)
{
	char path[160];
	struct stat st;
	struct cache_head hd = { .magic = { 'B', 'W', 'L', '1' }, .w = W, .h = H };
	uint8_t *px;
	FILE *f;
	int r;

	if (picture_path(choice, path, sizeof(path), &st)) {
		snprintf(why, n, "The picture is gone");
		return -1;
	}
	px = malloc((size_t)W * H * 3);
	if (!px) {
		snprintf(why, n, "Out of memory");
		return -1;
	}
	if (!cache_read(choice, &st, px)) {
		free(px);
		return 0;
	}
	const char *dot = strrchr(path, '.');
	r = !strcasecmp(dot, ".png") ? load_png(path, px, why, n) : load_jpeg(path, px, why, n);
	if (!r) {
		hd.mtime = st.st_mtime;
		hd.size = st.st_size;
		snprintf(hd.name, sizeof(hd.name), "%s", choice);
		f = fopen(WALL_CACHE ".new", "wb");
		if (!f || fwrite(&hd, sizeof(hd), 1, f) != 1 || fwrite(px, (size_t)W * H * 3, 1, f) != 1 ||
		    fflush(f) || fsync(fileno(f))) {
			snprintf(why, n, "Cannot save it: %s", strerror(errno));
			r = -1;
		}
		if (f)
			fclose(f);
		if (!r)
			rename(WALL_CACHE ".new", WALL_CACHE);
		else
			unlink(WALL_CACHE ".new");
	}
	free(px);
	return r;
}

/* the cached picture, a little darker (or lighter) so the tiles and words stay clear */
static int draw_picture(const char *choice, uint16_t *out)
{
	char path[160], why[64];
	struct stat st;
	uint8_t *px;
	int r = -1;

	if (picture_path(choice, path, sizeof(path), &st))
		return -1;
	if (!(px = malloc((size_t)W * H * 3)))
		return -1;
	if (cache_read(choice, &st, px) && (wall_prepare(choice, why, sizeof(why)) || cache_read(choice, &st, px)))
		goto out;
	struct ci to = light ? ci(bg) : (struct ci){ 0, 0, 0 };
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			const uint8_t *p = px + (y * W + x) * 3;
			struct ci c = { p[0] * 257, p[1] * 257, p[2] * 257 };
			out[y * W + x] = i565(imix(c, to, 77), x, y);	/* 30 % */
		}
	r = 0;
out:
	free(px);
	return r;
}

/* the finished screen, for this choice in these colours: a start just reads it */
#define SCREEN_CACHE	WALL_CACHE ".565"
#define SCREEN_BYTES	((size_t)W * H * 2)

static unsigned rgb(lv_color_t c)
{
	return (unsigned)c.red << 16 | (unsigned)c.green << 8 | c.blue;
}

int wall_render(const char *choice, uint16_t *out)
{
	char key[160], got[160], path[160];
	struct stat st = { 0 };
	FILE *f;
	int r;

	if (!strncmp(choice, "pic:", 4) && picture_path(choice, path, sizeof(path), &st))
		return -1;
	snprintf(key, sizeof(key), "BWS1 %s %06x %06x %lld %lld", choice, rgb(UI_BG), rgb(UI_ACCENT),
		 (long long)st.st_mtime, (long long)st.st_size);
	if ((f = fopen(SCREEN_CACHE, "rb"))) {
		r = fread(got, sizeof(got), 1, f) == 1 && !strncmp(got, key, sizeof(got)) &&
		    fread(out, SCREEN_BYTES, 1, f) == 1;
		fclose(f);
		if (r)
			return 0;
	}
	colours();
	if (!strcmp(choice, "Peaks"))
		draw_peaks(out);
	else if (!strcmp(choice, "Waves"))
		draw_waves(out);
	else if (!strcmp(choice, "Glow"))
		draw_glow(out);
	else if (!strcmp(choice, "Dots"))
		draw_dots(out);
	else if (strncmp(choice, "pic:", 4) || draw_picture(choice, out))
		return -1;
	memset(got, 0, sizeof(got));
	snprintf(got, sizeof(got), "%s", key);
	if ((f = fopen(SCREEN_CACHE ".new", "wb"))) {
		r = fwrite(got, sizeof(got), 1, f) == 1 && fwrite(out, SCREEN_BYTES, 1, f) == 1;
		r = !fclose(f) && r;
		if (r)
			rename(SCREEN_CACHE ".new", SCREEN_CACHE);
		else
			unlink(SCREEN_CACHE ".new");
	}
	return 0;
}
