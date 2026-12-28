#include "rpc/orchard_account_rpc.h"
#include "consensus/orchard_profile.h"
#include "daemon/daemon_context.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/services/p2p_service.h"
#include "daemon/config.h"
#include "daemon/orchard_light_node_notice.h"
#include "daemon/services/wallet_service.h"
#include <stdexcept>
#include <optional>
#include <algorithm>
#include <array>
#include <set>
#include <iterator>
#include <string_view>
#include <vector>
#include <utility>
#include "util/hex.h"
#if DINERO_WALLET_RAW_ORCHARD
#include "wallet/orchard_account_delivery.h"
#ifdef DINERO_SHIELDED_POOL
#include "wallet/dinero_private_wallet.h"
#include "consensus/dinero_shielded_release.h"
#endif
#include "wallet/authenticated_shield_inputs.h"
#include "rpc/orchard_issuance_retry.h"
#include "daemon/services/mempool_service.h"
#include "daemon/utreexo_tx_reader.h"
#include "consensus/orchard_authorization.h"
#include "address/addr_codec.h"
#include "wallet/address.h"
#include "wallet/p2mr_address.h"
#include "wallet/runtime_account_replay.h"
#include "wallet/runtime_origin_projection.h"
#include "p2p/orchard_phone_history.h"
#include <sqlite3.h>
#endif

bool rpc_context_native_v3_ordinary_inventory_ready(
    const ExecutionContext& ctx,const std::string& wallet_name) {
#if DINERO_WALLET_RAW_ORCHARD
    if(!ctx.daemon || !ctx.daemon->wallet)return false;
    const auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
    if(!wallet)return false;
    try {
        auto use=dinero::WalletService::AcquireWalletUse(wallet);
        return dinero::wallet::OrchardAccountDelivery::NativeV3OrdinaryPaymentInventoryReady(
            use->Wallet(),wallet_name);
    } catch(const std::exception&) { return false; }
#else
    (void)ctx;(void)wallet_name;return false;
#endif
}

namespace {
constexpr const char* OrchardBindingContextKey="orchard.request_wallet_binding";
class OrchardBindingError final:public std::runtime_error {
public:
    const std::string code;
    OrchardBindingError(const char* c,const std::string& message):std::runtime_error(message),code(c){}
};
class OrchardHistoryIncomplete final:public std::runtime_error {
public:
    OrchardHistoryIncomplete():std::runtime_error("Orchard receipt history requires complete replay"){}
};
void OrchardRpcFailure(din::Json& result,const std::exception& error) {
    result.clear();result["error"]=error.what();
    if(dynamic_cast<const OrchardHistoryIncomplete*>(&error))result["error_code"]="history_incomplete";
    if(const auto* binding=dynamic_cast<const OrchardBindingError*>(&error))result["error_code"]=binding->code;
#if DINERO_WALLET_RAW_ORCHARD
    if(dynamic_cast<const dinero::wallet::ShieldFundingPending*>(&error)){
        result["error_code"]="funding_source_pending";result["retryable"]=true;
    }
    if(const auto* request=dynamic_cast<const dinero::wallet::OrchardRequestError*>(&error)) {
        using Code=dinero::wallet::OrchardRequestError::Code;
        switch(request->Reason()) {
            case Code::StaleAccountRevision:result["error_code"]="stale_account_revision";break;
            case Code::RequestIdConflict:result["error_code"]="request_id_conflict";break;
            case Code::RequestNotCurrent:result["error_code"]="request_not_current";break;
        }
    }
    if(dynamic_cast<const dinero::wallet::OrchardSavedPlanRetired*>(&error)) {
        // The operation is gone. Asking again cannot bring it back.
        result["error_code"]="saved_plan_retired";result["retryable"]=false;result["cancelled"]=true;
    }
#ifdef DINERO_SHIELDED_POOL
    if(dynamic_cast<const dinero::wallet::DineroQuoteChanged*>(&error)) {
        // Nothing was signed for it: ask for a new quote.
        result["error_code"]="quote_changed";result["retryable"]=false;
    }
#endif
    if(const auto* refusal=dynamic_cast<const dinero::wallet::OrchardSwitchRefusal*>(&error)) {
        using Kind=dinero::wallet::OrchardSwitchRefusal::Kind;
        result["error_code"]=refusal->Reason()==Kind::OldAddress?"old_private_address":
            refusal->Reason()==Kind::NewAddress?"new_private_address_early":"private_coins_need_update";
        result["retryable"]=false;
    }
    if(dynamic_cast<const dinero::wallet::OrchardTooManyPending*>(&error)) {
        result["error_code"]="too_many_pending";result["retryable"]=true;
    }
    if(dynamic_cast<const dinero::wallet::OrchardAccountNotFound*>(&error)) {
        result["error_code"]="account_not_found";result["retryable"]=false;
    }
    if(const auto* cancel=dynamic_cast<const dinero::wallet::OrchardOperationNotCancellable*>(&error)) {
        using Code=dinero::wallet::OrchardOperationNotCancellable::Code;
        const char* code="operation_not_found";
        switch(cancel->Reason()) {
            case Code::Signed:code="operation_signed";break;
            case Code::NotSigned:code="operation_not_signed";break;
            case Code::Shield:code="operation_is_shield";break;
            case Code::MayHaveLeft:code="operation_may_have_left";break;
            case Code::InMempool:code="operation_in_mempool";break;
            case Code::Observed:code="operation_observed";break;
            case Code::Cancelled:code="operation_cancelled";break;
            default:break;
        }
        result["error_code"]=code;result["retryable"]=false;
    }
    if(dynamic_cast<const dinero::wallet::OrchardInsufficientForFee*>(&error)) {
        result["error_code"]="insufficient_funds";result["retryable"]=false;
    }
    if(const auto* fee=dynamic_cast<const dinero::wallet::OrchardFeeBelowMinimum*>(&error)) {
        // Nothing was reserved. Retrying the same request cannot succeed; a
        // higher fee or a payment that uses fewer notes can.
        result["error_code"]="fee_below_minimum";result["retryable"]=false;
        result["required_fee_una"]=Json::UInt64(fee->RequiredFeeUna());
        result["virtual_size"]=Json::UInt64(fee->VirtualSize());
    }
    if(const auto* proof=dynamic_cast<const dinero::wallet::OrchardProofUnavailable*>(&error)) {
        result["error_code"]="proof_not_ready";
        const auto state=proof->ObservedState();
        const char* value="missing";
        if(state)switch(*state) {
            case dinero::wallet::OrchardProofJobs::State::Queued:value="queued";break;
            case dinero::wallet::OrchardProofJobs::State::Running:value="running";break;
            case dinero::wallet::OrchardProofJobs::State::CancelRequested:value="cancel_requested";break;
            case dinero::wallet::OrchardProofJobs::State::Failed:value="failed";break;
            case dinero::wallet::OrchardProofJobs::State::Cancelled:value="cancelled";break;
            case dinero::wallet::OrchardProofJobs::State::Succeeded:value="result_unavailable";break;
            default:value="unavailable";break;
        }
        result["proof_state"]=value;
        result["reservation_retained"]=true;
    }
#endif
}
bool OrchardBindingShape(const din::Json& value) {
    if(!value.isString())return false;
    const auto text=value.asString();
    return text.size()==64 && std::all_of(text.begin(),text.end(),[](char c){
        return (c>='0'&&c<='9')||(c>='a'&&c<='f');
    });
}
#if DINERO_WALLET_RAW_ORCHARD
std::string OrchardBindingValue(dinero::WalletManager::DatabaseLease& lease,bool require_ready=true) {
    if(require_ready)lease.RequireOrchardWalletReady();
    // #939: a native wallet whose v3 enrollment is still Pending has a frozen
    // ownership inventory that the reconcile rechecks; no Orchard request may
    // change it. A native-complete wallet's Orchard accounts are delivered by
    // the v3 Orchard route (phase 3); Orchard spends refuse separately.
    if(require_ready && lease.NativeV3TransparentState()==dinero::WalletManager::NativeV3State::Pending)
        throw OrchardBindingError("wallet_native_shielded_unavailable_on_v3",
            dinero::WalletManager::kNativeWalletShieldedUnavailableOnV3);
    const auto bytes=lease.RpcBinding();
    return util::hex(std::vector<unsigned char>(bytes.begin(),bytes.end()));
}
void CheckOrchardRequestWallet(const ExecutionContext& ctx,dinero::WalletManager::DatabaseLease& lease) {
    if(!ctx.walletName.empty() && ctx.walletName!=lease.WalletName())
        throw std::runtime_error("Selected wallet does not match request");
    // Public registry entry points always set this binding. Existing direct
    // C++ component calls retain their explicit service/session ownership.
    const auto expected=ctx.metadata.find(OrchardBindingContextKey);
    if(expected!=ctx.metadata.end() && expected->second!=OrchardBindingValue(lease))
        throw OrchardBindingError("wallet_binding_mismatch","Wallet selection changed; refresh the wallet binding");
}
#endif
void RegisterBoundOrchard(const RpcMethodMeta& description,RpcHandler handler) {
    auto metadata=description;
    metadata.params.insert(metadata.params.begin(),{"wallet_binding","string",
        "Opaque binding from wallet.orchard.getwalletbinding for the intended current wallet selection.",true});
    metadata.help+=" Public calls require wallet_binding. A stale binding refuses before wallet effects; refresh it explicitly after reopen or wallet switch.";
    g_rpcRegistry.registerHandler(metadata.name,
        [handler=std::move(handler)](const ExecutionContext& ctx,const din::Json& params) {
            din::Json result;
            try {
                if(!params.isObject() || !params.isMember("wallet_binding"))
                    throw OrchardBindingError("wallet_binding_required","Orchard request requires wallet_binding");
                if(!OrchardBindingShape(params["wallet_binding"]))
                    throw OrchardBindingError("wallet_binding_invalid","wallet_binding must be a 32-byte lowercase hexadecimal token");
                auto bound=ctx;bound.metadata[OrchardBindingContextKey]=params["wallet_binding"].asString();
                auto payload=params;payload.removeMember("wallet_binding");
                return handler(bound,payload);
            }catch(const std::exception& error){OrchardRpcFailure(result,error);return result;}
        },metadata,RegisterMode::Overwrite,"orchard-account-owner");
}
}

din::Json rpc_context_wallet_orchard_getwalletbinding(const ExecutionContext& ctx,const din::Json& params) {
    din::Json result;
    try {
        if(!params.isObject() || params.size()!=1 || !params.isMember("wallet_name") ||
            !params["wallet_name"].isString() || params["wallet_name"].asString().empty())
            throw OrchardBindingError("wallet_binding_invalid","Usage: wallet.orchard.getwalletbinding {wallet_name: intended_wallet_name}");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto use=dinero::WalletService::AcquireWalletUse(wallet);
        auto lease=use->Wallet().AcquireDatabaseLease();
        if(params["wallet_name"].asString()!=lease->WalletName() ||
            (!ctx.walletName.empty() && ctx.walletName!=lease->WalletName()))
            throw OrchardBindingError("wallet_binding_mismatch","Selected wallet does not match requested wallet name");
        // A read-only readiness probe must be possible while recovery has not
        // made the wallet usable yet. Mutating and balance RPCs still require
        // OrchardBindingValue's ready check when they consume this token.
        result["wallet_binding"]=OrchardBindingValue(*lease,false);result["wallet_name"]=lease->WalletName();
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& error){OrchardRpcFailure(result,error);}
    return result;
}

din::Json rpc_context_wallet_reconcilecoverage(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try{
        if(!params.isObject()||!params.empty())
            throw std::runtime_error("wallet.reconcilecoverage takes no base, tip, cursor, profile or reset parameters");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);uint64_t session;
        {auto lease=wallet_use->Wallet().AcquireDatabaseLease();CheckOrchardRequestWallet(ctx,*lease);session=lease->Session();}
        const auto coverage=source->reconcileImportedRuntimeWalletCoverage(wallet_use->Wallet(),source_use->Index(),session);
        if(!coverage.ok()){
            if(coverage.status()==dinero::Status::NotFound){
                result["error"]="Complete historical body DATA requested; no baseline was written";
                result["error_code"]="coverage_source_pending";result["retryable"]=true;return result;
            }
            throw OrchardBindingError("coverage_reconciliation_unavailable",
                "Requires complete independently replayed origin history and intact current imported source and wallet/index owners");
        }
        result["complete"]=true;result["checkpoint_height"]=Json::UInt64((*coverage)->TipHeight());
        result["checkpoint_hash"]=(*coverage)->TipHash().GetHex();result["applied_sequence"]=Json::UInt64((*coverage)->Head().sequence);
        result["historical_replay"]="genesis_to_activation_parent";result["whole_wallet_ready"]=false;
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& error){OrchardRpcFailure(result,error);}
    return result;
}

din::Json rpc_context_wallet_orchard_enrollpreactivation(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try {
        if(!params.isObject()||!params.empty())
            throw std::runtime_error("wallet.orchard.enrollpreactivation takes no checkpoint, birthday or account parameters");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {auto lease=wallet_use->Wallet().AcquireDatabaseLease();CheckOrchardRequestWallet(ctx,*lease);session=lease->Session();}
        const auto enrolled=source->enrollPreactivationOrchardWallet(wallet_use->Wallet(),session);
        if(!enrolled.ok())throw OrchardBindingError("preactivation_enrollment_unavailable",
            "Requires an unlocked recovered wallet, intact empty catalog and a converged validated pre-activation source");
        result["enrolled"]=true;result["provenance"]="preactivation";
        result["already_enrolled"]=enrolled->already_enrolled;
        result["checkpoint_height"]=Json::UInt64(enrolled->height);result["checkpoint_hash"]=enrolled->block_hash.GetHex();
        result["activation_height"]=Json::UInt64(dinero::Params().orchard_activation_height);
        result["scan_complete_to_current_tip"]=false;
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& error){OrchardRpcFailure(result,error);}
    return result;
}

