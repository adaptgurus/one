#include "OneDRSMoveAdmission.h"
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <type_traits>

using one_drs_move::CheckedAdmission;

namespace
{
void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

bool ordinary_refusal()
{
    CheckedAdmission holder(42);
    require(holder.acquired(), "ordinary refusal cannot obtain its holder");
    return false;
}
}

int main()
{
    try
    {
        static_assert(!std::is_copy_constructible<CheckedAdmission>::value, "owner cannot be copied");
        static_assert(!std::is_move_constructible<CheckedAdmission>::value, "owner cannot be moved");
        {
            CheckedAdmission holder(42);
            require(holder.acquired(), "original holder unavailable");
            auto competitor = std::async(std::launch::async, []
            {
                CheckedAdmission same_vm(42);
                require(!same_vm.acquired(), "same VM obtained overlapping ownership");
                CheckedAdmission other_vm(43);
                require(other_vm.acquired(), "unrelated VM blocked by the original holder");
                return true;
            });
            require(competitor.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
                    "registry mutex was held through the admission decision");
            require(competitor.get(), "competitor observation failed");
            CheckedAdmission after_loser_destructor(42);
            require(!after_loser_destructor.acquired(), "loser destructor erased original ownership");
        }
        require(!ordinary_refusal(), "refusal test unexpectedly admitted");
        try
        {
            CheckedAdmission exceptional_holder(42);
            require(exceptional_holder.acquired(), "normal return leaked ownership");
            throw std::runtime_error("controlled exception after preflight consumption");
        }
        catch (const std::runtime_error& error)
        {
            require(std::string(error.what()) == "controlled exception after preflight consumption",
                    "guard failed before the controlled exception");
        }
        CheckedAdmission recovered(42);
        require(recovered.acquired(), "exception leaked ownership");
        CheckedAdmission invalid(-1);
        require(!invalid.acquired(), "invalid VM entered the ownership registry");
        std::cout << "PASS_SOURCE_ONLY: same-VM exclusion, unrelated-VM progress, loser cleanup, "
                     "normal-return cleanup and exception cleanup\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
