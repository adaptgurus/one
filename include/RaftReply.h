#ifndef RAFT_REPLY_H_
#define RAFT_REPLY_H_

#include "RaftProgress.h"
#include <xmlrpc-c/base.hpp>
#include <string>
#include <vector>

namespace raft_reply
{
enum class Method { append, vote };
constexpr int success_code = 0;
constexpr int action_code = 0x00800;

// RequestXRPC::make_response appends resp_id and replication_idx on error.
// resp_id is signed and defaults to -1 before ZoneAPI authenticates a peer.
inline bool decode(const xmlrpc_c::value& response, Method method, uint32_t sent,
                   bool& success, uint32_t& term, std::string& message)
{
    using namespace xmlrpc_c;
    try
    {
        if (response.type() != value::TYPE_ARRAY) return false;
        const auto fields = value_array(response).vectorValueValue();
        if (fields.size() < 3 || fields[0].type() != value::TYPE_BOOLEAN ||
            fields[2].type() != value::TYPE_INT) return false;
        const bool ok = value_boolean(fields[0]);
        const int code = value_int(fields[2]);
        if (ok)
        {
            if (fields.size() != 3 || code != success_code ||
                fields[1].type() != value::TYPE_INT) return false;
        }
        else if (fields.size() != 5 || code != action_code ||
                 fields[1].type() != value::TYPE_STRING ||
                 fields[3].type() != value::TYPE_INT ||
                 fields[4].type() != value::TYPE_I8) return false;

        const int raw = value_int(fields[ok ? 1 : 3]);
        if (raw < 0) return false;
        const auto peer = static_cast<uint32_t>(raw);
        // ZoneAPI sets resp_id before updating the local term. A successful
        // vote may therefore carry the voter's previous term.
        if (!raft_progress::valid_reply(sent, ok, peer)) return false;
        if (!ok)
        {
            const std::string reason = value_string(fields[1]);
            if (method == Method::append)
            {
                if (peer > sent)
                {
                    if (reason != "[one.zone.replicate] Leader term (" +
                        std::to_string(sent) + ") is outdated (" +
                        std::to_string(peer) + ")") return false;
                }
                else if (!raft_progress::conflict(reason)) return false;
            }
            else if (peer > sent)
            {
                if (reason != "[one.zone.voterequest] Candidate's term is outdated")
                    return false;
            }
            else if (reason != "[one.zone.voterequest] Candidate's log is outdated" &&
                     reason != "[one.zone.voterequest] Already voted for another candidate")
                return false;
            message = reason;
        }
        success = ok;
        term = peer;
        return true;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

inline bool status(const xmlrpc_c::value& response, raft_progress::Status& out)
{
    using namespace xmlrpc_c;
    try
    {
        if (response.type() != value::TYPE_ARRAY) return false;
        const auto fields = value_array(response).vectorValueValue();
        if (fields.size() != 3 || fields[0].type() != value::TYPE_BOOLEAN ||
            fields[1].type() != value::TYPE_STRING || fields[2].type() != value::TYPE_INT ||
            !bool(value_boolean(fields[0])) || int(value_int(fields[2])) != success_code)
            return false;
        const std::string xml = value_string(fields[1]);
        return raft_progress::parse(xml, out);
    }
    catch (const std::exception&)
    {
        return false;
    }
}
}
#endif
