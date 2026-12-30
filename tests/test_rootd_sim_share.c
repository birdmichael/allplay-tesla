// Simulate the firmware's policy routing and iptables. No network privileges.
#ifndef ROOTD_SIM_SHARE_TEST
#error "Use only with the simulated network commands"
#endif
#define _GNU_SOURCE
#include "rootd_sim_share.h"
#include "rootd_ap_config.h"
#include "rootd_net.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define JOURNAL "sim-share.rules"
#define MAX_FW 32
static const Hotspot ap = {"wlan1", "192.168.22.2", 24, 11};
static const Hotspot bridge = {"br-ap", "10.9.8.33", 27, 42};
static const Hotspot board = {ROOTD_AP_NAME, "192.168.245.1", 29, 244};
static const char cellular_path[] = "1.1.1.1 from 192.168.245.2 via 192.168.20.1 dev eth0.2 table cellular\n"
                                    "    cache iif " ROOTD_AP_NAME "\n";
static const char *path;
static unsigned lookups;
static const char good_route[] = "default via 192.168.20.1 dev eth0.2 \n";
static const char *route = good_route;
static bool cell, forward_enabled = true;
static unsigned queries, writes, add_calls;
static int fail_add_seq = -1;
static const char *fail_del;
static char route_rule[160];
static char fw[MAX_FW][512];
static unsigned fw_count;

bool cell_up(void) { return cell; }
bool forwarding(const char *dev) {
    assert(!strcmp(dev, "eth0.2") || !strcmp(dev, "wlan1") || !strcmp(dev, "br-ap") ||
           !strcmp(dev, board.ifname));
    return forward_enabled;
}

static int find_fw(const char *key) {
    for (unsigned i = 0; i < fw_count; ++i)
        if (!strcmp(fw[i], key)) return (int)i;
    return -1;
}

static void inject_fw(const char *key) {
    assert(fw_count < MAX_FW && strlen(key) < sizeof fw[0] && find_fw(key) < 0);
    strcpy(fw[fw_count++], key);
}

static void remove_fw(int idx) {
    assert(idx >= 0 && (unsigned)idx < fw_count);
    memmove(fw[idx], fw[idx + 1], (fw_count - (unsigned)idx - 1) * sizeof fw[0]);
    --fw_count;
}

int route_exec(const char *const a[], char *out, size_t cap) {
    ++queries;
    if (!strcmp(a[0], "route")) {
        if (!strcmp(a[1], "get")) {
            assert(!strcmp(a[2], "1.1.1.1") && !strcmp(a[3], "from") &&
                   !strcmp(a[4], "192.168.245.2") && !strcmp(a[5], "iif") &&
                   !strcmp(a[6], board.ifname) && !a[7]);
            char expect[128];
            snprintf(expect, sizeof expect, "from 192.168.245.0/29 iif %s lookup cellular",
                     board.ifname);
            assert(strstr(route_rule, expect));
            ++lookups;
            if (!path) return 2;
            assert(strlen(path) < cap);
            strcpy(out, path);
            return 0;
        }
        assert(!strcmp(a[1], "show") && !strcmp(a[2], "table") && !strcmp(a[3], "cellular") &&
               !strcmp(a[4], "default") && !a[5]);
        if (!route) return 2;
        assert(strlen(route) < cap);
        strcpy(out, route);
        return 0;
    }
    assert(!strcmp(a[0], "rule") && !strcmp(a[2], "pref") && !strcmp(a[3], "18220"));
    if (!strcmp(a[1], "show")) {
        assert(!a[4] && strlen(route_rule) < cap);
        strcpy(out, route_rule);
        return 0;
    }
    assert(!strcmp(a[4], "from") && !strcmp(a[6], "iif") && !strcmp(a[8], "lookup") &&
           !strcmp(a[9], "cellular") && !a[10]);
    char line[128];
    snprintf(line, sizeof line, "18220:\tfrom %s iif %s lookup cellular\n", a[5], a[7]);
    if (!strcmp(a[1], "add")) {
        ++writes;
        if (fail_add_seq >= 0) {
            bool fail = (int)add_calls == fail_add_seq;
            ++add_calls;
            if (fail) return 2;
        }
        assert(!route_rule[0]);
        strcpy(route_rule, line);
        return 0;
    }
    assert(!strcmp(a[1], "del"));
    ++writes;
    if (strcmp(route_rule, line)) return 1;
    route_rule[0] = 0;
    return 0;
}

