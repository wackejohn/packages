// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * open-lcdspi v1.1.0 - ST7789V SPI TFT LCD daemon for Yespeed YS-NT6835 Smart PDU
 *
 * Features:
 *  - Bilingual Chinese (16x16 bitmap UTF-8) & English UI
 *  - Responsive Portrait (240x320) and Landscape (320x240) layouts
 *  - Interactive 4-button front-panel navigation (K1=Up, K2=Down, K3=OK, K4=Back)
 *  - Overview, Outlet Control (live toggle), Board Metering, Sensors/IO,
 *    Network Info, Alert Logs, and System/Display Settings (live rotation/lang)
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/spi/spidev.h>
#include <net/if.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysinfo.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubus.h>
#include <uci.h>

#include "font8x8.h"
#include "font_zh16.h"

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define COL_BG      RGB565(12, 18, 34)
#define COL_HEADER  RGB565(29, 78, 216)
#define COL_CARD    RGB565(30, 41, 59)
#define COL_SEL     RGB565(37, 99, 235)
#define COL_BORDER  RGB565(51, 65, 85)
#define COL_WHITE   RGB565(248, 250, 252)
#define COL_MUTED   RGB565(148, 163, 184)
#define COL_CYAN    RGB565(56, 189, 248)
#define COL_GREEN   RGB565(34, 197, 94)
#define COL_RED     RGB565(220, 38, 38)
#define COL_AMBER   RGB565(245, 158, 11)

#define MAX_BOARDS  8
#define MAX_OUTLETS 8
#define MAX_FLAT_OUTLETS 32
#define MAX_TEMP    3
#define MAX_IO      8
#define MAX_ALERTS  16

enum lcd_view {
	VIEW_HOME = 0,
	VIEW_MENU,
	VIEW_OUTLETS,
	VIEW_BOARDS,
	VIEW_SENSORS,
	VIEW_NETWORK,
	VIEW_ALERTS,
	VIEW_SYSTEM,
};

struct ui_outlet {
	int global_id;
	int slave;
	int line;
	char name[48];
	int state;
	double current;
	double power;
	double energy;
};

struct ui_board {
	int slave;
	int online;
	char name[32];
	double voltage;
	double current;
	double power;
	double freq;
	double energy;
	int num_outlets;
	struct ui_outlet outlets[MAX_OUTLETS];
};

struct ui_state {
	int valid;
	double voltage;
	double total_current;
	double total_power;
	double total_energy;
	double freq;
	int alarm;
	int buzzer;
	char alarm_reason[96];
	int num_boards;
	struct ui_board boards[MAX_BOARDS];
	int total_outlets;
	struct ui_outlet flat_outlets[MAX_FLAT_OUTLETS];
	int sensor_online;
	int temp_online[MAX_TEMP];
	double temp[MAX_TEMP];
	double hum[MAX_TEMP];
	int io_online[MAX_IO];
	int io_state[MAX_IO];
	int num_alerts;
	char alerts[MAX_ALERTS][96];
};

struct lcd_ctx {
	char spi_dev[64];
	char input_dev[64];
	int rotation;
	int refresh_interval;
	int screen_timeout;
	int lang_zh; /* 1=Chinese, 0=English */
	int gpio_rst;
	int gpio_dc;
	int gpio_bl;

	int width;
	int height;
	int spi_fd;
	int gpio_fd;
	uint8_t gpio_vals;
	int bl_on;
	time_t last_activity;

	enum lcd_view view;
	int cursor;
	int scroll;

	uint16_t *fb;
	struct ubus_context *ubus;
	struct uloop_fd input_ufd;
	struct uloop_timeout refresh_timer;
	struct ui_state ui;
};

static struct lcd_ctx g_lcd;
static struct blob_buf g_bb;

#define T(zh, en) (l->lang_zh ? (zh) : (en))

