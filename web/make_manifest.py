"""Write manifest.json (16 MB flash) and manifest-8mb.json (8 MB flash, files from make_8mb.py)
for ESP Web Tools into the given site folder. index.html picks one by the size of the flash.

The firmware version is read from src/config.h (FW_VERSION). The image is flashed in
parts, so the settings partition (WiFi, printers at 0x9000) survives an update when
"erase" is not chosen in the installer.

usage: python web/make_manifest.py <site folder>
"""
import json
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parent.parent
site = pathlib.Path(sys.argv[1])
version = re.search(r'#define\s+FW_VERSION\s+"([^"]+)"', (root / "src" / "config.h").read_text()).group(1)


def write(file, name, bootloader, partitions):
    manifest = {
        "name": name,
        "version": version,
        "new_install_prompt_erase": True,
        "builds": [{
            "chipFamily": "ESP32-S3",
            "parts": [
                {"path": bootloader, "offset": 0x0},
                {"path": partitions, "offset": 0x8000},
                {"path": "boot_app0.bin", "offset": 0xE000},
                {"path": "firmware.bin", "offset": 0x10000},
            ],
        }],
    }
    (site / file).write_text(json.dumps(manifest, indent=2))


write("manifest.json", "Open Deck", "bootloader.bin", "partitions.bin")
write("manifest-8mb.json", "Open Deck (8 MB test version)", "bootloader-8mb.bin", "partitions-8mb.bin")
print(f"manifests for version {version}")
