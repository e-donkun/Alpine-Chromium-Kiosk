/* 画面の右上に、ネットワーク・電源・時計を重ねて表示する。ブラウザと同じ一般ユーザーの権限で動く
 *   kiosk-status dock  ブラウザのタブの行に重ねる。動画などの全画面表示の間は、ウィンドウマネージャーが下に隠す
 *   kiosk-status over  全画面のブラウザの上に重ねる (MODE=kiosk 用)
 * 表示の上を右クリックで 5 回押すと、設定アプリ (PIN が必要) を開く。ほかのクリックは下のブラウザに通す */
#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <string.h>
#include <stdlib.h>

#define H 32          /* タブの行 (約 40 ピクセル) に収まる高さ */
#define TOP 5
#define RIGHT 8
#define PAD 10
#define ICON 18
#define GAP 6
#define SEP 16
#define CLICKS 5      /* 設定アプリを開く右クリックの回数と、次のクリックまでの時間 (ミリ秒) */
#define CLICK_MS 2000
#define REQ "/run/kiosk-req/settings"   /* session がこのファイルを見て画面を切り替える */
#define LOW 15        /* 電池がこの % 以下なら赤くする */

enum { NET_NONE, NET_NOIP, NET_WIRED, NET_WIFI };
static int net = NET_NONE, bars = 3;                 /* bars: 電波の強さ 0~3 */
static gboolean ac = TRUE, charging; static int bat = -1; /* bat: 残量 %。-1 = 電池なし */
static char *shown; static GtkWidget *win, *area;
static const char *sys = "/sys";                     /* 試験のときだけ差し替える */

static char *rd(const char *dir, const char *f) {
	char *p = g_build_filename(dir, f, NULL), *s = NULL;
	if (g_file_get_contents(p, &s, NULL, NULL)) g_strstrip(s);
	g_free(p); return s;
}
static gboolean is(const char *dir, const char *f, const char *v) { char *s = rd(dir, f); gboolean r = !g_strcmp0(s, v); g_free(s); return r; }
static double num(const char *dir, const char *f) { char *s = rd(dir, f); double r = s && *s ? g_ascii_strtod(s, NULL) : -1; g_free(s); return r; }

/* ---- 電源 ---- */
static void read_power(void) {
	char *base = g_build_filename(sys, "class/power_supply", NULL); const char *n;
	GDir *d = g_dir_open(base, 0, NULL);
	gboolean mains = FALSE, discharging = FALSE; double now = 0, full = 0, cap = 0; int count = 0, exact = 0;
	charging = FALSE;
	while (d && (n = g_dir_read_name(d))) {
		char *p = g_build_filename(base, n, NULL);
		if (is(p, "type", "Mains")) mains |= is(p, "online", "1");
		/* マウスやペンの電池 (scope = Device) は数えない */
		else if (is(p, "type", "Battery") && !is(p, "scope", "Device") && !is(p, "present", "0")) {
			double c = num(p, "capacity"), a = num(p, "energy_now"), b = num(p, "energy_full");
			if (c >= 0) { cap += c; count++; if (a >= 0 && b > 0) { now += a; full += b; exact++; } }
			charging |= is(p, "status", "Charging"); discharging |= is(p, "status", "Discharging");
		}
		g_free(p);
	}
	if (d) g_dir_close(d);
	g_free(base);
	/* 電池が 2 個ある PC では、容量で重み付けする */
	bat = !count ? -1 : CLAMP((int)((exact == count && count > 1 ? now * 100 / full : cap / count) + .5), 0, 100);
	ac = mains || !discharging;
}

