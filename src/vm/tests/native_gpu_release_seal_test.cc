#include "NativeGPUReleaseSeal.h"
#include <cassert>
#include <iostream>

int main()
{
    // Managed graphics, mediated devices and ambiguous selectors require
    // explicit operation qualification, not the ordinary PCI path.
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","0302"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","0x0300"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","1200"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","0200"},{"PROFILE","fixture"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","0200"},{"TYPE","vGPU"}}));
    assert(native_pci_requires_qualified_lifecycle({{"VENDOR","10de"}}));
    assert(native_pci_requires_qualified_lifecycle({{"SHORT_ADDRESS","fixture"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","bad"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","ff00"}}));
    assert(native_pci_requires_qualified_lifecycle({{"CLASS","0000"}}));
    assert(!native_pci_requires_qualified_lifecycle({{"CLASS","0x0200"},{"TYPE","NIC"}}));
    assert(!native_pci_requires_qualified_lifecycle({{"CLASS","0108"}}));

    const std::string create = "0123456789abcdef0123456789abcdef";
    NativeGPUSelector pci{{"CLASS","0302"},{"VENDOR","10de"},{"DEVICE","26b9"},
                          {"PCI_ID","0"},{"VM_BUS","0x01"}};
    const auto bytes = native_gpu_release_bytes(0,101,11,"source-vm","0",create,{pci});
    assert(!bytes.empty());
    // This fixture is shared with the Go native BFF seal test.
    std::cout << bytes << "\n";
    assert(bytes != native_gpu_release_bytes(0,102,11,"source-vm","0",create,{pci}));
    assert(bytes != native_gpu_release_bytes(0,101,12,"source-vm","0",create,{pci}));
    assert(bytes != native_gpu_release_bytes(0,101,11,"source-vm","1",create,{pci}));
    assert(bytes != native_gpu_release_bytes(0,101,11,"other","0",create,{pci}));
    assert(bytes != native_gpu_release_bytes(0,101,11,"source-vm","0",
                    "1123456789abcdef0123456789abcdef",{pci}));
    auto changed = pci;
    changed["DEVICE"]="1234";
    assert(bytes != native_gpu_release_bytes(0,101,11,"source-vm","0",create,{changed}));
    changed=pci;
    changed["SHORT_ADDRESS"]="01:00.0";
    assert(native_gpu_release_bytes(0,101,11,"source-vm","0",create,{changed}).empty());
    changed=pci;
    changed["VM_BUS"]="0x100";
    assert(native_gpu_release_bytes(0,101,11,"source-vm","0",create,{changed}).empty());
    changed=pci;
    changed["PCI_ID"]="1";
    assert(native_gpu_release_bytes(0,101,11,"source-vm","0",create,{changed}).empty());
    assert(native_gpu_release_bytes(0,101,11,"source-vm","0",create,{pci,pci}).empty());
    assert(native_gpu_release_bytes(0,101,11,"source-vm","0",create,{pci,changed}) ==
           native_gpu_release_bytes(0,101,11,"source-vm","0",create,{changed,pci}));
}
