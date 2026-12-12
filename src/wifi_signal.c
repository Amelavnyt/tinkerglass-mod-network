// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

static const char *find_key(const char *text, const char *key) {
    size_t k = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        while (*p == ' ' || *p == '\t') p++;
        if (!strncmp(p, key, k) && p[k] == '=') return p + k + 1;
    }
    return NULL;
}

static int int_key(const char *text, const char *key, int *out) {
    const char *v = find_key(text, key);
    char *end;
    if (!v) return 0;
    long n = strtol(v, &end, 10);
    if (end == v) return 0;
    *out = (int)n;
    return 1;
}

static int dbm_ok(int v) { return v >= -127 && v <= 0; }

static void band_of(wifi_signal_t *s) {
    int f = s->freq_mhz;
    s->channel = freq_chan(f);
    snprintf(s->band, sizeof s->band, "%s", !s->channel ? "" : f < 3000 ? "2.4" : f < 5925 ? "5" : "6");
    if (f && !s->lo_mhz) {
        s->lo_mhz = f - 10;
        s->hi_mhz = f + 10;
    }
}

/* Without a centre, a wider channel may lie on either side of its primary: both are assumed. Without a width,
 * a centre off the primary says the channel is wider than 20 MHz: 80 MHz around it is assumed, more when the
 * primary lies further out. */
int poll_span(const char *text, int *mhz, int *lo, int *hi) {
    int f, w = 0, c1 = 0, c2 = 0;
    if (!int_key(text, "FREQUENCY", &f) || f <= 0) return 0;
    int has_w = int_key(text, "WIDTH", &w);
    if (!int_key(text, "CENTER_FRQ1", &c1) || c1 < 0) c1 = 0;
    if (!int_key(text, "CENTER_FRQ2", &c2) || c2 < 0) c2 = 0;
    *mhz = f;
    *lo = f - 10;
    *hi = f + 10;
    /* A second segment means 80+80 even when the driver omits WIDTH or the first centre. */
    if (c2 && (!has_w || w < 80)) { w = 80; has_w = 1; }
    if (has_w && w <= 20) return 1;
    int half = w / 2;
    if (has_w && !c1) {
        *lo = f - w + 10;
        *hi = f + w - 10;
    } else {
        if (!has_w) {
            if (!c1 || c1 == f) return 1;
            int off = f > c1 ? f - c1 : c1 - f;
            half = off + 10 > 40 ? off + 10 : 40;
        }
        *lo = c1 - half;
        *hi = c1 + half;
    }
    if (c2) {     /* 80+80 MHz: two segments */
        if (c2 - half < *lo) *lo = c2 - half;
        if (c2 + half > *hi) *hi = c2 + half;
    }
    return 1;
}

/* the channel and link speed also when the RSSI is unusable: status and the band check need the channel, and
 * /proc/net/wireless may still give the RSSI */
static void parse_poll(const char *text, wifi_signal_t *s) {
    int rssi, v;
    poll_span(text, &s->freq_mhz, &s->lo_mhz, &s->hi_mhz);
    if (int_key(text, "LINKSPEED", &v) && v > 0) s->link_mbps = v;
    if (int_key(text, "AVG_RSSI", &rssi) && dbm_ok(rssi)) s->rssi = rssi;
    else if (int_key(text, "RSSI", &rssi) && dbm_ok(rssi)) s->rssi = rssi;
    else return;
    s->have_rssi = 1;
}

static int parse_proc_wireless(const char *text, const char *ifname, wifi_signal_t *s) {
    size_t il = strlen(ifname);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        while (*p == ' ') p++;
        if (strncmp(p, ifname, il) || p[il] != ':') continue;
        char *e;
        const char *f = p + il + 1;
        strtol(f, &e, 16);
        if (e == f) return 0;
        strtod(e, &e);
        while (*e == ' ') e++;
        char *lev;
        double level = strtod(e, &lev);
        if (lev == e) return 0;
        int v = (int)level;
        if (*lev != '.' && v >= 1 && v <= 255) v -= 256;
        if (!dbm_ok(v)) return 0;
        s->rssi = v;
        s->have_rssi = 1;
        return 1;
    }
    return 0;
}

static int is_mac(const char *l) {
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2 ? l[i] != ':' : !isxdigit((unsigned char)l[i])) return 0;
    }
    return l[17] == 0 || l[17] == '\n' || l[17] == '\r';
}

static void lower(char *s) { for (; *s; s++) *s = (char)tolower((unsigned char)*s); }

/* the peer's complete entry (flags ATF_COM) on the hotspot's own interface */
static int mac_of_ip(const char *arp, const char *ip, const char *ifname, char mac[18]) {
    size_t il = strlen(ip);
    for (const char *p = strchr(arp, '\n'); p && *p; p = strchr(p + 1, '\n')) {
        const char *l = p + 1;
        if (strncmp(l, ip, il) || l[il] != ' ') continue;
        char a[64], b[16], c[16], m[32], mask[16], dev[IFNAMSIZ + 1];
        if (sscanf(l, "%63s %15s %15s %31s %15s %16s", a, b, c, m, mask, dev) == 6 && strlen(m) == 17 &&
            (strtol(c, NULL, 16) & 0x2) && !strcmp(dev, ifname)) {
            snprintf(mac, 18, "%.17s", m);
            lower(mac);
            return 1;
        }
    }
    return 0;
}

