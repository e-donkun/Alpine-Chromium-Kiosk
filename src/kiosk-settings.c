/* キオスク設定アプリ (GTK3)。root で、ブラウザが動いていない間だけ起動される。
 * 終了コード: 0 = 変更なし / 10 = 保存 (ブラウザだけ開き直す) / 11 = 保存 (PC を再起動)
 *             12 = 電源を切る / 13 = PC を再起動 / 14 = 保存 (CD/DVD から起動中。ネットワークをつなぎ直す)
 *   kiosk-settings              GUI
 *   kiosk-settings --check-pin  コンソールで PIN を確認 (0 = 一致) */
#include <gtk/gtk.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define CONF "/etc/kiosk/kiosk.conf"
#define PINF "/etc/kiosk/pin"
#define FAILF "/etc/kiosk/run/pinfail"   /* 失敗回数と時刻。再起動するまで有効 */
#define MAX_FAIL 5
#define LOCK_SEC 60
#define UI_TIMEOUT 180                   /* 放置されたら閉じるまでの秒数 */

/* ---------------- PIN ---------------- */
static char *pin_hash(const char *salt, const char *pin) {
	char *h = g_strdup_printf("%s%s", salt, pin);
	for (int i = 0; i < 100000; i++) {
		char *in = g_strconcat(salt, h, NULL);
		g_free(h);
		h = g_compute_checksum_for_string(G_CHECKSUM_SHA256, in, -1);
		g_free(in);
	}
	return h;
}
static char *pin_make(const char *pin) {
	guint8 b[16]; GString *s = g_string_new(NULL);
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0 || read(fd, b, sizeof b) != sizeof b) g_error("urandom");
	close(fd);
	for (guint i = 0; i < sizeof b; i++) g_string_append_printf(s, "%02x", b[i]);
	char *h = pin_hash(s->str, pin), *r = g_strdup_printf("%s:%s\n", s->str, h);
	g_free(h); g_string_free(s, TRUE);
	return r;
}
/* pin ファイルがあるか。壊れていても「ある」とみなし、勝手に初期設定へ戻さない */
static gboolean pin_exists(void) { return g_file_test(PINF, G_FILE_TEST_EXISTS); }
static gboolean pin_ok(const char *pin) {
	char *t = NULL; gboolean ok = FALSE;
	if (!g_file_get_contents(PINF, &t, NULL, NULL)) return FALSE;
	char **p = g_strsplit(g_strstrip(t), ":", 2);
	if (p[0] && p[1] && strlen(p[1]) == 64) {
		char *h = pin_hash(p[0], pin);
		ok = g_ascii_strcasecmp(h, p[1]) == 0;
		g_free(h);
	}
	g_strfreev(p); g_free(t);
	return ok;
}
/* 時刻は途中で補正されるので、起動からの秒数を使う */
static long now(void) { return g_get_monotonic_time() / G_USEC_PER_SEC; }
static void fail_get(int *n, long *t) {
	char *s = NULL; *n = 0; *t = 0;
	if (g_file_get_contents(FAILF, &s, NULL, NULL)) sscanf(s, "%d %ld", n, t);
	g_free(s);
}
static long lock_left(void) {
	int n; long t; fail_get(&n, &t);
	long l = n >= MAX_FAIL ? t + LOCK_SEC - now() : 0;
	return l > 0 ? l : 0;
}
/* 5 回間違えると 60 秒待ち。その後も 1 回間違えるごとに 60 秒待ち */
static gboolean try_pin(const char *pin) {
	int n; long t; fail_get(&n, &t);
	if (lock_left()) return FALSE;
	if (pin_ok(pin)) { unlink(FAILF); return TRUE; }
	char *s = g_strdup_printf("%d %ld", n + 1, now());
	g_file_set_contents(FAILF, s, -1, NULL);
	g_free(s);
	return FALSE;
}
static int check_console(void) {
	char b[64]; struct termios o, n;
	if (!pin_exists()) return 0;
	for (;;) {
		long l = lock_left();
		if (l) { printf("Locked. Wait %ld seconds.\n", l); fflush(stdout); sleep(l); }
		printf("PIN: "); fflush(stdout);
		int tty = tcgetattr(0, &o) == 0;
		if (tty) { n = o; n.c_lflag &= ~ECHO; tcsetattr(0, TCSAFLUSH, &n); }
		char *r = fgets(b, sizeof b, stdin);
		if (tty) tcsetattr(0, TCSAFLUSH, &o);
		putchar('\n');
		if (!r) return 1;
		b[strcspn(b, "\r\n")] = 0;
		if (try_pin(b)) return 0;
		puts("Wrong PIN.");
	}
}

