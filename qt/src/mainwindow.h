#pragma once

#include "walletrecoverypolicy.h"
#include "orcharddisplaypolicy.h"
#include "walletcatchup.h"
#include "walletsetaside.h"
#include <optional>
#include <QFrame>
#include <QMainWindow>

#include "daemonstartuppolicy.h"
#include "chaintiming.h"
#include "miningrewards.h"
#include "upgradepolicy.h"
#include <optional>
#include <QHash>
#include <QMap>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonValue>
#include <QVector>
#include <QSet>
#include <QStaticText>
#include <QElapsedTimer>
#include <cstdint>
#include "debugconsole.h"
#include "connection_manager.h"
#include "minercontroller.h"

class RpcClient;
class ChangeAddressManager;
class TransactionTracker;
class AdvisoryBannerQueue;
class DesktopShell;
class MiningCinema;

class AiPanel;
class AiStatusStrip;
namespace dinero::qt::dashboard { class CmdKPanel; }
namespace dinero::qt { class OverviewConnectivityCard; }
class DpiWidget;
class HardwareWalletWidget;
class QShortcut;

#ifdef DIN_EXPERIMENTAL_FEATURES
class WebSocketClient;
// class BridgeWidget;  // DISABLED - not ready for production
class PaymentsWidget;
class EscrowWidget;
class MarketplaceWidget;
#endif

// NOTE: Lightning Network moved to separate lightning-main branch (L2)
// namespace dinero { class LightningWidget; }  // REMOVED for L1 purity

class QLabel;
class QLineEdit;
class QPushButton;
class QTextEdit;
class QTableWidget;
class QVBoxLayout;
class QTableWidgetItem;
class QProgressBar;
class QTabWidget;
class QTimer;
class QFileSystemWatcher;
class QWidget;
class QGroupBox;
class QGraphicsColorizeEffect;

#ifdef HAVE_QT_QUICK
class RpcHelper;
class QQuickWidget;
#endif

class MainWindow : public QMainWindow {
  Q_OBJECT
  friend class OverviewColumnsTest;
  friend class WalletLayoutTest;
  friend class MiningOutputZoomTest;
  friend class DesktopShell;
  friend class DesktopShellTest;
  DesktopShell* desktop_ = nullptr;
public:
  explicit MainWindow(dinero::qt::DaemonBootstrapOwner daemonBootstrapOwner,
                      QWidget* parent = nullptr, const QString& dataDir = {});
  ~MainWindow(); // Destructor to clean up mining process
  void setDatadir(const QString& datadir);

  // Get debug console instance for message handler
  dinero::DebugConsole* getDebugConsole() const { return debugConsole_; }

Q_SIGNALS:
  void miningEarningsChanged();

private Q_SLOTS:
  void onOrchardBalanceChanged(bool known, quint64 confirmedUna, bool current, quint64 height);
  void onRpcResult(const QString& method, const QJsonValue& result);
  void onRpcError(const QString& method, int code, const QString& message);
  void refresh();
  void onNewAddress();
  void onValidateAddress();
  void onCopyAddress();
  void onRefreshBlocks();
  void onStartMining();
  void onStopMining();
  void onToggleMining();  // v0.14.0.4: Toggle button handler
  void onSetMiningAddress();
  void onBrowseMinerBinary();     // Browse for external miner binary
  void onMiningModeChanged(int index); // Solo (default) vs Pool (Stratum)
  void onMinerTypeChanged(int index);  // Handle miner type selection change
  void onToggleLocalStratumServer(); // Start/stop localhost Stratum bridge
  void startInternalMiner(bool useGpu = false);      // Start internal RPC-based miner
  void startGPUMiner();           // Start GPU miner (Metal/CUDA/OpenCL)
  void startExternalMiner();      // Start external process-based miner (V1 stratum)
  void startSv2Miner();           // Start dinero-sv2-miner (SV2 + Job Declaration)
  void stopInternalMiner();       // Stop internal miner
  void stopExternalMiner();       // Stop external miner
  void stopLocalStratumServer();
  void onCreateWallet();
  void onWalletCreated(const QString& walletName, const QString& fingerprint, bool restored);
  void onExportSeed();

  // Daemon control slots
  void onStartDaemon();
  void onStopDaemon();
  void onBrowseDaemonBinary();      // Browse for dinerod binary
  void detectExistingDaemon();      // Intelligent daemon state detection

  // Wallet slots
  void onWalletLockToggle();  // Single toggle for lock/unlock
  void onLockWallet();
  void onUnlockWallet();
  void onCopyOldWallet();
  void onEncryptWallet();
  void onLoadSelectedWallet();
  void onRenameSelectedWallet();
  void onRescanWallet();
  void onDeriveNewAddress();
  void onUnlockCountdownTick();  // Update countdown timer display
  void checkRescanStatus();      // Check if wallet is rescanning
  void updateRestoreRecoveryNotice(const QJsonObject& walletInfo);  // wallet.getrestorestatus
  void updateWalletUIState();    // Update all wallet-dependent UI elements
  bool isRescanSafeModeError(const QString& errorText) const;
  void scheduleSafeModeRescanRetry(const QString& errorText);
  void clearSafeModeRescanRetry();

  // Send tab slots
  void onSendTransaction();
  void onCreatePSBT();  // Create PSBT for hardware wallet
  void onListUTXOs();
  void onUseMaxAmount();
  void fillMaxAmount(const QJsonValue& coins);
  void onFeePresetChanged(int index);  // Phase 35: Handle fee preset selection
  void updateFeeEstimate();            // Phase 35: Fetch and display fee estimate
  void onConsolidateUTXOs();           // Consolidate wallet UTXOs via RPC

  // Network verification
  void verifyProductionNetwork();

  // Peer table actions
  void onDisconnectPeer();
  void onBanPeer();
  void onReconnectAllPeers();
  void onCopyNetworkDiagnostics();

  // Template viewer
  void onRefreshTemplate();

  // QR Code generator
  void onGenerateQR();

  // Address book CSV
  void onImportAddresses();
  void onExportAddresses();

  // Monitoring Dashboard
  void onExportMetrics();
  void updateMonitoringDashboard();

