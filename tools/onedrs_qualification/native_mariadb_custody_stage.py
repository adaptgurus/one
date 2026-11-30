#!/usr/bin/env python3
"""Exact logical SQLite -> isolated MariaDB staging; never activates a native DB.

Requires an independently reviewed, pre-created, empty staging schema and
independently closed, byte-pinned source. No schema conversion, DDL, UPDATE,
DELETE, overwrite, activation or physical recovery is authorized. PyMySQL is
required only for the MariaDB CLI. Refuse unrepresentable types and values.
"""
import argparse
import contextlib
import getpass
import hashlib
import json
import math
import os
from pathlib import Path
import re
import sqlite3
import stat
import struct

from native_custody_stage import (
    HEX64, REQUIRED, Refused, hash_file, native_metadata, need, private_parent,
    recheck_parent, snapshot, stable,
)

SCHEMA = "onedrs.offline-mariadb-custody-stage/v1"
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]{0,63}\Z")
STAGE = re.compile(r"onedrs_custody_stage_[a-z0-9_]{8,40}\Z")
MAX_ROWS = 1_000_000
MAX_CELL = 32 * 1024 * 1024
SQL_MODE = "STRICT_ALL_TABLES,NO_ENGINE_SUBSTITUTION,NO_AUTO_VALUE_ON_ZERO"


def canonical_sha(value):
    return hashlib.sha256(json.dumps(value, ensure_ascii=True, sort_keys=True,
        separators=(",", ":"), allow_nan=False).encode("ascii")).hexdigest()


def identifier(value):
    need(isinstance(value, str) and IDENT.fullmatch(value), "Unsupported SQL identifier")
    return value


def sqlite_ident(value):
    return '"' + identifier(value) + '"'


def mysql_ident(value):
    return "\x60" + identifier(value) + "\x60"


def framed_cell(value):
    # No equivalence between integer, text, binary, NULL, or real values.
    # Unsupported driver coercions (e.g. Decimal/date objects) fail closed.
    if value is None:
        tag, payload = b"N", b""
    elif type(value) is int:
        tag, payload = b"I", str(value).encode("ascii")
    elif type(value) is str:
        tag, payload = b"T", value.encode("utf-8", errors="strict")
    elif type(value) is bytes:
        tag, payload = b"B", value
    elif type(value) is float:
        need(math.isfinite(value), "Non-finite source or target value")
        tag, payload = b"F", struct.pack(">d", value)
    else:
        raise Refused("Unsupported logical SQL value type")
    need(len(payload) <= MAX_CELL, "Logical SQL cell exceeds staging profile bound")
    return tag + struct.pack(">Q", len(payload)) + payload


def row_hash(row):
    digest = hashlib.sha256()
    digest.update(struct.pack(">Q", len(row)))
    for value in row:
        digest.update(framed_cell(value))
    return digest.digest()


def row_manifest(rows, consume=None):
    """Order-independent, duplicate-sensitive typed row evidence."""
    hashes = []
    for row in rows:
        need(len(hashes) < MAX_ROWS, "Table exceeds staging row bound")
        hashes.append(row_hash(row))
        if consume is not None:
            consume(row)
    digest = hashlib.sha256()
    digest.update(struct.pack(">Q", len(hashes)))
    for item in sorted(hashes):
        digest.update(item)
    return {"rows": len(hashes), "sha256": digest.hexdigest()}


def sqlite_layout(db):
    rows = db.execute("SELECT name,type,sql FROM sqlite_master ORDER BY name").fetchall()
    tables = {}
    for name, kind, ddl in rows:
        if name.startswith("sqlite_"):
            if name == "sqlite_sequence":
                need(db.execute("SELECT COUNT(*) FROM sqlite_sequence").fetchone()[0] == 0,
                     "SQLite autoincrement custody cannot be translated")
            continue
        need(kind in ("table", "index"), "Views/triggers are outside the transfer profile")
        if kind != "table":
            continue
        name = identifier(name)
        need(isinstance(ddl, str) and not re.match(r"\s*CREATE\s+VIRTUAL\s+TABLE\b", ddl, re.I),
             "SQLite virtual tables require a separate reviewed contract")
        fields = db.execute("PRAGMA table_xinfo(" + sqlite_ident(name) + ")").fetchall()
        need(fields and all(len(row) == 7 and row[6] == 0 for row in fields),
             "Generated or hidden SQLite columns are not supported")
        need(not db.execute("PRAGMA foreign_key_list(" + sqlite_ident(name) + ")").fetchall(),
             "Foreign-key translation requires a separate reviewed contract")
        columns = [identifier(row[1]) for row in fields]
        need(len(columns) == len(set(columns)), "Duplicate SQLite columns")
        tables[name] = columns
    need(set(REQUIRED).issubset(tables), "Required native source tables missing")
    return tables


