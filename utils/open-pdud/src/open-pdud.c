// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * open-pdud - Open-source Modbus RTU daemon for Yespeed YS-NT6835 Smart PDU
 *
 * Strictly read-only on startup/reload/exit: never alters relay states
 * unless explicitly requested via ubus, automation rule, or ext-modbus.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <modbus.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>
#include <libubus.h>
#include <uci.h>

#include "open-pdud.h"

struct pdu_ctx g_pdu;
static struct blob_buf b;

struct ping_proc {
	struct uloop_process proc;
	int rule_idx;
};
static struct ping_proc g_ping_procs[MAX_PING_RULES];
static int g_ping_busy[MAX_PING_RULES];

static const char *pending_name(enum outlet_pending_type t)
{
	switch (t) {
	case ACT_RESET:            return "reset";
	case ACT_DELAY_ON:         return "delay_on";
	case ACT_DELAY_OFF:        return "delay_off";
	case ACT_DELAY_RESET_WAIT: return "delay_reset";
	case ACT_DELAY_RESET_OFF:  return "reset";
	default:                   return "none";
	}
}

/* --- Ring-bounded File Logging & Async Notification --- */
static void append_log_file(const char *path, const char *level, const char *fmt, ...)
{
	char msg[256], line[320], ts[32];
	time_t now = time(NULL);
	struct tm tm_now;
	va_list ap;
	FILE *fp;
	struct stat st;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	localtime_r(&now, &tm_now);
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);
	snprintf(line, sizeof(line), "%s [%s] %s\n", ts, level, msg);

	/* Simple size cap (~48KB) so /var/log never grows unbounded */
	if (stat(path, &st) == 0 && st.st_size > 49152) {
		char *buf = malloc(32768);
		if (buf) {
			fp = fopen(path, "r");
			if (fp) {
				fseek(fp, -24576, SEEK_END);
				/* skip partial line */
				char dummy[256];
				if (fgets(dummy, sizeof(dummy), fp)) {
					size_t n = fread(buf, 1, 32767, fp);
					buf[n] = '\0';
					fclose(fp);
					fp = fopen(path, "w");
					if (fp) {
						fwrite(buf, 1, n, fp);
						fclose(fp);
					}
				} else {
					fclose(fp);
				}
			}
			free(buf);
		}
	}

	fp = fopen(path, "a");
	if (fp) {
		fputs(line, fp);
		fclose(fp);
	}
}

