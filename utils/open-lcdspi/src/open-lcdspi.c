// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * open-lcdspi - ST7789V SPI TFT LCD daemon for Yespeed YS-NT6835 Smart PDU
 *
 * Drives /dev/spidev0.1 (36 MHz, RGB565), GPIOs via /dev/gpiochip0 (v2 API),
 * front-panel buttons via /dev/input/event0, and fetches live status from
 * open-pdud over ubus.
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
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubus.h>
#include <uci.h>

#include "font8x8.h"

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define COL_BG      RGB565(15, 23, 42)
#define COL_HEADER  RGB565(30, 58, 138)
#define COL_CARD    RGB565(30, 41, 59)
#define COL_WHITE   RGB565(248, 250, 252)
#define COL_MUTED   RGB565(148, 163, 184)
#define COL_CYAN    RGB565(56, 189, 248)
#define COL_GREEN   RGB565(34, 197, 94)
#define COL_RED     RGB565(239, 68, 68)
#define COL_AMBER   RGB565(245, 158, 11)

#define MAX_BOARDS  4
#define MAX_OUTLETS 8
#define MAX_TEMP    3
#define MAX_IO      8

struct ui_outlet {
	int line;
	char name[32];
	int state;
	double current;
	double power;
};

struct ui_board {
	int slave;
	int online;
	char name[32];
	double voltage;
	double current;
	double power;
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
	char alarm_reason[64];
	int num_boards;
	struct ui_board boards[MAX_BOARDS];
	int sensor_online;
	int temp_online[MAX_TEMP];
	double temp[MAX_TEMP];
	double hum[MAX_TEMP];
	int io_online[MAX_IO];
	int io_state[MAX_IO];
};

struct lcd_ctx {
	char spi_dev[64];
	char input_dev[64];
	int rotation;
	int refresh_interval;
	int screen_timeout;
	int gpio_rst;
	int gpio_dc;
	int gpio_bl;

	int width;
	int height;
	int spi_fd;
	int gpio_fd; /* 3 lines: 0=RST, 1=DC, 2=BL */
	uint8_t gpio_vals;
	int bl_on;
	time_t last_activity;

	int page; /* 0=Overview, 1..num_boards=Boards, num_boards+1=Sensors */
	uint16_t *fb;

	struct ubus_context *ubus;
	struct uloop_fd input_ufd;
	struct uloop_timeout refresh_timer;
	struct ui_state ui;
};

static struct lcd_ctx g_lcd;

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
	req.config.attrs[0].attr.values = 0x7; /* RST=1, DC=1, BL=1 */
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
	gpio_set_bit(l, 1, 0); /* DC = 0 (CMD) */
	spi_write_buf(l, &cmd, 1);
	gpio_set_bit(l, 1, 1); /* DC = 1 (DATA) */
}

static void lcd_data8(struct lcd_ctx *l, uint8_t val)
{
	spi_write_buf(l, &val, 1);
}

static void lcd_data(struct lcd_ctx *l, const uint8_t *buf, size_t len)
{
	spi_write_buf(l, buf, len);
}

