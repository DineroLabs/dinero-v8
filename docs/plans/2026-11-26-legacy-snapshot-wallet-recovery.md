# Older snapshot wallet recovery for the next desktop release

## Incident and boundary

The Windows Juliett node was imported from the H52,287 pre-Orchard snapshot. It
later validated and backfilled the chain, but its wallet index remained a v2
snapshot index. A wallet created on that source could not adopt a complete
ownership history and showed zero despite 127 confirmed mining payouts. The
v8.2.6 `NativeWalletServable` guard now refuses another new wallet rather than
creating one with a misleading zero balance. An upgrade install retains the
old `%APPDATA%\Dinero` data, so installing a newer binary does not change this
source class.

The current v3 offline index upgrade is for an existing **full archive**. It
rejects imported snapshot state. `--reindex-chainstate` rebuilds ChainDB but
does not rebuild the v2 wallet index, so neither command alone is a recovery.
The full-v6 bundled snapshot authenticates network state, not a prior wallet's
keys or ownership history. Moving a funded wallet to a new snapshot without a
complete scan can hide its earlier money.

## What happens during an upgrade

Windows Setup reuses a registered installation containing Dinero or installs
under Program Files. Setup requests a normal exit and waits up to two minutes
for the installed desktop and node binaries to become available. If they
remain busy, Setup stops before replacing them. The user opens Dinero from
the Start menu or desktop under their usual Windows account. This separates
wallet discovery from the administrator account that ran Setup.

The desktop checks the current user's standard Dinero folder and the folder
remembered by previous desktop versions. It does not search other accounts,
removable drives or arbitrary backups. It checks for wallet files, key stores
and registry rows even when the wallet index is absent. Core inspects a
private copy of the registry with its SQLite journals under the directory
lock. A running node must identify the selected folder before Qt can use it.

| What Dinero finds | What happens automatically |
| --- | --- |
| A working current snapshot or full archive | Keep the working folder. Core can upgrade an eligible full archive index offline and verifies the rollback backup. |
| A READY chain database alongside a populated, unstamped shielded database and supported wallets | Verify and copy the wallets to a separate folder and synchronize from genesis. Preserve both original databases. |
| A new installation | Start in the standard folder. |
| An old snapshot with a verified empty wallet set | Create a separate current folder, leave the old one intact and remember the new location. |
| An old snapshot or missing index with supported wallets | Check available space, copy all recognized wallets into a separate full-history folder, verify the copy and synchronize from genesis. |
| An empty separate folder from an earlier upgrade | Open the recovered wallets and retain the empty folder. |
| Two sets containing wallets | Preserve the selected set and prepare the older wallets separately. The Wallet tab offers a switch after restart. Equal names and registry IDs stay separate. |
| An interrupted desktop copy | Resume the saved destination when its marker matches the original. Reuse a completed destination without copying again. |
| A missing selected folder, an unreadable registry, an unregistered wallet file or unsupported key material | Stop the affected recovery and identify the problem. An already selected working second set can remain available. |

A default upgrade needs no decision about snapshots, indexes or copying.
An encrypted wallet still needs the owner's unlock. A new full-history
destination currently needs 32 GiB free plus twice the wallet data. If that
drive is unsuitable, the owner can choose another. Explicit operator
`-datadir` starts retain their maintenance prompts.

Core reports `shielded_history_rebuild` only when it can confirm the matching
network, the separated READY layout and a populated version-zero nullifier
table. A pending SQLite journal prevents that classification. A legacy layout,
a stamped cache or an empty table cannot trigger this recovery. The desktop
never treats those rows as proof that a note was spent. The normal node startup
check still refuses to import or overwrite the ambiguous rows in place.

The app remembers the destination before writing. It requires a completed
marker, a matching source, a registry and matching wallet IDs and names.
It never refreshes the recovered database from the preserved source on
ordinary restarts. Keep the older folder, including any files left behind
from previously deleted wallets.

On first opening each recovered wallet, the desktop shows **Checking wallet
history…** until the scheduler has caught up and a new balance reply names
that wallet. A verified zero can then be displayed. A verified transparent
balance retains Core's spending limits. An incomplete or unrelated reply
cannot authorize spending.

## Release gates

- On Windows, macOS and Linux, a former H52,287 v2 index is recognized even
  after background validation has cleared `assumeutxo_active`. A current v6
  source and a true full archive are not offered the old-snapshot reset.
- An empty former-snapshot installation starts with the latest bundled v6
  snapshot from a distinct directory; the old chain and wallet data remain
  intact, including after a failed startup or reinstall. An app restart selects
  the same new directory.
