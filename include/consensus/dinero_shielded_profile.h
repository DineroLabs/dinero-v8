#pragma once
#include <cstdint>
namespace dinero::consensus {
inline constexpr uint32_t kDineroShieldedUpgrade=0x32304e44; // DN02 in wire order
inline constexpr uint32_t kDineroMainnetHeight=230000;
inline constexpr uint32_t kDineroRegtestHeight=120;
inline constexpr uint32_t kDineroUnscheduled=UINT32_MAX;
// The only source of the first block of the pool, by network code (0 mainnet,
// 1 testnet, 2 regtest). Testnet has none.
inline constexpr uint32_t DineroShieldedHeight(uint8_t network) {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(network==2)return kDineroRegtestHeight;
#endif
    return network==0?kDineroMainnetHeight:kDineroUnscheduled;
}
// Payments out of the pool to a public address start two blocks later.
inline constexpr uint32_t DineroWithdrawalHeight(uint8_t network) {
    const auto start=DineroShieldedHeight(network);
    return start>=kDineroUnscheduled-2?kDineroUnscheduled:start+2;
}
#ifdef DINERO_SHIELDED_REGTEST_FORK
// TEST-ONLY. The signed old-format component fixtures commit to lock height
// 12345, so they are never final below this build's boundary. Only
// tests/consensus/orchard_test_fixture.h may set this.
inline bool g_old_format_fixtures_only=false;
#endif
inline bool DineroShieldedActive(uint8_t network,uint32_t height) {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(g_old_format_fixtures_only)return false;
#endif
    const auto start=DineroShieldedHeight(network);
    return start!=kDineroUnscheduled && height>=start;
}
inline bool DineroWithdrawalActive(uint8_t network,uint32_t height) {
    return DineroShieldedActive(network,height) && height>=DineroWithdrawalHeight(network);
}
// Which shielded format may appear at a height. Recorded is only for reading
// back blocks this node connected before: an older version also took the old
// format after the start, and those blocks stay in the recorded history after
// they are undone. Never use it to accept a block or a transaction.
enum class ShieldedFormatRule : uint8_t { Block, Recorded };
inline bool ShieldedFormatAllowed(uint8_t network,uint32_t height,bool dinero,bool withdrawal,
                                  ShieldedFormatRule rule=ShieldedFormatRule::Block) {
    if(!dinero)return rule==ShieldedFormatRule::Recorded || !DineroShieldedActive(network,height);
    return DineroShieldedActive(network,height) && (!withdrawal || DineroWithdrawalActive(network,height));
}
// Wallet policy, not a block rule. An old-format transaction that no block
// took before the switch can never be mined on this chain. The wallet lets go
// of it once the switch is this many blocks deep, so that a short
// reorganisation across the switch does not make it valid again unnoticed.
inline constexpr uint32_t kDineroOldFormatReleaseDepth=10;
inline bool DineroOldFormatReleased(uint8_t network,uint32_t height) {
    return height>=kDineroOldFormatReleaseDepth &&
        DineroShieldedActive(network,height-kDineroOldFormatReleaseDepth);
}
}
