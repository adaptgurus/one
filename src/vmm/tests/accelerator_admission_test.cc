/* SPDX-License-Identifier: Apache-2.0 */
#include "AcceleratorAdmission.h"
#include "Template.h"
#include <cassert>

int main()
{
    Template ordinary;
    std::string error;
    assert(accelerator_admission::validate(ordinary, 12, false, error));

    Template expected_ordinary;
    expected_ordinary.add("TEMPLATE_ID", 71);
    expected_ordinary.set(new VectorAttribute(accelerator_admission::FIELD, {
        {"VERSION","1"},{"MODE","NONE"},{"TEMPLATE_ID","71"},{"GROUP_ID","12"}}));
    assert(accelerator_admission::validate(expected_ordinary, 12, true, error));
    assert(!accelerator_admission::validate(expected_ordinary, 12, false, error));
    assert(!accelerator_admission::validate(expected_ordinary, 13, true, error));
    expected_ordinary.set(new VectorAttribute("PCI", {
        {"CLASS","0200"},{"VENDOR","8086"},{"DEVICE","1234"}}));
    assert(accelerator_admission::validate(expected_ordinary, 12, true, error));
    expected_ordinary.erase("PCI");
    expected_ordinary.set(new VectorAttribute("PCI", {
        {"CLASS","0302"},{"VENDOR","10de"},{"DEVICE","1234"}}));
    assert(!accelerator_admission::validate(expected_ordinary, 12, true, error));
    expected_ordinary.erase("PCI");
    expected_ordinary.set(new VectorAttribute("MEMORY_ENCRYPTION", {{"TYPE","SEV"}}));
    assert(!accelerator_admission::validate(expected_ordinary, 12, true, error));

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

    const std::string request = "cc-11111111111111111111111111111111";
    Template scoped;
    scoped.add("TEMPLATE_ID", 71);
    scoped.add("LAYERSENTRY_RESOURCE_ID", request);
    scoped.set(new VectorAttribute("PCI", {{"CLASS","0302"},{"VENDOR","10de"},{"DEVICE","1234"}}));
    scoped.set(new VectorAttribute(accelerator_admission::FIELD, {
        {"VERSION","2"},{"MODE","GPU_PASSTHROUGH"},{"CLASS","0302"},
        {"VENDOR","10de"},{"DEVICE","1234"},{"COUNT","1"},
        {"TEMPLATE_ID","71"},{"GROUP_ID","12"},{"REQUEST_ID",request}}));
    assert(accelerator_admission::validate(scoped, 12, true, error));
    scoped.erase("LAYERSENTRY_RESOURCE_ID");
    assert(!accelerator_admission::validate(scoped, 12, true, error));
    return 0;
}
