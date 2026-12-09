// Lasting restore status (wallet_restore_recovery_v1): stored text, how a
// restore's result becomes a stored state, and what wallet.getwalletinfo
// reports for it.

#include <gtest/gtest.h>

#include "wallet/restore_recovery.h"

#include <optional>
#include <set>

using namespace dinero::wallet;

TEST(RestoreRecovery, StoredTextRoundTrips) {
    const RestoreRecoveryRecord record{"rescan", "incomplete", "rescan failed: a|b", false};
    const auto decoded = DecodeRestoreRecovery(EncodeRestoreRecovery(record));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->route, "rescan");
    EXPECT_EQ(decoded->state, "incomplete");
    EXPECT_EQ(decoded->detail, "rescan failed: a|b");
    EXPECT_FALSE(decoded->p2mr_unavailable);
    const auto unavailable = DecodeRestoreRecovery(
        EncodeRestoreRecovery({"native_v3", "in_progress", "", true}));
    ASSERT_TRUE(unavailable.has_value());
    EXPECT_TRUE(unavailable->p2mr_unavailable);
    EXPECT_FALSE(DecodeRestoreRecovery("").has_value());
    EXPECT_FALSE(DecodeRestoreRecovery("v1|other|complete|1|").has_value());
    EXPECT_FALSE(DecodeRestoreRecovery("v1|rescan|done|1|").has_value());
    EXPECT_FALSE(DecodeRestoreRecovery("v1|rescan|complete").has_value());
}

TEST(RestoreRecovery, RescanRouteOutcome) {
    const auto done = FinishRescanRestore(false, std::nullopt, false, "");
    EXPECT_EQ(done.state, "complete");
    EXPECT_TRUE(done.detail.empty());

    const auto p2mr = FinishRescanRestore(false, std::string("store busy"), false, "");
    EXPECT_EQ(p2mr.state, "incomplete");
    EXPECT_NE(p2mr.detail.find("store busy"), std::string::npos);

    const auto rescan = FinishRescanRestore(false, std::nullopt, true, "index unavailable");
    EXPECT_EQ(rescan.state, "incomplete");
    EXPECT_NE(rescan.detail.find("chain rescan failed: index unavailable"), std::string::npos);

    const auto both = FinishRescanRestore(false, std::string("store busy"), true, "");
    EXPECT_NE(both.detail.find("store busy"), std::string::npos);
    EXPECT_NE(both.detail.find("chain rescan failed"), std::string::npos);

    const auto no_master = FinishRescanRestore(true, std::nullopt, false, "");
    EXPECT_EQ(no_master.state, "incomplete");
    EXPECT_NE(no_master.detail.find("no P2MR master"), std::string::npos);
}

TEST(RestoreRecovery, ReportedState) {
    const RestoreRecoveryRecord rescanning{"rescan", "in_progress", "", false};
    EXPECT_EQ(ViewRestoreRecovery(rescanning, true, false, false, false).state, "in_progress");
    // Recorded in progress, but no restore is running: the node stopped during it.
    EXPECT_EQ(ViewRestoreRecovery(rescanning, false, false, false, false).state, "interrupted");
    EXPECT_EQ(ViewRestoreRecovery({"rescan", "complete", "", false}, false, false, true, false).state, "complete");
    const auto incomplete = ViewRestoreRecovery({"rescan", "incomplete", "x", false}, false, false, false, false);
    EXPECT_EQ(incomplete.state, "incomplete");
    EXPECT_EQ(incomplete.detail, "x");

    const RestoreRecoveryRecord v3{"native_v3", "in_progress", "", false};
    EXPECT_EQ(ViewRestoreRecovery(v3, false, false, true, false).state, "waiting_for_unlock");
    EXPECT_EQ(ViewRestoreRecovery(v3, false, false, false, false).state, "in_progress");
    EXPECT_EQ(ViewRestoreRecovery(v3, false, true, true, false).state, "complete");
    // v3 history complete does not mean P2MR was recovered without a master.
    const auto v3_no_master = ViewRestoreRecovery(v3, false, true, false, true);
    EXPECT_EQ(v3_no_master.state, "incomplete");
    EXPECT_NE(v3_no_master.detail.find("no P2MR master"), std::string::npos);
}

// Whether P2MR is unavailable is read from the wallet when reported, not
// from the record: a master issued after the restore makes it available, and
// a record written as available does not hide a master that is missing now.
TEST(RestoreRecovery, ReportedStateUsesTheWalletsMasterNow) {
    const RestoreRecoveryRecord recorded_unavailable{"native_v3", "in_progress", "", true};
    EXPECT_EQ(ViewRestoreRecovery(recorded_unavailable, false, true, false, false).state, "complete");
    const RestoreRecoveryRecord recorded_available{"native_v3", "in_progress", "", false};
    EXPECT_EQ(ViewRestoreRecovery(recorded_available, false, true, false, true).state, "incomplete");
}

