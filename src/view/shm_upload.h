// Reuse the supervisor's memfd for local MIT-SHM 1.2 uploads. Older firmware
// can lack the extension or its client libraries. Keep XPutImage available.
#pragma once
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <xcb/shm.h>

typedef struct {
    xcb_connection_t *connection;
    xcb_shm_seg_t segment;
    void *bridge, *library;
    __typeof__(&xcb_shm_put_image_checked) put;
} ShmUpload;

static bool upload_checked(xcb_connection_t *c, xcb_void_cookie_t cookie) {
    xcb_generic_error_t *error = xcb_request_check(c, cookie);
    bool ok = !error && !xcb_connection_has_error(c);
    free(error);
    return ok;
}

// Borrow the Xlib connection to preserve ordering with XRender and the UI.
// XCB takes ownership of the duplicate. The caller keeps the original fd.
static bool upload_attach(ShmUpload *u, Display *d, int fd) {
    const char *mode = getenv("ALLPLAY_XSHM");
    if (mode && !strcmp(mode, "0")) return false;
    struct sockaddr_storage local;
    socklen_t size = sizeof local;
    if (getsockname(ConnectionNumber(d), (struct sockaddr *)&local, &size) ||
        local.ss_family != AF_UNIX) return false;
    u->bridge = dlopen("libX11-xcb.so.1", RTLD_NOW | RTLD_LOCAL);
    u->library = dlopen("libxcb-shm.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!u->bridge || !u->library) return false;
    xcb_connection_t *(*connection)(Display *) = dlsym(u->bridge, "XGetXCBConnection");
    __typeof__(&xcb_shm_query_version) query = dlsym(u->library, "xcb_shm_query_version");
    __typeof__(&xcb_shm_query_version_reply) reply = dlsym(u->library, "xcb_shm_query_version_reply");
    __typeof__(&xcb_shm_attach_fd_checked) attach = dlsym(u->library, "xcb_shm_attach_fd_checked");
    u->put = dlsym(u->library, "xcb_shm_put_image_checked");
    if (!connection || !query || !reply || !attach || !u->put) return false;

    int opcode, event, error;
    if (!XQueryExtension(d, "MIT-SHM", &opcode, &event, &error)) return false;
    xcb_connection_t *c = connection(d);
    if (!c) return false;
    xcb_shm_query_version_reply_t *v = reply(c, query(c), NULL);
    if (!v) return false;
    bool supported = v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 2);
    free(v);
    if (!supported) return false;

    u->segment = xcb_generate_id(c);
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (copy < 0 || !upload_checked(c, attach(c, u->segment, copy, 1))) return false;
    u->connection = c;
    return true;
}

static bool upload_frame(ShmUpload *u, Display *d, Pixmap dst, GC gc, int width,
                         int height, int visible_width, int depth, unsigned offset) {
    if (!u->connection) return false;
    XFlushGC(d, gc);
    XFlush(d);
    // A queued request is not a fence. Wait for server consumption before
    // returning the slot to the producer, including during fullscreen swaps.
    xcb_void_cookie_t cookie = u->put(u->connection, dst, XGContextFromGC(gc),
        width, height, 0, 0, visible_width, height, 0, 0, depth, XCB_IMAGE_FORMAT_Z_PIXMAP,
        0, u->segment, offset);
    if (upload_checked(u->connection, cookie)) return true;
    u->connection = NULL;
    fputs("AllPlay MIT-SHM upload failed, using XPutImage\n", stderr);
    return false;
}

// XCloseDisplay releases the attached segment together with the pixmaps.
static void upload_close(ShmUpload *u) {
    if (u->library) dlclose(u->library);
    if (u->bridge) dlclose(u->bridge);
}
