#pragma once
#include "rootd_net.h"
#include "share_usage.h"
static void share_meter(const Hotspot *ap, bool active, long long now) {
    static long long next;
    if (!active || !ap) {
        if (next) unlink(SHARE_USAGE_PATH);
        next = 0;
        return;
    }
    if (now < next) return;
    next = now + 15000;
    char net[19], listing[32768];
    unsigned long long sum;
    if (!hotspot_network(ap, net) ||
        firewall_exec((const char*[]){"-n","-v","-x","-L","FORWARD",NULL}, listing, sizeof listing) ||
        !share_usage(listing, ap->ifname, "eth0.2", net, &sum)) {
        unlink(SHARE_USAGE_PATH);
        return;
    }
    int fd = open(SHARE_USAGE_PATH ".tmp", O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC|O_NOFOLLOW, 0644);
    if (fd < 0) return;
    bool ok = dprintf(fd, "%lld %u %llu\n", now, ap->index, sum) > 0 && !fchmod(fd, 0444);
    if (!close(fd) && ok) rename(SHARE_USAGE_PATH ".tmp", SHARE_USAGE_PATH);
    unlink(SHARE_USAGE_PATH ".tmp");
}