TEST(RestoreRecovery, FullRescanCompletesUnfinishedRestore) {
    const RestoreRecoveryRecord incomplete{"rescan", "incomplete", "x", false};
    EXPECT_TRUE(RescanCompletesRestore(incomplete, false, true, true, true));
    EXPECT_TRUE(RescanCompletesRestore({"rescan", "in_progress", "", false}, false, true, true, true));
    EXPECT_FALSE(RescanCompletesRestore(incomplete, true, true, true, true));   // the restore's own rescan
    EXPECT_FALSE(RescanCompletesRestore(incomplete, false, false, true, true)); // not from height 0
    EXPECT_FALSE(RescanCompletesRestore(incomplete, false, true, true, false)); // P2MR window not covered
    EXPECT_FALSE(RescanCompletesRestore(incomplete, false, true, false, true)); // no P2MR master now
    EXPECT_FALSE(RescanCompletesRestore({"native_v3", "in_progress", "", false}, false, true, true, true));
    // The record's own flag is history; the wallet's master now decides.
    EXPECT_TRUE(RescanCompletesRestore({"rescan", "incomplete", "x", true}, false, true, true, true));
}

// The P2MR addresses a restore looks for are account 0, external, leaf 0.
TEST(RestoreRecovery, RestoreP2mrIndexOfAPath) {
    EXPECT_EQ(RestoreP2mrIndex("m/88'/1448'/0'/0/0", 0), std::optional<uint32_t>(0));
    EXPECT_EQ(RestoreP2mrIndex("m/88'/1448'/0'/0/44", 0), std::optional<uint32_t>(44));
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/0'/0/3", 1).has_value());   // another leaf
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/1'/0/3", 0).has_value());   // another account
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/0'/1/3", 0).has_value());   // change
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/0'/0/", 0).has_value());
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/0'/0/3x", 0).has_value());
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/0'/0/-3", 0).has_value());
    EXPECT_FALSE(RestoreP2mrIndex("m/88'/1448'/0'/0/99999999999", 0).has_value());
}

// The window is the run of registered indices from 0: other indices, however
// many, do not stand in for a missing one.
TEST(RestoreRecovery, RestoreP2mrWindowCountsFromZero) {
    EXPECT_EQ(RestoreP2mrWindow({}), 0u);
    std::set<uint32_t> others;
    for (uint32_t i = 20; i < 40; ++i) others.insert(i);
    EXPECT_EQ(RestoreP2mrWindow(others), 0u);
    std::set<uint32_t> first;
    for (uint32_t i = 0; i < 20; ++i) first.insert(i);
    EXPECT_EQ(RestoreP2mrWindow(first), 20u);
    first.erase(7);
    EXPECT_EQ(RestoreP2mrWindow(first), 7u);
}

// The window must reach 20 past the highest index with history (a moving gap
// limit), and at least 20 when none has any.
TEST(RestoreRecovery, RestoreP2mrWindowNeededMovesWithUse) {
    EXPECT_EQ(RestoreP2mrWindowNeeded(std::nullopt), 20u);
    EXPECT_EQ(RestoreP2mrWindowNeeded(0u), 21u);
    EXPECT_EQ(RestoreP2mrWindowNeeded(19u), 40u);
    EXPECT_EQ(RestoreP2mrWindowNeeded(25u), 46u);
}

// Each widening is a full rescan, so the step doubles (20, 40, 80, ...) and
// a long history costs about log2(N/20) rescans; never less than needed.
// After the last allowed widening there is no next window.
TEST(RestoreRecovery, RestoreP2mrNextWindowDoublesItsStep) {
    EXPECT_EQ(RestoreP2mrNextWindow(20, 31, 0), std::optional<size_t>(40));
    EXPECT_EQ(RestoreP2mrNextWindow(40, 51, 1), std::optional<size_t>(80));
    EXPECT_EQ(RestoreP2mrNextWindow(80, 91, 2), std::optional<size_t>(160));
    EXPECT_EQ(RestoreP2mrNextWindow(20, 500, 0), std::optional<size_t>(500));  // never short of needed
    EXPECT_EQ(RestoreP2mrNextWindow(0, 20, 0), std::optional<size_t>(20));     // the first 20
    EXPECT_FALSE(RestoreP2mrNextWindow(20, 31, kRestoreP2mrMaxWidenings).has_value());
    EXPECT_TRUE(RestoreP2mrNextWindow(20, 31, kRestoreP2mrMaxWidenings - 1).has_value());
    // A lower limit (regtest only) stops earlier; it never raises the limit.
    EXPECT_TRUE(RestoreP2mrNextWindow(40, 51, 1, 2).has_value());
    EXPECT_FALSE(RestoreP2mrNextWindow(80, 91, 2, 2).has_value());
    EXPECT_FALSE(RestoreP2mrNextWindow(20, 31, kRestoreP2mrMaxWidenings, kRestoreP2mrMaxWidenings + 5).has_value());
}
