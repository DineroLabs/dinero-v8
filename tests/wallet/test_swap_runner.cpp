// Swap runner: the executor contract around the engine (persist before acting,
// never act blind, never fund twice), key checks, and signed spends that verify.
#include "wallet/swap/runner.h"
#include "wallet/swap/discovered_towers.h"
#include "daemon/node_identity.h"
#include "p2p/service_directory.h"
#include "swap_test_tower.h"

#include "crypto/evp_secp256k1.h"
#include "bech32/bech32.hpp"
#include "crypto/sha256.h"
#include "wallet/swap/btc_tx.h"
#include "wallet/swap/swap_crypto.h"
#include "wallet/swap/tower.h"

#include <gtest/gtest.h>
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

namespace {

using namespace dinero;
using namespace dinero::swap;

constexpr uint32_t kNow = 1'800'000'000;
constexpr uint32_t kHour = 3600;

Bytes32 Scalar(uint8_t s) { Bytes32 a{}; a.back() = s; return a; }

Bytes32 XOnly(uint8_t scalar) {
    auto* secp = crypto::GetSecp256k1ContextSignVerify();
    secp256k1_keypair kp;
    const auto s = Scalar(scalar);
    EXPECT_EQ(secp256k1_keypair_create(secp, &kp, s.data()), 1);
    secp256k1_xonly_pubkey x;
    secp256k1_keypair_xonly_pub(secp, &x, nullptr, &kp);
    Bytes32 out{};
    secp256k1_xonly_pubkey_serialize(secp, out.data(), &x);
    return out;
}

std::array<uint8_t, 33> Compressed(uint8_t scalar) {
    auto* secp = crypto::GetSecp256k1ContextSignVerify();
    secp256k1_pubkey pk;
    const auto s = Scalar(scalar);
    EXPECT_EQ(secp256k1_ec_pubkey_create(secp, &pk, s.data()), 1);
    std::array<uint8_t, 33> out{};
    size_t len = out.size();
    secp256k1_ec_pubkey_serialize(secp, out.data(), &len, &pk, SECP256K1_EC_COMPRESSED);
    return out;
}

const Bytes32 kSecret = [] { Bytes32 s{}; s.fill(0x5a); return s; }();

// Alice: DIN refund key 3, BTC claim key 4. Bob: DIN claim key 5, BTC refund key 6.
const SwapKeys kAliceKeys{Scalar(3), Scalar(4)};
const SwapKeys kBobKeys{Scalar(5), Scalar(6)};

SwapSession MakeSession(Role role) {
    SwapSession s;
    SwapRecord& r = s.record;
    r.role = role;
    auto& o = r.offer;
    o.network = SwapNetwork::Regtest;
    o.din_amount_una = 10 * 100'000'000ULL;
    o.btc_amount_sat = 1'000'000;
    crypto::CSHA256().Write(kSecret.data(), kSecret.size()).Finalize(o.payment_hash.data());
    o.din_refund_pubkey = XOnly(3);
    o.btc_claim_pubkey = Compressed(4);
    o.expires_unix = kNow + 2 * kHour;
    o.t_btc_unix = kNow + 26 * kHour;
    o.t_din_unix = kNow + 50 * kHour;
    o.n_din_confirmations = 30;
    o.n_btc_confirmations = 1;
    r.accept.offer_id = OfferId(o);
    r.accept.din_claim_pubkey = XOnly(5);
    r.accept.btc_refund_pubkey = Compressed(6);
    r.state = SwapState::Accepted;
    r.state_since_unix = kNow;
    if (role == Role::DinSeller) {
        r.secret = kSecret;DinFundingBinding binding;binding.wallet_id.fill(0x42);
        binding.fee_rate_hint=2;binding.maximum_fee_una=1000000;s.din_funding_binding=binding;
    }
    s.btc_scan_from_height = 101;
    s.din_payout_script = std::vector<uint8_t>(34, 0x51);
    s.din_payout_script[1] = 0x20;
    s.btc_payout_script = {0x00, 0x14};
    s.btc_payout_script.resize(22, 0x77);
    return s;
}

// Shared, ordered log of everything that reaches a store or a chain.
struct Log {
    std::vector<std::string> lines;
};

struct FakeStore : SwapStore {
    Log& log;
    bool fail{false};
    std::optional<SwapSession> saved;
    explicit FakeStore(Log& l) : log(l) {}
    void Save(const SwapSession& s) override {
        if (fail) throw std::runtime_error("disk full");
        saved = s;
        log.lines.push_back(std::string("save:") + StateName(s.record.state));
    }
};

struct FakeChains : SwapChainIo {
    Log& log;
    DinWatchReport din;
    BtcWatchReport btc;
    bool refuse_writes{false};
    std::vector<std::vector<uint8_t>> din_broadcasts, btc_broadcasts;
    explicit FakeChains(Log& l) : log(l) {
        din.ok = btc.ok = true;
        din.mtp_unix = btc.mtp_unix = kNow;
    }
    DinWatchReport ObserveDin() override { return din; }
    BtcWatchReport ObserveBtc() override { return btc; }
    std::string write_error;  // e.g. "min relay fee not met" (definite) or "RPC failed" (ambiguous)
    std::string Write(const std::string& what) {
        log.lines.push_back(what);
        if (refuse_writes) throw std::runtime_error("node refused");
        if (!write_error.empty()) throw std::runtime_error("sendrawtransaction: " + write_error);
        return std::string(64, 'f');
    }
    std::string FundDin(const std::string&, uint64_t) override { throw std::logic_error("generic funding must not run"); }
    std::optional<PreparedDinFunding> retained_din;
    std::optional<DinFundingRequest> retained_request;
    int din_preparations=0,din_submissions=0,din_resolutions=0;
    bool fail_din_prepare=false;
    PreparedDinFunding PrepareDinFunding(const DinFundingRequest& request) override {
        ++din_preparations;if(fail_din_prepare)throw std::runtime_error("funding preparation unavailable");
        if(retained_din)return *retained_din;
        const auto decoded=bech32::Decode("rdin",request.address);
        if(!decoded)throw std::runtime_error("fixture funding address invalid");
        Transaction tx;tx.version=2;tx.vin.resize(1);tx.vin[0].prevout=TxOutPoint(TxId(uint256::FromHexUnsafe(std::string(64,'1'))),0);
        std::vector<uint8_t> script{0x51,0x20};script.insert(script.end(),decoded->program.begin(),decoded->program.end());
        tx.vout.emplace_back(AmountUna::Una(request.amount_una),script);
        retained_din=PreparedDinFunding{tx.Serialize(TxSerializationMode::WithWitness),tx.GetTxid().AsUint256().GetHex()};
        retained_request=request;return *retained_din;
    }
    PreparedDinFunding ResolveDinFunding(const DinFundingRequest&) override {
        ++din_resolutions;if(!retained_din)throw std::runtime_error("no retained fixture funding");return *retained_din;
    }
    void SubmitDinFunding(const DinFundingRequest& request,const PreparedDinFunding& funding) override {
        ++din_submissions;EXPECT_TRUE(retained_din.has_value());
        if(retained_din){EXPECT_EQ(funding.raw,retained_din->raw);EXPECT_EQ(funding.txid,retained_din->txid);}
        Write("fund_din:"+request.address+":"+std::to_string(request.amount_una));
    }
    std::string FundBtc(const std::string& a, uint64_t v) override { return Write("fund_btc:" + a + ":" + std::to_string(v)); }
    std::string BroadcastDin(const std::vector<uint8_t>& t) override { din_broadcasts.push_back(t); return Write("bcast_din"); }
    std::string BroadcastBtc(const std::vector<uint8_t>& t) override { btc_broadcasts.push_back(t); return Write("bcast_btc"); }
    std::vector<std::pair<std::string, std::string>> pins;
    void PinFunding(const std::string& d, const std::string& b) override {
        pins.push_back({d, b});
        log.lines.push_back("pin");
    }
    bool tower_acked{false};
    int prepared{0};
    bool prepare_fails{false};
    PreparedBtcFunding PrepareFundBtc(const std::string& a, uint64_t v) override {
        if (prepare_fails) throw std::runtime_error("signrawtransactionwithwallet failed");
        log.lines.push_back("prepare_btc:" + a + ":" + std::to_string(v));
        ++prepared;
        PreparedBtcFunding f;
        f.raw = {0x02, 0x00, 0x00, 0x00, 0xee};
        f.txid = std::string(64, 'e');
        f.vout = 0;
        return f;
    }
    std::optional<bool> prepared_unsent{true};
    std::optional<bool> PreparedFundingUnsent(const std::vector<uint8_t>&) override { return prepared_unsent; }
    std::string acked_hash;
    TowerClient towers;
    bool TowerAcknowledged(const std::string& id, const std::string& hash) override {
        acked_hash = hash;
        if (towers.armed) return towers.armed(id, hash);
        return tower_acked;
    }
    std::optional<bool> sweep_output_unspent;
    std::optional<bool> DinOutputUnspent(const TxId&, uint32_t) override { return sweep_output_unspent; }
    int tower_refusals{0};
    std::vector<std::string> armed;
    std::vector<std::string> targets;
    std::string ArmTower(const std::string& package, const std::string& target = {}) override {
        targets.push_back(target);
        log.lines.push_back("arm_tower");
        if (tower_refusals > 0) { --tower_refusals; throw std::runtime_error("tower offline"); }
        const auto pending = towers.deliver ? towers.deliver(package, target) : std::string{};
        armed.push_back(package);
        return pending;
    }
};

RunnerConfig Config() {
    RunnerConfig c;
    c.din_hrp = "rdin";
    c.btc_hrp = "bcrt";
    return c;
}

FundingOutput DinFunding(const SwapSession& s) {
    FundingOutput f;
    f.txid = TxId(uint256::FromHexUnsafe(std::string(64, 'a')));
    f.vout = 1;
    f.value = AmountUna::Una(s.record.offer.din_amount_una);
    f.script_pubkey = BuildDinHtlc(MakeDinTerms(s.record.offer, s.record.accept)).script_pubkey;
    return f;
}

BtcFunding BtcFundingOf(const SwapSession& s) {
    BtcFunding f;
    f.txid.fill(0xbb);
    f.vout = 0;
    f.value_sat = s.record.offer.btc_amount_sat;
    return f;
}


TEST(SwapRunner, FailedPreparationAndFailedSaveReuseOneRetainedBody) {
    Log log;FakeStore store(log);FakeChains chains(log);auto initial=MakeSession(Role::DinSeller);
    SwapRunner alice(initial,kAliceKeys,Config(),chains,store);chains.fail_din_prepare=true;
    alice.Tick(kNow);EXPECT_EQ(alice.session().record.state,SwapState::Accepted);EXPECT_FALSE(chains.retained_din);EXPECT_EQ(chains.din_submissions,0);
    chains.fail_din_prepare=false;store.fail=true;EXPECT_THROW(alice.Tick(kNow+1),std::runtime_error);
    ASSERT_TRUE(chains.retained_din);const auto body=chains.retained_din->raw;EXPECT_EQ(chains.din_submissions,0);
    EXPECT_EQ(alice.session().record.state,SwapState::Accepted);store.fail=false;
    alice.Tick(kNow+2);EXPECT_EQ(chains.retained_din->raw,body);EXPECT_EQ(chains.din_submissions,1);
    EXPECT_EQ(detail::FromHex(store.saved->din_funding_raw),body);
}
TEST(SwapRunner, LostSubmissionReplyReopensWithExactBodyAndNoPreparation) {
    Log log;FakeStore store(log);FakeChains chains(log);chains.write_error="reply lost";
    {SwapRunner alice(MakeSession(Role::DinSeller),kAliceKeys,Config(),chains,store);alice.Tick(kNow);}
    ASSERT_TRUE(store.saved);ASSERT_TRUE(chains.retained_din);EXPECT_FALSE(store.saved->din_funding_submitted);
    const auto raw=chains.retained_din->raw;const auto preparations=chains.din_preparations;chains.write_error.clear();
    SwapRunner reopened(DecodeSession(EncodeSession(*store.saved)),kAliceKeys,Config(),chains,store);
    reopened.Tick(kNow+1);EXPECT_EQ(chains.din_preparations,preparations);EXPECT_EQ(chains.din_submissions,2);
    EXPECT_EQ(detail::FromHex(reopened.session().din_funding_raw),raw);EXPECT_TRUE(reopened.session().din_funding_submitted);
    reopened.Tick(kNow+2);EXPECT_EQ(chains.din_submissions,2);
}
TEST(SwapRunner, UnboundExpiredOrMalformedFundingCannotSubmit) {
    Log log;FakeStore store(log);FakeChains chains(log);auto unbound=MakeSession(Role::DinSeller);unbound.din_funding_binding.reset();
    SwapRunner legacy(unbound,kAliceKeys,Config(),chains,store);legacy.Tick(kNow);
    EXPECT_EQ(chains.din_preparations,0);EXPECT_EQ(chains.din_submissions,0);EXPECT_EQ(legacy.session().record.state,SwapState::Accepted);
    auto session=MakeSession(Role::DinSeller);auto retained=chains.PrepareDinFunding(FundingRequestFor(session,"rdin"));
    session.record.state=SwapState::DinLockBroadcast;session.din_funding_raw=detail::ToHex(retained.raw);session.din_funding_txid=retained.txid;
    auto invalid=session;invalid.din_funding_txid=std::string(64,'2');EXPECT_THROW(EncodeSession(invalid),std::invalid_argument);
    invalid=session;invalid.record.offer.din_amount_una++;EXPECT_THROW(EncodeSession(invalid),std::invalid_argument);
    SwapRunner expired(session,kAliceKeys,Config(),chains,store);expired.Tick(session.record.offer.expires_unix+1);
    EXPECT_EQ(chains.din_submissions,0);EXPECT_FALSE(expired.session().din_funding_submitted);
}
TEST(SwapRunner, RetainedBodyRequiresExactOutputAndCompleteEncoding) {
    Log log;FakeChains chains(log);auto session=MakeSession(Role::DinSeller);
    const auto prepared=chains.PrepareDinFunding(FundingRequestFor(session,"rdin"));
    ASSERT_NO_THROW(ValidateDinFundingBody(session,prepared));
    Transaction original;size_t consumed=0;
    ASSERT_TRUE(TransactionSerializer::Deserialize(original,prepared.raw,consumed));
    ASSERT_EQ(consumed,prepared.raw.size());ASSERT_EQ(original.vout.size(),1u);
    // Keep the offer/accept pair unchanged and recompute the transaction ID:
    // these refusals must depend on the funding output, not stale metadata.
    for(int mode=0;mode<3;++mode) {
        auto changed=original;
        if(mode==0)changed.vout[0].value=AmountUna::Una(session.record.offer.din_amount_una+1);
        if(mode==1)changed.vout.push_back(changed.vout[0]);
        if(mode==2)changed.vout[0].scriptPubKey.back()^=1;
        const PreparedDinFunding forged{changed.Serialize(TxSerializationMode::WithWitness),changed.GetTxid().AsUint256().GetHex()};
        EXPECT_THROW(ValidateDinFundingBody(session,forged),std::invalid_argument);
        auto stored=session;stored.din_funding_raw=detail::ToHex(forged.raw);stored.din_funding_txid=forged.txid;
        EXPECT_THROW(EncodeSession(stored),std::invalid_argument);
    }
    auto trailing=prepared;trailing.raw.push_back(0);
    EXPECT_THROW(ValidateDinFundingBody(session,trailing),std::invalid_argument);
    EXPECT_EQ(chains.din_submissions,0);
}

TEST(SwapRunner, RecoverMissingPinOnlyResolvesExistingWalletRequest) {
    Log log;FakeStore store(log);FakeChains chains(log);auto session=MakeSession(Role::DinSeller);
    const auto retained=chains.PrepareDinFunding(FundingRequestFor(session,"rdin"));session.record.state=SwapState::DinLockBroadcast;
    const auto prepares=chains.din_preparations;SwapRunner recovered(session,kAliceKeys,Config(),chains,store);
    recovered.Tick(kNow);EXPECT_EQ(chains.din_resolutions,1);EXPECT_EQ(chains.din_preparations,prepares);EXPECT_EQ(chains.din_submissions,0);
    EXPECT_EQ(recovered.session().din_funding_txid,retained.txid);
    recovered.Tick(kNow+1);EXPECT_EQ(chains.din_submissions,1);EXPECT_EQ(chains.din_preparations,prepares);
}

TEST(SwapRunner, SavesTheNewStateBeforeFunding) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    SwapRunner alice(MakeSession(Role::DinSeller), kAliceKeys, Config(), chains, store);
    const auto r = alice.Tick(kNow);
    ASSERT_TRUE(r.observed);
    EXPECT_EQ(r.after, SwapState::DinLockBroadcast);
    ASSERT_GE(log.lines.size(), 2u);  // then: save of the lock txid, pin
    EXPECT_EQ(log.lines[0], std::string("save:") + StateName(SwapState::DinLockBroadcast));
    ASSERT_GE(log.lines.size(),3u);EXPECT_EQ(log.lines[1],"pin");
    EXPECT_EQ(log.lines[2], "fund_din:" + DinHtlcAddressFor(alice.session().record, "rdin") + ":1000000000");
    EXPECT_FALSE(store.saved->din_funding_raw.empty());EXPECT_TRUE(store.saved->din_funding_submitted);
}

