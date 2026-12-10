#include "NativeLaunchReceipt.h"
#include "NativeDriverRequest.h"
#include <cassert>
#include <initializer_list>

int main()
{
    const std::string attempt = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";
    const std::string id = "11111111-2222-3333-4444-555555555555";
    const std::string generation = "CCV2:1:2:100:1:DEPLOY";
    const std::string valid = generation + " " + id + " LS_NATIVE_LAUNCH_VERIFIED " + attempt;
    std::string deployment;
    assert(native_launch_receipt(valid, generation, attempt, deployment) && deployment == id);
    for (const auto& payload : {
            id, id + " CCV1_LAUNCH", id + " LS_NATIVE_LAUNCH_VERIFIED " + attempt,
            valid + " extra", valid + " " + valid,
            generation + " one-1 LS_NATIVE_LAUNCH_VERIFIED " + attempt,
            generation + " " + id + " LS_NATIVE_LAUNCH_VERIFIED " + id,
            std::string("CCV2:1:3:100:1:DEPLOY ") + id + " LS_NATIVE_LAUNCH_VERIFIED " + attempt,
            std::string("CCV2:1:2:101:1:DEPLOY ") + id + " LS_NATIVE_LAUNCH_VERIFIED " + attempt,
            std::string("CCV2:1:2:100:2:DEPLOY ") + id + " LS_NATIVE_LAUNCH_VERIFIED " + attempt})
    {
        deployment = "unchanged";
        assert(!native_launch_receipt(payload, generation, attempt, deployment));
        assert(deployment == "unchanged");
    }
    assert(!native_launch_receipt(valid, "", attempt, deployment));
    assert(!native_launch_receipt(valid, generation, "", deployment));
    for (const auto* value : {"CCV2:01:2:100:1:DEPLOY", "CCV2:1:2:0:1:DEPLOY",
            "CCV2:1:2:100:0:DEPLOY", "CCV2:1:2:100:1:SHUTDOWN",
            "CCV2:2147483648:2:100:1:DEPLOY", "CCV2:1:2:100:9007199254740992:DEPLOY"})
        assert(!native_launch_generation(value));
    assert(!native_launch_uuid(attempt + "x"));
    assert(!native_launch_uuid("gggggggg-bbbb-cccc-dddd-eeeeeeeeeeee"));

    ConfidentialNativeAction original;
    assert(original.begin("DEPLOY", 1, 2, 100));
    const auto before = original.encode();
    const auto placement = original.encode_placement();
    const auto unavailable = generation + " CCV2_OBSERVATION_UNAVAILABLE " + attempt + " READ";
    assert(native_launch_failure(generation + " CCV2_NO_EFFECT", generation) ==
           NativeLaunchFailure::NO_EFFECT);
    assert(native_launch_failure(generation + " CCV2_OUTCOME_UNKNOWN", generation) ==
           NativeLaunchFailure::OUTCOME_UNKNOWN);
    for (const auto& payload : {unavailable, generation, generation + " INVALID",
            generation + " CCV2_NO_EFFECT " + attempt + " READ",
            generation + " CCV2_OUTCOME_UNKNOWN extra",
            generation + " CCV2_OBSERVATION_UNAVAILABLE " + id + " READ",
            std::string("CCV2:1:3:100:1:DEPLOY CCV2_NO_EFFECT")})
        assert(native_launch_failure(payload, generation) == NativeLaunchFailure::INVALID);
    assert(native_launch_observation_unavailable(unavailable, generation, attempt));
    for (const auto& payload : {unavailable + " extra", unavailable + " READ",
            generation + " CCV2_OBSERVATION_UNAVAILABLE " + attempt,
            generation + " CCV2_OBSERVATION_UNAVAILABLE " + id + " READ",
            generation + " CCV2_OBSERVATION_UNAVAILABLE " + attempt + " COMMIT",
            generation + " CCV2_NO_EFFECT " + attempt + " READ"})
        assert(!native_launch_observation_unavailable(payload, generation, attempt));
    assert(!native_launch_observation_unavailable(unavailable, "CCV2:1:3:100:1:DEPLOY", attempt));
    assert(original.encode() == before && original.encode_placement() == placement);
    // A later correct receipt cannot rewrite an original durable UNKNOWN.
    assert(original.acknowledge("UNKNOWN"));
    const auto unknown = original.encode();
    assert(native_launch_receipt(valid, generation, attempt, deployment));
    assert(!original.acknowledge("SUCCESS") && !original.acknowledge("NO_EFFECT"));
    original.settle();
    assert(original.encode() == unknown && original.pending());

    for (const std::string operation : {"DEPLOY", "SHUTDOWN", "CANCEL"})
    {
        NativeDriverRequestState ticket;
        ticket.operation = operation;
        ticket.owner.assign(64, 'a');
        ticket.token.assign(64, 'b');
        ticket.state = 3;
        ticket.lcm_state = 8;
        auto complete = [&] {
            return one_drs_driver::consumed_confidential_success(ticket, operation, 3, 8);
        };
        // An explicitly retired ticket is not a consumed success.
        assert(!complete());
        ticket.result = "FAILURE";
        assert(!complete());
        ticket.result = "SUCCESS";
        ticket.pending = true;
        assert(!complete());
        ticket.pending = false;
        assert(complete());
        assert(!one_drs_driver::consumed_confidential_success(ticket, operation, 3, 9));
        assert(!one_drs_driver::consumed_confidential_success(ticket, operation, 4, 8));
        ticket.operation = "CLEANUP";
        assert(!complete());
        ticket.operation = operation;
        ticket.token.clear();
        assert(!complete());
        ticket.token.assign(64, 'b');
        ticket.owner.clear();
        assert(!complete());
    }
}
