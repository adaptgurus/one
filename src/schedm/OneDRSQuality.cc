#include "OneDRSQuality.h"
#include "OneDRSAdmission.h"
#include "NebulaUtil.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace
{
class FD
{
public:
    explicit FD(int value = -1): value_(value) {}
    ~FD() { if (value_ >= 0) close(value_); }
    FD(const FD&) = delete;
    FD& operator=(const FD&) = delete;
    int get() const { return value_; }
    void reset(int value) { if (value_ >= 0) close(value_); value_ = value; }
private:
    int value_;
};

bool hex(const std::string& value, size_t size = 64)
{
    return value.size() == size && std::all_of(value.begin(), value.end(),
        [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool directory(int fd, bool leaf)
{
    struct stat st{};
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
        (leaf ? (st.st_uid == geteuid() && (st.st_mode & 07777) == 0700) :
                ((st.st_uid == 0 || st.st_uid == geteuid()) && !(st.st_mode & 0022)));
}

int open_root(const std::string& path)
{
    if (path.empty() || path[0] != '/' || path.back() == '/' || path.find("//") != std::string::npos) return -1;
    FD current(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory(current.get(), false)) return -1;
    size_t start = 1;
    while (start < path.size())
    {
        const auto end = path.find('/', start);
        const auto part = path.substr(start, end == std::string::npos ? end : end - start);
        if (part.empty() || part == "." || part == "..") return -1;
        const int child = openat(current.get(), part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (!directory(child, end == std::string::npos)) { if (child >= 0) close(child); return -1; }
        current.reset(child);
        if (end == std::string::npos) return fcntl(current.get(), F_DUPFD_CLOEXEC, 0);
        start = end + 1;
    }
    return -1;
}

bool private_file(int fd, unsigned long long limit)
{
    struct stat st{};
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_uid == geteuid() && (st.st_mode & 07777) == 0600 && st.st_nlink == 1 &&
        st.st_size >= 0 && static_cast<unsigned long long>(st.st_size) <= limit;
}

const std::set<std::string> FILES = {
    "input.bin", "input.json", "input.complete", "optimizer.claim", "config.bin",
    "decision.json", "solver-report.txt", "placements.json", "result.xml", "failure.json", "complete.json"
};

// Open a new directory description: dup() would share the directory offset
// and silently skip entries on the next accounting pass.
bool inventory(int root, unsigned long long& bytes, unsigned int& records)
{
    bytes = 0; records = 0;
    DIR* dirs = fdopendir(openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dirs) return false;
    bool ok = true;
    errno = 0;
    while (auto entry = readdir(dirs))
    {
        const std::string name(entry->d_name);
        if (name == "." || name == ".." || name == "store.lock") continue;
        if (!hex(name) || ++records > one_drs_quality::MAX_RECORDS) { ok = false; break; }
        FD record(openat(root, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!directory(record.get(), true)) { ok = false; break; }
        DIR* files = fdopendir(openat(record.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!files) { ok = false; break; }
        unsigned int count = 0;
        errno = 0;
        while (auto child = readdir(files))
        {
            const std::string file(child->d_name);
            if (file == "." || file == "..") continue;
            if (!FILES.count(file) || ++count > 12) { ok = false; break; }
            FD content(openat(record.get(), file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
            struct stat st{};
            if (!private_file(content.get(), one_drs_quality::MAX_INPUT_BYTES) || fstat(content.get(), &st) != 0)
            { ok = false; break; }
            bytes += static_cast<unsigned long long>(st.st_size);
            if (bytes > one_drs_quality::MAX_STORE) { ok = false; break; }
            errno = 0;
        }
        if (errno != 0) ok = false;
        closedir(files);
        if (!ok) break;
        errno = 0;
    }
    if (errno != 0) ok = false;
    closedir(dirs);
    return ok;
}

bool capacity(int root, size_t additional, bool new_record)
{
    unsigned long long bytes = 0; unsigned int records = 0;
    struct statvfs fs{};
    if (!inventory(root, bytes, records) || fstatvfs(root, &fs) != 0 || !fs.f_frsize) return false;
    const auto total = static_cast<unsigned long long>(fs.f_blocks) * fs.f_frsize;
    const auto available = static_cast<unsigned long long>(fs.f_bavail) * fs.f_frsize;
    const auto budget = std::min(one_drs_quality::MAX_STORE, total / 20);
    const auto floor = std::max(one_drs_quality::MIN_FREE, total / 100);
    return (!new_record || records < one_drs_quality::MAX_RECORDS) &&
        bytes <= budget && additional <= budget - bytes &&
        available >= floor && additional <= available - floor;
}

bool write_file(int root, int dir, const char* name, const std::string& value, size_t limit)
{
    if (value.size() > limit || !capacity(root, value.size(), false)) return false;
    FD fd(openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!private_file(fd.get(), limit)) return false;
    size_t offset = 0;
    while (offset < value.size())
    {
        const auto n = write(fd.get(), value.data() + offset, value.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        offset += static_cast<size_t>(n);
    }
    return fsync(fd.get()) == 0 && private_file(fd.get(), limit);
}

std::string identity_file(const char* path, size_t limit)
{
    FD fd(open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (fd.get() < 0) return "";
    std::string out(limit + 1, '\0');
    const auto n = read(fd.get(), &out[0], out.size());
    if (n <= 0 || static_cast<size_t>(n) > limit) return "";
    out.resize(static_cast<size_t>(n));
    if (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

std::string quote(const std::string& value)
{
    std::string out = "\"";
    for (unsigned char c : value)
    {
        if (c < 32 || c > 126) return "";
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out + '"';
}
}

bool one_drs_quality::Store::prepare(const std::string& original,
                                    const one_drs_admission::InputBinding& binding,
                                    const std::string& request_nonce,
                                    const std::string& template_sha256,
                                    std::string& error) const
{
    error = "Native decision evidence custody is unavailable";
    if (original.empty() || original.size() > MAX_INPUT_BYTES || binding.mode != "OPTIMIZE" ||
        binding.resource_id < 0 || !hex(binding.nonce) || !hex(binding.epoch) ||
        !hex(binding.instance) || !hex(binding.input_sha256) || !hex(template_sha256) ||
        (!request_nonce.empty() && !hex(request_nonce)) ||
        one_util::sha256_digest(original) != binding.input_sha256) return false;
    const auto machine = identity_file("/etc/machine-id", 64);
    const auto boot = identity_file("/proc/sys/kernel/random/boot_id", 64);
    auto boot_hex = boot;
    boot_hex.erase(std::remove(boot_hex.begin(), boot_hex.end(), '-'), boot_hex.end());
    const auto build = quote(GITVERSION);
    if (!hex(machine, 32) || boot.size() != 36 || !hex(boot_hex, 32) || build.empty() || build.size() > 258) return false;
    FD root(open_root(root_));
    if (root.get() < 0) return false;
    FD lock(openat(root.get(), "store.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600));
    if (!private_file(lock.get(), MAX_META) || flock(lock.get(), LOCK_EX | LOCK_NB) != 0 ||
        !capacity(root.get(), original.size() + MAX_META, true)) return false;
    if (mkdirat(root.get(), binding.nonce.c_str(), 0700) != 0) return false;
    FD dir(openat(root.get(), binding.nonce.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!directory(dir.get(), true) || fsync(root.get()) != 0) return false;
    const auto captured = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::ostringstream meta;
    meta << "{\"schema\":\"one-drs-quality-input/v1\",\"nonce\":\"" << binding.nonce
         << "\",\"epoch\":\"" << binding.epoch << "\",\"instance\":\"" << binding.instance
         << "\",\"input_sha256\":\"" << binding.input_sha256
         << "\",\"mode\":\"OPTIMIZE\",\"resource_id\":" << binding.resource_id
         << ",\"request_nonce\":\"" << request_nonce << "\",\"template_sha256\":\"" << template_sha256
         << "\",\"member_machine_id\":\"" << machine << "\",\"member_boot_id\":\"" << boot
         << "\",\"native_build\":" << build << ",\"native_pid\":" << getpid()
         << ",\"native_uid\":" << geteuid() << ",\"captured_unix_ns\":\"" << captured << "\"}\n";
    if (!write_file(root.get(), dir.get(), "input.bin", original, MAX_INPUT_BYTES) ||
        !write_file(root.get(), dir.get(), "input.json", meta.str(), MAX_META) ||
        !write_file(root.get(), dir.get(), "input.complete", one_util::sha256_digest(meta.str()) + "\n", 65) ||
        fsync(dir.get()) != 0 || fsync(root.get()) != 0) return false;
    error.clear();
    return true;
}
