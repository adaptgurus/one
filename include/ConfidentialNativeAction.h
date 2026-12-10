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
        placement.clear();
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
        return action == "DEPLOY" || action == "SHUTDOWN" || action == "CANCEL" || action == "BACKUP" || action == "ATTACH_NIC";
    }
    static bool valid_result(const std::string& outcome)
    {
        return outcome == "SUCCESS" || outcome == "NO_EFFECT" || outcome == "UNKNOWN";
    }

    // The first controller dispatch fixes its placement. Never regenerate
    // the original receipt identity from a later mutable history record.
    // Keep the original three-field status encoding for inventory clients.
    bool load_placement(const std::string& value)
    {
        if (!valid_kind(kind) || sequence <= 0 ||
            value.compare(0, 5, "CCV2:") != 0 || value.size() > 128)
            return false;
        if (!placement.empty())
            return placement == value;
        const auto first = value.find(':', 5);
        if (first == std::string::npos)
            return false;
        const auto second = value.find(':', first + 1);
        if (second == std::string::npos)
            return false;
        const auto third = value.find(':', second + 1);
        if (third == std::string::npos)
            return false;
        long long history, host, start;
        if (!number(value.substr(5, first - 5), 2147483647LL, history) ||
            !number(value.substr(first + 1, second - first - 1), 2147483647LL, host) ||
            !number(value.substr(second + 1, third - second - 1), 999999999999LL, start) ||
            start == 0 ||
            value != compose(static_cast<int>(history), static_cast<int>(host), start))
            return false;
        placement = value;
        return true;
    }

    const std::string& encode_placement() const { return placement; }
    long long sequence_value() const { return sequence; }
    bool pending() const { return kind != "IDLE"; }
    bool matches(const std::string& action) const
    {
        return valid_kind(action) && kind == action && sequence > 0 && !placement.empty();
    }
    bool begin(const std::string& action, int history, int host, long long start)
    {
        if (pending() || !valid_kind(action) || sequence >= MAX_SEQUENCE ||
            history < 0 || host < 0 || start <= 0 || start > 999999999999LL)
            return false;
        ++sequence;
        kind = action;
        result = "PENDING";
        placement = compose(history, host, start);
        return true;
    }
    bool acknowledge(const std::string& outcome)
    {
        if (!valid_kind(kind) || placement.empty() || !valid_result(outcome))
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
        return valid_kind(kind) && !placement.empty() && valid_result(outcome) && result == outcome;
    }
    void settle()
    {
        if (valid_kind(kind) && !placement.empty() && (result == "SUCCESS" || result == "NO_EFFECT"))
        {
            kind = "IDLE";
            result = "NONE";
            placement.clear();
        }
    }
    void quarantine() { kind = "INVALID"; result = "UNKNOWN"; placement.clear(); }
    std::string encode() const { return std::to_string(sequence) + ":" + kind + ":" + result; }

    std::string generation(int history, int host, long long start) const
    {
        if (!valid_kind(kind) || sequence <= 0 || placement.empty() ||
            history < 0 || host < 0 || start <= 0 ||
            compose(history, host, start) != placement)
            return "";
        return placement;
    }
private:
    static bool number(const std::string& value, long long max, long long& out)
    {
        if (value.empty() || value.size() > 16 ||
            (value.size() > 1 && value.front() == '0'))
            return false;
        out = 0;
        for (char c : value)
        {
            if (c < '0' || c > '9' || out > (max - (c - '0')) / 10)
                return false;
            out = out * 10 + c - '0';
        }
        return true;
    }
    std::string compose(int history, int host, long long start) const
    {
        return "CCV2:" + std::to_string(history) + ":" + std::to_string(host) +
               ":" + std::to_string(start) + ":" + std::to_string(sequence) + ":" + kind;
    }
    std::string placement;
    long long sequence = 0;
    std::string kind = "IDLE";
    std::string result = "NONE";
};
#endif