TEST(SwapRunner, StoreFailureMeansNothingIsDone) {
    Log log;
    FakeStore store(log);
    store.fail = true;
    FakeChains chains(log);
    SwapRunner alice(MakeSession(Role::DinSeller), kAliceKeys, Config(), chains, store);
    EXPECT_THROW(alice.Tick(kNow), std::runtime_error);
    EXPECT_TRUE(log.lines.empty());
    EXPECT_EQ(alice.session().record.state, SwapState::Accepted);
}

TEST(SwapRunner, ReloadedAfterFundingNeverFundsAgain) {
    // Crash after the save but before (or during) the wallet call: the reloaded
    // session says DinLockBroadcast and nothing is on chain yet.
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::DinSeller);
    s.record.state = SwapState::DinLockBroadcast;
    SwapRunner alice(s, kAliceKeys, Config(), chains, store);
    for (uint32_t t = kNow; t < kNow + 5 * kHour; t += kHour / 2) alice.Tick(t);
    for (const auto& l : log.lines) EXPECT_EQ(l.rfind("fund_", 0), std::string::npos) << l;
}

TEST(SwapRunner, UnreachableChainDecidesNothing) {
    for (int which = 0; which < 2; ++which) {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        (which == 0 ? chains.din.ok : chains.btc.ok) = false;
        SwapRunner alice(MakeSession(Role::DinSeller), kAliceKeys, Config(), chains, store);
        const auto r = alice.Tick(kNow);
        EXPECT_FALSE(r.observed);
        EXPECT_TRUE(log.lines.empty());
        EXPECT_EQ(alice.session().record.state, SwapState::Accepted);
    }
}

TEST(SwapRunner, FailedFundingKeepsTheStateAndReportsIt) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    chains.refuse_writes = true;
    SwapRunner alice(MakeSession(Role::DinSeller), kAliceKeys, Config(), chains, store);
    const auto r = alice.Tick(kNow);
    EXPECT_EQ(alice.session().record.state, SwapState::DinLockBroadcast);
    bool reported = false;
    for (const auto& e : r.events) reported |= e.find("node refused") != std::string::npos;
    EXPECT_TRUE(reported);
}

