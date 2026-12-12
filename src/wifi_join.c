// SPDX-License-Identifier: AGPL-3.0-or-later
/* join: wpa_supplicant associates (scans are asked for explicitly: no auto scan), udhcpc takes an address
 * with this program as its script (wifi_dhcp.c), and the holder renews it (join_keep). */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

#define SCAN_EVERY_MS 6000
#define PASSIVE_SCAN_MS 5000
#define PASSIVE_SCAN_START_MS 3000

/* With a band: wpa_supplicant scans (freq_list, scan_freq) and joins (the network's freq_list) only there. No
 * background scans ever (bgscan ""): they probe every channel while the link is up. */
static int wpa_conf(char *buf, size_t n, const char *sock, const net_cfg_t *c) {
    char list[WIFI_FREQS_MAX * 5 + 1], global[sizeof list + 16] = "", net[2 * sizeof list + 32] = "";
    if (band_list(c->band, ' ', list, sizeof list)) {
        snprintf(global, sizeof global, "freq_list=%s\n", list);
        snprintf(net, sizeof net, "scan_freq=%s\nfreq_list=%s\n", list, list);
    }
    int psk = *c->psk != 0;
    return snprintf(buf, n,
                    "ctrl_interface=%s\nupdate_config=0\np2p_disabled=1\nap_scan=1\n%snetwork={\nssid=\"%s\"\nscan_ssid=1\n"
                    "%sbgscan=\"\"\n%s%s%s}\n",
                    sock, global, c->ssid, net, psk ? "key_mgmt=WPA-PSK\npsk=\"" : "key_mgmt=NONE\n", c->psk,
                    psk ? "\"\n" : "");
}

static int start_wpa_supplicant(const net_cfg_t *c, const char *ifname, const char *sock, char *err, size_t n) {
    char conf[NET_PATH_MAX], text[NET_CONF_MAX];
    sys_run_path(conf, sizeof conf, "wpa_supplicant.conf");
    if (sys_write_conf(conf, text, wpa_conf(text, sizeof text, sock, c), 1, err, n)) return -1;
    if (iface_flush(ifname, err, n) || iface_up(ifname, err, n)) return -1;
    const char *argv[] = { TG_WIFI_WPA_SUPPLICANT, "-B", "-Dnl80211", "-i", ifname, "-c", conf, NULL };
    return daemon_start("wpa_supplicant", argv, err, n);
}

/* What the holder asks every poll, straight from wpa_supplicant's control socket. wpa_cli would bind a client
 * socket in the run dir (-s: DJI's default directory is off limits) and unlink it, every second, on flash; this
 * binds an abstract-namespace name instead (autobind), which no filesystem holds. The dry run keeps the
 * command line. cli: wpa_cli's word for it; wire: the request itself. */
static int wpa_request(const char *ifname, const char *cli, const char *wire, char *out, size_t n) {
    char sock[NET_PATH_MAX];
    sys_sockets_dir(sock, sizeof sock);
    if (wifi_dry_run()) {
        const char *argv[] = { TG_WIFI_WPA_CLI, "-p", sock, "-s", sock, "-i", ifname, cli, NULL };
        return sys_run(argv, 1000, out, n);
    }
    struct sockaddr_un to = { .sun_family = AF_UNIX }, me = { .sun_family = AF_UNIX };
    if ((size_t)snprintf(to.sun_path, sizeof to.sun_path, "%s/%s", sock, ifname) >= sizeof to.sun_path) return -1;
    /* nonblocking: a wpa_supplicant that stopped reading its socket fills its queue, and a blocking send would
     * then hang the poll (and with it every other check of the holder) instead of failing this one probe */
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    ssize_t r = -1;
    if (bind(fd, (struct sockaddr *)&me, sizeof me.sun_family) == 0 && connect(fd, (struct sockaddr *)&to, sizeof to) == 0 &&
        send(fd, wire, strlen(wire), 0) == (ssize_t)strlen(wire) && poll(&p, 1, 1000) == 1 && (p.revents & POLLIN))
        r = recv(fd, out, n - 1, 0);
    close(fd);
    if (r < 0) return -1;
    out[r] = 0;
    return 0;
}

