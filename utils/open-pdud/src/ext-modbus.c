// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * External Modbus TCP (and optional RTU) slave server for open-pdud.
 *
 * Register Map:
 *   Coils (FC 0x01 / 0x05):
 *     0..N-1 : Global outlet #1..#N state (0=OFF, 1=ON)
 *   Input Registers (FC 0x04):
 *     0      : Voltage * 10 (V)
 *     1      : Total Current * 10 (A)
 *     2      : Total Power (W)
 *     3      : Frequency * 10 (Hz)
 *     4..5   : Total Energy * 100 (uint32 BE, 0.01 kWh)
 *     6      : Online board count
 *     7      : Alarm active (0/1)
 *     10..15 : Temp/Hum #1..#3 (temp*10, hum*10; 0xFFFF if offline)
 *     16..23 : Digital IO #1..#8 (0/1; 0xFFFF if offline)
 *     100 + i*4 .. 103 + i*4 : Outlet #(i+1) Power(W), Current*10(A), Energy*100(u32 BE)
 */

#include <arpa/inet.h>
#include <errno.h>
#include <modbus.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <syslog.h>
#include <unistd.h>

#include "open-pdud.h"

#define EXT_MAX_COILS 32
#define EXT_MAX_IREGS 200

static volatile int g_ext_running = 0;
static pthread_t g_tcp_thread;
static int g_tcp_started = 0;

static void fill_mapping(struct pdu_ctx *p, modbus_mapping_t *map)
{
	double voltage = 0.0, freq = 0.0, tcurr = 0.0, tpwr = 0.0, teng = 0.0;
	int online_b = 0;

	pthread_mutex_lock(&p->lock);

	memset(map->tab_bits, 0, EXT_MAX_COILS);
	memset(map->tab_input_registers, 0, EXT_MAX_IREGS * sizeof(uint16_t));

	for (int i = 0; i < p->num_boards; i++) {
		struct board_state *bd = &p->boards[i];
		if (!bd->enabled)
			continue;
		if (bd->online) {
			if (online_b == 0) {
				voltage = bd->voltage;
				freq = bd->freq;
			}
			tcurr += bd->current;
			tpwr += bd->power;
			teng += bd->energy;
			online_b++;
		}
		for (int j = 0; j < bd->lines; j++) {
			struct outlet_state *o = &bd->outlets[j];
			int idx = o->global_id - 1;
			if (idx < 0 || idx >= EXT_MAX_COILS)
				continue;
			map->tab_bits[idx] = o->state ? 1 : 0;
			int r = 100 + idx * 4;
			if (r + 3 < EXT_MAX_IREGS) {
				uint32_t e100 = (uint32_t)(o->energy * 100.0);
				map->tab_input_registers[r + 0] = (uint16_t)(o->power);
				map->tab_input_registers[r + 1] = (uint16_t)(o->current * 10.0);
				map->tab_input_registers[r + 2] = (uint16_t)(e100 >> 16);
				map->tab_input_registers[r + 3] = (uint16_t)(e100 & 0xFFFF);
			}
		}
	}

	uint32_t te100 = (uint32_t)(teng * 100.0);
	map->tab_input_registers[0] = (uint16_t)(voltage * 10.0);
	map->tab_input_registers[1] = (uint16_t)(tcurr * 10.0);
	map->tab_input_registers[2] = (uint16_t)(tpwr);
	map->tab_input_registers[3] = (uint16_t)(freq * 10.0);
	map->tab_input_registers[4] = (uint16_t)(te100 >> 16);
	map->tab_input_registers[5] = (uint16_t)(te100 & 0xFFFF);
	map->tab_input_registers[6] = (uint16_t)online_b;
	map->tab_input_registers[7] = (uint16_t)(p->alarm_active ? 1 : 0);

	for (int i = 0; i < MAX_TEMP_CH; i++) {
		if (p->sensor.online && p->sensor.temp[i].online) {
			map->tab_input_registers[10 + i * 2] = (uint16_t)(p->sensor.temp[i].temp * 10.0);
			map->tab_input_registers[11 + i * 2] = (uint16_t)(p->sensor.temp[i].humidity * 10.0);
		} else {
			map->tab_input_registers[10 + i * 2] = 0xFFFF;
			map->tab_input_registers[11 + i * 2] = 0xFFFF;
		}
	}

	for (int i = 0; i < MAX_IO_CH; i++) {
		if (p->sensor.online && p->sensor.io[i].online)
			map->tab_input_registers[16 + i] = (uint16_t)p->sensor.io[i].state;
		else
			map->tab_input_registers[16 + i] = 0xFFFF;
	}

	pthread_mutex_unlock(&p->lock);
}

