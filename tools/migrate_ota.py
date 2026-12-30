"""One-time USB migration from the original RainMaker factory layout, using ESP-IDF 5.4."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components" / "partition_table"))
from gen_esp32part import PartitionTable

BUILD = Path(__file__).resolve().parents[1] / "build"
DATA = {
    "nvs": (1, 2, 0x9000, 0x6000),
    "phy_init": (1, 1, 0xF000, 0x1000),
    "model": (1, 0x82, 0x610000, 0x300000),
    "fctry": (1, 2, 0x910000, 0x10000),
}
LEGACY = {**DATA, "factory": (0, 0, 0x10000, 0x600000)}
TARGET = {
    **DATA,
    "ota_0": (0, 0x10, 0x10000, 0x600000),
    "ota_1": (0, 0x11, 0x920000, 0x600000),
    "otadata": (1, 0, 0xF20000, 0x2000),
}


def check_table(raw, expected):
    table = PartitionTable.from_binary(raw)
    table.verify()
    actual = {p.name: (p.type, p.subtype, p.offset, p.size) for p in table}
    if actual != expected or len(table) != len(expected) or any(p.encrypted for p in table):
        raise SystemExit("Unexpected partition layout. Do not use this migration on an OTA device.")


def check_build():
    for directory in (BUILD, BUILD / "bootloader"):
        config = (directory / "config" / "sdkconfig.h").read_text().splitlines()
        if "#define CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE 1" not in config:
            raise SystemExit("Rebuild both app and bootloader with rollback enabled.")
    images = {
        0: BUILD / "bootloader" / "bootloader.bin",
        0x8000: BUILD / "partition_table" / "partition-table.bin",
        0x10000: BUILD / "box3_dashboard.bin",
        0xF20000: BUILD / "ota_data_initial.bin",
    }
    check_table(images[0x8000].read_bytes(), TARGET)
    for address, limit in [(0, 0x8000), (0x8000, 0x1000), (0x10000, 0x600000)]:
        if not 0 < images[address].stat().st_size <= limit:
            raise SystemExit(f"Invalid image size: {images[address].name}")
    if images[0xF20000].read_bytes() != b"\xff" * 8192:
        raise SystemExit("Expected blank OTA metadata.")
    return images


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--install", metavar="PORT", help="Back up and migrate the connected BOX-3")
    args = parser.parse_args()
    images = check_build()
    if not args.install:
        print("Build layout checked. No device access.")
        return

    tool = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port",
            args.install, "--baud", "921600"]

    def flash(*command, reboot=False):
        subprocess.run([*tool, "--after",
                        "hard_reset" if reboot else "no_reset", *command], check=True)

    backup = BUILD / "before-ota.bin"
    if backup.exists():
        raise SystemExit("Move the existing before-ota.bin to private storage before retrying.")
    info = subprocess.check_output([*tool, "--after", "no_reset", "flash_id"], text=True)
    if "Detected flash size: 16MB" not in info:
        raise SystemExit("Expected 16 MB flash; no changes made.")
    flash("read_flash", "0", "0x920000", backup)
    original = backup.read_bytes()
    if len(original) != 0x920000:
        raise SystemExit("Incomplete backup.")
    check_table(original[0x8000:0x9000], LEGACY)
    model = (BUILD / "srmodels" / "srmodels.bin").read_bytes()
    if not model or not original.startswith(model, 0x610000):
        raise SystemExit("Installed speech model differs; migration stopped before writing.")

    # Keep the chip in the ROM loader until the original data partitions have been verified.
    with TemporaryDirectory(dir=BUILD) as temp:
        verify = []
        for name, (_, _, offset, size) in DATA.items():
            path = Path(temp) / name
            path.write_bytes(original[offset:offset + size])
            verify.extend([hex(offset), path])
        files = [item for offset, path in images.items() for item in (hex(offset), path)]
        flash("write_flash", *files)
        flash("verify_flash", *verify, reboot=True)
    print("Migration verified. Keep build/before-ota.bin private; it contains device credentials.")


if __name__ == "__main__":
    main()
