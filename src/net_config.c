// SPDX-License-Identifier: AGPL-3.0-or-later
/* The mod's config file (key=value lines; the first of a key wins), and what hostapd and wpa_supplicant
 * accept unescaped. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

#define DEFAULT_SSID "tinkerglass"
#define DEFAULT_CHANNEL 6
static const int CHANNELS_5G[] = { 36, 40, 44, 48 };
#define CONFIG_MAX 8192

int cfg_value(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *l = text; *l;) {
        if (!strncmp(l, key, kl) && l[kl] == '=') {
            size_t len = strcspn(l + kl + 1, "\r\n");
            if (len >= n) len = n - 1;
            memcpy(out, l + kl + 1, len);
            out[len] = 0;
            return 1;
        }
        const char *nl = strchr(l, '\n');
        if (!nl) break;
        l = nl + 1;
    }
    return 0;
}

/* digits only, else -1: strtol alone would take "+11" or " 11", which the panel (settings.ts) reads as unset */
static long number(const char *s) {
    char *end;
    long v = strtol(s, &end, 10);
    return isdigit((unsigned char)*s) && !*end ? v : -1;
}

static int channel_or(const char *s, int def) {
    long v = number(s);
    if (v < 0) return def;
    return v < TG_WIFI_CHANNEL_MIN ? TG_WIFI_CHANNEL_MIN : v > TG_WIFI_CHANNEL_MAX ? TG_WIFI_CHANNEL_MAX : (int)v;
}

static int is_5g(int ch) {
    for (size_t i = 0; i < sizeof CHANNELS_5G / sizeof *CHANNELS_5G; i++)
        if (CHANNELS_5G[i] == ch) return 1;
    return 0;
}

static int country_ok(const char *s) {
    return strlen(s) == 2 && s[0] != ' ' && s[1] != ' ' && strstr(TG_WIFI_ISO_COUNTRIES, s) != NULL;
}

const char *mode_name(net_mode_t m) { return m == NET_JOIN ? "join" : "hotspot"; }

/* "off" (a mode until the Network mod's 0.3.0), "ap" (the hotspot's old stored name) and anything else unknown read as the hotspot, the default */
net_mode_t mode_parse(const char *s) { return !strcmp(s, "join") ? NET_JOIN : NET_AP; }

static cfg_source_t config_text(const char *path, char *text, size_t cap) {
    text[0] = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? CFG_ABSENT : CFG_UNREADABLE;
    struct stat st;
    size_t used = 0;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    while (ok && used < cap) {
        ssize_t n = read(fd, text + used, cap - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = !n; break; }
        used += (size_t)n;
    }
    close(fd);
    if (!ok || used == cap || memchr(text, 0, used)) return CFG_UNREADABLE;
    text[used] = 0;
    return CFG_SAVED;
}

static void config_path(char *path, size_t n) {
    const char *env = getenv("TG_CONFIG_FILE");
    if (env && *env) snprintf(path, n, "%s", env);
    else sys_path(path, n, "%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
}

static void config_load(net_cfg_t *c, int mode) {
    memset(c, 0, sizeof *c);
    c->channel = DEFAULT_CHANNEL;
    c->band = BAND_24;

    char path[NET_PATH_MAX], text[CONFIG_MAX], v[128];
    config_path(path, sizeof path);
    c->source = config_text(path, text, sizeof text);
    if (c->source == CFG_UNREADABLE) return;
    c->mode = mode >= 0 ? (net_mode_t)mode : cfg_value(text, "mode", v, sizeof v) ? mode_parse(v) : NET_AP;
    int ap = c->mode == NET_AP;
    snprintf(c->ssid, sizeof c->ssid, "%s", ap ? DEFAULT_SSID : "");
    cfg_value(text, ap ? "ap_ssid" : "ssid", c->ssid, sizeof c->ssid);
    cfg_value(text, ap ? "ap_psk" : "psk", c->psk, sizeof c->psk);
    if (cfg_value(text, "channel", v, sizeof v)) c->channel = channel_or(v, c->channel);
    int have = cfg_value(text, "channel_5g", v, sizeof v);
    int ch = have && is_5g((int)number(v)) ? (int)number(v) : TG_WIFI_HOTSPOT_5G_CHANNEL;
    int five = 0;
    if (cfg_value(text, "hotspot_5g", v, sizeof v)) five = !strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "on");
    if (ap && five) c->channel = ch;
    if (cfg_value(text, "band", v, sizeof v)) band_parse(v, &c->band);
    if (!cfg_value(text, "country", v, sizeof v) || !*v) strcpy(v, TG_WIFI_FALLBACK_COUNTRY);
    if (country_ok(v)) memcpy(c->country, v, sizeof c->country);
}

