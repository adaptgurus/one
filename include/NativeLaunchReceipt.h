/* -------------------------------------------------------------------------- */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                */
/*                                                                            */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may    */
/* not use this file except in compliance with the License. You may obtain    */
/* a copy of the License at                                                   */
/*                                                                            */
/* http://www.apache.org/licenses/LICENSE-2.0                                 */
/*                                                                            */
/* Unless required by applicable law or agreed to in writing, software        */
/* distributed under the License is distributed on an "AS IS" BASIS,          */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   */
/* See the License for the specific language governing permissions and        */
/* limitations under the License.                                             */
/* -------------------------------------------------------------------------- */
#ifndef NATIVE_LAUNCH_RECEIPT_H_
#define NATIVE_LAUNCH_RECEIPT_H_

#include "ConfidentialNativeAction.h"

#include <sstream>
#include <string>

// The attempt UUID correlates an existing authenticated native driver reply;
// it is not an attestation credential or an independent fencing authority.
inline bool native_launch_uuid(const std::string& value)
{
    if (value.size() != 36)
    {
        return false;
    }
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        const char c = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23)
        {
            if (c != '-') return false;
        }
        else if (!((c >= '0' && c <= '9') ||
                   (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
        {
            return false;
        }
    }
    return true;
}

// Protected launches have one exact correlation tuple: original confidential
// placement generation, domain UUID and controller-persisted native attempt.
// Ordinary unprotected launches do not enter this parser; dynamic GPU creation
// keeps its independent original request hash/ID/release-seal owner.
inline bool native_launch_generation(const std::string& value)
{
    const auto action = value.rfind(':');
    if (action == std::string::npos || value.substr(action + 1) != "DEPLOY" || action == 0)
        return false;
    const auto sequence = value.rfind(':', action - 1);
    if (sequence == std::string::npos)
        return false;
    ConfidentialNativeAction original;
    return original.load(value.substr(sequence + 1, action - sequence - 1) + ":DEPLOY:PENDING") &&
           original.load_placement(value) && original.matches("DEPLOY");
}

inline bool native_launch_receipt(const std::string& payload,
        const std::string& generation, const std::string& attempt,
        std::string& deployment)
{
    std::istringstream input(payload);
    std::string observed_generation, id, kind, observed_attempt, trailing;
    if (!native_launch_generation(generation) || !native_launch_uuid(attempt) ||
        !(input >> observed_generation >> id >> kind >> observed_attempt) || input >> trailing ||
        observed_generation != generation || !native_launch_uuid(id) ||
        kind != "LS_NATIVE_LAUNCH_VERIFIED" || observed_attempt != attempt)
        return false;
    deployment = id;
    return true;
}

// Only the two exact original DEPLOY outcomes may settle the original
// action. In particular, malformed READ replies (including a NO_EFFECT
// token with an observation suffix) cannot become a destructive failure.
enum class NativeLaunchFailure { INVALID, NO_EFFECT, OUTCOME_UNKNOWN };

inline NativeLaunchFailure native_launch_failure(const std::string& payload,
        const std::string& generation)
{
    std::istringstream input(payload);
    std::string observed_generation, result, trailing;
    if (!native_launch_generation(generation) ||
        !(input >> observed_generation >> result) || input >> trailing ||
        observed_generation != generation)
        return NativeLaunchFailure::INVALID;
    if (result == "CCV2_NO_EFFECT")
        return NativeLaunchFailure::NO_EFFECT;
    if (result == "CCV2_OUTCOME_UNKNOWN")
        return NativeLaunchFailure::OUTCOME_UNKNOWN;
    return NativeLaunchFailure::INVALID;
}

// A failed READ is not evidence that the earlier launch had no effect. This
// finite observational result cannot release a claim, change its result, or
// authorize another dispatch. The driver emits it only for an explicit READ.
inline bool native_launch_observation_unavailable(const std::string& payload,
        const std::string& generation, const std::string& attempt)
{
    std::istringstream input(payload);
    std::string observed_generation, kind, observed_attempt, operation, trailing;
    return native_launch_generation(generation) && native_launch_uuid(attempt) &&
           static_cast<bool>(input >> observed_generation >> kind >> observed_attempt >> operation) &&
           !(input >> trailing) && observed_generation == generation &&
           kind == "CCV2_OBSERVATION_UNAVAILABLE" && observed_attempt == attempt && operation == "READ";
}
#endif
