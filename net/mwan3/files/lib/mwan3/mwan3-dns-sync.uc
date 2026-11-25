#!/usr/bin/env ucode
'use strict';

import * as fs from 'fs';
import * as uci from 'uci';
import * as ubus from 'ubus';
import { log_open, log_msg } from 'mwan3.common';

const LOCK_FILE = '/var/lock/mwan3-dns-sync.lock';
const STATE_DIR = '/tmp/mwan3_dns_state';

log_open('mwan3-dns-sync');

let lock_fp = fs.open(LOCK_FILE, 'w');
if (!lock_fp || !lock_fp.lock('x')) {
	log_msg('err', 'Failed to acquire lock ' + LOCK_FILE);
	exit(1);
}

fs.mkdir(STATE_DIR);

let ctx = uci.cursor();
let cfg = ctx.get_all('mwan3_dns');
if (!cfg)
	exit(0);

let main_cfg = cfg.main || {};
if (main_cfg.enabled == '0')
	exit(0);

let unbound_ctl = main_cfg.unbound_control || '/usr/sbin/unbound-control';
let resolv_auto = main_cfg.resolv_auto || '/tmp/resolv.conf.d/resolv.conf.auto';
let global_fallback_dns = main_cfg.fallback_dns || '223.5.5.5 119.29.29.29 2400:3200::1 240c::6666';
let gfw_zone = main_cfg.gfw_zone || 'gfw.';
let gfw_port = main_cfg.gfw_port || '6054';
let gfw_dns = main_cfg.gfw_dns || '8.8.8.8 8.8.4.4';

let ubus_conn = ubus.connect();
let mwan3_status = ubus_conn ? ubus_conn.call('mwan3', 'status') : null;
let mwan3_ifaces = (mwan3_status && mwan3_status.interfaces) ? mwan3_status.interfaces : null;

function is_iface_online(iface) {
	if (mwan3_ifaces) {
		if (mwan3_ifaces[iface] && mwan3_ifaces[iface].status == 'online')
			return true;
		let iface6 = iface + '_6';
		if (mwan3_ifaces[iface6] && mwan3_ifaces[iface6].status == 'online')
			return true;
		return false;
	}
	if (ubus_conn) {
		let st = ubus_conn.call('network.interface.' + iface, 'status');
		if (st && st.up == true)
			return true;
	}
	return false;
}

