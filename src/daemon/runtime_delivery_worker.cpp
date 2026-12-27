#include "daemon/runtime_delivery_worker.h"
#include "daemon/runtime_replay_cancellation.h"
#include "daemon/runtime_reorg_readmission.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/services/wallet_service.h"
#include "storage/chain_db.h"
#include "vault/vault_runtime.h"
#include "consensus/chainparams.h"
#include "consensus/orchard_profile.h"
#include "wallet/shielded_wallet_ops.h"
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
#include "wallet/runtime_wallet_recovery.h"
#endif
#include <limits>
#include <algorithm>
#include <stdexcept>
#include <iostream>
#include <utility>

namespace dinero {
RuntimeDeliveryWorker::RuntimeDeliveryWorker(std::shared_ptr<ChainstateService> source,
        std::shared_ptr<WalletService> wallet)
    : RuntimeDeliveryWorker(std::move(source),std::move(wallet),Limits{}) {}
RuntimeDeliveryWorker::RuntimeDeliveryWorker(std::shared_ptr<ChainstateService> source,
        std::shared_ptr<WalletService> wallet,Limits limits)
    : source_(std::move(source)),wallet_(std::move(wallet)),limits_(limits) {
    if (!source_ || !limits_.intents_per_slice || limits_.intents_per_slice>1024 ||
        limits_.retry_interval<std::chrono::milliseconds(1) ||
        limits_.retry_interval>std::chrono::minutes(1) ||
        !limits_.legacy_material_limit_bytes || !limits_.orchard_events_per_pass || !limits_.settled_after_blocks ||
        limits_.legacy_material_limit_bytes>kWalletRecoveryMaterialLimitBytes)
        throw std::invalid_argument("Invalid runtime delivery worker owner or limits");
}
RuntimeDeliveryWorker::~RuntimeDeliveryWorker() { Stop(); }
void RuntimeDeliveryWorker::Start() {
    std::lock_guard lifecycle(lifecycle_);
    if (thread_.joinable()) throw std::logic_error("Runtime delivery worker already started");
    {
        std::lock_guard lock(state_->mutex);
        state_->stopping=false;state_->requested=true;state_->report=Report{};state_->report.running=true;
    }
    try { thread_=std::thread([this]{Run();}); }
    catch (...) {
        std::lock_guard lock(state_->mutex);state_->stopping=true;state_->requested=false;state_->report.running=false;throw;
    }
}
void RuntimeDeliveryWorker::SignalStop() noexcept {
    {std::lock_guard lock(state_->mutex);state_->stopping=true;state_->requested=false;}
    state_->wake.notify_one();
}
void RuntimeDeliveryWorker::RequestStop() {
    std::lock_guard lifecycle(lifecycle_);
    SignalStop();
}
void RuntimeDeliveryWorker::Stop() {
    std::lock_guard lifecycle(lifecycle_);
    SignalStop();
    // No consumer mutex or selected/wallet owner is held while joining.
    if (thread_.joinable()) {
        static constexpr const char* stages[] = {"idle", "wallet_preflight", "wallet_mixed",
            "wallet_orchard", "wallet_recovery", "retired_notes", "vault", "reorg"};
        std::cerr << "[RuntimeDeliveryWorker] joining at stage "
                  << stages[static_cast<size_t>(stage_.load())] << '\n';
        thread_.join();
        std::cerr << "[RuntimeDeliveryWorker] joined" << std::endl;
    }
    std::lock_guard lock(state_->mutex);state_->report.running=false;
}
void RuntimeDeliveryWorker::RequestReplay() noexcept { CaptureWakeHandle().RequestReplay(); }
void RuntimeDeliveryWorker::WakeHandle::RequestReplay() const noexcept {
    {std::lock_guard lock(state_->mutex);if(state_->stopping)return;state_->requested=true;}
    state_->wake.notify_one();
}
bool RuntimeDeliveryWorker::WakeHandle::Running() const noexcept {
    std::lock_guard lock(state_->mutex);return state_->report.running && !state_->stopping;
}
RuntimeDeliveryWorker::Report RuntimeDeliveryWorker::Snapshot() const {
    std::lock_guard lock(state_->mutex);return state_->report;
}
bool RuntimeDeliveryWorker::Stopping() const {
    std::lock_guard lock(state_->mutex);return state_->stopping;
}
void RuntimeDeliveryWorker::ObserveVault(Report& report,VaultObservationCache& last) const {
    report.vault=VaultOutcome::Deferred;report.vault_tip={};report.vault_height=report.vault_revision=0;
    try {
        const auto service=vault::GetVaultRuntimeService();
        if(!service) {last={};report.vault=VaultOutcome::NoAttachedRuntime;return;}
        if(!service->hasWalletStateOwner()) {last={};return;}
        uint64_t height;std::array<uint8_t,32> hash{};
        {
            const auto lifetime=ChainstateService::AcquireWalletIndexUse(source_);
            const auto selected=source_->AcquireBlockIngressActivationLock();
            const auto* db=source_->GetChainDB();if(!db)throw std::runtime_error("vault worker source unavailable");
            const auto tip=db->getTip();if(!tip.ok() || tip->height<0 || uint64_t(tip->height)>UINT32_MAX)
                throw std::runtime_error("vault worker tip unavailable");
            const auto canonical=source_->getCanonicalBlockHash(static_cast<uint32_t>(tip->height));
            if(!canonical.ok() || *canonical!=tip->hash)throw std::runtime_error("vault worker tip incoherent");
            height=static_cast<uint64_t>(tip->height);std::copy(canonical->begin(),canonical->end(),hash.begin());
        }
        // Never acquire the vault/wallet/seed/SQLite owner under selected
        // ownership. tipChanged independently binds its actual captured tip.
        if(last.service.lock()==service && last.height==height && last.tip==hash &&
           last.revision==service->currentRevision()) {
            report.vault=VaultOutcome::UnchangedSinceObservation;
        } else {
            const auto applied=service->tipChanged(height);
            if(!std::any_of(applied.block_hash.begin(),applied.block_hash.end(),[](uint8_t v){return v!=0;}))
                throw std::runtime_error("vault worker observation identity absent");
            last={service,applied.height,applied.revision,applied.block_hash};
            report.vault=VaultOutcome::ObservedTip;
        }
        report.vault_height=last.height;report.vault_revision=last.revision;report.vault_tip=last.tip;
    } catch(...) {last={};/* Existing durable state remains owned; retry later. */}
}
void RuntimeDeliveryWorker::RecoverWallet(Report& report,
        std::optional<uint64_t>& resource_blocked_session,uint64_t& recovery_attempts,
        OtherRecordCheck& other_record) const {
    report.wallet=WalletOutcome::Deferred;report.wallet_head.reset();
    report.wallet_recovery_attempts=recovery_attempts;
    if (!wallet_) {report.wallet=WalletOutcome::ExplicitlyAbsent;return;}
    // This worker returns every retry interval. If another reader holds the
    // retained account replay when a block has arrived, wait for the next
    // pass instead of rebuilding the replay from the origin (minutes on a
    // long chain, with every wallet read refused meanwhile).
    const ChainstateService::PreferReplayRetryScope prefer_retry;
    // A stop request cancels long chain-length replays on this thread, so Stop
    // can join promptly; the cancelled attempt fails before any projection and
    // its committed per-store prefixes stay retryable.
    const RuntimeReplayCancellationScope cancellation([state=state_] {
        std::lock_guard lock(state->mutex);return state->stopping;
    });
    try {
        auto recovery_owner=wallet_->AcquireCreationReader();
        auto use=WalletService::AcquireWalletUse(wallet_);
        uint64_t session;
        {
            auto lease=use->Wallet().AcquireDatabaseLease();
            if (!use->Wallet().hasActiveWallet()) {report.wallet=WalletOutcome::NoActiveWallet;return;}
            session=lease->Session();
        }
        // The bounded recovery material is deterministic for this wallet
        // session. Periodic wakes must not replay its entire origin again.
        if(resource_blocked_session==session){report.wallet=WalletOutcome::ResourceLimited;return;}
        resource_blocked_session.reset();
        auto index=ChainstateService::AcquireWalletIndexUse(source_);
        const bool full_archive_v3=index->Index().IsFullArchiveV3MetadataOnly();
        if(full_archive_v3) {
            WalletManager::LegacyTransparentState state;
            {
                auto lease=use->Wallet().AcquireDatabaseLease();
                if(lease->Session()!=session)return;
                // Either typed class (#939): a native wallet is Absent in the
                // legacy column even after it completes.
                state=lease->TypedTransparentState();
            }
            // Absent/pending v3 recovery needs the encrypted seed. Defer before
            // origin capture so periodic wakes cannot replay the full chain
            // while a selected wallet is locked. Complete wallets can keep
            // receiving incremental delivery without an unlock.
            if(state!=WalletManager::LegacyTransparentState::Complete &&
               use->Wallet().isWalletLocked())return;
            // A legacy wallet chainstate refused at this exact tip stays
            // refused until the tip moves; periodic wakes must not replay its
            // whole origin again. Explicit recovery calls still re-check. The
            // unlocked tip read can only be one block stale, which costs one
            // extra skip or one extra replay, never a wrong answer.
            if(state==WalletManager::LegacyTransparentState::Pending)
                if(const auto refused=use->Wallet().LegacyReconcileRefusalFor(session);
                   refused && source_->getBestBlockHash()==refused->tip_hash)return;
        }
        const auto refused=[&](Status status){
            // Whatever it was refused for: the public coins of such a wallet
            // can be refused first, before a private account is read at all.
            if(other_record.done_session!=session && std::chrono::steady_clock::now()>=other_record.next) {
                try {
                    if(const auto read_again=source_->rescanOtherRecordOrchardAccounts(use->Wallet(),session)) {
                        other_record.done_session=session;
                        if(*read_again)report.wallet=WalletOutcome::AdvancedPending;
                    }
                } catch(const RuntimeReplayCancelled&) {
                    throw;
                } catch(const std::exception& e) {
                    // It can take minutes: not with every pass.
                    other_record.next=std::chrono::steady_clock::now()+std::chrono::minutes(10);
                    std::cerr << "[RuntimeDeliveryWorker] Reading private accounts again failed: " << e.what() << "\n";
                }
            }
            if(status!=Status::ResourceLimit)return;
            resource_blocked_session=session;report.wallet=WalletOutcome::ResourceLimited;
            std::cerr << "[RuntimeDeliveryWorker] Wallet recovery material limit reached; automatic recovery paused for this wallet session\n";
        };
        if(recovery_attempts!=std::numeric_limits<uint64_t>::max())++recovery_attempts;
        report.wallet_recovery_attempts=recovery_attempts;
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
        // Full-archive v3 owns metadata only. Its transparent recovery must
        // bypass imported snapshot and Orchard-account recovery entirely.
        if(!full_archive_v3) {
            stage_.store(Stage::WalletMixed);
            const auto mixed=source_->resumeRuntimeImportedMixedRecovery(use->Wallet(),index->Index(),session,
                limits_.legacy_material_limit_bytes);
            if(!mixed.ok()){refused(mixed.status());return;}
            if(*mixed){report.wallet=WalletOutcome::AppliedImportedMixedPrefix;
                report.wallet_head=(*mixed)->observed_head;return;}
            // Explicit source-composition routing, NEVER a catch/fallback
            // after a mixed recovery failure. Imported failure stays deferred.
            stage_.store(Stage::WalletOrchard);
            const auto orchard=source_->resumeRuntimeImportedOrchardRecovery(use->Wallet(),index->Index(),session);
            if(!orchard.ok()){refused(orchard.status());return;}
            if(*orchard){
                report.wallet=WalletOutcome::AppliedOrchardPrefix;report.wallet_head=(*orchard)->observed_head;return;
            }
            const auto from_snapshot=source_->resumeRuntimeSnapshotOrchardDelivery(use->Wallet(),index->Index(),session);
            if(!from_snapshot.ok()){refused(from_snapshot.status());return;}
            if(*from_snapshot){
                report.wallet=WalletOutcome::AppliedOrchardPrefix;report.wallet_head=(*from_snapshot)->observed_head;return;
            }
        }
#endif
        bool advanced_partial=false;
        stage_.store(Stage::WalletRecovery);
        const auto recovered=full_archive_v3 ?
            source_->resumeRuntimeWalletRecoveryV3IfNeeded(use->Wallet(),index->Index(),session,
                limits_.legacy_material_limit_bytes,limits_.orchard_events_per_pass,&advanced_partial) :
            source_->resumeRuntimeWalletRecoveryIfNeeded(use->Wallet(),index->Index(),session,
                limits_.legacy_material_limit_bytes);
        if (!recovered.ok()){refused(recovered.status());return;}
        if (!*recovered) {
            report.wallet=advanced_partial?WalletOutcome::AdvancedPending:WalletOutcome::NoLog;
            return;
        }
#ifdef DINERO_HAS_ORCHARD_RUNTIME_READER
        report.wallet=WalletOutcome::AppliedPrefix;report.wallet_head=(*recovered)->observed_head;
#endif
    } catch (...) { /* Durable store prefixes remain retryable; never enroll here. */ }
}
void RuntimeDeliveryWorker::RestoreRetiredLegacyPendingNotes() const {
    if (!wallet_) return;
    uint32_t height;
    {
        const auto selected = source_->AcquireBlockIngressActivationLock();
        height = source_->getBlockHeight();
    }
    if (!consensus::OrchardActiveForHeight(Params(), height)) return;
    // A full-archive v3 index is a metadata-only owner source. Its wallet
    // recovery is transparent-only, including the locked/un-enrolled first
    // pass. The legacy shielded restore opens and writes a separate sidecar,
    // outside the v3 wallet receipt, so never run it for this source type.
    {
        auto index=ChainstateService::AcquireWalletIndexUse(source_);
        if (index->Index().IsFullArchiveV3MetadataOnly()) return;
    }
    // Read the committed tip before acquiring the wallet owner. The mempool's
    // block-connected update has evicted every retired legacy spend by now.
    auto use = WalletService::AcquireWalletUse(wallet_);
    if (!use->Wallet().hasActiveWallet()) return;
    std::string error;
    if (!wallet::shielded_ops::RestorePendingSpentAfterRetirement(use->Wallet(), &error))
        throw std::runtime_error(error.empty() ? "shielded retirement restore failed" : error);
}
void RuntimeDeliveryWorker::ReleaseFinishedPayments(const std::set<std::string>& lost,
        FinishedPayments& last) const {
    if (!wallet_) return;
    std::vector<uint256> dead;
    {
        auto use=WalletService::AcquireWalletUse(wallet_);auto& wallet=use->Wallet();
        auto lease=wallet.AcquireDatabaseLease();
        if (!wallet.hasActiveWallet() || wallet.isWalletLocked()) return;
        const auto session=lease->Session();
        // The wallet's rows can reach a block some passes after the block came.
        auto rows=lease->PublicRowsReceipt();
        if (rows.empty() ||
            (last.session==session && last.rows==rows && last.lost==lost.size())) return;
        // A failure is tried again after the next block, not with every pass.
        last={session,std::move(rows),lost.size()};
        // Deposits first: a payment can spend what one of them paid back.
        if (!lost.empty()) {
            lease.reset();
            try {
                const ChainstateService::PreferReplayRetryScope prefer_retry;
                const RuntimeReplayCancellationScope cancellation([this] {return Stopping();});
                auto index=ChainstateService::AcquireWalletIndexUse(source_);
                dead=source_->releaseLostDeposits(wallet,session,lost);
            } catch (const std::exception& e) {
                std::cerr << "[RuntimeDeliveryWorker] Lost deposits stay listed: " << e.what() << "\n";
            }
            lease=wallet.AcquireDatabaseLease();
            if (lease->Session()!=session || wallet.isWalletLocked()) return;
        }
        const auto seed=lease->CopyRecoverySeed(session);
        if (const auto finished=lease->ReleaseFinishedPayments(*seed,lost,&dead))
            std::cout << "[RuntimeDeliveryWorker] " << finished << " finished public payments dropped from the wallet's list\n";
    }
    // A coin that no longer exists does not take its payment out of the pool,
    // and there the payment would keep the other coins from being used.
    if (!dead.empty()) source_->dropPendingTransactions(dead);
}
bool RuntimeDeliveryWorker::ReconcileSlice(Report& report,RuntimeOutboxCursor& settled,
        std::set<std::string>& lost) const {
    report.source_deferred=true;
    for(size_t i=0;i<limits_.intents_per_slice;++i) {
        if (Stopping()) return false;
        const auto result=source_->readmitRuntimeReorg(report.after_intent,2048,64*1024*1024,limits_.settled_after_blocks);
        if (!result.ok() || !*result) return false;
        const auto& read=**result;
        if (report.reorg_head && *report.reorg_head!=read.observed_head) return false;
        report.reorg_head=read.observed_head;
        if (!read.intent) {
            report.source_deferred=false;report.reorg_eof=true;
            try {source_->reviewPendingOrchard();} catch(...) {} // Again after the next block.
            return false;
        }
        if (read.intent->sequence<=report.after_intent.sequence) return false;
        if (report.intents==std::numeric_limits<size_t>::max() ||
            read.entries.size()>std::numeric_limits<size_t>::max()-report.admission_attempts) return false;
        ++report.intents;report.admission_attempts+=read.entries.size();
        for(const auto& entry:read.entries) if(entry.present_after_attempt) ++report.present_after_attempt;
        if (read.blocks_above_plan>=limits_.settled_after_blocks) {
            for(const auto& reward:read.dropped_rewards) lost.insert(reward.GetHex());
            for(const auto& payment:read.lost_payments) lost.insert(payment.GetHex());
            if (!read.undecided && report.after_intent==settled) settled=*read.intent;
        }
        report.after_intent=*read.intent;
    }
    report.source_deferred=false;
    return true; // More retained plans may exist; continue without waiting for another callback.
}
void RuntimeDeliveryWorker::Run() noexcept {
    Report pass;VaultObservationCache vault_observation;bool continue_pass=false;uint64_t slices=0;
    std::optional<uint64_t> resource_blocked_session;
    uint64_t recovery_attempts=0;
    OtherRecordCheck other_record;
    RuntimeOutboxCursor settled; // Plans up to here need no other pass in this run.
    std::set<std::string> lost; // Of the blocks that settled plans undid.
    FinishedPayments finished;
    // A plan can hold thousands of blocks. The next pass waits 20 times as long
    // as the last one took, so they never take more than a small part of the time.
    // After a change of the chain it waits only as long: a payment may be able to return.
    using Clock=std::chrono::steady_clock;
    Clock::time_point reorg_ended{};Clock::duration reorg_pass{},reorg_took{},reorg_work{};
    bool postponed=false,changed=false;
    const auto reorg_due=[&]{return reorg_ended+(changed?1:20)*reorg_took;};
    try {
        for(;;) {
            bool restart=false;
            {
                std::unique_lock lock(state_->mutex);
                // A bounded v3 prefix just committed and more work is known.
                // Revisit it promptly while yielding between durable writes;
                // ordinary no-work and locked-wallet retries keep their normal interval.
                auto retry=pass.wallet==WalletOutcome::AdvancedPending?
                    std::min(limits_.retry_interval,std::chrono::milliseconds(10)):
                    limits_.retry_interval;
                if (postponed) retry=std::min(retry,std::max(std::chrono::milliseconds(0),
                    std::chrono::ceil<std::chrono::milliseconds>(reorg_due()-Clock::now())));
                if (!continue_pass) state_->wake.wait_for(lock,retry,[&]{return state_->stopping||state_->requested;});
                if (state_->stopping) break;
                changed|=state_->requested;
                restart=state_->requested||!continue_pass;state_->requested=false;
            }
            if (restart) {
                pass=Report{};pass.after_intent=settled;
                stage_.store(Stage::WalletPreflight);
                RecoverWallet(pass,resource_blocked_session,recovery_attempts,other_record);
                if (Stopping()) break;
                stage_.store(Stage::RetiredNotes);
                try { RestoreRetiredLegacyPendingNotes(); }
                catch (...) { /* Keep the durable note state for the next retry. */ }
                stage_.store(Stage::Vault);
                ObserveVault(pass,vault_observation);
                try { ReleaseFinishedPayments(lost,finished); }
                catch (const std::exception& e) {
                    std::cerr << "[RuntimeDeliveryWorker] Finished public payments stay listed: " << e.what() << "\n";
                }
            }
            stage_.store(Stage::Reorg);
            const auto began=Clock::now();
            postponed=!continue_pass && began<reorg_due();
            if (postponed) {
                try {source_->reviewPendingOrchard();} catch(...) {}
            } else {
                if (restart) changed=false;
                try {continue_pass=ReconcileSlice(pass,settled,lost);}
                catch (...) {pass.source_deferred=true;pass.reorg_eof=false;continue_pass=false;}
                const auto ended=Clock::now();reorg_pass+=ended-began;reorg_work+=ended-began;
                if (!continue_pass) {reorg_ended=ended;reorg_took=std::exchange(reorg_pass,{});}
                if (slices!=std::numeric_limits<uint64_t>::max())++slices;
            }
            pass.reorg_work=reorg_work;
            pass.slices=slices;pass.running=true;
            {std::lock_guard lock(state_->mutex);state_->report=pass;}
            stage_.store(Stage::Idle);
        }
    } catch (...) {
        std::lock_guard lock(state_->mutex);state_->report.source_deferred=true;state_->report.reorg_eof=false;
    }
    std::lock_guard lock(state_->mutex);state_->report.running=false;
}
} // namespace dinero
