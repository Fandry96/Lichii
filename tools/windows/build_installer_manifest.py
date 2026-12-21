#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
# SPDX-License-Identifier: GPL-3.0-or-later

"""Generate an install-manifest.txt shared by the NSIS installer and UpdateInstaller.

Contract (matching src/frontend_common/update_installer.cpp):
- Plain UTF-8, LF-separated relative file paths with POSIX forward slashes ('/').
- One regular file per line, sorted lexicographically, no record prefixes.
- Never includes install-manifest.txt, uninst.exe, dot-prefixed updater state, or user/.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import sys


_INVALID_WIN32_CHARS = frozenset(':*?"<>|\\')


def _validate_rel_path(rel: Path) -> str:
    if rel.is_absolute() or rel.anchor:
        raise ValueError(f"Absolute or rooted path not allowed in manifest: {rel}")
    parts = rel.parts
    if not parts or any(part in ("", ".", "..") for part in parts):
        raise ValueError(f"Unsafe relative path in manifest: {rel}")
    if parts[0].lower() == "user":
        raise ValueError(f"Protected user/ directory must not appear in manifest: {rel}")
    posix_path = "/".join(parts)
    if any(ch in _INVALID_WIN32_CHARS or ord(ch) < 0x20 for ch in posix_path):
        raise ValueError(f"Unsupported or wildcard character in manifest path: {posix_path!r}")
    return posix_path


def generate_manifest(source_dir: Path, output_file: Path) -> int:
    source_root = source_dir.resolve()
    if not source_root.is_dir():
        raise FileNotFoundError(f"Source directory does not exist: {source_root}")

    for required_exe in ("lichii.exe", "lichii-updater.exe"):
        if not (source_root / required_exe).is_file():
            raise FileNotFoundError(
                f"Expected {required_exe} inside staged binary directory: {source_root}"
            )

    files: list[str] = []

    for path in sorted(source_root.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(source_root)
        first_lower = rel.parts[0].lower()
        if first_lower == "user" or rel.parts[0].startswith("."):
            continue
        if rel.as_posix().lower() in ("install-manifest.txt", "uninst.exe"):
            continue
        files.append(_validate_rel_path(rel))

    # Match C++ std::set<fs::path> / generic_string() byte-order sorting.
    files.sort()

    output_file.parent.mkdir(parents=True, exist_ok=True)
    # Match UpdateInstaller::Install(): narrow UTF-8, LF line endings, no prefixes.
    output_file.write_bytes(("\n".join(files) + ("\n" if files else "")).encode("utf-8"))
    return len(files)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build shared NSIS + UpdateInstaller install-manifest.txt")
    parser.add_argument(
        "--source-dir",
        type=Path,
        required=True,
        help="Path to the staged Windows bin directory (containing lichii.exe)",
    )
    parser.add_argument(
        "--output",
        type=Path,
        required=True,
        help="Path to write install-manifest.txt",
    )
    args = parser.parse_args(argv)
    file_count = generate_manifest(args.source_dir, args.output)
    print(f"Wrote {args.output} ({file_count} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