din::Json rpc_context_wallet_orchard_recoveraccount0(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try {
        if(!params.isObject()||params.size()>1||(params.size()==1&&(!params.isMember("restart")||!params["restart"].isBool())))
            throw std::runtime_error("wallet.orchard.recoveraccount0 takes only optional restart:boolean; Core selects the profile and full history");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);uint64_t session;
        {auto lease=wallet_use->Wallet().AcquireDatabaseLease();CheckOrchardRequestWallet(ctx,*lease);session=lease->Session();}
        const auto recovered=source->recoverOrchardAccount0(wallet_use->Wallet(),session,params.get("restart",false).asBool());
        if(!recovered.ok())throw OrchardBindingError("account0_recovery_unavailable",
            "Recovery requires an intact recovered wallet and complete authenticated Orchard history; no birthday, empty-history or snapshot-only fallback");
        result["account"]=0;result["coverage"]="account_0_only";result["generated"]=false;
        result["complete"]=recovered->complete;result["scan_complete_to_current_tip"]=recovered->complete;
        result["already_recovered"]=recovered->already_recovered;result["resumable"]=true;
        result["applied_sequence"]=Json::UInt64(recovered->applied);result["target_sequence"]=Json::UInt64(recovered->target);
        result["checkpoint_height"]=Json::UInt64(recovered->height);result["checkpoint_hash"]=recovered->block.GetHex();
        result["undo_window_blocks"]=256;
        if(recovered->history_requested){
            result["history_requested"]=true;result["history_ready"]=recovered->history_ready;
            result["history_verified_height"]=Json::UInt64(recovered->history_verified_height);
            result["history_target_height"]=Json::UInt64(recovered->history_target_height);
            result["history_target_hash"]=recovered->history_target_hash.GetHex();
            result["phase"]=recovered->history_ready?"authenticated_history_not_yet_adopted":"downloading_authenticated_history";
        }else if(recovered->awaiting_history_source){
            // Recovered account0 without a selected history source yet.
            result["history_requested"]=false;result["history_ready"]=false;
            result["phase"]="awaiting_history_source";
        }
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& error){OrchardRpcFailure(result,error);}
    return result;
}

namespace {
#if DINERO_WALLET_RAW_ORCHARD && defined(DINERO_SHIELDED_POOL)
// The private transactions that wait for a block and the notes that they spend.
// Read it before the replay is captured: a block that arrives in between then
// shows the notes as spent instead of making them look free.
struct WaitingShielded {
    std::vector<dinero::orchard::TransactionEnvelope> transactions;
    std::set<dinero::orchard::Hash> nullifiers;
    double relay_rate=0;
    void Add(const dinero::orchard::TransactionEnvelope& tx) {
        const auto id=tx.Txid();
        if(std::any_of(transactions.begin(),transactions.end(),[&](const auto& known){return known.Txid()==id;}))return;
        transactions.push_back(tx);
        for(const auto& nullifier:tx.Nullifiers())nullifiers.insert(nullifier);
    }
};
WaitingShielded ReadWaitingShielded(const ExecutionContext& ctx) {
    WaitingShielded result;
    const auto pool=std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
    if(!pool)throw std::runtime_error("Mempool unavailable");
    result.relay_rate=pool->mempool().getMinFeeRate();
    // Payments on their way back into the pool first: one that returns
    // meanwhile is then in at least one of the two.
    for(const auto& body:pool->mempool().expectedToReturn())result.Add(body.Orchard());
    pool->mempool().forEachEntry([&](const dinero::MempoolEntry& entry) {
        if(entry.tx.HasBody()&&entry.tx.IsOrchard())result.Add(entry.tx.Orchard());
    });
    return result;
}
std::unique_ptr<dinero::wallet::DineroViewingKey> ReadDineroViewingKey(const ExecutionContext& ctx,
        dinero::WalletManager& wallet,uint64_t session,uint32_t account) {
    auto lease=wallet.AcquireDatabaseLease();CheckOrchardRequestWallet(ctx,*lease);
    auto seed=lease->CopyRecoverySeed(session);
    return std::make_unique<dinero::wallet::DineroViewingKey>(seed->Bytes(),account);
}
#endif
din::Json OrchardAccountRequest(const ExecutionContext& ctx,const din::Json& params,bool creating){
    din::Json result;
    try {
        if(!params.isObject()||params.size()!=1||!params.isMember("account"))
            throw std::runtime_error(creating?"Usage: wallet.orchard.createaccount {account: unsigned_integer}":"Usage: wallet.orchard.getnewaddress {account: unsigned_integer}");
        const auto& number=params["account"];
        if((number.type()!=::Json::uintValue&&number.type()!=::Json::intValue)||
           (number.type()==::Json::intValue&&number.asInt64()<0)||number.asUInt64()>=0x80000000ULL)
            throw std::runtime_error("Orchard account number must be an integer from 0 through 2147483647");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
        const auto account=static_cast<uint32_t>(number.asUInt64());
        uint32_t network=0,next_height=0;
        const auto issued=dinero::rpc::detail::RetryOrchardIssuance([&] {
            if(source->IsInSafeMode())throw std::runtime_error("Orchard wallet issuance unavailable in safe mode");
            // Recapture outside wallet ownership on every typed catalog retry.
            // The original session is retained; a wallet switch must refuse.
            const auto view=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
            if(!view.ok())throw std::runtime_error("Authenticated Orchard replay source unavailable");
            const auto context=(*view)->Profile();
            network=context.domain.network_code;next_height=(*view)->Point((*view)->Head()).checkpoint.height+1;
            const dinero::wallet::OrchardAccountDelivery::Profile profile{
                context.domain,context.activation_height,account};
            return creating?
                dinero::wallet::OrchardAccountDelivery::CreateAccountForReplay(wallet_use->Wallet(),session,profile,**view):
                dinero::wallet::OrchardAccountDelivery::IssueCatalogReceiverForReplay(
                    wallet_use->Wallet(),session,profile,**view,dinero::orchard::WalletScope::External);
        });
        result["address"]=issued.address;result["account"]=Json::UInt64(account);
#ifdef DINERO_SHIELDED_POOL
        // Once the next block belongs to the Dinero pool, only its own addresses can be paid.
        if(dinero::consensus::DineroShieldedActive(network,next_height))
            result["address"]=ReadDineroViewingKey(ctx,wallet_use->Wallet(),session,account)
                ->ReceiveAddress(network,issued.index);
#endif
        result["revision"]=Json::UInt64(issued.revision);
        if(creating)result["requires_sync"]=true;
#ifndef DINERO_SHIELDED_POOL
        (void)network;(void)next_height;
#endif
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    } catch(const std::exception& e) {OrchardRpcFailure(result,e);}
    return result;
}

} // namespace
din::Json rpc_context_wallet_orchard_getnewaddress(const ExecutionContext& ctx,const din::Json& params){return OrchardAccountRequest(ctx,params,false);}
// The account's full viewing key as text. It is a secret of a particular
// kind: it cannot spend, but it shows every payment the account received and
// made, for as long as the account is used. The caller must say so.
din::Json rpc_context_wallet_orchard_exportviewingkey(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try {
        static const char* usage="Usage: wallet.orchard.exportviewingkey {account: unsigned_integer, reveals_all_payments: true}";
        if(!params.isObject()||!params.isMember("account")||params.size()!=1+params.isMember("reveals_all_payments"))
            throw std::runtime_error(usage);
        const auto& number=params["account"];
        if((number.type()!=::Json::uintValue&&number.type()!=::Json::intValue)||
           (number.type()==::Json::intValue&&number.asInt64()<0)||number.asUInt64()>=0x80000000ULL)
            throw std::runtime_error("Orchard account number must be an integer from 0 through 2147483647");
        if(!params.isMember("reveals_all_payments")||!params["reveals_all_payments"].isBool()||
           !params["reveals_all_payments"].asBool())
            throw OrchardBindingError("confirmation_required",
                "A viewing key shows every private payment this account received and made, past and future, to whoever holds it. It cannot spend. To export it, send reveals_all_payments: true.");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
        const auto account=static_cast<uint32_t>(number.asUInt64());
        result["viewing_key"]=dinero::wallet::OrchardAccountDelivery::ExportViewingKeyText(wallet_use->Wallet(),session,account);
#ifdef DINERO_SHIELDED_POOL
        // Payments after the switch need their own key; it is given as soon as
        // this version knows the height, because the text says "past and future".
        if(dinero::consensus::DineroShieldedHeight(dinero::Params())!=dinero::consensus::kDineroUnscheduled)
            result["dinero_viewing_key"]=ReadDineroViewingKey(ctx,wallet_use->Wallet(),session,account)
                ->Text(dinero::consensus::ShieldedNetworkCode(dinero::Params()));
#endif
        result["account"]=Json::UInt64(account);
        result["can_spend"]=false;
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    } catch(const std::exception& e) {OrchardRpcFailure(result,e);}
    return result;
}
din::Json rpc_context_wallet_orchard_createaccount(const ExecutionContext& ctx,const din::Json& params){return OrchardAccountRequest(ctx,params,true);}

