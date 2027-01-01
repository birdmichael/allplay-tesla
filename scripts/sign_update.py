"""Sign an immutable full release, including its channel and build number."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

env = os.environ
sha = env["RELEASE_SHA"]
number = int(env["RELEASE_BUILD"])
channel = env["CHANNEL"]
if not re.fullmatch("[a-f0-9]{40}", sha) or number < 1 or channel not in ("stable", "preview"):
    raise SystemExit("Invalid release")
firmware = env.get("RELEASE_FIRMWARE", "2026.2.11")
if firmware not in ("2026.2.11", "2026.26.200.11"):
    raise SystemExit("Unsupported firmware")
manifest = "update.json" if firmware == "2026.2.11" else f"update-{firmware}.json"
name = f"bm-carplay-atom-{firmware}-full-{sha}.tar.gz"
archive = Path(name).read_bytes()
version = re.search(r'project\("Bm Carplay" VERSION ([0-9.]+)', Path("../CMakeLists.txt").read_text())[1]
data = dict(version=version, build=number, channel=channel, platform="atom",
            firmware=firmware, variant="full", commit=sha, asset=name,
            sha256=hashlib.sha256(archive).hexdigest(), size=len(archive),
            minUpdaterVersion=1, changelog=" ".join(env.get("NOTES","").split())[:100])
Path(manifest).write_text(json.dumps(data, ensure_ascii=False)+"\n")
with tempfile.TemporaryDirectory() as tmp:
    key = Path(tmp)/"key"
    key.write_text(env.pop("SIGNING_KEY"))
    pub = subprocess.check_output(["openssl","pkey","-in",key,"-pubout","-outform","DER"])
    if pub.hex() != "302a300506032b6570032100" + env["VERIFY_KEY"]:
        raise SystemExit("Incorrect Ed25519 signing key")
    subprocess.run(["openssl","pkeyutl","-sign","-rawin","-inkey",key,"-in",manifest,
                    "-out",manifest+".sig"],check=True)