TEST(SwapRunner, RefusesKeysThatDoNotMatchTheRecord) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    EXPECT_THROW(SwapRunner(MakeSession(Role::DinSeller), kBobKeys, Config(), chains, store), std::invalid_argument);
    EXPECT_THROW(SwapRunner(MakeSession(Role::BtcSeller), kAliceKeys, Config(), chains, store), std::invalid_argument);
    auto no_secret = MakeSession(Role::DinSeller);
    no_secret.record.secret.reset();
    EXPECT_THROW(SwapRunner(no_secret, kAliceKeys, Config(), chains, store), std::invalid_argument);
    EXPECT_NO_THROW(SwapRunner(MakeSession(Role::BtcSeller), kBobKeys, Config(), chains, store));
}

TEST(SwapRunner, BobClaimsDinWithTheSecretFromAlicesBtcClaim) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    s.record.state = SwapState::BtcLocked;
    SwapRunner bob(s, kBobKeys, Config(), chains, store);
    chains.din.funding = DinFunding(s);
    chains.din.htlc.output_seen = true;
    chains.din.htlc.output_confirmations = 40;
    chains.din.htlc.output_value = s.record.offer.din_amount_una;
    chains.btc.funding = BtcFundingOf(s);
    chains.btc.htlc.output_seen = true;
    chains.btc.htlc.output_confirmations = 3;
    chains.btc.htlc.output_value = s.record.offer.btc_amount_sat;
    chains.btc.htlc.spent = true;
    chains.btc.htlc.spent_by_claim = true;
    chains.btc.htlc.revealed_preimage = kSecret;
    const auto r = bob.Tick(kNow + kHour);
    EXPECT_EQ(r.after, SwapState::DinClaimBroadcast);
    ASSERT_EQ(store.saved->record.secret, kSecret);  // learned secret is saved before claiming
    // The learned secret (and the claim's txid) are saved before the broadcast.
    ASSERT_GE(log.lines.size(), 2u);
    EXPECT_EQ(log.lines[0].rfind("save:", 0), 0u);
    EXPECT_EQ(log.lines.back(), "bcast_din");
    ASSERT_EQ(chains.din_broadcasts.size(), 1u);
    EXPECT_EQ(chains.din_broadcasts[0], SignedDinClaim(bob.session(), kBobKeys, DinFunding(s), Config().din_fee_una));
}

