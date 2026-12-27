#pragma once
#include "consensus/orchard_authorization.h"
#include "orchard_wallet.h"
#include "orchard_wallet_storage.h"
#include <map>
#include <optional>
namespace dinero::wallet {
// Wallet-local pending operations, NOT consensus or mempool admission. The host
// must select owned/unspent inputs under its wallet/chain locks. Every returned
// replacement must be staged in the same SQLite transaction as ordinary wallet
// reservations and published only after commit. Never broadcast before the
// Ready state is durable. Restored Ready bytes require fresh node admission.
class OrchardOperationQueue {
public:
  enum class Phase : uint8_t { Reserved = 0, Ready = 1 };
  // Complete server-selected shield request, authenticated with its operation.
  // Old operations have no details; absence never authorizes reconstruction.
  struct ShieldPayment {
    uint64_t amount_una;
    std::string address; // Canonical address for the operation's network.
    std::array<uint8_t, 512> memo{};
  };
  struct ShieldRequest {
    std::vector<ShieldPayment> payments;
    std::vector<orchard::TransparentOutput> outputs;
    uint64_t fee_una;
  };
  // Same recipient/output representation; a distinct field and request
  // commitment domain distinguish pure Orchard spends from shielding.
  using SpendRequest = ShieldRequest;
  struct Entry {
    Phase phase;
    orchard::Hash message;
    std::vector<orchard::ResolvedInput> inputs;
    std::vector<orchard::Hash> nullifiers; // All action NFs, including padding.
    std::vector<uint8_t> transaction; // Empty until Ready, frozen thereafter.
    // Absent on legacy/component intents. Only the account host binds a
    // canonical request before reservation; never inferred from its ID.
    std::optional<orchard::Hash> request_commitment{};
    std::optional<ShieldRequest> shield_request{};
    // Assigned once by the Ready owner and authenticated in this snapshot.
    // Absence on older formats never authorizes recreating missing history.
    std::optional<uint64_t> shield_ready_time{};
    std::optional<SpendRequest> spend_request{};
    // Exact original randomized plan. Shared immutable owner wipes its buffer
    // on final release; snapshot encryption remains the persistence boundary.
    std::shared_ptr<const orchard::WalletStateBytes> recovery{};
  };
  static constexpr size_t kMaxPending = 128;
  // Which construction the entry's saved plan replays: 1 is the original one,
  // which only the locally patched Orchard library can rebuild; 2 is the
  // current one. No value when the entry holds no saved plan; 0 for a plan
  // this build does not recognise. Reads the plan's first bytes only.
  [[nodiscard]] static std::optional<unsigned> SavedPlanVersion(const Entry &) noexcept;
  // Tests only. No build can make a version-1 plan any more, so a test that
  // needs a wallet holding one asks for current plans to be reported as
  // version 1 while it runs. It is present in release builds on purpose:
  // this file is compiled once into a library that the node and the tests
  // both link, so leaving it out would mean building that library twice. It
  // is off unless a test turns it on, and nothing outside tests calls it.
  static void ReportCurrentPlansAsVersion1ForTest(bool) noexcept;
  [[nodiscard]] static OrchardOperationQueue Empty(orchard::SigningDomain);
  [[nodiscard]] OrchardOperationQueue
  Reserve(const orchard::Hash &operation_id,
          const orchard::WalletProvingIntent &) const;
  [[nodiscard]] OrchardOperationQueue
  SetReady(const orchard::Hash &operation_id,
           const consensus::VerifiedOrchardAuthorizations &) const;
  // Safe only before a signed transaction is exposed. Ready entries cannot
  // be cancelled or overwritten through this API. Confirmation/conflict
  // archival and reorg reconciliation must be supplied by the wallet host.
  [[nodiscard]] OrchardOperationQueue
  CancelReserved(const orchard::Hash &) const;
  // Remove a signed spend (never a shield). The entry cannot know whether its
  // transaction left the node: the wallet host must have established that it
  // did not, that it is not in the mempool, and that the chain has not seen it.
  [[nodiscard]] OrchardOperationQueue
  CancelUnsentSpend(const orchard::Hash &) const;
  // Remove a deposit, whatever its phase. The wallet host must have established
  // that one of its public coins does not exist any more and will not return.
  [[nodiscard]] OrchardOperationQueue
  ReleaseLostDeposit(const orchard::Hash &) const;
  // Whether the entry's transaction, saved or signed, has the format that
  // blocks stop accepting when the Dinero pool starts.
  [[nodiscard]] static bool IsOldFormat(const Entry &);
  // Remove one operation of that format, whatever its phase. The wallet host
  // must have established that no block of this chain has it or can take it.
  [[nodiscard]] OrchardOperationQueue
  ReleaseOldFormat(const orchard::Hash &) const;
  const std::map<orchard::Hash, Entry> &Entries() const noexcept {
    return entries_;
  }
  [[nodiscard]] orchard::WalletStateBytes Encode() const;
  [[nodiscard]] static OrchardOperationQueue
  Restore(const orchard::WalletStateBytes &, orchard::SigningDomain);
  // Number of Orchard proof verifications Restore has actually run in this
  // process (cache misses). Tests use it to prove a repeated Restore of the
  // same entry does not verify its proof again.
  [[nodiscard]] static uint64_t ProofVerificationsRun() noexcept;
  // The same for all other checks of an entry: how many Restore has run.
  [[nodiscard]] static uint64_t EntryChecksRun() noexcept;

private:
  friend class OrchardAccountState;
  friend class OrchardOperationArchive;
  [[nodiscard]] OrchardOperationQueue ReserveRequest(const orchard::Hash &,
      const orchard::WalletProvingIntent &, const orchard::Hash &) const;
  [[nodiscard]] OrchardOperationQueue ReserveSpendRequest(const orchard::Hash &,
      const orchard::WalletProvingIntent &, const orchard::Hash &,
      const SpendRequest &, std::shared_ptr<const orchard::WalletStateBytes> = {}) const;
  [[nodiscard]] OrchardOperationQueue ReserveShieldRequest(const orchard::Hash &,
      const orchard::WalletProvingIntent &, const orchard::Hash &,
      const ShieldRequest &, std::shared_ptr<const orchard::WalletStateBytes> = {}) const;
  [[nodiscard]] OrchardOperationQueue SetShieldReady(const orchard::Hash &,
      const consensus::VerifiedOrchardAuthorizations &, uint64_t) const;
  explicit OrchardOperationQueue(orchard::SigningDomain domain)
      : domain_(domain) {}
  void CheckEntry(const Entry &, bool verify_proof) const;
  void CheckUniqueReservations() const;
  // Singleton archive continuity: an unfinished intent may become Ready once;
  // completed bytes never change or regress to Reserved.
  bool ContinuesArchived(const OrchardOperationQueue &) const;
  orchard::SigningDomain domain_;
  std::map<orchard::Hash, Entry> entries_;
};
} // namespace dinero::wallet
