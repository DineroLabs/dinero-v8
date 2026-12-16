// Fixed PoW regtest schedule shared by the SDK driver and its full peers.
// The shipping SDK is built before this fixture is compiled.
#include "consensus/chainparams.h"
#include "consensus/orchard_profile.h"
#include <stdexcept>
namespace dinero {
static inline void ConfigureMobileOrchardProfile(ChainParams& params) {
    params.shielded_cv_binding_activation_height = 1;
    params.shielded_epoch_reset_height = 1;
    params.shielded_spend_auth_activation_height = 2;
    params.shielded_spend_auth_epoch_reset_height = 2;
    consensus::ConfigureOrchardRelease(params, 102, 1);
    // Stateless handoff authenticates the catalog in the first Orchard block.
    params.orchard_catalog_commitment_activation_height = params.orchard_activation_height;
    params.state_commitment_burial_depth = 1;
}
static inline void SelectShieldedQualification(Chain chain) {
    if (chain != Chain::REGTEST) throw std::runtime_error("regtest required");
    SelectParams(chain);
    auto& params = MutableParams();
    ConfigureMobileOrchardProfile(params);
    params.regtest_enforce_pow = true;
    params.magic = static_cast<uint32_t>(std::stoul(ConsensusChecksum(params).substr(0, 8), nullptr, 16));
    if (!params.magic || params.magic == 0xFABFB5DAu || params.magic == 0xD1A0C0DEu ||
        params.magic == 0xDAB5BFFAu) throw std::runtime_error("regtest magic collision");
}
}