/* --- GPIO v2 helper (RST=bit0, DC=bit1, BL=bit2) --- */
static int gpio_init(struct lcd_ctx *l)
{
	int chip_fd = open("/dev/gpiochip0", O_RDONLY);
	struct gpio_v2_line_request req;

	if (chip_fd < 0) {
		syslog(LOG_ERR, "open /dev/gpiochip0 failed: %s", strerror(errno));
		return -1;
	}

	memset(&req, 0, sizeof(req));
	req.offsets[0] = (uint32_t)l->gpio_rst;
	req.offsets[1] = (uint32_t)l->gpio_dc;
	req.offsets[2] = (uint32_t)l->gpio_bl;
	req.num_lines = 3;
	snprintf(req.consumer, sizeof(req.consumer), "open-lcdspi");
	req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
	req.config.num_attrs = 1;
	req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
	req.config.attrs[0].attr.values = 0x7;
	req.config.attrs[0].mask = 0x7;

	if (ioctl(chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
		syslog(LOG_ERR, "GPIO_V2_GET_LINE_IOCTL failed: %s", strerror(errno));
		close(chip_fd);
		return -1;
	}
	close(chip_fd);
	l->gpio_fd = req.fd;
	l->gpio_vals = 0x7;
	l->bl_on = 1;
	return 0;
}

static void gpio_set_bit(struct lcd_ctx *l, int bit, int val)
{
	struct gpio_v2_line_values v;
	if (l->gpio_fd < 0)
		return;
	if (val)
		l->gpio_vals |= (1u << bit);
	else
		l->gpio_vals &= ~(1u << bit);
	v.mask = (1u << bit);
	v.bits = l->gpio_vals;
	ioctl(l->gpio_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v);
}

static void lcd_bl(struct lcd_ctx *l, int on)
{
	on = on ? 1 : 0;
	if (l->bl_on == on)
		return;
	gpio_set_bit(l, 2, on);
	l->bl_on = on;
}

/* --- ST7789V SPI low-level --- */
static void spi_write_buf(struct lcd_ctx *l, const uint8_t *buf, size_t len)
{
	const size_t chunk = 2048;
	size_t off = 0;
	while (off < len) {
		size_t n = (len - off > chunk) ? chunk : (len - off);
		ssize_t r = write(l->spi_fd, buf + off, n);
		if (r <= 0)
			break;
		off += (size_t)r;
	}
}

static void lcd_cmd(struct lcd_ctx *l, uint8_t cmd)
{
	gpio_set_bit(l, 1, 0);
	spi_write_buf(l, &cmd, 1);
	gpio_set_bit(l, 1, 1);
}

static void lcd_data8(struct lcd_ctx *l, uint8_t val)
{
	spi_write_buf(l, &val, 1);
}

static void lcd_data(struct lcd_ctx *l, const uint8_t *buf, size_t len)
{
	spi_write_buf(l, buf, len);
}

static void lcd_apply_rotation(struct lcd_ctx *l)
{
	uint8_t madctl;
	switch (l->rotation & 3) {
	case 0:  madctl = 0x70; l->width = 320; l->height = 240; break;
	case 1:  madctl = 0x00; l->width = 240; l->height = 320; break;
	case 2:  madctl = 0xA0; l->width = 320; l->height = 240; break;
	default: madctl = 0xC0; l->width = 240; l->height = 320; break;
	}
	lcd_cmd(l, 0x36);
	lcd_data8(l, madctl);
}

static int lcd_hw_init(struct lcd_ctx *l)
{
	uint8_t bits = 8;
	uint32_t speed = 36000000;

	l->spi_fd = open(l->spi_dev, O_RDWR);
	if (l->spi_fd < 0) {
		syslog(LOG_ERR, "open(%s) failed: %s", l->spi_dev, strerror(errno));
		return -1;
	}
	ioctl(l->spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits);
	ioctl(l->spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed);

	/* Allocate once for max 320x240 = 76800 pixels */
	l->fb = calloc(320 * 240, sizeof(uint16_t));
	if (!l->fb)
		return -1;

	gpio_set_bit(l, 0, 0);
	usleep(100000);
	gpio_set_bit(l, 0, 1);
	usleep(120000);
	lcd_bl(l, 1);

	lcd_cmd(l, 0x11);
	usleep(120000);

	lcd_apply_rotation(l);
	lcd_cmd(l, 0x3A); lcd_data8(l, 0x05);

	static const uint8_t b2[] = {0x0C, 0x0C, 0x00, 0x33, 0x33};
	lcd_cmd(l, 0xB2); lcd_data(l, b2, sizeof(b2));
	lcd_cmd(l, 0xB7); lcd_data8(l, 0x35);
	lcd_cmd(l, 0xBB); lcd_data8(l, 0x32);
	lcd_cmd(l, 0xC2); lcd_data8(l, 0x01);
	lcd_cmd(l, 0xC3); lcd_data8(l, 0x15);
	lcd_cmd(l, 0xC4); lcd_data8(l, 0x20);
	lcd_cmd(l, 0xC6); lcd_data8(l, 0x0F);

	static const uint8_t d0[] = {0xA4, 0xA1};
	lcd_cmd(l, 0xD0); lcd_data(l, d0, sizeof(d0));

	static const uint8_t e0[] = {0xD0,0x08,0x0E,0x09,0x09,0x05,0x31,0x33,0x48,0x17,0x14,0x15,0x31,0x34};
	static const uint8_t e1[] = {0xD0,0x08,0x0E,0x09,0x09,0x15,0x31,0x33,0x48,0x17,0x14,0x15,0x31,0x34};
	lcd_cmd(l, 0xE0); lcd_data(l, e0, sizeof(e0));
	lcd_cmd(l, 0xE1); lcd_data(l, e1, sizeof(e1));

	lcd_cmd(l, 0x21);
	lcd_cmd(l, 0x29);
	return 0;
}

static void lcd_flush(struct lcd_ctx *l)
{
	uint8_t caset[4] = {0, 0, (uint8_t)((l->width - 1) >> 8), (uint8_t)((l->width - 1) & 0xFF)};
	uint8_t raset[4] = {0, 0, (uint8_t)((l->height - 1) >> 8), (uint8_t)((l->height - 1) & 0xFF)};

	lcd_cmd(l, 0x2A); lcd_data(l, caset, 4);
	lcd_cmd(l, 0x2B); lcd_data(l, raset, 4);
	lcd_cmd(l, 0x2C);
	spi_write_buf(l, (const uint8_t *)l->fb, (size_t)l->width * l->height * 2);
}

/* --- Framebuffer & UTF-8 Chinese + ASCII Font Rendering --- */
static inline uint16_t swap16(uint16_t c)
{
	return (uint16_t)((c >> 8) | (c << 8));
}

static void fb_fill_rect(struct lcd_ctx *l, int x, int y, int w, int h, uint16_t col)
{
	uint16_t be = swap16(col);
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > l->width) w = l->width - x;
	if (y + h > l->height) h = l->height - y;
	for (int row = y; row < y + h; row++) {
		uint16_t *p = &l->fb[row * l->width + x];
		for (int c = 0; c < w; c++)
			p[c] = be;
	}
}

static void fb_draw_ascii_scaled(struct lcd_ctx *l, int x, int y, char ch, uint16_t fg, uint16_t bg, int sx, int sy)
{
	if (ch < 0x20 || ch > 0x7E)
		ch = '?';
	const uint8_t *glyph = font8x8[ch - 0x20];
	uint16_t fg_be = swap16(fg);
	uint16_t bg_be = swap16(bg);

	for (int r = 0; r < 8; r++) {
		uint8_t bits = glyph[r];
		for (int c = 0; c < 8; c++) {
			uint16_t col = (bits & (1u << c)) ? fg_be : bg_be;
			for (int dy = 0; dy < sy; dy++) {
				int py = y + r * sy + dy;
				if (py < 0 || py >= l->height) continue;
				for (int dx = 0; dx < sx; dx++) {
					int px = x + c * sx + dx;
					if (px < 0 || px >= l->width) continue;
					l->fb[py * l->width + px] = col;
				}
			}
		}
	}
}

