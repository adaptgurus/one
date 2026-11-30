#!/usr/bin/env python3
"""Stage or verify an exact offline native SQLite snapshot without activation.

This tool copies a pinned, closed snapshot as bytes into a new private file.
It never converts an older schema, opens a live database for writes, authorizes
a restore, or establishes exclusive runtime/fencing authority.
"""
import argparse
import contextlib
import ctypes
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import stat
import uuid

SCHEMA = "onedrs.offline-custody-stage/v1"
REQUIRED = (
    "system_attributes", "vm_pool", "history", "host_pool", "plan_pool",
    "user_quotas", "group_quotas", "cluster_pool", "vmgroup_pool",
    "datastore_pool", "network_pool", "db_versioning", "local_db_versioning",
    "logdb", "user_pool", "group_pool", "acl",
)
CHUNK = 1024 * 1024
SIDECARS = ("-journal", "-wal", "-shm")
HEX64 = re.compile(r"[0-9a-f]{64}\Z")


class Refused(ValueError):
    """The original custody cannot be established."""


def need(ok, message):
    if not ok:
        raise Refused(message)


def identity(st):
    return (st.st_dev, st.st_ino, st.st_mode, st.st_uid, st.st_gid,
            st.st_nlink, st.st_size, st.st_mtime_ns, st.st_ctime_ns)


@contextlib.contextmanager
def private_parent(path):
    """Walk absolute canonical paths with no-follow dirfds."""
    path = Path(path)
    need(path.is_absolute() and str(path) == os.path.normpath(str(path))
         and path.name not in ("", ".", "..") and path.parent != Path("/"),
         "A canonical absolute private file path is required")
    uid = os.geteuid()
    fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in path.parent.parts[1:]:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW |
                            os.O_CLOEXEC, dir_fd=fd)
            os.close(fd)
            fd = child
            st = os.fstat(fd)
            need(st.st_uid in (0, uid) and not st.st_mode & 0o022,
                 "Unsafe staging-directory ancestry")
        st = os.fstat(fd)
        need(st.st_uid == uid and stat.S_IMODE(st.st_mode) == 0o700,
             "A private 0700 directory owned by the current operator is required")
        yield fd, path.name
    finally:
        os.close(fd)


def absent(parent, name):
    try:
        os.stat(name, dir_fd=parent, follow_symlinks=False)
    except FileNotFoundError:
        return True
    return False


def no_sidecars(parent, name):
    need(all(absent(parent, name + suffix) for suffix in SIDECARS),
         "SQLite journal/WAL/SHM exists; use an independently closed snapshot")


def safe_regular(st):
    return (stat.S_ISREG(st.st_mode) and st.st_uid == os.geteuid()
            and st.st_nlink == 1 and stat.S_IMODE(st.st_mode) in (0o400, 0o600)
            and st.st_size > 0)


def stable(parent, name, fd, before):
    no_sidecars(parent, name)
    need(identity(os.fstat(fd)) == identity(before)
         and identity(os.stat(name, dir_fd=parent, follow_symlinks=False))
         == identity(before), "Original snapshot changed or was replaced")


@contextlib.contextmanager
def snapshot(parent, name):
    no_sidecars(parent, name)
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK |
                 os.O_CLOEXEC, dir_fd=parent)
    try:
        before = os.fstat(fd)
        need(safe_regular(before), "Expected an owned private regular SQLite file")
        stable(parent, name, fd, before)
        yield fd, before
        stable(parent, name, fd, before)
    finally:
        os.close(fd)


def hash_file(fd, expected_size, copy_fd=None):
    os.lseek(fd, 0, os.SEEK_SET)
    digest = hashlib.sha256()
    total = 0
    while True:
        block = os.read(fd, min(CHUNK, expected_size - total + 1))
        if not block:
            break
        total += len(block)
        need(total <= expected_size, "Snapshot grew during byte verification")
        digest.update(block)
        if copy_fd is not None:
            offset = 0
            while offset < len(block):
                written = os.write(copy_fd, block[offset:])
                need(written > 0, "Short staging write")
                offset += written
    return digest.hexdigest(), total


