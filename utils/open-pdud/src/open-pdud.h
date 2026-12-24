// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef OPEN_PDUD_H
#define OPEN_PDUD_H

#include <modbus.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include <libubox/uloop.h>
#include <libubus.h>

#define MAX_BOARDS          8
#define MAX_LINES           8
#define MAX_TEMP_CH         3
#define MAX_IO_CH           8
#define MAX_GROUPS          16
#define MAX_GROUP_MEMBERS   24
#define MAX_TIMER_RULES     32
#define MAX_PING_RULES      16
#define MAX_THRESH_RULES    16
#define HISTORY_MAX_POINTS  360  /* 3 hours at 30s interval */
#define MAX_LOG_LINES       200

#define OPS_LOG_PATH        "/var/log/open_pdu_ops.log"
#define ALERT_LOG_PATH      "/var/log/open_pdu_alerts.log"
#define NOTIFY_HELPER       "/usr/libexec/open-pdu-notify"

enum outlet_pending_type {
	ACT_NONE = 0,
	ACT_RESET,
	ACT_DELAY_ON,
	ACT_DELAY_OFF,
	ACT_DELAY_RESET_WAIT,
	ACT_DELAY_RESET_OFF,
};

struct outlet_state {
	int line;
	int global_id;
	char name[64];
	int state;
	double current;
	double power;
	double energy;
	int reset_interval;
	int delay_interval;

	enum outlet_pending_type pending;
	time_t action_deadline;
	int phase2_reset_sec;
	struct uloop_timeout action_timer;
	int board_idx;
};

struct board_state {
	int enabled;
	int slave;
	int hw_type;
	int lines;
	char name[64];
	int online;
	double voltage;
	double current;
	double power;
	double freq;
	double energy;
	struct outlet_state outlets[MAX_LINES];
};

struct temp_ch {
	int online;
	double temp;
	double humidity;
};

struct io_ch {
	int online;
	int state;
};

struct sensor_state {
	int enabled;
	int slave;
	int temp_lines;
	int io_lines;
	int online;
	struct temp_ch temp[MAX_TEMP_CH];
	struct io_ch io[MAX_IO_CH];
};

struct group_member {
	int slave;
	int line;
};

struct pdu_group {
	char id[32];
	char name[64];
	int count;
	struct group_member members[MAX_GROUP_MEMBERS];
};

struct timer_rule {
	int enabled;
	char name[64];
	uint8_t days_mask; /* bit0=Sun .. bit6=Sat, 0x7F=everyday */
	int hour;
	int minute;
	char target[64]; /* "slave:line", "all", or "group:<id>" */
	char action[16]; /* "on", "off", "reset" */
	int last_fired_key; /* YYYYMMDD*1440 + h*60 + m */
};

struct ping_rule {
	int enabled;
	char name[64];
	char host[64];
	int interval;      /* seconds between pings */
	int fail_threshold;/* consecutive fails before action */
	int cooldown;      /* seconds after trigger before re-arming */
	char target[64];   /* "slave:line" or "group:<id>" */
	char action[16];   /* "reset", "off", "on" */

	int fail_count;
	time_t last_check;
	time_t cooldown_until;
	int last_ok;
};

struct threshold_rule {
	int enabled;
	char name[64];
	char metric[24];   /* total_power, total_current, voltage_high, voltage_low, temp, io */
	int channel;       /* 1..3 for temp, 1..8 for io */
	double value;      /* threshold value */
	char target[64];   /* "slave:line", "all", "group:<id>", or "" (alarm only) */
	char action[16];   /* "alarm_only", "off", "on", "reset" */
	int cooldown;

	int triggered;
	time_t cooldown_until;
};

struct history_point {
	uint32_t ts;
	float voltage;
	float current;
	float power;
	float energy;
};

struct ext_modbus_cfg {
	int tcp_enabled;
	int tcp_port;
	int rtu_enabled;
	char rtu_device[64];
	int rtu_baudrate;
	int slave_id;
};

struct pdu_ctx {
	char device[64];
	int baudrate;
	int poll_interval;
	int buzzer_gpio;
	int buzzer_enabled;
	int buzzer_manual;
	int buzzer_fd;
	int buzzer_state;
	double temp_alarm_high;
	double power_alarm_high;
	double current_alarm_high;

	int alarm_active;
	char alarm_reason[128];

	int num_boards;
	struct board_state boards[MAX_BOARDS];
	struct sensor_state sensor;

	int num_groups;
	struct pdu_group groups[MAX_GROUPS];
	int num_timers;
	struct timer_rule timers[MAX_TIMER_RULES];
	int num_pings;
	struct ping_rule pings[MAX_PING_RULES];
	int num_thresholds;
	struct threshold_rule thresholds[MAX_THRESH_RULES];

	struct history_point history[HISTORY_MAX_POINTS];
	int hist_head;
	int hist_count;
	time_t last_hist_sample;

	struct ext_modbus_cfg ext_mb;
	pthread_mutex_t lock;

	modbus_t *mb;
	struct ubus_context *ubus;
	struct uloop_timeout poll_timer;
	struct uloop_timeout rule_timer;
	time_t last_poll;
};

extern struct pdu_ctx g_pdu;

int pdu_set_outlet_by_global(int global_id, int state, const char *who);
void ext_modbus_start(struct pdu_ctx *p);
void ext_modbus_stop(void);

#endif
