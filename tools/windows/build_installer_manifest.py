#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
# SPDX-License-Identifier: GPL-3.0-or-later

"""Generate an exact uninstall manifest for the Windows NSIS installer.

Every entry is relative to the staged Windows binary directory:
  F <relative\\path\\to\\file>
  D <relative\\path\\to\\directory>   (sorted deepest-first for safe non-recursive RMDir)
"""

from __future__ import annotations

import argparse
from pathlib import Path
import sys


def _validate_rel_path(rel: Path) -> str:
    if rel.is_absolute() or rel.anchor:
        raise ValueError(f"Absolute or rooted path not allowed in manifest: {rel}")
    parts = rel.parts
    if not parts or any(part in ("", ".", "..") for part in parts):
        raise ValueError(f"Unsafe relative path in manifest: {rel}")
    win_path = "\\".join(parts)
    if ":" in win_path or "\r" in win_path or "\n" in win_path:
        raise ValueError(f"Unsupported character in manifest path: {win_path!r}")
    return win_path


def generate_manifest(source_dir: Path, output_file: Path) -> tuple[int, int]:
    source_root = source_dir.resolve()
    if not source_root.is_dir():
        raise FileNotFoundError(f"Source directory does not exist: {source_root}")

    if not (source_root / "lichii.exe").is_file():
        raise FileNotFoundError(
            f"Expected lichii.exe inside staged binary directory: {source_root}"
        )

    files: list[str] = []
    dirs: list[tuple[int, str]] = []

    for path in sorted(source_root.rglob("*")):
        rel = path.relative_to(source_root)
        if rel.as_posix().lower() in ("install-manifest.txt", "uninst.exe"):
            continue
        win_rel = _validate_rel_path(rel)
        if path.is_dir():
            dirs.append((len(rel.parts), win_rel))
        elif path.is_file():
            files.append(win_rel)

    # Sort directories deepest-first so NSIS RMDir (non-recursive) removes children before parents.
    dirs.sort(key=lambda item: (-item[0], item[1].lower()), reverse=False)

    lines = [f"F {entry}" for entry in sorted(files, key=str.lower)]
    lines.extend(f"D {entry}" for _, entry in dirs)

    output_file.parent.mkdir(parents=True, exist_ok=True)
    # Write UTF-16LE with CRLF so NSIS FileReadUTF16LE handles both ASCII and Unicode filenames.
    output_file.write_bytes(("\r\n".join(lines) + ("\r\n" if lines else "")).encode("utf-16-le"))
    return len(files), len(dirs)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build NSIS install-manifest.txt")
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
    file_count, dir_count = generate_manifest(args.source_dir, args.output)
    print(f"Wrote {args.output} ({file_count} files, {dir_count} directories)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
