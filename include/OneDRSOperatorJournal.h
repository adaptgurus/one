#ifndef ONE_DRS_OPERATOR_JOURNAL_H_
#define ONE_DRS_OPERATOR_JOURNAL_H_
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace one_drs_operator
{
struct Publication
{
    int vm_id = -1, group_id = -1, actor_uid = -1;
    std::string authority, nonce, action, reason, role;
    std::string vm_before, vm_after, group_before, group_after;
    std::string state = "PREPARED", acknowledgement_nonce, acknowledgement_reason;
    std::string to_xml() const;
    bool from_xml(const std::string&);
};
// Pure canonical validation; does not acquire the journal mutex or perform I/O.
bool valid_journal_body(const std::string&);
struct JournalBackend
{
    // read: success with empty body means no previous native record.
    std::function<bool(std::string&)> read;
    std::function<bool(const std::string& expected, const std::string& body)> write;
};
// Acquire only after native VM/group locks and release before any new object
// lock. The native material MutationScope, if used, is below this mutex.
class Journal
{
public:
    Journal();
    explicit Journal(JournalBackend);
    bool ready() const { return valid; }
    const std::string& persisted_body() const { return previous_body; }
    const Publication* for_group(int) const;
    const Publication* for_vm(int) const;
    bool idle(int vm_id, int group_id) const;
    bool prepare(const Publication&, std::string&);
    bool erase(const std::string& nonce, std::string&);
    bool acknowledge(const std::string& nonce, const std::string& acknowledgement,
                     const std::string& reason, std::string&);
private:
    bool save(std::string&);
    static std::mutex mutex;
    std::unique_lock<std::mutex> lock;
    JournalBackend backend;
    std::vector<Publication> entries;
    std::string previous_body;
    bool valid = false;
};
}
#endif