static void trigger_notify_async(const char *event_type, const char *message)
{
	if (access(NOTIFY_HELPER, X_OK) != 0)
		return;

	pid_t pid = fork();
	if (pid == 0) {
		/* double fork so init reaps it without blocking */
		pid_t pid2 = fork();
		if (pid2 == 0) {
			execl(NOTIFY_HELPER, NOTIFY_HELPER, event_type, message, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	} else if (pid > 0) {
		waitpid(pid, NULL, 0);
	}
}

static void log_op(const char *who, const char *fmt, ...)
{
	char msg[200], full[240];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	snprintf(full, sizeof(full), "(%s) %s", who ? who : "system", msg);
	syslog(LOG_INFO, "OP: %s", full);
	append_log_file(OPS_LOG_PATH, "OP", "%s", full);
}

static void log_alert(const char *fmt, ...)
{
	char msg[220];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	syslog(LOG_WARNING, "ALERT: %s", msg);
	append_log_file(ALERT_LOG_PATH, "ALERT", "%s", msg);
	trigger_notify_async("alert", msg);
}

/* --- GPIO v2 chardev helper (for buzzer on GPIO17) --- */
static void buzzer_close(struct pdu_ctx *p)
{
	if (p->buzzer_fd >= 0) {
		close(p->buzzer_fd);
		p->buzzer_fd = -1;
	}
}

static void buzzer_init(struct pdu_ctx *p)
{
	int chip_fd;
	struct gpio_v2_line_request req;

	buzzer_close(p);
	if (p->buzzer_gpio < 0)
		return;

	chip_fd = open("/dev/gpiochip0", O_RDONLY);
	if (chip_fd < 0)
		return;

	memset(&req, 0, sizeof(req));
	req.offsets[0] = (uint32_t)p->buzzer_gpio;
	req.num_lines = 1;
	snprintf(req.consumer, sizeof(req.consumer), "open-pdud-buzzer");
	req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
	req.config.num_attrs = 1;
	req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
	req.config.attrs[0].attr.values = 0;
	req.config.attrs[0].mask = 1;

	if (ioctl(chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) == 0) {
		p->buzzer_fd = req.fd;
		p->buzzer_state = 0;
	}
	close(chip_fd);
}

static void buzzer_set(struct pdu_ctx *p, int on)
{
	struct gpio_v2_line_values vals;

	on = on ? 1 : 0;
	if (p->buzzer_fd < 0 || p->buzzer_state == on)
		return;

	vals.mask = 1;
	vals.bits = on ? 1 : 0;
	if (ioctl(p->buzzer_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &vals) == 0)
		p->buzzer_state = on;
}

/* --- Helpers --- */
static uint8_t parse_days_mask(const char *s)
{
	if (!s || !*s || strcmp(s, "*") == 0 || strcasecmp(s, "all") == 0)
		return 0x7F;
	uint8_t mask = 0;
	const char *p = s;
	while (*p) {
		if (*p >= '0' && *p <= '6')
			mask |= (uint8_t)(1u << (*p - '0'));
		else if (*p == '7')
			mask |= 1u; /* 7 = Sunday */
		p++;
	}
	return mask ? mask : 0x7F;
}

static void parse_group_members(struct pdu_group *g, const char *str)
{
	char tmp[256];
	char *tok, *saveptr;

	g->count = 0;
	if (!str || !*str)
		return;
	snprintf(tmp, sizeof(tmp), "%s", str);
	for (tok = strtok_r(tmp, " ,;", &saveptr); tok && g->count < MAX_GROUP_MEMBERS;
	     tok = strtok_r(NULL, " ,;", &saveptr)) {
		int sl = 0, ln = 0;
		if (sscanf(tok, "%d:%d", &sl, &ln) == 2 && sl > 0 && ln >= 1 && ln <= MAX_LINES) {
			g->members[g->count].slave = sl;
			g->members[g->count].line = ln;
			g->count++;
		}
	}
}

/* --- UCI Configuration --- */
static void load_config(struct pdu_ctx *p)
{
	struct uci_context *uci;
	struct uci_package *pkg = NULL;
	struct uci_element *e;
	int gid = 1;

	pthread_mutex_lock(&p->lock);

	snprintf(p->device, sizeof(p->device), "/dev/ttyS2");
	p->baudrate = 9600;
	p->poll_interval = 2;
	p->buzzer_gpio = 17;
	p->buzzer_enabled = 1;
	p->temp_alarm_high = 50.0;
	p->power_alarm_high = 3500.0;
	p->current_alarm_high = 16.0;

	p->num_boards = 0;
	p->num_groups = 0;
	p->num_timers = 0;
	p->num_pings = 0;
	p->num_thresholds = 0;

	p->sensor.slave = 100;
	p->sensor.temp_lines = 3;
	p->sensor.io_lines = 8;
	p->sensor.enabled = 1;

	memset(&p->ext_mb, 0, sizeof(p->ext_mb));
	p->ext_mb.tcp_port = 502;
	snprintf(p->ext_mb.rtu_device, sizeof(p->ext_mb.rtu_device), "/dev/ttyS1");
	p->ext_mb.rtu_baudrate = 9600;
	p->ext_mb.slave_id = 1;

	uci = uci_alloc_context();
	if (!uci) {
		pthread_mutex_unlock(&p->lock);
		return;
	}

	if (uci_load(uci, "open_pdu", &pkg) != UCI_OK || !pkg) {
		for (int i = 0; i < 3; i++) {
			struct board_state *bd = &p->boards[i];
			bd->enabled = 1;
			bd->slave = i + 1;
			bd->hw_type = 2;
			bd->lines = 4;
			snprintf(bd->name, sizeof(bd->name), "Board %d", i + 1);
			for (int j = 0; j < 4; j++) {
				bd->outlets[j].line = j + 1;
				bd->outlets[j].global_id = gid++;
				bd->outlets[j].board_idx = i;
				bd->outlets[j].reset_interval = 5;
				bd->outlets[j].delay_interval = 10;
				snprintf(bd->outlets[j].name, sizeof(bd->outlets[j].name),
					 "Outlet %d", bd->outlets[j].global_id);
			}
		}
		p->num_boards = 3;
		uci_free_context(uci);
		pthread_mutex_unlock(&p->lock);
		return;
	}

	/* Pass 1: global, board, sensor, ext_modbus, groups, rules */
	uci_foreach_element(&pkg->sections, e) {
		struct uci_section *s = uci_to_section(e);
		const char *v;

		if (strcmp(s->type, "global") == 0) {
			if ((v = uci_lookup_option_string(uci, s, "device")))
				snprintf(p->device, sizeof(p->device), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "baudrate")))
				p->baudrate = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "poll_interval")))
				p->poll_interval = atoi(v);
			if (p->poll_interval < 1)
				p->poll_interval = 1;
			if ((v = uci_lookup_option_string(uci, s, "buzzer_gpio")))
				p->buzzer_gpio = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "buzzer_enabled")))
				p->buzzer_enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "temp_alarm_high")))
				p->temp_alarm_high = atof(v);
			if ((v = uci_lookup_option_string(uci, s, "power_alarm_high")))
				p->power_alarm_high = atof(v);
			if ((v = uci_lookup_option_string(uci, s, "current_alarm_high")))
				p->current_alarm_high = atof(v);
		} else if (strcmp(s->type, "board") == 0 && p->num_boards < MAX_BOARDS) {
			int idx = p->num_boards++;
			struct board_state *bd = &p->boards[idx];
			bd->enabled = 1;
			bd->slave = idx + 1;
			bd->hw_type = 2;
			bd->lines = 4;
			snprintf(bd->name, sizeof(bd->name), "Board %d", idx + 1);

			if ((v = uci_lookup_option_string(uci, s, "enabled")))
				bd->enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "slave")))
				bd->slave = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "hw_type")))
				bd->hw_type = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "lines")))
				bd->lines = atoi(v);
			if (bd->lines < 1) bd->lines = 1;
			if (bd->lines > MAX_LINES) bd->lines = MAX_LINES;
			if ((v = uci_lookup_option_string(uci, s, "name")))
				snprintf(bd->name, sizeof(bd->name), "%s", v);

			for (int j = 0; j < bd->lines; j++) {
				struct outlet_state *o = &bd->outlets[j];
				o->line = j + 1;
				o->global_id = bd->enabled ? gid++ : 0;
				o->board_idx = idx;
				o->reset_interval = 5;
				o->delay_interval = 10;
				snprintf(o->name, sizeof(o->name), "Outlet %d",
					 o->global_id ? o->global_id : (j + 1));
			}
		} else if (strcmp(s->type, "sensor") == 0) {
			if ((v = uci_lookup_option_string(uci, s, "enabled")))
				p->sensor.enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "slave")))
				p->sensor.slave = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "temp_lines")))
				p->sensor.temp_lines = atoi(v);
			if (p->sensor.temp_lines > MAX_TEMP_CH)
				p->sensor.temp_lines = MAX_TEMP_CH;
			if ((v = uci_lookup_option_string(uci, s, "io_lines")))
				p->sensor.io_lines = atoi(v);
			if (p->sensor.io_lines > MAX_IO_CH)
				p->sensor.io_lines = MAX_IO_CH;
		} else if (strcmp(s->type, "ext_modbus") == 0) {
			if ((v = uci_lookup_option_string(uci, s, "tcp_enabled")))
				p->ext_mb.tcp_enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "tcp_port")))
				p->ext_mb.tcp_port = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "rtu_enabled")))
				p->ext_mb.rtu_enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "rtu_device")))
				snprintf(p->ext_mb.rtu_device, sizeof(p->ext_mb.rtu_device), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "rtu_baudrate")))
				p->ext_mb.rtu_baudrate = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "slave_id")))
				p->ext_mb.slave_id = atoi(v);
		} else if (strcmp(s->type, "group") == 0 && p->num_groups < MAX_GROUPS) {
			struct pdu_group *g = &p->groups[p->num_groups++];
			memset(g, 0, sizeof(*g));
			snprintf(g->id, sizeof(g->id), "%s", s->e.name);
			snprintf(g->name, sizeof(g->name), "%s", s->e.name);
			if ((v = uci_lookup_option_string(uci, s, "name")) && *v)
				snprintf(g->name, sizeof(g->name), "%s", v);
			parse_group_members(g, uci_lookup_option_string(uci, s, "outlets"));
		} else if (strcmp(s->type, "timer_rule") == 0 && p->num_timers < MAX_TIMER_RULES) {
			struct timer_rule *r = &p->timers[p->num_timers++];
			memset(r, 0, sizeof(*r));
			r->enabled = 1;
			r->days_mask = 0x7F;
			if ((v = uci_lookup_option_string(uci, s, "enabled")))
				r->enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "name")))
				snprintf(r->name, sizeof(r->name), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "days")))
				r->days_mask = parse_days_mask(v);
			if ((v = uci_lookup_option_string(uci, s, "time")))
				sscanf(v, "%d:%d", &r->hour, &r->minute);
			if ((v = uci_lookup_option_string(uci, s, "target")))
				snprintf(r->target, sizeof(r->target), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "action")))
				snprintf(r->action, sizeof(r->action), "%s", v);
		} else if (strcmp(s->type, "ping_rule") == 0 && p->num_pings < MAX_PING_RULES) {
			struct ping_rule *r = &p->pings[p->num_pings++];
			memset(r, 0, sizeof(*r));
			r->enabled = 1;
			r->interval = 30;
			r->fail_threshold = 3;
			r->cooldown = 300;
			r->last_ok = 1;
			snprintf(r->action, sizeof(r->action), "reset");
			if ((v = uci_lookup_option_string(uci, s, "enabled")))
				r->enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "name")))
				snprintf(r->name, sizeof(r->name), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "host")))
				snprintf(r->host, sizeof(r->host), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "interval")))
				r->interval = atoi(v);
			if (r->interval < 5) r->interval = 5;
			if ((v = uci_lookup_option_string(uci, s, "fail_threshold")))
				r->fail_threshold = atoi(v);
			if (r->fail_threshold < 1) r->fail_threshold = 1;
			if ((v = uci_lookup_option_string(uci, s, "cooldown")))
				r->cooldown = atoi(v);
			if (r->cooldown < 30) r->cooldown = 30;
			if ((v = uci_lookup_option_string(uci, s, "target")))
				snprintf(r->target, sizeof(r->target), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "action")) && *v)
				snprintf(r->action, sizeof(r->action), "%s", v);
		} else if (strcmp(s->type, "threshold_rule") == 0 && p->num_thresholds < MAX_THRESH_RULES) {
			struct threshold_rule *r = &p->thresholds[p->num_thresholds++];
			memset(r, 0, sizeof(*r));
			r->enabled = 1;
			r->channel = 1;
			r->cooldown = 120;
			snprintf(r->action, sizeof(r->action), "alarm_only");
			if ((v = uci_lookup_option_string(uci, s, "enabled")))
				r->enabled = atoi(v) ? 1 : 0;
			if ((v = uci_lookup_option_string(uci, s, "name")))
				snprintf(r->name, sizeof(r->name), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "metric")))
				snprintf(r->metric, sizeof(r->metric), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "channel")))
				r->channel = atoi(v);
			if ((v = uci_lookup_option_string(uci, s, "value")))
				r->value = atof(v);
			if ((v = uci_lookup_option_string(uci, s, "target")))
				snprintf(r->target, sizeof(r->target), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "action")) && *v)
				snprintf(r->action, sizeof(r->action), "%s", v);
			if ((v = uci_lookup_option_string(uci, s, "cooldown")))
				r->cooldown = atoi(v);
			if (r->cooldown < 10) r->cooldown = 10;
		}
	}

	/* Pass 2: custom outlet names & intervals */
	uci_foreach_element(&pkg->sections, e) {
		struct uci_section *s = uci_to_section(e);
		const char *v_board, *v_line, *v;

		if (strcmp(s->type, "outlet") != 0)
			continue;
		v_board = uci_lookup_option_string(uci, s, "board");
		v_line = uci_lookup_option_string(uci, s, "line");
		if (!v_board || !v_line)
			continue;
		int slave = atoi(v_board);
		int line = atoi(v_line);
		for (int i = 0; i < p->num_boards; i++) {
			if (p->boards[i].slave == slave && line >= 1 && line <= p->boards[i].lines) {
				struct outlet_state *o = &p->boards[i].outlets[line - 1];
				if ((v = uci_lookup_option_string(uci, s, "name")) && *v)
					snprintf(o->name, sizeof(o->name), "%s", v);
				if ((v = uci_lookup_option_string(uci, s, "reset_interval"))) {
					int r = atoi(v);
					if (r >= 1 && r <= 300) o->reset_interval = r;
				}
				if ((v = uci_lookup_option_string(uci, s, "delay_interval"))) {
					int d = atoi(v);
					if (d >= 1 && d <= 3600) o->delay_interval = d;
				}
				break;
			}
		}
	}

	uci_unload(uci, pkg);
	uci_free_context(uci);
	pthread_mutex_unlock(&p->lock);
}