def rows_for(connection, sql, args=()):
    with connection.cursor() as cursor:
        cursor.execute(sql, args)
        return cursor.fetchall()


def scalar(connection, sql, args=()):
    rows = rows_for(connection, sql, args)
    need(len(rows) == 1 and len(rows[0]) == 1, "Unexpected SQL metadata result")
    return rows[0][0]


def assert_stage_name(name):
    need(isinstance(name, str) and STAGE.fullmatch(name),
         "Target must be a dedicated onedrs_custody_stage_* database")
    return name


def socket_identity(socket):
    path = Path(socket)
    need(path.is_absolute() and str(path) == os.path.normpath(str(path)),
         "An absolute canonical local socket path is required")
    item = os.lstat(path)
    need(stat.S_ISSOCK(item.st_mode), "Target must be a local UNIX socket, not a symlink")
    return item.st_dev, item.st_ino


def server_pin(connection, socket, database):
    assert_stage_name(database)
    row = rows_for(connection, "SELECT VERSION(),@@hostname,@@server_id,"
                  "@@datadir,@@socket,@@global.skip_networking,@@global.log_bin,DATABASE()")
    need(len(row) == 1 and len(row[0]) == 8, "Incomplete target server identity")
    version, host, sid, datadir, actual_socket, skip, binary_log, selected = row[0]
    need(isinstance(version, str) and "mariadb" in version.lower() and selected == database,
         "Expected dedicated MariaDB staging schema")
    need(os.path.realpath(actual_socket) == os.path.realpath(socket),
         "Target socket does not match server identity")
    need(int(skip) == 1 and int(binary_log) == 0,
         "Dedicated staging server requires skip_networking and disabled binary logging")
    # A restricted account can hide schemas/triggers/routines from
    # information_schema. This dedicated, nonproduction staging profile
    # requires direct full metadata visibility, not an inferred absence.
    grants = rows_for(connection, "SHOW GRANTS")
    need(any(len(item) == 1 and isinstance(item[0], str) and
             item[0].upper().startswith("GRANT ALL PRIVILEGES ON *.* TO ")
             for item in grants),
         "Direct global staging administrator visibility is required")
    visible = {item[0] for item in rows_for(connection, "SHOW DATABASES")}
    need(database in visible and visible <=
         {"information_schema", "mysql", "performance_schema", "sys", database},
         "Staging server contains other application schemas")
    for var, allowed in (("wsrep_on", {"OFF", "0"}), ("wsrep_provider", {"NONE", ""}),
                         ("event_scheduler", {"OFF", "DISABLED"})):
        values = rows_for(connection, "SHOW GLOBAL VARIABLES LIKE %s", (var,))
        need((not values and var.startswith("wsrep_")) or
             (len(values) == 1 and str(values[0][0]).lower() == var and
              str(values[0][1]).upper() in allowed),
             "Cluster or event scheduling is outside the isolated staging profile")
    need(not rows_for(connection, "SHOW ALL SLAVES STATUS"),
         "Replicated MariaDB staging server is not supported")
    account = scalar(connection, "SELECT CURRENT_USER()")
    need(isinstance(account, str) and account, "Target account identity missing")
    return canonical_sha([version, host, str(sid), datadir, actual_socket,
                          list(socket_identity(socket)), database, account])


def target_layout(connection, database):
    assert_stage_name(database)
    tables = rows_for(connection, "SELECT TABLE_NAME,TABLE_TYPE,ENGINE "
        "FROM information_schema.TABLES WHERE TABLE_SCHEMA=%s ORDER BY TABLE_NAME", (database,))
    layout, ddl = {}, {}
    for name, kind, engine in tables:
        name = identifier(name)
        need(kind == "BASE TABLE" and engine == "InnoDB",
             "Every target object must be a transactional InnoDB base table")
        columns = rows_for(connection, "SELECT COLUMN_NAME,EXTRA "
            "FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=%s AND TABLE_NAME=%s "
            "ORDER BY ORDINAL_POSITION", (database, name))
        need(columns and all(extra == "" for _, extra in columns),
             "Generated, auto-updated, auto-increment or hidden target columns are unsupported")
        names = [identifier(col) for col, _ in columns]
        need(len(names) == len(set(names)), "Duplicate target columns")
        create = rows_for(connection, "SHOW CREATE TABLE " + mysql_ident(name))
        need(len(create) == 1 and len(create[0]) >= 2 and create[0][0] == name
             and isinstance(create[0][1], str), "Target DDL is unavailable")
        layout[name] = names
        ddl[name] = create[0][1]
    for table, column in (("TRIGGERS", "TRIGGER_SCHEMA"), ("ROUTINES", "ROUTINE_SCHEMA"),
                          ("EVENTS", "EVENT_SCHEMA")):
        need(scalar(connection, "SELECT COUNT(*) FROM information_schema." + table +
                    " WHERE " + column + "=%s", (database,)) == 0,
             "Target triggers, routines and events are forbidden")
    need(scalar(connection, "SELECT COUNT(*) FROM information_schema.REFERENTIAL_CONSTRAINTS "
                "WHERE CONSTRAINT_SCHEMA=%s", (database,)) == 0,
         "Foreign-key translation requires a separate reviewed contract")
    need(set(REQUIRED).issubset(layout), "Required native target tables missing")
    return layout, canonical_sha(ddl)


