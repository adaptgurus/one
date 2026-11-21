#ifndef ONE_DRS_MOVE_ADMISSION_H_
#define ONE_DRS_MOVE_ADMISSION_H_

#include <mutex>
#include <set>

namespace one_drs_move
{
// Process-local ownership of one VM's checked admission decision. This is not
// a distributed lock: the caller still requires current native leader/term,
// authority, material and durable journal compare-and-swap checks.
//
// The registry mutex is held only while inserting/removing a live holder. No
// native object, SQL, scheduler or driver call runs under that mutex. A busy
// contender must not publish a pre-claim refusal while the holder is between
// consuming its preflight and publishing its original durable journal record.
class CheckedAdmission
{
public:
    explicit CheckedAdmission(int vm_id): vm_id(vm_id)
    {
        if (vm_id < 0) return;
        auto& state = registry();
        std::lock_guard<std::mutex> lock(state.mutex);
        owned = state.holders.insert(vm_id).second;
    }

    ~CheckedAdmission()
    {
        if (!owned) return;
        auto& state = registry();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.holders.erase(vm_id);
    }

    CheckedAdmission(const CheckedAdmission&) = delete;
    CheckedAdmission& operator=(const CheckedAdmission&) = delete;
    CheckedAdmission(CheckedAdmission&&) = delete;
    CheckedAdmission& operator=(CheckedAdmission&&) = delete;

    bool acquired() const noexcept { return owned; }

private:
    struct Registry
    {
        std::mutex mutex;
        std::set<int> holders;
    };

    static Registry& registry()
    {
        static Registry state;
        return state;
    }

    const int vm_id;
    bool owned = false;
};
}
#endif