void net_config_mode(net_cfg_t *c, net_mode_t mode) { config_load(c, (int)mode); }

void net_config(net_cfg_t *c) { config_load(c, -1); }

/* A hotspot password nobody else knows: 16 characters from 31 that are hard to misread (no i, l, o, 0 or 1), in
 * groups of four (about 79 bits), from /dev/urandom. */
#define PSK_CHARS "abcdefghjkmnpqrstuvwxyz23456789"
#define PSK_LEN 19
_Static_assert(sizeof PSK_CHARS - 1 == 31, "PSK_CHARS: the rejection bound below is 8 x 31");

static int psk_random(char *out, size_t n) {
    if (n <= PSK_LEN) { errno = ENOSPC; return -1; }
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t k = 0;
    unsigned char b[32];
    while (k < PSK_LEN) {
        ssize_t got = read(fd, b, sizeof b);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        for (ssize_t i = 0; i < got && k < PSK_LEN; i++) {
            if (b[i] >= 8 * 31) continue;          /* every character equally likely */
            if (k % 5 == 4) out[k++] = '-';
            out[k++] = PSK_CHARS[b[i] % 31];
        }
    }
    int e = errno;
    close(fd);
    out[k] = 0;
    if (k == PSK_LEN) return 0;
    errno = e ? e : EIO;
    return -1;
}

/* The settings text with key=value in place of the first line of key (later ones go, as tgc_cfg_set drops
 * them; so do empty lines), or at the end; -1 when it does not fit. */
static int with_value(const char *text, const char *key, const char *value, char *out, size_t cap) {
    size_t kl = strlen(key), len = 0;
    int done = 0;
    for (const char *l = text; *l;) {
        const char *nl = strchr(l, '\n');
        int ll = (int)(nl ? (size_t)(nl - l) : strlen(l)), w = 0;
        int mine = !strncmp(l, key, kl) && l[kl] == '=';
        if (!mine && ll) w = snprintf(out + len, cap - len, "%.*s\n", ll, l);
        else if (mine && !done++) w = snprintf(out + len, cap - len, "%s=%s\n", key, value);
        if (w < 0 || (size_t)w >= cap - len) return -1;
        len += (size_t)w;
        if (!nl) break;
        l = nl + 1;
    }
    if (!done) {
        int w = snprintf(out + len, cap - len, "%s=%s\n", key, value);
        if (w < 0 || (size_t)w >= cap - len) return -1;
        len += (size_t)w;
    }
    return (int)len;
}