/* --- Modbus RTU Communication --- */
static int modbus_ensure_open(struct pdu_ctx *p)
{
	if (p->mb)
		return 0;

	p->mb = modbus_new_rtu(p->device, p->baudrate, 'N', 8, 1);
	if (!p->mb) {
		syslog(LOG_ERR, "modbus_new_rtu(%s, %d) failed", p->device, p->baudrate);
		return -1;
	}
	modbus_set_response_timeout(p->mb, 0, 500000);
	modbus_set_byte_timeout(p->mb, 0, 100000);
	modbus_set_error_recovery(p->mb, MODBUS_ERROR_RECOVERY_LINK | MODBUS_ERROR_RECOVERY_PROTOCOL);

	if (modbus_connect(p->mb) < 0) {
		syslog(LOG_ERR, "modbus_connect(%s) failed: %s", p->device, modbus_strerror(errno));
		modbus_free(p->mb);
		p->mb = NULL;
		return -1;
	}
	syslog(LOG_INFO, "Connected to Modbus RTU on %s @ %d 8N1", p->device, p->baudrate);
	return 0;
}

static struct board_state *find_board(struct pdu_ctx *p, int slave)
{
	for (int i = 0; i < p->num_boards; i++) {
		if (p->boards[i].slave == slave)
			return &p->boards[i];
	}
	return NULL;
}

static void cancel_outlet_action(struct outlet_state *o)
{
	if (o->pending != ACT_NONE) {
		uloop_timeout_cancel(&o->action_timer);
		o->pending = ACT_NONE;
		o->action_deadline = 0;
		o->phase2_reset_sec = 0;
	}
}

static int do_set_outlet(struct pdu_ctx *p, int slave, int line, int state)
{
	struct board_state *bd = find_board(p, slave);

	if (!bd || line < 1 || line > bd->lines)
		return -EINVAL;
	if (modbus_ensure_open(p) < 0)
		return -EIO;

	modbus_set_slave(p->mb, slave);
	if (modbus_write_bit(p->mb, line - 1, state ? 1 : 0) < 0) {
		syslog(LOG_ERR, "modbus_write_bit(slave=%d, coil=%d, %d) failed: %s",
		       slave, line - 1, state, modbus_strerror(errno));
		return -EIO;
	}
	bd->outlets[line - 1].state = state ? 1 : 0;
	return 0;
}

int pdu_set_outlet_by_global(int global_id, int state, const char *who)
{
	int rc = -ENOENT;
	pthread_mutex_lock(&g_pdu.lock);
	for (int i = 0; i < g_pdu.num_boards; i++) {
		struct board_state *bd = &g_pdu.boards[i];
		for (int j = 0; j < bd->lines; j++) {
			if (bd->outlets[j].global_id == global_id) {
				cancel_outlet_action(&bd->outlets[j]);
				rc = do_set_outlet(&g_pdu, bd->slave, bd->outlets[j].line, state);
				if (rc == 0)
					log_op(who, "Outlet #%d (%s) -> %s",
					       global_id, bd->outlets[j].name, state ? "ON" : "OFF");
				pthread_mutex_unlock(&g_pdu.lock);
				return rc;
			}
		}
	}
	pthread_mutex_unlock(&g_pdu.lock);
	return rc;
}

static void outlet_action_cb(struct uloop_timeout *t)
{
	struct outlet_state *o = container_of(t, struct outlet_state, action_timer);
	struct board_state *bd = &g_pdu.boards[o->board_idx];
	enum outlet_pending_type cur = o->pending;

	pthread_mutex_lock(&g_pdu.lock);
	o->pending = ACT_NONE;
	o->action_deadline = 0;

	switch (cur) {
	case ACT_RESET:
	case ACT_DELAY_RESET_OFF:
		do_set_outlet(&g_pdu, bd->slave, o->line, 1);
		log_op("timer", "Outlet #%d (%s) reset complete -> ON", o->global_id, o->name);
		break;
	case ACT_DELAY_ON:
		do_set_outlet(&g_pdu, bd->slave, o->line, 1);
		log_op("timer", "Outlet #%d (%s) delay_on complete -> ON", o->global_id, o->name);
		break;
	case ACT_DELAY_OFF:
		do_set_outlet(&g_pdu, bd->slave, o->line, 0);
		log_op("timer", "Outlet #%d (%s) delay_off complete -> OFF", o->global_id, o->name);
		break;
	case ACT_DELAY_RESET_WAIT: {
		int rsec = o->phase2_reset_sec > 0 ? o->phase2_reset_sec : o->reset_interval;
		if (rsec < 1) rsec = 5;
		if (do_set_outlet(&g_pdu, bd->slave, o->line, 0) == 0) {
			o->pending = ACT_DELAY_RESET_OFF;
			o->action_deadline = time(NULL) + rsec;
			o->action_timer.cb = outlet_action_cb;
			uloop_timeout_set(&o->action_timer, rsec * 1000);
			log_op("timer", "Outlet #%d (%s) delay_reset -> OFF for %ds", o->global_id, o->name, rsec);
		}
		break;
	}
	default:
		break;
	}
	pthread_mutex_unlock(&g_pdu.lock);
}

