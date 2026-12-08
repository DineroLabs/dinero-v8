// Lasting restore status (wallet_restore_recovery_v1): stored text, how a
// restore's result becomes a stored state, and what wallet.getwalletinfo
// reports for it.

#include <gtest/gtest.h>

#include "wallet/restore_recovery.h"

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
    EXPECT_EQ(ViewRestoreRecovery(rescanning, true, false, false).state, "in_progress");
    // Recorded in progress, but no restore is running: the node stopped during it.
    EXPECT_EQ(ViewRestoreRecovery(rescanning, false, false, false).state, "interrupted");
    EXPECT_EQ(ViewRestoreRecovery({"rescan", "complete", "", false}, false, false, true).state, "complete");
    const auto incomplete = ViewRestoreRecovery({"rescan", "incomplete", "x", false}, false, false, false);
    EXPECT_EQ(incomplete.state, "incomplete");
    EXPECT_EQ(incomplete.detail, "x");

    const RestoreRecoveryRecord v3{"native_v3", "in_progress", "", false};
    EXPECT_EQ(ViewRestoreRecovery(v3, false, false, true).state, "waiting_for_unlock");
    EXPECT_EQ(ViewRestoreRecovery(v3, false, false, false).state, "in_progress");
    EXPECT_EQ(ViewRestoreRecovery(v3, false, true, true).state, "complete");
    // v3 history complete does not mean P2MR was recovered without a master.
    const auto v3_no_master = ViewRestoreRecovery({"native_v3", "in_progress", "", true}, false, true, false);
    EXPECT_EQ(v3_no_master.state, "incomplete");
    EXPECT_NE(v3_no_master.detail.find("no P2MR master"), std::string::npos);
}

TEST(RestoreRecovery, FullRescanCompletesUnfinishedRestore) {
    const RestoreRecoveryRecord incomplete{"rescan", "incomplete", "x", false};
    EXPECT_TRUE(RescanCompletesRestore(incomplete, false, true, 20, 20));
    EXPECT_TRUE(RescanCompletesRestore({"rescan", "in_progress", "", false}, false, true, 25, 20));
    EXPECT_FALSE(RescanCompletesRestore(incomplete, true, true, 20, 20));   // the restore's own rescan
    EXPECT_FALSE(RescanCompletesRestore(incomplete, false, false, 20, 20)); // not from height 0
    EXPECT_FALSE(RescanCompletesRestore(incomplete, false, true, 19, 20));  // P2MR keys missing
    EXPECT_FALSE(RescanCompletesRestore({"rescan", "incomplete", "x", true}, false, true, 20, 20));
    EXPECT_FALSE(RescanCompletesRestore({"native_v3", "in_progress", "", false}, false, true, 20, 20));
}