static const uint16_t *find_zh16(uint32_t cp)
{
	int lo = 0, hi = FONT_ZH16_COUNT - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (font_zh16[mid].cp == cp)
			return font_zh16[mid].rows;
		if (font_zh16[mid].cp < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return NULL;
}

static void fb_draw_zh16(struct lcd_ctx *l, int x, int y, const uint16_t *rows, uint16_t fg, uint16_t bg)
{
	uint16_t fg_be = swap16(fg);
	uint16_t bg_be = swap16(bg);
	for (int r = 0; r < 16; r++) {
		int py = y + r;
		if (py < 0 || py >= l->height) continue;
		uint16_t bits = rows[r];
		for (int c = 0; c < 16; c++) {
			int px = x + c;
			if (px < 0 || px >= l->width) continue;
			l->fb[py * l->width + px] = (bits & (1u << (15 - c))) ? fg_be : bg_be;
		}
	}
}

/* Draw mixed UTF-8 string (16px high: 8x16 ASCII + 16x16 Chinese) */
static void fb_draw_utf8(struct lcd_ctx *l, int x, int y, const char *s, uint16_t fg, uint16_t bg)
{
	const unsigned char *p = (const unsigned char *)s;
	while (*p) {
		if (*p < 0x80) {
			if (x + 8 > l->width) break;
			fb_draw_ascii_scaled(l, x, y, (char)*p, fg, bg, 1, 2);
			x += 8;
			p++;
		} else if ((*p & 0xE0) == 0xC0 && p[1]) {
			uint32_t cp = ((*p & 0x1F) << 6) | (p[1] & 0x3F);
			const uint16_t *g = find_zh16(cp);
			if (x + 16 > l->width) break;
			if (g) fb_draw_zh16(l, x, y, g, fg, bg);
			else fb_draw_ascii_scaled(l, x, y, '?', fg, bg, 1, 2);
			x += g ? 16 : 8;
			p += 2;
		} else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
			uint32_t cp = ((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
			const uint16_t *g = find_zh16(cp);
			if (x + 16 > l->width) break;
			if (g) fb_draw_zh16(l, x, y, g, fg, bg);
			else fb_draw_ascii_scaled(l, x, y, '?', fg, bg, 1, 2);
			x += g ? 16 : 8;
			p += 3;
		} else {
			p++;
		}
	}
}

/* Draw large ASCII digits/text (scale 2 or 3) */
static void fb_draw_big(struct lcd_ctx *l, int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale)
{
	while (*s) {
		if (x + 8 * scale > l->width) break;
		fb_draw_ascii_scaled(l, x, y, *s++, fg, bg, scale, scale);
		x += 8 * scale;
	}
}

/* --- System & Network Helpers --- */
static void get_primary_ip(char *buf, size_t len)
{
	struct ifaddrs *ifap, *ifa;
	snprintf(buf, len, "No IP");
	if (getifaddrs(&ifap) != 0)
		return;
	for (ifa = ifap; ifa; ifa = ifa->ifa_next) {
		if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
			continue;
		if (ifa->ifa_flags & IFF_LOOPBACK)
			continue;
		struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
		inet_ntop(AF_INET, &sin->sin_addr, buf, len);
		if (strncmp(ifa->ifa_name, "eth0.11", 7) == 0 || strncmp(ifa->ifa_name, "br-lan", 6) == 0)
			break;
	}
	freeifaddrs(ifap);
}

static void get_default_gw(char *buf, size_t len)
{
	FILE *fp = fopen("/proc/net/route", "r");
	char line[256];
	snprintf(buf, len, "-");
	if (!fp) return;
	if (fgets(line, sizeof(line), fp)) {
		while (fgets(line, sizeof(line), fp)) {
			char iface[32];
			unsigned long dest, gw;
			if (sscanf(line, "%31s %lx %lx", iface, &dest, &gw) == 3 && dest == 0 && gw != 0) {
				struct in_addr a;
				a.s_addr = (in_addr_t)gw;
				inet_ntop(AF_INET, &a, buf, len);
				break;
			}
		}
	}
	fclose(fp);
}

static void save_uci_lcd_int(const char *opt, int val)
{
	char cmd[160];
	snprintf(cmd, sizeof(cmd),
		 "uci -q set open_pdu.lcd=lcd; uci -q set open_pdu.lcd.%s=%d; uci -q commit open_pdu",
		 opt, val);
	if (system(cmd) != 0)
		syslog(LOG_WARNING, "Failed to persist open_pdu.lcd.%s=%d", opt, val);
}

static void save_uci_lcd_str(const char *opt, const char *val)
{
	char cmd[160];
	snprintf(cmd, sizeof(cmd),
		 "uci -q set open_pdu.lcd=lcd; uci -q set open_pdu.lcd.%s='%s'; uci -q commit open_pdu",
		 opt, val);
	if (system(cmd) != 0)
		syslog(LOG_WARNING, "Failed to persist open_pdu.lcd.%s=%s", opt, val);
}

/* --- Render Views --- */
static void draw_header(struct lcd_ctx *l, const char *title, const char *right_txt)
{
	uint16_t hcol = l->ui.alarm ? COL_RED : COL_HEADER;
	fb_fill_rect(l, 0, 0, l->width, 28, hcol);
	fb_draw_utf8(l, 8, 6, title, COL_WHITE, hcol);
	if (right_txt && *right_txt) {
		int rx = l->width - (int)strlen(right_txt) * 8 - 8;
		if (rx > 100)
			fb_draw_utf8(l, rx, 6, right_txt, COL_CYAN, hcol);
	}
}

static void draw_footer(struct lcd_ctx *l, const char *hint)
{
	fb_fill_rect(l, 0, l->height - 22, l->width, 22, COL_CARD);
	fb_draw_utf8(l, 6, l->height - 19, hint, COL_MUTED, COL_CARD);
}

static void render_home(struct lcd_ctx *l)
{
	char buf[64], tstr[16], ip[32];
	time_t now = time(NULL);
	struct tm tm_now;
	int land = (l->width > l->height);

	localtime_r(&now, &tm_now);
	strftime(tstr, sizeof(tstr), "%H:%M", &tm_now);
	draw_header(l, T("智能电源 PDU", "Smart PDU"), tstr);

	if (!l->ui.valid) {
		fb_draw_utf8(l, 20, 80, T("正在连接 open-pdud...", "Connecting open-pdud..."), COL_AMBER, COL_BG);
		draw_footer(l, T("K3:菜单", "K3:Menu"));
		return;
	}

	get_primary_ip(ip, sizeof(ip));

	if (land) {
		/* 320x240 Landscape layout */
		fb_fill_rect(l, 8, 34, 152, 74, COL_CARD);
		fb_draw_utf8(l, 14, 38, T("总功率", "TOTAL POWER"), COL_MUTED, COL_CARD);
		snprintf(buf, sizeof(buf), "%.0fW", l->ui.total_power);
		fb_draw_big(l, 14, 62, buf, COL_GREEN, COL_CARD, 3);

		fb_fill_rect(l, 166, 34, 146, 74, COL_CARD);
		snprintf(buf, sizeof(buf), "%.1f V", l->ui.voltage);
		fb_draw_big(l, 174, 42, buf, COL_WHITE, COL_CARD, 2);
		snprintf(buf, sizeof(buf), "%.1fA %.1fHz", l->ui.total_current, l->ui.freq);
		fb_draw_utf8(l, 174, 76, buf, COL_CYAN, COL_CARD);

		fb_fill_rect(l, 8, 114, 304, 46, COL_CARD);
		snprintf(buf, sizeof(buf), "%s %.2f kWh", T("累计电能:", "Energy:"), l->ui.total_energy);
		fb_draw_utf8(l, 14, 118, buf, COL_AMBER, COL_CARD);
		snprintf(buf, sizeof(buf), "IP: %s  (%d %s)", ip, l->ui.total_outlets, T("路", "ch"));
		fb_draw_utf8(l, 14, 138, buf, COL_CYAN, COL_CARD);

		fb_fill_rect(l, 8, 166, 304, 44, COL_CARD);
		if (l->ui.alarm) {
			fb_draw_utf8(l, 14, 170, T("告警触发:", "ALARM:"), COL_RED, COL_CARD);
			fb_draw_utf8(l, 14, 188, l->ui.alarm_reason, COL_WHITE, COL_CARD);
		} else {
			if (l->ui.sensor_online && l->ui.temp_online[0])
				snprintf(buf, sizeof(buf), "%s %.1f°C  %s %.1f%%",
					 T("温度:", "T:"), l->ui.temp[0], T("湿度:", "H:"), l->ui.hum[0]);
			else
				snprintf(buf, sizeof(buf), "%s %s", T("运行状态:", "Status:"), T("正常", "NORMAL"));
			fb_draw_utf8(l, 14, 180, buf, COL_GREEN, COL_CARD);
		}
	} else {
		/* 240x320 Portrait layout */
		snprintf(buf, sizeof(buf), "IP: %s", ip);
		fb_draw_utf8(l, 8, 34, buf, COL_CYAN, COL_BG);

		fb_fill_rect(l, 8, 56, l->width - 16, 66, COL_CARD);
		fb_draw_utf8(l, 14, 60, T("总功率", "TOTAL POWER"), COL_MUTED, COL_CARD);
		snprintf(buf, sizeof(buf), "%.0f W", l->ui.total_power);
		fb_draw_big(l, 14, 84, buf, COL_GREEN, COL_CARD, 3);

		fb_fill_rect(l, 8, 128, l->width - 16, 54, COL_CARD);
		snprintf(buf, sizeof(buf), "%.1fV  %.1fHz", l->ui.voltage, l->ui.freq);
		fb_draw_big(l, 14, 138, buf, COL_WHITE, COL_CARD, 2);
		snprintf(buf, sizeof(buf), "%s %.1f A", T("总电流:", "Current:"), l->ui.total_current);
		fb_draw_utf8(l, 14, 162, buf, COL_CYAN, COL_CARD);

		fb_fill_rect(l, 8, 188, l->width - 16, 48, COL_CARD);
		snprintf(buf, sizeof(buf), "%s %.2f kWh", T("累计电能:", "Energy:"), l->ui.total_energy);
		fb_draw_utf8(l, 14, 194, buf, COL_AMBER, COL_CARD);
		if (l->ui.sensor_online && l->ui.temp_online[0])
			snprintf(buf, sizeof(buf), "%s %.1f°C  %.1f%%", T("温湿度:", "Env:"), l->ui.temp[0], l->ui.hum[0]);
		else
			snprintf(buf, sizeof(buf), "%s %d %s", T("分板在线:", "Boards:"), l->ui.num_boards, T("正常", "OK"));
		fb_draw_utf8(l, 14, 214, buf, COL_WHITE, COL_CARD);

		fb_fill_rect(l, 8, 242, l->width - 16, 48, l->ui.alarm ? COL_RED : COL_CARD);
		if (l->ui.alarm) {
			fb_draw_utf8(l, 14, 246, T("告警触发", "ALARM"), COL_WHITE, COL_RED);
			fb_draw_utf8(l, 14, 266, l->ui.alarm_reason, COL_WHITE, COL_RED);
		} else {
			fb_draw_utf8(l, 14, 258, T("系统状态：正常", "Status: NORMAL"), COL_GREEN, COL_CARD);
		}
	}

	draw_footer(l, T("K1/K2:翻页  K3:主菜单", "K1/K2:Page  K3:Menu"));
}

static void render_menu(struct lcd_ctx *l)
{
	const char *items_zh[6] = {
		"1. 插座控制 (开关)",
		"2. 分板计量汇总",
		"3. 环境传感器 / IO",
		"4. 网络信息",
		"5. 报警日志",
		"6. 系统与屏幕设置"
	};
	const char *items_en[6] = {
		"1. Outlet Control",
		"2. Board Metering",
		"3. Sensors & IO",
		"4. Network Info",
		"5. Alert Logs",
		"6. System & LCD"
	};

	draw_header(l, T("主菜单", "Main Menu"), NULL);
	int row_h = (l->height - 62) / 6;
	if (row_h < 26) row_h = 26;
	int y = 34;
	for (int i = 0; i < 6; i++) {
		uint16_t bg = (i == l->cursor) ? COL_SEL : COL_CARD;
		fb_fill_rect(l, 8, y, l->width - 16, row_h - 4, bg);
		fb_draw_utf8(l, 16, y + (row_h - 20) / 2, l->lang_zh ? items_zh[i] : items_en[i], COL_WHITE, bg);
		y += row_h;
	}
	draw_footer(l, T("K1/K2:选 K3:进 K4:返", "K1/2:Sel K3:OK K4:Bk"));
}

static void render_outlets(struct lcd_ctx *l)
{
	char buf[64], rbuf[16];
	int n = l->ui.total_outlets;
	if (n <= 0) {
		draw_header(l, T("插座控制", "Outlets"), NULL);
		fb_draw_utf8(l, 16, 80, T("无在线插座", "No outlets"), COL_MUTED, COL_BG);
		draw_footer(l, T("K4:返回", "K4:Back"));
		return;
	}
	if (l->cursor >= n) l->cursor = 0;
	int per_page = (l->height - 60) / 36;
	if (per_page < 4) per_page = 4;
	if (l->cursor < l->scroll) l->scroll = l->cursor;
	if (l->cursor >= l->scroll + per_page) l->scroll = l->cursor - per_page + 1;

	snprintf(rbuf, sizeof(rbuf), "%d/%d", l->cursor + 1, n);
	draw_header(l, T("插座控制", "Outlets"), rbuf);

	int y = 34;
	for (int i = l->scroll; i < n && i < l->scroll + per_page; i++) {
		struct ui_outlet *o = &l->ui.flat_outlets[i];
		uint16_t bg = (i == l->cursor) ? COL_SEL : COL_CARD;
		fb_fill_rect(l, 6, y, l->width - 12, 32, bg);

		uint16_t stcol = o->state ? COL_GREEN : COL_RED;
		fb_fill_rect(l, 10, y + 6, 36, 20, stcol);
		fb_draw_utf8(l, 12, y + 8, o->state ? T("开启", "ON") : T("关闭", "OFF"), COL_WHITE, stcol);

		snprintf(buf, sizeof(buf), "#%d %s", o->global_id, o->name);
		fb_draw_utf8(l, 52, y + 2, buf, COL_WHITE, bg);
		snprintf(buf, sizeof(buf), "%.0fW %.1fA %.1fkWh", o->power, o->current, o->energy);
		fb_draw_ascii_scaled(l, 52, y + 21, ' ', COL_CYAN, bg, 1, 1);
		for (int k = 0; buf[k] && (52 + k * 8) < l->width - 10; k++)
			fb_draw_ascii_scaled(l, 52 + k * 8, y + 21, buf[k], COL_CYAN, bg, 1, 1);
		y += 36;
	}
	draw_footer(l, T("K1/K2:选 K3:切换 K4:返", "K1/2:Sel K3:Tog K4:Bk"));
}

static void render_boards(struct lcd_ctx *l)
{
	char buf[64];
	draw_header(l, T("分板计量", "Boards"), NULL);
	int y = 34;
	int card_h = (l->height - 62) / (l->ui.num_boards > 0 ? l->ui.num_boards : 1);
	if (card_h > 64) card_h = 64;
	if (card_h < 42) card_h = 42;

	for (int i = 0; i < l->ui.num_boards && y + 40 < l->height - 22; i++) {
		struct ui_board *bd = &l->ui.boards[i];
		fb_fill_rect(l, 8, y, l->width - 16, card_h - 4, COL_CARD);
		snprintf(buf, sizeof(buf), "%s (S%d) %s", bd->name, bd->slave,
			 bd->online ? T("在线", "OK") : T("离线", "OFF"));
		fb_draw_utf8(l, 14, y + 4, buf, bd->online ? COL_CYAN : COL_RED, COL_CARD);
		snprintf(buf, sizeof(buf), "%.1fV %.1fA %.0fW %.1fkWh",
			 bd->voltage, bd->current, bd->power, bd->energy);
		for (int k = 0; buf[k] && (14 + k * 8) < l->width - 12; k++)
			fb_draw_ascii_scaled(l, 14 + k * 8, y + 24, buf[k], COL_WHITE, COL_CARD, 1, 1);
		y += card_h;
	}
	draw_footer(l, T("K1/K2:翻页 K3:菜单 K4:首页", "K1/2:Page K3:Menu K4:Home"));
}

static void render_sensors(struct lcd_ctx *l)
{
	char buf[64];
	draw_header(l, T("环境传感器", "Sensors & IO"), NULL);
	int y = 34;
	for (int i = 0; i < MAX_TEMP; i++) {
		fb_fill_rect(l, 8, y, l->width - 16, 30, COL_CARD);
		if (l->ui.temp_online[i])
			snprintf(buf, sizeof(buf), "%s%d: %.1f°C  %.1f%%", T("温湿度", "TH"), i + 1, l->ui.temp[i], l->ui.hum[i]);
		else
			snprintf(buf, sizeof(buf), "%s%d: %s", T("温湿度", "TH"), i + 1, T("离线", "Offline"));
		fb_draw_utf8(l, 14, y + 7, buf, l->ui.temp_online[i] ? COL_WHITE : COL_MUTED, COL_CARD);
		y += 34;
	}
	fb_draw_utf8(l, 10, y + 4, T("干接点 IO (1-8):", "Digital IO (1-8):"), COL_CYAN, COL_BG);
	y += 24;
	int bw = (l->width - 28) / 4;
	for (int i = 0; i < MAX_IO; i++) {
		int bx = 8 + (i % 4) * (bw + 4);
		int by = y + (i / 4) * 28;
		uint16_t c = !l->ui.io_online[i] ? COL_CARD : (l->ui.io_state[i] ? COL_RED : COL_GREEN);
		fb_fill_rect(l, bx, by, bw, 22, c);
		snprintf(buf, sizeof(buf), "IO%d", i + 1);
		fb_draw_utf8(l, bx + 8, by + 3, buf, COL_WHITE, c);
	}
	draw_footer(l, T("K4:返回", "K4:Back"));
}

static void render_network(struct lcd_ctx *l)
{
	struct ifaddrs *ifap, *ifa;
	char buf[64], gw[32], ip[32], mask[32];

	draw_header(l, T("网络信息", "Network Info"), NULL);
	int y = 34;

	if (getifaddrs(&ifap) == 0) {
		for (ifa = ifap; ifa && y + 42 < l->height - 24; ifa = ifa->ifa_next) {
			if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
				continue;
			if (ifa->ifa_flags & IFF_LOOPBACK)
				continue;
			inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr, ip, sizeof(ip));
			if (ifa->ifa_netmask)
				inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_netmask)->sin_addr, mask, sizeof(mask));
			else
				snprintf(mask, sizeof(mask), "-");

			fb_fill_rect(l, 8, y, l->width - 16, 40, COL_CARD);
			snprintf(buf, sizeof(buf), "%s: %s", ifa->ifa_name, ip);
			fb_draw_utf8(l, 12, y + 3, buf, COL_CYAN, COL_CARD);
			snprintf(buf, sizeof(buf), "%s %s", T("掩码:", "Mask:"), mask);
			fb_draw_utf8(l, 12, y + 21, buf, COL_MUTED, COL_CARD);
			y += 44;
		}
		freeifaddrs(ifap);
	}

	get_default_gw(gw, sizeof(gw));
	fb_fill_rect(l, 8, y, l->width - 16, 28, COL_CARD);
	snprintf(buf, sizeof(buf), "%s %s", T("网关:", "GW:"), gw);
	fb_draw_utf8(l, 12, y + 6, buf, COL_WHITE, COL_CARD);

	draw_footer(l, T("K4:返回", "K4:Back"));
}

