// SPDX-License-Identifier: AGPL-3.0-or-later
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net_internal.h"

/* make: as `network up` does, a hotspot without a saved password gets one first */
static void up(net_cfg_t *c, int make) {
    char err[512];
    net_addr_t a;
    int rc = make && net_hotspot_psk(c, err, sizeof err) < 0 ? NET_FAIL_SETTINGS : wifi_up(c, NULL, &a, err, sizeof err);
    printf("rc=%d %s\n", rc, rc ? err : a.ifname);
    if (!rc) printf("ip=%s\n", a.ip);
}

/* run <ms> <stoppable 0|1> <stop 0|1> <out 0|1> argv...: the runner, not dry; with TG_SHARE_GROUP set, as
 * udhcpc's script runs it */
static void run(char **argv) {
    static volatile sig_atomic_t stop;
    stop = atoi(argv[4]);
    sys_stop_on(&stop);
    /* net_main asks the DHCP script first for every command line: that must leave the runner alone */
    if (wifi_dhcp_event(2, argv) != -1) return;
    if (getenv("TG_SHARE_GROUP")) sys_share_group();
    char out[256];
    int want = atoi(argv[5]);
    const char *const *cmd = (const char *const *)argv + 6;
    int ms = atoi(argv[2]);
    int rc = atoi(argv[3]) ? sys_run_stoppable(cmd, ms, want ? out : NULL, sizeof out) : sys_run(cmd, ms, want ? out : NULL, sizeof out);
    printf("rc=%d\n", rc);
    if (want) printf("out=%s\n", out);
    if (rc) {
        char err[300];
        sys_failed("the command", rc, ms, want ? out : "", err, sizeof err);
        printf("err=%s\n", err);
    }
}

int main(int argc, char **argv) {
    net_cfg_t c;
    if (argc < 2) return 2;
    const char *cmd = argv[1];
    if (!strcmp(cmd, "config")) {
        net_config(&c);
        printf("mode=%s ssid=%s psk=%s channel=%d band=%s country=%s\n", mode_name(c.mode), c.ssid, c.psk, c.channel, band_name(c.band), c.country);
    } else if (!strcmp(cmd, "up") || !strcmp(cmd, "updown")) {
        net_config(&c);
        up(&c, 1);
        if (!strcmp(cmd, "updown")) {
            wifi_down();
            wifi_down();
        }
    } else if (!strcmp(cmd, "cfg") && (argc == 6 || argc == 8)) {
        /* cfg <mode> <ssid> <psk> <channel> [<band> <country>] */
        memset(&c, 0, sizeof c);
        c.mode = mode_parse(argv[2]);
        snprintf(c.ssid, sizeof c.ssid, "%s", argv[3]);
        snprintf(c.psk, sizeof c.psk, "%s", argv[4]);
        c.channel = atoi(argv[5]);
        if (argc == 8 && !band_parse(argv[6], &c.band)) return 2;
        if (argc == 8) snprintf(c.country, sizeof c.country, "%s", argv[7]);
        up(&c, 0);
    } else if (!strcmp(cmd, "down")) {
        wifi_down();
        wifi_down();
        printf("down\n");
    } else if (!strcmp(cmd, "keep")) {
        printf("rc=%d\n", join_keep());
    } else if (!strcmp(cmd, "now")) {
        printf("%lld\n", sys_ms());     /* the clock leases are recorded on */
    } else if (!strcmp(cmd, "assoc") && argc == 3) {
        int lo, hi, mhz = join_freq(argv[2], &lo, &hi);
        printf("associated=%d freq=%d\n", join_associated(argv[2]), mhz);
    } else if (!strcmp(cmd, "dhcp")) {
        printf("rc=%d\n", wifi_dhcp_event(argc - 1, argv + 1));
    } else if (!strcmp(cmd, "seen") && argc == 5) {
        /* seen <band> <ssid> <scan_results file> */
        static char text[8192];
        char err[400] = "";
        memset(&c, 0, sizeof c);
        if (!band_parse(argv[2], &c.band)) return 2;
        snprintf(c.ssid, sizeof c.ssid, "%s", argv[3]);
        if (sys_read(argv[4], text, sizeof text) < 0) return 2;
        printf("rc=%d %s\n", band_seen(&c, text, err, sizeof err), err);
    } else if (!strcmp(cmd, "warn") && (argc == 3 || argc == 4)) {
        /* warn <mhz>: a 20 MHz channel; warn <lo> <hi>: the occupied span */
        char w[160];
        int a = atoi(argv[2]);
        const char *s = argc == 3 ? band_warning(a - 10, a + 10, w, sizeof w) : band_warning(a, atoi(argv[3]), w, sizeof w);
        printf("%s\n", s ? s : "none");
    } else if (!strcmp(cmd, "run") && argc > 6) {
        run(argv);
    } else return 2;
    return 0;
}