  // WebSocket subscription handlers
  void onWsNewBlock(const QJsonObject& blockData);
  void onWsNewTransaction(const QJsonObject& txData);
  void onWsMiningInfo(const QJsonObject& miningData);
  void onWsNetworkInfo(const QJsonObject& networkData);
  void onWsMempoolUpdate(const QJsonObject& mempoolData);
  void onWsSyncProgress(const QJsonObject& syncData);
  void onWsConnected();
  void onWsDisconnected();
  void onWsError(const QString& error);

  // WebSocket discovery
  void discoverAndConnectWebSocket();

  // Connection status handlers (ConnectionManager)
  void onDaemonConnected();
  void onDaemonDisconnected();
  void updateConnectionStatus(ConnectionManager::ConnectionState state, ConnectionManager::ConnectionState oldState);
  void onConnectionStatusMessage(QString message, QString level);
  void onBlockchainSyncUpdate(int blocks, int headers);
  void maybeAutoStartDaemon();
  void onStartupWatchdogTimeout();  // #295: explain startup delays after five minutes without RPC

private:
  void setupUI();
  bool startDaemonWithOptions(bool showFeedback, bool openLogWindow);
  bool isP2PPortMappingEnabled();
  void updateStatus(const QJsonObject& info);
  void updateEconomics(const QJsonObject& economics);
  void refreshTimingText();
  void startUpdateChecks();
  void updateCompactTabs();
  void evaluateUpgradeBanner();
  void updateWallet(const QString& address);
  void updateExplorer(const QJsonValue& block);
  void displayAddressResult(const QJsonObject& result);
  void displayExplorerBlock(const QJsonObject& block, bool mainDetail = true);
  void displayExplorerTransaction(const QJsonObject& tx);
  void displayExplorerAddress();
  void updateExplorerRecentBlocks(int height);
  void showExplorerWindow();
  void requestNextExplorerRecentBlock();
  void requestExplorerBlockTransactions(const QJsonObject& block);
  bool handleExplorerRpcError(const QString& method, int code, const QString& message);
  void setExplorerStatus(const QString& text, bool warning = false);
  void resetExplorerDetailTables();
  void refreshAiStatusStrip();
  int livePeerCountForStatusStrip() const;
  void updateBridgeTab(const QJsonObject& stats);
  void updateMining(const QJsonObject& miningInfo);
  void updateMiningStats(const QJsonObject& miningInfo);
  void updateOverviewCpuTelemetry(const QJsonObject& cpuStats);
  void updateOverviewGpuTelemetry(const QJsonObject& gpuStats);
  void updateOverviewHardwareTelemetry();
  void setOverviewLocalHashrate(double hashrateHps, const QString& tooltip = QString());
  void setOverviewNetworkHashrate(double hashrateHps, const QString& tooltip = QString());
  void refreshMiningHeadline();
  void resetOverviewMiningTelemetry();
  void updateMiningReadinessDisplay(const QJsonObject& readiness);
  void resetMiningReadinessDisplay(const QString& summary, const QString& detail = QString());
  void updateNodeStatus(const QJsonObject& blockchainInfo, const QJsonObject& networkInfo, const QJsonObject& mempoolInfo);
  void updateNetworkInfo(const QJsonObject& networkInfo);
  void updateOverviewContribution();
  QString networkDiagnosticsText() const;
  void updatePeerTable(const QJsonArray& peers);
  void updateBlockTemplate(const QJsonObject& blockTemplate);
  QString currentMiningMode() const;
  void setMiningModeControlsLocked(bool locked);
  void updateStratumIdentityLabel();
  void applyMiningFocusDim(bool enabled);
  void updateMiningFocusDimState();
  bool miningOutputVisible() const;
  void setMiningOutputCinematicEnabled(bool enabled);
  void updateMiningCinemaReadings();
  void showMiningCandidate(qint64 height);
  void updateSv2Display(const QString& event, const QJsonObject& data);
  QString poolSource() const;
  QString poolRewardSummary() const;
  void discoverPoolBackends();
  bool customPoolSelected() const;
  QString selectedPoolEndpoint() const;
  QString selectedPoolKey() const;
  void updatePoolReadout();
  void updateMiningOutputCinematicFrame();
  void updateWalletSwitcherState();
  void updateWalletLockDisplay();
  bool shouldIgnoreWalletScopedResult(const QString& method) const;
  class PrivateCovenantWidget* privateCovenantWidget_ = nullptr;
  void bindWalletScopedState(const QString& walletName);
  void clearWalletScopedUiState();
  void finishConfirmedWalletSwitchWithoutBalance(const QString& reason);
  void refreshWalletMiningAddress();
  void startWalletRescan(const QString& statusText);
  bool isInputUtxoMissingError(const QString& errorText) const;
  void handleSpendInputMissing(const QString& errorText);
  QString currentWalletAddressMode() const;
  QString currentReceiveMode() const;
  QString currentSendMode() const;
  void updateWalletAddressModeUi();
  void updateReceiveModeUi();
  void applyPrimaryAddressesToReceiveTab();
  void updateSetAsideNotice(const QJsonObject& walletinfo);  // walletsetaside.h
  void askSetAsideNotice();
  void updateSendModeUi();
  void updateWalletBalanceDisplay();
  void showWalletBalanceUnavailable(bool transientCatchUp = false);
  void showWalletUnavailableBanner();
  void askWalletCatchUp();
  // The node's own block and header heights, from whichever reply last
  // reported them. A wallet that catches up while the node is still far
  // behind is making progress, not failing.
  void noteNodeChainHeights(int blocks, int headers);
  bool nodeStillSyncing() const;
  // "⏬ Syncing: x% (blocks / headers)", plus the recent block rate once known.
  QString syncProgressText(int blocks, int headers) const;
  // The balance is stale because of the catching-up answer, and the node is
  // still syncing: progress, not a failure.
  bool walletCatchUpIsProgress() const;
  void forgetWalletCatchUp(bool walletChanged);
  void refreshShieldedBalanceSummary();
  void refreshConfidentialWalletState();
  bool collectSendForm(QString& recipient,
                       QString& amountText,
                       double& amount,
                       double& feeRate,
                       bool requireUnlocked);
  void startHardwareWalletSendFlow(const QString& recipient,
                                   const QString& amountText,
                                   double amount,
                                   double feeRate);
  void clearPendingHardwareWalletSend();
  void handleHardwareWalletBroadcast(const QString& txid, bool linkedSendFlow);

