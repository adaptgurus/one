#!/usr/bin/env python3
"""Exercise the production SG update function and collections against private SQLite.

The real ObjectCollection implementation is compiled unchanged. Exact selected
SecurityGroup inline methods, VM enums and trigger_updatesg are extracted from
this checkout. Pool locking, VM objects, rule contents, driver calls and the
event queue are explicit fixtures; this is not a daemon or hypervisor test.
"""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def braced(text, marker, semicolon=False):
    if text.count(marker) != 1:
        raise ValueError("Source selector must be unique: " + marker)
    start = text.index(marker)
    begin = text.index("{", start)
    depth, index, state = 0, begin, "code"
    while index < len(text):
        char, following = text[index], text[index:index + 2]
        if state == "line":
            if char == "\n":
                state = "code"
        elif state == "comment":
            if following == "*/":
                state = "code"
                index += 1
        elif state in ('"', "'"):
            if char == "\\":
                index += 1
            elif char == state:
                state = "code"
        elif following == "//":
            state = "line"
            index += 1
        elif following == "/*":
            state = "comment"
            index += 1
        elif char in ('"', "'"):
            state = char
        elif char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                end = index + 1
                if semicolon:
                    if text[end:end + 1] != ";":
                        raise ValueError("Source declaration lacks semicolon")
                    end += 1
                return text[start:end], text.count("\n", 0, start) + 1
        index += 1
    raise ValueError("Unclosed selected source")


