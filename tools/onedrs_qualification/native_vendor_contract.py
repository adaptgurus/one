#!/usr/bin/env python3
"""Isolated OneDRS vendor installation contract, using the actual installer block.

Requires a complete private wheel-built vendor/lib. Never invokes install.sh
or writes an installed OpenNebula path.
"""
import argparse
import hashlib
import importlib.metadata
from pathlib import Path
import re
import subprocess
import tempfile

REL = Path("src/schedm_mad/remotes/one_drs/vendor/lib")
PINS = {"pulp": "3.3.2", "xsdata": "26.2",
        "typing-extensions": "4.15.0", "pyyaml": "6.0.1"}
NAMES = {"pulp", "pulp-3.3.2.dist-info", "xsdata",
         "xsdata-26.2.dist-info", "typing_extensions.py",
         "typing_extensions-4.15.0.dist-info", "yaml", "_yaml",
         "PyYAML-6.0.1.dist-info", "bin"}


def metadata(root):
    rows = {}
    for item in importlib.metadata.distributions(path=[str(root)]):
        key = item.metadata["Name"].lower().replace("_", "-")
        assert key not in rows, key
        rows[key] = item.version
    return rows


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    args = parser.parse_args()
    source = args.source.resolve(strict=True)
    vendor = source / REL
    installer = (source / "install.sh").read_text()
    assignment = re.search(
        r'SCHEDULER_DRIVER_ONEDRS_VENDOR="[^"]+"', installer).group()
    paths = assignment.split('"')[1].replace(chr(92) + "\n", " ").split()
    assert {Path(f).name for f in paths} == NAMES
    assert len(paths) == len(NAMES)
    assert all(Path(f).parent == REL for f in paths)
    assert metadata(vendor) == PINS
    assert all((source / f).exists() for f in paths)
    do_file = installer.split("do_file() {", 1)[1].split("\n}", 1)[0]
    loop = installer.split("for i in $INSTALL_SET; do", 1)[1].split(
        "\nfor i in $INSTALL_TREE_SET; do", 1)[0]
    shell = (assignment + "\ndo_file() {" + do_file + "\n}\n"
             'SRC_DIR="$1"; DESTDIR="$2"; LINK=no; UNINSTALL=no\n'
             'INSTALL_SET="SCHEDULER_DRIVER_ONEDRS_VENDOR:/python"\n'
             "for i in $INSTALL_SET; do" + loop)
    with tempfile.TemporaryDirectory(prefix="onedrs-vendor-contract-",
                                     dir=source.parent) as private:
        base = Path(private)
        result = subprocess.run(["bash", "-c", shell, "fixture",
                                 str(source), str(base / "staged")],
                                capture_output=True, text=True, timeout=30)
        assert result.returncode == 0, result.stderr
        installed = base / "staged/python"
        assert metadata(installed) == PINS
        assert {p.name for p in installed.iterdir()} == NAMES
        for arch in ("i64", "arm64"):
            rel = Path("pulp/solverdir/cbc/linux") / arch / "cbc"
            assert sha(installed / rel) == sha(vendor / rel)
            assert (installed / rel).stat().st_mode & 0o111
        missing = base / "missing"
        missing.mkdir()
        result = subprocess.run(["bash", "-c", shell, "fixture",
                                 str(missing), str(base / "refused")],
                                capture_output=True, text=True, timeout=30)
        assert result.returncode != 0
        assert "Missing pinned OneDRS vendor payload" in result.stderr
        assert not list((base / "refused/python").iterdir())
    print("PASS exact vendor pins, complete installer copy, CBC modes/digests, missing-payload refusal")


if __name__ == "__main__":
    main()
