#!/usr/bin/python3
"""Real SystemDB/SQLite and exact selected admission+Journal source qualification.

The standalone executable uses the actual production SystemDB, SqlDB, SqliteDB,
ObjectXML and Journal implementations. It extracts unchanged admission state,
mutation and raw-write bodies plus the reviewed typed persistence body. Only the
Nebula singleton/leadership and final Raft transport are explicit test doubles.
Separate executable invocations reopen durable SQLite files. No daemon, provider,
network, real move, or replicated-consensus acceptance is claimed.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import subprocess
import time


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def function(text, signature):
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    return text[start:end]


NEBULA = r'''
#ifndef ONEDRS_SOURCE_SQL_NEBULA_H
#define ONEDRS_SOURCE_SQL_NEBULA_H
#include "SqlDB.h"
#include "SystemDB.h"
#include "ObjectXML.h"
#include "NebulaLog.h"
#include <ctime>
struct RaftManager
{
    bool leader=true,solo=false;
    unsigned long long term=7;
    bool is_leader() const{return leader;}
    bool is_solo() const{return solo;}
    unsigned long long get_term() const{return term;}
};
class Nebula
{
    SystemDB* system=nullptr;
    RaftManager raft;
    std::string realm;
public:
    static Nebula& instance(){static Nebula value;return value;}
    void bind(SqlDB* db){delete system;system=new SystemDB(db);}
    void unbind(){delete system;system=nullptr;}
    RaftManager* get_raftm(){return &raft;}
    void set_test_realm(const std::string& value){realm=value;}
    void get_configuration_attribute(const std::string& name,std::string& value) const
    {value=name=="ONE_DRS_INSTALLATION_UUID"?realm:"";}
    int select_sys_attribute(const std::string& key,std::string& value)
    {return system->select_sys_attribute(key,value);}
    int insert_sys_attribute(const std::string& key,const std::string& value,std::string& error)
    {return system->insert_sys_attribute(key,value,error);}
    int update_sys_attribute(const std::string& key,const std::string& value,std::string& error)
    {return system->update_sys_attribute(key,value,error);}
    static const char* shared_db_version(){return "isolated-source-test";}
    static const char* local_db_version(){return "isolated-source-test";}
    static const char* version(){return "isolated-source-test";}
    bool is_federation_slave() const{return false;}
};
#endif
'''

LOG = r'''
#ifndef ONEDRS_SOURCE_SQL_LOG_H
#define ONEDRS_SOURCE_SQL_LOG_H
#include <sstream>
#include <string>
#include <unistd.h>
#include <csignal>
struct Log{enum MessageType{INFO,ERROR,DDEBUG,WARNING};};
struct NebulaLog
{
    template<class T>static void log(const char*,Log::MessageType,const T&){}
    template<class T>static void error(const char*,const T&){}
};
#endif
'''

PREAMBLE = r'''
#include "OneDRSAdmission.h"
#include "OneDRSOperatorJournal.h"
#include "Nebula.h"
#include "NebulaUtil.h"
#include "Callbackable.h"
#include "ObjectXML.h"
#include "SqlDB.h"
#include <openssl/rand.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cctype>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <vector>
namespace one_drs_admission
{
namespace
{
'''


def selected(text):
    globals_ = text[text.index('constexpr const char* RECORD'):text.index('bool same_action(')]
    mutation = text[text.index('struct MutationScope::Impl'):text.index('\nnamespace\n{\nMutationScope::Impl* outer')]
    helpers = text[text.index('\nnamespace\n{\nMutationScope::Impl* outer'):
                   text.index('\nint write(SqlDB* db,')]
    bodies = [PREAMBLE, globals_, function(text, 'bool same_action('),
              function(text, 'bool cleanup_resource('),
              '\n}\n', function(text, 'void enable(SqlDB* db)'),
              mutation, helpers,
              function(text, 'int capture_start('),
              function(text, 'void invalidate('),
              function(text, 'bool legacy_admin_sql_allowed('),
              function(text, 'bool read_only_ready()'),
              function(text, 'bool read_only_snapshot_token('),
              function(text, 'bool persist_move_journal('),
              function(text, 'bool persist_operator_journal('),
              function(text, 'bool persist_custody_row('),
              function(text, 'int raw_write('),
              '\nbool test_poisoned(){return poisoned;}\n'
              'bool test_custody(int vid, long long stamp, const std::string& expected, '
              'const std::string& body, std::string& error) '
              '{ return persist_custody_row(vid, stamp, expected, body, false, error); }\n}\n']
    return '\n'.join(bodies)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, required=True)
    ap.add_argument('--reference', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--old-backend', action='store_true')
    args = ap.parse_args()
    source, reference, out = args.source.resolve(), args.reference.resolve(), args.out.resolve()
    assert not out.exists()
    assert out.parent.is_dir() and out.parent.stat().st_uid == os.geteuid()
    assert os.statvfs(out.parent).f_bavail * os.statvfs(out.parent).f_frsize >= 1024**3
    text = (source / 'src/schedm/OneDRSAdmission.cc').read_text()
    # R22-R26 deliberately changed the raw-write boundary. Extract the
    # current production bodies verbatim, not the older reference guard.
    logdb = (source / 'src/sql/LogDB.cc').read_text()
    assert 'return one_drs_admission::raw_write(this, cmd, [&]() { return _exec_wr_untracked(cmd, federated); });' in logdb
    out.mkdir(mode=0o700)
    stub = out / 'explicit-test-doubles'
    stub.mkdir(mode=0o700)
    (stub / 'Nebula.h').write_text(NEBULA)
    (stub / 'NebulaLog.h').write_text(LOG)
    generated = out / 'selected_admission.cc'
    generated.write_text(selected(text))
    journal = (reference if args.old_backend else source) / 'src/schedm/OneDRSMoveJournal.cc'
    operator_journal = source / 'src/rm/xml-rpc/OneDRSOperatorJournal.cc'
    test = Path(__file__).with_name('native_move_systemdb_test.cc')
    result = {'status': 'FAIL_SOURCE_SQL_RETAINED',
        'scope': 'REAL_SYSTEMDB_SQLITE_PRODUCTION_JOURNAL_AND_SELECTED_ADMISSION_SOURCE_ONLY',
        'old_native_backend_selected': args.old_backend,
        'native_daemon_execution': False, 'replicated_raft_credit': False,
        'provider_calls': 0, 'steps': [],
        'source_pins': {str(p): sha(p) for p in [journal, operator_journal, source / 'src/schedm/OneDRSAdmission.cc',
            source / 'include/OneDRSAdmission.h', source / 'include/OneDRSOperatorJournal.h', reference / 'src/nebula/SystemDB.cc',
            reference / 'src/sql/SqlDB.cc', reference / 'src/sql/SqliteDB.cc',
            reference / 'src/xml/ObjectXML.cc', reference / 'src/common/NebulaUtil.cc',
            source / 'src/sql/LogDB.cc', test, Path(__file__)]},
        'generated_admission_sha256': sha(generated), 'database_receipts': []}
    started = time.monotonic()

    def run(name, argv, timeout):
        beginning = time.monotonic()
        with (out / (name + '.stdout')).open('xb') as stdout, (out / (name + '.stderr')).open('xb') as stderr:
            process = subprocess.run(argv, stdout=stdout, stderr=stderr, timeout=timeout,
                                     env=dict(os.environ, LC_ALL='C', TZ='UTC'))
        step = {'name': name, 'argv': [str(x) for x in argv], 'exit_code': process.returncode,
            'duration_seconds': round(time.monotonic() - beginning, 3),
            'stdout_sha256': sha(out / (name + '.stdout')), 'stderr_sha256': sha(out / (name + '.stderr'))}
        result['steps'].append(step)
        assert process.returncode == 0, name + ' failed; exact log retained'

    try:
        flags = ['g++', '-std=c++17', '-pthread', '-DSQLITE_DB', '-DGITVERSION="source-sql-test"',
            '-O0', '-ffunction-sections', '-fdata-sections', '-I' + str(source / 'include'),
            '-I' + str(reference / 'include'), '-I' + str(reference / 'src/parsers'),
            '-I' + str(reference / 'src/rm/api'), '-I' + str(reference / 'src/rm/xml-rpc'), '-I/usr/include/libxml2']
        objects = []
        units = [('admission', generated, True), ('journal', journal, True),
                 ('operator-journal', operator_journal, True),
                 ('systemdb', reference / 'src/nebula/SystemDB.cc', True),
                 ('sqldb', reference / 'src/sql/SqlDB.cc', True),
                 ('sqlite', reference / 'src/sql/SqliteDB.cc', True),
                 ('xml', reference / 'src/xml/ObjectXML.cc', False),
                 ('util', reference / 'src/common/NebulaUtil.cc', False), ('test', test, True)]
        for name, path, doubles in units:
            obj = out / (name + '.o')
            command = flags[:]
            if doubles:
                command.insert(1, '-I' + str(stub))
            run('compile-' + name, command + ['-c', str(path), '-o', str(obj)], 45)
            objects.append(str(obj))
        binary = out / 'native-move-systemdb-test'
        run('link', ['g++', '-pthread', *objects, '-Wl,--gc-sections', '-lxml2', '-lsqlite3',
            '-lcrypto', '-lssl', '-lcrypt', '-o', str(binary)], 30)
        cases = [('first', 'main'), ('restart_unknown', 'main'), ('restart_settled', 'main'),
            ('archive', 'archive'), ('archive_restart', 'archive'), ('insert_fail', 'insert-failure'),
            ('lost_ack', 'lost-ack'), ('lost_ack_restart', 'lost-ack'),
            ('archive_fail', 'archive-failure'), ('archive_fault_restart', 'archive-failure'),
            ('archive_readback_fail', 'archive-readback'), ('archive_fault_restart', 'archive-readback'),
            ('hot_update_fail', 'hot-index-failure'), ('archive_fault_restart', 'hot-index-failure'),
            ('concurrent', 'concurrent'), ('legacy_guard', 'legacy-guard'),
            ('operator_first', 'operator'), ('operator_restart', 'operator'),
            ('operator_insert_fail', 'operator-insert'), ('operator_insert_restart', 'operator-insert'),
            ('operator_lost_ack', 'operator-lost'), ('operator_lost_ack_restart', 'operator-lost'),
            ('operator_cas', 'operator-cas'), ('operator_nonce_custody', 'operator-nonce'), ('custody_first', 'custody'),
            ('custody_restart', 'custody'), ('custody_lost_ack', 'custody-lost'),
            ('custody_lost_ack_restart', 'custody-lost'),
            ('compound_failure', 'compound-failure'),
            ('unrelated_fallback', 'unrelated-fallback'),
            ('unrelated_fallback_restart', 'unrelated-fallback'),
            ('fallback_marker_refused', 'fallback-marker-refused'),
            ('compound_invalidation', 'compound-invalidation'),
            ('compound_finish_cas', 'compound-finish-cas'),
            ('raw_plan_guard', 'raw-plan-guard'),
            ('compound_open_refused', 'compound-open-refused'),
            ('compound_open_ack', 'compound-open-ack'),
            ('compound_close_refused', 'compound-close-refused'),
            ('compound_close_ack', 'compound-close-ack'),
            ('compound_open_restart', 'compound-open-restart'),
            ('compound_boundary_restart', 'compound-open-restart')]
        for index, (mode, database) in enumerate(cases):
            path = out / (database + '.sqlite')
            run(str(index).zfill(2) + '-' + mode, [str(binary), mode, str(path)], 45)
            result['database_receipts'].append({'case': mode, 'path': str(path), 'sha256': sha(path)})
        result['status'] = 'PASS_SOURCE_SQL_SYSTEMDB_JOURNAL_NO_DAEMON_CREDIT'
    except Exception as error:
        result['error'] = str(error)
    finally:
        result['duration_seconds'] = round(time.monotonic() - started, 3)
        result['passed_checks'] = sum(p.read_text().count('\nPASS ') + int(p.read_text().startswith('PASS '))
                                      for p in out.glob('*.stdout'))
        p = out / 'result.json'
        with p.open('x') as stream:
            json.dump(result, stream, sort_keys=True, indent=2)
            stream.write('\n')
        print(json.dumps({'status': result['status'], 'path': str(p), 'sha256': sha(p),
            'passed_checks': result['passed_checks'], 'error': result.get('error')}), flush=True)
    assert result['status'].startswith('PASS_'), 'Source SQL failure retained'


if __name__ == '__main__':
    main()