FIXTURE = r'''
#include "ObjectCollection.h"
#include <sqlite3.h>
#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
using namespace std;

void require(bool condition, const string& reason)
{
    if (!condition) throw runtime_error(reason);
}

struct VectorAttribute { int revision = 7; };

class VirtualMachine
{
public:
@@VM_ENUMS@@
    explicit VirtualMachine(int id, LcmState lcm, VmState state = ACTIVE)
        : id(id), state(state), lcm(lcm) {}
    int id;
    VmState state;
    LcmState lcm;
    int removes = 0, adds = 0, rule_revision = 0;
    LcmState get_lcm_state() const { return lcm; }
    VmState get_state() const { return state; }
    void remove_security_group(int) { ++removes; }
    void add_template_attribute(vector<VectorAttribute*>& rules)
    {
        ++adds;
        require(rules.size() == 1, "fixture rule producer count");
        rule_revision = rules.front()->revision;
        for (auto* rule : rules) delete rule;
        rules.clear();
    }
};

// Only the storage constructor/introspection are fixtures. All methods between
// the markers below come byte-for-byte from the production SecurityGroup.h.
class SecurityGroup
{
public:
    ObjectCollection updated{"UPDATED_VMS"}, outdated{"OUTDATED_VMS"},
                     updating{"UPDATING_VMS"}, error{"ERROR_VMS"};
@@SG_METHODS@@
};

class FixtureSecurityGroupPool
{
public:
    explicit FixtureSecurityGroupPool(const char* path)
    {
        require(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK,
                "private SQLite open");
        sql("CREATE TABLE membership(bucket TEXT NOT NULL,vmid INTEGER NOT NULL,PRIMARY KEY(bucket,vmid))");
        sql("CREATE TABLE snapshots(revision INTEGER PRIMARY KEY,total INTEGER NOT NULL,errors INTEGER NOT NULL,outdated INTEGER NOT NULL)");
    }
    ~FixtureSecurityGroupPool() { sqlite3_close(db); }
    sqlite3* db = nullptr;
    int updates = 0;
    void sql(const string& statement)
    {
        require(sqlite3_exec(db, statement.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
                "private SQLite statement");
    }
    int scalar(const string& statement) const
    {
        sqlite3_stmt* query = nullptr;
        require(sqlite3_prepare_v2(db, statement.c_str(), -1, &query, nullptr) == SQLITE_OK,
                "private SQLite scalar prepare");
        const auto result = sqlite3_step(query);
        require(result == SQLITE_ROW, "private SQLite scalar row");
        int value = sqlite3_column_int(query, 0);
        sqlite3_finalize(query);
        return value;
    }
    shared_ptr<SecurityGroup> get(int)
    {
        auto result = make_shared<SecurityGroup>();
        sqlite3_stmt* query = nullptr;
        require(sqlite3_prepare_v2(db, "SELECT bucket,vmid FROM membership ORDER BY bucket,vmid", -1, &query, nullptr) == SQLITE_OK,
                "private SQLite membership prepare");
        int rc;
        while ((rc = sqlite3_step(query)) == SQLITE_ROW)
        {
            const string bucket = reinterpret_cast<const char*>(sqlite3_column_text(query, 0));
            const int id = sqlite3_column_int(query, 1);
            if (bucket == "updated") result->updated.add(id);
            else if (bucket == "outdated") result->outdated.add(id);
            else if (bucket == "updating") result->updating.add(id);
            else if (bucket == "error") result->error.add(id);
            else throw runtime_error("unknown fixture bucket");
        }
        require(rc == SQLITE_DONE, "private SQLite membership complete");
        sqlite3_finalize(query);
        return result;
    }
    int update(SecurityGroup* group)
    {
        require(++updates < 25, "SG update loop is bounded");
        sql("BEGIN IMMEDIATE");
        sql("DELETE FROM membership");
        for (const auto& bucket : vector<pair<string, const ObjectCollection*>>{
                 {"updated", &group->updated}, {"outdated", &group->outdated},
                 {"updating", &group->updating}, {"error", &group->error}})
            for (const int id : bucket.second->get_collection())
                sql("INSERT INTO membership VALUES('" + bucket.first + "'," + to_string(id) + ")");
        sql("INSERT INTO snapshots VALUES(" + to_string(updates) + "," + to_string(group->get_vms()) +
            "," + to_string(group->error.size()) + "," + to_string(group->outdated.size()) + ")");
        sql("COMMIT");
        return 0;
    }
    void get_security_group_rules(int, int, vector<VectorAttribute*>& rules)
    {
        rules.push_back(new VectorAttribute());
    }
};

class FixtureVMPool
{
public:
    map<int, shared_ptr<VirtualMachine>> values;
    vector<int> writes;
    shared_ptr<VirtualMachine> get(int id)
    {
        auto found = values.find(id);
        return found == values.end() ? nullptr : found->second;
    }
    int update(VirtualMachine* vm) { writes.push_back(vm->id); return 0; }
};

class FixtureVMM
{
public:
    vector<int> calls;
    void updatesg(VirtualMachine* vm, int)
    {
        require(vm->rule_revision == 7, "driver fixture observes updated rule bytes");
        calls.push_back(vm->id);
    }
};

class LifeCycleManager
{
public:
    FixtureSecurityGroupPool* sgpool;
    FixtureVMPool* vmpool;
    FixtureVMM* vmm;
    void trigger(const function<void()>& callback) { callback(); }
    void trigger_updatesg(int sgid);
};

@@UPDATE_FUNCTION@@

struct Fixture
{
    explicit Fixture(const char* path) : groups(path), manager{&groups, &vms, &driver} {}
    FixtureSecurityGroupPool groups;
    FixtureVMPool vms;
    FixtureVMM driver;
    LifeCycleManager manager;
    void add(int id, VirtualMachine::LcmState state, VirtualMachine::VmState global = VirtualMachine::ACTIVE)
    {
        vms.values.emplace(id, make_shared<VirtualMachine>(id, state, global));
        auto sg = groups.get(1);
        sg->add_vm(id);
        groups.update(sg.get());
    }
    void commit(bool recover = false)
    {
        auto sg = groups.get(1);
        sg->commit(recover);
        groups.update(sg.get());
        sg.reset();
        manager.trigger_updatesg(1);
    }
    void observe(const string& name)
    {
        auto sg = groups.get(1);
        cout << "{\"observation\":\"" << name << "\",\"persisted_members\":" << sg->get_vms()
             << ",\"error_members\":" << sg->error.size() << ",\"outdated_members\":" << sg->outdated.size()
             << ",\"updating_members\":" << sg->updating.size() << ",\"updated_members\":" << sg->updated.size()
             << ",\"vm_writes\":" << vms.writes.size() << ",\"driver_calls\":" << driver.calls.size()
             << ",\"sqlite_snapshots\":" << groups.scalar("SELECT COUNT(*) FROM snapshots") << "}" << endl;
    }
    void retained_error(int id)
    {
        auto sg = groups.get(1);
        require(sg->get_vms() == 1 && sg->error.contains(id), "VM membership must persist in SG error queue");
        require(sg->outdated.size() == 0 && sg->updated.size() == 0 && sg->updating.size() == 0,
                "error queue must be exclusive");
        require(vms.writes.empty() && driver.calls.empty() && vms.values.at(id)->adds == 0,
                "pending or migrating VM must not receive rules or driver action");
    }
};

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    const string name = argv[1];
    try
    {
        Fixture fixture(argv[2]);
        if (name == "pending-retained" || name == "pending-retry-running" || name == "pending-retry-pending")
        {
            fixture.add(12, VirtualMachine::CHECKED_MIGRATE_PENDING);
            fixture.commit();
            fixture.observe(name + "-first");
            require(fixture.groups.scalar("SELECT COUNT(*) FROM snapshots WHERE total=0 AND outdated=0") > 0,
                    "actual outdated.pop removal must have been persisted before classification");
            fixture.retained_error(12);
            if (name == "pending-retry-running")
            {
                fixture.vms.values.at(12)->lcm = VirtualMachine::RUNNING;
                fixture.commit(true);
                fixture.observe(name + "-retry");
                auto group = fixture.groups.get(1);
                require(group->get_vms() == 1 && group->updating.contains(12) && group->error.size() == 0,
                        "explicit retry must preserve membership in updating queue");
                require(fixture.vms.writes == vector<int>{12} && fixture.driver.calls == vector<int>{12},
                        "stable explicit retry must publish and dispatch once");
            }
            else if (name == "pending-retry-pending")
            {
                fixture.commit(true);
                fixture.observe(name + "-retry");
                fixture.retained_error(12);
            }
        }
        else if (name == "migrate-retained")
        {
            fixture.add(12, VirtualMachine::MIGRATE);
            fixture.commit();
            fixture.observe(name);
            fixture.retained_error(12);
        }
        else if (name == "running-update" || name == "prolog-template" || name == "poweroff-template")
        {
            fixture.add(12, name == "prolog-template" ? VirtualMachine::PROLOG : VirtualMachine::RUNNING,
                        name == "poweroff-template" ? VirtualMachine::POWEROFF : VirtualMachine::ACTIVE);
            fixture.commit();
            fixture.observe(name);
            auto group = fixture.groups.get(1);
            require(group->get_vms() == 1 && group->outdated.size() == 0 && group->error.size() == 0,
                    "ordinary rule update membership remains tracked");
            require(fixture.vms.writes == vector<int>{12} && fixture.vms.values.at(12)->adds == 1 &&
                    fixture.vms.values.at(12)->removes == 1, "ordinary template replacement once");
            if (name == "running-update")
                require(group->updating.contains(12) && fixture.driver.calls == vector<int>{12},
                        "running rule update keeps existing driver path");
            else
                require(group->updated.contains(12) && fixture.driver.calls.empty(),
                        "nonrunning rule update keeps template-only path");
        }
        else if (name == "mixed-queue")
        {
            fixture.add(12, VirtualMachine::CHECKED_MIGRATE_PENDING);
            fixture.add(13, VirtualMachine::MIGRATE);
            fixture.add(14, VirtualMachine::RUNNING);
            fixture.commit();
            fixture.observe(name);
            auto group = fixture.groups.get(1);
            require(group->get_vms() == 3 && group->error.contains(12) && group->error.contains(13) &&
                    group->updating.contains(14), "mixed queue must retain every VM in its correct state");
            require(fixture.vms.writes == vector<int>{14} && fixture.driver.calls == vector<int>{14},
                    "mixed queue must update only its stable VM");
        }
        else throw runtime_error("unknown selected fixture case");
        cout << "{\"case\":\"" << name << "\",\"state\":\"PASS\"}" << endl;
        return 0;
    }
    catch (const exception& error)
    {
        cerr << "case=" << name << " assertion=" << error.what() << endl;
        return 1;
    }
}
'''


class CheckedPendingSecurityGroupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        retained = os.environ.get("ONEDRS_SG_TEST_ARTIFACT_DIR")
        cls.temporary = None
        if retained:
            cls.directory = Path(retained)
            if not cls.directory.is_absolute():
                raise ValueError("Private artifact directory must be absolute")
            cls.directory.mkdir(mode=0o700, exist_ok=False)
        else:
            cls.temporary = tempfile.TemporaryDirectory(prefix="onedrs-sg-source-")
            cls.directory = Path(cls.temporary.name)
        texts = {name: (ROOT / name).read_text() for name in [
            "include/VirtualMachine.h", "include/SecurityGroup.h", "src/lcm/LifeCycleActions.cc"]}
        selections = []

        def selected(name, marker, semicolon=False):
            value, line = braced(texts[name], marker, semicolon)
            selections.append({"path": name, "marker": marker, "start_line": line,
                               "bytes": len(value.encode()), "sha256": hashlib.sha256(value.encode()).hexdigest()})
            return '#line %d "%s"\n%s\n' % (line, name, value)

        enums = "\n".join(selected("include/VirtualMachine.h", "enum " + name, True)
                            for name in ("VmState", "LcmState"))
        methods = "\n".join(selected("include/SecurityGroup.h", marker) for marker in (
            "int add_vm(int vm_id)", "int get_vms() const", "void commit(bool recover)",
            "int get_outdated(int& id)", "int add_updating(int id)", "int add_error(int id)"))
        function = selected("src/lcm/LifeCycleActions.cc", "void LifeCycleManager::trigger_updatesg(int sgid)")
        generated = FIXTURE.replace("@@VM_ENUMS@@", enums).replace("@@SG_METHODS@@", methods).replace("@@UPDATE_FUNCTION@@", function)
        cls.fixture = cls.directory / "fixture.cc"
        cls.fixture.write_text(generated)
        cls.binary = cls.directory / "fixture"
        command = ["/usr/bin/g++", "-std=c++17", "-O0", "-g", "-ffunction-sections", "-fdata-sections",
                   "-I" + str(ROOT / "include"), "-I/usr/include/libxml2", str(cls.fixture),
                   str(ROOT / "src/pool/ObjectCollection.cc"), "-Wl,--gc-sections", "-lsqlite3", "-o", str(cls.binary)]
        inputs = ["include/VirtualMachine.h", "include/SecurityGroup.h", "include/ObjectCollection.h",
                  "include/ObjectXML.h", "src/pool/ObjectCollection.cc", "src/lcm/LifeCycleActions.cc",
                  "tools/onedrs_qualification/test_sg_checked_pending.py"]
        receipt = {"compiled_command": command, "source_sha256": {
            name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in inputs},
            "selected_source": selections, "generated_fixture_sha256": hashlib.sha256(generated.encode()).hexdigest(),
            "scope": "Actual selected production SG function/inline methods plus unchanged ObjectCollection.cc; explicit pool/VM/driver/queue fixtures with real private SQLite persistence."}
        (cls.directory / "source-inputs.json").write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")
        built = subprocess.run(command, capture_output=True, timeout=60)
        (cls.directory / "compile.stdout").write_bytes(built.stdout)
        (cls.directory / "compile.stderr").write_bytes(built.stderr)
        if built.returncode:
            raise RuntimeError("Private fixture compile failed: " + built.stderr.decode(errors="replace"))

    @classmethod
    def tearDownClass(cls):
        if cls.temporary:
            cls.temporary.cleanup()

    def run_case(self, name):
        database = self.directory / (name + ".sqlite")
        self.assertFalse(database.exists())
        result = subprocess.run([str(self.binary), name, str(database)], capture_output=True, timeout=5)
        (self.directory / (name + ".stdout")).write_bytes(result.stdout)
        (self.directory / (name + ".stderr")).write_bytes(result.stderr)
        print(result.stdout.decode(), end="", flush=True)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        events = [json.loads(line) for line in result.stdout.decode().splitlines()]
        self.assertEqual(events[-1], {"case": name, "state": "PASS"})

    def test_checked_pending_retains_error_membership(self):
        self.run_case("pending-retained")

    def test_checked_pending_explicit_retry_after_running(self):
        self.run_case("pending-retry-running")

    def test_checked_pending_retry_stays_tracked_while_pending(self):
        self.run_case("pending-retry-pending")

    def test_existing_migrate_error_membership(self):
        self.run_case("migrate-retained")

    def test_running_rule_update_dispatches_once(self):
        self.run_case("running-update")

    def test_prolog_rule_update_is_template_only(self):
        self.run_case("prolog-template")

    def test_poweroff_rule_update_is_template_only(self):
        self.run_case("poweroff-template")

    def test_mixed_queue_retains_every_vm(self):
        self.run_case("mixed-queue")


if __name__ == "__main__":
    unittest.main(verbosity=2)
