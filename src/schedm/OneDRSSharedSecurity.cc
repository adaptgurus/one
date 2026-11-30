#include "OneDRSSharedSecurity.h"
#include "OneDRSFenceProof.h"
#include "OneDRSFencedRecovery.h"
#include "OneDRSAdmission.h"
#include "OneDRSNativeContext.h"
#include "NativeDriverRequest.h"
#include "LifeCycleManager.h"
#include "DispatchManager.h"
#include "RaftManager.h"
#include "Nebula.h"
#include "HostPool.h"
#include "VirtualMachinePool.h"
#include "VirtualMachine.h"
#include "Quotas.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdint>
#include <climits>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace one_drs_shared_security
{
namespace
{
using JSON = nlohmann::json;
namespace wire = one_drs_fence_proof;
constexpr std::size_t MAX_CATALOG = 16 * 1024 * 1024;
constexpr std::size_t MAX_RECORD = 2 * 1024 * 1024;
constexpr std::size_t MAX_ATTEMPTS = 4096;
std::once_flag config_once;
JSON catalog;
std::string catalog_sha, config_error;
bool enabled = false;

void require(bool value, const char* error)
{ if (!value) throw std::runtime_error(error); }

void require(bool value, const std::string& error)
{ if (!value) throw std::runtime_error(error); }

bool keys(const JSON& j, std::initializer_list<const char*> names)
{
    if (!j.is_object() || j.size() != names.size()) return false;
    for (const auto n : names) if (!j.contains(n)) return false;
    return true;
}

std::string text(const JSON& j, const char* name)
{ return j.at(name).get<std::string>(); }

std::int64_t number(const JSON& j, const char* name, std::int64_t minimum = 0)
{
    const auto& v = j.at(name);
    require(v.is_number_integer() && !v.is_number_float(), "Integer field required");
    require(!v.is_number_unsigned() || v.get<std::uint64_t>() <= INT64_MAX,
            "Integer exceeds native range");
    const auto n = v.get<std::int64_t>();
    require(n >= minimum, "Integer below allowed range");
    return n;
}

std::string attempt_identity(const JSON& a)
{
    const auto driver = text(a, "driver_token");
    return driver.empty() ? text(a, "placement_id") : driver;
}

int identifier(const JSON& j, const char* name)
{
    const auto n = number(j, name);
    require(n <= INT32_MAX, "Native identifier exceeds range");
    return static_cast<int>(n);
}

JSON exact_json(std::string raw, std::size_t limit)
{
    require(!raw.empty() && raw.size() <= limit, "Bounded canonical JSON required");
    if (raw.back() == '\n') raw.pop_back();
    // Canonical reserialization rejects duplicate keys and alternate numbers.
    // ASCII-only wire strings keep canonical encoding equal on all consumers.
    for (const auto c : raw)
        require(static_cast<unsigned char>(c) >= 32 && static_cast<unsigned char>(c) <= 126,
                "Canonical ASCII JSON required");
    const auto j = JSON::parse(raw);
    require(j.dump() == raw, "Noncanonical or duplicate JSON field");
    return j;
}

struct FD
{
    int fd;
    explicit FD(int value): fd(value) {}
    ~FD() { if (fd >= 0) close(fd); }
};

std::string protected_file(const std::string& path)
{
    require(!path.empty() && path.front() == '/' && path.back() != '/' && path.size() <= 4096,
            "Absolute protected catalog path required");
    FD dir(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    require(dir.fd >= 0, "Cannot open catalog root");
    std::size_t start = 1;
    while (start < path.size())
    {
        const auto end = path.find('/', start);
        const bool last = end == std::string::npos;
        const auto component = path.substr(start, last ? end : end - start);
        require(!component.empty() && component != "." && component != "..", "Unsafe catalog component");
        FD next(openat(dir.fd, component.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW |
                      O_NONBLOCK | (last ? 0 : O_DIRECTORY)));
        struct stat before{}, after{};
        require(next.fd >= 0 && fstat(next.fd, &before) == 0 && before.st_uid == 0 &&
                !(before.st_mode & 0022), "Catalog custody is not root protected");
        if (last)
        {
            require(S_ISREG(before.st_mode) && before.st_nlink == 1 && before.st_size > 0 &&
                    before.st_size <= static_cast<off_t>(MAX_CATALOG), "Invalid catalog file");
            std::string raw(static_cast<std::size_t>(before.st_size), '\0');
            std::size_t n = 0;
            while (n < raw.size())
            {
                const auto count = read(next.fd, &raw[n], raw.size() - n);
                require(count > 0, "Short catalog read");
                n += static_cast<std::size_t>(count);
            }
            char extra;
            require(read(next.fd, &extra, 1) == 0 && fstat(next.fd, &after) == 0 &&
                    before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
                    before.st_size == after.st_size && before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
                    before.st_mtim.tv_nsec == after.st_mtim.tv_nsec, "Catalog changed during read");
            return raw;
        }
        close(dir.fd); dir.fd = next.fd; next.fd = -1; start = end + 1;
    }
    throw std::runtime_error("Catalog file is absent");
}

void configured()
{
    std::call_once(config_once, [] {
        try
        {
            std::string path, pin;
            auto& nd = Nebula::instance();
            nd.get_configuration_attribute("ONE_DRS_SHARED_SECURITY_CONFIG", path);
            nd.get_configuration_attribute("ONE_DRS_SHARED_SECURITY_CONFIG_SHA256", pin);
            if (path.empty() && pin.empty()) return;
            enabled = true;
            require(wire::hex64(pin), "Shared security catalog SHA256 pin is missing");
            const auto raw = protected_file(path);
            require(wire::sha256(raw) == pin, "Shared security catalog SHA256 differs");
            auto value = exact_json(raw, MAX_CATALOG);
            require(keys(value, {"schema", "fence_configuration_sha256", "valid_until", "hosts", "vms"}) &&
                    text(value, "schema") == "onedrs.shared-security-catalog/v1" &&
                    wire::hex64(text(value, "fence_configuration_sha256")) &&
                    number(value, "valid_until", 1) > 0 && value["hosts"].is_array() &&
                    !value["hosts"].empty() && value["hosts"].size() <= 1024 &&
                    value["vms"].is_array() && value["vms"].size() <= 4096, "Invalid shared security catalog");
            std::set<int> ids, uids;
            std::set<std::string> uuids, incarnations;
            int previous = -1;
            for (const auto& host : value["hosts"])
            {
                require(keys(host, {"id", "uuid", "incarnation", "agent_uid", "runtime"}) &&
                        identifier(host, "id") > previous && identifier(host, "agent_uid") > 0 &&
                        wire::uuid(text(host, "uuid")) && wire::hex64(text(host, "incarnation")) &&
                        host["runtime"].is_object(), "Invalid shared security host binding");
                previous = identifier(host, "id");
                require(ids.insert(previous).second && uids.insert(identifier(host, "agent_uid")).second &&
                        uuids.insert(text(host, "uuid")).second && incarnations.insert(text(host, "incarnation")).second,
                        "Shared security host identities must be unique");
            }
            previous = -1;
            std::set<std::string> guest_uuids, generations, enrollments;
            struct CustodyPath { bool directory, readonly; };
            std::map<std::string, CustodyPath> paths;
            const auto add_path = [&paths](const std::string& path, bool directory, bool readonly) {
                static const std::regex absolute("/[A-Za-z0-9_./:+-]+");
                require(path.size() <= 4096 && std::regex_match(path, absolute) && path.back() != '/' &&
                        path.find("//") == std::string::npos && path.find("/./") == std::string::npos &&
                        path.find("/../") == std::string::npos && path.substr(path.find_last_of('/') + 1) != "." &&
                        path.substr(path.find_last_of('/') + 1) != "..", "Invalid shared-state custody path");
                const auto same = paths.find(path);
                require(same == paths.end() || (readonly && same->second.readonly), "Shared-state writable file is duplicated");
                for (auto slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1))
                {
                    const auto parent = paths.find(path.substr(0, slash));
                    require(parent == paths.end() || !parent->second.directory, "Shared-state path is inside another TPM directory");
                }
                if (directory)
                {
                    const auto child = paths.lower_bound(path + '/');
                    require(child == paths.end() || child->first.compare(0, path.size() + 1, path + '/') != 0,
                            "Shared-state TPM directory contains another custody path");
                }
                paths.emplace(path, CustodyPath{directory, readonly});
            };
            for (const auto& vm : value["vms"])
            {
                require(keys(vm, {"vm_id", "vm_stime", "uid", "gid", "vm_material_sha256", "uuid",
                        "datastore_id", "source_host_id", "source_history_sequence", "enrollment_id",
                        "state_generation", "host_ids", "domain_base64", "domain_sha256", "state"}) &&
                        identifier(vm, "vm_id") > previous && number(vm, "vm_stime", 1) > 0 &&
                        wire::hex64(text(vm, "vm_material_sha256")) && wire::uuid(text(vm, "uuid")) &&
                        wire::hex64(text(vm, "enrollment_id")) && wire::hex64(text(vm, "state_generation")) &&
                        wire::hex64(text(vm, "domain_sha256")) && vm["state"].is_object() &&
                        vm["host_ids"].is_array() && !vm["host_ids"].empty() && vm["host_ids"].size() <= 1024,
                        "Invalid shared security VM binding");
                previous = identifier(vm, "vm_id");
                identifier(vm, "uid"); identifier(vm, "gid"); identifier(vm, "datastore_id");
                identifier(vm, "source_history_sequence");
                require(ids.count(identifier(vm, "source_host_id")) && guest_uuids.insert(text(vm, "uuid")).second &&
                        generations.insert(text(vm, "state_generation")).second &&
                        enrollments.insert(text(vm, "enrollment_id")).second, "Duplicate guest custody identity");
                int old = -1;
                for (const auto& id : vm["host_ids"])
                {
                    require(id.is_number_integer() && id >= 0 && id <= INT32_MAX && id.get<int>() > old &&
                            ids.count(id.get<int>()), "VM target host scope is not exact and ordered");
                    old = id.get<int>();
                }
                require(std::find(vm["host_ids"].begin(), vm["host_ids"].end(), vm["source_host_id"]) != vm["host_ids"].end(),
                        "Initial source is outside the qualified target scope");
                std::string domain;
                require(wire::unbase64(text(vm, "domain_base64"), domain) && !domain.empty() && domain.size() <= 1024 * 1024 &&
                        wire::sha256(domain) == text(vm, "domain_sha256"), "Invalid enrolled domain bytes");
                const auto& state = vm.at("state");
                require(keys(state, {"nvram", "tpm", "disks", "secrets", "guest_assets", "source_domain_sha256",
                                    "source_observation_path", "source_observation_sha256"}) &&
                        state["disks"].is_array() && !state["disks"].empty() && state["disks"].size() <= 128 &&
                        state["guest_assets"].is_object() && !state["guest_assets"].empty() && state["guest_assets"].size() <= 1024,
                        "Shared-state generation lacks its complete disk and security-state graph");
                for (const auto key : {"path", "source_path"})
                {
                    add_path(text(state.at("nvram"), key), false, false);
                    add_path(text(state.at("tpm"), key), true, false);
                }
                for (const auto& disk : state["disks"])
                {
                    require(disk.at("readonly").is_boolean(), "Disk read-only identity is not explicit");
                    add_path(text(disk, "path"), false, disk["readonly"].get<bool>());
                }
                for (const auto& h : value["hosts"])
                {
                    if (std::find(vm["host_ids"].begin(), vm["host_ids"].end(), h["id"]) == vm["host_ids"].end()) continue;
                    const auto& assets = h.at("runtime").at("assets");
                    for (auto it = state["guest_assets"].begin(); it != state["guest_assets"].end(); ++it)
                        require(it.value().is_string() && wire::hex64(it.value().get<std::string>()) &&
                                assets.contains(it.key()) && assets[it.key()] == it.value(),
                                "Qualified target changes the captured guest firmware or emulator assets");
                }
            }
            catalog = std::move(value); catalog_sha = pin;
        }
        catch (const std::exception& e) { config_error = e.what(); }
    });
    require(!enabled || !catalog_sha.empty(), config_error);
}

const JSON* host_profile(int hid)
{
    for (const auto& h : catalog.at("hosts")) if (identifier(h, "id") == hid) return &h;
    return nullptr;
}

const JSON* vm_profile(int vid)
{
    if (!enabled) return nullptr;
    for (const auto& v : catalog.at("vms")) if (identifier(v, "vm_id") == vid) return &v;
    return nullptr;
}

std::string record_key(const VirtualMachine& vm)
{ return "ONE_DRS_SHARED_SECURITY_V1_" + std::to_string(vm.get_oid()) + '_' + std::to_string(vm.get_stime()); }

std::string material(const VirtualMachine& vm)
{
    std::string body;
    auto hardware = vm.clone_template();
    // These native placement/accounting fields do not change the enrolled
    // guest hardware. Their own native admission/material checks still apply.
    for (const auto name : {"VMGROUP", "SCHED_REQUIREMENTS", "SCHED_DS_REQUIREMENTS", "SCHED_RANK", "SCHED_DS_RANK",
                            "AUTOMATIC_REQUIREMENTS", "AUTOMATIC_DS_REQUIREMENTS", "AUTOMATIC_NIC_REQUIREMENTS"})
        hardware->erase(name);
    hardware->to_xml(body);
    return wire::sha256(std::to_string(vm.get_oid()) + ':' + std::to_string(vm.get_stime()) + ':' +
                        std::to_string(vm.get_uid()) + ':' + std::to_string(vm.get_gid()) + ':' + body);
}

JSON request_identity(const NativeDriverRequestState& request)
{
    return {{"token", request.token}, {"owner", request.owner}, {"operation", request.operation},
        {"result", request.result}, {"state", request.state}, {"lcm_state", request.lcm_state}};
}

std::string poweroff_identity(const JSON& record, JSON closure)
{
    closure.erase("identity_sha256");
    closure["vm_id"] = record.at("vm_id"); closure["vm_stime"] = record.at("vm_stime");
    closure["profile_sha256"] = record.at("profile_sha256");
    return wire::sha256(closure.dump());
}

JSON load(const VirtualMachine& vm)
{
    std::string raw;
    require(Nebula::instance().select_sys_attribute(record_key(vm), raw) == 0,
            "Native shared security custody cannot be read");
    if (raw.empty()) return nullptr;
    auto j = exact_json(raw, MAX_RECORD);
    auto record_shape = j;
    record_shape.erase("poweroff_closure");
    record_shape.erase("poweroff_accounting");
    require(keys(record_shape, {"schema", "vm_id", "vm_stime", "profile_sha256", "enrollment_id", "state_generation",
                    "enrollment_evidence_sha256", "enrollment_boot_id", "attempts"}) &&
            text(j, "schema") == "onedrs.shared-security-record/v1" && identifier(j, "vm_id") == vm.get_oid() &&
            number(j, "vm_stime", 1) == vm.get_stime() && wire::hex64(text(j, "profile_sha256")) &&
            wire::hex64(text(j, "enrollment_id")) && wire::hex64(text(j, "state_generation")) &&
            wire::hex64(text(j, "enrollment_evidence_sha256")) && wire::uuid(text(j, "enrollment_boot_id")) &&
            j["attempts"].is_array() && j["attempts"].size() <= MAX_ATTEMPTS, "Invalid native custody record");
    std::set<std::string> tokens;
    int sequence = -1;
    for (const auto& a : j["attempts"])
    {
        auto shape = a;
        shape.erase("placement_id");
        shape.erase("closure_source");
        require(keys(shape, {"host_id", "host_boot_id", "history_sequence", "history_stime", "current_sequence",
                        "current_history_stime", "driver_token", "phase", "runtime_sha256", "guard_tokens", "guard_complete",
                        "observed_at", "closure_sha256"}) &&
                identifier(a, "history_sequence") >= sequence && identifier(a, "current_sequence") >= identifier(a, "history_sequence") &&
                (wire::uuid(text(a, "host_boot_id")) ||
                 (text(a, "phase") == "RESERVED" && text(a, "host_boot_id").empty())) &&
                ((wire::hex64(text(a, "driver_token")) && !a.contains("placement_id")) ||
                 (text(a, "driver_token").empty() && a.contains("placement_id") && wire::hex64(text(a, "placement_id")) &&
                  (text(a, "phase") == "FENCED" || text(a, "phase") == "EXCLUDED" ||
                   (text(a, "phase") == "STOPPED" && a.value("closure_source", "") == "PHYSICAL")) &&
                  wire::hex64(text(a, "closure_sha256")) && text(a, "runtime_sha256").empty() && a["guard_complete"] == false)) &&
                tokens.insert(attempt_identity(a)).second &&
                (text(a, "phase") == "RESERVED" || text(a, "phase") == "STARTING" || text(a, "phase") == "RUNNING" ||
                 text(a, "phase") == "STOPPED" || text(a, "phase") == "EXCLUDED" || text(a, "phase") == "FENCED") &&
                (text(a, "runtime_sha256").empty() || wire::hex64(text(a, "runtime_sha256"))) &&
                number(a, "observed_at") >= 0 &&
                (text(a, "closure_sha256").empty() || wire::hex64(text(a, "closure_sha256"))) &&
                ((text(a, "phase") != "STOPPED" && text(a, "phase") != "FENCED") || wire::hex64(text(a, "closure_sha256"))) &&
                a["guard_complete"].is_boolean() &&
                (text(a, "phase") != "RUNNING" || (wire::hex64(text(a, "runtime_sha256")) && a["guard_complete"] == true)) &&
                a["guard_tokens"].is_array() && a["guard_tokens"].size() <= MAX_ATTEMPTS,
                "Invalid native writer attempt lineage");
        require(!a.contains("closure_source") ||
                (text(a, "phase") == "STOPPED" && text(a, "closure_source") == "PHYSICAL"),
                "Physical writer closure has an invalid phase");
        sequence = identifier(a, "history_sequence"); identifier(a, "host_id"); number(a, "history_stime", 1);
        number(a, "current_history_stime", 1);
        std::set<std::string> guards;
        for (const auto& guard : a["guard_tokens"])
            require(guard.is_string() && tokens.count(guard.get<std::string>()) && guard != attempt_identity(a) &&
                    guards.insert(guard.get<std::string>()).second, "Writer guard does not name an earlier original attempt");
    }
    if (j.contains("poweroff_closure"))
    {
        const auto& c = j["poweroff_closure"];
        require(keys(c, {"schema", "host_id", "history_sequence", "history_stime", "action", "writer_id", "request", "plan",
                         "closed_at", "evidence", "identity_sha256"}) &&
                text(c, "schema") == "onedrs.physical-poweroff/v1" && !j["attempts"].empty() &&
                text(c, "writer_id") == attempt_identity(j["attempts"].back()) &&
                (number(c, "action") == VMActions::POWEROFF_ACTION || number(c, "action") == VMActions::POWEROFF_HARD_ACTION ||
                 number(c, "action") == VMActions::MONITOR_ACTION) &&
                wire::hex64(text(c, "identity_sha256")) && text(c, "identity_sha256") == poweroff_identity(j, c) &&
                c["evidence"].is_array() && !c["evidence"].empty() && c["evidence"].size() <= MAX_ATTEMPTS,
                "Invalid durable physical power-off closure");
        identifier(c, "host_id"); identifier(c, "history_sequence");
        number(c, "history_stime", 1); number(c, "closed_at", 1);
        const auto& request = c.at("request");
        require(keys(request, {"token", "owner", "operation", "result", "state", "lcm_state"}) &&
                ((wire::hex64(text(request, "token")) && wire::hex64(text(request, "owner")) &&
                  (text(request, "operation") == "DEPLOY" || text(request, "operation") == "SHUTDOWN" || text(request, "operation") == "CANCEL")) ||
                 (text(request, "token").empty() && text(request, "owner").empty() && text(request, "operation").empty())) &&
                (text(request, "result").empty() || text(request, "result") == "SUCCESS" || text(request, "result") == "FAILURE"),
                "Physical closure lost its original lifecycle request");
        number(request, "state", -1); number(request, "lcm_state", -1);
        const auto& plan = c.at("plan");
        require(keys(plan, {"id", "action_id", "generation"}) && number(plan, "id", -2) <= INT32_MAX &&
                number(plan, "action_id", -1) <= INT32_MAX &&
                (text(plan, "generation").empty() || wire::hex64(text(plan, "generation"))),
                "Physical closure lost its original native plan identity");
        std::map<std::string, std::string> closed;
        for (const auto& a : j["attempts"])
            if (a.value("closure_source", "") == "PHYSICAL") closed[attempt_identity(a)] = text(a, "closure_sha256");
        std::set<std::string> evidence;
        for (const auto& e : c["evidence"])
            require(keys(e, {"writer_id", "claim_sha256"}) && wire::hex64(text(e, "claim_sha256")) &&
                    closed.count(text(e, "writer_id")) && closed.at(text(e, "writer_id")) == text(e, "claim_sha256") &&
                    evidence.insert(text(e, "writer_id")).second, "Physical closure evidence differs from original writer custody");
        require(evidence.count(text(c, "writer_id")), "Physical power-off closure omits its current writer");
    }
    if (j.contains("poweroff_accounting"))
    {
        const auto& a = j.at("poweroff_accounting");
        require(j.contains("poweroff_closure") &&
                keys(a, {"schema", "identity", "uid", "gid", "quota_sha256", "phase"}) &&
                text(a, "schema") == "onedrs.poweroff-accounting/v1" &&
                text(a, "identity") == text(j.at("poweroff_closure"), "identity_sha256") &&
                identifier(a, "uid") == vm.get_uid() && identifier(a, "gid") == vm.get_gid() &&
                wire::hex64(text(a, "quota_sha256")) &&
                (text(a, "phase") == "INTENT" || text(a, "phase") == "QUOTAS_APPLIED" ||
                 text(a, "phase") == "VM_PUBLISHED" || text(a, "phase") == "PLAN_RECONCILED" ||
                 text(a, "phase") == "COMPLETE"),
                "Invalid native physical power-off accounting record");
    }
    return j;
}

const JSON* profile(const VirtualMachine& vm, JSON& record)
{
    configured(); record = load(vm);
    const auto p = vm_profile(vm.get_oid());
    require(p || record.is_null(), "Enrolled VM cannot discard its protected catalog");
    if (!p) return nullptr;
    require(number(*p, "vm_stime", 1) == vm.get_stime() && identifier(*p, "uid") == vm.get_uid() &&
            identifier(*p, "gid") == vm.get_gid() && text(*p, "vm_material_sha256") == material(vm),
            "Enrolled VM identity or immutable native hardware material changed");
    const auto os = vm.get_template_attribute("OS");
    require(os && os->vector_value("UUID") == text(*p, "uuid"), "Native VM UUID differs from enrollment");
    for (const auto field : {"TPM_STATE", "LAYERSENTRY_SECURITY_STATE_VERSION"})
    {
        std::string v; vm.get_user_template_attribute(field, v);
        require(v.empty(), "Shared current state cannot consume backup restore metadata");
    }
    if (!record.is_null())
        require(text(record, "profile_sha256") == wire::sha256(p->dump()) &&
                text(record, "enrollment_id") == text(*p, "enrollment_id") &&
                text(record, "state_generation") == text(*p, "state_generation"),
                "Protected catalog cannot replace an existing current-state generation");
    return p;
}

void fresh_profile()
{
    require(std::time(nullptr) > 0 && number(catalog, "valid_until", 1) > std::time(nullptr),
            "Shared security runtime qualification expired");
    std::string pin, error;
    require(one_drs_fenced_recovery::configuration_identity(pin, error) &&
            pin == text(catalog, "fence_configuration_sha256"), "Shared custody fence authority changed");
}

void native_host(int hid, const JSON& p, bool target)
{
    const auto hp = host_profile(hid);
    require(hp && std::find(p.at("host_ids").begin(), p.at("host_ids").end(), hid) != p.at("host_ids").end(),
            "Host is outside the shared-state target qualification");
    const auto h = Nebula::instance().get_hpool()->get_ro(hid);
    require(h && h->get_vmm_mad() == "kvm" && h->get_fence_incarnation() == text(*hp, "incarnation"),
            "Native shared-state host incarnation or driver changed");
    std::string error;
    require(one_drs_fenced_recovery::configured_host_identity(hid, text(*hp, "uuid"), text(*hp, "incarnation"), error), error);
    // An excluded source retains its original runtime identity as historical
    // custody. Only an available/executing host needs a current runtime grant;
    // requiring a powered-off ancestor to renew would strand valid survivors.
    if (target || h->get_state() == Host::MONITORED)
        require(number(hp->at("runtime"), "qualified_until", 1) > std::time(nullptr),
                "Host shared-state runtime qualification expired");
    if (target) require(h->get_state() == Host::MONITORED, "Shared-state target is not MONITORED");
}

std::set<std::string> required_writers(const JSON& record)
{
    std::set<std::string> guarded;
    // A failed start does not discharge its own predecessor barriers. Keep
    // those original writers in the next transfer until a target has actually
    // reached the observed RUNNING boundary. Iteration follows a bounded DAG.
    for (auto it = record.at("attempts").rbegin(); it != record.at("attempts").rend(); ++it)
    {
        const auto& a = *it;
        if ((text(a, "phase") != "EXCLUDED" || guarded.count(attempt_identity(a))) && a["guard_complete"] == false)
            for (const auto& g : a["guard_tokens"]) guarded.insert(g.get<std::string>());
    }
    std::set<std::string> required;
    for (const auto& a : record.at("attempts"))
    {
        const auto phase = text(a, "phase");
        if (phase != "STOPPED" && (phase != "EXCLUDED" || guarded.count(attempt_identity(a))))
            required.insert(attempt_identity(a));
    }
    return required;
}

std::int64_t excluded_writers(const JSON& record, int target, const std::string& token)
{
    auto until = number(catalog, "valid_until", 1);
    std::map<int, std::string> required;
    const auto tokens = required_writers(record);
    for (const auto& a : record.at("attempts"))
    {
        if (!tokens.count(attempt_identity(a)) || attempt_identity(a) == token) continue;
        const int hid = identifier(a, "host_id");
        require(hid != target, "An unresolved earlier writer on this target needs explicit stopped reconciliation");
        const auto boot = text(a, "host_boot_id");
        require(!required.count(hid) || required[hid] == boot, "Prior writer boot identities are ambiguous");
        required[hid] = boot;
    }
    for (const auto& entry : required)
    {
        std::int64_t expires = 0; std::string error;
        require(one_drs_fenced_recovery::physical_hold(entry.first, entry.second, target, expires, error), error);
        until = std::min(until, expires);
    }
    return until;
}

void current_boot(const VirtualMachine& vm, const JSON& p, int hid, const JSON& in)
{
    require(vm.hasHistory() && vm.get_hid() == hid && vm.get_ds_id() == identifier(p, "datastore_id") &&
            vm.get_state() == VirtualMachine::ACTIVE && vm.is_history_open() && vm.get_history_stime() > 0 &&
            !vm.cleanup_pending() && !vm.capacity_admission_pending() && vm.driver_request_pending() &&
            vm.driver_request().operation == "DEPLOY" && vm.driver_request().owner == one_drs_driver::instance() &&
            vm.driver_request().token == text(in, "driver_token") &&
            vm.history_sequence() == identifier(in, "history_sequence"),
            "Boot does not name the original current native DEPLOY request");
    switch (vm.get_lcm_state())
    {
        case VirtualMachine::BOOT: case VirtualMachine::BOOT_POWEROFF:
        case VirtualMachine::BOOT_UNKNOWN: case VirtualMachine::BOOT_STOPPED:
        case VirtualMachine::BOOT_UNDEPLOY: case VirtualMachine::BOOT_MIGRATE: break;
        default: throw std::runtime_error("Native state cannot start shared current state");
    }
    one_drs_admission::LifecycleContext admission(vm, one_drs_admission::Transition::DISPATCH);
    require(admission.valid(), admission.error());
    if (admission.protected_action())
    {
        std::string error;
        require(admission.next_dispatch(error), error);
    }
}

JSON status(const VirtualMachine& vm, const JSON* p, const JSON& record, std::int64_t expires = 0)
{
    return {{"schema", "onedrs.shared-security-status/v1"}, {"catalog_sha256", catalog_sha},
        {"vm_id", vm.get_oid()}, {"vm_stime", vm.get_stime()}, {"uid", vm.get_uid()}, {"gid", vm.get_gid()},
        {"vm_material_sha256", material(vm)}, {"host_id", vm.hasHistory() ? vm.get_hid() : -1},
        {"history_sequence", vm.history_sequence()}, {"history_stime", vm.hasHistory() ? vm.get_history_stime() : 0},
        {"datastore_id", vm.hasHistory() ? vm.get_ds_id() : -1}, {"state", static_cast<int>(vm.get_state())},
        {"lcm_state", static_cast<int>(vm.get_lcm_state())}, {"driver_token", vm.driver_request().token},
        {"driver_operation", vm.driver_request().operation},
        {"driver_pending", vm.driver_request_pending()}, {"deploy_id", vm.get_deploy_id()},
        {"profile_sha256", p ? wire::sha256(p->dump()) : ""}, {"expires_at", expires}, {"record", record}};
}

void save(const VirtualMachine& vm, const JSON& before, const JSON& after, bool boot_transition)
{
    const auto raw = after.dump();
    require(raw.size() <= MAX_RECORD, "Shared security custody record reached its bound");
    std::string error;
    require(one_drs_admission::persist_shared_security(vm, before.is_null() ? "" : before.dump(), raw,
                                                      boot_transition, error), error);
}

// Every physical closure phase is an isolated, exact native row mutation.
// General shared-state boot/stop/placement writes keep their existing guard.
void save_poweroff(const VirtualMachine& vm, const JSON& before, const JSON& after)
{
    const auto raw = after.dump();
    require(!before.is_null() && after.contains("poweroff_closure") && raw.size() <= MAX_RECORD,
            "Original physical power-off custody is unavailable or exceeds its bound");
    std::string error;
    require(one_drs_admission::persist_poweroff_custody(vm, before.dump(), raw,
            text(after.at("poweroff_closure"), "identity_sha256"), error), error);
}

bool unrecorded_target(const VirtualMachine& vm, const JSON& p, const JSON& record, wire::VMHistory& h)
{
    if (!vm.hasHistory() || !vm.is_history_open() || vm.is_previous_history_open() ||
        vm.cleanup_pending() || vm.capacity_admission_pending() || vm.get_history_stime() <= 0 ||
        vm.get_state() != VirtualMachine::ACTIVE) return false;
    const auto& request = vm.driver_request();
    if ((!request.token.empty() && (request.operation != "DEPLOY" || !wire::hex64(request.token) || !wire::hex64(request.owner))) ||
        (request.pending && request.token.empty())) return false;
    bool handoff = false;
    if (record.at("attempts").empty())
    {
        // The first resumed History can be durable before its first reservation.
        // Enrollment still identifies the exact original, cleanly stopped VM.
        if (vm.get_hid() != identifier(p, "source_host_id") ||
            static_cast<std::int64_t>(identifier(p, "source_history_sequence")) + 1 != vm.history_sequence()) return false;
    }
    else
    {
        const auto& last = record.at("attempts").back();
        if (identifier(last, "host_id") == vm.get_hid() && identifier(last, "current_sequence") == vm.history_sequence() &&
            (text(last, "phase") != "STOPPED" || request.token.empty() || request.token == text(last, "driver_token"))) return false;
        // Source and target bookkeeping must already be settled. The immutable
        // native handoff, or an actually closed predecessor, identifies this gap.
        handoff = vm.fenced_handoff_source() && identifier(last, "host_id") == vm.get_previous_hid() &&
            static_cast<std::int64_t>(identifier(last, "current_sequence")) + 1 == vm.history_sequence() &&
            number(last, "current_history_stime", 1) == vm.previous_history_stime();
        const bool closed = text(last, "phase") == "STOPPED" &&
            (identifier(last, "current_sequence") < vm.history_sequence() ||
             (identifier(last, "current_sequence") == vm.history_sequence() && identifier(last, "host_id") == vm.get_hid() &&
              number(last, "current_history_stime", 1) == vm.get_history_stime()));
        if (!handoff && !closed) return false;
    }
    switch (vm.get_lcm_state())
    {
        case VirtualMachine::PROLOG_MIGRATE_UNKNOWN: case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
            if (!handoff) return false;
            break;
        case VirtualMachine::BOOT: case VirtualMachine::BOOT_FAILURE:
        case VirtualMachine::BOOT_POWEROFF: case VirtualMachine::BOOT_UNKNOWN:
        case VirtualMachine::BOOT_STOPPED: case VirtualMachine::BOOT_STOPPED_FAILURE:
        case VirtualMachine::BOOT_UNDEPLOY: case VirtualMachine::BOOT_UNDEPLOY_FAILURE:
        case VirtualMachine::BOOT_MIGRATE: case VirtualMachine::BOOT_MIGRATE_FAILURE: break;
        default: return false;
    }
    h.id = vm.get_oid(); h.vm_stime = vm.get_stime(); h.host_id = vm.get_hid(); h.cluster_id = vm.get_cid();
    h.sequence = vm.history_sequence(); h.history_stime = vm.get_history_stime(); h.datastore_id = vm.get_ds_id();
    h.deploy_id = vm.get_deploy_id();
    return h.deploy_id == text(p, "uuid") && h.datastore_id == identifier(p, "datastore_id");
}

bool closed_placement(const VirtualMachine& vm, const JSON& p, const JSON& record, wire::VMHistory& h)
{
    if (!vm.hasHistory() || vm.get_state() != VirtualMachine::POWEROFF ||
        vm.get_lcm_state() != VirtualMachine::LCM_INIT || vm.driver_request_pending() ||
        vm.is_previous_history_open() || vm.cleanup_pending() || vm.capacity_admission_pending() ||
        vm.get_history_stime() <= 0 ||
        (!record.at("attempts").empty() && text(record.at("attempts").back(), "phase") != "STOPPED")) return false;
    // Offline movement changes placement but cannot create a guest writer.
    // Keep this exact native capacity resident in physical fencing inventory.
    h.id = vm.get_oid(); h.vm_stime = vm.get_stime(); h.host_id = vm.get_hid(); h.cluster_id = vm.get_cid();
    h.sequence = vm.history_sequence(); h.history_stime = vm.get_history_stime(); h.datastore_id = vm.get_ds_id();
    h.deploy_id = vm.get_deploy_id();
    return h.deploy_id == text(p, "uuid") && h.datastore_id == identifier(p, "datastore_id");
}

bool poweroff_intent(const VirtualMachine& vm)
{
    return vm.hasHistory() && vm.get_state() == VirtualMachine::ACTIVE &&
        vm.get_lcm_state() == VirtualMachine::SHUTDOWN_POWEROFF &&
        (vm.get_action() == VMActions::POWEROFF_ACTION || vm.get_action() == VMActions::POWEROFF_HARD_ACTION ||
         vm.get_action() == VMActions::MONITOR_ACTION);
}

bool pending_poweroff(const VirtualMachine& vm, const JSON& record)
{
    if (record.is_null() || !record.contains("poweroff_closure")) return false;
    if (record.contains("poweroff_accounting"))
        return text(record.at("poweroff_accounting"), "phase") != "COMPLETE";
    // R19 did not record quota receipts. A matching POWEROFF cannot prove
    // whether its non-idempotent decrement ran.
    const auto& c = record.at("poweroff_closure");
    return vm.hasHistory() && identifier(c, "history_sequence") == vm.history_sequence() &&
        number(c, "history_stime", 1) == vm.get_history_stime();
}

void poweroff_binding(const VirtualMachine& vm, const JSON& record)
{
    require(vm.hasHistory() && vm.is_history_open() && !vm.is_previous_history_open() &&
            !vm.cleanup_pending() && !vm.capacity_admission_pending() && !vm.is_resched() &&
            record.contains("poweroff_closure") && required_writers(record).empty(),
            "No fully closed original native power-off intent");
    const auto& c = record.at("poweroff_closure");
    require(identifier(c, "host_id") == vm.get_hid() && identifier(c, "history_sequence") == vm.history_sequence() &&
            number(c, "history_stime", 1) == vm.get_history_stime() && number(c, "action") == vm.get_action() &&
            c.at("request") == request_identity(vm.driver_request()) &&
            number(c.at("plan"), "id", -2) == vm.plan_id() && number(c.at("plan"), "action_id", -1) == vm.action_id() &&
            text(c.at("plan"), "generation") == vm.plan_action_generation(),
            "Physical power-off closure cannot replace another native intent or request");
}

void original_poweroff(const VirtualMachine& vm, const JSON& record)
{
    require(poweroff_intent(vm), "Physical accounting requires the original active power-off intent");
    poweroff_binding(vm, record);
}

void published_poweroff(const VirtualMachine& vm, const JSON& record)
{
    poweroff_binding(vm, record);
    require(vm.get_state() == VirtualMachine::POWEROFF && vm.get_lcm_state() == VirtualMachine::LCM_INIT &&
            !vm.driver_request_pending() && record.contains("poweroff_accounting") &&
            text(record.at("poweroff_accounting"), "phase") != "INTENT" &&
            vm.get_running_etime() == number(record.at("poweroff_closure"), "closed_at", 1),
            "Original powered-off quota publication is unproven; retain physical holds");
}

void retire_poweroff_request(VirtualMachine& vm, const JSON& record)
{
    // A reload reads canonical History separately from the VM body. A
    // crash between their writes can therefore show pending=false while the
    // embedded VM History still contains the old request. Re-publish both
    // original rows on continuation, not only when pending is still true.
    // QUOTAS_APPLIED means request retirement already completed; the
    // following VM publication may itself have updated History before a crash.
    // Do not rewrite that History with the earlier active VM representation.
    if (!vm.driver_request_pending() && record.contains("poweroff_accounting") &&
        text(record.at("poweroff_accounting"), "phase") == "QUOTAS_APPLIED") return;
    one_drs_admission::PoweroffWriteScope original(vm,
        text(record.at("poweroff_closure"), "identity_sha256"), record.dump(),
        one_drs_admission::PoweroffWriteScope::Mode::REQUEST_RETIREMENT);
    auto request = vm.driver_request(); request.pending = false;
    vm.driver_request(request);
    auto pool = Nebula::instance().get_vmpool();
    require(pool->update_history(&vm) == 0 && pool->update(&vm) == 0,
            "Physically closed power-off request publication is uncertain; retain all holds");
}

std::vector<wire::VMHistory> histories(const VirtualMachine& vm, const JSON& p, const JSON& record)
{
    const auto required = required_writers(record);
    std::map<int, wire::VMHistory> by_host;
    for (const auto& a : record.at("attempts"))
    {
        const bool current = identifier(a, "host_id") == vm.get_hid() &&
            identifier(a, "current_sequence") == vm.history_sequence() &&
            number(a, "current_history_stime", 1) == vm.get_history_stime();
        bool committed_source = false;
        if (text(a, "phase") == "STOPPED" && vm.fenced_handoff_source() &&
            identifier(a, "host_id") == vm.get_previous_hid() &&
            static_cast<std::int64_t>(identifier(a, "current_sequence")) + 1 == vm.history_sequence())
        {
            const auto source = Nebula::instance().get_hpool()->get_ro(vm.get_previous_hid());
            require(static_cast<bool>(source), "Stopped source capacity observation is unavailable");
            committed_source = vm.is_previous_history_open() || source->get_vm_ids().count(vm.get_oid()) != 0;
        }
        if (!required.count(attempt_identity(a)) && !current && !committed_source) continue;
        wire::VMHistory h;
        h.id = vm.get_oid(); h.vm_stime = vm.get_stime();
        h.host_id = identifier(a, "host_id"); h.sequence = identifier(a, "current_sequence");
        h.history_stime = number(a, "current_history_stime", 1);
        if (&a == &record.at("attempts").back() && h.host_id == vm.get_hid() &&
            vm.fenced_canceled_source(h.sequence, static_cast<time_t>(h.history_stime)))
        {
            // Read-only projection of the existing canonical +2 cancellation.
            // REFRESH persists the custody cursor only after signed native CAS.
            h.sequence = vm.history_sequence(); h.history_stime = vm.get_history_stime();
        }
        h.datastore_id = identifier(p, "datastore_id"); h.deploy_id = text(p, "uuid");
        const auto host = Nebula::instance().get_hpool()->get_ro(h.host_id);
        const auto hp = host_profile(h.host_id);
        require(host && hp && host->get_fence_incarnation() == text(*hp, "incarnation"),
                "Original writer host incarnation changed during fence inventory");
        std::string error;
        require(one_drs_fenced_recovery::configured_host_identity(h.host_id, text(*hp, "uuid"),
                    text(*hp, "incarnation"), error), error);
        h.cluster_id = host->get_cluster_id();
        const auto existing = by_host.find(h.host_id);
        require(existing == by_host.end() || existing->second == h,
                "Multiple unresolved histories on one writer host require original-attempt reconciliation");
        by_host[h.host_id] = h;
    }
    wire::VMHistory pending;
    if (unrecorded_target(vm, p, record, pending) || closed_placement(vm, p, record, pending))
    {
        require(!by_host.count(pending.host_id) || by_host.at(pending.host_id) == pending,
                "Native placement overlaps another unresolved prior writer history");
        const auto host = Nebula::instance().get_hpool()->get_ro(pending.host_id);
        const auto hp = host_profile(pending.host_id);
        std::string error;
        require(host && hp && host->get_cluster_id() == pending.cluster_id &&
                host->get_fence_incarnation() == text(*hp, "incarnation") &&
                std::find(p.at("host_ids").begin(), p.at("host_ids").end(), pending.host_id) != p.at("host_ids").end() &&
                one_drs_fenced_recovery::configured_host_identity(pending.host_id, text(*hp, "uuid"), text(*hp, "incarnation"), error),
                "Original native placement differs from its configured physical host");
        by_host[pending.host_id] = pending;
    }
    std::vector<wire::VMHistory> out;
    for (const auto& item : by_host) out.push_back(item.second);
    return out;
}

JSON physically_close_writers(const VirtualMachine& vm, const JSON& p, JSON& record,
                              bool close_current, std::int64_t until)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto required = required_writers(record);
    const auto original_histories = histories(vm, p, record);
    auto evidence = JSON::array();
    for (auto& writer : record["attempts"])
    {
        if (!(close_current && &writer == &record["attempts"].back()) && !required.count(attempt_identity(writer))) continue;
        require(std::chrono::steady_clock::now() < deadline, "Original writer closure exceeded its proof deadline");
        const auto history_it = std::find_if(original_histories.begin(), original_histories.end(),
            [&](const wire::VMHistory& h) { return h.host_id == identifier(writer, "host_id"); });
        require(history_it != original_histories.end() &&
                history_it->sequence == identifier(writer, "current_sequence") &&
                history_it->history_stime == number(writer, "current_history_stime", 1),
                "Original physical closure has no exact writer History");
        std::string digest, error; std::int64_t expires = 0;
        const bool closed = one_drs_fenced_recovery::physical_closure(*history_it, text(writer, "host_boot_id"), digest, expires, error);
        require(closed, error);
        until = std::min(until, expires);
        writer["phase"] = "STOPPED"; writer["closure_source"] = "PHYSICAL";
        writer["closure_sha256"] = digest; writer["observed_at"] = static_cast<std::int64_t>(std::time(nullptr));
        evidence.push_back({{"writer_id", attempt_identity(writer)}, {"claim_sha256", digest}});
    }
    require(required_writers(record).empty() && std::chrono::steady_clock::now() < deadline &&
            std::time(nullptr) > 0 && std::time(nullptr) < until,
            "Physical writer closure is incomplete or expired before publication");
    return evidence;
}
}

