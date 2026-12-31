import importlib.util
from pathlib import Path
import tempfile

spec = importlib.util.spec_from_file_location("slots", Path(__file__).resolve().parents[1] / "scripts/release_slots.py")
slots = importlib.util.module_from_spec(spec)
spec.loader.exec_module(slots)
with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    src, dst = base / "src", base / "dest"
    for file in slots.FILES + ("identity/fixture", "phone-state/fixture"):
        path = src / file
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text("first")
    first = slots.change(dst, src)
    assert not (dst / "current/identity").exists() and not (dst / "current/phone-state").exists()
    (src / slots.FILES[0]).write_text("second")
    second = slots.change(dst, src)
    assert second != first and slots.change(dst, src) == second
    assert slots.change(dst) == first
    (dst / second / slots.FILES[0]).write_text("bad copy")
    try:
        slots.change(dst)
        raise AssertionError("Unexpected switch")
    except ValueError:
        assert (dst / "current").resolve() == dst / first
