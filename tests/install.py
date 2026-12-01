#!/usr/bin/env python3
"""Local release-installer tests; no GitHub or external provider access."""
import hashlib
import http.server
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def make_assets(directory):
    directory.mkdir(parents=True)
    version = "9.9.9"
    main = directory / ("motiris-%s-linux-x86_64.tar.gz" % version)
    with tarfile.open(main, "w:gz") as archive:
        archive.add(ROOT / "motiris", arcname="motiris")
    (directory / "motiris.sha256").write_text("%s  %s\n" % (digest(main), main.name))
    plugin = directory / ("motiris-context-compaction-%s-linux-x86_64.tar.gz" % version)
    with tarfile.open(plugin, "w:gz") as archive:
        archive.add(ROOT / "plugins/context_compaction/context_compaction.so",
                    arcname="context_compaction/context_compaction.so")
        archive.add(ROOT / "plugins/context_compaction/SKILL.md",
                    arcname="context_compaction/SKILL.md")
    (directory / "motiris-context-compaction.sha256").write_text(
        "%s  %s\n" % (digest(plugin), plugin.name))
    return main, plugin


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *_args):
        pass


def install(asset_url, root, *args, extra_env=None):
    home = root / "home"
    home.mkdir(parents=True, exist_ok=True)
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("MOTIRIS_")}
    env.update(HOME=str(home), MOTIRIS_HOME=str(root / "config"),
               MOTIRIS_DOWNLOAD_BASE=asset_url, MOTIRIS_RELEASE_TAG="v9.9.9")
    if extra_env:
        env.update(extra_env)
    return subprocess.run(["sh", str(ROOT / "install.sh"), "--prefix=" + str(root / "bin"),
                           *args], env=env, text=True, capture_output=True, timeout=30)


def file_member(source, name="motiris"):
    return lambda archive: archive.add(source, arcname=name)


def raw_member(name, kind=tarfile.REGTYPE, mode=0o755, data=b"", link=""):
    """Crafted member: type, mode, link target and payloads are attacker data."""
    def add(archive):
        info = tarfile.TarInfo(name)
        info.type = kind
        info.mode = mode
        if link:
            info.linkname = link
        if kind == tarfile.CHRTYPE:
            info.devmajor = info.devminor = 1
        if data:
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
        else:
            archive.addfile(info)
    return add


def craft_archive(path, builders):
    with tarfile.open(path, "w:gz") as archive:
        for build in builders:
            build(archive)


TARBALL = "motiris-9.9.9-linux-x86_64.tar.gz"


def prepare_case_assets(case, root, builders, asset_text):
    """Assets live in their own served compartment so each attack is isolated."""
    case_dir = root / "assets" / case
    case_dir.mkdir(parents=True, exist_ok=True)
    archive = case_dir / TARBALL
    craft_archive(archive, builders)
    (case_dir / "motiris.sha256").write_text(asset_text(archive))


def expect_install_failure(case, root, url, *args, stderr_required="",
                           extra_env=None):
    """The run must die before any install, exec or config side effect."""
    case_root = root / ("case-" + case)
    result = install(url + "/" + case, case_root, *args, extra_env=extra_env)
    assert result.returncode != 0, case + ":" + result.stdout + result.stderr
    assert "installed:" not in result.stdout, case + ": unexpected install"
    assert "binary:" not in result.stdout, case + ": unexpected --version exec"
    if stderr_required:
        assert stderr_required in result.stderr, case + ":" + result.stderr
    assert not (case_root / "bin/motiris").exists(), case + ": binary installed"
    assert not (case_root / "config/config.json").exists(), case + ": config written"
    return result


def archive_hash_asset(archive_path):
    return "%s  %s\n" % (digest(archive_path), archive_path.name)


