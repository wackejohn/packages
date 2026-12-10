#!/usr/bin/env ucode
'use strict';

import * as fs from 'fs';
import * as uci from 'uci';

const LOCK_FILE = '/var/lock/mwan3-list-update.lock';
const LOG_FILE = '/var/log/mwan3-list-update.log';
const MAX_LOG_LINES = 300;
const CRON_FILE = '/etc/crontabs/root';
const CRON_TAG = '# mwan3-list-update';

const DEFAULT_ISP_BASE = 'https://china-operator-ip.yfgao.com';
const DEFAULT_GFWLIST_URL = 'https://raw.githubusercontent.com/gfwlist/gfwlist/master/gfwlist.txt';
const DEFAULT_TELEGRAM_URL = 'https://core.telegram.org/resources/cidr.txt';
const OPENSUSE_MIRROR_URLS = [
	'https://mirrorcache.opensuse.org/rest/server',
	'https://mirrorcache-us.opensuse.org/rest/server'
];

const ISP_FILES = [
	{ name: 'chinanet.txt', family: 4, min_lines: 100 },
	{ name: 'chinanet6.txt', family: 6, min_lines: 10 },
	{ name: 'unicom.txt', family: 4, min_lines: 50 },
	{ name: 'unicom6.txt', family: 6, min_lines: 10 },
	{ name: 'cmcc.txt', family: 4, min_lines: 50 },
	{ name: 'cmcc6.txt', family: 6, min_lines: 5 },
	{ name: 'china.txt', family: 4, min_lines: 500 },
	{ name: 'china6.txt', family: 6, min_lines: 50 },
	{ name: 'cernet.txt', family: 4, min_lines: 5 },
	{ name: 'cernet6.txt', family: 6, min_lines: 2 },
	{ name: 'cstnet.txt', family: 4, min_lines: 5 },
	{ name: 'cstnet6.txt', family: 6, min_lines: 1 }
];

function now_str() {
	let p = fs.popen('date "+%Y-%m-%d %H:%M:%S"', 'r');
	let s = p ? trim(p.read('all')) : '';
	if (p) p.close();
	return s;
}

function shell_quote(s) {
	return "'" + replace('' + s, "'", "'\\''") + "'";
}

function write_log(level, msg) {
	let line = sprintf('[%s] [%s] %s', now_str(), level, msg);
	system('logger -t mwan3-list-update ' + shell_quote(msg) + ' 2>/dev/null');
	fs.mkdir('/var/log');
	let existing = fs.readfile(LOG_FILE) || '';
	let lines = length(existing) > 0 ? split(trim(existing), '\n') : [];
	push(lines, line);
	if (length(lines) > MAX_LOG_LINES)
		lines = slice(lines, length(lines) - MAX_LOG_LINES);
	fs.writefile(LOG_FILE, join('\n', lines) + '\n');
}

function sync_cron(cfg_lu) {
	let enabled = (cfg_lu && cfg_lu.enabled == '1');
	let cron_expr = (cfg_lu && cfg_lu.cron && length(trim(cfg_lu.cron)) > 0) ? trim(cfg_lu.cron) : '30 4 * * *';
	fs.mkdir('/etc/crontabs');
	let content = fs.readfile(CRON_FILE) || '';
	let out = [];
	for (let line in split(content, '\n')) {
		if (index(line, CRON_TAG) >= 0)
			continue;
		if (length(trim(line)) > 0)
			push(out, line);
	}
	if (enabled)
		push(out, sprintf('%s /lib/mwan3/mwan3-list-update.uc all %s', cron_expr, CRON_TAG));
	let new_content = length(out) > 0 ? (join('\n', out) + '\n') : '';
	if (new_content != content) {
		fs.writefile(CRON_FILE, new_content);
		system('/etc/init.d/cron restart >/dev/null 2>&1');
	}
}

let ctx = uci.cursor();
let cfg_lu = ctx.get_all('mwan3', 'list_update') || {};
let action = (length(ARGV) > 0) ? ARGV[0] : 'all';

if (action == 'sync_cron') {
	sync_cron(cfg_lu);
	exit(0);
}

let lock_fp = fs.open(LOCK_FILE, 'w');
if (!lock_fp || !lock_fp.lock('x')) {
	write_log('WARN', 'Another update instance is already running, skipping.');
	exit(1);
}