static int apply_outlet_action_locked(struct pdu_ctx *p, int slave, int line,
				      const char *act, int delay, int rdelay, const char *who)
{
	struct board_state *bd = find_board(p, slave);
	struct outlet_state *o;
	int rc = 0;

	if (!bd || line < 1 || line > bd->lines)
		return -EINVAL;
	o = &bd->outlets[line - 1];
	if (delay <= 0) delay = o->delay_interval;
	if (rdelay <= 0) rdelay = o->reset_interval;
	if (delay < 1) delay = 1;
	if (delay > 3600) delay = 3600;
	if (rdelay < 1) rdelay = 1;
	if (rdelay > 300) rdelay = 300;

	cancel_outlet_action(o);

	if (strcmp(act, "on") == 0) {
		rc = do_set_outlet(p, slave, line, 1);
	} else if (strcmp(act, "off") == 0) {
		rc = do_set_outlet(p, slave, line, 0);
	} else if (strcmp(act, "cancel") == 0) {
		rc = 0;
	} else if (strcmp(act, "reset") == 0) {
		rc = do_set_outlet(p, slave, line, 0);
		if (rc == 0) {
			o->pending = ACT_RESET;
			o->action_deadline = time(NULL) + rdelay;
			o->action_timer.cb = outlet_action_cb;
			uloop_timeout_set(&o->action_timer, rdelay * 1000);
		}
	} else if (strcmp(act, "delay_on") == 0) {
		o->pending = ACT_DELAY_ON;
		o->action_deadline = time(NULL) + delay;
		o->action_timer.cb = outlet_action_cb;
		uloop_timeout_set(&o->action_timer, delay * 1000);
	} else if (strcmp(act, "delay_off") == 0) {
		o->pending = ACT_DELAY_OFF;
		o->action_deadline = time(NULL) + delay;
		o->action_timer.cb = outlet_action_cb;
		uloop_timeout_set(&o->action_timer, delay * 1000);
	} else if (strcmp(act, "delay_reset") == 0) {
		o->pending = ACT_DELAY_RESET_WAIT;
		o->phase2_reset_sec = rdelay;
		o->action_deadline = time(NULL) + delay;
		o->action_timer.cb = outlet_action_cb;
		uloop_timeout_set(&o->action_timer, delay * 1000);
	} else {
		return -EINVAL;
	}

	if (rc == 0)
		log_op(who, "Outlet #%d (%s) action=%s", o->global_id, o->name, act);
	return rc;
}

static int do_set_board_locked(struct pdu_ctx *p, struct board_state *bd, int state, const char *who)
{
	uint8_t coils[8];

	if (!bd || !bd->enabled)
		return -EINVAL;
	if (modbus_ensure_open(p) < 0)
		return -EIO;

	for (int i = 0; i < bd->lines; i++)
		cancel_outlet_action(&bd->outlets[i]);

	memset(coils, state ? 1 : 0, sizeof(coils));
	modbus_set_slave(p->mb, bd->slave);
	if (modbus_write_bits(p->mb, 0, 8, coils) < 0)
		return -EIO;

	for (int i = 0; i < bd->lines; i++)
		bd->outlets[i].state = state ? 1 : 0;
	log_op(who, "Board %s (S%d) -> ALL %s", bd->name, bd->slave, state ? "ON" : "OFF");
	return 0;
}

static void execute_target_locked(struct pdu_ctx *p, const char *target, const char *action, const char *who)
{
	int sl = 0, ln = 0;

	if (!target || !*target || !action || !*action || strcmp(action, "alarm_only") == 0)
		return;

	if (strcmp(target, "all") == 0) {
		int st = (strcmp(action, "on") == 0) ? 1 : 0;
		for (int i = 0; i < p->num_boards; i++) {
			if (p->boards[i].enabled)
				do_set_board_locked(p, &p->boards[i], st, who);
		}
	} else if (strncmp(target, "group:", 6) == 0) {
		const char *gid = target + 6;
		for (int i = 0; i < p->num_groups; i++) {
			if (strcmp(p->groups[i].id, gid) == 0 || strcmp(p->groups[i].name, gid) == 0) {
				for (int m = 0; m < p->groups[i].count; m++)
					apply_outlet_action_locked(p, p->groups[i].members[m].slave,
								   p->groups[i].members[m].line,
								   action, 0, 0, who);
				break;
			}
		}
	} else if (sscanf(target, "%d:%d", &sl, &ln) == 2) {
		apply_outlet_action_locked(p, sl, ln, action, 0, 0, who);
	}
}

/* --- Polling, History, Alarms --- */
static void poll_board_locked(struct pdu_ctx *p, struct board_state *bd)
{
	uint8_t coils[8];
	uint16_t regs1[22], regs2[20];
	int rc;

	if (!bd->enabled || modbus_ensure_open(p) < 0)
		return;

	modbus_set_slave(p->mb, bd->slave);
	rc = modbus_read_bits(p->mb, 0, 8, coils);
	if (rc < 0) {
		bd->online = 0;
		return;
	}
	bd->online = 1;
	for (int i = 0; i < bd->lines && i < 8; i++)
		bd->outlets[i].state = coils[i] ? 1 : 0;

	rc = modbus_read_input_registers(p->mb, 2, 22, regs1);
	if (rc == 22) {
		bd->voltage = regs1[0] / 10.0;
		bd->current = regs1[1] / 10.0;
		bd->power = regs1[2] / 10.0;
		bd->freq = regs1[3] / 10.0;
		bd->energy = ((uint32_t)regs1[4] << 16 | regs1[5]) / 3200.0;

		if (bd->hw_type == 1 || bd->hw_type == 8) {
			for (int i = 0; i < bd->lines && i < 8; i++) {
				bd->outlets[i].current = regs1[6 + i] / 10.0;
				bd->outlets[i].power = regs1[14 + i] / 10.0;
			}
		}
	}

	if (bd->hw_type == 2 || bd->hw_type == 7) {
		rc = modbus_read_input_registers(p->mb, 49, 20, regs2);
		if (rc == 20) {
			double sum_power = 0.0;
			int max_i = bd->lines < 4 ? bd->lines : 4;
			for (int i = 0; i < max_i; i++) {
				bd->outlets[i].current = regs2[4 + i] / 10.0;
				bd->outlets[i].power = (double)regs2[8 + i];
				bd->outlets[i].energy =
					((uint32_t)regs2[12 + 2 * i] << 16 | regs2[13 + 2 * i]) / 3200.0;
				sum_power += bd->outlets[i].power;
			}
			bd->power = sum_power;
		}
	}
}

