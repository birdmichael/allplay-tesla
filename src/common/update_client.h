#pragma once
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// One-way, nonblocking. The updater checks sender credentials and worker PIDs.
static inline int update_send(char action) {
    struct sockaddr_un addr = {AF_UNIX, "/run/allplay-update.sock"};
    int fd = socket(AF_UNIX, SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    int ok = sendto(fd, &action, 1, MSG_NOSIGNAL, (struct sockaddr *)&addr, sizeof addr)==1;
    close(fd);
    return ok;
}
