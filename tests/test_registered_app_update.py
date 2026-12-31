"""An application update must leave an existing QtCar registration untouched."""
from pathlib import Path
import subprocess
import sys
import tempfile

cmake, build_dir = sys.argv[1:]
view = "apps/AllPlayView/libAllPlayView.so"
files = {view, "licenses/qrcodegen.txt", "bin/carplay-supervisor", "bin/carplay-allplay",
         "bin/carplay-view"}


def install(dest):
    subprocess.run([cmake, "--install", build_dir, "--prefix", str(dest),
                    "--component", "BmCarplayUpdate"], check=True)


with tempfile.TemporaryDirectory() as work:
    base = Path(work)
    clean = base / "clean"
    install(clean)
    assert {p.relative_to(clean).as_posix() for p in clean.rglob("*") if p.is_file()} == files
    assert not any(p.is_symlink() for p in clean.rglob("*"))
    plugin = (clean / view).read_bytes()
    for name in ("AllPlay", "Bm Carplay"):
        assert name.encode() + b"\x00" in plugin
        host = base / name
        old = {"apps/AllPlayView/app.conf": f'[General]\nname="{name}"\nclass="AllPlayView"\n',
               "apps/AllPlayView/allplay.png": "original icon",
               "bin/allplay-rootd": "original platform service",
               "phone-state/fixture": "preserve pairing", "start_stable.sh": "original startup"}
        for file, content in old.items():
            dest = host / file
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_text(content)
        install(host)
        assert all((host / file).read_text() == content for file, content in old.items())
        assert all((host / file).read_bytes() == (clean / file).read_bytes() for file in files)
    print("PASS both host names, registered app metadata, startup and pairing preserved")
