#include "wallet/orchard_ownership_inventory.h"
#include "wallet/orchard_account_catalog.h"
#include "wallet/orchard_account_delivery.h"
#include "wallet/orchard_held_coins.h"
#include "consensus/dinero_shielded_profile.h"
#include "daemon/runtime_replay_cancellation.h"
#include "wallet/authenticated_shield_inputs.h"
#include <ctime>
#ifdef DINERO_SHIELDED_POOL
#include "wallet/dinero_private_wallet.h"
#endif
#include "wallet/orchard_proof_jobs.h"
#include "wallet/runtime_account_replay.h"
#include "wallet/orchard_operation_archive.h"
#include <algorithm>
#include <cmath>
#include <atomic>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include "wallet/wallet_manager.h"
#include "wallet/wallet_transaction_signer.h"
#include "util/hex.h"
#include <sqlite3.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <stdexcept>
#include <type_traits>
#include "crypto/hash.h"
#include "crypto/tagged_hash.h"
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>
namespace dinero::wallet {
namespace {
void Check(bool v) { if(!v) throw std::runtime_error("Orchard account delivery ownership or state mismatch"); }
void CheckShieldSourcePosition(const RuntimeAccountReplay& view){
    const auto head=view.Head();
    if(head.sequence){Check(!head.digest.IsNull());return;}
    // Only the private selected-service factory can supply this genuine empty
    // parent view. This permits SHIELD preparation, not an unscanned spend or a
    // postactivation recovery bypass. The service must still recapture its
    // actual selected coin owner and empty namespace before a durable writer.
    const auto facts=view.Profile();const auto origin=view.Point({}).checkpoint;
    Check(head.digest.IsNull()&&facts.activation_height>0&&facts.activation_height!=UINT32_MAX&&
        uint64_t(origin.height)+1==facts.activation_height&&!origin.block_hash.IsNull()&&origin.tree_size==0);
}
void CheckRequest(bool value, OrchardRequestError::Code code) {
    if(!value) throw OrchardRequestError(code);
}
void CheckRoomForOperation(const OrchardAccountState& account) {
    if(account.Operations().Entries().size()>=OrchardOperationQueue::kMaxPending)throw OrchardTooManyPending();
}
OrchardAccountDelivery::FinishedOperation Finished(const OrchardArchiveReader::Archived& archived) {
    const auto& entry=archived.record.operation.Entries().at(archived.id);
    return {archived.id,archived.record.observation,entry.shield_request.has_value(),entry.spend_request.has_value(),
        OrchardOperationQueue::SavedPlanVersion(entry)};
}
// The operations that a connected block made the account let go of. Only
// OrchardAccountState::AdvanceScan drops entries there.
std::vector<OrchardAccountDelivery::ExpiredOperation> Expired(const OrchardAccountState& before,const OrchardAccountState& after);
OrchardAccountDelivery::ExpiredOperation ExpiredRow(const orchard::Hash&,const OrchardOperationQueue::Entry&);
void RecordExpiredInTransaction(sqlite3* db,uint32_t account,const std::vector<OrchardAccountDelivery::ExpiredOperation>&);
// An archived old-format payment whose block was undone and that no block before
// the switch took. No later block can take it, so it does not come back once
// the switch is deep enough, and its coins stay free.
bool MissedSwitch(const OrchardAccountState& account,uint8_t network,
        const OrchardOperationQueue::Entry& entry,uint32_t fork,const OrchardWalletRestoreLookups& lookups,
        const std::function<StatusOr<uint256>(uint32_t)>& selected){
    if(!consensus::DineroOldFormatReleased(network,account.Scan().Checkpoint().height)||
       !OrchardOperationQueue::IsOldFormat(entry))return false;
    const uint32_t last=consensus::DineroShieldedHeight(network)-1;
    if(fork>=last)return true;
    // This is asked with every block, and the fork can be far below. The block
    // hash stands for the whole branch, so one search of a branch is enough.
    const auto branch=selected(last);
    if(!branch.ok())throw consensus::OrchardStateLookupError(branch.status());
    static std::mutex mutex;static std::set<std::pair<orchard::Hash,uint256>> searched;
    const auto key=std::pair(entry.message,*branch);
    {std::lock_guard<std::mutex> lock(mutex);if(searched.contains(key))return true;}
    if(account.FindOnBranch(entry,fork,last,lookups,selected))return false;
    std::lock_guard<std::mutex> lock(mutex);
    if(searched.size()>=1024)searched.clear();
    searched.insert(key);return true;
}
// An archived payment whose block was undone and that has since lost a coin or a
// note to another one, so long ago that it would be dropped with the next block.
bool LostForGood(const OrchardAccountState& account,const OrchardOperationQueue::Entry& entry,
        uint32_t fork,const OrchardWalletRestoreLookups& lookups,const std::function<StatusOr<uint256>(uint32_t)>& selected){
    const auto tip=account.Scan().Checkpoint().height;
    if(tip<fork||tip-fork<OrchardAccountState::kLostDepth)return false;
    const uint32_t last=tip-OrchardAccountState::kLostDepth+1;
    // This is asked with every block, and the fork can be far below. What was
    // read of a branch stays true while its last block is on the chain.
    struct Searched {uint32_t fork,height;uint256 hash;bool lost;};
    static std::mutex mutex;static std::map<orchard::Hash,Searched> searched;
    const auto at=[&](uint32_t height){
        const auto hash=selected(height);
        if(!hash.ok())throw consensus::OrchardStateLookupError(hash.status());
        return *hash;
    };
    std::optional<Searched> before;
    {std::lock_guard<std::mutex> lock(mutex);if(const auto found=searched.find(entry.message);found!=searched.end())before=found->second;}
    if(before&&(before->fork!=fork||before->height>last||at(before->height)!=before->hash))before.reset();
    if(before&&before->lost)return true;
    const auto seen=account.FindOnBranch(entry,before?before->height:fork,last,lookups,selected);
    const bool lost=seen&&seen->outcome==OrchardAccountState::OperationOutcome::Conflicted;
    const uint32_t height=lost?seen->height:seen?seen->height-1:last;
    std::lock_guard<std::mutex> lock(mutex);
    if(searched.size()>=1024)searched.clear();
    searched.insert_or_assign(entry.message,Searched{fork,height,at(height),lost});return lost;
}
// Reading a catalog walks through every old state of an account, only to prove
// each one and to find the state before it. An old state never changes, so once
// it was restored in full from exactly these bytes, at exactly this place in the
// chain, it is not restored again. Holds digests only; process memory only.
class CheckedStates {
public:
    static CheckedStates& Instance(){static CheckedStates states;return states;}
    static orchard::Hash Key(const orchard::WalletStorageIdentity& owner,const OrchardAccountDelivery::Profile& p,
            const orchard::FullViewingKeyBytes& viewing,const uint256& origin,const storage::OrchardStoredState& at,
            const orchard::LoadedWalletState& saved,bool recovery=false){
        // A recovery also requires its states to hold no operations.
        std::vector<uint8_t> facts{'D','N','O','W','S','C','0',uint8_t(recovery?'2':'1')};
        const auto put=[&](const auto& bytes){facts.insert(facts.end(),bytes.begin(),bytes.end());};
        const auto num=[&](uint64_t value){for(int i=0;i<8;++i)facts.push_back(uint8_t(value>>(8*i)));};
        num(uint64_t(owner.network));put(owner.genesis);put(owner.wallet_id);num(owner.account);
        num(p.domain.network_code);put(p.domain.genesis_wire);num(p.domain.branch_id);num(p.activation);num(p.account);
        put(origin);num(at.height);put(at.block_hash);put(at.anchor);num(at.pool_balance);num(at.tree_size);
        num(at.frontier.size());put(at.frontier);num(saved.revision);num(saved.state.Bytes().size());
        const std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),EVP_MD_CTX_free);
        orchard::Hash key{};unsigned int length=0;
        Check(hash&&EVP_DigestInit_ex(hash.get(),EVP_sha256(),nullptr)==1&&
            EVP_DigestUpdate(hash.get(),facts.data(),facts.size())==1&&
            EVP_DigestUpdate(hash.get(),viewing.data(),viewing.size())==1&&
            EVP_DigestUpdate(hash.get(),saved.state.Bytes().data(),saved.state.Bytes().size())==1&&
            EVP_DigestFinal_ex(hash.get(),key.data(),&length)==1&&length==key.size());
        return key;
    }
    // The revision of the state before it, if this one was restored before.
    std::optional<uint64_t> Parent(const orchard::Hash& key){
        std::lock_guard<std::mutex> lock(mutex_);const auto found=parents_.find(key);
        return found==parents_.end()?std::nullopt:std::optional(found->second);
    }
    void Remember(const orchard::Hash& key,uint64_t parent){
        std::lock_guard<std::mutex> lock(mutex_);
        if(!parents_.emplace(key,parent).second)return;
        order_.push_back(key);
        if(order_.size()>OrchardOwnershipInventory::kMaxRows){parents_.erase(order_.front());order_.pop_front();}
    }
    void Clear(){std::lock_guard<std::mutex> lock(mutex_);parents_.clear();order_.clear();}
private:
    std::mutex mutex_;
    std::map<orchard::Hash,uint64_t> parents_;
    std::deque<orchard::Hash> order_;
};
bool DineroPoolOpen(const RuntimeAccountReplay& view) {
    return consensus::DineroShieldedActive(view.Profile().domain.network_code,view.Point(view.Head()).checkpoint.height+1);
}
// The address decides the format of a new request, and the next block accepts
// only one: the old one before the switch, the Dinero one from it on. A request
// of the other format would set funds aside for a transaction that cannot be
// mined. Retries and cancellations of earlier requests do not come here.
void CheckPrivateRecipients(const RuntimeAccountReplay& view,std::span<const orchard::WalletPayment> payments) {
    using Kind=OrchardSwitchRefusal::Kind;
    const bool open=DineroPoolOpen(view);
    for(const auto& payment:payments)if(payment.recipient.IsDinero()!=open)
        throw OrchardSwitchRefusal(open?Kind::OldAddress:Kind::NewAddress,
            view.Profile().domain.network_code,consensus::DineroShieldedHeight(view.Profile().domain.network_code));
}
// A payment from old notes. They are only moved into the Dinero pool now.
void CheckOldSpendOpen(const RuntimeAccountReplay& view,std::span<const orchard::WalletPayment> payments) {
    CheckPrivateRecipients(view,payments);
    if(DineroPoolOpen(view))
        throw OrchardSwitchRefusal(OrchardSwitchRefusal::Kind::OldCoins,
            view.Profile().domain.network_code,consensus::DineroShieldedHeight(view.Profile().domain.network_code));
}
void Exec(sqlite3* db,const char* sql) { Check(sqlite3_exec(db,sql,nullptr,nullptr,nullptr)==SQLITE_OK); }
struct Transaction {
    sqlite3* db;bool complete=false;
    explicit Transaction(sqlite3* p):db(p){Check(db&&sqlite3_get_autocommit(db));Exec(db,"BEGIN IMMEDIATE");}
    ~Transaction(){if(!complete&&sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr)!=SQLITE_OK&&!sqlite3_get_autocommit(db))std::terminate();}
    void Commit(){Exec(db,"COMMIT");complete=true;}
};
orchard::WalletStorageIdentity Identity(const std::string& id,const OrchardAccountDelivery::Profile& p){
    Check(id.size()==71&&id.substr(0,7)=="DNWI01:"&&p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
    orchard::Hash hash{};
    const auto digit=[](char c)->uint8_t {if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;throw std::runtime_error("Orchard account wallet identity malformed");};
    for(size_t i=0;i<hash.size();++i)hash[i]=(digit(id[7+2*i])<<4)|digit(id[8+2*i]);
    return {static_cast<orchard::WalletNetwork>(p.domain.network_code),p.domain.genesis_wire,hash,p.account};
}
// Issuance cannot use EnsureDeliveryIdentity: absent historical ownership
// must refuse without enrollment, including under a caller-owned transaction.
orchard::WalletStorageIdentity ExistingIdentity(sqlite3* db,const OrchardAccountDelivery::Profile& p,bool require_retained=true){
    Check(db&&!sqlite3_get_autocommit(db));
    // A transparent-only legacy wallet may have a real delivery ID but no
    // Orchard account authority. Its marker must never become a usable
    // Orchard identity through a direct C++ replay/issuance caller.
    {
        struct Statement {sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);}} column;
        Check(sqlite3_prepare_v2(db,
            "SELECT 1 FROM pragma_table_info('wallet_meta') WHERE name='runtime_legacy_transparent_state_v1'",
            -1,&column.p,nullptr)==SQLITE_OK);
        const int rc=sqlite3_step(column.p);
        Check(rc==SQLITE_DONE); // Any present marker column is a refusal.
    }
    struct Statement { sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);} } q;
    Check(sqlite3_prepare_v2(db,"SELECT runtime_delivery_id FROM wallet_meta WHERE id=1",-1,&q.p,nullptr)==SQLITE_OK);
    Check(sqlite3_step(q.p)==SQLITE_ROW&&sqlite3_column_type(q.p,0)==SQLITE_BLOB&&sqlite3_column_bytes(q.p,0)==32);
    const auto* bytes=static_cast<const uint8_t*>(sqlite3_column_blob(q.p,0));Check(bytes);
    orchard::Hash id{};std::copy_n(bytes,32,id.begin());
    Check(std::any_of(id.begin(),id.end(),[](auto byte){return byte!=0;})&&sqlite3_step(q.p)==SQLITE_DONE);
    if(require_retained){
    Statement retained;
    Check(sqlite3_prepare_v2(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name='orchard_wallet_retained'",-1,&retained.p,nullptr)==SQLITE_OK);
    Check(sqlite3_step(retained.p)==SQLITE_ROW&&sqlite3_step(retained.p)==SQLITE_DONE);
    }
    return {static_cast<orchard::WalletNetwork>(p.domain.network_code),p.domain.genesis_wire,id,p.account};
}
// Digest is an exact request equality binding inside authenticated storage,
// not an authorization supplied by callers. No secret or randomized plan input
// is regenerated from it. Explicit widths/counts distinguish all field splits.
orchard::Hash SpendRequestCommitment(const orchard::WalletStorageIdentity& identity,
        const OrchardAccountDelivery::Profile& p,const orchard::Hash& id,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee){
    Check(payments.size()<=DINERO_ORCHARD_V1_MAX_ACTIONS&&outputs.size()<=1024);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    Check(context&&EVP_DigestInit_ex(context.get(),EVP_sha256(),nullptr)==1);
    const auto raw=[&](std::span<const uint8_t> bytes){Check(EVP_DigestUpdate(context.get(),bytes.data(),bytes.size())==1);};
    const auto number=[&](uint64_t value,size_t width){std::array<uint8_t,8> bytes{};for(size_t i=0;i<width;++i)bytes[i]=value>>(8*i);raw(std::span<const uint8_t>(bytes).first(width));};
    constexpr std::array<uint8_t,8> domain{'D','N','O','R','S','Q','0','1'};raw(domain);
    number(static_cast<uint8_t>(identity.network),1);raw(identity.genesis);raw(identity.wallet_id);
    number(identity.account,4);number(p.domain.branch_id,4);number(p.activation,4);raw(id);
    number(0,4); // Fixed locktime for this pure Orchard-input host API.
    number(payments.size(),4);
    for(const auto& payment:payments){number(payment.amount_una,8);raw(payment.recipient.Raw());raw(payment.memo);}
    number(outputs.size(),4);
    for(const auto& output:outputs){
        Check(!output.script_pub_key.empty()&&output.script_pub_key.size()<=10000);
        number(output.amount_una,8);number(output.script_pub_key.size(),4);raw(output.script_pub_key);
    }
    number(fee,8);orchard::Hash result{};unsigned size=0;
    Check(EVP_DigestFinal_ex(context.get(),result.data(),&size)==1&&size==result.size()&&result!=orchard::Hash{});
    return result;
}
// Shielding adds exact ordered transparent inputs to the authenticated request
// commitment. The distinct domain cannot collide with the pure Orchard spend
// request protocol. This binds intent, not unspentness or permission to retry.
orchard::Hash ShieldRequestCommitment(const orchard::WalletStorageIdentity& identity,
        const OrchardAccountDelivery::Profile& p,const orchard::Hash& id,
        std::span<const orchard::ResolvedInput> inputs,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee){
    Check(!inputs.empty()&&inputs.size()<=1024&&!payments.empty());
    const auto recipients=SpendRequestCommitment(identity,p,id,payments,outputs,fee);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    Check(context&&EVP_DigestInit_ex(context.get(),EVP_sha256(),nullptr)==1);
    const auto raw=[&](std::span<const uint8_t> bytes){Check(EVP_DigestUpdate(context.get(),bytes.data(),bytes.size())==1);};
    const auto number=[&](uint64_t value,size_t width){std::array<uint8_t,8> bytes{};
        for(size_t i=0;i<width;++i)bytes[i]=value>>(8*i);raw(std::span<const uint8_t>(bytes).first(width));};
    constexpr std::array<uint8_t,8> domain{'D','N','O','R','S','H','0','1'};raw(domain);raw(recipients);number(inputs.size(),4);
    for(const auto& input:inputs){
        Check(input.sequence==UINT32_MAX&&input.amount_una>0&&input.amount_una<=orchard::kMaxMoneyUna&&
              !input.script_pub_key.empty()&&input.script_pub_key.size()<=10000);
        raw(input.txid_wire);number(input.output_index,4);number(input.sequence,4);
        number(input.amount_una,8);number(input.script_pub_key.size(),4);raw(input.script_pub_key);
    }
    orchard::Hash result{};unsigned size=0;
    Check(EVP_DigestFinal_ex(context.get(),result.data(),&size)==1&&size==result.size()&&result!=orchard::Hash{});
    return result;
}
std::vector<orchard::WalletPayment> StoredShieldPayments(
        const OrchardOperationQueue::ShieldRequest& request,orchard::WalletNetwork network){
    std::vector<orchard::WalletPayment> payments;payments.reserve(request.payments.size());
    for(const auto& payment:request.payments)
        payments.push_back({payment.amount_una,orchard::WalletReceiver::DecodeAddress(payment.address,network),payment.memo});
    return payments;
}
OrchardOperationQueue::ShieldRequest StoreShieldRequest(
        orchard::WalletNetwork network,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee){
    OrchardOperationQueue::ShieldRequest request{{},{outputs.begin(),outputs.end()},fee};
    request.payments.reserve(payments.size());
    for(const auto& payment:payments)
        request.payments.push_back({payment.amount_una,payment.recipient.EncodeAddress(network),payment.memo});
    return request;
}
void ValidateBoundRequests(const OrchardOperationQueue& operations,
        const orchard::WalletStorageIdentity& identity,const OrchardAccountDelivery::Profile& profile){
    for(const auto& [id,entry]:operations.Entries()) {
        if(entry.shield_request) {
            const auto& request=*entry.shield_request;
            const auto payments=StoredShieldPayments(request,identity.network);
            Check(entry.request_commitment==ShieldRequestCommitment(identity,profile,id,
                entry.inputs,payments,request.outputs,request.fee_una));
        }
        if(entry.spend_request) {
            const auto& request=*entry.spend_request;
            const auto payments=StoredShieldPayments(request,identity.network);
            Check(entry.request_commitment==SpendRequestCommitment(identity,profile,id,
                payments,request.outputs,request.fee_una));
        }
    }
}
// Retention includes revisions outside the linked undo chain. Their sealed
// request details still belong to the original account, including records
// whose storage wallet ID is derived for an operation archive. Validate every
// captured queue before any caller can return a catalog or authorize effects.
void ValidateCatalogRequests(const OrchardOwnershipInventory::Account& account){
    const auto& entry=account.entry;
    const OrchardAccountDelivery::Profile profile{
        {entry.network,entry.genesis,entry.branch},entry.activation,entry.account};
    const auto validate=[&](const OrchardOperationQueue& queue){
        ValidateBoundRequests(queue,account.identity,profile);
    };
    validate(account.current.metadata.Operations());
    for(const auto& archived:account.current.archive)validate(archived.record.operation);
    for(const auto& retained:account.retained_accounts)validate(retained.metadata.Operations());
    for(const auto& retained:account.retained_archives)validate(retained.record.operation);
}
// This helper is reachable only after the request and exact owned proof have
// been authenticated by SignShieldProofForReplay. It uses the Orchard profile
// digest, never the ordinary transaction signer or a caller-supplied hash.
std::vector<std::vector<uint8_t>> SignShieldInput(const SigningKey& key,const orchard::Hash& digest){
    Check(key.secret.size()==32);
    std::unique_ptr<secp256k1_context,decltype(&secp256k1_context_destroy)> context(
        secp256k1_context_create(SECP256K1_CONTEXT_SIGN|SECP256K1_CONTEXT_VERIFY),secp256k1_context_destroy);
    Check(bool(context));
    if(key.script.size()==34&&key.script[0]==0x51&&key.script[1]==0x20){
        Check(key.policy==SigningKeyPolicy::TaprootCanonical||key.policy==SigningKeyPolicy::TaprootHistoricalImport);
        struct Pair{secp256k1_keypair value{};~Pair(){OPENSSL_cleanse(&value,sizeof(value));}} pair;
        Check(secp256k1_keypair_create(context.get(),&pair.value,key.secret.data())==1);
        secp256k1_xonly_pubkey internal{},output{};
        std::array<uint8_t,33> bytes{};std::array<uint8_t,32> tweak{},public_bytes{};
        Check(secp256k1_keypair_xonly_pub(context.get(),&internal,nullptr,&pair.value)==1&&
              secp256k1_xonly_pubkey_serialize(context.get(),bytes.data(),&internal)==1);
        if(key.policy==SigningKeyPolicy::TaprootCanonical)crypto::TaggedHash("TapTweak",bytes.data(),32,tweak.data());
        else Check(::SHA256(bytes.data(),bytes.size(),tweak.data())!=nullptr);
        // The historical policy keeps its exact old tweak. Keypair APIs own
        // even-Y normalization; no tweaked scalar is exported or cached.
        Check(secp256k1_keypair_xonly_tweak_add(context.get(),&pair.value,tweak.data())==1&&
              secp256k1_keypair_xonly_pub(context.get(),&output,nullptr,&pair.value)==1&&
              secp256k1_xonly_pubkey_serialize(context.get(),public_bytes.data(),&output)==1&&
              std::equal(public_bytes.begin(),public_bytes.end(),key.script.begin()+2));
        struct Aux{std::array<uint8_t,32> value{};~Aux(){OPENSSL_cleanse(value.data(),value.size());}} aux;
        std::vector<uint8_t> signature(64);
        Check(RAND_bytes(aux.value.data(),int(aux.value.size()))==1&&
              secp256k1_schnorrsig_sign32(context.get(),signature.data(),digest.data(),&pair.value,aux.value.data())==1&&
              secp256k1_schnorrsig_verify(context.get(),signature.data(),digest.data(),digest.size(),&output)==1);
        return {std::move(signature)};
    }
    Check(key.policy==SigningKeyPolicy::Untweaked&&key.script.size()==22&&key.script[0]==0&&key.script[1]==20);
    secp256k1_pubkey public_key{};std::vector<uint8_t> public_bytes(33);size_t size=public_bytes.size();
    Check(secp256k1_ec_pubkey_create(context.get(),&public_key,key.secret.data())==1&&
          secp256k1_ec_pubkey_serialize(context.get(),public_bytes.data(),&size,&public_key,SECP256K1_EC_COMPRESSED)==1&&size==33);
    const auto hash=din::crypto::HASH160(public_bytes);Check(std::equal(hash.begin(),hash.end(),key.script.begin()+2));
    secp256k1_ecdsa_signature signature{};std::vector<uint8_t> der(72);size=der.size();
    Check(secp256k1_ecdsa_sign(context.get(),&signature,digest.data(),key.secret.data(),nullptr,nullptr)==1&&
          secp256k1_ecdsa_signature_normalize(context.get(),nullptr,&signature)==0&&
          secp256k1_ecdsa_verify(context.get(),&signature,digest.data(),&public_key)==1&&
          secp256k1_ecdsa_signature_serialize_der(context.get(),der.data(),&size,&signature)==1);
    der.resize(size);der.push_back(1);return {std::move(der),std::move(public_bytes)};
}
void CheckShieldSnapshot(const consensus::OrchardCoinSnapshot& snapshot,
        std::span<const orchard::ResolvedInput> requested){
    const auto& envelope=snapshot.Transaction();
    Check(!requested.empty()&&envelope.LockTime()==0&&envelope.Inputs().size()==requested.size()&&
          snapshot.Coins().size()==requested.size());
    for(size_t i=0;i<requested.size();++i){const auto& input=envelope.Inputs()[i];const auto& coin=snapshot.Coins()[i];const auto& request=requested[i];
        Check(input.txid_wire==request.txid_wire&&input.output_index==request.output_index&&
              input.sequence==UINT32_MAX&&request.sequence==UINT32_MAX&&input.script_sig.empty()&&
              coin.value.GetUna()==request.amount_una&&coin.scriptPubKey==request.script_pub_key&&
              !coin.is_confidential&&coin.commitment.empty());
    }
}
void RequireShieldFullSync(sqlite3* db){
    Check(db&&sqlite3_get_autocommit(db));Exec(db,"PRAGMA synchronous=FULL");
    struct Statement{sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);}} q;
    Check(sqlite3_prepare_v2(db,"PRAGMA synchronous",-1,&q.p,nullptr)==SQLITE_OK);
    Check(sqlite3_step(q.p)==SQLITE_ROW&&sqlite3_column_type(q.p,0)==SQLITE_INTEGER&&
          sqlite3_column_int64(q.p,0)==2&&sqlite3_step(q.p)==SQLITE_DONE);
}
} // namespace
struct OrchardAccountDelivery::Owner {
    static WalletManager::DatabaseLease::ShieldHistory ShieldHistory(const OrchardOperationQueue::Entry& entry) {
        Check(entry.phase==OrchardOperationQueue::Phase::Ready&&entry.shield_request&&entry.shield_ready_time&&
              *entry.shield_ready_time>0&&*entry.shield_ready_time<=uint64_t(INT64_MAX));
        const auto& request=*entry.shield_request;Check(!request.payments.empty());uint64_t debit=request.fee_una;
        for(const auto& payment:request.payments){Check(payment.amount_una<=orchard::kMaxMoneyUna-debit);debit+=payment.amount_una;}
        const auto wire=orchard::TransactionEnvelope::DecodeExact(entry.transaction).Txid();uint256 id;
        std::copy(wire.begin(),wire.end(),id.begin());
        return {id.GetHex(),request.payments.size()==1?request.payments.front().address:std::string(),debit,static_cast<int64_t>(*entry.shield_ready_time)};
    }
    void ValidateShieldHistories(const OrchardOperationQueue& queue) {
        for(const auto& [id,entry]:queue.Entries())if(entry.shield_ready_time)
            lease->ValidateShieldHistoryInTransaction(*seed,ShieldHistory(entry));
    }
    struct ViewingKey {
        orchard::FullViewingKeyBytes bytes;
        explicit ViewingKey(const orchard::WalletKeys& keys):bytes(keys.ExportFullViewingKey()){}
        ~ViewingKey(){OPENSSL_cleanse(bytes.data(),bytes.size());}
    };
    std::unique_ptr<WalletManager::DatabaseLease> lease;
    std::unique_ptr<WalletManager::RecoverySeed> seed;
    std::optional<OrchardAccountCatalog::Snapshot> catalog;
    orchard::WalletStorageIdentity identity;
    orchard::WalletKeys keys;
    ViewingKey fvk;
    orchard::WalletSnapshotStore store;
    Owner(WalletManager& wallet,uint64_t session,const OrchardAccountDelivery::Profile& p,bool existing_only=false,bool creating=false)
        :lease(wallet.AcquireDatabaseLease()),seed(),identity(Bind(session,p,existing_only,creating)),
         keys(orchard::WalletKeys::FromSeed(seed->Bytes(),p.account)),fvk(keys),
         store(lease->Database(),identity,seed->Bytes()){}
    orchard::WalletStorageIdentity Bind(uint64_t session,const OrchardAccountDelivery::Profile& p,bool existing_only,bool creating){
        Check(lease->Session()==session&&lease->Database());
        lease->RequireOrchardWalletReady();
        Check(p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
        // Refuse missing/locked keys before identity initialization can write.
        seed=lease->CopyRecoverySeed(session);
        if(creating){
            Check(!sqlite3_get_autocommit(lease->Database()));
            catalog=OrchardAccountCatalog::Read(lease->Database(),seed->Bytes());
            Check(catalog&&catalog->Covers({p.account,static_cast<uint8_t>(p.domain.network_code),p.domain.genesis_wire,p.domain.branch_id,p.activation})&&catalog->accounts.size()<OrchardAccountCatalog::kMaxAccounts);
            Check(std::none_of(catalog->accounts.begin(),catalog->accounts.end(),[&](const auto& e){return e.account==p.account;}));
            const auto identity=ExistingIdentity(lease->Database(),p,!catalog->accounts.empty());
            // Only the authenticated genuinely empty catalog may initialize
            // absent schema. A recorded owner never permits missing schema repair.
            if(catalog->accounts.empty()){
                struct Statement {sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);}} table,rows;
                Check(sqlite3_prepare_v2(lease->Database(),"SELECT 1 FROM sqlite_master WHERE type='table' AND name='orchard_wallet_retained'",-1,&table.p,nullptr)==SQLITE_OK);
                const int rc=sqlite3_step(table.p);
                if(rc==SQLITE_ROW){
                    Check(sqlite3_step(table.p)==SQLITE_DONE);
                    Check(sqlite3_prepare_v2(lease->Database(),"SELECT 1 FROM orchard_wallet_retained",-1,&rows.p,nullptr)==SQLITE_OK);
                    Check(sqlite3_step(rows.p)==SQLITE_DONE);
                }else Check(rc==SQLITE_DONE);
                orchard::WalletSnapshotStore::InitializeSchemaUnderTransaction(lease->Database());
            }
            return identity;
        }

