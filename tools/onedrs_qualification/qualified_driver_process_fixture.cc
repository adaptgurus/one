// Real Driver/StreamManager + private Ruby child; no native daemon or RPC.
#include "Driver.h"
#include "OneDRSQualifiedDriver.h"
#include <condition_variable>
#include <deque>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace q = one_drs_qualified_driver;
namespace
{
const std::string record(64, 'a');
std::mutex stub_mutex;
std::condition_variable stub_cv;
int calls = 0;
bool block_second = false, blocked = false, release_second = false;
struct MessageFixture
{
    enum class msg_enum { UNDEFINED, DATA };
    std::string line;
    void parse_from(const std::string& value)
    {
        line = value;
        if (!line.empty() && line.back() == '\n') line.pop_back();
    }
    msg_enum type() const { return msg_enum::DATA; }
};
class PrivateDriver : public Driver<MessageFixture>
{
public:
    explicit PrivateDriver(const std::string& legacy = "")
        : Driver("/usr/bin/ruby", legacy, 0)
    {
        if (legacy.empty())
        {
            auto launch = q::bind();
            fixed_spawn_(q::arguments(), q::environment(),
                [launch](std::string& error) { return launch->prepare(error); },
                [launch](pid_t child, std::string& error) { return launch->spawned(child, error); },
                [launch](pid_t child, std::string& error) { return launch->initialized(child, error); },
                [launch] { launch->invalidate(); });
        }
        register_action(MessageFixture::msg_enum::DATA, [this](auto message)
        {
            std::lock_guard<std::mutex> lock(mutex);
            replies.push_back(message->line); condition.notify_all();
        });
        set_reconnect_callback([this]
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++restarts; condition.notify_all();
        });
    }
    // Stop before derived queues disappear; the base stop remains idempotent.
    ~PrivateDriver() { stop(1); }
    std::string reply()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!condition.wait_for(lock, std::chrono::seconds(10), [this] { return !replies.empty(); }))
            throw std::runtime_error("private reply timeout");
        auto value = replies.front(); replies.pop_front(); return value;
    }
    void restarted()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!condition.wait_for(lock, std::chrono::seconds(10), [this] { return restarts == 1; }))
            throw std::runtime_error("private restart timeout");
    }
private:
    std::mutex mutex;
    std::condition_variable condition;
    std::deque<std::string> replies;
    int restarts = 0;
};
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
}

namespace one_drs_automation
{
bool prepare_qualified_driver(std::string& value, std::string&)
{
    std::unique_lock<std::mutex> lock(stub_mutex);
    ++calls;
    if (block_second && calls == 2)
    {
        blocked = true; stub_cv.notify_all();
        stub_cv.wait(lock, [] { return release_second; });
    }
    value = record;
    return true;
}
}

