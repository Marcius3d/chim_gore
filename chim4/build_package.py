"""Builds the CHIM (new) mod zip of CHIM Gore: CHIMGore.dll + .ini + CHIM/Plugins/chim-gore/.

    python chim4/build_package.py --check-only
    python chim4/build_package.py --dll chim4/SkyrimPlugin/build/release/CHIMGore.dll

The CHIM (Legacy) packages are built by scripts/build_packages.py, which this script does not touch.
"""
import argparse
import io
import json
import re
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
DIST = ROOT / "dist"
PLUGIN_DIR = ROOT / "CHIM" / "Plugins" / "chim-gore"
INI = ROOT / "SkyrimPlugin" / "package" / "SKSE" / "Plugins" / "CHIMGore.ini"


def read_versions() -> dict[str, str]:
    cmake = (ROOT / "SkyrimPlugin" / "CMakeLists.txt").read_text(encoding="utf-8")
    main = (ROOT / "SkyrimPlugin" / "src" / "main.cpp").read_text(encoding="utf-8")
    return {
        "chim4/CHIM/Plugins/chim-gore/plugin.json": json.loads((PLUGIN_DIR / "plugin.json").read_text(encoding="utf-8"))["version"],
        "chim4/SkyrimPlugin/CMakeLists.txt": re.search(r"project\(\s*\w+\s+VERSION\s+([0-9.]+)", cmake).group(1),
        "chim4/SkyrimPlugin/vcpkg.json": json.loads((ROOT / "SkyrimPlugin" / "vcpkg.json").read_text(encoding="utf-8"))["version-string"],
        "chim4/SkyrimPlugin/src/main.cpp": re.search(r'kPluginVersion\s*=\s*"([^"]+)"', main).group(1),
    }


def plugin_files() -> list[tuple[str, bytes]]:
    files = []
    for path in sorted(PLUGIN_DIR.rglob("*")):
        rel = path.relative_to(PLUGIN_DIR)
        # The game skips paths with a segment that starts with "." and a root checksums.sha256.
        if path.is_file() and not any(part.startswith(".") for part in rel.parts) and rel.as_posix() != "checksums.sha256":
            files.append((f"CHIM/Plugins/chim-gore/{rel.as_posix()}", path.read_bytes()))
    return files


def zip_bytes(entries: list[tuple[str, bytes]]) -> bytes:
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for name, data in entries:
            info = zipfile.ZipInfo(name, date_time=(2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            archive.writestr(info, data)
    return buffer.getvalue()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dll", type=Path, help="CHIMGore.dll built from chim4/SkyrimPlugin")
    parser.add_argument("--check-only", action="store_true")
    args = parser.parse_args()

    versions = read_versions()
    unique = set(versions.values())
    if len(unique) != 1:
        for where, value in versions.items():
            print(f"  {where}: {value}")
        sys.exit("error: version numbers differ")
    version = unique.pop()
    print(f"CHIM Gore for CHIM {version}")
    if args.check_only:
        plugin_files()
        return 0
    if not args.dll or not args.dll.is_file():
        sys.exit("error: --dll must name the CHIMGore.dll built from chim4/SkyrimPlugin")

    DIST.mkdir(exist_ok=True)
    entries = [
        ("SKSE/Plugins/CHIMGore.dll", args.dll.read_bytes()),
        ("SKSE/Plugins/CHIMGore.ini", INI.read_bytes()),
    ] + plugin_files()
    archive = zip_bytes(entries)
    for name in (f"CHIM-Gore-CHIM-{version}.zip", "CHIM-Gore-CHIM.zip"):  # versioned + stable "latest" name
        (DIST / name).write_bytes(archive)
        print(f"  chim4/dist/{name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
