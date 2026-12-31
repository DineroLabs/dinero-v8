#include <QtTest/QtTest>
#include <QJsonArray>
#include "swapformpolicy.h"
#include "swaplaunchpolicy.h"
#include "servicediscoverypolicy.h"

class SwapFormPolicyTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void exactAmountsNoFloatingPoint() {
        const auto r = SwapFormPolicy::reviewOffer("10.12345678", "0.00100001", "bcrt1pxyz", "bcrt");
        QVERIFY2(r.blocker.isEmpty(), qPrintable(r.blocker));
        QCOMPARE(r.dinUna, 1012345678LL);
        QCOMPARE(r.btcSat, 100001LL);
        QCOMPARE(SwapFormPolicy::formatUnits(r.dinUna), QString("10.12345678"));
        QCOMPARE(SwapFormPolicy::formatUnits(1), QString("0.00000001"));
    }
    void offerBlockers() {
        using SwapFormPolicy::reviewOffer;
        QCOMPARE(reviewOffer("", "1", "bcrt1q", "bcrt").blocker, QString("Enter the DIN amount you sell"));
        QCOMPARE(reviewOffer("1.000000001", "1", "bcrt1q", "bcrt").blocker,
                 QString("Enter a valid DIN amount (up to 8 decimals)"));
        QCOMPARE(reviewOffer("0", "1", "bcrt1q", "bcrt").blocker, QString("Enter a valid DIN amount (up to 8 decimals)"));
        QCOMPARE(reviewOffer("1", "-1", "bcrt1q", "bcrt").blocker, QString("Enter a valid BTC amount (up to 8 decimals)"));
        QCOMPARE(reviewOffer("1", "0.00009999", "bcrt1q", "bcrt").blocker,
                 QString("BTC amount is too small (at least 0.00010000 BTC)"));
        QCOMPARE(reviewOffer("1", "0.001", " ", "bcrt").blocker,
                 QString("Enter your Bitcoin address (where you receive the BTC)"));
        QCOMPARE(reviewOffer("1", "0.001", "bc1qmainnet", "bcrt").blocker,
                 QString("That is not a Bitcoin address of this network (it starts with bcrt1, m, n or 2)"));
        QCOMPARE(reviewOffer("1", "0.001", "BCRT1PUPPER", "bcrt").blocker, QString());
        // Exchanges and older wallets hand out 1… / 3… addresses.
        QCOMPARE(reviewOffer("1", "0.001", " 1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2 ", "bc").blocker, QString());
        QCOMPARE(reviewOffer("1", "0.001", "3J98t1WpEZ73CNmQviecrnyiWrnqRhWNLy", "bc").blocker, QString());
        QCOMPARE(reviewOffer("1", "0.001", "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN3", "bc").blocker,  // one wrong character
                 QString("That is not a Bitcoin address of this network (it starts with bc1, 1 or 3)"));
    }
    void bitcoinAddresses() {
        using SwapFormPolicy::looksLikeBtcAddress;
        QVERIFY(looksLikeBtcAddress("bc1qar0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq", "bc"));
        QVERIFY(looksLikeBtcAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", "bc"));
        QVERIFY(looksLikeBtcAddress("3J98t1WpEZ73CNmQviecrnyiWrnqRhWNLy", "bc"));
        QVERIFY(looksLikeBtcAddress("1111111111111111111114oLvT2", "bc"));  // leading zero bytes
        for (const char* hrp : {"tb", "bcrt"}) {
            QVERIFY(looksLikeBtcAddress("mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu", hrp));
            QVERIFY(looksLikeBtcAddress("2N9hLwkSqr1cPQAPxbrGVUjxyjD11G2e1he", hrp));
            QVERIFY(!looksLikeBtcAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", hrp));  // mainnet address
        }
        QVERIFY(!looksLikeBtcAddress("mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu", "bc"));     // testnet address
        QVERIFY(!looksLikeBtcAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN3", "bc"));     // bad checksum
        QVERIFY(!looksLikeBtcAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN0", "bc"));     // not base58
        QVERIFY(!looksLikeBtcAddress("1bvbmseystwetqtfn5au4m4gfg7xjanvn2", "bc"));     // case matters
        QVERIFY(!looksLikeBtcAddress("", "bc"));
        QVERIFY(!looksLikeBtcAddress(QString(200, '2'), "bc"));
        QCOMPARE(SwapFormPolicy::btcAddressStarts("bc"), QString("bc1, 1 or 3"));
        QCOMPARE(SwapFormPolicy::btcAddressStarts("tb"), QString("tb1, m, n or 2"));
    }
    void dinFundingFeeAuthorization() {
        using SwapFormPolicy::dinFundingFeeRateHint;
        QCOMPARE(dinFundingFeeRateHint(0), qint64(2));      // no estimate yet
        QCOMPARE(dinFundingFeeRateHint(1.0), qint64(2));    // an idle node's floor
        QCOMPARE(dinFundingFeeRateHint(qQNaN()), qint64(2));
        QCOMPARE(dinFundingFeeRateHint(-5), qint64(2));
        QCOMPARE(dinFundingFeeRateHint(2.0), qint64(2));
        QCOMPARE(dinFundingFeeRateHint(2.01), qint64(3));   // rounded up, never below the estimate
        QCOMPARE(dinFundingFeeRateHint(17), qint64(17));
        QCOMPARE(dinFundingFeeRateHint(1e12), qint64(1000));
        QCOMPARE(SwapFormPolicy::formatUnits(SwapFormPolicy::kDinFundingMaximumFeeUna), QString("0.05000000"));
    }
    void bitcoinDeposit() {
        QJsonObject s{{"deposit_coin", "BTC"}, {"confirmations_needed", 2}, {"deposit_due_zat", 1003000}, {"deposit_seen_zat", 0},
                      {"deposit_confirmed_zat", 0}, {"deposit_confirmations", 0}};
        auto v = SwapFormPolicy::depositView(s);
        QCOMPARE(v.coin, QString("BTC"));
        QCOMPARE(v.needed, 2);
        QCOMPARE(v.hint, QString("pay 0.01003000 BTC to the deposit address"));
        s["deposit_seen_zat"] = 1003000;
        s["deposit_confirmations"] = 1;
        v = SwapFormPolicy::depositView(s);
        QCOMPARE(v.hint, QString("wait for 1 more Bitcoin confirmations of the deposit"));
        QVERIFY(!v.ready);
        s["deposit_confirmed_zat"] = 1003000;
        s["deposit_confirmations"] = 2;
        QVERIFY(SwapFormPolicy::depositView(s).ready);
        s["deposit_status"] = "no Bitcoin server reachable";
        v = SwapFormPolicy::depositView(s);
        QVERIFY(!v.ready);
        QCOMPARE(v.hint, QString("your node cannot reach any Bitcoin server; the deposit address still stands"));
        // An older node that names no coin is Zcash, at ten confirmations.
        v = SwapFormPolicy::depositView(QJsonObject{{"deposit_due_zat", 100}});
        QCOMPARE(v.coin, QString("ZEC"));
        QCOMPARE(v.needed, SwapFormPolicy::kZecDepositConfirmations);
        // A BTC deposit from a node that does not say how deep: two.
        QCOMPARE(SwapFormPolicy::depositView(QJsonObject{{"deposit_coin", "BTC"}}).needed, 2);
    }
    void networkHrp() {
        QCOMPARE(SwapFormPolicy::btcHrpForChain("mainnet"), QString("bc"));
        QCOMPARE(SwapFormPolicy::btcHrpForChain("main"), QString("bc"));
        QCOMPARE(SwapFormPolicy::btcHrpForChain("testnet"), QString("tb"));
        QCOMPARE(SwapFormPolicy::btcHrpForChain("regtest"), QString("bcrt"));
    }
    void rateAndTime() {
        QCOMPARE(SwapFormPolicy::rate(1000000000LL, 1000000LL), QString("100000 sat per DIN"));
        QCOMPARE(SwapFormPolicy::rate(0, 1), QString());
        QCOMPARE(SwapFormPolicy::timeLeft(0), QString("passed"));
        QCOMPARE(SwapFormPolicy::timeLeft(59), QString("1 min"));
        QCOMPARE(SwapFormPolicy::timeLeft(3 * 3600 + 120), QString("3 h 2 min"));
        QCOMPARE(SwapFormPolicy::timeLeft(2 * 86400 + 5 * 3600), QString("2 d 5 h"));
    }
    void cancelOnlyBeforeLocking() {
        QVERIFY(SwapFormPolicy::canCancel("offer-sent"));
        QVERIFY(SwapFormPolicy::canCancel("accepted"));
        for (const char* s : {"din-lock-broadcast", "din-locked", "btc-lock-broadcast", "btc-locked",
                              "btc-claim-broadcast", "done", "refunded"}) {
            QVERIFY2(!SwapFormPolicy::canCancel(s), s);
        }
        QVERIFY(SwapFormPolicy::finished("done") && SwapFormPolicy::finished("lost"));
        QVERIFY(!SwapFormPolicy::finished("btc-locked"));
        QVERIFY(SwapFormPolicy::stateLabel("lost", "btc-seller").startsWith("ATTENTION"));
        QVERIFY(SwapFormPolicy::stateLabel("paused: wallet locked", "").startsWith("Paused"));
        // Done on chain, DIN not yet in the wallet: never shown as plain "Done".
        QCOMPARE(SwapFormPolicy::stateLabel("sweeping", "btc-seller"), QString("Done — moving the DIN to your wallet"));
        QVERIFY(!SwapFormPolicy::finished("sweeping"));
    }
    void pastedTextKind() {
        QCOMPARE(SwapFormPolicy::kindOfText("  dinswap1o0102 "), QString("offer"));
        QCOMPARE(SwapFormPolicy::kindOfText("dinswap1a01"), QString("accept"));
        QCOMPARE(SwapFormPolicy::kindOfText("hello"), QString());
    }
    void acceptReviewRefusesWhatMustNotBeAccepted() {
        QJsonObject d{{"kind", "offer"}, {"network", "regtest"}, {"acceptable_now", true},
                      {"din_amount_una", 1000000000}, {"btc_amount_sat", 1000000},
                      {"t_btc_unix", 1800172800}, {"t_din_unix", 1800345600}, {"n_din", 30}};
        const auto ok = SwapFormPolicy::reviewDecodedOffer(d, "regtest", 1800000000);
        QVERIFY2(ok.blocker.isEmpty(), qPrintable(ok.blocker));
        QVERIFY(ok.text.contains("You send 0.01000000 BTC and receive 10.00000000 DIN"));
        QVERIFY(ok.text.contains("2 d 0 h"));
        QVERIFY(ok.text.contains("30 confirmations"));
        QVERIFY(ok.text.contains("watchtower"));

        auto other = d;
        other["network"] = "mainnet";
        QVERIFY(SwapFormPolicy::reviewDecodedOffer(other, "regtest", 1800000000).blocker.contains("mainnet"));
        auto stale = d;
        stale["acceptable_now"] = false;
        stale["reason"] = "offer has expired";
        QVERIFY(SwapFormPolicy::reviewDecodedOffer(stale, "regtest", 1800000000).blocker.contains("expired"));
        QVERIFY(!SwapFormPolicy::reviewDecodedOffer(QJsonObject{{"kind", "accept"}}, "regtest", 0).blocker.isEmpty());
    }

    // --- Zcash (docs/design/din-zec-atomic-swaps.md) ---
    void zecOfferBlockers() {
        using SwapFormPolicy::reviewZecOffer;
        const QString tm = "tm9iNYCVAhLLa4rJtfqqHauR5xL1REdpiDs";  // regtest P2PKH
        const QString t1 = "t1HsdDMzmJfq4vc7T17XYjEkLMLvbgM1fCi";  // mainnet P2PKH
        auto ok = reviewZecOffer("10", "2.5", tm, "regtest");
        QVERIFY2(ok.blocker.isEmpty(), qPrintable(ok.blocker));
        QCOMPARE(ok.btcSat, 250000000LL);
        QCOMPARE(reviewZecOffer("10", "", tm, "regtest").blocker, QString("Enter the ZEC amount you want"));
        QCOMPARE(reviewZecOffer("10", "0.00399999", tm, "regtest").blocker,
                 QString("ZEC amount is too small (at least 0.004 ZEC)"));
        QVERIFY(reviewZecOffer("10", "0.004", tm, "regtest").blocker.isEmpty());
        QCOMPARE(reviewZecOffer("10", "1", "", "regtest").blocker,
                 QString("Enter your Zcash address (where you receive the ZEC)"));
        QCOMPARE(reviewZecOffer("10", "1", t1, "regtest").blocker,
                 QString("Enter a transparent Zcash address (tm… or t2…)"));  // a mainnet address on regtest
        QVERIFY(reviewZecOffer("10", "1", t1, "main").blocker.isEmpty());
        QVERIFY(!reviewZecOffer("10", "1", "zs1shieldedaddressnotallowedhere000", "main").blocker.isEmpty());
        QVERIFY(!reviewZecOffer("10", "1", tm.left(34), "regtest").blocker.isEmpty());  // wrong length
    }
    void zecTextsAndStates() {
        QCOMPARE(SwapFormPolicy::kindOfText("dinswap2o0201"), QString("offer"));
        QVERIFY(SwapFormPolicy::isZecOffer(" dinswap2o0201"));
        QVERIFY(!SwapFormPolicy::isZecOffer("dinswap1o0101"));
        QVERIFY(SwapFormPolicy::canCancel("awaiting-deposit"));
        QVERIFY(SwapFormPolicy::canCancel("deposit-confirmed"));
        QCOMPARE(SwapFormPolicy::stateLabel("btc-locked", "btc-seller", "zec"),
                 QString::fromUtf8("ZEC locked — waiting for the seller to claim"));
        QCOMPARE(SwapFormPolicy::stateLabel("btc-locked", "btc-seller"),
                 QString::fromUtf8("BTC locked — waiting for the seller to claim"));
        QCOMPARE(SwapFormPolicy::stateLabel("awaiting-deposit", "btc-seller", "zec"), QString("Waiting for your ZEC deposit"));
        QCOMPARE(SwapFormPolicy::rate(1000000000, 2500000, "zat"), QString("250000 zat per DIN"));
    }
    void depositHints() {
        QJsonObject s{{"deposit_due_zat", 2520000}};
        QCOMPARE(SwapFormPolicy::depositView(s).hint, QString("pay 0.02520000 ZEC to the deposit address"));
        s["deposit_seen_zat"] = 1000000;
        QCOMPARE(SwapFormPolicy::depositView(s).hint, QString("0.01520000 ZEC still due"));
        s["deposit_seen_zat"] = 2520000;
        s["deposit_confirmations"] = 7;
        auto v = SwapFormPolicy::depositView(s);
        QCOMPARE(v.hint, QString("wait for 3 more Zcash confirmations of the deposit"));
        QVERIFY(!v.ready);
        s["deposit_confirmed_zat"] = 2520000;
        s["deposit_confirmations"] = 10;
        v = SwapFormPolicy::depositView(s);
        QVERIFY(v.ready);
        QVERIFY(v.hint.isEmpty());
        s["deposit_status"] = "Zcash node unreachable";
        QVERIFY(!SwapFormPolicy::depositView(s).ready);
    }
    void zecAcceptReviewTalksAboutTheDeposit() {
        QJsonObject d{{"kind", "offer"}, {"network", "regtest"}, {"chain", "zec"}, {"acceptable_now", true},
                      {"din_amount_una", 1000000000}, {"btc_amount_sat", 2500000}, {"t_btc_unix", 1800172800},
                      {"t_din_unix", 1800345600}, {"n_din", 30}};
        const auto r = SwapFormPolicy::reviewDecodedOffer(d, "regtest", 1800000000);
        QVERIFY(r.blocker.isEmpty());
        QVERIFY2(r.text.startsWith("You send 0.02500000 ZEC and receive 10.00000000 DIN"), qPrintable(r.text));
        QVERIFY(r.text.contains("0.02520000 ZEC"));  // amount + funding fee
        QVERIFY(r.text.contains("deposit"));
        QVERIFY(!r.text.contains("BTC"));
    }

    // --- The "Enable swaps" switch (swaplaunchpolicy.h) ---
    void theSwitchAddsNothingToTheNodeWhenOff() { QVERIFY(SwapLaunchPolicy::daemonArgs(false).isEmpty()); }
    void theSwitchStartsTheNodeForSwapsWithoutRiskingItsStart() {
        const QStringList args = SwapLaunchPolicy::daemonArgs(true);
        QVERIFY(args.contains("--swap.enable=1"));
        // A refused swap setting must leave the wallet's node running.
        QVERIFY(args.contains("--swap.optional=1"));
        QVERIFY(args.contains("--swap.btc_backend=light"));  // no Bitcoin Core to install
        QVERIFY(args.contains("--swap.mainnet_beta=1"));     // accepted in the switch's question
        const auto defaults = SwapLaunchPolicy::defaultTowers();
        QVERIFY(!defaults.contains(','));
        QVERIFY(ServiceDiscoveryPolicy::valid(defaults, false));
        QVERIFY(defaults.startsWith("706080cc098b9b657d33d29a1776bbae9f4480a6:"));
        QVERIFY(!SwapLaunchPolicy::enableQuestion().contains("Either tower"));
        QVERIFY(args.contains("--swap.tower_url=p2p:" + defaults));
        QVERIFY(!args.join(" ").contains("https"));
        QVERIFY(SwapLaunchPolicy::enableQuestion().contains("the DineroTX watchtower"));
        QVERIFY(SwapLaunchPolicy::enableQuestion().contains("pre-signed"));
        // Only a previously enabled wallet with no saved P2P recipients keeps the legacy route.
        QVERIFY(SwapLaunchPolicy::daemonArgs(true, false, QString()).contains(
            "--swap.tower_url=https://swaptower.dinerolabs.org"));
        QVERIFY(SwapLaunchPolicy::enableQuestion().contains("watchtower"));  // and is told so before agreeing
        // The mainnet gate for swaps without Bitcoin Core is the node's to lift, not the switch's.
        for (const auto& a : args) QVERIFY2(!a.contains("rehearsal"), qPrintable(a));
    }
    void discoveryNeverPassesStaticAddressesOrFallsBackOnInvalidApprovals() {
        using namespace ServiceDiscoveryPolicy;
        const QString a = QString(40, 'a') + ":" + QString(64, '1');
        const QString b = QString(40, 'b') + ":" + QString(64, '2');
        const auto both = a + "," + b;
        QVERIFY(SwapLaunchPolicy::enableQuestion(both).contains("Either tower"));
        const auto args = SwapLaunchPolicy::daemonArgs(true, false, both);
        QVERIFY(args.contains("--swap.tower_url=p2p:" + both));
        QVERIFY(!args.join(" ").contains("https"));
        QVERIFY(SwapLaunchPolicy::daemonArgs(false, false, both).isEmpty());
        QVERIFY(SwapLaunchPolicy::enableQuestion(both).contains("approved P2P"));
        QVERIFY(SwapLaunchPolicy::daemonArgs(true, false, a).contains("--swap.tower_url=p2p:" + a));
        QVERIFY(!SwapLaunchPolicy::daemonArgs(true, false, "invalid").join(" ").contains("https"));
        const auto miner = minerArgs("/local", a + ":100," + b + ":25");
        QVERIFY(miner.contains("--service-directory"));
        QVERIFY(miner.contains("--backup-server-pubkey"));
        QVERIFY(!miner.contains("--pool"));
        QCOMPARE(miner.last(), QString("25"));
        QVERIFY(minerArgs("/local", a + ":100," + a + ":10").isEmpty());
        QVERIFY(minerArgs("/local", "garbage").isEmpty());
        QVERIFY(minerArgs("/local", a + ":10001").isEmpty());
        QVERIFY(minerArgs("", a + ":0").isEmpty());
        QVERIFY(!independent({},b,false));
        QVERIFY(!independent(a,a,false));
    }
    void discoveryOnlyDisplaysCurrentListingsFromTheLocalMainnetDirectory() {
        using namespace ServiceDiscoveryPolicy;
        QJsonObject pool{{"node", QString(40,'a')}, {"key", QString(64,'1')}, {"kind","pool"},
                         {"issued",100}, {"expires",1000}, {"fee_bps",50}, {"endpoint","8.8.4.4:4444"}};
        auto json = [&](QString network) {
            return QJsonDocument(QJsonObject{{"version",1},{"network",network},{"services",QJsonArray{pool}}}).toJson();
        };
        auto live = listings(json("mainnet"),101);
        QCOMPARE(live.size(),1);
        QVERIFY(live.first().approval.endsWith(":50"));
        QVERIFY(listings(json("test"),101).isEmpty());
        QVERIFY(listings(json("mainnet"),1000).isEmpty());
        pool["issued"] = 800;
        pool["expires"] = 1700;
        QCOMPARE(listings(json("mainnet"),200).size(),1);
        QVERIFY(listings(json("mainnet"),199).isEmpty());
        QVERIFY(listings(json("mainnet"),1700).isEmpty());
        pool["issued"] = 100;
        pool["expires"] = 1000;
        pool["endpoint"]="untrusted.example:4444";
        QVERIFY(listings(json("mainnet"),101).isEmpty());
    }
    void theNodesReasonIsReadFromItsRefusal() {
        using SwapLaunchPolicy::refusalReason;
        QCOMPARE(refusalReason("swaps are disabled: start dinerod with swap.enable=1 and swap.btc_rpc=HOST:PORT"),
                 QString());  // never asked for: no reason
        QCOMPARE(refusalReason("swaps are disabled: swap.btc_backend must be core or light"),
                 QString("swap.btc_backend must be core or light"));
        QCOMPARE(refusalReason("no active wallet"), QString());
    }
    void theSwitchSaysWhereThingsStand() {
        using SwapLaunchPolicy::Node;
        using SwapLaunchPolicy::switchView;
        auto v = switchView(false, Node::Off, "", false);
        QVERIFY2(v.text.startsWith("Swaps are off."), qPrintable(v.text));
        QCOMPARE(v.button, QString("Turn on swaps"));
        QVERIFY(v.turnsOn && v.buttonEnabled);

        v = switchView(true, Node::Off, "", false);  // switched on, node not restarted yet
        QVERIFY2(v.text.contains("next time Dinero starts"), qPrintable(v.text));
        QCOMPARE(v.button, QString("Turn off swaps"));
        QVERIFY(!v.turnsOn);

        v = switchView(true, Node::Off, "swap.btc_backend=light needs a dinerod built with DINERO_SWAP_LIGHT_BTC", false);
        QVERIFY2(v.text.contains("built without them"), qPrintable(v.text));

        v = switchView(true, Node::On, "", false);
        QCOMPARE(v.text, QString("Swaps are on."));
        QVERIFY(v.buttonEnabled && !v.turnsOn);

        v = switchView(true, Node::On, "", true);  // turning swaps off would abandon an open swap
        QVERIFY(!v.buttonEnabled);
        QVERIFY2(v.text.contains("still open"), qPrintable(v.text));

        v = switchView(false, Node::On, "", false);
        QVERIFY2(v.text.contains("until Dinero is restarted"), qPrintable(v.text));
        QVERIFY(v.turnsOn);
    }

    // The Bitcoin at the addresses the swaps paid to, in words.
    void holdingsSayWhatIsKnownAndWhatIsNot() {
        using SwapFormPolicy::holdingsView;
        auto v = holdingsView(QJsonObject{{"addresses", QJsonArray{}}, {"known_sat", 0}, {"unreadable_swaps", 0},
                                          {"complete", true}});
        QVERIFY(v.rows.isEmpty());
        QVERIFY(!v.incomplete);
        QCOMPARE(v.summary, QString("No swap of this wallet has paid Bitcoin to an address yet."));

        const QJsonObject sale{{"address", "bc1qsale"}, {"known", true}, {"sat", 29000}, {"sale_proceeds", true},
                               {"purchase_refund", false}};
        const QJsonObject refund{{"address", "bc1qrefund"}, {"known", true}, {"sat", 2817}, {"sale_proceeds", false},
                                 {"purchase_refund", true}};
        v = holdingsView(QJsonObject{{"addresses", QJsonArray{sale, refund}}, {"known_sat", 31817},
                                     {"unreadable_swaps", 0}, {"complete", true}});
        QCOMPARE(v.rows.size(), 2);
        QCOMPARE(v.rows[0].amount, QString("0.00029000 BTC"));
        QCOMPARE(v.rows[0].what, QString("Paid to you for DIN you sold"));
        QCOMPARE(v.rows[1].what, QString("Refunds and change from buying DIN"));
        QCOMPARE(v.summary, QString("0.00031817 BTC at 2 addresses."));
        QVERIFY(!v.incomplete);

        // An address no server answered for is never shown as empty.
        const QJsonObject unread{{"address", "bc1qunread"}, {"known", false}, {"problem", "cannot reach any Bitcoin server"},
                                 {"sale_proceeds", true}, {"purchase_refund", true}};
        v = holdingsView(QJsonObject{{"addresses", QJsonArray{sale, unread}}, {"known_sat", 29000},
                                     {"unreadable_swaps", 0}, {"complete", false}});
        QCOMPARE(v.rows[1].amount, QString("Not read"));
        QVERIFY(!v.rows[1].known);
        QVERIFY(v.rows[1].what.contains("sold") && v.rows[1].what.contains("buying"));
        QVERIFY(v.incomplete);
        QVERIFY2(v.summary.startsWith("0.00029000 BTC at 2 addresses. 1 address could not be read") &&
                     v.summary.contains("not the whole amount"),
                 qPrintable(v.summary));

        // A locked wallet after a restart: said, not shown as "nothing".
        v = holdingsView(QJsonObject{{"addresses", QJsonArray{}}, {"known_sat", 0}, {"unreadable_swaps", 3},
                                     {"complete", false}});
        QVERIFY(v.incomplete);
        QCOMPARE(v.summary, QString("3 swaps could not be opened while the wallet is locked: unlock it and check again."));
    }
};

QTEST_MAIN(SwapFormPolicyTest)
#include "test_swap_form_policy.moc"
