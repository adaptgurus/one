#include "OneDRSAutomationRuntime.h"
#include <openssl/evp.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <iomanip>
#include <memory>
#include <set>
#include <sstream>
#include <unistd.h>

namespace one_drs_automation_runtime
{
namespace
{
constexpr size_t MAX_XML = 8U * 1024 * 1024;
constexpr size_t MAX_ENTRIES = 32768;
constexpr size_t MAX_FILE = 512U * 1024 * 1024;
constexpr uint64_t MAX_TOTAL = 2ULL * 1024 * 1024 * 1024;
struct FD
{
    int value = -1;
    explicit FD(int fd = -1): value(fd) {}
    ~FD() { if (value >= 0) close(value); }
    FD(const FD&) = delete;
    FD& operator=(const FD&) = delete;
};
struct CloseDirectory
{
    void operator()(DIR* directory) const { if (directory) closedir(directory); }
};
bool fail(std::string& error, const char* text)
{ error = text; return false; }
bool valid_path(const std::string& path)
{
    if (path.empty() || path.size() > 4096 || path[0] != '/' || path == "/" ||
        path.back() == '/' || path.find('\0') != std::string::npos) return false;
    std::istringstream input(path.substr(1)); std::string part;
    while (std::getline(input, part, '/'))
    {
        if (part.empty() || part == "." || part == "..") return false;
        for (unsigned char c: part) if (c < 32 || c >= 127) return false;
    }
    return true;
}
bool protected_stat(const struct stat& value, bool directory, bool root_only)
{
    return (directory ? S_ISDIR(value.st_mode) : S_ISREG(value.st_mode)) &&
        (value.st_uid == 0 || (!root_only && value.st_uid == geteuid())) &&
        !(value.st_mode & 0022) && (directory ||
        (value.st_nlink > 0 && uint64_t(value.st_nlink) <= MAX_ENTRIES &&
         (!root_only || value.st_nlink == 1)));
}
bool equal_stat(const struct stat& a, const struct stat& b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
        a.st_mode == b.st_mode && a.st_uid == b.st_uid && a.st_gid == b.st_gid &&
        a.st_nlink == b.st_nlink && a.st_size == b.st_size &&
        a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
        a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}
bool equal_custody(const struct stat& a, const struct stat& b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_mode == b.st_mode &&
        a.st_uid == b.st_uid && a.st_gid == b.st_gid;
}
int open_path(const std::string& path, bool directory, bool root_only,
              std::vector<Snapshot>* parents, std::string& error)
{
    if (!valid_path(path)) { fail(error, "Native qualification path is invalid"); return -1; }
    int parent = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) { fail(error, "Native qualification root is unavailable"); return -1; }
    std::string current, part; std::istringstream input(path.substr(1));
    while (std::getline(input, part, '/'))
    {
        struct stat before{};
        if (fstat(parent, &before) != 0 || !protected_stat(before, true, root_only))
        { close(parent); fail(error, "Native qualification ancestor custody is unsafe"); return -1; }
        if (parents) parents->push_back({current.empty() ? "/" : current, before, root_only, true});
        const bool last = input.peek() == EOF;
        const int next = openat(parent, part.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
            ((!last || directory) ? O_DIRECTORY : 0));
        struct stat after{}; const bool stable = fstat(parent, &after) == 0 && equal_custody(before, after);
        close(parent);
        if (next < 0 || !stable)
        { if (next >= 0) close(next); fail(error, "Native qualification path changed or is unavailable"); return -1; }
        parent = next; current += "/" + part;
    }
    struct stat value{};
    if (fstat(parent, &value) != 0 || !protected_stat(value, directory, root_only))
    { close(parent); fail(error, "Native qualification object custody is unsafe"); return -1; }
    return parent;
}
std::string finish(EVP_MD_CTX* context)
{
    unsigned char bytes[EVP_MAX_MD_SIZE]; unsigned int size = 0;
    if (EVP_DigestFinal_ex(context, bytes, &size) != 1 || size != 32) return {};
    std::ostringstream out; out << std::hex << std::setfill('0');
    for (unsigned i = 0; i < size; ++i) out << std::setw(2) << unsigned(bytes[i]);
    return out.str();
}
bool hash_file(const std::string& path, std::string& hash, Snapshot& snapshot,
               std::vector<Snapshot>& parents, uint64_t& total, std::string& error)
{
    FD file(open_path(path, false, false, &parents, error));
    if (file.value < 0) return false;
    struct stat before{}, after{};
    if (fstat(file.value, &before) != 0 || before.st_size < 0 || uint64_t(before.st_size) > MAX_FILE ||
        total > MAX_TOTAL - uint64_t(before.st_size))
        return fail(error, "Native runtime file exceeds qualification bounds");
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
        return fail(error, "Native runtime digest is unavailable");
    uint64_t count = 0; std::array<char, 65536> buffer;
    for (;;)
    {
        const auto n = read(file.value, buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail(error, "Native runtime file cannot be read");
        if (n == 0) break;
        count += n;
        if (count > MAX_FILE || EVP_DigestUpdate(context.get(), buffer.data(), n) != 1)
            return fail(error, "Native runtime digest is unavailable or unbounded");
    }
    if (fstat(file.value, &after) != 0 || !equal_stat(before, after) || count != uint64_t(before.st_size))
        return fail(error, "Native runtime file changed during qualification");
    hash = finish(context.get());
    if (hash.size() != 64) return fail(error, "Native runtime digest is unavailable");
    total += count; snapshot = {path, before, false}; return true;
}
bool absent(const std::string& path, std::vector<Snapshot>* parents, std::string& error)
{
    if (!valid_path(path)) return fail(error, "Native excluded import path is invalid");
    const auto slash = path.rfind('/');
    if (slash == 0) return fail(error, "Native excluded import path has no protected parent");
    const auto parent_path = path.substr(0, slash);
    FD parent(open_path(parent_path, true, false, parents, error));
    if (parent.value < 0) return false;
    struct stat before{}, after{}, child{};
    if (fstat(parent.value, &before) != 0)
        return fail(error, "Native excluded import parent is unavailable");
    errno = 0;
    const bool missing = fstatat(parent.value, path.substr(slash + 1).c_str(),
                                &child, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT;
    if (!missing || fstat(parent.value, &after) != 0 || !equal_custody(before, after))
        return fail(error, "Native runtime contains an excluded startup import path");
    if (parents) parents->push_back({parent_path, before, false, true});
    return true;
}
bool whitespace(const xmlChar* text)
{
    if (!text) return true;
    for (auto p = text; *p; ++p) if (*p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') return false;
    return true;
}
bool node_clean(xmlNodePtr node)
{ return node && node->type == XML_ELEMENT_NODE && !node->ns && !node->nsDef && !node->properties; }
bool scalar(xmlNodePtr node, std::string& value)
{
    if (!node_clean(node)) return false;
    value.clear();
    for (auto child = node->children; child; child = child->next)
    { if (child->type != XML_TEXT_NODE || !child->content) return false; value += reinterpret_cast<const char*>(child->content); }
    return true;
}
std::vector<xmlNodePtr> children(xmlNodePtr root, bool& ok)
{
    std::vector<xmlNodePtr> result; ok = node_clean(root);
    for (auto n = root ? root->children : nullptr; n && ok; n = n->next)
    {
        if (n->type == XML_TEXT_NODE && whitespace(n->content)) continue;
        if (!node_clean(n)) { ok = false; break; }
        result.push_back(n);
    }
    return result;
}
using Doc = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;
Doc document(const std::string& bytes, const char* name)
{
    Doc doc(nullptr, xmlFreeDoc);
    if (bytes.empty() || bytes.size() > MAX_XML || bytes.find('\0') != std::string::npos ||
        bytes.find("<!DOCTYPE") != std::string::npos || bytes.find("<!ENTITY") != std::string::npos) return doc;
    doc.reset(xmlReadMemory(bytes.data(), bytes.size(), "native-release.xml", nullptr,
                           XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING));
    if (!doc || doc->intSubset || doc->extSubset) { doc.reset(); return doc; }
    auto root = xmlDocGetRootElement(doc.get());
    if (!node_clean(root) || !xmlStrEqual(root->name, BAD_CAST name)) { doc.reset(); return doc; }
    for (auto n = doc->children; n; n = n->next)
        if (n != root && (n->type != XML_TEXT_NODE || !whitespace(n->content))) { doc.reset(); break; }
    return doc;
}
bool fields(xmlNodePtr root, const std::vector<std::string>& names, std::vector<std::string>& values)
{
    bool ok; const auto nodes = children(root, ok);
    if (!ok || nodes.size() != names.size()) return false;
    values.resize(names.size());
    for (size_t i = 0; i < names.size(); ++i)
        if (!xmlStrEqual(nodes[i]->name, BAD_CAST names[i].c_str()) || !scalar(nodes[i], values[i])) return false;
    return true;
}
bool number(const std::string& text, uint64_t maximum, uint64_t& value)
{
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) return false;
    value = 0;
    for (char c: text)
    {
        if (c < '0' || c > '9' || uint64_t(c - '0') > maximum ||
            value > (maximum - unsigned(c - '0')) / 10) return false;
        value = value * 10 + unsigned(c - '0');
    }
    return value <= maximum;
}
bool hash_valid(const std::string& text)
{ return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == std::string::npos; }
bool under(const std::string& path, const std::string& root)
{ return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/'); }
bool walk(const std::string& path, std::map<std::string, bool>& found,
          std::vector<Snapshot>* snapshots, unsigned depth, std::string& error)
{
    if (depth > 48 || found.size() >= MAX_ENTRIES) return fail(error, "Native runtime directory exceeds qualification bounds");
    FD fd(open_path(path, true, false, nullptr, error));
    if (fd.value < 0) return false;
    struct stat before{}, after{};
    if (fstat(fd.value, &before) != 0) return fail(error, "Native runtime directory is unavailable");
    if (!found.emplace(path, true).second) return fail(error, "Native runtime roots overlap");
    if (snapshots) snapshots->push_back({path, before, false});
    FD scan(openat(fd.value, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (scan.value < 0) return fail(error, "Native runtime directory cannot be enumerated");
    DIR* directory = fdopendir(scan.value);
    if (!directory) return fail(error, "Native runtime directory cannot be enumerated");
    scan.value = -1;
    std::unique_ptr<DIR, CloseDirectory> owner(directory);
    std::vector<std::string> names;
    for (;;)
    {
        errno = 0; const auto* entry = readdir(directory);
        if (!entry) { if (errno) return fail(error, "Native runtime directory read failed"); break; }
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (names.size() + found.size() >= MAX_ENTRIES) return fail(error, "Native runtime directory exceeds qualification bounds");
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    for (const auto& name: names)
    {
        struct stat value{};
        if (fstatat(fd.value, name.c_str(), &value, AT_SYMLINK_NOFOLLOW) != 0)
            return fail(error, "Native runtime membership changed");
        const std::string child = path + "/" + name;
        if (!valid_path(child)) return fail(error, "Native runtime member path is invalid");
        if (S_ISDIR(value.st_mode))
        { if (!walk(child, found, snapshots, depth + 1, error)) return false; }
        else if (protected_stat(value, false, false))
        { if (!found.emplace(child, false).second) return fail(error, "Native runtime member is duplicated"); }
        else return fail(error, "Native runtime contains an unsafe or unsupported entry");
    }
    if (fstat(fd.value, &after) != 0 || !equal_stat(before, after))
        return fail(error, "Native runtime directory changed during qualification");
    return true;
}
}
Profile Profile::production()
{
    return {"EL9_PY312_V1", "/var/lib/one/remotes/scheduler/one_drs/optimize",
        "/usr/bin/python3.12", "/usr/lib64/libpython3.12.so.1.0",
        "/etc/one/schedulers/one_drs.conf",
        "/usr/lib/one/python/pulp/solverdir/cbc/linux/i64/cbc",
        {"/var/lib/one/remotes/scheduler/one_drs", "/usr/lib/one/python",
         "/usr/lib64/python3.12", "/usr/lib/python3.12", "/usr/lib/one/ruby"},
        {"/usr/lib/one/mads/one_sched_qualified.rb", "/usr/lib/one/mads/one_sched.rb"},
        {"/usr/lib64/python312.zip"}, true};
}
std::string sha256(const std::string& bytes)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(context.get(), bytes.data(), bytes.size()) != 1) return {};
    return finish(context.get());
}
bool read_file(const std::string& path, size_t limit, bool root_only,
               std::string& bytes, std::vector<Snapshot>& snapshots, std::string& error)
{
    FD file(open_path(path, false, root_only, &snapshots, error));
    if (file.value < 0) return false;
    struct stat before{}, after{};
    if (fstat(file.value, &before) != 0 || before.st_size <= 0 || uint64_t(before.st_size) > limit)
        return fail(error, "Native qualification file size is invalid");
    bytes.resize(before.st_size); size_t offset = 0;
    while (offset < bytes.size())
    {
        const auto n = read(file.value, &bytes[offset], bytes.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail(error, "Native qualification file cannot be read");
        offset += n;
    }
    char extra;
    if (read(file.value, &extra, 1) != 0 || fstat(file.value, &after) != 0 || !equal_stat(before, after))
        return fail(error, "Native qualification file changed during reading");
    snapshots.push_back({path, before, root_only}); return true;
}
bool same_snapshot(const Snapshot& snapshot, std::string& error)
{
    FD file(snapshot.path == "/" ? open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC) :
        open_path(snapshot.path, S_ISDIR(snapshot.value.st_mode), snapshot.root_only, nullptr, error));
    if (file.value < 0) return false;
    struct stat now{};
    if (fstat(file.value, &now) != 0 || !(snapshot.custody_only ?
        equal_custody(now, snapshot.value) : equal_stat(now, snapshot.value)))
        return fail(error, "Native qualification runtime or release record changed; reviewed restart required");
    return true;
}
bool Witness::current(std::string& error) const
{
    for (const auto& path: absent_paths) if (!absent(path, nullptr, error)) return false;
    for (const auto& value: snapshots) if (!same_snapshot(value, error)) return false;
    std::map<std::string, bool> actual;
    for (const auto& root: trees) if (!walk(root, actual, nullptr, 0, error)) return false;
    if (actual != membership) return fail(error, "Native qualified runtime membership changed");
    // A membership-only walk cannot detect an in-place write. Bracket it with
    // the same immutable file/custody observations before accepting the result.
    for (const auto& value: snapshots) if (!same_snapshot(value, error)) return false;
    for (const auto& path: absent_paths) if (!absent(path, nullptr, error)) return false;
    error.clear(); return true;
}
bool capture(const std::string& manifest_xml, const std::string& expected_config,
             const Profile& profile, Witness& witness, std::string& error)
{
    auto doc = document(manifest_xml, "ONE_DRS_AUTOMATION_RUNTIME");
    if (!doc || !hash_valid(expected_config)) return fail(error, "Native runtime manifest is invalid");
    bool ok; auto nodes = children(xmlDocGetRootElement(doc.get()), ok);
    const std::array<const char*, 6> names = {"VERSION", "PROFILE", "ENTRYPOINT", "INTERPRETER", "SOLVER", "ENTRIES"};
    if (!ok || nodes.size() != names.size()) return fail(error, "Native runtime manifest fields are invalid");
    std::array<std::string, 5> values;
    for (size_t i = 0; i < names.size(); ++i)
        if (!xmlStrEqual(nodes[i]->name, BAD_CAST names[i]) || (i < values.size() && !scalar(nodes[i], values[i])))
            return fail(error, "Native runtime manifest fields are invalid");
    if (values[0] != "1" || values[1] != profile.name || values[2] != profile.entrypoint ||
        values[3] != profile.interpreter || values[4] != profile.solver || !valid_path(values[4]))
        return fail(error, "Native runtime manifest profile does not match this installation");
    std::set<std::string> singles = {profile.interpreter, profile.python_library, values[4]};
    singles.insert(profile.required_files.begin(), profile.required_files.end());
    std::map<std::string, std::vector<std::string>> expected;
    const auto entries = children(nodes[5], ok);
    if (!ok || entries.empty() || entries.size() > MAX_ENTRIES) return fail(error, "Native runtime manifest entries are invalid");
    std::string previous;
    for (auto entry: entries)
    {
        std::vector<std::string> row;
        if (!xmlStrEqual(entry->name, BAD_CAST "ENTRY") ||
            !fields(entry, {"PATH", "TYPE", "SHA256", "MODE", "UID", "GID", "LINKS"}, row) ||
            !valid_path(row[0]) || (!previous.empty() && row[0] <= previous) ||
            (row[1] != "FILE" && row[1] != "DIRECTORY") ||
            (row[1] == "FILE" ? !hash_valid(row[2]) : !row[2].empty()))
            return fail(error, "Native runtime manifest entry is not canonical");
        bool included = singles.count(row[0]);
        for (const auto& root: profile.trees) included = included || under(row[0], root);
        uint64_t mode, uid, gid, links;
        if (!included || !number(row[3], 07777, mode) || !number(row[4], UINT_MAX, uid) ||
            !number(row[5], UINT_MAX, gid) || !number(row[6], MAX_ENTRIES, links) || links == 0)
            return fail(error, "Native runtime entry scope or identity is invalid");
        previous = row[0]; expected.emplace(row[0], row);
    }
    auto required_files = singles; required_files.insert(profile.entrypoint);
    for (const auto& required: required_files)
        if (!expected.count(required) || expected.at(required)[1] != "FILE")
            return fail(error, "Native runtime manifest omits a required executable or library");
    Witness candidate; candidate.manifest_sha256 = sha256(manifest_xml); candidate.trees = profile.trees;
    candidate.profile = profile.name;
    candidate.solver_entry = expected.at(profile.solver);
    candidate.required_entries = {{"INTERPRETER", expected.at(profile.interpreter)},
        {"PYTHON_LIBRARY", expected.at(profile.python_library)},
        {"ENTRYPOINT", expected.at(profile.entrypoint)}, {"SOLVER", expected.at(profile.solver)}};
    candidate.absent_paths = profile.absent_paths;
    candidate.require_qualified_driver = profile.require_qualified_driver;
    for (const auto& path: profile.absent_paths)
        if (!absent(path, &candidate.snapshots, error)) return false;
    for (const auto& root: profile.trees)
        if (!walk(root, candidate.membership, nullptr, 0, error)) return false;
    std::map<std::string, bool> complete = candidate.membership;
    for (const auto& single: singles) complete.emplace(single, false);
    if (complete.size() != expected.size()) return fail(error, "Native runtime manifest membership is incomplete");
    uint64_t total = 0;
    std::map<std::pair<dev_t, ino_t>, std::pair<size_t, nlink_t>> hardlinks;
    for (const auto& item: complete)
    {
        auto row = expected.find(item.first);
        if (row == expected.end() || (row->second[1] == "DIRECTORY") != item.second)
            return fail(error, "Native runtime manifest membership does not match actual files");
        Snapshot value; std::string hash;
        if (item.second)
        {
            FD fd(open_path(item.first, true, false, &candidate.snapshots, error));
            if (fd.value < 0) return false;
            if (fstat(fd.value, &value.value) != 0) return fail(error, "Native runtime directory is unavailable");
            value.path = item.first;
        }
        else if (!hash_file(item.first, hash, value, candidate.snapshots, total, error)) return false;
        const auto& row_values = row->second;
        if (hash != row_values[2] || std::to_string(value.value.st_mode & 07777) != row_values[3] ||
            std::to_string(value.value.st_uid) != row_values[4] || std::to_string(value.value.st_gid) != row_values[5] ||
            std::to_string(value.value.st_nlink) != row_values[6])
            return fail(error, "Native runtime content or file identity differs from qualification");
        if (!item.second)
        {
            const auto identity = std::make_pair(value.value.st_dev, value.value.st_ino);
            auto found = hardlinks.find(identity);
            if (found == hardlinks.end()) hardlinks.emplace(identity, std::make_pair(1, value.value.st_nlink));
            else
            {
                if (found->second.second != value.value.st_nlink)
                    return fail(error, "Native runtime hardlink identity changed during qualification");
                ++found->second.first;
            }
        }
        candidate.snapshots.push_back(value);
    }
    for (const auto& group: hardlinks)
        if (group.second.first != group.second.second)
            return fail(error, "Native runtime has an unqualified hardlink alias outside the complete manifest");
    std::string config, entry;
    if (!read_file(profile.config, 1024 * 1024, true, config, candidate.snapshots, error) ||
        (candidate.config_sha256 = sha256(config)) != expected_config)
        return fail(error, "Native optimizer configuration differs from qualification");
    if (!read_file(profile.entrypoint, 1024 * 1024, false, entry, candidate.snapshots, error)) return false;
    const auto line = entry.substr(0, entry.find('\n'));
    if (line != "#!" + profile.interpreter && line != "#!" + profile.interpreter + " -B")
        return fail(error, "Native optimizer interpreter is not the qualified absolute interpreter");
    if (!candidate.current(error)) return false;
    std::map<std::string, Snapshot> unique;
    for (const auto& value: candidate.snapshots)
    {
        auto old = unique.find(value.path);
        if (old == unique.end()) { unique.emplace(value.path, value); continue; }
        const bool custody_only = old->second.custody_only || value.custody_only;
        if (!(custody_only ? equal_custody(old->second.value, value.value) : equal_stat(old->second.value, value.value)))
            return fail(error, "Native runtime ancestor changed during qualification");
        const bool require_root = old->second.root_only || value.root_only;
        if (old->second.custody_only && !value.custody_only) old->second = value;
        old->second.root_only = require_root;
    }
    candidate.snapshots.clear();
    for (const auto& value: unique) candidate.snapshots.push_back(value.second);
    witness = std::move(candidate); error.clear(); return true;
}
bool parse_policies(const std::string& xml, std::map<int, std::string>& policies, std::string& error)
{
    auto doc = document(xml, "ONE_DRS_AUTOMATION_POLICIES");
    if (!doc) return fail(error, "Native qualification policy set is invalid");
    bool ok; auto nodes = children(xmlDocGetRootElement(doc.get()), ok); std::string version;
    if (!ok || nodes.size() != 2 || !xmlStrEqual(nodes[0]->name, BAD_CAST "VERSION") ||
        !scalar(nodes[0], version) || version != "1" || !xmlStrEqual(nodes[1]->name, BAD_CAST "CLUSTERS"))
        return fail(error, "Native qualification policy fields are invalid");
    auto clusters = children(nodes[1], ok);
    if (!ok || clusters.empty() || clusters.size() > 128) return fail(error, "Native qualification cluster policies are invalid");
    std::map<int, std::string> candidate; int previous = -1;
    for (auto node: clusters)
    {
        std::vector<std::string> row; uint64_t id;
        if (!xmlStrEqual(node->name, BAD_CAST "CLUSTER") || !fields(node, {"ID", "POLICY_SHA256"}, row) ||
            !number(row[0], INT_MAX, id) || int(id) <= previous || !hash_valid(row[1]))
            return fail(error, "Native qualification policy identity is not canonical");
        previous = int(id); candidate.emplace(previous, row[1]);
    }
    policies = std::move(candidate); error.clear(); return true;
}
}