def hostile_shape_cases(root, url):
    """Forged, non-regular or smuggled members fail before any side effect."""
    shapes = [
        ("main-symlink", [raw_member("motiris", tarfile.SYMTYPE, mode=0o777, link="/bin/true")],
         "main archive must contain only regular file members"),
        ("main-fifo", [raw_member("motiris", tarfile.FIFOTYPE, mode=0o755)],
         "main archive must contain only regular file members"),
        ("main-device", [raw_member("motiris", tarfile.CHRTYPE, mode=0o755)],
         "main archive must contain only regular file members"),
        ("main-hardlink", [raw_member("source", data=b"payload"),
                           raw_member("motiris", tarfile.LNKTYPE, link="source")],
         "unexpected main archive members"),
        ("main-duplicate", [file_member(ROOT / "motiris"), file_member(ROOT / "motiris")],
         "unexpected main archive members"),
        ("main-smuggled-checksum", [file_member(ROOT / "motiris"),
                                    raw_member("motiris.sha256", mode=0o644,
                                               data=b"0000000000000000000000000000000000000000000000000000000000000000  motiris\n")],
         "unexpected main archive members"),
        ("main-traversal", [raw_member("../motiris", data=b"escape")],
         "unexpected main archive members"),
        ("main-absolute", [raw_member("/opt/motiris", data=b"escape")],
         "unexpected main archive members"),
        ("main-nested", [raw_member("directory/motiris", data=b"nested")],
         "unexpected main archive members"),
    ]
    for case, builders, required in shapes:
        prepare_case_assets(case, root, builders, archive_hash_asset)
        # the archive hash itself is valid: rejection must come from the shape
        expect_install_failure(case, root, url, stderr_required=required)
    corrupt = root / "assets/corrupt-gzip"
    corrupt.mkdir(parents=True, exist_ok=True)
    corrupt_file = corrupt / TARBALL
    corrupt_file.write_bytes(b"1f8b0000garbage-truncated")
    (corrupt / "motiris.sha256").write_text(archive_hash_asset(corrupt_file))
    expect_install_failure("corrupt-gzip", root, url,
                           stderr_required="cannot list")


def checksum_failure_cases(root, url):
    """Checksum and environment failures must never install or execute."""
    good_members = [file_member(ROOT / "motiris")]
    # tampered tarball published against the original archive hash
    (root / "assets/original.snapshot").write_bytes(b"original archive bytes")
    prepare_case_assets("tampered-tarball", root,
                        [raw_member("motiris", data=b"tampered payload", mode=0o755)],
                        lambda archive: "%s  %s\n" % (digest(root / "assets/original.snapshot"), archive.name))
    expect_install_failure("tampered-tarball", root, url,
                           stderr_required="archive checksum mismatch")
    # tampered binary against a legacy binary hash asset
    prepare_case_assets("legacy-tampered-binary", root,
                        [raw_member("motiris", data=b"tampered payload", mode=0o755)],
                        lambda archive: "%s  motiris\n" % digest(ROOT / "motiris"))
    expect_install_failure("legacy-tampered-binary", root, url,
                           stderr_required="binary checksum mismatch")
    prepare_case_assets("legacy-unnamed-binary", root, good_members,
                        lambda archive: "%s  unrelated-name\n" % digest(ROOT / "motiris"))
    expect_install_failure("legacy-unnamed-binary", root, url,
                           stderr_required="checksum asset does not name the released binary")
    prepare_case_assets("empty-checksum", root, good_members,
                        lambda archive: "")
    expect_install_failure("empty-checksum", root, url,
                           stderr_required="checksum asset does not name the released binary")
    # tampered plugin archive is never extracted
    plugin_case = root / "assets/plugin-symlink"
    plugin_case.mkdir(parents=True, exist_ok=True)
    # a valid main release beside the hostile plugin archive
    craft_archive(plugin_case / TARBALL, [file_member(ROOT / "motiris")])
    (plugin_case / "motiris.sha256").write_text(archive_hash_asset(plugin_case / TARBALL))
    plugin_archive = plugin_case / "motiris-context-compaction-9.9.9-linux-x86_64.tar.gz"
    with open(ROOT / "plugins/context_compaction/SKILL.md", "rb") as skill:
        craft_archive(plugin_archive, [
            raw_member("context_compaction/context_compaction.so",
                       tarfile.SYMTYPE, mode=0o777, link="/bin/true"),
            raw_member("context_compaction/SKILL.md", mode=0o644,
                       data=skill.read()),
        ])
    (plugin_case / "motiris-context-compaction.sha256").write_text(
        archive_hash_asset(plugin_archive))
    result = install(url + "/plugin-symlink", root / "case-plugin-symlink",
                     "--plugins=context-compaction")
    assert result.returncode != 0, result.stdout + result.stderr
    assert "only regular file members" in result.stderr, result.stderr
    assert not (root / "case-plugin-symlink/config/plugins").exists()
    # dead download endpoint
    expect_install_failure("dead-download", root, "http://127.0.0.1:1",
                           stderr_required="download failed")
    # checksum tool failure: a sha256sum stub that always fails
    stub = root / "stubs"
    stub.mkdir(exist_ok=True)
    (stub / "sha256sum").write_text("#!/bin/sh\nexit 1\n")
    (stub / "sha256sum").chmod(0o755)
    prepare_case_assets("checksum-tool-failure", root, good_members,
                        archive_hash_asset)
    expect_install_failure("checksum-tool-failure", root, url,
                           stderr_required="checksum mismatch",
                           extra_env={"PATH": str(stub) + ":" + os.environ.get("PATH", "")})
    # unwritable TMPDIR/prefix boundaries only bite for unprivileged users;
    # root (compat containers) ignores permission bits, so these regression
    # cases run only when effective uid is not 0.
    if os.geteuid() != 0:
        readonly = root / "readonly-tmp"
        readonly.mkdir()
        readonly.chmod(0o555)
        result = install(url, root / "case-readonly-tmp",
                         extra_env={"TMPDIR": str(readonly / "denied")})
        assert result.returncode != 0, result.stdout + result.stderr
        assert not (root / "case-readonly-tmp/config/config.json").exists()
        # unwritable prefix dies before configuration bootstrap
        result = install(url, root / "case-readonly-prefix",
                         "--prefix=" + str(readonly / "prefix"))
        assert result.returncode != 0, result.stdout + result.stderr
        assert "cannot create" in result.stderr, result.stderr
        assert not (root / "case-readonly-prefix/config/config.json").exists()