static void poll_sensors_locked(struct pdu_ctx *p)
{
	uint16_t regs[14];
	int rc;

	if (!p->sensor.enabled || modbus_ensure_open(p) < 0)
		return;

	modbus_set_slave(p->mb, p->sensor.slave);
	rc = modbus_read_input_registers(p->mb, 0, 14, regs);
	if (rc != 14) {
		p->sensor.online = 0;
		return;
	}
	p->sensor.online = 1;

	for (int i = 0; i < p->sensor.temp_lines && i < MAX_TEMP_CH; i++) {
		if (regs[2 * i] == 0xFFFF) {
			p->sensor.temp[i].online = 0;
		} else {
			p->sensor.temp[i].online = 1;
			p->sensor.temp[i].temp = regs[2 * i] / 10.0;
			p->sensor.temp[i].humidity = regs[2 * i + 1] / 10.0;
		}
	}

	for (int i = 0; i < p->sensor.io_lines && i < MAX_IO_CH; i++) {
		uint16_t v = regs[6 + i];
		if (v == 0xFFFF) {
			p->sensor.io[i].online = 0;
		} else {
			p->sensor.io[i].online = 1;
			p->sensor.io[i].state = (v == 0xFF) ? 1 : 0;
		}
	}
}

static void evaluate_alarms_and_thresholds_locked(struct pdu_ctx *p)
{
	double voltage = 0.0, total_power = 0.0, total_current = 0.0, total_energy = 0.0;
	int online_b = 0;
	int prev_alarm = p->alarm_active;
	time_t now = time(NULL);

	p->alarm_active = 0;
	p->alarm_reason[0] = '\0';

	for (int i = 0; i < p->num_boards; i++) {
		if (!p->boards[i].enabled || !p->boards[i].online)
			continue;
		if (online_b == 0)
			voltage = p->boards[i].voltage;
		total_power += p->boards[i].power;
		total_current += p->boards[i].current;
		total_energy += p->boards[i].energy;
		online_b++;
	}

	/* Sample history every 30s */
	if (online_b > 0 && (now - p->last_hist_sample) >= 30) {
		struct history_point *hp = &p->history[p->hist_head];
		hp->ts = (uint32_t)now;
		hp->voltage = (float)voltage;
		hp->current = (float)total_current;
		hp->power = (float)total_power;
		hp->energy = (float)total_energy;
		p->hist_head = (p->hist_head + 1) % HISTORY_MAX_POINTS;
		if (p->hist_count < HISTORY_MAX_POINTS)
			p->hist_count++;
		p->last_hist_sample = now;
	}

	/* Global alarms */
	if (p->power_alarm_high > 0 && total_power >= p->power_alarm_high) {
		p->alarm_active = 1;
		snprintf(p->alarm_reason, sizeof(p->alarm_reason),
			 "High power: %.1f W >= %.1f W", total_power, p->power_alarm_high);
	} else if (p->current_alarm_high > 0 && total_current >= p->current_alarm_high) {
		p->alarm_active = 1;
		snprintf(p->alarm_reason, sizeof(p->alarm_reason),
			 "High current: %.1f A >= %.1f A", total_current, p->current_alarm_high);
	} else if (p->sensor.online && p->temp_alarm_high > 0) {
		for (int i = 0; i < p->sensor.temp_lines; i++) {
			if (p->sensor.temp[i].online && p->sensor.temp[i].temp >= p->temp_alarm_high) {
				p->alarm_active = 1;
				snprintf(p->alarm_reason, sizeof(p->alarm_reason),
					 "High temp #%d: %.1f C >= %.1f C",
					 i + 1, p->sensor.temp[i].temp, p->temp_alarm_high);
				break;
			}
		}
	}

	if (p->alarm_active && !prev_alarm)
		log_alert("%s", p->alarm_reason);

	/* Custom threshold/IO linkage rules */
	for (int i = 0; i < p->num_thresholds; i++) {
		struct threshold_rule *r = &p->thresholds[i];
		int hit = 0;
		double cur_val = 0.0;

		if (!r->enabled || online_b == 0)
			continue;

		if (strcmp(r->metric, "total_power") == 0) {
			cur_val = total_power;
			hit = (cur_val >= r->value);
		} else if (strcmp(r->metric, "total_current") == 0) {
			cur_val = total_current;
			hit = (cur_val >= r->value);
		} else if (strcmp(r->metric, "voltage_high") == 0) {
			cur_val = voltage;
			hit = (cur_val >= r->value);
		} else if (strcmp(r->metric, "voltage_low") == 0) {
			cur_val = voltage;
			hit = (cur_val > 10.0 && cur_val <= r->value);
		} else if (strcmp(r->metric, "temp") == 0 && p->sensor.online) {
			int ch = r->channel - 1;
			if (ch >= 0 && ch < MAX_TEMP_CH && p->sensor.temp[ch].online) {
				cur_val = p->sensor.temp[ch].temp;
				hit = (cur_val >= r->value);
			}
		} else if (strcmp(r->metric, "io") == 0 && p->sensor.online) {
			int ch = r->channel - 1;
			if (ch >= 0 && ch < MAX_IO_CH && p->sensor.io[ch].online) {
				cur_val = (double)p->sensor.io[ch].state;
				hit = (p->sensor.io[ch].state == (int)r->value);
			}
		}

		if (hit && now >= r->cooldown_until) {
			r->triggered = 1;
			r->cooldown_until = now + r->cooldown;
			p->alarm_active = 1;
			if (!p->alarm_reason[0])
				snprintf(p->alarm_reason, sizeof(p->alarm_reason),
					 "Rule '%s' triggered (%s=%.1f)", r->name, r->metric, cur_val);
			log_alert("Threshold rule '%s' (%s=%.1f) -> %s %s",
				  r->name, r->metric, cur_val, r->action, r->target);
			execute_target_locked(p, r->target, r->action, "threshold");
		} else if (!hit) {
			r->triggered = 0;
		}
	}

	if (p->buzzer_manual >= 0)
		buzzer_set(p, p->buzzer_manual);
	else if (p->buzzer_enabled)
		buzzer_set(p, p->alarm_active);
	else
		buzzer_set(p, 0);
}

static void poll_timer_cb(struct uloop_timeout *t)
{
	struct pdu_ctx *p = container_of(t, struct pdu_ctx, poll_timer);

	pthread_mutex_lock(&p->lock);
	for (int i = 0; i < p->num_boards; i++)
		poll_board_locked(p, &p->boards[i]);
	poll_sensors_locked(p);
	evaluate_alarms_and_thresholds_locked(p);
	p->last_poll = time(NULL);
	pthread_mutex_unlock(&p->lock);

	uloop_timeout_set(t, p->poll_interval * 1000);
}

/* --- Non-blocking Ping Watchdog & Cron Timer Engine --- */
static void ping_proc_cb(struct uloop_process *proc, int ret)
{
	struct ping_proc *pp = container_of(proc, struct ping_proc, proc);
	int idx = pp->rule_idx;
	time_t now = time(NULL);

	if (idx < 0 || idx >= MAX_PING_RULES)
		return;
	g_ping_busy[idx] = 0;

	pthread_mutex_lock(&g_pdu.lock);
	if (idx < g_pdu.num_pings) {
		struct ping_rule *r = &g_pdu.pings[idx];
		if (WIFEXITED(ret) && WEXITSTATUS(ret) == 0) {
			r->fail_count = 0;
			r->last_ok = 1;
		} else {
			r->last_ok = 0;
			r->fail_count++;
			if (r->fail_count >= r->fail_threshold && now >= r->cooldown_until) {
				log_alert("Ping watchdog '%s' (%s) failed %d times -> %s %s",
					  r->name, r->host, r->fail_count, r->action, r->target);
				execute_target_locked(&g_pdu, r->target, r->action, "ping_watchdog");
				r->fail_count = 0;
				r->cooldown_until = now + r->cooldown;
			}
		}
	}
	pthread_mutex_unlock(&g_pdu.lock);
}

