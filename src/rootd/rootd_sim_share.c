// IPv4 forwarding for the current AP. Leave ConnMan's default route, the
// cellular table, global forwarding and the vehicle's existing rules alone.
#define _GNU_SOURCE
#include "rootd_sim_share.h"
#include "rootd_ap_config.h"
#include "rootd_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CELL "eth0.2"
#define CELL_IP "192.168.20.2"
#define GATEWAY "192.168.20.1"
#define PRIORITY "18220"

#ifdef ROOTD_SIM_SHARE_TEST
#define JOURNAL "sim-share.rules"
extern bool cell_up(void);
extern bool forwarding(const char *name);
#else
#define JOURNAL "/run/allplay-rootd.sim-share.rules"
static bool cell_up(void) {
    struct ifaddrs *list;
    if (getifaddrs(&list)) return false;
    bool ready = false;
    for (const struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || strcmp(p->ifa_name, CELL) ||
            !(p->ifa_flags & IFF_UP) || !(p->ifa_flags & IFF_RUNNING)) continue;
        if (((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr == inet_addr(CELL_IP)) {
            ready = true;
            break;
        }
    }
    freeifaddrs(list);
    return ready;
}

static bool forwarding(const char *name) {
    // The 200.11 image already enables forwarding. Never enable it globally
    // or change another interface's policy to satisfy a settings request.
    char path[96];
    snprintf(path, sizeof path, "/proc/sys/net/ipv4/conf/%s/forwarding", name);
    FILE *f = fopen(path, "re");
    if (!f) return false;
    int value = fgetc(f);
    fclose(f);
    return value == '1';
}
#endif

// The 200.11 kernel has no xt_iprange. Express the same exclusions with
// standard RETURN/ACCEPT rules so sharing works without optional modules.
static const char *const excluded[] = {
    "0.0.0.0/8", "10.0.0.0/8", "100.64.0.0/10", "127.0.0.0/8",
    "169.254.0.0/16", "172.16.0.0/12", "192.168.0.0/16", "224.0.0.0/3",
};
enum {
    ROUTE,
    NAT_RETURN, NAT_MASQ, // never masquerade the AP host's own address
    REPLY,
    OUT_FIRST,
    OUT_ACCEPT = OUT_FIRST + (int)(sizeof excluded / sizeof excluded[0]),
    RULE_COUNT
};
typedef struct {
    Hotspot ap;
    unsigned owned;
} Policy;
static Policy active;
static long long recheck;
static bool initialized;

static bool valid_ap(const Hotspot *ap) {
    if (!hotspot_valid(ap) || !strcmp(ap->ifname, CELL)) return false;
    // Require a private AP subnet disjoint from the modem and vehicle LANs.
    uint32_t addr = ntohl(inet_addr(ap->ip));
    if ((addr >> 24) == 10) return ap->prefix >= 8;
    if ((addr >> 20) == (ntohl(inet_addr("172.16.0.0")) >> 20)) return ap->prefix >= 12;
    if ((addr >> 16) != (ntohl(inet_addr("192.168.0.0")) >> 16) || ap->prefix < 16) return false;
    // Compare against the entire /24 even when the AP has a longer prefix.
    unsigned shift = ap->prefix > 24 ? 8 : 32 - ap->prefix;
    return (addr >> shift) != (ntohl(inet_addr(CELL_IP)) >> shift) &&
           (addr >> shift) != (ntohl(inet_addr("192.168.90.1")) >> shift);
}

// Save the exact scope before adding rules. After an unexpected exit a new
// daemon can withdraw only its predecessor's additions, even if the AP is gone.
static bool save(const Policy *p) {
    char tmp[] = JOURNAL ".XXXXXX";
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return false;
    const Hotspot *ap = &p->ap;
    bool ok = dprintf(fd, "v1 %u %s %s %u %u\n", ap->index, ap->ifname, ap->ip,
                      ap->prefix, p->owned) > 0;
    if (close(fd) || !ok || rename(tmp, JOURNAL)) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool recover(void) {
    int fd = open(JOURNAL, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT;
    char line[96] = {0}, extra;
    struct stat st;
    Policy p = {0};
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
              (st.st_mode & 07777) == 0600 && st.st_nlink == 1 && st.st_size > 0 &&
              st.st_size < (off_t)sizeof line && read(fd, line, sizeof line) == st.st_size &&
              sscanf(line, "v1 %10u %15s %15s %2u %5u %c", &p.ap.index, p.ap.ifname,
                     p.ap.ip, &p.ap.prefix, &p.owned, &extra) == 5 &&
              p.owned && p.owned < (1u << RULE_COUNT) && valid_ap(&p.ap);
    close(fd);
    if (ok) active = p;
    return ok;
}

static int route_present(const char *net, const char *iface) {
    char rules[512], match[128];
    if (route_exec((const char *[]){"rule", "show", "pref", PRIORITY, NULL},
                   rules, sizeof rules)) return -1;
    if (!rules[0]) return 0;
    snprintf(match, sizeof match, PRIORITY ":\tfrom %s iif %s lookup cellular\n", net, iface);
    // Don't share a priority with a different policy or delete its owner.
    return !strcmp(rules, match) ? 1 : -1;
}

static int apply_rule(const Hotspot *ap, unsigned index, const char *op) {
    char net[19];
    if (!hotspot_network(ap, net)) return -1;
    if (index == ROUTE) {
        if (!strcmp(op, "-C")) {
            int found = route_present(net, ap->ifname);
            return found < 0 ? -1 : !found;
        }
        return route_exec((const char *[]){"rule", !strcmp(op, "-A") ? "add" : "del",
                          "pref", PRIORITY, "from", net, "iif", ap->ifname, "lookup", "cellular",
                          NULL}, NULL, 0);
    }
    switch (index) {
    case NAT_RETURN:
        return firewall_exec((const char *[]){"-t", "nat", op, "POSTROUTING", "-s", ap->ip,
            "-o", CELL, "-j", "RETURN", NULL}, NULL, 0);
    case NAT_MASQ:
        return firewall_exec((const char *[]){"-t", "nat", op, "POSTROUTING", "-s", net,
            "-o", CELL, "-j", "MASQUERADE", NULL}, NULL, 0);
    case REPLY:
        return firewall_exec((const char *[]){op, "FORWARD", "-i", CELL, "-o", ap->ifname,
            "-d", net, "-m", "conntrack", "--ctstate", "ESTABLISHED,RELATED", "-j", "ACCEPT",
            NULL}, NULL, 0);
    case OUT_ACCEPT:
        return firewall_exec((const char *[]){op, "FORWARD", "-i", ap->ifname, "-o", CELL,
            "-s", net, "-m", "conntrack", "--ctstate", "NEW,ESTABLISHED,RELATED",
            "-j", "ACCEPT", NULL}, NULL, 0);
    default:
        if (index < OUT_FIRST || index >= OUT_ACCEPT) return -1;
        // Append after factory denials. Private, shared, link-local, loopback,
        // multicast and reserved destinations return before the ACCEPT below.
        return firewall_exec((const char *[]){op, "FORWARD", "-i", ap->ifname, "-o", CELL,
            "-s", net, "-d", excluded[index - OUT_FIRST], "-m", "conntrack",
            "--ctstate", "NEW,ESTABLISHED,RELATED", "-j", "RETURN", NULL}, NULL, 0);
    }
}

static bool withdraw(void) {
    recheck = 0;
    if (!active.ap.index) return true;
    for (int i = RULE_COUNT - 1; i >= 0; --i) {
        if (!(active.owned & (1u << i))) continue;
        if (!apply_rule(&active.ap, i, "-D") || apply_rule(&active.ap, i, "-C") == 1)
            active.owned &= ~(1u << i);
    }
    if (active.owned || (unlink(JOURNAL) && errno != ENOENT)) return false;
    active = (Policy){0};
    return true;
}

// The onboard station may be the default uplink. Ask the kernel to resolve
// a forwarded packet from the first lease before opening the AP's outbound
// path. This lookup sends no traffic and never changes the vehicle's route.
static bool onboard_cell_route(const Hotspot *ap) {
    if (strcmp(ap->ifname, ROOTD_AP_NAME)) return true;
    if (ap->prefix != 29) return false;
    struct in_addr host;
    if (inet_pton(AF_INET, ap->ip, &host) != 1 || (ntohl(host.s_addr) & 7) != 1) return false;
    host.s_addr = htonl(ntohl(host.s_addr) + 1);
    char client[INET_ADDRSTRLEN], result[1024];
    if (!inet_ntop(AF_INET, &host, client, sizeof client) ||
        route_exec((const char *[]){"route", "get", ROOTD_AP_DNS1, "from", client,
                                   "iif", ap->ifname, NULL}, result, sizeof result)) return false;
    result[strcspn(result, "\n")] = 0;
    const char expected[] = " via " GATEWAY " dev " CELL;
    const char *match = strstr(result, expected);
    if (!match || strstr(result, "linkdown")) return false;
    char next = match[sizeof expected - 1];
    return !next || next == ' ';
}

static bool install(const Hotspot *ap) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool missing = false, present = false;
        for (unsigned i = 0; i < RULE_COUNT; ++i) {
            int exists = apply_rule(ap, i, "-C");
            if (exists < 0 || exists > 1) return false;
            missing |= exists == 1;
            present |= exists == 0;
        }
        if (!missing) {
            active.ap = *ap;
            return onboard_cell_route(ap);
        }
        if (!present) {
            active.ap = *ap;
            for (unsigned i = 0; i < RULE_COUNT; ++i) {
                if (i == NAT_RETURN && !onboard_cell_route(ap)) return false;
                Policy next = active;
                next.owned |= 1u << i;
                if (!save(&next)) return false;
                active = next;
                if (apply_rule(ap, i, "-A")) return false;
            }
            return true;
        }
        if (attempt) return false;
        // Partial rules from an interrupted or older run: clear them once and
        // rebuild in order so every exclusion still precedes the final ACCEPT.
        if (active.owned && !withdraw()) return false;
        for (unsigned i = 0; i < RULE_COUNT; ++i) {
            int exists = apply_rule(ap, i, "-C");
            if (exists < 0 || exists > 1) return false;
            if (!exists && apply_rule(ap, i, "-D")) return false;
        }
    }
    return false;
}

static SimShareState readiness(const Hotspot *ap) {
    if (!ap) return SIM_SHARE_WAIT_AP;
    if (!valid_ap(ap)) return SIM_SHARE_ERROR;
    if (!cell_up()) return SIM_SHARE_WAIT_CELL;
    char routes[512];
    const char expected[] = "default via " GATEWAY " dev " CELL;
    int rc = route_exec((const char *[]){"route", "show", "table", "cellular", "default", NULL},
                        routes, sizeof routes);
    if (rc < 0 || rc == 127) return SIM_SHARE_ERROR;
    if (rc || strncmp(routes, expected, sizeof expected - 1)) return SIM_SHARE_WAIT_CELL;
    const char *rest = routes + sizeof expected - 1;
    if ((*rest != ' ' && *rest != '\n') || strstr(rest, "linkdown") ||
        strchr(rest, '\n') != rest + strlen(rest) - 1) return SIM_SHARE_WAIT_CELL;
    if (!forwarding(ap->ifname) || !forwarding(CELL)) return SIM_SHARE_ERROR;
    return SIM_SHARE_ACTIVE;
}

SimShareState rootd_sim_share_sync(bool requested, const Hotspot *ap, long long now_ms) {
    if (!initialized) {
        if (!recover() || !withdraw()) return SIM_SHARE_ERROR;
        initialized = true;
    }
    SimShareState state = requested ? readiness(ap) : SIM_SHARE_OFF;
    if (state != SIM_SHARE_ACTIVE) return withdraw() ? state : SIM_SHARE_ERROR;
    if (!hotspot_equal(ap, &active.ap) && !withdraw()) return SIM_SHARE_ERROR;
    if (now_ms < recheck) return SIM_SHARE_ACTIVE;
    if (!install(ap)) {
        withdraw();
        return SIM_SHARE_ERROR;
    }
    recheck = now_ms + 15000;
    return SIM_SHARE_ACTIVE;
}