static void render_alerts(struct lcd_ctx *l)
{
	char rbuf[16];
	int n = l->ui.num_alerts;
	snprintf(rbuf, sizeof(rbuf), "%d", n);
	draw_header(l, T("报警日志", "Alert Logs"), rbuf);

	if (n == 0) {
		fb_draw_utf8(l, 16, 80, T("无记录", "No alert logs"), COL_GREEN, COL_BG);
		draw_footer(l, T("K4:返回", "K4:Back"));
		return;
	}

	if (l->cursor >= n) l->cursor = 0;
	int per = (l->height - 62) / 34;
	if (per < 3) per = 3;
	if (l->cursor < l->scroll) l->scroll = l->cursor;
	if (l->cursor >= l->scroll + per) l->scroll = l->cursor - per + 1;

	int y = 34;
	for (int i = l->scroll; i < n && i < l->scroll + per; i++) {
		uint16_t bg = (i == l->cursor) ? COL_SEL : COL_CARD;
		fb_fill_rect(l, 6, y, l->width - 12, 30, bg);
		/* Print 2 lines of 8x8 ASCII from alert log */
		const char *s = l->ui.alerts[i];
		int maxc = (l->width - 20) / 8;
		for (int k = 0; k < maxc && s[k]; k++)
			fb_draw_ascii_scaled(l, 10 + k * 8, y + 4, s[k], COL_AMBER, bg, 1, 1);
		if ((int)strlen(s) > maxc) {
			for (int k = 0; k < maxc && s[maxc + k]; k++)
				fb_draw_ascii_scaled(l, 10 + k * 8, y + 16, s[maxc + k], COL_WHITE, bg, 1, 1);
		}
		y += 34;
	}
	draw_footer(l, T("K1/K2:翻页  K4:返回", "K1/K2:Scroll K4:Back"));
}

