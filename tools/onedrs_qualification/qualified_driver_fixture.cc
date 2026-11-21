// Private source fixture only. The Automation stub grants no release authority.
#include "OneDRSQualifiedDriver.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace q = one_drs_qualified_driver;
namespace
{
const std::string A(64, 'a'), B(64, 'b');
std::mutex stub_mutex;
std::condition_variable stub_cv;
std::vector<std::string> answers{A};
bool allowed = true, block = false, entered = false, released = false;
int calls = 0;
int checks = 0;
void require(bool condition, const char* label)
{
    if (!condition) throw std::runtime_error(label);
    ++checks;
}
q::Configuration fixed()
{
    return {{"EXECUTABLE", "/usr/bin/ruby"},
        {"ARGUMENTS", "--disable-gems --disable-rubyopt /usr/lib/one/mads/one_sched_qualified.rb"}};
}
void choose()
{
    std::string error;
    require(q::select({fixed()}, error) == q::Selection::FIXED, "fixed selection");
}
struct Child
{
    pid_t pid = -1;
    Child()
    {
        const pid_t parent = getpid();
        pid = fork();
        if (pid < 0) throw std::runtime_error("fixture fork");
        if (pid == 0)
        {
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent) _exit(77);
            for (;;) pause();
        }
    }
    void stop()
    {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        pid = -1;
    }
    ~Child() { stop(); }
};
void make_ready(const std::shared_ptr<q::Launch>& launch, Child& child)
{
    std::string error;
    require(launch->prepare(error), "prepare");
    require(!q::current(A), "not ready before child");
    require(launch->spawned(child.pid, error), "capture child lifetime");
    require(!q::current(A), "not ready before INIT");
    require(launch->initialized(child.pid, error), "initialize");
}
}

namespace one_drs_automation
{
bool prepare_qualified_driver(std::string& record, std::string& error)
{
    std::unique_lock<std::mutex> lock(stub_mutex);
    const int index = calls++;
    if (block)
    {
        entered = true;
        stub_cv.notify_all();
        stub_cv.wait(lock, [] { return released; });
    }
    if (!allowed) { error = "private simulated invalid v2 witness"; return false; }
    record = answers.at(std::min(static_cast<size_t>(index), answers.size() - 1));
    return true;
}
}

