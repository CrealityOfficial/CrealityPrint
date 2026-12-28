"""Write Finder's icon view settings directly onto a mounted CPack DMG."""

import base64
from importlib.util import find_spec
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def load_dependencies(target):
    # Offline builders can preinstall requirements-dmg.txt in the build venv.
    if find_spec("ds_store") and find_spec("mac_alias"):
        return
    requirements = Path(__file__).with_name("requirements-dmg.txt")
    subprocess.run([
        sys.executable, "-m", "pip", "install", "--disable-pip-version-check",
        "--no-input", "--only-binary=:all:", "--require-hashes", "--target", target,
        "-r", str(requirements),
    ], check=True)
    sys.path.insert(0, target)


def write_layout(root, bookmark):
    from ds_store.store import DSStore, codecs
    from mac_alias import Alias

    background = root / ".background/background.tif"
    positions = {"Creality Print.app": (133, 200), "Applications": (378, 200)}
    if not root.is_mount() or not background.is_file() or not all(
        (root / name).exists() for name in positions
    ):
        raise RuntimeError(f"Unexpected DMG contents at {root}")
    if bookmark[:4] != b"book" or int.from_bytes(bookmark[4:8], "little") != len(bookmark):
        raise ValueError("Invalid DMG background bookmark")

    # pBBk is only the first fragment. The default codec expects an entire bookmark.
    codecs.pop(b"pBBk", None)
    with DSStore.open(str(root / ".DS_Store"), "w+") as store:
        store["."]["bwsp"] = {
            "WindowBounds": "{{400, 335}, {500, 365}}",
            "ShowStatusBar": False, "ShowToolbar": False, "ShowTabView": False,
            "ShowSidebar": False, "ContainerShowSidebar": False,
        }
        store["."]["vSrn"] = ("long", 1)
        store["."]["icvp"] = {
            "viewOptionsVersion": 1, "backgroundType": 2,
            "backgroundColorRed": 1.0, "backgroundColorGreen": 1.0, "backgroundColorBlue": 1.0,
            "backgroundImageAlias": Alias.for_file(str(background)).to_bytes(),
            "arrangeBy": "none", "gridOffsetX": 0.0, "gridOffsetY": 0.0, "gridSpacing": 100.0,
            "iconSize": 128.0, "textSize": 12.0, "labelOnBottom": True,
            "showIconPreview": True, "showItemInfo": False,
        }
        # Finder stores the native bookmark in 1500-byte records, starting with pBBk.
        for index, offset in enumerate(range(0, len(bookmark), 1500)):
            key = "pBBk" if index == 0 else f"pBB{index - 1}"
            store["."][key] = ("blob", bookmark[offset:offset + 1500])
        for name, position in positions.items():
            store[name]["Iloc"] = position


if __name__ == "__main__":
    with TemporaryDirectory() as target:
        load_dependencies(target)
        write_layout(Path(sys.argv[1]), base64.b64decode(sys.argv[2], validate=True))
