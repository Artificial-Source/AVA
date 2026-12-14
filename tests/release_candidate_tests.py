#!/usr/bin/env python3
"""Black-box regressions for sealing, promotion and the artifact floor."""
from __future__ import annotations

import errno
import gzip
import hashlib
import io
import json
import os
import pathlib
import re
import runpy
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from unittest.mock import patch

ROOT = pathlib.Path(__file__).resolve().parent.parent
CANDIDATE = ROOT / "scripts/release-candidate.py"
INSPECT = ROOT / "scripts/inspect-linux-artifact.py"


class CandidateFiles:
    version = "9.8.7"

    def configure_paths(self, root):
        self.root = pathlib.Path(root)
        self.repo = self.root / "repo"
        self.build = self.root / "build"
        self.directory = self.root / "retained"
        self.archive = self.directory / f"ava-{self.version}-linux-x64.tar.gz"
        self.body = self.root / "release-body.md"
        self.git_env = {**os.environ, "GIT_ALLOW_PROTOCOL": "", "GIT_CONFIG_NOSYSTEM": "1",
                        "GIT_CONFIG_GLOBAL": os.devnull}
        self.candidate_env = self.git_env

    def prepare_candidate(self):
        self.repo.mkdir()
        git = ["git", "-C", str(self.repo)]
        # Only seed a real checkout; no sample hooks or local author config need copying.
        subprocess.run([*git, "init", "-q", "--template="], check=True, env=self.git_env)
        subprocess.run([*git, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                        "commit", "-q", "--allow-empty", "-m", "Fixture"], check=True, env=self.git_env)
        self.revision = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True, env=self.git_env).strip()
        self.prepare_build()

    def prepare_build(self):
        (self.build / "tests").mkdir(parents=True)
        (self.build / "release-source-revision").write_text(self.revision + "\n")
        (self.build / "ava").write_bytes(b"tested executable bytes")
        (self.build / "tests/ava_fake_provider_server").write_bytes(b"tested helper bytes")
        (self.build / "CMakeCache.txt").write_text(
            f"CMAKE_HOME_DIRECTORY:INTERNAL={self.repo}\nCMAKE_BUILD_TYPE:STRING=Release\n"
            "AVA_RELEASE_ARTIFACT:BOOL=ON\nAVA_ENABLE_GITACHE:BOOL=OFF\nEnableLibcwd:BOOL=OFF\n"
            "FETCHCONTENT_FULLY_DISCONNECTED:BOOL=ON\nCMAKE_DISABLE_FIND_PACKAGE_nlohmann_json:BOOL=ON\n")
        self.directory.mkdir(mode=0o700)

    def invoke_candidate(self, operation, *args):
        return subprocess.run(["python3", str(CANDIDATE), operation, "--repo", str(self.repo),
                               "--build-dir", str(self.build), "--directory", str(self.directory), *args],
                              capture_output=True, text=True, env=self.candidate_env)

    # An error recording a download must not block unrelated seal checks.
    sealed = False
    recorded = False

    def seal_seed(self):
        if not self.sealed:
            result = self.invoke_candidate("seal")
            if result.returncode != 0:
                raise RuntimeError(f"fixture seal failed:\n{result.stdout}{result.stderr}")
            self.sealed = True

    def record_seed(self):
        if not self.recorded:
            self.seal_seed()
            self.write_package()
            result = self.invoke_candidate("record")
            if result.returncode != 0:
                raise RuntimeError(f"fixture record failed:\n{result.stdout}{result.stderr}")
            self.recorded = True

    def write_checksum(self):
        sha256 = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        self.archive.with_suffix(".gz.sha256").write_text(f"{sha256}  {self.archive.name}\n")

    def write_package(self):
        binary = (self.build / "ava").read_bytes()
        provenance = {"source": {"revision": self.revision}, "release_qualified": True,
                      "binary_sha256": hashlib.sha256(binary).hexdigest(), "architecture": "x86_64"}
        with tarfile.open(self.archive, "w:gz") as stream:
            for name, data in (("bin/ava", binary), ("share/doc/ava/PROVENANCE.json", json.dumps(provenance).encode())):
                member = tarfile.TarInfo(f"ava-{self.version}-linux-x64/" + name)
                member.size = len(data)
                stream.addfile(member, io.BytesIO(data))
        self.write_checksum()

    def manifest_sha256(self):
        return hashlib.sha256((self.directory / "candidate.json").read_bytes()).hexdigest()