static void rule_timer_cb(struct uloop_timeout *t)
{
	struct pdu_ctx *p = container_of(t, struct pdu_ctx, rule_timer);
	time_t now = time(NULL);
	struct tm tm_now;

	localtime_r(&now, &tm_now);
	int minute_key = (tm_now.tm_year * 10000 + tm_now.tm_mon * 100 + tm_now.tm_mday) * 1440
			 + tm_now.tm_hour * 60 + tm_now.tm_min;

	pthread_mutex_lock(&p->lock);

	/* 1. Schedule timer rules */
	for (int i = 0; i < p->num_timers; i++) {
		struct timer_rule *r = &p->timers[i];
		if (!r->enabled)
			continue;
		if (!(r->days_mask & (1u << tm_now.tm_wday)))
			continue;
		if (tm_now.tm_hour == r->hour && tm_now.tm_min == r->minute && r->last_fired_key != minute_key) {
			r->last_fired_key = minute_key;
			log_op("schedule", "Timer '%s' fired -> %s %s", r->name, r->action, r->target);
			execute_target_locked(p, r->target, r->action, "schedule");
		}
	}

	/* 2. Launch non-blocking ping checks */
	for (int i = 0; i < p->num_pings; i++) {
		struct ping_rule *r = &p->pings[i];
		if (!r->enabled || !r->host[0] || g_ping_busy[i])
			continue;
		if (now < r->cooldown_until)
			continue;
		if ((now - r->last_check) < r->interval)
			continue;
		r->last_check = now;

		pid_t pid = fork();
		if (pid == 0) {
			int dn = open("/dev/null", O_WRONLY);
			if (dn >= 0) {
				dup2(dn, STDOUT_FILENO);
				dup2(dn, STDERR_FILENO);
				close(dn);
			}
			execlp("ping", "ping", "-c", "1", "-W", "2", r->host, (char *)NULL);
			_exit(127);
		} else if (pid > 0) {
			g_ping_busy[i] = 1;
			g_ping_procs[i].rule_idx = i;
			g_ping_procs[i].proc.pid = pid;
			g_ping_procs[i].proc.cb = ping_proc_cb;
			uloop_process_add(&g_ping_procs[i].proc);
		}
	}

	pthread_mutex_unlock(&p->lock);
	uloop_timeout_set(t, 5000);
}

/* --- ubus Methods --- */
static int ubus_status(struct ubus_context *ctx, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	void *tbl, *arr, *barr, *oarr, *sarr, *garr;
	double voltage = 0.0, freq = 0.0, total_curr = 0.0, total_pwr = 0.0, total_eng = 0.0;
	int online_boards = 0;
	time_t now = time(NULL);

	(void)obj; (void)method; (void)msg;

	pthread_mutex_lock(&g_pdu.lock);
	blob_buf_init(&b, 0);

	for (int i = 0; i < g_pdu.num_boards; i++) {
		struct board_state *bd = &g_pdu.boards[i];
		if (!bd->enabled || !bd->online)
			continue;
		if (online_boards == 0) {
			voltage = bd->voltage;
			freq = bd->freq;
		}
		total_curr += bd->current;
		total_pwr += bd->power;
		total_eng += bd->energy;
		online_boards++;
	}

	tbl = blobmsg_open_table(&b, "summary");
	blobmsg_add_u32(&b, "online_boards", online_boards);
	blobmsg_add_double(&b, "voltage", voltage);
	blobmsg_add_double(&b, "total_current", total_curr);
	blobmsg_add_double(&b, "total_power", total_pwr);
	blobmsg_add_double(&b, "total_energy", total_eng);
	blobmsg_add_double(&b, "freq", freq);
	blobmsg_add_u8(&b, "alarm", g_pdu.alarm_active);
	blobmsg_add_string(&b, "alarm_reason", g_pdu.alarm_reason);
	blobmsg_add_u8(&b, "buzzer", g_pdu.buzzer_state);
	blobmsg_add_u32(&b, "last_poll", (uint32_t)g_pdu.last_poll);
	blobmsg_close_table(&b, tbl);

	arr = blobmsg_open_array(&b, "boards");
	for (int i = 0; i < g_pdu.num_boards; i++) {
		struct board_state *bd = &g_pdu.boards[i];
		if (!bd->enabled)
			continue;
		barr = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "slave", bd->slave);
		blobmsg_add_string(&b, "name", bd->name);
		blobmsg_add_u32(&b, "hw_type", bd->hw_type);
		blobmsg_add_u8(&b, "online", bd->online);
		blobmsg_add_double(&b, "voltage", bd->voltage);
		blobmsg_add_double(&b, "current", bd->current);
		blobmsg_add_double(&b, "power", bd->power);
		blobmsg_add_double(&b, "freq", bd->freq);
		blobmsg_add_double(&b, "energy", bd->energy);

		oarr = blobmsg_open_array(&b, "outlets");
		for (int j = 0; j < bd->lines; j++) {
			struct outlet_state *o = &bd->outlets[j];
			int rem = 0;
			if (o->pending != ACT_NONE && o->action_deadline > now)
				rem = (int)(o->action_deadline - now);
			if (o->pending == ACT_DELAY_RESET_WAIT)
				rem += o->phase2_reset_sec;

			void *ot = blobmsg_open_table(&b, NULL);
			blobmsg_add_u32(&b, "global_id", o->global_id);
			blobmsg_add_u32(&b, "line", o->line);
			blobmsg_add_string(&b, "name", o->name);
			blobmsg_add_u32(&b, "state", o->state);
			blobmsg_add_u8(&b, "rebooting", o->pending == ACT_RESET || o->pending == ACT_DELAY_RESET_OFF);
			blobmsg_add_string(&b, "pending_action", pending_name(o->pending));
			blobmsg_add_u32(&b, "remaining", rem);
			blobmsg_add_u32(&b, "reset_interval", o->reset_interval);
			blobmsg_add_u32(&b, "delay_interval", o->delay_interval);
			blobmsg_add_double(&b, "current", o->current);
			blobmsg_add_double(&b, "power", o->power);
			blobmsg_add_double(&b, "energy", o->energy);
			blobmsg_close_table(&b, ot);
		}
		blobmsg_close_array(&b, oarr);
		blobmsg_close_table(&b, barr);
	}
	blobmsg_close_array(&b, arr);

	garr = blobmsg_open_array(&b, "groups");
	for (int i = 0; i < g_pdu.num_groups; i++) {
		void *gt = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "id", g_pdu.groups[i].id);
		blobmsg_add_string(&b, "name", g_pdu.groups[i].name);
		blobmsg_add_u32(&b, "count", g_pdu.groups[i].count);
		blobmsg_close_table(&b, gt);
	}
	blobmsg_close_array(&b, garr);

	tbl = blobmsg_open_table(&b, "sensors");
	blobmsg_add_u8(&b, "online", g_pdu.sensor.online);
	sarr = blobmsg_open_array(&b, "temp_hum");
	for (int i = 0; i < g_pdu.sensor.temp_lines; i++) {
		void *st = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "id", i + 1);
		blobmsg_add_u8(&b, "online", g_pdu.sensor.temp[i].online);
		blobmsg_add_double(&b, "temp", g_pdu.sensor.temp[i].temp);
		blobmsg_add_double(&b, "humidity", g_pdu.sensor.temp[i].humidity);
		blobmsg_close_table(&b, st);
	}
	blobmsg_close_array(&b, sarr);

	sarr = blobmsg_open_array(&b, "io");
	for (int i = 0; i < g_pdu.sensor.io_lines; i++) {
		void *st = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "id", i + 1);
		blobmsg_add_u8(&b, "online", g_pdu.sensor.io[i].online);
		blobmsg_add_u32(&b, "state", g_pdu.sensor.io[i].state);
		blobmsg_close_table(&b, st);
	}
	blobmsg_close_array(&b, sarr);
	blobmsg_close_table(&b, tbl);

	pthread_mutex_unlock(&g_pdu.lock);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_history(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	void *arr;
	(void)obj; (void)method; (void)msg;

	pthread_mutex_lock(&g_pdu.lock);
	blob_buf_init(&b, 0);
	arr = blobmsg_open_array(&b, "points");
	int start = (g_pdu.hist_head - g_pdu.hist_count + HISTORY_MAX_POINTS) % HISTORY_MAX_POINTS;
	for (int i = 0; i < g_pdu.hist_count; i++) {
		struct history_point *hp = &g_pdu.history[(start + i) % HISTORY_MAX_POINTS];
		void *pt = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "ts", hp->ts);
		blobmsg_add_double(&b, "v", hp->voltage);
		blobmsg_add_double(&b, "c", hp->current);
		blobmsg_add_double(&b, "p", hp->power);
		blobmsg_add_double(&b, "e", hp->energy);
		blobmsg_close_table(&b, pt);
	}
	blobmsg_close_array(&b, arr);
	pthread_mutex_unlock(&g_pdu.lock);

	ubus_send_reply(ctx, req, b.head);
	return 0;
}

