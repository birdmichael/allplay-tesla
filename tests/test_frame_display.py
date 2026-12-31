"""Check RGB565 slots, stale viewer notifications, direct X11 and pipe fallback on Xvfb."""
import ctypes as c
import mmap
import os
import subprocess
import sys
import test_carplay_view as ui

adaptive = "--adaptive" in sys.argv

x = ui.x11 = c.CDLL("libX11.so.6")
composite = c.CDLL("libXcomposite.so.1")
x.XOpenDisplay.restype = x.XGetImage.restype = c.c_void_p
composite.XCompositeNameWindowPixmap.restype = c.c_ulong
display = ui.display = c.c_void_p(x.XOpenDisplay(None))
assert display
fd = os.memfd_create("test-frame-display")
size = 1920 * 1080 * 2
os.ftruncate(fd, size * 2)
# This test checks the exact slot/ACK stream. Clock feedback on the same
# pipe is asynchronous and is exercised separately by the pacing tests.
env = dict(os.environ, ALLPLAY_FRAME_FD=str(fd), ALLPLAY_VIEW_EPOCH="7", ALLPLAY_PACING="off",
           ALLPLAY_FRAME_VERSION="2", ALLPLAY_COLOR="auto",
           ALLPLAY_PIXEL_565="1", ALLPLAY_COMPACT_PIPE="1", ALLPLAY_RAW_TIMING="1")
args = [sys.argv[1], "--qtcar-native", "--offscreen", "--layout", "--size", "1180x1020",
        "--host-rect", "1180x1020+0+0", "--raw", "1180x1020"]
with mmap.mmap(fd, size * 2) as pixels, subprocess.Popen(
        args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env,
        bufsize=0, pass_fds=(fd,)) as proc:
    try:
        win = ui.wait_for(lambda: ui.find_window("AllPlayView"))
        composite.XCompositeRedirectWindow(display, win, 0)
        x.XSync(display, False)
        ui.expect(proc, "layout 1180 0")
        handshake = ui.next_event(proc)
        assert handshake in (b"slot 7 -1", b"slot 7 -3")
        if adaptive and handshake == b"slot 7 -1":
            sys.exit(77)  # Server or client library lacks AttachFd.
        if not adaptive:
            assert handshake == b"slot 7 -1"
        ui.expect(proc, "viewport 1180 1020")

        def send(tag, payload=b""):
            frame = tag.to_bytes(4, "little") + payload
            assert proc.stdin.write(frame) == len(frame)

        send(2048 + 6 * 2)  # Late notification from the previous viewer.
        pixels[:size] = b"\0\xf8" * (size // 2)
        send(2048 + 7 * 2 | 0x8000)
        ui.expect(proc, "slot 7 0")
        tag, xid, source = ui.next_event(proc).split()
        assert tag == b"surface" and int(xid) == win
        ui.expect(proc, "timing 1 0")
        target = composite.XCompositeNameWindowPixmap(display, win)
        ui.wait_for(lambda: ui.pixel(target, 590, 510) == 0xff0000)
        source = int(source)
        gc = c.c_void_p(x.XCreateGC(display, source, 0, None))
        x.XSetForeground(display, gc, 0x00ff00)
        x.XFillRectangle(display, source, gc, 0, 0, 1920, 1080)
        ui.host_message(win, b"_ALLPLAY_FRAME_V1", (source, 1, 0, 1, 0))
        ui.wait_for(lambda: ui.pixel(target, 590, 510) == 0x00ff00)
        # Switch from scaled full HD to a 1:1 crop. Include the very last
        # visible column and a differently colored pixel in the hidden margin.
        edge = [0xff0000, 0x0000ff] * 12
        for i, rgb in enumerate(edge + [0xffffff]):
            x.XSetForeground(display, gc, rgb)
            x.XDrawPoint(display, source, gc, 1180-len(edge)+i, 510)
        x.XFreeGC(display, gc)
        ui.host_message(win, b"_ALLPLAY_FRAME_V1", (source, 1, 1, 1, 0))
        ui.wait_for(lambda: ui.pixel(target, 1179, 510) == edge[-1])
        assert [ui.pixel(target, 1180-len(edge)+i, 510) for i in range(len(edge))] == edge
        pixels[size:] = b"\x1f\0" * (size // 2)
        send(2048 + 7 * 2 + 1 | 0x10000 | 0x4000)
        ui.expect(proc, "slot 7 1")
        ui.wait_for(lambda: ui.pixel(target, 590, 510) == 0x0000ff)
        if adaptive:
            # The compact viewport is 1:1. Verify all 256 gray levels and
            # single-pixel red and blue edges, then return to the legacy pipe.
            strip = [i * 0x010101 for i in range(256)] + [0xff0000, 0x0000ff] * 32
            row = b"".join(v.to_bytes(4, "little") for v in strip)
            start = (510 * 1180 + 300) * 4
            pixels[start:start+len(row)] = row
            send(7 | 0x10000 | 0x4000)  # Previous viewer.
            send(8 | 0x10000 | 0x4000)
            ui.expect(proc, "slot 7 -4")
            ui.wait_for(lambda: ui.pixel(target, 555, 510) == 0xffffff)
            assert [ui.pixel(target, x+300, 510) for x in range(len(strip))] == strip
        send(1920 | 0x10000, b"\0\xf8" * (1180 * 1020))
        ui.wait_for(lambda: ui.pixel(target, 590, 510) == 0xff0000)
        # A status page borrows both slots, then releases them together.
        pixels[:] = b"\x11\x22\x33\0" * (1920 * 1080)
        send((2048 + 7 * 2) | 0x80020000)
        ui.expect(proc, "slot 7 -2")
        ui.wait_for(lambda: ui.pixel(target, 590, 510) == 0x332211)
        proc.stdin.close()
        assert proc.wait(timeout=3) == 0
    finally:
        if proc.poll() is None:
            proc.kill()
os.close(fd)
