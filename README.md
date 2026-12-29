<h1 align="center">Dinero</h1>

<p align="center">
  <strong>A post-quantum, Utreexo-native proof-of-work cryptocurrency.</strong>
</p>

<p align="center">
  <a href="https://github.com/DineroLabs/dinero-v8/releases/latest"><img src="https://img.shields.io/badge/release-latest_stable-blue" alt="Release"></a>
  <a href="https://github.com/DineroLabs/dinero-v8/releases/latest"><img src="https://img.shields.io/badge/status-stable-brightgreen" alt="Status"></a>
  <a href="https://dinerolabs.org"><img src="https://img.shields.io/badge/site-dinerolabs.org-blue" alt="Website"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-lightgrey" alt="License"></a>
</p>

<p align="center">
  <img src="docs/assets/screenshots/01-overview.png" alt="Dinero wallet overview showing Utreexo consensus health, post-quantum status, live peers, and system monitoring" width="100%">
</p>

Dinero accepts **NIST-standardized post-quantum signatures at the consensus
layer** — ML-DSA-65 (FIPS 204), valid since block 0 — and uses **Utreexo**
accumulators so a validating node proves coin existence from a compact
accumulator instead of maintaining a multi-gigabyte UTXO database. The same
validation logic runs inside mobile wallets through NodeCore, so the phone
verifies for itself rather than trusting a server.