static int parse_all_sta(const char *text, const char *mac, wifi_signal_t *s) {
    int cur_match = 0, lowest = 1, have_low = 0, matched = 0, matched_rssi = 0;
    char line[160];
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        snprintf(line, sizeof line, "%.*s", (int)strcspn(p, "\n"), p);
        if (is_mac(line)) {
            char m[18];
            snprintf(m, sizeof m, "%.17s", line);
            lower(m);
            cur_match = mac && !strcmp(m, mac);
            continue;
        }
        if (strncmp(line, "signal=", 7)) continue;
        int v = atoi(line + 7);
        if (!dbm_ok(v)) continue;
        if (cur_match) {
            matched = 1;
            matched_rssi = v;
        }
        if (!have_low || v < lowest) {
            lowest = v;
            have_low = 1;
        }
    }
    if (!matched && !have_low) return 0;
    s->rssi = matched ? matched_rssi : lowest;
    s->have_rssi = 1;
    return 1;
}

static void read_file(const char *path, char *buf, size_t n) {
    char p[NET_PATH_MAX];
    sys_path(p, sizeof p, "%s", path);
    if (sys_read(p, buf, n) < 0) buf[0] = 0;
}

/* The hotspot's channel from the hostapd.conf it was started with: the settings may have changed since */
static void fill_freq_from_running(wifi_signal_t *s, const char *mode) {
    char p[NET_PATH_MAX], text[NET_CONF_MAX], ch[8];
    if (s->freq_mhz || strcmp(mode, "hotspot")) return;
    sys_run_path(p, sizeof p, "hostapd.conf");
    if (sys_read(p, text, sizeof text) > 0 && cfg_value(text, "channel", ch, sizeof ch)) s->freq_mhz = chan_freq(atoi(ch));
}

/* The viewing client's station by its own record (`sta <mac>`), else the weakest of all_sta: only when all of it
 * was read, a cut-off list may hold a weaker station after the cut */
static void signal_ap(const char *ifname, const char *peer, wifi_signal_t *s) {
    static char st[16384];
    char sock[NET_PATH_MAX], arp[4096], mac[18] = "";
    sys_sockets_dir(sock, sizeof sock);
    const char *one[] = { TG_WIFI_HOSTAPD_CLI, "-p", sock, "-s", sock, "-i", ifname, "sta", mac, NULL };
    const char *sta[] = { TG_WIFI_HOSTAPD_CLI, "-p", sock, "-s", sock, "-i", ifname, "all_sta", NULL };
    const char *status[] = { TG_WIFI_HOSTAPD_CLI, "-p", sock, "-s", sock, "-i", ifname, "status", NULL };
    if (peer && *peer) {
        read_file(TG_WIFI_PROC_ARP, arp, sizeof arp);
        if (!mac_of_ip(arp, peer, ifname, mac)) mac[0] = 0;
    }
    if (mac[0] && sys_run(one, TG_WIFI_SIGNAL_MS, st, sizeof st) == 0) parse_all_sta(st, mac, s);
    if (!s->have_rssi && sys_run(sta, TG_WIFI_SIGNAL_MS, st, sizeof st) == 0 && strlen(st) < sizeof st - 1)
        parse_all_sta(st, NULL, s);
    if (sys_run(status, TG_WIFI_SIGNAL_MS, st, sizeof st) == 0) {
        int f;
        if (int_key(st, "freq", &f) && f > 0) s->freq_mhz = f;
    }
}

static void signal_join(const char *ifname, wifi_signal_t *s) {
    char sock[NET_PATH_MAX], st[2048];
    sys_sockets_dir(sock, sizeof sock);
    const char *poll[] = { TG_WIFI_WPA_CLI, "-p", sock, "-s", sock, "-i", ifname, "signal_poll", NULL };
    const char *status[] = { TG_WIFI_WPA_CLI, "-p", sock, "-s", sock, "-i", ifname, "status", NULL };
    if (sys_run(poll, TG_WIFI_SIGNAL_MS, st, sizeof st) == 0) parse_poll(st, s);
    if (!s->freq_mhz && sys_run(status, TG_WIFI_SIGNAL_MS, st, sizeof st) == 0) {
        int f;
        if (int_key(st, "freq", &f) && f > 0) s->freq_mhz = f;
    }
}

void wifi_signal(const char *mode, const char *ifname, const char *peer, wifi_signal_t *s) {
    char wl[4096];
    memset(s, 0, sizeof *s);
    if (!strcmp(mode, "hotspot")) signal_ap(ifname, peer, s);
    else if (!strcmp(mode, "join")) signal_join(ifname, s);
    if (!s->have_rssi) {
        read_file(TG_WIFI_PROC_WIRELESS, wl, sizeof wl);
        parse_proc_wireless(wl, ifname, s);
    }
    fill_freq_from_running(s, mode);
    band_of(s);
    if (!s->have_rssi) snprintf(s->error, sizeof s->error, "no signal reading");
}
