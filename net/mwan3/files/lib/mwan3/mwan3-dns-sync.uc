#!/usr/bin/env ucode
'use strict';

import * as fs from 'fs';
import * as uci from 'uci';
import * as ubus from 'ubus';
import { log_open, log_msg } from 'mwan3.common';

const LOCK_FILE = '/var/lock/mwan3-dns-sync.lock';
const STATE_DIR = '/tmp/mwan3_dns_state';

const ISP_DEFAULTS = {
	chinatelecom: {
		prio: 1,
		fallback_dns: '218.4.4.4 218.2.2.2 240e:5a::6666 240e:5b::6666'
	},
	chinaunicom: {
		prio: 2,
		fwd_zone: 'cu.',
		fwd_port: '6055',
		fallback_dns: '221.6.4.66 58.240.57.33 2408:8888::8 2408:8000:aaaa::',
		nftset_v4: 'cu',
		nftfile_v4: '/etc/mwan3nftset/unicom.txt',
		nftset_v6: 'cuv6',
		nftfile_v6: '/etc/mwan3nftset/unicom6.txt'
	},
	chinamobile: {
		prio: 3,
		fwd_zone: 'cm.',
		fwd_port: '6056',
		fallback_dns: '112.4.0.55 221.131.143.69 2409:8020:2000::88 2409:8020:2000::8',
		nftset_v4: 'cmcc',
		nftfile_v4: '/etc/mwan3nftset/cmcc.txt',
		nftset_v6: 'cmccv6',
		nftfile_v6: '/etc/mwan3nftset/cmcc6.txt'
	},
	chinabroadnet: {
		prio: 4,
		fallback_dns: '223.5.5.5 119.29.29.29 2400:3200::1 240c::6666'
	},
	lte: {
		prio: 5,
		fallback_dns: '218.4.4.4 218.2.2.2 240e:5a::6666 240e:5b::6666'
	}
};

log_open('mwan3-dns-sync');

let lock_fp = fs.open(LOCK_FILE, 'w');
if (!lock_fp || !lock_fp.lock('x')) {
	log_msg('err', 'Failed to acquire lock ' + LOCK_FILE);
	exit(1);
}

fs.mkdir(STATE_DIR);

let mwan3_ctx = uci.cursor(fs.stat('/var/run/mwan3_config/mwan3') ? '/var/run/mwan3_config' : '/etc/config');
let ctx = uci.cursor();
let cfg = mwan3_ctx.get_all('mwan3');
if (!cfg)
	exit(0);

let globals = cfg.globals || {};
let unbound_ctl = globals.unbound_control || '/usr/sbin/unbound-control';
let resolv_auto = globals.resolv_auto || '/tmp/resolv.conf.d/resolv.conf.auto';
let global_fallback_dns = globals.fallback_dns || '223.5.5.5 119.29.29.29 2400:3200::1 240c::6666';
let gfw_zone = globals.gfw_zone || 'gfw.';
let gfw_port = globals.gfw_port || '6054';
let gfw_dns = globals.gfw_dns || '8.8.8.8 8.8.4.4 2001:4860:4860::8888 2001:4860:4860::8844';

let ub_cfg = ctx.get_all('unbound') || {};
let ub_zone_servers = {};
let ub_isp_servers = {};
for (let secname, usec in ub_cfg) {
	if (type(usec) != 'object' || usec['.type'] != 'zone' || usec.enabled == '0')
		continue;
	let srvs = type(usec.server) == 'array' ? usec.server : (usec.server ? split(trim(usec.server), /\s+/) : []);
	if (length(srvs) == 0)
		continue;
	let srv_str = join(' ', srvs);
	let znames = type(usec.zone_name) == 'array' ? usec.zone_name : (usec.zone_name ? split(trim(usec.zone_name), /\s+/) : []);
	for (let zn in znames)
		ub_zone_servers[zn] = srv_str;
	if (usec.isp && length(usec.isp) > 0)
		ub_isp_servers[usec.isp] = srv_str;
}
if (ub_zone_servers[gfw_zone])
	gfw_dns = ub_zone_servers[gfw_zone];

