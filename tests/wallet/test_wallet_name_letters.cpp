// The name a wallet is stored under (WalletManager::canonicalWalletName):
// letters in any script are kept, so the registry row and the wallet file
// carry the name the user typed; only what cannot be part of a file name or
// would make two names look alike is dropped.

#include "wallet/wallet_manager.h"

#include <gtest/gtest.h>

#include <string>

namespace {

std::string Canonical(const std::string& name) {
    return dinero::WalletManager::canonicalWalletName(name);
}

bool ValidUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (len == 0 || i + len > s.size()) return false;
        for (size_t k = 1; k < len; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += len;
    }
    return true;
}

TEST(WalletNameLetters, LettersInEveryScriptAreKept) {
    EXPECT_EQ(Canonical("Štednja 貯金"), "Štednja 貯金");
    EXPECT_EQ(Canonical("Jürgen Weiß"), "Jürgen Weiß");
    EXPECT_EQ(Canonical("Çağrı İğ"), "Çağrı İğ");
    EXPECT_EQ(Canonical("Иван"), "Иван");
    EXPECT_EQ(Canonical("山田 表"), "山田 表");
}

TEST(WalletNameLetters, PunctuationAndSpacingAreCleanedAsBefore) {
    EXPECT_EQ(Canonical("My  Wallet!"), "My Wallet");
    EXPECT_EQ(Canonical("  a/b\\c:d*e?f\"g<h>i|j  "), "abcdefghij");
    EXPECT_EQ(Canonical("con"), "con_");
    EXPECT_EQ(Canonical("!!!"), "");
}

TEST(WalletNameLetters, InvalidAndInvisibleCharactersAreDropped) {
    EXPECT_EQ(Canonical(std::string("a\xFF" "b\xC3")), "ab");               // stray and cut-off bytes
    EXPECT_EQ(Canonical(std::string("a\xC0\xAF" "b")), "ab");               // overlong '/'
    EXPECT_EQ(Canonical(std::string("a\xED\xA0\x80" "b")), "ab");           // surrogate
    EXPECT_EQ(Canonical(std::string("a\xC2\x85" "b")), "ab");               // C1 control
    EXPECT_EQ(Canonical("a​b‮c⁦d﻿e"), "abcde");         // zero-width, overrides, BOM
    EXPECT_EQ(Canonical("​‮"), "");
}

TEST(WalletNameLetters, LongNamesAreCutAtACharacterBoundary) {
    // The desktop app accepts up to 64 characters; such a name is kept whole.
    std::string japanese;
    for (int i = 0; i < 64; ++i) japanese += "表";  // 3 bytes each
    EXPECT_EQ(Canonical(japanese), japanese);
    // Longer: cut to 64 characters.
    EXPECT_EQ(Canonical(japanese + "表表"), japanese);
    // Four-byte characters: cut at 200 bytes (50 characters), never mid-character.
    std::string wide;
    for (int i = 0; i < 64; ++i) wide += "\U00020000";
    const std::string cut = Canonical(wide);
    EXPECT_EQ(cut.size(), 200u);
    EXPECT_TRUE(ValidUtf8(cut));
    // A cut that would end in a space drops the space.
    const std::string spaced = std::string(63, 'a') + " b";
    EXPECT_EQ(Canonical(spaced), std::string(63, 'a'));
}

}  // namespace