int firewall_exec(const char *const a[], char *output, size_t cap) {
    ++queries;
    assert(!output && !cap);
    bool nat = !strcmp(a[0], "-t");
    const char *op;
    char key[512] = {0};
    if (nat) {
        assert(!strcmp(a[1], "nat") && !strcmp(a[3], "POSTROUTING"));
        op = a[2];
        strcpy(key, "nat");
        for (size_t i = 3; a[i]; ++i) {
            assert(strlen(key) + 2 + strlen(a[i]) <= sizeof key);
            strcat(key, " ");
            strcat(key, a[i]);
        }
    } else {
        assert(!strcmp(a[1], "FORWARD"));
        op = a[0];
        strcpy(key, "filter");
        for (size_t i = 1; a[i]; ++i) {
            assert(strlen(key) + 2 + strlen(a[i]) <= sizeof key);
            strcat(key, " ");
            strcat(key, a[i]);
        }
    }
    int idx = find_fw(key);
    if (!strcmp(op, "-C")) return idx < 0 ? 1 : 0;
    ++writes;
    if (!strcmp(op, "-A")) {
        assert(idx < 0);
        if (fail_add_seq >= 0) {
            bool fail = (int)add_calls == fail_add_seq;
            ++add_calls;
            if (fail) return 2;
        }
        inject_fw(key);
        return 0;
    }
    assert(!strcmp(op, "-D"));
    if (fail_del && strstr(key, fail_del)) return 2;
    if (idx < 0) return 1;
    remove_fw(idx);
    return 0;
}

static void expect_fw(const char *key) { assert(find_fw(key) >= 0); }

static void check_active(void) {
    assert(!strcmp(route_rule, "18220:\tfrom 192.168.22.0/24 iif wlan1 lookup cellular\n"));
    assert(fw_count == 12);
    expect_fw("nat POSTROUTING -s 192.168.22.2 -o eth0.2 -j RETURN");
    expect_fw("nat POSTROUTING -s 192.168.22.0/24 -o eth0.2 -j MASQUERADE");
    expect_fw("filter FORWARD -i eth0.2 -o wlan1 -d 192.168.22.0/24 -m conntrack "
              "--ctstate ESTABLISHED,RELATED -j ACCEPT");
    const char *ranges[] = {"0.0.0.0/8", "10.0.0.0/8", "100.64.0.0/10", "127.0.0.0/8",
        "169.254.0.0/16", "172.16.0.0/12", "192.168.0.0/16", "224.0.0.0/3"};
    int accept = find_fw("filter FORWARD -i wlan1 -o eth0.2 -s 192.168.22.0/24 "
                         "-m conntrack --ctstate NEW,ESTABLISHED,RELATED -j ACCEPT");
    assert(accept == 11);
    for (size_t i = 0; i < sizeof ranges / sizeof *ranges; ++i) {
        char key[256];
        snprintf(key, sizeof key, "filter FORWARD -i wlan1 -o eth0.2 -s 192.168.22.0/24 "
                 "-d %s -m conntrack --ctstate NEW,ESTABLISHED,RELATED -j RETURN", ranges[i]);
        int idx = find_fw(key);
        assert(idx >= 0 && idx < accept);
    }
    for (unsigned i = 0; i < fw_count; ++i) assert(!strstr(fw[i], "iprange"));
}

static void check_bridge(void) {
    assert(!strcmp(route_rule, "18220:\tfrom 10.9.8.32/27 iif br-ap lookup cellular\n"));
    assert(fw_count == 12);
    expect_fw("nat POSTROUTING -s 10.9.8.33 -o eth0.2 -j RETURN");
    expect_fw("nat POSTROUTING -s 10.9.8.32/27 -o eth0.2 -j MASQUERADE");
    expect_fw("filter FORWARD -i eth0.2 -o br-ap -d 10.9.8.32/27 -m conntrack "
              "--ctstate ESTABLISHED,RELATED -j ACCEPT");
    expect_fw("filter FORWARD -i br-ap -o eth0.2 -s 10.9.8.32/27 -m conntrack "
              "--ctstate NEW,ESTABLISHED,RELATED -j ACCEPT");
}