int main(int argc, char** argv)
{
    try
    {
        if (argc != 2) return 2;
        const std::string test = argv[1];
        std::string error;
        if (test == "selection")
        {
            choose();
            auto value = fixed(); value["THREADS"] = "0";
            require(q::select({value}, error) == q::Selection::FIXED, "explicit native zero threads");
            auto legacy = q::Configuration{{"EXECUTABLE", "one_sched"}, {"ARGUMENTS", "-t 15 -p rank -o one_drs"}};
            require(q::select({legacy}, error) == q::Selection::LEGACY, "legacy preserved");
            require(q::select({legacy, legacy}, error) == q::Selection::LEGACY, "legacy multiple has no production authority");
            require(!q::current(A) && !q::current(""), "legacy never qualified");
            for (const auto& entries : std::vector<std::vector<q::Configuration>>{{fixed(), fixed()}, {legacy, fixed()}, {fixed(), legacy}})
                require(q::select(entries, error) == q::Selection::INVALID, "multiple production vectors refuse");
            for (const auto& mutation : std::vector<std::pair<std::string, std::string>>{
                    {"EXECUTABLE", "ruby"}, {"EXECUTABLE", "/tmp/ruby"}, {"ARGUMENTS", "-e puts(:unsafe)"},
                    {"ARGUMENTS", fixed()["ARGUMENTS"] + " "}, {"THREADS", "1"}, {"THREADS", "00"},
                    {"RUBYLIB", "/tmp"}, {"NAME", "caller-selected"}})
            {
                value = fixed(); value[mutation.first] = mutation.second;
                require(q::select({value}, error) == q::Selection::INVALID, "unsupported profile refuses");
            }
        }
        else if (test == "state-order")
        {
            choose(); auto launch = q::bind(); auto duplicate = q::bind(); Child child;
            require(!duplicate->prepare(error), "second driver cannot bind same selection");
            require(!launch->spawned(child.pid, error), "spawn before prepare refuses");
            require(!launch->initialized(child.pid, error), "INIT before prepare refuses");
            require(launch->prepare(error), "ordered prepare");
            require(!launch->initialized(child.pid, error), "INIT without captured child refuses");
            require(!launch->spawned(1, error), "unowned process refuses");
            require(launch->spawned(child.pid, error), "real owned child");
            require(!launch->initialized(child.pid + 1, error), "wrong child INIT refuses");
            require(launch->initialized(child.pid, error), "exact child INIT");
            require(q::current(A) && !q::current(B), "record bound");
            require(!launch->initialized(child.pid, error), "duplicate INIT refuses");
            launch->invalidate(); require(!q::current(A), "invalidate ready");
            require(!launch->initialized(child.pid, error), "late INIT refuses");
        }
        else if (test == "empty-authority")
        {
            answers = {""}; choose(); auto launch = q::bind(); Child child; make_ready(launch, child);
            require(!q::current("") && !q::current(A), "manual empty authority never qualifies");
            require(calls == 2, "manual readiness still brackets prepare");
        }
        else if (test == "invalid-authority")
        {
            choose(); auto launch = q::bind();
            for (const std::string& value : {std::string("bad"), std::string(64, 'A'), std::string(63, 'a')})
            {
                answers = {value}; require(!launch->prepare(error), "malformed digest refuses");
                require(!q::current(value), "malformed identity never current");
            }
            answers = {A}; allowed = false;
            require(!launch->prepare(error), "invalid attempted v2 refuses before fork");
        }
        else if (test == "record-change")
        {
            answers = {A, B}; choose(); auto launch = q::bind(); Child child;
            require(launch->prepare(error) && launch->spawned(child.pid, error), "prepared original witness");
            require(!launch->initialized(child.pid, error), "record changed during INIT");
            require(!q::current(A) && !q::current(B), "neither record published");
        }
        else if (test == "post-io-refusal")
        {
            choose(); auto launch = q::bind(); Child child;
            require(launch->prepare(error) && launch->spawned(child.pid, error), "prepared original witness");
            allowed = false;
            require(!launch->initialized(child.pid, error), "post INIT runtime or expiry refusal");
            require(!q::current(A), "failed witness never ready");
        }
        else if (test == "selection-change")
        {
            choose(); auto launch = q::bind(); Child child; make_ready(launch, child);
            require(q::current(A), "original ready");
            choose(); require(!q::current(A), "new selection invalidates old");
            require(!launch->prepare(error), "old driver cannot relaunch new selection");
            auto replacement = q::bind(); make_ready(replacement, child);
            launch->invalidate(); require(q::current(A), "old callback cannot invalidate replacement");
        }
        else if (test == "child-lifetime")
        {
            choose(); auto launch = q::bind(); Child child; make_ready(launch, child);
            require(q::current(A), "live lifetime ready");
            child.stop(); Child unrelated;
            require(!q::current(A), "dead pidfd cannot refer to a later child");
            require(!launch->initialized(unrelated.pid, error), "unrelated lifetime cannot revive old generation");
            require(launch->prepare(error) && launch->spawned(unrelated.pid, error) && launch->initialized(unrelated.pid, error), "fresh complete restart");
            require(q::current(A), "fresh restarted lifetime ready");
        }
        else if (test == "stop-during-prepare" || test == "stop-during-INIT")
        {
            choose(); auto launch = q::bind(); Child child;
            const bool after_spawn = test == "stop-during-INIT";
            if (after_spawn) require(launch->prepare(error) && launch->spawned(child.pid, error), "preparing INIT race");
            block = true; bool result = true;
            std::thread worker([&] { std::string local; result = after_spawn ? launch->initialized(child.pid, local) : launch->prepare(local); });
            {
                std::unique_lock<std::mutex> lock(stub_mutex);
                stub_cv.wait(lock, [] { return entered; });
            }
            launch->invalidate(); require(!q::current(A), "stop invalidates pending generation immediately");
            { std::lock_guard<std::mutex> lock(stub_mutex); released = true; }
            stub_cv.notify_all(); worker.join();
            require(!result && !q::current(A), "late witness cannot publish ready");
        }
        else if (test == "loader-environment")
        {
            choose(); auto launch = q::bind();
            for (const char* name : {"LD_PRELOAD", "LD_BIND_NOT", "LD_DYNAMIC_WEAK", "LD_HWCAP_MASK", "LD_FUTURE_OPTION", "GLIBC_TUNABLES", "GCONV_PATH", "LOCPATH"})
            {
                setenv(name, "", 1);
                const bool result = launch->prepare(error);
                unsetenv(name);
                require(!result, "all loader overrides refuse v2");
            }
            require(launch->prepare(error), "clean native environment remains available");
        }
        else return 2;
        std::cout << "{\"status\":\"PASS\",\"scope\":\"PRIVATE_COMPONENT_WITH_SYNTHETIC_RECORD_STUB\",\"case\":\"" << test
            << "\",\"checks\":" << checks << "}\n";
        return 0;
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
