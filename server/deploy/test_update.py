import runpy
import subprocess
import tempfile
import unittest
from argparse import Namespace
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
from unittest.mock import Mock, patch


update = runpy.run_path(str(Path(__file__).with_name("physical-update")))


class UpdateTests(unittest.TestCase):
    def test_release_order_and_annotated_tags(self):
        refs = """older refs/tags/v0.9.9
tag refs/tags/v0.10.0
commit refs/tags/v0.10.0^{}
preview refs/tags/v1.0.0-rc1"""
        latest = update["latest"]
        with patch.dict(latest.__globals__, output=Mock(return_value=refs)):
            self.assertEqual(latest("release"), ("v0.10.0", "commit"))
        with patch.dict(latest.__globals__, output=Mock(return_value="")):
            self.assertEqual(latest("release"), ("v0.0.1", update["FIRST"]))

    def test_when_the_service_can_restart(self):
        can_restart = update["can_restart"]

        def check(state="idle", remaining_s=None, active=None, queued=False, on_printer=False,
                  scheduled=False, processes="1", extra=("start_print",)):
            device = {"info": {"id": "cc2"}, "status": {"state": state, "remaining_s": remaining_s}}
            request = {"id": "preq", "device_id": "cc2", "state": active}
            responses = [{"devices": [device]}, {
                "active": [request] if active else [],
                "queue": [request] if queued else [],
                "on_printer": ["preq"] if on_printer else [],
                "scheduled": [{}] if scheduled else [],
            }]
            with patch.dict(can_restart.__globals__, api=Mock(side_effect=responses),
                            config=Mock(return_value={"permissions": {"extra": list(extra)}}),
                            output=Mock(side_effect=["/group", "1"])), \
                    patch.object(Path, "read_text", return_value=processes):
                return can_restart()

        for case in [
            {},
            {"state": "offline"},
            {"state": "printing", "remaining_s": 300},
            {"state": "printing", "remaining_s": 960, "active": "running"},
            {"state": "printing", "remaining_s": 960, "queued": True},
            {"queued": True, "on_printer": True},
            {"state": "offline", "queued": True},
            {"queued": True, "extra": ()},
        ]:
            with self.subTest(case):
                self.assertTrue(check(**case))
        for case in [
            {"state": "printing", "remaining_s": 299, "active": "running"},
            {"state": "printing", "active": "running"},
            {"state": "preparing", "remaining_s": 960},
            {"state": "paused", "remaining_s": 960, "active": "running"},
            {"state": "busy"},
            {"state": "error"},
            {"state": "printing", "remaining_s": 960, "active": "armed"},
            {"active": "running"},
            {"state": "offline", "active": "running"},
            {"queued": True},
            {"state": "finished", "queued": True},
            {"scheduled": True},
            {"state": "printing", "remaining_s": 960, "processes": "1\n2"},
        ]:
            with self.subTest(case):
                self.assertFalse(check(**case))

    def test_busy_after_build_and_failed_restart(self):
        activate = update["activate"]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tmp = root / "backup"
            tmp.mkdir()
            binary = root / "server"
            binary.write_text("old")
            source = root / "build"
            source.write_text("new")
            # physical-cad is not installed yet the first time.
            cad = root / "cad"
            files = {cad: source, binary: source}
            stop = Mock()
            restart = Mock(side_effect=[RuntimeError("unhealthy"), None])
            with patch.dict(activate.__globals__, can_restart=Mock(side_effect=[False, True, True]),
                            systemctl=stop, restart=restart):
                self.assertFalse(activate(files, tmp))
                stop.assert_not_called()
                with self.assertRaisesRegex(RuntimeError, "unhealthy"):
                    activate(files, tmp)
                self.assertEqual(binary.read_text(), "old")
                self.assertFalse(cad.exists())
                self.assertEqual(restart.call_count, 2)
                restart.side_effect = None
                self.assertTrue(activate(files, tmp))
                self.assertEqual((binary.read_text(), cad.read_text()), ("new", "new"))

    def test_build(self):
        run_update = update["update"]
        args = Namespace(track="release", check=False, auto=None)

        def run(checkout, made=("physical-server", "physical-cad"), fail=False):
            """What the updater installs when the checked-out commit has these files and `make` does this."""
            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                install = Mock(return_value=True)

                def process(command, cwd=None, check=True):
                    if command[0] == "git" and "checkout" in command:
                        (command[2] / "server").mkdir(parents=True)
                        for name in checkout:
                            (command[2] / "server" / name).touch()
                    if command[0] == "make":
                        if fail:
                            raise subprocess.CalledProcessError(2, command)
                        (cwd / "build/release").mkdir(parents=True)
                        for name in made:
                            (cwd / "build/release" / name).touch()

                with patch.dict(run_update.__globals__, CONF=root, DATA=root, CACHE=root / "cache",
                                latest=Mock(return_value=("v1.0.0", "a" * 40)), can_restart=Mock(return_value=True),
                                install=install), patch.object(subprocess, "run", side_effect=process), \
                        redirect_stdout(StringIO()) as out:
                    try:
                        run_update(args)
                    except (RuntimeError, subprocess.CalledProcessError) as error:
                        out.write(str(error))
                return install.called, (root / "installed-revision").exists(), out.getvalue()

        self.assertEqual(run(["Makefile"])[:2], (True, True))
        for case, said in [({"checkout": ["Cargo.toml"]}, "before the rewrite in C"),
                           ({"checkout": ["Makefile"], "fail": True}, "returned non-zero"),
                           ({"checkout": ["Makefile"], "made": ("physical-server",)}, "OpenCASCADE")]:
            with self.subTest(said):
                installed, marked, out = run(**case)
                self.assertFalse(installed or marked)
                self.assertIn(said, out)
