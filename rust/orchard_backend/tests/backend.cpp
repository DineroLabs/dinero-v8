#include "orchard_backend.h"
#include "orchard_transaction.h"
#include "consensus/limits.h"
#include <algorithm>
#include <atomic>
#include <fstream>
#include <iostream>
#include <iterator>
#include <source_location>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
using namespace dinero::orchard;
static_assert(kMaxMoneyUna == DINERO_HOST_MAX_MONEY);
static_assert(kMaxTransactionBytes == dinero::consensus::MAX_TX_SIZE);
static_assert(kMaxTransactionBytes < dinero::consensus::MAX_BLOCK_SIZE);
static_assert(4*kMaxTransactionBytes <= dinero::consensus::MAX_TX_WEIGHT);
static_assert(kOuterEnvelopeProfile == kBundleWireProfile);
static_assert(!std::is_default_constructible_v<TransactionEnvelope>);
static_assert(!std::is_default_constructible_v<VerifiedEnvelopeAuthorization>);
static_assert(!std::is_default_constructible_v<ParsedBundle>);
static_assert(!std::is_default_constructible_v<VerifiedAuthorization>);
static_assert(!std::is_default_constructible_v<SigningContext>);
template<class T> concept AcceptsRawDigest = requires(T t, Hash h) { t.VerifyAuthorization(h, 0); };
static_assert(!AcceptsRawDigest<ParsedBundle>);
static_assert(!std::is_assignable_v<decltype(std::declval<ParsedBundle>().UnverifiedFacts()),
                                   DineroOrchardFacts>);