- A registry row, an orphaned wallet DB, HD seed material, unknown registry
  schema, linked path, unreadable source or a running daemon all prevent the
  implicit empty classification. No wallet file is deleted or moved by the
  probe. Before adopting a running node after a folder switch, the desktop
  checks the authenticated RPC-reported data folder and refuses a mismatch.
- Funded-wallet recovery must be tested with a mined pre-base payout, multiple
  named wallets, locked restart, a moving tip, and interruption/retry. A
  successful balance display alone is not a complete recovery receipt.
- Exact-source CI on the release candidate, plus a Windows installer upgrade
  from an older snapshot installation. The new helper is not release-qualified
  by a local macOS build alone.

## Repeating the checks

`DesktopWalletStartup` tests selection and interruption handling. For a
separate Qt build, set `DINERO_LEGACY_SNAPSHOT_FIXTURE` to the matching
`test_legacy_snapshot_fixture` executable and set `DINEROD_BINARY` to the
candidate Core executable. `DesktopWalletUpgrade` then tests the Qt decision
code and Core's offline commands on disposable installations. It reports a
skip when the temporary drive cannot meet the production space check.

For a funded check on macOS or Linux, build the existing Orchard regtest
daemon fixture with the real backend. Use a local v8.2.8 operator release
for the control and provide paths to the build products.

```sh
python3 -B -O tests/integration/test_desktop_wallet_funded_upgrade.py \
  "$V828_DINEROD" "$CORE/dinerod" "$QT/bin/test_wallet_startup" \
  "$CORE/test_orchard_wallet_cycle_daemon" "$CORE/test_legacy_snapshot_fixture"
```

The test builds two separate offline regtest histories. Each contains an
encrypted wallet and an unencrypted wallet with 100 confirmed test DIN
each. The old node rescans its inactive wallet to establish the reference
balance before either upgrade.

- **Full history.** Qt selects the existing folder twice with zero copies.
  The candidate daemon opens the wallets there, restarts and checks the
  same tip, addresses, balances and lock state. The old executable then
  reopens that same folder. This case uses ordinary regtest because the
  desktop probe refuses a folder bound to a special test mining profile.
- **Older snapshot.** A stopped fixture combines the second set of wallet
  files with a synthetic old snapshot index. Qt calls Core's offline copy
  commands. The separate Orchard test daemon replays the same 101 blocks,
  checks the tip hash and activates Orchard at block 102. The test checks
  addresses, balances, locked restart, reuse of the recovered folder,
  unchanged source wallet hashes and reopening the originals with v8.2.8.

This exercises small, disposable histories. Full mainnet history and
installer qualification are separate checks.

### Local Windows installer rehearsal

Use a fresh, disposable Windows VM without an existing Dinero installation,
profile or running miner. Keep the installer and build products on the
guest's local disk. Run as the usual desktop user. Allow Windows to show
its normal elevation prompts for setup. The test writes machine-wide
installation records and shortcuts and finishes with v8.2.8 installed.

Build the x64 MSVC candidate with Qt, the pinned Orchard backend and
testing enabled. Build the three helpers below explicitly from the same
revision. Keep all helpers outside the installer. Supply the expected
SHA-256 from the candidate packaging step and the exact staging directory
that went into that installer. The baseline digest is pinned in the test.

~~~powershell
python -B -O tests/integration/test_windows_installed_wallet_upgrade.py `
  --disposable-vm --previous $Setup828 --setup $Setup8210 `
  --sha256 $ExpectedSetupSha256 --stage $InstallerStage `
  --desktop $WalletStartup --cycle $OrchardWalletCycleDaemon `
  --fixture $LegacySnapshotFixture
~~~

The first install uses a nondefault path. The second receives no folder
argument and must find that same installation. The test compares installed
program hashes and versions, exercises the production Qt selection logic
through the test helper, and uses the installed Core for offline adoption.
The installed daemon opens the ordinary full-history wallets. Only the
separate regtest helper supplies the Orchard activation schedule for the
second case. The last install restores the baseline and opens both sets
of test wallets in their original folders.

Add `--interactive` to observe the signed v8.2.10 setup. The test requires
the registered v8.2.8 path, checks the publisher and timestamp, launches
the candidate without arguments and compares every staged file after setup.
The initial installation and final rollback still run silently. Record the
pages in order. Fail the rehearsal if setup asks for a folder, a snapshot,
an index or a wallet. The license and Windows elevation prompts are expected.

Check the installed desktop separately under a disposable user's ordinary
profile with a populated old wallet registry. Open it twice without a data
directory argument. Verify that both launches reach the same recovered
wallets without a setup wizard, that the old files remain intact and that
the second launch creates no duplicate folder. The empty H99,677 profile
smoke checks a different path.