  RpcClient* rpc_;
  ChangeAddressManager* changeAddrMgr_;
  TransactionTracker* txTracker_;
  AdvisoryBannerQueue* bannerQueue_;
  QString activeReservationId_;  // Phase 6: tracks in-flight send reservation
  ConnectionManager* connectionMgr_;  // Bulletproof connection management
#ifdef DIN_EXPERIMENTAL_FEATURES
  WebSocketClient* ws_;
#endif
  QTimer* refreshTimer_;
  
  // Status bar
  QLabel* lblConnectionStatus_;
  QLabel* lblNetworkInfo_;       // Network chain (mainnet/testnet/regtest) + RPC/WS ports
  QLabel* lblDaemonVersion_;
  QLabel* lblDbHealth_;
  QLabel* lblErrorMessage_;      // Dedicated error message display at bottom
  
#ifdef HAVE_QT_QUICK
  // Mining pane (QML) - only if Qt Quick is available
  RpcHelper* rpcHelper_;
  QQuickWidget* miningWidget_;
#endif
  
  // Overview tab
  class InfoRow* lblHeight_;
  class InfoRow* lblHeaders_;
  QLabel* lblSyncProgress_;
  class InfoRow* lblConnections_;
  class InfoRow* lblMempool_;  // Overview mempool stats (kept for metrics export; card shows Mempool)
  class InfoRow* lblPhase_;
  class InfoRow* lblSupply_;
  class InfoRow* lblReward_;

  // Monitoring Dashboard widgets (Overview bottom half)
  dinero::qt::OverviewConnectivityCard* overviewConnectivityCard_ = nullptr;
  bool overviewRelayRpcSupported_ = true;
  QLabel* lblOverviewReachability_ = nullptr;
  QLabel* lblOverviewContribution_ = nullptr;
  QLabel* lblOverviewConnectivity_ = nullptr;
  bool overviewDirectReachable_ = false;
  bool overviewTorActive_ = false;
  bool overviewRelayActive_ = false;
  bool overviewNetworkActive_ = false;
  int overviewInboundPeers_ = 0;
  QProgressBar* cpuProgressBar_;
  QLabel* lblCpuUsage_;
  QLabel* lblCpuTemp_;
  QLabel* lblPowerStatus_;
  QLabel* lblLocalHashrate_;
  QLabel* lblNetworkHashrate_;
  QLabel* lblMinerModeOverview_;
  QLabel* lblGpuBackendOverview_;
  QLabel* lblGpuDeviceOverview_;
  QLabel* lblGpuLoadOverview_;
  QLabel* lblGpuMemoryOverview_;
  QLabel* lblGpuThermalsOverview_;
  QLabel* lblMempoolSize_;
  QLabel* lblMempoolBytes_;
  QString errorMessageMethod_;  // call whose failure the error bar shows
  QLabel* lblMempoolFeeRate_ = nullptr;
  QLabel* lblMempoolFeeRange_ = nullptr;
  QLabel* lblMempoolOldest_ = nullptr;
  QLabel* lblMempoolEmpty_ = nullptr;
  QTableWidget* tblMempoolOverview_ = nullptr;
  QSet<QString> overviewMempoolTxids_;
  bool overviewMempoolInitialized_ = false;
  bool overviewNodeSynced_ = false;
  QLabel* lblPeersCount_;
  QLabel* lblPeersStatus_;
  QTableWidget* tblPeersOverview_;
  QTextEdit* txtAlerts_;
  bool orchardStorageUpgradeAlertShown_ = false;

  // The node's validation in detail, shown in the My node window
  QLabel* lblUtreexoHealth_ = nullptr;
  QLabel* lblUtreexoRole_ = nullptr;
  QLabel* lblUtreexoState_ = nullptr;
  QLabel* lblUtreexoStorage_ = nullptr;
  QLabel* lblPqOverviewRatio_ = nullptr;
  QLabel* lblPqOverviewUtxos_ = nullptr;
  QLabel* lblPqOverviewScheme_ = nullptr;

  // Explorer tab — Recent Blocks
  QTableWidget* tblRecentBlocks_ = nullptr;

  // Live Dashboard widgets
  QLabel* lblWsStatus_;  // WebSocket connection status
  QTableWidget* tblLiveEvents_;  // Live events feed (blocks + transactions)
  
  // Wallet tab
  QLineEdit* edtAddress_;
  QPushButton* btnNewAddress_;
  QPushButton* btnValidate_;
  QPushButton* btnCopy_;
  class QComboBox* cmbWalletAddressMode_ = nullptr;
  QLabel* lblReceivePathHint_ = nullptr;
  QLabel* lblBalance_;
  QLabel* lblBalanceScope_ = nullptr;
  QPushButton* btnCopyOldWallet_ = nullptr;
  // v7 PQ health indicator
  QLabel* lblPqRatio_ = nullptr;
  class QProgressBar* barPqRatio_ = nullptr;
  QLabel* lblTotalWalletBalance_ = nullptr;
  QLabel* lblTransparentTaprootBalance_ = nullptr;
  QLabel* lblTransparentP2mrBalance_ = nullptr;
  QLabel* lblShieldedBalance_ = nullptr;
  QPushButton* btnConsolidate_ = nullptr;
  int cachedUtxoCount_ = 0;
  QJsonObject pendingConsolidateParams_;
  bool consolidationInFlight_ = false;
  QTextEdit* txtValidation_;
  
  // Send tab — two-axis: Action (transfer/contract/convert) x Visibility (public/confidential/private)
  class QComboBox* cmbSendAction_ = nullptr;      // Step 1: what are you doing?
  class QComboBox* cmbSendMode_ = nullptr;         // Hidden: mirror of cmbSendAction_ ("public_transfer" / "public_contract")
  QLineEdit* edtRecipient_ = nullptr;
  QLineEdit* edtAmount_ = nullptr;
  QLineEdit* edtFee_ = nullptr;
  class QComboBox* cmbFeePreset_ = nullptr;
  QPushButton* btnSend_ = nullptr;
  QPushButton* btnHardwareWalletSend_ = nullptr;
  QPushButton* btnUseMax_ = nullptr;
  QLabel* lblSendStatus_ = nullptr;
  QLabel* lblEstimatedFee_ = nullptr;
  QTextEdit* txtSendResult_ = nullptr;
  HardwareWalletWidget* hardwareWalletWidget_ = nullptr;