namespace {
enum class OrchardAccountReadMode { Operations, Balance, Accounts, Received };
din::Json OrchardAccountRead(const ExecutionContext& ctx,const din::Json& params,OrchardAccountReadMode mode) {
    din::Json result;
    try {
        const bool balance=mode==OrchardAccountReadMode::Balance;
        const bool listing=mode==OrchardAccountReadMode::Accounts;
        const bool received=mode==OrchardAccountReadMode::Received;
        uint64_t offset=0,limit=100;
        std::optional<uint64_t> expected_revision;
        std::optional<uint32_t> requested;
        if(listing) {
            if(!params.isObject() || !params.empty())
                throw std::runtime_error("Usage: wallet.orchard.listaccounts {}");
        } else {
            if(received) {
                if(!params.isObject())
                    throw std::runtime_error("Usage: wallet.orchard.listreceived {account, offset?, limit?, expected_revision?}");
                const auto optional_count=params.isMember("offset")+params.isMember("limit")+params.isMember("expected_revision");
                if(!params.isMember("account") || params.size()!=1+optional_count)
                    throw std::runtime_error("Usage: wallet.orchard.listreceived {account, offset?, limit?, expected_revision?}");
                const auto integer=[](const din::Json& value,uint64_t maximum,bool nonzero) {
                    if((value.type()!=::Json::intValue && value.type()!=::Json::uintValue) ||
                       (value.type()==::Json::intValue && value.asInt64()<0) ||
                       value.asUInt64()>maximum || (nonzero && value.asUInt64()==0))
                        throw std::runtime_error("Invalid Orchard history page parameter");
                    return value.asUInt64();
                };
                if(params.isMember("offset"))offset=integer(params["offset"],65536,false);
                if(params.isMember("limit"))limit=integer(params["limit"],1000,true);
                if(params.isMember("expected_revision"))expected_revision=integer(params["expected_revision"],UINT64_MAX,true);
                if(offset && !expected_revision)
                    throw std::runtime_error("Further Orchard history pages require expected_revision");
            } else if (!params.isObject() || params.size()!=1 || !params.isMember("account"))
                throw std::runtime_error(balance?"Usage: wallet.orchard.getbalance {account: unsigned_integer}":"Usage: wallet.orchard.listoperations {account: unsigned_integer}");
            const auto& number=params["account"];
            if ((number.type()!=::Json::uintValue && number.type()!=::Json::intValue) ||
                (number.type()==::Json::intValue && number.asInt64()<0) || number.asUInt64()>=0x80000000ULL)
                throw std::runtime_error("Orchard account number must be an integer from 0 through 2147483647");
            requested=static_cast<uint32_t>(number.asUInt64());
        }
#if DINERO_WALLET_RAW_ORCHARD
        if (!ctx.daemon) throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
#ifdef DINERO_SHIELDED_POOL
        const auto waiting=ReadWaitingShielded(ctx);
#endif
        // A detached read can overlap ordinary provider delivery. Retry only
        // the typed comparison of two authenticated snapshots, at most four
        // attempts. Each attempt recaptures the immutable source before wallet
        // ownership and authenticates/restores/rechecks the entire catalog.
        // Session, identity, SQL, decryption and restoration failures propagate.
        using Observation=std::pair<std::shared_ptr<const dinero::RuntimeAccountReplay>,
            std::shared_ptr<const dinero::wallet::OrchardAccountDelivery::CatalogEnrolled>>;
        const auto observation=[&]() -> Observation {
            // A read is asked again by whoever asked it (the wallet page every
            // few seconds, a script when it likes). When a block has arrived
            // and delivery still holds the retained account replay, this read
            // is refused, to be asked again, instead of rebuilding the whole
            // replay from the origin itself. That rebuild took 14-23 s on a
            // mainnet wallet, held the replay lock throughout, and so stalled
            // the very delivery it was waiting for (measured 2026-11-24, about
            // every 2-3 minutes with one page polling).
            const dinero::ChainstateService::ReaderReplayRetryScope ask_again;
            for(unsigned attempt=0;;++attempt){
                if(source->IsInSafeMode())throw std::runtime_error("Orchard wallet source unavailable in safe mode");
                const auto captured=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
                if(!captured.ok())throw std::runtime_error("Authenticated Orchard replay source unavailable");
                try {
                    // Every read, account discovery included, observes the
                    // catalog without holding the wallet while it is restored,
                    // and reuses the catalog restored for unchanged wallet
                    // bytes. Account discovery used to restore the whole
                    // catalog inside one wallet transaction; on a desktop that
                    // kept block delivery waiting for the page that polled it
                    // (measured 2026-11-24: the worker blocked on the wallet
                    // lease for every sample of a 30 s profile).
                    return {*captured,dinero::wallet::OrchardAccountDelivery::ObserveCatalogForReplay(
                        wallet_use->Wallet(),session,**captured)};
                }catch(const dinero::wallet::OrchardAccountDelivery::CatalogChanged&){
                    if(attempt==3)throw;
                }
            }
        }();
        const auto& view=observation.first;
        const auto& inventory=*observation.second;
        if(listing) {
            din::Json accounts=din::arr();
            for(const auto& entry:inventory.accounts) {
                const auto checkpoint=entry.state.account.Delivery();
                din::Json account;account["account"]=Json::UInt64(entry.number);
                account["account_revision"]=Json::UInt64(entry.state.revision);
                account["account_sequence"]=Json::UInt64(checkpoint.sequence);
                account["account_digest"]=checkpoint.digest.GetHex();
                account["checkpoint_height"]=Json::UInt(entry.state.account.Scan().Checkpoint().height);
                account["checkpoint_hash"]=entry.state.account.Scan().Checkpoint().block_hash.GetHex();
                if(const auto receiver=entry.state.account.FirstIssuedExternalReceiver())
                    account["first_receive_address"]=receiver->EncodeAddress(
                        static_cast<dinero::orchard::WalletNetwork>(view->Profile().domain.network_code));
#ifdef DINERO_SHIELDED_POOL
                const auto network=view->Profile().domain.network_code;
                if(account.isMember("first_receive_address")&&dinero::consensus::DineroShieldedActive(
                        network,view->Point(view->Head()).checkpoint.height+1))
                    account["first_receive_address"]=ReadDineroViewingKey(ctx,wallet_use->Wallet(),session,entry.number)
                        ->ReceiveAddress(network);
#endif
                accounts.append(std::move(account));
            }
            result["captured_source_sequence"]=Json::UInt64(view->Head().sequence);
            result["captured_source_digest"]=view->Head().digest.GetHex();
            result["accounts"]=std::move(accounts);
            return result;
        }
        if(!requested)throw std::runtime_error("Missing Orchard account selector");
        const auto found=std::find_if(inventory.accounts.begin(),inventory.accounts.end(),
            [&](const auto& entry){return entry.number==*requested;});
        if (found==inventory.accounts.end()) throw std::runtime_error("Orchard account is not declared in this wallet");
#ifdef DINERO_SHIELDED_POOL
        // The account's part in the Dinero pool, at the same point as the rest.
        const auto position=found->state.account.Delivery();
        const auto key=ReadDineroViewingKey(ctx,wallet_use->Wallet(),session,found->number);
        const auto pool=dinero::wallet::ScanDineroPool(wallet_use->Wallet(),session,found->number,key->bytes,
            *view,{position.sequence,position.digest});
        const auto network=view->Profile().domain.network_code;
        const auto next_height=found->state.account.Scan().Checkpoint().height+1;
        const bool pool_open=dinero::consensus::DineroShieldedActive(network,next_height);
#endif
        if(received) {
            const auto& account=found->state.account;
            if(expected_revision && *expected_revision!=found->state.revision)
                throw dinero::wallet::OrchardRequestError(dinero::wallet::OrchardRequestError::Code::StaleAccountRevision);
            if(!account.Scan().HasCompleteReceiptHistory())throw OrchardHistoryIncomplete();
            const auto& receipts=account.Scan().CompleteReceipts();
            uint64_t total=receipts.size();
#ifdef DINERO_SHIELDED_POOL
            total+=pool->notes.size(); // All of them are in later blocks.
#endif
            if(offset>total)throw std::runtime_error("Orchard history offset exceeds the captured history");
            const auto end=offset+std::min<uint64_t>(limit,total-offset);
            din::Json rows=din::arr();
            for(uint64_t i=offset;i<end;++i) {
#ifdef DINERO_SHIELDED_POOL
                if(i>=receipts.size()) {
                    const auto& note=pool->notes[i-receipts.size()];
                    din::Json row;dinero::uint256 txid;std::copy(note.txid.begin(),note.txid.end(),txid.begin());
                    row["txid"]=txid.GetHex();row["action_index"]=Json::UInt(note.index);
                    row["scope"]=note.external?"external":"internal";row["amount_una"]=Json::UInt64(note.amount);
                    row["recipient_hex"]=util::hex(std::vector<unsigned char>(note.recipient.begin(),note.recipient.end()));
                    row["memo_hex"]=util::hex(std::vector<unsigned char>(note.memo.begin(),note.memo.end()));
                    row["height"]=Json::UInt(note.height);row["block_hash"]=note.block.GetHex();
                    rows.append(std::move(row));continue;
                }
#endif
                const auto& receipt=receipts[i];
                const auto note=account.Scan().DecryptReceipt(i);const auto& facts=note.Facts();
                din::Json row;dinero::uint256 txid;const auto id=receipt.origin->Orchard().Txid();
                std::copy(id.begin(),id.end(),txid.begin());
                row["txid"]=txid.GetHex();row["action_index"]=Json::UInt(receipt.action_index);
                row["scope"]=receipt.scope==dinero::orchard::WalletScope::External?"external":"internal";
                row["amount_una"]=Json::UInt64(facts.amount);
                row["recipient_hex"]=util::hex(std::vector<unsigned char>(std::begin(facts.recipient),std::end(facts.recipient)));
                row["memo_hex"]=util::hex(std::vector<unsigned char>(std::begin(facts.memo),std::end(facts.memo)));
                row["height"]=Json::UInt(receipt.created_height);row["block_hash"]=receipt.created_block.GetHex();
                rows.append(std::move(row));
            }
            const auto checkpoint=account.Delivery();
            result["account"]=Json::UInt64(found->number);result["account_revision"]=Json::UInt64(found->state.revision);
            result["account_sequence"]=Json::UInt64(checkpoint.sequence);result["account_digest"]=checkpoint.digest.GetHex();
            result["captured_source_sequence"]=Json::UInt64(view->Head().sequence);result["captured_source_digest"]=view->Head().digest.GetHex();
            result["checkpoint_height"]=Json::UInt(account.Scan().Checkpoint().height);result["checkpoint_hash"]=account.Scan().Checkpoint().block_hash.GetHex();
            result["account_caught_up_to_captured_source"]=(checkpoint.sequence==view->Head().sequence && checkpoint.digest==view->Head().digest);
            result["history_complete"]=true;result["total_count"]=Json::UInt64(total);
            result["offset"]=Json::UInt64(offset);result["limit"]=Json::UInt64(limit);result["next_offset"]=din::Json();
            if(end<total)result["next_offset"]=Json::UInt64(end);
            result["received"]=std::move(rows);return result;
        }
        if (balance) {
            // Both notes and reservations belong to the same restored account.
            // Match actual owned note nullifiers: queue nullifiers also include
            // padding, and completed/conflicted intents may remain reserved.
            const auto& account=found->state.account;
            std::set<dinero::orchard::Hash> reserved;
            for (const auto& [id,entry]:account.Operations().Entries()) {
#ifdef DINERO_SHIELDED_POOL
                // An old payment that the next block cannot take holds nothing.
                if(pool_open&&dinero::wallet::OrchardOperationQueue::IsOldFormat(entry))continue;
#endif
                reserved.insert(entry.nullifiers.begin(),entry.nullifiers.end());
            }
#ifdef DINERO_SHIELDED_POOL
            reserved.insert(waiting.nullifiers.begin(),waiting.nullifiers.end());
#endif
            uint64_t confirmed=0,reserved_confirmed=0;
            for (const auto& owned:account.Scan().Notes()) {
                if (!owned.note) throw std::runtime_error("Authenticated Orchard note unavailable");
                const auto& facts=owned.note->Facts();
                if (facts.amount>dinero::orchard::kMaxMoneyUna-confirmed)
                    throw std::runtime_error("Orchard balance exceeds money range");
                confirmed+=facts.amount;
                dinero::orchard::Hash nullifier;
                std::copy(std::begin(facts.nullifier),std::end(facts.nullifier),nullifier.begin());
                if (reserved.contains(nullifier)) reserved_confirmed+=facts.amount;
            }
            if (confirmed!=account.Scan().BalanceUna() || reserved_confirmed>confirmed)
                throw std::runtime_error("Authenticated Orchard balance differs from notes");
#ifdef DINERO_SHIELDED_POOL
            // One balance over both pools. What is still in the old one counts, and
            // from the switch on it must be moved before it can be spent.
            const auto old_total=confirmed,old_free=confirmed-reserved_confirmed;
            for(const auto& note:pool->notes) {
                if(note.spent_height)continue;
                if(note.amount>dinero::orchard::kMaxMoneyUna-confirmed)
                    throw std::runtime_error("Orchard balance exceeds money range");
                confirmed+=note.amount;
                if(waiting.nullifiers.contains(note.nullifier))reserved_confirmed+=note.amount;
            }
            uint64_t to_move=0,too_small=0;
            if(pool_open) {
                const auto plan=dinero::wallet::PlanDineroUpdates(account,network,next_height,waiting.relay_rate,waiting.nullifiers);
                to_move=plan.receiving+plan.fees;too_small=plan.too_small;
            }
            result["needs_update_una"]=Json::UInt64(to_move);
            result["too_small_una"]=Json::UInt64(too_small);
            result["updating_una"]=Json::UInt64(pool_open?old_total-old_free:0);
#endif
            const auto checkpoint=account.Delivery();
            result["account"]=Json::UInt64(found->number);
            result["account_revision"]=Json::UInt64(found->state.revision);
            result["account_sequence"]=Json::UInt64(checkpoint.sequence);
            result["account_digest"]=checkpoint.digest.GetHex();
            result["captured_source_sequence"]=Json::UInt64(view->Head().sequence);
            result["captured_source_digest"]=view->Head().digest.GetHex();
            result["checkpoint_height"]=Json::UInt(account.Scan().Checkpoint().height);
            result["checkpoint_hash"]=account.Scan().Checkpoint().block_hash.GetHex();
            result["account_caught_up_to_captured_source"]=(checkpoint.sequence==view->Head().sequence && checkpoint.digest==view->Head().digest);
            result["confirmed_una"]=Json::UInt64(confirmed);
            result["reserved_confirmed_una"]=Json::UInt64(reserved_confirmed);
            result["unreserved_confirmed_una"]=Json::UInt64(confirmed-reserved_confirmed);
            return result;
        }
        din::Json operations=din::arr();
        // Unsigned operations whose saved plan only the locally patched
        // Orchard library can rebuild. While any wallet reports one, that
        // patch cannot be dropped.
        uint64_t unsigned_version_1_plans=0;
        for (const auto& [id,entry]:found->state.account.Operations().Entries()) {
            din::Json operation;
            operation["operation_id"]=util::hex(std::vector<unsigned char>(id.begin(),id.end()));
            if (const auto plan=dinero::wallet::OrchardOperationQueue::SavedPlanVersion(entry)) {
                operation["saved_plan_version"]=Json::UInt(*plan);
                if (*plan==1 && entry.phase==dinero::wallet::OrchardOperationQueue::Phase::Reserved)
                    ++unsigned_version_1_plans;
            }
            // These optional details were restored with the authenticated
            // operation. Never infer a completion method from an input count,
            // transaction shape or caller label. Old intents remain visible
            // without an advertised completion method.
            if (entry.shield_request && entry.spend_request)
                throw std::runtime_error("Ambiguous Orchard stored request kind");
            if (entry.shield_request || entry.spend_request) {
                if (!entry.request_commitment)
                    throw std::runtime_error("Stored Orchard request commitment unavailable");
                operation["completion_method"]=entry.shield_request
                    ? "wallet.orchard.finishshield" : "wallet.orchard.finishspend";
            }
            switch (entry.phase) {
                case dinero::wallet::OrchardOperationQueue::Phase::Reserved:
                    operation["durable_state"]="reserved";
                    break;
                case dinero::wallet::OrchardOperationQueue::Phase::Ready:
                    operation["durable_state"]="signed";
                    // False only when this node signed it and is known never to
                    // have handed it to the network (see the submission record).
                    operation["may_have_left"]=dinero::wallet::OrchardAccountDelivery::SubmissionMayHaveLeft(
                        wallet_use->Wallet(),session,id);
                    {
                        const auto id=dinero::orchard::TransactionEnvelope::DecodeExact(entry.transaction).Txid();
                        dinero::uint256 txid;std::copy(id.begin(),id.end(),txid.begin());
                        operation["txid"]=txid.GetHex();
                    }
                    break;
                default: throw std::runtime_error("Unsupported Orchard operation state");
            }
#ifdef DINERO_SHIELDED_POOL
            // The next block cannot take it any more. It is dropped a few blocks later.
            if(pool_open&&dinero::wallet::OrchardOperationQueue::IsOldFormat(entry)&&
                    !found->state.account.Observations().contains(id))operation["missed_switch"]=true;
#endif
            // This observation belongs to the authenticated account checkpoint
            // reported below. A lagging checkpoint is not current chain status.
            operation["chain_observation"]=din::Json();
            const auto observed=found->state.account.Observations().find(id);
            if(observed!=found->state.account.Observations().end()) {
                const auto& value=observed->second;din::Json observation;
                switch(value.outcome) {
                    case dinero::wallet::OrchardAccountState::OperationOutcome::Confirmed:
                        observation["outcome"]="confirmed";break;
                    case dinero::wallet::OrchardAccountState::OperationOutcome::Conflicted:
                        observation["outcome"]="conflicted";break;
                    default:throw std::runtime_error("Unsupported Orchard operation observation");
                }
                dinero::uint256 transaction;std::copy(value.transaction_id.begin(),value.transaction_id.end(),transaction.begin());
                observation["height"]=Json::UInt(value.height);
                observation["block_hash"]=value.block_hash.GetHex();
                observation["transaction_id"]=transaction.GetHex();
                operation["chain_observation"]=std::move(observation);
            }
            operations.append(std::move(operation));
        }
        // Payments that were confirmed long ago, newest first. They are kept
        // apart from the ones above, which can still change.
        constexpr size_t kFinishedRows=1000;
        const auto& finished=found->finished;
        const auto expired=dinero::wallet::OrchardAccountDelivery::ReadExpired(wallet_use->Wallet(),session,found->number);
        const auto checkpoint=found->state.account.Delivery();
        const auto tip=found->state.account.Scan().Checkpoint().height;
        const auto selected=view->SelectedHashes({checkpoint.sequence,checkpoint.digest});
        for(size_t i=0;i<finished.size()&&i<kFinishedRows;++i) {
            const auto& entry=finished[i];
            if(found->state.account.Operations().Entries().contains(entry.id))continue; // It is back among them.
            // Its block was undone, and it cannot come back: it is listed below.
            const auto block=selected(std::min(entry.observation.height,tip));
            const bool undone=entry.observation.height>tip || (block.ok() && *block!=entry.observation.block_hash);
            if(undone && std::any_of(expired.begin(),expired.end(),[&](const auto& gone){return gone.id==entry.id;}))continue;
            din::Json operation,observation;dinero::uint256 txid;
            std::copy(entry.observation.transaction_id.begin(),entry.observation.transaction_id.end(),txid.begin());
            operation["operation_id"]=util::hex(std::vector<unsigned char>(entry.id.begin(),entry.id.end()));
            if(entry.saved_plan_version)operation["saved_plan_version"]=Json::UInt(*entry.saved_plan_version);
            if(entry.shield_request||entry.spend_request)operation["completion_method"]=entry.shield_request
                ? "wallet.orchard.finishshield" : "wallet.orchard.finishspend";
            operation["durable_state"]="signed";operation["may_have_left"]=true;operation["txid"]=txid.GetHex();
            observation["outcome"]="confirmed";observation["height"]=Json::UInt(entry.observation.height);
            observation["block_hash"]=entry.observation.block_hash.GetHex();observation["transaction_id"]=txid.GetHex();
            operation["chain_observation"]=undone?din::Json():std::move(observation);operations.append(std::move(operation));
        }
        result["account"]=Json::UInt64(found->number);
        result["account_revision"]=Json::UInt64(found->state.revision);
        result["account_sequence"]=Json::UInt64(checkpoint.sequence);
        result["account_digest"]=checkpoint.digest.GetHex();
        result["captured_source_sequence"]=Json::UInt64(view->Head().sequence);
        result["captured_source_digest"]=view->Head().digest.GetHex();
        result["operations"]=std::move(operations);
        result["older_operations_not_listed"]=Json::UInt64(finished.size()>kFinishedRows?finished.size()-kFinishedRows:0);
        // Payments that missed the switch to the Dinero pool. Nothing was sent
        // and nothing is reserved for them; the owner only needs to know.
        result["expired"]=din::arr();
        for(const auto& entry:expired) {
            din::Json row;row["operation_id"]=util::hex(std::vector<unsigned char>(entry.id.begin(),entry.id.end()));
            row["kind"]=entry.shield?"shield":"spend";
            row["txid"]=entry.txid.empty()?din::Json():din::Json(entry.txid);
            result["expired"].append(std::move(row));
        }
#ifdef DINERO_SHIELDED_POOL
        // What this account did in the Dinero pool, except for the deposits above.
        // A null height is a transaction that waits for a block.
        result["dinero_transactions"]=din::arr();
        auto made=pool->transactions;
        for(auto& own:pool->Pending(key->bytes,waiting.transactions))made.push_back(std::move(own));
        for(const auto& own:made) {
            using Kind=dinero::wallet::DineroOwnTransaction::Kind;
            din::Json row;dinero::uint256 txid;std::copy(own.txid.begin(),own.txid.end(),txid.begin());
            row["txid"]=txid.GetHex();row["height"]=own.height?din::Json(Json::UInt(own.height)):din::Json();
            row["kind"]=own.kind==Kind::Update?"update":own.kind==Kind::Withdrawal?"withdrawal":"payment";
            row["amount_una"]=Json::UInt64(own.amount);row["fee_una"]=Json::UInt64(own.fee);
            result["dinero_transactions"].append(std::move(row));
        }
#endif
        result["unsigned_version_1_plans"]=Json::UInt64(unsigned_version_1_plans);
#else
        (void)ctx;
        throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    } catch (const std::exception& e) {
        OrchardRpcFailure(result,e);
    }
    return result;
}

} // namespace
din::Json rpc_context_wallet_orchard_listoperations(const ExecutionContext& ctx,const din::Json& params) {
    return OrchardAccountRead(ctx,params,OrchardAccountReadMode::Operations);
}
din::Json rpc_context_wallet_orchard_listaccounts(const ExecutionContext& ctx,const din::Json& params) {
    return OrchardAccountRead(ctx,params,OrchardAccountReadMode::Accounts);
}
din::Json rpc_context_wallet_orchard_listreceived(const ExecutionContext& ctx,const din::Json& params) {
    return OrchardAccountRead(ctx,params,OrchardAccountReadMode::Received);
}
din::Json rpc_context_wallet_orchard_getbalance(const ExecutionContext& ctx,const din::Json& params) {
    return OrchardAccountRead(ctx,params,OrchardAccountReadMode::Balance);
}