/* ---- ネットワーク ---- */
static gboolean is_wifi(const char *dir) {
	char *a = g_build_filename(dir, "phy80211", NULL), *b = g_build_filename(dir, "wireless", NULL);
	gboolean r = g_file_test(a, G_FILE_TEST_EXISTS) || g_file_test(b, G_FILE_TEST_EXISTS);
	g_free(a); g_free(b); return r;
}
static gboolean has_ip(struct ifaddrs *l, const char *n) {
	for (; l; l = l->ifa_next) if (l->ifa_addr && l->ifa_addr->sa_family == AF_INET && !strcmp(l->ifa_name, n)) return TRUE;
	return FALSE;
}
/* 既定の経路に使われている機器 */
static char *route_dev(void) {
	char *s = NULL, *best = NULL; long bm = 0;
	if (!g_file_get_contents("/proc/net/route", &s, NULL, NULL)) return NULL;
	char **l = g_strsplit(s, "\n", -1);
	for (int i = 1; l[i]; i++) {
		char dev[32], dst[16], mask[16]; long m;
		if (sscanf(l[i], "%31s %15s %*s %*s %*s %*s %ld %15s", dev, dst, &m, mask) != 4 || strcmp(dst, "00000000") || strcmp(mask, "00000000")) continue;
		if (!best || m < bm) { g_free(best); best = g_strdup(dev); bm = m; }
	}
	g_strfreev(l); g_free(s); return best;
}
static void signal_done(GObject *o, GAsyncResult *r, gpointer d) {
	(void)d; char *out = NULL, *p;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(o), r, &out, NULL, NULL);
	if (out && (p = strstr(out, "signal:"))) { int v = atoi(p + 7); bars = v >= -60 ? 3 : v >= -70 ? 2 : v >= -80 ? 1 : 0; }
	else bars = 3;
	g_free(out);
}
/* 結果は待たない。待つと、その間の右クリックが止まってしまう */
static void read_signal(const char *dev) {
	GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, "iw", "dev", dev, "link", NULL);
	if (!p) { bars = 3; return; }
	g_subprocess_communicate_utf8_async(p, NULL, NULL, signal_done, NULL); g_object_unref(p);
}
static void read_net(void) {
	char *base = g_build_filename(sys, "class/net", NULL), *def = route_dev(), *pick = NULL; const char *n;
	struct ifaddrs *addrs = NULL; getifaddrs(&addrs);
	GDir *d = g_dir_open(base, 0, NULL); int best = 0; gboolean wifi = FALSE;
	while (d && (n = g_dir_read_name(d))) {
		char *p = g_build_filename(base, n, NULL), *dev = g_build_filename(p, "device", NULL);
		if (g_file_test(dev, G_FILE_TEST_EXISTS) && is(p, "carrier", "1")) {
			int score = !has_ip(addrs, n) ? 1 : g_strcmp0(def, n) ? 2 : 3;
			if (score > best) { best = score; wifi = is_wifi(p); g_free(pick); pick = g_strdup(n); }
		}
		g_free(p); g_free(dev);
	}
	if (d) g_dir_close(d);
	if (addrs) freeifaddrs(addrs);
	net = !best ? NET_NONE : best == 1 ? NET_NOIP : wifi ? NET_WIFI : NET_WIRED;
	if (net == NET_WIFI) read_signal(pick);
	g_free(base); g_free(def); g_free(pick);
}

