/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MEMORY_ENCRYPTION_PROFILE_H_
#define MEMORY_ENCRYPTION_PROFILE_H_

#include "Attribute.h"

#include <cstddef>
#include <string>
#include <vector>

// Only the exact native 7.4 KVM launch modes implemented by this driver.
// Detection of a newer hardware mode is not permission to launch it.
namespace memory_encryption
{
enum class Profile { NONE, SEV, SEV_ES, INVALID };

inline Profile classify(std::size_t blocks, std::size_t scalars,
                        std::size_t fields, const std::string& type)
{
    if (scalars != 0 || blocks > 1)
        return Profile::INVALID;
    if (blocks == 0)
        return Profile::NONE;
    if (fields != 1)
        return Profile::INVALID;
    if (type == "SEV")
        return Profile::SEV;
    if (type == "SEV-ES")
        return Profile::SEV_ES;
    return Profile::INVALID;
}

inline Profile from_attributes(const std::vector<const VectorAttribute*>& blocks,
                               const std::vector<const SingleAttribute*>& scalars)
{
    if (blocks.empty())
        return classify(0, scalars.size(), 0, "");
    return classify(blocks.size(), scalars.size(), blocks.front()->value().size(),
                    blocks.front()->vector_value("TYPE"));
}

template<typename VM>
Profile from_vm(const VM& vm)
{
    std::vector<const VectorAttribute*> blocks;
    std::vector<const SingleAttribute*> scalars;
    vm.get_template_attribute("MEMORY_ENCRYPTION", blocks);
    vm.get_template_attribute("MEMORY_ENCRYPTION", scalars);
    return from_attributes(blocks, scalars);
}

inline bool valid_for_driver(Profile profile, const std::string& driver)
{
    return profile == Profile::NONE ||
           ((profile == Profile::SEV || profile == Profile::SEV_ES) &&
            driver == "kvm");
}
}

#endif