        return existing_only?ExistingIdentity(lease->Database(),p):Identity(lease->EnsureDeliveryIdentity(),p);
    }
    // Own only authenticated plaintext and the derived viewing key. Neither
    // the seed pin, SQLite connection nor wallet lease escapes the capture.
    // A caller's outer lease is still its responsibility; existing composite
    // writers must be migrated before replay may lazily verify proofs there.
    struct ExistingRead {};
    // The outer caller lease and transaction already exist. A read may not
    // enroll a missing persistent identity or initialize absent schema.
    Owner(WalletManager& wallet,uint64_t session,const Profile& p,ExistingRead)
        :lease(wallet.AcquireDatabaseLease()),seed(),identity(BindExistingRead(session,p)),
         keys(orchard::WalletKeys::FromSeed(seed->Bytes(),p.account)),fvk(keys),
         store(lease->Database(),identity,seed->Bytes()){}
    orchard::WalletStorageIdentity BindExistingRead(uint64_t session,const Profile& p){
        Check(lease->Session()==session&&lease->Database()&&!sqlite3_get_autocommit(lease->Database()));
        lease->RequireOrchardWalletReady();
        Check(p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
        seed=lease->CopyRecoverySeed(session);
        // Read() historically accepts snapshots predating retained history.
        // Do not add a retained-table requirement to this scoped account read.
        return ExistingIdentity(lease->Database(),p,false);
    }
    struct CapturedRead {
        orchard::LoadedWalletState saved;
        orchard::WalletStorageIdentity identity;
        std::shared_ptr<const void> instance;
        orchard::FullViewingKeyBytes viewing;
        CapturedRead(orchard::LoadedWalletState value,
                orchard::WalletStorageIdentity id,std::shared_ptr<const void> token,
                const orchard::FullViewingKeyBytes& key)
            :saved(std::move(value)),identity(id),instance(std::move(token)),viewing(key){}
        ~CapturedRead(){OPENSSL_cleanse(viewing.data(),viewing.size());}
        CapturedRead(const CapturedRead&)=delete;
        CapturedRead& operator=(const CapturedRead&)=delete;
        OrchardAccountDelivery::Applied Restore(const Profile& p,const RestorePoint& point) const {
            auto account=OrchardAccountState::Restore(saved.state,p.domain,viewing,p.activation,
                point.checkpoint,point.lookups);
            Check(account.ParentSnapshotRevision()<saved.revision);
            ValidateBoundRequests(account.Operations(),identity,p);
            return {saved.revision,std::move(account)};
        }
    };
    std::unique_ptr<CapturedRead> CaptureRead(const Profile& p){
        auto saved=store.Read();Check(saved.has_value());
        const auto metadata=OrchardAccountMetadata::Read(saved->state,p.domain,fvk.bytes,p.activation);
        Check(metadata.ParentSnapshotRevision()<saved->revision);
        ValidateBoundRequests(metadata.Operations(),identity,p);
        ValidateShieldHistories(metadata.Operations());
        return std::make_unique<CapturedRead>(std::move(*saved),identity,lease->InstanceToken(),fvk.bytes);
    }
    void RecheckRead(const CapturedRead& captured,const Applied& restored){
        Check(lease->InstanceToken()==captured.instance&&identity.network==captured.identity.network&&
              identity.genesis==captured.identity.genesis&&identity.wallet_id==captured.identity.wallet_id&&
              identity.account==captured.identity.account&&
              CRYPTO_memcmp(fvk.bytes.data(),captured.viewing.data(),fvk.bytes.size())==0);
        const auto current=store.Read();Check(current&&current->revision==captured.saved.revision&&
            restored.revision==captured.saved.revision);
        const auto expected=captured.saved.state.Bytes(),actual=current->state.Bytes();
        Check(expected.size()==actual.size()&&
              CRYPTO_memcmp(expected.data(),actual.data(),expected.size())==0);
        // Ordinary Ready history is a separate owner. Authenticate it again
        // before returning a result prepared outside this wallet transaction.
        ValidateShieldHistories(restored.account.Operations());
    }
    OrchardAccountDelivery::Applied Restore(const OrchardAccountDelivery::Profile& p,
            const OrchardAccountDelivery::RestorePoint& point){
        auto saved=store.Read();Check(saved.has_value());
        auto account=OrchardAccountState::Restore(saved->state,p.domain,fvk.bytes,p.activation,point.checkpoint,point.lookups);
        Check(account.ParentSnapshotRevision()<saved->revision);
        ValidateBoundRequests(account.Operations(),identity,p);
        ValidateShieldHistories(account.Operations());
        return {saved->revision,std::move(account)};
    }
    OrchardAccountDelivery::Applied RestoreReplay(const OrchardAccountDelivery::Profile& p,const RuntimeAccountReplay& view){
        const auto context=view.Profile();
        Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
            context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
        const auto saved=store.Read();Check(saved.has_value());
        const auto receipt=OrchardAccountState::ReadDeliveryMetadata(saved->state,p.domain,fvk.bytes,p.activation,view.Point({}).checkpoint.block_hash);
        // A zero receipt is usable only if the FULL encrypted scan restores
        // at the checked activation origin. It is not an applied cursor.
        auto result=Restore(p,view.Point({receipt.sequence,receipt.digest}));Check(result.revision==saved->revision);return result;
    }
    OrchardAccountDelivery::Applied Reconcile(OrchardAccountDelivery::Applied current,
            const OrchardAccountDelivery::Profile& p,const RuntimeAccountReplay& view){
        const auto receipt=current.account.Delivery();
        const auto selected=view.SelectedHashes({receipt.sequence,receipt.digest});
        const auto origin=view.Point({}).checkpoint.height;
        OrchardOperationArchive archive(lease->Database(),identity,p.domain,seed->Bytes());
        auto cursor=archive.Begin(current.account);
        while(cursor.Remaining()){
            const auto page=archive.List(cursor,64);Check(!page.entries.empty());
            for(const auto& located:page.entries){
                const auto record=archive.Read(located.Id());
                // Fully restored pending entries already own their reservations
                // and may carry a newer observation. Never replace their bytes.
                if(current.account.Operations().Entries().contains(located.Id()))continue;
                if(record.observation.height<=origin)continue; // This view cannot replace it.
                if(record.observation.height<=current.account.Scan().Checkpoint().height){
                    const auto hash=selected(record.observation.height);
                    if(!hash.ok())throw consensus::OrchardStateLookupError(hash.status());
                    Check(!hash->IsNull());
                    if(*hash==record.observation.block_hash)continue;
                }
                // It comes back when there is room. Until then its coins are free.
                if(current.account.Operations().Entries().size()>=OrchardOperationQueue::kMaxPending)continue;
                // A legacy owner may already have scanned the replacement
                // branch without this operation present. Reacquire reservations
                // AND replay real bodies from the actual fork before commit.
                const RuntimeOutboxCursor position{receipt.sequence,receipt.digest};
                const auto fork=view.ForkHeight(position,record.observation.block_hash,record.observation.height);
                const auto& entry=record.operation.Entries().at(located.Id());
                if(MissedSwitch(current.account,p.domain.network_code,entry,fork,view.Point(position).lookups,selected)||
                   LostForGood(current.account,entry,fork,view.Point(position).lookups,selected))continue;
                auto staged=archive.StageReactivate(current.revision,current.account,located,selected);
                current={staged.revision,std::move(staged.account)};
                auto observed=current.account.ObserveReactivatedOperation(located.Id(),fork,view.Point(position).lookups,selected);
                if(observed.Observations()!=current.account.Observations())
                    current=Replace(current.revision,std::move(observed));
            }
            cursor=page.next;
        }
        return current;
    }
    OrchardAccountDelivery::Applied Undo(const OrchardAccountDelivery::Profile& p,
            const OrchardAccountDelivery::Applied& current,const RuntimeOutboxEvent& event,
            const OrchardBlockCandidate& block,const OrchardAccountDelivery::RestorePoint& parent){
        const auto parent_revision=current.account.ParentSnapshotRevision();
        if(!parent_revision)throw std::runtime_error(OrchardAccountDelivery::kRewindBeyondWindow);
        Check(parent_revision<current.revision);
        auto retained=store.ReadRetained(parent_revision);
        auto prior=OrchardAccountState::Restore(retained.state,p.domain,fvk.bytes,p.activation,parent.checkpoint,parent.lookups);
        Check(prior.ParentSnapshotRevision()<parent_revision);
        return Replace(current.revision,current.account.RewindDelivery(event,block,prior)
            .WithParentSnapshotRevision(prior.ParentSnapshotRevision()));
    }
    // The end of the disconnects that begin with this event.
    static RuntimeOutboxCursor EndOfRewind(const RuntimeAccountReplay& view,uint64_t sequence){
        auto last=view.Event(sequence)->cursor;
        while(last.sequence<view.Head().sequence){
            const auto next=view.Event(last.sequence+1);
            if(next->direction!=RuntimeBlockDirection::Disconnect)break;
            last=next->cursor;
        }
        return last;
    }
    // Whether this record has the place at which the account stands. Without a
    // delivered block that is the block the record begins with.
    static bool InRecord(const RuntimeAccountReplay& view,const orchard::WalletStateBytes& state,
            const OrchardAccountDelivery::Profile& p,const ViewingKey& viewing){
        const auto receipt=OrchardAccountState::ReadDeliveryMetadata(state,p.domain,viewing.bytes,p.activation,{});
        if(receipt.sequence)return view.Holds({receipt.sequence,receipt.digest});
        const auto origin=view.Point({}).checkpoint;
        return OrchardAccountState::ReadScanLocator(state,p.domain,viewing.bytes,p.activation)==
            std::pair(origin.height,origin.block_hash);
    }
    // The account at a place of the record, scanned from its first private
    // block along the chain that is selected there. Nothing if a block on the
    // way is older than the pool.
    static std::optional<OrchardAccountState> Rescan(const orchard::WalletStateBytes& from,const RuntimeAccountReplay& view,
            RuntimeOutboxCursor to,const OrchardAccountDelivery::Profile& p,const ViewingKey& viewing){
        const auto origin=view.Point({}).checkpoint;
        const auto blocks=view.BranchAbove(to,origin.block_hash,origin.height);
        if(!blocks)return std::nullopt;
        auto state=OrchardAccountState::RestoreForRescan(from,p.domain,viewing.bytes,p.activation,
            view.ActivationOrigin().checkpoint.block_hash);
        for(uint32_t height=p.activation;height<=view.ActivationPrefixHeight();++height){
            RuntimeReplayCancellationScope::ThrowIfCancelled();
            const auto step=view.PrefixStep(height);
            state=state.AdvanceScan(step.context,*step.block,*step.state,*step.authorizations);
        }
        Check(state.Scan().Checkpoint()==origin);
        return Along(std::move(state),view,*blocks,to);
    }
    static OrchardAccountState Along(OrchardAccountState state,const RuntimeAccountReplay& view,
            const std::vector<uint64_t>& blocks,RuntimeOutboxCursor to){
        for(const auto sequence:blocks){
            RuntimeReplayCancellationScope::ThrowIfCancelled();
            const auto event=view.Event(sequence);
            state=state.AdvanceScan(event->context,*view.Block(sequence),*view.State(sequence),*view.Authorizations(sequence));
        }
        return state.WithDelivery({to.sequence,to.digest});
    }
    // The account at a later place of the record, scanned along the chain that
    // is selected there. An account whose own tip is not on that chain starts
    // again at the beginning of the record. Signed operations, the archive and
    // issued addresses stay; what the chain did with operations is observed
    // anew. Nothing if a block on the way is older than the pool.
    static std::optional<OrchardAccountState> Follow(const OrchardAccountState& from,const RuntimeAccountReplay& view,
            RuntimeOutboxCursor to,const OrchardAccountDelivery::Profile& p,const ViewingKey& viewing){
        const auto blocks=view.BranchAbove(to,from.Scan().Checkpoint().block_hash,from.Scan().Checkpoint().height);
        return blocks?std::optional(Along(from,view,*blocks,to)):Rescan(from.Encode(),view,to,p,viewing);
    }
    static inline std::atomic<uint64_t> captures{0},old_states_restored{0};
    // Own authenticated bytes for the entire declared catalog. No seed,
    // SQLite connection or wallet lease survives capture. Restoring scans is
    // deliberately separate from acquiring and checking these owners.
    struct CapturedCatalog {
        struct ArchiveBytes {
            orchard::WalletStorageIdentity identity;
            bool retained;
            orchard::LoadedWalletState saved;
        };
        struct AccountBytes {
            ViewingKey viewing;
            orchard::LoadedWalletState current;
            std::vector<orchard::LoadedWalletState> retained;
            std::vector<ArchiveBytes> archives;
            AccountBytes(const orchard::WalletKeys& keys,orchard::LoadedWalletState saved)
                :viewing(keys),current(std::move(saved)){}
        };
        OrchardOwnershipInventory::Snapshot ownership;
        std::shared_ptr<const void> instance;
        std::vector<std::unique_ptr<AccountBytes>> bytes;
        CapturedCatalog(OrchardOwnershipInventory::Snapshot snapshot,std::shared_ptr<const void> token)
            :ownership(std::move(snapshot)),instance(std::move(token)){}
        CapturedCatalog(const CapturedCatalog&)=delete;
        CapturedCatalog& operator=(const CapturedCatalog&)=delete;
        static bool Equal(const orchard::WalletStateBytes& a,const orchard::WalletStateBytes& b){
            return a.Bytes().size()==b.Bytes().size()&&
                (a.Bytes().empty()||CRYPTO_memcmp(a.Bytes().data(),b.Bytes().data(),a.Bytes().size())==0);
        }
        static bool SameIdentity(const orchard::WalletStorageIdentity& a,const orchard::WalletStorageIdentity& b){
            return a.network==b.network&&a.genesis==b.genesis&&a.wallet_id==b.wallet_id&&a.account==b.account;
        }
        static void Unchanged(bool value){
            if(!value)throw OrchardAccountDelivery::CatalogChanged();
        }
        static void SameState(const orchard::LoadedWalletState& a,const orchard::LoadedWalletState& b){
            Unchanged(a.revision==b.revision&&Equal(a.state,b.state));
        }
        void Recheck(const CapturedCatalog& fresh) const {
            Check(instance==fresh.instance&&ownership.wallet_id==fresh.ownership.wallet_id);
            Unchanged(ownership.catalog==fresh.ownership.catalog&&ownership.current_rows==fresh.ownership.current_rows&&
                ownership.retained_rows==fresh.ownership.retained_rows&&bytes.size()==fresh.bytes.size());
            for(size_t i=0;i<bytes.size();++i){
                const auto& a=*bytes[i];const auto& b=*fresh.bytes[i];
                Check(SameIdentity(ownership.accounts[i].identity,fresh.ownership.accounts[i].identity)&&
                    CRYPTO_memcmp(a.viewing.bytes.data(),b.viewing.bytes.data(),a.viewing.bytes.size())==0);
                SameState(a.current,b.current);
                Unchanged(a.retained.size()==b.retained.size()&&a.archives.size()==b.archives.size());
                for(size_t j=0;j<a.retained.size();++j)SameState(a.retained[j],b.retained[j]);
                for(size_t j=0;j<a.archives.size();++j){
                    Check(a.archives[j].retained==b.archives[j].retained&&
                        SameIdentity(a.archives[j].identity,b.archives[j].identity));
                    SameState(a.archives[j].saved,b.archives[j].saved);
                }
            }
        }
        CatalogEnrolled Restore(const std::function<RestorePoint(RuntimeOutboxCursor)>& points) const {
            // Every retained revision of an account restores with the same
            // viewing key; prove it once per call, not once per revision.
            const ValidatedViewingKeyScope viewing_once;
            const auto origin=points({}).checkpoint.block_hash;
            CatalogEnrolled result{ownership.catalog,{}};
            result.accounts.reserve(bytes.size());
            size_t predecessors=0;
            for(size_t i=0;i<bytes.size();++i){
                const auto& captured=ownership.accounts[i];const auto& payload=*bytes[i];
                const auto& entry=captured.entry;
                const Profile profile{{entry.network,entry.genesis,entry.branch},entry.activation,entry.account};
                const auto point_of=[&](const orchard::LoadedWalletState& saved){
                    RuntimeReplayCancellationScope::ThrowIfCancelled();
                    const auto receipt=OrchardAccountState::ReadDeliveryMetadata(saved.state,profile.domain,
                        payload.viewing.bytes,profile.activation,origin);
                    return points({receipt.sequence,receipt.digest});
                };
                const auto restore=[&](const orchard::LoadedWalletState& saved,const RestorePoint& point){
                    auto state=OrchardAccountState::Restore(saved.state,profile.domain,payload.viewing.bytes,
                        profile.activation,point.checkpoint,point.lookups);
                    Check(state.ParentSnapshotRevision()<saved.revision);
                    ValidateBoundRequests(state.Operations(),captured.identity,profile);
                    return state;
                };
                auto current=restore(payload.current,point_of(payload.current));
                // Preserve the exact current-owner check formerly performed
                // by OrchardOperationArchive::Begin under the transaction.
                Check(Equal(payload.current.state,current.Encode())&&
                    current.Archive()==captured.current.metadata.Archive()&&
                    current.Delivery()==captured.current.metadata.Delivery()&&
                    current.ParentSnapshotRevision()==captured.current.metadata.ParentSnapshotRevision());
                std::map<uint64_t,const orchard::LoadedWalletState*> retained;
                for(const auto& saved:payload.retained)Check(retained.emplace(saved.revision,&saved).second);
                auto revision=current.ParentSnapshotRevision();auto upper=payload.current.revision;
                while(revision){
                    Check(++predecessors<=65536&&revision<upper);
                    const auto found=retained.find(revision);Check(found!=retained.end());
                    const auto point=point_of(*found->second);
                    const auto key=CheckedStates::Key(captured.identity,profile,payload.viewing.bytes,origin,point.checkpoint,*found->second);
                    auto parent=CheckedStates::Instance().Parent(key);
                    if(!parent){
                        parent=restore(*found->second,point).ParentSnapshotRevision();
                        old_states_restored.fetch_add(1,std::memory_order_relaxed);
                        CheckedStates::Instance().Remember(key,*parent);
                    }
                    upper=revision;revision=*parent;
                }
                std::vector<std::pair<orchard::Hash,uint64_t>> archives;
                std::vector<OrchardAccountDelivery::FinishedOperation> finished;
                for(const auto& record:captured.current.archive){
                    archives.emplace_back(record.identity.wallet_id,record.record.revision);
                    finished.push_back(Finished(record));
                }
                result.accounts.push_back({entry.account,{payload.current.revision,std::move(current)},std::move(archives),std::move(finished)});
            }
            return result;
        }
    };
    static std::unique_ptr<CapturedCatalog> CaptureCatalog(WalletManager& wallet,uint64_t session,const Profile& profile){
        captures.fetch_add(1,std::memory_order_relaxed);
        const ValidatedViewingKeyScope viewing_once; // one proof per key per capture
        auto lease=wallet.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&!sqlite3_get_autocommit(lease->Database()));
        auto seed=lease->CopyRecoverySeed(session);
        auto result=std::make_unique<CapturedCatalog>(
            OrchardOwnershipInventory::Read(lease->Database(),seed->Bytes()),lease->InstanceToken());
        if(result->ownership.catalog.recovered&&profile.account!=0)
            throw std::runtime_error("This wallet was restored from its words, which brings back private account 0 only. "
                "Other private accounts need the wallet file they were created in.");
        Check(result->ownership.catalog.Covers({profile.account,static_cast<uint8_t>(profile.domain.network_code),
            profile.domain.genesis_wire,profile.domain.branch_id,profile.activation}));
        // A confirmed shield stays in every later revision's queue, so the
        // parent walk below meets it once per retained revision. The whole
        // capture is one transaction: the same summary against the same
        // history row proves the same thing, so check each summary once per
        // capture (as viewing_once does for keys). A differing summary for
        // the same txid is a different key and is still checked.
        std::set<std::tuple<std::string,std::string,uint64_t,int64_t>> histories_checked;
        const auto histories=[&](const OrchardOperationQueue& queue){
            for(const auto& [id,entry]:queue.Entries())if(entry.shield_ready_time){
                auto history=ShieldHistory(entry);
                if(histories_checked.emplace(history.txid,history.address,history.debit_una,history.created_at).second)
                    lease->ValidateShieldHistoryInTransaction(*seed,history);
            }
        };
        for(const auto& account:result->ownership.accounts){
            const auto& entry=account.entry;
            Check(entry.network==profile.domain.network_code&&entry.genesis==profile.domain.genesis_wire&&
                entry.branch==profile.domain.branch_id&&entry.activation==profile.activation);
            const Profile p{profile.domain,profile.activation,entry.account};
            ValidateCatalogRequests(account);
            const auto validate=[&](const OrchardOperationQueue& queue){
                ValidateBoundRequests(queue,account.identity,p);histories(queue);
            };
            validate(account.current.metadata.Operations());
            const auto keys=orchard::WalletKeys::FromSeed(seed->Bytes(),entry.account);
            orchard::WalletSnapshotStore store(lease->Database(),account.identity,seed->Bytes());
            auto saved=store.Read();Check(saved&&saved->revision==account.current.revision);
            auto bytes=std::make_unique<CapturedCatalog::AccountBytes>(keys,std::move(*saved));
            std::map<uint64_t,const OrchardAccountMetadata*> parents;
            for(const auto& retained:account.retained_accounts){
                RuntimeReplayCancellationScope::ThrowIfCancelled();
                bytes->retained.push_back(store.ReadRetained(retained.revision));
                Check(parents.emplace(retained.revision,&retained.metadata).second);
            }
            // Preserve the existing ordinary-history obligations for the
            // selected current account, reached archives and linked parents.
            auto parent=account.current.metadata.ParentSnapshotRevision();
            while(parent){
                const auto found=parents.find(parent);Check(found!=parents.end());
                validate(found->second->Operations());parent=found->second->ParentSnapshotRevision();
            }
            std::map<orchard::Hash,std::vector<uint64_t>> archived_revisions;
            for(const auto& retained:account.retained_archives)
                archived_revisions[retained.id].push_back(retained.record.revision);
            for(const auto& archived:account.current.archive){
                validate(archived.record.operation);
                orchard::WalletSnapshotStore archive(lease->Database(),archived.identity,seed->Bytes());
                auto record=archive.Read();Check(record&&record->revision==archived.record.revision);
                bytes->archives.push_back({archived.identity,false,std::move(*record)});
                const auto history=archived_revisions.find(archived.id);
                if(history!=archived_revisions.end())for(const auto revision:history->second)
                    bytes->archives.push_back({archived.identity,true,archive.ReadRetained(revision)});
            }
            result->bytes.push_back(std::move(bytes));
        }
        return result;
    }
    std::vector<OrchardAccountDelivery::Enrolled> ReadInventory(const RuntimeAccountReplay&,bool allow_empty);
    void ValidateRetainedInventory(const std::vector<OrchardAccountDelivery::Enrolled>&,const RuntimeAccountReplay&);
    std::vector<OrchardAccountDelivery::Enrolled> ValidateCatalogInventory(const OrchardAccountDelivery::Profile&,const RuntimeAccountReplay&);
    // Each temporary owner releases its seed pin before the next account is
    // opened. The caller's outer FULL transaction/lease spans the entire pass.
    static void ReconcileSpendCatalog(WalletManager&,uint64_t,const OrchardAccountDelivery::Profile&,
        const RuntimeAccountReplay&,const std::optional<orchard::Hash>& new_operation);
    OrchardAccountDelivery::Applied Replace(uint64_t expected,OrchardAccountState account){
        auto encoded=account.Encode();const auto revision=store.StageReplaceRetaining(expected,encoded);
        return {revision,std::move(account)};
    }
};
struct OrchardCatalogFinalizationPlan::Data {
    std::unique_ptr<OrchardAccountDelivery::Owner::CapturedCatalog> captured;
    OrchardAccountDelivery::Profile profile;
    uint64_t session;
    orchard::Hash operation;
    size_t index;
    OrchardAccountDelivery::Applied current;
    OrchardProofJobs* jobs;
    bool shield;
    std::vector<orchard::ResolvedInput> inputs;
    std::vector<orchard::TransparentOutput> outputs;
    uint64_t fee;
    std::optional<OrchardProofJobs::State> job_state;
    std::unique_ptr<orchard::ProvedWalletBundle> proof;
    std::shared_ptr<const void> job_token;
};
OrchardCatalogFinalizationPlan::OrchardCatalogFinalizationPlan(std::unique_ptr<Data> data):data_(std::move(data)){}
OrchardCatalogFinalizationPlan::~OrchardCatalogFinalizationPlan()=default;
namespace {
int64_t RecoveryNumber(sqlite3* db,const std::string& text){
    struct Q{sqlite3_stmt* p=nullptr;~Q(){sqlite3_finalize(p);}} q;
    Check(sqlite3_prepare_v2(db,text.c_str(),-1,&q.p,nullptr)==SQLITE_OK);
    Check(sqlite3_step(q.p)==SQLITE_ROW&&sqlite3_column_type(q.p,0)==SQLITE_INTEGER);
    const auto n=sqlite3_column_int64(q.p,0);Check(sqlite3_step(q.p)==SQLITE_DONE);return n;
}
bool RecoveryTable(sqlite3* db,const char* name){
    struct Q{sqlite3_stmt* p=nullptr;~Q(){sqlite3_finalize(p);}} q;
    Check(sqlite3_prepare_v2(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name=?",-1,&q.p,nullptr)==SQLITE_OK);
    Check(sqlite3_bind_text(q.p,1,name,-1,SQLITE_STATIC)==SQLITE_OK);
    const auto rc=sqlite3_step(q.p);Check(rc==SQLITE_DONE||rc==SQLITE_ROW);
    if(rc==SQLITE_DONE)return false;Check(sqlite3_step(q.p)==SQLITE_DONE);return true;
}
bool RecoveryTables(sqlite3* db){
    const bool a=RecoveryTable(db,"orchard_recovery_schema"),b=RecoveryTable(db,"orchard_recovery_snapshots"),c=RecoveryTable(db,"orchard_recovery_retained");
    Check((!a&&!b&&!c)||(a&&b&&c));return a;
}
auto RecoveryStamp(sqlite3* db){return std::pair{sqlite3_total_changes64(db),RecoveryNumber(db,"PRAGMA data_version")};}
orchard::Hash RecoveryDigest(const orchard::WalletStateBytes& state){orchard::Hash digest{};const auto bytes=state.Bytes();Check(SHA256(bytes.data(),bytes.size(),digest.data()));return digest;}
}
struct OrchardAccount0RecoveryPlan::Data {
    OrchardAccount0RecoveryProgress observation;
    OrchardAccountDelivery::Profile profile;
    uint64_t session=0,revision=0;
    std::shared_ptr<const void> instance;
    std::pair<sqlite3_int64,int64_t> stamp{};
    orchard::WalletStorageIdentity identity;
    orchard::Hash state_digest{};
    OrchardAccountCatalog::Snapshot::RecoveredAccount0 proof;
};
OrchardAccount0RecoveryPlan::OrchardAccount0RecoveryPlan(std::unique_ptr<Data> data):data_(std::move(data)){}
OrchardAccount0RecoveryPlan::~OrchardAccount0RecoveryPlan()=default;
OrchardAccount0RecoveryProgress OrchardAccount0RecoveryPlan::Observation() const {Check(bool(data_));return data_->observation;}

std::unique_ptr<OrchardAccount0RecoveryPlan> OrchardAccountDelivery::PrepareRecoveredAccount0(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view,bool restart){
    using Store=orchard::WalletSnapshotStore;constexpr auto scope=Store::Scope::Recovery;
    const auto first=view.Event(1);const Profile p{first->context.domain,first->context.activation_height,0};
    const auto origin=view.ActivationOrigin().checkpoint;const auto head=view.Head();
    Check(origin.height+1==p.activation&&view.Point(head).checkpoint.height>=p.activation);
    auto data=std::make_unique<OrchardAccount0RecoveryPlan::Data>();data->profile=p;data->session=session;
    data->observation.target=head.sequence;
    std::unique_ptr<Owner::ViewingKey> viewing;
    std::optional<orchard::LoadedWalletState> saved;
    bool admitted=false;
    // No source/proof callback under this short wallet/seed/SQLite owner.
    {
        auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());auto seed=lease->CopyRecoverySeed(session);
        const auto catalog=OrchardAccountCatalog::Read(lease->Database(),seed->Bytes());Check(catalog.has_value());
        admitted=catalog->recovered.has_value();
        if(admitted){Check(!restart&&catalog->Covers({0,uint8_t(p.domain.network_code),p.domain.genesis_wire,p.domain.branch_id,p.activation}));}
        else {
            (void)OrchardAccountCatalog::RequireUnknownEmpty(lease->Database(),seed->Bytes());
            Check(!w.getSetting("wallet_initial_owner_v1").empty());
            std::vector<uint8_t> raw(seed->Bytes().begin(),seed->Bytes().end());
            struct Wipe{std::vector<uint8_t>& b;~Wipe(){OPENSSL_cleanse(b.data(),b.size());}} wipe{raw};
            Check(!w.loadInitialPqMaster(raw));
        }
        data->identity=ExistingIdentity(lease->Database(),p,false);data->instance=lease->InstanceToken();
        const auto keys=orchard::WalletKeys::FromSeed(seed->Bytes(),0);viewing=std::make_unique<Owner::ViewingKey>(keys);
        if(!admitted){
            const auto drop_staging=[](sqlite3* db){
                Exec(db,"DROP TABLE IF EXISTS orchard_recovery_retained");
                Exec(db,"DROP TABLE IF EXISTS orchard_recovery_snapshots");
                Exec(db,"DROP TABLE IF EXISTS orchard_recovery_schema");
            };
            if(restart)drop_staging(lease->Database());
            if(RecoveryTables(lease->Database())){
                Store store(lease->Database(),data->identity,seed->Bytes(),scope);saved=store.Read();Check(saved.has_value());
                // What another record of the chain began is of no use in this one.
                const auto receipt=OrchardAccountState::ReadDeliveryMetadata(saved->state,p.domain,viewing->bytes,p.activation,{});
                const auto [height,hash]=OrchardAccountState::ReadScanLocator(saved->state,p.domain,viewing->bytes,p.activation);
                if(!(receipt.sequence?view.Holds({receipt.sequence,receipt.digest}):view.HoldsUnapplied(height,hash))){
                    drop_staging(lease->Database());saved.reset();
                }
            }
        }
        tx.Commit();
    }
    if(admitted){
        const auto read_complete=[&]{
            std::pair<sqlite3_int64,int64_t> before;
            {auto lease=w.AcquireDatabaseLease();before=RecoveryStamp(lease->Database());}
            auto inventory=ReadCatalogForReplay(w,session,view);Check(inventory.accounts.size()==1&&inventory.accounts.front().number==0);
            // A write between the two leases (block delivery) changed what was
            // read: retryable. A different session keeps its hard refusal.
            {auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session);
             if(RecoveryStamp(lease->Database())!=before)throw CatalogChanged();}
            data->stamp=before;return std::move(inventory.accounts.front().state);
        };
        auto current=read_complete();
        for(size_t work=0;work<64&&current.account.Delivery().sequence<head.sequence;++work){
            RuntimeReplayCancellationScope::ThrowIfCancelled();
            current=ApplyForReplay(w,session,p,current.revision,view,current.account.Delivery().sequence+1);
        }
        current=read_complete();data->revision=current.revision;data->state_digest=RecoveryDigest(current.account.Encode());
        const auto receipt=current.account.Delivery();const auto checkpoint=current.account.Scan().Checkpoint();
        data->observation={receipt.sequence==head.sequence,true,receipt.sequence,head.sequence,checkpoint.height,checkpoint.block_hash};
        return std::unique_ptr<OrchardAccount0RecoveryPlan>(new OrchardAccount0RecoveryPlan(std::move(data)));
    }
    const auto unknown=[&](auto& lease,auto& seed){
        Check(lease->Session()==session&&lease->InstanceToken()==data->instance&&w.database_leases_==1);
        (void)OrchardAccountCatalog::RequireUnknownEmpty(lease->Database(),seed->Bytes());
        const auto id=ExistingIdentity(lease->Database(),p,false);
        Check(id.wallet_id==data->identity.wallet_id&&id.genesis==data->identity.genesis&&id.network==data->identity.network);
    };
    if(!saved){
        auto initial=OrchardAccountState::Begin(p.domain,viewing->bytes,p.activation,origin.block_hash);
        initial=initial.IssueReceiver(orchard::WalletScope::External).first;const auto bytes=initial.Encode();
        auto lease=w.AcquireDatabaseLease();RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto seed=lease->CopyRecoverySeed(session);unknown(lease,seed);Check(!RecoveryTables(lease->Database()));
        Store::InitializeSchemaUnderTransaction(lease->Database(),scope);Store store(lease->Database(),data->identity,seed->Bytes(),scope);
        Check(store.StageReplaceRetaining(0,bytes)==1);saved=store.Read();Check(saved.has_value());tx.Commit();
    }
    const auto point_of=[&](const orchard::LoadedWalletState& row){
        const auto receipt=OrchardAccountState::ReadDeliveryMetadata(row.state,p.domain,viewing->bytes,p.activation,origin.block_hash);
        if(receipt.sequence)return view.Point({receipt.sequence,receipt.digest});
        Check(receipt.digest.IsNull());
        const auto [height,hash]=OrchardAccountState::ReadScanLocator(row.state,p.domain,viewing->bytes,p.activation);
        return view.UnappliedPrefixPoint(height,hash);
    };
    const auto restore=[&](const orchard::LoadedWalletState& row){
        const auto point=point_of(row);
        auto account=OrchardAccountState::Restore(row.state,p.domain,viewing->bytes,p.activation,point.checkpoint,point.lookups);
        Check(account.ParentSnapshotRevision()<row.revision&&account.Operations().Entries().empty());return account;
    };
    // Every pass goes through all saved states. As in CapturedCatalog::Restore,
    // the same bytes at the same place in the chain are proved in full once.
    const auto parent_of=[&](const orchard::LoadedWalletState& row){
        RuntimeReplayCancellationScope::ThrowIfCancelled();
        const auto key=CheckedStates::Key(data->identity,p,viewing->bytes,origin.block_hash,point_of(row).checkpoint,row,true);
        auto parent=CheckedStates::Instance().Parent(key);
        if(!parent){
            parent=restore(row).ParentSnapshotRevision();
            Owner::old_states_restored.fetch_add(1,std::memory_order_relaxed);
            CheckedStates::Instance().Remember(key,*parent);
        }
        return *parent;
    };
    auto current=restore(*saved);
    const auto read_parent=[&](uint64_t revision){
        auto lease=w.AcquireDatabaseLease();RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto seed=lease->CopyRecoverySeed(session);unknown(lease,seed);Store store(lease->Database(),data->identity,seed->Bytes(),scope);
        const auto now=store.Read();Check(now&&now->revision==saved->revision&&RecoveryDigest(now->state)==RecoveryDigest(saved->state));
        auto parent=store.ReadRetained(revision);tx.Commit();return parent;
    };
    const auto stage=[&](OrchardAccountState next){
        const auto bytes=next.Encode();
        auto lease=w.AcquireDatabaseLease();RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto seed=lease->CopyRecoverySeed(session);unknown(lease,seed);Store store(lease->Database(),data->identity,seed->Bytes(),scope);
        const auto now=store.Read();Check(now&&now->revision==saved->revision&&RecoveryDigest(now->state)==RecoveryDigest(saved->state));
        const auto revision=store.StageReplaceRetaining(saved->revision,bytes);saved=store.Read();Check(saved&&saved->revision==revision);tx.Commit();
        current=std::move(next);
    };
    // One pass takes a bounded number of blocks, and a stop request ends it early.
    constexpr uint64_t far_blocks=1024,near_blocks=64;
    if(!current.Delivery().sequence&&current.Scan().Checkpoint().height<view.ActivationPrefixHeight()){
        // This is an uncertified scan, not delivery. A fresh v6 source cannot
        // undo below its real import floor, so no pre-floor state links a
        // parent row (parent links require a delivered event), and only the
        // last one of a pass is saved.
        auto next=current;
        for(uint64_t work=0;work<far_blocks&&next.Scan().Checkpoint().height<view.ActivationPrefixHeight();++work){
            RuntimeReplayCancellationScope::ThrowIfCancelled();
            const auto step=view.PrefixStep(next.Scan().Checkpoint().height+1);
            next=next.Advance(step.context,*step.block,*step.state,*step.authorizations);
        }
        stage(next.WithParentSnapshotRevision(0));
    }
    // As in ordinary delivery, only the last events get a revision each, for
    // the rewinds near the tip. All events before them are taken in one scan.
    bool followed=false;
    for(uint64_t work=0;work<near_blocks&&current.Scan().Checkpoint().height>=view.ActivationPrefixHeight()&&current.Delivery().sequence<head.sequence;++work){
        RuntimeReplayCancellationScope::ThrowIfCancelled();
        const auto done=current.Delivery().sequence,sequence=done+1;const auto event=view.Event(sequence);
        RuntimeOutboxCursor far;
        if(head.sequence-done>kRetainedWindow){
            if(followed)break;
            far=view.Event(std::min(head.sequence-kRetainedWindow,done+far_blocks))->cursor;
        }
        // The saved states do not reach below this block any more: scan to the
        // end of the rewind instead of taking the block back.
        if(event->direction==RuntimeBlockDirection::Disconnect&&event->IsOrchardProfile()&&!current.ParentSnapshotRevision()){
            const auto end=Owner::EndOfRewind(view,sequence);if(end.sequence>far.sequence)far=end;
        }
        if(far.sequence)if(auto later=Owner::Follow(current,view,far,p,*viewing)){
            stage(std::move(*later));followed=true;continue;
        }
        stage([&]{
            if(!event->IsOrchardProfile())return current.ApplyHistoricalDelivery(*event);
            const auto block=view.Block(sequence);
            if(event->direction==RuntimeBlockDirection::Connect){
                const auto state=view.State(sequence);const auto auth=view.Authorizations(sequence);
                return current.AdvanceDelivery(*event,*block,*state,*auth).WithParentSnapshotRevision(saved->revision);
            }
            const auto revision=current.ParentSnapshotRevision();Check(revision&&revision<saved->revision);
            const auto parent=restore(read_parent(revision));
            return current.RewindDelivery(*event,*block,parent).WithParentSnapshotRevision(parent.ParentSnapshotRevision());
        }());
    }
    const auto receipt=current.Delivery();const auto checkpoint=current.Scan().Checkpoint();
    data->observation={receipt.sequence==head.sequence,false,receipt.sequence,head.sequence,checkpoint.height,checkpoint.block_hash};
    {
        // Bound uncertified disk retention after EVERY chunk, not only at final
        // publication. A chunk can temporarily add at most 65 snapshots to this
        // 256-parent window. Older cache is not active/pending ownership. Deep
        // source/wallet rewinds refuse; never invent a missing parent or cursor.
        std::vector<uint64_t> keep;auto parent=current.ParentSnapshotRevision();
        std::optional<orchard::WalletStateBytes> cut;uint64_t cut_revision=0;
        while(parent&&keep.size()<256){
            const auto row=read_parent(parent);const auto prior=parent_of(row);keep.push_back(parent);
            if(keep.size()==256&&prior){
                cut_revision=parent;cut=restore(row).WithParentSnapshotRevision(0).Encode();
            }
            parent=prior;
        }
        {
            auto lease=w.AcquireDatabaseLease();RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
            auto seed=lease->CopyRecoverySeed(session);unknown(lease,seed);Store store(lease->Database(),data->identity,seed->Bytes(),scope);
            const auto now=store.Read();Check(now&&now->revision==saved->revision&&RecoveryDigest(now->state)==RecoveryDigest(saved->state));
            // Staging may contain old fork revisions, never a different owner.
            const auto id="x'"+util::hex(std::vector<uint8_t>(data->identity.wallet_id.begin(),data->identity.wallet_id.end()))+"'";
            Check(RecoveryNumber(lease->Database(),"SELECT count(*) FROM orchard_recovery_snapshots WHERE wallet_id!="+id+" OR account!=0")==0);
            Check(RecoveryNumber(lease->Database(),"SELECT count(*) FROM orchard_recovery_retained WHERE wallet_id!="+id+" OR account!=0")==0);
            Check(RecoveryNumber(lease->Database(),"SELECT count(*) FROM orchard_recovery_snapshots")==1);
            store.PruneRecovery(keep,cut_revision,cut?&*cut:nullptr);tx.Commit();
        }
        // Authenticate/restore every kept row one at a time outside selected
        // ownership. Database generations pin this audited inventory to publish;
        // no history-sized ciphertext vector or SQL transaction spans proof work.
        {
            auto lease=w.AcquireDatabaseLease();data->stamp=RecoveryStamp(lease->Database());
            Check(RecoveryNumber(lease->Database(),"SELECT count(*) FROM orchard_recovery_retained")==int64_t(keep.size()));
        }
        for(const auto revision:keep){(void)parent_of(read_parent(revision));auto lease=w.AcquireDatabaseLease();Check(RecoveryStamp(lease->Database())==data->stamp);}
        data->revision=saved->revision;data->state_digest=RecoveryDigest(saved->state);
        auto& proof=data->proof;proof.origin={uint8_t(p.domain.network_code),p.domain.genesis_wire,p.domain.branch_id,p.activation,origin.height,{}};
        std::copy(origin.block_hash.begin(),origin.block_hash.end(),proof.origin.block.begin());
        proof.height=checkpoint.height;std::copy(checkpoint.block_hash.begin(),checkpoint.block_hash.end(),proof.block.begin());
        proof.sequence=receipt.sequence;std::copy(receipt.digest.begin(),receipt.digest.end(),proof.digest.begin());
    }
    return std::unique_ptr<OrchardAccount0RecoveryPlan>(new OrchardAccount0RecoveryPlan(std::move(data)));
}
void OrchardAccountDelivery::CommitRecoveredAccount0(WalletManager& w,uint64_t session,
        std::unique_ptr<OrchardAccount0RecoveryPlan> plan){
    Check(plan&&plan->data_&&plan->data_->observation.complete);auto& data=*plan->data_;
    Check(session==data.session);auto lease=w.AcquireDatabaseLease();
    Check(w.database_leases_==1&&lease->Session()==session&&lease->InstanceToken()==data.instance&&RecoveryStamp(lease->Database())==data.stamp);
    RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());auto seed=lease->CopyRecoverySeed(session);
    if(data.observation.already_recovered){
        const auto catalog=OrchardAccountCatalog::Read(lease->Database(),seed->Bytes());Check(catalog&&catalog->recovered);
        orchard::WalletSnapshotStore store(lease->Database(),data.identity,seed->Bytes());const auto saved=store.Read();
        Check(saved&&saved->revision==data.revision&&RecoveryDigest(saved->state)==data.state_digest);tx.Commit();return;
    }
    (void)OrchardAccountCatalog::RequireUnknownEmpty(lease->Database(),seed->Bytes());
    orchard::WalletSnapshotStore stage(lease->Database(),data.identity,seed->Bytes(),orchard::WalletSnapshotStore::Scope::Recovery);
    const auto now=stage.Read();Check(now&&now->revision==data.revision&&RecoveryDigest(now->state)==data.state_digest);
    (void)OrchardAccountCatalog::StageRecoveredAccount0(lease->Database(),seed->Bytes(),data.proof);
    // Only empty active tables can exist here. Adopt verified encrypted rows in
    // constant DDL work, not a history-sized copy under selected ownership.
    Exec(lease->Database(),"DROP TABLE IF EXISTS orchard_wallet_retained");
    Exec(lease->Database(),"DROP TABLE IF EXISTS orchard_wallet_snapshots");
    Exec(lease->Database(),"DROP TABLE IF EXISTS orchard_wallet_schema");
    Exec(lease->Database(),"ALTER TABLE orchard_recovery_schema RENAME TO orchard_wallet_schema");
    Exec(lease->Database(),"ALTER TABLE orchard_recovery_snapshots RENAME TO orchard_wallet_snapshots");
    Exec(lease->Database(),"ALTER TABLE orchard_recovery_retained RENAME TO orchard_wallet_retained");
    tx.Commit();
}
struct OrchardCatalogCapture::Data {
    std::unique_ptr<OrchardAccountDelivery::Owner::CapturedCatalog> captured;
    std::shared_ptr<const RuntimeAccountReplay> replay;
    OrchardAccountDelivery::Profile profile;
    uint64_t session;
};
OrchardCatalogCapture::OrchardCatalogCapture(std::unique_ptr<Data> data):data_(std::move(data)){}
OrchardCatalogCapture::~OrchardCatalogCapture()=default;
std::unique_ptr<OrchardCatalogCapture> OrchardAccountDelivery::PrepareCatalogForReplay(
        WalletManager& w,uint64_t session,std::shared_ptr<const RuntimeAccountReplay> replay){
    Check(bool(replay));
    const auto points=[replay](RuntimeOutboxCursor cursor){return replay->Point(cursor);};
    return PrepareCatalogWithRestorePoints(w,session,std::move(replay),points);
}
std::unique_ptr<OrchardCatalogCapture> OrchardAccountDelivery::PrepareCatalogWithRestorePoints(
        WalletManager& w,uint64_t session,std::shared_ptr<const RuntimeAccountReplay> replay,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(bool(replay)&&bool(points));
    const auto context=replay->Profile();
    const Profile profile{context.domain,context.activation_height,0};
    std::unique_ptr<Owner::CapturedCatalog> captured;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        captured=Owner::CaptureCatalog(w,session,profile);tx.Commit();
    }
    // Full current and linked-parent restoration is deliberately before the
    // service acquires selected ownership or the writer opens its transaction.
    // Restored mutable state is not handed to the writer as an authority token.
    (void)captured->Restore(points);
    auto data=std::make_unique<OrchardCatalogCapture::Data>();
    data->captured=std::move(captured);data->replay=std::move(replay);
    data->profile=profile;data->session=session;
    return std::unique_ptr<OrchardCatalogCapture>(new OrchardCatalogCapture(std::move(data)));
}
void OrchardAccountDelivery::RecheckCatalogCaptureInTransaction(WalletManager& w,uint64_t session,
        const std::shared_ptr<const RuntimeAccountReplay>& replay,const OrchardCatalogCapture& prepared){
    Check(prepared.data_&&prepared.data_->captured&&replay&&
        prepared.data_->replay==replay&&prepared.data_->session==session);
    auto lease=w.AcquireDatabaseLease();
    Check(lease->Session()==session&&lease->Database()&&!sqlite3_get_autocommit(lease->Database()));
    // Authenticate every current/reached/retained row, catalog, persistent
    // identity, instance, key and ordinary shield history in this exact SQL
    // snapshot. No replay Point/Event/body/proof callback is made under it.
    auto fresh=Owner::CaptureCatalog(w,session,prepared.data_->profile);
    prepared.data_->captured->Recheck(*fresh);
}
namespace {
// The catalog delivery last restored or committed, keyed by the exact wallet
// bytes it describes (an Owner::CapturedCatalog). Guarded by `mutex`, which is
// never held while restoring or while owning the wallet.
struct CatalogRecoveryMemo {
    std::mutex mutex;
    const WalletManager* wallet=nullptr;
    uint64_t session=0;
    uint256 origin;
    std::shared_ptr<const void> captured;
    std::shared_ptr<const OrchardAccountDelivery::CatalogEnrolled> restored;
    std::atomic<uint64_t> restores{0},hits{0},mismatches{0};
    // Bumped by every clear (lock, session change, refused remember). A pass
    // that captured before a clear never stores afterwards.
    uint64_t generation=0;
    std::atomic<bool> verify{false};
};
CatalogRecoveryMemo& RecoveryMemo(){static CatalogRecoveryMemo value;return value;}
bool SameWalletStateBytes(const orchard::WalletStateBytes& a,const orchard::WalletStateBytes& b){
    const auto x=a.Bytes(),y=b.Bytes();return x.size()==y.size()&&std::equal(x.begin(),x.end(),y.begin());
}
bool SameCatalog(const OrchardAccountDelivery::CatalogEnrolled& a,const OrchardAccountDelivery::CatalogEnrolled& b){
    if(a.catalog.revision!=b.catalog.revision||a.catalog.generated!=b.catalog.generated||
       a.accounts.size()!=b.accounts.size())return false;
    for(size_t i=0;i<a.accounts.size();++i){
        const auto& x=a.accounts[i];const auto& y=b.accounts[i];
        if(x.number!=y.number||x.state.revision!=y.state.revision||x.archive_revisions!=y.archive_revisions||
           !SameWalletStateBytes(x.state.account.Encode(),y.state.account.Encode()))return false;
    }
    return true;
}
}
struct OrchardCatalogRecoveryPlan::Data {
    struct Step { bool retaining; orchard::LoadedWalletState next; };
    struct Account { OrchardAccountDelivery::Applied result; std::vector<Step> steps; std::vector<OrchardAccountDelivery::ExpiredOperation> expired; };
    std::unique_ptr<OrchardAccountDelivery::Owner::CapturedCatalog> expected;
    std::shared_ptr<const RuntimeAccountReplay> replay;
    OrchardAccountDelivery::Profile profile;
    uint64_t session;
    OrchardAccountDelivery::CatalogEnrolled before;
    std::vector<Account> accounts;
    size_t next_account=0;
    bool usable=true;
    bool ordinary_payment=false;
    RuntimeOutboxCursor head;
    struct Shield {
        OrchardAccountDelivery::Profile profile;
        orchard::Hash id{};
        uint64_t fee=0,deposit=0;
        size_t index=0;
        std::vector<orchard::WalletPayment> payments;
        bool bound=false,existing_only=false;
        std::optional<orchard::Hash> exact_request;
        std::unique_ptr<OrchardAccountDelivery::QueuedSpend> existing;
    };
    std::unique_ptr<Shield> shield;
};
OrchardCatalogRecoveryPlan::OrchardCatalogRecoveryPlan(std::unique_ptr<Data> data):data_(std::move(data)){}
OrchardCatalogRecoveryPlan::~OrchardCatalogRecoveryPlan()=default;
std::unique_ptr<OrchardCatalogRecoveryPlan> OrchardAccountDelivery::PrepareCatalogRecovery(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view,CatalogRecoveryAction action,uint64_t sequence){
    return PrepareCatalogRecoveryWithPoints(w,session,view,action,sequence,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
std::unique_ptr<OrchardCatalogRecoveryPlan> OrchardAccountDelivery::PrepareCatalogRecoveryWithPoints(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view,CatalogRecoveryAction action,uint64_t sequence,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(bool(points)&&((action==CatalogRecoveryAction::Apply)==(sequence!=0)));
    const auto facts=view.Profile();const Profile profile{facts.domain,facts.activation_height,0};
    auto data=std::make_unique<OrchardCatalogRecoveryPlan::Data>();
    // RuntimeAccountReplay copies retain the same immutable shared source data.
    data->replay=std::make_shared<const RuntimeAccountReplay>(view);data->profile=profile;data->session=session;data->head=view.Head();
    // The remembered catalog for exactly these bytes, if any, is found in the
    // plan's own capture transaction. A plan that will restore also takes a
    // second capture of the same snapshot there (its own is advanced by its
    // commit), so remembering costs no extra wallet transaction.
    auto& memo=RecoveryMemo();
    uint64_t generation=0;
    uint256 candidate_origin;
    std::shared_ptr<const Owner::CapturedCatalog> candidate,remember;
    std::shared_ptr<const CatalogEnrolled> candidate_state;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        data->expected=Owner::CaptureCatalog(w,session,profile);
        {
            std::lock_guard<std::mutex> lock(memo.mutex);
            generation=memo.generation;
            if(memo.wallet==&w&&memo.session==session&&memo.captured&&memo.restored){
                try{
                    auto kept=std::static_pointer_cast<const Owner::CapturedCatalog>(memo.captured);
                    kept->Recheck(*data->expected);
                    candidate=std::move(kept);candidate_state=memo.restored;candidate_origin=memo.origin;
                }catch(const std::exception&){}
            }
        }
        if(!candidate)remember=Owner::CaptureCatalog(w,session,profile);
        tx.Commit();
    }
    // Replay lookups run with no wallet owner and no memo lock.
    const auto origin=points({}).checkpoint.block_hash;
    std::shared_ptr<const CatalogEnrolled> reused;
    if(candidate&&candidate_origin==origin){
        try{
            bool same=true;
            for(const auto& enrolled:candidate_state->accounts){
                const auto receipt=enrolled.state.account.Delivery();
                same=same&&points({receipt.sequence,receipt.digest}).checkpoint==enrolled.state.account.Scan().Checkpoint();
            }
            if(same)reused=candidate_state;
        }catch(const std::exception&){}
    }
    if(!reused&&!remember)remember=candidate; // same bytes, restored again for this view
    if(reused){
        // Tests check every reuse; a running node checks one in 64. A
        // difference is never used: the restore wins and the memo is dropped.
        const auto hit=++memo.hits;
        if(memo.verify.load()||hit%64==0){
            auto restored=data->expected->Restore(points);
            if(SameCatalog(restored,*reused))data->before=*reused;
            else{
                if(memo.verify.load())throw std::logic_error("Orchard catalog reuse differs from its restore");
                ++memo.mismatches;ForgetCatalogRecovery();
                std::cerr<<"[OrchardDelivery] remembered catalog differed from its restore; dropped it\n";
                data->before=std::move(restored);
            }
        }else data->before=*reused;
    }else{
        data->before=data->expected->Restore(points);
        ++memo.restores;
        std::lock_guard<std::mutex> lock(memo.mutex);
        if(remember&&memo.generation==generation){
            memo.wallet=&w;memo.session=session;memo.origin=origin;memo.captured=remember;
            memo.restored=std::make_shared<const CatalogEnrolled>(data->before);
        }
    }
    auto plan=std::unique_ptr<OrchardCatalogRecoveryPlan>(new OrchardCatalogRecoveryPlan(std::move(data)));
    CompleteCatalogRecoveryWithPoints(*plan,action,sequence,points);
    return plan;
}
void OrchardAccountDelivery::CompleteCatalogRecoveryWithPoints(OrchardCatalogRecoveryPlan& plan,
        CatalogRecoveryAction action,uint64_t sequence,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(plan.data_&&plan.data_->usable&&plan.data_->next_account==0&&bool(points)&&
          ((action==CatalogRecoveryAction::Apply)==(sequence!=0)));
    auto* data=plan.data_.get();
    // An observed catalog may be reconciled only before any planned mutation.
    // Matching request retries never enter this computation.
    Check(std::all_of(data->accounts.begin(),data->accounts.end(),
        [](const auto& account){return account.steps.empty();}));
    data->accounts.clear();
    const auto& view=*data->replay;const auto& profile=data->profile;
    data->accounts.reserve(data->before.accounts.size());
    // How many revisions one plan may add to each account. BoundRetainedHistory
    // removes the old ones only after the plan.
    const uint64_t single=std::min<size_t>(kRetainedSlack,
        (OrchardOwnershipInventory::kMaxRows-kRetainedBudget)/std::max<size_t>(1,data->before.accounts.size()));
    for(size_t i=0;i<data->before.accounts.size();++i){
        const auto& before=data->before.accounts[i];const auto& captured=data->expected->ownership.accounts[i];
        auto& payload=*data->expected->bytes[i];
        Check(before.number==captured.entry.account);
        const Profile p{profile.domain,profile.activation,before.number};
        auto current=before.state;
        data->accounts.push_back({current,{},{}});auto& planned=data->accounts.back();
        const auto replace=[&](OrchardAccountState next,bool retaining){
            Check(current.revision<uint64_t(INT64_MAX));const auto revision=current.revision+1;
            auto encoded=next.Encode();planned.steps.push_back({retaining,{revision,std::move(encoded)}});
            current={revision,std::move(next)};
        };
        // Whether another waiting operation, of any account, has these coins.
        const auto held_by_another=[&](const auto& entry){
            for(size_t other=0;other<data->before.accounts.size();++other){
                const auto& account=(other==i?current:other<i?data->accounts[other].result:data->before.accounts[other].state).account;
                for(const auto& [_,waiting]:account.Operations().Entries()){
                    for(const auto& held:waiting.inputs)for(const auto& input:entry.inputs)
                        if(input.txid_wire==held.txid_wire&&input.output_index==held.output_index)return true;
                    for(const auto& held:waiting.nullifiers)
                        if(std::find(entry.nullifiers.begin(),entry.nullifiers.end(),held)!=entry.nullifiers.end())return true;
                }
            }
            return false;
        };
        const auto reconcile=[&]{
            const auto receipt=current.account.Delivery();const RuntimeOutboxCursor position{receipt.sequence,receipt.digest};
            const auto selected=view.SelectedHashes(position);
            const auto origin=points({}).checkpoint.height;
            Check(current.account.Archive()==captured.current.metadata.Archive());
            // CaptureCurrent already authenticated this complete head-to-predecessor
            // sequence. Preserve the same traversal and per-reactivation revisions.
            for(const auto& archived:captured.current.archive){
                const auto& id=archived.id;const auto& record=archived.record;
                if(current.account.Operations().Entries().contains(id))continue;
                if(record.observation.height<=origin)continue; // This view cannot replace it.
                const auto& checkpoint=current.account.Scan().Checkpoint();
                if(record.observation.height<=checkpoint.height){
                    const auto hash=selected(record.observation.height);
                    if(!hash.ok())throw consensus::OrchardStateLookupError(hash.status());
                    Check(!hash->IsNull());if(*hash==record.observation.block_hash)continue;
                }
                const auto& entry=record.operation.Entries().at(id);
                const auto fork=view.ForkHeight(position,record.observation.block_hash,record.observation.height);
                if(MissedSwitch(current.account,p.domain.network_code,entry,fork,points(position).lookups,selected)||
                   LostForGood(current.account,entry,fork,points(position).lookups,selected)){
                    if(std::none_of(planned.expired.begin(),planned.expired.end(),[&](const auto& gone){return gone.id==id;}))
                        planned.expired.push_back(ExpiredRow(id,entry));
                    continue;
                }
                // It comes back when there is room. Until then its coins are free.
                if(current.account.Operations().Entries().size()>=OrchardOperationQueue::kMaxPending||
                   held_by_another(entry))continue;
                const auto tip=selected(checkpoint.height);
                if(!tip.ok())throw consensus::OrchardStateLookupError(tip.status());
                Check(*tip==checkpoint.block_hash);
                // StageReactivate uses a NON-retaining snapshot replacement.
                // Keep that revision step, then retain only if observation replay changes state.
                replace(current.account.RestoreArchivedOperation(id,record.operation),false);
                auto observed=current.account.ObserveReactivatedOperation(id,fork,points(position).lookups,selected);
                if(observed.Observations()!=current.account.Observations())replace(std::move(observed),true);
            }
        };
        if(action==CatalogRecoveryAction::Reconcile)reconcile();
        const auto advance=[&](OrchardAccountState next){
            for(auto& operation:Expired(current.account,next))planned.expired.push_back(std::move(operation));
            replace(std::move(next),true);
        };
        const auto stored=[&](uint64_t revision)->const orchard::WalletStateBytes&{
            Check(revision<current.revision);
            for(const auto& step:planned.steps)if(step.next.revision==revision)return step.next.state;
            if(payload.current.revision==revision)return payload.current.state;
            const auto found=std::find_if(payload.retained.begin(),payload.retained.end(),
                [&](const auto& saved){return saved.revision==revision;});Check(found!=payload.retained.end());
            return found->state;
        };
        // Every plan costs several complete readings of the catalog, so one
        // plan takes the account through all events up to this one. Only the
        // last of them get a revision each, for the short rewinds near the tip.
        while(action==CatalogRecoveryAction::Apply&&current.account.Delivery().sequence<sequence){
            RuntimeReplayCancellationScope::ThrowIfCancelled();
            const auto next=current.account.Delivery().sequence+1;auto event=view.Event(next);
            const bool rewind=event->direction==RuntimeBlockDirection::Disconnect;
            auto far=sequence-next>=single?view.Event(sequence-single)->cursor:RuntimeOutboxCursor{};
            // The bounded history (v8.2.4) no longer has the state before this
            // block. Scan to the end of the rewind instead of taking it back.
            if(rewind&&event->IsOrchardProfile()&&!current.account.ParentSnapshotRevision()){
                const auto end=Owner::EndOfRewind(view,next);if(end.sequence>far.sequence)far=end;
            }
            auto followed=far.sequence>=next?Owner::Follow(current.account,view,far,p,payload.viewing):std::nullopt;
            if(followed){
                event=view.Event(far.sequence);advance(std::move(*followed));
            }else{
                reconcile();
                if(!event->IsOrchardProfile())replace(current.account.ApplyHistoricalDelivery(*event),true);
                else if(!rewind)advance(current.account.AdvanceDelivery(*event,*view.Block(next),*view.State(next),
                    *view.Authorizations(next)).WithParentSnapshotRevision(current.revision));
                else{
                    const auto revision=current.account.ParentSnapshotRevision();Check(revision!=0);
                    const auto parent=points(event->cursor);
                    auto prior=OrchardAccountState::Restore(stored(revision),p.domain,payload.viewing.bytes,p.activation,
                        parent.checkpoint,parent.lookups);
                    Check(prior.ParentSnapshotRevision()<revision);
                    replace(current.account.RewindDelivery(*event,*view.Block(next),prior)
                        .WithParentSnapshotRevision(prior.ParentSnapshotRevision()),true);
                }
            }
            reconcile();
            const auto receipt=current.account.Delivery();
            Check(RuntimeOutboxCursor{receipt.sequence,receipt.digest}==event->cursor&&
                current.account.Scan().Checkpoint()==points(event->cursor).checkpoint);
        }
        planned.result=std::move(current);
        const auto retained=std::count_if(planned.steps.begin(),planned.steps.end(),[](const auto& step){return step.retaining;});
        Check(retained<=OrchardOwnershipInventory::kMaxRows&&payload.retained.size()<=OrchardOwnershipInventory::kMaxRows-retained);
        payload.retained.reserve(payload.retained.size()+retained);
    }
}
const OrchardAccountDelivery::CatalogEnrolled& OrchardAccountDelivery::CatalogRecoveryBefore(const OrchardCatalogRecoveryPlan& plan){
    Check(plan.data_&&plan.data_->usable);return plan.data_->before;
}
void OrchardAccountDelivery::RecheckCatalogRecoveryInTransaction(WalletManager& w,uint64_t session,
        const OrchardCatalogRecoveryPlan& plan){
    Check(plan.data_&&plan.data_->usable&&plan.data_->session==session);
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database()&&!sqlite3_get_autocommit(lease->Database()));
    auto fresh=Owner::CaptureCatalog(w,session,plan.data_->profile);plan.data_->expected->Recheck(*fresh);
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::CommitCatalogRecoveryAccount(
        WalletManager& w,uint64_t session,OrchardCatalogRecoveryPlan& plan,size_t index,
        const std::function<void()>& current_source){
    Check(plan.data_&&plan.data_->usable&&plan.data_->session==session&&index>=plan.data_->next_account&&index<plan.data_->accounts.size());
    auto& data=*plan.data_;data.usable=false; // Any refused write consumes this private computation.
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,data.profile);data.expected->Recheck(*fresh);}
    auto& planned=data.accounts[index];auto& bytes=*data.expected->bytes[index];
    const Profile p{data.profile.domain,data.profile.activation,data.before.accounts[index].number};
    Applied result=planned.result;static_assert(std::is_nothrow_move_constructible_v<Applied>);
    {
        Owner owner(w,session,p,Owner::ExistingRead{});
        for(auto& step:planned.steps){
            const auto expected=bytes.current.revision;
            const auto revision=step.retaining?owner.store.StageReplaceRetaining(expected,step.next.state):owner.store.StageReplace(expected,step.next.state);
            Check(revision==step.next.revision);
            if(step.retaining){
                Check(data.expected->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
                bytes.retained.push_back(std::move(bytes.current));++data.expected->ownership.retained_rows;
            }
            bytes.current=std::move(step.next);
        }
        RecordExpiredInTransaction(lease->Database(),p.account,planned.expired);
    }
    // Reauthenticate the complete expected post-write catalog before committing.
    // No scan restore, archive cause computation or proof runs here. The
    // optional lexical fence below only rechecks an already-held source.
    {auto fresh=Owner::CaptureCatalog(w,session,data.profile);data.expected->Recheck(*fresh);}
    // Optional private lexical fence under source ownership already retained
    // by the selected service; never reacquire a source owner from this writer.
    if(current_source)current_source();
    tx.Commit();data.next_account=index+1;data.usable=true;return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::Read(WalletManager& w,uint64_t s,const Profile& p,const RestorePoint& point){
    std::unique_ptr<Owner::CapturedRead> captured;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==s&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        Owner owner(w,s,p,Owner::ExistingRead{});
        captured=owner.CaptureRead(p);tx.Commit();
    }
    // A standalone read holds no wallet/SQLite owner while restoring its scan.
    // Existing callers that retain an outer lease do not gain this guarantee.
    auto result=captured->Restore(p,point);
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==s&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        Owner owner(w,s,p,Owner::ExistingRead{});
        owner.RecheckRead(*captured,result);tx.Commit();
    }
    return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::ReadForReplay(WalletManager& w,uint64_t s,const Profile& p,const RuntimeAccountReplay& view){
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    std::unique_ptr<Owner::CapturedRead> captured;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==s&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        Owner owner(w,s,p,Owner::ExistingRead{});
        captured=owner.CaptureRead(p);tx.Commit();
    }
    const auto receipt=OrchardAccountState::ReadDeliveryMetadata(captured->saved.state,p.domain,
        captured->viewing,p.activation,view.Point({}).checkpoint.block_hash);
    const auto point=view.Point({receipt.sequence,receipt.digest});
    auto result=captured->Restore(p,point);
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==s&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        Owner owner(w,s,p,Owner::ExistingRead{});
        owner.RecheckRead(*captured,result);tx.Commit();
    }
    return result;
}
OrchardAccountDelivery::IssuedReceiver OrchardAccountDelivery::IssueReceiverForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,orchard::WalletScope scope){
    Check(scope==orchard::WalletScope::External||scope==orchard::WalletScope::Internal);
    // Transaction begins before identity, ciphertext or derivation reads.
    // The outer lease keeps SQLite alive until rollback on every failure.
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session);
    Transaction tx(lease->Database());Owner owner(w,session,p,true);
    auto current=owner.RestoreReplay(p,view);
    auto issued=current.account.IssueReceiver(scope);
    IssuedReceiver result{0,issued.second.EncodeAddress(owner.identity.network),current.account.NextReceiverIndex(scope)};
    result.revision=owner.Replace(current.revision,std::move(issued.first)).revision;
    tx.Commit();return result;
}
std::vector<OrchardAccountDelivery::Enrolled> OrchardAccountDelivery::Owner::ReadInventory(
        const RuntimeAccountReplay& view,bool allow_empty){
    auto& owner=*this;const auto context=view.Profile();
    struct Statement {
        sqlite3_stmt* p=nullptr;
        ~Statement(){sqlite3_finalize(p);}
    } rows;
    Check(sqlite3_prepare_v2(owner.lease->Database(),
        "SELECT wallet_id,account,revision FROM orchard_wallet_snapshots ORDER BY account",-1,&rows.p,nullptr)==SQLITE_OK);
    using Locator=std::pair<orchard::Hash,uint32_t>;
    std::map<Locator,uint64_t> inventory;
    int rc;
    while((rc=sqlite3_step(rows.p))==SQLITE_ROW){
        Check(sqlite3_column_type(rows.p,0)==SQLITE_BLOB&&sqlite3_column_bytes(rows.p,0)==32);
        Check(sqlite3_column_type(rows.p,1)==SQLITE_INTEGER&&sqlite3_column_type(rows.p,2)==SQLITE_INTEGER);
        const auto number=sqlite3_column_int64(rows.p,1),revision=sqlite3_column_int64(rows.p,2);
        Check(number>=0&&number<0x80000000LL&&revision>0);
        orchard::Hash id{};std::copy_n(static_cast<const uint8_t*>(sqlite3_column_blob(rows.p,0)),32,id.begin());
        // Operational refusal before effects, never a truncated inventory.
        if(inventory.size()>=65536)throw std::runtime_error("Orchard account recovery inventory capacity exceeded");
        Check(inventory.emplace(Locator{id,uint32_t(number)},uint64_t(revision)).second);
    }
    Check(rc==SQLITE_DONE);
    std::vector<Enrolled> result;std::set<Locator> authenticated;
    for(const auto& [locator,revision]:inventory){
        if(locator.first!=owner.identity.wallet_id)continue;
        if(result.size()>=1024)throw std::runtime_error("Orchard account recovery capacity exceeded");
        auto identity=owner.identity;identity.account=locator.second;
        const auto keys=orchard::WalletKeys::FromSeed(owner.seed->Bytes(),identity.account);
        Owner::ViewingKey fvk(keys);
        orchard::WalletSnapshotStore store(owner.lease->Database(),identity,owner.seed->Bytes());
        const auto saved=store.Read();Check(saved&&saved->revision==revision);
        const auto receipt=OrchardAccountState::ReadDeliveryMetadata(saved->state,context.domain,fvk.bytes,
            context.activation_height,view.Point({}).checkpoint.block_hash);
        const auto point=view.Point({receipt.sequence,receipt.digest});
        auto account=OrchardAccountState::Restore(saved->state,context.domain,fvk.bytes,
            context.activation_height,point.checkpoint,point.lookups);
        Check(account.ParentSnapshotRevision()<saved->revision);
        const Profile profile{context.domain,context.activation_height,identity.account};
        ValidateBoundRequests(account.Operations(),identity,profile);
        owner.ValidateShieldHistories(account.Operations());
        Check(authenticated.insert(locator).second);
        // Archive records deliberately use derived wallet IDs in this SAME
        // snapshot table. Recognize only records reached from the restored
        // account's authenticated head; unrelated rows remain a hard refusal.
        std::vector<std::pair<orchard::Hash,uint64_t>> archive_revisions;
        std::vector<FinishedOperation> finished;
        OrchardOperationArchive archive(owner.lease->Database(),identity,context.domain,owner.seed->Bytes());
        const auto cursor=archive.Begin(account); // Preserve exact current account encoding/owner guard.
        const auto captured=archive.CaptureCurrent(fvk.bytes,context.activation_height);
        Check(captured.revision==saved->revision && captured.metadata.Archive()==account.Archive() &&
            captured.metadata.Delivery()==account.Delivery() &&
            captured.metadata.ParentSnapshotRevision()==account.ParentSnapshotRevision());
        Check(captured.archive.size()==cursor.Remaining()&&captured.archive.size()<=inventory.size());
        for(const auto& archived:captured.archive){
            const auto& record=archived.record;
            // Archive IDs differ; requests belong to the original account.
            ValidateBoundRequests(record.operation,identity,profile);
            owner.ValidateShieldHistories(record.operation);
            const Locator record_locator{archived.identity.wallet_id,archived.identity.account};
            const auto found=inventory.find(record_locator);
            Check(found!=inventory.end()&&found->second==record.revision&&authenticated.insert(record_locator).second);
            archive_revisions.emplace_back(record_locator.first,record.revision);
            finished.push_back(Finished(archived));
        }
        result.push_back({identity.account,{saved->revision,std::move(account)},std::move(archive_revisions),std::move(finished)});
    }
    if(result.empty()&&!allow_empty)throw std::runtime_error("Wallet recovery account baseline reconciliation required");
    Check(authenticated.size()==inventory.size());
    return result;
}
void OrchardAccountDelivery::Owner::ValidateRetainedInventory(const std::vector<OrchardAccountDelivery::Enrolled>& accounts,const RuntimeAccountReplay& view){
    struct Statement {sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);}} table,rows;
    auto* db=lease->Database();
    Check(sqlite3_prepare_v2(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name='orchard_wallet_retained'",-1,&table.p,nullptr)==SQLITE_OK);
    const int present=sqlite3_step(table.p);
    if(present==SQLITE_DONE){Check(catalog&&catalog->accounts.empty());return;}
    Check(present==SQLITE_ROW&&sqlite3_step(table.p)==SQLITE_DONE);
    Check(sqlite3_prepare_v2(db,"SELECT wallet_id,account,revision FROM orchard_wallet_retained ORDER BY wallet_id,account,revision",-1,&rows.p,nullptr)==SQLITE_OK);
    size_t count=0;int rc;
    while((rc=sqlite3_step(rows.p))==SQLITE_ROW){
        Check(++count<=65536&&sqlite3_column_type(rows.p,0)==SQLITE_BLOB&&sqlite3_column_bytes(rows.p,0)==32);
        Check(sqlite3_column_type(rows.p,1)==SQLITE_INTEGER&&sqlite3_column_type(rows.p,2)==SQLITE_INTEGER);
        const auto account=sqlite3_column_int64(rows.p,1),revision=sqlite3_column_int64(rows.p,2);
        Check(account>=0&&account<0x80000000LL&&revision>0);
        auto retained_identity=identity;retained_identity.account=static_cast<uint32_t>(account);
        const auto* bytes=static_cast<const uint8_t*>(sqlite3_column_blob(rows.p,0));Check(bytes);std::copy_n(bytes,32,retained_identity.wallet_id.begin());
        // Current inventory has already authenticated all normal and reached
        // archive owners. ReadRetained also requires a current authenticated
        // envelope and a strictly earlier revision; orphan history refuses.
        orchard::WalletSnapshotStore retained(db,retained_identity,seed->Bytes());
        (void)retained.ReadRetained(static_cast<uint64_t>(revision));
    }
    Check(rc==SQLITE_DONE);
    size_t predecessors=0;const auto context=view.Profile();
    for(const auto& enrolled:accounts){
        auto account_identity=identity;account_identity.account=enrolled.number;
        const auto keys=orchard::WalletKeys::FromSeed(seed->Bytes(),enrolled.number);ViewingKey viewing(keys);
        orchard::WalletSnapshotStore snapshots(db,account_identity,seed->Bytes());
        auto revision=enrolled.state.account.ParentSnapshotRevision();auto upper=enrolled.state.revision;
        while(revision){
            Check(++predecessors<=65536&&revision<upper);const auto parent=snapshots.ReadRetained(revision);
            const auto receipt=OrchardAccountState::ReadDeliveryMetadata(parent.state,context.domain,viewing.bytes,context.activation_height,view.Point({}).checkpoint.block_hash);
            const auto point=view.Point({receipt.sequence,receipt.digest});
            const auto restored=OrchardAccountState::Restore(parent.state,context.domain,viewing.bytes,context.activation_height,point.checkpoint,point.lookups);
            ValidateBoundRequests(restored.Operations(),account_identity,
                {context.domain,context.activation_height,account_identity.account});
            ValidateShieldHistories(restored.Operations());
            upper=revision;revision=restored.ParentSnapshotRevision();
        }
    }
}
std::vector<OrchardAccountDelivery::Enrolled> OrchardAccountDelivery::ReadEnrolledForReplay(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view){
    const auto context=view.Profile();
    const Profile profile{context.domain,context.activation_height,0};
    Owner owner(w,session,profile);Transaction tx(owner.lease->Database());
    auto result=owner.ReadInventory(view,false);tx.Commit();return result;
}
OrchardAccountDelivery::CatalogEnrolled OrchardAccountDelivery::ReadCatalogForReplay(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view){
    return ReadCatalogWithRestorePoints(w,session,view,[&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
OrchardAccountDelivery::CatalogEnrolled OrchardAccountDelivery::ReadCatalogWithRestorePoints(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    const auto context=view.Profile();
    const Profile profile{context.domain,context.activation_height,0};
    std::unique_ptr<Owner::CapturedCatalog> captured;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        captured=Owner::CaptureCatalog(w,session,profile);tx.Commit();
    }
    // All declared current, reached and retained payloads belong to the
    // captured snapshot. The standalone API restores with no owners of its
    // own; composite callers must also release their surrounding leases.
    auto result=captured->Restore(points);
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto fresh=Owner::CaptureCatalog(w,session,profile);
        captured->Recheck(*fresh);tx.Commit();
    }
    return result;
}
namespace {
// One remembered observation: the wallet's captured bytes and the catalog
// restored from them. Guarded by `mutex`, which is never held while restoring.
struct ObservedCatalog {
    std::mutex mutex;
    const WalletManager* wallet=nullptr;
    uint64_t session=0;
    uint256 origin;
    std::shared_ptr<const void> captured;   // an Owner::CapturedCatalog
    std::shared_ptr<const OrchardAccountDelivery::CatalogEnrolled> restored;
    // Moves on every forget (wallet locked, closed, switched). An observation
    // that captured before a forget must not store after it.
    uint64_t generation=0;
    std::atomic<uint64_t> restores{0};
};
ObservedCatalog& Observed(){static ObservedCatalog value;return value;}
}
void OrchardAccountDelivery::ForgetObservedCatalog(){
    auto& kept=Observed();std::lock_guard<std::mutex> lock(kept.mutex);
    ++kept.generation;kept.wallet=nullptr;kept.session=0;kept.captured.reset();kept.restored.reset();
#ifdef DINERO_SHIELDED_POOL
    ForgetDineroPoolScans();
#endif
}
uint64_t OrchardAccountDelivery::ObservedCatalogRestores(){return Observed().restores.load();}
std::shared_ptr<const OrchardAccountDelivery::CatalogEnrolled> OrchardAccountDelivery::ObserveCatalogForReplay(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view){
    const auto context=view.Profile();
    const Profile profile{context.domain,context.activation_height,0};
    const auto points=[&view](RuntimeOutboxCursor cursor){return view.Point(cursor);};
    const auto origin=points({}).checkpoint.block_hash;
    const auto capture=[&]{
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto captured=Owner::CaptureCatalog(w,session,profile);tx.Commit();
        return std::shared_ptr<const Owner::CapturedCatalog>(std::move(captured));
    };
    auto& kept=Observed();
    uint64_t generation;
    {std::lock_guard<std::mutex> lock(kept.mutex);generation=kept.generation;}
    std::shared_ptr<const Owner::CapturedCatalog> fresh;
    // A wallet that cannot be captured (locked, closed, replaced) keeps
    // nothing of an earlier observation in memory either.
    try{fresh=capture();}catch(...){ForgetObservedCatalog();throw;}
    {
        std::lock_guard<std::mutex> lock(kept.mutex);
        if(kept.wallet!=&w||kept.session!=session){
            // Another wallet or session: nothing remembered for it is offered.
            kept.wallet=nullptr;kept.session=0;kept.captured.reset();kept.restored.reset();
        }else if(kept.captured&&kept.restored&&kept.origin==origin){
            bool same=false;
            try{
                std::static_pointer_cast<const Owner::CapturedCatalog>(kept.captured)->Recheck(*fresh);
                // The same bytes restore to the same catalog on any view that
                // still holds each account's delivery point at its checkpoint.
                same=true;
                for(const auto& enrolled:kept.restored->accounts){
                    const auto receipt=enrolled.state.account.Delivery();
                    same=same&&points({receipt.sequence,receipt.digest}).checkpoint==enrolled.state.account.Scan().Checkpoint();
                }
            }catch(const std::exception&){same=false;}
            if(same)return kept.restored;
        }
    }
    // Restore with no wallet owner and without the memo lock, then confirm the
    // wallet still holds exactly what was restored (as ReadCatalogForReplay).
    auto restored=std::make_shared<const CatalogEnrolled>(fresh->Restore(points));
    ++kept.restores;
    {
        const auto again=capture();
        fresh->Recheck(*again);
    }
    std::lock_guard<std::mutex> lock(kept.mutex);
    // Forgotten since this observation began (the wallet was locked while it
    // restored): this caller still gets what it read while unlocked, but
    // nothing decrypted is left behind for anyone after the lock.
    if(kept.generation!=generation)return restored;
    kept.wallet=&w;kept.session=session;kept.origin=origin;kept.captured=fresh;kept.restored=restored;
    return restored;
}
void OrchardAccountDelivery::RememberCatalogRecovery(WalletManager& w,uint64_t session,
        const RuntimeAccountReplay& view,const CatalogEnrolled& state){
    const auto context=view.Profile();
    const Profile profile{context.domain,context.activation_height,0};
    const auto origin=view.Point({}).checkpoint.block_hash;
    uint64_t generation;
    {auto& memo=RecoveryMemo();std::lock_guard<std::mutex> lock(memo.mutex);generation=memo.generation;}
    std::shared_ptr<const Owner::CapturedCatalog> fresh;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        fresh=Owner::CaptureCatalog(w,session,profile);tx.Commit();
    }
    // The committed catalog must be exactly what a restore of these bytes
    // returns: the same catalog, the same accounts, each at the stored revision
    // with byte-identical current state and the archive records reached from
    // it (as Restore derives them). Anything else, e.g. a write between the
    // commit and this capture or an archive the commit changed, is not
    // remembered; the next plan restores as before.
    bool exact=fresh->ownership.catalog==state.catalog&&
        fresh->bytes.size()==state.accounts.size()&&fresh->ownership.accounts.size()==state.accounts.size();
    for(size_t i=0;exact&&i<state.accounts.size();++i){
        const auto& stored=fresh->bytes[i]->current;const auto& enrolled=state.accounts[i];
        std::vector<std::pair<orchard::Hash,uint64_t>> archives;
        for(const auto& record:fresh->ownership.accounts[i].current.archive)
            archives.emplace_back(record.identity.wallet_id,record.record.revision);
        exact=fresh->ownership.accounts[i].entry.account==enrolled.number&&stored.revision==enrolled.state.revision&&
            archives==enrolled.archive_revisions&&SameWalletStateBytes(stored.state,enrolled.state.account.Encode());
    }
    if(!exact){ForgetCatalogRecovery();return;}
    const auto remembered=std::make_shared<const CatalogEnrolled>(state);
    auto& memo=RecoveryMemo();std::lock_guard<std::mutex> lock(memo.mutex);
    if(memo.generation!=generation)return; // cleared (locked, switched) since capture
    memo.wallet=&w;memo.session=session;memo.origin=origin;memo.captured=fresh;memo.restored=remembered;
    // Readers of the same bytes get it too, instead of restoring it themselves.
    // Stored under the memo lock, so a clear cannot run between the two.
    auto& kept=Observed();std::lock_guard<std::mutex> observed(kept.mutex);
    kept.wallet=&w;kept.session=session;kept.origin=origin;kept.captured=fresh;kept.restored=remembered;
}
void OrchardAccountDelivery::ForgetCatalogRecovery(){
    auto& memo=RecoveryMemo();std::lock_guard<std::mutex> lock(memo.mutex);
    ++memo.generation;memo.wallet=nullptr;memo.session=0;memo.captured.reset();memo.restored.reset();
    CheckedStates::Instance().Clear();
}
uint64_t OrchardAccountDelivery::CatalogRecoveryRestores(){return RecoveryMemo().restores.load();}
uint64_t OrchardAccountDelivery::CatalogRecoveryGeneration(){
    auto& memo=RecoveryMemo();std::lock_guard<std::mutex> lock(memo.mutex);return memo.generation;
}
uint64_t OrchardAccountDelivery::CatalogCaptures() noexcept{return Owner::captures.load();}
uint64_t OrchardAccountDelivery::OldStatesRestored() noexcept{return Owner::old_states_restored.load();}
void OrchardAccountDelivery::VerifyCatalogRecoveryReuseForTest(bool on){RecoveryMemo().verify.store(on);}
namespace {
// Decrypted catalogs (viewing keys, notes) must not outlive the unlock or the
// wallet session that produced them.
[[maybe_unused]] const bool kForgetCatalogsOnLock=(WalletManager::SetDecryptedViewsClearedHook([]() noexcept {
    try{OrchardAccountDelivery::ForgetCatalogRecovery();OrchardAccountDelivery::ForgetObservedCatalog();}catch(...){}
}),true);
}
OrchardAccountDelivery::CatalogEnrolled OrchardAccountDelivery::ReadCatalogForReplayInTransaction(
        WalletManager& w,uint64_t session,const RuntimeAccountReplay& view){
    const auto context=view.Profile();
    const Profile profile{context.domain,context.activation_height,0};
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session);
    Check(lease->Database()&&!sqlite3_get_autocommit(lease->Database()));
    std::optional<OrchardAccountCatalog::Snapshot> catalog;
    {
        auto seed=lease->CopyRecoverySeed(session);
        catalog=OrchardAccountCatalog::Read(lease->Database(),seed->Bytes());
        Check(catalog&&catalog->Covers({profile.account,static_cast<uint8_t>(profile.domain.network_code),profile.domain.genesis_wire,profile.domain.branch_id,profile.activation}));
        (void)ExistingIdentity(lease->Database(),profile,!catalog->accounts.empty());
    }
    if(catalog->accounts.empty()){
        // Genuinely empty catalogs may predate storage schema. Do not construct
        // a WalletSnapshotStore or run DDL just to report known emptiness.
        const auto exists=[&](const char* name){
            struct Statement {sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);}} q;
            Check(sqlite3_prepare_v2(lease->Database(),"SELECT 1 FROM sqlite_master WHERE type='table' AND name=?",-1,&q.p,nullptr)==SQLITE_OK);
            Check(sqlite3_bind_text(q.p,1,name,-1,SQLITE_STATIC)==SQLITE_OK);const int rc=sqlite3_step(q.p);
            if(rc==SQLITE_DONE)return false;
            Check(rc==SQLITE_ROW&&sqlite3_step(q.p)==SQLITE_DONE);return true;
        };
        const bool schema=exists("orchard_wallet_schema"),rows=exists("orchard_wallet_snapshots"),retained=exists("orchard_wallet_retained");
        Check((!schema&&!rows&&!retained)||(schema&&rows&&retained));
        if(schema){
            struct Statement {sqlite3_stmt* p=nullptr;~Statement(){sqlite3_finalize(p);}} version;
            Check(sqlite3_prepare_v2(lease->Database(),"SELECT version FROM orchard_wallet_schema WHERE id=1",-1,&version.p,nullptr)==SQLITE_OK);
            Check(sqlite3_step(version.p)==SQLITE_ROW&&sqlite3_column_type(version.p,0)==SQLITE_INTEGER&&sqlite3_column_int64(version.p,0)==1&&sqlite3_step(version.p)==SQLITE_DONE);
            for(const auto* sql:{"SELECT 1 FROM orchard_wallet_snapshots","SELECT 1 FROM orchard_wallet_retained"}){
                Statement q;Check(sqlite3_prepare_v2(lease->Database(),sql,-1,&q.p,nullptr)==SQLITE_OK);Check(sqlite3_step(q.p)==SQLITE_DONE);
            }
        }
        CatalogEnrolled result{std::move(*catalog),{}};return result;
    }
    Owner owner(w,session,profile,true);auto accounts=owner.ValidateCatalogInventory(profile,view);
    Check(owner.catalog==catalog);CatalogEnrolled result{std::move(*catalog),std::move(accounts)};
    return result;
}
std::vector<OrchardAccountDelivery::Enrolled> OrchardAccountDelivery::Owner::ValidateCatalogInventory(
        const OrchardAccountDelivery::Profile& p,const RuntimeAccountReplay& view){
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    catalog=OrchardAccountCatalog::Read(lease->Database(),seed->Bytes());
    Check(catalog&&catalog->Covers({p.account,static_cast<uint8_t>(p.domain.network_code),p.domain.genesis_wire,p.domain.branch_id,p.activation}));
    // First genuine creation is between schema initialization and its first
    // retained write here. Keep that existing empty-catalog initialization
    // owner; established catalogs must have the complete read-only schema.
    std::optional<OrchardOwnershipInventory::Snapshot> ownership;
    if(!catalog->accounts.empty()) {
        ownership=OrchardOwnershipInventory::Read(lease->Database(),seed->Bytes());
        Check(ownership->catalog==*catalog&&ownership->wallet_id==identity.wallet_id);
        for(const auto& account:ownership->accounts)ValidateCatalogRequests(account);
    }
    auto inventory=ReadInventory(view,true);Check(inventory.size()==catalog->accounts.size());
    if(ownership) {
        Check(ownership->accounts.size()==inventory.size());
        for(size_t i=0;i<inventory.size();++i)
            Check(ownership->accounts[i].entry.account==inventory[i].number&&
                  ownership->accounts[i].current.revision==inventory[i].state.revision);
    }
    for(size_t i=0;i<inventory.size();++i){
        const auto& entry=catalog->accounts[i];
        Check(entry.account==inventory[i].number&&entry.network==p.domain.network_code&&entry.genesis==p.domain.genesis_wire&&
            entry.branch==p.domain.branch_id&&entry.activation==p.activation);
    }
    ValidateRetainedInventory(inventory,view);return inventory;
}
namespace {
// The notes a spend takes for `required` (amounts plus fee) and the size of
// the transaction that results. Larger notes first, stable tie break, at most
// the action limit. Nothing here reserves or writes. nullopt: the unreserved
// notes cannot cover `required` within the limit.
struct SpendShape {
    std::vector<const ScannedOrchardNote*> notes;
    uint64_t selected=0;
    bool change=false;
    uint32_t actions=0;
    uint64_t virtual_size=0;
};
std::optional<SpendShape> SizeSpendForIntent(const OrchardAccountState& account,const std::set<orchard::Hash>& reserved,
        size_t payments,std::span<const orchard::TransparentOutput> outputs,uint64_t required,uint64_t fee){
    struct Candidate{const ScannedOrchardNote* note;orchard::Hash nullifier;};std::vector<Candidate> candidates;
    for(const auto& note:account.Scan().Notes()){
        Check(note.note&&note.witness);orchard::Hash nullifier{};
        std::copy_n(note.note->Facts().nullifier,nullifier.size(),nullifier.begin());
        if(!reserved.contains(nullifier))candidates.push_back({&note,nullifier});
    }
    // Bounded action count: prefer larger existing notes, with a stable tie
    // break. An insufficient bounded selection refuses; no partial reservation.
    std::sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){
        const auto av=a.note->note->Facts().amount,bv=b.note->note->Facts().amount;
        return av!=bv?av>bv:a.nullifier<b.nullifier;
    });
    SpendShape shape;
    for(const auto& candidate:candidates){
        if(shape.selected>=required||shape.notes.size()==DINERO_ORCHARD_V1_MAX_ACTIONS)break;
        const auto amount=candidate.note->note->Facts().amount;
        Check(amount<=orchard::kMaxMoneyUna-shape.selected);shape.selected+=amount;
        shape.notes.push_back(candidate.note);
    }
    if(shape.selected<required||shape.notes.empty())return std::nullopt;
    shape.change=shape.selected>required;
    const size_t recipients=payments+(shape.change?1:0);
    if(recipients>DINERO_ORCHARD_V1_MAX_ACTIONS)return std::nullopt;
    shape.actions=static_cast<uint32_t>(std::max<size_t>({shape.notes.size(),recipients,2}));
    shape.virtual_size=orchard::InputlessEnvelopeBytes({outputs.begin(),outputs.end()},fee,shape.actions);
    return shape;
}
}
OrchardAccountDelivery::SpendFeeEstimate OrchardAccountDelivery::EstimateSpendFee(const CatalogEnrolled& inventory,
        uint32_t number,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,double min_fee_rate){
    Check((!payments.empty()||!outputs.empty())&&payments.size()<=DINERO_ORCHARD_V1_MAX_ACTIONS);
    uint64_t amounts=0;
    const auto add=[&](uint64_t amount){Check(amount>0&&amount<=orchard::kMaxMoneyUna-amounts);amounts+=amount;};
    for(const auto& payment:payments)add(payment.amount_una);
    for(const auto& output:outputs)add(output.amount_una);
    const Enrolled* requested=nullptr;
    // Notes held by every saved operation of every account are not available,
    // exactly as the queue path counts them.
    std::set<orchard::Hash> reserved;
    for(const auto& enrolled:inventory.accounts){
        if(enrolled.number==number)requested=&enrolled;
        for(const auto& [operation,entry]:enrolled.state.account.Operations().Entries())
            for(const auto& nullifier:entry.nullifiers)reserved.insert(nullifier);
    }
    if(!requested)throw std::runtime_error("Orchard account not found");
    // Start from no fee and raise it to what the resulting size needs, until
    // a fee covers the size it itself produces. The fee only rises, and the
    // size is bounded by the action limit, so this ends; the bound below is a
    // guard, not an expectation.
    uint64_t fee=0;
    for(int round=0;round<4*int(DINERO_ORCHARD_V1_MAX_ACTIONS)+8;++round){
        if(fee>orchard::kMaxMoneyUna-amounts)throw OrchardInsufficientForFee();
        const auto shape=SizeSpendForIntent(requested->state.account,reserved,payments.size(),outputs,amounts+fee,fee);
        if(!shape)throw OrchardInsufficientForFee();
        try{
            RequireOrchardFeeRate(fee,shape->virtual_size,min_fee_rate);
            return {fee,shape->virtual_size,shape->actions,requested->state.revision};
        }catch(const OrchardFeeBelowMinimum& below){
            Check(below.RequiredFeeUna()>fee);fee=below.RequiredFeeUna();
        }
    }
    throw std::runtime_error("Orchard fee estimate did not settle");
}
void RequireOrchardFeeRate(uint64_t fee,uint64_t vsize,double min_fee_rate){
    if(!(min_fee_rate>0.0))return;
    Check(vsize>0);
    // Admission refuses when fee/vsize < floor; use that exact comparison.
    const auto meets=[&](uint64_t f){return !(static_cast<double>(f)/static_cast<double>(vsize)<min_fee_rate);};
    if(meets(fee))return;
    auto needed=static_cast<uint64_t>(std::ceil(min_fee_rate*static_cast<double>(vsize)));
    while(!meets(needed))++needed;
    while(needed>0&&meets(needed-1))--needed;
    throw OrchardFeeBelowMinimum(needed,vsize);
}
std::optional<uint64_t> ShieldVirtualSizeBound(std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::TransparentOutput> outputs,size_t payments,uint64_t fee){
    Check(payments>0&&payments<=DINERO_ORCHARD_V1_MAX_ACTIONS);
    // What SignShieldInput produces: one 64-byte signature for a taproot coin;
    // a DER signature (at most 72 bytes) with its hash-type byte, and a
    // 33-byte public key, for a witness-v0 key-hash coin.
    std::vector<orchard::EnvelopeInput> bare,signed_inputs;bare.reserve(inputs.size());signed_inputs.reserve(inputs.size());
    for(const auto& input:inputs){
        const auto& script=input.script_pub_key;
        std::vector<std::vector<uint8_t>> witness;
        if(script.size()==34&&script[0]==0x51&&script[1]==0x20)witness={std::vector<uint8_t>(64)};
        else if(script.size()==22&&script[0]==0&&script[1]==20)witness={std::vector<uint8_t>(73),std::vector<uint8_t>(33)};
        else return std::nullopt;
        bare.push_back({input.txid_wire,input.output_index,input.sequence,{},{}});
        signed_inputs.push_back({input.txid_wire,input.output_index,input.sequence,{},std::move(witness)});
    }
    const std::vector<orchard::TransparentOutput> transparent(outputs.begin(),outputs.end());
    // A bundle has at least two actions; a shield spends no note.
    const auto actions=static_cast<uint32_t>(std::max<size_t>(payments,2));
    try{
        const uint64_t weight=3*uint64_t(orchard::EnvelopeBytesForActions(bare,transparent,fee,actions))+
            uint64_t(orchard::EnvelopeBytesForActions(signed_inputs,transparent,fee,actions));
        return (weight+3)/4;
    }catch(const std::invalid_argument&){
        // Above the size of a transaction: about 780 coins, fewer for key-hash
        // coins or with several private recipients.
        if(inputs.size()<400)throw;
        throw std::runtime_error("Too many coins for one deposit. Nothing was sent. Deposit a smaller amount, and the rest with another deposit.");
    }
}
void RequireShieldFeeRateBeforeChange(std::span<const orchard::ResolvedInput> inputs,bool has_change,
        size_t payments,uint64_t fee,double min_fee_rate){
    if(!(min_fee_rate>0.0))return;
    std::vector<orchard::TransparentOutput> outputs;
    if(has_change){std::vector<uint8_t> script(34,0);script[0]=0x51;script[1]=0x20;outputs.push_back({1,std::move(script)});}
    if(const auto size=ShieldVirtualSizeBound(inputs,outputs,payments,fee))RequireOrchardFeeRate(fee,*size,min_fee_rate);
}
uint64_t OrchardVirtualSize(const orchard::TransactionEnvelope& envelope){
    const uint64_t weight=3*uint64_t(envelope.TxidPreimage().size())+uint64_t(envelope.CanonicalBytes().size());
    return (weight+3)/4;
}
std::string OrchardAccountDelivery::ExportViewingKeyText(WalletManager& w,uint64_t session,uint32_t account){
    Check(account<0x80000000);
    auto lease=w.AcquireDatabaseLease();
    Check(lease->Session()==session&&lease->Database());
    lease->RequireOrchardWalletReady();
    // A locked wallet refuses here; the key exists only as derived from the seed.
    auto seed=lease->CopyRecoverySeed(session);
    std::optional<uint8_t> network;
    {
        Transaction tx(lease->Database());
        const auto catalog=OrchardAccountCatalog::Read(lease->Database(),seed->Bytes());
        if(catalog)for(const auto& entry:catalog->accounts)if(entry.account==account)network=entry.network;
        tx.Commit();
    }
    if(!network)throw OrchardAccountNotFound();
    Check(*network<=2);
    const Owner::ViewingKey viewing(orchard::WalletKeys::FromSeed(seed->Bytes(),account));
    return orchard::EncodeViewingKey(viewing.bytes,static_cast<orchard::WalletNetwork>(*network));
}
OrchardAccountDelivery::IssuedReceiver OrchardAccountDelivery::IssueCatalogReceiverForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,orchard::WalletScope scope){
    return IssueCatalogWithRestorePoints(w,session,p,view,scope,false,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
OrchardAccountDelivery::IssuedReceiver OrchardAccountDelivery::CreateAccountForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view){
    return IssueCatalogWithRestorePoints(w,session,p,view,orchard::WalletScope::External,true,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
OrchardAccountDelivery::IssuedReceiver OrchardAccountDelivery::IssueCatalogWithRestorePoints(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        orchard::WalletScope scope,bool creating,const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(bool(points)&&p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0&&
        (scope==orchard::WalletScope::External||scope==orchard::WalletScope::Internal));
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    std::unique_ptr<Owner::CapturedCatalog> captured;
    std::unique_ptr<Owner::ViewingKey> viewing;
    orchard::WalletStorageIdentity identity;
    std::optional<uint32_t> fresh_birth;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        captured=Owner::CaptureCatalog(w,session,p);
        // Derive only viewing authority while the existing seed is pinned.
        // No first-account schema or new identity is initialized by capture.
        auto seed=lease->CopyRecoverySeed(session);
        // Orchard accounts currently derive their viewing/spending authority
        // only from this pinned seed. Transparent and P2MR imports do not add
        // Orchard keys, so their ordinary-history guard is separate.
        fresh_birth=lease->SealedFreshBirthHeight(session);
        const auto keys=orchard::WalletKeys::FromSeed(seed->Bytes(),p.account);
        viewing=std::make_unique<Owner::ViewingKey>(keys);
        identity=ExistingIdentity(lease->Database(),p,false);tx.Commit();
    }
    const auto inventory=captured->Restore(points);
    const auto found=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),
        [&](const auto& entry){return entry.number==p.account;});
    Check(creating?found==inventory.accounts.end():found!=inventory.accounts.end());
    auto expected_catalog=inventory.catalog;
    if(creating){
        // Bounded retention shares one row budget across accounts (v8.2.4).
        Check(scope==orchard::WalletScope::External&&expected_catalog.accounts.size()<OrchardAccountCatalog::kMaxAccounts&&
            expected_catalog.accounts.size()<kMaxRetainedAccounts&&
            expected_catalog.revision<uint64_t(INT64_MAX));
        expected_catalog.accounts.push_back({p.account,static_cast<uint8_t>(p.domain.network_code),
            p.domain.genesis_wire,p.domain.branch_id,p.activation});
        std::sort(expected_catalog.accounts.begin(),expected_catalog.accounts.end(),
            [](const auto& a,const auto& b){return a.account<b.account;});++expected_catalog.revision;
    }
    auto account=[&]{
        if(!creating)return found->state.account;
        const auto origin=points({});
        const bool post_activation=origin.checkpoint.height>=p.activation;
        // A generated catalog alone does not prove the seed was born after a
        // late snapshot: an older generated seed may already own Orchard notes.
        // Only the seed- and wallet-identity-sealed creation height permits an
        // empty scan at the authenticated snapshot frontier. Every other seed
        // scans the complete verified activation prefix before issuance.
        const bool new_after_origin=post_activation&&inventory.catalog.generated&&
            fresh_birth&&*fresh_birth>=origin.checkpoint.height;
        auto initial=[&]{
            if(new_after_origin)return OrchardAccountState::BeginFreshAtCheckpoint(
                p.domain,viewing->bytes,p.activation,origin.checkpoint);
            const auto activation=view.ActivationOrigin().checkpoint;
            Check(activation.height+1==p.activation);
            auto state=OrchardAccountState::Begin(
                p.domain,viewing->bytes,p.activation,activation.block_hash);
            for(uint32_t height=p.activation;height<=view.ActivationPrefixHeight();++height){
                const auto step=view.PrefixStep(height);
                state=state.Advance(step.context,*step.block,*step.state,*step.authorizations);
            }
            return state;
        }();
        Check(initial.Scan().Checkpoint()==origin.checkpoint);
        return OrchardAccountState::Restore(initial.Encode(),p.domain,viewing->bytes,
            p.activation,origin.checkpoint,origin.lookups);
    }();
    auto issued=account.IssueReceiver(scope);auto encoded=issued.first.Encode();
    const auto expected_revision=creating?0:found->state.revision;
    Check(expected_revision<uint64_t(INT64_MAX));
    IssuedReceiver result{expected_revision+1,issued.second.EncodeAddress(identity.network),account.NextReceiverIndex(scope)};
    const auto index=creating?size_t{0}:static_cast<size_t>(found-inventory.accounts.begin());
    if(!creating){
        auto& bytes=*captured->bytes[index];
        Check(captured->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
        bytes.retained.reserve(bytes.retained.size()+1);
    }
    // No Point/Event/body/proof/account restoration callback occurs after
    // reacquiring the writer. The result remains private until checked COMMIT.
    auto lease=w.AcquireDatabaseLease();
    Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
    RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,p);captured->Recheck(*fresh);}
    {
        Owner owner(w,session,p,true,creating);
        Check(Owner::CapturedCatalog::SameIdentity(identity,owner.identity)&&
            CRYPTO_memcmp(viewing->bytes.data(),owner.fvk.bytes.data(),viewing->bytes.size())==0);
        Check(owner.store.StageReplaceRetaining(expected_revision,encoded)==result.revision);
        if(creating){
            const OrchardAccountCatalog::Entry entry{p.account,static_cast<uint8_t>(p.domain.network_code),
                p.domain.genesis_wire,p.domain.branch_id,p.activation};
            Check(OrchardAccountCatalog::StageAppend(lease->Database(),owner.seed->Bytes(),inventory.catalog.revision,entry)==expected_catalog.revision);
        }
    }
    auto fresh=Owner::CaptureCatalog(w,session,p);
    if(creating){
        Check(fresh->ownership.catalog==expected_catalog&&fresh->ownership.current_rows==captured->ownership.current_rows+1&&
            fresh->ownership.retained_rows==captured->ownership.retained_rows&&fresh->bytes.size()==captured->bytes.size()+1);
        const auto row=std::find_if(fresh->ownership.accounts.begin(),fresh->ownership.accounts.end(),
            [&](const auto& entry){return entry.entry.account==p.account;});Check(row!=fresh->ownership.accounts.end());
        const auto added=static_cast<size_t>(row-fresh->ownership.accounts.begin());const auto& bytes=*fresh->bytes[added];
        Check(Owner::CapturedCatalog::SameIdentity(identity,row->identity)&&bytes.current.revision==1&&
            Owner::CapturedCatalog::Equal(bytes.current.state,encoded)&&bytes.retained.empty()&&bytes.archives.empty()&&
            CRYPTO_memcmp(viewing->bytes.data(),bytes.viewing.bytes.data(),viewing->bytes.size())==0);
        // Remove only the verified new owner from this temporary post-write
        // comparison, so every prior owner still requires exact byte equality.
        fresh->bytes.erase(fresh->bytes.begin()+added);fresh->ownership.accounts.erase(row);
        fresh->ownership.catalog=inventory.catalog;--fresh->ownership.current_rows;
    }else{
        auto& bytes=*captured->bytes[index];bytes.retained.push_back(std::move(bytes.current));
        bytes.current={result.revision,std::move(encoded)};++captured->ownership.retained_rows;
    }
    captured->Recheck(*fresh);tx.Commit();return result;
}
namespace {
// One row per operation signed by a binary that keeps this record.
// sent: 0 = never admitted, 1 = admitted at least once (never goes back),
// 2 = cancelled while never admitted: must never be handed to anything.
// attempts: submissions started whose outcome is not recorded yet.
// An operation with NO row was signed by an earlier binary: unknown.
constexpr const char* kSubmissionTable=
    "CREATE TABLE IF NOT EXISTS orchard_submission_v1(operation_id BLOB PRIMARY KEY CHECK(length(operation_id)=32),"
    "sent INTEGER NOT NULL,attempts INTEGER NOT NULL) WITHOUT ROWID";
// Operations that were let go of because no block can take them any more. The
// history row of a signed shield stays (retained snapshots are checked against
// it), so this is what tells it from a payment that is still waiting.
constexpr const char* kExpiredTable=WalletManager::kExpiredPaymentTable;
struct SubmissionStatement {
    sqlite3_stmt* p=nullptr;
    SubmissionStatement(sqlite3* db,const char* sql){Check(sqlite3_prepare_v2(db,sql,-1,&p,nullptr)==SQLITE_OK);}
    ~SubmissionStatement(){sqlite3_finalize(p);}
    void Id(const orchard::Hash& id){Check(sqlite3_bind_blob(p,1,id.data(),int(id.size()),SQLITE_TRANSIENT)==SQLITE_OK);}
    void Done(){Check(sqlite3_step(p)==SQLITE_DONE);}
};
struct SubmissionRow { bool sent; int64_t attempts; bool cancelled; };
std::optional<SubmissionRow> SubmissionRead(sqlite3* db,const orchard::Hash& id){
    {
        SubmissionStatement table(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name='orchard_submission_v1'");
        const int rc=sqlite3_step(table.p);Check(rc==SQLITE_ROW||rc==SQLITE_DONE);
        if(rc==SQLITE_DONE)return std::nullopt;
    }
    SubmissionStatement q(db,"SELECT sent,attempts FROM orchard_submission_v1 WHERE operation_id=?");q.Id(id);
    const int rc=sqlite3_step(q.p);Check(rc==SQLITE_ROW||rc==SQLITE_DONE);
    if(rc==SQLITE_DONE)return std::nullopt;
    const auto sent=sqlite3_column_int64(q.p,0),attempts=sqlite3_column_int64(q.p,1);
    Check((sent==0||sent==1||sent==2)&&attempts>=0);return SubmissionRow{sent==1,attempts,sent==2};
}
OrchardAccountDelivery::ExpiredOperation ExpiredRow(const orchard::Hash& id,const OrchardOperationQueue::Entry& entry){
    OrchardAccountDelivery::ExpiredOperation row;row.id=id;row.shield=entry.shield_request||entry.shield_ready_time;
    if(entry.phase!=OrchardOperationQueue::Phase::Ready)return row;
    const auto wire=orchard::TransactionEnvelope::DecodeExact(entry.transaction).Txid();uint256 txid;
    std::copy(wire.begin(),wire.end(),txid.begin());row.txid=txid.GetHex();return row;
}
std::vector<OrchardAccountDelivery::ExpiredOperation> Expired(const OrchardAccountState& before,const OrchardAccountState& after){
    std::vector<OrchardAccountDelivery::ExpiredOperation> result;
    for(const auto& [id,entry]:before.Operations().Entries())
        if(!after.Operations().Entries().contains(id))result.push_back(ExpiredRow(id,entry));
    return result;
}
void RecordExpiredInTransaction(sqlite3* db,uint32_t account,const std::vector<OrchardAccountDelivery::ExpiredOperation>& expired){
    if(expired.empty())return;
    Check(db&&!sqlite3_get_autocommit(db));Exec(db,kExpiredTable);
    for(const auto& row:expired){
        SubmissionStatement q(db,"INSERT OR IGNORE INTO orchard_expired_v1(operation_id,account,shield,txid) VALUES(?,?,?,?)");
        q.Id(row.id);
        Check(sqlite3_bind_int64(q.p,2,account)==SQLITE_OK&&sqlite3_bind_int(q.p,3,row.shield)==SQLITE_OK&&
            sqlite3_bind_text(q.p,4,row.txid.data(),int(row.txid.size()),SQLITE_TRANSIENT)==SQLITE_OK);q.Done();
    }
}
// In the transaction that makes the operation signed: it exists as signed
// and has never been handed to anything.
void RecordSignedInTransaction(sqlite3* db,const orchard::Hash& id){
    Check(db&&!sqlite3_get_autocommit(db)&&id!=orchard::Hash{});
    Exec(db,kSubmissionTable);
    SubmissionStatement q(db,"INSERT OR IGNORE INTO orchard_submission_v1(operation_id,sent,attempts) VALUES(?,0,0)");q.Id(id);q.Done();
}
}
void OrchardAccountDelivery::RecordSubmissionAttempt(WalletManager& w,uint64_t session,const orchard::Hash& id){
    Check(id!=orchard::Hash{});
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    auto* db=lease->Database();Transaction tx(db);
    Exec(db,kSubmissionTable);
    // A cancelled operation is never sent: refuse before the caller submits.
    if(const auto row=SubmissionRead(db,id);row&&row->cancelled)
        throw OrchardOperationNotCancellable(OrchardOperationNotCancellable::Code::Cancelled);
    // Every attempt in flight is counted, so that one attempt's refusal cannot
    // clear another's. An operation with no row was signed by an earlier
    // binary: what it did with it is unknown, so it is recorded as sent.
    SubmissionStatement q(db,"INSERT INTO orchard_submission_v1(operation_id,sent,attempts) VALUES(?,1,1) "
        "ON CONFLICT(operation_id) DO UPDATE SET attempts=attempts+1");q.Id(id);q.Done();
    const auto row=SubmissionRead(db,id);Check(row&&row->attempts>0);tx.Commit();
}
void OrchardAccountDelivery::RecordSubmissionOutcome(WalletManager& w,uint64_t session,const orchard::Hash& id,bool may_have_left){
    Check(id!=orchard::Hash{});
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    auto* db=lease->Database();Transaction tx(db);
    Exec(db,kSubmissionTable);
    if(may_have_left){
        // Never depends on the row still being there: an admission is always recorded.
        SubmissionStatement q(db,"INSERT INTO orchard_submission_v1(operation_id,sent,attempts) VALUES(?,1,0) "
            "ON CONFLICT(operation_id) DO UPDATE SET sent=1,attempts=max(attempts-1,0)");q.Id(id);q.Done();
        // (An attempt on a cancelled operation is refused before submission, so none reaches here.)
    }else{
        // This attempt is over. Nothing else changes: "never admitted" was
        // recorded when the operation was signed, and "sent" is never undone.
        SubmissionStatement q(db,"UPDATE orchard_submission_v1 SET attempts=max(attempts-1,0) WHERE operation_id=?");q.Id(id);q.Done();
    }
    tx.Commit();
}
bool OrchardAccountDelivery::SubmissionMayHaveLeft(WalletManager& w,uint64_t session,const orchard::Hash& id){
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    auto* db=lease->Database();Transaction tx(db);
    const auto row=SubmissionRead(db,id);tx.Commit();
    // Known not to have left only when this binary signed it, never saw it
    // admitted, and has no attempt whose outcome is unrecorded.
    return !row||row->sent||row->cancelled||row->attempts>0;
}
std::vector<OrchardAccountDelivery::ExpiredOperation> OrchardAccountDelivery::ReadExpired(
        WalletManager& w,uint64_t session,uint32_t account){
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    auto* db=lease->Database();std::vector<ExpiredOperation> result;
    if(!WalletManager::tableExists(db,"orchard_expired_v1"))return result;
    SubmissionStatement q(db,"SELECT operation_id,shield,txid FROM orchard_expired_v1 WHERE account=? ORDER BY operation_id");
    Check(sqlite3_bind_int64(q.p,1,account)==SQLITE_OK);
    int rc;
    while((rc=sqlite3_step(q.p))==SQLITE_ROW){
        auto& row=result.emplace_back();Check(sqlite3_column_bytes(q.p,0)==int(row.id.size()));
        std::memcpy(row.id.data(),sqlite3_column_blob(q.p,0),row.id.size());
        row.shield=sqlite3_column_int(q.p,1)!=0;
        row.txid=reinterpret_cast<const char*>(sqlite3_column_text(q.p,2));
    }
    Check(rc==SQLITE_DONE);return result;
}
static std::string TxidText(const orchard::ResolvedInput& input){
    uint256 id;std::copy(input.txid_wire.begin(),input.txid_wire.end(),id.begin());return id.GetHex();
}
std::vector<std::pair<uint32_t,orchard::Hash>> OrchardAccountDelivery::ReadDepositsSpending(
        WalletManager& w,uint64_t session,const std::set<std::string>& lost){
    std::vector<std::pair<uint32_t,orchard::Hash>> result;
    if(lost.empty()||w.isWalletLocked())return result;
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    Transaction tx(lease->Database());
    const auto seed=lease->CopyRecoverySeed(session);
    for(const auto& held:OrchardOwnershipInventory::ReadCurrentInputs(lease->Database(),seed->Bytes())){
        const std::pair deposit(held.account,held.operation);
        if(lost.contains(TxidText(held.input))&&(result.empty()||result.back()!=deposit))result.push_back(deposit);
    }
    tx.Commit();return result;
}
std::set<std::string> CoinsHeldByDeposits(WalletManager& w) noexcept {
    try{
        auto lease=w.AcquireDatabaseLease();auto* db=lease->Database();
        std::set<std::string> result;
        if(!db||w.isWalletLocked())return result;
        Transaction tx(db);
        const auto seed=lease->CopyRecoverySeed(lease->Session());
        for(const auto& held:OrchardOwnershipInventory::ReadCurrentInputs(db,seed->Bytes()))
            result.insert(TxidText(held.input)+":"+std::to_string(held.input.output_index));
        tx.Commit();return result;
    }catch(...){return {};}
}
uint64_t OrchardAccountDelivery::CancelReservedForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,OrchardProofJobs* jobs){
    return CancelOperationForReplay(w,session,p,view,id,jobs,nullptr);
}
uint64_t OrchardAccountDelivery::CancelSignedSpendForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,const std::function<bool(const std::vector<uint8_t>&)>& in_mempool){
    Check(bool(in_mempool));
    return CancelOperationForReplay(w,session,p,view,id,nullptr,&in_mempool);
}
uint64_t OrchardAccountDelivery::ReleaseLostDepositForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,const std::set<std::string>& lost){
    return CancelOperationForReplay(w,session,p,view,id,nullptr,nullptr,&lost);
}
uint64_t OrchardAccountDelivery::CancelOperationForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,OrchardProofJobs* jobs,
        const std::function<bool(const std::vector<uint8_t>&)>* signed_in_mempool,const std::set<std::string>* lost){
    using Refusal=OrchardOperationNotCancellable;
    Check(p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    std::unique_ptr<Owner::CapturedCatalog> captured;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        captured=Owner::CaptureCatalog(w,session,p);tx.Commit();
    }
    const auto inventory=captured->Restore([&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
    const auto found=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),
        [&](const auto& entry){return entry.number==p.account;});
    Check(found!=inventory.accounts.end());
    const auto& entries=found->state.account.Operations().Entries();
    const auto entry=entries.find(id);
    if(entry==entries.end())
        throw OrchardOperationNotCancellable(std::any_of(found->finished.begin(),found->finished.end(),
            [&](const auto& finished){return finished.id==id;})?OrchardOperationNotCancellable::Code::Observed:
            OrchardOperationNotCancellable::Code::NotFound);
    if(lost){
        // It may have been sent, and undone together with the coin. Only a
        // block that has it now would show that the coin exists.
        if(found->state.account.Observations().contains(id))throw Refusal(Refusal::Code::Observed);
        Check(std::any_of(entry->second.inputs.begin(),entry->second.inputs.end(),
            [&](const auto& input){return lost->contains(TxidText(input));}));
    }else if(signed_in_mempool){
        if(entry->second.phase!=OrchardOperationQueue::Phase::Ready)throw Refusal(Refusal::Code::NotSigned);
        if(entry->second.shield_request||entry->second.shield_ready_time)throw Refusal(Refusal::Code::Shield);
        if(found->state.account.Observations().contains(id))throw Refusal(Refusal::Code::Observed);
        // No wallet owner is held here: the mempool may be asked.
        if((*signed_in_mempool)(entry->second.transaction))throw Refusal(Refusal::Code::InMempool);
    }else if(entry->second.phase!=OrchardOperationQueue::Phase::Reserved)
        throw Refusal(Refusal::Code::Signed);
    // The entry is the whole reservation: its notes, or a shield's transparent
    // inputs and change, are held only by it (CommitShieldReservation).
    auto encoded=(lost?found->state.account.ReleaseLostDeposit(id):
        signed_in_mempool?found->state.account.CancelUnsentSpend(id):
        found->state.account.CancelReserved(id)).Encode();
    const auto expected_revision=found->state.revision;
    Check(expected_revision<uint64_t(INT64_MAX));
    const auto revision=expected_revision+1;
    const auto index=static_cast<size_t>(found-inventory.accounts.begin());
    {
        auto& bytes=*captured->bytes[index];
        Check(captured->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
        bytes.retained.reserve(bytes.retained.size()+1);
    }
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        {auto fresh=Owner::CaptureCatalog(w,session,p);captured->Recheck(*fresh);}
        if(signed_in_mempool){
            // In the same transaction as the removal: positive evidence that
            // it never left (signed under the record, never admitted, nothing
            // in flight), and from now on it is never handed to anything.
            auto* db=lease->Database();
            const auto row=SubmissionRead(db,id);
            if(!row||row->sent||row->cancelled||row->attempts>0)throw Refusal(Refusal::Code::MayHaveLeft);
            SubmissionStatement mark(db,"UPDATE orchard_submission_v1 SET sent=2 WHERE operation_id=? AND sent=0 AND attempts=0");
            mark.Id(id);mark.Done();Check(sqlite3_changes(db)==1);
        }
        if(lost)RecordExpiredInTransaction(lease->Database(),p.account,{ExpiredRow(id,entry->second)});
        {
            Owner owner(w,session,p,true,false);
            Check(owner.store.StageReplaceRetaining(expected_revision,encoded)==revision);
        }
        auto fresh=Owner::CaptureCatalog(w,session,p);
        auto& bytes=*captured->bytes[index];bytes.retained.push_back(std::move(bytes.current));
        bytes.current={revision,std::move(encoded)};++captured->ownership.retained_rows;
        captured->Recheck(*fresh);tx.Commit();
    }
    // The durable cancel is committed. Free the in-memory proof slot for this
    // ID; its result can no longer become Ready because the entry is gone.
    if(jobs){
        try{
            if(const auto state=jobs->Query(id)){
                if(*state==OrchardProofJobs::State::Succeeded)(void)jobs->TakeResult(id);
                else if(*state==OrchardProofJobs::State::Queued||*state==OrchardProofJobs::State::Running)
                    (void)jobs->Cancel(id);
                const auto now=jobs->Query(id);
                if(now&&(*now==OrchardProofJobs::State::Failed||*now==OrchardProofJobs::State::Cancelled))
                    jobs->Forget(id);
            }
        }catch(...){} // Slot cleanup only; never report a committed cancel as failed.
    }
    return revision;
}
void OrchardAccountDelivery::Owner::ReconcileSpendCatalog(WalletManager& w,uint64_t session,
        const Profile& p,const RuntimeAccountReplay& view,const std::optional<orchard::Hash>& new_operation){
    std::vector<Enrolled> inventory;
    {
        Owner owner(w,session,p,true);inventory=owner.ValidateCatalogInventory(p,view);
    }
    const auto head=view.Head();Check(head.sequence&&!head.digest.IsNull());
    for(const auto& enrolled:inventory){
        const auto receipt=enrolled.state.account.Delivery();
        Check(receipt.sequence==head.sequence&&receipt.digest==head.digest);
    }
    for(const auto& enrolled:inventory){
        const Profile account_profile{p.domain,p.activation,enrolled.number};
        Owner owner(w,session,account_profile,true);
        auto current=owner.RestoreReplay(account_profile,view);
        Check(current.revision==enrolled.state.revision);
        if(new_operation){
            Check(!current.account.Operations().Entries().contains(*new_operation));
            OrchardOperationArchive archive(owner.lease->Database(),owner.identity,p.domain,owner.seed->Bytes());
            Check(!archive.Contains(*new_operation));
        }
        (void)owner.Reconcile(std::move(current),account_profile,view);
    }
}
std::unique_ptr<OrchardCatalogRecoveryPlan> OrchardAccountDelivery::PrepareOrdinaryPaymentForReplay(
        WalletManager& w,const WalletSigningIdentity& selected,const RuntimeAccountReplay& view){
    return PrepareOrdinaryPaymentWithPoints(w,selected,view,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
std::unique_ptr<OrchardCatalogRecoveryPlan> OrchardAccountDelivery::PrepareOrdinaryPaymentWithPoints(
        WalletManager& w,const WalletSigningIdentity& selected,const RuntimeAccountReplay& view,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(!selected.name.empty()&&selected.session);
    {
        auto lease=w.AcquireDatabaseLease();
        Check(w.database_leases_==1&&lease->Database()&&lease->WalletName()==selected.name&&
              lease->Session()==selected.session&&sqlite3_get_autocommit(lease->Database()));
    }
    // Capture/authenticate under FULL SQL, release every wallet/seed owner,
    // then restore and compute actual archive-cause reactivation privately.
    auto plan=PrepareCatalogRecoveryWithPoints(w,selected.session,view,CatalogRecoveryAction::Reconcile,0,points);
    const auto head=view.Head();Check(head.sequence&&!head.digest.IsNull());
    for(const auto& enrolled:plan->data_->before.accounts){
        const auto receipt=enrolled.state.account.Delivery();
        Check(receipt.sequence==head.sequence&&receipt.digest==head.digest);
    }
    plan->data_->ordinary_payment=true;
    return plan;
}
SignResult OrchardAccountDelivery::SignAndStageOrdinaryForReplay(WalletManager& w,
        const WalletSigningIdentity& selected,const RuntimeAccountReplay& view,
        const UnsignedTransaction& input,const PendingPaymentIntent& intent){
    auto prepared=PrepareOrdinaryPaymentForReplay(w,selected,view);
    return CommitOrdinaryPaymentForReplay(w,selected,std::move(prepared),input,intent);
}
SignResult OrchardAccountDelivery::CommitOrdinaryPaymentForReplay(WalletManager& w,
        const WalletSigningIdentity& selected,std::unique_ptr<OrchardCatalogRecoveryPlan> prepared,
        const UnsignedTransaction& input,const PendingPaymentIntent& intent){
    Check(prepared&&prepared->data_&&prepared->data_->usable&&prepared->data_->ordinary_payment&&
          prepared->data_->next_account==0&&prepared->data_->session==selected.session);
    auto& data=*prepared->data_;data.usable=false;
    auto lease=w.AcquireDatabaseLease();
    Check(w.database_leases_==1&&lease->Database()&&!selected.name.empty()&&selected.session&&
          lease->WalletName()==selected.name&&lease->Session()==selected.session);
    RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,selected.session,data.profile);data.expected->Recheck(*fresh);}
    // All planned account reactivations and the ordinary payment share this
    // one transaction. No independent recovery commit can escape a later refusal.
    for(size_t i=0;i<data.accounts.size();++i){
        auto& planned=data.accounts[i];auto& bytes=*data.expected->bytes[i];
        const Profile profile{data.profile.domain,data.profile.activation,data.before.accounts[i].number};
        Owner owner(w,selected.session,profile,Owner::ExistingRead{});
        for(auto& step:planned.steps){
            const auto expected=bytes.current.revision;
            const auto revision=step.retaining?owner.store.StageReplaceRetaining(expected,step.next.state):
                owner.store.StageReplace(expected,step.next.state);
            Check(revision==step.next.revision);
            if(step.retaining){
                Check(data.expected->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
                bytes.retained.push_back(std::move(bytes.current));++data.expected->ownership.retained_rows;
            }
            bytes.current=std::move(step.next);
        }
    }
    {auto fresh=Owner::CaptureCatalog(w,selected.session,data.profile);data.expected->Recheck(*fresh);}
    {
        auto pin=lease->CopyRecoverySeed(selected.session);
        auto inventory=OrchardOwnershipInventory::Read(lease->Database(),pin->Bytes());
        const auto ordinary=lease->ReadPendingPaymentsInTransaction(*pin);
        using Outpoint=std::pair<orchard::Hash,uint32_t>;
        std::set<Outpoint> reserved;
        for(const auto& current:inventory.current_inputs)
            Check(reserved.emplace(current.input.txid_wire,current.input.output_index).second);
        for(const auto& payment:ordinary)for(const auto& coin:payment.inputs){
            std::vector<uint8_t> bytes;Check(coin.txid.size()==64&&util::unhex(coin.txid,bytes)&&bytes.size()==32);
            orchard::Hash wire{};std::reverse_copy(bytes.begin(),bytes.end(),wire.begin());
            Check(reserved.emplace(wire,coin.vout).second);
        }
        for(const auto& txin:input.tx.vin){
            orchard::Hash wire{};const auto& hash=txin.prevout.txid.AsUint256();
            std::copy(hash.begin(),hash.end(),wire.begin());
            Check(!reserved.contains({wire,txin.prevout.vout}));
        }
    }
    auto signed_result=WalletTransactionOwner::Sign(w,selected,input,&intent,true,true);
    if(!signed_result.success)throw std::runtime_error(signed_result.error);
    // Signature/history preparation cannot silently change an Orchard owner.
    {auto fresh=Owner::CaptureCatalog(w,selected.session,data.profile);data.expected->Recheck(*fresh);}
    static_assert(std::is_nothrow_move_constructible_v<SignResult>);
    transaction.Commit();
    return signed_result;
}
namespace {
using NativeV3Outpoint=std::pair<orchard::Hash,uint32_t>;
struct NativeV3OwnershipFence {
    bool known=false;
    orchard::Hash wallet_id{};
    uint64_t revision=0;
    size_t current_rows=0,retained_rows=0;
    std::set<NativeV3Outpoint> reserved;
    bool operator==(const NativeV3OwnershipFence&) const = default;
};
NativeV3OwnershipFence CaptureNativeV3Ownership(sqlite3* db,std::span<const uint8_t> seed) {
    const auto catalog=OrchardAccountCatalog::Read(db,seed);
    Check(catalog.has_value());
    NativeV3OwnershipFence result;
    result.known=catalog->KnownInventory();
    result.revision=catalog->revision;
    if(!result.known) {
        // A restored, not-yet-enrolled v3 wallet can have an authenticated
        // unknown-empty catalog. Prove there are no Orchard owner rows rather
        // than treating absence of a delivered account as an error.
        (void)OrchardAccountCatalog::RequireUnknownEmpty(db,seed);
        return result;
    }
    const auto inventory=OrchardOwnershipInventory::Read(db,seed);
    result.wallet_id=inventory.wallet_id;
    result.current_rows=inventory.current_rows;
    result.retained_rows=inventory.retained_rows;
    for(const auto& current:inventory.current_inputs)
        Check(result.reserved.emplace(current.input.txid_wire,current.input.output_index).second);
    return result;
}
} // namespace
SignResult OrchardAccountDelivery::SignNativeV3OrdinaryPayment(WalletManager& w,
        const WalletSigningIdentity& selected,const UnsignedTransaction& input,
        const PendingPaymentIntent& intent) {
    SignResult refused;
    try {
        auto lease=w.AcquireDatabaseLease();
        auto* db=lease->Database();
        Check(db&&selected.session&&!selected.name.empty()&&
              lease->Session()==selected.session&&lease->WalletName()==selected.name&&
              lease->NativeV3TransparentState()==WalletManager::NativeV3State::Complete&&
              sqlite3_get_autocommit(db));
        lease->RequireLegacyTransparentFinancialReady();
        RequireShieldFullSync(db);
        Transaction transaction(db);
        auto pin=lease->CopyRecoverySeed(selected.session);
        const auto inventory=CaptureNativeV3Ownership(db,pin->Bytes());
        for(const auto& txin:input.tx.vin) {
            orchard::Hash wire{};
            const auto& hash=txin.prevout.txid.AsUint256();
            std::copy(hash.begin(),hash.end(),wire.begin());
            if(inventory.reserved.contains({wire,txin.prevout.vout}))
                throw std::runtime_error("Native v3 payment overlaps an Orchard reservation");
        }
        pin.reset();
        auto signed_result=WalletTransactionOwner::Sign(w,selected,input,&intent,true,true);
        if(!signed_result.success)throw std::runtime_error(signed_result.error);
        {
            auto after_pin=lease->CopyRecoverySeed(selected.session);
            Check(CaptureNativeV3Ownership(db,after_pin->Bytes())==inventory);
        }
        transaction.Commit();
        return signed_result;
    } catch(const std::exception& e) { refused.error=e.what();return refused; }
}
bool OrchardAccountDelivery::NativeV3OrdinaryPaymentInventoryReady(
        WalletManager& w,const std::string& wallet_name) {
    try {
        auto lease=w.AcquireDatabaseLease();
        auto* db=lease->Database();
        if(!db || wallet_name.empty() || lease->WalletName()!=wallet_name ||
           lease->NativeV3TransparentState()!=WalletManager::NativeV3State::Complete ||
           !sqlite3_get_autocommit(db))return false;
        RequireShieldFullSync(db);
        Transaction transaction(db);
        auto pin=lease->CopyRecoverySeed(lease->Session());
        (void)CaptureNativeV3Ownership(db,pin->Bytes());
        transaction.Commit();
        return true;
    } catch(const std::exception&) { return false; }
}
std::unique_ptr<OrchardAccountDelivery::PreparedSpend> OrchardAccountDelivery::ReserveCatalogShieldForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee){
    return ReserveShieldForReplay(w,session,p,expected,view,id,inputs,payments,outputs,fee,nullptr).direct;
}
std::unique_ptr<OrchardAccountDelivery::QueuedSpend> OrchardAccountDelivery::QueueCatalogShieldRequestForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs){
    return PrepareCatalogShieldRequestForReplay(w,session,p,expected,view,id,inputs,payments,outputs,fee,jobs).Publish();
}
OrchardShieldRequest OrchardAccountDelivery::PrepareCatalogShieldRequestForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs){
    return ReserveShieldForReplay(w,session,p,expected,view,id,inputs,payments,outputs,fee,&jobs).queued;
}
std::unique_ptr<OrchardAccountDelivery::QueuedSpend> OrchardAccountDelivery::FindCatalogShieldRequestForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee){
    return ReserveShieldForReplay(w,session,p,0,view,id,inputs,payments,outputs,fee,nullptr,true).queued.result;
}
std::vector<orchard::ResolvedInput> OrchardAccountDelivery::ReadCatalogShieldCandidatesForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view){
    {auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&
        lease->Database()&&sqlite3_get_autocommit(lease->Database()));}
    auto prepared=PrepareCatalogRecovery(w,session,view,CatalogRecoveryAction::Observe);
    return ReadPreparedShieldCandidates(w,session,p,expected,*prepared);
}
std::vector<orchard::ResolvedInput> OrchardAccountDelivery::ReadPreparedShieldCandidates(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const OrchardCatalogRecoveryPlan& plan){
    Check(plan.data_&&plan.data_->usable&&plan.data_->session==session);
    const auto& data=*plan.data_;
    Check(data.profile.domain.network_code==p.domain.network_code&&data.profile.domain.genesis_wire==p.domain.genesis_wire&&
          data.profile.domain.branch_id==p.domain.branch_id&&data.profile.activation==p.activation);
    const auto found=std::find_if(data.before.accounts.begin(),data.before.accounts.end(),[&](const auto& a){return a.number==p.account;});
    Check(found!=data.before.accounts.end());
    CheckRequest(found->state.revision==expected,OrchardRequestError::Code::StaleAccountRevision);
    std::set<std::pair<orchard::Hash,uint32_t>> reserved;
    for(const auto& account:data.accounts){
        const auto receipt=account.result.account.Delivery();Check(receipt.sequence==data.head.sequence&&receipt.digest==data.head.digest);
        for(const auto& [id,entry]:account.result.account.Operations().Entries())for(const auto& input:entry.inputs)
            Check(reserved.emplace(input.txid_wire,input.output_index).second);
    }
    auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
    RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    std::vector<orchard::ResolvedInput> result;
    {
        Owner owner(w,session,p,Owner::ExistingRead{});
        for(const auto& coin:lease->ReadShieldCandidatesInTransaction(*owner.seed)){
            std::vector<uint8_t> hash;Check(util::unhex(coin.txid,hash)&&hash.size()==32);
            orchard::Hash wire{};std::reverse_copy(hash.begin(),hash.end(),wire.begin());
            if(reserved.count({wire,coin.vout}))continue;
            result.push_back({wire,coin.vout,UINT32_MAX,coin.amount_una,coin.script});
        }
    }
    transaction.Commit();return result;
}
std::unique_ptr<OrchardAccountDelivery::QueuedSpend> OrchardAccountDelivery::FindStoredShieldRequestForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,uint64_t fee){
    auto prepared=PrepareShieldReservationForReplay(w,session,p,0,view,id,{},payments,{},fee,
        ShieldRequestMode::Stored,true);
    return TakePreparedShieldRetry(w,session,*prepared);
}
std::vector<orchard::ResolvedInput> OrchardAccountDelivery::ReadPreparedSnapshotShieldCandidates(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const OrchardCatalogRecoveryPlan& plan,
        uint32_t height,const uint256& base,const std::string& root){
    Check(plan.data_&&plan.data_->usable&&plan.data_->session==session);
    const auto& data=*plan.data_;
    Check(data.profile.domain.network_code==p.domain.network_code&&data.profile.domain.genesis_wire==p.domain.genesis_wire&&
        data.profile.domain.branch_id==p.domain.branch_id&&data.profile.activation==p.activation);
    const auto found=std::find_if(data.before.accounts.begin(),data.before.accounts.end(),[&](const auto& a){return a.number==p.account;});
    Check(found!=data.before.accounts.end());
    CheckRequest(found->state.revision==expected,OrchardRequestError::Code::StaleAccountRevision);
    std::set<std::pair<orchard::Hash,uint32_t>> reserved;
    for(const auto& account:data.accounts){
        const auto receipt=account.result.account.Delivery();Check(receipt.sequence==data.head.sequence&&receipt.digest==data.head.digest);
        for(const auto& [id,entry]:account.result.account.Operations().Entries())for(const auto& input:entry.inputs)
            Check(reserved.emplace(input.txid_wire,input.output_index).second);
    }
    auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
    RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    std::vector<orchard::ResolvedInput> result;
    {Owner owner(w,session,p,Owner::ExistingRead{});
     for(const auto& coin:lease->ReadSnapshotShieldCandidatesInTransaction(*owner.seed,height,base,root)){
        uint256 id;Check(uint256::FromHex(coin.txid,id));orchard::Hash wire{};std::copy(id.begin(),id.end(),wire.begin());
        if(!reserved.contains({wire,coin.vout}))result.push_back({wire,coin.vout,UINT32_MAX,coin.amount_una,coin.script});
     }}
    transaction.Commit();return result;
}
RuntimeFundingCandidates OrchardAccountDelivery::ReadPreparedPostBaseCandidates(
        WalletManager& w,uint64_t session,const Profile& p,const OrchardCatalogRecoveryPlan& plan,
        const RuntimeFundingCandidates& source,const std::function<void()>& current_source){
    Check(plan.data_&&plan.data_->usable&&plan.data_->session==session&&bool(current_source));
    const auto& data=*plan.data_;
    Check(data.profile.domain.network_code==p.domain.network_code&&data.profile.domain.genesis_wire==p.domain.genesis_wire&&
        data.profile.domain.branch_id==p.domain.branch_id&&data.profile.activation==p.activation);
    Check(source.height>=p.activation&&!source.block.IsNull()&&source.coins.size()<=65536);
    RuntimeFundingCandidates result;result.height=source.height;result.block=source.block;result.unavailable=source.unavailable;
    for(const auto& account:data.accounts){
        const auto receipt=account.result.account.Delivery();Check(receipt.sequence==data.head.sequence&&receipt.digest==data.head.digest);
        for(const auto& [id,entry]:account.result.account.Operations().Entries())for(const auto& input:entry.inputs){
            uint256 hash;std::copy(input.txid_wire.begin(),input.txid_wire.end(),hash.begin());
            result.unavailable.emplace(TxId(hash),input.output_index);
        }
    }
    auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
    RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    {
        Owner owner(w,session,p,Owner::ExistingRead{});
        for(const auto& pending:lease->ReadPendingPaymentsInTransaction(*owner.seed))for(const auto& input:pending.inputs){
            uint256 hash;Check(uint256::FromHex(input.txid,hash));result.unavailable.emplace(TxId(hash),input.vout);
        }
        for(const auto& coin:source.coins){
            Check(coin.height>=p.activation&&coin.height<=source.height&&coin.value&&coin.value<=orchard::kMaxMoneyUna&&
                !coin.point.txid.IsNull()&&!coin.script.empty()&&coin.script.size()<=10000);
            // Pending ownership was authenticated above in THIS transaction.
            // The public lock reader opens its own transaction and cannot be
            // called here. The exact lease also pins the actual manual set.
            if(result.unavailable.contains(coin.point)||w.locked_utxos_.contains(coin.point.txid.AsUint256().GetHex()+":"+std::to_string(coin.point.vout)))continue;
            const bool taproot=coin.script.size()==34&&coin.script[0]==0x51&&coin.script[1]==0x20;
            const bool p2wpkh=coin.script.size()==22&&coin.script[0]==0&&coin.script[1]==20;
            if(!taproot&&!p2wpkh)continue; // Bounded supported signer DATA, NOT a complete balance.
            const auto key=lease->ResolveSigningKeyInTransaction(util::hex(coin.script),*owner.seed);
            if(!key)continue;
            if((taproot&&key->policy!=SigningKeyPolicy::TaprootCanonical&&key->policy!=SigningKeyPolicy::TaprootHistoricalImport)||
               (p2wpkh&&key->policy!=SigningKeyPolicy::Untweaked))continue;
            Check(key->script==coin.script);result.coins.push_back(coin);
        }
    }
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    current_source();tx.Commit();return result;
}
OrchardAccountDelivery::ShieldResult OrchardAccountDelivery::ReserveShieldForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs* jobs,bool existing_only){
    auto prepared=PrepareShieldReservationForReplay(w,session,p,expected,view,id,inputs,payments,outputs,fee,
        jobs||existing_only?ShieldRequestMode::Exact:ShieldRequestMode::Unbound,existing_only);
    if(existing_only){ShieldResult result;result.queued.result=TakePreparedShieldRetry(w,session,*prepared);return result;}
    return CommitShieldReservation(w,session,std::move(prepared),inputs,outputs,jobs);
}
std::unique_ptr<OrchardCatalogRecoveryPlan> OrchardAccountDelivery::PrepareShieldReservationForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,std::span<const orchard::TransparentOutput> outputs,
        uint64_t fee,ShieldRequestMode mode,bool existing_only){
    return PrepareShieldReservationWithPoints(w,session,p,expected,view,id,inputs,payments,outputs,fee,mode,existing_only,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
std::unique_ptr<OrchardCatalogRecoveryPlan> OrchardAccountDelivery::PrepareShieldReservationWithPoints(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,std::span<const orchard::TransparentOutput> outputs,
        uint64_t fee,ShieldRequestMode mode,bool existing_only,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(id!=orchard::Hash{}&&!payments.empty()&&payments.size()<=DINERO_ORCHARD_V1_MAX_ACTIONS&&fee<=orchard::kMaxMoneyUna);
    Check(mode!=ShieldRequestMode::Stored||(inputs.empty()&&outputs.empty()));
    Check(mode==ShieldRequestMode::Stored||(!inputs.empty()&&inputs.size()<=1024&&outputs.size()<=1024));
    uint64_t deposit=0;for(const auto& payment:payments){
        Check(payment.amount_una>0&&payment.amount_una<=orchard::kMaxMoneyUna-deposit);deposit+=payment.amount_una;
    }
    {auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&
        lease->Database()&&sqlite3_get_autocommit(lease->Database()));}
    auto prepared=PrepareCatalogRecoveryWithPoints(w,session,view,CatalogRecoveryAction::Observe,0,points);
    auto& data=*prepared->data_;
    Check(data.profile.domain.network_code==p.domain.network_code&&data.profile.domain.genesis_wire==p.domain.genesis_wire&&
          data.profile.domain.branch_id==p.domain.branch_id&&data.profile.activation==p.activation);
    const auto found=std::find_if(data.before.accounts.begin(),data.before.accounts.end(),[&](const auto& a){return a.number==p.account;});
    Check(found!=data.before.accounts.end());
    const size_t index=static_cast<size_t>(found-data.before.accounts.begin());
    auto details=std::make_unique<OrchardCatalogRecoveryPlan::Data::Shield>();
    details->profile=p;details->id=id;details->fee=fee;details->deposit=deposit;
    details->payments=std::vector<orchard::WalletPayment>(payments.begin(),payments.end());details->bound=mode!=ShieldRequestMode::Unbound;
    details->existing_only=existing_only;details->index=index;
    const auto& identity=data.expected->ownership.accounts[index].identity;
    if(mode==ShieldRequestMode::Exact)details->exact_request=ShieldRequestCommitment(identity,p,id,inputs,payments,outputs,fee);
    if(details->bound){
        for(size_t i=0;i<data.before.accounts.size();++i){
            const auto& enrolled=data.before.accounts[i];const auto& account=enrolled.state.account;
            const auto pending=account.Operations().Entries().find(id);
            const auto& archive=data.expected->ownership.accounts[i].current.archive;
            const auto archived=std::find_if(archive.begin(),archive.end(),[&](const auto& record){return record.id==id;});
            if(pending==account.Operations().Entries().end()&&archived==archive.end())continue;
            CheckRequest(enrolled.number==p.account,OrchardRequestError::Code::RequestIdConflict);
            Check(!details->existing);
            const bool only_archive=pending==account.Operations().Entries().end();
            const auto& entry=only_archive?archived->record.operation.Entries().at(id):pending->second;
            auto request=details->exact_request;
            std::vector<orchard::TransparentOutput> selected_outputs(outputs.begin(),outputs.end());
            if(mode==ShieldRequestMode::Stored){
                Check(entry.shield_request.has_value());
                CheckRequest(entry.shield_request->fee_una==fee,OrchardRequestError::Code::RequestIdConflict);
                selected_outputs=entry.shield_request->outputs;
                request=ShieldRequestCommitment(identity,p,id,entry.inputs,payments,selected_outputs,fee);
            }
            Check(request.has_value());
            CheckRequest(entry.request_commitment==request,OrchardRequestError::Code::RequestIdConflict);
            if(archived!=archive.end()){
                const auto& retained=archived->record.operation.Entries().at(id);
                Check(retained.request_commitment==request);
                if(mode==ShieldRequestMode::Stored)Check(retained.shield_request.has_value());
            }
            details->existing=std::make_unique<QueuedSpend>(QueuedSpend{enrolled.state.revision,id,std::move(selected_outputs),fee,false});
            details->existing->existing_request=true;details->existing->archived=only_archive;details->existing->durable=entry;
            if(only_archive)details->existing->observation=archived->record.observation;
            else if(const auto observed=account.Observations().find(id);observed!=account.Observations().end())
                details->existing->observation=observed->second;
        }
    }
    const bool retry=bool(details->existing);data.shield=std::move(details);
    // Exact retries precede availability and reconciliation. They do not issue
    // change, generate a plan, inspect an executor or release reservations.
    if(retry||existing_only)return prepared;
    CheckPrivateRecipients(view,payments);
    CheckRequest(found->state.revision==expected,OrchardRequestError::Code::StaleAccountRevision);
    CheckShieldSourcePosition(view);
    for(size_t i=0;i<data.before.accounts.size();++i){
        const auto& account=data.before.accounts[i].state.account;const auto receipt=account.Delivery();
        Check(receipt.sequence==data.head.sequence&&receipt.digest==data.head.digest&&!account.Operations().Entries().contains(id));
        const auto& archive=data.expected->ownership.accounts[i].current.archive;
        Check(std::none_of(archive.begin(),archive.end(),[&](const auto& record){return record.id==id;}));
    }
    CompleteCatalogRecoveryWithPoints(*prepared,CatalogRecoveryAction::Reconcile,0,points);
    CheckRoomForOperation(data.accounts[index].result.account);
    return prepared;
}
bool OrchardAccountDelivery::PreparedShieldNeedsInputSelection(const OrchardCatalogRecoveryPlan& prepared){
    Check(prepared.data_&&prepared.data_->usable&&prepared.data_->shield);
    return !prepared.data_->shield->existing;
}
std::unique_ptr<OrchardAccountDelivery::QueuedSpend> OrchardAccountDelivery::TakePreparedShieldRetry(
        WalletManager& w,uint64_t session,OrchardCatalogRecoveryPlan& prepared){
    Check(prepared.data_&&prepared.data_->usable&&prepared.data_->session==session&&prepared.data_->shield);
    auto& data=*prepared.data_;auto& shield=*data.shield;
    // Even an absent find-only result must recheck its complete capture before
    // returning, because callers use that absence to choose their next action.
    if(!shield.existing&&!shield.existing_only)return {};
    data.usable=false;
    auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
    RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,shield.profile);data.expected->Recheck(*fresh);}
    transaction.Commit();return std::move(shield.existing);
}
OrchardAccountDelivery::ShieldResult OrchardAccountDelivery::CommitShieldReservation(
        WalletManager& w,uint64_t session,std::unique_ptr<OrchardCatalogRecoveryPlan> prepared,
        std::span<const orchard::ResolvedInput> inputs,std::span<const orchard::TransparentOutput> outputs,OrchardProofJobs* jobs,
        const AuthenticatedShieldInputs* source,double min_fee_rate){
    Check(prepared&&prepared->data_&&prepared->data_->usable&&prepared->data_->session==session&&prepared->data_->shield);
    auto& data=*prepared->data_;auto& shield=*data.shield;
    if(shield.existing){ShieldResult result;result.queued.result=TakePreparedShieldRetry(w,session,*prepared);return result;}
    Check(!shield.existing_only&&!inputs.empty()&&inputs.size()<=1024&&outputs.size()<=1024&&shield.bound==bool(jobs));
    const auto& p=shield.profile;const auto& id=shield.id;const auto& payments=shield.payments;const auto fee=shield.fee;
    // A new shield only (a stored one returned above). Its coins are chosen,
    // so its size is known: refuse a fee the mempool would refuse before
    // anything is written, reserved or proved, naming the fee that suffices.
    if(min_fee_rate>0.0)
        if(const auto size=ShieldVirtualSizeBound(inputs,outputs,payments.size(),fee))
            RequireOrchardFeeRate(fee,*size,min_fee_rate);
    auto current=data.accounts[shield.index].result;
    std::optional<orchard::Hash> request;
    if(shield.bound){
        request=ShieldRequestCommitment(data.expected->ownership.accounts[shield.index].identity,p,id,inputs,payments,outputs,fee);
        if(shield.exact_request)Check(request==shield.exact_request);
    }
    std::set<std::pair<orchard::Hash,uint32_t>> reserved;
    for(const auto& account:data.accounts)for(const auto& [operation,entry]:account.result.account.Operations().Entries())
        for(const auto& input:entry.inputs)Check(reserved.emplace(input.txid_wire,input.output_index).second);
    data.usable=false;ShieldResult result;
    auto lease=w.AcquireDatabaseLease();Check(w.database_leases_==1&&lease->Database()&&lease->Session()==session);
    RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    // All planned archive reactivations and the new shield reservation belong
    // to this one writer. No partial reconciliation can escape a later failure.
    for(size_t i=0;i<data.accounts.size();++i){
        auto& bytes=*data.expected->bytes[i];const Profile profile{p.domain,p.activation,data.before.accounts[i].number};
        Owner owner(w,session,profile,Owner::ExistingRead{});
        for(auto& step:data.accounts[i].steps){
            const auto revision=step.retaining?owner.store.StageReplaceRetaining(bytes.current.revision,step.next.state):
                owner.store.StageReplace(bytes.current.revision,step.next.state);
            Check(revision==step.next.revision);
            if(step.retaining){Check(data.expected->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
                bytes.retained.push_back(std::move(bytes.current));++data.expected->ownership.retained_rows;}
            bytes.current=std::move(step.next);
        }
    }
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    {
        Owner owner(w,session,p,Owner::ExistingRead{});
        for(const auto& payment:lease->ReadPendingPaymentsInTransaction(*owner.seed))for(const auto& input:payment.inputs){
            std::vector<uint8_t> bytes;Check(input.txid.size()==64&&util::unhex(input.txid,bytes)&&bytes.size()==32);
            orchard::Hash wire{};std::reverse_copy(bytes.begin(),bytes.end(),wire.begin());
            Check(reserved.emplace(wire,input.vout).second);
        }
        std::vector<PendingPaymentInput> wallet_inputs;wallet_inputs.reserve(inputs.size());
        for(const auto& input:inputs){
            Check(input.sequence==UINT32_MAX&&reserved.emplace(input.txid_wire,input.output_index).second);
            uint256 txid;std::copy(input.txid_wire.begin(),input.txid_wire.end(),txid.begin());
            wallet_inputs.push_back({txid.GetHex(),input.output_index,input.amount_una,input.script_pub_key});
        }
        if(source){
            Check(source->wallet_==&w&&source->session_==session&&source->inputs_.size()==wallet_inputs.size()&&
                source->snapshot_candidates_.size()==wallet_inputs.size()&&
                source->post_base_candidates_.size()==wallet_inputs.size()&&bool(source->current_));
            for(size_t i=0;i<wallet_inputs.size();++i){const auto& a=source->inputs_[i];const auto& b=wallet_inputs[i];
                Check(a.txid==b.txid&&a.vout==b.vout&&a.amount_una==b.amount_una&&a.script==b.script);}
            source->current_();
            std::vector<PendingPaymentInput> snapshot_inputs,ordinary_inputs,post_base_inputs;
            for(size_t i=0;i<wallet_inputs.size();++i){
                Check(!(source->snapshot_candidates_[i]&&source->post_base_candidates_[i]));
                (source->post_base_candidates_[i]?post_base_inputs:
                    source->snapshot_candidates_[i]?snapshot_inputs:ordinary_inputs).push_back(wallet_inputs[i]);
            }
            if(!snapshot_inputs.empty())
                lease->ValidateSnapshotShieldInputsInTransaction(*owner.seed,snapshot_inputs,source->height_,source->base_,source->root_);
            if(!ordinary_inputs.empty())lease->ValidateUnreservedInputsInTransaction(*owner.seed,ordinary_inputs);
            if(!post_base_inputs.empty())lease->ValidatePostBaseShieldOwnersInTransaction(*owner.seed,post_base_inputs);
        }else lease->ValidateUnreservedInputsInTransaction(*owner.seed,wallet_inputs);
        for(const auto& output:outputs)
            Check(bool(lease->ResolveSigningKeyInTransaction(util::hex(output.script_pub_key),*owner.seed)));
        std::vector<orchard::ResolvedInput> resolved(inputs.begin(),inputs.end());
        std::vector<orchard::TransparentOutput> transparent(outputs.begin(),outputs.end());
        auto signing=orchard::SigningContext::Create(p.domain,0,resolved,transparent,fee);
        Check(signing.RequiredValueBalance()==-static_cast<int64_t>(shield.deposit));
        auto plan=orchard::WalletBundlePlan::PrepareShield(owner.keys,payments);
        auto recovery=request?std::make_shared<const orchard::WalletStateBytes>(plan.ExportRecovery()):nullptr;
        const auto intent=plan.Intent(signing);Check(!intent.Nullifiers().empty()&&intent.Inputs().size()==inputs.size());
        std::unique_ptr<OrchardProofJobs::Submission> submission;
        if(jobs){
            const OrchardProofJobs::Binding binding{owner.identity,p.domain.branch_id,session,lease->InstanceToken()};
            std::set<orchard::Hash> present;
            for(const auto& account:data.accounts)for(const auto& [operation,entry]:account.result.account.Operations().Entries())
                present.insert(operation);
            jobs->DropOwnedExcept(binding,present);
            submission=jobs->PrepareOwned(id,binding,std::move(plan),std::move(signing));
        }
        auto staged=owner.Replace(current.revision,request?
            current.account.ReserveShieldRequest(id,intent,*request,StoreShieldRequest(owner.identity.network,payments,outputs,fee),std::move(recovery)):
            current.account.Reserve(id,intent));
        auto& bytes=*data.expected->bytes[shield.index];
        Check(data.expected->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
        bytes.retained.push_back(std::move(bytes.current));++data.expected->ownership.retained_rows;
        bytes.current={staged.revision,staged.account.Encode()};
        if(submission){
            submission->Bind(staged.account.Operations());
            result.queued.result=std::make_unique<QueuedSpend>(QueuedSpend{staged.revision,id,std::move(transparent),fee,false});
            result.queued.result->durable=staged.account.Operations().Entries().at(id);
        }else result.direct=std::make_unique<PreparedSpend>(PreparedSpend{staged.revision,id,
            staged.account.Operations(),std::move(plan),std::move(signing),std::move(transparent),fee});
        result.queued.submission=std::move(submission);
    }
    {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
    static_assert(std::is_nothrow_move_constructible_v<ShieldResult>);
    if(source)source->current_();
    transaction.Commit();return result;
}
OrchardAccountDelivery::PreparedSpend OrchardAccountDelivery::ReserveCatalogSpendForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee){
    auto result=ReserveSpendForReplay(w,session,p,expected,view,id,payments,outputs,fee,nullptr);
    return std::move(*result.direct);
}
std::unique_ptr<OrchardAccountDelivery::QueuedSpend> OrchardAccountDelivery::QueueCatalogSpendForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs){
    return ReserveSpendForReplay(w,session,p,expected,view,id,payments,outputs,fee,&jobs).queued;
}
std::unique_ptr<OrchardAccountDelivery::QueuedSpend> OrchardAccountDelivery::QueueCatalogRequestForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs,double min_fee_rate){
    return ReserveSpendForReplay(w,session,p,expected,view,id,payments,outputs,fee,&jobs,true,min_fee_rate).queued;
}
OrchardAccountDelivery::SpendResult OrchardAccountDelivery::ReserveSpendForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs* jobs,bool bind_request,
        double min_fee_rate){
    return ReserveSpendWithRestorePoints(w,session,p,expected,view,id,payments,outputs,fee,jobs,bind_request,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);},min_fee_rate);
}
OrchardAccountDelivery::SpendResult OrchardAccountDelivery::ReserveSpendWithRestorePoints(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs* jobs,bool bind_request,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points,double min_fee_rate){
    Check(id!=orchard::Hash{}&&(!payments.empty()||!outputs.empty())&&payments.size()<=DINERO_ORCHARD_V1_MAX_ACTIONS);
    Check(fee<=orchard::kMaxMoneyUna);uint64_t required=fee;
    const auto add=[&](uint64_t amount){Check(amount>0&&amount<=orchard::kMaxMoneyUna-required);required+=amount;};
    for(const auto& payment:payments)add(payment.amount_una);
    for(const auto& output:outputs)add(output.amount_una);
    {
        auto lease=w.AcquireDatabaseLease();
        Check(w.database_leases_==1&&lease->Session()==session&&lease->Database()&&
              sqlite3_get_autocommit(lease->Database()));
    }
    // Authenticate and restore every account before acquiring the writer. The
    // observed capture also owns every reached archive, retained row and key.
    auto prepared=PrepareCatalogRecoveryWithPoints(w,session,view,CatalogRecoveryAction::Observe,0,points);
    auto& data=*prepared->data_;
    Check(data.profile.domain.network_code==p.domain.network_code&&data.profile.domain.genesis_wire==p.domain.genesis_wire&&
          data.profile.domain.branch_id==p.domain.branch_id&&data.profile.activation==p.activation);
    const auto requested=std::find_if(data.before.accounts.begin(),data.before.accounts.end(),
        [&](const auto& entry){return entry.number==p.account;});
    Check(requested!=data.before.accounts.end());
    const size_t index=static_cast<size_t>(requested-data.before.accounts.begin());
    std::optional<orchard::Hash> request;SpendResult result;
    if(bind_request){
        Check(jobs);
        request=SpendRequestCommitment(data.expected->ownership.accounts[index].identity,p,id,payments,outputs,fee);
        for(size_t i=0;i<data.before.accounts.size();++i){
            const auto& enrolled=data.before.accounts[i];const auto& account=enrolled.state.account;
            const auto pending=account.Operations().Entries().find(id);
            const auto& archive=data.expected->ownership.accounts[i].current.archive;
            const auto archived=std::find_if(archive.begin(),archive.end(),[&](const auto& record){return record.id==id;});
            if(pending==account.Operations().Entries().end()&&archived==archive.end())continue;
            CheckRequest(enrolled.number==p.account,OrchardRequestError::Code::RequestIdConflict);
            Check(!result.queued);
            if(archived!=archive.end())CheckRequest(archived->record.operation.Entries().at(id).request_commitment==request,OrchardRequestError::Code::RequestIdConflict);
            const bool only_archive=pending==account.Operations().Entries().end();
            const auto& entry=only_archive?archived->record.operation.Entries().at(id):pending->second;
            CheckRequest(entry.request_commitment==request,OrchardRequestError::Code::RequestIdConflict);
            result.queued=std::make_unique<QueuedSpend>(QueuedSpend{enrolled.state.revision,id,
                std::vector<orchard::TransparentOutput>(outputs.begin(),outputs.end()),fee,false});
            result.queued->existing_request=true;result.queued->archived=only_archive;result.queued->durable=entry;
            if(only_archive)result.queued->observation=archived->record.observation;
            else if(const auto observed=account.Observations().find(id);observed!=account.Observations().end())
                result.queued->observation=observed->second;
        }
        if(result.queued){
            // Exact retry: no reconciliation, random plan, executor lookup,
            // re-enqueue, SQL mutation or implicit cancellation.
            auto lease=w.AcquireDatabaseLease();
            Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
            RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
            {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
            transaction.Commit();return result;
        }
    }
    CheckOldSpendOpen(view,payments);
    CheckRequest(requested->state.revision==expected,OrchardRequestError::Code::StaleAccountRevision);
    const auto head=view.Head();Check(head.sequence&&!head.digest.IsNull());
    for(size_t i=0;i<data.before.accounts.size();++i){
        const auto& account=data.before.accounts[i].state.account;const auto receipt=account.Delivery();
        Check(receipt.sequence==head.sequence&&receipt.digest==head.digest&&!account.Operations().Entries().contains(id));
        const auto& archive=data.expected->ownership.accounts[i].current.archive;
        Check(std::none_of(archive.begin(),archive.end(),[&](const auto& record){return record.id==id;}));
    }
    // Reuse the same authenticated capture: no second snapshot can replace a
    // missing owner or silently change the request/revision checked above.
    CompleteCatalogRecoveryWithPoints(*prepared,CatalogRecoveryAction::Reconcile,0,points);
    auto current=data.accounts[index].result;
    CheckRoomForOperation(current.account);
    std::set<orchard::Hash> reserved;std::set<orchard::Hash> operations;
    for(const auto& account:data.accounts)for(const auto& [operation,entry]:account.result.account.Operations().Entries()){
        Check(operations.insert(operation).second);
        for(const auto& nullifier:entry.nullifiers)Check(reserved.insert(nullifier).second);
    }
    // One function selects the notes and sizes the result, for this path and
    // for the fee estimate (EstimateSpendFee): they cannot disagree.
    const auto shape=SizeSpendForIntent(current.account,reserved,payments.size(),outputs,required,fee);
    if(!shape)throw OrchardInsufficientForFee();
    uint64_t selected=shape->selected;std::vector<orchard::WalletSpendInput> inputs;
    inputs.reserve(shape->notes.size());
    for(const auto* note:shape->notes)inputs.push_back({*note->note,*note->witness});
    Check(selected>=required&&!inputs.empty());
    std::vector<orchard::WalletPayment> recipients(payments.begin(),payments.end());
    auto account=current.account;
    if(selected>required){
        Check(recipients.size()<DINERO_ORCHARD_V1_MAX_ACTIONS);
        auto issued=account.IssueReceiver(orchard::WalletScope::Internal);account=std::move(issued.first);
        recipients.push_back({selected-required,std::move(issued.second)});
    }
    Check(shape->change==(selected>required)&&
          shape->actions==static_cast<uint32_t>(std::max<size_t>({inputs.size(),recipients.size(),2})));
    if(min_fee_rate>0.0){
        // Priced exactly as admission will price it (fee/vsize < floor refuses):
        // a spend has no transparent inputs, so its size is known now. Refusing
        // here leaves nothing behind; refusing at admission would leave a signed
        // operation that every retry resubmits unchanged, its notes reserved.
        RequireOrchardFeeRate(fee,shape->virtual_size,min_fee_rate);
    }
    orchard::Hash anchor{};const auto& checkpoint=current.account.Scan().Checkpoint();
    Check(checkpoint.height>=p.activation);std::copy(checkpoint.anchor.begin(),checkpoint.anchor.end(),anchor.begin());
    std::vector<orchard::TransparentOutput> transparent(outputs.begin(),outputs.end());
    auto signing=orchard::SigningContext::Create(p.domain,0,{},transparent,fee);
    std::unique_ptr<OrchardProofJobs::Submission> submission;
    data.usable=false;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(w.database_leases_==1&&lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction transaction(lease->Database());
        {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
        // All archive reactivations and the new reservation share one FULL
        // transaction. A later key, capacity, SQL or commit refusal rolls back all.
        for(size_t i=0;i<data.accounts.size();++i){
            auto& planned=data.accounts[i];auto& bytes=*data.expected->bytes[i];
            const Profile profile{p.domain,p.activation,data.before.accounts[i].number};
            Owner owner(w,session,profile,Owner::ExistingRead{});
            for(auto& step:planned.steps){
                const auto revision=step.retaining?owner.store.StageReplaceRetaining(bytes.current.revision,step.next.state):
                    owner.store.StageReplace(bytes.current.revision,step.next.state);
                Check(revision==step.next.revision);
                if(step.retaining){
                    Check(data.expected->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
                    bytes.retained.push_back(std::move(bytes.current));++data.expected->ownership.retained_rows;
                }
                bytes.current=std::move(step.next);
            }
        }
        {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
        {
            Owner owner(w,session,p,Owner::ExistingRead{});
            auto plan=orchard::WalletBundlePlan::PrepareSpend(owner.keys,inputs,anchor,recipients);
            auto recovery=request?std::make_shared<const orchard::WalletStateBytes>(plan.ExportRecovery()):nullptr;
            const auto intent=plan.Intent(signing);Check(intent.Inputs().empty());
            for(const auto& nullifier:intent.Nullifiers())Check(!reserved.contains(nullifier));
            if(jobs)submission=jobs->PrepareOwned(id,
                {owner.identity,p.domain.branch_id,session,lease->InstanceToken()},std::move(plan),std::move(signing));
            auto staged=owner.Replace(current.revision,request?
                account.ReserveSpendRequest(id,intent,*request,StoreShieldRequest(owner.identity.network,payments,outputs,fee),std::move(recovery)):
                account.Reserve(id,intent));
            auto& bytes=*data.expected->bytes[index];
            Check(data.expected->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
            bytes.retained.push_back(std::move(bytes.current));++data.expected->ownership.retained_rows;
            bytes.current={staged.revision,staged.account.Encode()};
            if(submission){
                submission->Bind(staged.account.Operations());
                result.queued=std::make_unique<QueuedSpend>(QueuedSpend{staged.revision,id,std::move(transparent),fee,false});
                if(request)result.queued->durable=staged.account.Operations().Entries().at(id);
            }else result.direct=std::make_unique<PreparedSpend>(PreparedSpend{staged.revision,id,
                staged.account.Operations(),std::move(plan),std::move(signing),std::move(transparent),fee});
        }
        {auto fresh=Owner::CaptureCatalog(w,session,p);data.expected->Recheck(*fresh);}
        static_assert(std::is_nothrow_move_constructible_v<SpendResult>);
        transaction.Commit();
    }
    // No SQLite transaction, wallet lease or recovery seed survives publication.
    if(submission)result.queued->enqueued=submission->Publish();
    return result;
}
OrchardAccountDelivery::OwnedProof OrchardAccountDelivery::ReadCatalogProofForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,OrchardProofJobs& jobs){
    auto result=ReadCatalogProofWithRestorePoints(w,session,p,view,CatalogProofRequest::Any,
        id,{},{},{},0,jobs,[&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
    return {result.revision,result.state,std::move(result.proof)};
}
OrchardAccountDelivery::RequestProof OrchardAccountDelivery::ReadCatalogRequestProofForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs,bool resume_missing){
    return ReadCatalogProofWithRestorePoints(w,session,p,view,CatalogProofRequest::Spend,
        id,{},payments,outputs,fee,jobs,[&view](RuntimeOutboxCursor cursor){return view.Point(cursor);},resume_missing);
}
OrchardAccountDelivery::RequestProof OrchardAccountDelivery::ReadStoredCatalogRequestProofForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,bool shield,OrchardProofJobs& jobs,bool resume_missing){
    return ReadCatalogProofWithRestorePoints(w,session,p,view,
        shield?CatalogProofRequest::StoredShield:CatalogProofRequest::StoredSpend,
        id,{},{},{},0,jobs,[&view](RuntimeOutboxCursor cursor){return view.Point(cursor);},resume_missing);
}
OrchardAccountDelivery::RequestProof OrchardAccountDelivery::ReadCatalogShieldRequestProofForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs,bool resume_missing){
    return ReadCatalogProofWithRestorePoints(w,session,p,view,CatalogProofRequest::Shield,
        id,inputs,payments,outputs,fee,jobs,[&view](RuntimeOutboxCursor cursor){return view.Point(cursor);},resume_missing);
}
OrchardAccountDelivery::RequestProof OrchardAccountDelivery::ReadCatalogProofWithRestorePoints(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        CatalogProofRequest kind,const orchard::Hash& id,std::span<const orchard::ResolvedInput> inputs,
        std::span<const orchard::WalletPayment> payments,std::span<const orchard::TransparentOutput> outputs,
        uint64_t fee,OrchardProofJobs& jobs,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points,bool resume_missing){
    Check(!resume_missing||kind!=CatalogProofRequest::Any);
    Check(bool(points)&&id!=orchard::Hash{}&&p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
    Check(kind==CatalogProofRequest::Any||kind==CatalogProofRequest::Spend||kind==CatalogProofRequest::Shield||
        kind==CatalogProofRequest::StoredSpend||kind==CatalogProofRequest::StoredShield);
    if(kind==CatalogProofRequest::Spend)Check(!payments.empty()||!outputs.empty());
    if(kind==CatalogProofRequest::Shield)Check(!inputs.empty()&&!payments.empty());
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    std::unique_ptr<Owner::CapturedCatalog> captured;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        captured=Owner::CaptureCatalog(w,session,p);tx.Commit();
    }
    // Authenticate and restore the complete captured catalog with wallet,
    // seed and SQLite ownership released before inspecting executor state.
    const auto inventory=captured->Restore(points);
    const auto requested=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),
        [&](const auto& account){return account.number==p.account;});
    Check(requested!=inventory.accounts.end());
    const auto index=static_cast<size_t>(requested-inventory.accounts.begin());
    const auto& identity=captured->ownership.accounts[index].identity;
    const auto& queue=requested->state.account.Operations();const auto operation=queue.Entries().find(id);
    CheckRequest(operation!=queue.Entries().end(),OrchardRequestError::Code::RequestNotCurrent);
    if(kind==CatalogProofRequest::Spend){
        Check(operation->second.inputs.empty());
        CheckRequest(operation->second.request_commitment==SpendRequestCommitment(identity,p,id,payments,outputs,fee),
            OrchardRequestError::Code::RequestIdConflict);
    }else if(kind==CatalogProofRequest::Shield){
        CheckRequest(operation->second.request_commitment==ShieldRequestCommitment(identity,p,id,inputs,payments,outputs,fee),
            OrchardRequestError::Code::RequestIdConflict);
    }
    // Restore authenticated all current and retained detail/digest bindings.
    // Requiring the matching details here distinguishes spend from shield and
    // refuses older ID-only records; an ID alone never invents payment intent.
    if(kind==CatalogProofRequest::StoredSpend)
        Check(operation->second.spend_request.has_value()&&!operation->second.shield_request&&operation->second.inputs.empty());
    if(kind==CatalogProofRequest::StoredShield)
        Check(operation->second.shield_request.has_value()&&!operation->second.spend_request&&!operation->second.inputs.empty());
    const auto& entry=operation->second;
    RequestProof result{requested->state.revision,entry,{},{}};
    static_assert(std::is_nothrow_move_constructible_v<RequestProof>);
    // This is an as-of source check, not lasting chain readiness. Authorization
    // and admission still capture fresh selected state before exposing Ready.
    const auto head=view.Head();
    const bool eligible=resume_missing&&entry.phase==OrchardOperationQueue::Phase::Reserved&&
        !requested->state.account.Observations().contains(id);
    // Asked to finish a request that is not signed yet, in the format that the
    // next block no longer accepts: nothing was sent, so cancel it and say so
    // instead of signing a transaction that cannot be mined.
    if(eligible&&DineroPoolOpen(view)&&OrchardOperationQueue::IsOldFormat(entry)){
        (void)CancelReservedForReplay(w,session,p,view,id,&jobs);
        throw OrchardSavedPlanRetired();
    }
    std::unique_ptr<orchard::WalletKeys> recovery_keys;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto fresh=Owner::CaptureCatalog(w,session,p);captured->Recheck(*fresh);
        auto proof=jobs.CaptureOwned(id,{identity,p.domain.branch_id,session,lease->InstanceToken()},queue);
        result.state=proof.state;result.proof=std::move(proof.proof);
        if(eligible&&!result.state){
            Check(entry.recovery&&entry.request_commitment&&
                (entry.shield_request.has_value()!=entry.spend_request.has_value()));
            Owner owner(w,session,p,Owner::ExistingRead{});
            Check(Owner::CapturedCatalog::SameIdentity(owner.identity,identity));
            recovery_keys=std::make_unique<orchard::WalletKeys>(std::move(owner.keys));
        }
        tx.Commit();
    }
    if(!recovery_keys)return result; // Status reads and existing/Ready jobs never requeue.
    if(eligible){
        if(entry.shield_request)CheckShieldSourcePosition(view);
        else Check(head.sequence&&!head.digest.IsNull());
        for(const auto& account:inventory.accounts){
            const auto receipt=account.state.account.Delivery();
            Check(receipt.sequence==head.sequence&&receipt.digest==head.digest);
        }
        // Invokes the immutable source only outside wallet/SQLite ownership.
        Check(requested->state.account.Scan().Checkpoint()==points(head).checkpoint);
    }
    // The only place a saved plan is rebuilt. A plan of the first format
    // cannot be rebuilt by this build: cancel the operation here (no wallet
    // owner is held) instead of failing on its bytes, and say so.
    if(OrchardOperationQueue::SavedPlanVersion(entry)==std::optional<unsigned>(1)){
        recovery_keys.reset();
        (void)CancelReservedForReplay(w,session,p,view,id,&jobs);
        throw OrchardSavedPlanRetired();
    }
    const auto& details=entry.shield_request?*entry.shield_request:*entry.spend_request;
    auto signing=orchard::SigningContext::Create(p.domain,0,entry.inputs,details.outputs,details.fee_una);
    auto plan=orchard::WalletBundlePlan::Restore(*recovery_keys,*entry.recovery);
    recovery_keys.reset();
    const auto intent=plan.Intent(signing);
    Check(intent.Message()==entry.message&&intent.Nullifiers()==entry.nullifiers&&intent.Inputs().size()==entry.inputs.size());
    for(size_t i=0;i<entry.inputs.size();++i){
        const auto& a=intent.Inputs()[i];const auto& b=entry.inputs[i];
        Check(a.txid_wire==b.txid_wire&&a.output_index==b.output_index&&a.sequence==b.sequence&&
            a.amount_una==b.amount_una&&a.script_pub_key==b.script_pub_key);
    }
    std::unique_ptr<OrchardProofJobs::Submission> submission;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        auto fresh=Owner::CaptureCatalog(w,session,p);captured->Recheck(*fresh);
        const OrchardProofJobs::Binding binding{identity,p.domain.branch_id,session,lease->InstanceToken()};
        auto proof=jobs.CaptureOwned(id,binding,queue);
        result.state=proof.state;result.proof=std::move(proof.proof);
        if(!result.state){
            submission=jobs.PrepareOwned(id,binding,std::move(plan),std::move(signing));
            submission->Bind(queue);
        }
        tx.Commit();
    }
    // A failed read/COMMIT drops only the unpublished task; original durable
    // reservations and all existing jobs remain untouched. Publish is noexcept.
    if(submission&&submission->Publish())result.state=OrchardProofJobs::State::Queued;
    return result;
}
std::unique_ptr<OrchardCatalogFinalizationPlan> OrchardAccountDelivery::PrepareFinalizationWithRestorePoints(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,const orchard::Hash& id,
        std::optional<uint64_t> expected,OrchardProofJobs* jobs,bool shield,
        std::span<const orchard::ResolvedInput> inputs,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    Check(bool(points)&&id!=orchard::Hash{}&&p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
    Check(!shield||(jobs&&!inputs.empty()&&!payments.empty()));
    std::unique_ptr<Owner::CapturedCatalog> captured;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        captured=Owner::CaptureCatalog(w,session,p);tx.Commit();
    }
    // The selected service calls preparation before acquiring its source lock.
    // No caller wallet lease/transaction is accepted, and no source callback is
    // retained in the returned plan or invoked by its writer.
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    auto inventory=captured->Restore(points);
    const auto requested=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),
        [&](const auto& account){return account.number==p.account;});
    Check(requested!=inventory.accounts.end()&&(!expected||requested->state.revision==*expected));
    const auto index=static_cast<size_t>(requested-inventory.accounts.begin());
    const auto& identity=captured->ownership.accounts[index].identity;
    const auto& queue=requested->state.account.Operations();const auto operation=queue.Entries().find(id);
    Check(operation!=queue.Entries().end());
    if(shield)Check(operation->second.request_commitment==ShieldRequestCommitment(identity,p,id,inputs,payments,outputs,fee));
    else Check(operation->second.inputs.empty());
    auto data=std::make_unique<OrchardCatalogFinalizationPlan::Data>(OrchardCatalogFinalizationPlan::Data{
        std::move(captured),p,session,id,index,std::move(requested->state),jobs,shield,
        {inputs.begin(),inputs.end()},{outputs.begin(),outputs.end()},fee,{},{},{}});
    const auto& operation_entry=data->current.account.Operations().Entries().at(id);
    if(jobs){
        auto proof=jobs->CaptureOwned(id,{identity,p.domain.branch_id,session,data->captured->instance},data->current.account.Operations());
        if(proof.state)Check(proof.state==OrchardProofJobs::State::Succeeded&&proof.proof);
        else Check(operation_entry.phase==OrchardOperationQueue::Phase::Ready);
        data->job_state=proof.state;data->proof=std::move(proof.proof);data->job_token=std::move(proof.token);
    }
    if(operation_entry.phase!=OrchardOperationQueue::Phase::Ready){
        Check(data->current.revision<static_cast<uint64_t>(INT64_MAX)&&
            data->captured->ownership.retained_rows<OrchardOwnershipInventory::kMaxRows);
        auto& retained=data->captured->bytes[index]->retained;retained.reserve(retained.size()+1);
    }
    return std::unique_ptr<OrchardCatalogFinalizationPlan>(new OrchardCatalogFinalizationPlan(std::move(data)));
}
OrchardAccountDelivery::FinalizedProof OrchardAccountDelivery::CommitCatalogFinalization(
        WalletManager& w,uint64_t session,std::unique_ptr<OrchardCatalogFinalizationPlan> plan,
        const consensus::VerifiedOrchardAuthorizations& authorization,const std::function<void()>& current_source){
    Check(plan&&plan->data_&&plan->data_->session==session);
    auto data=std::move(plan->data_); // Every outcome consumes this process-local preparation.
    const auto& p=data->profile;const auto& id=data->operation;
    const auto& current=data->current;const auto& entry=current.account.Operations().Entries().at(id);
    const bool already_ready=entry.phase==OrchardOperationQueue::Phase::Ready;
    if(data->shield)CheckShieldSnapshot(authorization.Transparent().Snapshot(),data->inputs);
    else Check(authorization.Transaction().Inputs().empty());
    if(data->proof){
        const auto& envelope=authorization.Transaction();
        const auto exact=data->shield?
            orchard::TransactionEnvelope::Create(0,envelope.Inputs(),data->outputs,data->fee,data->proof->Bytes()):
            orchard::TransactionEnvelope::Create(envelope.LockTime(),{},envelope.Outputs(),envelope.ExplicitFee(),data->proof->Bytes());
        Check(exact.CanonicalBytes()==authorization.Orchard().CanonicalBytes());
    }
    // State preparation and encoding use only restored immutable data and the
    // already-verified authorization. No scan restore or source lookup occurs.
    auto next=[&]{
        if(!data->shield)return current.account.SetReady(id,authorization);
        Check(!already_ready||entry.shield_ready_time.has_value());
        const auto now=std::time(nullptr);Check(already_ready||now>0);
        return current.account.SetShieldReady(id,authorization,already_ready?*entry.shield_ready_time:static_cast<uint64_t>(now));
    }();
    auto encoded=next.Encode();
    FinalizedProof result{{current.revision+(already_ready?0:1),std::move(next)},false};
    static_assert(std::is_nothrow_move_constructible_v<FinalizedProof>);
    const auto& identity=data->captured->ownership.accounts[data->index].identity;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        {auto fresh=Owner::CaptureCatalog(w,session,p);data->captured->Recheck(*fresh);}
        if(data->jobs){
            auto fresh=data->jobs->CaptureOwned(id,{identity,p.domain.branch_id,session,lease->InstanceToken()},current.account.Operations());
            Check(fresh.state==data->job_state&&fresh.token==data->job_token&&bool(fresh.proof)==bool(data->proof));
            if(fresh.proof)Check(fresh.proof->Bytes()==data->proof->Bytes());
        }
        {
            Owner owner(w,session,p,Owner::ExistingRead{});
            Check(Owner::CapturedCatalog::SameIdentity(owner.identity,identity));
            // The exact shield history and Ready snapshot share this FULL
            // transaction; history checks do not bypass the snapshot SQL guards.
            if(data->shield)lease->StageShieldHistoryInTransaction(*owner.seed,
                Owner::ShieldHistory(result.state.account.Operations().Entries().at(id)),already_ready);
            if(!already_ready){
                RecordSignedInTransaction(lease->Database(),id); // signed here, handed to nothing yet
                const auto revision=owner.store.StageReplaceRetaining(current.revision,encoded);
                Check(revision==result.state.revision);
                auto& bytes=*data->captured->bytes[data->index];
                bytes.retained.push_back(std::move(bytes.current));++data->captured->ownership.retained_rows;
                bytes.current={revision,std::move(encoded)};
            }
        }
        // Authenticate every expected account/archive again after the writes.
        // A late SQL refusal or altered other owner rolls back history and Ready.
        {auto fresh=Owner::CaptureCatalog(w,session,p);data->captured->Recheck(*fresh);}
        if(current_source)current_source();
        tx.Commit();
    }
    if(data->jobs)result.retired_job=data->jobs->RetireCaptured(id,data->job_token);
    return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::ReadyCatalogSpendForReplay(
        WalletManager& w,uint64_t session,const Profile& p,uint64_t expected,const RuntimeAccountReplay& view,
        const orchard::Hash& id,const consensus::VerifiedOrchardAuthorizations& authorization){
    Check(authorization.Transaction().Inputs().empty());
    auto plan=PrepareFinalizationWithRestorePoints(w,session,p,view,id,expected,nullptr,false,{},{},{},0,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
    return CommitCatalogFinalization(w,session,std::move(plan),authorization).state;
}
OrchardAccountDelivery::FinalizedProof OrchardAccountDelivery::FinalizeCatalogProofForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,
        const orchard::Hash& id,const consensus::VerifiedOrchardAuthorizations& authorization,OrchardProofJobs& jobs){
    Check(authorization.Transaction().Inputs().empty());
    auto plan=PrepareFinalizationWithRestorePoints(w,session,p,view,id,{},&jobs,false,{},{},{},0,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
    return CommitCatalogFinalization(w,session,std::move(plan),authorization);
}
std::unique_ptr<orchard::TransactionEnvelope> OrchardAccountDelivery::SignShieldProofForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,const orchard::Hash& id,
        std::span<const orchard::ResolvedInput> inputs,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,
        const consensus::OrchardCoinSnapshot& snapshot,OrchardProofJobs& jobs){
    return SignShieldWithRestorePoints(w,session,p,view,id,inputs,payments,outputs,fee,snapshot,jobs,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
std::unique_ptr<orchard::TransactionEnvelope> OrchardAccountDelivery::SignShieldWithRestorePoints(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,const orchard::Hash& id,
        std::span<const orchard::ResolvedInput> inputs,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,
        const consensus::OrchardCoinSnapshot& snapshot,OrchardProofJobs& jobs,
        const std::function<RestorePoint(RuntimeOutboxCursor)>& points){
    CheckShieldSnapshot(snapshot,inputs);
    Check(bool(points)&&id!=orchard::Hash{}&&p.domain.network_code<=2&&p.account<0x80000000&&p.activation>0);
    std::unique_ptr<Owner::CapturedCatalog> catalog;
    {
        auto lease=w.AcquireDatabaseLease();
        Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
        catalog=Owner::CaptureCatalog(w,session,p);tx.Commit();
    }
    // Full restoration and all replay callbacks precede the signing key owner.
    // The service has already released selected ownership after coin capture.
    const auto context=view.Profile();
    Check(context.activation_height==p.activation&&context.domain.network_code==p.domain.network_code&&
        context.domain.genesis_wire==p.domain.genesis_wire&&context.domain.branch_id==p.domain.branch_id);
    auto inventory=catalog->Restore(points);
    const auto account=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),
        [&](const auto& e){return e.number==p.account;});Check(account!=inventory.accounts.end());
    const auto index=static_cast<size_t>(account-inventory.accounts.begin());
    const auto& identity=catalog->ownership.accounts[index].identity;
    const auto& queue=account->state.account.Operations();const auto found=queue.Entries().find(id);
    Check(found!=queue.Entries().end()&&found->second.phase==OrchardOperationQueue::Phase::Reserved&&
          !account->state.account.Observations().contains(id)&&
          found->second.request_commitment==ShieldRequestCommitment(identity,p,id,inputs,payments,outputs,fee));
    auto lease=w.AcquireDatabaseLease();
    Check(lease->Session()==session&&lease->Database()&&w.database_leases_==1);
    RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
    {auto fresh=Owner::CaptureCatalog(w,session,p);catalog->Recheck(*fresh);}
    std::unique_ptr<orchard::TransactionEnvelope> result;
    {
        Owner owner(w,session,p,Owner::ExistingRead{});
        Check(Owner::CapturedCatalog::SameIdentity(owner.identity,identity));
        auto captured=jobs.CaptureOwned(id,{owner.identity,p.domain.branch_id,session,lease->InstanceToken()},queue);
        Check(captured.state==OrchardProofJobs::State::Succeeded&&captured.proof);
        const auto& envelope=snapshot.Transaction();auto signed_inputs=envelope.Inputs();
        for(const auto& input:signed_inputs)Check(input.witness.empty());
        const std::vector<orchard::TransparentOutput> requested_outputs(outputs.begin(),outputs.end());
        const auto exact=orchard::TransactionEnvelope::Create(0,signed_inputs,requested_outputs,fee,captured.proof->Bytes());
        Check(exact.CanonicalBytes()==envelope.CanonicalBytes()&&snapshot.SigningDigest(p.domain)==found->second.message);
        for(size_t i=0;i<inputs.size();++i){
            auto key=lease->ResolveSigningKeyInTransaction(util::hex(inputs[i].script_pub_key),*owner.seed);
            Check(key&&key->script==inputs[i].script_pub_key);
            signed_inputs[i].witness=SignShieldInput(*key,consensus::OrchardTransparentSigningDigest(snapshot,p.domain,i));
        }
        result=std::make_unique<orchard::TransactionEnvelope>(
            orchard::TransactionEnvelope::Create(0,signed_inputs,requested_outputs,fee,captured.proof->Bytes()));
    }
    // Release the signing seed before the second complete catalog capture.
    // Failure returns no signatures and never retires the proof or reservation.
    {auto fresh=Owner::CaptureCatalog(w,session,p);catalog->Recheck(*fresh);}
    tx.Commit();return result; // Service retains bytes privately until Ready commits.
}
std::unique_ptr<OrchardCatalogFinalizationPlan> OrchardAccountDelivery::PrepareShieldFinalizationForReplay(
        WalletManager& w,uint64_t session,const Profile& p,const RuntimeAccountReplay& view,const orchard::Hash& id,
        std::span<const orchard::ResolvedInput> inputs,std::span<const orchard::WalletPayment> payments,
        std::span<const orchard::TransparentOutput> outputs,uint64_t fee,OrchardProofJobs& jobs){
    return PrepareFinalizationWithRestorePoints(w,session,p,view,id,{},&jobs,true,inputs,payments,outputs,fee,
        [&view](RuntimeOutboxCursor cursor){return view.Point(cursor);});
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::ApplyForReplay(WalletManager& w,uint64_t session,const Profile& p,
        uint64_t expected,const RuntimeAccountReplay& view,uint64_t sequence){
    const auto event_handle=view.Event(sequence);const auto& event=*event_handle;
    Owner owner(w,session,p);Transaction tx(owner.lease->Database());
    auto current=owner.RestoreReplay(p,view);Check(current.revision==expected);
    current=owner.Reconcile(std::move(current),p,view);
    auto result=[&]{
        if(!event.IsOrchardProfile())return owner.Replace(current.revision,current.account.ApplyHistoricalDelivery(event));
        if(event.direction==RuntimeBlockDirection::Connect){
            auto next=current.account.AdvanceDelivery(event,*view.Block(sequence),*view.State(sequence),*view.Authorizations(sequence))
                .WithParentSnapshotRevision(current.revision);
            RecordExpiredInTransaction(owner.lease->Database(),p.account,Expired(current.account,next));
            return owner.Replace(current.revision,std::move(next));
        }
        if(!current.account.ParentSnapshotRevision())
            if(auto next=Owner::Follow(current.account,view,Owner::EndOfRewind(view,sequence),p,owner.fvk)){
                RecordExpiredInTransaction(owner.lease->Database(),p.account,Expired(current.account,*next));
                return owner.Replace(current.revision,std::move(*next));
            }
        return owner.Undo(p,current,event,*view.Block(sequence),view.Point(event.cursor));
    }();
    result=owner.Reconcile(std::move(result),p,view);tx.Commit();return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::ReconcileForReplay(WalletManager& w,uint64_t session,const Profile& p,
        uint64_t expected,const RuntimeAccountReplay& view){
    Owner owner(w,session,p);Transaction tx(owner.lease->Database());
    auto current=owner.RestoreReplay(p,view);Check(current.revision==expected);
    auto result=owner.Reconcile(std::move(current),p,view);tx.Commit();return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::Connect(WalletManager& w,uint64_t s,const Profile& p,uint64_t expected,
        const RestorePoint& point,const RuntimeOutboxEvent& event,const OrchardBlockCandidate& block,
        const consensus::PreparedOrchardState& state,std::span<const consensus::VerifiedOrchardAuthorizations> auths){
    Owner owner(w,s,p);Transaction tx(owner.lease->Database());auto current=owner.Restore(p,point);Check(current.revision==expected);
    auto result=owner.Replace(expected,current.account.AdvanceDelivery(event,block,state,auths).WithParentSnapshotRevision(expected));tx.Commit();return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::Disconnect(WalletManager& w,uint64_t s,const Profile& p,uint64_t expected,
        const RestorePoint& point,const RuntimeOutboxEvent& event,const OrchardBlockCandidate& block,const RestorePoint& parent){
    Owner owner(w,s,p);Transaction tx(owner.lease->Database());auto current=owner.Restore(p,point);Check(current.revision==expected);
    auto result=owner.Undo(p,current,event,block,parent);tx.Commit();return result;
}
OrchardAccountDelivery::Applied OrchardAccountDelivery::Historical(WalletManager& w,uint64_t s,const Profile& p,uint64_t expected,
        const RestorePoint& point,const RuntimeOutboxEvent& event){
    Owner owner(w,s,p);Transaction tx(owner.lease->Database());auto current=owner.Restore(p,point);Check(current.revision==expected);
    auto result=owner.Replace(expected,current.account.ApplyHistoricalDelivery(event));tx.Commit();return result;
}
bool OrchardAccountDelivery::ArchiveFinished(WalletManager& w,uint64_t session,const RuntimeAccountReplay& view,
        const CatalogEnrolled& catalog,const std::function<void()>& fence){
    // Each move writes the account again, so wait for a few, and take only so
    // many at once that nobody waits long for the wallet.
    constexpr size_t kFewest=8,kMost=32;
    std::vector<std::pair<const Enrolled*,std::vector<orchard::Hash>>> moves;
    for(const auto& enrolled:catalog.accounts){
        const auto& account=enrolled.state.account;
        const bool filling=account.Operations().Entries().size()>=OrchardOperationQueue::kMaxPending/2;
        const uint64_t depth=filling?10:100;
        std::vector<std::pair<uint32_t,orchard::Hash>> buried;
        for(const auto& [id,seen]:account.Observations())
            if(seen.outcome==OrchardAccountState::OperationOutcome::Confirmed&&
               seen.height+depth<=account.Scan().Checkpoint().height)buried.emplace_back(seen.height,id);
        if(buried.size()<kFewest)continue;
        std::sort(buried.begin(),buried.end());buried.resize(std::min(buried.size(),kMost));
        auto& move=moves.emplace_back(&enrolled,std::vector<orchard::Hash>{}).second;
        for(const auto& [height,id]:buried)move.push_back(id);
    }
    if(moves.empty())return false;
    const auto context=view.Profile();
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    auto* db=lease->Database();RequireShieldFullSync(db);Transaction tx(db);
    const auto seed=lease->CopyRecoverySeed(session);
    for(const auto& [enrolled,operations]:moves){
        const Profile profile{context.domain,context.activation_height,enrolled->number};
        OrchardOperationArchive archive(db,ExistingIdentity(db,profile),context.domain,seed->Bytes());
        auto current=enrolled->state;const auto receipt=current.account.Delivery();
        Check(RuntimeOutboxCursor{receipt.sequence,receipt.digest}==view.Head());
        const auto point=view.Point(view.Head());
        for(const auto& id:operations){
            auto staged=archive.StageCompleted(current.revision,current.account,id,point.lookups);
            current={staged.revision,std::move(staged.account)};
        }
    }
    // The inventory must still authenticate as a whole.
    (void)OrchardOwnershipInventory::Read(db,seed->Bytes());
    if(fence)fence();
    tx.Commit();return true;
}
bool OrchardAccountDelivery::AccountsHaveRead(WalletManager& w,const Profile& source,const uint256& origin,
        const RuntimeOutboxCursor& head){
    auto lease=w.AcquireDatabaseLease();auto* db=lease->Database();Check(db);
    RequireShieldFullSync(db);Transaction tx(db);
    auto seed=lease->CopyRecoverySeed(lease->Session());
    const auto catalog=OrchardAccountCatalog::Read(db,seed->Bytes());
    if(!catalog||!catalog->KnownInventory())return true; // No private account.
    for(const auto& entry:catalog->accounts){
        const Profile p{source.domain,source.activation,entry.account};
        const Owner::ViewingKey fvk(orchard::WalletKeys::FromSeed(seed->Bytes(),entry.account));
        const auto saved=orchard::WalletSnapshotStore(db,ExistingIdentity(db,p),seed->Bytes()).Read();Check(saved.has_value());
        const auto receipt=OrchardAccountState::ReadDeliveryMetadata(saved->state,p.domain,fvk.bytes,p.activation,origin);
        if(receipt.sequence!=head.sequence||receipt.digest!=head.digest)return false;
    }
    return true;
}

bool OrchardAccountDelivery::HasOtherRecordAccounts(WalletManager& w,uint64_t session,const RuntimeAccountReplay& view){
    auto lease=w.AcquireDatabaseLease();auto* db=lease->Database();Check(lease->Session()==session&&db);
    RequireShieldFullSync(db);Transaction tx(db);
    const auto seed=lease->CopyRecoverySeed(session);
    const auto catalog=OrchardAccountCatalog::Read(db,seed->Bytes());
    if(!catalog||!catalog->KnownInventory())return false; // No private account.
    const auto facts=view.Profile();
    for(const auto& entry:catalog->accounts){
        const Profile p{facts.domain,facts.activation_height,entry.account};
        const Owner::ViewingKey viewing(orchard::WalletKeys::FromSeed(seed->Bytes(),entry.account));
        const auto saved=orchard::WalletSnapshotStore(db,ExistingIdentity(db,p),seed->Bytes()).Read();Check(saved.has_value());
        if(!Owner::InRecord(view,saved->state,p,viewing))return true;
    }
    return false;
}
size_t OrchardAccountDelivery::RescanOtherRecordAccounts(WalletManager& w,uint64_t session,const RuntimeAccountReplay& view){
    const auto facts=view.Profile();const auto head=view.Head();
    const auto capture=[&]{return Owner::CaptureCatalog(w,session,{facts.domain,facts.activation_height,0});};
    std::unique_ptr<Owner::CapturedCatalog> captured;
    {
        auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
        RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());captured=capture();tx.Commit();
    }
    // The scan holds no wallet owner. It can take minutes.
    struct Rescanned {Profile profile;uint64_t revision;orchard::WalletStateBytes state;std::vector<ExpiredOperation> expired;};
    std::vector<Rescanned> rescanned;
    for(size_t i=0;i<captured->bytes.size();++i){
        const auto& saved=*captured->bytes[i];
        const Profile p{facts.domain,facts.activation_height,captured->ownership.accounts[i].entry.account};
        if(Owner::InRecord(view,saved.current.state,p,saved.viewing))continue;
        const auto next=Owner::Rescan(saved.current.state,view,head,p,saved.viewing);
        if(!next)throw OtherRecordError();
        const auto before=OrchardAccountState::RestoreForRescan(saved.current.state,p.domain,saved.viewing.bytes,
            p.activation,view.ActivationOrigin().checkpoint.block_hash);
        rescanned.push_back({p,saved.current.revision,next->Encode(),Expired(before,*next)});
    }
    if(rescanned.empty())return 0;
    auto lease=w.AcquireDatabaseLease();Check(lease->Session()==session&&lease->Database());
    RequireShieldFullSync(lease->Database());Transaction tx(lease->Database());
    captured->Recheck(*capture());
    for(const auto& next:rescanned){
        // It has no link to the states saved before it: they stand in the other
        // record. BoundRetainedHistory removes them with the next ones.
        Owner owner(w,session,next.profile,Owner::ExistingRead{});
        Check(owner.store.StageReplace(next.revision,next.state)==next.revision+1);
        RecordExpiredInTransaction(lease->Database(),next.profile.account,next.expired);
    }
    (void)capture(); // What was written authenticates as a whole.
    tx.Commit();
    return rescanned.size();
}

size_t OrchardAccountDelivery::BoundRetainedHistory(WalletManager& w,uint64_t session,const RuntimeAccountReplay& view,
        size_t window_for_test){
    Check(window_for_test<=kRetainedWindow);
    struct Statement {
        sqlite3_stmt* p=nullptr;
        Statement(sqlite3* db,const char* sql){Check(sqlite3_prepare_v2(db,sql,-1,&p,nullptr)==SQLITE_OK);}
        ~Statement(){sqlite3_finalize(p);}
        Statement(const Statement&)=delete;
    };
    auto lease=w.AcquireDatabaseLease();
    Check(lease->Session()==session&&lease->Database());
    auto* db=lease->Database();
    {
        // Cheap precheck without the seed: nothing to do below the threshold.
        Statement exists(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name='orchard_wallet_retained'");
        if(sqlite3_step(exists.p)!=SQLITE_ROW)return 0;
        Statement most(db,"SELECT coalesce(max(n),0) FROM (SELECT count(*) AS n FROM orchard_wallet_retained GROUP BY wallet_id,account)");
        Check(sqlite3_step(most.p)==SQLITE_ROW);
        // A catalog with at most 128 accounts has the full 256-parent window
        // plus 64 rows of slack. Every catalog account needs a current row, so
        // <=128 current rows is a safe cheap upper bound on account count.
        // Larger (older) catalogs use the minimum 1,024-account allowance.
        // The archive's rows are in this table too, each under an id of its own.
        Statement current(db,"SELECT count(*) FROM orchard_wallet_snapshots WHERE wallet_id="
            "(SELECT runtime_delivery_id FROM wallet_meta WHERE id=1)");
        Check(sqlite3_step(current.p)==SQLITE_ROW);
        const auto current_rows=uint64_t(sqlite3_column_int64(current.p,0));
        const auto allowance=current_rows<=kMaxRetainedAccounts?
            kRetainedWindow+kRetainedSlack:RetainedShareFor(OrchardAccountCatalog::kMaxAccounts);
        const auto most_rows=uint64_t(sqlite3_column_int64(most.p,0));
        if(window_for_test?most_rows<=window_for_test:most_rows<=allowance)return 0;
    }
    RequireShieldFullSync(db);Transaction tx(db);
    auto seed=lease->CopyRecoverySeed(session);
    const auto catalog=OrchardAccountCatalog::Read(db,seed->Bytes());Check(catalog&&catalog->KnownInventory());
    const auto facts=view.Profile();
    const auto origin=view.Point({}).checkpoint.block_hash;
    const size_t window=window_for_test?window_for_test:RetainedWindowFor(catalog->accounts.size());
    const size_t slack=window_for_test?0:RetainedSlackFor(catalog->accounts.size());
    Check(window>0&&catalog->accounts.size()*(window+slack)<=kRetainedBudget);
    // Every retained revision of an account restores with the same key.
    const ValidatedViewingKeyScope viewing_once;
    size_t deleted=0;
    for(const auto& entry:catalog->accounts){
        Check(entry.network==facts.domain.network_code&&entry.genesis==facts.domain.genesis_wire&&
              entry.branch==facts.domain.branch_id&&entry.activation==facts.activation_height);
        const Profile p{facts.domain,facts.activation_height,entry.account};
        const auto identity=ExistingIdentity(db,p);
        uint64_t rows=0;
        {
            Statement count(db,"SELECT count(*) FROM orchard_wallet_retained WHERE wallet_id=? AND account=?");
            Check(sqlite3_bind_blob(count.p,1,identity.wallet_id.data(),32,SQLITE_STATIC)==SQLITE_OK&&
                  sqlite3_bind_int64(count.p,2,sqlite3_int64(entry.account))==SQLITE_OK&&
                  sqlite3_step(count.p)==SQLITE_ROW);
            rows=uint64_t(sqlite3_column_int64(count.p,0));
        }
        if(rows<=window+slack)continue;
        const auto keys=orchard::WalletKeys::FromSeed(seed->Bytes(),entry.account);
        const Owner::ViewingKey fvk(keys);
        orchard::WalletSnapshotStore store(db,identity,seed->Bytes());
        const auto current=store.Read();Check(current.has_value());
        auto parent=OrchardAccountMetadata::Read(current->state,p.domain,fvk.bytes,p.activation).ParentSnapshotRevision();
        Check(parent<current->revision);
        std::vector<uint64_t> keep;uint64_t cut=0;std::optional<orchard::WalletStateBytes> cut_state;
        auto upper=current->revision;
        while(parent&&keep.size()<window){
            Check(parent<upper);
            const auto row=store.ReadRetained(parent);
            const auto metadata=OrchardAccountMetadata::Read(row.state,p.domain,fvk.bytes,p.activation);
            keep.push_back(parent);
            if(keep.size()==window&&metadata.ParentSnapshotRevision()){
                // Restore the authenticated parent and re-encode it with no
                // older link. Its own receipt still resolves in this view.
                const auto receipt=OrchardAccountState::ReadDeliveryMetadata(row.state,p.domain,fvk.bytes,p.activation,origin);
                const auto point=view.Point({receipt.sequence,receipt.digest});
                const auto prior=OrchardAccountState::Restore(row.state,p.domain,fvk.bytes,p.activation,
                    point.checkpoint,point.lookups);
                Check(prior.ParentSnapshotRevision()==metadata.ParentSnapshotRevision());
                cut=parent;cut_state=prior.WithParentSnapshotRevision(0).Encode();
            }
            upper=parent;parent=metadata.ParentSnapshotRevision();
        }
        // An empty keep (current has no parent link) means every retained row
        // is unreachable from the current owner: authenticate, then delete.
        store.PruneActive(keep,cut,cut_state?&*cut_state:nullptr);
        deleted+=size_t(rows-keep.size());
    }
    // The pruned inventory must still authenticate as a whole.
    (void)OrchardOwnershipInventory::Read(db,seed->Bytes());
    tx.Commit();
    return deleted;
}
} // namespace dinero::wallet