  // Fee estimation cache (rc8): wallet.estimatefee response is stored here so
  // that collectSendForm() can apply the preset-driven rate to the actual send
  // call. Unit: una/vB (matching dinerod's wallet.estimatefee output and the
  // edtFee_ placeholder). 0.0 = not yet estimated; trigger an estimate before
  // sending.
  double currentEstimatedFeeRate_ = 0.0;
  int    currentEstimatedFeeBlocks_ = 0;

  // Contract template widgets (Phase 2: Private Contract path)
  QGroupBox* contractGroup_ = nullptr;
  class QComboBox* cmbContractTemplate_ = nullptr;
  class QStackedWidget* contractTemplateStack_ = nullptr;
  QWidget* contractVaultPage_ = nullptr;
  QWidget* contractConditionalPage_ = nullptr;  // Conditional Vault (CTV + CHECKSIG)
  QWidget* contractTimelockPage_ = nullptr;
  QWidget* contractPayrollPage_ = nullptr;
  QWidget* contractCustomPage_ = nullptr;
  QLineEdit* edtRecoveryPubkey_ = nullptr;      // Recovery key for conditional vault
  class QSpinBox* spnTimelockDuration_ = nullptr;
  class QComboBox* cmbTimelockUnit_ = nullptr;
  ChainTiming chainTiming_;
  void requestMiningRewards(bool force = false);
  void updateMiningRewards(const QJsonArray& rewards);
  void showMiningRewardsWaiting();
  void showMiningRewardsUnavailable();
  QString miningRewardsReplyAlias() const;
  class NetworkPulse* networkPulse_ = nullptr;  // the live row of Overview
  class RewardSteps* rewardSteps_ = nullptr;
  QLabel* lblHalvingNote_ = nullptr;
  QLabel* lblMiningSpeed_ = nullptr;
  QLabel* lblMiningUnit_ = nullptr;
  QLabel* lblMiningNote_ = nullptr;
  double overviewLocalHashrate_ = 0.0;
  void openBlockInExplorer(const QString& hash);
  static constexpr int kRecentPayments = 5;
  void requestRecentPayments(bool force = false);
  void updateRecentPayments(const QJsonArray& transactions);
  void recentPaymentsRefused(const QString& message);
  QString recentPaymentsReplyAlias() const;
  class QLabel* lblRecentPayments_ = nullptr;
  QVector<class QLabel*> recentPaymentCells_;  // row by row: when, type, amount, status
  int recentPaymentsRequestedHeight_ = -1;
  qint64 recentPaymentsRequestedAtMs_ = 0;
  bool recentPaymentsFromAll_ = false;  // the node is older and cannot leave out rewards
  void createValidationValues();
  QWidget* validationPage();  // for the My node window
  MiningBlockSources miningBlockSources_;
  QJsonArray miningHistory_;
  bool miningHistoryReady_ = false;
  QVector<MiningPayout> miningPayouts_;
  QHash<QString, QString> verifiedMiningBlocks_;  // confirmed coinbase txid -> block hash
  QVector<int> pendingPayoutChecks_;
  QString payoutCheckAlias_;
  QString payoutBlockHash_;
  quint64 payoutCheckSerial_ = 0;
  QString earningsAddress() const;
  QString earningsLabelKey(const QString& txid) const;
  void rememberMiningBlock(int height, const QString& hash, RewardOrigin origin);
  void resetMiningEarnings();
  void refreshMiningEarnings();
  void checkNextPayout();
  void handlePayoutCheck(const QString& method, const QJsonValue& result);
  void publishMiningEarnings();
  void showMiningEarnings();
  bool importPoolBlocks(const QByteArray& bytes);
  class QLabel* lblRewardsHeadline_ = nullptr;
  class QLabel* lblRewardsPeriod_ = nullptr;
  class QLabel* lblRewardsMaturing_ = nullptr;
  class QLabel* lblRewardsLastFound_ = nullptr;
  int miningRewardsRequestedHeight_ = -1;
  qint64 miningRewardsRequestedAtMs_ = 0;
  qint64 miningRewardsVerifiedAtMs_ = 0;
  bool miningRewardsVerifiedAny_ = false;
  QString miningRewardsVerifiedMaturing_;
  QString miningRewardsVerifiedLastFound_;
  quint64 miningRewardsScopeGeneration_ = 0;
  quint64 maxAmountScopeGeneration_ = 0;  // the wallet that "Max" was pressed for
  class UpgradeBanner* upgradeBanner_ = nullptr;
  class UpdateChecker* updateChecker_ = nullptr;
  QString latestReleaseTag_;
  UpgradePolicy::Notice upgradeNotice_;
  std::optional<quint32> nodeReleaseHeight_;
  QTableWidget* tblPayrollRecipients_ = nullptr;
  QLabel* lblPayrollTotal_ = nullptr;
  QLineEdit* edtCustomScript_ = nullptr;
  QLabel* lblCustomScriptWarning_ = nullptr;

  // Contracts management tab (Phase 4)
  QTableWidget* tblContracts_ = nullptr;
  QLabel* lblContractsSummary_ = nullptr;
  QLabel* lblContractsEmpty_ = nullptr;
  bool pendingContractsRefresh_ = false;
  void refreshContractsList();
  void updateContractsTable(const QJsonValue& txList);
  void updateContractsEmptyState();

  // Covenants tab: public/private toggle and the live review beside the form.
  QPushButton* covenantKindPublic_ = nullptr;
  QPushButton* covenantKindPrivate_ = nullptr;
  QGroupBox* covenantReviewBox_ = nullptr;
  QLabel* lblReviewTemplate_ = nullptr;
  QLabel* lblReviewRecipient_ = nullptr;
  QLabel* lblReviewLocked_ = nullptr;
  QLabel* lblReviewDeliveredName_ = nullptr;
  QLabel* lblReviewDelivered_ = nullptr;
  QLabel* lblReviewFee_ = nullptr;
  QLabel* lblReviewTotal_ = nullptr;
  QLabel* lblReviewRule_ = nullptr;
  QLabel* lblReviewStatus_ = nullptr;
  void updateCovenantReview();

