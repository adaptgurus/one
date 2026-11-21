#include "OneDRSQualifiedDriver.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <poll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

// Owned by OneDRSAutomation. The declaration also lets the isolated component
// fixture provide this exact interface without creating any release authority.
namespace one_drs_automation
{
bool prepare_qualified_driver(std::string& record_sha256, std::string& error);
}

namespace one_drs_qualified_driver
{
namespace
{
const std::string executable = "/usr/bin/ruby";
const std::string argument_text =
    "--disable-gems --disable-rubyopt /usr/lib/one/mads/one_sched_qualified.rb";
struct State
{
    enum class Phase { EMPTY, PREPARING, PREPARED, SPAWNED, READY };
    std::mutex mutex;
    std::uint64_t selection = 0;
    std::uint64_t generation = 0;
    bool fixed = false;
    bool bound = false;
    Phase phase = Phase::EMPTY;
    const Launch* owner = nullptr;
    pid_t child = -1;
    int pidfd = -1;
    std::string record;
};
State state;

bool fail(std::string& error, const char* message)
{
    error = message;
    return false;
}

bool digest(const std::string& value)
{
    if (value.size() != 64) return false;
    for (char c : value)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

void clear()
{
    state.phase = State::Phase::EMPTY;
    state.owner = nullptr;
    state.child = -1;
    if (state.pidfd >= 0) close(state.pidfd);
    state.pidfd = -1;
    state.record.clear();
}

bool advance(std::uint64_t& value)
{
    if (value == std::numeric_limits<std::uint64_t>::max())
    {
        state.fixed = false;
        clear();
        return false;
    }
    ++value;
    return true;
}

std::string field(const Configuration& value, const char* name)
{
    auto i = value.find(name);
    return i == value.end() ? std::string() : i->second;
}

bool requests_profile(const Configuration& value)
{
    const auto command = field(value, "EXECUTABLE");
    const auto args = field(value, "ARGUMENTS");
    return command == executable || command.find("one_sched_qualified") != std::string::npos ||
        args.find("one_sched_qualified") != std::string::npos;
}

bool child_running(pid_t child)
{
    if (child <= 0) return false;
    siginfo_t info{};
    int rc;
    do { rc = waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOHANG | WNOWAIT); }
    while (rc < 0 && errno == EINTR);
    // Initial ownership check only. The stable lifetime identity used after
    // this point is a pidfd, not the numeric PID.
    return rc == 0 && info.si_pid == 0;
}

bool alive(int fd)
{
    struct pollfd item{fd, POLLIN, 0};
    int rc;
    do { rc = poll(&item, 1, 0); } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

bool prepare_record(std::string& record, std::string& error)
{
    record.clear();
    if (!one_drs_automation::prepare_qualified_driver(record, error)) return false;
    if (!record.empty() && !digest(record))
        return fail(error, "Native qualified driver record identity is invalid");
    if (!record.empty())
    {
        // A clean child environment cannot undo loader influence on an already
        // running native parent. Refuse production authority in this case.
        for (char** entry = environ; entry && *entry; ++entry)
            if (std::strncmp(*entry, "LD_", 3) == 0)
                return fail(error, "Native startup loader environment is unsupported for production qualification");
        for (const char* name : {"GLIBC_TUNABLES", "GCONV_PATH", "LOCPATH"})
            if (std::getenv(name) != nullptr)
                return fail(error, "Native startup loader environment is unsupported for production qualification");
    }
    return true;
}
}

const std::vector<std::string>& arguments()
{
    static const std::vector<std::string> values = {executable, "--disable-gems", "--disable-rubyopt",
        "/usr/lib/one/mads/one_sched_qualified.rb"};
    return values;
}

const std::vector<std::string>& environment()
{
    static const std::vector<std::string> values = {"PATH=/usr/bin:/bin", "LANG=C", "LC_ALL=C"};
    return values;
}

bool fixed_request(const std::string& command, const std::string& args)
{
    return command == executable && args == argument_text;
}

Selection select(const std::vector<Configuration>& configurations, std::string& error)
{
    std::lock_guard<std::mutex> lock(state.mutex);
    clear();
    state.fixed = false;
    state.bound = false;
    if (!advance(state.selection) || !advance(state.generation))
    {
        fail(error, "Native qualified driver generation is exhausted");
        return Selection::INVALID;
    }
    bool requested = false;
    for (const auto& value : configurations) requested = requested || requests_profile(value);
    if (!requested) return Selection::LEGACY;
    if (configurations.size() != 1 ||
        !fixed_request(field(configurations.front(), "EXECUTABLE"), field(configurations.front(), "ARGUMENTS")))
    {
        fail(error, "Production scheduler requires one exact fixed driver vector");
        return Selection::INVALID;
    }
    for (const auto& entry : configurations.front())
    {
        if (entry.first == "EXECUTABLE" || entry.first == "ARGUMENTS") continue;
        if (entry.first == "THREADS" && entry.second == "0") continue;
        fail(error, "Production scheduler driver has unsupported configuration fields");
        return Selection::INVALID;
    }
    state.fixed = true;
    return Selection::FIXED;
}

std::shared_ptr<Launch> bind()
{
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto selected = state.fixed && !state.bound ? state.selection : 0;
    if (selected != 0) state.bound = true;
    return std::make_shared<Launch>(selected);
}

Launch::~Launch()
{
    invalidate();
}

bool Launch::prepare(std::string& error)
{
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.fixed || selected_ == 0 || selected_ != state.selection)
            return fail(error, "Native qualified driver does not match the loaded scheduler selection");
        clear();
        if (!advance(state.generation))
            return fail(error, "Native qualified driver generation is exhausted");
        generation_ = state.generation;
        state.owner = this;
        state.phase = State::Phase::PREPARING;
    }
    std::string record;
    if (!prepare_record(record, error)) { invalidate(); return false; }
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.fixed || state.selection != selected_ || state.owner != this || state.generation != generation_ ||
        state.phase != State::Phase::PREPARING)
        return fail(error, "Native qualified driver launch was invalidated before spawn");
    state.record = record;
    state.phase = State::Phase::PREPARED;
    return true;
}

