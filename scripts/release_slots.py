#!/usr/bin/env python3
"""Prepare and switch verified Bm Carplay application packages in a local release directory."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile

QR_LICENSE = Path(__file__).resolve().parents[1] / "third_party/qr/LICENSE"
FILES = (
    "bin/allplay-btbridge", "bin/allplay-rootd", "bin/allplay-usb",
    "bin/carplay-allplay", "bin/carplay-supervisor", "bin/carplay-view",
    "apps/AllPlayView/libAllPlayView.so", "apps/AllPlayView/app.conf",
    "apps/AllPlayView/allplay.png", "inject/allplay_sched4.so", "inject/ptrace_call",
    "restart_media.sh", "bsa-dg-overlay.sh",
)


def digest(root):
    files = {}
    for name in FILES:
        path = root / name
        if not path.is_file() or path.resolve() != path:
            raise ValueError(f"Invalid release file {name}")
        files[name] = [hashlib.sha256(path.read_bytes()).hexdigest(), path.stat().st_mode & 0o777]
    license_path = root / "licenses/qrcodegen.txt"
    if license_path.exists() and (license_path.is_symlink() or license_path.read_bytes() != QR_LICENSE.read_bytes()):
        raise ValueError("Unexpected QR license")
    return hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()


def verify(root, tag):
    if len(tag) != 64 or any(c not in "0123456789abcdef" for c in tag):
        raise ValueError("Invalid release id")
    folder = root / tag
    if digest(folder) != tag:
        raise ValueError(f"Release mismatch {tag}")
    if not (folder / "licenses/qrcodegen.txt").is_file():
        raise ValueError("Missing license")
    if any(p.is_symlink() or (not p.is_dir() and str(p.relative_to(folder)) not in FILES + ("licenses/qrcodegen.txt",))
           for p in folder.rglob("*")):
        raise ValueError("Unexpected file inside release")


def change(root, source=None):
    root = Path(root).resolve()
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (root / ".lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        current = root / "current"
        old = os.readlink(current) if current.is_symlink() else None
        if old:
            verify(root, old)
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            stage = Path(tmp)
            if source:
                source = Path(source).resolve()
                tag = digest(source)
                if tag == old:
                    return tag
                if not (root / tag).exists():
                    candidate = stage / "release"
                    for name in FILES:
                        dst = candidate / name
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(source / name, dst)
                        dst.chmod((source / name).stat().st_mode & 0o777)
                    (candidate / "licenses").mkdir()
                    shutil.copyfile(QR_LICENSE, candidate / "licenses/qrcodegen.txt")
                    if digest(candidate) != tag:
                        raise ValueError("Package changed during copy")
                    candidate.rename(root / tag)
            else:
                if not old:
                    raise ValueError("No current release")
                tag = os.readlink(root / "previous")
            verify(root, tag)
            # Keep the old package addressable if the final rename is interrupted.
            if old:
                (stage / "previous").symlink_to(old)
                (stage / "previous").replace(root / "previous")
            (stage / "current").symlink_to(tag)
            (stage / "current").replace(current)
            return tag


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("release_directory", type=Path)
    action = cli.add_mutually_exclusive_group(required=True)
    action.add_argument("--stage", type=Path)
    action.add_argument("--rollback", action="store_true")
    args = cli.parse_args()
    print(change(args.release_directory, args.stage))