Result fence_histories(const VirtualMachine& vm, std::vector<wire::VMHistory>& out, std::string& error)
{
    out.clear();
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p || record.is_null()) return ABSENT;
        wire::VMHistory pending;
        if (record["attempts"].empty() && !unrecorded_target(vm, *p, record, pending) &&
            !closed_placement(vm, *p, record, pending)) return ABSENT;
        out = histories(vm, *p, record);
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result fence_projection(const VirtualMachine& vm, std::string& xml, std::string& error)
{
    xml.clear();
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p || record.is_null()) return ABSENT;
        wire::VMHistory pending;
        if (record["attempts"].empty() && !unrecorded_target(vm, *p, record, pending) &&
            !closed_placement(vm, *p, record, pending)) return ABSENT;
        const auto writers = histories(vm, *p, record);
        std::set<int> commitments{vm.get_hid()};
        if (vm.fenced_handoff_source()) commitments.insert(vm.get_previous_hid());
        require(!vm.cleanup_pending() && !commitments.count(-1), "Shared-state placement custody is unresolved");
        xml = "<ONE_DRS_SHARED_CUSTODY><VERSION>1</VERSION><RECORD_SHA256>" + wire::sha256(record.dump()) +
            "</RECORD_SHA256><COMMITMENTS>";
        for (int hid : commitments) xml += "<HOST_ID>" + std::to_string(hid) + "</HOST_ID>";
        xml += "</COMMITMENTS><FENCE_HISTORIES>";
        for (const auto& h : writers) xml += h.to_xml();
        xml += "</FENCE_HISTORIES></ONE_DRS_SHARED_CUSTODY>";
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result writer_released(const VirtualMachine& vm, const wire::VMHistory& source, std::string& error)
{
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p || record.is_null()) return ABSENT;
        require(!pending_poweroff(vm, record), "Physical power-off accounting and plan closure remain pending");
        require(source.id == vm.get_oid() && source.vm_stime == vm.get_stime() &&
                source.datastore_id == identifier(*p, "datastore_id") && source.deploy_id == text(*p, "uuid"),
                "Released writer identity differs from the original custody");
        if (vm.hasPreviousHistory() && source.host_id == vm.get_previous_hid() &&
            vm.shared_canceled_target(source.sequence, static_cast<time_t>(source.history_stime)))
        {
            // A concurrent physical claim may have covered the target before
            // its acknowledged no-driver cancellation. Its canonical closed
            // History proves that target was never granted guest execution.
            error.clear(); return PRESENT;
        }
        const auto required = required_writers(record);
        bool found = false;
        for (const auto& a : record["attempts"])
            if (identifier(a, "host_id") == source.host_id && identifier(a, "current_sequence") == source.sequence &&
                number(a, "current_history_stime", 1) == source.history_stime)
            {
                require(!required.count(attempt_identity(a)), "Original writer is still a required recovery predecessor");
                found = true;
            }
        if (!found)
        {
            // The signed inventory may have covered an offline placement with
            // no writer attempt. All later starts reserve before dispatch; a
            // settled successor plus no retained source writer closes that
            // placement without manufacturing a driver or historical attempt.
            wire::VMHistory placement;
            bool settled = closed_placement(vm, *p, record, placement);
            if (!settled && !record["attempts"].empty())
            {
                const auto& last = record["attempts"].back();
                settled = vm.get_state() == VirtualMachine::ACTIVE && vm.get_lcm_state() == VirtualMachine::RUNNING &&
                    text(last, "phase") == "RUNNING" && last["guard_complete"] == true &&
                    identifier(last, "host_id") == vm.get_hid() && identifier(last, "current_sequence") == vm.history_sequence() &&
                    number(last, "current_history_stime", 1) == vm.get_history_stime();
            }
            const auto host = Nebula::instance().get_hpool()->get_ro(source.host_id);
            const auto hp = host_profile(source.host_id);
            const auto target = vm.hasHistory() ? Nebula::instance().get_hpool()->get_ro(vm.get_hid()) : nullptr;
            require(settled && vm.hasHistory() && vm.get_ds_id() == identifier(*p, "datastore_id") &&
                    vm.get_deploy_id() == text(*p, "uuid") && target &&
                    (vm.get_state() == VirtualMachine::POWEROFF || target->get_state() == Host::MONITORED) &&
                    !vm.driver_request_pending() && !vm.is_previous_history_open() &&
                    !vm.cleanup_pending() && !vm.capacity_admission_pending() && source.sequence < vm.history_sequence() &&
                    source.history_stime > 0 && host && hp && host->get_cluster_id() == source.cluster_id &&
                    host->get_fence_incarnation() == text(*hp, "incarnation") &&
                    std::find(p->at("host_ids").begin(), p->at("host_ids").end(), source.host_id) != p->at("host_ids").end() &&
                    one_drs_fenced_recovery::configured_host_identity(source.host_id, text(*hp, "uuid"), text(*hp, "incarnation"), error),
                    "Original offline placement has no settled native successor");
            for (const auto& a : record["attempts"])
                require(identifier(a, "host_id") != source.host_id || !required.count(attempt_identity(a)),
                        "Offline placement still retains an unresolved original source writer");
        }
        require(vm.get_hid() != source.host_id, "Original writer release is not established");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result fenced_poweroff_identity(const VirtualMachine& vm, std::string& identity, std::string& error)
{
    identity.clear();
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p || record.is_null() || !record.contains("poweroff_closure")) return ABSENT;
        if (!pending_poweroff(vm, record)) return ABSENT;
        if (poweroff_intent(vm)) original_poweroff(vm, record);
        else published_poweroff(vm, record);
        require(!vm.driver_request_pending(), "Physically closed original request still needs native retirement");
        identity = text(record["poweroff_closure"], "identity_sha256");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result resume_fenced_poweroff(VirtualMachine& vm, std::string& identity, std::string& error)
{
    identity.clear();
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p || record.is_null() || !record.contains("poweroff_closure")) return ABSENT;
        if (!pending_poweroff(vm, record)) return ABSENT;
        if (poweroff_intent(vm))
        {
            original_poweroff(vm, record);
            retire_poweroff_request(vm, record);
        }
        else published_poweroff(vm, record);
        identity = text(record["poweroff_closure"], "identity_sha256");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

