"""Make the files for boards with 8 MB flash from the normal (16 MB) build.

The firmware itself is the same. ESP-IDF refuses to start when the flash chip is smaller than
the size written in the bootloader's header, so that header gets 8 MB, and the partition table
is the smaller one (partitions_8mb.csv).

usage: python web/make_8mb.py <build folder> <framework-arduinoespressif32/tools> <output folder>
writes bootloader-8mb.bin, partitions-8mb.bin and firmware-8mb.factory.bin (everything in one
file for address 0x0; flashing that one erases the settings)
"""
import hashlib
import pathlib
import subprocess
import sys

root = pathlib.Path(__file__).resolve().parent.parent
build, tools, out = (pathlib.Path(p) for p in sys.argv[1:4])
APP_AT, APP_MAX = 0x10000, 0x400000

boot = bytearray((build / "bootloader.bin").read_bytes())
if boot[0] != 0xE9 or boot[3] >> 4 != 4:
    sys.exit("bootloader.bin: not an image for 16 MB flash")
if boot[23] != 1 or hashlib.sha256(boot[:-32]).digest() != boot[-32:]:
    sys.exit("bootloader.bin: no valid SHA-256 at the end")
boot[3] = 3 << 4 | boot[3] & 0x0F                    # flash size: 3 = 8 MB
boot[-32:] = hashlib.sha256(boot[:-32]).digest()

app = (build / "firmware.bin").read_bytes()
if len(app) > APP_MAX:
    sys.exit(f"firmware.bin is too big for 8 MB boards: {len(app)} of {APP_MAX} bytes")

out.mkdir(parents=True, exist_ok=True)
(out / "bootloader-8mb.bin").write_bytes(boot)
subprocess.run([sys.executable, str(tools / "gen_esp32part.py"), "-q", "--flash-size", "8MB",
                str(root / "partitions_8mb.csv"), str(out / "partitions-8mb.bin")], check=True)

image = bytearray(b"\xff" * (APP_AT + len(app)))
for at, data in ((0x0, boot), (0x8000, (out / "partitions-8mb.bin").read_bytes()),
                 (0xE000, (tools / "partitions" / "boot_app0.bin").read_bytes()), (APP_AT, app)):
    image[at:at + len(data)] = data
(out / "firmware-8mb.factory.bin").write_bytes(image)
print(f"8 MB files written, firmware uses {len(app) * 100 // APP_MAX} % of its slot")
