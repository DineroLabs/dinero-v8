#pragma once
#include <cstdint>
namespace dinero::consensus {
inline constexpr uint32_t kDineroShieldedUpgrade=0x32304e44; // DN02 in wire order
inline constexpr uint32_t kDineroRegtestHeight=120;
inline constexpr uint32_t kDineroWithdrawalHeight=kDineroRegtestHeight+2;
#ifdef DINERO_SHIELDED_REGTEST_FORK
// TEST-ONLY. The signed old-format component fixtures commit to lock height
// 12345, so they are never final below this build's boundary. Only
// tests/consensus/orchard_test_fixture.h may set this.
inline bool g_old_format_fixtures_only=false;
#endif
inline bool DineroShieldedActive(uint8_t network,uint32_t height) {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    return !g_old_format_fixtures_only && network==2 && height>=kDineroRegtestHeight;
#else
    return false;
#endif
}
inline bool DineroWithdrawalActive(uint8_t network,uint32_t height) {
    return DineroShieldedActive(network,height) && height>=kDineroWithdrawalHeight;
}
}
