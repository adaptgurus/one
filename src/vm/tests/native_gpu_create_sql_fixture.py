"""Execute the exact native C++ journal SQL in private SQLite fixtures.
No deployed OpenNebula DB, runtime or credentials are accessed.
"""
import concurrent.futures
import pathlib
import sqlite3
import subprocess
import sys
import tempfile
import threading

schema, claim, read, finish, replace, request = subprocess.check_output(
    [sys.argv[1]], text=True
).splitlines()
assert request == "layersentry-native-gpu-create/v13:1012:111:09:source-vm7:fixture"

with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory) / "native-gpu.sqlite"
    with sqlite3.connect(path) as connection:
        connection.execute(schema)
    barrier = threading.Barrier(8)

    def reserve(_):
        with sqlite3.connect(path, timeout=10) as connection:
            barrier.wait()
            try:
                connection.execute(claim)
                return True
            except sqlite3.IntegrityError:
                return False

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as workers:
        assert sum(workers.map(reserve, range(8))) == 1
    # New connections model controller restart. A pending claim is retained.
    with sqlite3.connect(path) as connection:
        assert connection.execute(read).fetchall() == [(11, "a" * 64, -1)]
        for duplicate in (claim, claim.replace("101,11,", "101,12,")):
            try:
                connection.execute(duplicate)
                raise AssertionError("duplicate request admitted")
            except sqlite3.IntegrityError:
                pass
        assert connection.execute(finish).rowcount == 1
        assert connection.execute(replace).rowcount == 0
    with sqlite3.connect(path) as connection:
        assert connection.execute(read).fetchall() == [(11, "a" * 64, 42)]
        assert connection.execute(finish).rowcount == 0
        assert connection.execute(replace).rowcount == 0
        # Another user can use the same random request ID without sharing custody.
        assert connection.execute(claim.replace("101,11,", "102,11,")).rowcount == 1
        assert connection.execute(read).fetchall() == [(11, "a" * 64, 42)]
print("NATIVE_GPU_CREATE_SQL_FIXTURE_PASS")
