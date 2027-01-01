"""Local receiver: a late heartbeat can survive only with recent main AAC."""
import argparse
import os
from pathlib import Path
import subprocess as sp
import tempfile
from test_allplay_audio import wait_log


def check(args, audio):
    with tempfile.TemporaryDirectory() as d:
        log = Path(d) / "receiver.log"
        conf = Path(d) / "alsa.conf"
        conf.write_text("pcm.null { type null }\n")
        env = dict(os.environ, ALSA_CONFIG_PATH=str(conf), ALLPLAY_AUDIO_DEVICE="null")
        with log.open("wb") as output, sp.Popen(
            [args.bin / "allplay-loopback"], stdin=sp.PIPE, stdout=sp.DEVNULL,
            stderr=output, env=env,
        ) as receiver:
            try:
                port = wait_log(receiver, log, r"Receiver ready: .*port=(\d+)")[1]
                cmd = [args.bin / "fake_phone", "--port", port, "--no-touch",
                       "--h264", args.video, "--fps", "30", "--test-feedback-delay",
                       "--loop", "--seconds", "7", "--hold-ms", "0"]
                if audio:
                    cmd.extend(["--aac", args.audio])
                phone = sp.run(cmd, stdout=sp.PIPE, stderr=sp.STDOUT, text=True, timeout=20)
            finally:
                receiver.stdin.close()
                try:
                    receiver.wait(timeout=5)
                except sp.TimeoutExpired:
                    receiver.kill()
                    raise
        report = log.read_text(errors="replace")
        assert receiver.returncode == 0, report
        assert "Connection accepted" in report and "starting stream" in phone.stdout
        grace = report.count("granting one 2s grace interval")
        if audio:
            assert grace == 1 and phone.returncode == 0, (phone.stdout, report)
            assert "keepalive OPTIONS 200" in phone.stdout
        else:
            assert not grace and "last read timed out" in report and phone.returncode != 0, report
        print("OK: late heartbeat, music =", audio, "grace intervals =", grace)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("bin", type=Path)
    parser.add_argument("video", type=Path)
    parser.add_argument("audio", type=Path)
    args = parser.parse_args()
    if not __debug__ or os.geteuid() == 0:
        parser.error("Run as a non-root user with assertions enabled")
    for enabled in (True, False):
        check(args, enabled)