int net_hotspot_psk(net_cfg_t *c, char *err, size_t n) {
    if (c->mode != NET_AP || *c->psk || c->source == CFG_UNREADABLE) return 0;
    char path[NET_PATH_MAX], dir[NET_PATH_MAX], lock[NET_PATH_MAX + 8], psk[PSK_LEN + 1];
    config_path(path, sizeof path);
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    snprintf(lock, sizeof lock, "%s/.lock", slash ? dir : ".");
    if (slash && *dir) sys_mkdirs(dir, 0755);
    /* the lock every settings writer takes (tgc_cfg_set); without it, as there, the write still happens */
    int lfd = open(lock, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    if (lfd >= 0) while (flock(lfd, LOCK_EX) < 0 && errno == EINTR) {}
    static char text[CONFIG_MAX], out[CONFIG_MAX];
    int rc, len;
    cfg_source_t source = config_text(path, text, sizeof text);
    if (source == CFG_UNREADABLE) rc = net_fail(err, n, "cannot read the complete network settings");
    else if (cfg_value(text, "ap_psk", c->psk, sizeof c->psk) && *c->psk) rc = 0;     /* saved meanwhile */
    else if (psk_random(psk, sizeof psk) < 0) rc = net_fail(err, n, "cannot make a hotspot password: %s", strerror(errno));
    else if ((len = with_value(text, "ap_psk", psk, out, sizeof out)) < 0) rc = net_fail(err, n, "cannot save a hotspot password: the settings are full");
    else if (sys_publish(path, 0644, out, (size_t)len, 0) < 0) rc = net_fail(err, n, "cannot save a hotspot password: %s", strerror(errno));
    else {
        memcpy(c->psk, psk, sizeof psk);
        c->source = CFG_SAVED;
        rc = 1;
    }
    if (rc < 0) c->psk[0] = 0;
    if (lfd >= 0) close(lfd);
    return rc;
}

static int bad_text(const char *s, int ascii) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\' || (ascii && *p > 0x7e)) return 1;
    return 0;
}

int net_cfg_check(const net_cfg_t *c, char *err, size_t n) {
    if (c->source == CFG_UNREADABLE) return net_fail(err, n, "cannot read the complete network settings");
    size_t sl = strlen(c->ssid), pl = strlen(c->psk);
    if (sl < 1 || sl > TG_WIFI_SSID_MAX) return net_fail(err, n, "ssid must be 1 to %d bytes", TG_WIFI_SSID_MAX);
    if (bad_text(c->ssid, 0)) return net_fail(err, n, "ssid cannot contain quotes, backslashes or control characters");
    if (pl && (pl < TG_WIFI_PSK_MIN || pl > TG_WIFI_PSK_MAX))
        return c->mode == NET_AP ? net_fail(err, n, "psk must be %d to %d characters (empty: the goggles make one)", TG_WIFI_PSK_MIN, TG_WIFI_PSK_MAX)
                                 : net_fail(err, n, "psk must be empty (open network) or %d to %d characters", TG_WIFI_PSK_MIN, TG_WIFI_PSK_MAX);
    if (bad_text(c->psk, 1)) return net_fail(err, n, "psk cannot contain quotes, backslashes, control or non-ASCII characters");
    if (c->mode != NET_AP) return 0;
    /* never an open hotspot: net_hotspot_psk makes one before a hotspot comes up */
    if (!pl) return net_fail(err, n, "the hotspot needs a password: none is saved and none could be made");
    if (!is_5g(c->channel) && (c->channel < TG_WIFI_CHANNEL_MIN || c->channel > TG_WIFI_CHANNEL_MAX))
        return net_fail(err, n, "channel must be %d to %d (2.4 GHz) or 36, 40, 44 or 48 (5 GHz)", TG_WIFI_CHANNEL_MIN, TG_WIFI_CHANNEL_MAX);
    if (c->channel > 14 && !country_ok(c->country))
        return net_fail(err, n, "a 5 GHz hotspot (channel %d) needs country, the two-letter code of where you are (US, DE, JP …): the driver starts none without it",
                        c->channel);
    return 0;
}

int net_cfg_same(const net_cfg_t *a, const net_cfg_t *b) {
    if (a->mode != b->mode || strcmp(a->ssid, b->ssid) || strcmp(a->psk, b->psk) || (a->mode == NET_JOIN && a->band != b->band)) return 0;
    return a->mode != NET_AP || (a->channel == b->channel && (a->channel <= 14 || !strcmp(a->country, b->country)));
}
