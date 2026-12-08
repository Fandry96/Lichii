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


def _simulate_nsis_uninstall(install_dir: Path) -> None:
    """Mirror dist/installer.nsi Section Uninstall over install-manifest.txt."""
    manifest_file = install_dir / "install-manifest.txt"
    if manifest_file.is_file():
        for raw_line in manifest_file.read_text(encoding="utf-8").splitlines():
            line = raw_line.rstrip("\r\n")
            if not line or ":" in line:
                continue
            normalized = line.replace("/", "\\")
            parts = normalized.split("\\")
            if any(part in ("", ".", "..") for part in parts):
                continue
            if parts[0].lower() == "user":
                continue
            target = install_dir.joinpath(*parts)
            if target.is_file():
                target.unlink()
            # Non-recursively prune empty parent dirs up to install_dir.
            parent = target.parent
            while parent != install_dir and install_dir in parent.parents:
                try:
                    parent.rmdir()
                except OSError:
                    break
                parent = parent.parent
        manifest_file.unlink()
    for updater_dir in (".update-backup", ".update-staging"):
        target = install_dir / updater_dir
        if target.is_dir():
            shutil.rmtree(target)
    for extra in ("lichii.exe.lock", "uninst.exe"):
        f = install_dir / extra
        if f.is_file():
            f.unlink()
    try:
        install_dir.rmdir()
    except OSError:
        pass