din::Json rpc_context_wallet_orchard_getreadiness(const ExecutionContext& ctx,const din::Json& params) {
    din::Json result;
    try {
        if(!params.isObject()||!params.empty())
            throw std::runtime_error("wallet.orchard.getreadiness takes no parameters");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        const auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        const auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        if(!source||!wallet)throw std::runtime_error("Orchard wallet services unavailable");
        result["schema_version"]=1;
        result["ready"]=false;
        result["phase"]="waiting_for_wallet";
        const auto chain_height=source->getBlockHeight();
        result["chain_height"]=Json::UInt64(chain_height);
        result["activation_height"]=Json::UInt64(dinero::Params().orchard_activation_height);
        {
            auto use=dinero::WalletService::AcquireWalletUse(wallet);
            auto lease=use->Wallet().AcquireDatabaseLease();
            if(!ctx.walletName.empty()&&ctx.walletName!=lease->WalletName())
                throw OrchardBindingError("wallet_binding_mismatch","Selected wallet does not match request");
            const auto expected=ctx.metadata.find(OrchardBindingContextKey);
            if(expected!=ctx.metadata.end()&&expected->second!=OrchardBindingValue(*lease,false))
                throw OrchardBindingError("wallet_binding_mismatch","Wallet selection changed; refresh the wallet binding");
            result["wallet_name"]=lease->WalletName();
            const auto addresses=use->Wallet().listAddresses(false);
            if(!addresses.empty())result["primary_address"]=addresses.front().address;
            const bool locked=use->Wallet().isWalletLocked();
            result["wallet_unlocked"]=!locked;
            if(!locked) {
                if(const auto birth=lease->SealedFreshBirthHeight(lease->Session())) {
                    result["origin"]="core_generated";
                    result["birth_height"]=Json::UInt64(*birth);
                }else result["origin"]="restored_or_unproven";
            }else result["origin"]="unavailable_while_locked";
        }
        if(const auto peers=std::dynamic_pointer_cast<dinero::P2PService>(ctx.daemon->p2p)) {
            if(const auto history=peers->PhoneHistoryDownload()) {
                const auto progress=history->Observe();
                result["history_requested"]=progress.requested;
                result["history_verified_height"]=Json::UInt64(progress.verified_height);
                result["history_target_height"]=Json::UInt64(progress.target_height);
                if(const auto checkpoint=history->ReadyWalletPrefix()) {
                    result["history_checkpoint_height"]=Json::UInt64(checkpoint->target.height);
                    result["history_checkpoint_hash"]=checkpoint->target.hash.GetHex();
                }
                if(!progress.error.empty())result["history_error"]=progress.error;
            }
        }
        const auto replay=source->ObservePhoneReplayProgress();
        result["replay_phase"]=replay.phase==dinero::ChainstateService::PhoneReplayPhase::Verifying
            ?"verifying":replay.phase==dinero::ChainstateService::PhoneReplayPhase::Verified
            ?"verified":"waiting";
        result["replay_verified_blocks"]=Json::UInt64(replay.verified);
        result["replay_total_blocks"]=Json::UInt64(replay.total);
        if(!result["wallet_unlocked"].asBool()) {
            result["phase"]="unlock_wallet";
            return result;
        }
        din::Json balance_request(Json::objectValue);balance_request["account"]=0;
        const auto balance=rpc_context_wallet_orchard_getbalance(ctx,balance_request);
        if(balance.isMember("error")) {
            result["phase"]="recovering_account";
            if(balance.isMember("error_code"))result["blocker_code"]=balance["error_code"];
            return result;
        }
        const auto scanned=balance["checkpoint_height"].asUInt64();
        result["wallet_scanned_height"]=Json::UInt64(scanned);
        result["wallet_checkpoint_hash"]=balance["checkpoint_hash"];
        result["account_revision"]=balance["account_revision"];
        const bool caught_up=balance["account_caught_up_to_captured_source"].asBool();
        result["account_caught_up_to_source"]=caught_up;
        const bool current=caught_up&&scanned>=chain_height&&chain_height>=dinero::Params().orchard_activation_height;
        result["phase"]=current?"ready":"catching_up";
        result["ready"]=current;
#else
        (void)ctx;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& error){OrchardRpcFailure(result,error);}
    return result;
}

namespace {
uint64_t SpendInteger(const din::Json& value,const char* field,bool nonzero=false){
    if((value.type()!=::Json::uintValue&&value.type()!=::Json::intValue)||
       (value.type()==::Json::intValue&&value.asInt64()<0))
        throw std::runtime_error(std::string(field)+" must be an unsigned integer");
    const auto number=value.asUInt64();
    if(nonzero&&number==0)throw std::runtime_error(std::string(field)+" must be nonzero");
    return number;
}
std::string SpendText(const din::Json& value,const char* field,size_t maximum,bool empty=false){
    if(!value.isString())throw std::runtime_error(std::string(field)+" must be a string");
    auto text=value.asString();
    if((!empty&&text.empty())||text.size()>maximum||text.find('\0')!=std::string::npos)
        throw std::runtime_error(std::string(field)+" has invalid length or bytes");
    return text;
}
std::vector<uint8_t> SpendHex(const std::string& text){
    if(text.size()%2)throw std::runtime_error("Hex fields require complete bytes");
    const auto digit=[](char c)->uint8_t {
        if(c>='0'&&c<='9')return c-'0';
        if(c>='a'&&c<='f')return c-'a'+10;
        if(c>='A'&&c<='F')return c-'A'+10;
        throw std::runtime_error("Hex field contains an invalid digit");
    };
    std::vector<uint8_t> bytes(text.size()/2);
    for(size_t i=0;i<bytes.size();++i)bytes[i]=uint8_t((digit(text[2*i])<<4)|digit(text[2*i+1]));
    return bytes;
}
struct SpendRecipient { std::string address;uint64_t amount;std::array<uint8_t,512> memo{}; };
struct SpendRequest {
    uint32_t account;uint64_t revision;uint64_t fee;std::array<uint8_t,32> id{};
    std::vector<SpendRecipient> payments,outputs;
};
SpendRequest ParseStoredFinishRequest(const din::Json& params){
    if(!params.isObject()||params.size()!=2||!params.isMember("account")||!params.isMember("request_id"))
        throw std::runtime_error("Stored Orchard completion requires account and request_id only");
    const auto account=SpendInteger(params["account"],"account");
    if(account>=0x80000000ULL)throw std::runtime_error("Orchard account number is out of range");
    SpendRequest request{static_cast<uint32_t>(account),0,0};
    const auto id=SpendHex(SpendText(params["request_id"],"request_id",64));
    if(id.size()!=request.id.size()||std::none_of(id.begin(),id.end(),[](auto n){return n!=0;}))
        throw std::runtime_error("request_id must be nonzero 32-byte hex");
    std::copy(id.begin(),id.end(),request.id.begin());return request;
}
SpendRequest ParseSpendRequest(const din::Json& params){
    constexpr std::array<std::string_view,6> fields{
        "account","request_id","expected_revision","payments","outputs","fee_una"};
    if(!params.isObject()||params.size()!=fields.size())
        throw std::runtime_error("Usage: wallet.orchard.queuespend {account, request_id, expected_revision, payments, outputs, fee_una}");
    for(const auto field:fields)if(!params.isMember(std::string(field)))
        throw std::runtime_error("Missing Orchard spend request field");
    const auto account=SpendInteger(params["account"],"account");
    if(account>=0x80000000ULL)throw std::runtime_error("Orchard account number is out of range");
    SpendRequest request{static_cast<uint32_t>(account),SpendInteger(params["expected_revision"],"expected_revision",true),
        SpendInteger(params["fee_una"],"fee_una")};
    const auto id=SpendHex(SpendText(params["request_id"],"request_id",64));
    if(id.size()!=request.id.size()||std::none_of(id.begin(),id.end(),[](auto n){return n!=0;}))
        throw std::runtime_error("request_id must be nonzero 32-byte hex");
    std::copy(id.begin(),id.end(),request.id.begin());
    const auto parse=[&](const din::Json& list,bool shielded){
        // Matches the bounded request owner. These are input limits, not a
        // guarantee that a plan with this many recipients has enough actions.
        if(!list.isArray()||list.size()>(shielded?8u:1024u))
            throw std::runtime_error("Recipient array has invalid type or size");
        auto& recipients=shielded?request.payments:request.outputs;
        recipients.reserve(list.size());
        for(const auto& entry:list){
            if(!entry.isObject()||!entry.isMember("address")||!entry.isMember("amount_una")||
               entry.size()!=(shielded&&entry.isMember("memo_hex")?3u:2u))
                throw std::runtime_error("Invalid recipient fields");
            SpendRecipient recipient{SpendText(entry["address"],"address",256),SpendInteger(entry["amount_una"],"amount_una",true)};
            if(shielded&&entry.isMember("memo_hex")){
                const auto memo=SpendHex(SpendText(entry["memo_hex"],"memo_hex",1024,true));
                std::copy(memo.begin(),memo.end(),recipient.memo.begin());
            }
            recipients.push_back(std::move(recipient));
        }
    };
    parse(params["payments"],true);parse(params["outputs"],false);
    if(request.payments.empty()&&request.outputs.empty())throw std::runtime_error("At least one recipient is required");
    return request;
}
SpendRequest ParseShieldRequest(const din::Json& params){
    constexpr std::array<std::string_view,5> fields{
        "account","request_id","expected_revision","payments","fee_una"};
    if(!params.isObject()||params.size()!=fields.size())
        throw std::runtime_error("Usage: wallet.orchard.queueshield {account, request_id, expected_revision, payments, fee_una}");
    for(const auto field:fields)if(!params.isMember(std::string(field)))
        throw std::runtime_error("Missing Orchard shield request field");
    auto normalized=params;normalized["outputs"]=din::Json(Json::arrayValue);
    return ParseSpendRequest(normalized); // Same strict integer/address/memo/id parsing.
}
#if DINERO_WALLET_RAW_ORCHARD
std::vector<uint8_t> SpendOutputScript(const std::string& address,uint8_t network){
    if(network>2)throw std::runtime_error("Unsupported Orchard source network");
    const std::string hrp=network==0?"din":network==1?"tdin":"rdin";
    const auto witness=dinero::DecodeWitnessAddress(address,hrp);
    if(witness.is_valid){
        const bool supported=witness.witness_version==0||
            ((witness.witness_version==1||witness.witness_version==dinero::wallet::P2MR_WITNESS_VERSION)&&
             witness.witness_program.size()==32);
        if(!supported)throw std::runtime_error("Unsupported transparent witness destination");
        return witness.script_pubkey;
    }
    // Decode the exact historical destination type. Never derive a replacement
    // script from address text, an HD path, or the current import convention.
    std::vector<uint8_t> payload;
    if(address.size()>35||!dinero::Address::decodeBase58Check(address,payload)||payload.size()!=21||
       dinero::Address::encodeBase58Check(payload)!=address)
        throw std::runtime_error("Invalid transparent address for the selected network");
    const auto pkh=network==0?dinero::AddressVersion::DINERO_P2PKH:dinero::AddressVersion::DINERO_TESTNET_P2PKH;
    const auto sh=network==0?dinero::AddressVersion::DINERO_P2SH:dinero::AddressVersion::DINERO_TESTNET_P2SH;
    std::vector<uint8_t> script;
    if(payload[0]==pkh)script={0x76,0xa9,0x14};
    else if(payload[0]==sh)script={0xa9,0x14};
    else throw std::runtime_error("Transparent address is for another network");
    script.insert(script.end(),payload.begin()+1,payload.end());
    if(payload[0]==pkh)script.insert(script.end(),{0x88,0xac});
    else script.push_back(0x87);
    return script;
}
#endif
} // namespace