let ubus_conn = ubus.connect();
let mwan3_status = ubus_conn ? ubus_conn.call('mwan3', 'status') : null;
let mwan3_ifaces = (mwan3_status && mwan3_status.interfaces) ? mwan3_status.interfaces : null;

function is_iface_online(iface) {
	if (mwan3_ifaces) {
		if (mwan3_ifaces[iface] && mwan3_ifaces[iface].status == 'online')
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
		return 0;
	let out = p.read('all');
	let rc = p.close();
	if (rc != 0)
		return 0;
	if (index(out, 'elements =') >= 0)
		return 2;
	return 1;
}

function sync_nft_set(set_name, file_path, want_loaded) {
	if (!set_name || length(set_name) == 0)
		return;

	let st = nft_set_state(set_name);
	if (want_loaded) {
		if (!file_path || !fs.stat(file_path))
			return;
		if (st == 2)
			return;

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

function get_iface_mark(iface) {
	let p = fs.popen('nft list chain inet mwan3 ' + shell_quote('mwan3_iface_in_' + iface) + ' 2>/dev/null', 'r');
	if (!p)
		return null;
	let out = p.read('all');
	p.close();
	let m = match(out, /meta mark set meta mark & (0x[0-9a-fA-F]+) \| (0x[0-9a-fA-F]+)/);
	if (m)
		return { mask: m[1], val: m[2] };
	return null;
}

function split_v4_v6_ips(dns_list) {
	let v4 = [];
	let v6 = [];
	let seen = {};
	for (let raw in dns_list) {
		for (let tok in split(trim(raw), /\s+/)) {
			let ip = split(tok, /[@#]/)[0];
			if (length(ip) == 0 || seen[ip])
				continue;
			seen[ip] = true;
			if (index(ip, ':') >= 0)
				push(v6, ip);
			else if (match(ip, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/))
				push(v4, ip);
		}
	}
	return { v4, v6 };
}

function sync_mwan3_dns_routes(isps_list, primary_isp_name, primary_dns_str, gfw_dns_str) {
	let p = fs.popen('nft list chain inet mwan3 mwan3_rules 2>/dev/null', 'r');
	if (!p)
		return;
	let rules_out = p.read('all');
	if (p.close() != 0)
		return;

	let nft_lines = [
		'add chain inet mwan3 mwan3_isp_dns',
		'flush chain inet mwan3 mwan3_isp_dns'
	];

	for (let isp in isps_list) {
		let dns_for_isp = (isp.name == primary_isp_name && length(primary_dns_str) > 0) ? primary_dns_str : isp.dns_str;
		if (!isp.online || length(dns_for_isp) == 0)
			continue;
		let ips = split_v4_v6_ips([dns_for_isp]);
		let mark_v4 = null;
		let mark_v6 = null;
		for (let iface in isp.ifaces) {
			if (!is_iface_online(iface))
				continue;
			let isec = cfg[iface];
			let fam = (isec && isec.family) ? isec.family : (match(iface, /_6$/) ? 'ipv6' : 'ipv4');
			if (fam == 'ipv6') {
				if (!mark_v6)
					mark_v6 = get_iface_mark(iface);
			} else {
				if (!mark_v4)
					mark_v4 = get_iface_mark(iface);
			}
		}
		if (mark_v4 && length(ips.v4) > 0)
			push(nft_lines, sprintf('add rule inet mwan3 mwan3_isp_dns ip daddr { %s } meta mark & 0x0000ff00 == 0x00000000 meta mark set meta mark & %s | %s', join(', ', ips.v4), mark_v4.mask, mark_v4.val));
		if (mark_v6 && length(ips.v6) > 0)
			push(nft_lines, sprintf('add rule inet mwan3 mwan3_isp_dns ip6 daddr { %s } meta mark & 0x0000ff00 == 0x00000000 meta mark set meta mark & %s | %s', join(', ', ips.v6), mark_v6.mask, mark_v6.val));
	}

	let gfw_policy = globals.gfw_policy || '';
	if (length(gfw_policy) == 0) {
		for (let rname in ['AntiGFW_DNS', 'GFW_4', 'GFW_6']) {
			if (cfg[rname] && cfg[rname].use_policy) {
				gfw_policy = cfg[rname].use_policy;
				break;
			}
		}
	}
	if (length(gfw_policy) > 0 && length(gfw_dns_str) > 0) {
		if (system('nft list chain inet mwan3 ' + shell_quote('mwan3_policy_' + gfw_policy) + ' >/dev/null 2>&1') == 0) {
			let gips = split_v4_v6_ips([gfw_dns_str]);
			if (length(gips.v4) > 0)
				push(nft_lines, sprintf('add rule inet mwan3 mwan3_isp_dns ip daddr { %s } meta mark & 0x0000ff00 == 0x00000000 jump %s', join(', ', gips.v4), 'mwan3_policy_' + gfw_policy));
			if (length(gips.v6) > 0)
				push(nft_lines, sprintf('add rule inet mwan3 mwan3_isp_dns ip6 daddr { %s } meta mark & 0x0000ff00 == 0x00000000 jump %s', join(', ', gips.v6), 'mwan3_policy_' + gfw_policy));
		}
	}

	if (index(rules_out, 'jump mwan3_isp_dns') < 0)
		push(nft_lines, 'insert rule inet mwan3 mwan3_rules position 0 jump mwan3_isp_dns');

	let tmp_nft = STATE_DIR + '/isp_dns.nft';
	let fp = fs.open(tmp_nft, 'w');
	if (fp) {
		fp.write(join('\n', nft_lines) + '\n');
		fp.close();
		if (system('nft -f ' + shell_quote(tmp_nft) + ' 2>/dev/null') != 0)
			log_msg('err', 'Failed to apply mwan3_isp_dns nft rules');
		fs.unlink(tmp_nft);
	}
}

function sync_telegram_nftsets() {
	let lu = cfg.list_update || {};
	let set_v4 = (lu.gfw_nftset_v4 && length(trim(lu.gfw_nftset_v4)) > 0) ? trim(lu.gfw_nftset_v4) : 'gfwlist';
	let set_v6 = (lu.gfw_nftset_v6 && length(trim(lu.gfw_nftset_v6)) > 0) ? trim(lu.gfw_nftset_v6) : 'gfwlist6';
	let v4 = [];
	let v6 = [];
	for (let fpath in ['/etc/mwan3nftset/telegram.txt', '/etc/mwan3nftset/telegram6.txt']) {
		let content = fs.readfile(fpath);
		if (!content) continue;
		for (let line in split(content, '\n')) {
			line = trim(line);
			if (length(line) == 0 || substr(line, 0, 1) == '#')
				continue;
			if (index(line, ':') >= 0)
				push(v6, line);
			else if (match(line, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+/))
				push(v4, line);
		}
	}
	for (let pair in [[set_v4, v4], [set_v6, v6]]) {
		let sname = pair[0];
		let elems = pair[1];
		if (length(elems) == 0)
			continue;
		if (system('nft list set inet mwan3 ' + shell_quote(sname) + ' >/dev/null 2>&1') != 0)
			continue;
		let tmp_nft = STATE_DIR + '/tg_' + sname + '.nft';
		let fp = fs.open(tmp_nft, 'w');
		if (fp) {
			fp.write('add element inet mwan3 ' + sname + ' {\n' + join(',\n', elems) + '\n}\n');
			fp.close();
			system('nft -f ' + shell_quote(tmp_nft) + ' 2>/dev/null');
			fs.unlink(tmp_nft);
		}
	}
}

/* Group mwan3 interfaces by option 'isp' (also strip _6 suffix if user tagged only v4 or both) */
let isp_groups = {};

for (let iface, sec in cfg) {
	if (type(sec) != 'object' || sec['.type'] != 'interface')
		continue;
	if (sec.enabled == '0' || !sec.isp || length(sec.isp) == 0)
		continue;

	let isp_name = sec.isp;
	if (!isp_groups[isp_name]) {
		let def = ISP_DEFAULTS[isp_name] || {};
		isp_groups[isp_name] = {
			name: isp_name,
			prio: def.prio || 100,
			ifaces: [],
			fwd_zone: def.fwd_zone || '',
			fwd_port: def.fwd_port || '',
			fallback_dns: ub_isp_servers[isp_name] || (def.fwd_zone && ub_zone_servers[def.fwd_zone]) || def.fallback_dns || '',
			nftset_v4: def.nftset_v4 || '',
			nftfile_v4: def.nftfile_v4 || '',
			nftset_v6: def.nftset_v6 || '',
			nftfile_v6: def.nftfile_v6 || ''
		};
	}
	if (sec.isp_priority && +sec.isp_priority < isp_groups[isp_name].prio)
		isp_groups[isp_name].prio = +sec.isp_priority;

	push(isp_groups[isp_name].ifaces, iface);
}

let resolv_map = parse_resolv_auto(resolv_auto);
let isps = [];

for (let name, grp in isp_groups) {
	let online = false;
	let raw_dns = [];

	for (let iface in grp.ifaces) {
		if (is_iface_online(iface)) {
			online = true;
			if (resolv_map[iface])
				push(raw_dns, ...resolv_map[iface]);
			/* If only v4 iface was tagged with isp, also pick up matching _6 resolv entries */
			if (!match(iface, /_6$/) && resolv_map[iface + '_6'])
				push(raw_dns, ...resolv_map[iface + '_6']);
		}
	}

	let dns_arr = dedup_words(raw_dns);
	if (online && length(dns_arr) == 0 && length(grp.fallback_dns) > 0)
		dns_arr = dedup_words([grp.fallback_dns]);

	grp.online = online;
	grp.dns_str = join(' ', dns_arr);
	push(isps, grp);
}

sort(isps, (a, b) => a.prio - b.prio);

let primary_dns = '';
let primary_isp_name = '';
for (let isp in isps) {
	if (isp.online && length(isp.dns_str) > 0) {
		primary_dns = isp.dns_str;
		primary_isp_name = isp.name;
		break;
	}
}
if (length(primary_dns) == 0)
	primary_dns = join(' ', dedup_words([global_fallback_dns]));

/* Preserve extra/public DNS configured on the UCI '.' zone (they follow the active mwan3 default policy) */
if (ub_zone_servers['.']) {
	let isp_own_set = {};
	for (let isp in isps) {
		for (let d in split(isp.dns_str + ' ' + isp.fallback_dns, /\s+/)) {
			if (length(d) > 0) isp_own_set[d] = true;
		}
	}
	let extra_pub = [];
	for (let d in split(ub_zone_servers['.'], /\s+/)) {
		if (length(d) > 0 && !isp_own_set[d])
			push(extra_pub, d);
	}
	if (length(extra_pub) > 0)
		primary_dns = join(' ', dedup_words([primary_dns, ...extra_pub]));
}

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

/* Ensure all grouped DNS IPs (ISP DNS, primary public DNS, and GFW DNS) exit via their dedicated ISP/VPN policy */
sync_mwan3_dns_routes(isps, primary_isp_name, primary_dns, gfw_dns);

/* Ensure local Telegram CIDRs are loaded into gfwlist / gfwlist6 after mwan3 start/reload */
sync_telegram_nftsets();

if (ubus_conn)
	ubus_conn.disconnect();
lock_fp.close();
exit(0);
