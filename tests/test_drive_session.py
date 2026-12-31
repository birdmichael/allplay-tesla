"""Loopback phone and actual event pipe. No vehicle or account required."""
import os
from pathlib import Path
import struct
import subprocess as sp
import sys
import tempfile
import time

from test_receiver_touch import wait_for


def run(binaries, clip, work):
    fd = os.memfd_create("session-fixture")
    os.ftruncate(fd, 32768)
    log = work / "receiver.log"
    phone = work / "phone.log"
    env = dict(os.environ, ALLPLAY_RENDER="software", ALLPLAY_MIC="off", ALLPLAY_DRIVE_FD=str(fd))
    with log.open("wb") as err, sp.Popen([binaries / "test-receiver-touch"], stdin=sp.PIPE,
            stdout=sp.DEVNULL, stderr=err, env=env, pass_fds=[fd]) as rx:
        def command(action):
            rx.stdin.write((action + "\n").encode())
            rx.stdin.flush()

        def observe(check):
            deadline = time.monotonic() + 7
            while time.monotonic() < deadline:
                stamp, start, stage, night, path, fps, slow, cpu, rss, paused = struct.unpack(
                    "=qq8i", os.pread(fd, 48, 0))
                if stamp and check(stage, fps, paused):
                    return
                assert rx.poll() is None, log.read_text()
                time.sleep(.04)
            raise AssertionError((stage, fps, paused, log.read_text()[-1400:]))

        try:
            port = wait_for(log, r"Receiver ready: ifname=lo .*port=(\d+)")
            observe(lambda stage, fps, paused: stage == 0 and not paused)
            command("session 1 0")
            observe(lambda stage, fps, paused: paused)
            command("session 0 0")
            observe(lambda stage, fps, paused: not paused)
            with phone.open("wb") as out, sp.Popen([binaries/"fake_phone","--port",port,
                    "--h264",clip,"--test-view-areas","--fps","30","--loop","--seconds","30",
                    "--hold-ms","0"], stdin=sp.PIPE, stdout=out, stderr=sp.STDOUT) as child:
                try:
                    observe(lambda stage, fps, paused: stage == 2 and fps > 0)
                    command("display 1 0")
                    observe(lambda stage, fps, paused: stage == 2 and fps == 0)
                    command("display 0 2")
                    observe(lambda stage, fps, paused: stage == 2 and fps > 0)
                    command("repair 2 0")
                    command("session 1 0")
                    observe(lambda stage, fps, paused: stage == 0 and paused)
                    command("session 0 0")
                    observe(lambda stage, fps, paused: stage == 0 and not paused)
                finally:
                    if child.poll() is None:
                        child.terminate()
                    child.wait(timeout=5)
        finally:
            rx.stdin.close()
            rx.wait(timeout=5)
            os.close(fd)
    assert rx.returncode == 0
    print("PASS loopback session pause, hidden display, resume, disconnect and idle")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(sys.argv[1]), sys.argv[2], Path(tmp))
