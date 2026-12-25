/* 起動中の画面。背景を一色で塗り、画像 (PNG) があれば中央に描く。
 *   splash-fb <色 #RRGGBB> <画像>   : カーネルの画面 (/dev/fb0) に描く。起動の最初から使うので静的に作る
 *   splash-x  <色 #RRGGBB> <画像>   : X の背景に描く (-DUSE_X)
 * 画像が画面より大きいときだけ、縦横比を保って縮める */
#include <png.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef USE_X
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#else
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

/* 画面全体の絵を 0xRRGGBB で作る */
static uint32_t *render(int W, int H, const char *color, const char *file) {
	unsigned bg = 0x0078D7, v; char end;
	if (*color == '#') color++;
	if (strlen(color) == 6 && sscanf(color, "%6x%c", &v, &end) == 1) bg = v;
	uint32_t *out = malloc((size_t)W * H * 4);
	if (!out) exit(1);
	for (long i = 0; i < (long)W * H; i++) out[i] = bg;
	png_image p; memset(&p, 0, sizeof p); p.version = PNG_IMAGE_VERSION;
	if (!png_image_begin_read_from_file(&p, file)) return out;
	p.format = PNG_FORMAT_RGBA;
	int w = p.width, h = p.height;
	uint8_t *s = w > 0 && h > 0 && w <= 10000 && h <= 10000 ? malloc((size_t)w * h * 4) : NULL;
	if (!s || !png_image_finish_read(&p, NULL, s, 0, NULL)) { png_image_free(&p); free(s); return out; }
	double k = 1; if (w > W) k = (double)W / w; if (h * k > H) k = (double)H / h;
	int nw = w * k + .5, nh = h * k + .5;
	if (nw < 1) nw = 1; if (nh < 1) nh = 1; if (nw > W) nw = W; if (nh > H) nh = H;
	int x0 = (W - nw) / 2, y0 = (H - nh) / 2;
	for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) {
		/* 元の画像の対応する範囲を平均する。透明な部分は背景の色になる */
		int sx = (long)x * w / nw, ex = (long)(x + 1) * w / nw, sy = (long)y * h / nh, ey = (long)(y + 1) * h / nh;
		if (ex <= sx) ex = sx + 1; if (ey <= sy) ey = sy + 1;
		uint64_t c[3] = {0}, a = 0, n = (uint64_t)(ex - sx) * (ey - sy) * 255;
		for (int j = sy; j < ey; j++) for (int i = sx; i < ex; i++) {
			uint8_t *q = s + ((size_t)j * w + i) * 4; a += q[3];
			for (int t = 0; t < 3; t++) c[t] += (uint64_t)q[t] * q[3];
		}
		uint32_t px = 0;
		for (int t = 0; t < 3; t++) px = px << 8 | (uint32_t)((c[t] + (n - a) * (bg >> (16 - 8 * t) & 255) + n / 2) / n);
		out[(long)(y + y0) * W + x + x0] = px;
	}
	free(s); return out;
}

#ifdef USE_X
int main(int c, char **v) {
	Display *d = XOpenDisplay(NULL); if (!d || c < 3) return 1;
	int n = DefaultScreen(d), W = DisplayWidth(d, n), H = DisplayHeight(d, n), dep = DefaultDepth(d, n);
	if (dep < 24) return 1;
	XImage *i = XCreateImage(d, DefaultVisual(d, n), dep, ZPixmap, 0, (char *)render(W, H, v[1], v[2]), W, H, 32, 0);
	Pixmap p = XCreatePixmap(d, RootWindow(d, n), W, H, dep);
	XPutImage(d, p, DefaultGC(d, n), i, 0, 0, 0, 0, W, H);
	XSetWindowBackgroundPixmap(d, RootWindow(d, n), p); XClearWindow(d, RootWindow(d, n));
	XCloseDisplay(d); return 0;
}
#else
int main(int c, char **v) {
	struct fb_var_screeninfo i; struct fb_fix_screeninfo f;
	int fd = open("/dev/fb0", O_RDWR);
	if (c < 3 || fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &i) || ioctl(fd, FBIOGET_FSCREENINFO, &f)) return 1;
	int B = i.bits_per_pixel / 8; if (B < 2 || B > 4) return 1;
	uint32_t *s = render(i.xres, i.yres, v[1], v[2]);
	size_t len = (size_t)f.line_length * (i.yoffset + i.yres);
	uint8_t *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (m == MAP_FAILED) return 1;
	for (unsigned y = 0; y < i.yres; y++) {
		uint8_t *o = m + (size_t)(y + i.yoffset) * f.line_length + (size_t)i.xoffset * B;
		for (unsigned x = 0; x < i.xres; x++, o += B) {
			uint32_t p = *s++, q = (p >> 16 & 255) >> (8 - i.red.length) << i.red.offset | (p >> 8 & 255) >> (8 - i.green.length) << i.green.offset | (p & 255) >> (8 - i.blue.length) << i.blue.offset;
			memcpy(o, &q, B);
		}
	}
	munmap(m, len); return 0;
}
#endif