bool complete_fenced_poweroff(VirtualMachine& vm, const std::string& identity,
                              PoweroffCompletion& completion, std::string& error)
{
    try
    {
        JSON record;
        require(profile(vm, record) && pending_poweroff(vm, record) &&
                text(record.at("poweroff_closure"), "identity_sha256") == identity,
                "Physical accounting no longer owns this original closure");
        const bool active = poweroff_intent(vm);
        if (active) original_poweroff(vm, record);
        else published_poweroff(vm, record);
        require(!vm.driver_request_pending(), "Original driver request retirement is not durable");
        const auto& closure = record.at("poweroff_closure");
        const auto closed_at = number(closure, "closed_at", 1);
        const auto& plan = closure.at("plan");
        completion.plan_id = static_cast<int>(number(plan, "id", -2));
        completion.action_id = static_cast<int>(number(plan, "action_id", -1));
        completion.generation = text(plan, "generation");
        const int uid = vm.get_uid(), gid = vm.get_gid();
        VirtualMachineTemplate quota;
        std::string xml;
        if (active)
        {
            require(vm.is_running_quota(), "Original power-off has no provable running quota charge");
            vm.get_quota_template(quota, false, true);
            quota.to_xml(xml);
        }
        if (!record.contains("poweroff_accounting"))
        {
            require(active, "R19 powered-off accounting is ambiguous; reconcile from independent evidence");
            const auto before = record;
            record["poweroff_accounting"] = {{"schema", "onedrs.poweroff-accounting/v1"},
                {"identity", identity}, {"uid", uid}, {"gid", gid}, {"quota_sha256", wire::sha256(xml)},
                {"phase", "INTENT"}};
            save_poweroff(vm, before, record);
        }
        auto phase = text(record.at("poweroff_accounting"), "phase");
        if (active)
            require(wire::sha256(xml) == text(record.at("poweroff_accounting"), "quota_sha256"),
                    "Original running quota template changed");
        if (phase == "INTENT")
        {
            require(active, "Quota intent cannot follow powered-off publication");
            // Each quota row contains its own receipt in the same SQL write
            // as the decrement. No low material guard is held across owner locks.
            {
                // Thread-local original custody binding, not a material lock.
                // Owner locks remain outside the low native guard.
                one_drs_admission::PoweroffWriteScope original(vm, identity, record.dump(),
                    one_drs_admission::PoweroffWriteScope::Mode::QUOTA_RELEASE);
                require(Quotas::release_running_once(uid, gid, &quota, identity),
                        "Original user/group running quota release remains unresolved");
            }
            const auto before = record;
            record["poweroff_accounting"]["phase"] = "QUOTAS_APPLIED";
            save_poweroff(vm, before, record);
            phase = "QUOTAS_APPLIED";
        }
        if (phase == "QUOTAS_APPLIED")
        {
            if (active)
            {
                one_drs_admission::MutationScope mutation;
                require(mutation.ready(), "Native power-off publication authority is unresolved");
                original_poweroff(vm, record);
                one_drs_admission::PoweroffWriteScope original(vm, identity, record.dump(),
                    one_drs_admission::PoweroffWriteScope::Mode::VM_PUBLICATION, closed_at);
                vm.set_state(VirtualMachine::POWEROFF);
                vm.set_state(VirtualMachine::LCM_INIT);
                vm.set_running_etime(static_cast<time_t>(closed_at));
                auto pool = Nebula::instance().get_vmpool();
                require(pool->update_history(&vm) == 0 && pool->update(&vm) == 0 &&
                        mutation.finish(0) == 0, "Original powered-off state publication is unresolved");
            }
            published_poweroff(vm, record);
            const auto persisted = Nebula::instance().get_vmpool()->get_ro(vm.get_oid());
            require(persisted && persisted->get_stime() == vm.get_stime(),
                    "Original powered-off VM readback is unavailable");
            published_poweroff(*persisted, record);
            const auto before = record;
            record["poweroff_accounting"]["phase"] = "VM_PUBLISHED";
            save_poweroff(vm, before, record);
            phase = "VM_PUBLISHED";
        }
        require(phase == "VM_PUBLISHED" || phase == "PLAN_RECONCILED",
                "Physical accounting is not ready for native plan reconciliation");
        published_poweroff(vm, record);
        completion.plan_reconciled = phase == "PLAN_RECONCILED";
        if (!completion.plan_reconciled)
        {
            // Keep both original owner receipts until the exact plan and
            // explicit move journal have been durably reconciled.
            const int retired = one_drs_admission::retire_physically_closed_action(vm, identity, error);
            require(retired == one_drs_admission::OK || retired == one_drs_admission::UNPROTECTED,
                    "Original reserve action retirement remains unresolved: " + error);
        }
        error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

bool fenced_poweroff_plan_ready(const VirtualMachine& vm, const std::string& identity, std::string& error)
{
    try
    {
        JSON record;
        require(profile(vm, record) && record.contains("poweroff_accounting") &&
                text(record.at("poweroff_accounting"), "identity") == identity &&
                text(record.at("poweroff_accounting"), "phase") == "VM_PUBLISHED",
                "Native plan reconciliation lacks the original published physical accounting");
        published_poweroff(vm, record);
        error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

bool acknowledge_fenced_poweroff(VirtualMachine& vm, const std::string& identity, std::string& error)
{
    try
    {
        JSON record;
        require(profile(vm, record) && record.contains("poweroff_accounting") &&
                text(record.at("poweroff_accounting"), "identity") == identity,
                "Native plan acknowledgement does not own the physical closure");
        published_poweroff(vm, record);
        auto phase = text(record.at("poweroff_accounting"), "phase");
        if (phase == "COMPLETE") { error.clear(); return true; }
        require(phase == "VM_PUBLISHED" || phase == "PLAN_RECONCILED",
                "Plan acknowledgement preceded durable VM publication");
        if (phase == "VM_PUBLISHED")
        {
            const auto before = record;
            record["poweroff_accounting"]["phase"] = "PLAN_RECONCILED";
            save_poweroff(vm, before, record);
        }
        // PLAN_RECONCILED proves that the original decrement, VM publication,
        // plan outcome and move journal are durable. A crash after either
        // receipt removal must not revisit the plan or decrement quota again.
        // Owner locks are acquired here without the low material guard.
        {
            one_drs_admission::PoweroffWriteScope original(vm, identity, record.dump(),
                one_drs_admission::PoweroffWriteScope::Mode::QUOTA_RETIREMENT);
            require(Quotas::retire_running_release(vm.get_uid(), vm.get_gid(), identity),
                    "Original quota receipt retirement remains unresolved");
        }
        const auto before = record;
        record["poweroff_accounting"]["phase"] = "COMPLETE";
        save_poweroff(vm, before, record);
        error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

Result reconcile_closed_writers(const VirtualMachine& vm, const wire::Proof& claim,
                               const wire::VMHistory& history, std::string& error)
{
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return ABSENT;
        wire::VMHistory placement;
        require(!record.is_null() && closed_placement(vm, *p, record, placement) &&
                claim.host.id == history.host_id && claim.survivor_scope &&
                wire::hex64(claim.physical_evidence_sha256) && claim.expires_at > std::time(nullptr),
                "Retained writer closure requires a settled powered-off placement and fresh physical evidence");
        const auto writers = histories(vm, *p, record);
        require(std::find(writers.begin(), writers.end(), history) != writers.end(),
                "Physical closure is outside the original powered-off custody inventory");
        if (!required_writers(record).empty())
        {
            const auto before = record;
            physically_close_writers(vm, *p, record, false, claim.expires_at);
            save(vm, before, record, false);
        }
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result cancelable_handoff(const VirtualMachine& vm, std::string& error)
{
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return ABSENT;
        require(!record.is_null() && !record["attempts"].empty() && vm.hasHistory() &&
                vm.get_state() == VirtualMachine::ACTIVE && vm.fenced_handoff_source() && vm.get_tm_mad() == "shared" &&
                !vm.cleanup_pending() && !vm.driver_request_pending() && vm.driver_request().token.empty(),
                "Shared handoff has no cancellable original no-driver boundary");
        switch (vm.get_lcm_state())
        {
            case VirtualMachine::UNKNOWN:
            case VirtualMachine::PROLOG_MIGRATE_UNKNOWN: case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
            case VirtualMachine::BOOT: case VirtualMachine::BOOT_FAILURE: break;
            default: throw std::runtime_error("Shared handoff is outside no-driver cold placement");
        }
        const auto& a = record["attempts"].back();
        require(identifier(a, "host_id") == vm.get_previous_hid() &&
                static_cast<std::int64_t>(identifier(a, "current_sequence")) + 1 == vm.history_sequence() &&
                number(a, "current_history_stime", 1) == vm.previous_history_stime() &&
                text(a, "phase") != "RESERVED" && text(a, "phase") != "EXCLUDED" &&
                vm.get_ds_id() == identifier(*p, "datastore_id"),
                "Target reservation or changed source custody prevents no-driver cancellation");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

void reconcile_unstarted_handoffs()
{
    static std::mutex scan_guard;
    static std::size_t cursor = 0;
    std::unique_lock<std::mutex> scan(scan_guard, std::try_to_lock);
    if (!scan.owns_lock()) return;
    try
    {
        configured();
        auto& nd = Nebula::instance();
        auto raft = nd.get_raftm();
        if (!enabled || !raft || (!raft->is_leader() && !raft->is_solo()) || catalog["vms"].empty()) return;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        const auto size = catalog["vms"].size();
        for (std::size_t count = 0; count < size && count < 64 && std::chrono::steady_clock::now() < deadline; ++count)
        {
            const int vid = identifier(catalog["vms"][cursor++ % size], "vm_id");
            std::string error;
            {
                auto observed = nd.get_vmpool()->get_ro(vid);
                if (!observed || observed->get_lock_state() != PoolObjectSQL::ST_NONE) continue;
                if (!poweroff_intent(*observed) &&
                    !(observed->get_state() == VirtualMachine::POWEROFF && pending_poweroff(*observed, load(*observed))))
                {
                    if (cancelable_handoff(*observed, error) != PRESENT) continue;
                    auto target = nd.get_hpool()->get_ro(observed->get_hid());
                    if (!target || target->get_state() != Host::ERROR) continue;
                }
            }
            auto vm = nd.get_vmpool()->get(vid);
            if (!vm || vm->get_lock_state() != PoolObjectSQL::ST_NONE) continue;
            if (poweroff_intent(*vm) ||
                (vm->get_state() == VirtualMachine::POWEROFF && pending_poweroff(*vm, load(*vm))))
            {
                std::string identity;
                one_drs_admission::MutationScope mutation;
                if (!mutation.ready()) continue;
                const auto resumed = resume_fenced_poweroff(*vm, identity, error);
                if (resumed == INVALID)
                {
                    vm->log("LCM", Log::WARNING, "Shared-state physical power-off continuation: " + error);
                    continue;
                }
                if (mutation.finish(0) != 0) continue;
                vm.reset();
                if (resumed == PRESENT) nd.get_dm()->trigger_fenced_poweroff(vid, identity);
                continue;
            }
            if (cancelable_handoff(*vm, error) != PRESENT) continue;
            auto target = nd.get_hpool()->get_ro(vm->get_hid());
            if (!target || target->get_state() != Host::ERROR) continue;
            target.reset();
            // This existing native operation acquires VMGroup/host locks in
            // their normal order. It restores accounting, never a guest or a
            // driver callback. Its durable cancellation marker survives retries.
            const int id = vm->get_oid();
            if (!nd.get_lcm()->cancel_enforced_admission(vm, error) && vm)
                vm->log("LCM", Log::WARNING, "Shared-state no-driver cancellation for VM " + std::to_string(id) + ": " + error);
        }
    }
    catch (const std::exception&) { return; } // No uncertain observation may dispatch or replace a record.
}

Result reserve_driver(const VirtualMachine& vm, std::string& error)
{
    try
    {
        configured();
        if (!vm_profile(vm.get_oid()) && load(vm).is_null()) return ABSENT;
        one_drs_admission::MutationScope mutation;
        require(mutation.ready(), "Native material authority is unavailable for writer reservation");
        JSON record;
        const auto p = profile(vm, record);
        if (!p) { require(mutation.finish(0) == 0, "Native reservation read is unresolved"); return ABSENT; }
        require(!pending_poweroff(vm, record), "Original physical power-off accounting is unresolved");
        fresh_profile(); native_host(vm.get_hid(), *p, true);
        require(!record.is_null() && record["attempts"].size() < MAX_ATTEMPTS,
                "Shared-state reservation lacks enrollment or exceeds its bound");
        const auto token = vm.driver_request().token;
        const JSON in = {{"driver_token", token}, {"history_sequence", vm.history_sequence()}};
        current_boot(vm, *p, vm.get_hid(), in);
        require(wire::hex64(token), "Original native reservation token is invalid");
        for (const auto& a : record["attempts"])
            require(text(a, "driver_token") != token, "Original writer reservation already exists; do not replay dispatch");
        if (record["attempts"].empty())
            require(vm.get_hid() == identifier(*p, "source_host_id") &&
                    vm.history_sequence() == identifier(*p, "source_history_sequence") + 1,
                    "First writer reservation must consume the original stopped-source enrollment");
        else require(vm.history_sequence() >= identifier(record["attempts"].back(), "current_sequence"),
                     "Writer reservation cannot move native history backwards");
        const auto before = record;
        record.erase("poweroff_accounting");
        record.erase("poweroff_closure");
        auto guards = JSON::array();
        for (const auto& a : record["attempts"])
            if (text(a, "phase") != "STOPPED" && text(a, "phase") != "EXCLUDED")
                guards.push_back(attempt_identity(a));
        record["attempts"].push_back({{"host_id", vm.get_hid()}, {"host_boot_id", ""},
            {"history_sequence", vm.history_sequence()}, {"history_stime", vm.get_history_stime()},
            {"current_sequence", vm.history_sequence()}, {"current_history_stime", vm.get_history_stime()},
            {"driver_token", token}, {"phase", "RESERVED"}, {"runtime_sha256", ""},
            {"guard_tokens", guards}, {"guard_complete", false}, {"observed_at", 0}, {"closure_sha256", ""}});
        // This publishes before the MAD call. BEGIN alone can bind the actual
        // host boot and consume the reservation; no predecessor is discharged.
        save(vm, before, record, true);
        require(mutation.finish(0) == 0, "Native writer reservation publication is uncertain");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result reconcile_fenced_attempt(VirtualMachine& vm, const wire::Proof& claim,
                               const wire::VMHistory& history, std::string& error)
{
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return ABSENT;
        require(!record.is_null() && vm.hasHistory() &&
                vm.is_history_open() && !vm.is_previous_history_open() && !vm.capacity_admission_pending() &&
                !vm.cleanup_pending() && vm.get_state() == VirtualMachine::ACTIVE &&
                claim.host.id == vm.get_hid() && history.host_id == vm.get_hid() &&
                history.id == vm.get_oid() && history.vm_stime == vm.get_stime() &&
                history.sequence == vm.history_sequence() && history.history_stime == vm.get_history_stime() &&
                history.datastore_id == vm.get_ds_id() && history.deploy_id == text(*p, "uuid") &&
                claim.survivor_scope && wire::hex64(claim.physical_evidence_sha256) &&
                claim.expires_at > std::time(nullptr), "Physical exclusion does not cover the exact original target history");
        switch (vm.get_lcm_state())
        {
            case VirtualMachine::BOOT: case VirtualMachine::BOOT_FAILURE:
            case VirtualMachine::BOOT_POWEROFF: case VirtualMachine::BOOT_UNKNOWN:
            case VirtualMachine::BOOT_STOPPED: case VirtualMachine::BOOT_STOPPED_FAILURE:
            case VirtualMachine::BOOT_UNDEPLOY: case VirtualMachine::BOOT_UNDEPLOY_FAILURE:
            case VirtualMachine::BOOT_MIGRATE: case VirtualMachine::BOOT_MIGRATE_FAILURE:
            case VirtualMachine::PROLOG_MIGRATE_UNKNOWN: case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
            case VirtualMachine::RUNNING: case VirtualMachine::UNKNOWN:
            case VirtualMachine::SHUTDOWN_POWEROFF: break;
            default: throw std::runtime_error("Original guest intent needs separate native lifecycle reconciliation");
        }
        const bool stopping = poweroff_intent(vm);
        require(stopping || !pending_poweroff(vm, record), "Original physical power-off accounting is unresolved");
        require(vm.get_lcm_state() != VirtualMachine::SHUTDOWN_POWEROFF || stopping,
                "Physical closure requires the original native power-off action");
        if (stopping && record.contains("poweroff_closure"))
        {
            original_poweroff(vm, record);
            retire_poweroff_request(vm, record);
            error.clear(); return PRESENT;
        }
        const auto before = record;
        auto request = vm.driver_request();
        if (record["attempts"].empty() || identifier(record["attempts"].back(), "host_id") != vm.get_hid() ||
            identifier(record["attempts"].back(), "current_sequence") != vm.history_sequence() ||
            (request.operation == "DEPLOY" && !request.token.empty() &&
             text(record["attempts"].back(), "driver_token") != request.token))
        {
            wire::VMHistory pending;
            require(unrecorded_target(vm, *p, record, pending) && pending == history && record["attempts"].size() < MAX_ATTEMPTS,
                    "Unrecorded target is not the exact settled native start History");
            auto guards = JSON::array();
            for (const auto& prior : record["attempts"])
                if (text(prior, "phase") != "STOPPED" && text(prior, "phase") != "EXCLUDED")
                    guards.push_back(attempt_identity(prior));
            JSON attempt = {{"host_id", vm.get_hid()}, {"host_boot_id", claim.source_boot_id},
                {"history_sequence", vm.history_sequence()}, {"history_stime", vm.get_history_stime()},
                {"current_sequence", vm.history_sequence()}, {"current_history_stime", vm.get_history_stime()},
                {"driver_token", request.token}, {"phase", "FENCED"}, {"runtime_sha256", ""},
                {"guard_tokens", guards}, {"guard_complete", false}, {"observed_at", claim.issued_at},
                {"closure_sha256", wire::sha256(claim.payload)}};
            if (request.token.empty())
                attempt["placement_id"] = wire::sha256("onedrs.fenced-native-placement/v1:" + history.to_xml() + claim.host.incarnation);
            record.erase("poweroff_accounting");
            record.erase("poweroff_closure");
            record["attempts"].push_back(std::move(attempt));
        }
        auto& a = record["attempts"].back();
        require(identifier(a, "host_id") == vm.get_hid() && identifier(a, "current_sequence") == vm.history_sequence() &&
                number(a, "current_history_stime", 1) == vm.get_history_stime() &&
                text(a, "phase") != "EXCLUDED" &&
                (text(a, "host_boot_id") == claim.source_boot_id ||
                 (text(a, "phase") == "RESERVED" && text(a, "host_boot_id").empty())),
                "Registered physical hold differs from the original target writer or boot");
        const bool stop_request = (request.operation == "SHUTDOWN" || request.operation == "CANCEL") &&
            wire::hex64(request.token) && wire::hex64(request.owner) &&
            request.state == VirtualMachine::ACTIVE && request.lcm_state == VirtualMachine::SHUTDOWN_POWEROFF;
        const bool failed_stop = stop_request && !request.pending && request.result == "FAILURE" &&
            vm.get_action() == VMActions::NONE_ACTION &&
            (vm.get_lcm_state() == VirtualMachine::RUNNING || vm.get_lcm_state() == VirtualMachine::UNKNOWN);
        require((request.operation == "DEPLOY" && request.token == text(a, "driver_token") && wire::hex64(request.owner)) ||
                (a.contains("placement_id") && request.operation.empty() && request.token.empty() &&
                 request.owner.empty() && request.result.empty() && !request.pending) ||
                (stop_request && stopping) || failed_stop,
                "Physical reconciliation cannot supersede another native operation family");
        if (stopping)
        {
            require(!vm.is_resched(), "Native power-off intent cannot also request guest rescheduling");
            a["host_boot_id"] = claim.source_boot_id;
            const auto evidence = physically_close_writers(vm, *p, record, true, claim.expires_at);
            JSON closure = {{"schema", "onedrs.physical-poweroff/v1"}, {"host_id", vm.get_hid()},
                {"history_sequence", vm.history_sequence()}, {"history_stime", vm.get_history_stime()},
                {"action", static_cast<int>(vm.get_action())}, {"writer_id", attempt_identity(a)},
                {"request", request_identity(request)}, {"closed_at", static_cast<std::int64_t>(std::time(nullptr))},
                {"plan", {{"id", vm.plan_id()}, {"action_id", vm.action_id()}, {"generation", vm.plan_action_generation()}}},
                {"evidence", evidence}};
            closure["identity_sha256"] = poweroff_identity(record, closure);
            record["poweroff_closure"] = std::move(closure);
            // Validate all predecessor evidence before the single custody CAS.
            // A restart resumes this exact native intent without renewing proof
            // or issuing another physical command, driver reply or guest start.
            save_poweroff(vm, before, record);
            retire_poweroff_request(vm, record);
            error.clear(); return PRESENT;
        }
        if (text(a, "phase") != "FENCED")
        {
            a.erase("closure_source");
            a["phase"] = "FENCED"; a["host_boot_id"] = claim.source_boot_id;
            a["closure_sha256"] = wire::sha256(claim.payload); a["observed_at"] = claim.issued_at;
            // Guard completion stays unchanged. A target that never reached
            // observed RUNNING continues to retain every ancestor barrier.
        }
        if (record != before) save(vm, before, record, false);
        if (vm.get_lcm_state() != VirtualMachine::UNKNOWN || request.pending)
        {
            // A physical fence retires dispatch authority, not a MAD result.
            // Keep the token and any actual prior reply as immutable tombstones.
            request.pending = false;
            vm.driver_request(request);
            vm.set_state(VirtualMachine::UNKNOWN);
            vm.clear_action();
            auto pool = Nebula::instance().get_vmpool();
            require(pool->update_history(&vm) == 0 && pool->update(&vm) == 0,
                    "Fenced target history publication is uncertain; retain all physical holds");
        }
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result security_supported(const VirtualMachine& vm, int hid, std::string& error)
{
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return ABSENT;
        require(!pending_poweroff(vm, record), "Original physical power-off accounting is unresolved");
        fresh_profile();
        require(!record.is_null() && !record["attempts"].empty(), "VM has no pre-failure continuous shared-state writer custody");
        native_host(hid, *p, false);
        const auto& owner = record["attempts"].back();
        int source_seq = -1; time_t source_stime = 0;
        const bool admitted = vm.fenced_admission_source(source_seq, source_stime);
        const int expected_seq = admitted ? source_seq : vm.history_sequence();
        const int expected_hid = admitted ? vm.get_previous_hid() : vm.get_hid();
        require(identifier(owner, "current_sequence") == expected_seq && identifier(owner, "host_id") == expected_hid &&
                (text(owner, "phase") == "RUNNING" || text(owner, "phase") == "STARTING" ||
                 text(owner, "phase") == "FENCED" || text(owner, "phase") == "STOPPED") &&
                vm.get_deploy_id() == text(*p, "uuid"), "Native recovery does not match the latest durable writer history");
        if (hid != expected_hid && vm.get_state() == VirtualMachine::ACTIVE &&
            vm.get_lcm_state() == VirtualMachine::UNKNOWN)
            excluded_writers(record, hid, "");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

Result deployment(const VirtualMachine& vm, std::string& domain, std::string& error)
{
    domain.clear();
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return ABSENT;
        require(!pending_poweroff(vm, record), "Original physical power-off accounting is unresolved");
        fresh_profile(); native_host(vm.get_hid(), *p, true);
        require(!record.is_null() && vm.get_ds_id() == identifier(*p, "datastore_id"), "Deployment lacks exact pre-failure enrollment");
        require(wire::unbase64(text(*p, "domain_base64"), domain), "Enrolled domain cannot be decoded");
        // The catalog's domain contains an immutable marker. The native
        // renderer never consults user tags to select this boot authority.
        require(domain.find("urn:layersentry:onedrs:shared-security:1") != std::string::npos,
                "Enrolled domain lacks its protected shared-state boot marker");
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

bool action_allowed(const VirtualMachine& vm, const std::string& action, std::string& error)
{
    try
    {
        configured();
        const auto record = load(vm);
        if (!vm_profile(vm.get_oid()) && record.is_null()) return true;
        require(!pending_poweroff(vm, record), "Original physical power-off accounting is unresolved");
        if (action == "cold-migrate")
            require(!record.is_null() && !record["attempts"].empty() && vm.get_state() == VirtualMachine::POWEROFF &&
                    text(record["attempts"].back(), "phase") == "STOPPED", "Cold movement requires acknowledged original writer closure");
        if (action == "fenced-migrate")
            require(vm.get_state() == VirtualMachine::ACTIVE && vm.get_lcm_state() == VirtualMachine::UNKNOWN,
                    "Fenced movement requires the native UNKNOWN origin");
        if (action == "resume") require(vm.get_state() != VirtualMachine::SUSPENDED, "Saved memory is outside current-state custody");
        if (action == "terminate" || action == "terminate-hard")
            require(!record.is_null() && vm.get_state() == VirtualMachine::POWEROFF &&
                    (record["attempts"].empty() || text(record["attempts"].back(), "phase") == "STOPPED") &&
                    required_writers(record).empty(), "Retirement requires closure of every original writer");
        if (action == "TRANSFER")
        {
            if (!record.is_null() && (record["attempts"].empty() || text(record["attempts"].back(), "phase") == "STOPPED") &&
                required_writers(record).empty() &&
                (vm.get_lcm_state() == VirtualMachine::EPILOG || vm.get_lcm_state() == VirtualMachine::CLEANUP_DELETE)) return true;
            require(vm.hasPreviousHistory() && vm.get_tm_mad() == "shared" && vm.get_ds_id() == vm.get_previous_ds_id() &&
                    (vm.get_lcm_state() == VirtualMachine::PROLOG_MIGRATE_UNKNOWN ||
                     vm.get_lcm_state() == VirtualMachine::PROLOG_MIGRATE_POWEROFF),
                    "Shared-state transfer cannot copy or roll back the enrolled current disks");
            return true;
        }
        if (action == "CLEANUP")
        {
            require(!record.is_null() && (record["attempts"].empty() || text(record["attempts"].back(), "phase") == "STOPPED") &&
                    required_writers(record).empty() &&
                    (vm.get_state() == VirtualMachine::DONE || vm.get_lcm_state() == VirtualMachine::CLEANUP_DELETE),
                    "Cleanup requires closure of every original writer and native retirement intent");
            return true;
        }
        // This qualified profile keeps disks and hardware fixed. Memory-image
        // restore, runtime hotplug and live TPM migration need another profile;
        // they cannot mutate this continuous crash-recovery generation.
        static const std::set<std::string> allowed = {"DEPLOY", "SHUTDOWN", "CANCEL", "REBOOT", "RESET", "POLL",
                                                    "poweroff", "poweroff-hard", "terminate", "terminate-hard",
                                                    "reboot", "reboot-hard", "resume", "fenced-migrate", "cold-migrate"};
        require(allowed.count(action), "Action would leave the enrolled shared current-state hardware and ownership contract");
        return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

Result reconciled_driver(const VirtualMachine& vm, std::string& error)
{
    try
    {
        configured();
        const auto record = load(vm);
        if (!vm_profile(vm.get_oid()) && record.is_null()) return ABSENT;
        require(!record.is_null() && !record["attempts"].empty(), "Original writer custody is absent");
        const auto& a = record["attempts"].back();
        const auto now = static_cast<std::int64_t>(std::time(nullptr));
        require(vm.hasHistory() && identifier(a, "host_id") == vm.get_hid() &&
                identifier(a, "current_sequence") == vm.history_sequence() &&
                number(a, "current_history_stime", 1) == vm.get_history_stime() &&
                number(a, "observed_at", 1) <= now && now - number(a, "observed_at", 1) < 15 &&
                (text(a, "phase") == "RUNNING" || text(a, "phase") == "STOPPED"),
                "Native reconciliation needs a fresh original-host observation of the exact current history");
        require(a.value("closure_source", "") != "PHYSICAL",
                "Physical power-off closure must finish its original native intent without a synthetic driver result");
        if (vm.driver_request_pending())
        {
            const auto& request = vm.driver_request();
            require((request.operation == "DEPLOY" && request.token == text(a, "driver_token")) ||
                    ((request.operation == "SHUTDOWN" || request.operation == "CANCEL") && text(a, "phase") == "STOPPED"),
                    "Observed physical outcome does not acknowledge the original pending driver family");
        }
        error.clear(); return PRESENT;
    }
    catch (const std::exception& e) { error = e.what(); return INVALID; }
}

bool recovery_allowed(const VirtualMachine& vm, int operation, std::string& error)
{
    try
    {
        configured();
        const auto record = load(vm);
        if (!vm_profile(vm.get_oid()) && record.is_null()) return true;
        require(!pending_poweroff(vm, record), "Original physical power-off accounting is unresolved");
        if (operation == 0 && cancelable_handoff(vm, error) == PRESENT) return true;
        // The existing canonical no-driver cancellation remains available.
        if (operation == 0 && vm.capacity_admission_pending() && !vm.driver_request_pending()) return true;
        if (operation == 3 || operation == 5)
        {
            JSON checked;
            const auto p = profile(vm, checked);
            wire::VMHistory placement;
            require(p && !checked.is_null() && closed_placement(vm, *p, checked, placement) && required_writers(checked).empty(),
                    "Retirement requires a settled powered-off placement and closure of every original writer");
            error.clear(); return true;
        }
        require(!record.is_null() && !record["attempts"].empty(), "Recovery cannot invent an enrolled writer outcome");
        const auto& a = record["attempts"].back();
        require(identifier(a, "host_id") == vm.get_hid() && identifier(a, "current_sequence") == vm.history_sequence() &&
                number(a, "current_history_stime", 1) == vm.get_history_stime(), "Recovery refers to another original writer history");
        if (operation == 2)
            require(!vm.driver_request_pending() && text(a, "phase") == "STOPPED", "Retry requires acknowledged writer closure");
        else
        {
            require(operation == 0 || operation == 1, "Recovery cannot recreate an enrolled VM generation");
            std::string why;
            require(reconciled_driver(vm, why) == PRESENT, why);
            const bool shutdown = vm.driver_request().operation == "SHUTDOWN" || vm.driver_request().operation == "CANCEL";
            require(!shutdown || operation == 1, "Observed stopped shutdown must be acknowledged as physical success");
            require(operation != 0 || vm.get_lcm_state() != VirtualMachine::UNKNOWN,
                    "A stopped UNKNOWN VM cannot be reported as RUNNING by generic recovery-failure");
            require(text(a, "phase") == ((operation == 1 && !shutdown) ? "RUNNING" : "STOPPED"),
                    "Requested recovery result differs from the observed original physical outcome");
        }
        error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

bool rebase_canceled_writer(const VirtualMachine& vm, int old_sequence,
                           std::int64_t old_stime, std::string& error)
{
    try
    {
        // Caller already holds the native material guard and has validated the
        // exact signed +2 no-driver cancellation. Do not take any object lock.
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return true;
        require(!record.is_null() && !record["attempts"].empty() &&
                vm.fenced_canceled_source(old_sequence, static_cast<time_t>(old_stime)),
                "Shared-state history rebase lacks canonical no-driver cancellation");
        const auto before = record;
        auto& owner = record["attempts"].back();
        require(identifier(owner, "host_id") == vm.get_hid() &&
                (text(owner, "phase") == "RUNNING" || text(owner, "phase") == "STARTING" ||
                 text(owner, "phase") == "STOPPED" || text(owner, "phase") == "FENCED"),
                "No current shared-state source writer to rebase");
        if (identifier(owner, "current_sequence") == vm.history_sequence() &&
            number(owner, "current_history_stime", 1) == vm.get_history_stime()) return true;
        require(identifier(owner, "current_sequence") == old_sequence &&
                number(owner, "current_history_stime", 1) == old_stime,
                "Canceled source differs from the last native custody cursor");
        owner["current_sequence"] = vm.history_sequence(); owner["current_history_stime"] = vm.get_history_stime();
        save(vm, before, record, false);
        error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

int host_request(int hid, int vid, int uid, const std::string& action, const std::string& raw,
                 std::string& response, std::string& error)
{
    response.clear();
    try
    {
        configured(); require(enabled, "Shared security authority is not configured");
        const auto hp = host_profile(hid);
        require(hp && identifier(*hp, "agent_uid") == uid, "Caller is not the pinned host custody agent");
        const auto in = exact_json(raw, 16384);
        require(keys(in, {"catalog_sha256", "host_boot_id", "history_sequence", "driver_token", "evidence_sha256"}) &&
                text(in, "catalog_sha256") == catalog_sha && wire::uuid(text(in, "host_boot_id")) &&
                (text(in, "driver_token").empty() || wire::hex64(text(in, "driver_token"))) &&
                (text(in, "evidence_sha256").empty() || wire::hex64(text(in, "evidence_sha256"))), "Invalid exact host custody request");
        identifier(in, "history_sequence");
        // Only get_ro reads under the material guard. A single atomic replicated
        // record orders all writers, including unacknowledged start attempts.
        one_drs_admission::MutationScope mutation;
        require(mutation.ready(), "Native material authority is not ready");
        const auto vm = Nebula::instance().get_vmpool()->get_ro(vid);
        require(static_cast<bool>(vm), "Native VM does not exist");
        JSON record = load(*vm);
        const auto p = vm_profile(vid);
        const auto before = record;
        const auto h = Nebula::instance().get_hpool()->get_ro(hid);
        require(h && h->get_fence_incarnation() == text(*hp, "incarnation"), "Native host incarnation changed");
        if (action == "INFO" || action == "MATERIAL")
        {
            require(mutation.finish(0) == 0, "Native read is unresolved");
            response = status(*vm, p, record).dump(); error.clear(); return 0;
        }
        require(p, "VM is not in the protected shared-state catalog");
        require(!pending_poweroff(*vm, record), "Original physical power-off accounting is unresolved");
        if (action != "STOPPED") profile(*vm, record);
        else require(!record.is_null() && text(record, "profile_sha256") == wire::sha256(p->dump()),
                     "Stopped reconciliation requires the original protected profile");
        if (action == "AUTHORIZE_STOP")
        {
            // This grants only original-command closure under the host's VM
            // lock. It cannot acknowledge a stop or authorize a new writer.
            const auto& request = vm->driver_request();
            require(!record.is_null() && !record["attempts"].empty() && vm->hasHistory() &&
                    vm->get_state() == VirtualMachine::ACTIVE && vm->get_hid() == hid &&
                    vm->is_history_open() && vm->get_history_stime() > 0 &&
                    !vm->cleanup_pending() && !vm->capacity_admission_pending() &&
                    request.pending && request.owner == one_drs_driver::instance() &&
                    request.token == text(in, "driver_token") &&
                    request.state == vm->get_state() && request.lcm_state == vm->get_lcm_state() &&
                    (request.operation == "DEPLOY" || request.operation == "SHUTDOWN" || request.operation == "CANCEL") &&
                    vm->history_sequence() == identifier(in, "history_sequence"),
                    "Stop does not name the original current native driver request");
            const auto& owner = record["attempts"].back();
            const auto phase = text(owner, "phase");
            require(identifier(owner, "host_id") == hid &&
                    identifier(owner, "current_sequence") == vm->history_sequence() &&
                    number(owner, "current_history_stime", 1) == vm->get_history_stime() &&
                    ((text(owner, "host_boot_id") == text(in, "host_boot_id") &&
                      (phase == "STARTING" || phase == "RUNNING" || phase == "STOPPED")) ||
                     (phase == "RESERVED" && text(owner, "host_boot_id").empty() && request.operation == "DEPLOY")) &&
                    (request.operation != "DEPLOY" || text(owner, "driver_token") == request.token) &&
                    owner.value("closure_source", "") != "PHYSICAL",
                    "Stop cannot act on a replaced or physically excluded original writer");
            const auto deadline = static_cast<std::int64_t>(std::time(nullptr)) + 15;
            require(mutation.finish(0) == 0, "Native stop authorization is unresolved");
            response = status(*vm, p, record, deadline).dump(); error.clear(); return 0;
        }
        if (action == "ENROLL")
        {
            fresh_profile(); native_host(hid, *p, true);
            require(record.is_null() && hid == identifier(*p, "source_host_id") && vm->hasHistory() &&
                    vm->get_hid() == hid && vm->get_ds_id() == identifier(*p, "datastore_id") &&
                    vm->history_sequence() == identifier(*p, "source_history_sequence") &&
                    vm->history_sequence() == identifier(in, "history_sequence") &&
                    vm->get_state() == VirtualMachine::POWEROFF && vm->get_lcm_state() == VirtualMachine::LCM_INIT &&
                    !vm->is_previous_history_open() && !vm->driver_request_pending() &&
                    !vm->cleanup_pending() && !vm->capacity_admission_pending() &&
                    vm->get_deploy_id() == text(*p, "uuid") && wire::hex64(text(in, "evidence_sha256")),
                    "Enrollment requires the exact original stopped VM before its first shared-state boot");
            record = {{"schema", "onedrs.shared-security-record/v1"}, {"vm_id", vid}, {"vm_stime", vm->get_stime()},
                {"profile_sha256", wire::sha256(p->dump())}, {"enrollment_id", text(*p, "enrollment_id")},
                {"state_generation", text(*p, "state_generation")}, {"enrollment_evidence_sha256", text(in, "evidence_sha256")},
                {"enrollment_boot_id", text(in, "host_boot_id")}, {"attempts", JSON::array()}};
            save(*vm, before, record, false);
        }
        else
        {
            require(!record.is_null(), "VM has no acknowledged pre-failure enrollment");
            const auto token = text(in, "driver_token");
            require(wire::hex64(token), "Original native driver token required");
            JSON* original = nullptr;
            for (auto& attempt : record["attempts"])
                if (text(attempt, "driver_token") == token) original = &attempt;
            if (action == "BEGIN" || action == "AUTHORIZE" || action == "RUNNING")
            {
                fresh_profile(); native_host(hid, *p, true); current_boot(*vm, *p, hid, in);
                const auto deadline = std::min(excluded_writers(record, hid, token), static_cast<std::int64_t>(std::time(nullptr)) + 15);
                require(deadline > std::time(nullptr), "Prior writer fencing expired before target authorization");
                if (action == "BEGIN")
                {
                    require(original && original == &record["attempts"].back() &&
                            identifier(*original, "host_id") == hid && text(*original, "phase") == "RESERVED" &&
                            text(*original, "host_boot_id").empty() &&
                            identifier(*original, "history_sequence") == vm->history_sequence() &&
                            number(*original, "history_stime", 1) == vm->get_history_stime(),
                            "BEGIN requires the exact unconsumed native dispatch reservation");
                    if (record["attempts"].size() == 1)
                        require(hid == identifier(*p, "source_host_id") &&
                                text(in, "host_boot_id") == text(record, "enrollment_boot_id") &&
                                vm->history_sequence() == identifier(*p, "source_history_sequence") + 1,
                                "First shared-state boot must consume its original stopped-source enrollment");
                    // Only after fresh physical exclusion may BEGIN consume the
                    // reservation and discharge its direct predecessor owners.
                    for (auto& a : record["attempts"])
                        if (&a != original && text(a, "phase") != "STOPPED" && text(a, "phase") != "EXCLUDED")
                            a["phase"] = "EXCLUDED";
                    (*original)["host_boot_id"] = text(in, "host_boot_id");
                    (*original)["phase"] = "STARTING";
                    save(*vm, before, record, true);
                }
                else
                {
                    require(original && original == &record["attempts"].back() && identifier(*original, "host_id") == hid &&
                            text(*original, "host_boot_id") == text(in, "host_boot_id") &&
                            identifier(*original, "history_sequence") == vm->history_sequence() &&
                            number(*original, "history_stime", 1) == vm->get_history_stime() &&
                            (text(*original, "phase") == "STARTING" || text(*original, "phase") == "RUNNING"),
                            "Original current writer attempt is absent, stopped, or differs");
                    if (action == "RUNNING")
                    {
                        require(wire::hex64(text(in, "evidence_sha256")), "Actual runtime evidence is required");
                        require(text(*original, "runtime_sha256").empty() ||
                                text(*original, "runtime_sha256") == text(in, "evidence_sha256"), "Runtime acknowledgement changed");
                        (*original)["phase"] = "RUNNING"; (*original)["runtime_sha256"] = text(in, "evidence_sha256");
                        (*original)["observed_at"] = static_cast<std::int64_t>(std::time(nullptr));
                        (*original)["guard_complete"] = true;
                        if (record != before) save(*vm, before, record, true);
                    }
                }
                require(mutation.finish(0) == 0, "Native writer publication is uncertain");
                response = status(*vm, p, record, deadline).dump(); error.clear(); return 0;
            }
            else if (action == "OBSERVE_RUNNING")
            {
                native_host(hid, *p, true);
                require(original && original == &record["attempts"].back() && identifier(*original, "host_id") == hid &&
                        text(*original, "host_boot_id") == text(in, "host_boot_id") &&
                        identifier(*original, "current_sequence") == vm->history_sequence() && vm->get_hid() == hid &&
                        identifier(*original, "history_sequence") == identifier(in, "history_sequence") &&
                        number(*original, "current_history_stime", 1) == vm->get_history_stime() &&
                        vm->get_state() == VirtualMachine::ACTIVE &&
                        (text(*original, "phase") == "RUNNING" || text(*original, "phase") == "STARTING") &&
                        wire::hex64(text(in, "evidence_sha256")) &&
                        (text(*original, "runtime_sha256").empty() || text(*original, "runtime_sha256") == text(in, "evidence_sha256")),
                        "Running reconciliation differs from the original attempted writer");
                // Observation can complete physical accounting after a daemon
                // restart. It grants no new create, resume or reserve authority.
                (*original)["phase"] = "RUNNING"; (*original)["guard_complete"] = true;
                (*original)["runtime_sha256"] = text(in, "evidence_sha256");
                (*original)["observed_at"] = static_cast<std::int64_t>(std::time(nullptr));
                save(*vm, before, record, false);
            }
            else if (action == "STOPPED")
            {
                if (!original)
                {
                    // A crash can leave the durable DEPLOY ticket before the
                    // reservation. Root-observed closure may record only that
                    // exact current ticket; it cannot grant or invent a start.
                    wire::VMHistory pending;
                    require(wire::hex64(text(in, "evidence_sha256")) &&
                            vm->driver_request().operation == "DEPLOY" && vm->driver_request().token == token &&
                            vm->get_hid() == hid && vm->history_sequence() == identifier(in, "history_sequence") &&
                            unrecorded_target(*vm, *p, record, pending) && record["attempts"].size() < MAX_ATTEMPTS,
                            "Unreserved closure does not name the original native start ticket");
                    record.erase("poweroff_accounting");
                    record.erase("poweroff_closure");
                    auto guards = JSON::array();
                    for (const auto& prior : record["attempts"])
                        if (text(prior, "phase") != "STOPPED" && text(prior, "phase") != "EXCLUDED")
                            guards.push_back(attempt_identity(prior));
                    record["attempts"].push_back({{"host_id", hid}, {"host_boot_id", text(in, "host_boot_id")},
                        {"history_sequence", vm->history_sequence()}, {"history_stime", vm->get_history_stime()},
                        {"current_sequence", vm->history_sequence()}, {"current_history_stime", vm->get_history_stime()},
                        {"driver_token", token}, {"phase", "STOPPED"}, {"runtime_sha256", ""},
                        {"guard_tokens", guards}, {"guard_complete", false}, {"observed_at", 0},
                        {"closure_sha256", text(in, "evidence_sha256")}});
                    original = &record["attempts"].back();
                }
                if (original && text(*original, "phase") == "RESERVED")
                {
                    require(original == &record["attempts"].back() && text(*original, "host_boot_id").empty() &&
                            vm->get_hid() == hid && identifier(*original, "host_id") == hid &&
                            vm->history_sequence() == identifier(*original, "current_sequence") &&
                            vm->get_history_stime() == number(*original, "current_history_stime", 1) &&
                            vm->driver_request().operation == "DEPLOY" && vm->driver_request().token == token,
                            "Unconsumed reservation closure differs from the original native request");
                    // Actual root process/file closure can retire an unconsumed
                    // reservation. It never authorizes BEGIN on a replacement boot.
                    (*original)["host_boot_id"] = text(in, "host_boot_id");
                }
                require(original && identifier(*original, "host_id") == hid &&
                        text(*original, "host_boot_id") == text(in, "host_boot_id") &&
                        identifier(*original, "history_sequence") == identifier(in, "history_sequence") &&
                        text(*original, "phase") != "EXCLUDED" && text(*original, "phase") != "FENCED" &&
                        original->value("closure_source", "") != "PHYSICAL" &&
                        wire::hex64(text(in, "evidence_sha256")),
                        "Stopped acknowledgement must come from the original writer and boot");
                // Fresh local process/file closure is acknowledged only by the
                // root host agent. A new boot or a lost host must use fencing.
                (*original)["phase"] = "STOPPED";
                (*original)["observed_at"] = static_cast<std::int64_t>(std::time(nullptr));
                (*original)["closure_sha256"] = text(in, "evidence_sha256");
                if (record != before) save(*vm, before, record, false);
            }
            else throw std::runtime_error("Unknown shared security custody operation");
        }
        require(mutation.finish(0) == 0, "Native shared security publication is uncertain");
        response = status(*vm, p, record).dump(); error.clear(); return 0;
    }
    catch (const std::exception& e) { error = e.what(); return -1; }
}
}
