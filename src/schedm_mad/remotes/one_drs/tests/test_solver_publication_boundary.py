"""Driver publication regressions, authored for later source qualification.

The input/parser doubles exercise the actual entry-point publication order;
solver behavior is covered separately by the actual ILP regression sources.
"""
import base64
import contextlib
import importlib.machinery
import importlib.util
import io
import pathlib
import sys
import types
import unittest
from unittest.mock import patch

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))


def load_entry(name):
    loader = importlib.machinery.SourceFileLoader("publication_boundary_" + name, str(ROOT / name))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    entry = importlib.util.module_from_spec(spec)
    loader.exec_module(entry)
    return entry


class SolverPublicationBoundaryTests(unittest.TestCase):
    def test_place_rejects_nonoptimal_status_before_serialization_or_stdout(self):
        entry = load_entry("place")
        for status in ("Not Solved", "Infeasible", "Unbounded", "Undefined"):
            with self.subTest(status=status):
                optimizer = types.SimpleNamespace(map=lambda: None, _curr_placement={},
                    _opt_placement={}, report=lambda: "STATUS:\n  " + status + "\n")
                messages = []
                parser = types.SimpleNamespace(build_optimizer=lambda: optimizer,
                    log_general=lambda *args: messages.append(args))
                output = io.StringIO()
                with patch.object(entry, "OptimizerParser", return_value=parser), \
                     patch.object(entry, "OptimizerSerializer", side_effect=AssertionError("unproven result reached serializer")), \
                     patch.object(sys, "stdin", io.StringIO(base64.b64encode(b"<SOURCE_FIXTURE/>").decode())), \
                     contextlib.redirect_stdout(output):
                    self.assertEqual(entry.main(), 1)
                self.assertEqual(output.getvalue(), "")
                self.assertEqual(messages[0][0], "ERROR")


if __name__ == "__main__":
    unittest.main(verbosity=2)