/* ---------------- 設定ファイル ---------------- */
static char *conf_text;
static char *line_value(const char *line, const char *key) {
	while (*line == ' ' || *line == '\t') line++;
	size_t k = strlen(key);
	if (strncmp(line, key, k)) return NULL;
	line += k;
	while (*line == ' ' || *line == '\t') line++;
	if (*line != '=') return NULL;
	line++;
	while (*line == ' ' || *line == '\t') line++;
	char *v = g_strchomp(g_strdup(line)); size_t n = strlen(v);
	if (n >= 2 && v[0] == '"' && v[n-1] == '"') { v[n-1] = 0; memmove(v, v + 1, n - 1); }
	return v;
}
static char *conf_get(const char *key, const char *def) {
	char **l = g_strsplit(conf_text, "\n", -1), *r = NULL;
	for (int i = 0; l[i]; i++) { char *v = line_value(l[i], key); if (v) { g_free(r); r = v; } }
	g_strfreev(l);
	if (!r || !*r) { g_free(r); r = g_strdup(def); }
	return r;
}
/* コメントや並び順を保ったまま値だけ書き換える */
static void conf_set(const char *key, const char *val) {
	gboolean q = *val && (g_str_has_prefix(key, "WIFI_"));
	char *nl = g_strdup_printf(q ? "%s=\"%s\"" : "%s=%s", key, val);
	char **l = g_strsplit(conf_text, "\n", -1); gboolean done = FALSE;
	for (int i = 0; l[i]; i++) {
		char *v = line_value(l[i], key);
		if (v) { g_free(v); g_free(l[i]); l[i] = g_strdup(nl); done = TRUE; }
	}
	char *t = g_strjoinv("\n", l);
	g_free(conf_text);
	conf_text = done ? t : g_strdup_printf("%s%s%s\n", t, g_str_has_suffix(t, "\n") ? "" : "\n", nl);
	if (!done) g_free(t);
	g_strfreev(l); g_free(nl);
}

/* ---------------- 画面 ---------------- */
static GtkWidget *win, *stack, *f_upd, *f_inst;
static gboolean installing;
static int exit_code = 0;
static long last_input;
static char *new_pin_line;      /* 保存待ちの PIN。NULL なら変更なし */
static gboolean first_run;

static void quit(int code) { exit_code = code; gtk_main_quit(); }
static void show_msg(GtkMessageType t, const char *text) {
	GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(win), GTK_DIALOG_MODAL, t, GTK_BUTTONS_NONE, "%s", text);
	gtk_dialog_add_button(GTK_DIALOG(d), "閉じる", GTK_RESPONSE_OK);
	gtk_dialog_run(GTK_DIALOG(d)); gtk_widget_destroy(d);
}
static gboolean ask(const char *text, const char *yes) {
	GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(win), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "%s", text);
	gtk_dialog_add_buttons(GTK_DIALOG(d), "やめる", GTK_RESPONSE_CANCEL, yes, GTK_RESPONSE_OK, NULL);
	int r = gtk_dialog_run(GTK_DIALOG(d)); gtk_widget_destroy(d);
	return r == GTK_RESPONSE_OK;
}
static GtkWidget *label(const char *s, const char *cls) {
	GtkWidget *l = gtk_label_new(s);
	gtk_label_set_xalign(GTK_LABEL(l), 0); gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 46);
	if (cls) gtk_style_context_add_class(gtk_widget_get_style_context(l), cls);
	return l;
}

