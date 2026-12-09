# Initial identity and PQ master ownership

Genuine creation and mnemonic recovery now enter distinct wallet initialization paths. `GenerateBip39Identity` generates the mnemonic and seed inside a move-only ticket with no recovery-input constructor. The create RPC performs its cryptographic preflight from this ticket and consumes it when creating the database. Raw-seed `create` generates its identity internally. `createFromBip39` always means recovery, including explicit checksum bypass.

Creation generates its random PQ master once. A domain-separated key derived from the initial 64-byte seed seals a `DNI01` envelope containing the generated/recovered distinction and the existing persistent wallet delivery identity. Only generated identities carry the random PQ master. Recovery carries no historical master and never infers its absence from an empty database or separate P2MR store. The envelope and first seed row commit in the same checked FULL transaction before registry publication. Initial insertion refuses an existing seed, existing owner setting, or caller transaction. The persistent delivery identity is established separately before that transaction; a failed create is not a published wallet.

The first unlock may create the existing passphrase wrapper from the already sealed, identity-bound PQ master. It performs no PQ random generation. Missing passphrase wrappers can therefore recover the same initial master, not a replacement. Recovery, legacy wallets with no master material, or missing/damaged/mismatched initial envelopes cannot authorize generation. Existing passphrase-wrapped masters remain supported. Recovery from a mnemonic alone still cannot reconstruct a historical random PQ master; that requires the original key material or wallet backup.

New encrypted creation uses the existing checked `encryptWallet` transition for the already stored initial seed. The earlier metadata-only RPC path did not update the active encryption policy and failed at its subsequent unlock. Existing-target create replacement remains outside this change.

## Limits and next work

This implements the initialization owner consumed by the actual unlock path. At introduction, general unlock still published before seed/view/PQ validation. The subsequent [staged unlock change](wallet-staged-unlock-2026-09-27.md) stages these known owners before commit and publication, and rejects present corrupt or mismatched records. Complete key/script/account inventory remains open. A recovered HD wallet may unlock with PQ unavailable. This is not PQ or whole-wallet readiness. Existing password-change/decryption guards remain. Complete authenticated inventory, checks of existing wrappers against every durable owner, whole-create/restore atomicity, backup rollback, multiple processes, whole-node, crash/power-loss and release qualification remain open. Mainnet activation remains unset.

The creation ticket is an internal C++ ownership boundary, not a network credential. The sealed initial record is not an authenticated complete account/script catalog. It must not be used as permission to recreate accounts or reset delivery cursors. Seed replacement through other legacy APIs remains outside this change; a record bound to a different seed cannot be opened.

## Qualification contract

Four new enabled component tests exercise generated-master preservation across passphrase-wrapper loss; recovery without historical-master generation; consumed generation and malformed/cross-wallet binding; and initial seed/record rollback on required SQL and commit failures. Existing restore preservation and encryption suites remain required. Linux runs verify exact test inventories and completion markers. Qualification results are recorded separately; no pass claim is made from registration or compilation alone.

## Local qualification, 2026-09-27

Fresh Orchard-enabled and disabled configurations built the full daemon and declared wallet targets. Each executed 19 selected CTests successfully, including all four new ownership cases and the existing restore/encryption regressions. All 69 project C++ translation units selected by the actual component link map were freshly compiled with ASan/UBSan after the final C++ edit; 1,287 source/header hashes remained stable and 13 cases passed. Copied-source controls restoring unlock-time random generation, omitting the delivery-identity binding, and classifying recovery as generation each failed the intended named assertion without a fixture exception or sanitizer diagnosis. The restored implementation passed all four new cases. No initial original-source RED claim is made.

The discovery map uses normal project archives to select the graph; instrumented/control maps contain no project C++ archive members. External libraries, Rust, C and PQClean remain uninstrumented, macOS LSan is disabled, and the full ARM RocksDB gate remains open. The daemon, disabled binary and separate lease suite are outside this 69-file sanitizer graph. These are actual RPC-component/SQLite tests, not JSON transport or whole-node release qualification. Current-source Linux qualification is pending. Private evidence retains the initial compile error and encrypted-create failure as well as the completed results.

