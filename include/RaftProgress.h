#ifndef RAFT_PROGRESS_H_
#define RAFT_PROGRESS_H_

#include <charconv>
#include <cstdint>
#include <string_view>

namespace raft_progress
{
// Native XML-RPC uses signed int32 and elections increment the term.
inline bool valid_term(uint32_t n)
{
    return n < INT32_MAX;
}

inline bool valid_reply(uint32_t sent, bool success, uint32_t peer)
{
    return valid_term(peer) && (!success || peer <= sent);
}

struct Attempt
{
    unsigned term;
    uint64_t index;
    uint64_t epoch;
};

struct Status
{
    int id;
    unsigned state;
    unsigned term;
    uint64_t commit;
    uint64_t last;
    unsigned last_term;
};

// Accept the exact native RaftManager::to_xml format. No XML expansion,
// signed-to-unsigned conversions, duplicate fields or partial numbers.
inline bool parse(std::string_view xml, Status& out)
{
    auto consume = [&](std::string_view tag)
    {
        if (xml.substr(0, tag.size()) != tag) return false;
        xml.remove_prefix(tag.size());
        return true;
    };
    auto number = [&](auto& value)
    {
        const auto r = std::from_chars(xml.data(), xml.data()+xml.size(), value);
        if (r.ec != std::errc{}) return false;
        xml.remove_prefix(r.ptr - xml.data());
        return true;
    };

    int vote;
    uint64_t fed;
    return xml.size() < 1024 &&
        consume("<RAFT><SERVER_ID>") && number(out.id) &&
        consume("</SERVER_ID><STATE>") && number(out.state) &&
        consume("</STATE><TERM>") && number(out.term) &&
        consume("</TERM><VOTEDFOR>") && number(vote) &&
        consume("</VOTEDFOR><COMMIT>") && number(out.commit) &&
        consume("</COMMIT><LOG_INDEX>") && number(out.last) &&
        consume("</LOG_INDEX><LOG_TERM>") && number(out.last_term) &&
        consume("</LOG_TERM><FEDLOG_INDEX>") && (consume("-1") || number(fed)) &&
        consume("</FEDLOG_INDEX></RAFT>") && xml.empty() &&
        out.id >= 0 && out.state == 2 && vote >= -1 && valid_term(out.term) &&
        out.last <= INT64_MAX && out.commit <= out.last && out.last_term <= out.term;
}

inline bool current(const Attempt& sent, bool leader, unsigned term,
                    uint64_t epoch, uint64_t next, uint64_t matched)
{
    return leader && term == sent.term && epoch == sent.epoch &&
        next == sent.index && next != UINT64_MAX && next > matched;
}

enum class Reply { retry_later, step_down, accepted, rejected };

inline Reply classify(int rc, const Attempt& sent, unsigned peer_term, bool success)
{
    // RPC output parameters are undefined on a transport error.
    if (rc != 0 || !valid_reply(sent.term, success, peer_term) || peer_term < sent.term)
        return Reply::retry_later;
    if (peer_term > sent.term) return Reply::step_down;
    return success ? Reply::accepted : Reply::rejected;
}

inline bool conflict(std::string_view error)
{
    // Preserve ZoneAPI's spelling, including the original "missmatch".
    return error == "[one.zone.replicate] Error loading previous log record" ||
           error == "[one.zone.replicate] Previous log record missmatch";
}

// Zero means leave next/match/commit untouched and use the retry timer.
// Only a subsequent real append can advance the acknowledged index.
inline uint64_t retry(const Attempt& sent, uint64_t matched, const Status* peer)
{
    if (sent.index < 2 || sent.index == UINT64_MAX) return 0;
    uint64_t target = sent.index - 1;
    if (peer)
    {
        if (peer->term != sent.term || peer->last < matched ||
            peer->commit > peer->last || peer->last == UINT64_MAX) return 0;
        if (peer->last < target) target = peer->last + 1;
        if (target <= peer->commit) return 0;
    }
    return target > matched && target < sent.index ? target : 0;
}

inline bool retained(uint64_t target, uint64_t index, uint64_t prev,
                     unsigned prev_term, const Status* peer)
{
    if (!target || index != target || prev != target-1) return false;
    // Never probe a divergent committed prefix with an append.
    return !peer || prev != peer->commit || prev != peer->last ||
           peer->last_term == prev_term;
}
}
#endif