/* ---- PIN パッド ---- */
typedef enum { PIN_ENTER, PIN_NEW, PIN_CONFIRM } PinMode;
static PinMode pin_mode; static char pin_buf[5], pin_first[5];
static GtkWidget *f_url;
static GtkWidget *pin_title, *pin_dots, *pin_note, *pin_cancel;
static gboolean pin_changing;   /* 設定画面からの PIN 変更か */
static void pin_refresh(void) {
	GString *s = g_string_new(NULL);
	for (int i = 0; i < 4; i++) g_string_append(s, i < (int)strlen(pin_buf) ? "● " : "○ ");
	gtk_label_set_text(GTK_LABEL(pin_dots), g_strchomp(s->str)); g_string_free(s, TRUE);
	gtk_label_set_text(GTK_LABEL(pin_title), pin_mode == PIN_ENTER ? "PIN を入力してください" :
		pin_mode == PIN_NEW ? "新しい 4 ケタの PIN を決めてください" : "確認のため、もう一度入力してください");
}
static void show_form(void) {
	gtk_stack_set_visible_child_name(GTK_STACK(stack), "form");
	gtk_widget_grab_focus(f_url);
}
static void pin_begin(PinMode m, const char *note, gboolean bad) {
	GtkStyleContext *c = gtk_widget_get_style_context(pin_note);
	if (bad) gtk_style_context_add_class(c, "warn"); else gtk_style_context_remove_class(c, "warn");
	pin_mode = m; pin_buf[0] = 0;
	gtk_label_set_text(GTK_LABEL(pin_note), note);
	gtk_widget_set_visible(pin_cancel, !first_run || pin_changing);
	pin_refresh(); gtk_stack_set_visible_child_name(GTK_STACK(stack), "pin");
	gtk_window_set_focus(GTK_WINDOW(win), NULL);
}
static void pin_done(void) {
	char p[5]; strcpy(p, pin_buf);
	if (pin_mode == PIN_ENTER) {
		if (try_pin(p)) { show_form(); return; }
		long l = lock_left();
		char *m = l ? g_strdup_printf("PIN が違います。%ld 秒待ってからやり直してください。", l) : g_strdup("PIN が違います。");
		pin_begin(PIN_ENTER, m, TRUE); g_free(m);
	} else if (pin_mode == PIN_NEW) {
		strcpy(pin_first, p); pin_begin(PIN_CONFIRM, "", FALSE);
	} else if (strcmp(p, pin_first)) {
		pin_begin(PIN_NEW, "2 回の入力が一致しませんでした。最初からやり直してください。", TRUE);
	} else {
		g_free(new_pin_line); new_pin_line = pin_make(p);
		show_form();
		if (pin_changing) show_msg(GTK_MESSAGE_INFO, "新しい PIN は「保存」を押すと有効になります。");
		pin_changing = FALSE;
	}
	memset(pin_buf, 0, sizeof pin_buf);
}
static void pin_key(int c) {
	size_t n = strlen(pin_buf);
	if (pin_mode == PIN_ENTER && lock_left()) {
		char *m = g_strdup_printf("あと %ld 秒待ってください。", lock_left());
		gtk_style_context_add_class(gtk_widget_get_style_context(pin_note), "warn");
		gtk_label_set_text(GTK_LABEL(pin_note), m); g_free(m); return;
	}
	if (c == '\b') { if (n) pin_buf[n-1] = 0; }
	else if (n < 4) { pin_buf[n] = c; pin_buf[n+1] = 0; }
	pin_refresh();
	if (strlen(pin_buf) == 4) {
		while (gtk_events_pending()) gtk_main_iteration();
		if (strlen(pin_buf) == 4) pin_done();
	}
}
static void on_digit(GtkButton *b, gpointer d) { (void)b; pin_key(GPOINTER_TO_INT(d)); }
static void on_pin_cancel(GtkButton *b, gpointer d) {
	(void)b; (void)d;
	if (pin_changing) { pin_changing = FALSE; show_form(); }
	else quit(0);
}
static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer d) {
	(void)w; (void)d;
	if (g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(stack)), "pin")) return FALSE;
	guint k = e->keyval;
	if (k >= GDK_KEY_0 && k <= GDK_KEY_9) pin_key('0' + k - GDK_KEY_0);
	else if (k >= GDK_KEY_KP_0 && k <= GDK_KEY_KP_9) pin_key('0' + k - GDK_KEY_KP_0);
	else if (k == GDK_KEY_BackSpace) pin_key('\b');
	else if (k == GDK_KEY_Escape && gtk_widget_get_visible(pin_cancel)) on_pin_cancel(NULL, NULL);
	return TRUE;
}
static GtkWidget *pin_page(void) {
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14), *g = gtk_grid_new();
	gtk_widget_set_halign(v, GTK_ALIGN_CENTER); gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	pin_title = label("", "title"); pin_dots = label("", "dots"); pin_note = label("", "warn");
	GtkWidget *ls[] = { pin_title, pin_dots, pin_note };
	for (int i = 0; i < 3; i++) { gtk_label_set_xalign(GTK_LABEL(ls[i]), .5); gtk_box_pack_start(GTK_BOX(v), ls[i], 0, 0, 0); }
	gtk_grid_set_row_spacing(GTK_GRID(g), 8); gtk_grid_set_column_spacing(GTK_GRID(g), 8); gtk_widget_set_halign(g, GTK_ALIGN_CENTER);
	const char *k[] = { "1","2","3","4","5","6","7","8","9","","0","消す" };
	for (int i = 0; i < 12; i++) {
		if (!*k[i]) continue;
		GtkWidget *b = gtk_button_new_with_label(k[i]);
		gtk_widget_set_size_request(b, 88, 64); gtk_widget_set_can_focus(b, FALSE);
		gtk_style_context_add_class(gtk_widget_get_style_context(b), "digit");
		g_signal_connect(b, "clicked", G_CALLBACK(on_digit), GINT_TO_POINTER(i == 11 ? '\b' : *k[i]));
		gtk_grid_attach(GTK_GRID(g), b, i % 3, i / 3, 1, 1);
	}
	gtk_box_pack_start(GTK_BOX(v), g, 0, 0, 0);
	pin_cancel = gtk_button_new_with_label("やめる"); gtk_widget_set_can_focus(pin_cancel, FALSE);
	gtk_widget_set_no_show_all(pin_cancel, TRUE);
	gtk_widget_set_halign(pin_cancel, GTK_ALIGN_CENTER);
	g_signal_connect(pin_cancel, "clicked", G_CALLBACK(on_pin_cancel), NULL);
	gtk_box_pack_start(GTK_BOX(v), pin_cancel, 0, 0, 0);
	return v;
}

/* ---- 設定フォーム ---- */
static GtkWidget *f_mode, *f_bar, *f_allow, *f_idle, *f_off, *f_kb, *f_rtc, *f_static, *f_ip, *f_gw, *f_dns,
	*f_wifi, *f_ssid, *f_pass, *f_scan, *f_scanmsg, *f_proxy, *f_save;
