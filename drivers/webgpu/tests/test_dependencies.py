import hashlib
import importlib.util
import json
import os
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "webgpu_dependencies", Path(__file__).resolve().parents[3] / "drivers/webgpu/dependencies.py"
)
assert spec and spec.loader
dependencies = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dependencies)


class DependencyTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.cache = self.root / "cache"
        self.cache.mkdir()
        self.archive = self.cache / "fixture.zip"
        with zipfile.ZipFile(self.archive, "w") as archive:
            archive.writestr("upstream/src/test.cc", "upstream\n")
        self.digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        self.archive.rename(self.cache / (self.digest + ".zip"))
        lock = self.root / "drivers/webgpu/dependencies.json"
        lock.parent.mkdir(parents=True)
        self.entry = {
            "revision": "fixture",
            "url": "https://example.invalid/fixture.zip",
            "sha256": self.digest,
            "files": ["src/test.cc"],
        }
        lock.write_text(json.dumps({"tint": self.entry}), encoding="utf-8")
        self.source = self.root / "thirdparty/tint/src/test.cc"

    def prepare(self, **options):
        dependencies.prepare(self.root, self.cache, offline=True, **options)

    def write_patch(self, replacement):
        directory = self.root / "thirdparty/tint/patches"
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "0001-test.patch").write_text(
            "--- a/thirdparty/tint/src/test.cc\n+++ b/thirdparty/tint/src/test.cc\n"
            f"@@ -1 +1 @@\n-upstream\n+{replacement}\n",
            encoding="utf-8",
        )

    def test_prepares_offline_and_keeps_unchanged_timestamps(self):
        with patch.object(dependencies.urllib.request, "urlopen", side_effect=AssertionError("network access")):
            self.prepare()
            self.assertEqual(self.source.read_text(), "upstream\n")
            timestamp = self.source.stat().st_mtime_ns
            self.prepare()
            self.prepare(verify=True)
            self.assertEqual(self.source.stat().st_mtime_ns, timestamp)

    def test_patch_changes_rebuild_from_upstream_without_double_application(self):
        self.write_patch("first")
        self.prepare()
        self.assertEqual(self.source.read_text(), "first\n")
        self.write_patch("second")
        self.prepare()
        self.prepare(verify=True)
        self.assertEqual(self.source.read_text(), "second\n")

    def test_preserves_crlf_files_when_normalized_content_matches(self):
        self.source.parent.mkdir(parents=True)
        self.source.write_bytes(b"upstream\r\n")
        self.prepare()
        self.prepare(verify=True)
        self.assertEqual(self.source.read_bytes(), b"upstream\r\n")

    def test_detects_local_edits_and_refuses_to_overwrite_them(self):
        self.prepare()
        self.source.write_text("local edit\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Locally modified"):
            self.prepare(verify=True)
        self.write_patch("changed")
        with self.assertRaisesRegex(ValueError, "Locally modified"):
            self.prepare()
        self.assertEqual(self.source.read_text(), "local edit\n")

    def test_missing_sources_are_restored_from_cache(self):
        self.prepare()
        self.source.unlink()
        with self.assertRaisesRegex(RuntimeError, "need preparation"):
            self.prepare(verify=True)
        self.prepare()
        self.assertEqual(self.source.read_text(), "upstream\n")

    def test_corrupt_cached_archive_fails_offline(self):
        (self.cache / (self.digest + ".zip")).write_bytes(b"corrupt")
        with self.assertRaisesRegex(RuntimeError, "corrupt cached"):
            self.prepare()
        self.assertFalse(self.source.exists())

    def test_offline_environment_blocks_downloads(self):
        (self.cache / (self.digest + ".zip")).unlink()
        with patch.dict(os.environ, {"WEBGPU_DEPS_OFFLINE": "1"}):
            with self.assertRaisesRegex(RuntimeError, "Missing or corrupt cached"):
                dependencies.prepare(self.root, self.cache)

    def test_platform_prepares_only_the_dependencies_it_uses(self):
        self.entry["platforms"] = ["web"]
        (self.root / "drivers/webgpu/dependencies.json").write_text(json.dumps({"tint": self.entry}), encoding="utf-8")
        self.prepare(platform="windows")
        self.assertFalse(self.source.exists())
        self.prepare(platform="web")
        self.assertEqual(self.source.read_text(), "upstream\n")

    def test_removed_locked_files_do_not_linger_in_incremental_checkouts(self):
        self.prepare()
        self.entry["files"] = []
        (self.root / "drivers/webgpu/dependencies.json").write_text(json.dumps({"tint": self.entry}), encoding="utf-8")
        self.prepare()
        self.prepare(verify=True)
        self.assertFalse(self.source.exists())

    def test_archive_cannot_write_outside_destination(self):
        archive_path = self.root / "unsafe.zip"
        with zipfile.ZipFile(archive_path, "w") as archive:
            archive.writestr("upstream/../../escape.txt", "escape")
        with self.assertRaisesRegex(ValueError, "Invalid dependency path"):
            dependencies.extract(archive_path, self.root / "destination", prefixes=[""])
        self.assertFalse((self.root / "escape.txt").exists())

    def test_source_selection_excludes_unused_files(self):
        archive_path = self.root / "selection.zip"
        with zipfile.ZipFile(archive_path, "w") as archive:
            for name in ("src/library.cc", "src/library_test.cc", "src/readme.md", "other/library.cc"):
                archive.writestr("upstream/" + name, "content")
        files = dependencies.extract(
            archive_path,
            self.root / "selected",
            selection={"roots": ["src"], "extensions": [".cc"], "exclude": ["*_test.cc"]},
        )
        self.assertEqual(files, ["src/library.cc"])

    def test_optional_binary_assets_preserve_crlf_bytes(self):
        archive_path = self.root / "binary.zip"
        data = b"\x89PNG\r\n\x00binary"
        with zipfile.ZipFile(archive_path, "w") as archive:
            archive.writestr("upstream/test.png", data)
        dependencies.extract(archive_path, self.root / "binary", files=["test.png"], normalize=False)
        self.assertEqual((self.root / "binary/test.png").read_bytes(), data)

    def test_spirv_headers_pin_change_rebuilds_spirv_tools(self):
        def make_archive(filename, content):
            archive_path = self.cache / filename
            with zipfile.ZipFile(archive_path, "w") as archive:
                archive.writestr("upstream/file.txt", content)
            sha = hashlib.sha256(archive_path.read_bytes()).hexdigest()
            archive_path.rename(self.cache / (sha + ".zip"))
            return sha

        tools_sha = make_archive("tools.zip", "tools\n")
        headers_v1_sha = make_archive("headers1.zip", "headers-v1\n")
        headers_v2_sha = make_archive("headers2.zip", "headers-v2\n")
        lock = self.root / "drivers/webgpu/dependencies.json"
        specs = {
            "spirv-tools": {
                "revision": "tools-1",
                "url": "https://example.invalid/tools.zip",
                "sha256": tools_sha,
                "files": ["file.txt"],
                "generated": ["generated/table.inc"],
            },
            "spirv-headers-webgpu": {
                "revision": "headers-1",
                "url": "https://example.invalid/headers1.zip",
                "sha256": headers_v1_sha,
                "files": ["file.txt"],
            },
        }
        lock.write_text(json.dumps(specs), encoding="utf-8")

        calls = []

        def fake_generate(stage, _archives, current_specs):
            rev = current_specs["spirv-headers-webgpu"]["revision"]
            calls.append(rev)
            out = stage / "thirdparty/spirv-tools/generated/table.inc"
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_text(rev + "\n", encoding="utf-8")

        generated = self.root / "thirdparty/spirv-tools/generated/table.inc"
        with patch.object(dependencies, "generate_spirv_tables", side_effect=fake_generate):
            self.prepare()
            self.assertEqual(calls, ["headers-1"])
            self.assertEqual(generated.read_text(encoding="utf-8"), "headers-1\n")
            self.prepare()
            self.assertEqual(calls, ["headers-1"])

            specs["spirv-headers-webgpu"]["revision"] = "headers-2"
            specs["spirv-headers-webgpu"]["sha256"] = headers_v2_sha
            lock.write_text(json.dumps(specs), encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "spirv-tools"):
                self.prepare(verify=True)
            self.prepare()
            self.prepare(verify=True)
            self.assertEqual(calls, ["headers-1", "headers-2"])
            self.assertEqual(generated.read_text(encoding="utf-8"), "headers-2\n")


if __name__ == "__main__":
    unittest.main()
