// Swap manager: seed-derived keys, offer/accept between two wallets, index
// never reused (even after a restored backup), locked wallet refuses and
// pauses, cancel only before funds are locked, offers limited to the spendable
// balance, payout address parsing.
#include "wallet/swap/swap_manager.h"

#include "bech32/bech32.hpp"
#include "crypto/sha256.h"
#include "wallet/swap/swap_crypto.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace {

using namespace dinero;
using namespace dinero::swap;
namespace fs = std::filesystem;

constexpr uint32_t kNow = 1'800'000'000;

// A stand-in for BIP32: key = SHA256(seed || path). Locked -> nullopt.
struct FakeWallet {
    uint8_t seed;
    bool locked{false};
    std::vector<std::vector<uint32_t>> asked;
    KeyDeriver Deriver() {
        return [this](const std::vector<std::vector<uint32_t>>& paths, bool require_funding_identity) -> std::optional<DerivedKeyBatch> {
            if (locked) return std::nullopt;
            const uint8_t captured_seed = seed;
            DerivedKeyBatch result;
            if (require_funding_identity) result.wallet_id.fill(captured_seed);
            result.keys.resize(paths.size());
            for (size_t i = 0; i < paths.size(); ++i) {
                const auto& path = paths[i];
                asked.push_back(path);
                crypto::CSHA256 h;
                h.Write(&captured_seed, 1);
                for (uint32_t c : path) {
                    const uint8_t b[4] = {uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
                    h.Write(b, 4);
                }
                h.Finalize(result.keys[i].data());
            }
            return result;
        };
    }
};

// One key of the wallet at a hardened path (the deriver answers in batches).
Bytes32 KeyAt(const KeyDeriver& derive, std::vector<uint32_t> path) {
    const auto batch = derive({std::move(path)}, false);
    if (!batch || batch->keys.size() != 1) throw std::runtime_error("no key");
    return batch->keys[0];
}

std::string P2trAddress(const std::string& hrp, uint8_t fill) {
    return bech32::Encode(hrp, 1, std::vector<uint8_t>(32, fill), bech32::Encoding::BECH32M);
}

struct TempDir {
    std::string path;
    explicit TempDir(const std::string& name) : path((fs::temp_directory_path() / ("swapmgr_" + name)).string()) {
        fs::remove_all(path);
    }
    ~TempDir() { fs::remove_all(path); }
};

SwapManagerConfig Config(const std::string& dir) {
    SwapManagerConfig c;
    c.dir = dir;
    c.network = SwapNetwork::Regtest;
    c.runner.din_hrp = "rdin";
    c.runner.btc_hrp = "bcrt";
    return c;
}

// What getblockchaininfo says about transaction time locks.
std::optional<Json::Value> ChainInfo(bool locks_active) {
    Json::Value i(Json::objectValue);
    i["contextual_locks_active"] = locks_active;
    return i;
}

// A Dinero node that reports its height (the scan start of a new swap), that
// it enforces time locks, and a wallet balance of `spendable_din` (DIN, as
// wallet.getbalance reports it).
DinRpc DinWithBalance(double spendable_din, bool locks_active = true) {
    return [spendable_din, locks_active](const std::string& m, const Json::Value&) -> std::optional<Json::Value> {
        if (m == "getblockcount") return Json::Value(1000);
        if (m == "getblockchaininfo") return ChainInfo(locks_active);
        if (m == "wallet.getbalance") {
            Json::Value b(Json::objectValue);
            b["spendable"] = spendable_din;
            return b;
        }
        return std::nullopt;
    };
}
const DinRpc kNoDin = DinWithBalance(1'000'000);
// A Bitcoin node that only reports its height (the scan start of a new swap).
const BtcRpc kNoBtc = [](const std::string& m, const Json::Value&) {
    return m == "getblockcount" ? std::optional<Json::Value>(Json::Value(500)) : std::optional<Json::Value>{};
};

OfferRequest Request() {
    OfferRequest r;
    r.din_amount_una = 10 * 100'000'000ULL;
    r.btc_amount_sat = 1'000'000;
    r.din_funding_fee_rate_hint = 2;
    r.din_funding_maximum_fee_una = 5'000'000;
    r.din_refund_address = P2trAddress("rdin", 0x21);
    r.btc_claim_address = P2trAddress("bcrt", 0x22);
    return r;
}


TEST(SwapManager, FundingSubmissionSummaryRetainsUnknownOutcomeAfterReopen) {
    TempDir da("funding_status_alice"), db("funding_status_bob");
    FakeWallet wa{0xc1}, wb{0xc2};
    std::string id;
    {
        SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        const auto offer = alice.MakeOffer(Request(), kNow);
        const auto accepted = bob.Accept(offer, P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow+1);
        ASSERT_TRUE(accepted.accept_text);
        id = alice.Accept(*accepted.accept_text, "", "", kNow+2).id;
    }
    const auto key = SwapStoreKeyFromSeed(wa.Deriver(), SwapNetwork::Regtest);
    const auto path = da.path + "/swap-0.swap";
    auto session = EncryptedFileSwapStore::Load(path, key);
    session.record.state = SwapState::DinLockBroadcast;
    const auto body_before_status = [&] {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    // The state alone (also in legacy sessions) proves no submission outcome.
    EncryptedFileSwapStore(path, key).Save(session);
    {
        const auto bytes = body_before_status();
        SwapManager reopened(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
        EXPECT_FALSE(reopened.Status(id).din_funding_submission_acknowledged.has_value());
        EXPECT_EQ(body_before_status(), bytes);
    }
    Transaction tx;
    tx.version = 2;
    tx.vin.resize(1);
    tx.vin[0].prevout = TxOutPoint(TxId(uint256::FromHexUnsafe(std::string(64, '1'))), 0);
    tx.vout.emplace_back(AmountUna::Una(session.record.offer.din_amount_una),
        BuildDinHtlc(MakeDinTerms(session.record.offer, session.record.accept)).script_pubkey);
    session.din_funding_raw = detail::ToHex(tx.Serialize(TxSerializationMode::WithWitness));
    session.din_funding_txid = tx.GetTxid().AsUint256().GetHex();
    for (bool acknowledged : {false, true}) {
        session.din_funding_submitted = acknowledged;
        EncryptedFileSwapStore(path, key).Save(session);
        const auto bytes = body_before_status();
        SwapManager reopened(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
        const auto summary = reopened.Status(id);
        ASSERT_TRUE(summary.din_funding_submission_acknowledged.has_value());
        EXPECT_EQ(*summary.din_funding_submission_acknowledged, acknowledged);
        EXPECT_EQ(summary.state, SwapState::DinLockBroadcast);
        EXPECT_EQ(body_before_status(), bytes);
    }
    wa.locked = true;
    SwapManager locked(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    const auto summary = locked.Status(id);
    EXPECT_TRUE(summary.wallet_locked);
    EXPECT_FALSE(summary.din_funding_submission_acknowledged.has_value());
}

TEST(SwapManager, FundingPayerAndFeeTermsSurviveOfferAcceptanceAndReopen) {
    TempDir da("funding_binding_alice"),db("funding_binding_bob");FakeWallet wa{0xa1},wb{0xb2};
    auto request=Request();request.din_funding_fee_rate_hint=11;request.din_funding_maximum_fee_una=7654321;
    std::string offer;
    {SwapManager alice(Config(da.path),wa.Deriver(),kNoDin,kNoBtc);offer=alice.MakeOffer(request,kNow);}
    const auto key=SwapStoreKeyFromSeed(wa.Deriver(),SwapNetwork::Regtest);
    const auto original=OpenSealedFile(da.path+"/offer-0.offer",key);
    EXPECT_NE(original.find("din_funding_fee_rate_hint=11\n"),std::string::npos);
    EXPECT_NE(original.find("din_funding_maximum_fee_una=7654321\n"),std::string::npos);
    SwapManager bob(Config(db.path),wb.Deriver(),kNoDin,kNoBtc);
    const auto accepted=bob.Accept(offer,P2trAddress("rdin",0x31),P2trAddress("bcrt",0x32),kNow+1);
    ASSERT_TRUE(accepted.accept_text);
    {SwapManager alice(Config(da.path),wa.Deriver(),kNoDin,kNoBtc);alice.Accept(*accepted.accept_text,"","",kNow+2);}
    const auto session=EncryptedFileSwapStore::Load(da.path+"/swap-0.swap",key);
    ASSERT_TRUE(session.din_funding_binding);Bytes32 expected{};expected.fill(wa.seed);
    EXPECT_EQ(session.din_funding_binding->wallet_id,expected);
    EXPECT_EQ(session.din_funding_binding->fee_rate_hint,request.din_funding_fee_rate_hint);
    EXPECT_EQ(session.din_funding_binding->maximum_fee_una,request.din_funding_maximum_fee_una);
    EXPECT_EQ(OfferId(session.record.offer),OfferId(DecodeOffer(offer)));
    EXPECT_FALSE(EncryptedFileSwapStore::Load(db.path+"/swap-0.swap",
        SwapStoreKeyFromSeed(wb.Deriver(),SwapNetwork::Regtest)).din_funding_binding);
}

TEST(SwapManager, FundingRefusesMissingBudgetAndMissingOrChangedDatabaseOwner) {
    TempDir da("funding_owner_refusal"),db("funding_owner_bob");FakeWallet wa{0xa3},wb{0xb4};
    SwapManager alice(Config(da.path),wa.Deriver(),kNoDin,kNoBtc);
    for(int mode=0;mode<2;++mode){auto request=Request();if(mode==0)request.din_funding_fee_rate_hint=0;else request.din_funding_maximum_fee_una=0;
        EXPECT_THROW(alice.MakeOffer(request,kNow),std::invalid_argument);EXPECT_FALSE(fs::exists(da.path+"/next_index"));}
    const auto offer=alice.MakeOffer(Request(),kNow);
    SwapManager bob(Config(db.path),wb.Deriver(),kNoDin,kNoBtc);
    const auto accepted=bob.Accept(offer,P2trAddress("rdin",0x31),P2trAddress("bcrt",0x32),kNow+1);ASSERT_TRUE(accepted.accept_text);
    const auto slurp=[](const std::string& path){std::ifstream in(path,std::ios::binary);return std::string(std::istreambuf_iterator<char>(in),{});};
    const auto original=slurp(da.path+"/offer-0.offer");
    for(int mode=0;mode<2;++mode){KeyDeriver changed=[&](const auto& paths,bool require_identity)->std::optional<DerivedKeyBatch>{auto batch=wa.Deriver()(paths,require_identity);batch->wallet_id.fill(mode==0?0:0x77);return batch;};
        SwapManager other(Config(da.path),changed,kNoDin,kNoBtc);
        EXPECT_THROW(other.Accept(*accepted.accept_text,"","",kNow+2),std::runtime_error);
        EXPECT_EQ(slurp(da.path+"/offer-0.offer"),original);EXPECT_FALSE(fs::exists(da.path+"/swap-0.swap"));}
    TempDir missing("funding_missing_owner");KeyDeriver absent=[&](const auto& paths,bool require_identity)->std::optional<DerivedKeyBatch>{auto batch=wa.Deriver()(paths,require_identity);batch->wallet_id={};return batch;};
    SwapManager unbound(Config(missing.path),absent,kNoDin,kNoBtc);
    EXPECT_THROW(unbound.MakeOffer(Request(),kNow),std::invalid_argument);EXPECT_FALSE(fs::exists(missing.path+"/offer-0.offer"));
    EXPECT_NO_THROW(alice.Accept(*accepted.accept_text,"","",kNow+2));
}

TEST(SwapManager, LegacyPartialAndDuplicateFundingBindingPreservePendingOffer) {
    TempDir da("funding_legacy"),db("funding_legacy_bob");FakeWallet wa{0xa5},wb{0xb6};
    SwapManager alice(Config(da.path),wa.Deriver(),kNoDin,kNoBtc);const auto offer=alice.MakeOffer(Request(),kNow);
    SwapManager bob(Config(db.path),wb.Deriver(),kNoDin,kNoBtc);const auto accepted=bob.Accept(offer,P2trAddress("rdin",0x31),P2trAddress("bcrt",0x32),kNow+1);ASSERT_TRUE(accepted.accept_text);
    const auto key=SwapStoreKeyFromSeed(wa.Deriver(),SwapNetwork::Regtest);const auto path=da.path+"/offer-0.offer";
    const auto original=OpenSealedFile(path,key);std::string legacy;
    {std::istringstream in(original);for(std::string line;std::getline(in,line);)if(line.rfind("din_funding_",0)!=0)legacy+=line+"\n";}
    for(const auto& malformed:{legacy,legacy+"din_funding_fee_rate_hint=2\n",original+"din_funding_fee_rate_hint=2\n"}){
        SealToFile(path,key,malformed);
        EXPECT_THROW(alice.Accept(*accepted.accept_text,"","",kNow+2),std::exception);
        EXPECT_EQ(OpenSealedFile(path,key),malformed);EXPECT_FALSE(fs::exists(da.path+"/swap-0.swap"));}
    SealToFile(path,key,original);EXPECT_NO_THROW(alice.Accept(*accepted.accept_text,"","",kNow+2));
}


TEST(SwapManager, LegacyClaimRefundKeysDoNotRequestFundingIdentity) {
    TempDir da("legacy_key_scope"),db("legacy_key_scope_bob");FakeWallet wa{0xa7},wb{0xb8};
    const auto key=SwapStoreKeyFromSeed(wa.Deriver(),SwapNetwork::Regtest);
    {SwapManager alice(Config(da.path),wa.Deriver(),kNoDin,kNoBtc),bob(Config(db.path),wb.Deriver(),kNoDin,kNoBtc);
     const auto offer=alice.MakeOffer(Request(),kNow);const auto accepted=bob.Accept(offer,P2trAddress("rdin",0x31),P2trAddress("bcrt",0x32),kNow+1);
     ASSERT_TRUE(accepted.accept_text);alice.Accept(*accepted.accept_text,"","",kNow+2);}
    const auto path=da.path+"/swap-0.swap";auto legacy=EncryptedFileSwapStore::Load(path,key);
    legacy.din_funding_binding.reset();legacy.record.state=SwapState::DinLocked;legacy.din_funding_txid=std::string(64,'a');
    EncryptedFileSwapStore(path,key).Save(legacy);
    size_t funding_requests=0,key_requests=0;
    KeyDeriver recovered=[&](const auto& paths,bool funding)->std::optional<DerivedKeyBatch>{
        if(funding){++funding_requests;throw std::runtime_error("legacy database has no funding identity");}
        ++key_requests;return wa.Deriver()(paths,false);
    };
    SwapManager reopened(Config(da.path),recovered,kNoDin,kNoBtc);
    EXPECT_TRUE(reopened.TickAll(kNow+3));EXPECT_GT(key_requests,0u);EXPECT_EQ(funding_requests,0u);
    const auto material=SwapKeysForIndex(recovered,SwapNetwork::Regtest,0);
    const auto original=SwapKeysForIndex(wa.Deriver(),SwapNetwork::Regtest,0);
    EXPECT_EQ(material.keys.din_secret_key,original.keys.din_secret_key);
    EXPECT_EQ(material.keys.btc_secret_key,original.keys.btc_secret_key);
    FundingOutput coin;coin.txid=TxId(uint256::FromHexUnsafe(legacy.din_funding_txid));coin.vout=0;
    coin.value=AmountUna::Una(legacy.record.offer.din_amount_una);
    coin.script_pubkey=BuildDinHtlc(MakeDinTerms(legacy.record.offer,legacy.record.accept)).script_pubkey;
    EXPECT_FALSE(SignedDinRefund(legacy,material.keys,coin,Config(da.path).runner.din_fee_una).empty());
    EXPECT_THROW(reopened.MakeOffer(Request(),kNow+4),std::runtime_error);EXPECT_EQ(funding_requests,1u);
    EXPECT_EQ(EncodeSession(EncryptedFileSwapStore::Load(path,key)),EncodeSession(legacy));
}

TEST(SwapManager, DerivationBatchShapeAndSingleCapture) {
    FakeWallet wallet{0x41};
    size_t calls = 0;
    std::vector<std::vector<uint32_t>> captured;
    KeyDeriver derive = [&](const auto& paths,bool require_identity) -> std::optional<DerivedKeyBatch> {
        ++calls; captured = paths; return wallet.Deriver()(paths,require_identity);
    };
    const auto material = SwapKeysForIndex(derive, SwapNetwork::Regtest, 7);
    EXPECT_EQ(calls, 1u);
    ASSERT_EQ(captured.size(), 4u);
    EXPECT_EQ(captured[0], (std::vector<uint32_t>{kSwapKeyPurpose, uint32_t(SwapNetwork::Regtest), 0}));
    EXPECT_EQ(material.store_key, SwapStoreKeyFromSeed(wallet.Deriver(), SwapNetwork::Regtest));
    for (size_t size : {0u, 3u, 5u}) {
        KeyDeriver malformed = [size](const auto&,bool) -> std::optional<DerivedKeyBatch> {
            DerivedKeyBatch batch; batch.keys.resize(size); return batch;
        };
        EXPECT_THROW(SwapKeysForIndex(malformed, SwapNetwork::Regtest, 7), std::invalid_argument);
    }
}

TEST(SwapManager, DerivedBatchMustMatchEncryptedOwner) {
    TempDir dir("batch_owner"); FakeWallet wallet{0x52};
    bool foreign_batch = true;
    KeyDeriver derive = [&](const auto& paths,bool require_identity) -> std::optional<DerivedKeyBatch> {
        // Serialized input selection, not a concurrent switch or removed lock.
        FakeWallet selected{uint8_t(paths.size() == 4 && foreign_batch ? 0x53 : wallet.seed)};
        return selected.Deriver()(paths,require_identity);
    };
    SwapManager manager(Config(dir.path), derive, kNoDin, kNoBtc);
    EXPECT_THROW(manager.MakeOffer(Request(), kNow), std::runtime_error);
    EXPECT_FALSE(fs::exists(dir.path + "/offer-0.offer"));
    EXPECT_FALSE(fs::exists(dir.path + "/offer-0.offer.id"));
    // Existing index allocation is retained, never reset/reused on refusal.
    std::ifstream counter(dir.path + "/next_index"); std::string next; counter >> next;
    EXPECT_EQ(next, "1");
    foreign_batch = false;
    const auto offer = DecodeOffer(manager.MakeOffer(Request(), kNow));
    const auto expected = SwapKeysForIndex(wallet.Deriver(), SwapNetwork::Regtest, 1);
    EXPECT_EQ(offer.din_refund_pubkey, detail::XOnlyOf(expected.keys.din_secret_key));
    EXPECT_EQ(offer.btc_claim_pubkey, detail::CompressedOf(expected.keys.btc_secret_key));
    EXPECT_TRUE(fs::exists(dir.path + "/offer-1.offer"));
    EXPECT_NO_THROW(manager.Cancel(SwapId(offer)));
}

TEST(SwapManager, KeysAreSeedDerivedPerIndexAndNetwork) {
    FakeWallet w{0x01};
    const auto a = SwapKeysForIndex(w.Deriver(), SwapNetwork::Regtest, 0);
    const auto a2 = SwapKeysForIndex(w.Deriver(), SwapNetwork::Regtest, 0);
    const auto b = SwapKeysForIndex(w.Deriver(), SwapNetwork::Regtest, 1);
    const auto m = SwapKeysForIndex(w.Deriver(), SwapNetwork::Mainnet, 0);
    EXPECT_EQ(a.keys.din_secret_key, a2.keys.din_secret_key);

    EXPECT_NE(a.keys.din_secret_key, b.keys.din_secret_key);
    EXPECT_NE(a.keys.btc_secret_key, b.keys.btc_secret_key);
    EXPECT_NE(a.keys.din_secret_key, a.keys.btc_secret_key);

    EXPECT_NE(a.keys.din_secret_key, m.keys.din_secret_key) << "networks are separated";
    EXPECT_NE(SwapStoreKeyFromSeed(w.Deriver(), SwapNetwork::Regtest), a.keys.din_secret_key);
    for (const auto& path : w.asked) EXPECT_EQ(path.at(0), kSwapKeyPurpose);
    w.locked = true;
    EXPECT_THROW(SwapKeysForIndex(w.Deriver(), SwapNetwork::Regtest, 0), std::runtime_error);
}

TEST(SwapManager, OfferAcceptBetweenTwoWallets) {
    TempDir da("alice"), db("bob");
    FakeWallet wa{0xa1}, wb{0xb0};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);

    const std::string offer = alice.MakeOffer(Request(), kNow);
    ASSERT_EQ(alice.List().size(), 1u);
    EXPECT_TRUE(alice.List()[0].pending_accept);

    const auto b = bob.Accept(offer, P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow + 60);
    ASSERT_TRUE(b.accept_text.has_value());
    const auto a = alice.Accept(*b.accept_text, "", "", kNow + 120);
    EXPECT_FALSE(a.accept_text.has_value());
    EXPECT_EQ(a.id, b.id);

    const auto sa = alice.Status(a.id), sb = bob.Status(b.id);
    EXPECT_EQ(sa.role, Role::DinSeller);
    EXPECT_EQ(sb.role, Role::BtcSeller);
    EXPECT_EQ(sa.state, SwapState::Accepted);
    EXPECT_FALSE(sa.pending_accept);
    EXPECT_EQ(sa.din_amount_una, Request().din_amount_una);
    EXPECT_EQ(sa.t_din_unix, kNow + 96 * 3600);

    // Alice's secret matches the offer's payment hash; nothing secret is
    // readable on disk.
    const auto session = EncryptedFileSwapStore::Load(da.path + "/swap-" + std::to_string(sa.index) + ".swap",
                                                      SwapStoreKeyFromSeed(wa.Deriver(), SwapNetwork::Regtest));
    ASSERT_TRUE(session.record.secret.has_value());
    Bytes32 h{};
    crypto::CSHA256().Write(session.record.secret->data(), 32).Finalize(h.data());
    EXPECT_EQ(h, session.record.offer.payment_hash);
    const Bytes32 secret = *session.record.secret;
    for (const auto& e : fs::directory_iterator(da.path)) {
        std::ifstream in(e.path());
        std::stringstream t;
        t << in.rdbuf();
        EXPECT_EQ(t.str().find(detail::ToHex(std::vector<uint8_t>(secret.begin(), secret.end()))),
                  std::string::npos)
            << e.path();
    }
    // The same accept twice is refused (the swap already started).
    EXPECT_THROW(alice.Accept(*b.accept_text, "", "", kNow + 130), std::runtime_error);
}

TEST(SwapManager, AnIndexIsNeverReusedEvenAfterARestoredBackup) {
    TempDir d("idx");
    FakeWallet w{0x05};
    {
        SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
        m.MakeOffer(Request(), kNow);
        m.MakeOffer(Request(), kNow + 1);
    }
    fs::remove(d.path + "/next_index");  // an older backup without the counter
    {
        SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
        m.MakeOffer(Request(), kNow + 2);
        std::set<uint32_t> idx;
        for (const auto& s : m.List()) idx.insert(s.index);
        EXPECT_EQ(idx, (std::set<uint32_t>{0, 1, 2}));
    }
    std::ofstream(d.path + "/swap-7.swap") << "dinswap1e00";  // a swap file from elsewhere
    {
        SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
        const auto offer = m.MakeOffer(Request(), kNow + 3);
        bool found8 = false;
        for (const auto& e : fs::directory_iterator(d.path)) found8 |= e.path().filename() == "offer-8.offer";
        EXPECT_TRUE(found8) << "next index is above every file on disk";
    }
}

TEST(SwapManager, LockedWalletRefusesToStartAndPausesTicks) {
    TempDir d("locked");
    FakeWallet w{0x07};
    SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
    m.MakeOffer(Request(), kNow);
    w.locked = true;
    EXPECT_THROW(m.MakeOffer(Request(), kNow), std::runtime_error);
    // A daemon started while the wallet is locked has no keys: paused.
    SwapManager restarted(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
    EXPECT_FALSE(restarted.TickAll(kNow));
    w.locked = false;
    EXPECT_TRUE(restarted.TickAll(kNow));
}

TEST(SwapManager, StatusOfAPausedSwapWorksWhileTheWalletIsLocked) {
    // After a restart with the wallet still locked, the user must see
    // "paused", not "unknown swap": the id is public and kept beside the file.
    TempDir da("pa"), db("pb");
    FakeWallet wa{0x1a}, wb{0x1b};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    std::string id;
    {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        const auto b = bob.Accept(alice.MakeOffer(Request(), kNow), P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow);
        id = b.id;
    }
    wb.locked = true;
    SwapManager restarted(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    const auto s = restarted.Status(id);
    EXPECT_TRUE(s.wallet_locked);
    EXPECT_EQ(s.id, id);
}

TEST(SwapManager, CancelOnlyBeforeAnythingIsLocked) {
    TempDir da("ca"), db("cb");
    FakeWallet wa{0x0a}, wb{0x0b};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    const auto offer1 = alice.MakeOffer(Request(), kNow);
    const auto id1 = alice.List().at(0).id;
    alice.Cancel(id1);  // pending offer: nothing locked
    EXPECT_TRUE(alice.List().empty());

    const auto offer2 = alice.MakeOffer(Request(), kNow + 1);
    const auto b = bob.Accept(offer2, P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow + 60);
    bob.Cancel(b.id);  // Bob, Accepted: nothing locked yet
    EXPECT_EQ(bob.Status(b.id).state, SwapState::Aborted);

    // Alice past Accepted (her DIN may be locked): refused.
    const auto a = alice.Accept(*b.accept_text, "", "", kNow + 120);
    {
        const auto key = SwapStoreKeyFromSeed(wa.Deriver(), SwapNetwork::Regtest);
        const auto idx = alice.Status(a.id).index;
        const std::string path = da.path + "/swap-" + std::to_string(idx) + ".swap";
        auto s = EncryptedFileSwapStore::Load(path, key);
        s.record.state = SwapState::DinLockBroadcast;
        EncryptedFileSwapStore(path, key).Save(s);
    }
    SwapManager alice2(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(alice2.Cancel(a.id), std::runtime_error);
}

TEST(SwapManager, AcceptRefusesWrongNetworkOrExpiredOffers) {
    TempDir da("na"), db("nb");
    FakeWallet wa{0x0c}, wb{0x0d};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    auto main_cfg = Config(db.path);
    main_cfg.network = SwapNetwork::Mainnet;
    SwapManager bob_main(main_cfg, wb.Deriver(), kNoDin, kNoBtc);
    const auto offer = alice.MakeOffer(Request(), kNow);
    EXPECT_THROW(bob_main.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow), std::invalid_argument);
    TempDir dc("nc");
    SwapManager bob(Config(dc.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(bob.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow + 2 * 3600),
                 std::invalid_argument);
}

TEST(SwapManager, BetaCapsRefuseOversizedSwapsBothWays) {
    TempDir da("cap_a"), db("cap_b"), dc("cap_c");
    FakeWallet wa{0x2a}, wb{0x2b}, wc{0x2c};
    auto capped = Config(da.path);
    capped.max_btc_sat = 500'000;
    capped.max_din_una = 5 * 100'000'000ULL;
    SwapManager alice(capped, wa.Deriver(), kNoDin, kNoBtc);
    auto big = Request();  // 10 DIN / 0.01 BTC
    EXPECT_THROW(alice.MakeOffer(big, kNow), std::invalid_argument);
    auto small = Request();
    small.din_amount_una = 5 * 100'000'000ULL;
    small.btc_amount_sat = 500'000;
    EXPECT_NO_THROW(alice.MakeOffer(small, kNow));

    // A capped Bob refuses an oversized offer made by an uncapped Alice.
    SwapManager free_alice(Config(dc.path), wc.Deriver(), kNoDin, kNoBtc);
    const auto offer = free_alice.MakeOffer(big, kNow);
    auto bob_cfg = Config(db.path);
    bob_cfg.max_btc_sat = 500'000;
    SwapManager bob(bob_cfg, wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(bob.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow), std::invalid_argument);
    EXPECT_TRUE(bob.List().empty());
}

TEST(SwapManager, MainnetBetaNeedsOptInAndCapsCannotBeRaisedPastTheCeiling) {
    // Mainnet: refused without the explicit beta opt-in.
    EXPECT_TRUE(BetaPolicy(SwapNetwork::Mainnet, false, 0, 0).refusal.has_value());
    const auto d = BetaPolicy(SwapNetwork::Mainnet, true, 0, 0);
    ASSERT_FALSE(d.refusal.has_value());
    EXPECT_EQ(d.max_btc_sat, kBetaDefaultMaxBtcSat);
    EXPECT_EQ(d.max_din_una, kBetaDefaultMaxDinUna);
    // A configured limit may be lower, never above the compiled-in ceiling.
    EXPECT_EQ(BetaPolicy(SwapNetwork::Mainnet, true, 50'000, 0).max_btc_sat, 50'000u);
    EXPECT_EQ(BetaPolicy(SwapNetwork::Mainnet, true, 50'000'000, 0).max_btc_sat, kBetaHardMaxBtcSat);
    // Test networks: no opt-in, no caps.
    const auto r = BetaPolicy(SwapNetwork::Regtest, false, 0, 0);
    EXPECT_FALSE(r.refusal.has_value());
    EXPECT_EQ(r.max_btc_sat, 0u);
    EXPECT_EQ(r.max_din_una, 0u);
}

TEST(SwapManager, TheSecretIsFreshEvenWhenAnIndexRepeatsAfterARestore) {
    // Restoring the seed into an empty swap directory restarts at index 0: the
    // keys repeat, but the secret must not (a revealed old secret would let the
    // next taker claim Alice's DIN without paying).
    FakeWallet w{0x3a};
    Bytes32 h1{}, h2{};
    {
        TempDir d("fresh1");
        SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
        h1 = DecodeOffer(m.MakeOffer(Request(), kNow)).payment_hash;
    }
    {
        TempDir d("fresh1");  // same path, emptied: a restore from seed
        SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
        const auto o = DecodeOffer(m.MakeOffer(Request(), kNow));
        EXPECT_EQ(m.List().at(0).index, 0u) << "the index repeats";
        h2 = o.payment_hash;
    }
    EXPECT_NE(h1, h2);
}

TEST(SwapManager, PendingOffersAreNotReadableOnDisk) {
    TempDir d("sealed");
    FakeWallet w{0x3b};
    SwapManager m(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
    const auto offer = m.MakeOffer(Request(), kNow);
    for (const auto& e : fs::directory_iterator(d.path)) {
        std::ifstream in(e.path());
        std::stringstream t;
        t << in.rdbuf();
        EXPECT_EQ(t.str().find("dinswap1o"), std::string::npos) << e.path() << " holds the offer in clear text";
    }
    w.locked = true;
    SwapManager locked(Config(d.path), w.Deriver(), kNoDin, kNoBtc);
    ASSERT_EQ(locked.List().size(), 1u);
    EXPECT_TRUE(locked.List()[0].wallet_locked);
    EXPECT_EQ(locked.List()[0].id, SwapId(DecodeOffer(offer)));
}

TEST(SwapManager, MainnetNeedsThreeBtcConfirmationsAndSwapsBigEnoughForFees) {
    TempDir dm("main3"), dr("min");
    FakeWallet w{0x4a};
    auto mainnet = Config(dm.path);
    mainnet.network = SwapNetwork::Mainnet;
    mainnet.runner.din_hrp = "din";
    mainnet.runner.btc_hrp = "bc";
    SwapManager m(mainnet, w.Deriver(), kNoDin, kNoBtc);
    auto r = Request();
    r.din_refund_address = P2trAddress("din", 0x21);
    r.btc_claim_address = P2trAddress("bc", 0x22);
    r.n_btc_confirmations = 1;
    EXPECT_THROW(m.MakeOffer(r, kNow), std::invalid_argument) << "mainnet: N_btc >= 3";
    r.n_btc_confirmations = 3;
    EXPECT_NO_THROW(m.MakeOffer(r, kNow));

    // Fees must stay small next to the amounts, on every network.
    SwapManager rt(Config(dr.path), w.Deriver(), kNoDin, kNoBtc);
    auto tiny = Request();
    tiny.btc_amount_sat = 15'000;  // < 20 x the 1000 sat fee
    EXPECT_THROW(rt.MakeOffer(tiny, kNow), std::invalid_argument);
    tiny = Request();
    tiny.din_amount_una = 50'000'000;  // < 100 x the 1,000,000 una urgent DIN fee
    EXPECT_THROW(rt.MakeOffer(tiny, kNow), std::invalid_argument);
}

TEST(SwapManager, FeeSettingsMustBePositiveAndBounded) {
    EXPECT_FALSE(FeeConfigProblem(100'000, 1'000'000, 1'000).has_value());
    EXPECT_TRUE(FeeConfigProblem(-1, 1'000'000, 1'000).has_value());
    EXPECT_TRUE(FeeConfigProblem(100'000, 0, 1'000).has_value());
    EXPECT_TRUE(FeeConfigProblem(100'000, 1'000'000, -5).has_value());
    EXPECT_TRUE(FeeConfigProblem(100'000, 50'000, 1'000).has_value()) << "urgent below the base fee";
    EXPECT_TRUE(FeeConfigProblem(100'000, 100'000'000'000LL, 1'000).has_value()) << "absurd";
}

TEST(SwapManager, LiveSwapsKeepRunningWhenTheWalletRelocks) {
    // A relock (unlock timeout) must not pause swaps already in flight: their
    // keys are held in memory. Only a restart while locked pauses them.
    TempDir da("rl_a"), db("rl_b");
    FakeWallet wa{0x5a}, wb{0x5b};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    bob.Accept(alice.MakeOffer(Request(), kNow), P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow);
    wb.locked = true;
    EXPECT_TRUE(bob.TickAll(kNow + 60));
    SwapManager restarted(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_FALSE(restarted.TickAll(kNow + 120));
}

TEST(SwapManager, ALockedWalletIsRefusedBeforeAnIndexIsUsed) {
    // After a relock the store key is still cached: new offers and accepts
    // must still be refused up front, without burning a swap index.
    TempDir da("li_a"), db("li_b");
    FakeWallet wa{0x7a}, wb{0x7b};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    const auto offer = alice.MakeOffer(Request(), kNow);  // both store keys now cached
    bob.TickAll(kNow);
    auto next_index = [](const std::string& dir) {
        std::ifstream in(dir + "/next_index");
        uint32_t n = 0;
        in >> n;
        return n;
    };
    const uint32_t a0 = next_index(da.path), b0 = next_index(db.path);
    wa.locked = wb.locked = true;
    EXPECT_THROW(alice.MakeOffer(Request(), kNow), std::runtime_error);
    EXPECT_THROW(bob.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow), std::runtime_error);
    EXPECT_EQ(next_index(da.path), a0) << "no index used by a refused offer";
    EXPECT_EQ(next_index(db.path), b0) << "no index used by a refused accept";
}

TEST(SwapManager, MainnetBobNeedsAWatchtower) {
    TempDir da("mt_a"), db("mt_b");
    FakeWallet wa{0x5c}, wb{0x5d};
    auto cfg = [](const std::string& dir) {
        auto c = Config(dir);
        c.network = SwapNetwork::Mainnet;
        c.runner.din_hrp = "din";
        c.runner.btc_hrp = "bc";
        c.require_tower_for_bob = true;
        return c;
    };
    SwapManager alice(cfg(da.path), wa.Deriver(), kNoDin, kNoBtc);
    auto r = Request();
    r.din_refund_address = P2trAddress("din", 0x21);
    r.btc_claim_address = P2trAddress("bc", 0x22);
    const auto offer = alice.MakeOffer(r, kNow);
    SwapManager bob(cfg(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(bob.Accept(offer, P2trAddress("din", 1), P2trAddress("bc", 2), kNow), std::runtime_error);
    bob.SetTowerSink([](const std::string&) {});
    bob.SetTowerAck([](const std::string&, const std::string&) { return true; });
    EXPECT_NO_THROW(bob.Accept(offer, P2trAddress("din", 1), P2trAddress("bc", 2), kNow));
}

TEST(SwapManager, CancelWhileBobsFundingIsPreparedButUnsent) {
    TempDir da("pu_a"), db("pu_b");
    FakeWallet wa{0x5e}, wb{0x5f};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    std::string id;
    uint32_t index = 0;
    {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        id = bob.Accept(alice.MakeOffer(Request(), kNow), P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow).id;
        index = bob.Status(id).index;
    }
    const auto key = SwapStoreKeyFromSeed(wb.Deriver(), SwapNetwork::Regtest);
    const std::string path = db.path + "/swap-" + std::to_string(index) + ".swap";
    auto s = EncryptedFileSwapStore::Load(path, key);
    s.record.state = SwapState::BtcLockBroadcast;
    s.btc_funding_raw = "0200";  // signed, never sent (the tower did not confirm)
    s.tower_armed = true;
    s.tower_package_hash = std::string(64, 'b');
    s.pending_tower = std::string(64, 'c');
    EncryptedFileSwapStore(path, key).Save(s);
    // Bitcoin Core: the prepared input is still unspent, so nothing was sent.
    const BtcRpc unsent = [](const std::string& m, const Json::Value&) -> std::optional<Json::Value> {
        if (m == "getblockcount") return Json::Value(500);
        if (m == "decoderawtransaction") {
            Json::Value tx(Json::objectValue), in(Json::objectValue);
            in["txid"] = std::string(64, 'a');
            in["vout"] = 0;
            tx["vin"].append(in);
            return tx;
        }
        if (m == "gettxout") return Json::Value(Json::objectValue);
        if (m == "lockunspent") return Json::Value(true);
        return std::nullopt;
    };
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, unsent);
    EXPECT_TRUE(bob.Status(id).tower_delivery_pending);
    EXPECT_TRUE(bob.Status(id).btc_funding_pending);
    EXPECT_NO_THROW(bob.Cancel(id));
    EXPECT_EQ(bob.Status(id).state, SwapState::Aborted);
    EXPECT_FALSE(bob.Status(id).tower_delivery_pending);
    EXPECT_FALSE(bob.Status(id).btc_funding_pending);

    s.record.state = SwapState::BtcLockBroadcast;
    s.btc_funding_raw.clear();  // sent: BTC may be locked
    EncryptedFileSwapStore(path, key).Save(s);
    SwapManager bob2(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(bob2.Cancel(id), std::runtime_error);
}

TEST(SwapManager, CancelRefusesAPreparedFundingThatMayHaveBeenSent) {
    // The broadcast reply was lost: the raw is still in the session, but the
    // BTC may be in the HTLC. Cancel asks Bitcoin Core first: only when every
    // prepared input is still unspent (mempool included) was nothing sent;
    // then the inputs are unlocked and the swap aborted.
    TempDir da("ps_a"), db("ps_b");
    FakeWallet wa{0x6e}, wb{0x6f};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    std::string id;
    uint32_t index = 0;
    {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        id = bob.Accept(alice.MakeOffer(Request(), kNow), P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow).id;
        index = bob.Status(id).index;
    }
    const auto key = SwapStoreKeyFromSeed(wb.Deriver(), SwapNetwork::Regtest);
    const std::string path = db.path + "/swap-" + std::to_string(index) + ".swap";
    auto s = EncryptedFileSwapStore::Load(path, key);
    s.record.state = SwapState::BtcLockBroadcast;
    s.btc_funding_raw = "0200";
    EncryptedFileSwapStore(path, key).Save(s);

    enum class Core { Unspent, Spent, Down };
    auto core = [](Core c, int* unlocked) {
        return BtcRpc([c, unlocked](const std::string& m, const Json::Value&) -> std::optional<Json::Value> {
            if (m == "getblockcount") return Json::Value(500);
            if (c == Core::Down) return std::nullopt;
            if (m == "decoderawtransaction") {
                Json::Value tx(Json::objectValue), in(Json::objectValue);
                in["txid"] = std::string(64, 'a');
                in["vout"] = 1;
                tx["vin"].append(in);
                return tx;
            }
            if (m == "gettxout") return c == Core::Unspent ? Json::Value(Json::objectValue) : Json::Value();
            if (m == "lockunspent") { ++*unlocked; return Json::Value(true); }
            return std::nullopt;
        });
    };
    int unlocked = 0;
    for (const Core c : {Core::Spent, Core::Down}) {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, core(c, &unlocked));
        EXPECT_THROW(bob.Cancel(id), std::runtime_error) << "may have been sent";
        EXPECT_EQ(bob.Status(id).state, SwapState::BtcLockBroadcast);
    }
    EXPECT_EQ(unlocked, 0);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, core(Core::Unspent, &unlocked));
    EXPECT_NO_THROW(bob.Cancel(id));
    EXPECT_EQ(bob.Status(id).state, SwapState::Aborted);
    EXPECT_EQ(unlocked, 1) << "the prepared inputs are released";
}

TEST(SwapManager, BobsSwapIsNotFinishedUntilHisDinIsSwept) {
    TempDir da("sw_a"), db("sw_b");
    FakeWallet wa{0x6a}, wb{0x6b};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    std::string id;
    uint32_t index = 0;
    {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        id = bob.Accept(alice.MakeOffer(Request(), kNow), P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow).id;
        index = bob.Status(id).index;
    }
    const auto key = SwapStoreKeyFromSeed(wb.Deriver(), SwapNetwork::Regtest);
    const std::string path = db.path + "/swap-" + std::to_string(index) + ".swap";
    auto s = EncryptedFileSwapStore::Load(path, key);
    EXPECT_NE(s.din_sweep_pubkey, Bytes32{}) << "Bob's claims pay a sweep output";
    s.record.state = SwapState::Done;
    EncryptedFileSwapStore(path, key).Save(s);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    bob.TickAll(kNow + 60);
    EXPECT_TRUE(bob.Status(id).sweep_pending) << "done on chain, DIN still at the swap key";
    s.din_swept = true;
    EncryptedFileSwapStore(path, key).Save(s);
    SwapManager bob2(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    bob2.TickAll(kNow + 120);
    EXPECT_FALSE(bob2.Status(id).sweep_pending);
}

// Owner's Mac, 2026-11-24: the wallet auto-locked and the Swap tab said
// "cannot read the wallet balance". A locked wallet reports no spendable
// figure and says so; the refusal names the lock and what to do. A reply
// with no figure and no such reason is still "cannot read".
TEST(SwapManager, OfferFromALockedWalletSaysToUnlockIt) {
    const auto with=[](const char* code) -> DinRpc {
        return [code](const std::string& m, const Json::Value&) -> std::optional<Json::Value> {
            if (m == "getblockcount") return Json::Value(1000);
            if (m == "getblockchaininfo") return ChainInfo(true);
            if (m == "wallet.getbalance") {
                Json::Value b(Json::objectValue);
                b["spendable"] = Json::Value(Json::nullValue);
                if (code) b["send_unavailable_code"] = code;
                return b;
            }
            return std::nullopt;
        };
    };
    const auto refusal=[&](const char* dir, const char* code) {
        TempDir d(dir);
        FakeWallet w{0x52};
        SwapManager m(Config(d.path), w.Deriver(), with(code), kNoBtc);
        std::string said;
        try { m.MakeOffer(Request(), kNow); ADD_FAILURE() << "an offer was accepted with no spendable figure"; }
        catch (const std::exception& e) { said = e.what(); }
        EXPECT_TRUE(m.List().empty()) << "nothing is written for a refused offer";
        return said;
    };
    const auto locked = refusal("balance_locked", "wallet_locked");
    EXPECT_NE(locked.find("locked"), std::string::npos) << locked;
    EXPECT_NE(locked.find("Unlock"), std::string::npos) << locked;
    EXPECT_EQ(locked.find("cannot read"), std::string::npos) << locked;
    EXPECT_NE(refusal("balance_unknown", nullptr).find("cannot read the wallet balance"), std::string::npos);
    EXPECT_NE(refusal("balance_other", "wallet_native_send_unavailable_on_v3").find("cannot read the wallet balance"), std::string::npos);
}

// An offer is refused unless the wallet can pay it: spendable DIN must cover
// its amount plus the funding fee allowance, on top of what open offers and
// unfunded swaps already promise. Request() offers 10 DIN.
TEST(SwapManager, OfferBeyondTheSpendableBalanceIsRefused) {
    TempDir d("balance_short");
    FakeWallet w{0x51};
    SwapManager m(Config(d.path), w.Deriver(), DinWithBalance(5), kNoBtc);
    try {
        m.MakeOffer(Request(), kNow);
        FAIL() << "a 10 DIN offer from a 5 DIN wallet was accepted";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("offer exceeds available balance"), std::string::npos) << e.what();
    }
    EXPECT_TRUE(m.List().empty()) << "nothing is written for a refused offer";
    // Exactly the amount is not enough: the funding fee needs room too.
    TempDir d2("balance_exact");
    SwapManager exact(Config(d2.path), w.Deriver(), DinWithBalance(10), kNoBtc);
    EXPECT_THROW(exact.MakeOffer(Request(), kNow), std::invalid_argument);
    TempDir d3("balance_enough");
    SwapManager enough(Config(d3.path), w.Deriver(), DinWithBalance(10.01), kNoBtc);
    EXPECT_NO_THROW(enough.MakeOffer(Request(), kNow));
}

TEST(SwapManager, OpenOffersAndUnfundedSwapsReserveTheirDin) {
    TempDir da("reserve_alice"), db("reserve_bob");
    FakeWallet wa{0x52}, wb{0x53};
    SwapManager alice(Config(da.path), wa.Deriver(), DinWithBalance(15), kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);

    const std::string offer = alice.MakeOffer(Request(), kNow);
    EXPECT_THROW(alice.MakeOffer(Request(), kNow + 1), std::invalid_argument)
        << "two 10 DIN offers against 15 DIN";

    // Still reserved once the offer turns into a swap that has not funded yet.
    const auto b = bob.Accept(offer, P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow + 60);
    const auto a = alice.Accept(*b.accept_text, "", "", kNow + 120);
    ASSERT_EQ(alice.Status(a.id).state, SwapState::Accepted);
    EXPECT_THROW(alice.MakeOffer(Request(), kNow + 130), std::invalid_argument);

    // Cancelling releases it.
    alice.Cancel(a.id);
    EXPECT_NO_THROW(alice.MakeOffer(Request(), kNow + 140));
}

TEST(SwapManager, AnUnreadableBalanceRefusesTheOffer) {
    TempDir d("balance_unreadable");
    FakeWallet w{0x54};
    const DinRpc no_wallet = [](const std::string& m, const Json::Value&) -> std::optional<Json::Value> {
        if (m == "getblockchaininfo") return ChainInfo(true);
        return m == "getblockcount" ? std::optional<Json::Value>(Json::Value(1000)) : std::optional<Json::Value>{};
    };
    SwapManager m(Config(d.path), w.Deriver(), no_wallet, kNoBtc);
    EXPECT_THROW(m.MakeOffer(Request(), kNow), std::runtime_error);
    EXPECT_TRUE(m.List().empty());
}

// Dinero testnet does not enforce transaction time locks: Alice's refund
// would confirm at once, so neither side may start a swap there.
TEST(SwapManager, NoSwapOnADineroChainWithoutTimeLocks) {
    TempDir da("nolocks_a"), db("nolocks_b"), dc("nolocks_c");
    FakeWallet wa{0x61}, wb{0x62};
    const DinRpc no_locks = DinWithBalance(1'000'000, false);
    SwapManager alice_unsafe(Config(da.path), wa.Deriver(), no_locks, kNoBtc);
    EXPECT_THROW(alice_unsafe.MakeOffer(Request(), kNow), std::runtime_error);
    EXPECT_TRUE(alice_unsafe.List().empty());

    SwapManager alice(Config(dc.path), wa.Deriver(), kNoDin, kNoBtc);
    const auto offer = alice.MakeOffer(Request(), kNow);
    SwapManager bob_unsafe(Config(db.path), wb.Deriver(), no_locks, kNoBtc);
    EXPECT_THROW(bob_unsafe.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow), std::runtime_error);
    EXPECT_TRUE(bob_unsafe.List().empty());
    // A node that does not say counts as one that does not enforce them.
    const DinRpc silent = [](const std::string& m, const Json::Value&) -> std::optional<Json::Value> {
        if (m == "getblockchaininfo") return Json::Value(Json::objectValue);
        return kNoDin(m, Json::Value());
    };
    SwapManager bob_silent(Config(db.path), wb.Deriver(), silent, kNoBtc);
    EXPECT_THROW(bob_silent.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow), std::runtime_error);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_NO_THROW(bob.Accept(offer, P2trAddress("rdin", 1), P2trAddress("bcrt", 2), kNow));
}

TEST(SwapManager, PayoutScriptFromAddress) {
    const auto tr = PayoutScriptFromAddress(P2trAddress("bcrt", 0x44), "bcrt");
    EXPECT_EQ(tr.size(), 34u);
    EXPECT_EQ(tr[0], 0x51);
    const auto wpkh = PayoutScriptFromAddress(bech32::Encode("bcrt", 0, std::vector<uint8_t>(20, 1)), "bcrt");
    EXPECT_EQ(wpkh.size(), 22u);
    EXPECT_EQ(wpkh[0], 0x00);
    EXPECT_THROW(PayoutScriptFromAddress(P2trAddress("bcrt", 0x44), "rdin"), std::invalid_argument);  // wrong chain
    EXPECT_THROW(PayoutScriptFromAddress(bech32::Encode("bcrt", 1, std::vector<uint8_t>(32, 1)), "bcrt"),
                 std::invalid_argument);  // v1 must be bech32m
    EXPECT_THROW(PayoutScriptFromAddress(bech32::Encode("bcrt", 0, std::vector<uint8_t>(25, 1)), "bcrt"),
                 std::invalid_argument);  // bad program length
}

// Exchanges and older wallets still hand out 1…/3… addresses: the BTC side
// takes them, on the node's own Bitcoin network only. DIN payouts stay bech32.
TEST(SwapManager, BtcPayoutScriptAcceptsLegacyAddresses) {
    const std::string pkh = "77bff20c60e522dfaa3350c39b030a5d004e839a";
    const std::string sh = "b472a266d0bd89c13706a4132ccfb16f7c3b9fcb";
    EXPECT_EQ(detail::ToHex(BtcPayoutScriptFromAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", "bc")), "76a914" + pkh + "88ac");
    EXPECT_EQ(detail::ToHex(BtcPayoutScriptFromAddress("3J98t1WpEZ73CNmQviecrnyiWrnqRhWNLy", "bc")), "a914" + sh + "87");
    for (const char* hrp : {"tb", "bcrt"}) {
        EXPECT_EQ(detail::ToHex(BtcPayoutScriptFromAddress("mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu", hrp)), "76a914" + pkh + "88ac");
        EXPECT_EQ(detail::ToHex(BtcPayoutScriptFromAddress("2N9hLwkSqr1cPQAPxbrGVUjxyjD11G2e1he", hrp)), "a914" + sh + "87");
    }
    // The all-zero hash keeps its leading zero bytes.
    EXPECT_EQ(detail::ToHex(BtcPayoutScriptFromAddress("1111111111111111111114oLvT2", "bc")),
              "76a914" + std::string(40, '0') + "88ac");
    // Segwit addresses are unchanged.
    EXPECT_EQ(BtcPayoutScriptFromAddress(P2trAddress("bcrt", 0x44), "bcrt"),
              PayoutScriptFromAddress(P2trAddress("bcrt", 0x44), "bcrt"));

    // Another network's address, a typo, or anything else is refused.
    EXPECT_THROW(BtcPayoutScriptFromAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", "bcrt"), std::invalid_argument);
    EXPECT_THROW(BtcPayoutScriptFromAddress("mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu", "bc"), std::invalid_argument);
    EXPECT_THROW(BtcPayoutScriptFromAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN3", "bc"), std::invalid_argument);
    EXPECT_THROW(BtcPayoutScriptFromAddress("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN0", "bc"), std::invalid_argument);
    EXPECT_THROW(BtcPayoutScriptFromAddress("", "bc"), std::invalid_argument);
    EXPECT_THROW(BtcPayoutScriptFromAddress(std::string(200, '2'), "bc"), std::invalid_argument);
    EXPECT_THROW(BtcPayoutScriptFromAddress(P2trAddress("bc", 0x44), "bcrt"), std::invalid_argument);
    // A Dinero payout never takes a Bitcoin legacy address.
    EXPECT_THROW(PayoutScriptFromAddress("mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu", "rdin"), std::invalid_argument);
}

// Bitcoin without Bitcoin Core: the manager takes the Bitcoin side of a swap
// from the installed support, sells DIN through it, and refuses to buy.
TEST(SwapManager, LightBitcoinSellsDinAndRefusesToBuy) {
    TempDir da("light_btc_alice"), db("light_btc_bob");
    FakeWallet wa{0xe1}, wb{0xe2};
    // A node with no Bitcoin RPC at all: every call to it fails.
    const BtcRpc no_core = [](const std::string&, const Json::Value&) { return std::optional<Json::Value>{}; };
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, no_core);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(alice.SetLightBitcoin(LightBtcSupport{}), std::invalid_argument);
    EXPECT_FALSE(alice.LightBitcoin());

    size_t ios = 0, tips = 0;
    LightBtcSupport light;
    light.make_io = [&](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        ++ios;
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [&] {
        ++tips;
        return uint32_t{800};
    };
    alice.SetLightBitcoin(light);
    EXPECT_TRUE(alice.LightBitcoin());

    const std::string offer = alice.MakeOffer(Request(), kNow);
    // Buying DIN pays BTC: a light node cannot, and says so before anything is allocated.
    try {
        alice.Accept(offer, P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow + 1);
        ADD_FAILURE() << "a light node accepted an offer";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("buying DIN with BTC still needs Bitcoin Core"), std::string::npos) << e.what();
    }
    EXPECT_EQ(ios, 0u);

    const auto accepted = bob.Accept(offer, P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow + 1);
    ASSERT_TRUE(accepted.accept_text.has_value());
    tips = 0;
    alice.Accept(*accepted.accept_text, "", "", kNow + 2);  // would throw "Bitcoin node unreachable" without the light tip
    EXPECT_EQ(ios, 1u);   // the swap's Bitcoin side came from the light support
    EXPECT_EQ(tips, 1u);  // and so did the height its watcher starts from
    const auto key = SwapStoreKeyFromSeed(wa.Deriver(), SwapNetwork::Regtest);
    EXPECT_EQ(EncryptedFileSwapStore::Load(da.path + "/swap-0.swap", key).btc_scan_from_height, 800u - 6u);

    // The light view not synced yet: no swap is started on a guess.
    TempDir dc("light_btc_carol");
    FakeWallet wc{0xe3};
    SwapManager carol(Config(dc.path), wc.Deriver(), kNoDin, no_core);
    light.tip_height = []() -> uint32_t { throw std::runtime_error("Bitcoin headers are not synced yet: cannot reach any Bitcoin server"); };
    carol.SetLightBitcoin(light);
    const std::string carol_offer = carol.MakeOffer(Request(), kNow);
    const auto to_carol = bob.Accept(carol_offer, P2trAddress("rdin", 0x33), P2trAddress("bcrt", 0x34), kNow + 1);
    EXPECT_THROW(carol.Accept(*to_carol.accept_text, "", "", kNow + 2), std::runtime_error);
    EXPECT_FALSE(fs::exists(dc.path + "/swap-0.swap"));
}

// Buying DIN without Bitcoin Core: the buyer pays a deposit address derived
// from the seed (branch 7'), and accepts once the deposit is deep enough.
namespace {
struct FakeLightBtc {
    ZecDepositStatus status;                                  // what every deposit shows (satoshi)
    std::vector<std::pair<Bytes32, std::vector<uint8_t>>> sweeps;
    std::vector<Bytes32> io_deposit_keys;                     // the deposit key each session's chain IO was given
    std::set<std::string> address_keys;
    LightBtcSupport Support(bool can_pay = true) {
        LightBtcSupport l;
        l.make_io = [this](const SwapSession& s, const RunnerConfig& rc, const Bytes32& deposit_key) {
            io_deposit_keys.push_back(deposit_key);
            return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
        };
        l.tip_height = [] { return uint32_t{800}; };
        if (!can_pay) return l;
        l.deposit_address = [this](const Bytes32& key) {
            address_keys.insert(detail::ToHex(std::vector<uint8_t>(key.begin(), key.end())));
            return "bcrt1qdeposit" + detail::ToHex(std::vector<uint8_t>(key.begin(), key.begin() + 4));
        };
        l.deposit_status = [this](const Bytes32&) { return status; };
        l.sweep_deposit = [this](const Bytes32& key, const std::vector<uint8_t>& to) {
            sweeps.emplace_back(key, to);
            return std::string(64, 'd');
        };
        l.funding_fee_sat = 3000;
        return l;
    }
};
}  // namespace

TEST(SwapManager, LightBitcoinBuysDinFromADeposit) {
    TempDir da("light_dep_alice"), db("light_dep_bob");
    FakeWallet wa{0xf1}, wb{0xf2};
    FakeLightBtc lb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);  // Alice has Bitcoin Core
    const std::string offer = alice.MakeOffer(Request(), kNow);        // 1,000,000 sat
    const std::string refund = "mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu";   // a legacy address is fine
    {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        bob.SetLightBitcoin(lb.Support());

        // Accepting before paying: told to pay the deposit first.
        try {
            bob.Accept(offer, P2trAddress("rdin", 0x31), refund, kNow + 10);
            ADD_FAILURE() << "accepted without a deposit";
        } catch (const std::runtime_error& e) {
            EXPECT_STREQ(e.what(), "pay the deposit first: swap.deposit gives its address");
        }
        EXPECT_THROW(bob.PrepareDeposit(offer, "not an address", kNow + 20), std::invalid_argument);
        EXPECT_THROW(bob.PrepareDeposit(offer, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", kNow + 20), std::invalid_argument);  // mainnet

        const DepositInfo d = bob.PrepareDeposit(offer, refund, kNow + 30);
        EXPECT_EQ(d.address.rfind("bcrt1qdeposit", 0), 0u);
        EXPECT_EQ(d.amount_due_zat, 1'000'000u + 3000u);  // the swap amount and the fee buffer
        EXPECT_EQ(bob.PrepareDeposit(offer, refund, kNow + 40).address, d.address);  // the same offer: the same deposit
        // The key is the wallet's 7' key for that index, not the Zcash 6' one.
        const auto expected = KeyAt(wb.Deriver(), {kSwapKeyPurpose, 2, 7, d.index});
        ASSERT_EQ(lb.address_keys.size(), 1u);
        EXPECT_EQ(*lb.address_keys.begin(), detail::ToHex(std::vector<uint8_t>(expected.begin(), expected.end())));

        auto list = bob.List();
        ASSERT_EQ(list.size(), 1u);
        EXPECT_TRUE(list[0].pending_deposit);
        EXPECT_EQ(list[0].chain, CounterChain::Bitcoin);
        EXPECT_EQ(list[0].deposit_address, d.address);
        EXPECT_EQ(list[0].deposit_due_zat, 1'003'000u);

        // Paid, but not deep enough, and then short by a little.
        lb.status = {1'003'000, 0, 1};
        try {
            bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 50);
            ADD_FAILURE() << "accepted an unconfirmed deposit";
        } catch (const std::runtime_error& e) {
            EXPECT_STREQ(e.what(), "deposit is short by 0.01003 BTC (0 of 0.01003 BTC has 2 confirmations)");
        }
        lb.status = {1'003'000, 1'002'999, 2};
        EXPECT_THROW(bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 60), std::runtime_error);
        EXPECT_TRUE(lb.io_deposit_keys.empty());
        // A refused accept takes no address from the wallet, however often it is retried
        // (a buyer waiting for confirmations retries for an hour).
        int addresses_taken = 0;
        const SwapManager::PayoutAddressSource payout = [&] { ++addresses_taken; return P2trAddress("rdin", 0x31); };
        for (int retry = 0; retry < 5; ++retry) EXPECT_THROW(bob.Accept(offer, payout, "", kNow + 61 + retry), std::runtime_error);
        EXPECT_EQ(addresses_taken, 0);
        lb.status = {1'003'000, 1'003'000, 2};
        SwapOffer other = DecodeOffer(offer);
        other.network = SwapNetwork::Mainnet;  // refused for another reason: still none
        EXPECT_THROW(bob.Accept(EncodeOffer(other), payout, "", kNow + 67), std::exception);
        EXPECT_EQ(addresses_taken, 0);
        lb.status = {1'003'000, 1'002'999, 2};
    }
    {   // A restart in between: the deposit is still there.
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        bob.SetLightBitcoin(lb.Support());
        ASSERT_EQ(bob.List().size(), 1u);
        EXPECT_TRUE(bob.List()[0].pending_deposit);
        lb.status = {1'003'000, 1'003'000, 2};
        int addresses_taken = 0;
        const auto accepted = bob.Accept(
            offer, SwapManager::PayoutAddressSource([&] { ++addresses_taken; return P2trAddress("rdin", 0x31); }), "", kNow + 70);
        ASSERT_TRUE(accepted.accept_text.has_value());
        EXPECT_EQ(addresses_taken, 1) << "the accept that goes through takes exactly one";
        // The swap's chain IO was given the deposit key: it builds the lock from the deposit.
        ASSERT_EQ(lb.io_deposit_keys.size(), 1u);
        EXPECT_EQ(lb.io_deposit_keys[0], KeyAt(wb.Deriver(), {kSwapKeyPurpose, 2, 7, 0}));
        const auto list = bob.List();
        ASSERT_EQ(list.size(), 1u);
        EXPECT_FALSE(list[0].pending_deposit);  // the deposit became the swap
        EXPECT_EQ(list[0].chain, CounterChain::Bitcoin);
        // His refund key in the accept is the ordinary Bitcoin key (2'), as for a Bitcoin Core buyer.
        EXPECT_EQ(DecodeAccept(*accepted.accept_text).btc_refund_pubkey,
                  detail::CompressedOf(KeyAt(wb.Deriver(), {kSwapKeyPurpose, 2, 2, 0})));
        EXPECT_EQ(alice.Accept(*accepted.accept_text, "", "", kNow + 80).id, accepted.id);

        // Cancelling before anything is locked sends the deposit back to the refund address.
        bob.Cancel(accepted.id);
        ASSERT_EQ(lb.sweeps.size(), 1u);
        EXPECT_EQ(lb.sweeps[0].first, lb.io_deposit_keys[0]);
        EXPECT_EQ(detail::ToHex(lb.sweeps[0].second), "76a91477bff20c60e522dfaa3350c39b030a5d004e839a88ac");
    }
}

TEST(SwapManager, AnUnusedBitcoinDepositIsWithdrawn) {
    TempDir da("light_wd_alice"), db("light_wd_bob");
    FakeWallet wa{0xf3}, wb{0xf4};
    FakeLightBtc lb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    const std::string offer = alice.MakeOffer(Request(), kNow);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    bob.SetLightBitcoin(lb.Support());
    const DepositInfo d = bob.PrepareDeposit(offer, P2trAddress("bcrt", 0x55), kNow + 30);
    lb.status = {400'000, 0, 1};  // part of it arrived
    bob.Cancel(d.id);
    ASSERT_EQ(lb.sweeps.size(), 1u);
    EXPECT_EQ(lb.sweeps[0].second, PayoutScriptFromAddress(P2trAddress("bcrt", 0x55), "bcrt"));
    EXPECT_TRUE(bob.List().empty());
    // Nothing paid yet: nothing to send, the record just goes.
    const DepositInfo again = bob.PrepareDeposit(offer, P2trAddress("bcrt", 0x55), kNow + 40);
    lb.status = {};
    bob.Cancel(again.id);
    EXPECT_EQ(lb.sweeps.size(), 1u);
    EXPECT_TRUE(bob.List().empty());
}

// BTC that reaches a deposit address late, or sits there after a restore from
// the seed, is sent to an address of the user's. A deposit that may still fund
// a swap is left alone.
TEST(SwapManager, StrayBitcoinDepositsAreRecovered) {
    TempDir da("light_rec_alice"), db("light_rec_bob");
    FakeWallet wa{0xf8}, wb{0xf9};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    const std::string home = P2trAddress("bcrt", 0x66);

    // What each deposit address holds, by the key asked about.
    std::map<Bytes32, uint64_t> held;
    std::vector<std::pair<Bytes32, std::vector<uint8_t>>> sweeps;
    bool reachable = true;
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };
    light.deposit_address = [](const Bytes32&) { return std::string("bcrt1qdeposit"); };
    light.deposit_status = [&](const Bytes32& key) {
        if (!reachable) throw std::runtime_error("cannot reach any Bitcoin server to read the deposit");
        ZecDepositStatus st;
        st.seen_zat = st.confirmed_zat = held.count(key) ? held[key] : 0;
        st.confirmations = st.seen_zat ? 6 : 0;
        return st;
    };
    light.sweep_deposit = [&](const Bytes32& key, const std::vector<uint8_t>& to) {
        sweeps.emplace_back(key, to);
        held.erase(key);
        return std::string(64, 'a' + static_cast<char>(sweeps.size()));
    };
    auto key_of = [&](uint32_t index) { return KeyAt(wb.Deriver(), {kSwapKeyPurpose, 2, 7, index}); };

    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    bob.SetLightBitcoin(light);
    // Index 0: a deposit still waiting. Index 1: a swap accepted, not locked yet. Both are spoken for.
    const std::string offer0 = alice.MakeOffer(Request(), kNow);
    bob.PrepareDeposit(offer0, home, kNow + 1);
    OfferRequest second = Request();
    second.din_amount_una += 1;  // another offer
    const std::string offer1 = alice.MakeOffer(second, kNow);
    bob.PrepareDeposit(offer1, home, kNow + 2);
    held[key_of(0)] = 500'000;
    held[key_of(1)] = 1'003'000;
    ASSERT_TRUE(bob.Accept(offer1, P2trAddress("rdin", 0x31), "", kNow + 3).accept_text.has_value());
    // A stray payment far beyond the indexes in use: what a restored wallet would hold.
    held[key_of(9)] = 70'000;

    auto r = bob.RecoverBtcDeposits(home, /*extra_indexes=*/5);  // looks at 0..6
    EXPECT_EQ(r.indexes_checked, 7u);
    EXPECT_TRUE(r.sweeps.empty());
    ASSERT_EQ(r.skipped.size(), 2u);
    EXPECT_EQ(r.skipped[0], "index 0: its deposit is waiting for you to accept or cancel");
    EXPECT_EQ(r.skipped[1], "index 1: its swap has not locked yet");
    EXPECT_TRUE(sweeps.empty());  // nothing that may still fund a swap was touched

    r = bob.RecoverBtcDeposits(home, 20);  // far enough to reach index 9
    ASSERT_EQ(r.sweeps.size(), 1u);
    EXPECT_EQ(r.sweeps[0].index, 9u);
    EXPECT_EQ(r.sweeps[0].amount_sat, 70'000u);
    EXPECT_EQ(r.sweeps[0].txid.size(), 64u);
    ASSERT_EQ(sweeps.size(), 1u);
    EXPECT_EQ(sweeps[0].first, key_of(9));
    EXPECT_EQ(sweeps[0].second, PayoutScriptFromAddress(home, "bcrt"));
    EXPECT_TRUE(bob.RecoverBtcDeposits(home, 20).sweeps.empty());  // nothing left the second time

    // The swap at index 1 has locked: a payment that reaches its address now is a stray.
    {
        const auto key = SwapStoreKeyFromSeed(wb.Deriver(), SwapNetwork::Regtest);
        const std::string path = db.path + "/swap-1.swap";
        auto s = EncryptedFileSwapStore::Load(path, key);
        s.record.state = SwapState::BtcLocked;
        EncryptedFileSwapStore(path, key).Save(s);
    }
    SwapManager later(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    later.SetLightBitcoin(light);
    held[key_of(1)] = 25'000;  // the late payment
    r = later.RecoverBtcDeposits(home, 0);
    ASSERT_EQ(r.sweeps.size(), 1u);
    EXPECT_EQ(r.sweeps[0].index, 1u);
    EXPECT_EQ(r.sweeps[0].amount_sat, 25'000u);
    ASSERT_EQ(r.skipped.size(), 1u);  // index 0 is still waiting
    EXPECT_EQ(held.count(key_of(0)), 1u);

    // A wallet restored from its seed on a new machine: no records at all, the coins are still found.
    TempDir fresh("light_rec_restored");
    SwapManager restored(Config(fresh.path), wb.Deriver(), kNoDin, kNoBtc);
    restored.SetLightBitcoin(light);
    held[key_of(3)] = 111'000;
    r = restored.RecoverBtcDeposits(home, 10);
    ASSERT_EQ(r.sweeps.size(), 2u);  // index 0 (no record here says it is waiting) and index 3
    EXPECT_EQ(r.sweeps[0].index, 0u);
    EXPECT_EQ(r.sweeps[1].index, 3u);
    EXPECT_TRUE(r.skipped.empty());

    // What cannot be proven (a payment older than the header chain's start) is still found, when the
    // support can say so: recovery asks what could be sent back, not what could fund a swap.
    TempDir old("light_rec_old");
    LightBtcSupport with_recovery = light;
    std::map<Bytes32, uint64_t> unprovable{{key_of(5), 64'000}};
    with_recovery.recoverable_sat = [&](const Bytes32& key) { return unprovable.count(key) ? unprovable[key] : uint64_t{0}; };
    with_recovery.sweep_deposit = [&](const Bytes32& key, const std::vector<uint8_t>&) {
        unprovable.erase(key);
        return std::string(64, 'c');
    };
    SwapManager aged(Config(old.path), wb.Deriver(), kNoDin, kNoBtc);
    aged.SetLightBitcoin(with_recovery);
    r = aged.RecoverBtcDeposits(home, 8);
    ASSERT_EQ(r.sweeps.size(), 1u);  // deposit_status shows nothing for it: recoverable_sat does
    EXPECT_EQ(r.sweeps[0].index, 5u);
    EXPECT_EQ(r.sweeps[0].amount_sat, 64'000u);

    // Refusals: a bad or foreign address, no server, an absurd range, a node that cannot pay BTC.
    EXPECT_THROW(restored.RecoverBtcDeposits("nonsense", 5), std::invalid_argument);
    EXPECT_THROW(restored.RecoverBtcDeposits("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 5), std::invalid_argument);
    EXPECT_THROW(restored.RecoverBtcDeposits(home, 1001), std::invalid_argument);
    reachable = false;
    EXPECT_THROW(restored.RecoverBtcDeposits(home, 5), std::runtime_error);  // said, not reported as "nothing found"
    reachable = true;
    EXPECT_THROW(alice.RecoverBtcDeposits(home, 5), std::runtime_error);     // a Bitcoin Core node has no deposits
    // A sweep the network refuses is reported for that address; the others still go.
    light.sweep_deposit = [&](const Bytes32& key, const std::vector<uint8_t>&) -> std::string {
        if (key == key_of(2)) throw std::runtime_error("Bitcoin transaction refused: dust");
        held.erase(key);
        return std::string(64, 'b');
    };
    TempDir other("light_rec_partial");
    SwapManager partial(Config(other.path), wb.Deriver(), kNoDin, kNoBtc);
    partial.SetLightBitcoin(light);
    held[key_of(2)] = 3'000;
    held[key_of(4)] = 40'000;
    r = partial.RecoverBtcDeposits(home, 6);
    ASSERT_EQ(r.sweeps.size(), 1u);
    EXPECT_EQ(r.sweeps[0].index, 4u);
    ASSERT_EQ(r.skipped.size(), 1u);
    EXPECT_EQ(r.skipped[0], "index 2: 3000 sat found but not sent (Bitcoin transaction refused: dust)");
}

// A stored payout script is shown to the user as the address they gave.
TEST(SwapManager, PayoutScriptsGoBackToTheirAddresses) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"bc", "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"},
        {"bc", "1111111111111111111114oLvT2"},  // an all-zero hash: leading zero bytes
        {"bc", "3J98t1WpEZ73CNmQviecrnyiWrnqRhWNLy"},
        {"bc", "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4"},
        {"bc", "bc1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3qccfmv3"},
        {"bc", "bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqzk5jj0"},
        {"tb", "mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu"},
        {"tb", "2MzQwSSnBHWHqSAqtTVQ6v47XtaisrJa1Vc"},
        {"bcrt", "mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu"},
    };
    for (const auto& [hrp, address] : cases) {
        EXPECT_EQ(BtcAddressFromPayoutScript(BtcPayoutScriptFromAddress(address, hrp), hrp), address) << hrp;
    }
    EXPECT_EQ(BtcAddressFromPayoutScript({0x6a, 0x01, 0x00}, "bc"), "");  // not a payout script
    EXPECT_EQ(BtcAddressFromPayoutScript({}, "bc"), "");
}

// Portfolio, step 1: the Bitcoin at the addresses this wallet's swaps paid to.
// Watch-only: the node holds no key for these addresses, it only reads them.
TEST(SwapManager, BitcoinAtTheAddressesOfThisWalletsSwaps) {
    TempDir da("hold_alice"), db("hold_bob");
    FakeWallet wa{0xe1}, wb{0xe2};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);

    // Without the light Bitcoin client there is nothing to read with.
    EXPECT_THROW(alice.BtcHoldingsOfSwaps(), std::runtime_error);

    std::map<std::vector<uint8_t>, uint64_t> held;  // by script
    std::vector<std::vector<uint8_t>> asked;
    bool reachable = true;
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };
    // A light client that cannot read an arbitrary address says so.
    alice.SetLightBitcoin(light);
    EXPECT_THROW(alice.BtcHoldingsOfSwaps(), std::runtime_error);
    light.script_balance = [&](const std::vector<uint8_t>& script) {
        asked.push_back(script);
        if (!reachable) throw std::runtime_error("cannot reach any Bitcoin server");
        return held.count(script) ? held[script] : uint64_t{0};
    };
    alice.SetLightBitcoin(light);

    // No swaps: nothing listed, no server asked.
    auto h = alice.BtcHoldingsOfSwaps();
    EXPECT_TRUE(h.addresses.empty());
    EXPECT_TRUE(h.complete);
    EXPECT_TRUE(asked.empty());

    // Two sales paid to one address, a third to a legacy address. An open
    // offer nobody accepted is not a swap and is not listed.
    const std::string segwit = P2trAddress("bcrt", 0x41), legacy = "mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu";
    const std::string bob_refund = P2trAddress("bcrt", 0x42);
    std::vector<std::string> ids;
    for (int i = 0; i < 3; ++i) {
        OfferRequest r = Request();
        r.din_amount_una += i;
        r.btc_claim_address = i < 2 ? segwit : legacy;
        const auto accepted = bob.Accept(alice.MakeOffer(r, kNow + i), P2trAddress("rdin", 0x31), bob_refund, kNow + 10 + i);
        ASSERT_TRUE(accepted.accept_text);
        ids.push_back(alice.Accept(*accepted.accept_text, "", "", kNow + 20 + i).id);
    }
    OfferRequest open = Request();
    open.din_amount_una += 9;
    open.btc_claim_address = P2trAddress("bcrt", 0x43);
    alice.MakeOffer(open, kNow + 30);

    held[BtcPayoutScriptFromAddress(segwit, "bcrt")] = 29'000;
    held[BtcPayoutScriptFromAddress(legacy, "bcrt")] = 1'500;
    h = alice.BtcHoldingsOfSwaps();
    ASSERT_EQ(h.addresses.size(), 2u);
    EXPECT_EQ(asked.size(), 2u) << "one question per address, not per swap";
    EXPECT_TRUE(h.complete);
    EXPECT_EQ(h.known_sat, 30'500u);
    const auto find = [&](const std::string& address) {
        for (const auto& a : h.addresses) if (a.address == address) return a;
        ADD_FAILURE() << address << " is not listed";
        return SwapManager::BtcHoldings::Address{};
    };
    auto a = find(segwit);
    EXPECT_TRUE(a.known);
    EXPECT_EQ(a.sat, 29'000u);
    EXPECT_TRUE(a.sale_proceeds);
    EXPECT_FALSE(a.purchase_refund);
    EXPECT_EQ(a.swap_ids, (std::vector<std::string>{ids[0], ids[1]}));
    a = find(legacy);
    EXPECT_EQ(a.sat, 1'500u);
    EXPECT_EQ(a.swap_ids, (std::vector<std::string>{ids[2]}));

    // The buyer's side: his refund address, marked as such.
    bob.SetLightBitcoin(light);
    held[BtcPayoutScriptFromAddress(bob_refund, "bcrt")] = 2'817;
    h = bob.BtcHoldingsOfSwaps();
    ASSERT_EQ(h.addresses.size(), 1u);
    EXPECT_EQ(h.addresses[0].address, bob_refund);
    EXPECT_TRUE(h.addresses[0].purchase_refund);
    EXPECT_FALSE(h.addresses[0].sale_proceeds);
    EXPECT_EQ(h.addresses[0].sat, 2'817u);
    EXPECT_EQ(h.addresses[0].swap_ids.size(), 3u);

    // No server answers: the addresses are still listed, without a balance, and
    // the total says it is not the whole picture. Nothing is thrown.
    reachable = false;
    h = alice.BtcHoldingsOfSwaps();
    ASSERT_EQ(h.addresses.size(), 2u);
    EXPECT_FALSE(h.complete);
    EXPECT_EQ(h.known_sat, 0u);
    for (const auto& x : h.addresses) {
        EXPECT_FALSE(x.known);
        EXPECT_EQ(x.sat, 0u);
        EXPECT_EQ(x.problem, "cannot reach any Bitcoin server");
    }
    reachable = true;

    // After a restart with the wallet locked the swap records cannot be read:
    // said plainly, not shown as "you hold nothing".
    wa.locked = true;
    SwapManager restarted(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    restarted.SetLightBitcoin(light);
    h = restarted.BtcHoldingsOfSwaps();
    EXPECT_TRUE(h.addresses.empty());
    EXPECT_FALSE(h.complete);
    EXPECT_EQ(h.unreadable_swaps, 3u);
}

// Portfolio, step 2: the built-in Bitcoin wallet, through the manager.
TEST(SwapManager, TheBitcoinWalletIsTurnedOnFromTheSeedAndReadWhileLocked) {
    TempDir da("btcw_a");
    FakeWallet wa{0xd1};
    Bytes32 key{}, chain{};
    key.fill(0x5a);
    chain.fill(0x5b);
    const BtcWalletAccount account = BtcWalletAccountFromSecret(key, chain);
    std::vector<uint32_t> coin_types;
    bool locked = false;
    const BtcAccountSource source = [&](uint32_t coin) -> std::optional<BtcWalletAccount> {
        coin_types.push_back(coin);
        if (locked) return std::nullopt;
        return account;
    };
    std::map<std::vector<uint8_t>, BtcScriptActivity> at;
    bool reachable = true;
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };

    {
        SwapManager m(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
        // A node with Bitcoin Core only, or a light client that cannot read addresses: not offered, with the reason.
        EXPECT_FALSE(m.BtcWalletStatus().offered);
        EXPECT_NE(m.BtcWalletStatus().why_not.find("without Bitcoin Core"), std::string::npos);
        EXPECT_THROW(m.EnableBtcWallet(), std::runtime_error);
        m.SetLightBitcoin(light);
        m.SetBtcAccountSource(source);
        EXPECT_FALSE(m.BtcWalletStatus().offered);
        light.script_activity = [&](const std::vector<uint8_t>& script) {
            if (!reachable) throw std::runtime_error("cannot reach any Bitcoin server");
            const auto it = at.find(script);
            return it == at.end() ? BtcScriptActivity{} : it->second;
        };
        m.SetLightBitcoin(light);
        auto st = m.BtcWalletStatus();
        EXPECT_TRUE(st.offered);
        EXPECT_FALSE(st.enabled);
        EXPECT_THROW(m.BtcWalletNewAddress(), std::runtime_error);  // not turned on
        EXPECT_THROW(m.BtcWalletBalance(), std::runtime_error);

        // Turning it on needs the seed once.
        locked = true;
        try {
            m.EnableBtcWallet();
            ADD_FAILURE() << "turned on with a locked wallet";
        } catch (const std::runtime_error& e) {
            EXPECT_STREQ(e.what(), "wallet is locked: unlock it to turn the Bitcoin wallet on");
        }
        EXPECT_FALSE(m.BtcWalletStatus().enabled);
        locked = false;
        const std::string first = m.EnableBtcWallet();
        EXPECT_EQ(first, BtcWalletAddress(account, 0, 0, "bcrt"));
        EXPECT_EQ(coin_types.back(), 1u) << "a test network uses coin type 1";
        EXPECT_EQ(m.EnableBtcWallet(), first);  // again: harmless
        st = m.BtcWalletStatus();
        EXPECT_TRUE(st.enabled);
        EXPECT_EQ(st.address, first);
        EXPECT_EQ(st.handed_out, 1u);
    }
    // After a restart with the wallet locked: addresses and the balance still work.
    locked = true;
    wa.locked = true;
    SwapManager m(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    m.SetLightBitcoin(light);
    m.SetBtcAccountSource(source);
    const size_t asked_for_seed = coin_types.size();
    EXPECT_TRUE(m.BtcWalletStatus().enabled);
    const std::string second = m.BtcWalletNewAddress();
    EXPECT_EQ(second, BtcWalletAddress(account, 0, 1, "bcrt"));
    at[BtcWalletScript(account, 0, 0)] = {29'000, true};
    at[BtcWalletScript(account, 1, 0)] = {2'817, true};
    const auto balance = m.BtcWalletBalance();
    EXPECT_EQ(balance.sat, 31'817u);
    EXPECT_EQ(balance.rows.size(), 2u);
    EXPECT_EQ(coin_types.size(), asked_for_seed) << "reading needs no seed";
    reachable = false;
    EXPECT_THROW(m.BtcWalletBalance(), std::runtime_error);  // never an empty wallet instead
    reachable = true;
    // Just started: Bitcoin's headers are not up to date, so recent payments
    // cannot be proven yet. That is "not ready", not a smaller balance.
    light.tip_height = []() -> uint32_t { throw std::runtime_error("Bitcoin headers are still syncing"); };
    m.SetLightBitcoin(light);
    try {
        m.BtcWalletBalance();
        ADD_FAILURE() << "a balance from a header chain that is behind";
    } catch (const std::runtime_error& e) {
        EXPECT_STREQ(e.what(), "Bitcoin headers are still syncing");
    }
    EXPECT_THROW(m.BtcWalletHistory(), std::runtime_error);
}

// A public server can take a second for each address, and the wallet may own
// forty: the whole gap is read the first time and now and then, and in
// between only the addresses in use and a few past them.
TEST(SwapManager, TheBitcoinWalletReadsItsWholeGapOnceThenOnlyWhatIsInUse) {
    TempDir da("btcw_quick");
    FakeWallet wa{0xd7};
    Bytes32 key{}, chain{};
    key.fill(0x7a);
    chain.fill(0x7b);
    const BtcWalletAccount account = BtcWalletAccountFromSecret(key, chain);
    std::map<std::vector<uint8_t>, BtcScriptActivity> at;
    size_t asked = 0;
    bool reachable = true;
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };
    light.script_activity = [&](const std::vector<uint8_t>& script) {
        if (!reachable) throw std::runtime_error("cannot reach any Bitcoin server");
        ++asked;
        const auto it = at.find(script);
        return it == at.end() ? BtcScriptActivity{} : it->second;
    };
    const auto read = [&](SwapManager& m) {
        asked = 0;
        const uint64_t sat = m.BtcWalletBalance().sat;
        return std::make_pair(sat, asked);
    };
    SwapManager m(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    m.SetLightBitcoin(light);
    m.SetBtcAccountSource([&](uint32_t) { return std::optional<BtcWalletAccount>(account); });
    m.EnableBtcWallet();

    // A reading that failed is not the full reading: the next one is still the whole gap.
    reachable = false;
    EXPECT_THROW(m.BtcWalletBalance(), std::runtime_error);
    reachable = true;
    EXPECT_EQ(read(m).second, 21u + 20u) << "the first reading: the address handed out and the whole gap, on both branches";
    const size_t quick = read(m).second;
    EXPECT_EQ(quick, 4u + 3u) << "afterwards: what is in use and three past it";

    // Everything the wallet handed out is still read, and what is found moves the window on.
    at[BtcWalletScript(account, 0, 0)] = {29'000, true};
    at[BtcWalletScript(account, 0, 3)] = {500, true};
    auto r = read(m);
    EXPECT_EQ(r.first, 29'500u);
    EXPECT_EQ(r.second, 7u + 3u);
    // Another program using the same words was paid far ahead: a quick reading does not look there...
    at[BtcWalletScript(account, 0, 15)] = {7'000, true};
    EXPECT_EQ(read(m).first, 29'500u);
    // ...the next full reading does. A restarted node always starts with one.
    SwapManager restarted(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    restarted.SetLightBitcoin(light);
    restarted.SetBtcAccountSource([&](uint32_t) { return std::optional<BtcWalletAccount>(account); });
    r = read(restarted);
    EXPECT_EQ(r.first, 36'500u);
    EXPECT_EQ(r.second, 36u + 20u);

    // btc_wallet_full_read_seconds = 0: the whole gap every time.
    SwapManagerConfig always = Config(da.path);
    always.btc_wallet_full_read_seconds = 0;
    SwapManager thorough(always, wa.Deriver(), kNoDin, kNoBtc);
    thorough.SetLightBitcoin(light);
    thorough.SetBtcAccountSource([&](uint32_t) { return std::optional<BtcWalletAccount>(account); });
    read(thorough);
    EXPECT_EQ(read(thorough).second, 36u + 20u);
}

TEST(SwapManager, ABitcoinPaymentIsShownThenSentExactlyAsShown) {
    TempDir da("btcw_send");
    FakeWallet wa{0xd3};
    Bytes32 key{}, chain{};
    key.fill(0x7a);
    chain.fill(0x7b);
    const BtcWalletAccount account = BtcWalletAccountFromSecret(key, chain);
    bool locked = false;
    double feerate = 2.0;
    std::string refusal;
    std::vector<std::vector<uint8_t>> broadcasts;
    std::map<std::vector<uint8_t>, BtcScriptActivity> at;
    BtcScriptCoin c1, c2;
    c1.txid.fill(0x01); c1.vout = 0; c1.value_sat = 60'000;
    c2.txid.fill(0x02); c2.vout = 1; c2.value_sat = 9'000;
    at[BtcWalletScript(account, 0, 0)] = {69'000, true, {c1, c2}};
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };
    light.script_activity = [&](const std::vector<uint8_t>& script) {
        const auto it = at.find(script);
        return it == at.end() ? BtcScriptActivity{} : it->second;
    };
    SwapManagerConfig cfg = Config(da.path);
    cfg.btc_wallet_max_send_sat = 50'000;
    SwapManager m(cfg, wa.Deriver(), kNoDin, kNoBtc);
    m.SetBtcAccountSource([&](uint32_t) { return std::optional<BtcWalletAccount>(account); });
    m.SetLightBitcoin(light);
    m.EnableBtcWallet();
    const std::string to = P2trAddress("bcrt", 0x77);

    // A light client that cannot send: said so.
    EXPECT_THROW(m.PreviewBtcSend(to, 20'000, false, 6), std::runtime_error);
    light.fee_rate = [&](uint32_t) { return std::optional<double>(feerate); };
    light.broadcast = [&](const std::vector<uint8_t>& raw) {
        if (!refusal.empty()) throw std::runtime_error(refusal);
        broadcasts.push_back(raw);
        return std::string("ok");
    };
    m.SetLightBitcoin(light);
    m.SetBtcAccountSecretSource([&](uint32_t) -> std::optional<BtcAccountSecret> {
        if (locked) return std::nullopt;
        return BtcAccountSecret{key, chain};
    });

    // The preview: no key needed, nothing sent.
    locked = true;
    const auto shown = m.PreviewBtcSend(to, 20'000, false, 6);
    EXPECT_EQ(shown.amount_sat, 20'000u);
    EXPECT_EQ(shown.inputs, 1u);
    EXPECT_EQ(shown.amount_sat + shown.fee_sat + shown.change_sat, 60'000u);
    EXPECT_EQ(shown.balance_before_sat, 69'000u);
    EXPECT_EQ(shown.txid.size(), 64u);
    EXPECT_TRUE(broadcasts.empty());
    EXPECT_EQ(m.PreviewBtcSend(to, 20'000, false, 6).txid, shown.txid) << "the same question, the same payment";

    // Refusals: the cap, a bad address, another network's address, a locked wallet.
    EXPECT_THROW(m.PreviewBtcSend(to, 50'001, false, 6), std::invalid_argument);
    EXPECT_THROW(m.PreviewBtcSend("nonsense", 20'000, false, 6), std::invalid_argument);
    EXPECT_THROW(m.PreviewBtcSend(P2trAddress("bc", 0x77), 20'000, false, 6), std::invalid_argument);
    EXPECT_THROW(m.PreviewBtcSend(to, 20'000, false, 0), std::invalid_argument);
    try {
        m.SendBtc(to, 20'000, false, 6, shown.txid);
        ADD_FAILURE() << "sent with a locked wallet";
    } catch (const std::runtime_error& e) {
        EXPECT_STREQ(e.what(), "wallet is locked: unlock it to send Bitcoin");
    }
    locked = false;

    // The fee moved since the preview: not sent, the user reviews again.
    feerate = 9.0;
    try {
        m.SendBtc(to, 20'000, false, 6, shown.txid);
        ADD_FAILURE() << "sent a payment other than the one shown";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("no longer the one that was shown"), std::string::npos) << e.what();
    }
    EXPECT_TRUE(broadcasts.empty());
    feerate = 2.0;

    // Refused by the network: nothing is held back afterwards.
    refusal = "Bitcoin transaction refused: min relay fee not met";
    EXPECT_THROW(m.SendBtc(to, 20'000, false, 6, shown.txid), std::runtime_error);
    refusal.clear();
    // (Its change address was used up, so the retried payment is a new one: preview again.)
    const auto again = m.PreviewBtcSend(to, 20'000, false, 6);
    EXPECT_EQ(again.inputs, 1u);
    EXPECT_NE(again.txid, shown.txid);

    // Sent: exactly the payment shown.
    const auto sent = m.SendBtc(to, 20'000, false, 6, again.txid);
    ASSERT_EQ(broadcasts.size(), 1u);
    const BtcTx tx = ParseBtcTx(broadcasts[0]);
    Bytes32 id = BtcTxid(tx);
    std::reverse(id.begin(), id.end());
    EXPECT_EQ(detail::ToHex(std::vector<uint8_t>(id.begin(), id.end())), again.txid);
    EXPECT_EQ(sent.txid, again.txid);
    ASSERT_EQ(tx.vout.size(), 2u);
    EXPECT_EQ(tx.vout[0].value_sat, 20'000u);
    EXPECT_EQ(tx.vout[0].script_pubkey, BtcPayoutScriptFromAddress(to, "bcrt"));
    EXPECT_EQ(tx.vout[1].value_sat, again.change_sat);
    ASSERT_EQ(tx.vin.size(), 1u);
    EXPECT_EQ(tx.vin[0].prev_txid, c1.txid);

    // The servers still list the spent coin; the wallet does not use it again.
    const auto next = m.PreviewBtcSend(to, 5'000, false, 6);
    EXPECT_EQ(next.inputs, 1u);
    EXPECT_EQ(next.amount_sat + next.fee_sat + next.change_sat, 9'000u);
    EXPECT_THROW(m.PreviewBtcSend(to, 20'000, false, 6), std::runtime_error);  // only 9,000 left to spend

    // Stuck? The same payment again with a higher fee, out of its change.
    feerate = 6.0;
    const auto bump_shown = m.BumpBtcFee(again.txid, 1, "");
    EXPECT_EQ(broadcasts.size(), 1u) << "showing a higher fee sends nothing";
    EXPECT_EQ(bump_shown.amount_sat, 20'000u);
    EXPECT_GT(bump_shown.fee_sat, again.fee_sat);
    EXPECT_EQ(bump_shown.change_sat, again.change_sat - (bump_shown.fee_sat - again.fee_sat));
    EXPECT_EQ(bump_shown.to_address, to);
    EXPECT_THROW(m.BumpBtcFee(again.txid, 1, std::string(64, '0')), std::runtime_error);  // not the one shown
    EXPECT_THROW(m.BumpBtcFee(std::string(64, 'f'), 1, ""), std::runtime_error);          // not a payment of ours
    const auto bumped = m.BumpBtcFee(again.txid, 1, bump_shown.txid);
    ASSERT_EQ(broadcasts.size(), 2u);
    const BtcTx replacement = ParseBtcTx(broadcasts[1]);
    EXPECT_EQ(replacement.vin[0].prev_txid, c1.txid);            // the same coin: only one of the two can confirm
    EXPECT_EQ(replacement.vout[0].value_sat, 20'000u);
    EXPECT_EQ(replacement.vout[1].value_sat, bumped.change_sat);
    EXPECT_THROW(m.BumpBtcFee(again.txid, 1, ""), std::runtime_error);  // the old one is gone from the record
    feerate = 2.0;

    // The list: what was sent, and what was received (our own change is not a receipt).
    Bytes32 change_txid = BtcTxid(replacement);
    at[BtcWalletScript(account, 1, 1)] = {bumped.change_sat, true, {}, {{change_txid, bumped.change_sat, 3}}};
    at[BtcWalletScript(account, 0, 0)].payments = {{c1.txid, 60'000, 9}, {c2.txid, 9'000, 7}};
    const auto history = m.BtcWalletHistory();
    ASSERT_EQ(history.size(), 3u);
    EXPECT_FALSE(history[0].received);
    EXPECT_EQ(history[0].txid, bumped.txid);
    EXPECT_EQ(history[0].amount_sat, 20'000u);
    EXPECT_EQ(history[0].fee_sat, bumped.fee_sat);
    EXPECT_EQ(history[0].confirmations, 3u);
    EXPECT_TRUE(history[1].received);
    EXPECT_EQ(history[1].amount_sat, 9'000u);
    EXPECT_EQ(history[1].address, BtcWalletAddress(account, 0, 0, "bcrt"));
    EXPECT_EQ(history[2].amount_sat, 60'000u);
    EXPECT_EQ(history[2].confirmations, 9u);

    // "It may not have been sent": the record stays, the coin is not offered again.
    refusal = "Bitcoin transaction may not have been sent: no server answered";
    EXPECT_THROW(m.SendBtc(to, 5'000, false, 6, next.txid), std::runtime_error);
    refusal.clear();
    EXPECT_THROW(m.PreviewBtcSend(to, 5'000, false, 6), std::runtime_error);
}

// A node can hold several Dinero wallets. Each has its own Bitcoin wallet:
// the one that is open never sees another's addresses or balance.
TEST(SwapManager, EachDineroWalletHasItsOwnBitcoinWallet) {
    TempDir da("btcw_two");
    FakeWallet wa{0xd4};
    const auto account_of = [](uint8_t fill) {
        Bytes32 key{}, chain{};
        key.fill(fill);
        chain.fill(static_cast<uint8_t>(fill + 1));
        return BtcWalletAccountFromSecret(key, chain);
    };
    const BtcWalletAccount first = account_of(0x21), second = account_of(0x31);
    std::string open = "first";
    std::map<std::vector<uint8_t>, BtcScriptActivity> at;
    at[BtcWalletScript(first, 0, 0)] = {70'000, true, {}, {}};
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };
    light.script_activity = [&](const std::vector<uint8_t>& script) {
        const auto it = at.find(script);
        return it == at.end() ? BtcScriptActivity{} : it->second;
    };
    SwapManager m(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    m.SetLightBitcoin(light);
    m.SetBtcAccountSource([&](uint32_t) { return std::optional<BtcWalletAccount>(open == "first" ? first : second); });
    m.SetBtcWalletTagSource([&] { return open; });

    const std::string first_address = m.EnableBtcWallet();
    EXPECT_EQ(first_address, BtcWalletAddress(first, 0, 0, "bcrt"));
    EXPECT_EQ(m.BtcWalletBalance().sat, 70'000u);

    // The user opens the other wallet: no Bitcoin wallet there yet, and
    // nothing of the first one's shows.
    open = "second";
    auto st = m.BtcWalletStatus();
    EXPECT_FALSE(st.enabled);
    EXPECT_TRUE(st.address.empty());
    EXPECT_THROW(m.BtcWalletBalance(), std::runtime_error);
    EXPECT_THROW(m.BtcWalletNewAddress(), std::runtime_error);
    const std::string second_address = m.EnableBtcWallet();
    EXPECT_EQ(second_address, BtcWalletAddress(second, 0, 0, "bcrt"));
    EXPECT_NE(second_address, first_address);
    EXPECT_EQ(m.BtcWalletBalance().sat, 0u) << "the first wallet's coins are not this wallet's";

    // Back to the first: its address and balance are as they were.
    open = "first";
    st = m.BtcWalletStatus();
    EXPECT_TRUE(st.enabled);
    EXPECT_EQ(st.address, first_address);
    EXPECT_EQ(m.BtcWalletBalance().sat, 70'000u);

    // No wallet open: said so, nothing shown. A name with path characters stays inside the folder.
    open.clear();
    EXPECT_THROW(m.BtcWalletStatus(), std::runtime_error);
    open = "../../escape";
    EXPECT_FALSE(m.BtcWalletStatus().enabled);
    m.EnableBtcWallet();
    EXPECT_TRUE(fs::exists(da.path + "/btc-wallet-______escape/btc-wallet.pub"));
    EXPECT_FALSE(fs::exists(da.path + "/../../escape"));
}

TEST(SwapManager, TheBitcoinWalletIsOfferedOnMainnet) {
    TempDir da("btcw_main");
    FakeWallet wa{0xd2};
    Bytes32 key{}, chain{};
    key.fill(0x6a);
    chain.fill(0x6b);
    const BtcWalletAccount account = BtcWalletAccountFromSecret(key, chain);
    std::vector<uint32_t> coin_types;
    LightBtcSupport light;
    light.make_io = [](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
        return std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
    };
    light.tip_height = [] { return uint32_t{800}; };
    light.script_activity = [](const std::vector<uint8_t>&) { return BtcScriptActivity{}; };
    SwapManagerConfig c = Config(da.path);
    c.network = SwapNetwork::Mainnet;
    c.runner.btc_hrp = "bc";
    SwapManager m(c, wa.Deriver(), kNoDin, kNoBtc);
    m.SetLightBitcoin(light);
    m.SetBtcAccountSource([&](uint32_t coin) { coin_types.push_back(coin); return std::optional<BtcWalletAccount>(account); });
    // Offered on mainnet (v8.2.4), with nothing more to set.
    const auto st = m.BtcWalletStatus();
    EXPECT_TRUE(st.offered) << st.why_not;
    EXPECT_FALSE(st.enabled);
    EXPECT_EQ(m.EnableBtcWallet(), BtcWalletAddress(account, 0, 0, "bc"));
    ASSERT_EQ(coin_types.size(), 1u);
    EXPECT_EQ(coin_types[0], 0u) << "mainnet is coin type 0";
}

TEST(SwapManager, DepositsBelongToTheNodesThatCanUseThem) {
    TempDir da("light_who_alice"), db("light_who_core"), dc("light_who_sell");
    FakeWallet wa{0xf5}, wb{0xf6}, wc{0xf7};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    const std::string offer = alice.MakeOffer(Request(), kNow);
    auto refusal = [&](SwapManager& m) -> std::string {
        try {
            m.PrepareDeposit(offer, P2trAddress("bcrt", 0x55), kNow + 30);
        } catch (const std::exception& e) {
            return e.what();
        }
        return "";
    };
    // A node with Bitcoin Core pays from its wallet: no deposit.
    SwapManager core(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_EQ(refusal(core), "this node pays BTC from Bitcoin Core: accept the offer directly (swap.accept)");
    // A light node that cannot pay yet (no deposit support installed): it only sells.
    FakeLightBtc lb;
    SwapManager seller(Config(dc.path), wc.Deriver(), kNoDin, kNoBtc);
    seller.SetLightBitcoin(lb.Support(/*can_pay=*/false));
    EXPECT_NE(refusal(seller).find("buying DIN with BTC still needs Bitcoin Core"), std::string::npos);
    // On mainnet a buyer needs a watchtower before he is asked to pay anything.
    SwapManagerConfig mainnet = Config(dc.path + "-main");
    mainnet.require_tower_for_bob = true;
    TempDir dm("light_who_sell-main");
    SwapManager no_tower(mainnet, wc.Deriver(), kNoDin, kNoBtc);
    no_tower.SetLightBitcoin(lb.Support());
    EXPECT_NE(refusal(no_tower).find("buying DIN needs a watchtower"), std::string::npos);
    EXPECT_TRUE(lb.address_keys.empty());
}

// Both entry points take a legacy Bitcoin address: the seller's claim address
// in the offer and the buyer's refund address in the accept.
TEST(SwapManager, OfferAndAcceptTakeLegacyBitcoinAddresses) {
    TempDir da("legacy_btc_alice"), db("legacy_btc_bob");
    FakeWallet wa{0xd1}, wb{0xd2};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    OfferRequest r = Request();
    r.btc_claim_address = "mrS8eVKXguwufwvsVe9GtgGb7fif9UQeAu";
    std::string offer;
    ASSERT_NO_THROW(offer = alice.MakeOffer(r, kNow));
    EXPECT_NO_THROW(bob.Accept(offer, P2trAddress("rdin", 0x31), "2N9hLwkSqr1cPQAPxbrGVUjxyjD11G2e1he", kNow + 1));
    r.btc_claim_address = "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2";  // mainnet address on a regtest node
    EXPECT_THROW(alice.MakeOffer(r, kNow), std::invalid_argument);
}

// Switching the key source is serialized here: no concurrent threads, IPC,
// network node or synchronization-removal control is involved. A manager's
// cached live session must not be rewritten under another wallet's store key.
TEST(SwapManager, ForeignWalletCannotReencryptCachedSessionDuringCancel) {
    TempDir da("owner_cancel_alice"), db("owner_cancel_bob");
    FakeWallet wa{0x61}, wb{0x62};
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    const auto accepted = bob.Accept(alice.MakeOffer(Request(), kNow),
        P2trAddress("rdin", 0x31), P2trAddress("bcrt", 0x32), kNow);
    ASSERT_TRUE(accepted.accept_text.has_value());
    const auto before_status = bob.Status(accepted.id);
    ASSERT_EQ(before_status.state, SwapState::Accepted);
    const auto owner_key = SwapStoreKeyFromSeed(wb.Deriver(), SwapNetwork::Regtest);
    const auto swap_path = db.path + "/swap-" + std::to_string(before_status.index) + ".swap";
    const auto snapshot = [](const std::string& directory) {
        std::map<std::string, std::string> files;
        for (const auto& entry : fs::recursive_directory_iterator(directory)) {
            if (!entry.is_regular_file()) continue;
            std::ifstream in(entry.path(), std::ios::binary);
            EXPECT_TRUE(in.good());
            std::ostringstream contents;
            contents << in.rdbuf();
            files.emplace(entry.path().lexically_relative(directory).string(), contents.str());
        }
        return files;
    };
    const auto before = snapshot(db.path);
    ASSERT_FALSE(before.empty());

    // Equivalent library input to a later call deriving from a different
    // selected seed. It must refuse before replacing any existing file.
    wb.seed = 0x63;
    EXPECT_THROW(bob.Cancel(accepted.id), std::runtime_error);
    ASSERT_EQ(snapshot(db.path), before);
    const auto preserved = EncryptedFileSwapStore::Load(swap_path, owner_key);
    EXPECT_EQ(preserved.record.state, SwapState::Accepted);
    EXPECT_EQ(SwapId(preserved.record.offer), accepted.id);

    // Refusal must preserve the original owner and permit its ordinary retry.
    wb.seed = 0x62;
    ASSERT_NO_THROW(bob.Cancel(accepted.id));
    const auto cancelled = EncryptedFileSwapStore::Load(swap_path, owner_key);
    EXPECT_EQ(cancelled.record.state, SwapState::Aborted);
    EXPECT_EQ(SwapId(cancelled.record.offer), accepted.id);
}

// The sidecar is deliberately public and cannot authorize encrypted deletion.
// Every mutation below is serialized; no network, IPC or race control.
static std::map<std::string, std::string> PendingOfferOwnerFiles(const std::string& directory) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream in(entry.path(), std::ios::binary);
        EXPECT_TRUE(in.good());
        std::ostringstream data; data << in.rdbuf();
        files.emplace(entry.path().lexically_relative(directory).string(), data.str());
    }
    return files;
}

TEST(SwapManager, PendingOfferCancelRequiresAuthenticatedOwner) {
    TempDir d("pending_owner"); FakeWallet wallet{0x71};
    SwapManager manager(Config(d.path), wallet.Deriver(), kNoDin, kNoBtc);
    const auto text = manager.MakeOffer(Request(), kNow);
    const auto id = SwapId(DecodeOffer(text));
    const auto before = PendingOfferOwnerFiles(d.path);
    ASSERT_TRUE(before.count("offer-0.offer"));
    ASSERT_TRUE(before.count("offer-0.offer.id"));
    wallet.seed = 0x72;
    EXPECT_THROW(manager.Cancel(id), std::runtime_error);
    ASSERT_EQ(PendingOfferOwnerFiles(d.path), before);
    SwapManager foreign(Config(d.path), wallet.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(foreign.Cancel(id), std::runtime_error);
    ASSERT_EQ(PendingOfferOwnerFiles(d.path), before);
    wallet.seed = 0x71; wallet.locked = true;
    SwapManager unopened(Config(d.path), wallet.Deriver(), kNoDin, kNoBtc);
    EXPECT_THROW(unopened.Cancel(id), std::runtime_error);
    ASSERT_EQ(PendingOfferOwnerFiles(d.path), before);
    // Established authority retains the existing cached-key relock behavior.
    ASSERT_NO_THROW(manager.Cancel(id));
    auto expected = before;
    expected.erase("offer-0.offer"); expected.erase("offer-0.offer.id");
    EXPECT_EQ(PendingOfferOwnerFiles(d.path), expected);
}

TEST(SwapManager, PendingOfferCancelRefusesSidecarAndCipherDamage) {
    TempDir d("pending_binding"); FakeWallet wallet{0x73};
    SwapManager manager(Config(d.path), wallet.Deriver(), kNoDin, kNoBtc);
    const auto text = manager.MakeOffer(Request(), kNow);
    const auto id = SwapId(DecodeOffer(text));
    const auto original = PendingOfferOwnerFiles(d.path);
    const std::string other_id = "0011223344556677";
    ASSERT_NE(id, other_id);
    const auto write = [&](const std::string& name, const std::string& data) {
        std::ofstream out(d.path + "/" + name, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()); out.write(data.data(), data.size()); out.close(); ASSERT_FALSE(out.fail());
    };
    write("offer-0.offer.id", other_id + "\n");
    const auto foreign_sidecar = PendingOfferOwnerFiles(d.path);
    EXPECT_THROW(manager.Cancel(other_id), std::runtime_error);
    ASSERT_EQ(PendingOfferOwnerFiles(d.path), foreign_sidecar);
    write("offer-0.offer.id", original.at("offer-0.offer.id"));
    auto damaged = original.at("offer-0.offer"); ASSERT_FALSE(damaged.empty());
    damaged.back() ^= 1;
    write("offer-0.offer", damaged);
    const auto corrupt = PendingOfferOwnerFiles(d.path);
    EXPECT_THROW(manager.Cancel(id), std::exception);
    ASSERT_EQ(PendingOfferOwnerFiles(d.path), corrupt);
    write("offer-0.offer", original.at("offer-0.offer"));
    ASSERT_EQ(PendingOfferOwnerFiles(d.path), original);
    ASSERT_NO_THROW(manager.Cancel(id));
    auto expected = original;
    expected.erase("offer-0.offer"); expected.erase("offer-0.offer.id");
    EXPECT_EQ(PendingOfferOwnerFiles(d.path), expected);
}

}  // namespace

// --- Zcash swaps (docs/design/din-zec-atomic-swaps.md) ---------------------------

namespace {

// A stand-in for swap_manager_zec.cpp: records what the manager asks for.
struct FakeZec {
    ZecDepositStatus status;              // what every deposit shows
    bool upgrade_ahead{false};            // require_no_upgrade refuses
    std::vector<std::pair<Bytes32, std::vector<uint8_t>>> sweeps;
    std::set<std::string> deposit_keys;   // hex of each deposit key asked about
    std::vector<bool> use_tower_seen;     // RunnerConfig::use_tower of each Zcash session started
    RpcSwapChainIo* last_io{nullptr};     // the chain IO of the newest Zcash session
    ZecSupport Support() {
        ZecSupport z;
        z.make_io = [this](const SwapSession& s, const RunnerConfig& rc, const Bytes32&) {
            use_tower_seen.push_back(rc.use_tower);
            auto io = std::make_unique<RpcSwapChainIo>(kNoDin, kNoBtc, s, rc);
            last_io = io.get();  // owned by the manager while the swap is live
            return io;
        };
        z.deposit_address = [this](const Bytes32& key) {
            deposit_keys.insert(ToHex(std::vector<uint8_t>(key.begin(), key.end())));
            return "tmDeposit" + ToHex(std::vector<uint8_t>(key.begin(), key.begin() + 4));
        };
        z.deposit_status = [this](const Bytes32&) { return status; };
        z.sweep_deposit = [this](const Bytes32& key, const std::vector<uint8_t>& to) {
            sweeps.emplace_back(key, to);
            return std::string(64, 'e');
        };
        z.payout_script = [](const std::string& address) {
            if (address.rfind("tm", 0) != 0) throw std::invalid_argument("not a regtest t-address: " + address);
            return std::vector<uint8_t>(address.begin(), address.end());
        };
        z.require_no_upgrade = [this](const SwapOffer&, uint32_t) {
            if (upgrade_ahead) throw std::runtime_error("Zcash network upgrade NU7 falls inside this swap");
        };
        z.tip_height = [] { return uint32_t{2000}; };
        return z;
    }
    static std::string ToHex(const std::vector<uint8_t>& b) { return detail::ToHex(b); }
};

OfferRequest ZecRequest() {
    OfferRequest r = Request();
    r.chain = CounterChain::Zcash;
    r.btc_amount_sat = 2'500'000;  // 0.025 ZEC
    r.btc_claim_address = "tmAliceClaim";
    return r;
}

}  // namespace

TEST(SwapManager, ZecKeyPathsLeaveBitcoinKeysUnchanged) {
    FakeWallet w{0x07};
    const auto d = w.Deriver();
    auto at = [&](uint32_t branch, uint32_t i) { return KeyAt(d, {kSwapKeyPurpose, uint32_t(SwapNetwork::Regtest), branch, i}); };
    const auto btc = SwapKeysForIndex(d, SwapNetwork::Regtest, 3);
    EXPECT_EQ(btc.keys.btc_secret_key, at(2, 3));  // BTC stays at 2'
    EXPECT_EQ(SwapKeysForIndex(d, SwapNetwork::Regtest, 3, CounterChain::Bitcoin).keys.btc_secret_key, at(2, 3));
    const auto zec = SwapKeysForIndex(d, SwapNetwork::Regtest, 3, CounterChain::Zcash);
    EXPECT_EQ(zec.keys.btc_secret_key, at(5, 3));  // ZEC HTLC key at 5'
    EXPECT_EQ(zec.keys.din_secret_key, btc.keys.din_secret_key);
    EXPECT_EQ(ZecDepositKey(d, SwapNetwork::Regtest, 3), at(6, 3));  // deposit at 6'
}

TEST(SwapManager, ZecNeedsZcashSupportAndIsRefusedOnMainnet) {
    TempDir dir("zec_support");
    FakeWallet w{0xa1};
    SwapManager plain(Config(dir.path), w.Deriver(), kNoDin, kNoBtc);
    EXPECT_FALSE(plain.SupportsZec());
    try {
        plain.MakeOffer(ZecRequest(), kNow);
        FAIL() << "a Zcash offer without Zcash support";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("built without Zcash"), std::string::npos) << e.what();
    }
    FakeZec z;
    auto mc = Config(dir.path);
    mc.network = SwapNetwork::Mainnet;
    SwapManager main(mc, w.Deriver(), kNoDin, kNoBtc);
    main.SetZecSupport(z.Support());
    EXPECT_FALSE(main.SupportsZec());
    EXPECT_THROW(main.MakeOffer(ZecRequest(), kNow), std::runtime_error);
}

TEST(SwapManager, ZecOfferIsV2WithFortyConfirmationsAndTheUpgradeGuard) {
    TempDir dir("zec_offer");
    FakeWallet w{0xa1};
    FakeZec z;
    SwapManager alice(Config(dir.path), w.Deriver(), kNoDin, kNoBtc);
    alice.SetZecSupport(z.Support());
    EXPECT_TRUE(alice.SupportsZec());
    auto r = ZecRequest();
    r.n_btc_confirmations = 3;  // raised to the Zcash minimum
    const auto text = alice.MakeOffer(r, kNow);
    EXPECT_EQ(text.rfind(kOffer2Prefix, 0), 0u);
    const auto o = DecodeOffer(text);
    EXPECT_EQ(o.chain, CounterChain::Zcash);
    EXPECT_EQ(o.n_btc_confirmations, kMinZecConfirmations);
    EXPECT_EQ(o.btc_claim_pubkey, detail::CompressedOf(KeyAt(w.Deriver(), {kSwapKeyPurpose, 2, 5, 0})));  // the 5' key
    ASSERT_EQ(alice.List().size(), 1u);
    EXPECT_EQ(alice.List()[0].chain, CounterChain::Zcash);

    r.btc_claim_address = "bcrt1notzcash";
    EXPECT_THROW(alice.MakeOffer(r, kNow), std::invalid_argument);
    r = ZecRequest();
    r.btc_amount_sat = 399'999;  // below 20 x the 20,000-zat spend fee
    EXPECT_THROW(alice.MakeOffer(r, kNow), std::invalid_argument);
    z.upgrade_ahead = true;
    EXPECT_THROW(alice.MakeOffer(ZecRequest(), kNow), std::runtime_error);
}

TEST(SwapManager, BobAcceptsAZecOfferOnlyFromAConfirmedDeposit) {
    TempDir da("zec_alice"), db("zec_bob");
    FakeWallet wa{0xa1}, wb{0xb0};
    FakeZec za, zb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    alice.SetZecSupport(za.Support());
    bob.SetZecSupport(zb.Support());
    const std::string offer = alice.MakeOffer(ZecRequest(), kNow);

    // Accepting before any deposit: refused, nothing created.
    EXPECT_THROW(bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 60), std::runtime_error);
    EXPECT_TRUE(bob.List().empty());

    const auto d = bob.PrepareDeposit(offer, "tmBobRefund", kNow + 60);
    EXPECT_EQ(d.amount_due_zat, 2'500'000u + 20'000u);
    EXPECT_EQ(d.address.rfind("tmDeposit", 0), 0u);
    EXPECT_EQ(bob.PrepareDeposit(offer, "tmBobRefund", kNow + 61).index, d.index);  // the same deposit again
    ASSERT_EQ(bob.List().size(), 1u);
    EXPECT_TRUE(bob.List()[0].pending_deposit);
    EXPECT_EQ(bob.List()[0].deposit_address, d.address);

    zb.status = {2'520'000, 2'519'999, 10};  // one zatoshi short at 10 confirmations
    try {
        bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 120);
        FAIL() << "accepted a short deposit";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("deposit is short by 0.00000001 ZEC"), std::string::npos) << e.what();
    }
    zb.status = {2'520'000, 2'520'000, 10};
    const auto b = bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 120);
    ASSERT_TRUE(b.accept_text.has_value());
    const auto list = bob.List();
    ASSERT_EQ(list.size(), 1u);
    EXPECT_FALSE(list[0].pending_deposit);  // the deposit became the swap, same index
    EXPECT_EQ(list[0].index, d.index);
    EXPECT_EQ(list[0].chain, CounterChain::Zcash);
    // Bob's ZEC refund key is his 5' key for that index.
    EXPECT_EQ(DecodeAccept(*b.accept_text).btc_refund_pubkey,
              detail::CompressedOf(KeyAt(wb.Deriver(), {kSwapKeyPurpose, 2, 5, d.index})));
    const auto a = alice.Accept(*b.accept_text, "", "", kNow + 180);
    EXPECT_EQ(a.id, b.id);
}

TEST(SwapManager, CancellingAZecDepositSweepsItBack) {
    TempDir da("zec_cancel_a"), db("zec_cancel_b");
    FakeWallet wa{0xa1}, wb{0xb0};
    FakeZec za, zb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    alice.SetZecSupport(za.Support());
    bob.SetZecSupport(zb.Support());
    const auto d = bob.PrepareDeposit(alice.MakeOffer(ZecRequest(), kNow), "tmBobRefund", kNow + 60);

    bob.Cancel(d.id);  // nothing paid yet: nothing to sweep
    EXPECT_TRUE(zb.sweeps.empty());
    EXPECT_TRUE(bob.List().empty());

    const auto d2 = bob.PrepareDeposit(alice.MakeOffer(ZecRequest(), kNow), "tmBobRefund", kNow + 60);
    zb.status = {1'000'000, 0, 2};
    bob.Cancel(d2.id);
    ASSERT_EQ(zb.sweeps.size(), 1u);
    EXPECT_EQ(zb.sweeps[0].first, ZecDepositKey(wb.Deriver(), SwapNetwork::Regtest, d2.index));
    EXPECT_EQ(std::string(zb.sweeps[0].second.begin(), zb.sweeps[0].second.end()), "tmBobRefund");
    EXPECT_TRUE(bob.List().empty());

    // After accepting (nothing locked yet): cancel aborts and sweeps the deposit too.
    const std::string offer3 = alice.MakeOffer(ZecRequest(), kNow);
    const auto d3 = bob.PrepareDeposit(offer3, "tmBobRefund", kNow + 60);
    zb.status = {2'520'000, 2'520'000, 12};
    bob.Accept(offer3, P2trAddress("rdin", 0x31), "", kNow + 120);
    bob.Cancel(d3.id);
    EXPECT_EQ(zb.sweeps.size(), 2u);
    EXPECT_EQ(bob.Status(d3.id).state, SwapState::Aborted);
}

TEST(SwapManager, ZecSwapsNeverUseTheBitcoinOnlyTower) {
    TempDir da("zec_tower_a"), db("zec_tower_b");
    FakeWallet wa{0xa1}, wb{0xb0};
    FakeZec za, zb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    alice.SetZecSupport(za.Support());
    bob.SetZecSupport(zb.Support());
    std::vector<std::string> delivered;
    bob.SetTowerSink([&](const std::string& p) { delivered.push_back(p); });  // a tower inbox is configured
    bob.SetTowerAck([](const std::string&, const std::string&) { return true; });
    const std::string offer = alice.MakeOffer(ZecRequest(), kNow);
    bob.PrepareDeposit(offer, "tmBobRefund", kNow + 60);
    zb.status = {2'520'000, 2'520'000, 12};
    bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 120);
    ASSERT_FALSE(zb.use_tower_seen.empty());
    EXPECT_FALSE(zb.use_tower_seen.back());  // dinero-swap-tower would refuse a Zcash package
}

// A Zcash swap's DIN lock is paid by the wallet's funding owner, like a
// Bitcoin swap's: the Zcash chain IO must be handed that owner.
TEST(SwapManager, AZecSellerFundsDinThroughTheWalletFundingOwner) {
    TempDir da("zec_funding_owner_a"), db("zec_funding_owner_b");
    FakeWallet wa{0xa4}, wb{0xb4};
    FakeZec za, zb;
    size_t funding_calls = 0;
    DinFundingOwner owner = [&](const DinFundingRequest&, DinFundingOperation, const std::vector<uint8_t>&) -> PreparedDinFunding {
        ++funding_calls;
        throw std::runtime_error("test wallet: no coins");
    };
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc, owner);
    alice.SetZecSupport(za.Support());
    SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    bob.SetZecSupport(zb.Support());
    const std::string offer = alice.MakeOffer(ZecRequest(), kNow);
    bob.PrepareDeposit(offer, "tmBobRefund", kNow + 60);
    zb.status = {2'520'000, 2'520'000, 12};
    const auto accepted = bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 120);
    ASSERT_TRUE(accepted.accept_text.has_value());
    alice.Accept(*accepted.accept_text, "", "", kNow + 180);
    ASSERT_NE(za.last_io, nullptr);
    // The runner pays the DIN lock through this call on the session's chain IO.
    try {
        za.last_io->PrepareDinFunding(DinFundingRequest{});
        ADD_FAILURE() << "the test owner always throws";
    } catch (const std::runtime_error& e) {
        EXPECT_STREQ(e.what(), "test wallet: no coins");  // not "DIN funding owner unavailable"
    }
    EXPECT_EQ(funding_calls, 1u);
}

// The deposit address a buyer pays must belong to the wallet that owns this
// manager's swaps: a key batch from another wallet is refused, not shown.
TEST(SwapManager, AZecDepositKeyFromAnotherWalletIsRefused) {
    TempDir db("zec_deposit_binding_b"), da("zec_deposit_binding_a");
    FakeWallet wa{0xa5}, wb{0xb5}, other{0xc5};
    FakeZec za, zb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    alice.SetZecSupport(za.Support());
    const std::string offer = alice.MakeOffer(ZecRequest(), kNow);
    // The wallet is switched between the store-key check and the deposit key.
    KeyDeriver switching = [&](const std::vector<std::vector<uint32_t>>& paths, bool funding) {
        bool deposit = false;
        for (const auto& path : paths) deposit = deposit || (path.size() == 4 && path[2] == 6);
        return deposit ? other.Deriver()(paths, funding) : wb.Deriver()(paths, funding);
    };
    SwapManager bob(Config(db.path), switching, kNoDin, kNoBtc);
    bob.SetZecSupport(zb.Support());
    EXPECT_THROW(bob.PrepareDeposit(offer, "tmBobRefund", kNow + 60), std::runtime_error);
    EXPECT_TRUE(zb.deposit_keys.empty());  // no address of the other wallet was ever produced
}

TEST(SwapManager, AZecSwapWithoutZcashSupportIsReportedAsUnwatched) {
    TempDir da("zec_unwatched_a"), db("zec_unwatched_b");
    FakeWallet wa{0xa1}, wb{0xb0};
    FakeZec za, zb;
    SwapManager alice(Config(da.path), wa.Deriver(), kNoDin, kNoBtc);
    alice.SetZecSupport(za.Support());
    const std::string offer = alice.MakeOffer(ZecRequest(), kNow);
    {
        SwapManager bob(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
        bob.SetZecSupport(zb.Support());
        const auto d = bob.PrepareDeposit(offer, "tmBobRefund", kNow + 60);
        EXPECT_EQ(bob.List()[0].deposit_offer, offer);  // a wallet can resume the deposit after a restart
        zb.status = {2'520'000, 2'520'000, 12};
        bob.Accept(offer, P2trAddress("rdin", 0x31), "", kNow + 120);
    }
    // The same swaps directory under a dinerod without Zcash support (rebuilt
    // with the option off, or swap.zec_rpc removed): it cannot watch the swap.
    SwapManager bare(Config(db.path), wb.Deriver(), kNoDin, kNoBtc);
    EXPECT_TRUE(bare.TickAll(kNow + 180));
    const auto list = bare.List();
    ASSERT_EQ(list.size(), 1u);
    ASSERT_FALSE(list[0].last_events.empty());
    EXPECT_NE(list[0].last_events[0].find("NOT being watched"), std::string::npos);
}