/* ---- 描画 ---- */
static void ink(cairo_t *c, gboolean bad, double a) { if (bad) cairo_set_source_rgba(c, .75, .11, .11, a); else cairo_set_source_rgba(c, .12, .16, .22, a); }
static void icon_wifi(cairo_t *c, double x, double y) {
	double cx = x + ICON / 2., cy = y + ICON - 3;
	cairo_set_line_width(c, 2); cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
	for (int i = 0; i < 3; i++) { ink(c, FALSE, i < bars ? 1 : .25); cairo_new_path(c); cairo_arc(c, cx, cy, 4.2 * (i + 1), -G_PI * .75, -G_PI * .25); cairo_stroke(c); }
	ink(c, FALSE, 1); cairo_arc(c, cx, cy, 1.6, 0, 2 * G_PI); cairo_fill(c);
}
static void icon_wired(cairo_t *c, double x, double y) {
	ink(c, FALSE, 1); cairo_set_line_width(c, 1.6); cairo_set_line_cap(c, CAIRO_LINE_CAP_BUTT);
	cairo_rectangle(c, x + 5.8, y + 1.8, 6.4, 4.4); cairo_rectangle(c, x + 1.3, y + 11.8, 6, 4.4); cairo_rectangle(c, x + 10.7, y + 11.8, 6, 4.4);
	cairo_move_to(c, x + 9, y + 6.2); cairo_line_to(c, x + 9, y + 9); cairo_move_to(c, x + 4.3, y + 11.8); cairo_line_to(c, x + 4.3, y + 9);
	cairo_line_to(c, x + 13.7, y + 9); cairo_line_to(c, x + 13.7, y + 11.8); cairo_stroke(c);
}
static void icon_nonet(cairo_t *c, double x, double y) {
	ink(c, TRUE, 1); cairo_set_line_width(c, 2); cairo_new_path(c); cairo_arc(c, x + 9, y + 9, 7, 0, 2 * G_PI);
	cairo_move_to(c, x + 4.2, y + 4.2); cairo_line_to(c, x + 13.8, y + 13.8); cairo_stroke(c);
}
static void icon_battery(cairo_t *c, double x, double y) {
	gboolean low = bat <= LOW; ink(c, low, 1); cairo_set_line_width(c, 1.5);
	cairo_rectangle(c, x + .8, y + 4.8, 14, 8.4); cairo_stroke(c); cairo_rectangle(c, x + 15.6, y + 7, 1.8, 4); cairo_fill(c);
	cairo_rectangle(c, x + 2.5, y + 6.5, MAX(1, 10.6 * bat / 100), 5); cairo_fill(c);
}
static void icon_plug(cairo_t *c, double x, double y) {
	ink(c, FALSE, 1); cairo_set_line_width(c, 2); cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(c, x + 6, y + 2); cairo_line_to(c, x + 6, y + 6); cairo_move_to(c, x + 12, y + 2); cairo_line_to(c, x + 12, y + 6);
	cairo_move_to(c, x + 9, y + 13); cairo_line_to(c, x + 9, y + 16.5); cairo_stroke(c);
	cairo_move_to(c, x + 3.5, y + 6); cairo_line_to(c, x + 14.5, y + 6); cairo_line_to(c, x + 14.5, y + 8.5);
	cairo_arc(c, x + 9, y + 8.5, 5.5, 0, G_PI); cairo_close_path(c); cairo_fill(c);
}
/* c = NULL なら幅を測るだけ。text = NULL ならアイコンだけ。戻り値は次の x */
static double item(cairo_t *c, PangoLayout *l, double x, void (*icon)(cairo_t *, double, double), const char *text, gboolean bad) {
	int w, h;
	if (icon) { if (c) icon(c, x, (H - ICON) / 2.); x += ICON; if (!text) return x; x += GAP; }
	pango_layout_set_text(l, text, -1); pango_layout_get_pixel_size(l, &w, &h);
	if (c) { ink(c, bad, 1); cairo_move_to(c, x, (H - h) / 2.); pango_cairo_show_layout(c, l); }
	return x + w;
}
static int paint(cairo_t *c) {
	PangoLayout *l = gtk_widget_create_pango_layout(area, NULL);
	PangoFontDescription *f = pango_font_description_from_string("Noto Sans CJK JP Medium"); pango_font_description_set_absolute_size(f, 14 * PANGO_SCALE);
	pango_layout_set_font_description(l, f); pango_font_description_free(f);
	double x = PAD; char *s;
	switch (net) {
		case NET_WIFI: x = item(c, l, x, icon_wifi, NULL, FALSE); break;
		case NET_WIRED: x = item(c, l, x, icon_wired, NULL, FALSE); break;
		case NET_NOIP: x = item(c, l, x, icon_nonet, "IP なし", TRUE); break;
		default: x = item(c, l, x, icon_nonet, "未接続", TRUE);
	}
	/* 電池のない PC では、電源は出さない */
	if (bat >= 0) {
		s = g_strdup_printf("%s%d%%", !ac ? "" : charging ? "充電中 " : "AC ", bat);
		x = item(c, l, x + SEP, ac ? icon_plug : icon_battery, s, !ac && bat <= LOW); g_free(s);
	}
	GDateTime *t = g_date_time_new_now_local(); s = g_date_time_format(t, "%H:%M");
	x = item(c, l, x + SEP, NULL, s, FALSE); g_free(s); g_date_time_unref(t);
	g_object_unref(l); return (int)ceil(x) + PAD;
}
static gboolean on_draw(GtkWidget *w, cairo_t *c, gpointer d) {
	(void)w; (void)d;
	cairo_set_source_rgb(c, 211 / 255., 227 / 255., 253 / 255.); cairo_paint(c);   /* Chromium のタブの行と同じ色 */
	paint(c); return TRUE;
}
static void place(void) {
	GdkDisplay *d = gdk_display_get_default(); GdkMonitor *m = gdk_display_get_primary_monitor(d); GdkRectangle r;
	if (!m) m = gdk_display_get_monitor(d, 0);
	if (!m) return;
	int w = paint(NULL);
	gdk_monitor_get_geometry(m, &r); gtk_widget_set_size_request(area, w, H); gtk_window_move(GTK_WINDOW(win), r.x + r.width - w - RIGHT, r.y + TOP);
}
static gboolean tick(gpointer d) {
	static int n = 0; (void)d;
	if (n % 3 == 0) read_power();
	if (n % 5 == 0) read_net();
	n++;
	GDateTime *t = g_date_time_new_now_local();
	char *s = g_strdup_printf("%d %d %d %d %d %d:%d", net, bars, ac, charging, bat, g_date_time_get_hour(t), g_date_time_get_minute(t));
	g_date_time_unref(t);
	/* 変わったときだけ描き直す */
	if (g_strcmp0(s, shown)) { g_free(shown); shown = s; place(); gtk_widget_queue_draw(area); } else g_free(s);
	return G_SOURCE_CONTINUE;
}
/* ---- 右クリック ---- */
static gboolean hidden;
static gboolean on_visibility(GtkWidget *w, GdkEventVisibility *e, gpointer d) { (void)w; (void)d; hidden = e->state == GDK_VISIBILITY_FULLY_OBSCURED; return FALSE; }
/* 右ボタンだけを先に受け取る。表示の上なら数え、それ以外はそのままブラウザに渡す */
static GdkFilterReturn on_x(GdkXEvent *xe, GdkEvent *ge, gpointer root) {
	static int count; static Time last;
	XEvent *e = xe; (void)ge;
	if ((e->type != ButtonPress && e->type != ButtonRelease) || e->xbutton.window != (Window)GPOINTER_TO_SIZE(root) || e->xbutton.button != 3) return GDK_FILTER_CONTINUE;
	if (e->type == ButtonRelease) return GDK_FILTER_REMOVE;
	int x, y, w, h; gdk_window_get_origin(gtk_widget_get_window(win), &x, &y); gtk_window_get_size(GTK_WINDOW(win), &w, &h);
	gboolean in = !hidden && e->xbutton.x_root >= x && e->xbutton.x_root < x + w && e->xbutton.y_root >= y && e->xbutton.y_root < y + h;
	XAllowEvents(e->xbutton.display, in ? AsyncPointer : ReplayPointer, e->xbutton.time); XFlush(e->xbutton.display);
	if (!in) { count = 0; return GDK_FILTER_REMOVE; }
	count = count && e->xbutton.time - last <= CLICK_MS ? count + 1 : 1; last = e->xbutton.time;
	if (count >= CLICKS) { count = 0; g_file_set_contents(REQ, "", 0, NULL); }
	return GDK_FILTER_REMOVE;
}
static void grab_right(void) {
	GdkDisplay *d = gdk_display_get_default(); Display *x = GDK_DISPLAY_XDISPLAY(d); Window root = DefaultRootWindow(x);
	gdk_window_add_filter(NULL, on_x, GSIZE_TO_POINTER(root));
	gdk_x11_display_error_trap_push(d);
	XGrabButton(x, 3, AnyModifier, root, False, ButtonPressMask | ButtonReleaseMask, GrabModeSync, GrabModeAsync, None, None);
	gdk_x11_display_error_trap_pop_ignored(d);
}
int main(int argc, char **argv) {
	gtk_init(&argc, &argv);
	gboolean over = argc > 1 && !strcmp(argv[1], "over");
	if (g_getenv("KIOSK_STATUS_SYS")) sys = g_getenv("KIOSK_STATUS_SYS");
	/* 先に出すと、後から起動したウィンドウマネージャーの扱いから外れるので待つ */
	for (int i = 0; i < 100 && !gdk_x11_screen_supports_net_wm_hint(gdk_screen_get_default(), gdk_atom_intern("_NET_WM_WINDOW_TYPE_DOCK", FALSE)); i++) {
		g_usleep(100000); while (gtk_events_pending()) gtk_main_iteration();
	}
	win = gtk_window_new(over ? GTK_WINDOW_POPUP : GTK_WINDOW_TOPLEVEL); area = gtk_drawing_area_new();
	gtk_window_set_type_hint(GTK_WINDOW(win), GDK_WINDOW_TYPE_HINT_DOCK); gtk_window_set_accept_focus(GTK_WINDOW(win), FALSE);
	gtk_window_set_focus_on_map(GTK_WINDOW(win), FALSE); gtk_window_set_resizable(GTK_WINDOW(win), FALSE); gtk_window_set_title(GTK_WINDOW(win), "kiosk-status");
	gtk_container_add(GTK_CONTAINER(win), area); g_signal_connect(area, "draw", G_CALLBACK(on_draw), NULL);
	g_signal_connect(gdk_screen_get_default(), "size-changed", G_CALLBACK(place), NULL); g_signal_connect(gdk_screen_get_default(), "monitors-changed", G_CALLBACK(place), NULL);
	gtk_widget_add_events(win, GDK_VISIBILITY_NOTIFY_MASK); g_signal_connect(win, "visibility-notify-event", G_CALLBACK(on_visibility), NULL);
	tick(NULL);
	/* クリックは下のブラウザに通す */
	cairo_region_t *none = cairo_region_create(); gtk_widget_input_shape_combine_region(win, none); cairo_region_destroy(none);
	gtk_widget_show_all(win); grab_right();
	g_timeout_add_seconds(1, tick, NULL); gtk_main(); return 0;
}