namespace {
#if DINERO_WALLET_RAW_ORCHARD
// Record what admission said, after the fact. A failure to record leaves the
// attempt mark, which reads as "may have left": never the other way round,
// and never an error for a transaction that was in fact handed over.
void OrchardRecordSubmissionOutcome(dinero::WalletManager& wallet,uint64_t session,
        const dinero::orchard::Hash& operation,const dinero::TxAcceptResult& submitted) noexcept {
    try {
        dinero::wallet::OrchardAccountDelivery::RecordSubmissionOutcome(wallet,session,operation,
            submitted.accepted()||submitted.code==dinero::TxRejectCode::ALREADY_IN_MEMPOOL||
            submitted.code==dinero::TxRejectCode::ALREADY_IN_CHAIN);
    } catch(...) {}
}
#endif
din::Json OrchardSpendCall(const ExecutionContext& ctx,const din::Json& params,bool finishing){
    din::Json result;
    try {
        const bool stored_only=finishing&&params.isObject()&&params.size()==2;
        auto request=stored_only?ParseStoredFinishRequest(params):ParseSpendRequest(params);
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
        if(source->IsInSafeMode())throw std::runtime_error("Orchard spending unavailable in safe mode");
        // Capture before SQLite/key ownership. The bound request owner rechecks
        // the same wallet session and authenticates the complete catalog.
        const auto view=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
        if(!view.ok())throw std::runtime_error("Authenticated Orchard replay source unavailable");
        const auto origin_event=(*view)->Event(1);const auto& context=origin_event->context;
        if(context.domain.network_code>2)throw std::runtime_error("Unsupported Orchard source network");
        const dinero::wallet::OrchardAccountDelivery::Profile profile{context.domain,context.activation_height,request.account};
        std::unique_ptr<dinero::wallet::OrchardAccountDelivery::RequestProof> stored;
        if(stored_only){
            stored=std::make_unique<dinero::wallet::OrchardAccountDelivery::RequestProof>(
                dinero::wallet::OrchardAccountDelivery::ReadStoredCatalogRequestProofForReplay(
                    wallet_use->Wallet(),session,profile,**view,request.id,false,wallet_use->OrchardProofs(),true));
            request.fee=stored->durable.spend_request->fee_una;
        }
        if(request.fee>dinero::orchard::kMaxMoneyUna)throw std::runtime_error("Fee exceeds money range");
        uint64_t total=request.fee;
        const auto amount=[&](uint64_t value){
            if(value>dinero::orchard::kMaxMoneyUna-total)throw std::runtime_error("Spend exceeds money range");
            total+=value;
        };
        std::vector<dinero::orchard::WalletPayment> payments;
        std::vector<dinero::orchard::TransparentOutput> outputs;
        payments.reserve(request.payments.size());outputs.reserve(request.outputs.size());
        for(const auto& item:request.payments){
            amount(item.amount);
            payments.push_back({item.amount,dinero::orchard::WalletReceiver::DecodeAddress(item.address,
                static_cast<dinero::orchard::WalletNetwork>(context.domain.network_code)),item.memo});
        }
        for(const auto& item:request.outputs){amount(item.amount);outputs.push_back({item.amount,SpendOutputScript(item.address,context.domain.network_code)});}
        if(stored){
            const auto& details=*stored->durable.spend_request;
            for(const auto& item:details.payments){amount(item.amount_una);
                payments.push_back({item.amount_una,dinero::orchard::WalletReceiver::DecodeAddress(item.address,
                    static_cast<dinero::orchard::WalletNetwork>(context.domain.network_code)),item.memo});}
            for(const auto& item:details.outputs){amount(item.amount_una);outputs.push_back(item);}
        }
        if(finishing){
            // Retain the configured actual service, not a borrowed raw ingress
            // pointer. SubmitBody owns its pool use and acquires fresh selected
            // state; no wallet SQLite/key owner survives this RPC handoff.
            auto ingress=std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
            if(!ingress || ctx.daemon->tx_ingress!=ingress.get())
                throw std::runtime_error("Canonical Orchard transaction ingress unavailable");
            auto& jobs=wallet_use->OrchardProofs();
            const auto captured=stored?std::move(*stored):dinero::wallet::OrchardAccountDelivery::ReadCatalogRequestProofForReplay(
                wallet_use->Wallet(),session,profile,**view,request.id,payments,outputs,request.fee,jobs,true);
            using Queue=dinero::wallet::OrchardOperationQueue;
            const auto envelope=[&]{
                if(captured.durable.phase==Queue::Phase::Ready)
                    return dinero::orchard::TransactionEnvelope::DecodeExact(captured.durable.transaction);
                if(captured.durable.phase!=Queue::Phase::Reserved)
                    throw std::runtime_error("Unsupported Orchard durable operation state");
                if(captured.state!=dinero::wallet::OrchardProofJobs::State::Succeeded || !captured.proof)
                    throw dinero::wallet::OrchardProofUnavailable(captured.state,
                        "Owned Orchard proof is not available; reservation retained");
                return dinero::orchard::TransactionEnvelope::Create(0,{},outputs,request.fee,captured.proof->Bytes());
            }();
            // Before these bytes become a signed operation: one the mempool would
            // refuse for its fee could never leave, and could not be cancelled.
            // Refused here, it stays queued and cancellable. A request queued
            // before the queue-time check, or with a floor raised since, lands here.
            if(captured.durable.phase==Queue::Phase::Reserved)
                dinero::wallet::RequireOrchardFeeRate(request.fee,dinero::wallet::OrchardVirtualSize(envelope),
                    ingress->mempool().getMinFeeRate());
            const auto authorization=source->AuthorizeOrchardWalletTransaction(envelope,profile.domain,profile.activation);
            if(!authorization)throw std::runtime_error("Orchard wallet authorizations unavailable");
            const auto finalized=dinero::wallet::OrchardAccountDelivery::FinalizeCatalogProofForReplay(
                wallet_use->Wallet(),session,profile,**view,request.id,*authorization,jobs);
            // Finalize reauthenticates ownership and commits these exact bytes
            // before retiring the job. Admission may fail or be interrupted;
            // retry retains the same Ready transaction, never a fresh proof.
            const auto body=dinero::MempoolTransaction::FromOrchard(authorization->Transaction());
            // Durably note the attempt before the mempool can relay it.
            dinero::wallet::OrchardAccountDelivery::RecordSubmissionAttempt(wallet_use->Wallet(),session,request.id);
            const auto submitted=ingress->SubmitBody(body,dinero::TxOrigin::WALLET);
            OrchardRecordSubmissionOutcome(wallet_use->Wallet(),session,request.id,submitted);
            result["operation_id"]=util::hex(std::vector<unsigned char>(request.id.begin(),request.id.end()));
            result["account"]=Json::UInt64(request.account);result["account_revision"]=Json::UInt64(finalized.state.revision);
            result["durable_state"]="signed";result["txid"]=body.GetTxid().AsUint256().GetHex();
            result["admitted"]=submitted.accepted();
            result["already_in_mempool"]=submitted.code==dinero::TxRejectCode::ALREADY_IN_MEMPOOL;
            result["submission_code"]=dinero::TxRejectCodeToString(submitted.code);
            result["submission_message"]=submitted.message;
            return result;
        }
        // Price the spend against this node's live relay floor before anything
        // is reserved. Without a mempool, admission cannot refuse it either.
        const auto pool=ctx.daemon->mempool?std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool):nullptr;
        const double min_fee_rate=pool?pool->mempool().getMinFeeRate():0.0;
        const auto queued=dinero::wallet::OrchardAccountDelivery::QueueCatalogRequestForReplay(
            wallet_use->Wallet(),session,profile,request.revision,**view,request.id,payments,outputs,request.fee,wallet_use->OrchardProofs(),
            min_fee_rate);
        if(!queued->durable)throw std::runtime_error("Missing committed Orchard request");
        result["operation_id"]=util::hex(std::vector<unsigned char>(queued->operation_id.begin(),queued->operation_id.end()));
        result["account"]=Json::UInt64(request.account);result["account_revision"]=Json::UInt64(queued->revision);
        result["proof_queued"]=queued->enqueued;result["existing_request"]=queued->existing_request;result["archived"]=queued->archived;
        switch(queued->durable->phase){
            case dinero::wallet::OrchardOperationQueue::Phase::Reserved:result["durable_state"]="reserved";break;
            case dinero::wallet::OrchardOperationQueue::Phase::Ready:result["durable_state"]="signed";break;
            default:throw std::runtime_error("Unsupported Orchard durable operation state");
        }
#else
        (void)ctx;(void)request;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    } catch(const std::exception& e){OrchardRpcFailure(result,e);}
    return result;
}

} // namespace
// What fee a spend or unshield of this intent needs on this node, before the
// client asks to queue it. Read-only: nothing is reserved, proved or stored.
din::Json rpc_context_wallet_orchard_estimatefee(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try {
        constexpr std::array<std::string_view,3> fields{"account","payments","outputs"};
        if(!params.isObject()||params.size()!=fields.size())
            throw std::runtime_error("Usage: wallet.orchard.estimatefee {account, payments, outputs}");
        for(const auto field:fields)if(!params.isMember(std::string(field)))
            throw std::runtime_error("Usage: wallet.orchard.estimatefee {account, payments, outputs}");
        // The same strict parsing as a queue request, with a placeholder id,
        // revision and fee that this read never uses.
        auto normalized=params;
        normalized["request_id"]=std::string(63,'0')+"1";normalized["expected_revision"]=Json::UInt64(1);
        normalized["fee_una"]=Json::UInt64(0);
        const auto request=ParseSpendRequest(normalized);
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
        if(source->IsInSafeMode())throw std::runtime_error("Orchard wallet source unavailable in safe mode");
        // A read: asked again by its caller rather than rebuilding the replay.
        const dinero::ChainstateService::ReaderReplayRetryScope ask_again;
        const auto view=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
        if(!view.ok())throw std::runtime_error("Authenticated Orchard replay source unavailable");
        const auto origin_event=(*view)->Event(1);const auto& context=origin_event->context;
        if(context.domain.network_code>2)throw std::runtime_error("Unsupported Orchard source network");
        uint64_t total=0;
        const auto amount=[&](uint64_t value){
            if(value>dinero::orchard::kMaxMoneyUna-total)throw std::runtime_error("Spend exceeds money range");
            total+=value;
        };
        std::vector<dinero::orchard::WalletPayment> payments;
        std::vector<dinero::orchard::TransparentOutput> outputs;
        payments.reserve(request.payments.size());outputs.reserve(request.outputs.size());
        for(const auto& item:request.payments){
            amount(item.amount);
            payments.push_back({item.amount,dinero::orchard::WalletReceiver::DecodeAddress(item.address,
                static_cast<dinero::orchard::WalletNetwork>(context.domain.network_code)),item.memo});
        }
        for(const auto& item:request.outputs){amount(item.amount);outputs.push_back({item.amount,SpendOutputScript(item.address,context.domain.network_code)});}
        const auto inventory=dinero::wallet::OrchardAccountDelivery::ObserveCatalogForReplay(
            wallet_use->Wallet(),session,**view);
        const auto pool=ctx.daemon->mempool?std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool):nullptr;
        const double min_fee_rate=pool?pool->mempool().getMinFeeRate():0.0;
        const auto estimate=dinero::wallet::OrchardAccountDelivery::EstimateSpendFee(
            *inventory,request.account,payments,outputs,min_fee_rate);
        result["account"]=Json::UInt64(request.account);
        result["account_revision"]=Json::UInt64(estimate.account_revision);
        result["required_fee_una"]=Json::UInt64(estimate.required_fee_una);
        result["virtual_size"]=Json::UInt64(estimate.virtual_size);
        result["actions"]=Json::UInt(estimate.actions);
#else
        (void)ctx;(void)request;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    } catch(const std::exception& e){OrchardRpcFailure(result,e);}
    return result;
}
din::Json rpc_context_wallet_orchard_queuespend(const ExecutionContext& ctx,const din::Json& params){return OrchardSpendCall(ctx,params,false);}
din::Json rpc_context_wallet_orchard_finishspend(const ExecutionContext& ctx,const din::Json& params){return OrchardSpendCall(ctx,params,true);}

