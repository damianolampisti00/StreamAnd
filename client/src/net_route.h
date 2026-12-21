/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STREAMAND_NET_ROUTE_H
#define STREAMAND_NET_ROUTE_H

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static inline int streamand_is_private_host(const char *host)
{
    unsigned int a, b, c, d;
    char extra;
    size_t len;
    if (!host || !host[0])
        return 0;
    if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 &&
        a <= 255 && b <= 255 && c <= 255 && d <= 255) {
        if (a == 10 || a == 127)
            return 1;
        if (a == 192 && b == 168)
            return 1;
        if (a == 172 && b >= 16 && b <= 31)
            return 1;
        if (a == 169 && b == 254)
            return 1;
        return 0;
    }
    len = strlen(host);
    if (len > 6) {
        const char *suf = host + len - 6;
        if (suf[0] == '.' &&
            tolower((unsigned char)suf[1]) == 'l' &&
            tolower((unsigned char)suf[2]) == 'o' &&
            tolower((unsigned char)suf[3]) == 'c' &&
            tolower((unsigned char)suf[4]) == 'a' &&
            tolower((unsigned char)suf[5]) == 'l')
            return 1;
    }
    return 0;
}

static inline int streamand_prefer_remote(const char *host, const char *remote, int is_cellular,
                                          const char *net_key, const char *last_net_key, int last_remote)
{
    if (!remote || !remote[0])
        return 0;
    if (is_cellular && streamand_is_private_host(host))
        return 1;
    if (net_key && net_key[0] && last_net_key && !strcmp(net_key, last_net_key) && last_remote == 1)
        return 1;
    return 0;
}

#endif