static void render_system(struct lcd_ctx *l)
{
	char buf[64], host[32] = "OpenWrt";
	struct sysinfo si;
	gethostname(host, sizeof(host));
	sysinfo(&si);

	draw_header(l, T("系统设置", "System & LCD"), NULL);

	/* Info card */
	fb_fill_rect(l, 8, 34, l->width - 16, 46, COL_CARD);
	snprintf(buf, sizeof(buf), "%s %s", T("主机:", "Host:"), host);
	fb_draw_utf8(l, 14, 38, buf, COL_CYAN, COL_CARD);
	snprintf(buf, sizeof(buf), "%s %ldh %ldm", T("运行时间:", "Up:"), si.uptime / 3600, (si.uptime % 3600) / 60);
	fb_draw_utf8(l, 14, 58, buf, COL_MUTED, COL_CARD);

	/* 3 interactive settings rows */
	const char *rot_names[4] = { "0 (320x240)", "1 (240x320)", "2 (320x240 180)", "3 (240x320 180)" };
	char row0[64], row1[64], row2[64];
	snprintf(row0, sizeof(row0), "%s: %s", T("方向", "Rot"), rot_names[l->rotation & 3]);
	snprintf(row1, sizeof(row1), "%s: %s", T("语言", "Lang"), l->lang_zh ? "中文" : "English");
	snprintf(row2, sizeof(row2), "%s: %s", T("蜂鸣器", "Buzzer"), l->ui.buzzer ? T("消音", "Mute") : T("正常", "OK"));
	const char *rows[3] = { row0, row1, row2 };

	int y = 88;
	for (int i = 0; i < 3; i++) {
		uint16_t bg = (i == l->cursor) ? COL_SEL : COL_CARD;
		fb_fill_rect(l, 8, y, l->width - 16, 32, bg);
		fb_draw_utf8(l, 14, y + 8, rows[i], COL_WHITE, bg);
		y += 38;
	}

	draw_footer(l, T("K1/K2:选 K3:改 K4:返", "K1/2:Sel K3:Set K4:Bk"));
}