  struct PendingHardwareWalletSend {
    bool active = false;
    QString recipient;
    QString amountText;
    qint64 amountUna = 0;
    QStringList selectedInputOutpoints;
    QMap<QString, qint64> selectedInputAmountsUna;
    QString changeAddress;
    qint64 changeAmountUna = 0;
    qint64 feePaidUna = 0;
  } pendingHardwareWalletSend_;
  
  // Explorer tab
  QLineEdit* edtBlockHash_;
  QPushButton* btnGetBlock_;
  QTextEdit* txtBlockData_;
  QLabel* lblBestBlock_;
  QLabel* lblExplorerSummary_;
  QTableWidget* tblExplorerUTXOs_;
  QLabel* lblExplorerStatus_ = nullptr;
  QLabel* lblExplorerHeight_ = nullptr;
  QLabel* lblExplorerDifficulty_ = nullptr;
  QLabel* lblExplorerHashrate_ = nullptr;
  QLabel* lblExplorerSupply_ = nullptr;
  QTableWidget* tblExplorerTransactions_ = nullptr;
  QTableWidget* tblExplorerInputs_ = nullptr;
  QTableWidget* tblExplorerOutputs_ = nullptr;
  QVector<int> pendingExplorerRecentHeights_;
  /// The Explorer no longer owns a tab — the top bar was full and its
  /// most-looked-at content (latest blocks) now lives on Overview. The
  /// widget is still built exactly as before and shown as its own window
  /// on demand, so search / block / tx / address lookup are all intact.
  QWidget* explorerWindow_ = nullptr;
  /// Overview's "Latest Blocks" card. The Explorer's recent-blocks table
  /// is re-parented into this rather than duplicated, so the existing
  /// population path (updateExplorerRecentBlocks + the getblockhash /
  /// getblock handlers) keeps working untouched.

  QMap<QString, int> explorerRecentBlockRows_;
  QMap<QString, int> explorerBlockTransactionRows_;
  int pendingExplorerRecentHeight_ = -1;
  int explorerLatestBlocksHeight_ = -1;
  QString pendingExplorerHeightLookup_;
  QString pendingExplorerBlockHash_;
  QString pendingExplorerTxLookup_;
  QString pendingExplorerTxFallbackBlockHash_;
  bool pendingExplorerTxAliasTried_ = false;
  QString pendingExplorerAddress_;
  QJsonValue pendingExplorerAddressBalance_;
  QJsonValue pendingExplorerAddressHistory_;
  bool pendingExplorerAddressBalanceReady_ = false;
  bool pendingExplorerAddressHistoryReady_ = false;
  bool explorerAddressBalanceAliasTried_ = false;
  bool explorerAddressHistoryAliasTried_ = false;
  bool explorerAddressScantxFallbackTried_ = false;
  
  // Mining tab
  QLabel* lblMiningPhase_;
  QLabel* lblNextReward_;
  QLabel* lblDifficulty_;
  // lblMempool_ moved to Overview tab (see above)
  QTextEdit* txtMiningInfo_;
  
  // Mining controls
  class QTabBar* miningSource_ = nullptr;
  class QComboBox* cmbMiningMode_ = nullptr;
  QLabel* lblThreads_ = nullptr;
  QPushButton* btnWorkerOptions_ = nullptr;
  QWidget* soloStats_ = nullptr;
  class QProcess* poolBackendProbe_ = nullptr;
  QWidget* poolNotice_ = nullptr;
  QLabel* lblPoolNotice_ = nullptr;
  void setPoolNotice(const QString& message);
  QLabel* lblMinerType_ = nullptr;
  class QComboBox* cmbMinerType_;  // Solo miner engine selection
  QLabel* lblMinerPath_ = nullptr;
  QLineEdit* edtMinerPath_;        // Path to process-based miner/worker binary
  QPushButton* btnBrowseMiner_;    // Browse for miner/worker binary
  QLabel* lblStratumEndpoint_ = nullptr;
  QLineEdit* edtStratumEndpoint_ = nullptr;
  QPushButton* btnLocalStratum_ = nullptr;
  QLabel* lblSv2Endpoint_ = nullptr;
  QLineEdit* edtSv2Endpoint_ = nullptr;
  QLabel* lblSv2Pubkey_ = nullptr;
  QLineEdit* edtSv2Pubkey_ = nullptr;
  class QComboBox* cmbSv2Backend_ = nullptr;
  class QComboBox* cmbSv2RewardMode_ = nullptr;
  QLabel* lblPoolReadout_ = nullptr;
  QLabel* lblAddressRewards_ = nullptr;
  QString poolPayoutAddress_;
  QLineEdit* edtMiningAddress_;
  QLabel* lblStratumIdentity_;
  QLineEdit* edtMiningThreads_;
  QPushButton* btnStartMining_;  // v0.14.0.4: Single toggle button (Start ↔ Stop)
  QPushButton* btnStopMining_;   // Legacy - kept for compatibility, hidden in UI
  QPushButton* btnUseWalletAddr_;  // "Use Wallet" button for mining address
  bool miningWalletAddressPending_ = false;
  QString miningWalletAddressRequestWallet_;
  QString miningWalletAddressPriorText_;
  QLabel* lblMiningStatus_ = nullptr;
  QLabel* lblMiningReadiness_ = nullptr;
  QLabel* lblHashrate_;
  bool isMining_ = false;  // v0.14.0.4: Track mining state for toggle button
  bool externalMinerStopRequested_ = false;
  QString activeMinerType_ = "none";  // "internal", "stratum_worker", "external", "gpu", "daemon", or "none"

public:
  // Public accessors for the Cmd+K dashboard. Read-only snapshot of the
  // qt-app-side state the daemon doesn't expose.
  bool    isMiningLocal()     const { return isMining_; }
  QString activeMinerType()   const { return activeMinerType_; }
  double  currentHashrate()   const { return mining_stats_.current_hashrate; }
  // Wall-clock seconds since this MainWindow was constructed. Daemon has no
  // getuptime method on this build, so the dashboard uses app uptime as the
  // user-visible "I've been on the network for X" signal.
  qint64  appUptimeSeconds()  const;
private:
  qint64  app_started_at_ms_ = 0;  // set in ctor
  // setupUI() connects QTabWidget::currentChanged before it constructs the
  // Mining tab. Adding the first tab emits that signal synchronously, so this
  // must be null until the mining output widget exists.
  QTextEdit* txtMiningOutput_ = nullptr;
  // Mining output text size: - / + in its top-right corner and Cmd -/+/=.
  int miningOutputFontPx_ = 10;
  quint32 miningHashColorRgb_ = 0x00ff00;
  QPushButton* btnMiningZoomOut_ = nullptr;
  QPushButton* btnMiningZoomIn_ = nullptr;
  void applyMiningOutputFontSize(int px);
  QTabWidget* mainTabs_ = nullptr;
  QWidget* sendComposer_ = nullptr;
  QGroupBox* sendFormGroup_ = nullptr;
  bool composerContractDraft_ = false;
  bool sendSubmissionPending_ = false;
  QString paymentRecipientDraft_, paymentAmountDraft_;
  QString covenantRecipientDraft_, covenantAmountDraft_;
  QVBoxLayout* sendComposerHome_ = nullptr;
  QVBoxLayout* covenantComposerHome_ = nullptr;
  QWidget* miningTabWidget_ = nullptr;
  QWidget* miningInfoGroup_ = nullptr;
  QWidget* miningControlsGroup_ = nullptr;
  QLabel* lblMiningOutputSection_ = nullptr;
  QGraphicsColorizeEffect* miningInfoDimEffect_ = nullptr;
  QGraphicsColorizeEffect* miningControlsDimEffect_ = nullptr;
  QGraphicsColorizeEffect* miningOutputLabelDimEffect_ = nullptr;
  bool miningFocusDimApplied_ = false;