namespace {
din::Json OrchardShieldCall(const ExecutionContext& ctx,const din::Json& params,bool finishing){
    din::Json result;
    try{
        auto normalized=params;bool reacquire_input_proofs=false;
        if(params.isObject()&&params.isMember("reacquire_input_proofs")){
            if(!finishing||!params["reacquire_input_proofs"].isBool()||!params["reacquire_input_proofs"].asBool())
                throw std::runtime_error("reacquire_input_proofs must be true on explicit signed shield completion only");
            reacquire_input_proofs=true;normalized.removeMember("reacquire_input_proofs");
        }
        const bool stored_only=finishing&&normalized.isObject()&&normalized.size()==2;
        auto request=stored_only?ParseStoredFinishRequest(normalized):ParseShieldRequest(normalized);
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {auto lease=wallet_use->Wallet().AcquireDatabaseLease();
         CheckOrchardRequestWallet(ctx,*lease);
         session=lease->Session();}
        if(source->IsInSafeMode())throw std::runtime_error("Orchard shielding unavailable in safe mode");
        const auto view=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
        if(!view.ok())throw std::runtime_error("Authenticated shield replay source unavailable");
        const auto context=(*view)->Profile();
        const dinero::wallet::OrchardAccountDelivery::Profile profile{context.domain,context.activation_height,request.account};
        if(stored_only){
            const auto stored=dinero::wallet::OrchardAccountDelivery::ReadStoredCatalogRequestProofForReplay(
                wallet_use->Wallet(),session,profile,**view,request.id,true,wallet_use->OrchardProofs());
            const auto& details=*stored.durable.shield_request;request.fee=details.fee_una;
            for(const auto& item:details.payments)request.payments.push_back({item.address,item.amount_una,item.memo});
        }
        if(context.domain.network_code>2||request.fee>dinero::orchard::kMaxMoneyUna)
            throw std::runtime_error("Shield network or fee outside supported range");
        uint64_t total=request.fee;std::vector<dinero::orchard::WalletPayment> payments;
        for(const auto& item:request.payments){
            if(!item.amount||item.amount>dinero::orchard::kMaxMoneyUna-total)throw std::runtime_error("Shield amount outside money range");
            total+=item.amount;
            payments.push_back({item.amount,dinero::orchard::WalletReceiver::DecodeAddress(item.address,
                static_cast<dinero::orchard::WalletNetwork>(context.domain.network_code)),item.memo});
        }
        result["operation_id"]=util::hex(std::vector<unsigned char>(request.id.begin(),request.id.end()));
        result["account"]=Json::UInt64(request.account);
        auto& jobs=wallet_use->OrchardProofs();
        if(finishing){
            auto ingress=std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool);
            if(!ingress||ctx.daemon->tx_ingress!=ingress.get())throw std::runtime_error("Canonical Orchard transaction ingress unavailable");
            const auto stored=dinero::wallet::OrchardAccountDelivery::FindStoredShieldRequestForReplay(
                wallet_use->Wallet(),session,profile,**view,request.id,payments,request.fee);
            if(!stored||!stored->durable)throw std::runtime_error("Unknown shield request; completion does not select inputs");
            if(stored->archived)throw std::runtime_error("Shield request is archived; no new submission");
            std::vector<uint8_t> input_proof;
            const auto bytes=source->finalizeRuntimeWalletShield(wallet_use->Wallet(),session,request.account,request.id,
                stored->durable->inputs,payments,stored->transparent_outputs,request.fee,jobs,&input_proof,reacquire_input_proofs,
                ingress->mempool().getMinFeeRate());
            const auto envelope=dinero::orchard::TransactionEnvelope::DecodeExact(bytes);
            const auto body=dinero::MempoolTransaction::FromOrchard(envelope);
            // Ready already committed. No wallet SQLite or selected owner is
            // held here; admission captures its own current source/pool state.
            // Durably note the attempt before the mempool can relay it.
            dinero::wallet::OrchardAccountDelivery::RecordSubmissionAttempt(wallet_use->Wallet(),session,request.id);
            const auto submitted=input_proof.empty()?ingress->SubmitBody(body,dinero::TxOrigin::WALLET):
                ingress->SubmitProofBody(dinero::UtreexoTransactionPayload::Decode(input_proof,
                    dinero::RelayTransactionReadMode::AvailableFamilies),dinero::TxOrigin::WALLET);
            OrchardRecordSubmissionOutcome(wallet_use->Wallet(),session,request.id,submitted);
            result["durable_state"]="signed";result["txid"]=body.GetTxid().AsUint256().GetHex();
            result["admitted"]=submitted.accepted();
            result["already_in_mempool"]=submitted.code==dinero::TxRejectCode::ALREADY_IN_MEMPOOL;
            result["submission_code"]=dinero::TxRejectCodeToString(submitted.code);result["submission_message"]=submitted.message;
            return result;
        }
        // Price the shield against this node's live relay floor once its coins
        // are chosen and before anything is reserved, as a spend is.
        const auto pool=ctx.daemon->mempool?std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool):nullptr;
        const auto queued=source->queueRuntimeWalletShieldPayment(wallet_use->Wallet(),session,request.account,
            request.revision,request.id,payments,request.fee,jobs,pool?pool->mempool().getMinFeeRate():0.0);
        if(!queued||!queued->durable||!queued->durable->shield_request)throw std::runtime_error("Missing committed complete shield request");
        result["account_revision"]=Json::UInt64(queued->revision);result["proof_queued"]=queued->enqueued;
        result["existing_request"]=queued->existing_request;result["archived"]=queued->archived;
        result["input_count"]=Json::UInt64(queued->durable->inputs.size());
        switch(queued->durable->phase){
            case dinero::wallet::OrchardOperationQueue::Phase::Reserved:result["durable_state"]="reserved";break;
            case dinero::wallet::OrchardOperationQueue::Phase::Ready:result["durable_state"]="signed";break;
            default:throw std::runtime_error("Unsupported Orchard shield operation phase");
        }
#else
        (void)ctx;(void)request;(void)finishing;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& e){OrchardRpcFailure(result,e);}
    return result;
}
}
din::Json rpc_context_wallet_orchard_queueshield(const ExecutionContext& ctx,const din::Json& params){return OrchardShieldCall(ctx,params,false);}
din::Json rpc_context_wallet_orchard_finishshield(const ExecutionContext& ctx,const din::Json& params){return OrchardShieldCall(ctx,params,true);}

din::Json rpc_context_wallet_orchard_cancelreserved(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try {
        if(!params.isObject()||params.size()!=2||!params.isMember("account")||!params.isMember("operation_id"))
            throw std::runtime_error("Usage: wallet.orchard.cancelreserved {account, operation_id}");
        const auto account=SpendInteger(params["account"],"account");
        if(account>=0x80000000ULL)throw std::runtime_error("Orchard account number is out of range");
        const auto bytes=SpendHex(SpendText(params["operation_id"],"operation_id",64));
        std::array<uint8_t,32> id{}; // orchard::Hash; that header is absent with Orchard off
        if(bytes.size()!=id.size()||std::none_of(bytes.begin(),bytes.end(),[](auto n){return n!=0;}))
            throw std::runtime_error("operation_id must be nonzero 32-byte hex");
        std::copy(bytes.begin(),bytes.end(),id.begin());
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
        if(source->IsInSafeMode())throw std::runtime_error("Orchard wallet changes unavailable in safe mode");
        const auto view=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
        if(!view.ok())throw std::runtime_error("Authenticated Orchard replay source unavailable");
        const auto context=(*view)->Profile();
        const dinero::wallet::OrchardAccountDelivery::Profile profile{
            context.domain,context.activation_height,static_cast<uint32_t>(account)};
        const auto revision=dinero::wallet::OrchardAccountDelivery::CancelReservedForReplay(
            wallet_use->Wallet(),session,profile,**view,id,&wallet_use->OrchardProofs());
        result["account"]=Json::UInt64(account);
        result["operation_id"]=params["operation_id"].asString();
        result["account_revision"]=Json::UInt64(revision);
        result["cancelled"]=true;
#else
        (void)ctx;(void)id;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& e){OrchardRpcFailure(result,e);}
    return result;
}

// Cancel a SIGNED payment that is known not to have left this node, and
// release its notes. The node cannot know whether a copy of this wallet on
// another machine sent it, so the caller must accept that it may still confirm.
din::Json rpc_context_wallet_orchard_cancelsigned(const ExecutionContext& ctx,const din::Json& params){
    din::Json result;
    try {
        if(!params.isObject()||!params.isMember("account")||!params.isMember("operation_id")||
           params.size()!=2+params.isMember("may_still_confirm"))
            throw std::runtime_error("Usage: wallet.orchard.cancelsigned {account, operation_id, may_still_confirm: true}");
        const auto account=SpendInteger(params["account"],"account");
        if(account>=0x80000000ULL)throw std::runtime_error("Orchard account number is out of range");
        const auto bytes=SpendHex(SpendText(params["operation_id"],"operation_id",64));
        std::array<uint8_t,32> id{}; // orchard::Hash; that header is absent with Orchard off
        if(bytes.size()!=id.size()||std::none_of(bytes.begin(),bytes.end(),[](auto n){return n!=0;}))
            throw std::runtime_error("operation_id must be nonzero 32-byte hex");
        std::copy(bytes.begin(),bytes.end(),id.begin());
        if(!params.isMember("may_still_confirm")||!params["may_still_confirm"].isBool()||!params["may_still_confirm"].asBool())
            throw OrchardBindingError("confirmation_required",
                "This payment is signed. This node did not send it, but if a copy of this wallet on another device did, it can still confirm after you cancel it here. To cancel, send may_still_confirm: true.");
#if DINERO_WALLET_RAW_ORCHARD
        if(!ctx.daemon)throw std::runtime_error("Daemon services unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(ctx.daemon->wallet);
        auto source_use=dinero::ChainstateService::AcquireWalletIndexUse(source);
        auto wallet_use=dinero::WalletService::AcquireWalletUse(wallet);
        uint64_t session;
        {
            auto lease=wallet_use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx,*lease);
            session=lease->Session();
        }
        if(source->IsInSafeMode())throw std::runtime_error("Orchard wallet changes unavailable in safe mode");
        // Without the mempool the node cannot tell whether the payment is waiting there.
        auto pool=ctx.daemon->mempool?std::dynamic_pointer_cast<dinero::MempoolService>(ctx.daemon->mempool):nullptr;
        if(!pool)throw std::runtime_error("Canonical Orchard transaction ingress unavailable");
        const auto view=source->getRuntimeAccountReplayForWallet(wallet_use->Wallet(),session);
        if(!view.ok())throw std::runtime_error("Authenticated Orchard replay source unavailable");
        const auto context=(*view)->Profile();
        const dinero::wallet::OrchardAccountDelivery::Profile profile{
            context.domain,context.activation_height,static_cast<uint32_t>(account)};
        const auto revision=dinero::wallet::OrchardAccountDelivery::CancelSignedSpendForReplay(
            wallet_use->Wallet(),session,profile,**view,id,[&](const std::vector<uint8_t>& transaction){
                const auto body=dinero::MempoolTransaction::FromOrchard(
                    dinero::orchard::TransactionEnvelope::DecodeExact(transaction));
                return pool->mempool().hasTransaction(body.GetTxid().AsUint256());
            });
        result["account"]=Json::UInt64(account);
        result["operation_id"]=params["operation_id"].asString();
        result["account_revision"]=Json::UInt64(revision);
        result["cancelled"]=true;
#else
        (void)ctx;(void)id;throw std::runtime_error("Orchard wallet backend unavailable");
#endif
    }catch(const std::exception& e){OrchardRpcFailure(result,e);}
    return result;
}

din::Json rpc_context_orchard_getactivationstatus(const ExecutionContext& ctx,const din::Json& params) {
    din::Json result;
    try {
        if(!params.isNull() && !((params.isObject() || params.isArray()) && params.empty()))
            throw OrchardBindingError("invalid_parameters","orchard.getactivationstatus takes no parameters");
        // Parameters are selected once at process startup. The source capture
        // owns the service lifetime and verifies one selected live/durable tip.
        // It returns no tuple when shutdown, safe mode or inconsistent storage
        // prevents that read. This call never acquires a wallet or changes rules.
        const auto profile=dinero::Params();
        if(!dinero::consensus::ReleaseProfileConfigurationValid(profile) ||
           !dinero::consensus::OrchardProfileConfigurationValid(profile))
            throw OrchardBindingError("activation_profile_invalid","Orchard release profile is inconsistent");
        if(!ctx.daemon)throw OrchardBindingError("activation_status_unavailable","Selected chainstate unavailable");
        auto source=std::dynamic_pointer_cast<dinero::ChainstateService>(ctx.daemon->chainstate);
        if(!source)throw OrchardBindingError("activation_status_unavailable","Selected chainstate unavailable");
        // A stateless (light) node has no full Utreexo snapshot; report its
        // active tip instead, so it can say it cannot follow Orchard.
        const bool stateless=GetConfig().utreexo_stateless;
        const auto captured=source->getUtreexoRpcSnapshot();
        const auto* light_tip=!captured.ok() && stateless && source->IsStarted()
            ? source->GetActiveTip() : nullptr;
        if(!captured.ok() && !light_tip)
            throw OrchardBindingError("activation_status_unavailable","Selected chainstate observation unavailable");
        const uint32_t tip_height=captured.ok()?captured->height:light_tip->height;
        const bool configured=profile.orchard_activation_height!=UINT32_MAX;
        const bool active=configured && tip_height>=profile.orchard_activation_height;
        const uint64_t next=uint64_t(tip_height)+1;
        result["network"]=profile.name;
        result["activation_state"]=!configured?"unscheduled":active?"active":"scheduled";
        result["activation_height"]=configured?din::Json(Json::UInt64(profile.orchard_activation_height)):din::Json{};
        result["branch_id"]=configured?din::Json(Json::UInt64(profile.orchard_branch_id)):din::Json{};
        result["tip_height"]=Json::UInt64(tip_height);
        result["tip_hash"]=(captured.ok()?captured->block_hash:light_tip->hash).GetHex();
        result["next_block_height"]=Json::UInt64(next);
        result["rule_active_at_tip"]=active;
#if DINERO_WALLET_RAW_ORCHARD && defined(DINERO_SHIELDED_POOL)
        const uint8_t network=dinero::consensus::ShieldedNetworkCode(profile);
        if(const auto start=dinero::consensus::DineroShieldedHeight(profile);start!=dinero::consensus::kDineroUnscheduled){
            result["dinero_migration_height"]=Json::UInt(start);
            result["dinero_withdrawal_height"]=Json::UInt(dinero::consensus::DineroWithdrawalHeight(network));
            result["dinero_withdrawal_active"]=dinero::consensus::DineroWithdrawalActive(network,next);
            result["dinero_migration_active"]=dinero::consensus::DineroShieldedActive(network,next);
        }
#endif
        result["rule_active_for_next_block"]=configured && next>=profile.orchard_activation_height;
        result["storage_mode"]=!captured.ok()?"stateless":captured->compact?"compact":"full";
        const auto notice=dinero::daemon::OrchardLightNodeNotice(profile,stateless,tip_height,captured.ok() && captured->compact);
        const auto upgrade_issue=ctx.daemon->orchard_storage_upgrade_issue->load();
        const bool upgrade_refused=upgrade_issue!=dinero::daemon::StorageUpgradeIssue::None;
        const auto upgrade_notice=dinero::daemon::OrchardStorageUpgradeNotice(profile,upgrade_issue);
        result["storage_upgrade_refused"]=upgrade_refused;
        result["storage_upgrade_reason"]=dinero::daemon::StorageUpgradeIssueCode(upgrade_issue);
        result["node_supported"]=notice.empty() && upgrade_notice.empty();
        result["node_notice"]=upgrade_notice.empty()?notice:
            notice.empty()?upgrade_notice:upgrade_notice+" "+notice;
#if DINERO_WALLET_RAW_ORCHARD
        result["wallet_backend_compiled"]=true;
#else
        result["wallet_backend_compiled"]=false;
#endif
    } catch(const std::exception& error) {OrchardRpcFailure(result,error);}
    return result;
}