def native_metadata(fd):
    # Open the exact inode already validated by the no-follow descriptor.
    # immutable=1 is appropriate only for the pinned offline snapshot; it
    # must never be used against a live source or an uncheckpointed WAL.
    uri = f"file:/proc/self/fd/{fd}?mode=ro&immutable=1"
    with contextlib.closing(sqlite3.connect(uri, uri=True)) as db:
        db.execute("PRAGMA query_only=ON")
        db.execute("PRAGMA trusted_schema=OFF")
        need(db.execute("PRAGMA integrity_check").fetchall() == [("ok",)],
             "Native SQLite snapshot failed integrity verification")
        tables = {row[0] for row in db.execute(
            "SELECT name FROM sqlite_master WHERE type='table'")}
        need(set(REQUIRED).issubset(tables), "Required native custody tables are missing")
        versions = {}
        for table in ("db_versioning", "local_db_versioning"):
            row = db.execute(f"SELECT version FROM {table} ORDER BY oid DESC LIMIT 1").fetchone()
            need(row is not None and isinstance(row[0], str)
                 and re.fullmatch(r"7\.[0-9]+\.[0-9]+", row[0]),
                 "Unsupported native schema version")
            versions[table] = row[0]
        counts = {table: db.execute(f"SELECT COUNT(*) FROM {table}").fetchone()[0]
                  for table in REQUIRED}
        # The full byte digest covers every row, index, XML/JSON body and
        # Raft entry. Counts are informative only and never replace that pin.
        return {"versions": versions, "required_table_counts": counts,
                "table_count": len(tables)}


def inspect(parent, name, expected):
    with snapshot(parent, name) as (fd, before):
        digest, size = hash_file(fd, before.st_size)
        need(digest == expected and size == before.st_size,
             "Snapshot digest or size differs from the approved original")
        metadata = native_metadata(fd)
        stable(parent, name, fd, before)
        # Repeat the byte pin after SQLite has read the schema and rows.
        need(hash_file(fd, size) == (expected, size), "Snapshot bytes changed during inspection")
        return size, metadata, identity(before)


def publish_noreplace(parent, temporary, target):
    # Linux atomic no-replace rename: unlike link/unlink this cannot leave a
    # published file with two links if the process crashes at that boundary.
    # Filesystems without RENAME_NOREPLACE fail closed, never fall back to a
    # replacement rename.
    libc = ctypes.CDLL(None, use_errno=True)
    rename = getattr(libc, "renameat2", None)
    need(rename is not None, "Atomic no-replace staging requires Linux renameat2")
    rename.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int,
                       ctypes.c_char_p, ctypes.c_uint)
    rename.restype = ctypes.c_int
    if rename(parent, os.fsencode(temporary), parent, os.fsencode(target), 1) != 0:
        code = ctypes.get_errno()
        if code == errno.EEXIST:
            raise Refused("Stage already exists; never overwrite")
        raise OSError(code, os.strerror(code))


def recheck_parent(path, fd):
    with private_parent(path) as (actual, _):
        before, after = os.fstat(fd), os.fstat(actual)
        need((before.st_dev, before.st_ino) == (after.st_dev, after.st_ino),
             "Private staging directory was replaced")


