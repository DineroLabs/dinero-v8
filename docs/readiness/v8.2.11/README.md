# v8.2.11 mining, wallet and connectivity verification

The candidate contains the original nine implementation commits on top of the v8.2.10 main branch, followed by translation coverage and STUN discovery retry fixes. These cover Orchard-format mining RPCs, active-wallet rewards, named requests and input validation, the pending public-balance display, wallet button layout, My node, node and mempool icons, hole punching, confirmed relay counts and automatic broadcast counters.

| Commits | Work |
| --- | --- |
| `b307693b0`, `96904f596` | Build Orchard-format blocks for mining RPCs and register the restart regression where its helpers exist |
| `dfe0999ff`, `30cfe7e37` | Pay the selected wallet, honor named generate counts and reject invalid requests without advancing the chain |
| `da61f379f` | Report optional net public effects of mempool transactions for the selected wallet |
| `0b32c6a56` | Wrap wallet actions, distinguish pending changes and maturing rewards, redesign My node and separate its icon from Pool |
| `043d9f447`, `7da1beb67` | Preserve IPv4 punch targets, explain incompatible mappings, count confirmed relay registrations and expose outgoing self-announcements |
| `dcd78b8c0` | Exercise four-peer relay counts, dual-stack fallback and enforced packet loss in the network harness |

The runtime code tested for the connectivity reports was `dcd78b8c01e3b99f2734f3c4e1eca138543ea9ab`. The reports were recorded before the PR. The source freeze check passed against its unchanged baseline. Option B is outside this change.

[Desktop checks and initial previews](Checks.md) include the wallet layout, separate node and mempool icons, public pending balances, bundled-daemon reads, mining regression checks and native Qt renders. [Connectivity checks](Connectivity/Checks.md) cover the final My node panel and 13 isolated network scenarios. [Real network checks](Connectivity/Real-network-checks.md) cover five Internet scenarios across SJ, NA, EU and a home router, including 69 new blocks synchronized between endpoint pairs after bootstrap.

The initial previews use sample data. The later [regtest panel](Connectivity/My-node-regtest.png) replays recorded lab counters through Qt. The real-network report documents observed RPC readings and receiver logs. Both the source and the reports distinguish accepted outgoing messages from confirmed delivery.

Local validation passed 10 selected wallet/mining Core tests, 9 focused networking Core tests, 16 Qt 6.9.1 suites, 7 Qt 6.5.3 suites, double-resolution layout checks, bundled-daemon regtests and the network scenarios. The portable server connectivity build enabled QUIC and omitted Orchard. The native Mac builds included Orchard. No production daemon was restarted for these checks.

The new integration cases are `GenerateOrchardRestart`, `WalletPendingPublic` and `WalletSecondOnV2Index`. The network scenarios are available through `scripts/ci/run_relay_reachability_netns.sh`. Detailed selected output is retained in [desktop results](Results.txt), [connectivity results](Connectivity/Results.txt) and [measured real-network results](Connectivity/Real-network-results.json).

A separate fixture with an older v2 wallet index reported the correct pending payment and confirmed address amount, while the receiving wallet kept reporting its earlier confirmed total after confirmation. Fresh-profile tests in both wallet-creation orders and the v3 archive fixture passed. The cause was the index, not refresh timing. After Orchard activation, a v2 full-node index records delivery progress for one wallet per data folder. Every other wallet in that folder is passed over at each block, so its stored amounts stop where they were.

The node now recognises a wallet in that position. Its balance, coin and history reads and its sends are refused with the existing `wallet_index_upgrade_required` error, which names the offline `dinerod --upgrade-wallet-index-v3` step, instead of returning the earlier amount. After that step, the same fixture's receiving wallet reports its confirmed payment. The wallet that the v2 index serves is unaffected, and no v2 rows are reassigned between wallets. `WalletSecondOnV2Index` and `WalletCanonicalRecovery.F9SecondCatalogWalletOnFullArchiveV2ReportsUpgradeRequired` cover the refusal, the unaffected wallet and the result after the update. Both fail without the change. [Selected output](Results.txt) is under `second-wallet-v2`.

The desktop app already runs this update before it opens an eligible full-archive v2 folder, so the case arises on headless nodes. Snapshot-synced folders, which stay on v2, were not exercised with a second wallet. This PR's pending readout does not change confirmed balances or spending eligibility.

The local tests used Apple Silicon for both Mac Qt versions. Native Intel hardware, Windows and Linux desktop packaging, release signatures, prolonged WAN stability and physical symmetric or carrier-grade NAT hardware were outside these local runs. GitHub checks qualify the PR head separately. The earlier reports describe their own test dates and limitations, and later connectivity reports supersede the initial preview's lack of Internet testing.

Source, regression tests, all ten rendered previews and the verification reports are versioned here. Generated build products, disposable wallets, credentials, VM dumps and private raw QA data stay in the local archive.

The first GitHub Qt run passed nine page checks and failed translation coverage. The follow-up adds 4,098 missing catalog entries across all 26 supported languages, preserving existing translations where the source text already existed in another context. The compiled Qt 6.5.3 catalogs passed QtI18nChain, QtSeedPhraseNeverTranslated and QtUniversalTermsUntranslated locally. No test was removed or relaxed.

The complete ten-test Qt page suite also passed on Qt 6.9.1 after the catalog update. [Localization test output](Localization-results.txt) records both local runs.

The first required QUIC run exposed incomplete NAT classification under packet loss. STUN sent each request only once. One endpoint received only one of two servers' responses, and the next discovery round was scheduled 30 minutes later. The follow-up retransmits unanswered requests within the existing deadline. [STUN discovery checks](Connectivity/Stun-discovery.md) record the failure, negative controls and local checks.