bool Launch::spawned(pid_t child, std::string& error)
{
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.fixed || state.selection != selected_ || state.owner != this || state.generation != generation_ ||
        state.phase != State::Phase::PREPARED)
        return fail(error, "Native qualified child does not belong to a prepared generation");
    if (!child_running(child))
        return fail(error, "Native qualified child is not owned and running");
    const int fd = static_cast<int>(syscall(SYS_pidfd_open, child, 0));
    if (fd < 0 || !alive(fd))
    {
        if (fd >= 0) close(fd);
        return fail(error, "Native qualified child lifetime identity is unavailable");
    }
    state.child = child;
    state.pidfd = fd;
    state.phase = State::Phase::SPAWNED;
    return true;
}

bool Launch::initialized(pid_t child, std::string& error)
{
    std::string expected;
    int descriptor;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.fixed || state.selection != selected_ || state.owner != this || state.generation != generation_ ||
            state.phase != State::Phase::SPAWNED || state.child != child || state.pidfd < 0)
            return fail(error, "Native qualified driver INIT belongs to an invalid launch generation");
        expected = state.record;
        descriptor = fcntl(state.pidfd, F_DUPFD_CLOEXEC, 0);
    }
    if (descriptor < 0) { invalidate(); return fail(error, "Native qualified child lifetime identity cannot be retained"); }
    struct Held { int fd; ~Held() { close(fd); } } held{descriptor};
    if (!alive(held.fd)) { invalidate(); return fail(error, "Native qualified driver child is not running"); }
    std::string actual;
    if (!prepare_record(actual, error)) { invalidate(); return false; }
    if (actual != expected) { invalidate(); return fail(error, "Native qualification changed while the driver initialized"); }
    if (!alive(held.fd)) { invalidate(); return fail(error, "Native qualified driver child exited during verification"); }
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.fixed || state.selection != selected_ || state.owner != this || state.generation != generation_ ||
        state.phase != State::Phase::SPAWNED || state.child != child)
        return fail(error, "Native qualified driver INIT was invalidated during verification");
    state.child = child;
    state.phase = State::Phase::READY;
    return true;
}

void Launch::invalidate()
{
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.owner != this || state.generation != generation_) return;
    clear();
    advance(state.generation);
}

bool current(const std::string& record_sha256)
{
    if (!digest(record_sha256)) return false;
    std::uint64_t generation;
    pid_t child;
    int descriptor;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.fixed || state.phase != State::Phase::READY || state.owner == nullptr || state.record != record_sha256 ||
            state.pidfd < 0) return false;
        generation = state.generation;
        child = state.child;
        descriptor = fcntl(state.pidfd, F_DUPFD_CLOEXEC, 0);
    }
    if (descriptor < 0) return false;
    const bool running = alive(descriptor);
    close(descriptor);
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.generation != generation || state.child != child) return false;
    if (!running) { clear(); advance(state.generation); return false; }
    return state.fixed && state.phase == State::Phase::READY && state.owner != nullptr && state.record == record_sha256;
}
}