## Update 2026-12-08: a restored wallet gets a master of its own

A restored wallet used to have no PQ master at all, so it could not issue, see or spend P2MR addresses even though their keys are derived from the phrase (`DerivePQSeed` over m/88'/1448'/account'/change/index). The master only seals those derived seeds at rest. The rule above still holds: a restore never recovers or invents the historical master, and a replacement master is never created.

What changed: a restored wallet with nothing sealed under any master gets one new master, issued once.

- It is stored in its own setting, `wallet_recovered_pq_master_v1`: `"DNRP01"` + delivery identity (64 hex) + master (32 bytes), sealed with a key derived from the seed (domain `Dinero WalletManager recovered PQ owner v1`), and bound to the wallet's delivery identity like the initial owner.
- The initial-owner envelope is not touched. It still records "recovered", so Orchard provenance and every check that treats an initial master as evidence of generation (`InitialPqMasterPresentInTransaction`) are unchanged.
- Downgrade: older releases read only the envelope and the passphrase wrapper.
  - An encrypted restored wallet has its master wrapped as soon as it is encrypted (see below). An older 8.2.x release then has the master through the wrapper, and P2MR keeps working there.
  - An unencrypted restored wallet that has P2MR keys cannot have them authenticated by an older release. There, unlock and v3 enrollment/pool extension fail with "Recovery PQ master unavailable" until the wallet is opened by this release or later again.
  - Going back to an older release is therefore not supported once a restored wallet has used P2MR.
- Opening a wallet writes nothing. Issuance runs in its own transaction (`ensureRecoveredPqMaster`) at these points: `wallet.restore`, right after it opens the new wallet and before any encryption, which is where a restore gets its master; and, for an unencrypted wallet restored by an older release, when P2MR keys are first needed (loading the P2MR master key, issuing a native pool address). For an encrypted wallet it runs inside the unlock transaction. Once a wallet has a master, or is refused for a reason that lasts while it is open (a passphrase wrapper, keys in the store), it is not asked again until the wallet is reopened. It uses a plain `INSERT`, so a second issuance fails instead of replacing the first. It issues only if all of the following hold:
  - the initial owner exists and carries no master;
  - no recovered master and no `v7_pq_master_key_encrypted` wrapper exist;
  - the P2MR store holds no keys for the wallet.
  Otherwise it issues nothing and logs why. A store that is a link (even a dangling one) counts as present. A wallet whose store holds keys sealed under a master that is gone still fails to unlock, as before.
- When a restored wallet is encrypted, its recovered master is wrapped with the new passphrase in the same transaction, if the initial owner authenticates and carries no master. A generated master is still wrapped at its first authenticated unlock. As a consequence, `wallet.decrypt` is refused for a restored wallet that has a master, as it already was for generated wallets after their first unlock ("P2MR master key requires encrypted wallet policy").
- Readers of the master (unlock, `GetV7PqMasterKey`, the PQ inventory checks) take it from either owner. The first unlock of an encrypted wallet wraps it with the passphrase, as it does a generated master.
- `wallet.restore` registers P2MR addresses (account 0, external, leaf 0) from index 0 before its rescan, and after each rescan widens the range until the 20 addresses past the highest one with history are all unused, as Taproot's gap limit does. Each widening is another full rescan; its step doubles (20, 40, 80, ...), at most 10 times. If more are still in use the restore is reported incomplete with the index it reached, and a later full rescan continues from there. A coin more than 20 unused addresses past the last used one is not found, as with Taproot. The native v3 route pools its addresses through its own pool once the wallet has a master, not through this range. Coins at other account, change or leaf values are found once those addresses are issued again and the chain rescanned.

P2MR keys imported with `wallet.importp2mrseed` are not derived from the phrase and still need the wallet backup.

Qualification: `P2MRRestoreFromPhrase` (regtest, unencrypted and encrypted; upgrade of a wallet restored without a master; refusal when the store holds keys under another master; BIP39 passphrase; coin beyond the look-ahead) and the updated `InitialOwnerRecoveryNeverGeneratesHistoricalPq`.
