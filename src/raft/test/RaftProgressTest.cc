#include "RaftProgress.h"
#include <cassert>
#include <iostream>
#include <string>
using namespace raft_progress;

int main()
{
    const std::string xml = "<RAFT><SERVER_ID>1</SERVER_ID><STATE>2</STATE>"
        "<TERM>101</TERM><VOTEDFOR>-1</VOTEDFOR><COMMIT>917673</COMMIT>"
        "<LOG_INDEX>917673</LOG_INDEX><LOG_TERM>90</LOG_TERM>"
        "<FEDLOG_INDEX>-1</FEDLOG_INDEX></RAFT>";
    Status peer{};
    assert(parse(xml, peer));
    assert(peer.id == 1 && peer.term == 101 && peer.state == 2 &&
           peer.last == 917673 && peer.last_term == 90 && peer.commit == peer.last);
    Status bad{};
    assert(!parse(xml+xml,bad));
    assert(!parse("", bad));
    assert(!parse(xml.substr(0, 100),bad));
    for (auto field : {"-1", "917672", "18446744073709551616", "917673X"})
    {
        auto broken = xml;
        broken.replace(xml.rfind("917673"), 6, field);
        assert(!parse(broken,bad));
    }
    assert(conflict("[one.zone.replicate] Error loading previous log record"));
    assert(conflict("[one.zone.replicate] Previous log record missmatch"));
    assert(!conflict("Bad prefix: Previous log record missmatch"));
    assert(!conflict("Error writing log record"));
    assert(!conflict("Authentication failed"));
    assert(!conflict("Connection timed out"));
    Attempt sent{101, 1071893, 42};
    assert(classify(0,sent,UINT32_MAX,false) == Reply::retry_later);
    assert(classify(-1,sent,UINT32_MAX,true) == Reply::retry_later);
    assert(classify(-1,sent,101,false) == Reply::retry_later);
    assert(classify(0,sent,100,true) == Reply::retry_later);
    assert(classify(0,sent,102,false) == Reply::step_down);
    assert(classify(0,sent,102,true) == Reply::retry_later);
    assert(valid_reply(101,true,100));
    assert(valid_reply(101,false,102));
    assert(!valid_reply(101,true,102));
    assert(!valid_reply(101,false,UINT32_MAX));
    assert(!valid_reply(101,true,UINT32_MAX));
    assert(classify(0,sent,101,true) == Reply::accepted);
    assert(classify(0,sent,101,false) == Reply::rejected);
    assert(current(sent,true,101,42,1071893,917670));
    assert(!current(sent,false,101,42,1071893,0));
    assert(!current(sent,true,102,42,1071893,0));
    assert(!current(sent,true,101,43,1071893,0));
    assert(!current(sent,true,101,42,1071894,0));
    assert(!current(sent,true,101,42,1071892,0));
    assert(!current(sent,true,101,42,1071893,1071893));
    assert(retry(sent,0,&peer) == 917674);
    assert(retry(sent,917673,&peer) == 917674);
    assert(retry(sent,917674,&peer) == 0);
    assert(retry(sent,0,nullptr) == 1071892);
    assert(retry(sent,1071892,nullptr) == 0);
    assert(retained(917674,917674,917673,90,&peer));
    assert(!retained(917674,917674,917673,91,&peer));
    assert(!retained(917674,917674,917672,90,&peer));
    assert(!retained(917674,917675,917673,90,&peer));
    assert(!retained(0,0,0,0,&peer));
    peer.term++;
    assert(!retry(sent,0,&peer));
    peer.term -= 2;
    assert(!retry(sent,0,&peer));
    assert(!retry({101,0,42},0,nullptr));
    assert(!retry({101,1,42},0,nullptr));
    assert(!retry({101,UINT64_MAX,42},0,nullptr));
    uint64_t n=0;
    for (unsigned i=1; i<=50; ++i)
        for (unsigned m=0; m<=i; ++m)
            for (unsigned j=0; j<=50; ++j)
                for (unsigned c=0; c<=j; ++c)
                {
                    Status other{1,2,101,c,j,90};
                    const auto target = retry({101,i,0},m,&other);
                    if (target)
                    {
                        assert(target > c && target > m && target < i);
                        assert(target <= j+1);
                    }
                    ++n;
                }
    std::cout << "PASS native status, transport, ACK ordering, conflict filter, stale replies, match, retention, "
              << n << " bounds cases and 1071893 -> 917674\n";
}
