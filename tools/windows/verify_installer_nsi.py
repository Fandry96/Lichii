#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
# SPDX-License-Identifier: GPL-3.0-or-later

"""Verification suite for dist/installer.nsi and tools/windows/build_installer_manifest.py."""

from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
NSI_PATH = REPO_ROOT / "dist" / "installer.nsi"
WORKFLOW_PATH = REPO_ROOT / ".github" / "workflows" / "release-binaries.yml"

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_installer_manifest as manifest_mod  # noqa: E402


class InstallerManifestTests(unittest.TestCase):
    def test_generates_sorted_files_and_deepest_first_dirs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "bin"
            (root / "platforms").mkdir(parents=True)
            (root / "licenses" / "flyhigh").mkdir(parents=True)
            (root / "lichii.exe").write_bytes(b"exe")
            (root / "Qt6Core.dll").write_bytes(b"dll")
            (root / "platforms" / "qwindows.dll").write_bytes(b"plat")
            (root / "licenses" / "flyhigh" / "LICENSE").write_text("MIT", encoding="utf-8")
            (root / "resources").mkdir(parents=True)
            (root / "resources" / "café.dat").write_bytes(b"utf16")
            # Existing uninstaller / manifest should not duplicate themselves in manifest.
            (root / "uninst.exe").write_bytes(b"old")
            (root / "install-manifest.txt").write_text("stale", encoding="utf-8")

            out = Path(tmp) / "out" / "install-manifest.txt"
            file_count, dir_count = manifest_mod.generate_manifest(root, out)

            self.assertEqual(file_count, 5)
            self.assertEqual(dir_count, 4)

            raw = out.read_bytes()
            self.assertIn("\r\n".encode("utf-16-le"), raw)
            lines = raw.decode("utf-16-le").splitlines()
            self.assertEqual(
                lines[:5],
                [
                    r"F licenses\flyhigh\LICENSE",
                    r"F lichii.exe",
                    r"F platforms\qwindows.dll",
                    r"F Qt6Core.dll",
                    r"F resources\café.dat",
                ],
            )
            # Deepest directory must come before its parent so non-recursive RMDir succeeds.
            dir_lines = lines[5:]
            self.assertLess(
                dir_lines.index(r"D licenses\flyhigh"),
                dir_lines.index(r"D licenses"),
            )

    def test_missing_lichii_exe_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "bin"
            root.mkdir()
            with self.assertRaises(FileNotFoundError):
                manifest_mod.generate_manifest(root, Path(tmp) / "install-manifest.txt")

    def test_rejects_traversal_and_absolute_paths(self) -> None:
        with self.assertRaises(ValueError):
            manifest_mod._validate_rel_path(Path("../evil.dll"))
        with self.assertRaises(ValueError):
            manifest_mod._validate_rel_path(Path("/abs/path"))


class InstallerScriptInvariantsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.nsi = NSI_PATH.read_text(encoding="utf-8")

    def test_per_user_zero_admin_config(self) -> None:
        self.assertRegex(self.nsi, r"(?m)^RequestExecutionLevel\s+user\s*$")
        self.assertIn(r'InstallDir "$LOCALAPPDATA\${PRODUCT_NAME}"', self.nsi)
        self.assertNotIn("HKLM", self.nsi)
        self.assertNotIn("Eglantine", self.nsi)
        self.assertIn("https://github.com/zortos293/Lichii", self.nsi)

    def test_quoted_file_association_and_non_clobbering_uninstall(self) -> None:
        self.assertIn(
            'WriteRegStr HKCU "Software\\Classes\\${PRODUCT_PROGID}\\shell\\open\\command" "" \'"$INSTDIR\\lichii.exe" "%1"\'',
            self.nsi,
        )
        self.assertNotIn('"$INSTDIR\\lichii.exe" %1', self.nsi)
        self.assertIn("DeleteRegKey /ifempty HKCU", self.nsi)
        self.assertIn("OpenWithProgids", self.nsi)

    def test_safe_prior_uninstall_guard_and_running_check(self) -> None:
        self.assertIn("Call EnsureNotRunning", self.nsi)
        self.assertIn("Call un.EnsureNotRunning", self.nsi)
        self.assertRegex(
            self.nsi,
            r'ClearErrors\s+ExecWait\s+\'"\$INSTDIR\\uninst\.exe" /S _\?=\$INSTDIR\' \$0',
        )
        self.assertIn("${If} ${Errors}", self.nsi)
        self.assertIn("${If} $0 != 0", self.nsi)

    def test_manifest_driven_non_recursive_uninstall(self) -> None:
        self.assertIn("install-manifest.txt", self.nsi)
        self.assertIn("FileReadUTF16LE", self.nsi)
        self.assertNotRegex(self.nsi, r"(?i)RMDir\s+/r")

    def test_balanced_blocks(self) -> None:
        functions = len(re.findall(r"(?m)^\s*Function\s+", self.nsi))
        function_ends = len(re.findall(r"(?m)^\s*FunctionEnd\s*$", self.nsi))
        self.assertEqual(functions, function_ends)

        sections = len(re.findall(r"(?m)^\s*Section\s+", self.nsi))
        section_ends = len(re.findall(r"(?m)^\s*SectionEnd\s*$", self.nsi))
        self.assertEqual(sections, section_ends)

        ifs = len(re.findall(r"(?m)^\s*\$\{If(?:Not)?\}(?=\s)", self.nsi))
        endifs = len(re.findall(r"(?m)^\s*\$\{EndIf\}\s*$", self.nsi))
        self.assertEqual(ifs, endifs)
        self.assertGreater(ifs, 0)

    def test_languages_match_shipped_translations(self) -> None:
        self.assertNotIn('"Lithuanian"', self.nsi)
        self.assertNotIn('"Romanian"', self.nsi)
        for lang in ("English", "Arabic", "Czech", "French", "German", "Japanese", "Spanish", "Ukrainian"):
            self.assertIn(f'!insertmacro MUI_LANGUAGE "{lang}"', self.nsi)

    def test_workflow_wires_installer_cleanly(self) -> None:
        wf = WORKFLOW_PATH.read_text(encoding="utf-8")
        self.assertIn("build_installer_manifest.py", wf)
        self.assertIn("dist/installer.nsi", wf)
        self.assertIn("lichii-installer-", wf)
        self.assertIn("-setup.exe", wf)

    def test_optional_makensis_compile_if_installed(self) -> None:
        makensis = shutil.which("makensis")
        if not makensis:
            default_win = Path(r"C:\Program Files (x86)\NSIS\makensis.exe")
            if default_win.is_file():
                makensis = str(default_win)
        if not makensis:
            self.skipTest("makensis not installed on this host")

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bin_dir = tmp_path / "bin"
            (bin_dir / "platforms").mkdir(parents=True)
            (bin_dir / "lichii.exe").write_bytes(b"MZ")
            (bin_dir / "platforms" / "qwindows.dll").write_bytes(b"DLL")
            manifest = tmp_path / "install-manifest.txt"
            manifest_mod.generate_manifest(bin_dir, manifest)
            out_exe = tmp_path / "lichii-test-setup.exe"
            proc = subprocess.run(
                [
                    makensis,
                    "-DPRODUCT_VERSION=test-1",
                    "-DARCH=x86_64",
                    "-DVARIANT=standard",
                    f"-DBINARY_SOURCE_DIR={bin_dir}",
                    f"-DMANIFEST_FILE={manifest}",
                    f"-DOUT_FILE={out_exe}",
                    str(NSI_PATH),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, f"makensis failed:\n{proc.stdout}\n{proc.stderr}")
            self.assertTrue(out_exe.is_file() and out_exe.stat().st_size > 0)


if __name__ == "__main__":
    unittest.main()