static int lcd_hw_init(struct lcd_ctx *l)
{
	uint8_t bits = 8;
	uint32_t speed = 36000000;
	uint8_t madctl;

	l->spi_fd = open(l->spi_dev, O_RDWR);
	if (l->spi_fd < 0) {
		syslog(LOG_ERR, "open(%s) failed: %s", l->spi_dev, strerror(errno));
		return -1;
	}
	ioctl(l->spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits);
	ioctl(l->spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed);

	switch (l->rotation & 3) {
	case 0:  madctl = 0x70; l->width = 320; l->height = 240; break;
	case 1:  madctl = 0x00; l->width = 240; l->height = 320; break;
	case 2:  madctl = 0xA0; l->width = 320; l->height = 240; break;
	default: madctl = 0xC0; l->width = 240; l->height = 320; break;
	}

	l->fb = calloc((size_t)l->width * l->height, sizeof(uint16_t));
	if (!l->fb)
		return -1;

	/* Hardware reset pulse */
	gpio_set_bit(l, 0, 0);
	usleep(100000);
	gpio_set_bit(l, 0, 1);
	usleep(120000);
	lcd_bl(l, 1);

	/* ST7789V init sequence (matched to YS-NT6835 panel) */
	lcd_cmd(l, 0x11); /* SLPOUT */
	usleep(120000);

	lcd_cmd(l, 0x36); lcd_data8(l, madctl);
	lcd_cmd(l, 0x3A); lcd_data8(l, 0x05); /* RGB565 */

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

	lcd_cmd(l, 0x21); /* INVON */
	lcd_cmd(l, 0x29); /* DISPON */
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

/* --- Framebuffer Drawing --- */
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

static void fb_draw_char(struct lcd_ctx *l, int x, int y, char ch, uint16_t fg, uint16_t bg, int scale)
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
			for (int sy = 0; sy < scale; sy++) {
				int py = y + r * scale + sy;
				if (py < 0 || py >= l->height) continue;
				for (int sx = 0; sx < scale; sx++) {
					int px = x + c * scale + sx;
					if (px < 0 || px >= l->width) continue;
					l->fb[py * l->width + px] = col;
				}
			}
		}
	}
}

static void fb_draw_str(struct lcd_ctx *l, int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale)
{
	while (*s) {
		fb_draw_char(l, x, y, *s++, fg, bg, scale);
		x += 8 * scale;
		if (x + 8 * scale > l->width)
			break;
	}
}

static void get_lan_ip(char *buf, size_t len)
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
		if (strncmp(ifa->ifa_name, "br-lan", 6) == 0 || strncmp(ifa->ifa_name, "eth", 3) == 0)
			break;
	}
	freeifaddrs(ifap);
}

