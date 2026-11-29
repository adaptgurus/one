#include "OneDRSSharedSecurity.h"
#include "OneDRSFenceProof.h"
#include "OneDRSFencedRecovery.h"
#include "OneDRSAdmission.h"
#include "OneDRSNativeContext.h"
#include "NativeDriverRequest.h"
#include "Nebula.h"
#include "HostPool.h"
#include "VirtualMachinePool.h"
#include "VirtualMachine.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdint>
#include <climits>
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
    require(!enabled || !catalog_sha.empty(), config_error.c_str());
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

JSON load(const VirtualMachine& vm)
{
    std::string raw;
    require(Nebula::instance().select_sys_attribute(record_key(vm), raw) == 0,
            "Native shared security custody cannot be read");
    if (raw.empty()) return nullptr;
    auto j = exact_json(raw, MAX_RECORD);
    require(keys(j, {"schema", "vm_id", "vm_stime", "profile_sha256", "enrollment_id", "state_generation",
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
        require(keys(a, {"host_id", "host_boot_id", "history_sequence", "history_stime", "current_sequence",
                        "current_history_stime", "driver_token", "phase", "runtime_sha256", "guard_tokens", "guard_complete",
                        "observed_at", "closure_sha256"}) &&
                identifier(a, "history_sequence") >= sequence && identifier(a, "current_sequence") >= identifier(a, "history_sequence") &&
                wire::uuid(text(a, "host_boot_id")) && wire::hex64(text(a, "driver_token")) &&
                tokens.insert(text(a, "driver_token")).second &&
                (text(a, "phase") == "STARTING" || text(a, "phase") == "RUNNING" ||
                 text(a, "phase") == "STOPPED" || text(a, "phase") == "EXCLUDED") &&
                (text(a, "runtime_sha256").empty() || wire::hex64(text(a, "runtime_sha256"))) &&
                number(a, "observed_at") >= 0 &&
                (text(a, "closure_sha256").empty() || wire::hex64(text(a, "closure_sha256"))) &&
                (text(a, "phase") != "STOPPED" || wire::hex64(text(a, "closure_sha256"))) &&
                a["guard_complete"].is_boolean() &&
                (text(a, "phase") != "RUNNING" || (wire::hex64(text(a, "runtime_sha256")) && a["guard_complete"] == true)) &&
                a["guard_tokens"].is_array() && a["guard_tokens"].size() <= MAX_ATTEMPTS,
                "Invalid native writer attempt lineage");
        sequence = identifier(a, "history_sequence"); identifier(a, "host_id"); number(a, "history_stime", 1);
        number(a, "current_history_stime", 1);
        std::set<std::string> guards;
        for (const auto& guard : a["guard_tokens"])
            require(guard.is_string() && tokens.count(guard.get<std::string>()) && guard != a["driver_token"] &&
                    guards.insert(guard.get<std::string>()).second, "Writer guard does not name an earlier original attempt");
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
    require(one_drs_fenced_recovery::configured_host_identity(hid, text(*hp, "uuid"), text(*hp, "incarnation"), error), error.c_str());
    require(number(hp->at("runtime"), "qualified_until", 1) > std::time(nullptr),
            "Host shared-state runtime qualification expired");
    if (target) require(h->get_state() == Host::MONITORED, "Shared-state target is not MONITORED");
}

std::int64_t excluded_writers(const JSON& record, int target, const std::string& token)
{
    auto until = number(catalog, "valid_until", 1);
    std::map<int, std::string> required;
    std::set<std::string> guarded;
    // A failed start does not discharge its own predecessor barriers. Keep
    // those original writers in the next transfer until a target has actually
    // reached the observed RUNNING boundary. Iteration follows a bounded DAG.
    for (auto it = record.at("attempts").rbegin(); it != record.at("attempts").rend(); ++it)
    {
        const auto& a = *it;
        if ((text(a, "phase") != "EXCLUDED" || guarded.count(text(a, "driver_token"))) && a["guard_complete"] == false)
            for (const auto& g : a["guard_tokens"]) guarded.insert(g.get<std::string>());
    }
    for (const auto& a : record.at("attempts"))
    {
        const auto phase = text(a, "phase");
        if (phase == "STOPPED" || (phase == "EXCLUDED" && !guarded.count(text(a, "driver_token"))) ||
            text(a, "driver_token") == token) continue;
        const int hid = identifier(a, "host_id");
        require(hid != target, "An unresolved earlier writer on this target needs explicit stopped reconciliation");
        const auto boot = text(a, "host_boot_id");
        require(!required.count(hid) || required[hid] == boot, "Prior writer boot identities are ambiguous");
        required[hid] = boot;
    }
    for (const auto& entry : required)
    {
        std::int64_t expires = 0; std::string error;
        require(one_drs_fenced_recovery::physical_hold(entry.first, entry.second, target, expires, error), error.c_str());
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
    require(admission.valid(), admission.error().c_str());
    if (admission.protected_action())
    {
        std::string error;
        require(admission.next_dispatch(error), error.c_str());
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
        {"driver_pending", vm.driver_request_pending()}, {"deploy_id", vm.get_deploy_id()},
        {"profile_sha256", p ? wire::sha256(p->dump()) : ""}, {"expires_at", expires}, {"record", record}};
}

void save(const VirtualMachine& vm, const JSON& before, const JSON& after, bool boot_transition)
{
    const auto raw = after.dump();
    require(raw.size() <= MAX_RECORD, "Shared security custody record reached its bound");
    std::string error;
    require(one_drs_admission::persist_shared_security(vm, before.is_null() ? "" : before.dump(), raw,
                                                      boot_transition, error), error.c_str());
}
}

Result security_supported(const VirtualMachine& vm, int hid, std::string& error)
{
    try
    {
        JSON record;
        const auto p = profile(vm, record);
        if (!p) return ABSENT;
        fresh_profile();
        require(!record.is_null() && !record["attempts"].empty(), "VM has no pre-failure continuous shared-state writer custody");
        native_host(hid, *p, false);
        const auto& owner = record["attempts"].back();
        int source_seq = -1; time_t source_stime = 0;
        const bool admitted = vm.fenced_admission_source(source_seq, source_stime);
        const int expected_seq = admitted ? source_seq : vm.history_sequence();
        const int expected_hid = admitted ? vm.get_previous_hid() : vm.get_hid();
        require(identifier(owner, "current_sequence") == expected_seq && identifier(owner, "host_id") == expected_hid &&
                (text(owner, "phase") == "RUNNING" || text(owner, "phase") == "STARTING" || text(owner, "phase") == "STOPPED") &&
                vm.get_deploy_id() == text(*p, "uuid"), "Native recovery does not match the latest durable writer history");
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
        if (action == "cold-migrate")
            require(!record.is_null() && !record["attempts"].empty() && vm.get_state() == VirtualMachine::POWEROFF &&
                    text(record["attempts"].back(), "phase") == "STOPPED", "Cold movement requires acknowledged original writer closure");
        if (action == "fenced-migrate")
            require(vm.get_state() == VirtualMachine::ACTIVE && vm.get_lcm_state() == VirtualMachine::UNKNOWN,
                    "Fenced movement requires the native UNKNOWN origin");
        if (action == "resume") require(vm.get_state() != VirtualMachine::SUSPENDED, "Saved memory is outside current-state custody");
        if (action == "terminate" || action == "terminate-hard")
            require(!record.is_null() && !record["attempts"].empty() && vm.get_state() == VirtualMachine::POWEROFF &&
                    text(record["attempts"].back(), "phase") == "STOPPED", "Retirement requires acknowledged original writer closure");
        if (action == "TRANSFER")
        {
            if (!record.is_null() && !record["attempts"].empty() && text(record["attempts"].back(), "phase") == "STOPPED" &&
                (vm.get_lcm_state() == VirtualMachine::EPILOG || vm.get_lcm_state() == VirtualMachine::CLEANUP_DELETE)) return true;
            require(vm.hasPreviousHistory() && vm.get_tm_mad() == "shared" && vm.get_ds_id() == vm.get_previous_ds_id() &&
                    (vm.get_lcm_state() == VirtualMachine::PROLOG_MIGRATE_UNKNOWN ||
                     vm.get_lcm_state() == VirtualMachine::PROLOG_MIGRATE_POWEROFF),
                    "Shared-state transfer cannot copy or roll back the enrolled current disks");
            return true;
        }
        if (action == "CLEANUP")
            return !record.is_null() && !record["attempts"].empty() && text(record["attempts"].back(), "phase") == "STOPPED" &&
                   (vm.get_state() == VirtualMachine::DONE || vm.get_lcm_state() == VirtualMachine::CLEANUP_DELETE);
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
        // The existing canonical no-driver cancellation remains available.
        if (operation == 0 && vm.capacity_admission_pending() && !vm.driver_request_pending()) return true;
        require(!record.is_null() && !record["attempts"].empty(), "Recovery cannot invent an enrolled writer outcome");
        const auto& a = record["attempts"].back();
        require(identifier(a, "host_id") == vm.get_hid() && identifier(a, "current_sequence") == vm.history_sequence() &&
                number(a, "current_history_stime", 1) == vm.get_history_stime(), "Recovery refers to another original writer history");
        if (operation == 2)
            require(!vm.driver_request_pending() && text(a, "phase") == "STOPPED", "Retry requires acknowledged writer closure");
        else if (operation == 3 || operation == 5)
            require(!vm.driver_request_pending() && vm.get_state() == VirtualMachine::POWEROFF && text(a, "phase") == "STOPPED",
                    "Retirement requires the original closed and powered-off writer");
        else
        {
            require(operation == 0 || operation == 1, "Recovery cannot recreate an enrolled VM generation");
            std::string why;
            require(reconciled_driver(vm, why) == PRESENT, why.c_str());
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
                (text(owner, "phase") == "RUNNING" || text(owner, "phase") == "STARTING"),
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
        if (action != "STOPPED") profile(*vm, record);
        else require(!record.is_null() && text(record, "profile_sha256") == wire::sha256(p->dump()),
                     "Stopped reconciliation requires the original protected profile");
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
                    require(!original && record["attempts"].size() < MAX_ATTEMPTS, "Original writer attempt already consumed; reconcile it");
                    if (record["attempts"].empty())
                        require(hid == identifier(*p, "source_host_id") &&
                                text(in, "host_boot_id") == text(record, "enrollment_boot_id") &&
                                vm->history_sequence() == identifier(*p, "source_history_sequence") + 1,
                                "First shared-state boot must consume its original stopped-source enrollment");
                    else require(vm->history_sequence() >= identifier(record["attempts"].back(), "current_sequence"),
                                 "Native history moved backwards across writer custody");
                    // Never erase prior attempts. Fresh barriers authorize the
                    // transfer; the record persists their exclusion before the
                    // target can execute any guest instruction.
                    auto guards = JSON::array();
                    for (auto& a : record["attempts"])
                        if (text(a, "phase") != "STOPPED" && text(a, "phase") != "EXCLUDED")
                        { guards.push_back(a["driver_token"]); a["phase"] = "EXCLUDED"; }
                    record["attempts"].push_back({{"host_id", hid}, {"host_boot_id", text(in, "host_boot_id")},
                        {"history_sequence", vm->history_sequence()}, {"history_stime", vm->get_history_stime()},
                        {"current_sequence", vm->history_sequence()}, {"current_history_stime", vm->get_history_stime()},
                        {"driver_token", token}, {"phase", "STARTING"}, {"runtime_sha256", ""},
                        {"guard_tokens", guards}, {"guard_complete", false}, {"observed_at", 0}, {"closure_sha256", ""}});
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
                require(original && identifier(*original, "host_id") == hid &&
                        text(*original, "host_boot_id") == text(in, "host_boot_id") &&
                        identifier(*original, "history_sequence") == identifier(in, "history_sequence") &&
                        text(*original, "phase") != "EXCLUDED" && wire::hex64(text(in, "evidence_sha256")),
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