static void Require(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("test check failed at line " + std::to_string(at.line()));
}
static auto Load(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("missing fixture: " + path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), {});
}
struct FixtureContext {
    SigningDomain domain{2, {0x6f,0xb7,0x28,0x15,0xae,0x47,0xa0,0x82,
        0xff,0x3b,0x0f,0x45,0x24,0x6c,0x92,0x88,0x88,0xc0,0xd0,0x0e,
        0xf4,0x3f,0x23,0x2c,0x7e,0xf2,0xab,0x36,0x1c,0x00,0x00,0x00}, 0xa1b2c3d4};
    std::uint32_t lock_time = 12345;
    std::vector<ResolvedInput> inputs;
    std::vector<TransparentOutput> outputs{{10000,{0x76,0xa9,0x14,0x11}},
                                         {56000,{0x51,0x20,0x22,0x33}}};
    std::uint64_t fee = 666;
    FixtureContext() {
        ResolvedInput a{}, b{};
        for (unsigned i=0; i<32; ++i) { a.txid_wire[i]=32+i; b.txid_wire[i]=64+i; }
        a.output_index=3; a.sequence=0xfffffffd; a.amount_una=12345; a.script_pub_key={0x51,0xac};
        b.output_index=9; b.sequence=0xfffffffe; b.amount_una=54321; b.script_pub_key={0x00,0x14,0x77};
        inputs={a,b};
    }
    SigningContext Build() const { return SigningContext::Create(domain,lock_time,inputs,outputs,fee); }
};
template<class F> static void Invalid(F f) {
    bool rejected=false;
    try { f(); } catch (const std::invalid_argument&) { rejected=true; }
    Require(rejected);
}
// A block without private payments leaves the tree as it was. Reading it again
// must not calculate it again, and must never give another tree's answer.
static void RecentTreeTests() {
    std::vector<OrchardFrontier> trees{OrchardFrontier::Empty()};
    for (std::uint8_t i = 1; i <= 40; ++i) {
        Hash leaf{}; leaf[0] = i;
        trees.push_back(trees.back().Append(std::span(&leaf, 1)));
    }
    const auto same = [&](std::size_t i) {
        const auto read = OrchardFrontier::Decode(trees[i].Bytes());
        return read.Root() == trees[i].Root() && read.Size() == trees[i].Size() && read.Bytes() == trees[i].Bytes();
    };
    // What Append has written is calculated once more when it is first read,
    // and then not again for as long as it does not change.
    auto before = OrchardFrontier::Calculated();
    Require(same(40) && OrchardFrontier::Calculated() == before + 1);
    for (int i = 0; i < 1000; ++i) Require(same(40));
    Require(OrchardFrontier::Calculated() == before + 1);
    // A few trees in turn (several blocks and threads) stay known as well.
    for (int round = 0; round < 50; ++round) for (std::size_t i = 36; i <= 40; ++i) Require(same(i));
    Require(OrchardFrontier::Calculated() == before + 5);
    // More trees than are kept: calculated again, always the right one. Leaf 2
    // is the padding value, so trees 1 and 2 even have the same root.
    Require(trees[1].Root() == trees[2].Root() && trees[1].Bytes() != trees[2].Bytes());
    for (int round = 0; round < 3; ++round) for (std::size_t i = 0; i < trees.size(); ++i) Require(same(i));
    // One changed, missing or added byte is another tree or none at all, and a
    // refusal is not remembered as anything.
    Require(same(40));
    for (std::size_t at = 0; at < trees[40].Bytes().size(); ++at) {
        auto bytes = trees[40].Bytes(); bytes[at] ^= 1;
        for (int again = 0; again < 2; ++again)
            try {
                const auto read = OrchardFrontier::Decode(bytes);
                Require(read.Bytes() == bytes && read.Root() != trees[40].Root());
            } catch (const BackendError&) {}
    }
    for (const int change : {-1, 1}) {
        auto bytes = trees[40].Bytes(); bytes.resize(bytes.size() + change);
        for (int again = 0; again < 2; ++again) {
            bool refused = false;
            try { (void)OrchardFrontier::Decode(bytes); } catch (const BackendError&) { refused = true; }
            Require(refused);
        }
    }
    Require(same(40));
    // Several threads at once, on more trees than are kept.
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < 8; ++t) threads.emplace_back([&, t] {
        for (std::size_t i = 0; i < 400; ++i) if (!same((i * (t + 3) + t) % (i % 2 ? 6 : trees.size()))) ++wrong;
    });
    for (auto& thread : threads) thread.join();
    Require(wrong == 0);
    std::cout << "Orchard trees read again: same answer, calculated once\n";
}
// Reject-only draft-envelope regression; no chain, wallet or peer involved.
static void EnvelopeReviewTests(const std::string& base) {
    const auto bundle=Load(base+"/candidate-spend.bundle");
    EnvelopeInput in; in.txid_wire[0]=1;
    in.script_sig={0x51};
    Invalid([&]{ (void)TransactionEnvelope::Create(0,{in},{},0,bundle); });
    in.script_sig.clear();
    auto bare=TransactionEnvelope::Create(0,{in},{},0,bundle);
    // Decode must enforce the same rule, before copying the script bytes.
    auto scripted=bare.CanonicalBytes();
    scripted[59]=1; scripted.insert(scripted.begin()+63,0x51);
    auto set_u32=[](auto& bytes, std::size_t offset, std::uint32_t n) {
        for (unsigned i=0;i<4;++i) bytes[offset+i]=static_cast<std::uint8_t>(n>>(8*i));
    };
    set_u32(scripted,15,static_cast<std::uint32_t>(scripted.size()-19));
    Invalid([&]{ (void)TransactionEnvelope::DecodeExact(scripted); });
    Invalid([&]{ (void)TransactionEnvelope::DecodePrefix(scripted); });
    // Independently fixed host ceiling, not a boundary inferred from the implementation.
    constexpr std::size_t host_limit=100000;
    std::vector<TransparentOutput> padding;
    std::size_t left=host_limit-bare.CanonicalBytes().size();
    while (left>10012) { padding.push_back({0,std::vector<std::uint8_t>(10000)}); left-=10012; }
    Require(left>=12);
    padding.push_back({0,std::vector<std::uint8_t>(left-12)});
    const auto exact=TransactionEnvelope::Create(0,{in},padding,0,bundle);
    Require(exact.CanonicalBytes().size()==host_limit);
    Require(TransactionEnvelope::DecodeExact(exact.CanonicalBytes()).CanonicalBytes()==exact.CanonicalBytes());
    auto oversized=exact.CanonicalBytes();
    const auto script_end=oversized.size()-bundle.size()-17;
    const auto last_size=padding.back().script_pub_key.size();
    set_u32(oversized,script_end-last_size-4,static_cast<std::uint32_t>(last_size+1));
    oversized.insert(oversized.begin()+script_end,0);
    set_u32(oversized,15,static_cast<std::uint32_t>(oversized.size()-19));
    padding.back().script_pub_key.push_back(0);
    Invalid([&]{ (void)TransactionEnvelope::Create(0,{in},padding,0,bundle); });
    Invalid([&]{ (void)TransactionEnvelope::DecodeExact(oversized); });
    Invalid([&]{ (void)TransactionEnvelope::DecodePrefix(oversized); });
    std::cout << "Envelope scriptSig rejection and exact host byte ceiling passed\n";
}
static void EnvelopeTests(const std::string& base) {
    FixtureContext fixture;
    std::vector<EnvelopeInput> inputs;
    std::vector<PreviousOutput> coins;
    for (const auto& in:fixture.inputs) {
        inputs.push_back({in.txid_wire,in.output_index,in.sequence,{},{{0x12,0x34},{}}});
        coins.push_back({in.txid_wire,in.output_index,in.amount_una,in.script_pub_key});
    }
    const auto bundle=Load(base+"/candidate-spend.bundle");
    const auto digest_bytes=Load(base+"/candidate-spend.digest");
    const auto tx=TransactionEnvelope::Create(fixture.lock_time,inputs,fixture.outputs,fixture.fee,bundle);
    const auto digest=tx.SigningDigest(fixture.domain,coins);
    Require(std::equal(digest.begin(),digest.end(),digest_bytes.begin()));
    Require(tx.VerifyAuthorization(fixture.domain,coins).Orchard().SigningDigest()==digest);
    const auto wire=tx.CanonicalBytes();
    Require(wire==Load(base+"/candidate-envelope.bin"));
    const auto expected_txid=Load(base+"/candidate-envelope.txid");
    const auto expected_wtxid=Load(base+"/candidate-envelope.wtxid");
    const auto txid=tx.Txid(), wtxid=tx.Wtxid();
    const auto authorized=tx.VerifyAuthorization(fixture.domain,coins);
    Require(authorized.Txid()==txid && authorized.Wtxid()==wtxid && authorized.CanonicalBytes()==wire);
    Require(std::equal(txid.begin(),txid.end(),expected_txid.begin()));
    Require(std::equal(wtxid.begin(),wtxid.end(),expected_wtxid.begin()));
    auto parsed=TransactionEnvelope::DecodeExact(wire);
    Require(parsed.CanonicalBytes()==wire && parsed.Txid()==txid && parsed.Wtxid()==wtxid);
    Require(parsed.VerifyAuthorization(fixture.domain,coins).Orchard().SigningDigest()==digest);
    auto stream=wire; stream.insert(stream.end(),wire.begin(),wire.end());
    auto [first,used]=TransactionEnvelope::DecodePrefix(stream);
    auto [second,used2]=TransactionEnvelope::DecodePrefix(std::span(stream).subspan(used));
    Require(used==wire.size() && used2==wire.size() && first.Txid()==second.Txid());
    Invalid([&]{ (void)TransactionEnvelope::DecodeExact(stream); });
    for (std::size_t n=0;n<wire.size();++n)
        Invalid([&]{ (void)TransactionEnvelope::DecodeExact(std::span(wire).first(n)); });
    for (std::size_t i=0;i<15;++i) {
        auto bad=wire; bad[i]^=1;
        Invalid([&]{ (void)TransactionEnvelope::DecodeExact(bad); });
    }
    for (std::size_t offset:{std::size_t(15),std::size_t(19),std::size_t(59)}) {
        auto bad=wire; std::fill(bad.begin()+offset,bad.begin()+offset+4,0xff);
        Invalid([&]{ (void)TransactionEnvelope::DecodeExact(bad); });
    }
    auto padded=wire; padded.push_back(0);
    const auto padded_length=static_cast<std::uint32_t>(padded.size()-19);
    for (unsigned i=0;i<4;++i) padded[15+i]=static_cast<std::uint8_t>(padded_length>>(8*i));
    Invalid([&]{ (void)TransactionEnvelope::DecodeExact(padded); });
    const auto fee_marker_offset=wire.size()-4-bundle.size()-4-8-1;
    for (unsigned marker=0; marker<256; ++marker) {
        if (marker==1) continue;
        auto wrong_fee_marker=wire;
        wrong_fee_marker.at(fee_marker_offset)=static_cast<uint8_t>(marker);
        Invalid([&]{ (void)TransactionEnvelope::DecodeExact(wrong_fee_marker); });
    }
    auto absent_fee_marker=wire;
    absent_fee_marker.erase(absent_fee_marker.begin()+fee_marker_offset);
    const auto shortened_payload=static_cast<uint32_t>(absent_fee_marker.size()-19);
    for (unsigned i=0; i<4; ++i) absent_fee_marker[15+i]=static_cast<uint8_t>(shortened_payload>>(8*i));
    Invalid([&]{ (void)TransactionEnvelope::DecodeExact(absent_fee_marker); });
    // Zero is a present fee value, not a missing-marker fallback. Structural
    // decoding here does not assert authorization for this altered fixture.
    const auto zero_fee=TransactionEnvelope::Create(fixture.lock_time,inputs,fixture.outputs,0,bundle);
    Require(TransactionEnvelope::DecodeExact(zero_fee.CanonicalBytes()).ExplicitFee()==0);
    auto wrong_coins=coins; std::swap(wrong_coins[0],wrong_coins[1]);
    Invalid([&]{ (void)tx.VerifyAuthorization(fixture.domain,wrong_coins); });
    wrong_coins=coins; wrong_coins.pop_back();
    Invalid([&]{ (void)tx.VerifyAuthorization(fixture.domain,wrong_coins); });
    wrong_coins=coins; ++wrong_coins[0].amount_una; --wrong_coins[1].amount_una;
    bool rejected=false;
    try { (void)tx.VerifyAuthorization(fixture.domain,wrong_coins); }
    catch(const BackendError& e) { rejected=e.Status()==DINERO_ORCHARD_SPEND_SIGNATURE; }
    Require(rejected);
    // Transparent authorization is deliberately excluded from Orchard D, but
    // remains represented by transaction/witness identity and requires host validation.
    auto changed_inputs=inputs; changed_inputs[0].witness[0][0]^=1;
    auto witness_changed=TransactionEnvelope::Create(fixture.lock_time,changed_inputs,fixture.outputs,fixture.fee,bundle);
    Require(witness_changed.Txid()==txid && witness_changed.Wtxid()!=wtxid);
    Require(witness_changed.SigningDigest(fixture.domain,coins)==digest);
    changed_inputs=inputs; changed_inputs[0].script_sig={0x51};
    Invalid([&]{ (void)TransactionEnvelope::Create(fixture.lock_time,changed_inputs,fixture.outputs,fixture.fee,bundle); });
    auto proof_changed=bundle; proof_changed.at(54+884*2+4+30)^=1;
    auto proof_tx=TransactionEnvelope::Create(fixture.lock_time,inputs,fixture.outputs,fixture.fee,proof_changed);
    Require(proof_tx.Txid()!=txid && proof_tx.SigningDigest(fixture.domain,coins)==digest);
    rejected=false;
    try { (void)proof_tx.VerifyAuthorization(fixture.domain,coins); }
    catch(const BackendError& e) { rejected=e.Status()==DINERO_ORCHARD_PROOF; }
    Require(rejected);
    // Caller buffers are independent after construction.
    inputs[0].sequence=0; coins[0].amount_una=0;
    Require(tx.CanonicalBytes()==wire && tx.Txid()==txid);
    auto duplicate=tx.Inputs(); duplicate.push_back(duplicate[0]);
    Invalid([&]{ (void)TransactionEnvelope::Create(0,duplicate,{},0,bundle); });
    EnvelopeInput coinbase; coinbase.output_index=0xffffffff;
    Invalid([&]{ (void)TransactionEnvelope::Create(0,{coinbase},{},0,bundle); });
    auto coinbase_wire=wire;
    std::fill(coinbase_wire.begin()+23,coinbase_wire.begin()+55,0);
    std::fill(coinbase_wire.begin()+55,coinbase_wire.begin()+59,0xff);
    Invalid([&]{ (void)TransactionEnvelope::DecodeExact(coinbase_wire); });
    auto excess=tx.Inputs(); excess[0].witness.resize(101);
    Invalid([&]{ (void)TransactionEnvelope::Create(0,excess,{},0,bundle); });
    excess=tx.Inputs(); excess[0].script_sig.resize(10001);
    Invalid([&]{ (void)TransactionEnvelope::Create(0,excess,{},0,bundle); });
    Invalid([&]{ (void)TransactionEnvelope::Create(0,{},{{kMaxMoneyUna,{}}},1,bundle); });
    // Structural encodings only, not proof validity, for the zero-transparent
    // and one-sided flow shapes. Future builder tests must supply valid proofs.
    for (const auto& [ins,outs] : std::vector<std::pair<std::vector<EnvelopeInput>,std::vector<TransparentOutput>>>{
            {{},{}}, {tx.Inputs(),{}}, {{},tx.Outputs()}}) {
        auto shape=TransactionEnvelope::Create(0,ins,outs,0,bundle);
        Require(TransactionEnvelope::DecodeExact(shape.CanonicalBytes()).CanonicalBytes()==shape.CanonicalBytes());
    }
    std::cout << "Draft envelope framing, independent bytes/identities, stream consumption, bounds and transaction-bound authorization passed\n";
}
// Expected bytes are independently derived with the ZIP244 Python reference.
// Matching decoded commitments does not grant proof or spend authorization.
static void ReferenceCommitmentTests(const std::string& base) {
    for (const char* name : {"candidate-spend", "combined-shield", "combined-spend"}) {
        const std::string stem=base+"/"+name;
        const auto expected_effect=Load(stem+".effect");
        const auto expected_auth=Load(stem+".authorization");
        Require(expected_effect.size()==32 && expected_auth.size()==32);
        const auto parsed=ParsedBundle::Decode(Load(stem+".bundle"));
        const auto& facts=parsed.UnverifiedFacts();
        Require(std::equal(expected_effect.begin(),expected_effect.end(),facts.effect));
        Require(std::equal(expected_auth.begin(),expected_auth.end(),facts.authorization));
    }
    std::cout << "Independent effect and authorization commitment vectors passed (3 fixtures)\n";
}