> **Current release: [v8.3.0](https://github.com/DineroLabs/dinero-v8/releases/tag/v8.3.0).**
> **Update before block 250,000**, expected between January 16 and 20, 2027.
> From that block on, private coins use new rules, and older versions cannot
> follow the chain past it. This applies to every node, miner, pool, exchange
> and wallet. Phone apps need their own update before that block.

## Why Dinero Is Different

| | |
|---|---|
| **Post-quantum at consensus** | ML-DSA-65 (NIST FIPS 204) is an accepted signature scheme from genesis — `activation_height = 0`. P2MR spends (witness v3) bind an ML-DSA-65 key to a Merkle commitment. Adoption is opt-in and still early; the point is that the consensus rules are already in place, not retrofitted after a quantum scare. |
| **Crypto-agility by design** | The signature scheme registry reserves slots for FALCON-512 and SPHINCS+-128s alongside ML-DSA-65, each with its own witness weight and verify cost, so adding or retiring a scheme is a registry change rather than a redesign. |
| **Utreexo at consensus** | Full validation without a UTXO database on disk. Not a layer, not an opt-in mode — it is the consensus rule. |
| **Private payments** | From block 250,000, private payments use Dinero's own shielded pool, built on the open-source Orchard and Halo 2 technology; private addresses start with `dinsh1`. Private coins from before that block stay in the private balance and need one update in the wallet before they can be spent. No independent cryptographer has reviewed the new pool, and the authors of Orchard and Halo 2 have not reviewed or endorsed it; the review package is in [`rust/shielded_fork/audit/EXTERNAL_REVIEW.md`](rust/shielded_fork/audit/EXTERNAL_REVIEW.md). |
| **AssumeUTXO fast sync** | A snapshot brings a new node to the tip quickly. The node checks it against commitments in the chain it selected by proof-of-work (the Utreexo root in the header and the shielded-state commitments), and release snapshots are also signed. History is then validated in the background. |
| **60-second blocks** | `sixty_second_activation_height = 150000` on mainnet: the block target is 60 seconds from block 150,000 (120 seconds before it), roughly 1,440 blocks/day, with ASERT difficulty adjustment. |
| **Taproot from block 1** | `taproot_scriptpath_activation_height = 1` on mainnet. No activation fork, no legacy script debt. |
| **Local validation on mobile** | NodeCore runs the same consensus code inside native wallets. |

## The Wallet

The Qt desktop wallet bundles a full node, solo and Stratum V2 mining, UTXO
inspection, and hardware wallet support.

<table>
  <tr>
    <td width="50%"><img src="docs/assets/screenshots/04-mining.png" alt="Embedded CPU solo miner with live block-found log" width="100%"><br><sub><strong>Built-in solo miner.</strong> Templates, difficulty, and found blocks stream live — including the Utreexo root committed in each header.</sub></td>
    <td width="50%"><img src="docs/assets/screenshots/03-utxos.png" alt="Unspent outputs view with confirmations, maturity, and spendability" width="100%"><br><sub><strong>Full UTXO visibility.</strong> Every output with confirmations, maturity, and spendability.</sub></td>
  </tr>
  <tr>
    <td colspan="2"><img src="docs/assets/screenshots/02-transactions.png" alt="Transaction history showing mined coinbase outputs with confirmations" width="100%"><br><sub><strong>Transaction history</strong> with per-entry confirmation depth. <em>Addresses are redacted in these screenshots.</em></sub></td>
  </tr>
</table>

Dinero v8 is the current release lane for the daemon, CLI, Qt desktop wallet,
NodeCore mobile runtime, bridge/proof serving, and mining components.

If you are not building from source, start with [START_HERE.md](START_HERE.md)
or the current release page. The root file list is for developers and operators
working directly with the v8 source tree.

## Run a Node

For packaged Linux, Windows, or macOS installs, choose the operator asset and
follow the notes on the [latest stable release](https://github.com/DineroLabs/dinero-v8/releases/latest).
For a container, the following example pins a published Linux amd64 image to a
specific version. Check the release notes and registry before changing the tag.

```bash
docker run -d --name dinero --stop-timeout 60 \
  --log-opt max-size=50m --log-opt max-file=3 \
  -v dinero-data:/data -p 20999:20999 ghcr.io/dinerolabs/dinero-v8:8.3.0
```

The container starts a full validating node with a bundled AssumeUTXO snapshot.
It can reach the active network tip while historical validation is still running.
See the [operator checklist](docs/wiki/Operator-Checklist.md#chain-health) for the
separate history check.

Check on it:

```bash
docker exec dinero dinero-cli -datadir=/data getblockcount
docker exec dinero dinero-cli -datadir=/data getconnectioncount
```

`-datadir=/data` is required: `dinero-cli` otherwise looks in `$HOME/.dinero` and fails.

Port `20999` is P2P — publishing it lets your node accept inbound peers and serve the
network. RPC (`20998`) is bound to `127.0.0.1` **inside** the container and is not
published: `docker exec` reaches it, other containers on the same Docker network do not.
Publishing a port is not the only way RPC gets exposed — a container listening on
`0.0.0.0` is reachable by every container sharing its network, and this daemon has no
`rpcallowip` allowlist, so `rpcbind` is the whole access control. If you genuinely need
remote RPC, set `-e DINERO_RPCBIND=0.0.0.0` and put an authenticated proxy in front of
it on a private network; do not publish 20998 to the internet.

`--stop-timeout 60` matters: a clean shutdown takes roughly 12 seconds, and Docker's
default 10-second grace period would `SIGKILL` the daemon mid-shutdown on every stop.

The `--log-opt` flags matter too: the node logs verbosely — measured at roughly 1 GB per
hour (39 MB in 2.5 minutes) — and Docker's default `json-file` driver never rotates.
Without them the container writes multi-gigabyte logs even though the chain data itself
stays small.

Chain data lives in the `dinero-data` volume and survives `docker rm`.

Images are published to [GHCR](https://github.com/DineroLabs/dinero-v8/pkgs/container/dinero-v8).
The example deliberately uses a versioned tag. A tag existing in GitHub Releases
does not by itself establish that a matching container image is available.

## Current Downloads

Use the [latest stable release](https://github.com/DineroLabs/dinero-v8/releases/latest).
The release notes identify the desktop wallet and operator packages for each
platform, along with their verification instructions. The project website is
[dinerolabs.org](https://dinerolabs.org).

Older `v2.x` and `v3.0.0-alpha` material is historical and should not be used
for new installs or fleet deployment.

## Whitepapers

- [`docs/whitepapers/dinero-whitepaper.md`](docs/whitepapers/dinero-whitepaper.md) — *Dinero: A Post-Quantum, Utreexo-Native Monetary System* (Rev 1.0, November 2026). Describes the deployed protocol: Utreexo in the consensus header, ML-DSA-65 (FIPS 204) post-quantum signatures via witness-v3 P2MR outputs, the Zcash Orchard shielded pool active from block 150000, Taproot and the covenant model, monetary policy, and full upstream acknowledgments.
- [`docs/whitepapers/utreexo-whitepaper.md`](docs/whitepapers/utreexo-whitepaper.md) — *Utreexo in Production* (Rev 1.0, November 2026). The engineering paper on running Utreexo as a consensus-critical component: 128-byte header layout, two-pass block validation, stateless verification via state-transition proofs, and the eight consensus-critical bugs found and fixed during live deployment.

Both papers are older than v8.3.0. From block 250,000, private payments use
Dinero's own shielded pool instead of the Orchard pool the first paper
describes; the [v8.3.0 release notes](https://github.com/DineroLabs/dinero-v8/releases/tag/v8.3.0)
say what changes.

## What Is In This Repo

- `dinerod` and `dinero-cli` for full nodes, bridge nodes, and operators
- Qt desktop wallet with embedded daemon and solo/SV2 mining controls
- NodeCore libraries used by mobile local-validation wallets
- Utreexo/AssumeUTXO sync, bridge proof serving, and block download scheduler
- Dinero's shielded pool for private payments (`rust/shielded_fork`)
- CPU/GPU mining support and release packaging scripts

## v8 Node Modes

- **Operator / server nodes:** the desktop installers and the container start
  from a bundled snapshot and validate history in the background. A node
  started without a snapshot validates from genesis. Restoring a wallet from
  its recovery words needs a node with the whole chain.
- **Bridge nodes:** serve block bodies and Utreexo/proof data to mobile clients.
- **Mobile NodeCore:** may use a bundled snapshot anchor for practical phone UX,
  then validates forward with headers, chainwork, Utreexo roots, and accumulator
  state.

## Quick Start

```bash
git clone https://github.com/DineroLabs/dinero-v8.git
cd dinero-v8
cmake -S . -B build
cmake --build build
```

The build needs CMake 3.20 or later, a C++20 compiler, a Rust toolchain and
Python 3, and Qt 6 for the desktop wallet. The steps the project itself builds
and tests with, including the dependency step, are in
[`.github/workflows/tests.yml`](.github/workflows/tests.yml).

For headless Linux/server installs, prefer the installer and release notes
published with the current stable release.

## Repository History

This public repository was cut from the v8 source line after older private
development history was retired. Historical v2/v3 documentation remains in the
tree where useful for protocol archaeology, but v8 releases are the current
source of truth.

## 🔒 Wallet Safety Certification

> **Historical.** These tests were run in January 2026 on the v2 line, when the
> project was called DineroCoin, before this repository was cut. They are not
> among the checks a v8 release runs, and the results are not a statement
> about v8.3.0.

**DineroCoin wallets are exchange-grade safe** - empirically proven through comprehensive chaos engineering.

### Chaos Testing Results

Between January 8-9, 2026, DineroCoin executed **65 adversarial chaos cycles** across 4 independent risk surfaces with **zero fund loss, zero corruption, and zero data integrity failures**.

| Framework | Risk Surface | Cycles | Result |
|-----------|-------------|--------|--------|
| **Crash Chaos** | Process termination (SIGKILL) | 30 | ✅ PROVEN |
| **Spending Chaos** | Live fund spending | 25 | ✅ PROVEN |
| **Reorg Chaos** | Blockchain reorganizations | 5 | ✅ PROVEN |
| **Mempool Chaos** | Transaction evictions | 5 | ✅ PROVEN |
| **TOTAL** | **All risk surfaces** | **65** | ✅ **CERTIFIED** |

### Exchange-Grade Guarantees

✅ **No fund loss** - 100% fund conservation across all 65 cycles
✅ **No corruption** - Zero database corruption events
✅ **No rescans** - Clean recovery from all crash scenarios
✅ **State integrity** - All invariants preserved under adversarial conditions

### Documentation

📖 **[Comprehensive Test Results](docs/wallet/WALLET_CHAOS_TEST_RESULTS.md)** - Full certification report
📖 **[Chaos Testing Overview](tests/wallet/CHAOS_TESTING_OVERVIEW.md)** - Framework documentation
🔍 **Evidence Tags:** `v2.3.0-wallet-chaos`, `v2.4.0-wallet-spending-chaos`, `v2.5.0-wallet-reorg-chaos`, `v2.6.0-wallet-mempool-chaos` (tags of the retired v2 history; they are not in this repository)

---

## 🏛️ Architecture

DineroCoin is built on a **layered architecture** that ensures the integrity and compatibility of advanced features including Taproot, Covenants, Utreexo, Zero-Knowledge proofs, and Lightning Network.

### **Core Design Principles**

**Consensus remains authoritative.** All acceleration, compression, privacy, and off-chain mechanisms are designed to **never become authorities** themselves.

### **Architectural Documentation**

**For Contributors & Reviewers:**

All changes touching consensus, state representation, privacy, or off-chain protocols **must** comply with our architectural invariants:

📖 **[Layered Feature Compatibility](docs/architecture/layered_feature_compatibility.md)** (Normative)
- Defines fundamental layer separation rules
- Documents prohibited architectural patterns
- Establishes mandatory invariants

📚 **[Architecture Index](docs/architecture/README.md)**
- Complete architectural documentation
- Normative documents
- Compliance requirements

### **Layer Model**

| Layer | Responsibility | Examples |
|-------|----------------|----------|
| **Layer 0** | Consensus rules | Taproot, Covenants, Script validation |
| **Layer 1** | State representation | Utreexo, AssumeUTXO |
| **Layer 2** | Privacy | Zero-Knowledge proofs, Confidential Transactions |
| **Layer 3** | Off-chain protocols | Lightning Network |
| **Layer 4** | UX optimizations | Wallet features |

### **Mandatory Invariants**

1. **Lower layers never trust higher layers**
2. **Higher layers never weaken lower layers**

These invariants prevent architectural drift and ensure that advanced features remain compatible and secure.

---

## Developer Quick Start: Disposable Regtest

These commands create a private test chain with no real funds. Do not point them
at your desktop wallet or production data. Use a new temporary directory for each
fresh start; nothing in your existing directories needs to be removed.

### 1. Start the daemon in one terminal

```bash
REGTEST_DIR=$(mktemp -d "${TMPDIR:-/tmp}/dinero-regtest.XXXXXXXX") || exit 1
printf 'Regtest datadir: %s\n' "$REGTEST_DIR"
dinerod -regtest -datadir="$REGTEST_DIR" -daemon=0 -server=1 -rpcport=21996 -port=21999
```

If a port is already in use, pick another unused port and keep the RPC port
consistent in both terminals. Do not stop the unrelated process.

### 2. Create a test wallet and mine test blocks in another terminal

Set `REGTEST_DIR` to the exact path printed in the first terminal. Do not continue
if that path is not the disposable directory you just created. These examples use `jq`.

```bash
test -d "${REGTEST_DIR:?Set REGTEST_DIR to the printed test directory}" || exit 1
dinero-cli -regtest -datadir="$REGTEST_DIR" -rpcport=21996 wallet.createhd test_wallet
ADDRESS=$(dinero-cli -regtest -datadir="$REGTEST_DIR" -rpcport=21996 wallet.getnewaddress |
  jq -er 'if type == "object" then .address else . end | strings | select(length > 0)') || exit 1
dinero-cli -regtest -datadir="$REGTEST_DIR" -rpcport=21996 generatetoaddress 10 "$ADDRESS"
```

To stop, press Ctrl+C in the daemon terminal and wait for it to exit. To start
from an empty chain again, create a different temporary directory as in step 1.

---

## 🏗️ Building the System

### **Prerequisites**

The commands below are the macOS (arm64) example. Linux and Windows are built
by the workflows in `.github/workflows/`.

- macOS (arm64) with Xcode
- Qt 6.9.1 installed at `$HOME/Qt/6.9.1/macos`
- CMake 3.20+
- Rust toolchain (Cargo) and Python 3

### **Build Commands**

#### **Release Build (Production)**
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.9.1/macos" -DENABLE_SANITIZERS=OFF
cmake --build build -j8
```

#### **Debug Build (Development)**
```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.9.1/macos" -DENABLE_SANITIZERS=ON
cmake --build build-asan -j8
```

#### **Build Specific Targets**
```bash
# Build just the daemon
cmake --build build --target dinerod

# Build just the Qt app
cmake --build build --target dinero-qt

# Build everything
cmake --build build
```

---

## ⚡ Daily Usage Commands

### **🚀 Starting the System**

#### **Start Daemon (Background)**
```bash
./build/dinerod -datadir=./data -rpcport=20998 -port=20999 -daemon=1 -server=1
```

#### **Start Daemon (Foreground - see logs)**
```bash
./build/dinerod -datadir=./data -rpcport=20998 -port=20999 -daemon=0 -server=1
```

#### **Start Qt GUI**
```bash
./build/bin/dinero-qt              # Linux
open ./build/bin/dinero-qt.app     # macOS
```

### Stop or restart an existing node

Close the desktop wallet normally if it manages the daemon. For an operator
service, use the same service manager or container that launched it. For a daemon
you started in a foreground terminal, press Ctrl+C in that terminal. Wait for the
target process to exit cleanly before starting another process on the same data
directory. Do not stop unrelated Dinero instances.

For lock, storage, or restart problems, use the
[non-destructive operator procedure](docs/wiki/Troubleshooting.md#database-locked-or-data-directory-in-use).
Do not delete databases or lock files to reset an existing node.

---

## 🏦 Wallet Management

### **Creating Wallets**

#### **Create New Wallet**
```bash
dinero-cli wallet.createhd wallet_name
```

#### **Create Multiple Wallets**
```bash
# Personal wallet
dinero-cli wallet.createhd personal

# Business wallet
dinero-cli wallet.createhd business
```

### **Generating Addresses**

#### **Generate Single Address**
```bash
dinero-cli wallet.getnewaddress
```

#### **Generate Multiple Addresses**
```bash
# Generate 5 addresses
for i in {1..5}; do
  dinero-cli wallet.getnewaddress
done
```

### **Wallet Information**

#### **Check Wallet Status**
```bash
# Get blockchain info (includes wallet status)
curl -s --user "__cookie__:$(cat data/.cookie)" \
  --data-binary '{"jsonrpc": "1.0", "id": "test", "method": "getblockchaininfo", "params": []}' \
  -H 'content-type: text/plain;' http://127.0.0.1:20998/
```

---

## ⛏️ Mining Operations

### **Mining Setup**

#### **Set Mining Address**
```bash
# Replace YOUR_ADDRESS_HERE with your actual address
dinero-cli mining.setaddress YOUR_ADDRESS_HERE
```

#### **Start Mining**
```bash
# Start mining with 1 thread
dinero-cli mining.start 1

# Start mining with 4 threads (adjust based on your CPU)
dinero-cli mining.start 4
```

#### **Stop Mining**
```bash
dinero-cli mining.stop
```

### **Mining Monitoring**

#### **Get Mining Info**
```bash
dinero-cli mining.info
```

#### **Check Mining Status**
```bash
dinero-cli mining.info | jq '.mining // .is_mining // .mining_enabled'
```

---

## 🔗 RPC API Reference

### **Blockchain Information**

#### **Get Blockchain Info**
```bash
curl -s --user "__cookie__:$(cat data/.cookie)" \
  --data-binary '{"jsonrpc": "1.0", "id": "test", "method": "getblockchaininfo", "params": []}' \
  -H 'content-type: text/plain;' http://127.0.0.1:20998/
```

#### **Get Block Count**
```bash
curl -s --user "__cookie__:$(cat data/.cookie)" \
  --data-binary '{"jsonrpc": "1.0", "id": "test", "method": "getblockcount", "params": []}' \
  -H 'content-type: text/plain;' http://127.0.0.1:20998/
```

#### **Get Best Block Hash**
```bash
curl -s --user "__cookie__:$(cat data/.cookie)" \
  --data-binary '{"jsonrpc": "1.0", "id": "test", "method": "getbestblockhash", "params": []}' \
  -H 'content-type: text/plain;' http://127.0.0.1:20998/
```

### **Network Information**

#### **Get Connection Count**
```bash
curl -s --user "__cookie__:$(cat data/.cookie)" \
  --data-binary '{"jsonrpc": "1.0", "id": "test", "method": "getconnectioncount", "params": []}' \
  -H 'content-type: text/plain;' http://127.0.0.1:20998/
```

#### **Get Network Info**
```bash
curl -s --user "__cookie__:$(cat data/.cookie)" \
  --data-binary '{"jsonrpc": "1.0", "id": "test", "method": "getnetworkinfo", "params": []}' \
  -H 'content-type: text/plain;' http://127.0.0.1:20998/
```

---

## 🛠️ Troubleshooting

### **Common Issues & Solutions**

#### **"No wallet is loaded" Error**
```bash
# Solution: Create a wallet first
dinero-cli wallet.createhd default
```

#### **"Unauthorized" RPC Error**

Check that the CLI points to the intended node and data directory, and that the
configured RPC cookie is readable by your account. Do not print or share the
cookie. An authentication error alone is not a reason to restart the node.

#### **Port Already in Use**

Identify the process already using the configured port (for example,
`lsof -iTCP:20998 -sTCP:LISTEN` on macOS or Linux). If it belongs to another
service, leave it running and choose a different port for the new instance.
Do not start another process against a data directory already in use.

#### **Database Locked**

Use the [non-destructive troubleshooting procedure](docs/wiki/Troubleshooting.md#database-locked-or-data-directory-in-use).

### **Debug Commands**

#### **Check Daemon Status**
```bash
# Check if daemon is running
ps aux | grep dinerod | grep -v grep

# Check if daemon is listening
lsof -i :20998

# Check daemon logs (if running in foreground)
# Look for error messages in terminal
```

#### **Check Database Files**
```bash
# List all database files
ls -la data/ | grep -E "\.(db|db-shm|db-wal)"

# Check file sizes
du -h data/*.db*
```

---

## 📁 File Structure

### **Data Directory**

Without `-datadir`, the data directory is `~/Library/Application Support/Dinero`
on macOS, `%APPDATA%\Dinero` on Windows and `~/.dinero` on Linux; the container
uses `/data`. It holds the chain data, the wallets, `dinero.conf` and the RPC
cookie (`.cookie`). Do not delete files in it to reset a node; see the
[troubleshooting guide](docs/wiki/Troubleshooting.md).

### **Build Directory (`./build/`)**
```
build/
├── dinerod                   # Main daemon
├── dinero-cli                # Command line interface
└── bin/
    └── dinero-qt             # Qt desktop wallet (dinero-qt.app on macOS)
```

---

## 🔧 Advanced Configuration

### **Configuration File (`data/dinero.conf`)**
RPC clients on the same machine authenticate with the cookie file the daemon
writes into the data directory, so no password is needed in the file. If you
set `rpcuser` and `rpcpassword` instead, choose your own long random password
and never reuse one from documentation.

```ini
# Network settings
listen=1
port=20999
rpcport=20998

# Mining settings
gen=0

# Connection settings
maxconnections=8
```

---

## Quick Reference

For local development, use the [disposable regtest quick start](#developer-quick-start-disposable-regtest).
For a running node, use the [operator checklist](docs/wiki/Operator-Checklist.md)
and the [troubleshooting guide](docs/wiki/Troubleshooting.md).

---

## What You Have Running

At this point you have exercised the core Dinero v8 daemon/CLI flow:

- Generate wallet receive addresses
- Create and manage HD wallets
- Check chain, wallet, network, and mining status
- Run local test mining when using regtest
- Use the same RPC surfaces that the mainnet v8 release line exposes

For mainnet or operator deployments, use the
[latest stable release](https://github.com/DineroLabs/dinero-v8/releases/latest)
and verify the published checksums.

---

## 📞 Support & Community

- **GitHub Repository:** https://github.com/DineroLabs/dinero-v8
- **Issue Tracker:** https://github.com/DineroLabs/dinero-v8/issues
- **Downloads:** https://github.com/DineroLabs/dinero-v8/releases
- **Website:** https://dinerolabs.org

---

*Release: [Latest stable Dinero v8 release](https://github.com/DineroLabs/dinero-v8/releases/latest)*
