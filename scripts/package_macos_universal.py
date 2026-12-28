"""Assemble a Developer ID DMG from this checkout's two macOS builds."""

import argparse
import os
from pathlib import Path
import plistlib
import subprocess
import tempfile


ARCHES = ("x86_64", "arm64")
# Mach-O and fat headers in both byte orders, for 32- and 64-bit formats.
MACH_HEADERS = {n.to_bytes(4, order) for n in (0xFEEDFACE, 0xFEEDFACF, 0xCAFEBABE, 0xCAFEBABF)
                for order in ("little", "big")}


def native_files(root):
    result = set()
    for directory, _, names in os.walk(root):
        for name in names:
            path = Path(directory) / name
            if path.is_symlink():
                continue
            with path.open("rb") as stream:
                if stream.read(4) in MACH_HEADERS:
                    result.add(path.relative_to(root))
    return result


def merge_apps(apps, name, scratch):
    versions = []
    binaries = []
    for app in apps:
        with (app / "Contents/Info.plist").open("rb") as stream:
            info = plistlib.load(stream)
        versions.append(tuple(info[key] for key in ("CFBundleIdentifier", "CFBundleVersion", "CFBundleShortVersionString")))
        binaries.append(native_files(app))
    if versions[0] != versions[1]:
        raise ValueError(f"App versions differ: {versions}")
    if binaries[0] != binaries[1]:
        raise ValueError(f"Unmatched native files: {sorted(binaries[0] ^ binaries[1])}")
    if Path("Contents/MacOS", name) not in binaries[0]:
        raise ValueError(f"Missing Mach-O executable: {name}")

    for relative in sorted(binaries[0]):
        slices = []
        for app, arch in zip(apps, ARCHES):
            source = app / relative
            archs = subprocess.check_output(["lipo", "-archs", source], text=True).split()
            if arch not in archs:
                raise ValueError(f"{source} has {archs}, expected {arch}")
            if len(archs) > 1:
                thin = scratch / arch
                subprocess.run(["lipo", source, "-thin", arch, "-output", thin], check=True)
                source = thin
            slices.append(source)
        target = apps[0] / relative
        merged = scratch / "merged"
        subprocess.run(["lipo", "-create", *slices, "-output", merged], check=True)
        subprocess.run(["lipo", merged, "-verify_arch", *ARCHES], check=True)
        merged.chmod(target.stat().st_mode)
        merged.replace(target)


def package(name, version, release):
    output = Path("build_universal").resolve()
    output.mkdir(exist_ok=True)
    filename = f"{name}-{version}-macx-universal-{release}"
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        work = Path(tmp)
        apps = []
        symbols = work / "breakpad"
        symbols.mkdir()
        for arch in ARCHES:
            build = Path(f"build_{arch}").resolve()
            prefix = work / arch
            subprocess.run(["cmake", "--install", build, "--config", "Release", "--prefix", prefix,
                            "--component", "Unspecified"], check=True)
            apps.append(prefix / f"{name}.app")
            base = f"{name}-{version}-macx-{arch}-{release}"
            subprocess.run(["tar", "-xzf", build / (base + ".sym.tar.gz"), "-C", symbols], check=True)
            dsym = work / "debug" / arch
            dsym.mkdir(parents=True)
            subprocess.run(["tar", "-xzf", build / (base + ".dSYM.tar.gz"), "-C", dsym], check=True)
        merge_apps(apps, name, work)

        # Install the already merged bundle and run the regular signing and notarization component.
        intel = Path("build_x86_64").resolve()
        subprocess.run(["cpack", "--config", intel / "CPackConfig.cmake", "-B", work / "package",
                        "-D", f"CPACK_PACKAGE_FILE_NAME={filename}",
                        "-D", f"CPACK_INSTALLED_DIRECTORIES={apps[0].parent};/",
                        "-D", f"CPACK_INSTALL_CMAKE_PROJECTS={intel};CrealityPrint;MacDistribution;/"], check=True)
        subprocess.run(["tar", "-czf", work / (filename + ".sym.tar.gz"), "-C", symbols, "symbols"], check=True)
        subprocess.run(["tar", "-czf", work / (filename + ".dSYM.tar.gz"), "-C", work / "debug", *ARCHES], check=True)
        for path in (work / "package" / (filename + ".dmg"), work / (filename + ".sym.tar.gz"),
                     work / (filename + ".dSYM.tar.gz")):
            path.replace(output / path.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app_name")
    parser.add_argument("version")
    parser.add_argument("release")
    args = parser.parse_args()
    package(args.app_name, args.version, args.release)