class InstallerManifestTests(unittest.TestCase):
    def test_generates_updater_compatible_manifest_lines(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "bin"
            (root / "platforms").mkdir(parents=True)
            (root / "licenses" / "flyhigh").mkdir(parents=True)
            (root / "user" / "config").mkdir(parents=True)
            (root / ".update-backup").mkdir(parents=True)
            (root / "lichii.exe").write_bytes(b"exe")
            (root / "Qt6Core.dll").write_bytes(b"dll")
            (root / "platforms" / "qwindows.dll").write_bytes(b"plat")
            (root / "licenses" / "flyhigh" / "LICENSE").write_text("MIT", encoding="utf-8")
            (root / "user" / "config" / "qt-config.ini").write_text("mine", encoding="utf-8")
            (root / ".update-backup" / "old.dll").write_bytes(b"bak")
            (root / "uninst.exe").write_bytes(b"old")
            (root / "install-manifest.txt").write_text("stale", encoding="utf-8")

            out = Path(tmp) / "out" / "install-manifest.txt"
            file_count = manifest_mod.generate_manifest(root, out)

            self.assertEqual(file_count, 4)
            raw = out.read_bytes()
            # Must match UpdateInstaller: narrow UTF-8, LF-separated POSIX relative paths, no prefixes.
            self.assertNotIn(b"\r\n", raw)
            self.assertNotIn(b"\x00", raw)
            self.assertEqual(
                raw.decode("utf-8"),
                "Qt6Core.dll\nlicenses/flyhigh/LICENSE\nlichii.exe\nplatforms/qwindows.dll\n",
            )

    def test_install_update_uninstall_preserves_user_data(self) -> None:
        """Regression: NSIS install -> in-app update (drops old.dll, adds new subdir) -> uninstall."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            v1_src = tmp_path / "v1_src"
            (v1_src / "platforms").mkdir(parents=True)
            (v1_src / "lichii.exe").write_bytes(b"v1")
            (v1_src / "old.dll").write_bytes(b"v1-only")
            (v1_src / "platforms" / "qwindows.dll").write_bytes(b"plat-v1")

            install_dir = tmp_path / "install"
            shutil.copytree(v1_src, install_dir)
            manifest_mod.generate_manifest(v1_src, install_dir / "install-manifest.txt")
            (install_dir / "uninst.exe").write_bytes(b"uninst")
            (install_dir / "user" / "config").mkdir(parents=True)
            (install_dir / "user" / "config" / "qt-config.ini").write_text("keep", encoding="utf-8")

            # Simulate UpdateInstaller::Install reading NSIS's manifest, dropping old.dll into
            # .update-backup, adding styles/qmodern.dll, and rewriting install-manifest.txt.
            v1_manifest = set(
                (install_dir / "install-manifest.txt").read_text(encoding="utf-8").splitlines()
            )
            self.assertIn("old.dll", v1_manifest)
            self.assertIn("platforms/qwindows.dll", v1_manifest)

            backup_dir = install_dir / ".update-backup"
            backup_dir.mkdir()
            shutil.move(str(install_dir / "old.dll"), str(backup_dir / "old.dll"))
            (install_dir / "lichii.exe").write_bytes(b"v2")
            (install_dir / "styles").mkdir()
            (install_dir / "styles" / "qmodern.dll").write_bytes(b"style-v2")
            (install_dir / "install-manifest.txt").write_text(
                "lichii.exe\nplatforms/qwindows.dll\nstyles/qmodern.dll\n",
                encoding="utf-8",
            )

            # Uninstall must remove all v1/v2 shipped files, newly added styles/, and .update-backup,
            # while leaving user/config/qt-config.ini completely intact.
            _simulate_nsis_uninstall(install_dir)
            remaining = sorted(
                p.relative_to(install_dir).as_posix()
                for p in install_dir.rglob("*")
                if p.is_file()
            )
            self.assertEqual(remaining, ["user/config/qt-config.ini"])
            self.assertFalse((install_dir / "platforms").exists())
            self.assertFalse((install_dir / "styles").exists())
            self.assertFalse((install_dir / ".update-backup").exists())

    def test_missing_lichii_exe_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "bin"
            root.mkdir()
            with self.assertRaises(FileNotFoundError):
                manifest_mod.generate_manifest(root, Path(tmp) / "install-manifest.txt")

    def test_rejects_traversal_absolute_and_protected_user_paths(self) -> None:
        with self.assertRaises(ValueError):
            manifest_mod._validate_rel_path(Path("../evil.dll"))
        with self.assertRaises(ValueError):
            manifest_mod._validate_rel_path(Path("/abs/path"))
        with self.assertRaises(ValueError):
            manifest_mod._validate_rel_path(Path("user/config/qt-config.ini"))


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

    def test_manifest_driven_uninstall_matches_updater_and_never_rmdirs_instdir(self) -> None:
        self.assertIn("install-manifest.txt", self.nsi)
        self.assertIn("Call un.RemoveManifestFile", self.nsi)
        self.assertIn("FileRead $0 $1", self.nsi)
        self.assertNotIn("FileReadUTF16LE", self.nsi)
        # Only updater-owned dot-folders may use RMDir /r; never $INSTDIR or user/.
        rmdir_r_targets = re.findall(r'(?im)^\s*RMDir\s+/r\s+"([^"]+)"', self.nsi)
        self.assertEqual(
            rmdir_r_targets,
            [r"$INSTDIR\.update-backup", r"$INSTDIR\.update-staging"],
        )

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

    def test_branded_mui_bitmaps_match_nsis_spec(self) -> None:
        import struct

        nsi = NSI_PATH.read_text(encoding="utf-8")
        self.assertIn('!define MUI_WELCOMEFINISHPAGE_BITMAP "installer_sidebar.bmp"', nsi)
        self.assertIn('!define MUI_HEADERIMAGE_BITMAP "installer_header.bmp"', nsi)
        for filename, expected_w, expected_h in [
            ("installer_sidebar.bmp", 164, 314),
            ("installer_header.bmp", 150, 57),
        ]:
            bmp_path = REPO_ROOT / "dist" / filename
            self.assertTrue(bmp_path.is_file(), f"Missing {bmp_path}")
            data = bmp_path.read_bytes()
            self.assertEqual(data[:2], b"BM", f"{filename} is not a BMP")
            width, height = struct.unpack_from("<ii", data, 18)
            bpp, compression = struct.unpack_from("<HI", data, 28)
            self.assertEqual((width, abs(height)), (expected_w, expected_h))
            self.assertEqual(bpp, 24, f"{filename} must be 24-bit RGB BMP for NSIS MUI2")
            self.assertEqual(compression, 0, f"{filename} must be uncompressed BI_RGB")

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