#if DINERO_WALLET_RAW_ORCHARD && defined(DINERO_SHIELDED_POOL)
namespace {
enum class DineroOperation { Migration, Payment, Withdrawal };
// Says what to do when the address is one of the old kind, or came too early.
void CheckDineroRecipient(const std::string& address,uint8_t network,uint32_t next_height) {
    using Refusal=dinero::wallet::OrchardSwitchRefusal;
    std::optional<dinero::orchard::WalletReceiver> receiver;
    try {
        receiver.emplace(dinero::orchard::WalletReceiver::DecodeAddress(address,static_cast<dinero::orchard::WalletNetwork>(network)));
    } catch(const std::exception&) {
        throw std::runtime_error("Invalid private DIN address");
    }
    const bool open=dinero::consensus::DineroShieldedActive(network,next_height);
    if(receiver->IsDinero()!=open)
        throw Refusal(open?Refusal::Kind::OldAddress:Refusal::Kind::NewAddress,network,dinero::consensus::DineroShieldedHeight(network));
}
din::Json DineroWalletRpc(const ExecutionContext& ctx,const din::Json& params,bool submit,DineroOperation operation=DineroOperation::Migration) {
    const bool payment = operation != DineroOperation::Migration;
    const bool withdraw = operation == DineroOperation::Withdrawal;
    using namespace dinero;
    din::Json result;
    try {
        const bool memo = payment && !withdraw && params.isObject() && params.isMember("memo_hex");
        if (!params.isObject() ||
            params.size() != 1U + static_cast<unsigned>(submit) + (payment ? 2U : 0U) + static_cast<unsigned>(memo) ||
            !params.isMember("account"))
            throw std::invalid_argument("Expected account and, for submission, the reviewed quote");
        const auto account = SpendInteger(params["account"], "account");
        if (account >= 0x80000000ULL)
            throw std::invalid_argument("Invalid shielded account");
        std::optional<wallet::DineroPayment> destination;
        if (payment) {
            destination = wallet::DineroPayment{SpendText(params["address"], "address", 256),
                                                SpendInteger(params["amount_una"], "amount_una", true)};
            if (memo) {
                const auto bytes = SpendHex(SpendText(params["memo_hex"], "memo_hex", 1024, true));
                std::copy(bytes.begin(), bytes.end(), destination->memo.begin());
            }
            if (withdraw)
                destination->payout_script = SpendOutputScript(destination->address, consensus::ShieldedNetworkCode(Params()));
        }
        orchard::Hash requested{};
        if (submit) {
            if (!params.isMember("quote") || !OrchardBindingShape(params["quote"]))
                throw std::invalid_argument("Invalid migration quote");
            const auto bytes = SpendHex(params["quote"].asString());
            std::copy(bytes.begin(), bytes.end(), requested.begin());
        }
        const uint8_t network = consensus::ShieldedNetworkCode(Params());
        if (!ctx.daemon || consensus::DineroShieldedHeight(Params()) == consensus::kDineroUnscheduled)
            throw std::runtime_error("The Dinero shielded pool has no start height on this network");
        auto source = std::dynamic_pointer_cast<ChainstateService>(ctx.daemon->chainstate);
        auto service = std::dynamic_pointer_cast<WalletService>(ctx.daemon->wallet);
        auto pool = std::dynamic_pointer_cast<MempoolService>(ctx.daemon->mempool);
        if (!source || !pool || source->IsInSafeMode())
            throw std::runtime_error("Shielded chainstate unavailable");
        auto use = WalletService::AcquireWalletUse(service);
        auto source_use = ChainstateService::AcquireWalletIndexUse(source);
        uint64_t session;
        {
            auto lease = use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx, *lease);
            session = lease->Session();
        }
        auto waiting = ReadWaitingShielded(ctx);
        auto captured = source->getRuntimeAccountReplayForWallet(use->Wallet(), session);
        if (!captured.ok())
            throw std::runtime_error("Authenticated Orchard history unavailable");
        // Once more: a block that was undone meanwhile left its payments waiting.
        for (const auto &tx : ReadWaitingShielded(ctx).transactions)
            waiting.Add(tx);
        const auto &replay = **captured;
        auto catalog = wallet::OrchardAccountDelivery::ObserveCatalogForReplay(use->Wallet(), session, replay);
        if (GetConfig().utreexo_stateless) {
            const auto state = source->getUtreexoRpcSnapshot();
            const auto checkpoint = replay.Point(replay.Head()).checkpoint;
            if (!state.ok() || !state->compact || state->block_hash != checkpoint.block_hash ||
                state->height != checkpoint.height)
                throw std::runtime_error("Waiting for authenticated compact wallet history");
            // Snapshot-restored account 0 owns a separately authenticated history prefix.
            // Advance its existing receipt as new blocks arrive, including disconnects.
            if (account == 0 && catalog->catalog.recovered && catalog->accounts.size() == 1 &&
                catalog->accounts.front().state.account.Scan().Checkpoint() != checkpoint) {
                const auto progress = source->recoverOrchardAccount0(use->Wallet(), session, false);
                if (!progress.ok() || !progress->complete)
                    throw std::runtime_error("Wallet is still synchronizing");
                catalog = wallet::OrchardAccountDelivery::ObserveCatalogForReplay(use->Wallet(), session, replay);
            }
        }
        const auto it = std::find_if(catalog->accounts.begin(), catalog->accounts.end(),
                                     [&](const auto &a) { return a.number == account; });
        if (it == catalog->accounts.end())
            throw std::runtime_error("Shielded account is not enrolled");
        const auto domain = replay.Profile().domain;
        const uint32_t next = replay.Point(replay.Head()).checkpoint.height + 1;
        if (payment && !withdraw)
            CheckDineroRecipient(destination->address, domain.network_code, next);
        const auto key = ReadDineroViewingKey(ctx, use->Wallet(), session, uint32_t(account));
        const auto inventory = wallet::ReadDineroWallet(
            replay, it->state.account,
            wallet::ScanDineroPool(use->Wallet(), session, uint32_t(account), key->bytes, replay, replay.Head()),
            *key, waiting.relay_rate, waiting.nullifiers, destination);
        std::vector<uint8_t> raw;
        if (submit) {
            auto lease = use->Wallet().AcquireDatabaseLease();
            CheckOrchardRequestWallet(ctx, *lease);
            auto seed = lease->CopyRecoverySeed(session);
            raw = wallet::SignDineroWalletTransaction(*lease, seed->Bytes(), domain, account, requested, inventory);
        }
        if (!submit) {
            result["active"] = withdraw ? consensus::DineroWithdrawalActive(network, inventory.height + 1)
                                        : consensus::DineroShieldedActive(network, inventory.height + 1);
            result["height"] = Json::UInt(inventory.height);
            result["address"] = inventory.address;
            result["dinero_balance_una"] = Json::UInt64(inventory.pool->BalanceUna());
            result["orchard_balance_una"] = Json::UInt64(it->state.account.Scan().BalanceUna());
            result["available_una"] = Json::UInt64(inventory.available);
            result["waiting_una"] = Json::UInt64(inventory.pending);
            if (payment)
                result["largest_payment_una"] = Json::UInt64(inventory.largest_payment);
            else {
                result["updates"] = Json::UInt(inventory.updates.count);
                result["total_receiving_una"] = Json::UInt64(inventory.updates.receiving);
                result["total_fee_una"] = Json::UInt64(inventory.updates.fees);
                result["too_small_una"] = Json::UInt64(inventory.updates.too_small);
            }
            if (result["active"].asBool() && inventory.quote != orchard::Hash{} &&
                inventory.selected > inventory.fee) {
                result["quote"] = util::hex({inventory.quote.begin(), inventory.quote.end()});
                result["fee_una"] = Json::UInt64(inventory.fee);
                if (payment) {
                    result["amount_una"] = Json::UInt64(destination->amount);
                    result["receiver"] = destination->address;
                    result["change_una"] =
                        Json::UInt64(inventory.selected - inventory.fee - destination->amount);
                } else
                    result["receiving_una"] = Json::UInt64(inventory.selected - inventory.fee);
            }
            return result;
        }
        const auto envelope = orchard::TransactionEnvelope::DecodeExact(raw);
        const auto body = MempoolTransaction::FromOrchard(envelope);
        result["txid"] = body.GetTxid().AsUint256().GetHex();
        const auto &made = inventory.pool->transactions;
        result["confirmed"] = std::any_of(made.begin(), made.end(),
                                          [&](const auto &own) { return own.txid == envelope.Txid(); });
        if (result["confirmed"].asBool())
            return result;
        const auto disposition = pool->SubmitBody(body, TxOrigin::WALLET);
        const bool accepted =
            disposition.accepted() || disposition.code == TxRejectCode::ALREADY_IN_MEMPOOL;
        if (!accepted)
            throw OrchardBindingError("admission_refused", "Shielded transaction admission: " + disposition.message);
        result["admitted"] = true;
    } catch (const std::exception &error) {
        OrchardRpcFailure(result, error);
    }
    return result;
}
}
#endif