enum {
	OUTLET_SLAVE,
	OUTLET_LINE,
	OUTLET_STATE,
	OUTLET_DELAY,
	OUTLET_ACTION,
	OUTLET_RESET_DELAY,
	OUTLET_GROUP,
	OUTLET_LOGTYPE,
	__OUTLET_MAX
};

static const struct blobmsg_policy outlet_policy[__OUTLET_MAX] = {
	[OUTLET_SLAVE]       = { .name = "slave",       .type = BLOBMSG_TYPE_INT32 },
	[OUTLET_LINE]        = { .name = "line",        .type = BLOBMSG_TYPE_INT32 },
	[OUTLET_STATE]       = { .name = "state",       .type = BLOBMSG_TYPE_INT32 },
	[OUTLET_DELAY]       = { .name = "delay",       .type = BLOBMSG_TYPE_INT32 },
	[OUTLET_ACTION]      = { .name = "action",      .type = BLOBMSG_TYPE_STRING },
	[OUTLET_RESET_DELAY] = { .name = "reset_delay", .type = BLOBMSG_TYPE_INT32 },
	[OUTLET_GROUP]       = { .name = "group",       .type = BLOBMSG_TYPE_STRING },
	[OUTLET_LOGTYPE]     = { .name = "type",        .type = BLOBMSG_TYPE_STRING },
};

