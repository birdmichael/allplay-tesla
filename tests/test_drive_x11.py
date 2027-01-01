"""A real viewer and simulated native host on a private Xvfb screen."""
import ctypes as c
import os
import subprocess as sp
import sys
import tempfile
import time
import test_carplay_view as ui

x = ui.x11 = c.CDLL("libX11.so.6")
composite = c.CDLL("libXcomposite.so.1")
x.XOpenDisplay.restype = x.XGetImage.restype = c.c_void_p
composite.XCompositeNameWindowPixmap.restype = c.c_ulong
display = ui.display = c.c_void_p(x.XOpenDisplay(None))
assert display
fd = os.memfd_create("quick-panel")
os.ftruncate(fd, 32768)
with tempfile.TemporaryDirectory() as home, sp.Popen(
    [sys.argv[1], "--qtcar-native", "--offscreen", "--layout", "--size", "1180x1020",
        "--host-rect", "1180x1020+0+0", "--raw", "1180x1020"],
    env=dict(os.environ,HOME=home,ALLPLAY_DRIVE_FD=str(fd),ALLPLAY_RAW_TIMING="1"),pass_fds=(fd,),
    stdin=sp.PIPE,stdout=sp.PIPE,bufsize=0) as viewer:
    try:
        win = ui.wait_for(lambda: ui.find_window("AllPlayView"))
        # The host locates its pre-existing X11 surface by the legacy ID,
        # but the human-readable title must be the actual product name.
        title=x.XInternAtom(display,b"_NET_WM_NAME",False)
        utf8=x.XInternAtom(display,b"UTF8_STRING",False)
        kind,fmt,count,extra=c.c_ulong(),c.c_int(),c.c_ulong(),c.c_ulong()
        buf=c.c_void_p()
        assert x.XGetWindowProperty(display,win,title,0,64,False,utf8,c.byref(kind),
                                    c.byref(fmt),c.byref(count),c.byref(extra),c.byref(buf))==0
        assert buf and kind.value==utf8 and fmt.value==8 and not extra.value
        try:
            assert c.string_at(buf.value,count.value)==b"Bm Carplay"
        finally:
            x.XFree(buf)
        composite.XCompositeRedirectWindow(display,win,0)
        x.XSync(display,False)
        left = ui.geometry(win)["X"]
        target = composite.XCompositeNameWindowPixmap(display,win)
        viewer.stdin.write((1180).to_bytes(4,"little")+b"\x33\x22\x11\x00"*(1180*1020))
        ui.wait_for(lambda: ui.pixel(target,590,510)==0x112233)
        ui.root_click(win,55,780,left)
        ui.wait_for(lambda: ui.pixel(target,115,210)==0xfefefe)
        ui.root_click(win,87,917,left)
        ui.wait_for(lambda: ui.pixel(target,590,510)==0x112233)
        ui.root_pointer(win,4,55,780,left)
        time.sleep(.65)
        ui.root_pointer(win,5,55,780,left)
        ui.wait_for(lambda: ui.pixel(target,115,210)==0xfefefe)
        ui.root_click(win,1064,680,left)
        ui.wait_for(lambda: ui.pixel(target,115,210)==0x606c78)
        ui.root_click(win,87,408,left)
        ui.wait_for(lambda: ui.pixel(target,115,408)==0x606c78)
        ui.root_click(win,840,517,left)
        ui.root_click(win,1022,517,left)
        ui.root_click(win,658,517,left)
        ui.root_click(win,87,507,left)
        ui.wait_for(lambda: ui.pixel(target,115,507)==0x606c78)
        ui.root_click(win,907,197,left)
        # Toggle speed and linked assist label in Display page (offset=40).
        ui.root_click(win,1040,751,left)
        ui.root_click(win,1040,853,left)
        ui.root_click(win,1040,751,left)
        # Switch to Advanced page and toggle voice recovery.
        ui.root_click(win,87,705,left)
        ui.wait_for(lambda: ui.pixel(target,115,705)==0x606c78)
        # A simulated plugin reports a failed detach, then a successful retry.
        # The geofence row must lose its toggle and regain it without input.
        root=x.XDefaultRootWindow(display)
        hooks=x.XInternAtom(display,b"_ALLPLAY_HOOK_STATUS_V1",False)
        def publish_hooks(value):
            values=(c.c_ulong*2)(value,value)
            x.XChangeProperty(display,root,hooks,6,32,0,values,2)
            x.XSync(display,False)
        def switch_pixel():
            return ui.pixel(target,1040,396)
        normal=0xfefefe
        ui.wait_for(lambda: switch_pixel()==normal)
        publish_hooks(4)
        ui.wait_for(lambda: switch_pixel()!=normal)
        publish_hooks(0)
        ui.wait_for(lambda: switch_pixel()==normal)
        ui.root_click(win,1040,500,left)
        ui.root_click(win,87,917,left)
        ui.wait_for(lambda: ui.pixel(target,590,510)==0x112233)
        lines=[]
        while len(lines)<60:
            line=ui.next_event(viewer,1)
            if not line: break
            lines.append(line)
            if line==b"display 0 1": break
        assert b"display 1 0" in lines and b"theme 1 0" in lines and b"display 0 1" in lines, lines
        assert all(f"wheel {i} 0".encode() in lines for i in (1,2,0)), lines
        assert b"speed 1 0" in lines and b"speed 1 1" in lines and b"speed 0 0" in lines, lines
        assert b"voice 1 0" in lines, lines
        assert not any(z.startswith((b"down ",b"up ")) for z in lines)
        # The receiver's full HD placeholder must not appear inside the
        # narrower viewport, even on row zero or after closing settings.
        viewer.stdin.write((1920|0x80020000).to_bytes(4,"little")+b"\xff\x00\xff\x00"*(1920*1080))
        def on_home(w=1180,h=1020):
            # Centre of the wireless glyph's dot, independent of fonts.
            return ui.pixel(target,w//2+70,min(h,1080)//2-102)==0xfefefe
        ui.wait_for(on_home)
        for y in (0,1,2,1019):
            for x0 in (0,590,1179):
                assert ui.pixel(target,x0,y) not in (0,0x161616,0xff00ff,0x112233)
        # Press light is local to the floating control. A drag out of it
        # must restore the cached page without activating the control.
        idle=ui.pixel(target,557,816)
        ui.root_pointer(win,4,557,816,left)
        ui.wait_for(lambda: ui.pixel(target,557,816)!=idle)
        assert on_home()
        ui.root_pointer(win,6,465,816,left)
        ui.wait_for(lambda: ui.pixel(target,557,816)==idle)
        ui.root_pointer(win,5,465,816,left)
        ui.root_click(win,660,816,left)
        ui.wait_for(lambda: ui.pixel(target,115,309)==0x606c78)
        ui.root_pointer(win,4,115,309,left)
        ui.wait_for(lambda: ui.pixel(target,115,309)!=0x606c78)
        ui.root_pointer(win,5,115,309,left)
        ui.wait_for(lambda: ui.pixel(target,115,309)==0x606c78)
        ui.root_click(win,87,917,left)
        ui.wait_for(on_home)
        ui.root_click(win,87,917,left)
        ui.wait_for(lambda: ui.pixel(target,115,210)==0x606c78)
        ui.root_click(win,87,917,left)
        ui.wait_for(on_home)
        for i in range(7):
            y=210+i*99
            ui.root_click(win,87,y,left)
            ui.wait_for(lambda: ui.pixel(target,115,y)==0x606c78)
            ui.root_click(win,87,917,left)
            ui.wait_for(on_home)
        # Simulate the host resizing the same window, including the 100
        # rows underneath the system bar in the taller full-screen mode.
        root=x.XDefaultRootWindow(display)
        layout=x.XInternAtom(display,b"_ALLPLAY_LAYOUT_V1",False)
        for width,height,flags in [(1920,1040,5),(1920,1180,5),(1180,1020,3)]:
            values=(c.c_ulong*3)(width,height,flags)
            x.XChangeProperty(display,root,layout,6,32,0,values,3)
            x.XSync(display,False)
            ui.wait_for(lambda: ui.geometry(win)["HEIGHT"]==height)
            x.XFreePixmap(display,target)
            target=composite.XCompositeNameWindowPixmap(display,win)
            ui.wait_for(lambda: on_home(width,height))
            last=min(height,1080)-1
            ui.wait_for(lambda: ui.pixel(target,width-1,last) not in (0,0x161616,0xff00ff,0x112233))
            for x0 in (0,width//2,width-1):
                for y0 in (0,1,2,last):
                    assert ui.pixel(target,x0,y0) not in (0,0x161616,0xff00ff)
            if width==1920:
                mid=min(height,1080)//2
                ui.root_click(win,157,mid-201,left)
                ui.wait_for(lambda: ui.pixel(target,185,mid-201)==0x606c78)
                ui.root_click(win,157,mid+407,left)
                ui.wait_for(lambda: on_home(width,height))
        # A press spanning the transition must not open a page or reach iOS.
        ui.root_pointer(win,4,660,816,left)
        viewer.stdin.write((1920|0x10000).to_bytes(4,"little")+b"\x76\x54\x32\x00"*(1920*1080))
        ui.wait_for(lambda: ui.pixel(target,590,510)==0x325476)
        ui.root_pointer(win,5,660,816,left)
        assert ui.pixel(target,10,0)==ui.pixel(target,1179,1019)==0x325476
        while (line:=ui.next_event(viewer,.15)):
            assert not line.startswith((b"down ",b"up ")),line
        print("PASS full-viewport dock, seven pages, wide navigation and return to video")
        print("PASS long press, quick panel, dark mode, performance switch, HID isolation")
    finally:
        viewer.stdin.close()
        viewer.wait(timeout=5)
os.close(fd)