def legacy_success_case(root, url):
    """Legacy binary-hash releases keep installing end to end."""
    case_dir = root / "assets/legacy-good"
    case_dir.mkdir(parents=True)
    archive = case_dir / TARBALL
    craft_archive(archive, [file_member(ROOT / "motiris")])
    (case_dir / "motiris.sha256").write_text("%s  motiris\n" % digest(ROOT / "motiris"))
    case_root = root / "case-legacy-good"
    result = install(url + "/legacy-good", case_root)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "verified before extraction" not in result.stdout
    assert (case_root / "bin/motiris").is_file()
    assert "binary:" in result.stdout


def main():
    with tempfile.TemporaryDirectory(prefix="motiris-install-") as temp:
        root = Path(temp)
        make_assets(root / "assets")
        handler = lambda *args, **kwargs: Quiet(*args, directory=str(root / "assets"), **kwargs)
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        url = "http://127.0.0.1:%d" % server.server_address[1]
        try:
            default = root / "default"
            result = install(url, default)
            assert result.returncode == 0, result.stdout + result.stderr
            config = json.loads((default / "config/config.json").read_text())
            assert config["max_steps"] == 0 and config["stream"] is True, config
            assert config["approval"] == "off" and config["context_compaction"] is False, config
            assert config["workspace_guard"] is False, config
            assert (default / "bin/motiris").is_file()
            assert not (default / "config/plugins/context_compaction/context_compaction.so").exists()
            for name in ("motiris-config", "motiris-session", "motiris-context-compaction"):
                assert (default / ("config/skills/%s/SKILL.md" % name)).is_file(), name
            session_skill = (default / "config/skills/motiris-session/SKILL.md").read_text()
            assert "drafts are never traced" in session_skill, session_skill
            assert "verified before extraction" in result.stdout, result.stdout

            selected = root / "selected"
            (selected / "config").mkdir(parents=True)
            (selected / "config/config.json").write_text(json.dumps({
                "transport": "echo", "max_steps": 7, "custom": "preserve"}))
            (selected / "config/env").write_text("ENV_SENTINEL\n")
            (selected / "config/AGENTS.md").write_text("AGENT_SENTINEL\n")
            result = install(url, selected, "--plugins=context-compaction")
            assert result.returncode == 0, result.stdout + result.stderr
            updated = json.loads((selected / "config/config.json").read_text())
            assert updated["context_compaction"] is True, updated
            assert updated["max_steps"] == 7 and updated["custom"] == "preserve", updated
            assert (selected / "config/env").read_text() == "ENV_SENTINEL\n"
            assert (selected / "config/AGENTS.md").read_text() == "AGENT_SENTINEL\n"
            assert (selected / "config/plugins/context_compaction/context_compaction.so").is_file()

            # A plugin archive that does not match its published hash is never extracted.
            (root / "assets/motiris-context-compaction.sha256").write_text(
                "%s  motiris-context-compaction-9.9.9-linux-x86_64.tar.gz\n" % ("0" * 64))
            tampered = root / "tampered"
            result = install(url, tampered, "--plugins=context-compaction")
            assert result.returncode != 0, result.stdout + result.stderr
            assert "plugin archive checksum mismatch" in result.stderr, result.stderr
            assert not (tampered / "config/plugins/context_compaction/context_compaction.so").exists()

            hostile_shape_cases(root, url)
            checksum_failure_cases(root, url)
            legacy_success_case(root, url)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print("install: verified archives, defaults, optional plugin, hostile shapes "
          "and preservation passed")


if __name__ == "__main__":
    main()