static int row;
static void add(GtkWidget *g, const char *name, GtkWidget *w, const char *hint) {
	gtk_grid_attach(GTK_GRID(g), label(name, NULL), 0, row, 1, 1);
	gtk_widget_set_hexpand(w, TRUE); gtk_grid_attach(GTK_GRID(g), w, 1, row++, 1, 1);
	if (hint) gtk_grid_attach(GTK_GRID(g), label(hint, "hint"), 1, row++, 1, 1);
}
static GtkWidget *entry(const char *key, const char *ph) {
	GtkWidget *e = gtk_entry_new(); char *v = conf_get(key, "");
	gtk_entry_set_text(GTK_ENTRY(e), v); g_free(v);
	if (ph) gtk_entry_set_placeholder_text(GTK_ENTRY(e), ph);
	return e;
}
static GtkWidget *combo(const char *key, const char *def, const char *const *ids) {
	GtkWidget *c = gtk_combo_box_text_new(); char *v = conf_get(key, def);
	for (int i = 0; ids[i]; i += 2) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), ids[i], ids[i+1]);
	if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(c), v)) gtk_combo_box_set_active(GTK_COMBO_BOX(c), 0);
	g_free(v); return c;
}
static GtkWidget *spin(const char *key, const char *def) {
	GtkWidget *s = gtk_spin_button_new_with_range(0, 1440, 1); char *v = conf_get(key, def);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(s), atoi(v)); g_free(v);
	gtk_widget_set_halign(s, GTK_ALIGN_START); return s;
}
static GtkWidget *page(GtkWidget *nb, const char *title) {
	GtkWidget *g = gtk_grid_new(), *sw = gtk_scrolled_window_new(NULL, NULL);
	gtk_grid_set_row_spacing(GTK_GRID(g), 8); gtk_grid_set_column_spacing(GTK_GRID(g), 20);
	gtk_container_set_border_width(GTK_CONTAINER(g), 22);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(sw), g);
	gtk_notebook_append_page(GTK_NOTEBOOK(nb), sw, gtk_label_new(title)); row = 0;
	return g;
}
static void sync_net(void) {
	gboolean s = !g_strcmp0(gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_static)), "static");
	gboolean w = gtk_switch_get_active(GTK_SWITCH(f_wifi));
	gtk_widget_set_sensitive(f_ip, s); gtk_widget_set_sensitive(f_gw, s); gtk_widget_set_sensitive(f_dns, s);
	gtk_widget_set_sensitive(f_ssid, w); gtk_widget_set_sensitive(f_pass, w); gtk_widget_set_sensitive(f_scan, w);
}
static void scan_done(GObject *o, GAsyncResult *r, gpointer d) {
	(void)d; char *out = NULL; int n = 0;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(o), r, &out, NULL, NULL);
	GtkWidget *e = gtk_bin_get_child(GTK_BIN(f_ssid)); char *cur = g_strdup(gtk_entry_get_text(GTK_ENTRY(e)));
	gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(f_ssid));
	char **l = g_strsplit(out ? out : "", "\n", -1);
	for (int i = 0; l[i]; i++) if (*l[i]) { gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(f_ssid), l[i]); n++; }
	g_strfreev(l); g_free(out);
	gtk_entry_set_text(GTK_ENTRY(e), cur); g_free(cur);
	int ok = g_subprocess_get_if_exited(G_SUBPROCESS(o)) ? g_subprocess_get_exit_status(G_SUBPROCESS(o)) : 1;
	char *m = ok == 2 ? g_strdup("Wi-Fi の機器が見つかりません。") : ok == 3 ? g_strdup("起動用の USB メモリを挿してから検索してください。") :
		n ? g_strdup_printf("%d 件見つかりました。右の ▼ から選べます。", n) : g_strdup("電波が見つかりませんでした。");
	gtk_label_set_text(GTK_LABEL(f_scanmsg), m); g_free(m);
	if (n) gtk_combo_box_popup(GTK_COMBO_BOX(f_ssid));
	sync_net();
}
static void on_scan(GtkButton *b, gpointer d) {
	(void)b; (void)d;
	GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL, "/opt/kiosk/wifi-scan", NULL);
	if (!p) return;
	gtk_label_set_text(GTK_LABEL(f_scanmsg), "検索しています…(初回は少し時間がかかります)");
	gtk_widget_set_sensitive(f_scan, FALSE);
	g_subprocess_communicate_utf8_async(p, NULL, NULL, scan_done, NULL); g_object_unref(p);
}
static void on_show(GtkToggleButton *t, gpointer d) { (void)d; gtk_entry_set_visibility(GTK_ENTRY(f_pass), gtk_toggle_button_get_active(t)); }
static void on_change_pin(GtkButton *b, gpointer d) { (void)b; (void)d; pin_changing = TRUE; pin_begin(PIN_NEW, "", FALSE); }
static void on_power(GtkButton *b, gpointer d) {
	(void)b; gboolean off = GPOINTER_TO_INT(d) == 12;
	if (ask(off ? "保存していない変更は失われます。電源を切りますか?" : "保存していない変更は失われます。PC を再起動しますか?", off ? "電源を切る" : "再起動する")) quit(GPOINTER_TO_INT(d));
}
static void on_cancel(GtkButton *b, gpointer d) { (void)b; (void)d; quit(0); }