static int ubus_set_outlet(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	int slave, line, state, rc;
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_SLAVE] || !tb[OUTLET_LINE] || !tb[OUTLET_STATE])
		return UBUS_STATUS_INVALID_ARGUMENT;

	slave = blobmsg_get_u32(tb[OUTLET_SLAVE]);
	line = blobmsg_get_u32(tb[OUTLET_LINE]);
	state = blobmsg_get_u32(tb[OUTLET_STATE]) ? 1 : 0;

	pthread_mutex_lock(&g_pdu.lock);
	rc = apply_outlet_action_locked(&g_pdu, slave, line, state ? "on" : "off", 0, 0, "web");
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	blobmsg_add_u32(&b, "state", state);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_outlet_action(struct ubus_context *ctx, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	const char *act;
	int slave, line, delay = 0, rdelay = 0, rc;
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_SLAVE] || !tb[OUTLET_LINE] || !tb[OUTLET_ACTION])
		return UBUS_STATUS_INVALID_ARGUMENT;

	slave = blobmsg_get_u32(tb[OUTLET_SLAVE]);
	line = blobmsg_get_u32(tb[OUTLET_LINE]);
	act = blobmsg_get_string(tb[OUTLET_ACTION]);
	if (tb[OUTLET_DELAY]) delay = (int)blobmsg_get_u32(tb[OUTLET_DELAY]);
	if (tb[OUTLET_RESET_DELAY]) rdelay = (int)blobmsg_get_u32(tb[OUTLET_RESET_DELAY]);

	pthread_mutex_lock(&g_pdu.lock);
	rc = apply_outlet_action_locked(&g_pdu, slave, line, act, delay, rdelay, "web");
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_group_action(struct ubus_context *ctx, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	char tgt[80];
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_GROUP] || !tb[OUTLET_ACTION])
		return UBUS_STATUS_INVALID_ARGUMENT;

	snprintf(tgt, sizeof(tgt), "group:%s", blobmsg_get_string(tb[OUTLET_GROUP]));
	pthread_mutex_lock(&g_pdu.lock);
	execute_target_locked(&g_pdu, tgt, blobmsg_get_string(tb[OUTLET_ACTION]), "web_group");
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_reboot_outlet(struct ubus_context *ctx, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	int slave, line, delay = 0, rc;
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_SLAVE] || !tb[OUTLET_LINE])
		return UBUS_STATUS_INVALID_ARGUMENT;

	slave = blobmsg_get_u32(tb[OUTLET_SLAVE]);
	line = blobmsg_get_u32(tb[OUTLET_LINE]);
	if (tb[OUTLET_DELAY]) delay = (int)blobmsg_get_u32(tb[OUTLET_DELAY]);

	pthread_mutex_lock(&g_pdu.lock);
	rc = apply_outlet_action_locked(&g_pdu, slave, line, "reset", 0, delay, "web");
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_set_board(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	struct board_state *bd;
	int slave, state, rc;
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_SLAVE] || !tb[OUTLET_STATE])
		return UBUS_STATUS_INVALID_ARGUMENT;

	slave = blobmsg_get_u32(tb[OUTLET_SLAVE]);
	state = blobmsg_get_u32(tb[OUTLET_STATE]) ? 1 : 0;

	pthread_mutex_lock(&g_pdu.lock);
	bd = find_board(&g_pdu, slave);
	rc = bd ? do_set_board_locked(&g_pdu, bd, state, "web") : -EINVAL;
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_set_all(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	int state, ok = 1;
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_STATE])
		return UBUS_STATUS_INVALID_ARGUMENT;

	state = blobmsg_get_u32(tb[OUTLET_STATE]) ? 1 : 0;
	pthread_mutex_lock(&g_pdu.lock);
	for (int i = 0; i < g_pdu.num_boards; i++) {
		if (!g_pdu.boards[i].enabled)
			continue;
		if (do_set_board_locked(&g_pdu, &g_pdu.boards[i], state, "web_all") != 0)
			ok = 0;
	}
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", ok);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_reset_energy(struct ubus_context *ctx, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	int slave, rc = 0;
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[OUTLET_SLAVE])
		return UBUS_STATUS_INVALID_ARGUMENT;

	slave = blobmsg_get_u32(tb[OUTLET_SLAVE]);
	pthread_mutex_lock(&g_pdu.lock);
	if (!find_board(&g_pdu, slave)) {
		rc = -EINVAL;
	} else if (modbus_ensure_open(&g_pdu) < 0) {
		rc = -EIO;
	} else {
		modbus_set_slave(g_pdu.mb, slave);
		if (modbus_write_register(g_pdu.mb, 3, 0xFF) < 0)
			rc = -EIO;
		else
			log_op("web", "Reset energy counter on slave %d", slave);
	}
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_set_buzzer(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	pthread_mutex_lock(&g_pdu.lock);
	if (tb[OUTLET_STATE]) {
		int st = (int)blobmsg_get_u32(tb[OUTLET_STATE]);
		if (st < 0) {
			g_pdu.buzzer_manual = -1;
		} else {
			g_pdu.buzzer_manual = st ? 1 : 0;
			buzzer_set(&g_pdu, g_pdu.buzzer_manual);
		}
	}
	int cur = g_pdu.buzzer_state;
	pthread_mutex_unlock(&g_pdu.lock);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	blobmsg_add_u8(&b, "buzzer", cur);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static void add_log_array(const char *key, const char *path)
{
	void *arr = blobmsg_open_array(&b, key);
	FILE *fp = fopen(path, "r");
	if (fp) {
		char *lines[MAX_LOG_LINES];
		int count = 0, idx = 0;
		char buf[320];
		memset(lines, 0, sizeof(lines));
		while (fgets(buf, sizeof(buf), fp)) {
			size_t len = strlen(buf);
			while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
				buf[--len] = '\0';
			free(lines[idx]);
			lines[idx] = strdup(buf);
			idx = (idx + 1) % MAX_LOG_LINES;
			if (count < MAX_LOG_LINES)
				count++;
		}
		fclose(fp);
		/* newest first */
		for (int i = 0; i < count; i++) {
			int pos = (idx - 1 - i + MAX_LOG_LINES) % MAX_LOG_LINES;
			if (lines[pos])
				blobmsg_add_string(&b, NULL, lines[pos]);
		}
		for (int i = 0; i < MAX_LOG_LINES; i++)
			free(lines[i]);
	}
	blobmsg_close_array(&b, arr);
}

static int ubus_get_logs(struct ubus_context *ctx, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	add_log_array("ops", OPS_LOG_PATH);
	add_log_array("alerts", ALERT_LOG_PATH);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_clear_logs(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct blob_attr *tb[__OUTLET_MAX];
	const char *lt = "all";
	(void)obj; (void)method;

	blobmsg_parse(outlet_policy, __OUTLET_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[OUTLET_LOGTYPE])
		lt = blobmsg_get_string(tb[OUTLET_LOGTYPE]);

	if (strcmp(lt, "ops") == 0 || strcmp(lt, "all") == 0) {
		FILE *f = fopen(OPS_LOG_PATH, "w");
		if (f) fclose(f);
	}
	if (strcmp(lt, "alerts") == 0 || strcmp(lt, "all") == 0) {
		FILE *f = fopen(ALERT_LOG_PATH, "w");
		if (f) fclose(f);
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_test_notify(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;
	log_alert("Test alert notification from OpenWrt Smart PDU");
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static int ubus_reload(struct ubus_context *ctx, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	(void)obj; (void)method; (void)msg;

	load_config(&g_pdu);
	buzzer_init(&g_pdu);
	ext_modbus_start(&g_pdu);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", 1);
	ubus_send_reply(ctx, req, b.head);
	return 0;
}

static const struct ubus_method pdu_methods[] = {
	UBUS_METHOD_NOARG("status", ubus_status),
	UBUS_METHOD_NOARG("history", ubus_history),
	UBUS_METHOD("set_outlet", ubus_set_outlet, outlet_policy),
	UBUS_METHOD("outlet_action", ubus_outlet_action, outlet_policy),
	UBUS_METHOD("group_action", ubus_group_action, outlet_policy),
	UBUS_METHOD("set_board", ubus_set_board, outlet_policy),
	UBUS_METHOD("set_all", ubus_set_all, outlet_policy),
	UBUS_METHOD("reboot_outlet", ubus_reboot_outlet, outlet_policy),
	UBUS_METHOD("reset_energy", ubus_reset_energy, outlet_policy),
	UBUS_METHOD("set_buzzer", ubus_set_buzzer, outlet_policy),
	UBUS_METHOD_NOARG("get_logs", ubus_get_logs),
	UBUS_METHOD("clear_logs", ubus_clear_logs, outlet_policy),
	UBUS_METHOD_NOARG("test_notify", ubus_test_notify),
	UBUS_METHOD_NOARG("reload", ubus_reload),
};

static struct ubus_object_type pdu_obj_type =
	UBUS_OBJECT_TYPE("open_pdu", pdu_methods);

static struct ubus_object pdu_obj = {
	.name = "open_pdu",
	.type = &pdu_obj_type,
	.methods = pdu_methods,
	.n_methods = ARRAY_SIZE(pdu_methods),
};

static void handle_signal(int sig)
{
	(void)sig;
	uloop_end();
}

int main(void)
{
	openlog("open-pdud", LOG_PID | LOG_CONS, LOG_DAEMON);
	memset(&g_pdu, 0, sizeof(g_pdu));
	pthread_mutex_init(&g_pdu.lock, NULL);
	g_pdu.buzzer_fd = -1;
	g_pdu.buzzer_manual = -1;

	signal(SIGTERM, handle_signal);
	signal(SIGINT, handle_signal);

	load_config(&g_pdu);
	buzzer_init(&g_pdu);
	ext_modbus_start(&g_pdu);

	uloop_init();

	g_pdu.ubus = ubus_connect(NULL);
	if (!g_pdu.ubus) {
		syslog(LOG_ERR, "Failed to connect to ubus");
		ext_modbus_stop();
		return 1;
	}
	ubus_add_uloop(g_pdu.ubus);

	if (ubus_add_object(g_pdu.ubus, &pdu_obj) != 0) {
		syslog(LOG_ERR, "Failed to register ubus object 'open_pdu'");
		ubus_free(g_pdu.ubus);
		ext_modbus_stop();
		return 1;
	}

	g_pdu.poll_timer.cb = poll_timer_cb;
	uloop_timeout_set(&g_pdu.poll_timer, 500);

	g_pdu.rule_timer.cb = rule_timer_cb;
	uloop_timeout_set(&g_pdu.rule_timer, 5000);

	syslog(LOG_INFO, "open-pdud started (%d boards, %d groups, %d timers, %d pings, %d thresholds)",
	       g_pdu.num_boards, g_pdu.num_groups, g_pdu.num_timers, g_pdu.num_pings, g_pdu.num_thresholds);
	uloop_run();

	ext_modbus_stop();
	buzzer_set(&g_pdu, 0);
	buzzer_close(&g_pdu);
	if (g_pdu.mb) {
		modbus_close(g_pdu.mb);
		modbus_free(g_pdu.mb);
	}
	ubus_free(g_pdu.ubus);
	uloop_done();
	pthread_mutex_destroy(&g_pdu.lock);
	closelog();
	return 0;
}
