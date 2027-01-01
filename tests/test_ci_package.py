"""Check the exact public archive before upload, without extracting any files."""
import argparse
from pathlib import PurePosixPath
import tarfile


def check(variant, archive):
    firmware = "2026.26.200.11" if variant == "atom200" else "2026.2.11"
    if variant == "atom200":
        variant = "full"
    programs = {
        "bin/allplay-rootd", "bin/allplay-usb", "bin/allplay-btbridge",
        "bin/carplay-allplay", "bin/carplay-supervisor", "bin/carplay-view",
        "apps/AllPlayView/libAllPlayView.so",
    }
    resources = {
        "apps/AllPlayView/allplay.png", "apps/AllPlayView/app.conf",
        f"compatibility/{firmware}/qtcar.buildids", f"compatibility/{firmware}/qtcar.layout",
        "licenses/qrcodegen.txt",
    }
    if variant == "full":
        programs.update({"bin/allplay-updater", "restart_media.sh", "bsa-dg-overlay.sh",
                         "inject/ptrace_call", "inject/allplay_sched4.so"})
        resources.add(f"compatibility/{firmware}/qtcar.appbox")

    # No additional files, identity or pairing directories, links or special files.
    expected = {"allplay-tesla/" + name: name in programs for name in programs | resources}
    directories = {str(p) for name in expected for p in PurePosixPath(name).parents}
    with tarfile.open(archive, "r:gz") as package:
        for item in package:
            if item.isdir() and item.name in directories:
                continue
            if not item.isfile() or item.name not in expected:
                raise SystemExit(f"Unexpected archive entry: {item.name!r}")
            if item.name.endswith("/qtcar.buildids") and firmware == "2026.26.200.11":
                from pathlib import Path
                if package.extractfile(item).read() != (Path(__file__).resolve().parents[1]/"cmake"/"qtcar.buildids").read_bytes():
                    raise SystemExit("Unexpected Atom 200.11 Build ID list")
            executable = expected.pop(item.name)
            if not item.size or (executable and (item.mode & 0o111) != 0o111):
                raise SystemExit(f"Empty file or missing execute permissions: {item.name!r}")
    if expected:
        raise SystemExit(f"Missing archive entries: {sorted(expected)}")
    print(f"Verified {variant} package with {len(programs) + len(resources)} files")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("variant", choices=("hosted", "full", "atom200"))
    parser.add_argument("archive")
    args = parser.parse_args()
    check(args.variant, args.archive)