  // Embedded miner (in-process via dinero-solo-miner library)
  MinerController* minerCtrl_;

  // Mining process (external mode only)
  class QProcess* miningProcess_;
  class QProcess* localStratumProcess_ = nullptr;

  // Daemon process (if started by GUI)
  class QProcess* daemonProcess_;
  bool suppressErrorDialogs_;  // Suppress error dialogs during daemon startup
  bool daemonEverConnected_ = false;
  bool autoStartDaemonAttempted_ = false;
  bool daemonStopRequested_ = false;  // #295: user pressed Stop Daemon — suppress exit dialog
  int daemonLaunchRetries_ = 0;  // auto-retry transient launch races (datadir lock / port held by a slow-exiting prior daemon) before showing the failure dialog

  // Debug console - live log viewer
  dinero::DebugConsole* debugConsole_;

  // DPI Pay/Collect widget
  DpiWidget* dpiWidget_ = nullptr;

  // Bridge and Payments widgets
#ifdef DIN_EXPERIMENTAL_FEATURES
  // BridgeWidget* bridgeWidget_;  // DISABLED - not ready for production
  PaymentsWidget* paymentsWidget_;
  EscrowWidget* escrowWidget_;
  MarketplaceWidget* marketplaceWidget_;
#endif

  // Track C Liquidity Vault — production, not experimental.
  class VaultPanel* vaultPanel_ = nullptr;
  class PoolPanel* poolPanel_ = nullptr;

  // Phase 5 Shielded pool surface. Held as a member so the wallet-switch
  // path can poke it for an immediate refresh; otherwise it would only
  // re-fetch on its 6s tip-poll timer and display stale balance/notes.
  class ShieldedWidget* shieldedWidget_ = nullptr;
  class OrchardWidget* orchardWidget_ = nullptr;  // only with DIN_ENABLE_ORCHARD_UI
  // Wallet page, "Shielded / private": the Orchard balance (fed by the
  // Orchard page) and, only when it holds something, the retired pool.
  QLabel* lblOrchardBalance_ = nullptr;
  QLabel* lblRetiredPoolCaption_ = nullptr;
  std::optional<OrchardDisplay::KnownBalance> cachedOrchard_;
  // Transaction History: how many of the newest rows are asked for.
  int historyCount_ = 200;
  QPushButton* btnShowOlderTxs_ = nullptr;
  QLabel* lblTransactionFooter_ = nullptr;

  // NOTE: Lightning Network moved to separate lightning-main branch (L2)
  // dinero::LightningWidget* lightningWidget_;  // REMOVED for L1 purity

  // Block found image display
  QLabel* lblBlockFoundImage_;
  
  // Mining statistics tracking
  struct MiningStats {
    int blocks_found = 0;
    qint64 mining_started = 0; // QDateTime::currentMSecsSinceEpoch()
    double current_hashrate = 0.0;
    qint64 total_hashes = 0;
    QList<double> hashrate_samples; // Recent samples for averaging
    // SV2 sends per-ack or batched counts. V1 reports a cumulative total.
    qint64 pool_shares_accepted = 0;
    qint64 pool_shares_rejected = 0;
    qint64 sv2_candidates_submitted = 0;
    qint64 sv2_hashrate_updates = 0;
    qint64 sv2_window_bps = -1;
    qint64 sv2_window_shares = 0;
  };
  MiningStats mining_stats_;
  
  // Mining statistics UI
  QLabel* lblBlocksFound_ = nullptr;
  QLabel* lblBlocksCaption_ = nullptr;
  QLabel* lblMiningUptimeCaption_ = nullptr;
  QLabel* lblMiningUptime_ = nullptr;
  QLabel* lblCurrentHash_ = nullptr;
  QLabel* lblMiningHeight_ = nullptr;
  QLabel* lblMiningDifficulty_ = nullptr;
  QLabel* lblTotalHashes_ = nullptr;
  