static void check_board(void) {
    char line[160], key[256];
    snprintf(line, sizeof line, "18220:\tfrom 192.168.245.0/29 iif %s lookup cellular\n",
             board.ifname);
    assert(!strcmp(route_rule, line));
    assert(fw_count == 12);
    expect_fw("nat POSTROUTING -s 192.168.245.1 -o eth0.2 -j RETURN");
    expect_fw("nat POSTROUTING -s 192.168.245.0/29 -o eth0.2 -j MASQUERADE");
    snprintf(key, sizeof key, "filter FORWARD -i eth0.2 -o %s -d 192.168.245.0/29 "
             "-m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT", board.ifname);
    expect_fw(key);
    snprintf(key, sizeof key, "filter FORWARD -i %s -o eth0.2 -s 192.168.245.0/29 "
             "-m conntrack --ctstate NEW,ESTABLISHED,RELATED -j ACCEPT", board.ifname);
    expect_fw(key);
}

int main(void) {
    char dir[] = "/tmp/sim-share-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    long long t = 0;
    // A previous daemon left its masquerade rule behind. Don't touch a foreign route.
    strcpy(route_rule, "unrelated rule\n");
    FILE *f = fopen(JOURNAL, "we");
    assert(f && !fchmod(fileno(f), 0600));
    assert(fputs("v1 11 wlan1 192.168.22.2 24 4\n", f) >= 0 && !fclose(f));
    inject_fw("nat POSTROUTING -s 192.168.22.0/24 -o eth0.2 -j MASQUERADE");
    assert(rootd_sim_share_sync(false, NULL, ++t) == SIM_SHARE_OFF);
    assert(!fw_count && !strcmp(route_rule, "unrelated rule\n") && writes == 1 &&
           access(JOURNAL, F_OK) != 0);
    route_rule[0] = 0;
    queries = writes = 0;
    assert(rootd_sim_share_sync(false, &ap, ++t) == SIM_SHARE_OFF);
    assert(rootd_sim_share_sync(true, NULL, ++t) == SIM_SHARE_WAIT_AP);
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_WAIT_CELL);
    assert(!queries && !writes);
    cell = true;
    strcpy(route_rule, "unrelated rule\n");
    writes = 0;
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ERROR);
    assert(!fw_count && !strcmp(route_rule, "unrelated rule\n") && !writes);
    route_rule[0] = 0;
    const char *bad_routes[] = {NULL, "", "default via 192.168.20.1 dev wlan0\n",
        "default via 192.168.20.1 dev eth0.20\n", "default via 192.168.20.1 dev eth0.2 linkdown\n",
        "default via 192.168.20.1 dev eth0.2\ndefault dev wlan0\n"};
    for (size_t i = 0; i < sizeof bad_routes / sizeof *bad_routes; ++i) {
        route = bad_routes[i];
        assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_WAIT_CELL);
    }
    route = good_route;
    forward_enabled = false;
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ERROR);
    forward_enabled = true;
    Hotspot invalid[] = {{"eth0.2", "192.168.22.2", 24, 11}, {"wlan1", "192.168.20.3", 24, 11},
        {"bad;name", "192.168.22.2", 24, 11}, {"wlan1", "192.168.90.42", 24, 11},
        {"wlan1", "192.168.20.130", 25, 11}, {"wlan1", "192.168.90.250", 28, 11},
        {"wlan1", "192.168.22.2", 16, 11}, {"wlan1", "1.2.3.4", 24, 11}};
    writes = 0;
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i)
        assert(rootd_sim_share_sync(true, &invalid[i], ++t) == SIM_SHARE_ERROR);
    assert(!writes);
    enum { EXPECTED_RULES = 13 };
    for (int seq = 0; seq < EXPECTED_RULES; ++seq) {
        add_calls = 0;
        fail_add_seq = seq;
        writes = 0;
        assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ERROR);
        assert(!fw_count && !route_rule[0] && access(JOURNAL, F_OK) != 0);
    }
    fail_add_seq = -1;
    add_calls = 0;
    writes = 0;
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ACTIVE);
    assert(writes == EXPECTED_RULES);
    check_active();
    unsigned prior = writes;
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ACTIVE && writes == prior);
    int accept = find_fw("filter FORWARD -i wlan1 -o eth0.2 -s 192.168.22.0/24 "
                         "-m conntrack --ctstate NEW,ESTABLISHED,RELATED -j ACCEPT");
    assert(accept >= 0);
    remove_fw(accept);
    assert(rootd_sim_share_sync(true, &ap, t += 20000) == SIM_SHARE_ACTIVE);
    assert(writes > prior);
    check_active();
    assert(rootd_sim_share_sync(true, &bridge, ++t) == SIM_SHARE_ACTIVE);
    check_bridge();
    cell = false;
    assert(rootd_sim_share_sync(true, &bridge, ++t) == SIM_SHARE_WAIT_CELL &&
           !fw_count && !route_rule[0]);
    cell = true;
    // A leftover rule from an older layout is rebuilt in canonical order.
    inject_fw("filter FORWARD -i eth0.2 -o wlan1 -d 192.168.22.0/24 -m conntrack "
              "--ctstate ESTABLISHED,RELATED -j ACCEPT");
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ACTIVE);
    check_active();
    assert(rootd_sim_share_sync(true, NULL, ++t) == SIM_SHARE_WAIT_AP &&
           !fw_count && !route_rule[0]);
    assert(rootd_sim_share_sync(true, &ap, ++t) == SIM_SHARE_ACTIVE);
    check_active();
    fail_del = "MASQUERADE";
    assert(rootd_sim_share_sync(false, &ap, ++t) == SIM_SHARE_ERROR);
    assert(fw_count == 1 &&
           find_fw("nat POSTROUTING -s 192.168.22.0/24 -o eth0.2 -j MASQUERADE") == 0 &&
           !route_rule[0] && access(JOURNAL, F_OK) == 0);
    fail_del = NULL;
    assert(rootd_sim_share_sync(false, NULL, ++t) == SIM_SHARE_OFF && !fw_count &&
           !route_rule[0] && access(JOURNAL, F_OK) != 0);
    // Only the independent AP needs an additional forwarded route check.
    assert(!lookups);
    const char *wrong_paths[] = {NULL, "1.1.1.1 via 172.20.10.1 dev wlan0\n",
        "1.1.1.1 via 192.168.20.1 dev eth0.20\n", "1.1.1.1 via 192.168.20.1 dev eth0.2 linkdown\n"};
    for (size_t i = 0; i < sizeof wrong_paths / sizeof *wrong_paths; ++i) {
        path = wrong_paths[i];
        prior = writes;
        SimShareState got = rootd_sim_share_sync(true, &board, ++t);
        if (got != SIM_SHARE_ERROR)
            fprintf(stderr, "wrong_paths[%zu] got=%d fw=%u writes=%u lookups=%u\n",
                    i, got, fw_count, writes, lookups);
        assert(got == SIM_SHARE_ERROR);
        assert(!fw_count && !route_rule[0] && writes == prior + 2 &&
               access(JOURNAL, F_OK) != 0);
    }
    path = cellular_path;
    assert(rootd_sim_share_sync(true, &board, ++t) == SIM_SHARE_ACTIVE);
    check_board();
    path = wrong_paths[1];
    assert(rootd_sim_share_sync(true, &board, t += 16000) == SIM_SHARE_ERROR && !fw_count &&
           !route_rule[0]);
    path = cellular_path;
    assert(rootd_sim_share_sync(true, &board, ++t) == SIM_SHARE_ACTIVE);
    check_board();
    cell = false;
    assert(rootd_sim_share_sync(true, &board, ++t) == SIM_SHARE_WAIT_CELL && !fw_count &&
           !route_rule[0]);
    cell = true;
    assert(rootd_sim_share_sync(true, &board, ++t) == SIM_SHARE_ACTIVE);
    assert(rootd_sim_share_sync(false, &board, ++t) == SIM_SHARE_OFF && !fw_count &&
           !route_rule[0]);
    assert(!chdir("/") && !rmdir(dir));
    puts("PASS SIM sharing scope, rollback, replacement, recovery and loss of uplink");
    return 0;
}