int join_freq(const char *ifname, int *lo, int *hi) {
    char st[512], f[16];
    int mhz;
    if (wpa_request(ifname, "signal_poll", "SIGNAL_POLL", st, sizeof st) == 0 && poll_span(st, &mhz, lo, hi)) return mhz;
    if (wpa_request(ifname, "status", "STATUS", st, sizeof st) || !cfg_value(st, "freq", f, sizeof f) || (mhz = atoi(f)) <= 0) return 0;
    *lo = mhz - 10;
    *hi = mhz + 10;
    return mhz;
}

int join_rssi(const char *ifname, int *dbm) {
    char st[512], v[16], *end;
    if (wpa_request(ifname, "signal_poll", "SIGNAL_POLL", st, sizeof st)) return 0;
    if (!cfg_value(st, "AVG_RSSI", v, sizeof v) && !cfg_value(st, "RSSI", v, sizeof v)) return 0;
    long d = strtol(v, &end, 10);
    if (end == v || *end || d < -127 || d > 0) return 0;
    *dbm = (int)d;
    return 1;
}

/* A passive scan of every channel (it listens, it does not transmit) tells whether the network is there on a
 * channel the band leaves out. wpa_supplicant answers FAIL-BUSY while the last in-band scan runs. */
static int why_not_found(const net_cfg_t *c, const char *ifname, const char *sock, char *err, size_t n) {
    if (c->band == BAND_AUTO)
        return net_fail(err, n, "not connected to \"%s\" within %d s (wrong password or out of range)", c->ssid,
                        TG_WIFI_JOIN_ASSOC_MS / 1000);
    const char *scan[] = { TG_WIFI_WPA_CLI, "-p", sock, "-s", sock, "-i", ifname, "scan", "freq=2412-2484,4900-5900", "passive=1", NULL };
    const char *results[] = { TG_WIFI_WPA_CLI, "-p", sock, "-s", sock, "-i", ifname, "scan_results", NULL };
    static char out[8192];
    for (long long end = sys_ms() + PASSIVE_SCAN_START_MS;;) {
        int busy = sys_run(scan, 1000, out, sizeof out) == 0 && !strncmp(out, "FAIL-BUSY", 9);
        if (!busy || sys_ms() >= end) break;
        if (sys_nap(250)) return net_fail(err, n, "interrupted");
    }
    long long end = sys_ms() + PASSIVE_SCAN_MS;
    while (!wifi_dry_run() && sys_ms() < end)
        if (sys_nap(250)) return net_fail(err, n, "interrupted");
    if (sys_run(results, 1000, out, sizeof out) == 0 && band_seen(c, out, err, n)) return -1;
    return net_fail(err, n, "not connected to \"%s\" within %d s (wrong password, out of range, or not on band=%s: %s)",
                    c->ssid, TG_WIFI_JOIN_ASSOC_MS / 1000, band_name(c->band), band_text(c->band));
}

int join_associated(const char *ifname) {
    char st[512], v[32];
    return wpa_request(ifname, "status", "STATUS", st, sizeof st) == 0 && cfg_value(st, "wpa_state", v, sizeof v) && !strcmp(v, "COMPLETED");
}

/* 1 on a frequency the band allows, in a channel that stays out of the O3 video band; 0 when no frequency is
 * reported; -1 outside, with the reason */
static int band_check(const net_cfg_t *c, const char *ifname, char *err, size_t n) {
    int lo, hi, mhz = join_freq(ifname, &lo, &hi);
    if (!mhz) return 0;
    if (band_allows_span(c->band, mhz, hi)) return 1;
    char wide[64] = "";
    if (hi - lo > 20) snprintf(wide, sizeof wide, ", %d MHz wide: %d to %d MHz", hi - lo, lo, hi);
    return net_fail(err, n, "connected to \"%s\" on channel %d (%d MHz%s), outside band=%s (%s): disconnected",
                    c->ssid, freq_chan(mhz), mhz, wide, band_name(c->band), band_text(c->band));
}

