#pragma once
// The Dinero shielded pool as a scheduled network upgrade: what a node reports,
// what it announces to peers and from when it asks the same of them.
#include "consensus/chainparams.h"
#include "consensus/dinero_shielded_profile.h"

namespace dinero::consensus {
inline uint8_t ShieldedNetworkCode(const ChainParams& params) {
    return params.name=="mainnet"?0:params.name=="testnet"?1:params.name=="regtest"?2:0xff;
}
// The pool follows Orchard, so it is not scheduled where Orchard is not.
inline uint32_t DineroShieldedHeight(const ChainParams& params) {
    return params.orchard_activation_height==UINT32_MAX?kDineroUnscheduled
        :DineroShieldedHeight(ShieldedNetworkCode(params));
}
// The checksum that a node saves with its data: ConsensusChecksum without the
// Dinero pool. Data saved before the pool had a height must still open after it.
std::string StoredDataChecksum(const ChainParams& params);
// Peer policy, not a block rule. Like the Orchard cutoff it looks at the next
// block after the locally validated tip.
inline bool DineroServiceCutoffActive(const ChainParams& params,uint32_t validated_tip) {
    return DineroShieldedHeight(params)!=kDineroUnscheduled && validated_tip!=UINT32_MAX &&
        DineroShieldedActive(ShieldedNetworkCode(params),validated_tip+1);
}
}
