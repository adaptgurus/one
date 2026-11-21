// Private source qualification only. Include the actual native translation
// unit so its internal loader is exercised with a disposable direct Profile.
// Production load() still supplies only Profile::production().
#include "../../../src/cluster/OneDRSAutomation.cc"
#include <fstream>
#include <iostream>
#include <cstdio>
#include <sys/stat.h>
#include <dirent.h>
#include <thread>

// The private test linker wraps the real readdir syscall boundary. Production
// code is compiled unchanged; no environment/transport fault hook is added.
static std::string mutate_during_directory_read;
static bool mutation_triggered = false;
static bool delay_membership = false;
static std::string fixture_ready_driver_record;
namespace one_drs_qualified_driver
{
// Direct component seam only. The real native launch/INIT registry is qualified
// separately; no environment or RPC can select this private definition.
bool current(const std::string& record)
{ return !record.empty() && record == fixture_ready_driver_record; }
}
extern "C" struct dirent* __real_readdir(DIR*);
extern "C" struct dirent* __wrap_readdir(DIR* directory)
{
    auto* result = __real_readdir(directory);
    const int saved_errno = errno;
    if (result && delay_membership)
    {
        delay_membership = false; mutation_triggered = true;
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    if (result && !mutate_during_directory_read.empty())
    {
        std::ofstream output(mutate_during_directory_read, std::ios::app);
        output << "# changed during membership traversal\n";
        output.flush();
        if (!output.good()) std::abort();
        mutate_during_directory_read.clear(); mutation_triggered = true;
    }
    errno = saved_errno;
    return result;
}

int main(int argc, char** argv)
{
    if (argc < 2) return 2;
    const std::string root = argv[1];
    const std::string action = argc > 2 ? argv[2] : "none";
    one_drs_automation_runtime::Profile profile{
        "FIXTURE", root + "/optimizer/optimize", root + "/bin/python3.12",
        root + "/lib/libpython3.12.so.1.0", root + "/config",
        root + "/deps/cbc",
        {root + "/optimizer", root + "/deps", root + "/stdlib", root + "/purelib", root + "/ruby"},
        {root + "/bin/qualified.rb", root + "/bin/scheduler.rb"},
        {root + "/lib/python312.zip"}, false};
    auto q = one_drs_automation::load_record(root + "/release.xml",
        one_drs_automation::binary_digest(), profile);
    const std::string policy(64, 'b');
    const bool before = q.allows(100, "full", policy, true);
    if (action == "change-module") { std::ofstream f(root + "/optimizer/lib/native.py", std::ios::app); f << "# changed\n"; }
    else if (action == "change-config") { std::ofstream f(root + "/config", std::ios::app); f << "# changed\n"; }
    else if (action == "change-record") { std::ofstream f(root + "/release.xml", std::ios::app); f << "\n"; }
    else if (action == "change-manifest") { std::ofstream f(root + "/release.xml.runtime.xml", std::ios::app); f << "\n"; }
    else if (action == "change-policies") { std::ofstream f(root + "/release.xml.policies.xml", std::ios::app); f << "\n"; }
    else if (action == "extra-import") { std::ofstream f(root + "/deps/shadow.py"); f << "pass\n"; }
    else if (action == "startup-zip") { std::ofstream f(root + "/lib/python312.zip"); f << "unqualified\n"; }
    else if (action == "change-ruby") { std::ofstream f(root + "/ruby/bridge.rb", std::ios::app); f << "# changed\n"; }
    else if (action == "change-launcher") { std::ofstream f(root + "/bin/qualified.rb", std::ios::app); f << "# changed\n"; }
    else if (action == "remove-module") { if (unlink((root + "/optimizer/lib/native.py").c_str())) return 3; }
    else if (action == "replace-module")
    {
        std::ifstream input(root + "/optimizer/lib/native.py");
        std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        { std::ofstream output(root + "/replacement"); output << data; }
        if (rename((root + "/replacement").c_str(), (root + "/optimizer/lib/native.py").c_str())) return 3;
    }
    else if (action == "hardlink")
    { if (link((root + "/optimizer/lib/native.py").c_str(), (root + "/hardlink").c_str())) return 3; }
    else if (action == "symlink")
    { if (symlink("../optimizer/lib/native.py", (root + "/deps/shadow.py").c_str())) return 3; }
    else if (action == "ancestor-permission")
    { if (chmod(root.c_str(), 0770)) return 3; }
    else if (action == "unrelated-sibling") { std::ofstream f(root + "/unrelated-observation.json"); f << "{}\n"; }
    else if (action == "expired-monotonic")
    { q.loaded_steady -= std::chrono::hours(48); }
    else if (action == "missing-witness") { q.runtime_witness.reset(); }
    else if (action == "mutate-during-membership")
    { mutate_during_directory_read = root + "/optimizer/lib/native.py"; }
    else if (action == "expire-during-membership") { delay_membership = true; }
    else if (action == "driver-not-ready" || action == "driver-ready" || action == "driver-wrong-record")
    {
        if (!q.runtime_witness) return 3;
        auto witness = std::make_shared<one_drs_automation_runtime::Witness>(*q.runtime_witness);
        witness->require_qualified_driver = true;
        q.runtime_witness = witness;
        if (action == "driver-ready") fixture_ready_driver_record = q.qualification_sha256;
        if (action == "driver-wrong-record") fixture_ready_driver_record = std::string(64, 'd');
    }
    else if (action != "none" && action != "wrong-policy" && action != "disabled-benefit" &&
             action != "wrong-cluster" && action != "wrong-mode") return 2;
    std::string error;
    const std::string candidate_policy = action == "wrong-policy" ? std::string(64, 'c') : policy;
    const bool benefit = action != "disabled-benefit";
    const int cluster = action == "wrong-cluster" ? 101 : 100;
    const std::string mode = action == "wrong-mode" ? "automatic" : "full";
    const bool after = q.allows(cluster, mode, candidate_policy, benefit);
    q.production_binding(cluster, candidate_policy, benefit, error);
    std::string context, context_sha, context_error, prepared_sha, prepared_error;
    const bool context_ok = q.optimizer_context(cluster, mode, candidate_policy, benefit,
                                                context, context_sha, context_error);
    const bool prepared = q.prepare_qualified_driver(prepared_sha, prepared_error);
    std::cout << "VERSION=" << q.version << "\nSTATE=" << q.state << "\nBEFORE=" << before <<
        "\nAFTER=" << after << "\nMANUAL=" << q.allows(cluster, "manual") <<
        "\nREASON=" << q.reason << "\nBINDING_ERROR=" << error <<
        "\nMUTATION_TRIGGERED=" << mutation_triggered <<
        "\nCONTEXT_OK=" << context_ok << "\nCONTEXT_RECORD=" << context_sha <<
        "\nCONTEXT_XML=" << context << "\nDRIVER_PREPARED=" << prepared <<
        "\nPREPARED_RECORD=" << prepared_sha << "\n";
    return 0;
}