  QTimer* miningStatsTimer_; // Update stats every second
  QTimer* miningFocusDimTimer_; // Delayed dimming when mining tab is active
  QTimer* miningCinematicTimer_; // Cinematic matrix background while mining
  quint64 miningCinematicFrame_ = 0;
  MiningCinema* miningCinema_ = nullptr;
  bool miningLogOnly_ = false;
  int miningCinemaFps_ = 12;
  bool immersiveTimer_ = false;
  QElapsedTimer miningCinemaClock_;
  qint64 nextMiningSampleMs_ = 0;
  qint64 sv2JobHeight_ = 0;
  bool sv2SeparateHeight_ = false;
  bool poolChannelOpen_ = false;
  void resetPoolSession();
  void addMiningSample(quint32 nonce, const QString& hash, const QString& fields);
  struct MiningHashSample {
    quint32 nonce = 0;
    QString hash;
    QString headerFields;
    QStaticText renderedLine;
    bool blockFound = false;
    qint64 highlightUntilMs = 0;
  };
  QVector<MiningHashSample> miningHashSamples_;
  bool miningFoundPendingTemplate_ = false;
  QString miningSessionHeader_;
  QLabel* miningHashOverlay_ = nullptr;
  QHash<QString, quint64> transientMiningErrorGenerations_;
  struct MiningSessionFind {
    int height = 0;
    QString hash;
    QString merkleRoot;
    QString utreexoRoot;
    quint32 nonce = 0;
    quint32 difficultyBits = 0;
  };
  QVector<MiningSessionFind> miningSessionFinds_;
  QPushButton* btnMiningSessionFinds_ = nullptr;
  QWidget* miningSessionCountGroup_ = nullptr;
  QLabel* lblMiningSessionCount_ = nullptr;
  QLabel* mottoTickerLabel_ = nullptr;
  void updateMiningStats();
  void updateMiningRuntimeLabel();
  void updateMiningStatsRPC();  // Phase Y: Poll integrated CPU miner
  void handleExternalMinerStats(const QJsonObject& stats);  // Display verifiable protocol events
  void parseMiningOutput(const QString& line);

  // Image-based mining status helpers
  void showBlockFoundImage();
  void showBlockRejectedImage();
  QPixmap createRejectedImage(const QPixmap& baseImage);
  
  // Daemon control
  QPushButton* btnStartDaemon_;
  QPushButton* btnStopDaemon_;
  QLineEdit* edtDaemonPath_;        // Path to dinerod binary
  QPushButton* btnBrowseDaemon_;    // Browse for dinerod binary

  // Wallet lock/unlock (single toggle button with status in text)
  QPushButton* btnWalletLock_;
  QLabel* walletLockState_ = nullptr;
  QFrame* recoveryReminder_ = nullptr;  // "your recovery words are not confirmed" (recoverywordspolicy.h)
  QFrame* setAsideNotice_ = nullptr;  // records removed when a recovered wallet was set up (walletsetaside.h)
  QLabel* lblSetAsideNotice_ = nullptr;
  QString setAsideSeenKey_;
  QString setAsideNoticeKnownFor_;  // wallet whose notice has come: stop asking
  QString setAsideAskedFor_;
  qint64 setAsideAskedAtMs_ = 0;
  QLabel* lblRestoreRecovery_ = nullptr;  // lasting restore status (walletnameutils.h restoreRecoveryNotice)
  QSet<QString> restoreCompleteShown_;  // wallets whose completed restore is shown this session
  bool restoreStatusUnfinished_ = false;  // the open wallet's restore is not finished: keep asking
  QPushButton* btnEncryptWallet_;
  class QComboBox* cmbWalletSelector_;
  QPushButton* btnLoadWallet_;
  QPushButton* btnRenameWallet_ = nullptr;
  // Each wallet's BIP32 master fingerprint (from wallet.listwallets and the
  // open wallet's wallet.getinfo), shown next to the selector.
  QHash<QString, QString> walletFingerprints_;
  QLabel* lblWalletFingerprint_ = nullptr;
  void updateWalletFingerprintLabel();
  // After the node renamed a wallet: moves the app's own per-wallet state
  // to the new name and refreshes the wallet list.
  void handleWalletRenamed(const QJsonObject& result);
  // Shows a wallet that the node has open already.
  void adoptOpenWallet(const QString& walletName, const QString& fingerprint);
  void unlockWallet(const QString& password, bool quiet = false);
  QPushButton* btnRescanWallet_;
  QLabel* lblWalletName_;           // Shows active wallet name
  bool singleWalletMode_;
  bool autoLoadDefaultAttempted_;
  bool walletUnlocked_;
  bool walletRescanning_;           // Track if blockchain rescan is active
  bool walletReorgInfoSupported_ = true;
  bool walletSwitchInFlight_;
  QString pendingWalletOpenName_;
  QString confirmedWalletOpenName_;
  bool confirmedWalletOpenUnlocked_ = false;
  bool shuttingDown_;
  QTimer* safeModeRescanRetryTimer_;
  int safeModeRescanRetryAttempts_;
  bool safeModeRescanRetryScheduled_;
  QTimer* unlockCountdownTimer_;    // Timer for unlock countdown display
  int unlockSecondsRemaining_;      // Seconds until auto-lock
  QString currentWalletName_;       // Name of current wallet

  // Primary addresses cached from wallet.getinfo (deterministic from seed)
  QString cachedPrimaryAddress_;         // Transparent (din1p / din1r)

  // Receive tab (address list)
  QTableWidget* tblAddresses_;
  QLabel* lblAddressListStatus_ = nullptr;
  QPushButton* btnDeriveAddress_;
  class QComboBox* cmbReceiveMode_ = nullptr;
  QPushButton* btnLoadAllAddresses_ = nullptr;
  class QCheckBox* chkHideZeroBalance_;
  void onAddressLabelDoubleClicked(int row, int column);
  void onAddressLabelChanged(QTableWidgetItem* item);
  bool labelEditInProgress_;  // Prevent re-entrancy during label save

  // Transactions tab (history)
  QTableWidget* tblTransactions_;
  QLabel* lblTransactionListStatus_ = nullptr;
  class QComboBox* cmbTxTypeFilter_ = nullptr;
  void loadTransactionHistory();
  void updateTransactionTable(const QJsonArray& transactions);
  
  // UTXOs tab
  void requestUtxoRefresh(bool explicitRefresh = false);
  bool isUtxoTabActive() const;
  void renderUtxoPage();
  void updateUTXOTable(const QJsonArray& utxos);
  QWidget* utxoTabWidget_ = nullptr;
  QTableWidget* tblUTXOs_ = nullptr;
  QLabel* lblUtxoPage_ = nullptr;
  QPushButton* btnPrevUtxoPage_ = nullptr;
  QPushButton* btnNextUtxoPage_ = nullptr;
  QJsonArray cachedUtxos_;
  int currentUtxoPage_ = 0;
  bool utxoRequestPending_ = false;

  // Network verification
  QLabel* lblNetworkWarning_;  // Warning banner for wrong network
  QString expectedGenesisHash_;  // Production genesis hash
  QString detectedChain_;  // Detected network chain name (main/test/regtest)
  bool networkVerified_;  // Track if network has been verified