static void render_ui(struct lcd_ctx *l)
{
	fb_fill_rect(l, 0, 0, l->width, l->height, COL_BG);

	switch (l->view) {
	case VIEW_HOME:    render_home(l); break;
	case VIEW_MENU:    render_menu(l); break;
	case VIEW_OUTLETS: render_outlets(l); break;
	case VIEW_BOARDS:  render_boards(l); break;
	case VIEW_SENSORS: render_sensors(l); break;
	case VIEW_NETWORK: render_network(l); break;
	case VIEW_ALERTS:  render_alerts(l); break;
	case VIEW_SYSTEM:  render_system(l); break;
	}
	lcd_flush(l);
}

/* --- ubus Client Callbacks --- */
static void ubus_status_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct lcd_ctx *l = (struct lcd_ctx *)req->priv;
	struct blob_attr *cur;
	int rem;

	(void)type;
	if (!msg)
		return;

	int saved_alerts = l->ui.num_alerts;
	char saved_abuf[MAX_ALERTS][96];
	memcpy(saved_abuf, l->ui.alerts, sizeof(saved_abuf));

	memset(&l->ui, 0, sizeof(l->ui));
	l->ui.valid = 1;
	l->ui.num_alerts = saved_alerts;
	memcpy(l->ui.alerts, saved_abuf, sizeof(saved_abuf));

	blobmsg_for_each_attr(cur, msg, rem) {
		const char *name = blobmsg_name(cur);
		if (strcmp(name, "summary") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_TABLE) {
			struct blob_attr *c2; int r2;
			blobmsg_for_each_attr(c2, cur, r2) {
				const char *k = blobmsg_name(c2);
				if (strcmp(k, "voltage") == 0) l->ui.voltage = blobmsg_get_double(c2);
				else if (strcmp(k, "total_current") == 0) l->ui.total_current = blobmsg_get_double(c2);
				else if (strcmp(k, "total_power") == 0) l->ui.total_power = blobmsg_get_double(c2);
				else if (strcmp(k, "total_energy") == 0) l->ui.total_energy = blobmsg_get_double(c2);
				else if (strcmp(k, "freq") == 0) l->ui.freq = blobmsg_get_double(c2);
				else if (strcmp(k, "alarm") == 0) l->ui.alarm = blobmsg_get_u8(c2);
				else if (strcmp(k, "buzzer") == 0) l->ui.buzzer = blobmsg_get_u8(c2);
				else if (strcmp(k, "alarm_reason") == 0)
					snprintf(l->ui.alarm_reason, sizeof(l->ui.alarm_reason), "%s", blobmsg_get_string(c2));
			}
		} else if (strcmp(name, "boards") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_ARRAY) {
			struct blob_attr *bcur; int brem;
			blobmsg_for_each_attr(bcur, cur, brem) {
				if (l->ui.num_boards >= MAX_BOARDS) break;
				struct ui_board *bd = &l->ui.boards[l->ui.num_boards++];
				struct blob_attr *fcur; int frem;
				blobmsg_for_each_attr(fcur, bcur, frem) {
					const char *k = blobmsg_name(fcur);
					if (strcmp(k, "slave") == 0) bd->slave = blobmsg_get_u32(fcur);
					else if (strcmp(k, "online") == 0) bd->online = blobmsg_get_u8(fcur);
					else if (strcmp(k, "name") == 0)
						snprintf(bd->name, sizeof(bd->name), "%s", blobmsg_get_string(fcur));
					else if (strcmp(k, "voltage") == 0) bd->voltage = blobmsg_get_double(fcur);
					else if (strcmp(k, "current") == 0) bd->current = blobmsg_get_double(fcur);
					else if (strcmp(k, "power") == 0) bd->power = blobmsg_get_double(fcur);
					else if (strcmp(k, "freq") == 0) bd->freq = blobmsg_get_double(fcur);
					else if (strcmp(k, "energy") == 0) bd->energy = blobmsg_get_double(fcur);
					else if (strcmp(k, "outlets") == 0 && blobmsg_type(fcur) == BLOBMSG_TYPE_ARRAY) {
						struct blob_attr *ocur; int orem;
						blobmsg_for_each_attr(ocur, fcur, orem) {
							if (bd->num_outlets >= MAX_OUTLETS) break;
							struct ui_outlet *o = &bd->outlets[bd->num_outlets++];
							o->slave = bd->slave;
							struct blob_attr *of; int ofr;
							blobmsg_for_each_attr(of, ocur, ofr) {
								const char *ok = blobmsg_name(of);
								if (strcmp(ok, "global_id") == 0) o->global_id = blobmsg_get_u32(of);
								else if (strcmp(ok, "line") == 0) o->line = blobmsg_get_u32(of);
								else if (strcmp(ok, "state") == 0) o->state = blobmsg_get_u32(of);
								else if (strcmp(ok, "name") == 0)
									snprintf(o->name, sizeof(o->name), "%s", blobmsg_get_string(of));
								else if (strcmp(ok, "current") == 0) o->current = blobmsg_get_double(of);
								else if (strcmp(ok, "power") == 0) o->power = blobmsg_get_double(of);
								else if (strcmp(ok, "energy") == 0) o->energy = blobmsg_get_double(of);
							}
							if (o->global_id == 0)
								o->global_id = l->ui.total_outlets + 1;
							if (l->ui.total_outlets < MAX_FLAT_OUTLETS)
								l->ui.flat_outlets[l->ui.total_outlets++] = *o;
						}
					}
				}
			}
		} else if (strcmp(name, "sensors") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_TABLE) {
			struct blob_attr *sc; int sr;
			blobmsg_for_each_attr(sc, cur, sr) {
				const char *sk = blobmsg_name(sc);
				if (strcmp(sk, "online") == 0) l->ui.sensor_online = blobmsg_get_u8(sc);
				else if (strcmp(sk, "temp_hum") == 0 && blobmsg_type(sc) == BLOBMSG_TYPE_ARRAY) {
					struct blob_attr *tc; int tr, idx = 0;
					blobmsg_for_each_attr(tc, sc, tr) {
						if (idx >= MAX_TEMP) break;
						struct blob_attr *tf; int tfr;
						blobmsg_for_each_attr(tf, tc, tfr) {
							const char *tk = blobmsg_name(tf);
							if (strcmp(tk, "online") == 0) l->ui.temp_online[idx] = blobmsg_get_u8(tf);
							else if (strcmp(tk, "temp") == 0) l->ui.temp[idx] = blobmsg_get_double(tf);
							else if (strcmp(tk, "humidity") == 0) l->ui.hum[idx] = blobmsg_get_double(tf);
						}
						idx++;
					}
				} else if (strcmp(sk, "io") == 0 && blobmsg_type(sc) == BLOBMSG_TYPE_ARRAY) {
					struct blob_attr *ic; int ir, idx = 0;
					blobmsg_for_each_attr(ic, sc, ir) {
						if (idx >= MAX_IO) break;
						struct blob_attr *ifld; int ifr;
						blobmsg_for_each_attr(ifld, ic, ifr) {
							const char *ik = blobmsg_name(ifld);
							if (strcmp(ik, "online") == 0) l->ui.io_online[idx] = blobmsg_get_u8(ifld);
							else if (strcmp(ik, "state") == 0) l->ui.io_state[idx] = blobmsg_get_u32(ifld);
						}
						idx++;
					}
				}
			}
		}
	}
}