function parse_resolv_auto(path) {
	let map = {};
	let content = fs.readfile(path);
	if (!content)
		return map;

	let cur = null;
	for (let line in split(content, '\n')) {
		line = trim(line);
		let m = match(line, /^#\s*Interface\s+(\S+)/);
		if (m) {
			cur = m[1];
			if (!map[cur])
				map[cur] = [];
			continue;
		}
		if (cur) {
			let ns = match(line, /^nameserver\s+(\S+)/);
			if (ns)
				push(map[cur], ns[1]);
		}
	}
	return map;
}

function dedup_words(arr) {
	let seen = {};
	let out = [];
	for (let item in arr) {
		for (let w in split(trim(item), /\s+/)) {
			if (length(w) > 0 && !seen[w]) {
				seen[w] = true;
				push(out, w);
			}
		}
	}
	return out;
}

function shell_quote(s) {
	return "'" + replace(s, "'", "'\\''") + "'";
}

function nft_set_state(set_name) {
	let p = fs.popen('nft list set inet mwan3 ' + shell_quote(set_name) + ' 2>/dev/null', 'r');
	if (!p)
		return 0; /* missing */
	let out = p.read('all');
	let rc = p.close();
	if (rc != 0)
		return 0; /* missing */
	if (index(out, 'elements =') >= 0)
		return 2; /* loaded with elements */
	return 1; /* exists but empty */
}

function sync_nft_set(set_name, file_path, want_loaded) {
	if (!set_name || length(set_name) == 0)
		return;

	let st = nft_set_state(set_name);
	if (want_loaded) {
		if (!file_path || !fs.stat(file_path))
			return;
		if (st == 2)
			return; /* already loaded */

		let content = fs.readfile(file_path);
		if (!content || length(trim(content)) == 0)
			return;

		let is_v6 = match(set_name, /v?6$/) ? 'ipv6_addr' : 'ipv4_addr';
		log_msg('info', sprintf('Loading nft set %s from %s', set_name, file_path));

		if (st == 0)
			system('nft add set inet mwan3 ' + shell_quote(set_name) + ' "{ type ' + is_v6 + '; flags interval; auto-merge; }" 2>/dev/null');

		let elems = [];
		for (let line in split(content, '\n')) {
			line = trim(line);
			if (length(line) > 0)
				push(elems, line);
		}
		if (length(elems) > 0) {
			let tmp_nft = '/tmp/load_' + set_name + '.nft';
			let fp = fs.open(tmp_nft, 'w');
			if (fp) {
				fp.write('add element inet mwan3 ' + set_name + ' {\n' + join(',\n', elems) + '\n}\n');
				fp.close();
				system('nft -f ' + shell_quote(tmp_nft) + ' 2>/dev/null');
				fs.unlink(tmp_nft);
			}
		}
	} else {
		if (st == 0)
			return;
		if (st == 2) {
			log_msg('info', 'Flushing offline ISP nft set ' + set_name);
			system('nft flush set inet mwan3 ' + shell_quote(set_name) + ' 2>/dev/null');
		}
		system('nft delete set inet mwan3 ' + shell_quote(set_name) + ' 2>/dev/null');
	}
}

function update_unbound_zone(state_key, zone_name, flush_port, dns_str) {
	if (!zone_name || !dns_str || length(dns_str) == 0)
		return;
	if (!fs.access(unbound_ctl, 'x'))
		return;

	let state_file = STATE_DIR + '/' + state_key + '.state';
	let prev_dns = fs.readfile(state_file);
	if (prev_dns != null)
		prev_dns = trim(prev_dns);

	if (prev_dns == dns_str)
		return;

	log_msg('info', sprintf('Updating Unbound zone [%s] (port %s) -> %s', zone_name, flush_port || 'none', dns_str));
	let cmd = shell_quote(unbound_ctl) + ' forward_add +i ' + shell_quote(zone_name) + ' ' + dns_str + ' >/dev/null 2>&1';
	if (system(cmd) == 0) {
		if (flush_port != null && length('' + flush_port) > 0)
			system(shell_quote(unbound_ctl) + ' flush_port ' + shell_quote('' + flush_port) + ' >/dev/null 2>&1');
		fs.writefile(state_file, dns_str);
	} else {
		log_msg('err', 'Failed to update Unbound zone [' + zone_name + '] via unbound-control');
	}
}

let resolv_map = parse_resolv_auto(resolv_auto);
let isps = [];

for (let name, sec in cfg) {
	if (type(sec) != 'object' || sec['.type'] != 'isp')
		continue;

	let prio = +(sec.priority || 100);
	let ifaces = type(sec.interface) == 'array' ? sec.interface : (sec.interface ? [sec.interface] : []);
	let fb_dns = sec.fallback_dns || '';

	let online = false;
	let raw_dns = [];
	for (let iface in ifaces) {
		if (is_iface_online(iface)) {
			online = true;
			if (resolv_map[iface])
				push(raw_dns, ...resolv_map[iface]);
			if (resolv_map[iface + '_6'])
				push(raw_dns, ...resolv_map[iface + '_6']);
		}
	}

	let dns_arr = dedup_words(raw_dns);
	if (online && length(dns_arr) == 0 && length(fb_dns) > 0)
		dns_arr = dedup_words([fb_dns]);

	push(isps, {
		name: name,
		prio: prio,
		online: online,
		dns_str: join(' ', dns_arr),
		fwd_zone: sec.fwd_zone || '',
		fwd_port: sec.fwd_port || '',
		nftset_v4: sec.nftset_v4 || '',
		nftfile_v4: sec.nftfile_v4 || '',
		nftset_v6: sec.nftset_v6 || '',
		nftfile_v6: sec.nftfile_v6 || ''
	});
}

sort(isps, (a, b) => a.prio - b.prio);

let primary_dns = '';
for (let isp in isps) {
	if (isp.online && length(isp.dns_str) > 0) {
		primary_dns = isp.dns_str;
		break;
	}
}
if (length(primary_dns) == 0)
	primary_dns = join(' ', dedup_words([global_fallback_dns]));

/* Update primary default zone ('.' on port 0 / 6053) */
update_unbound_zone('primary', '.', '0', primary_dns);

/* Update dedicated ISP zones and ISP nftsets */
for (let isp in isps) {
	if (length(isp.fwd_zone) > 0 && isp.fwd_zone != '.') {
		let target_dns = (isp.online && length(isp.dns_str) > 0) ? isp.dns_str : primary_dns;
		update_unbound_zone('isp_' + isp.name, isp.fwd_zone, isp.fwd_port, target_dns);
	}
	sync_nft_set(isp.nftset_v4, isp.nftfile_v4, isp.online);
	sync_nft_set(isp.nftset_v6, isp.nftfile_v6, isp.online);
}

/* Ensure GFW zone is configured */
if (length(gfw_zone) > 0 && length(gfw_dns) > 0)
	update_unbound_zone('gfw', gfw_zone, gfw_port, join(' ', dedup_words([gfw_dns])));

if (ubus_conn)
	ubus_conn.disconnect();
lock_fp.close();
exit(0);