/* --- Render Pages --- */
static void render_ui(struct lcd_ctx *l)
{
	char line[64], ip[32];
	int total_pages = l->ui.num_boards + 2;

	if (l->page >= total_pages)
		l->page = 0;

	fb_fill_rect(l, 0, 0, l->width, l->height, COL_BG);

	/* Header bar */
	fb_fill_rect(l, 0, 0, l->width, 32, l->ui.alarm ? COL_RED : COL_HEADER);
	fb_draw_str(l, 8, 8, "OpenWrt PDU", COL_WHITE, l->ui.alarm ? COL_RED : COL_HEADER, 2);
	snprintf(line, sizeof(line), "%d/%d", l->page + 1, total_pages);
	fb_draw_str(l, l->width - 36, 12, line, COL_MUTED, l->ui.alarm ? COL_RED : COL_HEADER, 1);

	if (!l->ui.valid) {
		fb_draw_str(l, 16, 80, "Waiting for", COL_AMBER, COL_BG, 2);
		fb_draw_str(l, 16, 108, "open-pdud...", COL_AMBER, COL_BG, 2);
		lcd_flush(l);
		return;
	}

	if (l->page == 0) {
		/* Overview page */
		get_lan_ip(ip, sizeof(ip));
		snprintf(line, sizeof(line), "IP: %s", ip);
		fb_draw_str(l, 10, 42, line, COL_CYAN, COL_BG, 1);

		/* Power card */
		fb_fill_rect(l, 8, 60, l->width - 16, 62, COL_CARD);
		fb_draw_str(l, 16, 66, "TOTAL POWER", COL_MUTED, COL_CARD, 1);
		snprintf(line, sizeof(line), "%.0f W", l->ui.total_power);
		fb_draw_str(l, 16, 84, line, COL_GREEN, COL_CARD, 3);

		/* Voltage / Freq card */
		fb_fill_rect(l, 8, 130, l->width - 16, 52, COL_CARD);
		snprintf(line, sizeof(line), "%.1fV  %.1fHz", l->ui.voltage, l->ui.freq);
		fb_draw_str(l, 16, 146, line, COL_WHITE, COL_CARD, 2);

		/* Current / Energy card */
		fb_fill_rect(l, 8, 190, l->width - 16, 56, COL_CARD);
		snprintf(line, sizeof(line), "I: %.1f A", l->ui.total_current);
		fb_draw_str(l, 16, 198, line, COL_CYAN, COL_CARD, 2);
		snprintf(line, sizeof(line), "E: %.1f kWh", l->ui.total_energy);
		fb_draw_str(l, 16, 224, line, COL_MUTED, COL_CARD, 1);

		/* Alarm / Status footer */
		if (l->ui.alarm) {
			fb_draw_str(l, 10, l->height - 28, l->ui.alarm_reason, COL_RED, COL_BG, 1);
		} else {
			fb_draw_str(l, 10, l->height - 20, "Status: NORMAL  [K1/K2 Page]", COL_MUTED, COL_BG, 1);
		}
	} else if (l->page >= 1 && l->page <= l->ui.num_boards) {
		/* Board detail page */
		struct ui_board *bd = &l->ui.boards[l->page - 1];
		snprintf(line, sizeof(line), "%s (S%d) %s", bd->name, bd->slave, bd->online ? "OK" : "OFF");
		fb_draw_str(l, 10, 42, line, bd->online ? COL_CYAN : COL_RED, COL_BG, 1);
		snprintf(line, sizeof(line), "%.1fV %.1fA %.0fW", bd->voltage, bd->current, bd->power);
		fb_draw_str(l, 10, 58, line, COL_WHITE, COL_BG, 1);

		int y = 78;
		for (int i = 0; i < bd->num_outlets && y + 48 < l->height; i++) {
			struct ui_outlet *o = &bd->outlets[i];
			fb_fill_rect(l, 8, y, l->width - 16, 44, COL_CARD);
			uint16_t badge = o->state ? COL_GREEN : COL_RED;
			fb_fill_rect(l, 14, y + 10, 36, 22, badge);
			fb_draw_str(l, 20, y + 17, o->state ? "ON" : "OFF", COL_WHITE, badge, 1);
			snprintf(line, sizeof(line), "#%d %.12s", o->line, o->name);
			fb_draw_str(l, 58, y + 8, line, COL_WHITE, COL_CARD, 1);
			snprintf(line, sizeof(line), "%.0fW  %.1fA", o->power, o->current);
			fb_draw_str(l, 58, y + 24, line, COL_CYAN, COL_CARD, 1);
			y += 52;
		}
	} else {
		/* Sensors & IO page */
		fb_draw_str(l, 10, 42, "Environment Sensors", COL_CYAN, COL_BG, 1);
		int y = 60;
		for (int i = 0; i < MAX_TEMP; i++) {
			fb_fill_rect(l, 8, y, l->width - 16, 36, COL_CARD);
			if (l->ui.temp_online[i])
				snprintf(line, sizeof(line), "T%d: %.1fC  H: %.1f%%", i + 1, l->ui.temp[i], l->ui.hum[i]);
			else
				snprintf(line, sizeof(line), "T%d: Offline", i + 1);
			fb_draw_str(l, 16, y + 12, line, l->ui.temp_online[i] ? COL_WHITE : COL_MUTED, COL_CARD, 1);
			y += 42;
		}
		fb_draw_str(l, 10, y + 6, "Digital IO (1-8):", COL_CYAN, COL_BG, 1);
		y += 22;
		for (int i = 0; i < MAX_IO; i++) {
			int bx = 10 + (i % 4) * 56;
			int by = y + (i / 4) * 28;
			uint16_t c = !l->ui.io_online[i] ? COL_CARD : (l->ui.io_state[i] ? COL_RED : COL_GREEN);
			fb_fill_rect(l, bx, by, 50, 22, c);
			snprintf(line, sizeof(line), "IO%d", i + 1);
			fb_draw_str(l, bx + 12, by + 7, line, COL_WHITE, c, 1);
		}
	}

	lcd_flush(l);
}

