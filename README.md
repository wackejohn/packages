# OpenWrt Packages (`wacke` 分支)

基于 OpenWrt 官方 `packages` feed 的个人定制分支（`master` 分支保持与官方同步，`wacke` 分支包含个人定制与扩展软件包）。

## 核心定制

1. **nftables `mwan3` 增强**：
   - 支持原生双栈配置（`option family 'both'` + `/lib/mwan3/mwan3-expand-dualstack.uc` 运行时展开与一键迁移）；
   - 支持无 NAT66 多 WAN IPv6 源前缀路由与 1:1 NPTv6 前缀映射；
   - 新增 `mwan3-dns-sync.uc`（与 Unbound 多运营商 DNS 联动，自动维护 `mwan3_isp_dns` 出口路由与主用公共 DNS 钉选）；
   - 新增 `mwan3-list-update.uc`（运营商 IPv4/IPv6 nftset、Telegram v4/v6、GFWList 自动更新，支持 EdgeOne CN 镜像与 cron）。
2. **Unbound 多端口与 AAAA 精细过滤**：
   - `900-port-forward-and-filter-aaaa.patch`：支持按监听端口隔离转发与缓存、按端口/域名/nftset 配置 `filter-aaaa`（`has-a` / `always` / `off`）及 `flush_port`；
   - `unbound.sh` 支持 `port_filter_aaaa`、`domain_filter_aaaa` 与 `zone.fwd_port` UCI 选项。
3. **扩展软件包（整合自 `own`）**：
   - `net/`：`mosdns 5.3.4`、`chinadns-ng 2025.08.09`、`hysteria 2.14.0`、`v2ray-plugin 5.57.0`、`xray-plugin 1.8.24`、`shadowsocks-libev`、`simple-obfs`、`udp2raw`、`vlmcsd`、`p910nd-helper`、`wrtbwmon` 等；
   - `kernel/`：`oaf`（OpenAppFilter v7.0.2）、`xt_wgobfs 0.6.2`、`kmod-ipt-faketcp`；
   - `utils/`：`default-settings`、`open-app-filter`、`v2dat`、`easycwmp`、`simsun-ttf` 等。
4. **构建修复**：
   - `lang/perl` 宿主编译配置修复、`libs/libinput` 启用 `lua-plugins`。