let start_ts = time();
let isp_url_base = (cfg_lu.isp_url_base && length(trim(cfg_lu.isp_url_base)) > 0) ? replace(trim(cfg_lu.isp_url_base), /\/+$/, '') : DEFAULT_ISP_BASE;
let gfwlist_url = (cfg_lu.gfwlist_url && length(trim(cfg_lu.gfwlist_url)) > 0) ? trim(cfg_lu.gfwlist_url) : DEFAULT_GFWLIST_URL;
let telegram_url = (cfg_lu.telegram_url && length(trim(cfg_lu.telegram_url)) > 0) ? trim(cfg_lu.telegram_url) : DEFAULT_TELEGRAM_URL;
let gfw_port = (cfg_lu.gfw_port && length(trim(cfg_lu.gfw_port)) > 0) ? trim(cfg_lu.gfw_port) : '6054';
let gfw_set_v4 = (cfg_lu.gfw_nftset_v4 && length(trim(cfg_lu.gfw_nftset_v4)) > 0) ? trim(cfg_lu.gfw_nftset_v4) : 'gfwlist';
let gfw_set_v6 = (cfg_lu.gfw_nftset_v6 && length(trim(cfg_lu.gfw_nftset_v6)) > 0) ? trim(cfg_lu.gfw_nftset_v6) : 'gfwlist6';
let do_isp = (action == 'nftset' || (action == 'all' && cfg_lu.update_isp != '0'));
let do_gfw = (action == 'gfwlist' || (action == 'all' && cfg_lu.update_gfwlist != '0'));

function fetch_url(url, dest_path) {
	let cmd = '';
	if (fs.access('/usr/bin/curl', 'x'))
		cmd = sprintf('/usr/bin/curl -fsSL --retry 2 --connect-timeout 15 --max-time 60 -o %s %s 2>/dev/null', shell_quote(dest_path), shell_quote(url));
	else if (fs.access('/usr/bin/wget', 'x'))
		cmd = sprintf('/usr/bin/wget -q -T 30 -O %s %s 2>/dev/null', shell_quote(dest_path), shell_quote(url));
	else
		cmd = sprintf('/bin/uclient-fetch -q -T 30 -O %s %s 2>/dev/null', shell_quote(dest_path), shell_quote(url));
	return system(cmd) == 0;
}

function valid_cidr(line, family) {
	if (family == 4)
		return match(line, /^[0-9]{1,3}(\.[0-9]{1,3}){3}(\/[0-9]{1,2})?$/) != null;
	if (family == 6)
		return (index(line, ':') >= 0 && match(line, /^[0-9a-fA-F:]+(\/[0-9]{1,3})?$/) != null);
	return valid_cidr(line, 4) || valid_cidr(line, 6);
}

function count_lines(path) {
	let txt = fs.readfile(path);
	if (!txt) return 0;
	let n = 0;
	for (let l in split(txt, '\n')) {
		l = trim(l);
		if (length(l) > 0 && substr(l, 0, 1) != '#')
			n++;
	}
	return n;
}

function load_cidrs_to_nft(set_name, cidrs) {
	if (length(cidrs) == 0)
		return;
	if (system('nft list set inet mwan3 ' + shell_quote(set_name) + ' >/dev/null 2>&1') != 0)
		return;
	let tmp_nft = '/tmp/mwan3_upd_' + set_name + '.nft';
	let fp = fs.open(tmp_nft, 'w');
	if (!fp) return;
	fp.write('add element inet mwan3 ' + set_name + ' {\n' + join(',\n', cidrs) + '\n}\n');
	fp.close();
	system('nft -f ' + shell_quote(tmp_nft) + ' 2>/dev/null');
	fs.unlink(tmp_nft);
}

