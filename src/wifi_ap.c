// SPDX-License-Identifier: AGPL-3.0-or-later
/* ap: hostapd serves the hotspot, dnsmasq hands out addresses (no gateway, no DNS). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

#define DNSMASQ_WAIT_MS 2000

/* hostapd refuses a 5 GHz channel in the world regulatory domain the driver starts in; a country lifts that */
static int hostapd_conf(char *buf, size_t n, const char *ifname, const char *sock, const net_cfg_t *c) {
    const char *wpa = *c->psk ? "wpa=2\nwpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\nwpa_passphrase=" : "";
    char five[48] = "";
    if (c->channel > 14) snprintf(five, sizeof five, "country_code=%s\nieee80211d=1\n", c->country);
    return snprintf(buf, n,
                    "interface=%s\ndriver=nl80211\nctrl_interface=%s\nssid=%s\nhw_mode=%s\nchannel=%d\n%s"
                    "ieee80211n=1\nwmm_enabled=1\nauth_algs=1\n%s%s%s",
                    ifname, sock, c->ssid, *five ? "a" : "g", c->channel, five, wpa, c->psk,
                    *c->psk ? "\n" : "");
}

static int start_hostapd(const net_cfg_t *c, const char *ifname, const char *sock, char *err, size_t n) {
    char conf[NET_PATH_MAX], text[NET_CONF_MAX];
    sys_run_path(conf, sizeof conf, "hostapd.conf");
    if (sys_write_conf(conf, text, hostapd_conf(text, sizeof text, ifname, sock, c), 1, err, n)) return -1;
    if (iface_flush(ifname, err, n)) return -1;
    const char *argv[] = { TG_WIFI_HOSTAPD, "-B", conf, NULL };
    return daemon_start("hostapd", argv, err, n);
}

/* state=ENABLED at the start of a line (the ssid[0]= line may hold any text); when hostapd_cli never answers,
 * carry on */
static int wait_enabled(const char *ifname, const char *sock, char *err, size_t n) {
    char st[512], state[64] = "no state";
    const char *argv[] = { TG_WIFI_HOSTAPD_CLI, "-p", sock, "-s", sock, "-i", ifname, "status", NULL };
    long long end = sys_ms() + TG_WIFI_AP_WAIT_MS;
    int answered = 0;
    for (;;) {
        if (sys_run(argv, 1000, st, sizeof st) == 0) {
            char v[48];
            answered = 1;
            if (cfg_value(st, "state", v, sizeof v)) {
                if (!strcmp(v, "ENABLED")) return 0;
                snprintf(state, sizeof state, "state=%s", v);
            }
        }
        if (!daemon_alive("hostapd"))
            return net_fail(err, n, "hostapd exited right after starting (its log: logcat -s hostapd)");
        if (sys_ms() >= end)
            return answered ? net_fail(err, n, "hostapd did not reach ENABLED within %d s (%s)", TG_WIFI_AP_WAIT_MS / 1000, state) : 0;
        if (sys_nap(250)) return net_fail(err, n, "interrupted");
    }
}

static int set_address(const char *ifname, char *err, size_t n) {
    char cidr[32];
    snprintf(cidr, sizeof cidr, "%s/%d", TG_WIFI_AP_ADDRESS, TG_WIFI_AP_PREFIX);
    return iface_flush(ifname, err, n) || iface_add(ifname, cidr, err, n) || iface_up(ifname, err, n) ? -1 : 0;
}

static int start_dnsmasq(const char *ifname, char *err, size_t n) {
    char conf[NET_PATH_MAX], leases[NET_PATH_MAX], pid[NET_PATH_MAX], text[NET_CONF_MAX];
    sys_run_path(conf, sizeof conf, "dnsmasq.conf");
    sys_run_path(leases, sizeof leases, "dnsmasq.leases");
    daemon_pidfile(pid, sizeof pid, "dnsmasq");
    int len = snprintf(text, sizeof text,
                       "interface=%s\nbind-interfaces\nport=0\nuser=root\ndhcp-authoritative\nno-resolv\nno-hosts\n"
                       "dhcp-range=%s,%s,%s,%s\ndhcp-option=3\ndhcp-option=6\ndhcp-leasefile=%s\npid-file=%s\n",
                       ifname, TG_WIFI_DHCP_FIRST, TG_WIFI_DHCP_LAST, TG_WIFI_AP_NETMASK, TG_WIFI_DHCP_LEASE, leases, pid);
    if (sys_write_conf(conf, text, len, 0, err, n)) return -1;
    const char *argv[] = { TG_WIFI_DNSMASQ, "-C", conf, NULL };
    return daemon_start("dnsmasq", argv, err, n);
}

/* what the host test cannot see: hostapd and dnsmasq stay up, the address is there */
static int check_running(const char *ifname, char *err, size_t n) {
    long long end = sys_ms() + DNSMASQ_WAIT_MS;
    while (!daemon_alive("dnsmasq")) {
        if (sys_ms() >= end) return net_fail(err, n, "dnsmasq is not running after start");
        if (sys_nap(100)) return net_fail(err, n, "interrupted");
    }
    if (!daemon_alive("hostapd")) return net_fail(err, n, "hostapd exited during setup (its log: logcat -s hostapd)");
    char got[INET_ADDRSTRLEN];
    if (iface_addr(ifname, got, sizeof got) < 0 || strcmp(got, TG_WIFI_AP_ADDRESS))
        return net_fail(err, n, "%s does not have %s after setup", ifname, TG_WIFI_AP_ADDRESS);
    return 0;
}

int ap_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n) {
    const char *ifname = a->ifname;
    char sock[NET_PATH_MAX];
    sys_sockets_dir(sock, sizeof sock);
    if (start_hostapd(c, ifname, sock, err, n) || wait_enabled(ifname, sock, err, n) || set_address(ifname, err, n) ||
        start_dnsmasq(ifname, err, n) || (!wifi_dry_run() && check_running(ifname, err, n)))
        return -1;
    snprintf(a->ip, sizeof a->ip, "%s", TG_WIFI_AP_ADDRESS);
    return 0;
}