/* --- ubus Client Parsing --- */
static void ubus_status_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct lcd_ctx *l = (struct lcd_ctx *)req->priv;
	struct blob_attr *cur;
	int rem;

	(void)type;
	if (!msg)
		return;

	memset(&l->ui, 0, sizeof(l->ui));
	l->ui.valid = 1;

	blobmsg_for_each_attr(cur, msg, rem) {
		const char *name = blobmsg_name(cur);
		if (strcmp(name, "summary") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_TABLE) {
			struct blob_attr *c2;
			int r2;
			blobmsg_for_each_attr(c2, cur, r2) {
				const char *k = blobmsg_name(c2);
				if (strcmp(k, "voltage") == 0) l->ui.voltage = blobmsg_get_double(c2);
				else if (strcmp(k, "total_current") == 0) l->ui.total_current = blobmsg_get_double(c2);
				else if (strcmp(k, "total_power") == 0) l->ui.total_power = blobmsg_get_double(c2);
				else if (strcmp(k, "total_energy") == 0) l->ui.total_energy = blobmsg_get_double(c2);
				else if (strcmp(k, "freq") == 0) l->ui.freq = blobmsg_get_double(c2);
				else if (strcmp(k, "alarm") == 0) l->ui.alarm = blobmsg_get_u8(c2);
				else if (strcmp(k, "alarm_reason") == 0)
					snprintf(l->ui.alarm_reason, sizeof(l->ui.alarm_reason), "%s", blobmsg_get_string(c2));
			}
		} else if (strcmp(name, "boards") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_ARRAY) {
			struct blob_attr *bcur;
			int brem;
			blobmsg_for_each_attr(bcur, cur, brem) {
				if (l->ui.num_boards >= MAX_BOARDS) break;
				struct ui_board *bd = &l->ui.boards[l->ui.num_boards++];
				struct blob_attr *fcur;
				int frem;
				blobmsg_for_each_attr(fcur, bcur, frem) {
					const char *k = blobmsg_name(fcur);
					if (strcmp(k, "slave") == 0) bd->slave = blobmsg_get_u32(fcur);
					else if (strcmp(k, "online") == 0) bd->online = blobmsg_get_u8(fcur);
					else if (strcmp(k, "name") == 0)
						snprintf(bd->name, sizeof(bd->name), "%s", blobmsg_get_string(fcur));
					else if (strcmp(k, "voltage") == 0) bd->voltage = blobmsg_get_double(fcur);
					else if (strcmp(k, "current") == 0) bd->current = blobmsg_get_double(fcur);
					else if (strcmp(k, "power") == 0) bd->power = blobmsg_get_double(fcur);
					else if (strcmp(k, "energy") == 0) bd->energy = blobmsg_get_double(fcur);
					else if (strcmp(k, "outlets") == 0 && blobmsg_type(fcur) == BLOBMSG_TYPE_ARRAY) {
						struct blob_attr *ocur;
						int orem;
						blobmsg_for_each_attr(ocur, fcur, orem) {
							if (bd->num_outlets >= MAX_OUTLETS) break;
							struct ui_outlet *o = &bd->outlets[bd->num_outlets++];
							struct blob_attr *of;
							int ofr;
							blobmsg_for_each_attr(of, ocur, ofr) {
								const char *ok = blobmsg_name(of);
								if (strcmp(ok, "line") == 0) o->line = blobmsg_get_u32(of);
								else if (strcmp(ok, "state") == 0) o->state = blobmsg_get_u32(of);
								else if (strcmp(ok, "name") == 0)
									snprintf(o->name, sizeof(o->name), "%s", blobmsg_get_string(of));
								else if (strcmp(ok, "current") == 0) o->current = blobmsg_get_double(of);
								else if (strcmp(ok, "power") == 0) o->power = blobmsg_get_double(of);
							}
						}
					}
				}
			}
		} else if (strcmp(name, "sensors") == 0 && blobmsg_type(cur) == BLOBMSG_TYPE_TABLE) {
			struct blob_attr *sc;
			int sr;
			blobmsg_for_each_attr(sc, cur, sr) {
				const char *sk = blobmsg_name(sc);
				if (strcmp(sk, "online") == 0) l->ui.sensor_online = blobmsg_get_u8(sc);
				else if (strcmp(sk, "temp_hum") == 0 && blobmsg_type(sc) == BLOBMSG_TYPE_ARRAY) {
					struct blob_attr *tc;
					int tr, idx = 0;
					blobmsg_for_each_attr(tc, sc, tr) {
						if (idx >= MAX_TEMP) break;
						struct blob_attr *tf;
						int tfr;
						blobmsg_for_each_attr(tf, tc, tfr) {
							const char *tk = blobmsg_name(tf);
							if (strcmp(tk, "online") == 0) l->ui.temp_online[idx] = blobmsg_get_u8(tf);
							else if (strcmp(tk, "temp") == 0) l->ui.temp[idx] = blobmsg_get_double(tf);
							else if (strcmp(tk, "humidity") == 0) l->ui.hum[idx] = blobmsg_get_double(tf);
						}
						idx++;
					}
				} else if (strcmp(sk, "io") == 0 && blobmsg_type(sc) == BLOBMSG_TYPE_ARRAY) {
					struct blob_attr *ic;
					int ir, idx = 0;
					blobmsg_for_each_attr(ic, sc, ir) {
						if (idx >= MAX_IO) break;
						struct blob_attr *ifld;
						int ifr;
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

static void refresh_cb(struct uloop_timeout *t)
{
	struct lcd_ctx *l = container_of(t, struct lcd_ctx, refresh_timer);
	uint32_t id;

	if (l->ubus && ubus_lookup_id(l->ubus, "open_pdu", &id) == 0) {
		ubus_invoke(l->ubus, id, "status", NULL, ubus_status_cb, l, 1000);
	}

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

static void input_cb(struct uloop_fd *ufd, unsigned int events)
{
	struct lcd_ctx *l = container_of(ufd, struct lcd_ctx, input_ufd);
	struct input_event ev;
	int total_pages = l->ui.num_boards + 2;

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
		if (ev.code == KEY_UP || ev.code == KEY_ENTER || ev.code == 0x213 || ev.code == 0x211) { /* k1 / k3: next page */
			l->page = (l->page + 1) % total_pages;
		} else if (ev.code == KEY_DOWN || ev.code == KEY_ESC || ev.code == 0x212 || ev.code == 0x210) { /* k2 / k4: prev page */
			l->page = (l->page + total_pages - 1) % total_pages;
		}
		render_ui(l);
	}
}

static void load_config(struct lcd_ctx *l)
{
	struct uci_context *uci;
	struct uci_package *pkg = NULL;
	struct uci_element *e;

	snprintf(l->spi_dev, sizeof(l->spi_dev), "/dev/spidev0.1");
	snprintf(l->input_dev, sizeof(l->input_dev), "/dev/input/event0");
	l->rotation = 3;
	l->refresh_interval = 2;
	l->screen_timeout = 600;
	l->gpio_rst = 14;
	l->gpio_dc = 16;
	l->gpio_bl = 19;

	uci = uci_alloc_context();
	if (!uci)
		return;
	if (uci_load(uci, "open_lcdspi", &pkg) == UCI_OK && pkg) {
		uci_foreach_element(&pkg->sections, e) {
			struct uci_section *s = uci_to_section(e);
			const char *v;
			if ((v = uci_lookup_option_string(uci, s, "spi_dev")))
				snprintf(l->spi_dev, sizeof(l->spi_dev), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "input_dev")))
				snprintf(l->input_dev, sizeof(l->input_dev), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "rotation")))
				l->rotation = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "refresh_interval")))
				l->refresh_interval = atoi(v);
			if (l->refresh_interval < 1) l->refresh_interval = 1;
			if ((v = uci_lookup_option_string(uci, s, "screen_timeout")))
				l->screen_timeout = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "gpio_rst")))
				l->gpio_rst = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "gpio_dc")))
				l->gpio_dc = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "gpio_bl")))
				l->gpio_bl = atoi(v);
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
	uloop_timeout_set(&g_lcd.refresh_timer, 500);

	syslog(LOG_INFO, "open-lcdspi started (%dx%d, rot=%d)", g_lcd.width, g_lcd.height, g_lcd.rotation);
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
