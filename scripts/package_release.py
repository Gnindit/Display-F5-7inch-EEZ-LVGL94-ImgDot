"""Package the verified application, manifest and USB recovery image; never flash."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import zipfile

DEVICE = "guition-jc1060f570c-imgdot"
PROJECT = "guition_jc1060f570c"
SLOT_SIZE = 0x640000


def image_version(image):
    if len(image) < 288 or len(image) > SLOT_SIZE:
        raise ValueError("Application does not fit the OTA slot")
    if image[0] != 0xE9 or struct.unpack_from("<H", image, 12)[0] != 32:
        raise ValueError("Not an ESP32-S31 application")
    if struct.unpack_from("<I", image, 32)[0] != 0xABCD5432:
        raise ValueError("Missing application descriptor (bootloader/merged image?)")
    version = image[48:80].split(b"\0", 1)[0].decode("ascii")
    project = image[80:112].split(b"\0", 1)[0].decode("ascii")
    if project != PROJECT:
        raise ValueError("Wrong application project")
    return version


def stable_version(version):
    return (len(version) <= 31 and
            re.fullmatch(r"v?(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)", version) and
            all(int(part) <= 65535 for part in version.lstrip("v").split(".")))


def manifest_text(image, version):
    if not stable_version(version) or image_version(image) != version:
        raise ValueError("Manifest version must match the stable application version")
    return (f"format=1\ndevice={DEVICE}\nversion={version}\nsize={len(image)}\n"
            f"sha256={hashlib.sha256(image).hexdigest()}\nimage=firmware.bin\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=Path("dist"))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    build = root / ".pio/build/Guition_7"
    image = (build / "firmware.bin").read_bytes()
    version = image_version(image)
    release_tag = os.environ.get("RELEASE_TAG", "")
    if release_tag and (not stable_version(release_tag) or version != release_tag):
        raise ValueError("RELEASE_TAG and firmware descriptor do not match")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    # Prevent an old manifest from leaking into a development artifact.
    (output / "firmware.manifest").unlink(missing_ok=True)
    (output / "firmware.bin").write_bytes(image)
    if stable_version(version):
        (output / "firmware.manifest").write_text(manifest_text(image, version))

    # pioarduino already merges recovery firmware using the SDK's flash offsets.
    # Validate every component before copying so stale factory images are rejected.
    flash = json.loads((build / "flasher_args.json").read_text())
    factory = (build / "firmware.factory.bin").read_bytes()
    for key, file in [("bootloader", "bootloader.bin"),
                      ("partition-table", "partitions.bin"),
                      ("otadata", "ota_data_initial.bin"), ("app", "firmware.bin")]:
        offset = int(flash[key]["offset"], 0)
        component = (build / file).read_bytes()
        if factory[offset:offset + len(component)] != component:
            raise ValueError(f"Factory image does not match {key}; rebuild before packaging")
    (output / "guition-jc1060f570c-factory.bin").write_bytes(factory)
    shutil.copyfile(root / "docs/OTA.md", output / "OTA.md")
    with zipfile.ZipFile(output / "LICENSES.zip", "w", zipfile.ZIP_DEFLATED) as archive:
        for path in (root / "LICENSE", root / "THIRD_PARTY.md", root / "licenses/JetBrainsMono-OFL.txt"):
            archive.write(path, path.relative_to(root))
        for component in (root / "components", root / "managed_components"):
            for path in sorted(component.rglob("*")):
                if path.is_file() and ("licen" in path.name.lower() or path.name == "COPYRIGHTS.md"):
                    archive.write(path, path.relative_to(root))
    names = ["firmware.bin", "guition-jc1060f570c-factory.bin", "OTA.md", "LICENSES.zip"]
    if (output / "firmware.manifest").exists():
        names.append("firmware.manifest")
    (output / "SHA256SUMS").write_text("".join(
        f"{hashlib.sha256((output / name).read_bytes()).hexdigest()}  {name}\n" for name in names
    ))
    print(f"Packaged {version} in {output}")


if __name__ == "__main__":
    main()
