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

inline bool native_launch_receipt(const std::string& payload,
        const std::string& attempt, std::string& deployment)
{
    std::istringstream input(payload);
    std::string id, kind, observed, trailing;
    if (!native_launch_uuid(attempt) ||
        !(input >> id >> kind >> observed) || input >> trailing ||
        !native_launch_uuid(id) || kind != "LS_NATIVE_LAUNCH_VERIFIED" ||
        observed != attempt)
    {
        return false;
    }
    deployment = id;
    return true;
}
#endif
