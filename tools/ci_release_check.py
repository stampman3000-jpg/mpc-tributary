"""Package both Tributary builds as catalogue zips and check them."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys

OPEN_MPC_TOOLS = Path(os.environ["OPEN_MPC"]) / "tools"
REPO = "stampman3000-jpg/mpc-tributary"
sys.path.insert(0, str(OPEN_MPC_TOOLS))
from catalog_check import check


def warn_about_doc_versions(version, vendor):
    versions = re.compile(
        r"(?:--version\s+v?|version string to\s+\x60|/releases/(?:tag|download)/v|\x60v|Tributary-)"
        r"(\d+\.\d+\.\d+)(?=[^\d.]|$)", re.IGNORECASE,
    )
    docs = (Path("README.md"), Path("INSTALL.md"), Path("CAPTURE.md"), *sorted(Path("docs").rglob("*.md")))
    for doc in docs:
        if not doc.is_file():
            continue
        for line, text in enumerate(doc.read_text(encoding="utf-8").splitlines(), 1):
            for old_version in sorted(set(versions.findall(text)) - {version}):
                print(f"::warning file={doc},line={line}::Tributary documentation names {old_version}, current release is {version}")
            manufacturer = re.search(r'<PLUGIN name="Tributary".*?\bmanufacturer="([^"]+)"', text)
            if manufacturer and manufacturer[1] != vendor:
                print(f"::warning file={doc},line={line}::The Tributary plugin-list example names {manufacturer[1]}, current manufacturer is {vendor}")


def package_and_check(port, version, arch, output):
    build = Path("vst/build")
    skin = f"{port['vendor']} - VST - {port['name']}"
    subprocess.run(
        [sys.executable, str(OPEN_MPC_TOOLS / "release.py"),
         "--so", str(output / port["so"]), "--skin", str(build / "skin" / skin),
         "--entry", str(build / "pluginlist-entry.xml"), "--version", version,
         "--id", "tributary", "--repo", REPO, "--license", "GPL-3.0-only",
         "--about", "Sums chosen Elektron Overbridge outputs onto one MPC track over USB.", "-o", "dist"],
        check=True,
    )
    path = Path("dist") / f"Tributary-{version}-mpc-{arch}.zip"
    if not path.is_file():
        raise SystemExit(f"Missing package {path}")
    errors, warnings, release = check(
        path, catalog=True, expect_id="tributary", expect_repo=REPO, require_portable=True,
    )
    for warning in warnings:
        print(f"{path.name}: warning: {warning}")
    if errors:
        raise SystemExit(f"{path.name}: " + "\n".join(errors))
    manifest = release["manifest"]
    if (manifest["layout"], manifest["version"], manifest["arch"]) != ("portable", version, arch):
        raise SystemExit(f"{path.name}: expected a portable {arch} package at version {version}")
    print(f"OK: {path.name}")


if __name__ == "__main__":
    port = json.loads(Path("vst/vst.json").read_text(encoding="utf-8"))
    major, remainder = divmod(port["version"], 1000)
    minor, patch = divmod(remainder, 100)
    version = f"{major}.{minor}.{patch}"
    package_and_check(port, version, "armv7", Path("vst/build"))
    package_and_check(port, version, "aarch64", Path("vst/build/aarch64"))
    warn_about_doc_versions(version, port["vendor"])
