// Loopback fixtures only. No vehicle services or network access required.
#include "media_panel.h"
#include <arpa/inet.h>
#include <cassert>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>
using allplay::media_panel::MediaPanelBridge;

static int listener(unsigned port) {
    int fd=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
    assert(fd>=0);
    sockaddr_in a{};
    a.sin_family=AF_INET;
    a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    a.sin_port=htons(port);
    assert(!bind(fd,reinterpret_cast<sockaddr*>(&a),sizeof a) && !listen(fd,4));
    return fd;
}
int main(){
    // The native audiod endpoint is reserved even during its startup.
    MediaPanelBridge invalid(18466,9001);
    assert(!invalid.start());
    int audio=listener(18466), adapter=listener(9001);
    int busy=listener(18777);
    MediaPanelBridge panel;
    assert(!panel.start());
    pollfd p[]={{audio,POLLIN,0},{adapter,POLLIN,0}};
    assert(poll(p,2,120)==0);
    close(busy);
    assert(panel.start() && panel.start());
    assert(poll(p,2,2000)==1 && !p[0].revents && (p[1].revents&POLLIN));
    int ws=accept(adapter,nullptr,nullptr);
    assert(ws>=0);
    close(ws);
    panel.stop();
    close(adapter);
    close(audio);
}