function update_isp_nftsets() {
	write_log('INFO', 'Starting ISP nftset IP list update from ' + isp_url_base);
	fs.mkdir('/etc/mwan3nftset');
	let has_ipset_dir = fs.access('/etc/mwan3ipset', 'd');
	let updated_count = 0;
	let failed_count = 0;

	for (let item in ISP_FILES) {
		let url = isp_url_base + '/' + item.name;
		let tmp_file = '/tmp/mwan3_dl_' + item.name;
		let dst_file = '/etc/mwan3nftset/' + item.name;
		let old_cnt = count_lines(dst_file);

		if (!fetch_url(url, tmp_file)) {
			write_log('ERR', sprintf('ISP %s: download failed (%s)', item.name, url));
			fs.unlink(tmp_file);
			failed_count++;
			continue;
		}

		let raw = fs.readfile(tmp_file) || '';
		fs.unlink(tmp_file);
		let clean = [];
		for (let l in split(raw, '\n')) {
			l = trim(l);
			if (length(l) == 0 || substr(l, 0, 1) == '#')
				continue;
			if (valid_cidr(l, item.family))
				push(clean, l);
		}

		if (length(clean) < item.min_lines) {
			write_log('ERR', sprintf('ISP %s: validation failed (got %d valid CIDRs, min %d)', item.name, length(clean), item.min_lines));
			failed_count++;
			continue;
		}

		let new_content = join('\n', clean) + '\n';
		let old_content = fs.readfile(dst_file) || '';
		if (new_content != old_content) {
			fs.writefile(dst_file + '.tmp', new_content);
			fs.rename(dst_file + '.tmp', dst_file);
			if (has_ipset_dir)
				fs.writefile('/etc/mwan3ipset/' + item.name, new_content);
			write_log('INFO', sprintf('ISP %s: updated (%d -> %d CIDRs)', item.name, old_cnt, length(clean)));
			updated_count++;
		} else {
			write_log('INFO', sprintf('ISP %s: unchanged (%d CIDRs)', item.name, length(clean)));
		}
	}

	/* Update Telegram CIDRs (split IPv4 -> telegram.txt, IPv6 -> telegram6.txt) */
	let tg_tmp = '/tmp/mwan3_dl_telegram.txt';
	let tg_dst_v4 = '/etc/mwan3nftset/telegram.txt';
	let tg_dst_v6 = '/etc/mwan3nftset/telegram6.txt';
	if (fetch_url(telegram_url, tg_tmp)) {
		let raw = fs.readfile(tg_tmp) || '';
		fs.unlink(tg_tmp);
		let tg_v4 = [];
		let tg_v6 = [];
		for (let l in split(raw, '\n')) {
			l = trim(l);
			if (valid_cidr(l, 4)) push(tg_v4, l);
			else if (valid_cidr(l, 6)) push(tg_v6, l);
		}
		if (length(tg_v4) >= 5) {
			let old_v4 = count_lines(tg_dst_v4);
			let new_v4 = join('\n', tg_v4) + '\n';
			fs.writefile(tg_dst_v4 + '.tmp', new_v4);
			fs.rename(tg_dst_v4 + '.tmp', tg_dst_v4);
			if (has_ipset_dir)
				fs.writefile('/etc/mwan3ipset/telegram.txt', new_v4);
			load_cidrs_to_nft(gfw_set_v4, tg_v4);
			if (length(tg_v6) > 0) {
				let new_v6 = join('\n', tg_v6) + '\n';
				fs.writefile(tg_dst_v6 + '.tmp', new_v6);
				fs.rename(tg_dst_v6 + '.tmp', tg_dst_v6);
				if (has_ipset_dir)
					fs.writefile('/etc/mwan3ipset/telegram6.txt', new_v6);
				load_cidrs_to_nft(gfw_set_v6, tg_v6);
			}
			write_log('INFO', sprintf('Telegram CIDRs: updated (v4: %d -> %d, v6: %d)', old_v4, length(tg_v4), length(tg_v6)));
		} else {
			write_log('ERR', 'Telegram CIDRs: validation failed');
			failed_count++;
		}
	} else {
		fs.unlink(tg_tmp);
		write_log('WARN', 'Telegram CIDRs: download failed');
	}

	/* Force reload ISP nftsets via mwan3-dns-sync.uc */
	if (updated_count > 0) {
		for (let sname in ['cu', 'cuv6', 'cmcc', 'cmccv6']) {
			if (system('nft list set inet mwan3 ' + shell_quote(sname) + ' >/dev/null 2>&1') == 0)
				system('nft flush set inet mwan3 ' + shell_quote(sname) + ' 2>/dev/null');
		}
	}
	if (fs.access('/lib/mwan3/mwan3-dns-sync.uc', 'x'))
		system('/lib/mwan3/mwan3-dns-sync.uc >/dev/null 2>&1');

	write_log('INFO', sprintf('ISP nftset update finished: %d updated, %d failed', updated_count, failed_count));
}