  // Node Status Pill (getblockchaininfo, getnetworkinfo, getmempoolinfo)
  QLabel* lblNodeChain_;        // Chain name (main/test/regtest)
  QLabel* lblNodeHeight_;       // Current block height
  QLabel* lblNodePeers_;        // Peer count
  QLabel* lblNodeMempool_;      // Mempool tx count
  QLabel* lblNodeSyncStatus_;   // Sync status (synced/syncing)

  // Peer Table tab
  QTableWidget* tblPeers_;      // Peer list table
  QPushButton* btnRefreshPeers_;
  QPushButton* btnDisconnectPeer_;
  QPushButton* btnBanPeer_;
  QPushButton* btnReconnectAllPeers_;
  QPushButton* btnCopyNetworkDiagnostics_;
  QLabel* lblPeerSummary_;
  QLabel* lblPeerReachability_;
  QLabel* lblPeerPortMapping_;
  QLabel* lblPeerRelay_;
  QLabel* lblPeerAdvertised_;
  QLabel* lblPeerReachabilityAdvice_;

  // Block Template Viewer tab
  QTextEdit* txtBlockTemplate_; // Block template JSON display
  QPushButton* btnRefreshTemplate_;
  QLabel* lblTemplateHeight_;
  QLabel* lblTemplateTxCount_;
  QLabel* lblTemplateFees_;
  QLabel* lblTemplateDifficulty_;

  // QR Code generator
  QLabel* lblQRCode_;           // QR code image display
  QPushButton* btnGenerateQR_;
  QLineEdit* edtQRAddress_;     // Address to encode

  // Address book (for CSV import/export)
  QPushButton* btnImportCSV_;
  QPushButton* btnExportCSV_;

  // Daemon log file monitoring
  QFileSystemWatcher* daemonLogWatcher_;
  QString daemonLogPath_;
  qint64 lastDaemonLogPos_;
  void onDaemonLogChanged();
  void readNewDaemonLogLines();

  // Utreexo proof-service diagnostics tab
  QLabel* lblBridgeStatus_ = nullptr;
  QLabel* lblBridgeSummary_ = nullptr;
  QLabel* lblBridgeRequests_ = nullptr;
  QLabel* lblBridgeQueue_ = nullptr;
  QLabel* lblBridgeCacheHits_ = nullptr;
  QLabel* lblBridgeCacheMisses_ = nullptr;
  QLabel* lblBridgeHitRate_ = nullptr;
  QLabel* lblBridgeBlockEntries_ = nullptr;
  QLabel* lblBridgeTxEntries_ = nullptr;
  QLabel* lblBridgeIndexed_ = nullptr;
  QLabel* lblBridgeEvictions_ = nullptr;
  QLabel* lblBridgeWorkers_ = nullptr;
  QLabel* lblBridgeActiveGens_ = nullptr;
  QLabel* lblBridgeLatency_ = nullptr;
  QLabel* lblBridgeQueueWait_ = nullptr;
  QLabel* lblBridgePriority_ = nullptr;
  QLabel* lblBridgeTasks_ = nullptr;

  // AI Assistant
  AiPanel* aiPanel_ = nullptr;
  dinero::qt::dashboard::CmdKPanel* cmdKPanel_ = nullptr;
  AiStatusStrip* aiStatusStrip_ = nullptr;
  QShortcut* aiToggleShortcut_ = nullptr;
  void onToggleAiPanel();

  // Cached RPC state for AI status strip
  int cachedHeight_ = 0;
  int cachedHeaders_ = 0;
  int cachedPeerCount_ = 0;
  QJsonObject cachedNetworkInfo_;
  double cachedBalance_ = 0.0;
  double cachedTransparentBalance_ = 0.0;
  void requestWalletBalance();
  bool recoveredProfile_ = false;
  bool checkingRecoveredHistory_ = false;
  bool recoveryStatusPending_ = false;
  bool recoveryBalancePending_ = false;
  bool walletBalanceAccepted_ = false;
  bool walletBalanceUnavailable_ = false;
  // Set only when the balance went stale on the catching-up answer.
  bool walletStaleFromCatchUp_ = false;
  dinero::qt::SyncRate syncRate_;
  int nodeBlocks_ = -1;
  int nodeHeaders_ = -1;
  // How far a wallet that is catching up has got (wallet.getsyncstate), while
  // its balance is refused. Never kept across a wallet switch.
  std::optional<WalletCatchUp::Progress> walletCatchUp_;
  QTimer* walletCatchUpTimer_ = nullptr;
  bool walletCatchUpInFlight_ = false;
  bool walletCatchUpDiscardNext_ = false;
  bool walletRecoveryUnlockNeeded_ = false;
  qint64 walletBalanceVerifiedAtMs_ = 0;
  bool walletSendReady_ = false;
  bool walletTransparentV3SendReady_ = false;
  bool walletIsOld_ = false;  // from before private accounts (wallet_scope legacy_transparent_only)
  bool legacyShieldedBalanceUnsupported_ = false;
  QString walletSendUnavailableReason_ = "Waiting for a current wallet balance";
  double cachedP2mrBalance_ = 0.0;
  double cachedShieldedBalance_ = 0.0;
  bool cachedShieldedRetired_ = false;
  QString pendingPublicText_; // Advisory, never included in the spendable balance.
  double cachedMiningBalance_ = 0.0;
  bool cachedMiningActive_ = false;
  QString lastMiningReadinessFingerprint_;
  double cachedHashrate_ = 0.0;
  double cachedNetworkHashrate_ = 0.0;
  bool cachedBridgeActive_ = false;
  int cachedProofCacheEntries_ = 0;
  bool overviewGpuStatsAvailable_ = false;
  double overviewGpuDeviceUtilization_ = 0.0;
  double overviewGpuRendererUtilization_ = 0.0;
  double overviewGpuTilerUtilization_ = 0.0;
  qint64 overviewGpuMemoryInUse_ = 0;
  qint64 overviewGpuMemoryAllocated_ = 0;
  bool overviewGpuTempAvailable_ = false;
  double overviewGpuTempC_ = 0.0;
  bool overviewGpuFanAvailable_ = false;
  qint64 overviewGpuFanRpm_ = 0;
  QString overviewGpuThermalReason_;
  QString overviewGpuBackend_;
  QString overviewGpuDevice_;
  int overviewGpuDeviceCount_ = 0;
  bool overviewGpuTelemetrySeen_ = false;
};