static void ubus_logs_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct lcd_ctx *l = (struct lcd_ctx *)req->priv;
	struct blob_attr *cur;
	int rem;

	(void)type;
	if (!msg) return;
	l->ui.num_alerts = 0;

	blobmsg_for_each_attr(cur, msg, rem) {
		if (strcmp(blobmsg_name(cur), "alerts") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_ARRAY) {
			struct blob_attr *ac; int ar;
			blobmsg_for_each_attr(ac, cur, ar) {
				if (l->ui.num_alerts >= MAX_ALERTS) break;
				snprintf(l->ui.alerts[l->ui.num_alerts++], 96, "%s", blobmsg_get_string(ac));
			}
		}
	}
}

static void fetch_pdu_data(struct lcd_ctx *l, int include_logs)
{
	uint32_t id;
	if (!l->ubus || ubus_lookup_id(l->ubus, "open_pdu", &id) != 0)
		return;
	ubus_invoke(l->ubus, id, "status", NULL, ubus_status_cb, l, 1000);
	if (include_logs)
		ubus_invoke(l->ubus, id, "get_logs", NULL, ubus_logs_cb, l, 1000);
}

static void toggle_outlet_via_ubus(struct lcd_ctx *l, struct ui_outlet *o)
{
	uint32_t id;
	if (!l->ubus || ubus_lookup_id(l->ubus, "open_pdu", &id) != 0)
		return;
	blob_buf_init(&g_bb, 0);
	blobmsg_add_u32(&g_bb, "slave", (uint32_t)o->slave);
	blobmsg_add_u32(&g_bb, "line", (uint32_t)o->line);
	blobmsg_add_string(&g_bb, "action", o->state ? "off" : "on");
	ubus_invoke(l->ubus, id, "outlet_action", g_bb.head, NULL, NULL, 1000);
	o->state = o->state ? 0 : 1;
}

static void mute_buzzer_via_ubus(struct lcd_ctx *l)
{
	uint32_t id;
	if (!l->ubus || ubus_lookup_id(l->ubus, "open_pdu", &id) != 0)
		return;
	blob_buf_init(&g_bb, 0);
	blobmsg_add_u32(&g_bb, "state", 0);
	ubus_invoke(l->ubus, id, "set_buzzer", g_bb.head, NULL, NULL, 1000);
	l->ui.buzzer = 0;
}

static void refresh_cb(struct uloop_timeout *t)
{
	struct lcd_ctx *l = container_of(t, struct lcd_ctx, refresh_timer);

	fetch_pdu_data(l, l->view == VIEW_ALERTS);

	if (l->ui.alarm) {
		l->last_activity = time(NULL);
		lcd_bl(l, 1);
	} else if (l->screen_timeout > 0 && (time(NULL) - l->last_activity) >= l->screen_timeout) {
		lcd_bl(l, 0);
	}

	if (l->bl_on)
		render_ui(l);

	uloop_timeout_set(t, l->refresh_interval * 1000);
}

/* --- Front-panel 4-Button Handler --- */
static void handle_key(struct lcd_ctx *l, uint16_t code)
{
	int is_up   = (code == KEY_UP    || code == 0x213);
	int is_down = (code == KEY_DOWN  || code == 0x212);
	int is_ok   = (code == KEY_ENTER || code == 0x211);
	int is_back = (code == KEY_ESC   || code == 0x210);

	if (is_back) {
		if (l->view == VIEW_HOME) {
			l->view = VIEW_MENU;
			l->cursor = 0;
		} else if (l->view == VIEW_MENU) {
			l->view = VIEW_HOME;
		} else {
			l->view = VIEW_MENU;
		}
		l->scroll = 0;
		return;
	}

	switch (l->view) {
	case VIEW_HOME:
		if (is_ok) { l->view = VIEW_MENU; l->cursor = 0; }
		else if (is_down) { l->view = VIEW_BOARDS; }
		else if (is_up) { l->view = VIEW_NETWORK; }
		break;

	case VIEW_BOARDS:
		if (is_ok) { l->view = VIEW_MENU; l->cursor = 0; }
		else if (is_down) { l->view = VIEW_SENSORS; }
		else if (is_up) { l->view = VIEW_HOME; }
		break;

	case VIEW_SENSORS:
		if (is_ok) { l->view = VIEW_MENU; l->cursor = 0; }
		else if (is_down) { l->view = VIEW_NETWORK; }
		else if (is_up) { l->view = VIEW_BOARDS; }
		break;

	case VIEW_NETWORK:
		if (is_ok) { l->view = VIEW_MENU; l->cursor = 0; }
		else if (is_down) { l->view = VIEW_HOME; }
		else if (is_up) { l->view = VIEW_SENSORS; }
		break;

	case VIEW_MENU:
		if (is_up)   l->cursor = (l->cursor + 5) % 6;
		if (is_down) l->cursor = (l->cursor + 1) % 6;
		if (is_ok) {
			l->scroll = 0;
			switch (l->cursor) {
			case 0: l->view = VIEW_OUTLETS; l->cursor = 0; break;
			case 1: l->view = VIEW_BOARDS; break;
			case 2: l->view = VIEW_SENSORS; break;
			case 3: l->view = VIEW_NETWORK; break;
			case 4: l->view = VIEW_ALERTS; l->cursor = 0; fetch_pdu_data(l, 1); break;
			case 5: l->view = VIEW_SYSTEM; l->cursor = 0; break;
			}
		}
		break;

	case VIEW_OUTLETS:
		if (l->ui.total_outlets > 0) {
			if (is_up)   l->cursor = (l->cursor + l->ui.total_outlets - 1) % l->ui.total_outlets;
			if (is_down) l->cursor = (l->cursor + 1) % l->ui.total_outlets;
			if (is_ok)   toggle_outlet_via_ubus(l, &l->ui.flat_outlets[l->cursor]);
		}
		break;

	case VIEW_ALERTS:
		if (l->ui.num_alerts > 0) {
			if (is_up)   l->cursor = (l->cursor + l->ui.num_alerts - 1) % l->ui.num_alerts;
			if (is_down) l->cursor = (l->cursor + 1) % l->ui.num_alerts;
		}
		break;

	case VIEW_SYSTEM:
		if (is_up)   l->cursor = (l->cursor + 2) % 3;
		if (is_down) l->cursor = (l->cursor + 1) % 3;
		if (is_ok) {
			if (l->cursor == 0) {
				l->rotation = (l->rotation + 1) & 3;
				lcd_apply_rotation(l);
				save_uci_lcd_int("rotation", l->rotation);
			} else if (l->cursor == 1) {
				l->lang_zh = !l->lang_zh;
				save_uci_lcd_str("language", l->lang_zh ? "zh" : "en");
			} else if (l->cursor == 2) {
				mute_buzzer_via_ubus(l);
			}
		}
		break;
	}
}