def target_pins(connection, socket, database):
    server = server_pin(connection, socket, database)
    layout, schema = target_layout(connection, database)
    return server, schema, layout


def exact_layout(source, target):
    need(source == target, "Source and target table/column sets or column order differ")


def source_query(db, table, columns):
    return db.execute("SELECT " + ",".join(map(sqlite_ident, columns)) +
                      " FROM " + sqlite_ident(table))


def target_manifest(connection, stream_cursor, table, columns):
    with connection.cursor(stream_cursor) as cursor:
        cursor.execute("SELECT " + ",".join(map(mysql_ident, columns)) +
                       " FROM " + mysql_ident(table))
        return row_manifest(cursor)


def ensure_empty(connection, layout):
    for table in sorted(layout):
        need(scalar(connection, "SELECT COUNT(*) FROM " + mysql_ident(table)) == 0,
             "Staging database is not empty; only independent verification is permitted")


def source_or_copy_manifest(source, connection, layout, copy=False):
    result = {}
    for table, columns in sorted(layout.items()):
        with contextlib.closing(source_query(source, table, columns)) as rows:
            if copy:
                statement = ("INSERT INTO " + mysql_ident(table) + " (" +
                    ",".join(map(mysql_ident, columns)) + ") VALUES (" +
                    ",".join(["%s"] * len(columns)) + ")")
                with connection.cursor() as cursor:
                    def consume(row):
                        need(cursor.execute(statement, tuple(row)) == 1,
                             "Target did not insert exactly one original row")
                        need(cursor.warning_count == 0, "Target reported value coercion warning")
                    result[table] = row_manifest(rows, consume)
            else:
                result[table] = row_manifest(rows)
    return result


def compare_target(connection, stream_cursor, layout, expected):
    for table, columns in sorted(layout.items()):
        need(target_manifest(connection, stream_cursor, table, columns) == expected[table],
             "Target logical rows do not exactly match pinned source")


@contextlib.contextmanager
def pinned_source(path, expected):
    need(isinstance(expected, str) and HEX64.fullmatch(expected), "Approved source SHA-256 required")
    with private_parent(path) as (parent, name):
        with snapshot(parent, name) as (fd, before):
            def check():
                stable(parent, name, fd, before)
                need(hash_file(fd, before.st_size) == (expected, before.st_size),
                     "Pinned source changed")
                recheck_parent(path, parent)
            check()
            metadata = native_metadata(fd)
            uri = f"file:/proc/self/fd/{fd}?mode=ro&immutable=1"
            with contextlib.closing(sqlite3.connect(uri, uri=True)) as db:
                db.execute("PRAGMA query_only=ON")
                db.execute("PRAGMA trusted_schema=OFF")
                yield db, check, metadata
                check()


def begin(connection, copy):
    with connection.cursor() as cursor:
        cursor.execute("SET TRANSACTION ISOLATION LEVEL " +
                       ("SERIALIZABLE" if copy else "REPEATABLE READ"))
        cursor.execute("START TRANSACTION READ WRITE" if copy else
                       "START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY")