static gboolean ip_ok(const char *s) { struct in_addr a; return inet_pton(AF_INET, s, &a) == 1; }
/* 値を集めて検査。問題があれば説明文を返す。reboot = PC の再起動が必要な変更があった */
static const char *collect(gboolean *reboot) {
	#define TXT(w) g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(w))))
	char *url = TXT(f_url), *allow = TXT(f_allow), *ip = TXT(f_ip), *gw = TXT(f_gw), *dns = TXT(f_dns), *proxy = TXT(f_proxy);
	const char *ssid = gtk_entry_get_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(f_ssid)))), *pass = gtk_entry_get_text(GTK_ENTRY(f_pass));
	if (!*url) return "最初に開くページの URL を入力してください。";
	if (!strstr(url, "://")) url = g_strconcat("https://", url, NULL);
	if ((!g_str_has_prefix(url, "http://") && !g_str_has_prefix(url, "https://")) || strpbrk(url, " \t\"")) return "URL は http:// か https:// で始まる形で入力してください。";
	if (!g_strcmp0(gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_static)), "static")) {
		char **p = g_strsplit(ip, "/", 2); int len = p[0] && p[1] ? atoi(p[1]) : 24;
		if (!p[0] || !ip_ok(p[0]) || len < 1 || len > 30) return "IP アドレスは 192.168.1.50/24 の形で入力してください。";
		ip = g_strdup_printf("%s/%d", p[0], len);
		if (*gw && !ip_ok(gw)) return "ゲートウェイの形が正しくありません。";
		char **d = g_strsplit_set(dns, " ,", -1);
		for (int i = 0; d[i]; i++) if (*d[i] && !ip_ok(d[i])) return "DNS サーバーの形が正しくありません。";
	} else ip = gw = dns = "";
	if (gtk_switch_get_active(GTK_SWITCH(f_wifi))) {
		if (!*ssid || strlen(ssid) > 32) return "Wi-Fi のネットワーク名 (SSID) を入力してください。";
		if (*pass && (strlen(pass) < 8 || strlen(pass) > 63)) return "Wi-Fi のパスワードは 8~63 文字です。";
	} else ssid = pass = "";
	char idle[8], off[8];
	g_snprintf(idle, 8, "%d", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(f_idle)));
	g_snprintf(off, 8, "%d", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(f_off)));
	struct { const char *k, *v; gboolean reboot; const char *def; } kv[] = {
		{ "URL", url }, { "MODE", gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_mode)) }, { "ALLOW_SITES", allow }, { "STATUS_BAR", gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_bar)) },
		{ "IDLE_RESET_MIN", idle }, { "SCREEN_OFF_MIN", off }, { "KEYBOARD", gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_kb)) }, { "RTC_LOCALTIME", gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_rtc)), 1, "yes" },
		{ "PROXY", proxy }, { "AUTO_UPDATE", gtk_combo_box_get_active_id(GTK_COMBO_BOX(f_upd)) }, { "WIFI_SSID", ssid, 1 }, { "WIFI_PASS", pass, 1 }, { "IP", ip, 1 }, { "GATEWAY", gw, 1 }, { "DNS", dns, 1 } };
	for (guint i = 0; i < G_N_ELEMENTS(kv); i++) {
		char *old = conf_get(kv[i].k, kv[i].def ? kv[i].def : "");
		if (kv[i].reboot && strcmp(old, kv[i].v)) *reboot = TRUE;
		if (strcmp(old, kv[i].v)) conf_set(kv[i].k, kv[i].v);
		g_free(old);
	}
	return NULL;
}
static void on_save(GtkButton *b, gpointer d) {
	(void)b; (void)d; gboolean reboot = FALSE;
	char *backup = g_strdup(conf_text);
	const char *err = collect(&reboot);
	if (err) { show_msg(GTK_MESSAGE_WARNING, err); g_free(backup); return; }
	int st = 1;
	umask(077);
	gboolean ok = g_file_set_contents(CONF ".edit", conf_text, -1, NULL) &&
		(!new_pin_line || g_file_set_contents(PINF ".edit", new_pin_line, -1, NULL));
	/* USB への書き込みが成功したときだけ、動作中の設定も置き換わる */
	if (ok) ok = g_spawn_command_line_sync("/opt/kiosk/save-conf", NULL, NULL, &st, NULL) && WIFEXITED(st) && WEXITSTATUS(st) == 0;
	if (!ok) {
		unlink(CONF ".edit"); unlink(PINF ".edit");
		g_free(conf_text); conf_text = backup;
		show_msg(GTK_MESSAGE_ERROR, "保存できませんでした。\n起動に使った USB メモリを挿してから、もう一度「保存」を押してください。");
		return;
	}
	g_free(backup);
	if (access("/run/media-ro", F_OK) == 0) {
		show_msg(GTK_MESSAGE_INFO, "CD/DVD (ISO) から起動しているため、この設定は電源を切ると消えます。\n残すには、設定画面の「端末」から内蔵ディスクにインストールしてください。");
		quit(reboot ? 14 : 10); return;
	}
	if (reboot) show_msg(GTK_MESSAGE_INFO, "保存しました。設定を反映するため PC を再起動します。");
	quit(reboot ? 11 : 10);
}
static GtkWidget *button(const char *s, GCallback cb, gpointer d) {
	GtkWidget *b = gtk_button_new_with_label(s); g_signal_connect(b, "clicked", cb, d);
	gtk_widget_set_halign(b, GTK_ALIGN_START); return b;
}
/* ---------------- 内蔵ディスクへのインストール ---------------- */
static GtkWidget *i_disk, *i_agree, *i_go, *i_back, *i_off, *i_msg;
static void inst_sync(void) {
	gtk_widget_set_sensitive(i_go, !installing && gtk_combo_box_get_active(GTK_COMBO_BOX(i_disk)) >= 0 && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(i_agree)));
}
static void inst_line(GObject *o, GAsyncResult *r, gpointer d) {
	char *l = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(o), r, NULL, NULL);
	last_input = now();
	if (l) {
		gboolean done = !strcmp(l, "完了しました"), bad = g_str_has_prefix(l, "失敗");
		char *m = done ? g_strdup("完了しました。\n電源を切り、USB メモリを抜いてから、もう一度電源を入れてください。") : bad ? g_strdup(l) : g_strdup_printf("%s…\n電源を切らずにお待ちください。", l);
		gtk_label_set_text(GTK_LABEL(i_msg), m); g_free(m); g_free(l);
		if (done) gtk_widget_show(i_off);
		g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(o), 0, NULL, inst_line, d);
		return;
	}
	installing = FALSE; g_object_unref(o);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(i_agree), FALSE);
	gtk_widget_set_sensitive(i_disk, TRUE); gtk_widget_set_sensitive(i_agree, TRUE); gtk_widget_set_sensitive(i_back, TRUE); inst_sync();
}
static void on_inst_go(GtkButton *b, gpointer d) {
	(void)b; (void)d; const char *id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(i_disk));
	char *name = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(i_disk)), *q = g_strdup_printf("%s\n\nこのディスクの中身をすべて消して、キオスク専用にします。元には戻せません。", name);
	gboolean yes = ask(q, "消去してインストール"); g_free(q); g_free(name);
	if (!yes) return;
	GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL, "/opt/kiosk/install", "do", id, NULL);
	if (!p) return;
	installing = TRUE; gtk_widget_set_sensitive(i_disk, FALSE); gtk_widget_set_sensitive(i_agree, FALSE); gtk_widget_set_sensitive(i_back, FALSE); inst_sync();
	g_data_input_stream_read_line_async(g_data_input_stream_new(g_subprocess_get_stdout_pipe(p)), 0, NULL, inst_line, NULL);
}
static void on_inst_back(GtkButton *b, gpointer d) { (void)b; (void)d; gtk_stack_set_visible_child_name(GTK_STACK(stack), "form"); }
static void on_install(GtkButton *b, gpointer d) {
	(void)b; (void)d; char *out = NULL; int n = 0;
	g_spawn_command_line_sync("/opt/kiosk/install list", &out, NULL, NULL, NULL);
	gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(i_disk));
	char **l = g_strsplit(out ? out : "", "\n", -1);
	for (int i = 0; l[i]; i++) { char **f = g_strsplit(l[i], "\t", 2); if (f[0] && f[1]) { gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(i_disk), f[0], f[1]); n++; } g_strfreev(f); }
	g_strfreev(l); g_free(out);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(i_agree), FALSE); gtk_widget_hide(i_off);
	gtk_label_set_text(GTK_LABEL(i_msg), n ? "" : "インストールできるディスクが見つかりません (2GB 以上の内蔵ディスクが必要です)。");
	if (n == 1) gtk_combo_box_set_active(GTK_COMBO_BOX(i_disk), 0);
	inst_sync(); gtk_stack_set_visible_child_name(GTK_STACK(stack), "install");
}
static void on_inst_off(GtkButton *b, gpointer d) { (void)b; (void)d; quit(12); }
static GtkWidget *install_page(void) {
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16), *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_halign(v, GTK_ALIGN_CENTER); gtk_widget_set_size_request(v, 640, -1); gtk_container_set_border_width(GTK_CONTAINER(v), 40);
	gtk_box_pack_start(GTK_BOX(v), label("内蔵ディスクにインストール", "title"), 0, 0, 0);
	gtk_box_pack_start(GTK_BOX(v), label("選んだディスクをキオスク専用にします。終わると、USB メモリなしで起動できます。", NULL), 0, 0, 0);
	i_disk = gtk_combo_box_text_new(); gtk_box_pack_start(GTK_BOX(v), i_disk, 0, 0, 0);
	i_agree = gtk_check_button_new_with_label("ディスクの中身がすべて消えることを確認しました"); gtk_box_pack_start(GTK_BOX(v), i_agree, 0, 0, 0);
	i_msg = label("", NULL); gtk_box_pack_start(GTK_BOX(v), i_msg, 0, 0, 0);
	i_back = button("戻る", G_CALLBACK(on_inst_back), NULL); i_go = button("消去してインストール", G_CALLBACK(on_inst_go), NULL);
	i_off = button("電源を切る", G_CALLBACK(on_inst_off), NULL); gtk_widget_set_no_show_all(i_off, TRUE);
	gtk_style_context_add_class(gtk_widget_get_style_context(i_go), "destructive-action");
	gtk_widget_set_halign(h, GTK_ALIGN_END);
	gtk_box_pack_start(GTK_BOX(h), i_back, 0, 0, 0); gtk_box_pack_start(GTK_BOX(h), i_go, 0, 0, 0); gtk_box_pack_start(GTK_BOX(h), i_off, 0, 0, 0);
	gtk_box_pack_start(GTK_BOX(v), h, 0, 0, 0);
	g_signal_connect_swapped(i_disk, "changed", G_CALLBACK(inst_sync), NULL); g_signal_connect_swapped(i_agree, "toggled", G_CALLBACK(inst_sync), NULL);
	return v;
}
static GtkWidget *form_page(void) {
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12), *nb = gtk_notebook_new(), *g, *h;
	gtk_widget_set_halign(v, GTK_ALIGN_CENTER); gtk_widget_set_size_request(v, 800, -1);
	gtk_container_set_border_width(GTK_CONTAINER(v), 16);
	gtk_box_pack_start(GTK_BOX(v), label("キオスクの設定", "title"), 0, 0, 0);
	gtk_box_pack_start(GTK_BOX(v), nb, 1, 1, 0);

	g = page(nb, "表示");
	add(g, "最初に開くページ", f_url = entry("URL", "https://example.jp/"), NULL);
	add(g, "画面の形", f_mode = combo("MODE", "browser", (const char *const[]){ "browser", "アドレスバーとタブを表示する", "kiosk", "全画面でページだけを表示する", NULL }), NULL);
	add(g, "右上の状態表示", f_bar = combo("STATUS_BAR", "auto", (const char *const[]){ "auto", "タブがあるときだけ表示する", "yes", "常に表示する", "no", "表示しない", NULL }), "ネットワーク、電池、時計を表示します。右クリックで 5 回押すと、この設定画面を開けます。");
	add(g, "許可するサイト", f_allow = entry("ALLOW_SITES", "example.jp wikipedia.org"), "空欄なら制限なし。書いた場合は、最初のページとそのサイトだけ開けます(空白区切り)。");
	add(g, "ブラウザの再起動(分)", f_idle = spin("IDLE_RESET_MIN", "10"), "操作がないままこの時間がたつたびに、閲覧データを消して最初のページを開き直します。0 で無効。");
	add(g, "画面を消す(分)", f_off = spin("SCREEN_OFF_MIN", "0"), "操作がないままこの時間がたつと画面を消します。0 で消しません。");

	g = page(nb, "ネットワーク");
	char *ssid = conf_get("WIFI_SSID", ""), *ip = conf_get("IP", "");
	f_wifi = gtk_switch_new(); gtk_switch_set_active(GTK_SWITCH(f_wifi), *ssid != 0); gtk_widget_set_halign(f_wifi, GTK_ALIGN_START);
	add(g, "Wi-Fi を使う", f_wifi, NULL);
	h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	f_ssid = gtk_combo_box_text_new_with_entry(); gtk_entry_set_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(f_ssid))), ssid);
	f_scan = button("検索", G_CALLBACK(on_scan), NULL);
	gtk_box_pack_start(GTK_BOX(h), f_ssid, 1, 1, 0); gtk_box_pack_start(GTK_BOX(h), f_scan, 0, 0, 0);
	add(g, "ネットワーク名 (SSID)", h, NULL);
	f_scanmsg = label("", "hint"); gtk_grid_attach(GTK_GRID(g), f_scanmsg, 1, row++, 1, 1);
	h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8); f_pass = entry("WIFI_PASS", NULL); gtk_entry_set_visibility(GTK_ENTRY(f_pass), FALSE);
	GtkWidget *sh = gtk_check_button_new_with_label("表示"); g_signal_connect(sh, "toggled", G_CALLBACK(on_show), NULL);
	gtk_box_pack_start(GTK_BOX(h), f_pass, 1, 1, 0); gtk_box_pack_start(GTK_BOX(h), sh, 0, 0, 0);
	add(g, "Wi-Fi のパスワード", h, NULL);
	f_static = gtk_combo_box_text_new();
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(f_static), "dhcp", "自動 (DHCP)");
	gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(f_static), "static", "手動で指定する");
	gtk_combo_box_set_active_id(GTK_COMBO_BOX(f_static), *ip ? "static" : "dhcp");
	add(g, "IP アドレスの設定", f_static, NULL);
	add(g, "IP アドレス", f_ip = entry("IP", "192.168.1.50/24"), NULL);
	add(g, "ゲートウェイ", f_gw = entry("GATEWAY", "192.168.1.1"), NULL);
	add(g, "DNS サーバー", f_dns = entry("DNS", "192.168.1.1"), NULL);
	add(g, "プロキシ", f_proxy = entry("PROXY", "proxy.example.jp:8080"), "空欄 = 使わない / auto = 自動検出 / http://… の PAC ファイル / ホスト名:ポート");
	g_free(ssid); g_free(ip);
	g_signal_connect_swapped(f_wifi, "notify::active", G_CALLBACK(sync_net), NULL);
	g_signal_connect_swapped(f_static, "changed", G_CALLBACK(sync_net), NULL);

	g = page(nb, "端末");
	add(g, "キーボード", f_kb = combo("KEYBOARD", "jp", (const char *const[]){ "jp", "日本語 (JIS)", "us", "英語 (US)", NULL }), NULL);
	add(g, "PC 本体の時計", f_rtc = combo("RTC_LOCALTIME", "yes", (const char *const[]){ "yes", "日本時間", "no", "世界標準時", NULL }), "Windows でも使う PC は「日本時間」にします。画面の時計は、どちらでも日本時間です。");
	add(g, "PIN", button("PIN を変更", G_CALLBACK(on_change_pin), NULL), NULL);
	h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_pack_start(GTK_BOX(h), button("電源を切る", G_CALLBACK(on_power), GINT_TO_POINTER(12)), 0, 0, 0);
	gtk_box_pack_start(GTK_BOX(h), button("PC を再起動", G_CALLBACK(on_power), GINT_TO_POINTER(13)), 0, 0, 0);
	add(g, "電源", h, NULL);
	add(g, "自動更新", f_upd = combo("AUTO_UPDATE", "yes", (const char *const[]){ "yes", "する(夜間に確認し、使われていなければ再起動)", "no", "しない", NULL }), NULL);
	h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8); f_inst = button("内蔵ディスクにインストール…", G_CALLBACK(on_install), NULL);
	gtk_box_pack_start(GTK_BOX(h), f_inst, 0, 0, 0);
	add(g, "インストール", h, first_run ? "先に設定を保存してから、もう一度この画面 (Ctrl + Alt + S) を開くと使えます。" : "保存済みの設定と PIN も一緒にコピーします。");
	if (first_run) gtk_widget_set_sensitive(f_inst, FALSE);
	char *info = NULL; g_spawn_command_line_sync("/opt/kiosk/info", &info, NULL, NULL, NULL);
	add(g, "現在の状態", label(info ? g_strchomp(info) : "", NULL), NULL); g_free(info);

	h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10); gtk_widget_set_halign(h, GTK_ALIGN_END);
	if (!first_run) gtk_box_pack_start(GTK_BOX(h), button("変更せずに戻る", G_CALLBACK(on_cancel), NULL), 0, 0, 0);
	f_save = button("保存", G_CALLBACK(on_save), NULL);
	gtk_style_context_add_class(gtk_widget_get_style_context(f_save), "suggested-action");
	gtk_box_pack_start(GTK_BOX(h), f_save, 0, 0, 0);
	gtk_box_pack_start(GTK_BOX(v), h, 0, 0, 0);
	sync_net();
	return v;
}