static void input_cb(struct uloop_fd *ufd, unsigned int events)
{
	struct lcd_ctx *l = container_of(ufd, struct lcd_ctx, input_ufd);
	struct input_event ev;

	(void)events;
	while (read(ufd->fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
		if (ev.type != EV_KEY || ev.value != 1)
			continue;
		l->last_activity = time(NULL);
		if (!l->bl_on) {
			lcd_bl(l, 1);
			render_ui(l);
			continue;
		}
		handle_key(l, ev.code);
		render_ui(l);
	}
}

static void load_section_opts(struct lcd_ctx *l, struct uci_context *uci, struct uci_section *s)
{
	const char *v;
	if ((v = uci_lookup_option_string(uci, s, "spi_dev")))
		snprintf(l->spi_dev, sizeof(l->spi_dev), "%s", v);
	if ((v = uci_lookup_option_string(uci, s, "input_dev")))
		snprintf(l->input_dev, sizeof(l->input_dev), "%s", v);
	if ((v = uci_lookup_option_string(uci, s, "rotation")))
		l->rotation = atoi(v) & 3;
	if ((v = uci_lookup_option_string(uci, s, "refresh_interval")))
		l->refresh_interval = atoi(v);
	if (l->refresh_interval < 1) l->refresh_interval = 1;
	if ((v = uci_lookup_option_string(uci, s, "screen_timeout")))
		l->screen_timeout = atoi(v);
	if ((v = uci_lookup_option_string(uci, s, "language")))
		l->lang_zh = (strcmp(v, "en") != 0);
	if ((v = uci_lookup_option_string(uci, s, "gpio_rst")))
		l->gpio_rst = atoi(v);
	if ((v = uci_lookup_option_string(uci, s, "gpio_dc")))
		l->gpio_dc = atoi(v);
	if ((v = uci_lookup_option_string(uci, s, "gpio_bl")))
		l->gpio_bl = atoi(v);
}

static void load_config(struct lcd_ctx *l)
{
	struct uci_context *uci;
	struct uci_package *pkg = NULL;
	struct uci_element *e;
	int found = 0;

	snprintf(l->spi_dev, sizeof(l->spi_dev), "/dev/spidev0.1");
	snprintf(l->input_dev, sizeof(l->input_dev), "/dev/input/event0");
	l->rotation = 3;
	l->refresh_interval = 2;
	l->screen_timeout = 600;
	l->lang_zh = 1;
	l->gpio_rst = 14;
	l->gpio_dc = 16;
	l->gpio_bl = 19;

	uci = uci_alloc_context();
	if (!uci) return;

	/* Prefer unified open_pdu.lcd section */
	if (uci_load(uci, "open_pdu", &pkg) == UCI_OK && pkg) {
		uci_foreach_element(&pkg->sections, e) {
			struct uci_section *s = uci_to_section(e);
			if (strcmp(s->type, "lcd") == 0) {
				load_section_opts(l, uci, s);
				found = 1;
				break;
			}
		}
		uci_unload(uci, pkg);
	}

	/* Fallback to legacy open_lcdspi config */
	if (!found && uci_load(uci, "open_lcdspi", &pkg) == UCI_OK && pkg) {
		uci_foreach_element(&pkg->sections, e) {
			struct uci_section *s = uci_to_section(e);
			load_section_opts(l, uci, s);
			break;
		}
		uci_unload(uci, pkg);
	}

	uci_free_context(uci);
}

static void handle_sig(int sig)
{
	(void)sig;
	uloop_end();
}

int main(void)
{
	openlog("open-lcdspi", LOG_PID | LOG_CONS, LOG_DAEMON);
	memset(&g_lcd, 0, sizeof(g_lcd));
	g_lcd.spi_fd = -1;
	g_lcd.gpio_fd = -1;
	g_lcd.input_ufd.fd = -1;
	g_lcd.last_activity = time(NULL);

	signal(SIGTERM, handle_sig);
	signal(SIGINT, handle_sig);

	load_config(&g_lcd);
	if (gpio_init(&g_lcd) < 0 || lcd_hw_init(&g_lcd) < 0) {
		syslog(LOG_ERR, "LCD hardware init failed");
		return 1;
	}

	uloop_init();
	g_lcd.ubus = ubus_connect(NULL);
	if (g_lcd.ubus)
		ubus_add_uloop(g_lcd.ubus);

	int ifd = open(g_lcd.input_dev, O_RDONLY | O_NONBLOCK);
	if (ifd >= 0) {
		g_lcd.input_ufd.fd = ifd;
		g_lcd.input_ufd.cb = input_cb;
		uloop_fd_add(&g_lcd.input_ufd, ULOOP_READ);
	}

	g_lcd.refresh_timer.cb = refresh_cb;
	uloop_timeout_set(&g_lcd.refresh_timer, 300);

	syslog(LOG_INFO, "open-lcdspi v1.1.0 started (%dx%d, rot=%d, lang=%s)",
	       g_lcd.width, g_lcd.height, g_lcd.rotation, g_lcd.lang_zh ? "zh" : "en");
	uloop_run();

	lcd_bl(&g_lcd, 0);
	if (g_lcd.input_ufd.fd >= 0) close(g_lcd.input_ufd.fd);
	if (g_lcd.spi_fd >= 0) close(g_lcd.spi_fd);
	if (g_lcd.gpio_fd >= 0) close(g_lcd.gpio_fd);
	if (g_lcd.ubus) ubus_free(g_lcd.ubus);
	free(g_lcd.fb);
	uloop_done();
	closelog();
	return 0;
}