void RegisterOrchardAccountRpc(){
#if DINERO_WALLET_RAW_ORCHARD && defined(DINERO_SHIELDED_POOL)
    RegisterBoundOrchard({"wallet.orchard.migrationinfo","wallet","View this wallet's private migration offer.",
        {{"account","integer","Shielded account number.",true}},{"object","Wallet balances, receiver and reviewed fee."},
        "Selects up to eight eligible Orchard notes for the account's own Dinero receiver."},
        [](const ExecutionContext& ctx,const din::Json& p){return DineroWalletRpc(ctx,p,false);});
    RegisterBoundOrchard({"wallet.orchard.migrate","wallet","Sign and submit the reviewed private migration.",
        {{"account","integer","Shielded account number.",true},{"quote","string","Wallet migration quote.",true}},
        {"object","Transaction identity and admission or confirmation."},"Repeating the quote uses its original signed bytes."},
        [](const ExecutionContext& ctx,const din::Json& p){return DineroWalletRpc(ctx,p,true);});
    RegisterBoundOrchard({"wallet.orchard.dineropaymentinfo","wallet","Review a payment from migrated Dinero notes.",
        {{"account","integer","Shielded account number.",true},{"address","string","Dinero shielded receiver.",true},{"amount_una","integer","Amount in base units.",true},{"memo_hex","string","Optional message for the recipient (up to 512 bytes).",false}},
        {"object","Wallet-private receiver, amount, change, public fee and reviewed quote."},"Uses confirmed notes and returns change to this account."},
        [](const ExecutionContext& ctx,const din::Json& p){return DineroWalletRpc(ctx,p,false,DineroOperation::Payment);});
    RegisterBoundOrchard({"wallet.orchard.senddinero","wallet","Sign and submit a reviewed Dinero shielded payment.",
        {{"account","integer","Shielded account number.",true},{"address","string","Reviewed receiver.",true},{"amount_una","integer","Reviewed amount.",true},{"quote","string","Reviewed payment quote.",true},{"memo_hex","string","Optional message for the recipient (up to 512 bytes).",false}},
        {"object","Transaction identity and admission or confirmation."},"Retries use the original signed bytes."},
        [](const ExecutionContext& ctx,const din::Json& p){return DineroWalletRpc(ctx,p,true,DineroOperation::Payment);});
    RegisterBoundOrchard({"wallet.orchard.withdrawalinfo","wallet","Review a transparent withdrawal from Dinero shielded notes.",
        {{"account","integer","Shielded account number.",true},{"address","string","Transparent DIN destination.",true},{"amount_una","integer","Payout in base units.",true}},
        {"object","Wallet-bound quote, public destination, payout, fee and private change."},"Change goes to the same shielded account."},
        [](const ExecutionContext& ctx,const din::Json& p){return DineroWalletRpc(ctx,p,false,DineroOperation::Withdrawal);});
    RegisterBoundOrchard({"wallet.orchard.withdraw","wallet","Sign and submit a reviewed transparent withdrawal.",
        {{"account","integer","Shielded account number.",true},{"address","string","Reviewed transparent address.",true},{"amount_una","integer","Reviewed payout.",true},{"quote","string","Withdrawal quote.",true}},
        {"object","Transaction identity and admission or confirmation."},"Exact retries return the original signed transaction."},
        [](const ExecutionContext& ctx,const din::Json& p){return DineroWalletRpc(ctx,p,true,DineroOperation::Withdrawal);});
#endif
    const RpcMethodMeta activation{
        "orchard.getactivationstatus","blockchain",
        "Read the configured Orchard rule at one verified selected-chain observation.",
        {},{"object","Network, optional activation height and branch ID, selected tip and separate tip/next-block rule flags."},
        "No wallet is selected or unlocked. Unscheduled height and branch ID are null. Errors return no activation or tip fields. This is an as-of observation of configured consensus rules, not synchronization, release, wallet, proof, mempool or spend readiness. A boundary parent is scheduled at its tip even when the next block uses Orchard. No wall-clock activation estimate is returned."};
    g_rpcRegistry.registerHandler(activation.name,rpc_context_orchard_getactivationstatus,activation,RegisterMode::Overwrite,"orchard-activation-observation");
    const RpcMethodMeta binding{
        "wallet.orchard.getwalletbinding","wallet",
        "Read a binding for the explicitly named current wallet selection.",
        {{"wallet_name","string","Intended wallet name; this call never switches wallets.",true}},
        {"object","Opaque wallet_binding and selected wallet_name."},
        "No keys, balances or readiness are returned. Requires an existing database identity; never enrolls a wallet. Binding changes on reopen, switch or manager/process replacement. RPC authentication remains required independently."};
    g_rpcRegistry.registerHandler(binding.name,rpc_context_wallet_orchard_getwalletbinding,binding,RegisterMode::Overwrite,"orchard-account-owner");
    const RpcMethodMeta coverage{
        "wallet.reconcilecoverage","wallet",
        "Explicitly earn compatible current-tip ordinary/index coverage on the original imported source.",
        {},{"object","Captured source checkpoint and actual two-store baseline completion; not whole-wallet readiness."},
        "Requires the bound unlocked named wallet and intact complete catalog. May request PUBLIC pre-base body DATA; call again only on coverage_source_pending. Independently replays every legacy body from genesis through activation-parent, joins the original frozen content/Utreexo/legacy commitments and checks the real current runtime prefix. Existing audited index-first/FULL ordinary commits retain original assumed lifecycle/base/anchor and encrypted account/pending owners. Corrupt/unsupported source, missing owners or bad existing cache records refuse without repair. No caller checkpoint/reset, chain promotion, automatic startup download, general coin authority or balance-read readiness."};
    RegisterBoundOrchard(coverage,rpc_context_wallet_reconcilecoverage);
    const RpcMethodMeta enrollment{
        "wallet.orchard.enrollpreactivation","wallet",
        "Explicitly enroll an intact recovered wallet at a checked empty pre-activation Orchard baseline.",
        {},{"object","Profile-bound preactivation provenance and its observed checkpoint; no address or current scan certificate."},
        "Requires the bound unlocked recovered wallet, intact empty catalog and storage, FULL durability, converged fully validated recent selected chain, and no retained activation history. Core chooses all profile/checkpoint fields. Missing, corrupt, foreign or retained owners refuse; no repair or seed replacement. Generated provenance is unchanged. Refuses at/after activation, even when the wallet has no notes. Does not recover post-activation history or certify current spend readiness."};
    RegisterBoundOrchard(enrollment,rpc_context_wallet_orchard_enrollpreactivation);
    const RpcMethodMeta recovery{
        "wallet.orchard.recoveraccount0","wallet",
        "Recover account0 from the complete authenticated activation-origin history in bounded resumable chunks.",
        {{"restart","boolean","Discard only uncertified staging for an otherwise intact empty recovered wallet.",false}},
        {"object","Account0-only scan progress; complete is returned only after fresh selected-tip check and atomic publication."},
        "Call again while complete=false. Requires the bound unlocked recovered wallet, intact unknown catalog and complete retained canonical Orchard replay. Missing history refuses: a v6 snapshot alone is not a wallet rescan. Generated remains false; no other account is certified or allocatable. All active/retained/pending owners prevent initial recovery. Encrypted staging survives reopen; no active owner is exposed before FULL commit. Keeps256 immediate parents for wallet undo; deeper wallet rewinds require rescan and never invent missing history. Existing recovered account0 may advance normally; restart never overwrites it."};
    RegisterBoundOrchard(recovery,rpc_context_wallet_orchard_recoveraccount0);
    const RpcMethodMeta shielding{
        "wallet.orchard.queueshield","wallet",
        "Select owned mature transparent coins and durably reserve a shield request before queueing its proof.",
        {{"account","integer","Existing Orchard operation owner account.",true},
         {"request_id","string","Nonzero 32-byte hex request ID; reuse only for the same intent.",true},
         {"expected_revision","integer","Current account revision for new selection; original revision for retry.",true},
         {"payments","array","Ordered Orchard recipients: address, amount_una and optional memo_hex (up to 512 bytes).",true},
         {"fee_una","integer","Explicit fee in atomic units.",true}},
        {"object","Durable request state, selected input count, account revision and proof queue status."},
        "Requires an unlocked wallet, complete authenticated catalog and checked selected source. Automatically selects supported owned coins, excludes retained reservations/manual locks and uses real wallet change issuance. Matching retries retain the original inputs/change without requeueing. Old requests with unknown details refuse. Queueing is not submission or confirmation."};
    RegisterBoundOrchard(shielding,rpc_context_wallet_orchard_queueshield);
    const RpcMethodMeta shield_completion{
        "wallet.orchard.finishshield","wallet",
        "Sign an existing owned shield proof, commit its exact Ready bytes, then submit through current admission.",
        {{"account","integer","Existing Orchard operation owner account.",true},
         {"request_id","string","Existing nonzero 32-byte hex request ID.",true},
         {"expected_revision","integer","Original revision when resending the complete intent.",false},
         {"payments","array","Original recipients when resending the complete intent.",false},
         {"fee_una","integer","Original fee when resending the complete intent.",false},
         {"reacquire_input_proofs","boolean","Explicit true: reacquire CURRENT compact input DATA for an already signed current request whose pool entry is absent; never repair an existing invalid entry.",false}},
        {"object","Durable signed transaction ID and separate admission result."},
        "Provide account and request_id to use authenticated stored details, or resend the complete original queue intent. Completion loads retained inputs/change; it never selects replacements. Missing process-local Reserved work requires the original encrypted randomized intent and complete current catalog; it never steals an old session job. Signing and full source verification precede Ready commit; submission follows outside owners. Explicit reacquire_input_proofs=true authenticates the same signed Ready and fetches CURRENT per-input DATA only when its compact pool entry is absent. Existing missing/stale/invalid retained proof DATA still refuses, with no fallback/repair. No new Orchard proof, wallet owner, history or mixed readiness is created. Failed admission retains the same bytes; archived requests are not resubmitted."};
    RegisterBoundOrchard(shield_completion,rpc_context_wallet_orchard_finishshield);
    const RpcMethodMeta cancellation{
        "wallet.orchard.cancelreserved","wallet",
        "Cancel a queued Orchard operation that has not been signed, releasing the notes or transparent coins it reserved.",
        {{"account","integer","Existing Orchard operation owner account.",true},
         {"operation_id","string","operation_id from wallet.orchard.listoperations (nonzero 32-byte hex).",true}},
        {"object","account, operation_id, the new account_revision and cancelled=true."},
        "Requires an unlocked wallet and complete authenticated account catalog. Only durable_state reserved can be cancelled: nothing was signed or sent for it. A signed operation refuses with operation_signed and an unknown ID with operation_not_found; neither changes anything. An in-memory proof for the operation is cancelled or discarded."};
    RegisterBoundOrchard(cancellation,rpc_context_wallet_orchard_cancelreserved);
    const RpcMethodMeta signed_cancellation{
        "wallet.orchard.cancelsigned","wallet",
        "Cancel a signed Orchard payment that this node is known never to have handed to the network, releasing its notes.",
        {{"account","integer","Existing Orchard operation owner account.",true},
         {"operation_id","string","operation_id from wallet.orchard.listoperations (nonzero 32-byte hex).",true},
         {"may_still_confirm","boolean","Must be true: the caller accepts that a copy of this wallet elsewhere may have sent the payment, in which case it can still confirm.",true}},
        {"object","account, operation_id, the new account_revision and cancelled=true."},
        "Requires an unlocked wallet and complete authenticated account catalog. Only a signed payment whose listoperations entry says may_have_left=false can be cancelled. Refusals, with nothing changed: confirmation_required (may_still_confirm not true), operation_not_found, operation_not_signed (use wallet.orchard.cancelreserved), operation_is_shield (a signed shield cannot be cancelled), operation_may_have_left, operation_in_mempool, operation_observed. After a cancel the payment is never sent by this node: a later finish for it refuses with operation_cancelled. If a copy of this wallet on another device sent it, it can still confirm; the notes are then seen as spent."};
    RegisterBoundOrchard(signed_cancellation,rpc_context_wallet_orchard_cancelsigned);

    const RpcMethodMeta spending{
        "wallet.orchard.queuespend","wallet",
        "Reserve an Orchard-funded payment and queue its proof under an exact durable request ID.",
        {{"account","integer","Existing source account number.",true},
         {"request_id","string","Nonzero 32-byte hex request ID; reuse only for the same payment.",true},
         {"expected_revision","integer","Current account revision for a new request; original revision for a retry.",true},
         {"payments","array","Ordered Orchard recipients: address, amount_una and optional memo_hex (up to 512 bytes).",true},
         {"outputs","array","Ordered transparent recipients: address and amount_una.",true},
         {"fee_una","integer","Explicit fee in atomic units.",true}},
        {"object","Operation ID, committed account revision, durable state and whether this call queued a proof."},
        "Requires an unlocked wallet, complete authenticated account catalog and checked replay source. Amounts are integers in atomic units. Matching retries preserve the original reservation without requeueing. Queued and reserved do not mean sent, admitted or confirmed. No cancellation, transparent-input shielding or automatic submission is provided by this method."};
    RegisterBoundOrchard(spending,rpc_context_wallet_orchard_queuespend);

    const RpcMethodMeta estimate{
        "wallet.orchard.estimatefee","wallet",
        "Report the fee a spend or unshield of this intent needs on this node, without reserving anything.",
        {{"account","integer","Existing source account number.",true},
         {"payments","array","Ordered Orchard recipients: address, amount_una and optional memo_hex (up to 512 bytes).",true},
         {"outputs","array","Ordered transparent recipients: address and amount_una.",true}},
        {"object","account, account_revision, required_fee_una, virtual_size and actions."},
        "Requires an unlocked wallet and complete authenticated account catalog. Read-only: selects notes and sizes the transaction exactly as wallet.orchard.queuespend would at the returned fee, against this node's current relay minimum. Advice only: queuespend checks again and may refuse if the account changed. Refuses when the account cannot pay the amounts plus that fee."};
    RegisterBoundOrchard(estimate,rpc_context_wallet_orchard_estimatefee);

    const RpcMethodMeta completion{
        "wallet.orchard.finishspend","wallet",
        "Commit the owned proof of an existing Orchard request, then submit its exact signed transaction.",
        {{"account","integer","Existing source account number.",true},
         {"request_id","string","Nonzero 32-byte hex request ID; reuse only for the same payment.",true},
         {"expected_revision","integer","Original request revision; completion never reserves a new request.",false},
         {"payments","array","Ordered Orchard recipients: address, amount_una and optional memo_hex (up to 512 bytes).",false},
         {"outputs","array","Ordered transparent recipients: address and amount_una.",false},
         {"fee_una","integer","Explicit fee in atomic units.",false}},
        {"object","Operation ID, signed transaction ID, durable revision and separate submission result."},
        "Provide account and request_id only to use authenticated stored details, or resend the exact original request fields. Requires a current authenticated request and its completed owned proof, or previously committed signed bytes. Missing jobs and unknown or archived IDs refuse without regeneration. Signed bytes commit before fresh selected-chain and mempool admission; rejection retains them for retry. Admission does not confirm delivery to peers or inclusion in a block."};
    RegisterBoundOrchard(completion,rpc_context_wallet_orchard_finishspend);

    const RpcMethodMeta metadata{
        "wallet.orchard.getnewaddress","wallet",
        "Persist and return an external receiving address for an existing authenticated Orchard account.",
        {{"account","integer","Existing account number (0 through 2147483647).",true}},
        {"object","Address, account number and committed account revision."},
        "Requires an unlocked wallet, authenticated complete account catalog and complete current/reached account history. Unknown recovery inventory refuses. Does not create an account or report spend readiness."};
    RegisterBoundOrchard(metadata,rpc_context_wallet_orchard_getnewaddress);
    const RpcMethodMeta viewing{
        "wallet.orchard.exportviewingkey","wallet",
        "Return the full viewing key of an existing Orchard account as text, for an auditor or accountant.",
        {{"account","integer","Existing account number (0 through 2147483647).",true},
         {"reveals_all_payments","boolean","Must be true: the caller accepts that the key shows every private payment of the account.",true}},
        {"object","viewing_key (text), dinero_viewing_key (text, for the payments from the start of the Dinero pool on, once that height is set), account, can_spend (always false)."},
        "Requires an unlocked wallet. Whoever holds the key sees every payment the account received and made, past and future; it cannot spend and cannot be revoked. Without reveals_all_payments: true the request refuses with error_code confirmation_required. An account the wallet does not have refuses with account_not_found. Writes nothing. There is no import of a viewing key in this release."};
    RegisterBoundOrchard(viewing,rpc_context_wallet_orchard_exportviewingkey);
    const RpcMethodMeta balance{
        "wallet.orchard.getbalance","wallet",
        "Read authenticated confirmed Orchard note amounts and durable reservations at an account checkpoint.",
        {{"account","integer","Existing account number (0 through 2147483647).",true}},
        {"object","Integer atomic-unit balances, account revision, checkpoint and captured source progress."},
        "Requires an unlocked wallet and complete authenticated complete account catalog. confirmed_una includes notes unspent at the reported checkpoint; reserved_confirmed_una counts those notes held by durable operations; unreserved_confirmed_una is their difference. A lagging checkpoint is not current balance. account_caught_up_to_captured_source refers only to this account and captured source, not lasting readiness or other accounts. Unreserved funds are not a spendability, fee, proof, mempool or relay guarantee. Errors return no balances. No pending incoming amount is inferred."};
    RegisterBoundOrchard(balance,rpc_context_wallet_orchard_getbalance);
    const RpcMethodMeta readiness{
        "wallet.orchard.getreadiness","wallet",
        "Observe the selected wallet's separate Orchard history and account scan progress.",
        {},{"object","Selected wallet identity, source and replay progress, durable account checkpoint and current readiness."},
        "Requires the selected wallet's binding but allows a read-only status while that wallet is still recovering. A ready=true observation means account 0 caught up to the captured source and chain height at this read, not that a future spend is authorized. Every spend rechecks its own current source and account revision. A Core-generated wallet reports its sealed birth height; imported phrases remain restored_or_unproven and must not inherit a new birthday."};
    RegisterBoundOrchard(readiness,rpc_context_wallet_orchard_getreadiness);
    const RpcMethodMeta history{
        "wallet.orchard.listreceived","wallet",
        "Read a revision-bound page of authenticated selected-chain Orchard receipts, including spent notes and internal change.",
        {{"account","integer","Existing account number.",true},
         {"offset","integer","Zero-based receipt offset; defaults to zero.",false},
         {"limit","integer","Page size from1 through1000; defaults to100.",false},
         {"expected_revision","integer","Required for nonzero offset; stale revisions refuse.",false}},
        {"object","Receipt page, explicit next offset, total count, account revision and captured checkpoints."},
        "Requires an unlocked bound wallet and whole authenticated catalog restoration. Old snapshots without complete receipt history return history_incomplete; no unspent-only fallback is reported as history. Each row contains the exact txid/action, scope, amount_una, recipient_hex, memo_hex, height and block_hash. Internal change is explicitly scoped. A receipt does not establish an external sender, current unspentness, spendability or broadcast status. Completeness is through the account checkpoint, not a lagging source tip. Continue with next_offset and the same account_revision as expected_revision, or restart pagination after stale_account_revision. No writes or fee/label inference."};
    RegisterBoundOrchard(history,rpc_context_wallet_orchard_listreceived);
    const RpcMethodMeta account_list{
        "wallet.orchard.listaccounts","wallet",
        "List all authenticated catalog-owned Orchard accounts and their observed checkpoints.",
        {},
        {"object","Accounts with revisions/checkpoints and one captured source position."},
        "Requires an unlocked bound wallet and the same complete authenticated catalog restoration used by account reads. Missing, corrupt or incomplete catalog state refuses without an accounts prefix. No account is created or inferred from a default number. An empty list is only an authenticated catalog observation, not authorization to regenerate historical owners or a spend-readiness certificate."};
    RegisterBoundOrchard(account_list,rpc_context_wallet_orchard_listaccounts);
    const RpcMethodMeta operations{
        "wallet.orchard.listoperations","wallet",
        "List authenticated durable pending Orchard operations for an existing account.",
        {{"account","integer","Existing account number (0 through 2147483647).",true}},
        {"object","Account revision, captured progress and operation IDs with durable states."},
        "Requires an unlocked wallet and complete authenticated complete account catalog. Reserved and signed describe stored wallet states. Signed entries include their transaction ID. chain_observation is null when no outcome is recorded, otherwise it identifies the confirmed or conflicting transaction and block at the reported account checkpoint. Compare account and captured source progress before interpreting it as current. An operation that holds a saved plan reports saved_plan_version (1: the original construction, 2: the current one, 0: not recognised); unsigned_version_1_plans counts the reserved operations still at version 1. Does not return signed bytes or change reservations."};
    RegisterBoundOrchard(operations,rpc_context_wallet_orchard_listoperations);
    const RpcMethodMeta creation{
        "wallet.orchard.createaccount","wallet",
        "Create a new catalog-owned Orchard account and return its first receiving address.",
        {{"account","integer","Previously unused account number (0 through 2147483647).",true}},
        {"object","Address, account number, committed account revision and synchronization requirement."},
        "Requires an unlocked generated or explicitly preactivation-enrolled wallet with authenticated complete account ownership and an available checked source. Uncertified recovery or legacy unknown inventory refuses. The account must synchronize before spending."};
    RegisterBoundOrchard(creation,rpc_context_wallet_orchard_createaccount);

}