/* associated and, with a band, proven inside it: a join whose frequency is not reported waits */
static int wait_associated(const net_cfg_t *c, const char *ifname, const char *sock, char *err, size_t n) {
    const char *scan[] = { TG_WIFI_WPA_CLI, "-p", sock, "-s", sock, "-i", ifname, "scan", NULL };
    long long end = sys_ms() + TG_WIFI_JOIN_ASSOC_MS, next_scan = 0;
    int unknown = 0;
    for (;;) {
        if (join_associated(ifname)) {
            if (c->band == BAND_AUTO) return 0;
            int in = band_check(c, ifname, err, n);
            if (in) return in > 0 ? 0 : NET_FAIL_JOIN;
            unknown = 1;
        }
        if (!daemon_alive("wpa_supplicant"))
            return net_fail(err, n, "wpa_supplicant exited right after starting (its log: logcat -s wpa_supplicant)");
        if (sys_ms() >= end && unknown)
            return net_fail(err, n, "connected to \"%s\", but wpa_supplicant reported no frequency within %d s: band=%s cannot be checked",
                            c->ssid, TG_WIFI_JOIN_ASSOC_MS / 1000, band_name(c->band));
        if (sys_ms() >= end) {
            why_not_found(c, ifname, sock, err, n);
            return NET_FAIL_JOIN;
        }
        if (sys_ms() >= next_scan) {
            sys_run(scan, 1000, NULL, 0);
            next_scan = sys_ms() + SCAN_EVERY_MS;
        }
        if (sys_nap(250)) return net_fail(err, n, "interrupted");
    }
}

static int self_path(char *self, size_t n, char *err, size_t en) {
    ssize_t len = readlink("/proc/self/exe", self, n - 1);
    if (len <= 0) return net_fail(err, en, "cannot find the network program's own path: %s", strerror(errno));
    self[len] = 0;
    return 0;
}

typedef struct {
    char ifname[IFNAMSIZ], ip[INET_ADDRSTRLEN];
    long secs;
    long long got;
} lease_t;

/* the lease the script recorded; -1 when there is none or it is malformed */
static int lease_read(lease_t *l) {
    char p[NET_PATH_MAX], b[128];
    sys_run_path(p, sizeof p, DHCP_LEASE_FILE);
    if (sys_read(p, b, sizeof b) <= 0 || sscanf(b, "%15s %15s %ld %lld", l->ifname, l->ip, &l->secs, &l->got) != 4 || l->secs <= 0)
        return -1;
    return 0;
}

/* udhcpc ignores its script's exit status: the lease counts once the script recorded it, for this interface. A
 * record a dead holder left is dropped first: only this run's counts. ip: the leased address. */
static int lease(const net_cfg_t *c, const char *ifname, char *ip, size_t ipn, char *err, size_t n) {
    char self[NET_PATH_MAX], p[NET_PATH_MAX];
    if (self_path(self, sizeof self, err, n)) return -1;
    sys_run_path(p, sizeof p, DHCP_LEASE_FILE);
    unlink(p);
    const char *argv[] = { TG_WIFI_BUSYBOX, "udhcpc", "-n", "-q", "-t", "4", "-T", "3", "-i", ifname, "-s", self, NULL };
    char out[256], what[96];
    int rc = sys_run_stoppable(argv, TG_WIFI_JOIN_DHCP_MS, out, sizeof out);
    lease_t l;
    if (rc == 0 && wifi_dry_run()) {
        snprintf(ip, ipn, "192.168.1.50");
        return 0;
    }
    if (rc == 0 && lease_read(&l) == 0 && !strcmp(l.ifname, ifname)) {
        snprintf(ip, ipn, "%s", l.ip);
        return 0;
    }
    snprintf(what, sizeof what, "getting a DHCP lease from \"%s\"", c->ssid);
    if (rc == 0) return net_fail(err, n, "%s: the lease was not set or could not be recorded", what);
    return sys_failed(what, rc, TG_WIFI_JOIN_DHCP_MS, out, err, n);
}

