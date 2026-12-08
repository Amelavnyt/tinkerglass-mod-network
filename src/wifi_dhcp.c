// SPDX-License-Identifier: AGPL-3.0-or-later
/* udhcpc's script is this program itself, so the mod ships no shell script and sets the leased address with the
 * same code as ap. bound and renew set the leased address and record the lease (the holder renews it, wifi_join.c),
 * deconfig clears it, nak drops the record and the address, leasefail changes nothing (an unanswered renewal
 * keeps the lease until it ends). A renewal run (TG_DHCP_RENEWING set) keeps the address
 * through deconfig, and a lease for the address and prefix the interface has leaves it in place: connections on
 * it survive. A lease that cannot be recorded fails the event: the holder could not renew it. A new address
 * drops the old record first: a failure from there on leaves no lease the holder would keep the link for. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "net_internal.h"

static int prefix_len(const char *mask) {
    int p = mask ? atoi(mask) : 0;
    return p > 0 && p <= 32 ? p : 24;
}

static void lease_drop(void) {
    char p[NET_PATH_MAX];
    sys_run_path(p, sizeof p, DHCP_LEASE_FILE);
    unlink(p);
}

/* the lease udhcpc reports (its `lease` seconds); -1 without one: a lease with no recorded end is never renewed */
static int lease_record(const char *ifname, const char *ip) {
    char p[NET_PATH_MAX], b[128];
    const char *secs = getenv("lease");
    long s = secs ? atol(secs) : 0;
    if (s <= 0) return -1;
    sys_run_path(p, sizeof p, DHCP_LEASE_FILE);
    int k = snprintf(b, sizeof b, "%s %s %ld %lld\n", ifname, ip, s, sys_ms());
    return k > 0 && (size_t)k < sizeof b ? sys_publish(p, 0644, b, (size_t)k, 0) : -1;
}

int wifi_dhcp_event(int argc, char **argv) {
    if (argc < 2) return -1;
    const char *ev = argv[1];
    int set = !strcmp(ev, "bound") || !strcmp(ev, "renew"), nak = !strcmp(ev, "nak");
    if (!set && !nak && strcmp(ev, "deconfig") && strcmp(ev, "leasefail")) return -1;
    /* only once this is udhcpc's script (net_main calls this first for every command line) */
    sys_share_group();
    if (nak) lease_drop();      /* the server took the address back (RFC 2131 4.4.4) */
    if (!strcmp(ev, "leasefail")) return 0;
    const char *ifname = getenv("interface");
    if (!ifname || !*ifname) return 1;
    if (nak) return iface_flush(ifname, NULL, 0) ? 1 : 0;
    if (!set) {
        const char *renewing = getenv("TG_DHCP_RENEWING");
        return renewing && *renewing ? 0 : iface_flush(ifname, NULL, 0) ? 1 : 0;
    }
    const char *ip = getenv("ip");
    if (!ip || !*ip) return 1;
    char now[INET_ADDRSTRLEN];
    int prefix = prefix_len(getenv("mask"));
    if (!wifi_dry_run() && iface_addr(ifname, now, sizeof now) == 0 && !strcmp(now, ip) && iface_prefix(ifname) == prefix)
        return lease_record(ifname, ip) ? 1 : 0;
    lease_drop();
    if (iface_flush(ifname, NULL, 0)) return 1;
    char cidr[64];
    snprintf(cidr, sizeof cidr, "%s/%d", ip, prefix);
    if (iface_add(ifname, cidr, NULL, 0)) return 1;
    return lease_record(ifname, ip) ? 1 : 0;
}
