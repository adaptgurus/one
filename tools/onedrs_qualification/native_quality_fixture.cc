// Source-only bridge: real native private-store preparation, no daemon or RPC.
#include "OneDRSQuality.h"
#include "OneDRSAdmission.h"
#include "NebulaUtil.h"
#include <fstream>
#include <iostream>
#include <iterator>

int main(int argc, char** argv)
{
    if (argc != 7) return 2;
    std::ifstream input(argv[2], std::ios::binary);
    if (!input) return 2;
    const std::string original((std::istreambuf_iterator<char>(input)), {});
    one_drs_admission::InputBinding binding;
    binding.nonce = argv[3]; binding.epoch = std::string(64, '2');
    binding.instance = std::string(64, '4'); binding.mode = "OPTIMIZE";
    binding.resource_id = std::stoi(argv[6]);
    binding.input_sha256 = one_util::sha256_digest(original);
    std::string error;
    if (!one_drs_quality::Store(argv[1]).prepare(original, binding, argv[4], argv[5], error))
    {
        std::cerr << "Native private input preparation refused\n";
        return 1;
    }
    // Only a digest is returned. Raw fixture bytes stay in the private store.
    std::cout << binding.input_sha256 << '\n';
    return 0;
}
