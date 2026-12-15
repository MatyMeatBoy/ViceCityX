#!/usr/bin/env python3
"""Build a local Ports ZIP from a compiled ViceCityX ARM64 Vulkan tree."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from translate_librw_shaders import GAME_VARIANTS, VARIANTS


def candidate_files(build_dir: Path, version: str) -> dict[str, tuple[bytes, int]]:
    engine = build_dir / "src" / "reVC"
    engine_data = engine.read_bytes()
    elf64_little_endian = b"\x7fELF\x02\x01"
    if not engine_data.startswith(elf64_little_endian) or engine_data[18:20] != b"\xb7\x00":
        raise ValueError("Expected a little-endian AArch64 ELF in src/reVC")
    dynamic_tags = subprocess.check_output(["readelf", "-dW", engine], text=True)
    libraries = re.findall(r"Shared library: \[([^]]+)\]", dynamic_tags)
    if "libvulkan.so.1" not in libraries:
        raise ValueError("This build does not link the Vulkan loader")
    if "(RPATH)" in dynamic_tags or "(RUNPATH)" in dynamic_tags:
        raise ValueError("Unexpected runtime library path in the ELF")

    launcher = Path(__file__).with_name("ViceCityX.sh").read_bytes().replace(b"\r\n", b"\n")
    files = {
        "ports/ViceCityX.sh": (launcher, 0o755),
        "ports/vicecityx/vicecityx": (engine_data, 0o755),
        "ports/vicecityx/VERSION": (f"{version}\n".encode(), 0o644),
        "ports/vicecityx/RUNTIME-LIBRARIES.txt": ("\n".join(libraries).encode() + b"\n", 0o644),
    }
    for variant in sorted({**VARIANTS, **GAME_VARIANTS}):
        for stage in ("vert", "frag"):
            filename = f"{variant}.{stage}.spv"
            data = (build_dir / "vulkan-shaders" / filename).read_bytes()
            if len(data) <= 20 or len(data) % 4 or data[:4] != b"\x03\x02\x23\x07":
                raise ValueError(f"Invalid SPIR-V container: {filename}")
            files[f"ports/vicecityx/vulkan-shaders/{filename}"] = (data, 0o644)
    checksum_lines = [
        f"{hashlib.sha256(data).hexdigest()}  {name}\n"
        for name, (data, _) in sorted(files.items())
    ]
    files["SHA256SUMS"] = ("".join(checksum_lines).encode(), 0o644)
    return files


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]*", args.version):
        parser.error("version must contain only letters, digits, dots, underscores and hyphens")
    if args.output.suffix.lower() != ".zip":
        parser.error("output must end with .zip")
    try:
        files = candidate_files(args.build_dir, args.version)
        with tempfile.NamedTemporaryFile(dir=args.output.parent, prefix=".vicecityx-") as staging:
            with ZipFile(staging, "w", compression=ZIP_DEFLATED) as archive:
                for name, (data, mode) in sorted(files.items()):
                    entry = ZipInfo(name)
                    entry.create_system = 3
                    entry.external_attr = (stat.S_IFREG | mode) << 16
                    entry.compress_type = ZIP_DEFLATED
                    archive.writestr(entry, data)
            with ZipFile(staging) as archive:
                if set(archive.namelist()) != files.keys() or archive.testzip() is not None:
                    raise ValueError("ZIP verification failed")
            os.link(staging.name, args.output)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"ViceCityX package: {exc}\n")
    print(f"{hashlib.sha256(args.output.read_bytes()).hexdigest()}  {args.output}")


if __name__ == "__main__":
    main()
