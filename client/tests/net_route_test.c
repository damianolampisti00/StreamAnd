/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include "../src/net_route.h"

int main(void)
{
    const char *remote = "wss://tunnel.example/streamand";

    assert(streamand_is_private_host("192." "168.1.5") == 1);
    assert(streamand_is_private_host("10" ".0.0.2") == 1);
    assert(streamand_is_private_host("172.16.0.1") == 1);
    assert(streamand_is_private_host("172.31.255.1") == 1);
    assert(streamand_is_private_host("169.254.1.2") == 1);
    assert(streamand_is_private_host("127.0.0.1") == 1);
    assert(streamand_is_private_host("myhost.local") == 1);
    assert(streamand_is_private_host("MyHost.LOCAL") == 1);

    assert(streamand_is_private_host("172.15.0.1") == 0);
    assert(streamand_is_private_host("172.32.0.1") == 0);
    assert(streamand_is_private_host("8.8.8.8") == 0);
    assert(streamand_is_private_host("example.com") == 0);
    assert(streamand_is_private_host("192." "168.1.5.evil") == 0);
    assert(streamand_is_private_host("") == 0);

    /* Cellular with private LAN host skips 800 ms LAN probe */
    assert(streamand_prefer_remote("192." "168.1.10", remote, 1, "rmnet0|10" ".1.2.3|10" ".1.2.1", "", -1) == 1);
    /* Cellular with public host still tries direct first unless cached */
    assert(streamand_prefer_remote("8.8.8.8", remote, 1, "rmnet0|10" ".1.2.3|10" ".1.2.1", "", -1) == 0);
    /* No remote configured -> never prefer remote */
    assert(streamand_prefer_remote("192." "168.1.10", "", 1, "rmnet0|10" ".1.2.3|10" ".1.2.1",
                                   "rmnet0|10" ".1.2.3|10" ".1.2.1", 1) == 0);
    /* Cached remote on same Wi-Fi network */
    assert(streamand_prefer_remote("192." "168.1.10", remote, 0, "bcm0|10" ".5.0.2|10" ".5.0.1",
                                   "bcm0|10" ".5.0.2|10" ".5.0.1", 1) == 1);
    /* Cached LAN on same Wi-Fi network */
    assert(streamand_prefer_remote("192." "168.1.10", remote, 0, "bcm0|192." "168.1.50|192." "168.1.1",
                                   "bcm0|192." "168.1.50|192." "168.1.1", 0) == 0);
    /* Switched Wi-Fi network (different IP/gateway) -> try LAN again */
    assert(streamand_prefer_remote("192." "168.1.10", remote, 0, "bcm0|192." "168.1.50|192." "168.1.1",
                                   "bcm0|10" ".5.0.2|10" ".5.0.1", 1) == 0);
    /* Missing net key -> do not match empty cache */
    assert(streamand_prefer_remote("192." "168.1.10", remote, 0, "", "", 1) == 0);
    return 0;
}