/* udhcpc -q leaves no client behind, so the holder renews the lease (the one the script recorded) once half
 * of it has passed, asking for the same address, and retries until it runs out: then the link is lost. A
 * renewal counts only when the script recorded it (udhcpc exits 0 also when its script failed); the script
 * records only once the address is set, so a record also counts from a run killed at its deadline after it.
 * 1 while the lease holds; 0 once it ran out, or when there is no lease record to go by (the script drops it
 * before it changes the address). */
int join_keep(void) {
    static long long retry_at;
    char self[NET_PATH_MAX];
    lease_t l, renewed;
    if (lease_read(&l)) return 0;
    long long now = sys_ms(), end = l.got + l.secs * 1000LL;
    if (now >= end) return 0;
    if (now < l.got + l.secs * 500LL || now < retry_at) return 1;
    if (self_path(self, sizeof self, NULL, 0)) return 1;
    const char *argv[] = { TG_WIFI_BUSYBOX, "udhcpc", "-n", "-q", "-t", "4", "-T", "3", "-r", l.ip, "-i", l.ifname, "-s", self, NULL };
    int ms = end - now < TG_WIFI_JOIN_DHCP_MS ? (int)(end - now) : TG_WIFI_JOIN_DHCP_MS;
    setenv("TG_DHCP_RENEWING", "1", 1);
    sys_run_stoppable(argv, ms, NULL, 0);
    unsetenv("TG_DHCP_RENEWING");
    if (lease_read(&renewed)) return 0;
    if (renewed.got > l.got) {     /* a newer record is the lease now, also one that ran out already */
        retry_at = 0;
        return sys_ms() < renewed.got + renewed.secs * 1000LL;
    }
    retry_at = sys_ms() + TG_WIFI_DHCP_RETRY_MS;
    return sys_ms() < end;
}

/* the script sets the address before it records the lease; anything else there is not this lease's */
static int has_address(const char *ifname, const char *want, char *err, size_t n) {
    char ip[INET_ADDRSTRLEN];
    if (iface_addr(ifname, ip, sizeof ip) < 0) return net_fail(err, n, "DHCP finished but %s has no IPv4 address", ifname);
    if (strcmp(ip, want)) return net_fail(err, n, "DHCP leased %s but %s has %s", want, ifname, ip);
    return 0;
}

int join_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n) {
    const char *ifname = a->ifname;
    char sock[NET_PATH_MAX], ip[INET_ADDRSTRLEN];
    sys_sockets_dir(sock, sizeof sock);
    if (start_wpa_supplicant(c, ifname, sock, err, n)) return -1;
    int rc = wait_associated(c, ifname, sock, err, n);
    if (rc) return rc;
    if (lease(c, ifname, ip, sizeof ip, err, n) || (!wifi_dry_run() && has_address(ifname, ip, err, n))) return -1;
    /* the rule of wait_associated still holds after DHCP: the connection may have dropped, or the AP moved or
     * widened its channel, while DHCP ran */
    if (!join_associated(ifname))
        return net_fail(err, n, "the connection to \"%s\" dropped while DHCP ran: disconnected", c->ssid);
    if (c->band != BAND_AUTO) {
        int in = band_check(c, ifname, err, n);
        if (in < 0) return NET_FAIL_JOIN;
        if (!in)
            return net_fail(err, n, "connected to \"%s\", but wpa_supplicant reported no frequency after DHCP: band=%s cannot be checked",
                            c->ssid, band_name(c->band));
    }
    snprintf(a->ip, sizeof a->ip, "%s", ip);
    return 0;
}