def stage(source, target, expected, verify_only=False):
    need(isinstance(expected, str) and HEX64.fullmatch(expected),
         "Exact approved SHA-256 is required")
    need(Path(source) != Path(target), "Source and stage must be distinct")
    stage_path = Path(target)
    need(stage_path.parent.name.startswith("onedrs-custody-stage-")
         and stage_path.name.endswith(".stage.sqlite"),
         "Use a dedicated onedrs-custody-stage-* directory and .stage.sqlite file")
    with private_parent(source) as (src_dir, src_name), \
            private_parent(target) as (dst_dir, dst_name):
        # A separate directory keeps source and staged custody independently
        # identifiable. Do not trust path spelling alone.
        src_stat, dst_stat = os.fstat(src_dir), os.fstat(dst_dir)
        need((src_stat.st_dev, src_stat.st_ino) !=
             (dst_stat.st_dev, dst_stat.st_ino), "Separate private staging directory required")
        size, metadata, original_id = inspect(src_dir, src_name, expected)
        if not verify_only:
            no_sidecars(dst_dir, dst_name)
            need(absent(dst_dir, dst_name), "Stage already exists; use verify, never overwrite")
            temp = ".onedrs-stage-" + uuid.uuid4().hex
            temp_fd = -1
            created_id = None
            try:
                temp_fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL |
                                  os.O_NOFOLLOW | os.O_CLOEXEC, 0o600, dir_fd=dst_dir)
                created = os.fstat(temp_fd)
                created_id = (created.st_dev, created.st_ino)
                with snapshot(src_dir, src_name) as (src_fd, before):
                    need(identity(before) == original_id, "Original source changed after review")
                    need(hash_file(src_fd, size, temp_fd) == (expected, size),
                         "Source changed during exact staging copy")
                os.fsync(temp_fd)
                os.close(temp_fd)
                temp_fd = -1
                staged_size, staged_meta, staged_temp_id = inspect(dst_dir, temp, expected)
                need(staged_temp_id[:2] == created_id and
                     (staged_size, staged_meta) == (size, metadata),
                     "Staged native database differs from original")
                no_sidecars(dst_dir, dst_name)
                recheck_parent(source, src_dir)
                recheck_parent(target, dst_dir)
                # Atomic no-replace publication. A crash before publication
                # leaves only a private temporary artifact, never a new owner.
                publish_noreplace(dst_dir, temp, dst_name)
                os.fsync(dst_dir)
            finally:
                if temp_fd >= 0:
                    os.close(temp_fd)
                # Do not unlink a pre-existing random-name collision or a
                # different inode installed in place of our private temp.
                if created_id is not None and not absent(dst_dir, temp):
                    actual = os.stat(temp, dir_fd=dst_dir, follow_symlinks=False)
                    if (actual.st_dev, actual.st_ino) == created_id:
                        os.unlink(temp, dir_fd=dst_dir)
        staged_size, staged_meta, staged_id = inspect(dst_dir, dst_name, expected)
        need(staged_id[:2] != original_id[:2] and
             (staged_size, staged_meta) == (size, metadata),
             "Stage is not an independent exact copy")
        final_size, final_meta, final_id = inspect(src_dir, src_name, expected)
        need((final_size, final_meta, final_id) == (size, metadata, original_id),
             "Original source changed before final receipt")
        recheck_parent(source, src_dir)
        recheck_parent(target, dst_dir)
        return {"schema": SCHEMA, "operation": "verify" if verify_only else "stage",
                "status": "EXACT_OFFLINE_COPY_VERIFIED", "sha256": expected,
                "size_bytes": size, "metadata": metadata,
                "source_retained": True, "activation_authority": False,
                "physical_qualification": False, "schema_conversion": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("stage", "verify"))
    parser.add_argument("--source", required=True)
    parser.add_argument("--source-sha256", required=True)
    parser.add_argument("--stage", required=True, dest="target")
    args = parser.parse_args()
    try:
        receipt = stage(args.source, args.target, args.source_sha256,
                        verify_only=args.operation == "verify")
    except (Refused, OSError, sqlite3.Error) as error:
        # Never emit native row bodies, credentials, or a success receipt
        # after an uncertain write. An existing stage is verified separately.
        parser.exit(1, f"Offline custody stage refused: {error}\n")
    print(json.dumps(receipt, sort_keys=True))


if __name__ == "__main__":
    main()