int main(int argc, char** argv) {
    try {
        Require(argc == 2);
        Require(dinero_orchard_max_money_v1()==kMaxMoneyUna);
        Require(dinero_orchard_max_actions_v1()==kMaxActionsV1);
        const std::string base = argv[1];
        ReferenceCommitmentTests(base);
        EnvelopeReviewTests(base);
        EnvelopeTests(base);
        auto bytes = Load(base + "/candidate-spend.bundle");
        const auto digest_bytes = Load(base + "/candidate-spend.digest");
        Require(digest_bytes.size() == 32);
        Hash digest{};
        std::copy(digest_bytes.begin(), digest_bytes.end(), digest.begin());
        auto parsed = ParsedBundle::Decode(bytes);
        FixtureContext source;
        const auto context=source.Build();
        Require(context.RequiredValueBalance()==0);
        Require(parsed.UnverifiedFacts().action_count==2);
        // Compare with the separately produced signing-preimage fixture.
        Require(parsed.SigningDigest(context)==digest);
        // Caller mutation cannot change either owned snapshot.
        source.inputs[0].amount_una=0; source.outputs.clear(); source.domain.branch_id=0;
        std::fill(bytes.begin(), bytes.end(), 0);
        auto verified = [&] { auto temporary=parsed; return temporary.VerifyAuthorization(context); }();
        Require(verified.SigningDigest()==digest);
        Require(verified.Facts().action_count==2);
        unsigned mutation_checks=0;
        const auto reject_context=[&](const FixtureContext& f) {
            const auto changed=f.Build();
            Require(parsed.SigningDigest(changed)!=digest);
            bool rejected=false;
            try { (void)parsed.VerifyAuthorization(changed); }
            catch (const BackendError& e) { rejected=e.Status()==DINERO_ORCHARD_SPEND_SIGNATURE; }
            Require(rejected); ++mutation_checks;
        };
        { FixtureContext f; f.domain.network_code=1; reject_context(f); }
        { FixtureContext f; f.domain.genesis_wire[0]^=1; reject_context(f); }
        { FixtureContext f; ++f.domain.branch_id; reject_context(f); }
        { FixtureContext f; ++f.lock_time; reject_context(f); }
        { FixtureContext f; f.inputs[0].txid_wire[0]^=1; reject_context(f); }
        { FixtureContext f; ++f.inputs[0].output_index; reject_context(f); }
        { FixtureContext f; --f.inputs[0].sequence; reject_context(f); }
        { FixtureContext f; ++f.inputs[0].amount_una; --f.inputs[1].amount_una; reject_context(f); }
        { FixtureContext f; f.inputs[0].script_pub_key[0]^=1; reject_context(f); }
        { FixtureContext f; f.outputs[0].script_pub_key[0]^=1; reject_context(f); }
        { FixtureContext f; ++f.fee; --f.outputs[0].amount_una; reject_context(f); }
        { FixtureContext f; std::swap(f.inputs[0],f.inputs[1]); reject_context(f); }
        { FixtureContext f; std::swap(f.outputs[0],f.outputs[1]); reject_context(f); }
        // A changed synthetic encrypted payload must derive a different digest
        // from its own parsed effect and fail authorization. No stale D is supplied.
        auto changed_bytes=Load(base+"/candidate-spend.bundle");
        changed_bytes.at(54+160+10)^=1;
        auto changed_bundle=ParsedBundle::Decode(changed_bytes);
        Require(changed_bundle.SigningDigest(context)!=digest);
        bool rejected=false;
        try { (void)changed_bundle.VerifyAuthorization(context); }
        catch (const BackendError& e) { rejected=e.Status()==DINERO_ORCHARD_SPEND_SIGNATURE; }
        Require(rejected);
        { FixtureContext f; ++f.fee; rejected=false;
          try { (void)parsed.VerifyAuthorization(f.Build()); }
          catch (const BackendError& e) { rejected=e.Status()==DINERO_ORCHARD_BALANCE_MISMATCH; } Require(rejected); }
        // Each cryptographic stage must be enforced through the C++ path too.
        const auto original_bytes=Load(base+"/candidate-spend.bundle");
        for (const auto& [offset, status] : std::vector<std::pair<std::size_t,int>>{
                {54+820,DINERO_ORCHARD_SPEND_SIGNATURE},
                {original_bytes.size()-1,DINERO_ORCHARD_BINDING_SIGNATURE},
                {54+884*2+4+30,DINERO_ORCHARD_PROOF}}) {
            auto altered=original_bytes;
            altered.at(offset)^=1;
            auto candidate=ParsedBundle::Decode(altered);
            Require(candidate.SigningDigest(context)==digest);
            rejected=false;
            try { (void)candidate.VerifyAuthorization(context); }
            catch (const BackendError& e) { rejected=e.Status()==status; }
            Require(rejected);
        }
        // O14: omitted or incomplete domains must never select mainnet implicitly.
        Invalid([&]{ (void)SigningContext::Create({},0,{}, {},0); });
        { auto d=FixtureContext().domain; d.genesis_wire={};
          Invalid([&]{ (void)SigningContext::Create(d,0,{}, {},0); }); }
        { auto d=FixtureContext().domain; d.branch_id=0;
          Invalid([&]{ (void)SigningContext::Create(d,0,{}, {},0); }); }
        ResolvedInput ten{}; ten.amount_una=10;
        Require(SigningContext::Create(FixtureContext().domain,0,{ten},{},0).RequiredValueBalance()==-10);
        Require(SigningContext::Create(FixtureContext().domain,0,{},{{10,{}}},0).RequiredValueBalance()==10);
        Invalid([&]{ (void)SigningContext::Create(FixtureContext().domain,0,{ten,ten},{},0); });
        Invalid([&]{ (void)SigningContext::Create(FixtureContext().domain,0,{},{{kMaxMoneyUna,{}}},1); });
        Invalid([&]{ (void)SigningContext::Create(FixtureContext().domain,0,{}, {},kMaxMoneyUna+1); });
        Invalid([&]{ (void)SigningContext::Create({3,{},0},0,{}, {},0); });
        Invalid([&]{ (void)SigningContext::Create(FixtureContext().domain,0,{},{{0,std::vector<std::uint8_t>(10001)}},0); });
        Invalid([&]{ (void)SigningContext::Create(FixtureContext().domain,0,{},std::vector<TransparentOutput>(4097),0); });
        Invalid([&]{ (void)SigningContext::Create(FixtureContext().domain,0,{},
            std::vector<TransparentOutput>(105,{0,std::vector<std::uint8_t>(10000)}),0); });
        rejected=false;
        try { (void)ParsedBundle::Decode(bytes); } catch (const BackendError&) { rejected=true; }
        Require(rejected);
        // Canonical upstream frontier survives a storage round-trip; immutable
        // parents remain usable for rollback and competing branch construction.
        RecentTreeTests();
        const auto empty = OrchardFrontier::Empty();
        Require(empty.Size() == 0 && empty.Bytes().size() == 16);
        Hash cmx1{}, cmx2{}; cmx1[0]=1; cmx2[0]=3;
        const std::array<Hash,2> pair{cmx1,cmx2};
        const auto two = empty.Append(pair);
        const auto one = empty.Append(std::span(pair).first(1));
        const auto split = one.Append(std::span(pair).subspan(1));
        Require(two.Size() == 2 && two.Root() == split.Root() && two.Bytes() == split.Bytes());
        Require(empty.Size() == 0 && one.Size() == 1 && one.Root() != two.Root());
        // Orchard's uncommitted leaf is 2: appending it can leave the root
        // unchanged. Size and canonical frontier must be tracked too.
        Hash uncommitted{}; uncommitted[0]=2;
        const auto padded = one.Append(std::span(&uncommitted,1));
        Require(padded.Root() == one.Root() && padded.Size() == 2 && padded.Bytes() != one.Bytes());
        const auto reopened = OrchardFrontier::Decode(two.Bytes());
        Require(reopened.Bytes() == two.Bytes() && reopened.Root() == two.Root());
        Require(two.Append({}).Bytes() == two.Bytes());
        Hash invalid_cmx; invalid_cmx.fill(255);
        const std::array<Hash,2> partially_invalid{cmx1,invalid_cmx};
        rejected=false;
        try { (void)empty.Append(partially_invalid); } catch (const BackendError&) { rejected=true; }
        Require(rejected && empty.Size() == 0);
        auto trailing=two.Bytes(); trailing.push_back(0); rejected=false;
        try { (void)OrchardFrontier::Decode(trailing); } catch (const BackendError&) { rejected=true; }
        Require(rejected);
        DineroOrchardFrontier ffi{}; ffi.root[0]=99; ffi.leaf_count=123; ffi.encoded_length=77; ffi.encoded[0]=88;
        Require(dinero_orchard_frontier_append_v1(trailing.data(),trailing.size(),nullptr,0,&ffi) != 0);
        Require(ffi.root[0]==99 && ffi.leaf_count==123 && ffi.encoded_length==77 && ffi.encoded[0]==88);
        std::cout << "Orchard canonical frontier, immutable append and FFI failure checks passed\n";
        std::cout << "Orchard C++ ownership, independent digest, " << mutation_checks
                  << " context mutations, payload binding and monetary bounds passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
