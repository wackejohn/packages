#!/usr/bin/ucode
'use strict';

import * as fs from 'fs';
import * as uci from 'uci';

const RUNTIME_DIR = '/var/run/mwan3/config';
const RUNTIME_FILE = RUNTIME_DIR + '/mwan3';
const ETC_FILE = '/etc/config/mwan3';

const V6_ONLY_OPTS = {
	ipv6_interface: true,
	track_ip6: true,
	snat6: true,
	ipv6_translate_pool: true,
	ipv6_translate_ula: true,
	ipv6_failover_type: true,
	ipv6_enabled: true
};

const V4_ONLY_OPTS = {
	track_gateway: true
};

function is_ipv6_addr(s) {
	return type(s) == 'string' && index(s, ':') >= 0;
}

function uci_escape(v) {
	return replace('' + v, /'/g, "'\\''");
}

function format_section(stype, sname, data) {
	let lines = [];
	if (sname && !match(sname, /^cfg[0-9a-f]{6}$/))
		push(lines, `config ${stype} '${uci_escape(sname)}'`);
	else
		push(lines, `config ${stype}`);

	for (let k, v in data) {
		if (substr(k, 0, 1) == '.')
			continue;
		if (type(v) == 'array') {
			for (let item in v)
				push(lines, `\tlist ${k} '${uci_escape(item)}'`);
		} else if (v != null && v !== '') {
			push(lines, `\toption ${k} '${uci_escape(v)}'`);
		}
	}
	return join('\n', lines) + '\n';
}

function make_v6_member_name(mname, v4iface, v6iface) {
	let prefix = v4iface + '_';
	if (substr(mname, 0, length(prefix)) == prefix)
		return v6iface + '_' + substr(mname, length(prefix));
	return mname + '_6';
}

function do_compile() {
	if (!fs.stat(RUNTIME_DIR))
		system(['mkdir', '-p', RUNTIME_DIR]);

	let cur = uci.cursor('/etc/config');
	let all = cur.get_all('mwan3');
	if (!all)
		return false;

	// Preserve section order via cur.foreach
	let order = [];
	for (let stype in ['globals', 'interface', 'member', 'policy', 'rule', 'ipset', 'list_update']) {
		cur.foreach('mwan3', stype, function(s) {
			push(order, { type: stype, name: s['.name'], data: s });
		});
	}
	// Also capture any other section types
	let seen = {};
	for (let item in order) seen[item.name] = true;
	for (let name, s in all) {
		if (!seen[name])
			push(order, { type: s['.type'], name, data: s });
	}

	// Pass 1: discover dual-stack interfaces (family == 'both')
	let dual_ifaces = {}; // v4name -> v6name
	let explicit_ifaces = {};
	for (let item in order) {
		if (item.type == 'interface') {
			explicit_ifaces[item.name] = true;
			if ((item.data.family || 'ipv4') == 'both') {
				let v6name = item.data.ipv6_interface || (item.name + '_6');
				dual_ifaces[item.name] = v6name;
			}
		}
	}

	// Pass 2: discover dual-stack members
	let dual_members = {}; // v4member -> v6member
	let explicit_members = {};
	for (let item in order) {
		if (item.type == 'member') {
			explicit_members[item.name] = true;
			let iface = item.data.interface || '';
			if (dual_ifaces[iface]) {
				dual_members[item.name] = make_v6_member_name(item.name, iface, dual_ifaces[iface]);
			}
		}
	}

	// Pass 3: emit expanded UCI file
	let out = [];
	for (let item in order) {
		if (item.type == 'interface' && dual_ifaces[item.name]) {
			let v4 = {};
			let v6 = {};
			let v6name = dual_ifaces[item.name];
			let v6_enabled = (item.data.ipv6_enabled != null) ? item.data.ipv6_enabled : (item.data.enabled || '0');

			for (let k, v in item.data) {
				if (substr(k, 0, 1) == '.') continue;
				if (k == 'family') continue;
				if (k == 'track_ip') {
					let arr = (type(v) == 'array') ? v : [v];
					let v4t = filter(arr, x => !is_ipv6_addr(x));
					let v6t = filter(arr, x => is_ipv6_addr(x));
					if (length(v4t) > 0) v4.track_ip = v4t;
					if (length(v6t) > 0 && !item.data.track_ip6) v6.track_ip = v6t;
					continue;
				}
				if (k == 'track_ip6') {
					v6.track_ip = (type(v) == 'array') ? v : [v];
					continue;
				}
				if (V6_ONLY_OPTS[k] || match(k, /^ipv6_translate_prefix_/)) {
					if (k != 'ipv6_interface' && k != 'ipv6_enabled')
						v6[k] = v;
					continue;
				}
				if (V4_ONLY_OPTS[k]) {
					v4[k] = v;
					continue;
				}
				// Shared option
				v4[k] = v;
				v6[k] = v;
			}
			v4.family = 'ipv4';
			v6.family = 'ipv6';
			v6.enabled = v6_enabled;

			push(out, format_section('interface', item.name, v4));
			if (!explicit_ifaces[v6name])
				push(out, format_section('interface', v6name, v6));
		} else if (item.type == 'member' && dual_members[item.name]) {
			push(out, format_section('member', item.name, item.data));
			let m6name = dual_members[item.name];
			if (!explicit_members[m6name]) {
				let m6 = {};
				for (let k, v in item.data) {
					if (substr(k, 0, 1) == '.') continue;
					m6[k] = v;
				}
				m6.interface = dual_ifaces[item.data.interface];
				push(out, format_section('member', m6name, m6));
			}
		} else if (item.type == 'policy') {
			let p = {};
			for (let k, v in item.data) {
				if (substr(k, 0, 1) == '.') continue;
				if (k == 'use_member') {
					let arr = (type(v) == 'array') ? v : [v];
					let expanded = [];
					let has = {};
					for (let m in arr) {
						if (!has[m]) { push(expanded, m); has[m] = true; }
						let m6 = dual_members[m];
						if (m6 && !has[m6]) { push(expanded, m6); has[m6] = true; }
					}
					p.use_member = expanded;
				} else {
					p[k] = v;
				}
			}
			push(out, format_section('policy', item.name, p));
		} else {
			push(out, format_section(item.type, item.name, item.data));
		}
	}

	let tmp = RUNTIME_FILE + '.tmp';
	let f = fs.open(tmp, 'w');
	if (!f) return false;
	f.write(join('\n', out));
	f.close();
	fs.rename(tmp, RUNTIME_FILE);
	return true;
}

function do_migrate() {
	let cur = uci.cursor('/etc/config');
	let all = cur.get_all('mwan3');
	if (!all) {
		print("No /etc/config/mwan3 found\n");
		return false;
	}

	// Backup original config
	let raw = fs.readfile(ETC_FILE);
	if (raw && !fs.stat(ETC_FILE + '.pre-dualstack.bak')) {
		let bf = fs.open(ETC_FILE + '.pre-dualstack.bak', 'w');
		if (bf) { bf.write(raw); bf.close(); }
	}

	// Find paired <name> (ipv4) + <name>_6 (ipv6)
	let pairs = {}; // v4 -> v6
	let v6_remove = {};
	cur.foreach('mwan3', 'interface', function(s) {
		let name = s['.name'];
		if ((s.family || 'ipv4') == 'ipv4' && !match(name, /_6$/)) {
			let c6 = name + '_6';
			if (all[c6] && all[c6]['.type'] == 'interface' && (all[c6].family || 'ipv4') == 'ipv6') {
				pairs[name] = c6;
				v6_remove[c6] = true;
			}
		}
	});

	if (length(keys(pairs)) == 0) {
		print("No paired <iface>/<iface>_6 interfaces to migrate.\n");
		do_compile();
		return true;
	}

	// Merge v6 interface into v4 interface
	for (let v4, v6 in pairs) {
		let s6 = all[v6];
		cur.set('mwan3', v4, 'family', 'both');
		cur.set('mwan3', v4, 'ipv6_interface', v6);
		if (s6.enabled != null && s6.enabled != all[v4].enabled)
			cur.set('mwan3', v4, 'ipv6_enabled', s6.enabled);
		if (s6.track_ip)
			cur.set('mwan3', v4, 'track_ip6', s6.track_ip);
		for (let k, v in s6) {
			if (k == 'snat6' || k == 'ipv6_translate_pool' || k == 'ipv6_translate_ula' || match(k, /^ipv6_translate_prefix_/))
				cur.set('mwan3', v4, k, v);
		}
		cur.delete('mwan3', v6);
	}

	// Find paired members on v6 interfaces that match a v4 member with same metric & weight
	let v4_members = {}; // iface|metric|weight -> member_name
	cur.foreach('mwan3', 'member', function(m) {
		if (pairs[m.interface]) {
			let k = `${m.interface}|${m.metric || '1'}|${m.weight || '1'}`;
			v4_members[k] = m['.name'];
		}
	});

	let m6_remove = {};
	cur.foreach('mwan3', 'member', function(m) {
		if (v6_remove[m.interface]) {
			let v4 = substr(m.interface, 0, length(m.interface) - 2);
			let k = `${v4}|${m.metric || '1'}|${m.weight || '1'}`;
			if (v4_members[k])
				m6_remove[m['.name']] = true;
		}
	});

	for (let m6 in keys(m6_remove))
		cur.delete('mwan3', m6);

	// Clean redundant v6 members from policies
	cur.foreach('mwan3', 'policy', function(p) {
		if (!p.use_member) return;
		let arr = (type(p.use_member) == 'array') ? p.use_member : [p.use_member];
		let cleaned = filter(arr, m => !m6_remove[m]);
		if (length(cleaned) != length(arr))
			cur.set('mwan3', p['.name'], 'use_member', cleaned);
	});

	cur.commit('mwan3');
	do_compile();
	print(`Migrated ${length(keys(pairs))} dual-stack interfaces and ${length(keys(m6_remove))} paired members.\n`);
	return true;
}

let cmd = ARGV[0] || 'compile';
if (cmd == 'compile') {
	exit(do_compile() ? 0 : 1);
} else if (cmd == 'migrate') {
	exit(do_migrate() ? 0 : 1);
} else {
	warn(`Usage: ${ARGV[0]} [compile|migrate]\n`);
	exit(2);
}
