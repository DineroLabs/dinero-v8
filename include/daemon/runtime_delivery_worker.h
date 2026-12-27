#pragma once
#include "daemon/runtime_outbox_cursor.h"
#include "wallet/runtime_recovery_limits.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace dinero {
class ChainstateService;
class WalletService;
namespace vault {class VaultService;}

// Replays durable source work; wakeups contain no event or acknowledgment.
// Wallet/readmission and attached-vault tip reconciliation share this owner,
// started by DaemonApp after core recovery. Its mailbox adapters participate in
// the daemon provider; worker progress is never all-consumer readiness.
class RuntimeDeliveryWorker final {
    struct WakeState;
public:
    enum class WalletOutcome { Deferred, ResourceLimited, ExplicitlyAbsent, NoActiveWallet, NoLog,
        AdvancedPending, // Durable bounded progress; captured wallet prefix remains incomplete.
        AppliedPrefix,
        AppliedOrchardPrefix, // No transparent/index receipt or mixed readiness.
        AppliedImportedMixedPrefix }; // Captured BOTH-store/catalog prefix ONLY.
    enum class VaultOutcome { Deferred, NoAttachedRuntime, ObservedTip, UnchangedSinceObservation };
    struct Report {
        uint64_t slices = 0;
        bool running = false;
        bool source_deferred = true;
        WalletOutcome wallet = WalletOutcome::Deferred;
        // Process-local diagnostic: actual canonical wallet recovery calls.
        // Repeated resource-limited wakes must leave this count unchanged.
        uint64_t wallet_recovery_attempts = 0;
        std::optional<RuntimeOutboxCursor> wallet_head;
        std::optional<RuntimeOutboxCursor> reorg_head;
        RuntimeOutboxCursor after_intent;
        size_t intents = 0, admission_attempts = 0, present_after_attempt = 0;
        // Only checked EOF of this pass at reorg_head. Not a durable cursor,
        // admission guarantee, all-consumer acknowledgment or readiness.
        bool reorg_eof = false;
        // Time spent on retained plans since the start of the worker.
        std::chrono::steady_clock::duration reorg_work{};
        // Attached authenticated vault's known tracked state only. NoAttached
        // is an instantaneous runtime observation, not configured absence.
        // Unchanged is a process-local cache hint, never fresh authentication.
        VaultOutcome vault=VaultOutcome::Deferred;
        uint64_t vault_height=0,vault_revision=0;
        std::array<uint8_t,32> vault_tip{};
    };
    struct Limits {
        size_t intents_per_slice = 32;
        std::chrono::milliseconds retry_interval{1000};
        size_t legacy_material_limit_bytes = kWalletRecoveryMaterialLimitBytes;
        size_t orchard_events_per_pass = 8192;
        // A retained plan is read again on every pass until the chain is this
        // far above the blocks it undid. By then every payment that can wait
        // again has been accepted: coinbases are mature, heights are reached.
        uint32_t settled_after_blocks = 100;
    };
    explicit RuntimeDeliveryWorker(std::shared_ptr<ChainstateService>,
                                   std::shared_ptr<WalletService>);
    RuntimeDeliveryWorker(std::shared_ptr<ChainstateService>,
                          std::shared_ptr<WalletService>, Limits);
    ~RuntimeDeliveryWorker();
    RuntimeDeliveryWorker(const RuntimeDeliveryWorker&)=delete;
    RuntimeDeliveryWorker& operator=(const RuntimeDeliveryWorker&)=delete;
    // A handoff owns only this mailbox, never the worker/thread or chain source.
    // Releasing it under selected ownership cannot join a worker. After Stop or
    // destruction requests are ignored; startup always scans durable work again.
    class WakeHandle final {
    public:
        void RequestReplay() const noexcept;
        [[nodiscard]] bool Running() const noexcept;
    private:
        friend class RuntimeDeliveryWorker;
        explicit WakeHandle(std::shared_ptr<WakeState> state):state_(std::move(state)) {}
        std::shared_ptr<WakeState> state_;
    };
    [[nodiscard]] WakeHandle CaptureWakeHandle() const noexcept { return WakeHandle(state_); }
    // Start always schedules a scan from the beginning, including after Stop.
    // Call lifecycle methods outside wallet, chain and runtime ownership.
    void Start();
    // Signal cancellation before the daemon acquires selected ownership to
    // detach notifications. Stop() still owns and joins the thread afterward.
    void RequestStop();
    void Stop();
    // Suitable for a preallocated post-commit handoff. No source read or work
    // runs here; repeated requests coalesce and never acknowledge delivery.
    void RequestReplay() noexcept;
    [[nodiscard]] Report Snapshot() const;
private:
    enum class Stage { Idle, WalletPreflight, WalletMixed, WalletOrchard,
        WalletRecovery, RetiredNotes, Vault, Reorg };
    friend struct RuntimeDeliveryWorkerCreationTestAccess;
    void Run() noexcept;
    bool Stopping() const;
    struct VaultObservationCache {
        std::weak_ptr<vault::VaultService> service;
        uint64_t height=0,revision=0;
        std::array<uint8_t,32> tip{};
    };
    void ObserveVault(Report&,VaultObservationCache&) const;
    // Whether the opened wallet has private accounts from another copy of the
    // chain. The answer cannot change while it stays open, so it is asked once.
    struct OtherRecordCheck {
        std::optional<uint64_t> done_session;
        std::chrono::steady_clock::time_point next{};
    };
    void RecoverWallet(Report&,std::optional<uint64_t>& resource_blocked_session,
        uint64_t& recovery_attempts,OtherRecordCheck&) const;
    void RestoreRetiredLegacyPendingNotes() const;
    // `lost`: the transactions of undone blocks that no block can take any more.
    bool ReconcileSlice(Report&,RuntimeOutboxCursor& settled,std::set<std::string>& lost) const;
    // What the last search for finished public payments was made with.
    struct FinishedPayments {
        uint64_t session=0;
        std::string rows;
        size_t lost=0;
    };
    void ReleaseFinishedPayments(const std::set<std::string>& lost,FinishedPayments&) const;
    void SignalStop() noexcept;
    std::shared_ptr<ChainstateService> source_;
    // Null is an explicit absence supplied by the composition owner.
    std::shared_ptr<WalletService> wallet_;
    const Limits limits_;
    std::mutex lifecycle_;
    struct WakeState {
        mutable std::mutex mutex;
        std::condition_variable wake;
        bool stopping = true, requested = false;
        Report report;
    };
    const std::shared_ptr<WakeState> state_=std::make_shared<WakeState>();
    mutable std::atomic<Stage> stage_{Stage::Idle};
    std::thread thread_;
};
} // namespace dinero
