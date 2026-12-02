import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import methods  # noqa: E402


class ConfigPathRelativizeTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        root = Path(self._tmp.name).resolve()
        self.repo = root / "godot"
        self.bin_dir = self.repo / "bin"
        self.outside = root / "external"
        self.sibling_prefix = root / "godot-other"
        self.bin_dir.mkdir(parents=True)
        self.outside.mkdir(parents=True)
        self.sibling_prefix.mkdir(parents=True)

    def tearDown(self):
        self._tmp.cleanup()

    def test_relativize_repo_local_paths(self):
        port_file = self.repo / "thirdparty" / "emdawnwebgpu" / "emdawnwebgpu.port.py"
        bin_file = self.bin_dir / "godot.wasm"

        self.assertEqual(
            methods.relativize_repo_path(str(port_file), self.repo, self.bin_dir),
            "../thirdparty/emdawnwebgpu/emdawnwebgpu.port.py",
        )
        self.assertEqual(
            methods.relativize_repo_path(str(self.repo), self.repo, self.bin_dir),
            "..",
        )
        self.assertEqual(
            methods.relativize_repo_path(str(bin_file), self.repo, self.bin_dir),
            "godot.wasm",
        )

    def test_external_paths_are_preserved(self):
        ext_file = str(self.outside / "emsdk" / "lib.js")
        sibling_file = str(self.sibling_prefix / "thirdparty" / "lib.js")

        self.assertEqual(methods.relativize_repo_path(ext_file, self.repo, self.bin_dir), ext_file)
        self.assertEqual(methods.relativize_repo_path(sibling_file, self.repo, self.bin_dir), sibling_file)

    def test_non_path_tokens_are_preserved(self):
        flags = "-O2 -sUSE_WEBGL2=1 idbfs.js ../already/relative.js"
        self.assertEqual(methods.relativize_flag_paths(flags, self.repo, self.bin_dir), flags)

    def test_relativize_flag_paths_single_and_multi_equals(self):
        port = self.repo / "thirdparty" / "emdawnwebgpu" / "port.py"
        externs = self.repo / "platform" / "web" / "js" / "externs.js"
        ext_lib = self.outside / "custom" / "ext.js"

        flags = " ".join([
            "-O2",
            "idbfs.js",
            f"--use-port={port}",
            f"--closure-args=--externs={externs}",
            f"-ffile-prefix-map={self.repo}=.",
            f"--js-library={ext_lib}",
        ])
        expected = " ".join([
            "-O2",
            "idbfs.js",
            "--use-port=../thirdparty/emdawnwebgpu/port.py",
            "--closure-args=--externs=../platform/web/js/externs.js",
            "-ffile-prefix-map=..=.",
            f"--js-library={ext_lib}",
        ])
        self.assertEqual(methods.relativize_flag_paths(flags, self.repo, self.bin_dir), expected)

    def test_relativize_flag_paths_with_spaces_in_checkout_dir(self):
        spaced_repo = self.repo.parent / "my godot repo"
        spaced_bin = spaced_repo / "bin"
        spaced_bin.mkdir(parents=True)
        port = spaced_repo / "thirdparty" / "emdawnwebgpu" / "port.py"
        spaced_sub = spaced_repo / "sub dir" / "lib.js"
        bin_file = spaced_bin / "godot.wasm"
        sibling = self.repo.parent / "my godot repo-other" / "lib.js"

        flags = (
            f'--use-port={port} -ffile-prefix-map={spaced_repo}=. "{spaced_sub}" "{bin_file}" --js-library={sibling}'
        )
        expected = (
            f"--use-port=../thirdparty/emdawnwebgpu/port.py -ffile-prefix-map=..=. "
            f'"../sub dir/lib.js" "godot.wasm" --js-library={sibling}'
        )
        self.assertEqual(methods.relativize_flag_paths(flags, spaced_repo, spaced_bin), expected)

    def test_external_path_ending_like_repo_root_is_preserved(self):
        # A path whose suffix matches the repo path must not be corrupted (e.g. /opt/emsdk/src when repo is /src).
        repo = Path("/src").resolve()
        bin_dir = repo / "bin"
        repo_posix = repo.as_posix()
        external = f"/opt/emsdk{repo_posix}" if repo_posix.startswith("/") else f"/opt/emsdk/{repo_posix}"
        flags = f"--js-library={external}/lib.js --use-port={repo_posix}/thirdparty/port.py -I{repo_posix}/include"
        expected = f"--js-library={external}/lib.js --use-port=../thirdparty/port.py -I../include"
        self.assertEqual(methods.relativize_flag_paths(flags, repo, bin_dir), expected)

    def test_bin_dir_trailing_slash_rewrites_to_dot(self):
        flags = f'-I{self.bin_dir}/ -L{self.bin_dir} "{self.bin_dir}/" -I{self.bin_dir}/sub/'
        expected = '-I. -L. "." -Isub/'
        self.assertEqual(methods.relativize_flag_paths(flags, self.repo, self.bin_dir), expected)

    def test_symlinked_checkout_path_is_relativized(self):
        link_repo = self.repo.parent / "godot-link"
        try:
            link_repo.symlink_to(self.repo, target_is_directory=True)
        except OSError as exc:
            self.skipTest(f"symlink creation unavailable: {exc}")
        link_bin = link_repo / "bin"
        flags = f"-ffile-prefix-map={link_repo}=. -I{link_bin}/ --use-port={link_repo}/thirdparty/port.py"
        expected = "-ffile-prefix-map=..=. -I. --use-port=../thirdparty/port.py"
        self.assertEqual(methods.relativize_flag_paths(flags, link_repo, link_bin), expected)
        self.assertEqual(
            methods.relativize_repo_path(str(link_repo / "thirdparty" / "port.py"), link_repo, link_bin),
            "../thirdparty/port.py",
        )


if __name__ == "__main__":
    unittest.main()
