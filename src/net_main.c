// SPDX-License-Identifier: AGPL-3.0-or-later
/* udhcpc runs this program as its script (wifi_dhcp.c); otherwise it is the command line (net_cli.c). */
#include "net_internal.h"

int main(int argc, char **argv) {
    int dhcp = wifi_dhcp_event(argc, argv);
    return dhcp >= 0 ? dhcp : net_cli(argc, argv);
}