static void *ext_tcp_worker(void *arg)
{
	struct pdu_ctx *p = (struct pdu_ctx *)arg;
	int port = p->ext_mb.tcp_port > 0 ? p->ext_mb.tcp_port : 502;
	modbus_t *ctx = modbus_new_tcp("0.0.0.0", port);
	modbus_mapping_t *map;
	int srv_sock;
	fd_set refset, rdset;
	int fdmax;

	if (!ctx) {
		syslog(LOG_ERR, "ext_modbus: modbus_new_tcp(:%d) failed", port);
		return NULL;
	}

	srv_sock = modbus_tcp_listen(ctx, 4);
	if (srv_sock < 0) {
		syslog(LOG_ERR, "ext_modbus: listen :%d failed: %s", port, strerror(errno));
		modbus_free(ctx);
		return NULL;
	}

	map = modbus_mapping_new(EXT_MAX_COILS, 0, 0, EXT_MAX_IREGS);
	if (!map) {
		close(srv_sock);
		modbus_free(ctx);
		return NULL;
	}

	syslog(LOG_INFO, "ext_modbus: Modbus TCP slave listening on port %d", port);

	FD_ZERO(&refset);
	FD_SET(srv_sock, &refset);
	fdmax = srv_sock;

	while (g_ext_running) {
		struct timeval tv = { 1, 0 };
		rdset = refset;
		int rc = select(fdmax + 1, &rdset, NULL, NULL, &tv);
		if (rc <= 0)
			continue;

		for (int fd = 0; fd <= fdmax; fd++) {
			if (!FD_ISSET(fd, &rdset))
				continue;

			if (fd == srv_sock) {
				struct sockaddr_in cli;
				socklen_t clilen = sizeof(cli);
				int cfd = accept(srv_sock, (struct sockaddr *)&cli, &clilen);
				if (cfd >= 0) {
					FD_SET(cfd, &refset);
					if (cfd > fdmax)
						fdmax = cfd;
				}
			} else {
				uint8_t query[MODBUS_TCP_MAX_ADU_LENGTH];
				modbus_set_socket(ctx, fd);
				int qlen = modbus_receive(ctx, query);
				if (qlen > 0) {
					int hdr = modbus_get_header_length(ctx);
					uint8_t fc = query[hdr];

					/* Intercept FC 0x05 (Write Single Coil) to control real outlet */
					if (fc == 0x05 && qlen >= hdr + 5) {
						uint16_t addr = ((uint16_t)query[hdr + 1] << 8) | query[hdr + 2];
						uint16_t val = ((uint16_t)query[hdr + 3] << 8) | query[hdr + 4];
						pdu_set_outlet_by_global(addr + 1, val ? 1 : 0, "ext_modbus_tcp");
					}

					fill_mapping(p, map);
					modbus_reply(ctx, query, qlen, map);
				} else {
					close(fd);
					FD_CLR(fd, &refset);
				}
			}
		}
	}

	for (int fd = 0; fd <= fdmax; fd++) {
		if (FD_ISSET(fd, &refset))
			close(fd);
	}
	modbus_mapping_free(map);
	modbus_free(ctx);
	syslog(LOG_INFO, "ext_modbus: Modbus TCP slave stopped");
	return NULL;
}

void ext_modbus_start(struct pdu_ctx *p)
{
	ext_modbus_stop();
	if (!p->ext_mb.tcp_enabled)
		return;
	g_ext_running = 1;
	if (pthread_create(&g_tcp_thread, NULL, ext_tcp_worker, p) == 0)
		g_tcp_started = 1;
	else
		g_ext_running = 0;
}

void ext_modbus_stop(void)
{
	if (!g_tcp_started)
		return;
	g_ext_running = 0;
	pthread_join(g_tcp_thread, NULL);
	g_tcp_started = 0;
}