class CandidateFixture(unittest.TestCase, CandidateFiles):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="ava-candidate-test-")
        self.addCleanup(temp.cleanup)
        self.configure_paths(temp.name)

    def run_candidate(self, operation, *args, success=True):
        result = self.invoke_candidate(operation, *args)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result


class CandidateTests(CandidateFixture):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="ava-candidate-seed-")
        cls.addClassCleanup(temp.cleanup)
        cls.seed = CandidateFiles()
        cls.seed.configure_paths(temp.name)
        cls.seed.prepare_candidate()

    def setUp(self):
        super().setUp()
        # Each mutation gets its own checkout and cache naming that checkout.
        # Only copy a seal or download when the test starts after that step.
        shutil.copytree(self.seed.repo, self.repo)
        self.revision = self.seed.revision
        self.prepare_build()

    def copy_seal(self):
        self.seed.seal_seed()
        shutil.copyfile(self.seed.build / "release-build.json", self.build / "release-build.json")

    def copy_download(self):
        self.seed.record_seed()
        shutil.copytree(self.seed.directory, self.directory, dirs_exist_ok=True)
        return self.seed.manifest_sha256()

    def test_supplied_binary_cannot_claim_reused_build(self):
        result = subprocess.run([str(ROOT / "scripts/package-linux.sh"), "--build-dir", str(self.build),
                                 "--binary", str(self.build / "ava")], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cannot be combined", result.stderr)

    def test_unchanged_build_and_download_are_accepted(self):
        self.run_candidate("seal")
        self.run_candidate("verify-build")
        self.write_package()
        self.run_candidate("record")
        self.run_candidate("verify", "--manifest-sha256", self.manifest_sha256(), "--revision", self.revision)

    def test_seal_cannot_be_silently_replaced(self):
        self.copy_seal()
        seal = self.build / "release-build.json"
        before = seal.read_bytes()
        (self.build / "ava").write_bytes(b"replacement would change the seal")
        result = self.run_candidate("seal", success=False)
        self.assertIn(f"[Errno {errno.EEXIST}]", result.stderr)
        self.assertIn("release-build.json", result.stderr)
        self.assertEqual(seal.read_bytes(), before)

    def test_changed_executable_is_rejected(self):
        self.copy_seal()
        (self.build / "ava").write_bytes(b"rebuilt executable")
        self.assertIn("sealed build changed", self.run_candidate("verify-build", success=False).stderr)

    def test_changed_helper_is_rejected(self):
        self.copy_seal()
        (self.build / "tests/ava_fake_provider_server").write_bytes(b"different helper")
        self.assertIn("sealed build changed", self.run_candidate("verify-build", success=False).stderr)

    def test_wrong_configure_commit_is_rejected(self):
        (self.build / "release-source-revision").write_text("0" * 40)
        self.assertIn("configured at another commit", self.run_candidate("seal", success=False).stderr)

    def test_dirty_source_is_rejected(self):
        (self.repo / "untracked.cpp").write_text("source")
        self.assertIn("source tree must be clean", self.run_candidate("seal", success=False).stderr)

    def test_non_candidate_configuration_is_rejected(self):
        cache = self.build / "CMakeCache.txt"
        cache.write_text(cache.read_text().replace("Release", "Debug"))
        self.assertIn("not the canonical release-candidate configuration", self.run_candidate("seal", success=False).stderr)

    def test_download_tampering_is_rejected(self):
        manifest = self.copy_download()
        self.archive.write_bytes(self.archive.read_bytes() + b"changed")
        result = self.run_candidate("verify", "--manifest-sha256", manifest, "--revision", self.revision, success=False)
        self.assertIn("archive checksum mismatch", result.stderr)

    def test_repacked_download_with_fresh_checksum_is_rejected(self):
        manifest = self.copy_download()
        # Keep the tar members (including the binary and provenance) intact,
        # but change the gzip bytes and update only the adjacent checksum.
        tar_bytes = gzip.decompress(self.archive.read_bytes())
        self.archive.write_bytes(gzip.compress(tar_bytes, compresslevel=0, mtime=0))
        self.write_checksum()
        result = self.run_candidate("verify", "--manifest-sha256", manifest, "--revision", self.revision, success=False)
        self.assertIn("retained candidate differs from recorded digests/commit", result.stderr)

    def test_wrong_manifest_or_commit_is_rejected(self):
        manifest = self.copy_download()
        wrong_digest = self.run_candidate("verify", "--manifest-sha256", "0" * 64, "--revision", self.revision, success=False)
        self.assertIn("manifest digest mismatch", wrong_digest.stderr)
        wrong_revision = self.run_candidate("verify", "--manifest-sha256", manifest, "--revision", "0" * 40, success=False)
        self.assertIn("package provenance differs", wrong_revision.stderr)


def guard_draft_commands(files, add_cleanup):
    tools = files.root / "draft-tools"
    tools.mkdir()
    git = shutil.which("git")
    if git is None:
        raise RuntimeError("git is required for draft tests")
    files.candidate_env = {**files.git_env, "PATH": str(tools) + os.pathsep + os.environ["PATH"],
                           "AVA_TEST_REAL_GIT": git, "AVA_TEST_DRAFT_REPO": str(files.repo)}
    wrappers = {
        "gh": "",
        "git": """if [ "$1" = -C ] && [ "$2" = "$AVA_TEST_DRAFT_REPO" ]; then
    case "$3" in
        rev-parse|show-ref|status) exec "$AVA_TEST_REAL_GIT" "$@" ;;
    esac
fi
""",
    }

    def assert_no_remote_invocation(tool, calls):
        logged = calls.read_text()
        if logged:
            raise AssertionError(f"unexpected {tool} invocation during dry-run tests: {logged}")

    for tool, local_commands in wrappers.items():
        calls = tools / f"{tool}.log"
        calls.touch()
        files.candidate_env[f"AVA_TEST_{tool.upper()}_CALLS"] = str(calls)
        executable = tools / tool
        executable.write_text("#!/bin/sh\n" + local_commands
                              + f'printf "%s\\n" "$*" >> "$AVA_TEST_{tool.upper()}_CALLS"\nexit 99\n')
        executable.chmod(0o700)
        add_cleanup(assert_no_remote_invocation, tool, calls)


class DraftTests(CandidateFixture):
    @classmethod
    def setUpClass(cls):
        cls.seed = None

    @classmethod
    def draft_seed(cls):
        if cls.seed is None:
            temp = tempfile.TemporaryDirectory(prefix="ava-draft-seed-")
            cls.addClassCleanup(temp.cleanup)
            seed = CandidateFiles()
            seed.configure_paths(temp.name)
            seed.prepare_candidate()
            guard_draft_commands(seed, cls.addClassCleanup)
            (seed.build / "ava").write_text(f"#!/bin/sh\nprintf 'ava {seed.version}\\n'\n")
            seed.record_seed()
            shutil.copyfile(ROOT / "docs/operations/release-body-template.md", seed.body)
            cls.seed = seed
            cls.manifest = seed.manifest_sha256()
        return cls.seed

    def setUp(self):
        super().setUp()
        guard_draft_commands(self, self.addCleanup)

    def draft_arguments(self):
        seed = self.draft_seed()
        # Copy mutable state, not hard links or a shared Git object store.
        shutil.copytree(seed.repo, self.repo)
        shutil.copytree(seed.directory, self.directory)
        shutil.copyfile(seed.body, self.body)
        self.revision = seed.revision
        return ["draft", "--dry-run", "--revision", self.revision,
                "--manifest-sha256", self.manifest, "--repository", "example/ava",
                "--body", str(self.body), "--output", str(self.root / "draft-plan")]

    def test_draft_dry_run_renders_notes_without_running_remote_commands(self):
        arguments = self.draft_arguments()
        manifest = self.manifest
        output = self.root / "draft-plan"
        result = self.run_candidate(*arguments)
        self.assertIn("no remote commands were run", result.stdout)
        notes = (output / "release-body.md").read_text()
        self.assertIn(f"# AVA {self.version}\n", notes)
        self.assertIn(f"ava-{self.version}-linux-x64.tar.gz", notes)
        self.assertIn(f"`ava {self.version}`", notes)
        self.assertIn(self.revision, notes)
        self.assertIn(manifest, notes)
        self.assertNotIn("@AVA_", notes)
        commands = (output / "draft-commands.sh").read_text()
        self.assertIn(f"gh release create v{self.version} --repo example/ava --draft", commands)
        self.assertIn("--verify-tag", commands)
        self.assertIn("git ls-remote", commands)
        self.assertIn("gh api --paginate", commands)
        self.assertNotIn("--clobber", commands)
        self.assertNotIn("cmake", commands)
        self.assertEqual(subprocess.run(
            ["git", "-C", str(self.repo), "show-ref", "--verify", "--quiet",
             f"refs/tags/v{self.version}"], env=self.git_env).returncode, 1)

    def test_draft_preflight_rejects_existing_release_in_large_listing(self):
        self.run_candidate(*self.draft_arguments())
        tools = self.root / "tools"
        tools.mkdir()
        releases = self.root / "remote-releases.txt"
        releases.write_text(f"v{self.version}\n" + "other-version\n" * 20000)
        (tools / "gh").write_text(f'#!/bin/sh\ncat "{releases}"\n')
        (tools / "git").write_text(
            '#!/bin/sh\nif [ "$1" = ls-remote ]; then exit 0; fi\n'
            'echo "unexpected remote write" >&2\nexit 99\n')
        for executable in tools.iterdir():
            executable.chmod(0o700)
        result = subprocess.run(
            ["bash", str(self.root / "draft-plan/draft-commands.sh")],
            env={**self.git_env, "PATH": str(tools) + ":/usr/bin:/bin"},
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("Release or draft already exists", result.stderr)

    def test_draft_requires_explicit_dry_run(self):
        # Everything except the opt-in is present; none of these need to be read.
        result = self.run_candidate(
            "draft", "--revision", "0" * 40, "--manifest-sha256", "0" * 64,
            "--repository", "example/ava", "--body", str(self.body),
            "--output", str(self.root / "draft-plan"), success=False,
        )
        self.assertIn("requires --dry-run", result.stderr)

    def test_draft_rejects_changed_manifest(self):
        arguments = self.draft_arguments()
        (self.directory / "candidate.json").write_text("{}\n")
        self.assertIn("manifest digest mismatch", self.run_candidate(*arguments, success=False).stderr)
        self.assertFalse((self.root / "draft-plan").exists())

    def test_draft_rejects_existing_plan_without_changing_it(self):
        arguments = self.draft_arguments()
        self.run_candidate(*arguments)
        notes = self.root / "draft-plan/release-body.md"
        before = notes.read_bytes()
        self.run_candidate(*arguments, success=False)
        self.assertEqual(notes.read_bytes(), before)

    def test_draft_rejects_existing_local_tag(self):
        arguments = self.draft_arguments()
        subprocess.run(["git", "-C", str(self.repo), "tag", f"v{self.version}"], check=True, env=self.git_env)
        self.assertIn("local tag already exists", self.run_candidate(*arguments, success=False).stderr)

    def test_draft_rejects_extra_or_symlink_inputs(self):
        arguments = self.draft_arguments()
        extra = self.directory / "unexpected"
        extra.write_text("not an approved release asset")
        self.assertIn("unexpected files", self.run_candidate(*arguments, success=False).stderr)
        extra.unlink()
        extra.symlink_to(self.root / "release-body.md")
        self.assertIn("not symlinks", self.run_candidate(*arguments, success=False).stderr)

    def test_draft_rejects_incomplete_notes(self):
        arguments = self.draft_arguments()
        (self.root / "release-body.md").write_text("# AVA @AVA_VERSION@\nNo identity\n")
        self.assertIn("missing @AVA_COMMIT@", self.run_candidate(*arguments, success=False).stderr)

    def test_draft_rejects_wrong_body_version(self):
        arguments = self.draft_arguments()
        body = self.root / "release-body.md"
        body.write_text(body.read_text().replace("# AVA @AVA_VERSION@", "# AVA 9.0.0"))
        self.assertIn("body version differs", self.run_candidate(*arguments, success=False).stderr)

    def test_draft_rejects_missing_version_placeholder(self):
        arguments = self.draft_arguments()
        body = self.root / "release-body.md"
        body.write_text(body.read_text().replace("@AVA_VERSION@", self.version))
        self.assertIn("missing @AVA_VERSION@", self.run_candidate(*arguments, success=False).stderr)


class InspectionTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="ava-inspection-test-")
        self.addCleanup(temp.cleanup)
        self.root = pathlib.Path(temp.name)
        self.tool_path = str(self.root) + os.pathsep + os.environ["PATH"]

    def artifact_binary(self):
        binary = os.environ.get("AVA_RELEASE_TEST_BINARY")
        if not binary:
            self.skipTest("inspection mutations require the built AVA binary")
        return pathlib.Path(binary)

    def write_tool(self, name, script):
        tool = self.root / name
        tool.write_text(script, encoding="utf-8")
        tool.chmod(0o700)

    def test_valid_instruction_prefix_cannot_hide_disassembler_failure(self):
        # The CLI must only publish a report after an entirely successful
        # disassembly, even when every other check yields qualifying evidence.
        self.write_tool(
            "readelf",
            """#!/bin/sh
case "$1" in
  -hW) printf '%s\\n' 'ELF64' 'Advanced Micro Devices X86-64' ;;
  -nW) printf '\\n' ;;
  -lW) printf '%s\\n' '[Requesting program interpreter: /lib64/ld-linux-x86-64.so.2]' ;;
  -dW) printf '%s\\n' '(NEEDED) Shared library: [libc.so.6]' ;;
  --dyn-syms) printf '%s\\n' 'a@GLIBC_2.38 b@GLIBCXX_3.4.32 c@CXXABI_1.3.13' ;;
  *) printf 'unexpected readelf arguments: %s\\n' "$*" >&2; exit 1 ;;
esac
""",
        )
        self.write_tool("objdump", "#!/bin/sh\nprintf '  1000:\\t90 \\tnop\\n'\nexit 17\n")
        binary = self.root / "ava"
        binary.write_bytes(b"fixture for scripted binutils")
        report = self.root / "report.json"
        result = subprocess.run(
            ["python3", str(INSPECT), str(binary), "--output", str(report)],
            env={**os.environ, "PATH": self.tool_path}, capture_output=True, text=True, timeout=10,
        )
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("returned non-zero exit status 17", result.stderr)
        self.assertFalse(report.exists(), "failed inspection published a report")

    def test_rejected_instruction_stops_disassembler_before_eof(self):
        gate = self.root / "disassembly-gate"
        os.mkfifo(gate, 0o600)
        self.addCleanup(os.close, os.open(gate, os.O_RDWR | os.O_NONBLOCK))
        self.write_tool(
            "objdump",
            "#!/usr/bin/env python3\n"
            "import select\n"
            f"with open({str(gate)!r}, 'rb', buffering=0) as release:\n"
            "    print('  1000:\\tc5 f8 77 \\tvzeroupper', flush=True)\n"
            "    if not select.select([release], [], [], 5)[0]:\n"
            "        raise SystemExit('disassembler gate timed out')\n",
        )
        scan = runpy.run_path(str(INSPECT))["instruction_mnemonics"]
        popen = subprocess.Popen
        disassembler = None

        def start_disassembler(*args, **kwargs):
            nonlocal disassembler
            # Retain the real Popen so its destructor cannot reap on the
            # scanner's behalf before we inspect the kernel child state.
            disassembler = popen(*args, **kwargs)
            self.addCleanup(stop_disassembler, disassembler)
            return disassembler

        def stop_disassembler(process):
            process.kill()
            process.wait(timeout=1)

        with patch.dict(os.environ, PATH=self.tool_path), patch.object(subprocess, "Popen", side_effect=start_disassembler):
            with self.assertRaisesRegex(ValueError, "encoding exceeds"):
                scan(self.root / "ava")
        self.assertIsNotNone(disassembler)
        with self.assertRaises(ChildProcessError, msg="rejected disassembler was not reaped by its still-live parent"):
            os.waitid(os.P_PID, disassembler.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
        self.assertLess(disassembler.returncode, 0, "disassembler exited on its own instead of being terminated")

    def reject_instruction(self, data, diagnostic):
        original = self.artifact_binary()
        section = self.root / "extension.bin"
        section.write_bytes(data)
        binary = self.root / "ava-mutated"
        # Mutate the first executable section so negative cases do not scan
        # AVA's complete text before reaching the injected opcode.
        subprocess.run(["objcopy", "--update-section", f".init={section}",
                        str(original), str(binary)], check=True, capture_output=True)
        result = subprocess.run(["python3", str(INSPECT), str(binary)], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(diagnostic, result.stderr)

    def test_avx512_xmm_encoding_is_rejected(self):
        self.reject_instruction(bytes.fromhex("62 f1 7c 08 58 c0 c3"), "encoding exceeds")

    def test_aes_outside_v2_is_rejected(self):
        self.reject_instruction(bytes.fromhex("66 0f 38 dc c0 c3"), "outside reviewed")

    def test_bmi2_is_rejected(self):
        self.reject_instruction(bytes.fromhex("c4 e2 fb f5 c3 c3"), "encoding exceeds")

    def test_avx_is_rejected(self):
        self.reject_instruction(bytes.fromhex("c5 f8 77 c3"), "encoding exceeds")

    def test_tzcnt_is_rejected_without_guessing_about_fallback(self):
        self.reject_instruction(bytes.fromhex("f3 48 0f bc c0 c3"), "outside reviewed")

    def test_optional_rdtscp_benchmark_code_is_rejected(self):
        self.reject_instruction(bytes.fromhex("0f 01 f9 c3"), "outside reviewed")

    def test_unknown_instruction_is_rejected(self):
        self.reject_instruction(bytes.fromhex("0f 3f c3"), "outside reviewed")

    def test_newer_symbol_floor_is_rejected(self):
        original = self.artifact_binary().read_bytes()
        for family in (b"GLIBC", b"GLIBCXX", b"CXXABI"):
            with self.subTest(family=family):
                # Change the major version without changing ELF string offsets.
                match = re.search(family + rb"_([0-8])\.[0-9.]+", original)
                self.assertIsNotNone(match)
                old = match[0]
                new = family + b"_9" + old[len(family) + 2:]
                binary = self.root / "ava-newer-symbol"
                binary.write_bytes(original.replace(old, new))
                result = subprocess.run(["python3", str(INSPECT), str(binary)], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("exceeds", result.stderr)


if __name__ == "__main__":
    unittest.main()