int main(int argc, char** argv)
{
    try
    {
        if (argc < 2) return 2;
        // Match Nebula.cc's sigfillset/pthread_sigmask before creating threads.
        // Driver's existing nonblocking pipe shutdown relies on this native
        // process contract; this fixture does not change production signals.
        sigset_t mask;
        sigfillset(&mask);
        require(pthread_sigmask(SIG_BLOCK, &mask, nullptr) == 0, "native signal mask");
        const std::string mode = argv[1];
        std::string error;
        if (mode == "legacy")
        {
            require(argc == 3, "legacy fixture path");
            q::select({{{"EXECUTABLE", "one_sched"}}}, error);
            setenv("ONEDRS_PRIVATE_ENV_SENTINEL", "legacy-preserved", 1);
            PrivateDriver driver(argv[2]);
            require(driver.start(error) == 0, error.c_str());
            driver.write("OBSERVE\n");
            const auto result = driver.reply();
            require(result == "OBSERVED legacy-preserved", "legacy environment remains unchanged");
            require(!q::current(record), "legacy cannot acquire production identity");
            driver.stop(1);
            std::cout << "{\"status\":\"PASS\",\"case\":\"legacy-preserved\"}\n";
            return 0;
        }
        require(q::select({{{"EXECUTABLE", "/usr/bin/ruby"}, {"ARGUMENTS", "--disable-gems --disable-rubyopt /usr/lib/one/mads/one_sched_qualified.rb"}}}, error) == q::Selection::FIXED, "fixed selection");
        // These would poison Ruby before the bootstrap, or select a different
        // installation, if the native execve inherited the parent's environment.
        setenv("RUBYOPT", "-r/__onedrs_private_forbidden_require__", 1);
        setenv("RUBYLIB", "/__onedrs_private_forbidden_rubylib__", 1);
        setenv("ONE_LOCATION", "/__onedrs_private_forbidden_installation__", 1);
        setenv("BASH_ENV", "/__onedrs_private_forbidden_shell__", 1);
        setenv("PYTHONHOME", "/__onedrs_private_forbidden_python_home__", 1);
        setenv("PYTHONPATH", "/__onedrs_private_forbidden_python_path__", 1);
        setenv("ONEDRS_PRIVATE_ENV_SENTINEL", "must-not-cross", 1);
        PrivateDriver driver;
        if (mode == "stop-during-init")
        {
            block_second = true; int result = 0;
            std::thread starter([&] { std::string detail; result = driver.start(detail); });
            {
                std::unique_lock<std::mutex> lock(stub_mutex);
                require(stub_cv.wait_for(lock, std::chrono::seconds(10), [] { return blocked; }), "INIT verification reached");
            }
            std::thread stopper([&] { driver.stop(1); });
            // The helper's deterministic component race covers invalidation;
            // this exercises the actual Driver's terminal intent and join path.
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            { std::lock_guard<std::mutex> lock(stub_mutex); release_second = true; }
            stub_cv.notify_all(); starter.join(); stopper.join();
            require(result == -1 && !q::current(record), "stop prevents late INIT authority");
        }
        else if (mode == "bad-init")
        {
            require(driver.start(error) == -1, "unsupported INIT must fail");
            require(!q::current(record) && calls == 1, "bad INIT never reaches post witness");
            driver.stop(0);
        }
        else if (mode == "protocol")
        {
            require(driver.start(error) == 0, error.c_str());
            require(q::current(record) && calls == 2, "initial native profile ready");
            const std::string first(64, '1'), second(64, '2');
            driver.write("OPTIMIZE 0 ONE_DRS_REQUEST=" + first + " PAYLOAD_A\n");
            std::cout << "REPLY " << driver.reply() << '\n';
            for (const char* raw_id : {"00", "-1", "2147483648", "1;forbidden"})
            {
                const std::string id(raw_id);
                driver.write("OPTIMIZE " + id + " REJECTED_PAYLOAD\n");
                const auto reply = driver.reply();
                require(reply.find("OPTIMIZE FAILURE " + id + " ") == 0, "noncanonical ID refused before child");
            }
            driver.write("OPTIMIZE 7 ONE_DRS_REQUEST=" + first + " EXIT_PARENT\n");
            driver.restarted();
            require(q::current(record) && calls == 4, "restart has fresh complete bracket");
            driver.write("OPTIMIZE 2147483647 ONE_DRS_REQUEST=" + second + " PAYLOAD_B\n");
            std::cout << "REPLY " << driver.reply() << '\n';
            driver.write("PLACE -1 PLACE_PAYLOAD\n");
            std::cout << "REPLY " << driver.reply() << '\n';
            driver.stop(1);
            require(!q::current(record), "stop invalidates actual driver");
        }
        else return 2;
        std::cout << "{\"status\":\"PASS\",\"case\":\"" << mode << "\",\"prepare_calls\":" << calls
            << ",\"scope\":\"PRIVATE_NATIVE_LIFECYCLE_RUBY_BRIDGE_WITH_INERT_ENDPOINT\"}\n";
        return 0;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