def execute_transfer(connection, stream_cursor, socket, database, operation,
                     source_path, source_pin, reviewed_server, reviewed_schema):
    need(operation in ("stage", "verify"), "Invalid transfer operation")
    need(isinstance(reviewed_server, str) and HEX64.fullmatch(reviewed_server) and
         isinstance(reviewed_schema, str) and HEX64.fullmatch(reviewed_schema),
         "Independent target server and schema pins required")
    assert_stage_name(database)
    lock_name = "onedrs-stage-" + hashlib.sha256(database.encode("ascii")).hexdigest()[:40]
    need(scalar(connection, "SELECT GET_LOCK(%s,0)", (lock_name,)) == 1,
         "Another staging or verification owner holds the target")
    try:
        with pinned_source(source_path, source_pin) as (source, check, metadata):
            layout = sqlite_layout(source)
            with connection.cursor() as cursor:
                cursor.execute("SET SESSION sql_mode=%s", (SQL_MODE,))
            copy = operation == "stage"
            begin(connection, copy)
            server, schema, target = target_pins(connection, socket, database)
            need((server, schema) == (reviewed_server, reviewed_schema),
                 "Target server/schema differs from independent review")
            exact_layout(layout, target)
            if copy:
                ensure_empty(connection, layout)
            expected = source_or_copy_manifest(source, connection, layout, copy)
            compare_target(connection, stream_cursor, layout, expected)
            check()
            need(target_pins(connection, socket, database) == (server, schema, target),
                 "Target schema or server changed during transfer")
            # No retry after an uncertain commit. A separate verify operation
            # may classify the retained destination against the original pin.
            connection.commit()
            if copy:
                begin(connection, False)
                need(target_pins(connection, socket, database) == (server, schema, target),
                     "Committed target schema/server changed")
                compare_target(connection, stream_cursor, layout, expected)
                check()
                need(target_pins(connection, socket, database) == (server, schema, target),
                     "Committed target changed during verification")
                connection.commit()
            return {"schema": SCHEMA, "operation": operation,
                "status": "EXACT_LOGICAL_ROWS_VERIFIED", "source_sha256": source_pin,
                "target_server_sha256": server, "target_schema_sha256": schema,
                "logical_manifest_sha256": canonical_sha(expected),
                "table_count": len(expected), "row_count": sum(x["rows"] for x in expected.values()),
                "versions": metadata["versions"], "source_retained": True,
                "activation_authority": False, "physical_qualification": False,
                "schema_conversion": False}
    except BaseException:
        # Roll back uncommitted transactional rows only. Never DELETE, DROP,
        # overwrite or attempt to reverse a possibly committed stage.
        with contextlib.suppress(Exception):
            connection.rollback()
        raise
    finally:
        with contextlib.suppress(Exception):
            scalar(connection, "SELECT RELEASE_LOCK(%s)", (lock_name,))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("describe", "stage", "verify"))
    parser.add_argument("--socket", required=True)
    parser.add_argument("--database", required=True)
    parser.add_argument("--user", required=True)
    parser.add_argument("--source")
    parser.add_argument("--source-sha256")
    parser.add_argument("--server-sha256")
    parser.add_argument("--schema-sha256")
    parser.add_argument("--confirm-isolated-staging", action="store_true",
                        help="Attest independently exclusive, offline staging authority")
    args = parser.parse_args()
    connection = None
    try:
        assert_stage_name(args.database)
        socket_identity(args.socket)
        need(args.confirm_isolated_staging, "Independent staging isolation confirmation required")
        if args.operation != "describe":
            need(args.source and args.source_sha256 and args.server_sha256 and args.schema_sha256,
                 "Source and independently reviewed pins are required")
        import pymysql
        password = getpass.getpass("Staging MariaDB password (blank for socket auth): ")
        connection = pymysql.connect(unix_socket=args.socket, user=args.user, password=password,
            database=args.database, charset="utf8mb4", autocommit=True,
            connect_timeout=10, read_timeout=60, write_timeout=60)
        if args.operation == "describe":
            with connection.cursor() as cursor:
                cursor.execute("SET SESSION sql_mode=%s", (SQL_MODE,))
            server, schema, layout = target_pins(connection, args.socket, args.database)
            receipt = {"schema": SCHEMA, "operation": "describe",
                       "server_sha256": server, "schema_sha256": schema,
                       "tables": sorted(layout), "activation_authority": False}
        else:
            receipt = execute_transfer(connection, pymysql.cursors.SSCursor, args.socket,
                args.database, args.operation, args.source, args.source_sha256,
                args.server_sha256, args.schema_sha256)
        print(json.dumps(receipt, sort_keys=True))
    except Exception as error:
        # SQL errors may embed original row values. Never emit them.
        parser.exit(1, "Offline MariaDB staging refused or unverified: " +
            (str(error) if isinstance(error, Refused) else type(error).__name__) +
            ". Preserve the destination and independently verify; do not replay stage.\n")
    finally:
        if connection is not None:
            with contextlib.suppress(Exception):
                connection.close()


if __name__ == "__main__":
    main()
