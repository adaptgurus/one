"""Run from the repository with SCons, Bison and Flex installed."""
import importlib.util
import os
from pathlib import Path
import shutil
import tempfile
import unittest
import SCons.Util

ROOT = Path(__file__).resolve().parents[3]
SPEC = importlib.util.spec_from_file_location("lex_bison", ROOT / "share/scons/lex_bison.py")
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)


class ParserGeneration(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="parser fixture ")
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name)
        self.addCleanup(os.chdir, os.getcwd())

    def test_regenerate_with_checked_in_header_alias(self):
        for name in ("template_syntax.y", "vm_var_syntax.y", "vm_file_var_syntax.y",
                     "expr_arith.y", "expr_bool.y"):
            with self.subTest(name=name):
                source = self.directory / name
                shutil.copyfile(ROOT / "src/parsers" / name, source)
                header = source.with_suffix(".h")
                alias = source.with_suffix(".hh")
                alias.symlink_to(header.name)
                for _ in range(2):
                    header.write_text("stale")
                    self.assertFalse(builder.build_bison([], [str(source)], None))
                    self.assertFalse(header.is_symlink())
                    self.assertGreater(header.stat().st_size, 100)
                    self.assertTrue(alias.is_symlink())
                    self.assertTrue(alias.samefile(header))
                    self.assertTrue(source.with_suffix(".cc").is_file())

    def test_failed_generators_report_failure_and_preserve_directory(self):
        for action, name in ((builder.build_lex, "missing.l"), (builder.build_bison, "missing.y")):
            with self.subTest(name=name):
                before = Path.cwd()
                self.assertTrue(action([], [str(self.directory / name)], None))
                self.assertEqual(Path.cwd(), before)


if __name__ == "__main__":
    unittest.main()