static void on_event(GdkEvent *e, gpointer d) {
	(void)d;
	switch (e->type) {
	case GDK_KEY_PRESS: case GDK_BUTTON_PRESS: case GDK_MOTION_NOTIFY: case GDK_SCROLL: case GDK_TOUCH_BEGIN: last_input = now(); break;
	default: break;
	}
	gtk_main_do_event(e);
}
static gboolean on_tick(gpointer d) {
	(void)d;
	/* PIN 入力後に放置された画面を他人が触れないように、保存せず閉じる */
	if (!first_run && !installing && now() - last_input > UI_TIMEOUT) _exit(0);
	return TRUE;
}

int main(int argc, char **argv) {
	if (argc > 1 && !strcmp(argv[1], "--check-pin")) return check_console();
	gtk_init(&argc, &argv);
	if (!g_file_get_contents(CONF, &conf_text, NULL, NULL)) conf_text = g_strdup("");
	first_run = !pin_exists();
	GtkCssProvider *c = gtk_css_provider_new();
	gtk_css_provider_load_from_data(c,
		"* { font-family: 'Noto Sans CJK JP'; font-size: 15px; }"
		".title { font-size: 24px; } .dots { font-size: 40px; } .digit { font-size: 24px; }"
		".hint { font-size: 13px; color: #5e5c64; } .warn { color: #a51d2d; }", -1, NULL);
	gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(c), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	win = gtk_window_new(GTK_WINDOW_TOPLEVEL); gtk_window_fullscreen(GTK_WINDOW(win));
	g_signal_connect(win, "delete-event", G_CALLBACK(gtk_true), NULL);
	g_signal_connect(win, "key-press-event", G_CALLBACK(on_key), NULL);
	stack = gtk_stack_new(); gtk_container_add(GTK_CONTAINER(win), stack);
	gtk_stack_add_named(GTK_STACK(stack), pin_page(), "pin");
	gtk_stack_add_named(GTK_STACK(stack), form_page(), "form");
	gtk_stack_add_named(GTK_STACK(stack), install_page(), "install");
	gtk_widget_show_all(win);
	pin_begin(first_run ? PIN_NEW : PIN_ENTER, first_run ? "この PIN は、あとで設定を変えるときに必要です。" : "", FALSE);
	last_input = now(); gdk_event_handler_set(on_event, NULL, NULL); g_timeout_add_seconds(5, on_tick, NULL);
	gtk_main();
	return exit_code;
}
