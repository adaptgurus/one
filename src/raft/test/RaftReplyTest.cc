#include "RaftReply.h"
#include <cassert>
#include <iostream>

using namespace xmlrpc_c;
using raft_reply::Method;
using Envelope = std::vector<value>;

int main()
{
    const auto ack = value_boolean(true), nak = value_boolean(false);
    const auto term = value_int(5), ok = value_int(0), action = value_int(0x800);
    const auto idx = value_i8(-1);
    const auto conflict = value_string("[one.zone.replicate] Error loading previous log record");
    const auto vote = value_string("[one.zone.voterequest] Already voted for another candidate");
    size_t checked = 0;
    auto check = [&](Method method, const value& reply, bool valid,
                     bool success = false, uint32_t expected = 0)
    {
        uint32_t received = 77;
        bool accepted = true;
        std::string error = "prior";
        assert(raft_reply::decode(reply,method,5,accepted,received,error) == valid);
        if (valid)
        {
            assert(accepted == success && received == expected);
        }
        else
        {
            assert(accepted && received == 77 && error == "prior");
        }
        ++checked;
    };

    for (auto m : {Method::append, Method::vote})
    {
        const auto reason = m == Method::append ? conflict : vote;
        const Envelope good{nak,reason,action,term,idx};
        check(m,value_array(good),true,false,5);
        check(m,value_array({ack,term,ok}),true,true,5);
        check(m,value_array({ack,value_int(4),ok}),true,true,4);
        check(m,term,false);
        check(m,value_array(Envelope{}),false);
        for (size_t i=0; i<good.size(); ++i)
        {
            Envelope wrong;
            for (size_t j=0; j<good.size(); ++j)
                if (i==j) wrong.emplace_back(value_double(5.0));
                else wrong.emplace_back(good[j]);
            check(m,value_array(wrong),false);
            check(m,value_array(Envelope(good.begin(),good.begin()+i)),false);
        }
        check(m,value_array({nak,reason,action,term,idx,idx}),false);
        for (int ec : {0,0x100,0x200,0x400,0x1000,0x2000,0x4000,-1})
        {
            check(m,value_array({nak,reason,value_int(ec),value_int(-1),idx}),false);
            check(m,value_array({nak,reason,value_int(ec),value_int(6),idx}),false);
        }
        for (int bad : {-1,INT32_MIN,INT32_MAX,6})
        {
            check(m,value_array({ack,value_int(bad),ok}),false);
            check(m,value_array({nak,reason,action,value_int(bad),idx}),false);
        }
        check(m,value_array({ack,term,action}),false);
        check(m,value_array({ack,term,ok,idx}),false);
        check(m,value_array({ack,value_i8(5),ok}),false);
        check(m,value_array({nak,value_string(""),action,term,idx}),false);
        check(m,value_array({nak,value_string("Server is in cache mode."),action,ok,idx}),false);
        check(m,value_array({nak,value_string("[one.zone.replicate] Error writing log record"),
                             action,term,idx}),false);
        check(m,value_array({nak,value_string("User couldn't be authenticated, aborting call."),
                             value_int(0x100),value_int(-1),idx}),false);
    }
    const auto old = value_string("[one.zone.replicate] Leader term (5) is outdated (6)");
    const auto stale = value_string("[one.zone.voterequest] Candidate's term is outdated");
    check(Method::append,value_array({nak,old,action,value_int(6),idx}),true,false,6);
    check(Method::append,value_array({nak,old,action,value_int(7),idx}),false);
    check(Method::vote,value_array({nak,stale,action,value_int(6),idx}),true,false,6);
    check(Method::vote,value_array({nak,old,action,value_int(6),idx}),false);
    check(Method::append,value_array({nak,stale,action,value_int(6),idx}),false);
    check(Method::vote,value_array({nak,conflict,action,term,idx}),false);
    const std::string xml = "<RAFT><SERVER_ID>1</SERVER_ID><STATE>2</STATE><TERM>5</TERM>"
          "<VOTEDFOR>-1</VOTEDFOR><COMMIT>8</COMMIT><LOG_INDEX>9</LOG_INDEX>"
          "<LOG_TERM>4</LOG_TERM><FEDLOG_INDEX>-1</FEDLOG_INDEX></RAFT>";
    raft_progress::Status parsed{};
    auto status = [&](const Envelope& fields, bool expected)
    {
        assert(raft_reply::status(value_array(fields),parsed) == expected);
        ++checked;
    };
    status({ack,value_string(xml),ok},true);
    status({ack,value_string(xml),action},false);
    status({nak,value_string(xml),ok},false);
    status({ack,value_string(xml)},false);
    status({ack,value_string(xml),ok,idx},false);
    status({ack,term,ok},false);
    status({ack,value_string(""),ok},false);
    for (auto text : {"<TERM>4294967295", "<STATE>3", "<STATE>0",
                      "<SERVER_ID>-1", "<VOTEDFOR>-2", "<TERM>2147483647"})
    {
        std::string modified = xml;
        const std::string part = text;
        const auto start = modified.find(part.substr(0,part.find('>')+1));
        modified.replace(start,modified.find('<',start+1)-start,part);
        status({ack,value_string(modified),ok},false);
    }
    std::cout << "PASS " << checked << " native XML-RPC envelopes and denial paths\n";
}