TEST(SwapRunner, SignedSpendsVerify) {
    auto* secp = crypto::GetSecp256k1ContextSignVerify();
    const auto alice = MakeSession(Role::DinSeller);
    auto bob = MakeSession(Role::BtcSeller);
    EXPECT_THROW(SignedDinClaim(bob, kBobKeys, DinFunding(bob), 100'000), std::invalid_argument);  // secret unknown
    bob.record.secret = kSecret;  // learned from Alice's BTC claim
    const auto terms = MakeDinTerms(alice.record.offer, alice.record.accept);
    const auto htlc = BuildDinHtlc(terms);
    const auto fund = DinFunding(alice);

    // DIN claim (Bob) and refund (Alice): BIP340 signatures over the leaf sighash.
    for (bool claim : {true, false}) {
        const auto raw = claim ? SignedDinClaim(bob, kBobKeys, fund, 100'000)
                               : SignedDinRefund(alice, kAliceKeys, fund, 100'000);
        Transaction tx;
        size_t used = 0;
        ASSERT_TRUE(TransactionSerializer::Deserialize(tx, raw, used));
        ASSERT_EQ(tx.vin.size(), 1u);
        const auto& w = tx.vin[0].witness;
        const Bytes32 msg = claim ? DinClaimSighash(tx, fund, htlc) : DinRefundSighash(tx, fund, htlc);
        secp256k1_xonly_pubkey pk;
        const Bytes32 key = claim ? terms.claim_pubkey : terms.refund_pubkey;
        ASSERT_EQ(secp256k1_xonly_pubkey_parse(secp, &pk, key.data()), 1);
        ASSERT_EQ(w[0].size(), 64u);
        EXPECT_EQ(secp256k1_schnorrsig_verify(secp, w[0].data(), msg.data(), 32, &pk), 1) << claim;
        if (claim) EXPECT_EQ(w[1], std::vector<uint8_t>(kSecret.begin(), kSecret.end()));
        EXPECT_EQ(tx.vout[0].scriptPubKey, bob.din_payout_script);
    }

    // BTC claim (Alice) and refund (Bob): low-S DER ECDSA + SIGHASH_ALL.
    const auto bterms = MakeBtcTerms(alice.record.offer, alice.record.accept);
    const auto bfund = BtcFundingOf(alice);
    for (bool claim : {true, false}) {
        const auto tx = ParseBtcTx(claim ? SignedBtcClaim(alice, kAliceKeys, bfund, 1'000)
                                         : SignedBtcRefund(bob, kBobKeys, bfund, 1'000));
        const auto& w = tx.vin.at(0).witness;
        ASSERT_GE(w.size(), 3u);
        EXPECT_EQ(w[0].back(), 0x01);
        secp256k1_ecdsa_signature sig;
        ASSERT_EQ(secp256k1_ecdsa_signature_parse_der(secp, &sig, w[0].data(), w[0].size() - 1), 1);
        secp256k1_pubkey pk;
        const auto& key = claim ? bterms.claim_pubkey : bterms.refund_pubkey;
        ASSERT_EQ(secp256k1_ec_pubkey_parse(secp, &pk, key.data(), key.size()), 1);
        const auto msg = BtcHtlcSighash(tx, bterms, bfund);
        EXPECT_EQ(secp256k1_ecdsa_verify(secp, &sig, msg.data(), &pk), 1) << claim;
        if (claim) EXPECT_EQ(w[1], std::vector<uint8_t>(kSecret.begin(), kSecret.end()));
        EXPECT_EQ(tx.vout.at(0).value_sat, bfund.value_sat - 1'000);
    }

    // Wrong party's keys are refused rather than producing a useless spend.
    EXPECT_THROW(SignedDinClaim(bob, kAliceKeys, fund, 100'000), std::invalid_argument);
    EXPECT_THROW(SignedBtcClaim(alice, kBobKeys, bfund, 1'000), std::invalid_argument);
}

TEST(SwapRunner, RpcIoReadsTheNodesRealResultShapes) {
    // Shapes seen on regtest: dinerod's sendrawtransaction nests the txid as
    // {"result": "<txid>"}; wallet calls report failure in-band as {"error": ...}.
    Json::Value din_result;
    const DinRpc din = [&](const std::string&, const Json::Value&) { return std::optional<Json::Value>(din_result); };
    const BtcRpc btc = [&](const std::string&, const Json::Value&) { return std::optional<Json::Value>(Json::Value("b1")); };
    RpcSwapChainIo io(din, btc, MakeSession(Role::BtcSeller), Config());

    din_result = Json::Value(Json::objectValue);
    din_result["result"] = "d1";
    EXPECT_EQ(io.BroadcastDin({0x00}), "d1");
    din_result = Json::Value("d2");
    EXPECT_EQ(io.BroadcastDin({0x00}), "d2");
    din_result = Json::Value(Json::objectValue);
    din_result["txid"] = "d3";
    EXPECT_THROW(io.FundDin("rdin1x", 5), std::runtime_error); // a generic wallet reply cannot authorize funding
    din_result = Json::Value(Json::objectValue);
    din_result["error"] = "No confirmed UTXOs available";
    EXPECT_THROW(io.FundDin("rdin1x", 5), std::runtime_error);
    EXPECT_EQ(io.BroadcastBtc({0x00}), "b1");
}

void BothLocksSeen(FakeChains& chains, const SwapSession& s) {
    chains.din.funding = DinFunding(s);
    chains.din.htlc.output_seen = true;
    chains.din.htlc.output_confirmations = 40;
    chains.din.htlc.output_value = s.record.offer.din_amount_una;
    chains.btc.funding = BtcFundingOf(s);
    chains.btc.htlc.output_seen = true;
    chains.btc.htlc.output_confirmations = 1;
    chains.btc.htlc.output_value = s.record.offer.btc_amount_sat;
}

TEST(SwapRunner, BobArmsTheTowerOnceBothLocksAreSeen) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    s.record.state = SwapState::BtcLockBroadcast;
    BothLocksSeen(chains, s);
    auto config = Config();
    config.use_tower = true;
    SwapRunner bob(s, kBobKeys, config, chains, store);
    bob.Tick(kNow + kHour);
    EXPECT_EQ(bob.session().record.state, SwapState::BtcLocked);
    ASSERT_EQ(chains.armed.size(), 1u);
    const auto package = DecodeTowerPackage(chains.armed[0]);  // verifies every rung
    EXPECT_EQ(package.din_claims.front().tx.vout[0].scriptPubKey, s.din_payout_script);
    EXPECT_TRUE(store.saved->tower_armed);
    EXPECT_TRUE(bob.session().tower_armed);
    bob.Tick(kNow + 2 * kHour);
    EXPECT_EQ(chains.armed.size(), 1u) << "armed once";
}

TEST(SwapRunner, BobArmsTheTowerBeforeHisBtcLeaves) {
    // The funding is built and signed first, the tower gets a package for
    // that exact outpoint, and the BTC is broadcast only once the tower has
    // confirmed it holds the package.
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    BothLocksSeen(chains, s);
    chains.btc = BtcWatchReport{};  // no BTC lock yet
    chains.btc.ok = true;
    chains.btc.mtp_unix = kNow;
    chains.din.htlc.output_confirmations = 40;
    auto config = Config();
    config.use_tower = true;
    SwapRunner bob(s, kBobKeys, config, chains, store);

    bob.Tick(kNow + kHour);
    EXPECT_EQ(bob.session().record.state, SwapState::BtcLockBroadcast);
    ASSERT_EQ(chains.armed.size(), 1u) << "tower armed with the prepared outpoint";
    const auto package = DecodeTowerPackage(chains.armed[0]);
    const auto& wire = package.btc_refunds.front().tx.vin[0].prev_txid;
    EXPECT_EQ(detail::ToHex(std::vector<uint8_t>(wire.rbegin(), wire.rend())), std::string(64, 'e'));
    EXPECT_TRUE(chains.btc_broadcasts.empty()) << "no BTC before the tower confirms";
    for (const auto& l : log.lines) EXPECT_EQ(l.rfind("fund_btc", 0), std::string::npos);
    EXPECT_EQ(store.saved->btc_funding_txid, std::string(64, 'e'));
    EXPECT_FALSE(store.saved->btc_funding_raw.empty());

    bob.Tick(kNow + kHour + 60);
    EXPECT_TRUE(chains.btc_broadcasts.empty());

    chains.tower_acked = true;
    bob.Tick(kNow + kHour + 120);
    EXPECT_EQ(chains.acked_hash, TowerPackageHash(chains.armed[0])) << "the ack must be for this very package";
    ASSERT_EQ(chains.btc_broadcasts.size(), 1u);
    EXPECT_EQ(chains.btc_broadcasts[0], (std::vector<uint8_t>{0x02, 0x00, 0x00, 0x00, 0xee}));
    EXPECT_TRUE(bob.session().btc_funding_raw.empty()) << "sent";
    EXPECT_EQ(chains.prepared, 1) << "prepared once";

    bob.Tick(kNow + kHour + 180);
    EXPECT_EQ(chains.btc_broadcasts.size(), 1u) << "never sent twice";
}

TEST(SwapRunner, EitherDiscoveredTowerCanProtectFundingAndTheOtherCatchesUpAfterRestart) {
    using namespace dinero::p2p;
    for (const bool firstDown : {true, false}) {
        for (const bool switchBeforeAck : {true, false}) {
            SCOPED_TRACE(::testing::Message() << "first down=" << firstDown << " switch=" << switchBeforeAck);
            dinero::swap::test::Tower a("swap_runner_a"), b("swap_runner_b");
            auto& survivor = firstDown ? b : a;
            auto& missing = firstDown ? a : b;
            dinero::daemon::NodeIdentity nodeA, nodeB;
            ASSERT_TRUE(nodeA.initialize(a.dir));
            ASSERT_TRUE(nodeB.initialize(b.dir));
            auto directory = std::make_shared<ServiceDirectory>();
            const ServiceSpec one{ServiceKind::Tower, 443, 0, std::string(64, 'a')};
            const ServiceSpec two{ServiceKind::Tower, 443, 0, std::string(64, 'b')};
            const auto idA = nodeA.get_node_id() + ":" + one.key;
            const auto idB = nodeB.get_node_id() + ":" + two.key;
            constexpr auto now = kNow + kHour;
            ASSERT_TRUE(directory->Accept(SignService(nodeA, 5, one, "8.8.8.1", now), 5, now));
            ASSERT_TRUE(directory->Accept(SignService(nodeB, 5, two, "8.8.8.2", now), 5, now));
            auto http = [&](const std::string& pin) {
                if (pin == "sha256//qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqo=") return a.Http();
                EXPECT_EQ(pin, "sha256//u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7s=");
                return b.Http();
            };
            Log log;
            FakeStore store(log);
            FakeChains chains(log);
            auto s = MakeSession(Role::BtcSeller);
            BothLocksSeen(chains, s);
            chains.btc = BtcWatchReport{};
            chains.btc.ok = true;
            chains.btc.mtp_unix = kNow;
            auto config = Config();
            config.use_tower = config.require_tower = true;
            chains.towers = MakeDiscoveredTowers(directory, idA + "," + idB, http, [] { return now; });
            SwapRunner bob(s, kBobKeys, config, chains, store);
            a.offline = b.offline = true;
            bob.Tick(now);
            EXPECT_FALSE(bob.session().tower_armed);
            EXPECT_TRUE(chains.btc_broadcasts.empty());
            survivor.offline = false;
            bob.Tick(now + 1);
            ASSERT_TRUE(store.saved);
            const auto saved = DecodeSession(EncodeSession(*store.saved));
            const auto hash = saved.tower_package_hash;
            ASSERT_TRUE(IsTowerPackageHash(saved.pending_tower));
            ASSERT_EQ(chains.armed.size(), 1u);
            EXPECT_EQ(TowerPackageHash(chains.armed.front()), hash);
            EXPECT_TRUE(std::filesystem::exists(survivor.dir + "/" + hash + ".pkg"));
            EXPECT_FALSE(std::filesystem::exists(missing.dir + "/" + hash + ".pkg"));
            EXPECT_TRUE(chains.btc_broadcasts.empty());
            const int posts = survivor.posts;

            // Restart with the two routes reordered. A receipt by itself cannot fund.
            chains.towers = MakeDiscoveredTowers(directory, idB + "," + idA, http, [] { return now; });
            SwapRunner restarted(saved, kBobKeys, config, chains, store);
            restarted.Tick(now + 2);
            EXPECT_TRUE(chains.btc_broadcasts.empty());
            EXPECT_EQ(chains.targets.back(), saved.pending_tower);
            const int attempts = missing.posts;
            MarkTowerArmed(survivor.dir, hash, hash, kNow);
            survivor.offline = switchBeforeAck;
            missing.offline = false;
            restarted.Tick(now + 3);
            EXPECT_EQ(missing.posts, attempts) << "back off between retries";
            EXPECT_EQ(chains.btc_broadcasts.size(), switchBeforeAck ? 0u : 1u);
            restarted.Tick(now + 32);
            EXPECT_TRUE(restarted.session().pending_tower.empty());
            EXPECT_TRUE(store.saved->pending_tower.empty());
            EXPECT_EQ(missing.posts, attempts + 1);
            EXPECT_EQ(survivor.posts, posts) << "never resend to the tower that already received it";
            ASSERT_EQ(chains.armed.size(), 2u);
            EXPECT_EQ(chains.armed.front(), chains.armed.back());
            EXPECT_TRUE(std::filesystem::exists(missing.dir + "/" + hash + ".pkg"));
            MarkTowerArmed(missing.dir, hash, hash, kNow);
            missing.now = kNow + 121;
            restarted.Tick(now + 33);
            EXPECT_EQ(chains.btc_broadcasts.size(), switchBeforeAck ? 0u : 1u) << "stale ack";
            MarkTowerArmed(missing.dir, hash, hash, missing.now);
            restarted.Tick(now + 34);
            restarted.Tick(now + 120);
            EXPECT_EQ(chains.acked_hash, hash);
            EXPECT_EQ(chains.prepared, 1);
            EXPECT_EQ(chains.btc_broadcasts.size(), 1u);
            EXPECT_EQ(missing.posts, attempts + 1);
        }
    }
}

TEST(SwapRunner, ManualTowersRetryOnlyTheOriginalMissingRecipientAfterRestart) {
    constexpr auto now = kNow + kHour;
    const std::string pin = "sha256//qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqo=";
    for (const bool firstDown : {false, true}) {
        SCOPED_TRACE(firstDown);
        dinero::swap::test::Tower a("swap_manual_a"), b("swap_manual_b");
        auto& missing = firstDown ? a : b;
        auto& survivor = firstDown ? b : a;
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto session = MakeSession(Role::BtcSeller);
        BothLocksSeen(chains, session);
        chains.btc = BtcWatchReport{};
        chains.btc.ok = true;
        chains.btc.mtp_unix = kNow;
        auto config = Config();
        config.use_tower = config.require_tower = true;
        chains.towers = MakeHttpTowerPair("https://a.example", a.Http(), "https://b.example", b.Http(), pin);
        missing.offline = true;
        SwapRunner buyer(session, kBobKeys, config, chains, store);
        buyer.Tick(now);
        ASSERT_TRUE(store.saved);
        const auto saved = DecodeSession(EncodeSession(*store.saved));
        ASSERT_TRUE(IsTowerPackageHash(saved.pending_tower));
        EXPECT_TRUE(chains.btc_broadcasts.empty());
        ASSERT_EQ(survivor.posts, 1);
        ASSERT_EQ(missing.posts, 1);

        // No delivery to a replacement host or to the same backup with a different key.
        ASSERT_EQ(chains.armed.size(), 1u);
        missing.offline = false;
        const std::string other_pin = "sha256//u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7s=";
        auto changed = MakeHttpTowerPair(firstDown ? "https://other.example" : "https://a.example", a.Http(),
                                         "https://b.example", b.Http(), firstDown ? pin : other_pin);
        EXPECT_THROW(changed.deliver(chains.armed.front(), saved.pending_tower), std::runtime_error);
        EXPECT_EQ(a.posts + b.posts, 2);
        chains.towers = MakeHttpTowerPair("https://a.example/", a.Http(), "https://b.example/", b.Http(), pin);
        SwapRunner restarted(saved, kBobKeys, config, chains, store);
        restarted.Tick(now + 1);
        EXPECT_TRUE(store.saved->pending_tower.empty());
        EXPECT_EQ(survivor.posts, 1);
        EXPECT_EQ(missing.posts, 2);
        ASSERT_EQ(chains.armed.size(), 2u);
        EXPECT_EQ(chains.armed.front(), chains.armed.back());
        EXPECT_TRUE(chains.btc_broadcasts.empty());
        MarkTowerArmed(missing.dir, saved.tower_package_hash, saved.tower_package_hash, kNow);
        survivor.offline = true;
        restarted.Tick(now + 2);
        EXPECT_EQ(chains.btc_broadcasts.size(), 1u);
    }
}

TEST(SwapRunner, RestartCannotBypassAcknowledgmentOrRedeliverChangedPackages) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    BothLocksSeen(chains, s);
    chains.btc = BtcWatchReport{};
    chains.btc.ok = true;
    chains.btc.mtp_unix = kNow;
    auto config = Config();
    config.use_tower = config.require_tower = true;
    chains.towers.deliver = [](const auto&, const auto&) { return std::string(64, 'c'); };
    SwapRunner bob(s, kBobKeys, config, chains, store);
    bob.Tick(kNow + kHour);
    const auto saved = DecodeSession(EncodeSession(bob.session()));
    ASSERT_FALSE(saved.btc_funding_raw.empty());
    ASSERT_FALSE(saved.pending_tower.empty());
    config.use_tower = false;
    SwapRunner noTower(saved, kBobKeys, config, chains, store);
    noTower.Tick(kNow + kHour + 1);
    EXPECT_TRUE(chains.btc_broadcasts.empty());
    config.use_tower = true;
    ++config.din_tower_start_feerate_una_per_vb;
    SwapRunner changed(saved, kBobKeys, config, chains, store);
    changed.Tick(kNow + kHour + 2);
    EXPECT_EQ(chains.targets.size(), 1u);
    EXPECT_EQ(changed.session().pending_tower, saved.pending_tower);
    EXPECT_TRUE(chains.btc_broadcasts.empty());
}

TEST(SwapRunner, WhereATowerIsRequiredBobNeverFundsWithoutOne) {
    // Mainnet: Bob accepted with a tower, then restarted without one. He must
    // stay in Accepted (still cancellable), never fund, and say why.
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    BothLocksSeen(chains, s);
    chains.btc = BtcWatchReport{};
    chains.btc.ok = true;
    chains.btc.mtp_unix = kNow;
    chains.din.htlc.output_confirmations = 40;
    auto config = Config();
    config.use_tower = false;
    config.require_tower = true;
    SwapRunner bob(s, kBobKeys, config, chains, store);
    const auto r = bob.Tick(kNow + kHour);
    EXPECT_EQ(bob.session().record.state, SwapState::Accepted);
    EXPECT_EQ(chains.prepared, 0);
    for (const auto& l : log.lines) EXPECT_EQ(l.rfind("fund_btc", 0), std::string::npos) << l;
    bool alerted = false;
    for (const auto& e : r.events) alerted |= e.find("ALERT") == 0 && e.find("watchtower") != std::string::npos;
    EXPECT_TRUE(alerted);
}

TEST(SwapRunner, WithoutTheTowersConfirmationTheBtcNeverLeaves) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    BothLocksSeen(chains, s);
    chains.btc = BtcWatchReport{};
    chains.btc.ok = true;
    chains.btc.mtp_unix = kNow;
    chains.din.htlc.output_confirmations = 40;
    auto config = Config();
    config.use_tower = true;
    SwapRunner bob(s, kBobKeys, config, chains, store);
    bob.Tick(kNow + kHour);
    const auto r = bob.Tick(kNow + kHour + 31 * 60);
    EXPECT_TRUE(chains.btc_broadcasts.empty());
    bool alerted = false;
    for (const auto& e : r.events) alerted |= e.find("ALERT") == 0 && e.find("watchtower") != std::string::npos;
    EXPECT_TRUE(alerted);
}

TEST(SwapRunner, APreparedFundingIsNeverSentLateOrAfterTheChecksStopHolding) {
    // The tower comes back a day later: by then the DIN deadline may be close,
    // or the DIN lock gone. Re-check Bob's conditions at send time; past a
    // deadline, the prepared funding expires and the swap aborts (nothing sent).
    auto setup = [](FakeChains& chains, SwapSession& s) {
        BothLocksSeen(chains, s);
        chains.btc = BtcWatchReport{};
        chains.btc.ok = true;
        chains.btc.mtp_unix = kNow;
        chains.din.htlc.output_confirmations = 40;
    };
    {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::BtcSeller);
        setup(chains, s);
        auto config = Config();
        config.use_tower = true;
        SwapRunner bob(s, kBobKeys, config, chains, store);
        bob.Tick(kNow + kHour);  // prepared + tower armed, no ack yet
        chains.tower_acked = true;
        // Hours later: the DIN deadline is now less than 36 h away.
        const uint32_t late = s.record.offer.t_din_unix - 30 * kHour;
        chains.din.mtp_unix = late;
        chains.btc.mtp_unix = late;
        bob.Tick(late);
        EXPECT_TRUE(chains.btc_broadcasts.empty()) << "conditions no longer hold: not sent";
        EXPECT_EQ(bob.session().record.state, SwapState::Aborted);
        EXPECT_TRUE(bob.session().btc_funding_raw.empty()) << "the prepared funding is discarded";
    }
    {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::BtcSeller);
        setup(chains, s);
        auto config = Config();
        config.use_tower = true;
        SwapRunner bob(s, kBobKeys, config, chains, store);
        bob.Tick(kNow + kHour);
        chains.tower_acked = true;
        chains.din.htlc.spent = true;  // Alice already took her DIN back
        bob.Tick(kNow + kHour + 60);
        EXPECT_TRUE(chains.btc_broadcasts.empty()) << "the DIN lock is spent: never send";
    }
}

TEST(SwapRunner, AFailedPrepareOrArmIsRetriedAndLeavesTheSwapCancellable) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = MakeSession(Role::BtcSeller);
    BothLocksSeen(chains, s);
    chains.btc = BtcWatchReport{};
    chains.btc.ok = true;
    chains.btc.mtp_unix = kNow;
    chains.din.htlc.output_confirmations = 40;
    auto config = Config();
    config.use_tower = true;
    SwapRunner bob(s, kBobKeys, config, chains, store);

    // Bitcoin Core's wallet is locked: nothing prepared, nothing sent. Back to
    // Accepted (persisted), where the checks run again and cancel is allowed.
    chains.prepare_fails = true;
    bob.Tick(kNow + kHour);
    EXPECT_EQ(bob.session().record.state, SwapState::Accepted);
    EXPECT_EQ(store.saved->record.state, SwapState::Accepted);
    EXPECT_EQ(chains.prepared, 0);

    // Prepared now, but the tower cannot be armed: retried every tick.
    chains.prepare_fails = false;
    chains.tower_refusals = 2;  // at prepare time and the end-of-tick retry
    bob.Tick(kNow + kHour + 60);
    EXPECT_EQ(bob.session().record.state, SwapState::BtcLockBroadcast);
    EXPECT_EQ(chains.prepared, 1);
    EXPECT_TRUE(chains.armed.empty());
    bob.Tick(kNow + kHour + 120);
    ASSERT_EQ(chains.armed.size(), 1u) << "arming retried while the funding waits";
    EXPECT_EQ(chains.prepared, 1) << "the same prepared funding";
    chains.tower_acked = true;
    bob.Tick(kNow + kHour + 180);
    EXPECT_EQ(chains.btc_broadcasts.size(), 1u);
}

TEST(SwapRunner, AnExpiringPreparedFundingIsNotAbortedIfItMayHaveBeenSent) {
    // The broadcast reply was lost (the raw is still saved) and now the
    // funding expires. Aborting would leave BTC in the HTLC with nobody
    // watching it: only abort when Bitcoin Core shows the inputs unspent.
    for (const std::optional<bool> unsent : {std::optional<bool>(false), std::optional<bool>()}) {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::BtcSeller);
        BothLocksSeen(chains, s);
        chains.btc = BtcWatchReport{};
        chains.btc.ok = true;
        chains.btc.mtp_unix = kNow;
        chains.din.htlc.output_confirmations = 40;
        auto config = Config();
        config.use_tower = true;
        SwapRunner bob(s, kBobKeys, config, chains, store);
        bob.Tick(kNow + kHour);  // prepared, no ack
        chains.prepared_unsent = unsent;
        const uint32_t late = s.record.offer.t_din_unix - 30 * kHour;
        chains.din.mtp_unix = chains.btc.mtp_unix = late;
        const auto r = bob.Tick(late);
        EXPECT_EQ(bob.session().record.state, SwapState::BtcLockBroadcast) << (unsent ? "spent" : "unknown");
        EXPECT_TRUE(chains.btc_broadcasts.empty());
        if (unsent) {
            EXPECT_TRUE(bob.session().btc_funding_raw.empty()) << "possibly sent: never send it again, watch for it";
            bool alerted = false;
            for (const auto& e : r.events) alerted |= e.rfind("ALERT", 0) == 0 && e.find("may have been sent") != std::string::npos;
            EXPECT_TRUE(alerted);
        }
    }
}

TEST(SwapRunner, TowerArmingIsRetriedUntilAccepted) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    chains.tower_refusals = 2;
    auto s = MakeSession(Role::BtcSeller);
    s.record.state = SwapState::BtcLocked;
    BothLocksSeen(chains, s);
    auto config = Config();
    config.use_tower = true;
    SwapRunner bob(s, kBobKeys, config, chains, store);
    auto r = bob.Tick(kNow + kHour);
    EXPECT_FALSE(bob.session().tower_armed);
    bool alerted = false;
    for (const auto& e : r.events) alerted |= e.rfind("ALERT: watchtower not armed", 0) == 0;
    EXPECT_TRUE(alerted);
    bob.Tick(kNow + kHour + 60);
    bob.Tick(kNow + kHour + 120);
    EXPECT_TRUE(bob.session().tower_armed);
    EXPECT_EQ(chains.armed.size(), 1u);
}

TEST(SwapRunner, BobsDinClaimFeeFollowsUrgency) {
    // No replace-by-fee on Dinero: Bob's first DIN claim must already carry a
    // fee fit for the time left before Alice's refund opens.
    auto fee_at = [](uint32_t hours_before_t_din) {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::BtcSeller);
        s.record.state = SwapState::BtcLocked;
        BothLocksSeen(chains, s);
        chains.btc.htlc.spent = true;
        chains.btc.htlc.spent_by_claim = true;
        chains.btc.htlc.revealed_preimage = kSecret;
        chains.din.mtp_unix = s.record.offer.t_din_unix - hours_before_t_din * kHour;
        SwapRunner bob(s, kBobKeys, Config(), chains, store);
        bob.Tick(kNow + kHour);
        EXPECT_EQ(chains.din_broadcasts.size(), 1u);
        Transaction tx;
        size_t used = 0;
        EXPECT_TRUE(TransactionSerializer::Deserialize(tx, chains.din_broadcasts.at(0), used));
        return s.record.offer.din_amount_una - tx.vout.at(0).value.GetUna();
    };
    const auto c = Config();
    EXPECT_EQ(fee_at(40), c.din_fee_una);
    EXPECT_EQ(fee_at(2), c.din_fee_urgent_una);
    const auto mid = fee_at(15);
    EXPECT_GT(mid, c.din_fee_una);
    EXPECT_LT(mid, c.din_fee_urgent_una);
}

TEST(SwapRunner, LockTransactionsArePersistedAndPinned) {
    // Alice: her own DIN funding txid, as returned by her wallet.
    {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        SwapRunner alice(MakeSession(Role::DinSeller), kAliceKeys, Config(), chains, store);
        alice.Tick(kNow);
        ASSERT_TRUE(chains.retained_din);EXPECT_EQ(store.saved->din_funding_txid, chains.retained_din->txid);
        ASSERT_FALSE(chains.pins.empty());
        EXPECT_EQ(chains.pins.back().first, chains.retained_din->txid);
    }
    // Bob: Alice's DIN lock is pinned BEFORE his BTC leaves, then his own BTC funding.
    {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::BtcSeller);
        BothLocksSeen(chains, s);
        chains.btc = BtcWatchReport{};
        chains.btc.ok = true;
        chains.btc.mtp_unix = kNow;
        chains.din.htlc.output_confirmations = 40;
        SwapRunner bob(s, kBobKeys, Config(), chains, store);
        bob.Tick(kNow + kHour);
        EXPECT_EQ(bob.session().record.state, SwapState::BtcLockBroadcast);
        const std::string din_txid = DinFunding(s).txid.AsUint256().GetHex();
        EXPECT_EQ(store.saved->din_funding_txid, din_txid);
        EXPECT_EQ(store.saved->btc_funding_txid, std::string(64, 'f'));
        // Order: the DIN pin is saved before the BTC funding call.
        const auto pin_din = std::find(log.lines.begin(), log.lines.end(), "pin");
        const auto fund = std::find_if(log.lines.begin(), log.lines.end(),
                                       [](const std::string& l) { return l.rfind("fund_btc", 0) == 0; });
        ASSERT_NE(fund, log.lines.end());
        EXPECT_LT(pin_din - log.lines.begin(), fund - log.lines.begin());
    }
}

TEST(SwapRunner, AlicesBtcClaimFeeRisesWhileItIsUnconfirmed) {
    auto fee_after = [](uint32_t seconds) {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::DinSeller);
        s.record.state = SwapState::BtcClaimBroadcast;
        s.record.state_since_unix = kNow;
        BothLocksSeen(chains, s);
        chains.din.htlc.output_confirmations = 40;
        chains.btc.htlc.spent = true;  // our claim, unconfirmed in the mempool
        chains.btc.htlc.spent_by_claim = true;
        chains.btc.htlc.revealed_preimage = kSecret;
        SwapRunner alice(s, kAliceKeys, Config(), chains, store);
        alice.Tick(kNow + seconds);
        EXPECT_EQ(chains.btc_broadcasts.size(), 1u);
        return s.record.offer.btc_amount_sat - ParseBtcTx(chains.btc_broadcasts.at(0)).vout.at(0).value_sat;
    };
    const uint64_t base = Config().btc_fee_sat;
    EXPECT_EQ(fee_after(60), base);
    EXPECT_EQ(fee_after(31 * 60), 2 * base);
    EXPECT_EQ(fee_after(65 * 60), 4 * base);
    // Capped at btc_fee_max_percent of the amount.
    EXPECT_EQ(fee_after(48 * 3600), MakeSession(Role::DinSeller).record.offer.btc_amount_sat *
                                        Config().btc_fee_max_percent / 100);
}

TEST(SwapRunner, AnOutageOfOneChainDoesNotBlockTheOthersUrgentRebroadcasts) {
    auto run = [](Role role, SwapState state, bool din_ok, bool btc_ok, bool claim_seen, bool secret) {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(role);
        s.record.state = state;
        s.record.state_since_unix = kNow;
        s.record.claim_seen = claim_seen;
        if (secret) s.record.secret = kSecret;
        BothLocksSeen(chains, s);
        chains.din.ok = din_ok;
        chains.btc.ok = btc_ok;
        chains.btc.mtp_unix = s.record.offer.t_btc_unix + 3600;
        chains.din.mtp_unix = s.record.offer.t_din_unix + 3600;
        SwapRunner r(s, role == Role::DinSeller ? kAliceKeys : kBobKeys, Config(), chains, store);
        const auto rep = r.Tick(s.record.offer.t_btc_unix + 7200);
        EXPECT_FALSE(rep.observed);
        EXPECT_EQ(r.session().record.state, state) << "no decision without both chains";
        if (store.saved) EXPECT_EQ(store.saved->record.state, state) << "no decision saved blind";
        return std::make_pair(chains.din_broadcasts.size(), chains.btc_broadcasts.size());
    };
    // Alice's claim was seen (secret public): keep it going even if Dinero is down.
    EXPECT_EQ(run(Role::DinSeller, SwapState::BtcClaimBroadcast, false, true, true, true).second, 1u);
    // ...but never re-send an unseen claim blind.
    EXPECT_EQ(run(Role::DinSeller, SwapState::BtcClaimBroadcast, false, true, false, true).second, 0u);
    // Bob's BTC refund needs only Bitcoin.
    EXPECT_EQ(run(Role::BtcSeller, SwapState::BtcRefundBroadcast, false, true, false, false).second, 1u);
    // Bob's DIN claim (secret known) and Alice's DIN refund need only Dinero.
    EXPECT_EQ(run(Role::BtcSeller, SwapState::DinClaimBroadcast, true, false, false, true).first, 1u);
    EXPECT_EQ(run(Role::DinSeller, SwapState::DinRefundBroadcast, true, false, false, true).first, 1u);
    // Nothing new is started blind.
    const auto none = run(Role::BtcSeller, SwapState::BtcLocked, false, true, false, false);
    EXPECT_EQ(none.first + none.second, 0u);
}

TEST(SwapRunner, ManualRefundBroadcastsOnlyTheCallersOwnRefund) {
    // Recovery when automation is stuck: whatever the state, the caller can
    // push their own refund (it never reveals the secret; consensus enforces
    // the lock time).
    {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::DinSeller);
        s.record.state = SwapState::DinLockBroadcast;  // e.g. stuck: lock never "seen"
        BothLocksSeen(chains, s);
        SwapRunner alice(s, kAliceKeys, Config(), chains, store);
        const auto txid = alice.ForceRefund(kNow);
        EXPECT_EQ(chains.din_broadcasts.size(), 1u);
        EXPECT_TRUE(chains.btc_broadcasts.empty());
        EXPECT_EQ(chains.din_broadcasts[0], SignedDinRefund(s, kAliceKeys, DinFunding(s), Config().din_fee_una));
        EXPECT_FALSE(txid.empty());
        EXPECT_EQ(alice.session().record.state, SwapState::DinLockBroadcast) << "state is the engine's business";
    }
    {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::BtcSeller);
        s.record.state = SwapState::BtcLocked;
        BothLocksSeen(chains, s);
        SwapRunner bob(s, kBobKeys, Config(), chains, store);
        bob.ForceRefund(kNow);
        EXPECT_EQ(chains.btc_broadcasts.size(), 1u);
        EXPECT_TRUE(chains.din_broadcasts.empty());
        // Nothing to refund once the lock is spent.
        chains.btc.htlc.spent = true;
        EXPECT_THROW(bob.ForceRefund(kNow), std::runtime_error);
    }
}

