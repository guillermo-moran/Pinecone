"""Isolate both local Swift packages before modifying a benchmark variant."""
import shutil
from pathlib import Path


def copy_packages(root: Path, output: Path) -> Path:
    package = output / "source"
    for relative in (Path("."), Path("Dependencies/Pinecone64")):
        source = root / relative
        destination = package / relative
        destination.mkdir(parents=True)
        shutil.copy2(source / "Package.swift", destination)
        for tree in ("Sources", "Tests"):
            shutil.copytree(source / tree, destination / tree, symlinks=True)
    return package
