#include "orchard_wallet.h"
#include "consensus/coin_type.h"
#include <openssl/crypto.h>
#include <cstddef>
#include <algorithm>
#include <cstring>

namespace dinero::orchard {
namespace {
void Check(int32_t status) { if(status!=DINERO_ORCHARD_OK)throw BackendError(status); }
struct CleanViewingBytes {
    FullViewingKeyBytes& bytes;
    ~CleanViewingBytes(){OPENSSL_cleanse(bytes.data(),bytes.size());}
};
static_assert(consensus::DINERO_COIN_TYPE==1448);
static_assert(sizeof(DineroOrchardAddressText)==100);
static_assert(offsetof(DineroOrchardAddressText,text)==4);
}
void WalletKeys::Deleter::operator()(DineroOrchardWalletKeys* handle)const noexcept {
    if(dinero_orchard_wallet_free_v1(handle)!=DINERO_ORCHARD_OK)std::terminate();
}
void WalletKeys::WipeKey::operator()(FullViewingKeyBytes* key)const noexcept {
    OPENSSL_cleanse(key->data(),key->size());delete key;
}
WalletKeys WalletKeys::FromSeed(std::span<const uint8_t> seed,uint32_t account) {
    if(dinero_orchard_wallet_coin_type_v1()!=consensus::DINERO_COIN_TYPE)
        throw BackendError(DINERO_ORCHARD_FORMAT);
    DineroOrchardWalletKeys* handle=nullptr;
    Check(dinero_orchard_wallet_keys_v1(seed.data(),seed.size(),account,&handle));
    WalletKeys keys(handle);
#ifdef DINERO_SHIELDED_REGTEST_FORK
    keys.dinero_.reset(new FullViewingKeyBytes{});
    Check(dinero_shielded_v2_viewing_key(seed.data(),seed.size(),account,keys.dinero_->data()));
#endif
    return keys;
}
FullViewingKeyBytes WalletKeys::ExportFullViewingKey()const {
    FullViewingKeyBytes bytes{};Check(dinero_orchard_wallet_fvk_v1(handle_.get(),bytes.data()));return bytes;
}
WalletReceiver WalletKeys::Receiver(WalletScope scope,const DiversifierIndex& index)const {
    auto fvk=ExportFullViewingKey();const CleanViewingBytes clean{fvk};
    return WalletReceiver::FromViewingKey(fvk,scope,index);
}
WalletReceiver WalletReceiver::FromViewingKey(const FullViewingKeyBytes& fvk,
    WalletScope scope,const DiversifierIndex& index) {
    std::array<uint8_t,43> raw{};
    Check(dinero_orchard_wallet_receiver_v1(fvk.data(),uint8_t(scope),index.data(),raw.data()));
    return WalletReceiver(raw);
}
WalletReceiver WalletReceiver::DecodeAddress(std::string_view text,WalletNetwork network) {
    std::array<uint8_t,43> raw{};
#ifdef DINERO_SHIELDED_REGTEST_FORK
    // Bech32 separates the human-readable part at the last "1".
    std::string prefix(text.substr(0,std::min(text.rfind('1'),std::size_t{8})));
    for(auto& c:prefix)if(c>='A'&&c<='Z')c=static_cast<char>(c-'A'+'a');
    if(prefix=="dinsh"||prefix=="tdinsh"||prefix=="rdinsh"){
        Check(dinero_shielded_v2_receiver_decode(reinterpret_cast<const uint8_t*>(text.data()),text.size(),uint8_t(network),raw.data()));
        return WalletReceiver(raw,true);
    }
#endif
    Check(dinero_orchard_address_decode_v1(reinterpret_cast<const uint8_t*>(text.data()),text.size(),uint8_t(network),raw.data()));
    return WalletReceiver(raw);
}
std::string WalletReceiver::EncodeAddress(WalletNetwork network)const {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(dinero_){
        std::array<char,91> encoded{};Check(dinero_shielded_v2_receiver_encode(raw_.data(),uint8_t(network),encoded.data()));
        return encoded.data();
    }
#endif
    DineroOrchardAddressText text{};Check(dinero_orchard_address_encode_v1(raw_.data(),uint8_t(network),&text));
    if(text.length>90)throw BackendError(DINERO_ORCHARD_FORMAT);
    return {reinterpret_cast<const char*>(text.text),text.length};
}
static_assert(sizeof(DineroOrchardViewingKeyText)==196);
static_assert(offsetof(DineroOrchardViewingKeyText,text)==4);
std::string EncodeViewingKey(const FullViewingKeyBytes& fvk,WalletNetwork network) {
    DineroOrchardViewingKeyText text{};Check(dinero_orchard_viewing_key_encode_v1(fvk.data(),uint8_t(network),&text));
    if(text.length>sizeof(text.text))throw BackendError(DINERO_ORCHARD_FORMAT);
    return {reinterpret_cast<const char*>(text.text),text.length};
}
FullViewingKeyBytes DecodeViewingKey(std::string_view text,WalletNetwork network) {
    FullViewingKeyBytes fvk{};
    Check(dinero_orchard_viewing_key_decode_v1(reinterpret_cast<const uint8_t*>(text.data()),text.size(),uint8_t(network),fvk.data()));
    return fvk;
}

static_assert(sizeof(DineroOrchardNoteFacts)==632);
static_assert(offsetof(DineroOrchardNoteFacts,memo)==115);
static_assert(sizeof(DineroOrchardWitnessFacts)==1104);
static_assert(offsetof(DineroOrchardWitnessFacts,path)==80);
static_assert(sizeof(DineroOrchardSpendInput)==1040);
static_assert(offsetof(DineroOrchardSpendInput,note)==1032);
void WalletNote::Deleter::operator()(DineroOrchardNote* handle)const noexcept {
    if(dinero_orchard_note_free_v1(handle)!=DINERO_ORCHARD_OK)std::terminate();
}
WalletNote::WalletNote(DineroOrchardNote* handle):handle_(handle) {Check(dinero_orchard_note_facts_v1(handle,&facts_));}
WalletNote::~WalletNote(){OPENSSL_cleanse(&facts_,sizeof(facts_));}
std::optional<WalletNote> WalletNote::Receive(const VerifiedAuthorization& authorization,
    const FullViewingKeyBytes& fvk,WalletScope scope,uint32_t index) {
    DineroOrchardNote* handle=nullptr;
    Check(dinero_orchard_receive_note_v1(authorization.handle_.get(),fvk.data(),uint8_t(scope),index,&handle));
    if(!handle)return std::nullopt;
    return WalletNote(handle);
}
void WalletWitness::Deleter::operator()(DineroOrchardWitness* handle)const noexcept {
    if(dinero_orchard_witness_free_v1(handle)!=DINERO_ORCHARD_OK)std::terminate();
}
WalletWitness::WalletWitness(DineroOrchardWitness* handle):handle_(handle) {Check(dinero_orchard_witness_facts_v1(handle,&facts_));}
WalletWitness WalletWitness::ForAppendedLeaf(const OrchardFrontier& parent,std::span<const Hash> commitments,size_t index) {
    DineroOrchardWitness* handle=nullptr;
    Check(dinero_orchard_witness_create_v1(parent.Bytes().data(),parent.Bytes().size(),
        commitments.empty()?nullptr:commitments[0].data(),commitments.size(),index,&handle));
    return WalletWitness(handle);
}
WalletWitness WalletWitness::Append(std::span<const Hash> commitments,const Hash& parent,const Hash& next)const {
    DineroOrchardWitness* handle=nullptr;
    Check(dinero_orchard_witness_append_v1(handle_.get(),commitments.empty()?nullptr:commitments[0].data(),
        commitments.size(),parent.data(),next.data(),&handle));return WalletWitness(handle);
}
static_assert(sizeof(DineroOrchardStoredWitness)==4100);
std::vector<uint8_t> WalletWitness::Encode()const {
    DineroOrchardStoredWitness result{};Check(dinero_orchard_witness_encode_v1(handle_.get(),&result));
    if(result.length>DINERO_ORCHARD_V1_MAX_WITNESS_BYTES)throw BackendError(DINERO_ORCHARD_FORMAT);
    return {result.bytes,result.bytes+result.length};
}
WalletWitness WalletWitness::Decode(std::span<const uint8_t> bytes,const Hash& commitment,const Hash& root,uint64_t count) {
    DineroOrchardWitness* handle=nullptr;
    Check(dinero_orchard_witness_decode_v1(bytes.data(),bytes.size(),commitment.data(),root.data(),count,&handle));
    return WalletWitness(handle);
}
namespace {
std::vector<DineroOrchardPayment> Payments(std::span<const WalletPayment> payments) {
    if(payments.size()>kMaxActionsV1)throw BackendError(DINERO_ORCHARD_LIMIT);
    std::vector<DineroOrchardPayment> wire(payments.size());
    for(size_t i=0;i<payments.size();++i) {
        // An Orchard note to a Dinero receiver could never be spent.
        if(payments[i].recipient.IsDinero())throw BackendError(DINERO_ORCHARD_FORMAT);
        wire[i].amount=payments[i].amount_una;
        std::copy(payments[i].recipient.Raw().begin(),payments[i].recipient.Raw().end(),wire[i].recipient);
        std::copy(payments[i].memo.begin(),payments[i].memo.end(),wire[i].memo);
    }
    return wire;
}
}
static_assert(sizeof(DineroOrchardPayment)==568);
static_assert(offsetof(DineroOrchardPayment,recipient)==8);
static_assert(offsetof(DineroOrchardPayment,memo)==51);
static_assert(sizeof(DineroOrchardBuiltBundle)==65540);
void WalletBundlePlan::Deleter::operator()(DineroOrchardWalletPlan* handle)const noexcept {
    if(dinero_orchard_wallet_plan_free_v1(handle)!=DINERO_ORCHARD_OK)std::terminate();
}
WalletBundlePlan::WalletBundlePlan(DineroOrchardWalletPlan* handle):handle_(handle) {
    Check(dinero_orchard_wallet_plan_facts_v1(handle_.get(),&facts_));
}
static_assert(sizeof(dinero_shielded_v2_effects)==816);
static_assert(sizeof(dinero_shielded_v2_funding_facts)==856);
static_assert(sizeof(dinero_shielded_v2_coin)==64);
static_assert(sizeof(dinero_shielded_v2_funding_context)==120);
static_assert(sizeof(dinero_shielded_v2_funding_payment)==568);
static_assert(offsetof(dinero_shielded_v2_funding_payment,memo)==51);
void WalletBundlePlan::DineroDeleter::operator()([[maybe_unused]] dinero_shielded_v2_plan* plan)const noexcept {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(dinero_shielded_v2_funding_free(plan)!=DINERO_ORCHARD_OK)std::terminate();
#endif
}
WalletBundlePlan::WalletBundlePlan(DineroPlan plan):dinero_(std::move(plan)) {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    dinero_shielded_v2_funding_facts facts{};Check(dinero_shielded_v2_funding_plan_facts(dinero_.get(),&facts));
    facts_=FundingFacts(facts);
#endif
}
const FullViewingKeyBytes& WalletBundlePlan::DineroKey(const WalletKeys& keys) {
    if(!keys.dinero_)throw BackendError(DINERO_ORCHARD_FORMAT);
    return *keys.dinero_;
}
Hash WalletBundlePlan::Message(const SigningContext& context)const {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(dinero_){
        dinero_shielded_v2_funding_facts facts{};Check(dinero_shielded_v2_funding_plan_facts(dinero_.get(),&facts));
        std::vector<dinero_shielded_v2_coin> coins;const auto funding=context.Funding(coins);
        Hash digest{};Check(dinero_shielded_v2_funding_digest(&funding,&facts,digest.data()));
        return digest;
    }
#endif
    return context.Digest(facts_);
}
WalletBundlePlan WalletBundlePlan::PrepareShield(const WalletKeys& keys,std::span<const WalletPayment> payments) {
    if(payments.empty()||payments.size()>kMaxActionsV1)throw BackendError(DINERO_ORCHARD_LIMIT);
#ifdef DINERO_SHIELDED_REGTEST_FORK
    // Payments() below refuses a mixture.
    if(std::all_of(payments.begin(),payments.end(),[](const auto& payment){return payment.recipient.IsDinero();})) {
        std::vector<dinero_shielded_v2_funding_payment> wire(payments.size());
        for(size_t i=0;i<payments.size();++i) {
            wire[i].amount=payments[i].amount_una;
            std::copy(payments[i].recipient.Raw().begin(),payments[i].recipient.Raw().end(),wire[i].receiver);
            std::copy(payments[i].memo.begin(),payments[i].memo.end(),wire[i].memo);
        }
        dinero_shielded_v2_plan* plan=nullptr;
        Check(dinero_shielded_v2_funding_plan(DineroKey(keys).data(),wire.data(),wire.size(),&plan));
        return WalletBundlePlan(DineroPlan(plan));
    }
#endif
    const auto wire=Payments(payments);
    DineroOrchardWalletPlan* handle=nullptr;
    Check(dinero_orchard_prepare_shield_v1(keys.handle_.get(),wire.data(),wire.size(),&handle));
    return WalletBundlePlan(handle);
}
WalletBundlePlan WalletBundlePlan::PrepareSpend(const WalletKeys& keys,std::span<const WalletSpendInput> inputs,
    const Hash& anchor,std::span<const WalletPayment> payments) {
    if(inputs.empty()||inputs.size()>kMaxActionsV1)throw BackendError(DINERO_ORCHARD_LIMIT);
    const auto outputs=Payments(payments);std::vector<DineroOrchardSpendInput> wire(inputs.size());
    for(size_t i=0;i<inputs.size();++i) {
        const auto& witness=inputs[i].witness.Facts();const auto& note=inputs[i].note;
        if(!std::equal(anchor.begin(),anchor.end(),witness.root)||
           !std::equal(std::begin(note.Facts().commitment),std::end(note.Facts().commitment),witness.commitment))
            throw BackendError(DINERO_ORCHARD_FORMAT);
        wire[i].position=witness.position;
        std::memcpy(wire[i].path,witness.path,sizeof(witness.path));wire[i].note=note.handle_.get();
    }
    DineroOrchardWalletPlan* handle=nullptr;
    Check(dinero_orchard_prepare_spend_v1(keys.handle_.get(),wire.data(),wire.size(),anchor.data(),
        outputs.data(),outputs.size(),&handle));return WalletBundlePlan(handle);
}
WalletStateBytes WalletBundlePlan::ExportRecovery() const {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(dinero_){
        dinero_shielded_v2_capsule capsule{};
        const auto status=dinero_shielded_v2_funding_capsule(dinero_.get(),&capsule);
        WalletStateBytes saved(std::span<const uint8_t>(capsule.bytes,std::min<size_t>(capsule.len,sizeof(capsule.bytes))));
        OPENSSL_cleanse(&capsule,sizeof(capsule));
        Check(status);return saved;
    }
#endif
    size_t length=0;
    Check(dinero_orchard_wallet_plan_recovery_size_v1(handle_.get(),&length));
    if(length==0||length>kMaxRecoveryBytes)throw BackendError(DINERO_ORCHARD_LIMIT);
    WalletStateBytes bytes(length);
    Check(dinero_orchard_wallet_plan_export_recovery_v1(handle_.get(),bytes.bytes_.data(),length));
    return bytes;
}
WalletBundlePlan WalletBundlePlan::Restore(const WalletKeys& keys,const WalletStateBytes& bytes) {
    if(bytes.Bytes().empty()||bytes.Bytes().size()>kMaxRecoveryBytes)throw BackendError(DINERO_ORCHARD_LIMIT);
#ifdef DINERO_SHIELDED_REGTEST_FORK
    constexpr std::string_view dinero="DNOPLN03";
    if(bytes.Bytes().size()>=dinero.size()&&std::equal(dinero.begin(),dinero.end(),bytes.Bytes().begin())) {
        dinero_shielded_v2_plan* plan=nullptr;
        Check(dinero_shielded_v2_funding_restore(DineroKey(keys).data(),bytes.Bytes().data(),bytes.Bytes().size(),&plan));
        return WalletBundlePlan(DineroPlan(plan));
    }
#endif
    DineroOrchardWalletPlan* handle=nullptr;
    Check(dinero_orchard_wallet_plan_restore_v1(keys.handle_.get(),bytes.Bytes().data(),bytes.Bytes().size(),&handle));
    return WalletBundlePlan(handle);
}
WalletProvingIntent WalletBundlePlan::Intent(const SigningContext& context)const {
    if(!handle_&&!dinero_)throw BackendError(DINERO_ORCHARD_FORMAT);
    std::vector<Hash> nullifiers;
    for(uint32_t i=0;i<facts_.action_count;++i){Hash h;std::copy(std::begin(facts_.nullifiers[i]),std::end(facts_.nullifiers[i]),h.begin());nullifiers.push_back(h);}
    return WalletProvingIntent(context.domain_,Message(context),context.inputs_,std::move(nullifiers));
}
ProvedWalletBundle WalletBundlePlan::Prove(const SigningContext& context)&& {
#ifdef DINERO_SHIELDED_REGTEST_FORK
    if(dinero_){
        const auto message=Message(context);const auto plan=std::move(dinero_);
        std::vector<dinero_shielded_v2_coin> coins;const auto funding=context.Funding(coins);
        auto bundle=std::make_unique<dinero_shielded_v2_bundle>();
        // Rust checks the plan's effect, the proof and every signature before it returns.
        Check(dinero_shielded_v2_funding_prove(plan.get(),&funding,bundle.get()));
        if(bundle->len>sizeof(bundle->bytes))throw BackendError(DINERO_ORCHARD_FORMAT);
        return ProvedWalletBundle({bundle->bytes,bundle->bytes+bundle->len},VerifiedAuthorization(nullptr,facts_,message));
    }
#endif
    auto consumed=std::move(handle_);
    if(!consumed)throw BackendError(DINERO_ORCHARD_FORMAT);
    const auto digest=context.Digest(facts_);
    auto result=std::make_unique<DineroOrchardBuiltBundle>();
    Check(dinero_orchard_prove_wallet_bundle_v1(consumed.get(),digest.data(),facts_.effect,
        context.RequiredValueBalance(),result.get()));
    if(result->length>DINERO_ORCHARD_V1_MAX_BUNDLE_BYTES)throw BackendError(DINERO_ORCHARD_FORMAT);
    std::vector<uint8_t> bytes(result->bytes,result->bytes+result->length);
    const auto parsed=ParsedBundle::Decode(bytes);
    auto expected=facts_;
    const auto& actual=parsed.UnverifiedFacts();
    std::copy(std::begin(actual.authorization),std::end(actual.authorization),expected.authorization);
    // ABI has no padding (also asserted by backend.cpp); compare every field,
    // including all unused zero slots, before allowing authorization to escape.
    static_assert(sizeof(DineroOrchardFacts)==624);
    if(std::memcmp(&expected,&actual,sizeof(expected))!=0)throw BackendError(DINERO_ORCHARD_FORMAT);
    return ProvedWalletBundle(std::move(bytes),parsed.VerifyAuthorization(context));
}
} // namespace dinero::orchard