TEST(SwapRunner, BobsDinClaimPaysHisSweepOutputAndTheChildPaysHisWallet) {
    const Bytes32 sweep_key = Scalar(7);
    auto bob = MakeSession(Role::BtcSeller);
    bob.record.secret = kSecret;
    bob.din_sweep_pubkey = detail::XOnlyOf(sweep_key);
    SwapKeys keys = kBobKeys;
    keys.din_sweep_secret_key = sweep_key;
    const auto sweep = BuildDinSweepOutput(bob.din_sweep_pubkey);

    Transaction claim;
    size_t used = 0;
    ASSERT_TRUE(TransactionSerializer::Deserialize(claim, SignedDinClaim(bob, keys, DinFunding(bob), 100'000), used));
    EXPECT_EQ(claim.vout.at(0).scriptPubKey, sweep.script_pubkey) << "the claim pays the sweep output";

    FundingOutput parent;
    parent.txid = TxId::Compute(claim);
    parent.vout = 0;
    parent.value = claim.vout[0].value;
    parent.script_pubkey = sweep.script_pubkey;
    Transaction child;
    ASSERT_TRUE(TransactionSerializer::Deserialize(child, SignedDinSweep(bob, keys, parent, 5'000), used));
    EXPECT_EQ(child.vin.at(0).prevout.txid, parent.txid);
    EXPECT_EQ(child.vout.at(0).scriptPubKey, bob.din_payout_script) << "the child pays Bob's wallet";
    std::array<uint8_t, 64> sig{};
    std::copy(child.vin[0].witness.at(0).begin(), child.vin[0].witness.at(0).end(), sig.begin());
    EXPECT_TRUE(detail::SchnorrVerify(bob.din_sweep_pubkey, DinSweepSighash(child, parent, sweep), sig));
    SwapKeys wrong = keys;
    wrong.din_sweep_secret_key = Scalar(8);
    EXPECT_THROW(SignedDinSweep(bob, wrong, parent, 5'000), std::invalid_argument);

    // Without a sweep key (older sessions) the claim pays the wallet directly.
    auto legacy = bob;
    legacy.din_sweep_pubkey = Bytes32{};
    ASSERT_TRUE(TransactionSerializer::Deserialize(claim, SignedDinClaim(legacy, kBobKeys, DinFunding(bob), 100'000), used));
    EXPECT_EQ(claim.vout.at(0).scriptPubKey, bob.din_payout_script);

    // Persisted.
    bob.din_swept = true;
    const auto back = DecodeSession(EncodeSession(bob));
    EXPECT_EQ(back.din_sweep_pubkey, bob.din_sweep_pubkey);
    EXPECT_TRUE(back.din_swept);
}

SwapSession CpfpBob(SwapState state) {
    auto s = MakeSession(Role::BtcSeller);
    s.record.state = state;
    s.record.state_since_unix = kNow;
    s.record.secret = kSecret;
    s.din_sweep_pubkey = detail::XOnlyOf(Scalar(7));
    return s;
}
SwapKeys CpfpKeys() {
    SwapKeys k = kBobKeys;
    k.din_sweep_secret_key = Scalar(7);
    return k;
}
Transaction Parse(const std::vector<uint8_t>& raw) {
    Transaction tx;
    size_t used = 0;
    EXPECT_TRUE(TransactionSerializer::Deserialize(tx, raw, used));
    return tx;
}

TEST(SwapRunner, BobBumpsAStuckDinClaimWithOneChild) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = CpfpBob(SwapState::DinClaimBroadcast);
    BothLocksSeen(chains, s);
    chains.btc.htlc.spent = chains.btc.htlc.spent_by_claim = true;
    chains.btc.htlc.revealed_preimage = kSecret;
    SwapRunner bob(s, CpfpKeys(), Config(), chains, store);
    bob.Tick(kNow + 60);
    ASSERT_EQ(chains.din_broadcasts.size(), 1u);
    const auto claim = Parse(chains.din_broadcasts[0]);
    EXPECT_EQ(bob.session().din_claim_txid, TxId::Compute(claim).AsUint256().GetHex()) << "first claim remembered";

    bob.Tick(kNow + 25 * 60);  // unmined but T_din far: the one bump is kept for when it matters
    EXPECT_EQ(chains.din_broadcasts.size(), 2u) << "re-broadcast of the claim only";
    chains.din.mtp_unix = s.record.offer.t_din_unix - 10 * kHour;  // now within 12 h of T_din
    bob.Tick(kNow + 30 * 60);
    bool child = false;
    for (const auto& raw : chains.din_broadcasts) {
        const auto tx = Parse(raw);
        if (tx.vin.at(0).prevout.txid == TxId::Compute(claim)) {
            child = true;
            EXPECT_EQ(tx.vout.at(0).scriptPubKey, s.din_payout_script);
            const uint64_t child_fee = claim.vout[0].value.GetUna() - tx.vout[0].value.GetUna();
            EXPECT_GE(child_fee, Config().din_fee_urgent_una) << "the one bump pays the urgent fee";
        } else {
            // Re-broadcasts (e.g. after an eviction) send that same claim, never a
            // re-priced one: a new txid would orphan every child built for it.
            EXPECT_EQ(TxId::Compute(tx), TxId::Compute(claim)) << "the claim is never re-priced";
        }
    }
    EXPECT_TRUE(child);
}

TEST(SwapRunner, ReturningBuyerRecognizesTowerClaimAndStillRecoversAfterAReorg) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = CpfpBob(SwapState::BtcLocked);
    s.record.secret.reset();
    s.tower_armed = true;
    s.tower_package_hash = std::string(64, 'c');
    BothLocksSeen(chains, s);
    chains.btc.htlc.spent = chains.btc.htlc.spent_by_claim = true;
    chains.btc.htlc.revealed_preimage = kSecret;
    chains.din.htlc.spent = chains.din.htlc.spent_by_claim = true;
    chains.din.htlc.spend_confirmations = 1;
    FundingOutput claim;
    claim.txid = TxId(uint256::FromHexUnsafe(std::string(64, 'd')));
    claim.value = AmountUna::Una(s.record.offer.din_amount_una - 200'000);
    claim.script_pubkey = BuildDinSweepOutput(s.din_sweep_pubkey).script_pubkey;
    chains.din.claim_output = claim;
    chains.sweep_output_unspent = true;
    SwapRunner bob(s, CpfpKeys(), Config(), chains, store);
    bob.Tick(kNow + 3600);
    EXPECT_EQ(bob.session().record.state, SwapState::DinClaimBroadcast);
    EXPECT_EQ(bob.session().record.secret, kSecret);
    EXPECT_TRUE(bob.session().din_claim_txid.empty());
    ASSERT_EQ(chains.din_broadcasts.size(), 1u) << "sweep only, no duplicate claim";
    EXPECT_EQ(Parse(chains.din_broadcasts.front()).vin.at(0).prevout.txid, claim.txid);

    // A shallow claim was reorganized away. Bob must still take the DIN.
    chains.din.htlc.spent = chains.din.htlc.spent_by_claim = false;
    chains.din.htlc.spend_confirmations = 0;
    chains.din.claim_output.reset();
    bob.Tick(kNow + 3601);
    ASSERT_EQ(chains.din_broadcasts.size(), 2u);
    EXPECT_EQ(Parse(chains.din_broadcasts.back()).vin.at(0).prevout.txid, chains.din.funding->txid);
    EXPECT_FALSE(bob.session().din_claim_txid.empty());
}

TEST(SwapRunner, BobSweepsHisClaimToTheWalletOnceItIsMined) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = CpfpBob(SwapState::Done);
    BothLocksSeen(chains, s);
    // The mined claim (whoever broadcast it) pays the sweep output.
    FundingOutput mined;
    mined.txid = TxId(uint256::FromHexUnsafe(std::string(64, 'c')));
    mined.vout = 0;
    mined.value = AmountUna::Una(s.record.offer.din_amount_una - 200'000);
    mined.script_pubkey = BuildDinSweepOutput(s.din_sweep_pubkey).script_pubkey;
    chains.din.claim_output = mined;
    chains.din.htlc.spent = chains.din.htlc.spent_by_claim = true;
    chains.din.htlc.spend_confirmations = 40;
    chains.sweep_output_unspent = true;
    SwapRunner bob(s, CpfpKeys(), Config(), chains, store);
    bob.Tick(kNow + 3600);
    ASSERT_EQ(chains.din_broadcasts.size(), 1u);
    const auto sweep = Parse(chains.din_broadcasts[0]);
    EXPECT_EQ(sweep.vin.at(0).prevout.txid, mined.txid);
    EXPECT_EQ(sweep.vout.at(0).scriptPubKey, s.din_payout_script);
    EXPECT_FALSE(bob.session().din_swept);
    chains.sweep_output_unspent = false;  // spent: the sweep went through
    bob.Tick(kNow + 7200);
    EXPECT_TRUE(bob.session().din_swept);
    EXPECT_TRUE(store.saved->din_swept);
}

TEST(SwapRunner, AShallowClaimMissingFromTheUtxoSetIsNotTakenAsSwept) {
    // gettxout null also means "not (or no longer) in a block": with the claim
    // 1 deep, a reorg could be the reason. Swept is decided only once the claim
    // is buried at the DIN settle depth.
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = CpfpBob(SwapState::Done);
    BothLocksSeen(chains, s);
    FundingOutput mined;
    mined.txid = TxId(uint256::FromHexUnsafe(std::string(64, 'c')));
    mined.value = AmountUna::Una(s.record.offer.din_amount_una - 200'000);
    mined.script_pubkey = BuildDinSweepOutput(s.din_sweep_pubkey).script_pubkey;
    chains.din.claim_output = mined;
    chains.din.htlc.spent = chains.din.htlc.spent_by_claim = true;
    chains.din.htlc.spend_confirmations = 1;
    chains.sweep_output_unspent = false;
    SwapRunner bob(s, CpfpKeys(), Config(), chains, store);
    bob.Tick(kNow + 3600);
    EXPECT_FALSE(bob.session().din_swept) << "1 deep";
    chains.din.htlc.spend_confirmations = std::max<uint32_t>(kSettleConfirmations, s.record.offer.n_din_confirmations);
    bob.Tick(kNow + 7200);
    EXPECT_TRUE(bob.session().din_swept) << "buried, and its output spent in a block";
}

TEST(SwapRunner, WithATowerBobSendsTheSameClaimAsTheTower) {
    // Children are pre-signed against the package's claim rungs: if Bob's own
    // runner sent a differently built claim and it got in first, every
    // pre-signed child would be useless.
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = CpfpBob(SwapState::BtcLocked);
    s.record.secret.reset();
    BothLocksSeen(chains, s);
    chains.din.htlc.output_confirmations = 40;
    auto config = Config();
    config.use_tower = true;
    SwapRunner bob(s, CpfpKeys(), config, chains, store);
    bob.Tick(kNow + kHour);  // arms the tower (package for these locks)
    ASSERT_EQ(chains.armed.size(), 1u);
    const auto package = DecodeTowerPackage(chains.armed[0]);
    chains.btc.htlc.spent = chains.btc.htlc.spent_by_claim = true;
    chains.btc.htlc.revealed_preimage = kSecret;
    bob.Tick(kNow + 2 * kHour);  // learns the secret, claims
    ASSERT_FALSE(chains.din_broadcasts.empty());
    const auto claim = Parse(chains.din_broadcasts.front());
    bool same = false;
    for (const auto& rung : package.din_claims) same |= TxId::Compute(rung.tx) == TxId::Compute(claim);
    EXPECT_TRUE(same) << "the claim is one of the tower's rungs";

    // Bitcoin node down (re-broadcast from the Dinero side only), and again
    // after a restart: still a rung, never a claim the tower has no child for.
    chains.btc = BtcWatchReport{};  // ok=false and nothing known, as a failed scan reports
    chains.din.mtp_unix = s.record.offer.t_din_unix - 10 * kHour;  // urgency now picks a higher rung
    for (int restart = 0; restart < 2; ++restart) {
        SwapRunner again(restart ? *store.saved : bob.session(), CpfpKeys(), config, chains, store);
        chains.din_broadcasts.clear();
        again.Tick(kNow + 3 * kHour);
        ASSERT_FALSE(chains.din_broadcasts.empty()) << "restart " << restart;
        const auto rebroadcast = Parse(chains.din_broadcasts.front());
        bool rung = false;
        for (const auto& r : package.din_claims) rung |= TxId::Compute(r.tx) == TxId::Compute(rebroadcast);
        EXPECT_TRUE(rung) << "restart " << restart << ": single-chain re-broadcast is a tower rung";
        EXPECT_EQ(TxId::Compute(rebroadcast), TxId::Compute(claim)) << "restart " << restart << ": the same rung";
    }
}

TEST(SwapRunner, AlicesFirstClaimIsRecordedAsPossiblyPublicBeforeItIsSent) {
    // A crash or timeout right after the node accepted the claim must not leave
    // a record that says the secret never left (the engine would abandon it).
    auto run = [](const std::string& error) {
        Log log;
        FakeStore store(log);
        FakeChains chains(log);
        auto s = MakeSession(Role::DinSeller);
        s.record.state = SwapState::DinLocked;
        BothLocksSeen(chains, s);
        chains.din.htlc.output_confirmations = 40;
        chains.btc.htlc.output_confirmations = 5;
        chains.write_error = error;
        SwapRunner alice(s, kAliceKeys, Config(), chains, store);
        alice.Tick(kNow + kHour);
        // The save marking it possibly public precedes the broadcast.
        const auto bcast = std::find(log.lines.begin(), log.lines.end(), "bcast_btc");
        EXPECT_NE(bcast, log.lines.end());
        return std::make_pair(alice.session().record.claim_seen, store.saved->record.claim_seen);
    };
    EXPECT_EQ(run(""), std::make_pair(true, true)) << "sent";
    EXPECT_EQ(run("RPC failed"), std::make_pair(true, true)) << "ambiguous: may be public";
    EXPECT_EQ(run("txn-already-known"), std::make_pair(true, true)) << "already out there";
    EXPECT_EQ(run("min relay fee not met"), std::make_pair(false, false)) << "definitely refused: never left";
}

TEST(SwapRunner, BobsClaimTxidIsSavedBeforeTheBroadcast) {
    Log log;
    FakeStore store(log);
    FakeChains chains(log);
    auto s = CpfpBob(SwapState::DinClaimBroadcast);
    BothLocksSeen(chains, s);
    chains.btc.htlc.spent = chains.btc.htlc.spent_by_claim = true;
    chains.btc.htlc.revealed_preimage = kSecret;
    chains.write_error = "RPC failed";  // the node may have accepted it
    SwapRunner bob(s, CpfpKeys(), Config(), chains, store);
    bob.Tick(kNow + 60);
    EXPECT_FALSE(store.saved->din_claim_txid.empty()) << "the CPFP parent is known even though the reply was lost";
}

TEST(SwapRunner, PreparedFundingCannotBeFeeBumpedAndItsInputsStayLocked) {
    // A bumped funding gets a new txid: the pinned watcher and the tower's
    // package would watch the wrong output. Built non-replaceable, so
    // Bitcoin Core's bumpfee refuses it; inputs locked persistently.
    std::vector<std::pair<std::string, Json::Value>> calls;
    const BtcRpc btc = [&](const std::string& m, const Json::Value& p) -> std::optional<Json::Value> {
        calls.push_back({m, p});
        if (m == "createrawtransaction") return Json::Value("00");
        if (m == "fundrawtransaction") { Json::Value r; r["hex"] = "01"; return r; }
        if (m == "signrawtransactionwithwallet") { Json::Value r; r["hex"] = "0200"; r["complete"] = true; return r; }
        if (m == "decoderawtransaction") {
            Json::Value r;
            r["txid"] = std::string(64, 'e');
            Json::Value in;
            in["txid"] = std::string(64, '1');
            in["vout"] = 3;
            r["vin"].append(in);
            Json::Value out;
            out["n"] = 0;
            out["value"] = 0.01;
            out["scriptPubKey"]["address"] = "bcrt1qhtlc";
            r["vout"].append(out);
            return r;
        }
        if (m == "lockunspent") return Json::Value(true);
        return std::nullopt;
    };
    const DinRpc din = [](const std::string&, const Json::Value&) { return std::optional<Json::Value>{}; };
    RpcSwapChainIo io(din, btc, MakeSession(Role::BtcSeller), Config());
    const auto prep = io.PrepareFundBtc("bcrt1qhtlc", 1'000'000);
    EXPECT_EQ(prep.txid, std::string(64, 'e'));
    bool non_replaceable = false, persistent_lock = false;
    for (const auto& [m, p] : calls) {
        if (m == "fundrawtransaction") non_replaceable = p[1].isMember("replaceable") && !p[1]["replaceable"].asBool();
        if (m == "lockunspent") persistent_lock = !p[0].asBool() && p.size() >= 3 && p[2].asBool();
    }
    EXPECT_TRUE(non_replaceable) << "bumpfee must not be able to change the funding txid";
    EXPECT_TRUE(persistent_lock) << "inputs locked across a Bitcoin Core restart";
}

TEST(SwapRunner, SessionRoundTripsThroughTheFileStore) {
    const auto path = (std::filesystem::temp_directory_path() / "swap_runner_test_session.txt").string();
    std::remove(path.c_str());
    auto s = MakeSession(Role::DinSeller);
    s.record.state = SwapState::DinLocked;
    PlaintextFileSwapStore(path).Save(s);
    const auto back = PlaintextFileSwapStore::Load(path);
    EXPECT_EQ(EncodeSession(back), EncodeSession(s));
    EXPECT_EQ(back.record.state, SwapState::DinLocked);
    EXPECT_EQ(back.btc_scan_from_height, 101u);
    EXPECT_EQ(back.din_payout_script, s.din_payout_script);
    EXPECT_FALSE(back.tower_armed);
    s.din_funding_txid = std::string(64, 'a');
    s.btc_funding_txid = std::string(64, 'b');
    s.din_scan_from_height = 77;
    const auto pinned = DecodeSession(EncodeSession(s));
    EXPECT_EQ(pinned.din_funding_txid, s.din_funding_txid);
    EXPECT_EQ(pinned.btc_funding_txid, s.btc_funding_txid);
    EXPECT_EQ(pinned.din_scan_from_height, 77u);
    s.tower_armed = true;
    EXPECT_TRUE(DecodeSession(EncodeSession(s)).tower_armed);
    EXPECT_EQ(DecodeSession(EncodeSession(s)).btc_funding_vout, -1);
    s.btc_funding_vout = 3;
    EXPECT_EQ(DecodeSession(EncodeSession(s)).btc_funding_vout, 3);
    {
        auto bad = EncodeSession(s);
        bad.replace(bad.find("btc_funding_vout=3"), 18, "btc_funding_vout=x");
        EXPECT_THROW(DecodeSession(bad), std::invalid_argument);
    }
    std::remove(path.c_str());
    EXPECT_THROW(DecodeSession("record=dinswap1rzz\n"), std::invalid_argument);
}

// Golden bytes: a saved session must keep decoding and re-encoding byte for
// byte, so swaps saved by older builds resume after an upgrade.
TEST(SwapRunner, GoldenSessionBytesAreStable) {
    const std::string kSession = "record=dinswap1r01010000d2496b0000000000000000000000000000000000000000000000000000000000000000001f0164696e73776170316f3031303230306361396133623030303030303030343034323066303030303030303030303630626630376334383861616431386664613333396466303765346662633437623466303062653731373131393336663138643034643335326164303138393066393330386130313932353863333130343933343466383566383964353232396235333163383435383336663939623038363031663131336263653033366639303265343933646266316331306438306633353831653439303439333062313430346363366331333930306565303735383437346661393461626538633463643133323039313463366261303366346236623165303030303030303130303030303032306565343936626337656163643738d50064696e737761703161303163376561636437386366376631646338633463336430383132366466643734333435663430656231373964653161656138386361376536373330623465343661326638626465346431613037323039333535623461373235306135633531323865383862383462646463363139616237636261386435363962323430656665343033666666393762643537353565656561343230343533613134333535323335643338326636343732663835363861313862326630353761313436303239373535366139646138636332cc4f3a1d\nbtc_scan_from_height=101\ndin_scan_from_height=0\ndin_funding_txid=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\nbtc_funding_txid=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\nbtc_funding_raw=\ndin_sweep_pubkey=5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e\ndin_swept=0\ndin_claim_txid=cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\ndin_claim_value=99000000000\ndin_payout_script=51205151515151515151515151515151515151515151515151515151515151515151\nbtc_payout_script=00147777777777777777777777777777777777777777\ntower_armed=1\ntower_package_hash=dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd\nbtc_funding_vout=1\n";
    auto s = MakeSession(Role::BtcSeller);
    s.din_funding_txid = std::string(64, 'a');
    s.btc_funding_txid = std::string(64, 'b');
    s.din_claim_txid = std::string(64, 'c');
    s.din_claim_value = 99'000'000'000ULL;
    s.din_sweep_pubkey.fill(0x5e);
    s.tower_armed = true;
    s.tower_package_hash = std::string(64, 'd');
    s.btc_funding_vout = 1;
    EXPECT_EQ(EncodeSession(s), kSession);
    EXPECT_EQ(EncodeSession(DecodeSession(kSession)), kSession);
}

}  // namespace
