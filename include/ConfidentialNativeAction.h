/* SPDX-License-Identifier: Apache-2.0 */
#ifndef CONFIDENTIAL_NATIVE_ACTION_H_
#define CONFIDENTIAL_NATIVE_ACTION_H_
#include <string>

// Controller-owned correlation, persisted in the original VM record.
// Not a native effect receipt, hardware attestation or separate journal.
class ConfidentialNativeAction
{
public:
    static constexpr long long MAX_SEQUENCE = 9007199254740991LL;
    bool load(const std::string& encoded)
    {
        sequence = 0;
        kind = "INVALID";
        result = "UNKNOWN";
        const auto sep = encoded.find(':');
        if (sep == std::string::npos || sep == 0 || sep > 16 ||
            (sep > 1 && encoded.front() == '0'))
            return false;
        long long n = 0;
        for (std::size_t i = 0; i < sep; ++i)
        {
            char c = encoded[i];
            if (c < '0' || c > '9' || n > (MAX_SEQUENCE - (c - '0')) / 10)
                return false;
            n = n * 10 + (c - '0');
        }
        const auto second = encoded.find(':', sep + 1);
        if (second == std::string::npos)
            return false;
        const auto action = encoded.substr(sep + 1, second - sep - 1);
        const auto outcome = encoded.substr(second + 1);
        if ((action == "IDLE" && outcome != "NONE") ||
            (action != "IDLE" && (!valid_kind(action) || n == 0 ||
              (outcome != "PENDING" && !valid_result(outcome)))))
            return false;
        sequence = n;
        kind = action;
        result = outcome;
        return true;
    }

    static bool valid_kind(const std::string& action)
    {
        return action == "DEPLOY" || action == "SHUTDOWN" || action == "CANCEL";
    }
    static bool valid_result(const std::string& outcome)
    {
        return outcome == "SUCCESS" || outcome == "NO_EFFECT" || outcome == "UNKNOWN";
    }

    bool pending() const { return kind != "IDLE"; }
    bool matches(const std::string& action) const
    {
        return valid_kind(action) && kind == action && sequence > 0;
    }
    bool begin(const std::string& action)
    {
        if (pending() || !valid_kind(action) || sequence >= MAX_SEQUENCE)
            return false;
        ++sequence;
        kind = action;
        result = "PENDING";
        return true;
    }
    bool acknowledge(const std::string& outcome)
    {
        if (!valid_kind(kind) || !valid_result(outcome))
            return false;
        // A duplicate exact acknowledgement is read-only/idempotent. A
        // contradictory later result cannot rewrite the original receipt.
        if (result != "PENDING")
            return result == outcome;
        result = outcome;
        return true;
    }
    bool has_result(const std::string& outcome) const
    {
        return valid_kind(kind) && valid_result(outcome) && result == outcome;
    }
    void settle()
    {
        if (valid_kind(kind) && (result == "SUCCESS" || result == "NO_EFFECT"))
        {
            kind = "IDLE";
            result = "NONE";
        }
    }
    void quarantine() { kind = "INVALID"; result = "UNKNOWN"; }
    std::string encode() const { return std::to_string(sequence) + ":" + kind + ":" + result; }

    std::string generation(int history, int host, long long start) const
    {
        if (!valid_kind(kind) || sequence <= 0 || history < 0 || host < 0 || start <= 0)
            return "";
        return "CCV2:" + std::to_string(history) + ":" + std::to_string(host) +
               ":" + std::to_string(start) + ":" + std::to_string(sequence) + ":" + kind;
    }
private:
    long long sequence = 0;
    std::string kind = "IDLE";
    std::string result = "NONE";
};
#endif
