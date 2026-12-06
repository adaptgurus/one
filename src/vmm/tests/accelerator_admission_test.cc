/* SPDX-License-Identifier: Apache-2.0 */
#include "AcceleratorAdmission.h"
#include "Template.h"
#include <cassert>

int main()
{
    Template ordinary;
    std::string error;
    assert(accelerator_admission::validate(ordinary, 12, false, error));

    Template gpu;
    gpu.add("TEMPLATE_ID", 71);
    gpu.set(new VectorAttribute("PCI", {{"CLASS","0302"},{"VENDOR","10de"},{"DEVICE","1234"}}));
    gpu.set(new VectorAttribute(accelerator_admission::FIELD, {
        {"VERSION","1"},{"MODE","GPU_PASSTHROUGH"},{"CLASS","0302"},
        {"VENDOR","10de"},{"DEVICE","1234"},{"COUNT","1"},
        {"TEMPLATE_ID","71"},{"GROUP_ID","12"}}));
    assert(accelerator_admission::validate(gpu, 12, true, error));
    assert(!accelerator_admission::validate(gpu, 12, false, error));
    assert(!accelerator_admission::validate(gpu, 13, true, error));
    gpu.add("TEMPLATE_ID", 72);
    assert(!accelerator_admission::validate(gpu, 12, true, error));
    return 0;
}
