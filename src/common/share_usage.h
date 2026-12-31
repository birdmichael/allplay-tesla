#pragma once
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <limits.h>

#define SHARE_USAGE_PATH "/run/allplay-rootd.usage"
// iptables -nvxL FORWARD. Match the two IPv4 forwarding directions only.
// Ambiguous or partial data is unknown, never a zero-byte reading.
static inline bool share_usage(char *listing, const char *ap, const char *cell, const char *net,
                               unsigned long long *total) {
    unsigned matches = 0;
    unsigned long long bytes = 0;
    char *save = NULL;
    for (char *line = strtok_r(listing, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char in[16], out[16], src[32], dst[32];
        unsigned long long n;
        if (sscanf(line, " %*s %llu ACCEPT all -- %15s %15s %31s %31s", &n, in,out,src,dst) != 5) continue;
        int bit = !strcmp(in, ap) && !strcmp(out, cell) && !strcmp(src, net) && !strcmp(dst,"0.0.0.0/0") ? 1 :
                  !strcmp(in, cell) && !strcmp(out, ap) && !strcmp(dst, net) && !strcmp(src,"0.0.0.0/0") ? 2 : 0;
        if (!bit) continue;
        if ((matches & bit) || n > ULLONG_MAX - bytes) return false;
        matches |= bit;
        bytes += n;
    }
    if (matches != 3) return false;
    *total = bytes;
    return true;
}
