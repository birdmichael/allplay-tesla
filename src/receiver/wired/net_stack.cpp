#include "net_stack.h"

#include <arpa/inet.h>

namespace carplay {

std::string Ip6Endpoint::str() const {
    char buf[INET6_ADDRSTRLEN] = {0};
    if (is_v4_mapped()) {
        ::inet_ntop(AF_INET, addr.data() + 12, buf, sizeof(buf));
        return std::string(buf) + ":" + std::to_string(port);
    }
    ::inet_ntop(AF_INET6, addr.data(), buf, sizeof(buf));
    return std::string("[") + buf + "]:" + std::to_string(port);
}

} // namespace carplay
