#pragma once
#include <cstdint>
namespace dinero::consensus {
inline constexpr uint32_t kDineroShieldedUpgrade=0x32304e44; // DN02 in wire order
inline constexpr uint32_t kDineroRegtestHeight=120;
inline constexpr uint32_t kDineroWithdrawalHeight=kDineroRegtestHeight+2;
inline constexpr bool DineroShieldedActive(uint8_t network,uint32_t height) {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    return network==2 && height>=kDineroRegtestHeight;
#else
    return false;
#endif
}
inline constexpr bool DineroWithdrawalActive(uint8_t network,uint32_t height) {
    return DineroShieldedActive(network,height) && height>=kDineroWithdrawalHeight;
}
}
