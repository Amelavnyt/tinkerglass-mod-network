// SPDX-License-Identifier: AGPL-3.0-or-later
/* The band setting. A DJI O3 air unit sends its video on 5725 to 5850 MHz and listens for the goggles on 2.4 and
 * 5.8 GHz (DJI's O3 specifications), from inside the same housing as this radio: 5low keeps the primary channel
 * on 36 to 48, 5 on every 5 GHz channel whose 20 MHz stays below 5725 MHz, 24 on 2.4 GHz only. With 5low or 5,
 * a wider channel must also end below 5725 MHz (band_allows_span). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "net_internal.h"

#define O3_VIDEO_LOW 5725
#define O3_VIDEO_HIGH 5850

static const struct {
    const char *name;
    const char *text;
    int ranges[3][3];           /* first channel, last channel, step; ends at a zero step */
} BANDS[] = {
    [BAND_AUTO] = { "both", "any channel", { { 0 } } },
    [BAND_5LOW] = { "5low", "5 GHz channels 36 to 48 (5180 to 5240 MHz)", { { 36, 48, 4 } } },
    [BAND_5] = { "5", "5 GHz channels 36 to 64 and 100 to 140 (5180 to 5320 and 5500 to 5700 MHz)",
                 { { 36, 64, 4 }, { 100, 140, 4 } } },
    [BAND_24] = { "24", "2.4 GHz channels 1 to 13 (2412 to 2472 MHz)", { { 1, 13, 1 } } },
};

const char *band_name(wifi_band_t b) { return BANDS[b].name; }
const char *band_text(wifi_band_t b) { return BANDS[b].text; }

/* "auto" was the name of "both" until the Network mod's 0.3.0 */
int band_parse(const char *s, wifi_band_t *out) {
    if (!strcmp(s, "auto")) s = BANDS[BAND_AUTO].name;
    for (size_t i = 0; i < sizeof BANDS / sizeof *BANDS; i++)
        if (!strcmp(s, BANDS[i].name)) {
            *out = (wifi_band_t)i;
            return 1;
        }
    return 0;
}

int chan_freq(int ch) {
    if (ch >= 1 && ch <= 13) return 2407 + 5 * ch;
    if (ch == 14) return 2484;
    if (ch >= 32 && ch <= 177) return 5000 + 5 * ch;
    return 0;
}

int freq_chan(int f) {
    if (f == 2484) return 14;
    if (f >= 2412 && f <= 2472) return (f - 2407) / 5;
    if (f >= 4900 && f <= 5900) return (f - 5000) / 5;
    if (f >= 5955) return (f - 5950) / 5;
    return 0;
}

int band_freqs(wifi_band_t b, int out[WIFI_FREQS_MAX]) {
    int n = 0;
    for (int r = 0; r < 3 && BANDS[b].ranges[r][2]; r++)
        for (int ch = BANDS[b].ranges[r][0]; ch <= BANDS[b].ranges[r][1] && n < WIFI_FREQS_MAX; ch += BANDS[b].ranges[r][2])
            out[n++] = chan_freq(ch);
    return n;
}

int band_allows(wifi_band_t b, int mhz) {
    int f[WIFI_FREQS_MAX], n = band_freqs(b, f);
    if (!n) return 1;
    for (int i = 0; i < n; i++)
        if (f[i] == mhz) return 1;
    return 0;
}

/* A wider channel (40, 80, 160 MHz) around an allowed primary can still reach into the O3 video band: 80 MHz on
 * channel 140 spans 5650 to 5730 MHz. With a band set, the occupied channel (up to hi MHz) must stay below it. */
int band_allows_span(wifi_band_t b, int mhz, int hi) {
    return band_allows(b, mhz) && (b == BAND_AUTO || hi <= O3_VIDEO_LOW);
}

int band_list(wifi_band_t b, char sep, char *out, size_t n) {
    int f[WIFI_FREQS_MAX], c = band_freqs(b, f), len = 0;
    if (n) out[0] = 0;
    for (int i = 0; i < c && (size_t)len < n; i++) len += snprintf(out + len, n - (size_t)len, "%s%d", i ? (char[]){ sep, 0 } : "", f[i]);
    return len;
}

const char *band_warning(int lo, int hi, char *out, size_t n) {
    if (lo < 2500 && hi > 2400)
        snprintf(out, n, "2.4 GHz: the O3 uplink band; band=5low avoids it");
    else if (hi > O3_VIDEO_LOW && lo < O3_VIDEO_HIGH)
        snprintf(out, n, "5.8 GHz: inside the O3 video band (%d to %d MHz); band=5low avoids it", O3_VIDEO_LOW, O3_VIDEO_HIGH);
    else
        return NULL;
    return out;
}

/* bssid \t frequency \t signal level \t flags \t ssid, after one header line */
int band_seen(const net_cfg_t *c, const char *text, char *err, size_t n) {
    int seen[8], nseen = 0;
    for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        const char *t[5] = { l };
        int k = 1;
        for (const char *p = l; *p && *p != '\n' && k < 5; p++)
            if (*p == '\t') t[k++] = p + 1;
        if (k < 5) continue;
        size_t sl = strcspn(t[4], "\r\n");
        if (sl != strlen(c->ssid) || strncmp(t[4], c->ssid, sl)) continue;
        int f = atoi(t[1]);
        if (f <= 0) continue;
        if (band_allows(c->band, f)) return 0;
        int dup = 0;
        for (int i = 0; i < nseen; i++) dup |= seen[i] == f;
        if (!dup && nseen < 8) seen[nseen++] = f;
    }
    if (!nseen) return 0;
    char where[160] = "";
    for (int i = 0, len = 0; i < nseen && i < 4; i++)
        len += snprintf(where + len, sizeof where - (size_t)len, "%s%d (%d MHz)", i ? ", " : "", freq_chan(seen[i]), seen[i]);
    return net_fail(err, n, "\"%s\" is only on channel%s %s, which band=%s does not allow (%s): set band to both, or move the router to one of those channels",
                     c->ssid, nseen > 1 ? "s" : "", where, band_name(c->band), band_text(c->band));
}
