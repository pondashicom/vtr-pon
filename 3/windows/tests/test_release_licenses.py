"""Prevent an old release notice from passing Windows package verification."""

import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest


SCRIPTS = Path(__file__).resolve().parents[1] / "scripts"
sys.path.insert(0, str(SCRIPTS))
spec = importlib.util.spec_from_file_location("release_licenses", SCRIPTS / "verify-release-licenses.py")
licenses = importlib.util.module_from_spec(spec)
spec.loader.exec_module(licenses)


class NoticeVersionTests(unittest.TestCase):
    def test_repository_notice_and_inventory_match_application_version(self):
        root = SCRIPTS.parent
        version = json.loads((root / "release/version.json").read_text(
            encoding="utf-8"))["version"]
        inventory = json.loads((root / "LICENSE/third-party-components.json").read_text(
            encoding="utf-8"))
        self.assertEqual(inventory["payloadVersion"], version)
        licenses.verify_notice_version(root / "LICENSE", version)

    def test_notice_tracks_payload_version(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            notice = root / "THIRD-PARTY-NOTICES.md"
            notice.write_text(
                "# Windows 版の第三者通知\n\n"
                "対象は VTR-PON 3.0.0-beta.1 の Windows x64 配布構成です。通知本文\n",
                encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "notice version"):
                licenses.verify_notice_version(root, "3.0.0-beta.2")
            notice.write_text(notice.read_text(encoding="utf-8").replace(
                "3.0.0-beta.1", "3.0.0-beta.2"), encoding="utf-8")
            licenses.verify_notice_version(root, "3.0.0-beta.2")
            with self.assertRaisesRegex(RuntimeError, "notice version"):
                licenses.verify_notice_version(root, "3.0.0-beta.3")

    def test_missing_target_paragraph_is_rejected(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "THIRD-PARTY-NOTICES.md").write_text(
                "# Windows 版の第三者通知\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "notice version"):
                licenses.verify_notice_version(root, "3.0.0-beta.2")


if __name__ == "__main__":
    unittest.main()
