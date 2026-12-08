// Test executable only. Match tests/daemon/orchard_wallet_cycle_daemon.cpp's
// coupled historical profile. The released SDK is built before this override.
#include "consensus/chainparams.h"
#include "consensus/orchard_profile.h"
#include <stdexcept>
namespace dinero {
static void SelectShieldedQualification(Chain chain) {
    if (chain != Chain::REGTEST) throw std::runtime_error("regtest required");
    SelectParams(chain);
    auto& params = MutableParams();
    params.shielded_cv_binding_activation_height = 1;
    params.shielded_epoch_reset_height = 1;
    params.shielded_spend_auth_activation_height = 2;
    params.shielded_spend_auth_epoch_reset_height = 2;
    consensus::ConfigureOrchardRelease(params, 102, 1);
    params.regtest_enforce_pow = true;
    params.magic = static_cast<uint32_t>(std::stoul(ConsensusChecksum(params).substr(0, 8), nullptr, 16));
    if (!params.magic || params.magic == 0xFABFB5DAu || params.magic == 0xD1A0C0DEu ||
        params.magic == 0xDAB5BFFAu) throw std::runtime_error("regtest magic collision");
}
}
#define SelectParams SelectShieldedQualification