function collect_custom_domains() {
	let custom = {};
	let content = fs.readfile('/etc/dnsmasq.d/custom.conf') || '';
	for (let line in split(content, '\n')) {
		line = trim(line);
		if (length(line) == 0 || substr(line, 0, 1) == '#')
			continue;
		let m = match(line, /^(server|nftset|address)=\/\.?([^\/]+)\//);
		if (m && length(m[2]) > 0)
			custom[lc(m[2])] = true;
	}
	return custom;
}

function update_gfwlist() {
	write_log('INFO', 'Starting GFWList update from ' + gfwlist_url);
	let tmp_b64 = '/tmp/mwan3_dl_gfwlist.b64';
	if (!fetch_url(gfwlist_url, tmp_b64)) {
		fs.unlink(tmp_b64);
		write_log('ERR', 'GFWList download failed: ' + gfwlist_url);
		return;
	}

	let b64_raw = fs.readfile(tmp_b64) || '';
	fs.unlink(tmp_b64);
	b64_raw = replace(b64_raw, /\s+/g, '');
	let decoded = b64dec(b64_raw);
	if (!decoded || length(decoded) < 1000) {
		write_log('ERR', 'GFWList base64 decode failed or content too small');
		return;
	}

	let custom_doms = collect_custom_domains();
	let exclude_doms = {};
	if (cfg_lu.exclude_domain) {
		let ex_arr = type(cfg_lu.exclude_domain) == 'array' ? cfg_lu.exclude_domain : [cfg_lu.exclude_domain];
		for (let d in ex_arr) {
			d = lc(trim(d));
			if (length(d) > 0) exclude_doms[d] = true;
		}
	}

	let domains = {};
	for (let line in split(decoded, '\n')) {
		line = trim(line);
		if (length(line) == 0) continue;
		let c0 = substr(line, 0, 1);
		if (c0 == '!' || c0 == '[' || substr(line, 0, 2) == '@@' || c0 == '/')
			continue;

		/* Strip leading ||, |https?://, . */
		line = replace(line, /^\|\|/, '');
		line = replace(line, /^\|?https?:\/\//, '');
		line = replace(line, /^\./, '');
		/* Take host before first / or : or * */
		let host = split(line, /[\/:\*\?]/)[0];
		host = lc(trim(host));
		/* Strip leading wildcard prefix */
		host = replace(host, /^\.+/, '');
		host = replace(host, /\.+$/, '');
		if (length(host) < 3 || index(host, '.') < 0)
			continue;
		/* Skip raw IPv4 addresses */
		if (match(host, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/))
			continue;
		/* Valid hostname characters */
		if (!match(host, /^[a-z0-9]([a-z0-9-]*[a-z0-9])?(\.[a-z0-9]([a-z0-9-]*[a-z0-9])?)+$/))
			continue;
		if (exclude_doms[host] || custom_doms[host])
			continue;
		domains[host] = true;
	}

	/* Add extra domains from /etc/dnsmasq_extra/extra_domain.txt and UCI */
	let extra_txt = fs.readfile('/etc/dnsmasq_extra/extra_domain.txt') || '';
	for (let l in split(extra_txt, '\n')) {
		l = lc(trim(l));
		if (length(l) > 2 && substr(l, 0, 1) != '#' && index(l, '.') > 0 && !exclude_doms[l] && !custom_doms[l])
			domains[l] = true;
	}
	if (cfg_lu.extra_domain) {
		let ext_arr = type(cfg_lu.extra_domain) == 'array' ? cfg_lu.extra_domain : [cfg_lu.extra_domain];
		for (let d in ext_arr) {
			d = lc(trim(d));
			if (length(d) > 2 && index(d, '.') > 0 && !exclude_doms[d] && !custom_doms[d])
				domains[d] = true;
		}
	}

	let dom_list = sort(keys(domains));
	if (length(dom_list) < 500) {
		write_log('ERR', sprintf('GFWList parsed too few domains (%d), aborting overwrite', length(dom_list)));
		return;
	}

	let nft_spec = sprintf('4#inet#mwan3#%s,6#inet#mwan3#%s', gfw_set_v4, gfw_set_v6);
	let out_lines = [
		'# Generated by mwan3-list-update on ' + now_str(),
		sprintf('# Domains: %d (excluded %d custom.conf overlaps)', length(dom_list), length(keys(custom_doms)))
	];
	for (let d in dom_list) {
		push(out_lines, sprintf('server=/%s/127.0.0.1#%s', d, gfw_port));
		push(out_lines, sprintf('nftset=/%s/%s', d, nft_spec));
	}

	fs.mkdir('/etc/dnsmasq.d');
	let dst_conf = '/etc/dnsmasq.d/gfwlist.conf';
	let tmp_conf = '/etc/dnsmasq.d/gfwlist.conf.new';
	let bak_conf = '/tmp/gfwlist.conf.bak';
	let old_lines = count_lines(dst_conf);
	let old_doms = int(old_lines / 2);

	fs.writefile(tmp_conf, join('\n', out_lines) + '\n');
	if (fs.access(dst_conf, 'r'))
		fs.rename(dst_conf, bak_conf);
	fs.rename(tmp_conf, dst_conf);

	if (system('dnsmasq --test >/dev/null 2>&1') != 0) {
		write_log('ERR', 'dnsmasq --test failed with new gfwlist.conf, rolling back!');
		if (fs.access(bak_conf, 'r'))
			fs.rename(bak_conf, dst_conf);
		else
			fs.unlink(dst_conf);
		return;
	}
	fs.unlink(bak_conf);

	system('/etc/init.d/dnsmasq reload >/dev/null 2>&1 || /etc/init.d/dnsmasq restart >/dev/null 2>&1');
	write_log('INFO', sprintf('GFWList updated: %d -> %d domains, dnsmasq reloaded', old_doms, length(dom_list)));
}

function update_opensuse_mirrors() {
	write_log('INFO', 'Starting openSUSE overseas mirror list update');
	let custom_doms = collect_custom_domains();
	let hosts = {};
	let tmp_json = '/tmp/mwan3_dl_opensuse_mirrors.json';

	for (let url in OPENSUSE_MIRROR_URLS) {
		if (!fetch_url(url, tmp_json)) {
			write_log('WARN', 'openSUSE mirror list download failed: ' + url);
			fs.unlink(tmp_json);
			continue;
		}
		let raw = fs.readfile(tmp_json) || '';
		fs.unlink(tmp_json);
		let parsed = null;
		try {
			parsed = json(raw);
		} catch (e) {
			write_log('WARN', 'openSUSE mirror list JSON parse failed: ' + url);
			continue;
		}
		if (type(parsed) != 'object' || type(parsed.Server) != 'array')
			continue;
		for (let s in parsed.Server) {
			if (type(s) != 'object') continue;
			if (lc(trim(s.country || '')) == 'cn') continue;
			let h = lc(trim(s.hostname || ''));
			if (length(h) == 0 || !match(h, /^[a-z0-9][a-z0-9.-]*\.[a-z]{2,}$/))
				continue;
			if (h == 'opensuse.org' || match(h, /\.opensuse\.org$/))
				continue;
			/* Skip if hostname or any parent domain is already in custom.conf */
			let skip = false;
			let parts = split(h, '.');
			for (let i = 0; i <= length(parts) - 2; i++) {
				let cand = join('.', slice(parts, i));
				if (custom_doms[cand]) {
					skip = true;
					break;
				}
			}
			if (!skip)
				hosts[h] = true;
		}
	}

	let host_list = sort(keys(hosts));
	if (length(host_list) < 50) {
		write_log('ERR', sprintf('openSUSE mirror list too small (%d), aborting overwrite', length(host_list)));
		return;
	}

	let nft_spec = sprintf('4#inet#mwan3#%s,6#inet#mwan3#%s', gfw_set_v4, gfw_set_v6);
	let out_lines = [
		'# Generated by mwan3-list-update on ' + now_str(),
		sprintf('# Overseas openSUSE MirrorCache mirrors: %d (excluding CN & custom.conf overlaps)', length(host_list))
	];
	for (let h in host_list) {
		push(out_lines, sprintf('server=/%s/127.0.0.1#%s', h, gfw_port));
		push(out_lines, sprintf('nftset=/%s/%s', h, nft_spec));
	}

	fs.mkdir('/etc/dnsmasq.d');
	let dst_conf = '/etc/dnsmasq.d/opensuse_mirrors.conf';
	let tmp_conf = '/etc/dnsmasq.d/opensuse_mirrors.conf.new';
	let bak_conf = '/tmp/opensuse_mirrors.conf.bak';
	let old_doms = int(count_lines(dst_conf) / 2);

	fs.writefile(tmp_conf, join('\n', out_lines) + '\n');
	if (fs.access(dst_conf, 'r'))
		fs.rename(dst_conf, bak_conf);
	fs.rename(tmp_conf, dst_conf);

	if (system('dnsmasq --test >/dev/null 2>&1') != 0) {
		write_log('ERR', 'dnsmasq --test failed with new opensuse_mirrors.conf, rolling back!');
		if (fs.access(bak_conf, 'r'))
			fs.rename(bak_conf, dst_conf);
		else
			fs.unlink(dst_conf);
		return;
	}
	fs.unlink(bak_conf);

	system('/etc/init.d/dnsmasq reload >/dev/null 2>&1 || /etc/init.d/dnsmasq restart >/dev/null 2>&1');
	write_log('INFO', sprintf('openSUSE overseas mirrors updated: %d -> %d domains, dnsmasq reloaded', old_doms, length(host_list)));
}

if (do_isp)
	update_isp_nftsets();
if (do_gfw) {
	update_gfwlist();
	update_opensuse_mirrors();
}
if (action == 'opensuse')
	update_opensuse_mirrors();

let elapsed = time() - start_ts;
write_log('INFO', sprintf('Update task [%s] completed in %ds', action, elapsed));
lock_fp.close();
exit(0);
