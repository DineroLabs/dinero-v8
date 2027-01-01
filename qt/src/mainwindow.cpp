#include "wraprow.h"
#include "walletnameutils.h"
#include "recoverywordspolicy.h"
#include "privatecovenantwidget.h"
#include "covenantformpolicy.h"
#include "build_identity.h"
#include "updatechecker.h"
#include "upgradebanner.h"
#include "portcheck.h"
#include "chromestyle.h"
#include "segwitaddress.h"
#include "miningrewards.h"
#include "inforow.h"
#include "scoreboardlabel.h"
#include "mainwindow.h"
#include "walletstartup.h"
#include <QSignalBlocker>
#include "walletnameutils.h"
#include "walletrename.h"
#include "oldwalletcopy.h"
#include "bordercomet.h"
#include "desktopstyle.h"
#include "desktopshell.h"
#include "networkpulse.h"
#include "rewardsteps.h"
#include "miningcinema.h"
#include "miningdropdown.h"
#include "poolmining.h"
#include "daemonlifetime.h"
#include "daemonoutput.h"
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
#include "orchardwidget.h"
#endif
#if defined(DIN_ENABLE_SWAP_UI) && DIN_ENABLE_SWAP_UI
#include "swapwidget.h"
#include "portfoliowidget.h"
#endif
#include "miningsessionstatus.h"
#include "peerheightsemantics.h"
#include "peerdisplayname.h"
#include "responsiveuipolicy.h"
#include "transactiontypedisplay.h"
#include "walletbackuplock.h"
#include "rpcclient.h"
#include "rpcconnectionpolicy.h"
#include <QMenu>
#include <QMenuBar>
#include <QAction>
#include <QStandardItemModel>
#include "changeaddressmanager.h"
#include "transactiontracker.h"
#include "paymentfinality.h"
#include "advisorybanner.h"
#include "walletwizard.h"
#include "qrcodegen.h"
#include "QrUtil.h"
#include "hardwarewalletwidget.h"  // Hardware wallet support (production-ready)
#include "dpiwidget.h"             // DPI Pay/Collect
#include "aipanel.h"
#include "cmdkpanel.h"
#include "overviewconnectivitycard.h"
#include "scrollsupport.h"
#include "i18n.h"
#include "apprestart.h"
// AI panel uses ClaudeProcess (no more AiTools)
#include "aistatusstrip.h"
#include <solo_miner/chain_identity.h>

#ifdef DIN_EXPERIMENTAL_FEATURES
#include "websocketclient.h"
// #include "bridgewidget.h"  // DISABLED - not ready for production
#include "paymentswidget.h"
#include "escrowwidget.h"
#include "marketplacewidget.h"
#endif

// Track C — production, included unconditionally.
#include "poolpanel.h"
#include "vaultpanel.h"
#include "shieldedwidget.h"

// NOTE: Lightning Network moved to separate lightning-main branch (L2)
// #include "lightningwidget.h"  // REMOVED for L1 purity
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTextEdit>
#include <QTableWidget>
#include <QTabWidget>
#include <QTabBar>
#include <QIcon>
#include <QTimer>
#include <QPointer>
#include <QUuid>
#include <QThread>
#include <QGroupBox>
#include <QScrollArea>
#include <QClipboard>
#include <QCollator>
#include <QCursor>
#include <QApplication>
#include <QScreen>
#include <QGuiApplication>
#include <QMessageBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFont>
#include <QJsonDocument>
#include <QProcess>
#include <QTcpSocket>
#include <QSpinBox>
#include <QProgressBar>
#include <QStandardPaths>
#include <QComboBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QTextCursor>
#include <QTextBlock>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QInputDialog>
#include <QHeaderView>
#include <QButtonGroup>
#include <QTableWidgetItem>
#include <QGridLayout>
#include <QFileDialog>
#include <QDateTime>
#include <QTimeZone>
#include <QDesktopServices>
#include "swaplaunchpolicy.h"
#include "servicediscoverydialog.h"
#include "sendmaxpolicy.h"
#include "portmappolicy.h"
#include <QSettings>
#include <QShortcut>
#include <QKeyEvent>
#include <QLocale>
#include <QUrl>
#include <QFileInfo>
#include <QGraphicsColorizeEffect>
#include <QHash>
#include <QSet>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPolygonF>
#include <QRandomGenerator>
#include <QScrollBar>
#include <QStyle>
#include <QFontDatabase>
#include <QFocusEvent>
#include <QResizeEvent>
#include <QThread>
#include <QStackedWidget>
#include <cmath>
#include <algorithm>
#include <limits>
#include <memory>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

#ifdef HAVE_QT_QUICK
#include "rpchelper.h"
#include <QQuickWidget>
#include <QQmlContext>
#endif

namespace {

// Show the same small scoreboard digits as Run until the user edits the thread
// count. Focusing the field restores normal editable text and the caret.
class ScoreboardNumberEdit final : public QLineEdit {
public:
  explicit ScoreboardNumberEdit(const QString& value, QWidget* parent = nullptr)
      : QLineEdit(value, parent), display_(new MiningScoreboardLabel(value, this)) {
    display_->setGlyphScale(0.75);
    display_->setFitToWidth(true);
    display_->setAlignment(Qt::AlignCenter);
    display_->setStyleSheet(
        "QLabel { color: #c2cbd2; background: transparent; } "
        "QLabel:disabled { color: #747e86; }");
    display_->setAttribute(Qt::WA_TransparentForMouseEvents);
    connect(this, &QLineEdit::textChanged, display_, &QLabel::setText);
  }

  void setControlStyleSheet(const QString& style) {
    baseStyle_ = style;
    refreshDisplay();
  }

protected:
  void resizeEvent(QResizeEvent* event) override {
    QLineEdit::resizeEvent(event);
    display_->setGeometry(rect().adjusted(1, 1, -1, -1));
  }

  void focusInEvent(QFocusEvent* event) override {
    QLineEdit::focusInEvent(event);
    refreshDisplay();
  }

  void focusOutEvent(QFocusEvent* event) override {
    QLineEdit::focusOutEvent(event);
    refreshDisplay();
  }

private:
  void refreshDisplay() {
    const bool editing = hasFocus();
    display_->setVisible(!editing);
    QLineEdit::setStyleSheet(baseStyle_ + (editing ? QString() :
        QStringLiteral(" QLineEdit { color: transparent; }")));
  }

  MiningScoreboardLabel* display_;
  QString baseStyle_;
};

class SessionFindsButton final : public QPushButton {
public:
  using QPushButton::QPushButton;

  QSize sizeHint() const override {
    QSize hint = QPushButton::sizeHint();
    if (layout()) hint.setWidth(qMax(hint.width(), layout()->sizeHint().width() + 2));
    return hint;
  }
};

constexpr int kWalletUnlockTimeoutSeconds = 60 * 60;
constexpr int kStartupWatchdogMs = 5 * 60 * 1000;
QString fullySyncedBadgeText() {
  return QStringLiteral("<img src=\":/ui-icons/sync-ready.png\" width=\"18\" height=\"18\"/> Fully synced!");
}
// A main tab's real name. Narrow windows show icon-only tabs (empty text, name
// in the tooltip), so look tabs up through this, never through tabText().
QString mainTabName(const QTabWidget* tabs, int index) {
  if (index < 0 || index >= tabs->count()) return {};
  const QString key = tabs->widget(index)->property("dineroMainTabKey").toString();
  if (!key.isEmpty()) return key;
  const QString stored = tabs->tabBar()->tabData(index).toString();
  return stored.isEmpty() ? tabs->tabText(index) : stored;
}

int addNamedMainTab(QTabWidget* tabs, QWidget* page, const QIcon& icon,
                    const QString& label, const char* key) {
  page->setProperty("dineroMainTabKey", QString::fromLatin1(key));
  return tabs->addTab(page, icon, label);
}

// CPU mining threads shown when the app starts (the user can change it per session).
constexpr int kDefaultMiningThreads = 2;

enum class NavigationGlyph {
  Dashboard,
  Wallet,
  Document,
  Send,
  Receive,
  Transactions,
  Mempool,
  Link,
  Explorer,
  Hardware,
  Card,
  Pool,
  Shield,
  Mining,
  Settings,
  Proof,
  Peers,
  Template,
  Swap,
};

QPixmap drawNavigationGlyph(NavigationGlyph glyph, const QColor& color) {
  QPixmap pixmap(40, 40);
  pixmap.fill(Qt::transparent);

  QPainter painter(&pixmap);
  painter.setRenderHint(QPainter::Antialiasing, true);
  QPen pen(color, 3.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  painter.setPen(pen);
  painter.setBrush(Qt::NoBrush);

  auto line = [&painter](qreal x1, qreal y1, qreal x2, qreal y2) {
    painter.drawLine(QPointF(x1, y1), QPointF(x2, y2));
  };
  auto rect = [&painter](qreal x, qreal y, qreal w, qreal h, qreal radius = 0.0) {
    painter.drawRoundedRect(QRectF(x, y, w, h), radius, radius);
  };

  switch (glyph) {
    case NavigationGlyph::Dashboard:
      painter.drawArc(QRectF(7, 8, 26, 26), 0, 180 * 16);
      line(20, 21, 28, 14);
      line(9, 29, 31, 29);
      break;
    case NavigationGlyph::Wallet:
      rect(6, 10, 28, 21, 4);
      rect(24, 16, 10, 9, 3);
      painter.drawPoint(QPointF(28, 20.5));
      break;
    case NavigationGlyph::Document:
      line(10, 5, 25, 5); line(25, 5, 32, 12); line(32, 12, 32, 35);
      line(32, 35, 10, 35); line(10, 35, 10, 5); line(25, 5, 25, 13); line(25, 13, 32, 13);
      line(15, 20, 27, 20); line(15, 26, 27, 26);
      break;
    case NavigationGlyph::Send:
    case NavigationGlyph::Receive: {
      // An open tray with an arrow leaving it (Send) or arriving in it (Receive).
      QPainterPath tray;
      tray.moveTo(7, 22);
      tray.lineTo(7, 31);
      tray.quadTo(7, 34, 10, 34);
      tray.lineTo(30, 34);
      tray.quadTo(33, 34, 33, 31);
      tray.lineTo(33, 22);
      painter.drawPath(tray);
      if (glyph == NavigationGlyph::Send) {
        line(20, 24, 20, 6); line(13, 13, 20, 6); line(20, 6, 27, 13);
      } else {
        line(20, 6, 20, 24); line(13, 17, 20, 24); line(20, 24, 27, 17);
      }
      break;
    }
    case NavigationGlyph::Transactions:
      line(9, 10, 31, 10); line(9, 20, 31, 20); line(9, 30, 25, 30);
      painter.drawPoint(QPointF(5, 10)); painter.drawPoint(QPointF(5, 20)); painter.drawPoint(QPointF(5, 30));
      break;
    case NavigationGlyph::Mempool:
      // Three waiting transactions feed into the next block.
      rect(4, 8, 9, 6, 1.5); rect(4, 17, 9, 6, 1.5); rect(4, 26, 9, 6, 1.5);
      line(16, 20, 24, 20); line(21, 17, 24, 20); line(21, 23, 24, 20);
      rect(27, 8, 9, 24, 2);
      break;
    case NavigationGlyph::Swap:
      // Two opposing arrows: one asset goes out, the other comes in.
      line(7, 13, 32, 13); line(26, 7, 32, 13); line(26, 19, 32, 13);
      line(33, 27, 8, 27); line(14, 21, 8, 27); line(14, 33, 8, 27);
      break;
    case NavigationGlyph::Link:
      painter.drawArc(QRectF(5, 12, 18, 16), 45 * 16, 270 * 16);
      painter.drawArc(QRectF(17, 12, 18, 16), 225 * 16, 270 * 16);
      line(14, 20, 26, 20);
      break;
    case NavigationGlyph::Explorer:
      // A block under a magnifying glass.
      painter.drawEllipse(QPointF(17, 17), 12, 12);
      line(25.5, 25.5, 35, 35);
      painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      painter.drawPolygon(QPolygonF{{17, 10}, {23, 13.5}, {23, 20.5},
                                    {17, 24}, {11, 20.5}, {11, 13.5}});
      line(11, 13.5, 17, 17); line(23, 13.5, 17, 17); line(17, 17, 17, 24);
      break;
    case NavigationGlyph::Hardware:
      rect(10, 9, 20, 22, 3); line(15, 5, 15, 9); line(25, 5, 25, 9);
      line(15, 31, 15, 35); line(25, 31, 25, 35); line(15, 20, 25, 20);
      break;
    case NavigationGlyph::Card:
      rect(5, 10, 30, 21, 4); line(6, 17, 34, 17); line(10, 25, 18, 25);
      break;
    case NavigationGlyph::Pool: {
      // A crowd of four: two smaller people at the back, two larger in front.
      // Each front figure first erases what is behind it, so outlines read as
      // people standing in front of each other rather than crossing lines.
      struct Person { QRectF head; QRectF shoulders; };
      const Person backLeft{QRectF(4.5, 6.5, 7, 7), QRectF(1, 15, 14, 14)};
      const Person backRight{QRectF(28.5, 6.5, 7, 7), QRectF(25, 15, 14, 14)};
      const Person frontLeft{QRectF(11, 10, 8, 8), QRectF(6, 21, 18, 18)};
      const Person frontRight{QRectF(21.5, 10, 8, 8), QRectF(16.5, 21, 18, 18)};
      const QPen crowdPen(color, 2.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
      auto drawPerson = [&](const Person& p) {
        painter.setPen(crowdPen);
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(p.head);
        painter.drawArc(p.shoulders, 0, 180 * 16);
      };
      auto clearBehind = [&](const Person& p) {
        painter.save();
        painter.setCompositionMode(QPainter::CompositionMode_Clear);
        painter.setPen(QPen(Qt::black, 4.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::black);
        painter.drawEllipse(p.head);
        painter.drawPie(p.shoulders, 0, 180 * 16);
        painter.restore();
      };
      drawPerson(backLeft);
      drawPerson(backRight);
      clearBehind(frontLeft);
      drawPerson(frontLeft);
      clearBehind(frontRight);
      drawPerson(frontRight);
      break;
    }
    case NavigationGlyph::Shield:
      line(20, 4, 32, 9); line(32, 9, 30, 24); line(30, 24, 20, 35);
      line(20, 35, 10, 24); line(10, 24, 8, 9); line(8, 9, 20, 4);
      break;
    case NavigationGlyph::Mining: {
      // Pickaxe: a straight handle meeting the middle of a curved head with
      // two pointed tips (a filled crescent).
      line(8, 32, 26, 14);
      QPainterPath head;
      head.moveTo(15, 6);
      head.quadTo(33.5, 6.5, 34, 25);    // outer edge, bowing up and right
      head.quadTo(28, 12, 15, 6);        // inner edge, a shallower bow
      painter.save();
      painter.setPen(QPen(color, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      painter.setBrush(color);
      painter.drawPath(head);
      painter.restore();
      break;
    }
    case NavigationGlyph::Settings:
      painter.drawEllipse(QRectF(14, 14, 12, 12));
      painter.drawEllipse(QRectF(7, 7, 26, 26));
      line(20, 3, 20, 8); line(20, 32, 20, 37); line(3, 20, 8, 20); line(32, 20, 37, 20);
      break;
    case NavigationGlyph::Proof:
      painter.drawEllipse(QRectF(5, 5, 30, 30)); line(12, 20, 18, 26); line(18, 26, 29, 13);
      break;
    case NavigationGlyph::Peers:
      painter.drawEllipse(QRectF(15, 5, 10, 10)); painter.drawArc(QRectF(9, 16, 22, 18), 0, 180 * 16);
      line(7, 10, 12, 15); line(33, 10, 28, 15);
      break;
    case NavigationGlyph::Template:
      rect(8, 5, 24, 30, 3); line(14, 13, 26, 13); line(14, 20, 26, 20); line(14, 27, 23, 27);
      break;
  }
  return pixmap;
}

QIcon navigationIcon(NavigationGlyph glyph) {
  QIcon icon;
  icon.addPixmap(drawNavigationGlyph(glyph, QColor("#aeb8c4")), QIcon::Normal, QIcon::Off);
  icon.addPixmap(drawNavigationGlyph(glyph, QColor("#f2f5f8")), QIcon::Selected, QIcon::Off);
  icon.addPixmap(drawNavigationGlyph(glyph, QColor("#d3dbe4")), QIcon::Active, QIcon::Off);
  return icon;
}

QGroupBox* walletLegendGroup(const QString& title, const QPixmap& pixmap) {
  auto* group = new QGroupBox(pixmap.isNull() ? title : QStringLiteral("     ") + title);
  if (!pixmap.isNull()) {
    auto* icon = new QLabel(group);
    icon->setFixedSize(18, 18);
    icon->setPixmap(pixmap.scaled(18, 18, Qt::KeepAspectRatio,
                                  Qt::SmoothTransformation));
    icon->move(16, 0);
    icon->setAttribute(Qt::WA_TransparentForMouseEvents);
  }
  return group;
}

// Temporary product gate: Cmd+K should expose only My Node Dashboard while
// the AI assistant surface is parked for release polish.
constexpr bool kShowAiAssistantPanel = false;

QString defaultDineroDataDir() {
#if defined(Q_OS_WIN)
  const QString appdata = qEnvironmentVariable("APPDATA");
  if (!appdata.isEmpty()) {
    return QDir::fromNativeSeparators(appdata + "/Dinero");
  }
  return QDir::homePath() + "/Dinero";
#elif defined(Q_OS_MAC)
  return QDir::homePath() + "/Library/Application Support/Dinero";
#else
  return QDir::homePath() + "/.dinero";
#endif
}

bool isTransparentDineroAddress(const QString& address) {
  return address.startsWith("din1q") || address.startsWith("tdin1q") || address.startsWith("rdin1q") ||
         address.startsWith("din1p") || address.startsWith("tdin1p") || address.startsWith("rdin1p") ||
         address.startsWith("din1r") || address.startsWith("tdin1r") || address.startsWith("rdin1r");
}

bool isConfidentialDineroAddress(const QString& address) {
  return address.startsWith("dinc1") || address.startsWith("tdinc1") || address.startsWith("rdinc1") ||
         address.startsWith("dina1") || address.startsWith("tdina1") || address.startsWith("rdina1");
}

bool isShieldedDineroAddress(const QString& address) {
  return address.startsWith("dins1") || address.startsWith("tdins1") || address.startsWith("rdins1");
}

bool miningModeNeedsDaemon(const QString& mode) {
  return mode != "pool" && mode != "sv2_pool";
}

constexpr int kPublicSendEstimateVbytes = 250;
constexpr int kPrivateSendEstimateVbytes = 1000;

QString hardwareWalletPsbtTooltip() {
  return QStringLiteral(
      "<b>Dinero transaction in PSBT format</b><br>"
      "A partially signed Dinero transaction encoded using the BIP174 PSBT signing container.");
}

double estimatedFeeDin(double feeRateUnaPerVb, int txSizeVbytes) {
  if (!std::isfinite(feeRateUnaPerVb) || feeRateUnaPerVb <= 0.0 || txSizeVbytes <= 0) {
    return 0.0;
  }
  return (feeRateUnaPerVb * static_cast<double>(txSizeVbytes)) / 1e8;
}

bool isPoolProcessMinerType(const QString& minerType) {
  return minerType == "stratum_worker" ||
         minerType == "sv2_pool" ||
         minerType == "sv2_pool_gpu";
}

double jsonToDouble(const QJsonValue& value) {
  if (value.isString()) {
    return value.toString().toDouble();
  }
  return value.toDouble();
}

// Sorts "Network Peer 10" behind "Network Peer 9".
class NumberedItem final : public QTableWidgetItem {
public:
  using QTableWidgetItem::QTableWidgetItem;
  bool operator<(const QTableWidgetItem& other) const override {
    static const QCollator order = [] {
      QCollator c;
      // Qt's C locale compares digits lexically even with numeric mode on.
      if (c.locale().language() == QLocale::C) c.setLocale(QLocale(QLocale::English));
      c.setNumericMode(true);
      return c;
    }();
    return order.compare(text(), other.text()) < 0;
  }
};

// A number to look at twice, readable on a dark and on a light table.
QColor attentionColor() { return QColor(DesktopStyle::light() ? "#8a5a00" : "#d9b36a"); }

// Each column is as wide as its words, with room for the sort arrow only where
// it is shown, and the last one takes the width that is left. In a small window
// the table scrolls sideways, as before.
class PeersTable final : public QTableWidget {
public:
  explicit PeersTable(QLabel* range) : QTableWidget(0, 7), range_(range) {
    horizontalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    connect(horizontalHeader(), &QHeaderView::sortIndicatorChanged, this, [this] { fitColumns(); });
    setVerticalScrollMode(QAbstractItemView::ScrollPerItem);
    connect(horizontalScrollBar(), &QScrollBar::rangeChanged, this, [this] { sizeForSixRows(); },
            Qt::QueuedConnection);
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { updateRange(); });
    connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, [this] { updateRange(); });
  }
  void fitColumns() {
    auto* header = horizontalHeader();
    QFont bold = header->font();
    bold.setBold(true);
    int left = viewport()->width();
    for (int column = 0; column < columnCount(); ++column) {
      const auto* title = horizontalHeaderItem(column);
      const int arrow = column == header->sortIndicatorSection() ? 18 : 0;
      int width = std::max(sizeHintForColumn(column),
                           (title ? QFontMetrics(bold).horizontalAdvance(title->text()) : 0) + 14 + arrow);
      if (column == columnCount() - 1) width = std::max(width, left);
      header->resizeSection(column, width);
      left -= width;
    }
    updateRange();
  }
  void sizeForSixRows() {
    // A non-overlay horizontal scrollbar takes space below the last row.
    auto* bar = horizontalScrollBar();
    const bool reserveBar = bar->maximum() > bar->minimum()
                            && !bar->style()->styleHint(QStyle::SH_ScrollBar_Transient, nullptr, bar);
    const int height = 2 * frameWidth() + horizontalHeader()->sizeHint().height()
                       + 6 * verticalHeader()->defaultSectionSize()
                       + (reserveBar ? bar->sizeHint().height() : 0);
    setFixedHeight(height);
  }

protected:
  void resizeEvent(QResizeEvent* event) override {
    QTableWidget::resizeEvent(event);
    fitColumns();
  }

private:
  void updateRange() {
    if (!range_) return;
    const int first = rowAt(0);
    int last = rowAt(viewport()->height() - 1);
    if (last < 0) last = rowCount() - 1;
    if (last > first && rowViewportPosition(last) + rowHeight(last) > viewport()->height()) --last;
    if (first < 0 || last < first || (first == 0 && last == rowCount() - 1)) {
      range_->clear();
      return;
    }
    const auto rows = QStringLiteral("%1–%2").arg(first + 1).arg(last + 1);
    range_->setText(MainWindow::tr("%1 of %2").arg(rows).arg(rowCount()));
  }
  QPointer<QLabel> range_;
};

QString peerClientLabel(const QString& rawSubver) {
  QString normalized = rawSubver.trimmed();
  if (normalized.startsWith('/')) normalized.remove(0, 1);
  if (normalized.endsWith('/')) normalized.chop(1);

  if (normalized.isEmpty() || normalized.compare("unknown", Qt::CaseInsensitive) == 0) {
    return "Peer client";
  }

  const QString lower = normalized.toLower();
  if (lower.startsWith("dinerod")) {
    QString version = normalized.section(':', 1).trimmed();
    if (version.isEmpty() || version.compare("unknown", Qt::CaseInsensitive) == 0) {
      return "Dinero Core";
    }
    // Releases up to 8.3.0 name the commit they were built from.
    static const QHash<QString, QString> releases{{"05dc10ba2", "8.3.0"}, {"1e6d951e4", "8.2.11"},
                                                  {"e922c09c4", "8.2.10"}, {"c16d8a0a7", "8.2.9"}};
    version = releases.value(version, version);
    return QString("Dinero Core %1").arg(version);
  }

  normalized.replace(':', ' ');
  return normalized;
}

QString peerClientTooltip(const QString& rawSubver) {
  const QString raw = rawSubver.trimmed();
  if (raw.isEmpty() || raw.compare("unknown", Qt::CaseInsensitive) == 0) {
    return "This peer did not advertise a client version.";
  }
  if (raw.toLower().contains("dinerod:unknown")) {
    return QString("Peer identified as Dinero Core but did not advertise an exact version.\nRaw user agent: %1").arg(raw);
  }
  return QString("Raw peer user agent: %1").arg(raw);
}

QString peerHostFromEndpoint(const QString& endpoint) {
  const QString trimmed = endpoint.trimmed();
  if (trimmed.startsWith('[')) {
    const int close = trimmed.indexOf(']');
    if (close > 1) return trimmed.mid(1, close - 1);
  }

  const int colonCount = trimmed.count(':');
  if (colonCount == 1) {
    return trimmed.section(':', 0, 0);
  }
  return trimmed;
}

bool isDefaultBootstrapPeerHost(const QString& host) {
  static const QSet<QString> bootstrapPeers{
      "173.249.200.59",
      "172.93.167.32",
      "92.118.190.62",
  };
  return bootstrapPeers.contains(host.trimmed());
}

// Sort by the reported validated height numerically. Recognized bootstrap
// addresses only break ties. A name or an announced height confers no priority.
class PeerHeightItem final : public QTableWidgetItem {
public:
  PeerHeightItem(int height, const QString& endpoint)
      : QTableWidgetItem(height >= 0 ? QString::number(height) : QStringLiteral("—")) {
    setData(Qt::UserRole, height);
    setData(Qt::UserRole + 1, height >= 0 && isDefaultBootstrapPeerHost(peerHostFromEndpoint(endpoint)));
  }
  bool operator<(const QTableWidgetItem& other) const override {
    const int one = data(Qt::UserRole).toInt();
    const int two = other.data(Qt::UserRole).toInt();
    if (one != two) return one < two;
    return data(Qt::UserRole + 1).toBool() < other.data(Qt::UserRole + 1).toBool();
  }
};

QString peerLocationLabel(const QString& endpoint, int peerIndex) {
  const QString host = peerHostFromEndpoint(endpoint);
  static const QHash<QString, QString> knownSeedRegions{
      {"173.249.200.59", "SJ · US-West"},
      {"172.93.167.32", "NA · North America"},
      {"92.118.190.62", "EU1 · Europe"},
  };

  const QString known = knownSeedRegions.value(host);
  if (!known.isEmpty()) return known;

  if (host == "127.0.0.1" || host == "::1" || host.compare("localhost", Qt::CaseInsensitive) == 0) {
    return "Local Node";
  }
  if (host.startsWith("10.") || host.startsWith("192.168.") || host.startsWith("172.16.") ||
      host.startsWith("172.17.") || host.startsWith("172.18.") || host.startsWith("172.19.") ||
      host.startsWith("172.20.") || host.startsWith("172.21.") || host.startsWith("172.22.") ||
      host.startsWith("172.23.") || host.startsWith("172.24.") || host.startsWith("172.25.") ||
      host.startsWith("172.26.") || host.startsWith("172.27.") || host.startsWith("172.28.") ||
      host.startsWith("172.29.") || host.startsWith("172.30.") || host.startsWith("172.31.")) {
    return "Private Peer";
  }

  return QString("Network Peer %1").arg(peerIndex + 1);
}

QString peerColumnTitle() {
  return QCoreApplication::translate("dinero::qt::dashboard::PeersSection", "Peer");
}

struct PeerDisplay {
  QString label;
  QString tooltip;
  QString client;
};

PeerDisplay peerDisplay(const QJsonObject& peer, int row) {
  const QString endpoint = peer["addr"].toString();
  const QString location = peerLocationLabel(endpoint, row);
  const QString raw = peer["subver"].toString();
  const auto nickname = dinero::qt::peerDisplayName(peer, isDefaultBootstrapPeerHost(peerHostFromEndpoint(endpoint)));
  PeerDisplay display{location, QString("%1\nEndpoint: %2").arg(location, endpoint),
                      peerClientLabel(nickname.client.isEmpty() ? raw : nickname.client)};
  if (nickname.name.isEmpty()) return display;
  display.label = dinero::qt::peerNicknameLabel(nickname.name, nickname.id);
  display.tooltip += QString("\nPeer-supplied name: %1\nNode ID: %2").arg(nickname.name, nickname.id);
  return display;
}

QString detectExternalMinerProfileFromHelp(const QString& helpText) {
  const QString lower = helpText.toLower();
  const bool hasRpc = lower.contains("--rpc");
  const bool hasAddress = lower.contains("--address");
  const bool hasStratum = lower.contains("--stratum");
  const bool hasUser = lower.contains("--user");

  if (hasStratum && hasUser && !hasRpc) {
    return "stratum";
  }
  if (hasRpc && hasAddress) {
    return "rpc";
  }
  if (hasStratum && hasUser) {
    return "stratum";
  }
  return "unknown";
}

QString probeExternalMinerProfile(const QString& minerPath, QString* helpTextOut, QString* probeErrorOut) {
  QProcess probe;
  probe.setProcessChannelMode(QProcess::MergedChannels);
  probe.start(minerPath, QStringList() << "--help");

  if (!probe.waitForStarted(2000)) {
    if (probeErrorOut) {
      *probeErrorOut = probe.errorString();
    }
    return "unknown";
  }

  if (!probe.waitForFinished(2500)) {
    probe.kill();
    probe.waitForFinished(500);
  }

  const QString output = QString::fromUtf8(probe.readAllStandardOutput()).trimmed();
  if (helpTextOut) {
    *helpTextOut = output;
  }
  if (probeErrorOut && output.isEmpty()) {
    *probeErrorOut = "No help output from miner";
  }

  return detectExternalMinerProfileFromHelp(output);
}

QString externalMinerSettingsKey(bool poolMode) {
  return poolMode ? "mining/stratum_worker_path" : "mining/external_miner_path";
}

QString externalMinerEnvVar(bool poolMode) {
  return poolMode ? "DINERO_STRATUM_WORKER_PATH" : "DINERO_MINER_PATH";
}

QString externalMinerBinaryName(bool poolMode) {
#ifdef Q_OS_WIN
  return poolMode ? "dinero-stratum-worker.exe" : "dinero-miner.exe";
#else
  return poolMode ? "dinero-stratum-worker" : "dinero-miner";
#endif
}

QString externalMinerDisplayName(bool poolMode) {
  return poolMode ? "dinero-stratum-worker" : "dinero-miner";
}

QString stratumServerBinaryName() {
#ifdef Q_OS_WIN
  return "dinero-stratum.exe";
#else
  return "dinero-stratum";
#endif
}

QString localStratumEndpoint() {
  return QStringLiteral("127.0.0.1:3333");
}

constexpr int kDineroMainnetP2PPort = 20999;
QString p2pPortMapAllowedKey() {
  return PortMapPolicy::key();
}

// ─────── SV2 pool miner (dinero-sv2-miner) ───────
// Defaults point at the reference pool on SJ. Users override via Settings
// or via DINERO_SV2_* env vars for custom pools.

QString sv2MinerBinaryName() {
#ifdef Q_OS_WIN
  return "dinero-sv2-miner.exe";
#else
  return "dinero-sv2-miner";
#endif
}

QString sv2MinerSettingsKey() { return "mining/sv2_miner_path"; }
QString sv2MinerEnvVar()      { return "DINERO_SV2_MINER_PATH"; }

QString sv2PoolEndpointDefault()       { return "173.249.200.59:4444"; }
QString sv2PoolServerPubkeyDefault()   {
  return "bd234fae178f4622a3d252b7badfd20916a632d5fffe9c8a2540d842f68cdf7c";
}

QString sv2PoolEndpoint() {
  const QString envOverride = qEnvironmentVariable("DINERO_SV2_POOL");
  if (!envOverride.isEmpty()) return envOverride.trimmed();
  QSettings settings;
  QString saved = settings.value("mining/sv2_endpoint").toString().trimmed();
  if (saved.startsWith("172.93.160.131")) {
    settings.remove("mining/sv2_endpoint");
    saved.clear();
  }
  return saved.isEmpty() ? sv2PoolEndpointDefault() : saved;
}

QString sv2PoolServerPubkey() {
  const QString envOverride = qEnvironmentVariable("DINERO_SV2_SERVER_PUBKEY");
  if (!envOverride.isEmpty()) return envOverride.trimmed();
  QSettings settings;
  QString saved = settings.value("mining/sv2_server_pubkey").toString().trimmed();
  if (saved.startsWith("17fc0efc") ||
      saved == QStringLiteral("bcaa90dba639e2d57baa4c6de8c88647a82f02669cb0395f0d9a44c0e4ec2931") ||
      saved == QStringLiteral("3c879d90c9bb430493dfbf02cecbb93c3ae0d9d6c31d0757595e353fbe927417")) {
    settings.remove("mining/sv2_server_pubkey");
    saved.clear();
  }
  return saved.isEmpty() ? sv2PoolServerPubkeyDefault() : saved;
}

QString sv2GpuMinerBinaryName() {
#ifdef Q_OS_WIN
  return "dinero-sv2-gpu-miner.exe";
#else
  return "dinero-sv2-gpu-miner";
#endif
}
QString sv2GpuMinerSettingsKey() { return "mining/sv2_gpu_miner_path"; }
QString sv2GpuMinerEnvVar()      { return "DINERO_SV2_GPU_MINER_PATH"; }

QString sv2MinerBinaryNameForBackend(bool useGpu) {
  return useGpu ? sv2GpuMinerBinaryName() : sv2MinerBinaryName();
}

QString sv2MinerSettingsKeyForBackend(bool useGpu) {
  return useGpu ? sv2GpuMinerSettingsKey() : sv2MinerSettingsKey();
}

QString sv2MinerEnvVarForBackend(bool useGpu) {
  return useGpu ? sv2GpuMinerEnvVar() : sv2MinerEnvVar();
}

QString sv2MinerDisplayNameForBackend(bool useGpu) {
  return useGpu ? QStringLiteral("dinero-sv2-gpu-miner")
                : QStringLiteral("dinero-sv2-miner");
}

QString sv2MinerCargoPackageForBackend(bool useGpu) {
  return useGpu ? QStringLiteral("dinero-sv2-gpu-miner")
                : QStringLiteral("dinero-sv2-miner");
}

bool sv2PathMatchesBackend(const QString& path, bool useGpu) {
  return QFileInfo(path).fileName() == sv2MinerBinaryNameForBackend(useGpu);
}

// Probing happens as soon as Pool opens. Only use configured or bundled
// executables here, in the same order as the worker we will actually launch.
QString configuredSv2MinerPath(bool useGpu, bool includeSaved = true) {
  const QString name = sv2MinerBinaryNameForBackend(useGpu);
  const QDir app(QCoreApplication::applicationDirPath());
  QStringList paths{qEnvironmentVariable(sv2MinerEnvVarForBackend(useGpu).toUtf8().constData()),
                    app.absoluteFilePath(name)};
#ifdef Q_OS_MAC
  paths << app.absoluteFilePath("../Resources/" + name);
#endif
  if (includeSaved) {
    const QString saved = QSettings().value(sv2MinerSettingsKeyForBackend(useGpu)).toString().trimmed();
    if (sv2PathMatchesBackend(saved, useGpu)) paths << saved;
  }
  for (const auto& path : paths) {
    const QFileInfo file(path);
    if (file.isAbsolute() && file.isFile() && file.isExecutable()) return file.absoluteFilePath();
  }
  return {};
}

QString discoverSv2MinerPath(bool useGpu) {
  const QString configured = configuredSv2MinerPath(useGpu);
  if (!configured.isEmpty()) return configured;

  // A development tree or PATH match can prefill the field, but must
  // never become a saved choice that is auto-probed on the next visit.
  const QString binaryName = sv2MinerBinaryNameForBackend(useGpu);
  const QString appDir = QCoreApplication::applicationDirPath();
  QStringList candidates;
  auto add = [&candidates](const QString& path) {
    const QFileInfo file(path);
    if (file.isFile() && file.isExecutable()) candidates << file.absoluteFilePath();
  };

#if defined(Q_OS_MAC)
  add(QDir(appDir).absoluteFilePath("../../../" + binaryName));
  add(QDir(appDir).absoluteFilePath("../../../bin/" + binaryName));
  add(QDir(appDir).absoluteFilePath("../../../../../../dinero-sv2/target/release/" + binaryName));
#elif defined(Q_OS_WIN)
  add(QDir(appDir).absoluteFilePath(binaryName));
  add(QDir(appDir).absoluteFilePath("../" + binaryName));
#else
  add(QDir(appDir).absoluteFilePath(binaryName));
  add(QDir(appDir).absoluteFilePath("../" + binaryName));
  add(QDir(appDir).absoluteFilePath("../../dinero-sv2/target/release/" + binaryName));
#endif
  add(QDir::homePath() + "/src/dinero-sv2/target/release/" + binaryName);
  add(QStandardPaths::findExecutable(binaryName));

  return candidates.value(0);
}

// `din1p…` (Taproot) or `din1r…` (P2MR) address -> scriptPubKey hex for the
// SV2 coinbase payout. Empty on any failure.
QString addressToScriptPubKeyHex(const QString& addr_in) {
  return segwitaddress::addressToScriptHex(addr_in);
}

int localStratumPort() {
  return 3333;
}

QString findLocalStratumServerBinary() {
  const QString binaryName = stratumServerBinaryName();
  QStringList candidates;
  auto addCandidate = [&candidates](const QString& path) {
    if (path.isEmpty()) return;
    const QString abs = QFileInfo(path).absoluteFilePath();
    if (QFile::exists(abs) && !candidates.contains(abs)) {
      candidates << abs;
    }
  };

  const QString appDir = QCoreApplication::applicationDirPath();
  addCandidate(qEnvironmentVariable("DINERO_STRATUM_PATH"));

#if defined(Q_OS_MAC)
  addCandidate(QDir(appDir).absoluteFilePath(binaryName));
  addCandidate(QDir(appDir).absoluteFilePath("../Resources/" + binaryName));
  addCandidate(QDir(appDir).absoluteFilePath("../../../" + binaryName));
  addCandidate(QDir(appDir).absoluteFilePath("../../../bin/" + binaryName));
  addCandidate(QDir(appDir).absoluteFilePath("../../../../../../stratum/build/bin/" + binaryName));
#else
  addCandidate(QDir(appDir).absoluteFilePath(binaryName));
  addCandidate(QDir(appDir).absoluteFilePath("../build/" + binaryName));
  addCandidate(QDir(appDir).absoluteFilePath("../build-clean/" + binaryName));
#endif

  addCandidate(QStandardPaths::findExecutable(binaryName));
  return candidates.isEmpty() ? QString() : candidates.first();
}

bool rpcMinerRequiresInsecureAck(const QString& helpText) {
  return helpText.contains("--i-know-this-is-insecure", Qt::CaseInsensitive);
}

// The HTTP dispatcher forwards wallet balance refusals as a bare -32603
// message, so these exact texts are the client-visible contract (#939).
const QLatin1String kWalletCatchingUpRefusal(
    "Legacy transparent wallet is catching up to the selected chain");
const QLatin1String kWalletUnlockRequiredRefusalPrefix(
    "Wallet is locked: unlock it once so this node can finish setting it up");

const QLatin1String kNativeWalletUnsupportedRefusalPrefix(
    "This wallet was created or restored by Dinero 8.2 and this node's wallet index (v3)");

// #939 interim: no v3 route for this wallet yet; unlocking or waiting never helps.
bool isNativeWalletUnsupportedRefusal(const QString& message) {
  return message.startsWith(kNativeWalletUnsupportedRefusalPrefix);
}

// A legacy wallet whose v3 setup stopped: history this chain does not contain,
// or sends the node cannot finish. Only support can clear it; the node
// re-checks on each new block, so the window keeps polling.
const QLatin1String kWalletHistoryNotOnChainRefusalPrefix(
    "Wallet setup stopped: this wallet records history that is not on this chain");
const QLatin1String kWalletUnconfirmedSendsRefusalPrefix(
    "Wallet setup stopped: this wallet has unconfirmed transactions this node cannot finish");

bool isWalletSetupStoppedRefusal(const QString& message) {
  return message.startsWith(kWalletHistoryNotOnChainRefusalPrefix) ||
         message.startsWith(kWalletUnconfirmedSendsRefusalPrefix);
}

bool isWalletUnlockRequiredRefusal(const QString& message) {
  return message.startsWith(kWalletUnlockRequiredRefusalPrefix);
}

// A wallet whose balance will become current (after time, or after an unlock).
bool isWalletBalancePendingRefusal(const QString& message) {
  return message == kWalletCatchingUpRefusal || isWalletUnlockRequiredRefusal(message);
}

bool walletUnlockedFromRpc(const QJsonObject& obj) {
  // Prefer the explicit "unlocked" field when present (canonical source).
  if (obj.contains("unlocked")) {
    return obj.value("unlocked").toBool(false);
  }

  // Fallback: derive from "locked" field.  An unencrypted wallet is always
  // considered unlocked (no passphrase needed), but an encrypted wallet
  // respects the daemon's locked state.
  if (obj.contains("locked")) {
    const bool locked = obj.value("locked").toBool(true);
    const bool encrypted = obj.value("encrypted").toBool(false);
    if (!encrypted) {
      return true;  // unencrypted wallet is always unlocked
    }
    return !locked;
  }

  if (obj.contains("encrypted")) {
    return !obj.value("encrypted").toBool(false);
  }

  return false;
}

// The Mining page's status line is the tagline and nothing else, on every
// platform and in every wallet state (the owner's wording). Whether mining is
// running is said by the Start/Stop button and the counters beside it; what a
// missing or locked wallet means for "Use Wallet" is said by that button's
// tooltip. Short-lived states (stopping, verifying a found block) still add
// their own words after the tagline.
QString miningStatusActiveText() {
  return QStringLiteral("Dinero: Real Money For Free People");
}

QString miningStatusInactiveText() {
  return QStringLiteral("Dinero: Real Money For Free People");
}

QString chromePillStyle() {
  return QStringLiteral(
    "QLabel { padding: 5px 10px; background: #272c33; color: #d6dde6; "
    "border: 1px solid #3a4048; border-radius: 6px; font-weight: 600; }");
}

QString miningStatusStyle() {
  return QStringLiteral("QLabel { padding: 0; background: transparent; color: #afbdcb; "
                        "border: none; font-size: 12px; font-weight: 500; }");
}

QString miningButtonStyle() {
  return QStringLiteral(
    "QPushButton { padding: 0 10px; background: #272f39; color: #dbe3eb; "
    "border: 1px solid #394451; border-radius: 6px; font-size: 12px; font-weight: 600; } "
    "QPushButton:hover, QPushButton:checked { background: #333d49; border-color: #607182; } "
    "QPushButton:focus { border-color: #edaa64; } "
    "QPushButton:pressed { background: #1a2026; } "
    "QPushButton#miningStart:enabled { background: #ffac58; color: #21170f; border-color: #ffba71; } "
    "QPushButton#miningStart:enabled:hover { background: #ffbd7a; } "
    "QPushButton:disabled { background: #20262f; color: #8e9dad; border-color: #333d48; }");
}

QString miningStatStyle(const char* color = "#bec8d0", bool strong = false,
                        bool italic = false) {
  // Match the 12 px text in the adjacent Session button, including
  // values whose color or emphasis changes as mining state changes.
  return QStringLiteral(
    "QLabel { font-size: 12px; color: %1; font-weight: %2; font-style: %3; }")
    .arg(QString::fromLatin1(color), strong ? QStringLiteral("600") : QStringLiteral("400"),
         italic ? QStringLiteral("italic") : QStringLiteral("normal"));
}

QString miningComboStyle() {
  return QStringLiteral(
    "QComboBox { background: #12181f; color: #e1e8f0; border: 1px solid #394552; "
    "border-radius: 6px; padding: 0 26px 0 9px; font-size: 12px; } "
    "QComboBox:hover { border-color: #627283; } QComboBox:focus { border-color: #edaa64; } "
    "QComboBox:disabled { color: #a4b1bf; border-color: #303946; background: #192029; } "
    "QComboBox::drop-down { width: 0; border: none; background: transparent; } "
    "QComboBox::down-arrow { image: none; width: 0; height: 0; } "
    "QComboBox QAbstractItemView { background: #192029; color: #d9e2eb; "
    "selection-background-color: #374452; selection-color: #ffffff; }");
}

QString chromeSectionLabelStyle() {
  return QStringLiteral(
    "QLabel { font-size: 16px; font-weight: 600; color: #d6dde6; }");
}

QString chromeTableStyle() {
  return QStringLiteral(
    "QTableWidget { gridline-color: #3a4048; background: #1d2126; color: #d5dde6; "
    "alternate-background-color: #22272f; selection-background-color: #3e4550; "
    "selection-color: #eef2f6; border: 1px solid #373d46; border-radius: 8px; } "
    "QTableWidget::item { padding: 4px; } "
    "QHeaderView::section { background: #272c33; color: #d5dde6; padding: 5px; "
    "font-weight: 600; border: 1px solid #373d46; }");
}

QString chromeProgressBarStyle(const QString& chunkColor = QStringLiteral("#3a4048")) {
  return QString(
    "QProgressBar { border: 1px solid #3a4048; border-radius: 5px; background: #1f2328; } "
    "QProgressBar::chunk { background: %1; border-radius: 4px; }")
      .arg(chunkColor);
}

QString headerButtonStyle() {
  return QStringLiteral(
    "QPushButton { min-height: 30px; max-height: 30px; padding: 0 10px; "
    "background: #2b3037; color: #e6ebf1; border: 1px solid #3c434d; "
    "border-radius: 8px; font-size: 12px; font-weight: 600; } "
    "QPushButton:hover { background: #333942; } "
    "QPushButton:pressed { background: #262b31; } "
    "QPushButton:disabled { background: #21252a; color: #7f8893; border: 1px solid #30353d; }");
}

QString headerPillStyle() {
  return QStringLiteral(
    "QLabel { min-height: 30px; max-height: 30px; padding: 0 9px; "
    "background: #272c33; color: #d6dde6; border: 1px solid #3a4048; "
    "border-radius: 8px; font-size: 12px; font-weight: 600; }");
}

QScrollArea* makeScrollableTab(QWidget* page) {
  return ScrollSupport::wrapInScrollArea(page);
}

QString miningControlFieldStyle() {
  return QStringLiteral(
    "QLineEdit { background: #12181f; color: #e1e8f0; border: 1px solid #394552; "
    "border-radius: 6px; padding: 0 9px; font-size: 12px; } "
    "QLineEdit:focus { border-color: #edaa64; } "
    "QLineEdit:disabled { color: #a4b1bf; border-color: #303946; }");
}

QString miningConsoleFontFamily() {
  // Prefer Space Mono (user-selected), then deterministic monospace fallbacks.
  const QStringList preferred = {
    QStringLiteral("Space Mono"),
    QStringLiteral("SpaceMono-Regular"),
    QStringLiteral("SpaceMono"),
    QStringLiteral("SF Mono"),
    QStringLiteral("Menlo"),
    QStringLiteral("Monaco")
  };
  const QStringList installed = QFontDatabase::families();
  for (const QString& family : preferred) {
    if (installed.contains(family, Qt::CaseInsensitive)) {
      return family;
    }
  }
  return QStringLiteral("monospace");
}

QFont miningConsoleFont(int pointSize, QFont::Weight weight = QFont::Medium) {
  QFont font(miningConsoleFontFamily());
  font.setStyleHint(QFont::TypeWriter);
  font.setFixedPitch(true);
  font.setPointSize(pointSize);
  font.setWeight(weight);
  return font;
}

QString formatHashrateText(double hashrateHps) {
  double value = hashrateHps;
  QString unit = "H/s";

  if (value >= 1e12) {
    value /= 1e12;
    unit = "TH/s";
  } else if (value >= 1e9) {
    value /= 1e9;
    unit = "GH/s";
  } else if (value >= 1e6) {
    value /= 1e6;
    unit = "MH/s";
  } else if (value >= 1e3) {
    value /= 1e3;
    unit = "KH/s";
  }

  const int precision = value >= 100.0 ? 1 : 2;
  return QString("%1 %2").arg(value, 0, 'f', precision).arg(unit);
}

bool explorerIsHex64(const QString& value) {
  static const QRegularExpression hex64(QStringLiteral("^[0-9a-fA-F]{64}$"));
  return hex64.match(value).hasMatch();
}

bool explorerIsAddress(const QString& value) {
  const QString lower = value.toLower();
  return lower.startsWith("din1") || lower.startsWith("tdin1") || lower.startsWith("rdin1");
}

QString explorerAddressType(const QString& address) {
  const QString lower = address.toLower();
  if (lower.startsWith("din1r") || lower.startsWith("tdin1r") || lower.startsWith("rdin1r")) {
    return QStringLiteral("P2MR Address");
  }
  if (lower.startsWith("din1p") || lower.startsWith("tdin1p") || lower.startsWith("rdin1p")) {
    return QStringLiteral("Taproot Address");
  }
  if (lower.startsWith("din1q") || lower.startsWith("tdin1q") || lower.startsWith("rdin1q")) {
    return QStringLiteral("SegWit Address");
  }
  return QStringLiteral("Address");
}

QString explorerShortValue(const QString& value, int leading = 16, int trailing = 8) {
  if (value.isEmpty()) {
    return QStringLiteral("-");
  }
  if (value.size() <= leading + trailing + 3) {
    return value;
  }
  return value.left(leading) + QStringLiteral("...") + value.right(trailing);
}

QString explorerJsonString(const QJsonValue& value) {
  if (value.isString()) {
    return value.toString();
  }
  if (value.isDouble()) {
    const double number = value.toDouble();
    const qint64 asInt = static_cast<qint64>(number);
    if (qFuzzyCompare(number + 1.0, static_cast<double>(asInt) + 1.0)) {
      return QString::number(asInt);
    }
    return QString::number(number, 'f', 8);
  }
  if (value.isBool()) {
    return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
  }
  return QString();
}

qint64 explorerJsonInt64(const QJsonValue& value, bool* okOut = nullptr) {
  bool ok = false;
  qint64 result = 0;
  if (value.isString()) {
    result = value.toString().toLongLong(&ok);
    if (!ok) {
      const double asDouble = value.toString().toDouble(&ok);
      if (ok) {
        result = static_cast<qint64>(std::llround(asDouble));
      }
    }
  } else if (value.isDouble()) {
    result = static_cast<qint64>(std::llround(value.toDouble()));
    ok = true;
  }
  if (okOut) {
    *okOut = ok;
  }
  return result;
}

double explorerJsonDouble(const QJsonValue& value, bool* okOut = nullptr) {
  bool ok = false;
  double result = 0.0;
  if (value.isString()) {
    result = value.toString().toDouble(&ok);
  } else if (value.isDouble()) {
    result = value.toDouble();
    ok = true;
  }
  if (okOut) {
    *okOut = ok;
  }
  return result;
}

QString explorerIntegerText(qint64 value) {
  return QLocale().toString(value);
}

QString explorerTrimDecimal(QString text) {
  while (text.contains('.') && text.endsWith('0')) {
    text.chop(1);
  }
  if (text.endsWith('.')) {
    text.chop(1);
  }
  return text.isEmpty() ? QStringLiteral("0") : text;
}

QString explorerDinFromUna(qint64 una) {
  return explorerTrimDecimal(QString::number(static_cast<double>(una) / 100000000.0, 'f', 8));
}

QString explorerDinString(const QString& value) {
  bool ok = false;
  const double din = value.toDouble(&ok);
  if (!ok) {
    return value.isEmpty() ? QStringLiteral("-") : value;
  }
  return explorerTrimDecimal(QString::number(din, 'f', 8));
}

QString overviewDinText(const QJsonValue& value) {
  bool ok = false;
  const double din = explorerJsonDouble(value, &ok);
  if (!ok) {
    return {};
  }
  return explorerTrimDecimal(QLocale().toString(din, 'f', 8));
}

QString overviewDinTextFromUna(const QJsonValue& value) {
  bool ok = false;
  const qint64 una = explorerJsonInt64(value, &ok);
  if (!ok) {
    return {};
  }
  return overviewDinText(QString::number(static_cast<double>(una) / 100000000.0, 'f', 8));
}

QString explorerRelativeTime(qint64 unixTime) {
  if (unixTime <= 0) {
    return QStringLiteral("-");
  }
  const qint64 now = QDateTime::currentSecsSinceEpoch();
  const qint64 diff = std::max<qint64>(0, now - unixTime);
  if (diff < 60) {
    return QStringLiteral("%1s ago").arg(diff);
  }
  if (diff < 3600) {
    return QStringLiteral("%1m ago").arg(diff / 60);
  }
  if (diff < 86400) {
    return QStringLiteral("%1h ago").arg(diff / 3600);
  }
  return QStringLiteral("%1d ago").arg(diff / 86400);
}

QString explorerFullDate(qint64 unixTime) {
  if (unixTime <= 0) {
    return QStringLiteral("-");
  }
  return QDateTime::fromSecsSinceEpoch(unixTime, Qt::UTC)
      .toString(QStringLiteral("MMM d yyyy, HH:mm:ss 'UTC'"));
}

QString explorerScriptPubKey(const QJsonObject& output) {
  const QJsonValue scriptValue = output.value("scriptPubKey");
  if (scriptValue.isString()) {
    return scriptValue.toString();
  }
  if (scriptValue.isObject()) {
    const QJsonObject script = scriptValue.toObject();
    if (script.value("hex").isString()) {
      return script.value("hex").toString();
    }
  }
  return output.value("script_pubkey").toString();
}

QString explorerOutputAddress(const QJsonObject& output) {
  if (output.value("address").isString()) {
    return output.value("address").toString();
  }
  const QJsonValue scriptValue = output.value("scriptPubKey");
  if (scriptValue.isObject()) {
    const QJsonObject script = scriptValue.toObject();
    if (script.value("address").isString()) {
      return script.value("address").toString();
    }
    const QJsonArray addresses = script.value("addresses").toArray();
    if (!addresses.isEmpty() && addresses.first().isString()) {
      return addresses.first().toString();
    }
  }
  return QString();
}

QString explorerOutputAmount(const QJsonObject& output, qint64* unaOut = nullptr) {
  if (unaOut) {
    *unaOut = 0;
  }
  if (output.value("is_confidential").toBool(false) ||
      output.value("amount_hidden").toBool(false)) {
    return QStringLiteral("hidden");
  }

  const QJsonValue valueDin = output.contains("value_din")
      ? output.value("value_din")
      : output.value("display_amount");
  if (!valueDin.isUndefined()) {
    const QString text = explorerJsonString(valueDin);
    return text.isEmpty() ? QStringLiteral("-") : explorerDinString(text) + QStringLiteral(" DIN");
  }

  const QJsonValue unaValue = output.contains("value_una")
      ? output.value("value_una")
      : output.contains("amount_una") ? output.value("amount_una") : output.value("value");
  bool ok = false;
  const qint64 una = explorerJsonInt64(unaValue, &ok);
  if (ok) {
    if (unaOut) {
      *unaOut = una;
    }
    return explorerDinFromUna(una) + QStringLiteral(" DIN");
  }

  return QStringLiteral("-");
}

QString explorerAddressAmount(const QJsonValue& value, bool valueIsDin) {
  const QString text = explorerJsonString(value).trimmed();
  if (text.isEmpty()) {
    return QStringLiteral("-");
  }
  if (valueIsDin || text.contains('.')) {
    return explorerDinString(text) + QStringLiteral(" DIN");
  }

  bool ok = false;
  const qint64 una = explorerJsonInt64(value, &ok);
  return ok ? explorerDinFromUna(una) + QStringLiteral(" DIN") : text;
}

QString explorerOutputType(const QJsonObject& output) {
  const QString address = explorerOutputAddress(output).toLower();
  const QString script = explorerScriptPubKey(output).toLower();
  const QString rawType = output.value("type").toString();

  if (output.value("is_confidential").toBool(false) ||
      output.value("amount_hidden").toBool(false)) {
    return QStringLiteral("Confidential");
  }
  if (address.startsWith("din1r") || address.startsWith("tdin1r") || address.startsWith("rdin1r") ||
      script.startsWith("5320")) {
    return QStringLiteral("P2MR");
  }
  if (address.startsWith("din1p") || address.startsWith("tdin1p") || address.startsWith("rdin1p") ||
      script.startsWith("5120")) {
    return QStringLiteral("Taproot");
  }
  if (script.startsWith("6a")) {
    return QStringLiteral("OP_RETURN");
  }
  return rawType.isEmpty() || rawType == "legacy" ? QStringLiteral("Standard") : rawType;
}

QString explorerTransactionType(const QJsonObject& tx) {
  if (tx.value("is_coinbase").toBool(false) || tx.value("coinbase").toBool(false)) {
    return QStringLiteral("Coinbase");
  }
  const QJsonArray outputs = tx.contains("outputs") ? tx.value("outputs").toArray() : tx.value("vout").toArray();
  bool hasTaproot = false;
  bool hasP2mr = false;
  for (const QJsonValue& value : outputs) {
    const QString type = explorerOutputType(value.toObject());
    hasP2mr = hasP2mr || type == "P2MR";
    hasTaproot = hasTaproot || type == "Taproot";
  }
  if (hasP2mr) {
    return QStringLiteral("P2MR");
  }
  if (hasTaproot) {
    return QStringLiteral("Taproot");
  }
  if (tx.value("has_confidential_inputs").toBool(false) ||
      tx.value("has_confidential_outputs").toBool(false)) {
    return QStringLiteral("Confidential");
  }
  const QString classification = tx.value("classification").toString(tx.value("type").toString());
  return classification.isEmpty() ? QStringLiteral("Standard") : classification;
}

QTableWidgetItem* explorerItem(const QString& text, const QString& tooltip = QString()) {
  auto* item = new QTableWidgetItem(text);
  item->setToolTip(tooltip.isEmpty() ? text : tooltip);
  item->setFlags(item->flags() & ~Qt::ItemIsEditable);
  return item;
}

QString formatBytesText(qint64 bytes) {
  const double value = static_cast<double>(std::max<qint64>(0, bytes));
  const double kib = 1024.0;
  const double mib = kib * 1024.0;
  const double gib = mib * 1024.0;

  if (value >= gib) {
    return QString("%1 GiB").arg(value / gib, 0, 'f', 2);
  }
  if (value >= mib) {
    return QString("%1 MiB").arg(value / mib, 0, 'f', 1);
  }
  if (value >= kib) {
    return QString("%1 KiB").arg(value / kib, 0, 'f', 1);
  }
  return QString("%1 B").arg(static_cast<qlonglong>(value));
}

double parseHashrateToHps(const QString& valueText, const QString& unitText) {
  bool ok = false;
  const double value = valueText.toDouble(&ok);
  if (!ok) {
    return 0.0;
  }

  const QString unit = unitText.trimmed().toUpper();
  if (unit == "TH/S") return value * 1e12;
  if (unit == "GH/S") return value * 1e9;
  if (unit == "MH/S") return value * 1e6;
  if (unit == "KH/S") return value * 1e3;
  return value;
}

QString titleCaseWord(const QString& text) {
  if (text.isEmpty()) {
    return text;
  }
  QString normalized = text.trimmed().toLower();
  normalized[0] = normalized[0].toUpper();
  return normalized;
}

QStringList buildRpcMinerArgs(const QString& cookiePath,
                              const QString& miningAddress,
                              const QString& threads,
                              bool includeInsecureAck) {
  QStringList args;
  args << "--rpc" << "http://127.0.0.1:20998/"
       << "--cookie" << cookiePath
       << "--address" << miningAddress
       << "--threads" << threads;
  if (includeInsecureAck) {
    args << "--i-know-this-is-insecure";
  }
  return args;
}

QStringList buildStratumMinerArgs(const QString& miningAddress,
                                  const QString& endpoint,
                                  const QString& threads,
                                  QString* userOut) {
  // Stratum identity policy:
  // username = payout Taproot address, password = static dummy ("x")
  const QString user = miningAddress;
  const QString password = "x";

  if (userOut) {
    *userOut = user;
  }

  QStringList args;
  args << "--stratum" << endpoint
       << "--user" << user
       << "--password" << password
       << "--threads" << threads;
  return args;
}

QString explicitStratumEndpoint() {
  const QString envEndpoint = qEnvironmentVariable("DINERO_STRATUM_ENDPOINT").trimmed();
  if (!envEndpoint.isEmpty()) {
    return envEndpoint;
  }
  return QSettings().value("mining/stratum_endpoint").toString().trimmed();
}

QString compactProcessOutput(const QString& rawOutput) {
  QString out = rawOutput.trimmed();
  if (out.length() > 500) {
    out = out.left(500) + "...";
  }
  return out;
}

QString peerHeightDisplayText(int peerHeight, int localTip) {
  if (peerHeight < 0) {
    return QStringLiteral("N/A");
  }
  if (localTip > 0 && peerHeight + 2 < localTip) {
    return QString("%1 adv.").arg(peerHeight);
  }
  return QString::number(peerHeight);
}

QString peerHeightBreakdownTooltip(int startHeight,
                                   int syncedHeaders,
                                   int syncedBlocks,
                                   int bestKnown,
                                   int localTip);

QString peerSeenHeightTooltip(const QString& kind,
                              int value,
                              int startHeight,
                              int syncedHeaders,
                              int syncedBlocks,
                              int bestKnown,
                              int localTip) {
  QString tooltip = peerHeightBreakdownTooltip(startHeight,
                                                syncedHeaders,
                                                syncedBlocks,
                                                bestKnown,
                                                localTip);
  tooltip.prepend(
      QString("%1 advertised through local P2P telemetry: %2\n"
              "This does not prove the remote node's active validated tip.\n"
              "Use that node's authenticated blockchain RPC for validation.\n\n")
          .arg(kind, value >= 0 ? QString::number(value) : QStringLiteral("N/A")));
  return tooltip;
}

QString peerValidatedHeightTooltip(int validatedHeight, int localTip) {
  QString tooltip;
  if (validatedHeight >= 0) {
    tooltip = QString("Validated height self-reported by the peer: %1\n").arg(validatedHeight);
  } else {
    tooltip = QStringLiteral(
        "This peer has not reported a validated height.\n"
        "Peers on older builds do not send the field.\n");
  }
  tooltip += QStringLiteral(
      "\nCarried by the extended P2P ping. Unlike Blocks/Headers Seen it\n"
      "reflects how far the peer says it has actually VALIDATED — the\n"
      "announce tip can run ahead of this during catch-up or recovery.\n"
      "Self-reported and unauthenticated; for proof use that node's\n"
      "authenticated blockchain RPC.");
  if (localTip > 0) {
    tooltip += QString("\nlocal node tip: %1").arg(localTip);
  }
  return tooltip;
}

QString peerHeightBreakdownTooltip(int startHeight,
                                   int syncedHeaders,
                                   int syncedBlocks,
                                   int bestKnown,
                                   int localTip) {
  auto fmt = [](int value) -> QString {
    return value >= 0 ? QString::number(value) : QStringLiteral("N/A");
  };

  QString tooltip =
      QString("Peer-advertised height from local P2P telemetry.\n"
              "This is not a live RPC query to that server.\n\n"
              "Breakdown\n"
              "startingheight: %1\n"
              "synced_headers: %2\n"
              "synced_blocks: %3\n"
              "best_known_height: %4")
          .arg(fmt(startHeight), fmt(syncedHeaders), fmt(syncedBlocks), fmt(bestKnown));
  if (localTip > 0) {
    tooltip += QString("\nlocal node tip: %1").arg(localTip);
  }
  return tooltip;
}

QString miningReadinessSummaryText(const QJsonObject& readiness) {
  if (readiness.isEmpty()) {
    return QStringLiteral("Readiness: waiting for daemon mining state");
  }

  const bool ready = readiness.value("ready").toBool(false);
  const QString reason = readiness.value("reason").toString(QStringLiteral("unknown"));
  const qint64 local = readiness.value("local_height").toInteger(-1);
  const qint64 network = readiness.value("network_height_estimate").toInteger(-1);
  const qint64 peers = readiness.value("peer_count").toInteger(-1);

  const QString state = ready ? QStringLiteral("Ready")
                              : QStringLiteral("Paused (%1)").arg(reason);
  return QStringLiteral("Readiness: %1 | local %2 | network %3 | peers %4")
      .arg(state)
      .arg(local >= 0 ? QString::number(local) : QStringLiteral("N/A"))
      .arg(network >= 0 ? QString::number(network) : QStringLiteral("N/A"))
      .arg(peers >= 0 ? QString::number(peers) : QStringLiteral("N/A"));
}

QString miningReadinessTooltipText(const QJsonObject& readiness) {
  if (readiness.isEmpty()) {
    return QStringLiteral("No mining readiness data received from the daemon yet.");
  }

  auto readInt = [&readiness](const char* key) -> QString {
    const qint64 value = readiness.value(QString::fromUtf8(key)).toInteger(-1);
    return value >= 0 ? QString::number(value) : QStringLiteral("N/A");
  };

  return QStringLiteral(
      "Daemon mining readiness\n"
      "ready: %1\n"
      "reason: %2\n"
      "message: %3\n"
      "local_height: %4\n"
      "network_height_estimate: %5\n"
      "peer_best_height: %6\n"
      "peer_median_height: %7\n"
      "peer_count: %8\n"
      "min_peers: %9\n"
      "peer_freshest_age_seconds: %10\n"
      "max_peer_staleness_seconds: %11")
      .arg(readiness.value("ready").toBool(false) ? QStringLiteral("true") : QStringLiteral("false"))
      .arg(readiness.value("reason").toString(QStringLiteral("unknown")))
      .arg(readiness.value("message").toString(QStringLiteral("N/A")))
      .arg(readInt("local_height"))
      .arg(readInt("network_height_estimate"))
      .arg(readInt("peer_best_height"))
      .arg(readInt("peer_median_height"))
      .arg(readInt("peer_count"))
      .arg(readInt("min_peers"))
      .arg(readInt("peer_freshest_age_seconds"))
      .arg(readInt("max_peer_staleness_seconds"));
}

QString miningReadinessFingerprint(const QJsonObject& readiness) {
  if (readiness.isEmpty()) {
    return QStringLiteral("no-readiness");
  }

  return QStringLiteral("%1|%2|%3|%4|%5|%6")
      .arg(readiness.value("ready").toBool(false) ? 1 : 0)
      .arg(readiness.value("reason").toString())
      .arg(readiness.value("local_height").toInteger(-1))
      .arg(readiness.value("network_height_estimate").toInteger(-1))
      .arg(readiness.value("peer_best_height").toInteger(-1))
      .arg(readiness.value("peer_count").toInteger(-1));
}

QString probeBinaryVersion(const QString& binaryPath, QString* probeErrorOut = nullptr) {
  QProcess probe;
  probe.setProcessChannelMode(QProcess::MergedChannels);
  probe.start(binaryPath, QStringList() << "--version");

  if (!probe.waitForStarted(2000)) {
    if (probeErrorOut) {
      *probeErrorOut = probe.errorString();
    }
    return QString();
  }

  if (!probe.waitForFinished(2500)) {
    probe.kill();
    probe.waitForFinished(500);
  }

  const QString output = QString::fromUtf8(probe.readAllStandardOutput()).trimmed();
  if (output.isEmpty() && probeErrorOut) {
    *probeErrorOut = "No version output from miner";
  }
  return compactProcessOutput(output).replace('\n', " | ");
}

QString binarySha256(const QString& binaryPath) {
  QFile file(binaryPath);
  if (!file.open(QIODevice::ReadOnly)) {
    return QString();
  }

  QCryptographicHash hash(QCryptographicHash::Sha256);
  while (!file.atEnd()) {
    hash.addData(file.read(1024 * 1024));
  }
  return QString::fromLatin1(hash.result().toHex());
}

void appendBinaryIdentityToMiningLog(QTextEdit* output, const QString& label, const QString& binaryPath) {
  if (!output || binaryPath.isEmpty()) {
    return;
  }

  const QFileInfo info(binaryPath);
  output->append(QString("[%1] Path: %2").arg(label, info.absoluteFilePath()));

  QString versionProbeError;
  const QString version = probeBinaryVersion(info.absoluteFilePath(), &versionProbeError);
  if (!version.isEmpty()) {
    output->append(QString("[%1] Version: %2").arg(label, version));
  } else if (!versionProbeError.isEmpty()) {
    output->append(QString("[%1] Version probe failed: %2").arg(label, versionProbeError));
  }

  const QString sha256 = binarySha256(info.absoluteFilePath());
  if (!sha256.isEmpty()) {
    output->append(QString("[%1] SHA256: %2").arg(label, sha256.left(16)));
  }

  output->append(QString("[%1] Size: %2 bytes | Modified: %3")
                   .arg(label)
                   .arg(info.size())
                   .arg(info.lastModified().toString(Qt::ISODate)));
}

constexpr char kMiningBlockCardProperty[] = "_dineroMiningBlockCardLines";
constexpr char kMiningOutputTextColor[] = "#bec8d0";
constexpr char kMiningOutputIdleBackground[] = "#000000";
constexpr char kMiningOutputMatrixBackground[] = "#000000";

bool isMiningBlockFoundHeader(const QString& line) {
  return line.contains(QStringLiteral("BLOCK FOUND"), Qt::CaseInsensitive) ||
         line.contains(QStringLiteral("Block found"), Qt::CaseInsensitive);
}

bool isMiningBlockFoundTerminalLine(const QString& line) {
  return line.contains(QStringLiteral("BLOCK ACCEPTED"), Qt::CaseInsensitive) ||
         line.contains(QStringLiteral("BLOCK REJECTED"), Qt::CaseInsensitive) ||
         line.contains(QStringLiteral("accepted"), Qt::CaseInsensitive) ||
         line.contains(QStringLiteral("rejected"), Qt::CaseInsensitive);
}

bool isMiningBlockFoundBoundaryLine(const QString& line) {
  return line.startsWith(QStringLiteral("===")) ||
         line.contains(QStringLiteral("Mining stopped"), Qt::CaseInsensitive) ||
         line.contains(QStringLiteral("New template"), Qt::CaseInsensitive);
}

bool isMiningNativeBoxDecorationLine(const QString& line) {
  const QString trimmed = line.trimmed();
  return trimmed.startsWith(QStringLiteral("╔")) ||
         trimmed.startsWith(QStringLiteral("╚"));
}

QString normalizeMiningOutputLine(const QString& rawLine) {
  QString line = rawLine.trimmed();
  if (line.startsWith(QStringLiteral("📦"))) {
    line.remove(0, QStringLiteral("📦").size());
    line = line.trimmed();
  }
  if (line.startsWith(QStringLiteral("🎉"))) {
    line.remove(0, QStringLiteral("🎉").size());
    line = line.trimmed();
  }
  while (line.startsWith(QStringLiteral("║")) ||
         line.startsWith(QStringLiteral("|")) ||
         line.startsWith(QStringLiteral("||"))) {
    if (line.startsWith(QStringLiteral("||"))) {
      line.remove(0, 2);
    } else {
      line.remove(0, 1);
    }
    line = line.trimmed();
  }
  return line;
}

QStringList miningBlockCardLines(QTextEdit* output) {
  if (!output) {
    return {};
  }
  return output->property(kMiningBlockCardProperty).toStringList();
}

void setMiningBlockCardLines(QTextEdit* output, const QStringList& lines) {
  if (!output) {
    return;
  }
  if (lines.isEmpty()) {
    output->setProperty(kMiningBlockCardProperty, QVariant());
    return;
  }
  output->setProperty(kMiningBlockCardProperty, lines);
}

QString padMiningCardLine(const QString& line, int width) {
  if (line.size() >= width) {
    return line;
  }
  return line + QString(width - line.size(), QLatin1Char(' '));
}

QString renderMiningBlockFoundCard(const QStringList& lines) {
  if (lines.isEmpty()) {
    return QString();
  }
  int maxChars = 0;
  for (const QString& line : lines) {
    maxChars = std::max(maxChars, static_cast<int>(line.size()));
  }

  const int innerWidth = maxChars + 3;
  QStringList textLines;

  for (const QString& line : lines) {
    const QString paddedLine = padMiningCardLine(line, innerWidth);
    textLines << paddedLine;
  }
  return textLines.join(QLatin1Char('\n'));
}

void appendMiningConsoleText(QTextEdit* output, const QString& text) {
  if (!output) {
    return;
  }

  QTextCursor cursor(output->document());
  cursor.movePosition(QTextCursor::End);
  QTextCharFormat format = cursor.charFormat();
  format.setForeground(QColor(kMiningOutputTextColor));
  cursor.setCharFormat(format);

  const QStringList lines = text.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
  bool needsBlock = !output->document()->isEmpty();
  for (const QString& line : lines) {
    if (needsBlock) {
      cursor.insertBlock();
    }
    cursor.insertText(line);
    needsBlock = true;
  }
  output->setTextCursor(cursor);
}

void flushMiningBlockFoundCard(QTextEdit* output) {
  if (!output) {
    return;
  }

  const QStringList pendingLines = miningBlockCardLines(output);
  if (pendingLines.isEmpty()) {
    return;
  }

  const QString block = renderMiningBlockFoundCard(pendingLines);
  if (!block.isEmpty()) {
    appendMiningConsoleText(output, block);
  } else {
    for (const QString& line : pendingLines) {
      appendMiningConsoleText(output, line);
    }
  }
  setMiningBlockCardLines(output, {});
}

void appendMiningOutputLine(QTextEdit* output, const QString& rawLine) {
  if (!output) {
    return;
  }

  const QString line = normalizeMiningOutputLine(rawLine);
  if (line.isEmpty() || isMiningNativeBoxDecorationLine(rawLine)) {
    return;
  }
  const bool isBlockFoundLine = isMiningBlockFoundHeader(line);
  const bool isTerminalBlockFoundLine = isMiningBlockFoundTerminalLine(line);
  QStringList pendingLines = miningBlockCardLines(output);
  const bool hasPendingBlockFound = !pendingLines.isEmpty();

  if (isBlockFoundLine) {
    if (hasPendingBlockFound) {
      flushMiningBlockFoundCard(output);
    }
    setMiningBlockCardLines(output, QStringList{line});
    return;
  }

  if (hasPendingBlockFound) {
    if (isMiningBlockFoundBoundaryLine(line)) {
      flushMiningBlockFoundCard(output);
    } else {
      pendingLines.append(line);
      setMiningBlockCardLines(output, pendingLines);
      if (isTerminalBlockFoundLine || pendingLines.size() >= 16) {
        flushMiningBlockFoundCard(output);
      }
      return;
    }
  }

  appendMiningConsoleText(output, line);
}

void replaceMiningOutputFirstLine(QTextEdit* output, const QString& line) {
  if (!output) {
    return;
  }
  if (output->document()->isEmpty()) {
    output->setPlainText(line);
    return;
  }
  QTextCursor cursor(output->document());
  cursor.movePosition(QTextCursor::Start);
  cursor.select(QTextCursor::BlockUnderCursor);
  cursor.insertText(line);
}

void removeMiningOutputLine(QTextEdit* output, const QString& rawLine) {
  if (!output) {
    return;
  }

  const QString line = normalizeMiningOutputLine(rawLine);
  QTextBlock block = output->document()->begin();
  while (block.isValid()) {
    const QTextBlock next = block.next();
    if (block.text() == line) {
      QTextCursor cursor(block);
      cursor.select(QTextCursor::BlockUnderCursor);
      cursor.removeSelectedText();
      if (cursor.position() < output->document()->characterCount() - 1) {
        cursor.deleteChar();
      } else if (cursor.position() > 0) {
        cursor.deletePreviousChar();
      }
    }
    block = next;
  }
}

QString compactSv2Value(const QString& value, int head = 18, int tail = 10) {
  const QString trimmed = value.trimmed();
  if (trimmed.size() <= head + tail + 1) {
    return trimmed;
  }
  return trimmed.left(head) + QStringLiteral("...") + trimmed.right(tail);
}

QString sv2HashTexture(const QString& seed, int groups = 4) {
  QString texture;
  for (int i = 0; i < groups; ++i) {
    const QByteArray digest = QCryptographicHash::hash(
      (seed + QStringLiteral(":") + QString::number(i)).toUtf8(),
      QCryptographicHash::Sha256).toHex();
    if (!texture.isEmpty()) {
      texture += QLatin1Char(' ');
    }
    texture += QString::fromLatin1(digest.left(16));
  }
  return texture;
}

void appendMiningHtmlBlock(QTextEdit* output, const QString& html) {
  if (!output) {
    return;
  }

  flushMiningBlockFoundCard(output);
  QTextCursor cursor(output->document());
  cursor.movePosition(QTextCursor::End);
  if (!output->document()->isEmpty()) {
    cursor.insertBlock();
  }
  cursor.insertHtml(html);
  output->setTextCursor(cursor);
}

void appendSv2EventLine(QTextEdit* output,
                        const QString& label,
                        const QString& detail,
                        const QString& accent,
                        const QString& seed = QString()) {
  const QString time = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
  const QString texture = sv2HashTexture(seed.isEmpty() ? detail : seed, 1).left(12).toHtmlEscaped();
  const QString html =
    QStringLiteral(
      "<div style='white-space:pre; font-family:\"SF Mono\", Menlo, monospace; font-size:10px;'>"
      "<span style='color:#66737d;'>%1</span> "
      "<span style='color:%2; font-weight:700;'>%3</span> "
      "<span style='color:#e5edf1;'>%4</span>"
      " <span style='color:#303b40;'>%5</span>"
      "</div>")
      .arg(time.toHtmlEscaped(),
           accent,
           label.toHtmlEscaped(),
           detail.toHtmlEscaped(),
           texture);
  appendMiningHtmlBlock(output, html);
}

void appendSv2SessionHeader(QTextEdit* output,
                            const QString& backend,
                            const QString& pool,
                            const QString& pubkey,
                            const QString& payout,
                            const QString& payoutScript,
                            const QString& workHint) {
  const QString accent = backend.contains(QStringLiteral("GPU"), Qt::CaseInsensitive)
    ? QStringLiteral("#6ee7f2")
    : QStringLiteral("#95d66b");
  const QString seed = pool + payoutScript + backend;
  const QString html =
    QStringLiteral(
      "<div style='white-space:pre; font-family:\"SF Mono\", Menlo, monospace; font-size:10px;'>"
      "<span style='color:%1; font-weight:700;'>SV2 POOL SESSION</span>"
      " <span style='color:#7d8b94;'>%2</span><br>"
      "<span style='color:#66737d;'>pool</span>   <span style='color:#edf6f2;'>%3</span><br>"
      "<span style='color:#66737d;'>pubkey</span> <span style='color:#edf6f2;'>%4</span><br>"
      "<span style='color:#66737d;'>payout</span> <span style='color:#edf6f2;'>%5</span><br>"
      "<span style='color:#66737d;'>script</span> <span style='color:#b9c9d0;'>%6</span><br>"
      "<span style='color:#66737d;'>work</span>   <span style='color:#edf6f2;'>%7</span><br>"
      "<span style='color:#334047;'>%8</span>"
      "</div>")
      .arg(accent,
           backend.toHtmlEscaped(),
           pool.toHtmlEscaped(),
           compactSv2Value(pubkey, 14, 8).toHtmlEscaped(),
           compactSv2Value(payout, 24, 14).toHtmlEscaped(),
           compactSv2Value(payoutScript, 28, 18).toHtmlEscaped(),
           workHint.toHtmlEscaped(),
           sv2HashTexture(seed, 3).toHtmlEscaped());
  appendMiningHtmlBlock(output, html);
}

}  // namespace

qint64 MainWindow::appUptimeSeconds() const {
    if (app_started_at_ms_ == 0) return 0;
    return (QDateTime::currentMSecsSinceEpoch() - app_started_at_ms_) / 1000;
}

MainWindow::MainWindow(dinero::qt::DaemonBootstrapOwner daemonBootstrapOwner,
                       QWidget* parent, const QString& dataDir)
    : QMainWindow(parent)
    , rpc_(new RpcClient(this, dataDir))
    , changeAddrMgr_(new ChangeAddressManager(QString(), this))
    , txTracker_(new TransactionTracker(QString(), rpc_, this))
    , bannerQueue_(nullptr)
    , connectionMgr_(new ConnectionManager(this))
#ifdef DIN_EXPERIMENTAL_FEATURES
    , ws_(new WebSocketClient("ws://127.0.0.1:21000", this))
#endif
#ifdef HAVE_QT_QUICK
    , rpcHelper_(new RpcHelper(this))
#endif
    , refreshTimer_(new QTimer(this))
    , miningProcess_(nullptr)
    , localStratumProcess_(nullptr)
    , daemonProcess_(nullptr)
    , suppressErrorDialogs_(false)
#ifdef HAVE_QT_QUICK
    , miningWidget_(nullptr)
#endif
    , miningStatsTimer_(new QTimer(this))
    , miningFocusDimTimer_(new QTimer(this))
    , miningCinematicTimer_(new QTimer(this))
    , btnRescanWallet_(nullptr)
    , singleWalletMode_(false)
    , autoLoadDefaultAttempted_(false)
    , walletUnlocked_(false)
    , walletRescanning_(false)
    , walletSwitchInFlight_(false)
    , shuttingDown_(false)
    , safeModeRescanRetryTimer_(new QTimer(this))
    , safeModeRescanRetryAttempts_(0)
    , safeModeRescanRetryScheduled_(false)
    , unlockCountdownTimer_(new QTimer(this))
    , unlockSecondsRemaining_(0)
    , currentWalletName_("")
    , pendingWalletOpenName_("")
    , lblMiningPhase_(nullptr)
    , lblNextReward_(nullptr)
    , lblDifficulty_(nullptr)
    , txtMiningInfo_(nullptr)
{
  
  DesktopStyle::install();
  miningCinemaClock_.start();
  setWindowTitle(tr("Dinero Wallet"));
#if defined(Q_OS_MAC)
  // A macOS title-bar proxy icon needs an on-disk file in the app bundle.
  const auto logo = QDir(QCoreApplication::applicationDirPath())
                        .absoluteFilePath(QStringLiteral("../Resources/Dinero-Coin.png"));
  if (QFileInfo::exists(logo)) setWindowFilePath(logo);
#endif

  // Fit window to screen — never taller than available space
  QRect screenRect = QGuiApplication::primaryScreen()->availableGeometry();
  int maxH = screenRect.height() - 60;
  resize(qMin(1200, screenRect.width()), qMin(maxH, 900));
  setMaximumHeight(maxH); // hard cap — prevents layout from pushing window off screen
  move(screenRect.x() + qMax(0, (screenRect.width() - width()) / 2),
       screenRect.y() + qMax(0, (screenRect.height() - height()) / 2));

  // RPC client auto-discovers and loads cookie in its constructor
#ifdef DIN_EXPERIMENTAL_FEATURES
  // Share the same datadir with WebSocket client for authentication
  ws_->setDatadir(rpc_->datadir());
  bool wsCookieLoaded = ws_->loadCookie();
  if (wsCookieLoaded) {
    qDebug() << "MainWindow: WebSocket cookie loaded successfully";
  } else {
#else
  if (false) {  // Keep same structure when WebSockets disabled
#endif
    qWarning() << "MainWindow: WebSocket cookie loading failed - live updates may not work";
  }

  // Set the profile before building the wallet picker, backup controls
  // and runtime labels. All three must refer to the same folder as Core.
  recoveredProfile_ = !dataDir.isEmpty() &&
      dinero::qt::ReadWalletRecoveryMarker(dataDir).has_value();
  checkingRecoveredHistory_ = recoveredProfile_;
  setupUI();
  if (checkingRecoveredHistory_) updateWalletBalanceDisplay();
  // macOS sizes tabs without the stylesheet padding, so there is no slack and
  // an elidable label shows as "Colle…". Never cut a tab's name.
  for (QTabBar* bar : findChildren<QTabBar*>()) bar->setElideMode(Qt::ElideNone);
  
  // ═══════════════════════════════════════════════════════════════
  // 🛡️ ConnectionManager Setup (Bulletproof Connection Management)
  // ═══════════════════════════════════════════════════════════════
  // Health and wallet requests must reach the same selected daemon. RpcClient
  // may have discovered a non-default local port or an explicit RPC endpoint.
  connectionMgr_->setDaemonUrl(rpc_->currentServer());
  connectionMgr_->setCookiePath(QDir(rpc_->datadir()).filePath(".cookie"));
  connectionMgr_->setHealthCheckInterval(5000);   // Check every 5 seconds
  // Windows slow-start: a node with many wallets at high height can take ~150s
  // to serve RPC. 10 retries gave up before that, leaving the GUI disconnected
  // even after dinerod came up. Keep trying well past the init window.
  connectionMgr_->setMaxRetries(40);
  
  // Connect ConnectionManager signals
  QObject::connect(connectionMgr_, &ConnectionManager::connected,
                   this, &MainWindow::onDaemonConnected);
  QObject::connect(connectionMgr_, &ConnectionManager::disconnected,
                   this, &MainWindow::onDaemonDisconnected);
  QObject::connect(connectionMgr_, &ConnectionManager::stateChanged,
                   this, &MainWindow::updateConnectionStatus);
  QObject::connect(connectionMgr_, &ConnectionManager::statusMessage,
                   this, &MainWindow::onConnectionStatusMessage);
  QObject::connect(connectionMgr_, &ConnectionManager::blockchainSynced,
                   this, &MainWindow::onBlockchainSyncUpdate);
  QObject::connect(connectionMgr_, &ConnectionManager::reconnecting,
                   this, [this](int attempt, int maxAttempts) {
    lblConnectionStatus_->setText(QString("Reconnecting (%1/%2)").arg(attempt).arg(maxAttempts));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
  });
  
  // Auto-connect ConnectionManager for wallet/address operations
  connectionMgr_->connectToDaemon();

  // Show elapsed startup time, not a promised ETA: the one-time migration of
  // a large existing chain database can take much longer than an ordinary
  // cold start. Auto-dismiss the moment RPC is actually ready.
  //
  // MUST be a plain widget-based QDialog, NOT a QMessageBox. On macOS a
  // QMessageBox is presented as a native NSAlert that spins its own nested
  // modal run loop (runModalForWindow:), and Qt QTimers do NOT fire inside that
  // loop — so a QMessageBox-based countdown parks the main thread in the modal
  // loop and its own tick timer never runs, freezing the display at 3:00. A
  // non-modal QDialog uses no native modal loop, so the tick fires and the
  // countdown actually counts down.
  QTimer::singleShot(2000, this, [this]() {
    if (shuttingDown_ || (connectionMgr_ && connectionMgr_->isConnected())) {
      return;  // already connected (fast start / adopted a warm daemon)
    }
    auto* box = new QDialog(this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setModal(false);
    box->setWindowTitle(tr("Starting Dinero."));

    auto* layout = new QVBoxLayout(box);
    auto* titleLabel = new QLabel(box);
    titleLabel->setTextFormat(Qt::PlainText);
    QFont titleFont = titleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 1);
    titleLabel->setFont(titleFont);
    auto* infoLabel = new QLabel(box);
    infoLabel->setTextFormat(Qt::PlainText);
    infoLabel->setWordWrap(true);
    layout->addWidget(titleLabel);
    layout->addWidget(infoLabel);
    auto* btnRow = new QHBoxLayout();
    btnRow->addStretch();
    auto* hideBtn = new QPushButton("Hide", box);  // optional dismiss; waiting is fine
    btnRow->addWidget(hideBtn);
    layout->addLayout(btnRow);
    QObject::connect(hideBtn, &QPushButton::clicked, box, &QDialog::close);

    auto elapsed = std::make_shared<int>(0);
    const QString startDatadir = rpc_ && !rpc_->datadir().trimmed().isEmpty()
                                     ? rpc_->datadir() : defaultDineroDataDir();
    auto render = [titleLabel, infoLabel, startDatadir](int secs) {
      titleLabel->setText(QString("Starting the Dinero node — %1:%2 elapsed")
                              .arg(secs / 60)
                              .arg(secs % 60, 2, 10, QChar('0')));
      // What the node says it is doing. Each start begins with an empty log.
      const auto startup = dinero::qt::readDaemonStartup(startDatadir);
      const QString step = dinero::qt::daemonStartupText(startup.value_or(dinero::qt::DaemonStartup{}));
      infoLabel->setText(step + QStringLiteral("\n\n") + QString(
          secs < 180
            ? "Please keep the app open; the wallet connects automatically "
              "when the node is ready."
            : "A large database may take several minutes to check, including "
              "after a restart. Keep the app open; the wallet connects when "
              "the node is ready."));
    };
    render(*elapsed);

    auto* tick = new QTimer(box);
    tick->setInterval(1000);
    QObject::connect(tick, &QTimer::timeout, box, [this, box, elapsed, render]() {
      if (connectionMgr_ && connectionMgr_->isConnected()) {
        box->close();
        return;
      }
      ++(*elapsed);
      render(*elapsed);
    });
    tick->start();

    // A small three-step motion in the title shows that startup is alive
    // even while the elapsed time advances more slowly below it.
    auto* dots = new QTimer(box);
    dots->setInterval(600);
    auto dotCount = std::make_shared<int>(1);
    QObject::connect(dots, &QTimer::timeout, box, [box, dotCount]() {
      *dotCount = *dotCount % 3 + 1;
      box->setWindowTitle(QStringLiteral("Starting Dinero") + QString(*dotCount, QChar('.')));
    });
    dots->start();

    // Close the moment the daemon connects, even between ticks.
    QObject::connect(connectionMgr_, &ConnectionManager::connected, box,
                     [box]() { box->close(); });

    box->show();  // non-modal: countdown updates while the app keeps working
  });


  // Connect RPC signals (legacy - will be phased out)
  connect(rpc_, &RpcClient::rpcResult, this, &MainWindow::onRpcResult);
  connect(rpc_, &RpcClient::rpcResult, txTracker_, &TransactionTracker::onPollRpcResult);
  connect(rpc_, &RpcClient::rpcError, txTracker_, &TransactionTracker::onPollRpcError);

  // Phase 4: Release change reservation on terminal events (evicted/failed/replaced)
  connect(txTracker_, &TransactionTracker::terminalEvent, this,
      [this](const TerminalAdvisoryEvent& event) {
    if (changeAddrMgr_ && !event.reservationId.isEmpty()) {
      changeAddrMgr_->release(event.reservationId);
    }
  });

  connect(rpc_, &RpcClient::rpcError, this, &MainWindow::onRpcError);
  connect(rpc_, &RpcClient::serverChanged, this, [this](const QString& newServer) {
    lblConnectionStatus_->setText(tr("Connected"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
    lblConnectionStatus_->setToolTip(newServer);
  });
  connect(rpc_, &RpcClient::connectionOk, this, [this]() {
    lblConnectionStatus_->setText(tr("Connected"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
    lblConnectionStatus_->setToolTip(rpc_->currentServer());
  });
  connect(rpc_, &RpcClient::connectionFailed, this, [this](const QString& reason) {
    lblConnectionStatus_->setText(tr("Connection issue"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
    lblConnectionStatus_->setToolTip(reason);
  });

  // Wallet unlock countdown timer (ticks every second)
  connect(unlockCountdownTimer_, &QTimer::timeout, this, &MainWindow::onUnlockCountdownTick);

  // Auto-retry wallet rescan when node safe mode (deep reorg) temporarily blocks it.
  safeModeRescanRetryTimer_->setSingleShot(true);
  connect(safeModeRescanRetryTimer_, &QTimer::timeout, this, [this]() {
    safeModeRescanRetryScheduled_ = false;
    if (!walletRescanning_) {
      return;
    }
    if (lblSyncProgress_) {
      lblSyncProgress_->setText(tr("Retrying blockchain scan..."));
    }
    rpc_->call("wallet.rescanblockchain", QJsonArray());
  });

#ifdef DIN_EXPERIMENTAL_FEATURES
  // Connect WebSocket signals
  connect(ws_, &WebSocketClient::connected, this, &MainWindow::onWsConnected);
  connect(ws_, &WebSocketClient::disconnected, this, &MainWindow::onWsDisconnected);
  connect(ws_, &WebSocketClient::connectionError, this, &MainWindow::onWsError);
  connect(ws_, &WebSocketClient::newBlockReceived, this, &MainWindow::onWsNewBlock);
  connect(ws_, &WebSocketClient::newTransactionReceived, this, &MainWindow::onWsNewTransaction);
  connect(ws_, &WebSocketClient::miningInfoReceived, this, &MainWindow::onWsMiningInfo);
  connect(ws_, &WebSocketClient::networkInfoReceived, this, &MainWindow::onWsNetworkInfo);
  connect(ws_, &WebSocketClient::mempoolUpdateReceived, this, &MainWindow::onWsMempoolUpdate);
  connect(ws_, &WebSocketClient::syncProgressReceived, this, &MainWindow::onWsSyncProgress);
#endif
  
  // Auto-refresh every 5 seconds (start after window is shown)
  connect(refreshTimer_, &QTimer::timeout, this, &MainWindow::refresh);
  
  // Mining stats update. Process miners own their own live status row;
  // daemon-backed solo mining still polls mining.info RPC.
  connect(miningStatsTimer_, &QTimer::timeout, this, [this]() {
    if (miningProcess_ && miningProcess_->state() == QProcess::Running) {
      updateMiningStats();
      return;
    }
    rpc_->miningInfo();
  });

  miningFocusDimTimer_->setSingleShot(true);
  connect(miningFocusDimTimer_, &QTimer::timeout, this, [this]() {
    if (isMining_ && miningOutputVisible() && !DesktopStyle::reducedMotion()) {
      applyMiningFocusDim(true);
    }
  });

  // One timer drives both modes. Sample at most five headers a second even
  // when the decorative layer refreshes more often.
  connect(miningCinematicTimer_, &QTimer::timeout,
          this, &MainWindow::updateMiningOutputCinematicFrame);
  miningCinematicTimer_->setInterval(dinero::qt::kHashEngineIntervalMs);
  
  // Delayed initial refresh (after GUI is fully loaded)
  QTimer::singleShot(3000, this, [this]() {
    refreshTimer_->start(5000);
    refresh();
  });

  // Production main.cpp already bootstraps dinerod before constructing this
  // window. Scheduling another launch while that daemon is still rebuilding
  // wallet state races two processes against the same datadir; the losing
  // process's retry cleanup can then kill the legitimate first daemon. Only a
  // standalone MainWindow owner may schedule this fallback.
  if (dinero::qt::ShouldScheduleWindowDaemonStart(daemonBootstrapOwner)) {
    QTimer::singleShot(1500, this, &MainWindow::maybeAutoStartDaemon);
  }

  // #295: visible timeout on the startup wait. If RPC never comes up the
  // user previously stared at "Connecting..." forever with no explanation.
  // A node reopening a large chain database can take several minutes to serve
  // RPC. The handler no-ops once connected, so this only delays the notice for
  // a startup that is still in progress after five minutes.
  QTimer::singleShot(kStartupWatchdogMs, this, &MainWindow::onStartupWatchdogTimeout);

  // Cmd+K dashboard. The AI assistant surface is temporarily hidden by
  // kShowAiAssistantPanel, but the shortcut remains the dashboard entry point.
  aiToggleShortcut_ = new QShortcut(QKeySequence("Ctrl+K"), this);
  connect(aiToggleShortcut_, &QShortcut::activated, this, &MainWindow::onToggleAiPanel);

  // Initial state before auto-start logic settles.
  btnStartDaemon_->setVisible(true);
  btnStopDaemon_->setVisible(false);
  lblConnectionStatus_->setText(tr("Daemon stopped"));
  lblConnectionStatus_->setStyleSheet(headerPillStyle());
}

MainWindow::~MainWindow() {
  delete desktop_;
  desktop_ = nullptr;
  shuttingDown_ = true;

  if (minerCtrl_) {
    QObject::disconnect(minerCtrl_, nullptr, this, nullptr);
    minerCtrl_->shutdownSilently();
    delete minerCtrl_;
    minerCtrl_ = nullptr;
    isMining_ = false;
  }

  if (connectionMgr_) {
    QObject::disconnect(connectionMgr_, nullptr, this, nullptr);
    connectionMgr_->disconnectFromDaemon();
  }
  if (rpc_) {
    QObject::disconnect(rpc_, nullptr, this, nullptr);
  }

  // CRITICAL: Stop mining stats timer to prevent callbacks on deleted widgets
  if (miningStatsTimer_) {
    miningStatsTimer_->stop();
    miningStatsTimer_->disconnect(); // Disconnect all signal handlers
  }
  if (miningFocusDimTimer_) {
    miningFocusDimTimer_->stop();
    miningFocusDimTimer_->disconnect();
  }
  if (miningCinematicTimer_) {
    miningCinematicTimer_->stop();
    miningCinematicTimer_->disconnect();
  }
  
  // CRITICAL: Clean up mining process before widgets are destroyed
  if (miningProcess_) {
    // FIRST: Block all signals to prevent ANY callbacks during destruction
    miningProcess_->blockSignals(true);

    // THEN: Disconnect ALL signals to prevent callbacks during destruction
    miningProcess_->disconnect();

    // FINALLY: Stop the process if it's running
    if (miningProcess_->state() == QProcess::Running) {
      miningProcess_->terminate();
      if (!miningProcess_->waitForFinished(2000)) {
        miningProcess_->kill();
        miningProcess_->waitForFinished(1000);
      }
    }

    // Delete the process
    delete miningProcess_;
    miningProcess_ = nullptr;
  }

  if (localStratumProcess_) {
    localStratumProcess_->blockSignals(true);
    localStratumProcess_->disconnect();
    if (localStratumProcess_->state() == QProcess::Running) {
      localStratumProcess_->terminate();
      if (!localStratumProcess_->waitForFinished(2000)) {
        localStratumProcess_->kill();
        localStratumProcess_->waitForFinished(1000);
      }
    }
    delete localStratumProcess_;
    localStratumProcess_ = nullptr;
  }

  // CRITICAL: Shutdown daemon if it was started by this GUI
  if (daemonProcess_) {
    qDebug() << "Shutting down daemon...";

    dinero::qt::stopDaemonOrKill(daemonProcess_);

    delete daemonProcess_;
    daemonProcess_ = nullptr;
    qDebug() << "Daemon shutdown complete";
  }
}

void MainWindow::setupUI() {
  // Tab names and other tooltips show on hover even while another app is in
  // front (macOS otherwise shows tooltips only for the active window).
  setAttribute(Qt::WA_AlwaysShowToolTips, true);
  auto *central = new QWidget;
  setCentralWidget(central);

  // Help menu with About Dinero action. Shows the release tag baked in
  // at build time via DINERO_RELEASE_TAG (set by CMake) so users can
  // identify which preview/rc they are running. Added in rc6;
  // compact stylesheet added in rc7.1 to close the visual gap with
  // the Windows title bar.
  // Let Qt measure the translated titles. A fixed height makes Qt move
  // every item into the overflow menu when a script needs taller glyphs.
  auto *menuBar = new QMenuBar(this);
  menuBar->setStyleSheet(
    "QMenuBar { background: #181b20; color: #d6dde6; "
    "padding: 0px; spacing: 8px; "
    "border-bottom: 1px solid #2f343c; } "
    "QMenuBar::item { padding: 2px 10px; background: transparent; color: #c8d0d9; } "
    "QMenuBar::item:selected { background: #2d323b; color: #eef2f6; } "
    "QMenuBar::item:pressed { background: #353b45; }"
  );
  // On unless the user turned it off (PortMapPolicy). Takes effect on the
  // next daemon restart.
  auto *networkMenu = menuBar->addMenu(tr("&Network"));
  auto *services = networkMenu->addAction(tr("P2P pools and watchtowers…"));
  connect(services, &QAction::triggered, this, [this]() {
    if (rpc_ && ServiceDiscoveryPolicy::editServices(this, rpc_->datadir()) && cmbMiningMode_) {
      cmbMiningMode_->setCurrentIndex(cmbMiningMode_->findData("sv2_discovered"));
    }
  });
  auto *portmapAction = networkMenu->addAction(tr("Enable router port mapping (UPnP/NAT-PMP)"));
  portmapAction->setCheckable(true);
  portmapAction->setChecked(PortMapPolicy::enabled(QSettings()));
  connect(portmapAction, &QAction::toggled, this, [this](bool enabled) {
    QSettings().setValue(p2pPortMapAllowedKey(), enabled);
    QMessageBox::information(this, tr("Router port mapping"),
        enabled
          ? tr("Router port mapping will be enabled on the next daemon restart "
               "(File → Quit, then reopen Dinero).")
          : tr("Router port mapping will be disabled on the next daemon restart "
               "(File → Quit, then reopen Dinero)."));
  });

  auto *helpMenu = menuBar->addMenu(tr("&Help"));
  auto *aboutAction = helpMenu->addAction(tr("&About Dinero"));
  connect(aboutAction, &QAction::triggered, this, [this]() {
    const QString version = QCoreApplication::applicationVersion();
    const QString aboutText = tr(
        "<h3>Dinero Wallet</h3>"
        "<p>Version: <b>%1</b></p>"
        "<p>Real Money For Free People.<br>"
        "Post-quantum, utreexo-native, fair-launched.</p>"
        "<hr>"
        "<p style='color:#888;font-size:90%;'>"
        "Built from <code>DineroLabs/Dinero-Coin</code> + "
        "<code>DineroLabs/dinero-qt</code>."
        "</p>"
        "<p><a href='https://dinero-coin.com'>dinero-coin.com</a> &nbsp;·&nbsp; "
        "<a href='https://github.com/DineroLabs'>github.com/DineroLabs</a></p>"
    ).arg(version);
    QMessageBox::about(this, tr("About Dinero"), aboutText);
  });
  setMenuBar(menuBar);

  auto *mainLayout = new QVBoxLayout(central);
  central->setStyleSheet(DesktopStyle::page());
  
  // Wallet name indicator kept for internal status updates only.
  lblWalletName_ = new QLabel(tr("Wallet: none"));
  lblWalletName_->setStyleSheet(headerPillStyle());
  lblWalletName_->setMinimumWidth(0);
  lblWalletName_->setMaximumWidth(190);
  lblWalletName_->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
  lblWalletName_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
  lblWalletName_->setToolTip(tr("No wallet loaded. Create or restore a wallet to get started."));
  lblWalletName_->setVisible(false);

  cmbWalletSelector_ = new QComboBox;
  cmbWalletSelector_->setMinimumWidth(145);
  cmbWalletSelector_->setMaximumWidth(200);
  cmbWalletSelector_->setFixedHeight(30);
  cmbWalletSelector_->setStyleSheet(
    "QComboBox { background: #1f2328; color: #d7dde5; border: 1px solid #353b44; "
    "border-radius: 8px; padding: 0 8px; font-size: 12px; } "
    "QComboBox::drop-down { subcontrol-origin: padding; subcontrol-position: center right; width: 22px; border-left: 1px solid #353b44; background: #21262c; border-top-right-radius: 8px; border-bottom-right-radius: 8px; } QComboBox::down-arrow { width: 0; height: 0; margin-right: 7px; border-left: 5px solid transparent; border-right: 5px solid transparent; border-top: 6px solid #c4cdd9; } QComboBox::down-arrow:disabled { border-top: 6px solid #5b6470; }");
  cmbWalletSelector_->setToolTip(tr("Select a wallet to load"));
  cmbWalletSelector_->setEnabled(false);
  cmbWalletSelector_->setVisible(!singleWalletMode_);

  btnLoadWallet_ = new QPushButton(tr("Load Wallet"));
  btnLoadWallet_->setStyleSheet(chromeButtonStyle());
  btnLoadWallet_->setToolTip(tr("Load selected wallet"));
  btnLoadWallet_->setEnabled(false);
  btnLoadWallet_->setVisible(!singleWalletMode_);
  connect(btnLoadWallet_, &QPushButton::clicked, this, &MainWindow::onLoadSelectedWallet);

  btnRenameWallet_ = new QPushButton(tr("Rename…"));
  btnRenameWallet_->setStyleSheet(chromeButtonStyle());
  btnRenameWallet_->setToolTip(tr("Rename the selected wallet"));
  btnRenameWallet_->setEnabled(false);
  btnRenameWallet_->setVisible(!singleWalletMode_);
  connect(btnRenameWallet_, &QPushButton::clicked, this, &MainWindow::onRenameSelectedWallet);

  lblWalletFingerprint_ = new QLabel;
  lblWalletFingerprint_->setObjectName("walletFingerprint");
  lblWalletFingerprint_->setStyleSheet("QLabel { background: transparent; color: #9fb3c8; }");
  lblWalletFingerprint_->setTextInteractionFlags(Qt::TextSelectableByMouse);
  lblWalletFingerprint_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
  connect(cmbWalletSelector_, &QComboBox::currentTextChanged, this, [this]() {
    updateWalletSwitcherState();
  });

  // Keep the status and countdown separate from the action label.
  btnWalletLock_ = new QPushButton(tr("Unlock Wallet"));
  btnWalletLock_->setStyleSheet(chromeButtonStyle());
  btnWalletLock_->setToolTip(tr("Unlock wallet to enable Taproot signing and transactions"));
  connect(btnWalletLock_, &QPushButton::clicked, this, &MainWindow::onWalletLockToggle);

  btnEncryptWallet_ = new QPushButton(tr("Encrypt Wallet"));
  btnEncryptWallet_->setStyleSheet(chromeButtonStyle());
  connect(btnEncryptWallet_, &QPushButton::clicked, this, [this]() { onEncryptWallet(); });

  // Phase 5: Advisory banner queue (popup-based)
  bannerQueue_ = new AdvisoryBannerQueue(QString(), this, this);
  connect(txTracker_, &TransactionTracker::terminalEvent,
          bannerQueue_, &AdvisoryBannerQueue::enqueue);

  // Tab widget
  auto *tabs = new QTabWidget;
  tabs->setObjectName(QStringLiteral("mainNavigationTabs"));
  tabs->setIconSize(QSize(16, 16));
  // On macOS a tab bar without scroll buttons demands the full width of every
  // named tab as its minimum, so the window could not be made narrower than
  // the names and the switch to icon-only tabs below never got a chance.
  tabs->tabBar()->setUsesScrollButtons(true);
  mainTabs_ = tabs;
  // A small light circling the content frame (decorative, low cost).
  if (QSettings().value("desktop/decorativeBorder",false).toBool() && !DesktopStyle::reducedMotion()) new BorderComet(tabs);
  // Icon-only tabs when the full names do not fit; names come back when they do.
  class CompactTabsWatcher : public QObject {
  public:
    CompactTabsWatcher(QTabWidget* tabs, std::function<void()> update)
        : QObject(tabs), tabs_(tabs), update_(std::move(update)) {
      tabs->installEventFilter(this);
      tabs->tabBar()->installEventFilter(this);
    }
    bool eventFilter(QObject* watched, QEvent* event) override {
      const bool resized = watched == tabs_ && event->type() == QEvent::Resize;
      const bool tabsChanged = watched == tabs_->tabBar() && event->type() == QEvent::LayoutRequest &&
                               tabs_->count() != lastCount_;
      if ((resized || tabsChanged) && !busy_) {
        busy_ = true;
        lastCount_ = tabs_->count();
        update_();
        busy_ = false;
      }
      return false;
    }
  private:
    QTabWidget* tabs_;
    std::function<void()> update_;
    int lastCount_ = -1;
    bool busy_ = false;
  };
  new CompactTabsWatcher(tabs, [this]() { updateCompactTabs(); });
  connect(tabs, &QTabWidget::currentChanged, this, [this](int index) {
    updateMiningFocusDimState();
    setMiningOutputCinematicEnabled(isMining_);
    const QString selectedTab = mainTabName(mainTabs_, index);
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
    // The Wallet page shows the Orchard balance and counts it in the total.
    if (orchardWidget_) orchardWidget_->setBalanceWanted(selectedTab == QStringLiteral("Wallet"));
#endif
    if (selectedTab == QStringLiteral("Receive"))
      rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
    else if (selectedTab == QStringLiteral("Transactions"))
      loadTransactionHistory();
    if (isUtxoTabActive()) {
      renderUtxoPage();
      requestUtxoRefresh();
    }
    // Keep one composer and one set of RPC state; show covenant creation next
    // to contract management, and payment composition on Send.
    if (sendComposer_ && sendComposerHome_ && covenantComposerHome_) {
      const bool covenants = mainTabName(mainTabs_, index).contains("Covenants");
      const bool payments = mainTabName(mainTabs_, index).contains("Send");
      if (covenants || payments) {
        auto* destination = covenants ? covenantComposerHome_ : sendComposerHome_;
        destination->addWidget(sendComposer_);
        sendComposer_->show();
        if (cmbSendAction_) cmbSendAction_->setVisible(!covenants);
        if (covenantKindPublic_) covenantKindPublic_->setVisible(covenants);
        if (covenantKindPrivate_) covenantKindPrivate_->setVisible(covenants);
        const QString desired = covenants ? "public_contract" : "public_transfer";
        if (cmbSendAction_ && ((covenants && currentSendMode() != "private_contract") || (payments && (currentSendMode() == "public_contract" || currentSendMode() == "private_contract"))))
          cmbSendAction_->setCurrentIndex(cmbSendAction_->findData(desired));
      }
    }
    // Auto-refresh contracts when the Covenants tab is selected
    if (mainTabs_ && mainTabName(mainTabs_, index).contains("Covenants")) {
        refreshContractsList();
    }
  });

  // Content area: tabs + Cmd+K dashboard side panel.
  auto *contentArea = new QWidget;
  auto *contentLayout = new QHBoxLayout(contentArea);
  contentLayout->setContentsMargins(0, 0, 0, 0);
  contentLayout->setSpacing(0);
  contentLayout->addWidget(tabs, 1);

  if (app_started_at_ms_ == 0) {
      app_started_at_ms_ = QDateTime::currentMSecsSinceEpoch();
  }
  if (kShowAiAssistantPanel) {
    aiPanel_ = new AiPanel(rpc_->datadir(), nullptr);  // re-parented by CmdKPanel below
  }
  cmdKPanel_ = new dinero::qt::dashboard::CmdKPanel(rpc_, aiPanel_, contentArea);
  cmdKPanel_->setPanelWidth(0);
  // Feed qt-side local state into the dashboard: mining flags the daemon
  // doesn't see + app uptime since the daemon has no getuptime method.
  cmdKPanel_->setLocalMiningProvider([this]() {
      dinero::qt::dashboard::LocalMiningState s;
      s.active     = isMiningLocal();
      s.miner_type = activeMinerType();
      s.hashrate   = currentHashrate();
      s.app_uptime = std::chrono::seconds(appUptimeSeconds());
      return s;
  });
  contentLayout->addWidget(cmdKPanel_);

  upgradeBanner_ = new UpgradeBanner(central);
  mainLayout->addWidget(upgradeBanner_);
  mainLayout->addWidget(contentArea, 1);
  startUpdateChecks();

  // AI Status Strip: parked with the AI assistant surface. The dashboard
  // remains available through Ctrl+K.
  if (kShowAiAssistantPanel) {
    aiStatusStrip_ = new AiStatusStrip(central);
    connect(aiStatusStrip_, &AiStatusStrip::clicked, this, &MainWindow::onToggleAiPanel);
    mainLayout->addWidget(aiStatusStrip_);
  }
  
  // === Overview Tab ===
  {
    auto *overview = new QWidget;
    auto *layout = new QVBoxLayout(overview);
    // The Overview rows share one 3:2 column split and one gutter, and the
    // split alone decides card widths (size hints ignored horizontally), so the
    // right-hand cards (rewards, resources, mempool) share one left edge.
    constexpr int kOverviewLeftStretch = 3;
    constexpr int kOverviewRightStretch = 2;
    constexpr int kOverviewGutter = 12;
    auto overviewColumnCard = [](QWidget* card) {
      card->setSizePolicy(QSizePolicy::Ignored, card->sizePolicy().verticalPolicy());
    };
    auto *topRow = new QHBoxLayout;
    topRow->setSpacing(kOverviewGutter);
    topRow->setSpacing(12);
    
    auto *infoGroup = new QGroupBox(tr("Coins and halving"));
    infoGroup->setObjectName("overviewCoinsCard");
    auto *infoLayout = new QVBoxLayout(infoGroup);
    infoGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    
    // Name on the left, value right-aligned (InfoRow keeps "Name: value" text).
    lblHeight_ = new InfoRow("Height: -");
    lblHeaders_ = new InfoRow("Headers: -");
    lblConnections_ = new InfoRow("Connections: -");
    lblMempool_ = new InfoRow("Mempool: -");
    lblMempool_->hide();  // the Mempool card already shows this
    lblPhase_ = new InfoRow("Next halving: -");
    lblSupply_ = new InfoRow("Supply: -");
    lblReward_ = new InfoRow("Next Reward: -");
    lblHeight_->setValueStyle(InfoRow::ValueStyle::Scoreboard);
    lblHeaders_->setValueStyle(InfoRow::ValueStyle::Scoreboard);
    lblSupply_->setValueStyle(InfoRow::ValueStyle::Scoreboard);
    for (InfoRow* row : {lblConnections_, lblPhase_, lblReward_}) {
      row->setValueStyle(InfoRow::ValueStyle::SmallScoreboard);
    }
    lblSyncProgress_ = new QLabel("");
    lblSyncProgress_->setStyleSheet("QLabel { color: #cbd3dc; font-weight: 600; background: #262b32; border: 1px solid #373d46; border-radius: 6px; padding: 5px; }");
    
    // The live row above shows the height, the peers and the reward. These
    // rows stay for the status line and the exports that read them.
    for (QWidget* shownAbove : {static_cast<QWidget*>(lblHeight_), static_cast<QWidget*>(lblHeaders_),
                                static_cast<QWidget*>(lblConnections_), static_cast<QWidget*>(lblReward_),
                                static_cast<QWidget*>(lblSyncProgress_)}) {
      infoLayout->addWidget(shownAbove);
      shownAbove->hide();
    }
    const auto coinsNote = [](const QString& text) {
      auto* note = new QLabel(text);
      note->setWordWrap(true);
      note->setStyleSheet("QLabel { color: #9fb3c8; background: transparent; }");
      return note;
    };
    infoLayout->setSpacing(6);
    infoLayout->addWidget(lblSupply_);
    infoLayout->addWidget(coinsNote(tr("Every one of them was mined. None were made in advance.")));
    infoLayout->addSpacing(8);
    infoLayout->addWidget(lblPhase_);
    rewardSteps_ = new RewardSteps;
    rewardSteps_->setObjectName("overviewRewardSteps");
    rewardSteps_->setAccessibleName(tr("What a block pays over the years. The filled part is every coin mined so far."));
    rewardSteps_->setToolTip(rewardSteps_->accessibleName());
    infoLayout->addWidget(rewardSteps_);
    lblHalvingNote_ = coinsNote({});
    lblHalvingNote_->setObjectName("overviewHalvingNote");
    infoLayout->addWidget(lblHalvingNote_);
    infoLayout->addStretch();
    
    overviewColumnCard(infoGroup);
    topRow->addWidget(infoGroup, kOverviewLeftStretch);
    
    createValidationValues();
    auto* chainRow = new QWidget;
    chainRow->setObjectName("desktopConsensus");
    chainRow->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    topRow->setContentsMargins(0,0,0,0);
    chainRow->setLayout(topRow);

    auto* chainActivityRow = new QHBoxLayout;
    chainActivityRow->setSpacing(kOverviewGutter);
    chainActivityRow->setSpacing(12);
    // Who this node talks to. The newest blocks are in the live row above and
    // in the Explorer.
    auto* peersBox = new QGroupBox(tr("Peers"));
    peersBox->setObjectName("overviewPeersCard");
    auto* peersLayout = new QVBoxLayout(peersBox);
    peersLayout->setContentsMargins(10, 6, 10, 8);
    peersLayout->setSpacing(6);
    lblPeersCount_ = new QLabel(tr("%1 peers").arg(0));
    lblPeersCount_->setObjectName("overviewPeersCount");
    lblPeersCount_->setStyleSheet("QLabel { font-size: 18px; font-weight: bold; color: #d6dde6; }");
    lblPeersStatus_ = new QLabel(tr("Disconnected"));
    lblPeersStatus_->setObjectName("overviewPeersStatus");
    lblPeersStatus_->setStyleSheet("QLabel { font-size: 11px; color: #a9b2bc; }");
    auto* peersSummary = new QHBoxLayout;
    peersSummary->setSpacing(10);
    auto* peerRange = new QLabel;
    peerRange->setObjectName("overviewPeersRange");
    for (auto* summary : {lblPeersCount_, peerRange, lblPeersStatus_}) {
      summary->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
      peersSummary->addWidget(summary);
    }
    peersSummary->addStretch();
    auto* peerDetails = new QPushButton(tr("Peer details"));
    peerDetails->setObjectName("overviewPeerDetails");
    peerDetails->setStyleSheet(chromeButtonStyle());
    connect(peerDetails, &QPushButton::clicked, this, [this] { if (desktop_) desktop_->openPeers(); });
    peersSummary->addWidget(peerDetails);
    peersLayout->addLayout(peersSummary);

    auto* overviewTable = new PeersTable(peerRange);
    tblPeersOverview_ = overviewTable;
    tblPeersOverview_->setObjectName("overviewPeersTable");
    tblPeersOverview_->setHorizontalHeaderLabels(
        {peerColumnTitle(), tr("Activity"), tr("Last Seen"), tr("Blocks Adv."), tr("Headers Adv."), tr("Validated"), tr("Client")});
    for (int column : {3, 4}) {
      if (auto* seenHeader = tblPeersOverview_->horizontalHeaderItem(column)) {
        seenHeader->setToolTip(tr(
            "Observed through this local node's P2P connection.\n"
            "This is not the remote node's active validated tip.\n"
            "Validation requires that node's authenticated blockchain RPC."));
      }
    }
    if (auto* validatedHeader = tblPeersOverview_->horizontalHeaderItem(5)) {
      validatedHeader->setToolTip(tr(
          "Validated chain height self-reported by the peer (extended ping).\n"
          "Shows — for peers on older builds that do not report it."));
    }
    tblPeersOverview_->verticalHeader()->setVisible(false);
    tblPeersOverview_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblPeersOverview_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblPeersOverview_->sortByColumn(5, Qt::DescendingOrder);
    tblPeersOverview_->setSortingEnabled(true);
    tblPeersOverview_->setStyleSheet(
      "QTableWidget { gridline-color: #3a4048; background: #1d2126; color: #d5dde6; } "
      "QHeaderView::section { background: #272c33; color: #d5dde6; padding: 4px; font-weight: bold; border: 1px solid #373d46; }"
    );
    peersLayout->addWidget(tblPeersOverview_, 1);
    overviewTable->sizeForSixRows();
    overviewColumnCard(peersBox);
    chainActivityRow->addWidget(peersBox, kOverviewLeftStretch);

    // ═══════════════════════════════════════════════════════════════════
    // 📊 MONITORING DASHBOARD (bottom half of Overview)
    // ═══════════════════════════════════════════════════════════════════
    
    // Keep node participation and local resources as fully independent cards.
    // The exposed page background between them provides the same section
    // separation used by the rows above, without drawing divider rules.
    auto *monitoringColumns = new QHBoxLayout;
    monitoringColumns->setContentsMargins(0, 0, 0, 0);
    monitoringColumns->setSpacing(kOverviewGutter);
    auto *nodeOperationBox = new QGroupBox(tr("Node operation"));
    auto *networkColumn = new QVBoxLayout(nodeOperationBox);
    networkColumn->setContentsMargins(10, 12, 10, 10);
    networkColumn->setSpacing(10);
    nodeOperationBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);

    auto* connectivityBox = new QWidget;
    auto* connectivityLayout = new QVBoxLayout(connectivityBox);
    connectivityLayout->setContentsMargins(0, 0, 0, 0);
    connectivityLayout->setSpacing(8);
    auto* contributionHeader = new QHBoxLayout;
    auto* contributionSummary = new QLabel(
        tr("Live node participation status. Manage Tor and relay controls in "
        "Settings → Network & Privacy."),
        connectivityBox);
    contributionSummary->setWordWrap(true);
    contributionSummary->setStyleSheet("QLabel { color: #9fb3c8; background: transparent; }");
    auto* btnNetworkSettings = new QPushButton(tr("Network settings"), connectivityBox);
    btnNetworkSettings->setStyleSheet(chromeButtonStyle());
    connect(btnNetworkSettings, &QPushButton::clicked, this, [tabs]() {
      for (int i = 0; i < tabs->count(); ++i) {
        if (mainTabName(tabs, i).contains("Settings", Qt::CaseInsensitive)) {
          tabs->setCurrentIndex(i);
          return;
        }
      }
    });
    // Compact: the explanation is the button's tooltip, and the button sits at
    // the end of the status tiles instead of on a row of its own.
    contributionSummary->hide();
    btnNetworkSettings->setToolTip(contributionSummary->text());
    delete contributionHeader;

    auto* contributionTiles = new QHBoxLayout;
    contributionTiles->setSpacing(8);
    auto addContributionTile = [contributionTiles, connectivityBox](const QString& title,
                                                                    QLabel*& valueLabel) {
      auto* tile = new QWidget(connectivityBox);
      tile->setStyleSheet(
          "QWidget { background: #171b20; border: 1px solid #2f363f; border-radius: 6px; }");
      // Label above value (as the Mempool tiles), so both fit beside the
      // Network settings button without truncation.
      auto* tileLayout = new QVBoxLayout(tile);
      tileLayout->setContentsMargins(10, 5, 10, 5);
      tileLayout->setSpacing(1);
      auto* titleLabel = new QLabel(title, tile);
      titleLabel->setStyleSheet(
          "QLabel { color: #8f9ba8; font-size: 10px; border: none; background: transparent; }");
      valueLabel = new QLabel(tr("Checking…"), tile);
      valueLabel->setStyleSheet(
          "QLabel { color: #d6dde6; font-size: 13px; font-weight: 600; border: none; background: transparent; }");
      tileLayout->addWidget(titleLabel);
      tileLayout->addWidget(valueLabel);
      contributionTiles->addWidget(tile, 1);
    };
    addContributionTile(tr("REACHABILITY"), lblOverviewReachability_);
    addContributionTile(tr("CONTRIBUTION"), lblOverviewContribution_);
    addContributionTile(tr("CONNECTIVITY"), lblOverviewConnectivity_);
    contributionTiles->addWidget(btnNetworkSettings);
    connectivityLayout->addLayout(contributionTiles);

    connectivityBox->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
    connectivityBox->setMaximumHeight(235);
    networkColumn->addWidget(connectivityBox);

    auto *cpuBox = new QGroupBox(tr("Resources & mining").replace("&", "&&"));
    auto *cpuLayout = new QVBoxLayout(cpuBox);
    cpuLayout->setContentsMargins(10, 10, 10, 8);
    cpuLayout->setSpacing(3);
    cpuBox->setObjectName("overviewMiningCard");
    cpuBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    lblCpuUsage_ = new QLabel("0%");
    lblCpuUsage_->setAlignment(Qt::AlignLeft);
    lblCpuUsage_->setStyleSheet("QLabel { font-size: 14px; font-weight: bold; }");
    cpuProgressBar_ = new QProgressBar;
    cpuProgressBar_->setRange(0, 100);
    cpuProgressBar_->setValue(0);
    cpuProgressBar_->setTextVisible(false);
    cpuProgressBar_->setFixedHeight(8);
    cpuProgressBar_->setStyleSheet(chromeProgressBarStyle());
    lblCpuTemp_ = new QLabel(tr("Temp: --"));
    lblPowerStatus_ = new QLabel(tr("Power: --"));
    lblCpuTemp_->setStyleSheet("QLabel { font-size: 11px; color: #c5ced8; }");
    lblPowerStatus_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
    auto* cpuHeader = new QHBoxLayout;
    cpuHeader->addWidget(new QLabel("CPU", cpuBox));
    cpuHeader->addStretch();
    cpuHeader->addWidget(lblCpuUsage_);
    // What this computer mines comes first, the sensors below it.
    auto* speed = new QHBoxLayout;
    speed->setSpacing(6);
    lblMiningSpeed_ = new MiningScoreboardLabel(QStringLiteral("0"));
    static_cast<MiningScoreboardLabel*>(lblMiningSpeed_)->setGlyphScale(1.7);
    lblMiningSpeed_->setObjectName("overviewMiningSpeed");
    lblMiningSpeed_->setMinimumHeight(30);
    lblMiningSpeed_->setStyleSheet("QLabel { color: #f2f5f9; }");
    lblMiningUnit_ = new QLabel(QStringLiteral("H/s"));
    lblMiningUnit_->setObjectName("overviewMiningUnit");
    lblMiningUnit_->setStyleSheet("QLabel { font-size: 14px; font-weight: 600; color: #b1bfcd; }");
    auto* openMining = new QPushButton(tr("Open Mining"));
    openMining->setObjectName("overviewOpenMining");
    openMining->setStyleSheet(chromeButtonStyle());
    connect(openMining, &QPushButton::clicked, this, [tabs] {
      for (int i = 0; i < tabs->count(); ++i)
        if (mainTabName(tabs, i) == QLatin1String("Mining")) tabs->setCurrentIndex(i);
    });
    speed->addWidget(lblMiningSpeed_);
    speed->addWidget(lblMiningUnit_, 0, Qt::AlignBottom);
    speed->addStretch();
    speed->addWidget(openMining, 0, Qt::AlignTop);
    lblMiningNote_ = new QLabel;
    lblMiningNote_->setObjectName("overviewMiningNote");
    lblMiningNote_->setWordWrap(true);
    lblMiningNote_->setStyleSheet("QLabel { color: #9fb3c8; }");
    cpuLayout->addLayout(speed);
    cpuLayout->addWidget(lblMiningNote_);
    cpuLayout->addSpacing(8);
    cpuLayout->addLayout(cpuHeader);
    cpuLayout->addWidget(cpuProgressBar_);
    cpuLayout->addSpacing(4);
    auto* sensors = new QGridLayout;
    sensors->setHorizontalSpacing(12);
    sensors->setVerticalSpacing(9);
    cpuLayout->addLayout(sensors);
    cpuLayout->addStretch();
    lblLocalHashrate_ = new QLabel(tr("Local: 0 H/s"));
    lblNetworkHashrate_ = new QLabel(tr("Network: 0 H/s"));
    lblLocalHashrate_->setStyleSheet("QLabel { font-size: 12px; }");
    lblNetworkHashrate_->setStyleSheet("QLabel { font-size: 12px; color: #868e96; }");
    // Shown above and in the live row; kept for the exports that read them.
    for (auto* shownAbove : {lblLocalHashrate_, lblNetworkHashrate_}) {
      cpuLayout->addWidget(shownAbove);
      shownAbove->hide();
    }
    lblMinerModeOverview_ = new QLabel(tr("Miner: Idle"));
    lblGpuBackendOverview_ = new QLabel(tr("Mining: --"));
    lblGpuDeviceOverview_ = new QLabel(tr("GPU: --"));
    lblGpuLoadOverview_ = new QLabel(tr("GPU Load: --"));
    lblGpuMemoryOverview_ = new QLabel(tr("GPU Mem: --"));
    lblGpuThermalsOverview_ = new QLabel(tr("GPU Temp/Fan: --"));
    lblMinerModeOverview_->setStyleSheet("QLabel { font-size: 12px; }");
    lblGpuBackendOverview_->setStyleSheet("QLabel { font-size: 11px; color: #c5ced8; }");
    lblGpuDeviceOverview_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
    lblGpuLoadOverview_->setStyleSheet("QLabel { font-size: 11px; color: #c5ced8; }");
    lblGpuMemoryOverview_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
    lblGpuThermalsOverview_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
    const QList<QLabel*> readings{lblCpuTemp_, lblPowerStatus_, lblMinerModeOverview_, lblGpuBackendOverview_,
                                  lblGpuDeviceOverview_, lblGpuLoadOverview_, lblGpuMemoryOverview_, lblGpuThermalsOverview_};
    for (int i = 0; i < readings.size(); ++i) {
      readings[i]->setWordWrap(true);
      sensors->addWidget(readings[i], i / 2, i % 2, Qt::AlignTop);
      sensors->setColumnStretch(i % 2, 1);
    }
    refreshMiningHeadline();
    
    // Live mempool summary. The transaction rows make short-lived pending
    // activity observable instead of reducing it to a periodically sampled
    // counter that can remain visually indistinguishable from "unavailable".
    auto *mempoolBox = new QGroupBox;
    mempoolBox->setAccessibleName(tr("Mempool"));
    mempoolBox->setObjectName("overviewMempoolCard");
    auto *mempoolLayout = new QVBoxLayout(mempoolBox);
    mempoolLayout->setSpacing(6);
    // Independent layout cells keep the icon out of the first letter at
    // every font scale and in right-to-left layouts.
    auto *heading = new QHBoxLayout;
    heading->setSpacing(6);
    auto *icon = new QLabel;
    icon->setObjectName("overviewMempoolIcon");
    icon->setFixedSize(14, 14);
    icon->setScaledContents(true);
    icon->setPixmap(drawNavigationGlyph(NavigationGlyph::Mempool, QColor("#bec8d0")));
    icon->setStyleSheet("background:transparent;");
    auto *title = new QLabel(tr("Mempool").toUpper());
    title->setObjectName("overviewMempoolHeading");
    title->setStyleSheet("background:transparent;font-size:11px;font-weight:600;letter-spacing:1px;");
    heading->addWidget(icon);
    heading->addWidget(title);
    heading->addStretch();
    mempoolLayout->addLayout(heading);
    mempoolBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    mempoolBox->setMinimumHeight(210);
    // Four stat tiles: pending, size, fee rate, oldest.
    auto* mempoolTiles = new QGridLayout;
    mempoolTiles->setHorizontalSpacing(6);
    mempoolTiles->setVerticalSpacing(0);
    auto mempoolTile = [&](int column, const QString& name, QLabel*& value, QLabel** detail) {
      auto* tile = new QFrame;
      tile->setObjectName("overviewMempoolTile");
      tile->setStyleSheet("QFrame#overviewMempoolTile { background: #1c2026; border: 1px solid #2c323a; border-radius: 6px; }");
      auto* v = new QVBoxLayout(tile);
      v->setContentsMargins(8, 5, 8, 5);
      v->setSpacing(1);
      auto* label = new QLabel(name);
      QFont capsFont = label->font();
      capsFont.setCapitalization(QFont::AllUppercase);
      capsFont.setPointSizeF(capsFont.pointSizeF() * 0.8);
      label->setFont(capsFont);
      label->setStyleSheet("QLabel { color: #b9c2cc; background: transparent; border: none; }");
      value = new QLabel("—");
      value->setStyleSheet("QLabel { color: #ccd3dc; font-size: 15px; font-weight: 600; background: transparent; border: none; }");
      v->addWidget(label);
      v->addWidget(value);
      if (detail) {
        *detail = new QLabel("");
        (*detail)->setStyleSheet("QLabel { color: #8f9aa6; font-size: 10px; background: transparent; border: none; }");
        v->addWidget(*detail);
      }
      mempoolTiles->addWidget(tile, 0, column);
      mempoolTiles->setColumnStretch(column, 1);
    };
    mempoolTile(0, tr("Pending"), lblMempoolSize_, nullptr);
    mempoolTile(1, tr("Size"), lblMempoolBytes_, nullptr);
    mempoolTile(2, tr("Fee rate"), lblMempoolFeeRate_, &lblMempoolFeeRange_);
    mempoolTile(3, tr("Oldest"), lblMempoolOldest_, nullptr);
    lblMempoolSize_->setText(tr("Loading…"));
    mempoolLayout->addLayout(mempoolTiles);
    tblMempoolOverview_ = new QTableWidget(0, 4);
    tblMempoolOverview_->setObjectName("overviewMempoolTable");
    tblMempoolOverview_->setHorizontalHeaderLabels({tr("Transaction"), tr("Fee (DIN)"), tr("Size"), tr("Age")});
    tblMempoolOverview_->horizontalHeader()->setStretchLastSection(false);
    tblMempoolOverview_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    // Fixed, readable widths for the short columns (sized-to-contents made them
    // as narrow as their header words when the pool was empty).
    const int feeWidth = qMax(96, tblMempoolOverview_->fontMetrics().horizontalAdvance("0.00000000") + 14);
    for (const auto& [column, width] : {std::pair{1, feeWidth}, std::pair{2, 72}, std::pair{3, 72}}) {
      tblMempoolOverview_->horizontalHeader()->setSectionResizeMode(column, QHeaderView::Fixed);
      tblMempoolOverview_->horizontalHeader()->resizeSection(column, width);
    }
    tblMempoolOverview_->verticalHeader()->setVisible(false);
    tblMempoolOverview_->verticalHeader()->setDefaultSectionSize(22);
    tblMempoolOverview_->setShowGrid(false);
    tblMempoolOverview_->setAlternatingRowColors(true);
    tblMempoolOverview_->setFrameShape(QFrame::NoFrame);
    tblMempoolOverview_->setStyleSheet(
        "QTableWidget#overviewMempoolTable { background: transparent; alternate-background-color: #1c2026; border: none; } "
        "QTableWidget#overviewMempoolTable QHeaderView { background: transparent; } "
        "QTableWidget#overviewMempoolTable QHeaderView::section { background: transparent; border: none; "
        "border-bottom: 1px solid #2c323a; color: #b9c2cc; padding: 3px 4px; }");
    tblMempoolOverview_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblMempoolOverview_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblMempoolOverview_->setMinimumHeight(70);
    // As tall as the card beside it leaves room for.
    tblMempoolOverview_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
    tblMempoolOverview_->setToolTip(tr("Transactions currently held by this local node"));
    mempoolLayout->addWidget(tblMempoolOverview_);
    // Empty state: a quiet line instead of an otherwise empty table.
    lblMempoolEmpty_ = new QLabel(tr("No pending transactions in this local node"));
    lblMempoolEmpty_->setObjectName("overviewMempoolEmpty");
    lblMempoolEmpty_->setAlignment(Qt::AlignCenter);
    lblMempoolEmpty_->setStyleSheet("QLabel { color: #8f9aa6; padding: 10px 0; }");
    lblMempoolEmpty_->hide();
    mempoolLayout->addWidget(lblMempoolEmpty_);
    mempoolLayout->addStretch(1);
    overviewColumnCard(mempoolBox);
    chainActivityRow->addWidget(cpuBox, kOverviewRightStretch);
    
    overviewColumnCard(nodeOperationBox);
    overviewColumnCard(cpuBox);
    // My mining rewards: this wallet's mined blocks, coins still maturing and
    // when the next ones unlock. It ends level with Recent payments beside it.
    auto* rewardsBox = new QGroupBox(tr("My mining rewards"));
    auto* rewardsLayout = new QVBoxLayout(rewardsBox);
    rewardsLayout->setContentsMargins(10, 10, 10, 8);
    rewardsLayout->setSpacing(3);
    lblRewardsHeadline_ = new QLabel(tr("Loading…"));
    lblRewardsHeadline_->setObjectName("miningRewardsHeadline");
    lblRewardsHeadline_->setStyleSheet("QLabel { font-size: 15px; font-weight: bold; }");
    lblRewardsPeriod_ = new QLabel(" ");
    lblRewardsPeriod_->setObjectName("miningRewardsPeriod");
    lblRewardsPeriod_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
    lblRewardsMaturing_ = new QLabel(" ");
    lblRewardsMaturing_->setObjectName("miningRewardsMaturing");
    lblRewardsMaturing_->setStyleSheet("QLabel { font-size: 12px; }");
    lblRewardsMaturing_->setWordWrap(true);
    lblRewardsLastFound_ = new QLabel(" ");
    lblRewardsLastFound_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
    rewardsLayout->addWidget(lblRewardsHeadline_);
    rewardsLayout->addWidget(lblRewardsPeriod_);
    rewardsLayout->addWidget(lblRewardsMaturing_);
    rewardsLayout->addWidget(lblRewardsLastFound_);
    rewardsLayout->addStretch(1);
    rewardsBox->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    // The newest payments of this wallet. Block rewards have their own card.
    auto* paymentsBox = new QGroupBox(tr("Recent payments"));
    auto* paymentsLayout = new QVBoxLayout(paymentsBox);
    paymentsLayout->setContentsMargins(10, 6, 10, 8);
    paymentsLayout->setSpacing(6);
    auto* paymentsHeader = new QHBoxLayout;
    lblRecentPayments_ = new QLabel(tr("Waiting for your wallet"));
    lblRecentPayments_->setObjectName("overviewPaymentsNote");
    lblRecentPayments_->setStyleSheet("QLabel { color: #9fb3c8; background: transparent; padding: 0; }");
    lblRecentPayments_->setWordWrap(true);
    paymentsHeader->addWidget(lblRecentPayments_, 1);
    auto* btnAllPayments = new QPushButton(tr("All payments"));
    btnAllPayments->setObjectName("desktopHistory");
    btnAllPayments->setStyleSheet(chromeButtonStyle());
    connect(btnAllPayments, &QPushButton::clicked, this, [tabs]() {
      for (int i = 0; i < tabs->count(); ++i)
        if (mainTabName(tabs, i) == QLatin1String("Transactions")) tabs->setCurrentIndex(i);
    });
    paymentsHeader->addWidget(btnAllPayments, 0);
    paymentsLayout->addLayout(paymentsHeader);
    auto* paymentsGrid = new QGridLayout;
    paymentsGrid->setHorizontalSpacing(16);
    paymentsGrid->setVerticalSpacing(6);
    for (int row = 0; row < kRecentPayments; ++row) {
      for (int column = 0; column < 4; ++column) {  // when, type, amount, status
        auto* cell = new QLabel;
        cell->setObjectName(QStringLiteral("overviewPayment%1").arg(column));
        cell->setStyleSheet("QLabel { font-size: 12px; }");
        cell->setAlignment((column == 2 ? Qt::AlignRight : Qt::AlignLeading) | Qt::AlignVCenter);
        cell->hide();
        paymentsGrid->addWidget(cell, row, column);
        recentPaymentCells_.append(cell);
      }
    }
    paymentsGrid->setColumnStretch(1, 1);
    paymentsGrid->setColumnStretch(3, 1);
    paymentsLayout->addLayout(paymentsGrid);
    paymentsLayout->addStretch(1);
    paymentsBox->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    // Row order: what a wallet owner looks for first. The names of the rows
    // are those of the Customize menu and of the order a user has saved.
    networkPulse_ = new NetworkPulse;
    connect(networkPulse_->ribbon(), &BlockRibbon::opened, this, &MainWindow::openBlockInExplorer);
    connect(networkPulse_, &NetworkPulse::peersOpened, this, [this] { if (desktop_) desktop_->openPeers(); });
    layout->addWidget(networkPulse_);
    auto* payments = new QWidget;
    payments->setObjectName("desktopRecent");
    auto* paymentsRow = new QHBoxLayout(payments);
    paymentsRow->setContentsMargins(0, 0, 0, 0);
    paymentsRow->setSpacing(kOverviewGutter);
    paymentsRow->addWidget(paymentsBox, kOverviewLeftStretch);
    paymentsRow->addWidget(rewardsBox, kOverviewRightStretch);
    layout->addWidget(payments);
    auto* activity = new QWidget;
    activity->setObjectName("desktopActivity");
    // Hug the content. Without this the cards absorb the slack created by
    // overview->setMinimumHeight() and render as mostly-empty boxes.
    activity->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    chainActivityRow->setContentsMargins(0,0,0,0);
    activity->setLayout(chainActivityRow);
    layout->addWidget(activity);
    topRow->addWidget(mempoolBox, kOverviewRightStretch);
    layout->addWidget(chainRow);
    auto* services = new QWidget;
    services->setObjectName("desktopServices");
    monitoringColumns->setContentsMargins(0,0,0,0);
    monitoringColumns->addWidget(nodeOperationBox);
    services->setLayout(monitoringColumns);
    layout->addWidget(services);

    // Row 3: Alerts (last 5 events)
    auto *alertsBox = new QGroupBox(tr("Recent Alerts"));
    alertsBox->setObjectName("overviewAlertsBox");
    auto *alertsLayout = new QVBoxLayout(alertsBox);
    txtAlerts_ = new QTextEdit;
    txtAlerts_->setObjectName("overviewAlerts");
    txtAlerts_->setReadOnly(true);
    txtAlerts_->setStyleSheet(
      "QTextEdit { background: #1d2126; border: 1px solid #373d46; color: #cfd7df; font-family: monospace; font-size: 11px; }"
    );
    txtAlerts_->setPlaceholderText(tr("No recent alerts"));
    // Compact when empty: one muted line instead of an empty box. With alerts,
    // the list sizes itself to its content (up to about six lines, then scrolls).
    auto* lblNoAlerts = new QLabel(tr("No recent alerts"));
    lblNoAlerts->setStyleSheet("QLabel { color: #868e96; font-size: 11px; background: transparent; }");
    alertsLayout->addWidget(lblNoAlerts);
    alertsLayout->addWidget(txtAlerts_);
    alertsBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto fitAlerts = [this, lblNoAlerts]() {
      const bool empty = txtAlerts_->document()->isEmpty();
      lblNoAlerts->setVisible(empty);
      txtAlerts_->setVisible(!empty);
      if (!empty) {
        const int lines = qBound(1, txtAlerts_->document()->blockCount(), 6);
        const int height = lines * txtAlerts_->fontMetrics().lineSpacing() + 16;
        txtAlerts_->setFixedHeight(height);
      }
    };
    connect(txtAlerts_, &QTextEdit::textChanged, this, fitAlerts);
    fitAlerts();
    layout->addWidget(alertsBox);
    
    // Row 5: Export Button
    auto *exportLayout = new QHBoxLayout;
    exportLayout->addStretch();
    auto *btnExportMetrics = new QPushButton(tr("Export Metrics (JSON/CSV)"));
    btnExportMetrics->setStyleSheet(chromeButtonStyle());
    connect(btnExportMetrics, &QPushButton::clicked, this, &MainWindow::onExportMetrics);
    exportLayout->addWidget(btnExportMetrics);
    layout->addLayout(exportLayout);
    // Any spare height collects below the cards instead of inside them.
    layout->addStretch(1);
    
    // ═══════════════════════════════════════════════════════════════════
    // END MONITORING DASHBOARD
    // ═══════════════════════════════════════════════════════════════════
    
    overview->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::MinimumExpanding);
    // Uniform Overview typography: every card title in capitals, and one
    // whitish tone for titles, values and tables (status colours keep theirs).
    // Titles are 20% smaller than the body text; contents keep their size.
    for (auto* group : overview->findChildren<QGroupBox*>()) {
      group->setTitle(group->title().toUpper());
      const QFont body = group->font();
      QFont title = body;
      title.setPointSizeF(body.pointSizeF() * 0.8);
      group->setFont(title);
      // (name, options) form: the options-only overload needs Qt 6.3+.
      for (auto* child : group->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly)) child->setFont(body);
    }
    // Nothing on Overview is brighter than the top tab bar (#d5dce5).
    overview->setStyleSheet(QStringLiteral(
        "QLabel, QPushButton, QCheckBox { color: #ccd3dc; } "
        "QGroupBox::title { color: #ccd3dc; } "
        "QTableWidget, QTableView { color: #ccd3dc; } "
        "QHeaderView::section { color: #ccd3dc; font-weight: 600; }"));
    addNamedMainTab(tabs, makeScrollableTab(overview), navigationIcon(NavigationGlyph::Dashboard), tr("Overview"), "Overview");
  }

  // === Wallet Tab ===
  {
    auto *wallet = new QWidget;
    auto *layout = new QVBoxLayout(wallet);
    
    // HD Wallet Setup Banner
    auto *walletSetupGroup = walletLegendGroup(
      "HD Wallet", drawNavigationGlyph(NavigationGlyph::Wallet, QColor("#bec8d0")));
    auto *walletSetupLayout = new QVBoxLayout(walletSetupGroup);
    walletSetupLayout->setSpacing(8);
    walletSetupGroup->setObjectName("walletSetup");
    walletSetupGroup->setStyleSheet("QGroupBox#walletSetup QLabel { background: transparent; }");
    if (singleWalletMode_) {
      auto *intro = new QLabel(tr("Single wallet mode: use one default wallet. Restore is emergency-only."));
      intro->setWordWrap(true);
      walletSetupLayout->addWidget(intro);
    }
    auto *btnCreateWallet = new QPushButton(singleWalletMode_
      ? tr("Create Wallet / Emergency Restore") : tr("Create/Restore Wallet"));
    btnCreateWallet->setStyleSheet(chromeButtonStyle());
    connect(btnCreateWallet, &QPushButton::clicked, this, &MainWindow::onCreateWallet);
    btnRescanWallet_ = new QPushButton(tr("Rescan Wallet"));
    btnRescanWallet_->setStyleSheet(chromeButtonStyle());
    btnRescanWallet_->setToolTip(tr("If balance/history looks wrong, rescan blockchain for this wallet."));
    connect(btnRescanWallet_, &QPushButton::clicked, this, &MainWindow::onRescanWallet);

    auto *identityRow = new WrapRow;
    auto *picker = new QWidget;
    picker->setObjectName("walletPicker");
    picker->setStyleSheet("QWidget#walletPicker {background: transparent;}");
    auto *pickerRow = new QHBoxLayout(picker);
    pickerRow->setContentsMargins(0, 0, 0, 0);
    auto *selectorLabel = new QLabel(tr("Wallet:"));
    selectorLabel->setBuddy(cmbWalletSelector_);
    cmbWalletSelector_->setMinimumWidth(200);
    pickerRow->addWidget(selectorLabel);
    pickerRow->addWidget(cmbWalletSelector_);
    picker->setVisible(!singleWalletMode_);
    identityRow->addWidget(picker);
    identityRow->addWidget(lblWalletFingerprint_);
    walletLockState_ = new QLabel;
    walletLockState_->setObjectName("walletLockState");
    walletLockState_->setTextFormat(Qt::PlainText);
    identityRow->addWidget(walletLockState_);
    walletSetupLayout->addLayout(identityRow);

    btnWalletLock_->setObjectName("walletLock");
    btnLoadWallet_->setObjectName("walletLoad");
    btnRenameWallet_->setObjectName("walletRename");
    btnEncryptWallet_->setObjectName("walletEncrypt");
    btnRescanWallet_->setObjectName("walletRescan");
    btnCreateWallet->setObjectName("walletCreate");
    auto *actions = new WrapRow;
    for (auto *action : {btnLoadWallet_, btnWalletLock_, btnEncryptWallet_, btnRenameWallet_, btnRescanWallet_, btnCreateWallet}) {
      action->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
      actions->addWidget(action);
    }
    walletSetupLayout->addLayout(actions);
    updateWalletLockDisplay();

    // Both sets can contain real funds. Keep the active one open. The
    // original pre-upgrade files are never a destination for this switch.
    const QSettings profiles;
    const QString earlier = profiles.value(dinero::qt::kRecoveredWalletDirKey).toString();
    const QString newer = profiles.value(dinero::qt::kActiveDirAfterLegacySnapshotKey).toString();
    const QFileInfo active(rpc_->datadir());
    if (!earlier.isEmpty() && !newer.isEmpty() && QFileInfo(earlier) != QFileInfo(newer) &&
        (active == QFileInfo(earlier) || active == QFileInfo(newer))) {
      const bool useEarlier = active == QFileInfo(newer);
      auto* switchSet = new QPushButton(useEarlier
          ? tr("Open older wallets after restart") : tr("Open newer wallets after restart"));
      switchSet->setObjectName("switchWalletSet");
      walletSetupLayout->addWidget(switchSet);
      connect(switchSet, &QPushButton::clicked, this, [this, switchSet, useEarlier, earlier, newer] {
        const auto destination = useEarlier ? earlier : newer;
        const auto marker = dinero::qt::ReadWalletRecoveryMarker(destination);
        if (!QFileInfo(destination).isDir() ||
            (useEarlier && (!marker || marker->state != dinero::qt::RecoveryMarkerState::Complete))) {
          QMessageBox::warning(this, tr("Wallet data folders"),
              QStringLiteral("Dinero cannot open those wallets. The current wallet is unchanged."));
          return;
        }
        QSettings settings;
        settings.setValue(dinero::qt::kUsePreservedLegacyDirKey, useEarlier);
        settings.sync();
        if (settings.status() != QSettings::NoError) {
          QMessageBox::warning(this, tr("Wallet data folders"),
              QStringLiteral("Dinero could not save the wallet selection."));
          return;
        }
        switchSet->setText(tr("Restart Dinero to switch wallets."));
        switchSet->setEnabled(false);
      });
    }
    // The wallet's recovery words were never confirmed as written down
    // (recoverywordspolicy.h): said here until the user has seen and confirmed them.
    recoveryReminder_ = new QFrame(wallet);
    recoveryReminder_->setObjectName("walletRecoveryReminder");
    recoveryReminder_->setStyleSheet(
      "QFrame#walletRecoveryReminder { background: #3a2f12; border: 1px solid #b8860b; border-radius: 8px; }"
      "QFrame#walletRecoveryReminder QLabel { color: #f3e3b0; background: transparent; }");
    auto *reminderLayout = new QHBoxLayout(recoveryReminder_);
    auto *lblReminder = new QLabel(RecoveryWordsPolicy::reminderText(), recoveryReminder_);
    lblReminder->setWordWrap(true);
    auto *btnShowWords = new QPushButton(RecoveryWordsPolicy::reminderButton(), recoveryReminder_);
    btnShowWords->setObjectName("walletShowRecoveryWords");
    btnShowWords->setStyleSheet(chromeButtonStyle());
    connect(btnShowWords, &QPushButton::clicked, this, &MainWindow::onExportSeed);
    reminderLayout->addWidget(lblReminder, 1);
    reminderLayout->addWidget(btnShowWords);
    recoveryReminder_->setVisible(false);
    layout->addWidget(recoveryReminder_);
    // Records a recovered wallet's setup removed (walletsetaside.h): said
    // until the user has seen it once for this wallet and list.
    setAsideNotice_ = new QFrame(wallet);
    setAsideNotice_->setObjectName("walletSetAsideNotice");
    setAsideNotice_->setStyleSheet(
      "QFrame#walletSetAsideNotice { background: #1f2d3a; border: 1px solid #4a7fa8; border-radius: 8px; }"
      "QFrame#walletSetAsideNotice QLabel { color: #d6e6f3; background: transparent; }");
    auto *setAsideLayout = new QHBoxLayout(setAsideNotice_);
    lblSetAsideNotice_ = new QLabel(setAsideNotice_);
    lblSetAsideNotice_->setObjectName("walletSetAsideText");
    lblSetAsideNotice_->setWordWrap(true);
    lblSetAsideNotice_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto *btnSetAsideSeen = new QPushButton(tr("OK"), setAsideNotice_);
    btnSetAsideSeen->setObjectName("walletSetAsideSeen");
    btnSetAsideSeen->setStyleSheet(chromeButtonStyle());
    connect(btnSetAsideSeen, &QPushButton::clicked, this, [this]() {
      if (!setAsideSeenKey_.isEmpty()) QSettings().setValue(setAsideSeenKey_, true);
      setAsideNotice_->setVisible(false);
    });
    setAsideLayout->addWidget(lblSetAsideNotice_, 1);
    setAsideLayout->addWidget(btnSetAsideSeen, 0, Qt::AlignTop);
    setAsideNotice_->setVisible(false);
    layout->addWidget(setAsideNotice_);
    // Lasting status of a restore from the phrase (wallet.getrestorestatus
    // restore_recovery): the restore call itself may finish long after the
    // wizard stopped waiting, or (v3 nodes) only after the first unlock.
    lblRestoreRecovery_ = new QLabel(wallet);
    lblRestoreRecovery_->setObjectName("walletRestoreRecovery");
    lblRestoreRecovery_->setWordWrap(true);
    lblRestoreRecovery_->setVisible(false);
    layout->addWidget(lblRestoreRecovery_);
    layout->addWidget(walletSetupGroup);
    
    // Cross-Platform Compatibility Banner
    auto *compatGroup = new QGroupBox(tr("Seed & Address Compatibility").replace("&", "&&"));
    compatGroup->setObjectName("walletSeedCompatibility");
    auto *compatLayout = new QVBoxLayout(compatGroup);
    compatGroup->setStyleSheet("QGroupBox { background: #20252c; border: 1px solid #343b45; border-radius: 10px; }"
                               "QLabel { background: transparent; }");
    
    auto *compatSummaryRow = new QHBoxLayout;
    auto *lblCompatSummary = new QLabel(tr(
        "<b>One recovery phrase for every address type:</b> your BIP39 seed restores Taproot "
        "and P2MR addresses. Only P2MR keys imported from a separate seed need a wallet backup."));
    lblCompatSummary->setWordWrap(true);
    compatSummaryRow->addWidget(lblCompatSummary, 1);
    auto *btnSeedAbout = new QPushButton(tr("About seed compatibility"));
    btnSeedAbout->setObjectName("walletSeedAbout");
    btnSeedAbout->setStyleSheet(chromeButtonStyle());
    compatSummaryRow->addWidget(btnSeedAbout);
    compatLayout->addLayout(compatSummaryRow);

    // The full explanation is useful once; it no longer pushes the balance down.
    auto *lblCompat = new QLabel(tr(
        "<b>Keep a backup of your wallet and seed phrase.</b><br><br>"
        "<b>BIP39 seed phrase</b> restores BIP86 Taproot addresses (<code>din1p...</code>) "
        "on supported desktop and mobile wallets. "
        "<b>P2MR</b> addresses (<code>din1r...</code>) use quantum-safe keys derived from the "
        "same seed phrase, so restoring the phrase restores them and their funds. A restore "
        "keeps checking P2MR addresses until it finds 20 unused in a row. Only P2MR keys imported from a separate seed are not in the phrase: "
        "keep a wallet backup for those.<br><br>"
        "Desktop (Qt Wallet) - full node, mining, Taproot, P2MR quantum-safe receive/spend<br>"
        "Mobile - seed-compatible Taproot payments on supported apps"
    ));
    lblCompat->setWordWrap(true);
    lblCompat->setObjectName("walletSeedDetails");
    lblCompat->setVisible(false);
    connect(btnSeedAbout, &QPushButton::clicked, lblCompat, [lblCompat]() {
      lblCompat->setVisible(!lblCompat->isVisible());
    });
    compatLayout->addWidget(lblCompat);
    
    auto *btnExportSeed = new QPushButton(tr("Seed Backup / Mobile Restore"));
    btnExportSeed->setStyleSheet(chromeButtonStyle());
    btnExportSeed->setToolTip(tr("Show seed-backup guidance. Hardened wallets may not allow seed phrase re-export after setup."));
    connect(btnExportSeed, &QPushButton::clicked, this, &MainWindow::onExportSeed);
    compatLayout->addWidget(btnExportSeed);
    
    
    // Enhanced Balance Display
    auto *balanceGroup = walletLegendGroup(
      "Balance", QPixmap(":/wallet-icons/dinero.png"));
    balanceGroup->setObjectName("walletBalanceGroup");
    balanceGroup->setStyleSheet("QGroupBox#walletBalanceGroup QLabel { background: transparent; }");
    auto *balanceLayout = new QVBoxLayout(balanceGroup);

    // Main balance includes public funds and shielded funds, including covenant-locked notes.
    lblBalance_ = new QLabel(tr("Awaiting wallet"));
    lblBalance_->setStyleSheet("QLabel { font-size: 32px; font-weight: bold; color: #e6ecf2; }");
    lblBalance_->setAlignment(Qt::AlignCenter);
    lblBalance_->setToolTip(tr("Total wallet balance: public and shielded funds, including covenant-locked value. See Shielded for funds available for ordinary private payments."));
    balanceLayout->addWidget(lblBalance_);

    lblBalanceScope_ = new QLabel;
    lblBalanceScope_->setObjectName("walletBalanceScope");
    lblBalanceScope_->setAlignment(Qt::AlignCenter);
    lblBalanceScope_->setWordWrap(true);
    lblBalanceScope_->setStyleSheet("QLabel { color: #f0b429; font-weight: 600; }");
    lblBalanceScope_->setVisible(false);
    balanceLayout->addWidget(lblBalanceScope_);

    btnCopyOldWallet_ = new QPushButton(tr("Make a new wallet with a private address…"));
    btnCopyOldWallet_->setObjectName("walletCopyOld");
    btnCopyOldWallet_->setStyleSheet(chromeButtonStyle());
    btnCopyOldWallet_->setVisible(false);
    connect(btnCopyOldWallet_, &QPushButton::clicked, this, &MainWindow::onCopyOldWallet);
    balanceLayout->addWidget(btnCopyOldWallet_, 0, Qt::AlignHCenter);

    // Total label (used for combined balance updates)
    lblTotalWalletBalance_ = new QLabel(tr("Loading..."));
    lblTotalWalletBalance_->setObjectName("lblTotalWalletBalance");
    lblTotalWalletBalance_->setVisible(false); // hidden, used for data only

    lblBalance_->setObjectName("walletTotalBalance");

    // Balance breakdown in the Overview's 3:2 columns: public on the left,
    // private on the right, amounts right-aligned. Taproot and P2MR are both
    // public transparent outputs; shielded notes are the private bucket.
    auto *breakdownWidget = new QWidget;
    auto *breakdownRow = new WrapRow(true);
    breakdownWidget->setLayout(breakdownRow);
    breakdownWidget->setStyleSheet("background: transparent;");
    breakdownRow->setContentsMargins(8, 4, 8, 0);
    breakdownRow->setSpacing(24);
    auto makeColumn = [](const char* objectName, const QString& title) {
      auto *column = new QWidget;
      column->setObjectName(objectName);
      column->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
      auto *grid = new QGridLayout(column);
      grid->setContentsMargins(0, 0, 0, 0);
      grid->setVerticalSpacing(4);
      grid->setColumnStretch(1, 1);
      auto *header = new QLabel(title);
      header->setStyleSheet("QLabel { font-weight: 600; color: #d6dde6; }");
      grid->addWidget(header, 0, 0, 1, 2);
      return std::make_pair(column, grid);
    };
    auto amountLabel = [](const char* objectName, const QString& tip) {
      auto *value = new QLabel(tr("Loading..."));
      value->setObjectName(objectName);
      value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
      value->setTextInteractionFlags(Qt::TextSelectableByMouse);
      if (!tip.isEmpty()) value->setToolTip(tip);
      return value;
    };

    auto [publicColumn, publicGrid] = makeColumn("walletPublicColumn", "Transparent / public");
    publicGrid->addWidget(new QLabel(tr("Taproot:")), 1, 0);
    lblTransparentTaprootBalance_ = amountLabel("lblTransparentTaprootBalance", "Public Taproot spendable balance");
    publicGrid->addWidget(lblTransparentTaprootBalance_, 1, 1);

    publicGrid->addWidget(new QLabel(tr("P2MR quantum-safe:")), 2, 0);
    auto *pqRow = new QHBoxLayout;
    pqRow->setContentsMargins(0, 0, 0, 0);
    barPqRatio_ = new QProgressBar;
    barPqRatio_->setObjectName("walletPqBar");
    barPqRatio_->setRange(0, 100);
    barPqRatio_->setValue(0);
    barPqRatio_->setMaximumHeight(16);
    barPqRatio_->setMaximumWidth(120);
    barPqRatio_->setFormat("%p%");
    barPqRatio_->setToolTip(tr("Share of public spendable funds held in quantum-safe P2MR outputs"));
    pqRow->addWidget(barPqRatio_);
    pqRow->addStretch();
    lblPqRatio_ = amountLabel("lblTransparentP2mrBalance", QString());
    pqRow->addWidget(lblPqRatio_);
    auto *pqWidget = new QWidget;
    pqWidget->setLayout(pqRow);
    publicGrid->addWidget(pqWidget, 2, 1);
    lblTransparentP2mrBalance_ = lblPqRatio_;
    publicGrid->setRowStretch(3, 1);

    auto [privateColumn, privateGrid] = makeColumn("walletPrivateColumn", "Shielded / private");
    // Orchard is the shielded pool in use. The pool it replaced is listed
    // only for a wallet that still holds something in it.
    privateGrid->addWidget(new QLabel(tr("Orchard:")), 1, 0);
    lblOrchardBalance_ = amountLabel("lblOrchardBalance", "Confirmed Orchard balance");
    privateGrid->addWidget(lblOrchardBalance_, 1, 1);
    lblRetiredPoolCaption_ = new QLabel(tr("Retired pool:"));
    lblRetiredPoolCaption_->setObjectName("lblRetiredPoolCaption");
    lblRetiredPoolCaption_->setToolTip(tr("The shielded pool Orchard replaced. Funds still in it are listed here."));
    privateGrid->addWidget(lblRetiredPoolCaption_, 2, 0);
    lblShieldedBalance_ = amountLabel("lblShieldedBalance", "Balance left in the retired shielded pool");
    privateGrid->addWidget(lblShieldedBalance_, 2, 1);
    lblRetiredPoolCaption_->setVisible(false);
    lblShieldedBalance_->setVisible(false);
    privateGrid->setRowStretch(3, 1);

    breakdownRow->addWidget(publicColumn);
    breakdownRow->addWidget(privateColumn);

    // These are observations, never part of the amount used by Send/Max.
    auto *notYetSpendable = new QWidget;
    notYetSpendable->setObjectName("walletNotYetSpendable");
    notYetSpendable->setStyleSheet(
        "QWidget#walletNotYetSpendable {background:transparent; border-top:1px solid #39414b;}"
        "QWidget#publicPending, QWidget#miningPending {background:transparent;}");
    auto *pendingRow = new WrapRow(true);
    notYetSpendable->setLayout(pendingRow);
    pendingRow->setContentsMargins(8, 9, 8, 2);
    pendingRow->setSpacing(24);
    auto addWaiting = [&](const char* id, const QString& title, const char* amount, const QString& tip) {
      auto *cell = new QWidget;
      cell->setObjectName(id);
      auto *row = new QHBoxLayout(cell);
      row->setContentsMargins(0, 0, 0, 0);
      auto *caption = new QLabel(title);
      caption->setToolTip(tip);
      caption->setStyleSheet("color:#aeb9c6;");
      row->addWidget(caption);
      row->addWidget(amountLabel(amount, tip), 1);
      pendingRow->addWidget(cell);
    };
    addWaiting("publicPending", tr("Pending public balance change"), "lblUnconfirmed",
               tr("Net change from public payments waiting for confirmation, including fees and change. Excludes private notes and mining rewards."));
    addWaiting("miningPending", tr("Maturing rewards"), "lblImmature",
               tr("Each mining reward becomes available after 100 confirmations."));
    balanceLayout->addWidget(breakdownWidget);
    balanceLayout->addWidget(notYetSpendable);

    auto switchToTabWithMode = [this](const QString& tabLabelFragment,
                                      QComboBox* combo,
                                      const QString& mode,
                                      QWidget* focusWidget) {
      if (combo) {
        const int index = combo->findData(mode);
        if (index >= 0) {
          combo->setCurrentIndex(index);
        }
      }
      if (mainTabs_) {
        for (int i = 0; i < mainTabs_->count(); ++i) {
          if (mainTabName(mainTabs_, i).contains(tabLabelFragment)) {
            mainTabs_->setCurrentIndex(i);
            break;
          }
        }
      }
      if (focusWidget) {
        focusWidget->setFocus();
      }
    };

    // v7: Receive Public/Private and Shield/Unshield buttons REMOVED.
    // Privacy is a send mode, not a receive action. Shield/unshield are
    // implicit routing decisions inside the wallet engine.
    // Consolidate button - shown when UTXO count > 50
    // Consolidate button — created here but added to receive tab button row below
    btnConsolidate_ = new QPushButton(tr("Consolidate"));
    btnConsolidate_->setStyleSheet(chromeButtonStyle());
    btnConsolidate_->setToolTip(tr("Combine many small UTXOs into fewer larger ones to reduce fees and improve performance"));
    btnConsolidate_->setVisible(true);  // Always visible in receive tab
    connect(btnConsolidate_, &QPushButton::clicked, this, &MainWindow::onConsolidateUTXOs);

    // Phase 35: Multi-asset balance display (Taproot assets)
    auto *lblAssets = new QLabel("");
    lblAssets->setObjectName("lblAssets");
    lblAssets->setWordWrap(true);
    lblAssets->setStyleSheet("QLabel { color: #666; font-size: 11px; margin-top: 5px; }");
    lblAssets->setToolTip(tr("Taproot assets held in this wallet"));
    lblAssets->setVisible(false);  // shown only when the wallet holds assets
    balanceLayout->addWidget(lblAssets);

    layout->addWidget(balanceGroup);
    layout->addWidget(compatGroup);
    
    auto *addressGroup = new QGroupBox(tr("Receive Address"));
    auto *addressLayout = new QVBoxLayout(addressGroup);

    auto *addressModeRow = new WrapRow;
    addressModeRow->setContentsMargins(0, 0, 0, 0);
    addressModeRow->setSpacing(8);
    addressModeRow->addWidget(new QLabel(tr("Mode:")));
    cmbWalletAddressMode_ = new QComboBox;
    cmbWalletAddressMode_->addItem(tr("Taproot"), "standard");
    cmbWalletAddressMode_->addItem(tr("Quantum-safe (P2MR)"), "p2mr");
    cmbWalletAddressMode_->setFixedHeight(34);
    // NOTE: "Private" is NOT an address type — it's a send mode.
    // Privacy is selected on the Send tab, not here. Both Taproot and
    // P2MR addresses can receive funds transparently or privately.
    cmbWalletAddressMode_->setToolTip(tr(
        "Taproot: fast, small signatures (secp256k1)\n"
        "Quantum-Safe: ML-DSA-65 post-quantum signatures\n\n"
        "Privacy is a send mode, not an address type.\n"
        "Select private/transparent on the Send tab."));
    addressModeRow->addWidget(cmbWalletAddressMode_);
    lblReceivePathHint_ = new QLabel;
    lblReceivePathHint_->setFixedHeight(28);
    lblReceivePathHint_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    lblReceivePathHint_->setStyleSheet(
        "QLabel { color: #9da8b6; font-size: 11px; "
        "padding: 3px 8px; background: #171c23; border: 1px solid #303743; "
        "border-radius: 5px; }");
    addressModeRow->addWidget(lblReceivePathHint_);
    addressLayout->addLayout(addressModeRow);
    
    edtAddress_ = new QLineEdit;
    edtAddress_->setLayoutDirection(Qt::LeftToRight);
    edtAddress_->setPlaceholderText(tr("din1..."));
    edtAddress_->setReadOnly(true);
    
    auto *btnRow = new WrapRow(true);
    btnNewAddress_ = new QPushButton(tr("Generate Public Address"));
    btnValidate_ = new QPushButton(tr("Validate"));
    btnCopy_ = new QPushButton(tr("Copy"));
    
    btnRow->addWidget(btnNewAddress_);
    btnRow->addWidget(btnValidate_);
    btnRow->addWidget(btnCopy_);
    
    addressLayout->addWidget(edtAddress_);
    addressLayout->addLayout(btnRow);
    
    txtValidation_ = new QTextEdit;
    txtValidation_->setMaximumHeight(100);
    txtValidation_->setReadOnly(true);
    addressLayout->addWidget(txtValidation_);
    
    layout->addWidget(addressGroup);
#if defined(DIN_ENABLE_SWAP_UI) && DIN_ENABLE_SWAP_UI
    // The other coins this wallet can hold (Bitcoin first), on the Wallet page
    // itself: most users hold only DIN, so this is one more section here, not
    // an entry of its own in the main menu (docs/design/multi-coin-wallet.md).
    layout->addWidget(new PortfolioWidget(rpc_, wallet, PortfolioWidget::Place::WithinWallet));
#endif
    layout->addStretch(1);  // spare height goes below the content, not into the boxes
    
    connect(btnNewAddress_, &QPushButton::clicked, this, &MainWindow::onNewAddress);
    connect(btnValidate_, &QPushButton::clicked, this, &MainWindow::onValidateAddress);
    connect(btnCopy_, &QPushButton::clicked, this, &MainWindow::onCopyAddress);
    connect(cmbWalletAddressMode_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) { updateWalletAddressModeUi(); });
    updateWalletAddressModeUi();
    
    addNamedMainTab(tabs, makeScrollableTab(wallet), navigationIcon(NavigationGlyph::Wallet), tr("Wallet"), "Wallet");
  }

  // === Contracts Tab (Phase 4) ===
  {
    auto *contracts = new QWidget;
    auto *layout = new QVBoxLayout(contracts);
    auto* composerHost = new QWidget(contracts);
    composerHost->setObjectName("covenantComposerHost");
    covenantComposerHome_ = new QVBoxLayout(composerHost);
    covenantComposerHome_->setContentsMargins(0, 0, 0, 0);

    // Same 3:2 split and gutter as the Overview: the form on the left, a live
    // review of what Create Contract will lock on the right.
    constexpr int kFormStretch = 3;
    constexpr int kReviewStretch = 2;
    constexpr int kGutter = 12;
    covenantReviewBox_ = new QGroupBox(tr("Review"));
    covenantReviewBox_->setObjectName("covenantReview");
    auto* reviewGrid = new QGridLayout(covenantReviewBox_);
    reviewGrid->setHorizontalSpacing(12);
    reviewGrid->setVerticalSpacing(8);
    reviewGrid->setColumnStretch(1, 1);
    int reviewRow = 0;
    auto addReviewRow = [&](const QString& name, const char* objectName, QLabel** nameOut = nullptr) {
      auto* nameLabel = new QLabel(name);
      nameLabel->setStyleSheet("QLabel { color: #8b949e; }");
      auto* value = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
      value->setObjectName(objectName);
      value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
      value->setTextInteractionFlags(Qt::TextSelectableByMouse);
      reviewGrid->addWidget(nameLabel, reviewRow, 0);
      reviewGrid->addWidget(value, reviewRow, 1);
      ++reviewRow;
      if (nameOut) *nameOut = nameLabel;
      return value;
    };
    lblReviewTemplate_ = addReviewRow("Template", "covenantReviewTemplate");
    lblReviewRecipient_ = addReviewRow("Pays to", "covenantReviewRecipient");
    lblReviewLocked_ = addReviewRow("Locked now", "covenantReviewLocked");
    lblReviewDelivered_ = addReviewRow("Recipient can withdraw", "covenantReviewDelivered", &lblReviewDeliveredName_);
    lblReviewFee_ = addReviewRow("Network fee", "covenantReviewFee");
    lblReviewTotal_ = addReviewRow("Total from your wallet", "covenantReviewTotal");
    lblReviewTotal_->setStyleSheet("QLabel { font-weight: 600; }");
    lblReviewRule_ = new QLabel;
    lblReviewRule_->setObjectName("covenantReviewRule");
    lblReviewRule_->setWordWrap(true);
    lblReviewRule_->setStyleSheet("QLabel { color: #9fb3c8; }");
    reviewGrid->addWidget(lblReviewRule_, reviewRow++, 0, 1, 2);
    lblReviewStatus_ = new QLabel;
    lblReviewStatus_->setObjectName("covenantReviewStatus");
    lblReviewStatus_->setWordWrap(true);
    reviewGrid->addWidget(lblReviewStatus_, reviewRow++, 0, 1, 2);
    reviewGrid->setRowStretch(reviewRow, 1);

    composerHost->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    covenantReviewBox_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* composeRow = new QHBoxLayout;
    composeRow->setSpacing(kGutter);
    composeRow->addWidget(composerHost, kFormStretch);
    composeRow->addWidget(covenantReviewBox_, kReviewStretch);
    layout->addLayout(composeRow);

    privateCovenantWidget_ = new PrivateCovenantWidget(rpc_, contracts);
    privateCovenantWidget_->hide();
    layout->addWidget(privateCovenantWidget_);
    // Header with summary
    auto *headerGroup = new QGroupBox(tr("Public Contracts"));
    auto *headerLayout = new QVBoxLayout(headerGroup);

    lblContractsSummary_ = new QLabel(tr("Loading..."));
    lblContractsSummary_->setWordWrap(true);
    headerLayout->addWidget(lblContractsSummary_);

    layout->addWidget(headerGroup);

    // Contract list table
    lblContractsEmpty_ = new QLabel(QString::fromUtf8("No contracts yet \xE2\x80\x94 create one above."));
    lblContractsEmpty_->setObjectName("contractsEmpty");
    lblContractsEmpty_->setAlignment(Qt::AlignCenter);
    lblContractsEmpty_->setStyleSheet("QLabel { color: #8b949e; padding: 24px; border: 1px dashed #3d434d; border-radius: 8px; }");
    lblContractsEmpty_->hide();  // shown once the list has loaded and is empty
    layout->addWidget(lblContractsEmpty_);

    tblContracts_ = new QTableWidget;
    tblContracts_->setObjectName("contractsTable");
    tblContracts_->setColumnCount(6);
    tblContracts_->setHorizontalHeaderLabels({
        tr("Type"), tr("Visibility"), tr("Amount"), tr("Created"), tr("Status"), tr("Actions")
    });
    // Columns share the full width; Actions keeps its button's size.
    tblContracts_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    tblContracts_->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
    tblContracts_->hide();  // until the list has loaded
    tblContracts_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblContracts_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblContracts_->verticalHeader()->setVisible(false);
    tblContracts_->setAlternatingRowColors(true);
    layout->addWidget(tblContracts_);

    // Action buttons at bottom
    auto *btnRow = new QHBoxLayout;
    auto *btnRefreshContracts = new QPushButton(tr("Refresh"));
    btnRefreshContracts->setStyleSheet(chromeButtonStyle());
    connect(btnRefreshContracts, &QPushButton::clicked, this, [this]() {
        refreshContractsList();
    });
    btnRow->addWidget(btnRefreshContracts);

    auto *btnNewContract = new QPushButton(tr("+ New Contract"));
    btnNewContract->setStyleSheet(chromeButtonStyle());
    btnNewContract->setToolTip(tr("Create and fund a covenant here"));
    connect(btnNewContract, &QPushButton::clicked, this, [this]() {
        if (sendComposer_) sendComposer_->setFocus();
        if (edtRecipient_) edtRecipient_->setFocus();
    });
    btnRow->addWidget(btnNewContract);
    btnRow->addStretch();
    layout->addLayout(btnRow);

    // Info label at bottom
    auto *lblInfo = new QLabel(tr(
        "Contracts are programmable spending rules attached to your funds. "
        "Vaults lock funds to a specific template. Timelocks release after a duration. "
        "Create, fund, track and spend public covenants here. "
        "Public covenants require a matching recovery descriptor. Private covenants recover from encrypted funding notes and require separate network activation."
    ));
    lblInfo->setWordWrap(true);
    lblInfo->setStyleSheet("color: #888; font-size: 11px; padding: 8px;");
    layout->addWidget(lblInfo);
    layout->addStretch(1);  // spare height goes below the content, not into the form row

    tabs->addTab(makeScrollableTab(contracts), navigationIcon(NavigationGlyph::Document), "Covenants");
  }

  // === Send Tab ===
  {
    auto *send = new QWidget;
    auto *layout = new QVBoxLayout(send);
    sendComposer_ = send;
    auto* sendPage = new QWidget;
    sendComposerHome_ = new QVBoxLayout(sendPage);
    sendComposerHome_->setContentsMargins(0, 0, 0, 0);
    sendComposerHome_->addWidget(send);
    
    auto *sendGroup = new QGroupBox(tr("Send / Convert"));
    sendFormGroup_ = sendGroup;
    auto *sendLayout = new QGridLayout(sendGroup);

    // Pick the spend source explicitly. Taproot and P2MR are public
    // transparent sends; shielded notes use the private RPC surface.
    sendLayout->addWidget(new QLabel(tr("Mode:")), 0, 0);
    cmbSendAction_ = new QComboBox;
    cmbSendAction_->addItem(tr("Send publicly"), "public_transfer");
    // Use the journal-backed shielded composer for private operations.
    cmbSendAction_->addItem(tr("Send privately / convert…"), "private_composer");
    cmbSendAction_->addItem(tr("Create public covenant"), "public_contract");
    cmbSendAction_->addItem(tr("Private covenants"), "private_contract");
    cmbSendAction_->setToolTip(tr(
        "Public payments use transparent funds. Private payments and conversions open "
        "the Shielded composer, subject to network activation. Covenants currently use "
        "public or private funds through their respective covenant controls."));
    cmbSendAction_->setObjectName("sendMode");
    // On Covenants the composer chooses only public vs private covenant; the
    // payment menu stays on Send.
    auto* modeRow = new QHBoxLayout;
    modeRow->setContentsMargins(0, 0, 0, 0);
    modeRow->addWidget(cmbSendAction_, 1);
    const QString kindStyle = chromeButtonStyle() +
        " QPushButton:checked { background: #2f5d8f; border: 1px solid #4a86c5; color: #ffffff; }";
    covenantKindPublic_ = new QPushButton(tr("Public covenant"));
    covenantKindPublic_->setObjectName("covenantKindPublic");
    covenantKindPublic_->setToolTip(tr("Amounts and recipients are visible on-chain"));
    covenantKindPrivate_ = new QPushButton(tr("Private covenant"));
    covenantKindPrivate_->setObjectName("covenantKindPrivate");
    covenantKindPrivate_->setToolTip(tr("Funded from shielded notes; requires network activation"));
    auto* kindGroup = new QButtonGroup(this);
    kindGroup->setExclusive(true);
    for (auto* kind : {covenantKindPublic_, covenantKindPrivate_}) {
      kind->setCheckable(true);
      kind->setStyleSheet(kindStyle);
      kind->hide();  // shown while the composer is on the Covenants tab
      kindGroup->addButton(kind);
      modeRow->addWidget(kind);
    }
    covenantKindPublic_->setChecked(true);
    modeRow->addStretch(0);
    connect(covenantKindPublic_, &QPushButton::clicked, this, [this]() {
      cmbSendAction_->setCurrentIndex(cmbSendAction_->findData("public_contract"));
    });
    connect(covenantKindPrivate_, &QPushButton::clicked, this, [this]() {
      cmbSendAction_->setCurrentIndex(cmbSendAction_->findData("private_contract"));
    });
    sendLayout->addLayout(modeRow, 0, 1);

    // Hidden cmbSendMode_ kept so legacy code paths that read it stay valid;
    // it mirrors the selected mode.
    cmbSendMode_ = new QComboBox;
    cmbSendMode_->hide();
    auto recomputeMode = [this]() {
        const QString mode = cmbSendAction_->currentData().toString();
        if (covenantKindPublic_ && covenantKindPrivate_)
          (mode == "private_contract" ? covenantKindPrivate_ : covenantKindPublic_)->setChecked(true);
        cmbSendMode_->clear();
        cmbSendMode_->addItem(mode, mode);
        cmbSendMode_->setCurrentIndex(0);
        updateSendModeUi();
        if ((mode == "public_contract" || mode == "private_contract") && mainTabs_) {
          for (int i = 0; i < mainTabs_->count(); ++i)
            if (mainTabName(mainTabs_, i).contains("Covenants")) mainTabs_->setCurrentIndex(i);
        } else if (mode == "public_transfer" && mainTabs_ &&
                   mainTabName(mainTabs_, mainTabs_->currentIndex()).contains("Covenants")) {
          for (int i = 0; i < mainTabs_->count(); ++i)
            if (mainTabName(mainTabs_, i).contains("Send")) mainTabs_->setCurrentIndex(i);
        }
    };
    connect(cmbSendAction_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [recomputeMode](int) { recomputeMode(); });
    recomputeMode();
    
    // Recipient address
    sendLayout->addWidget(new QLabel(tr("Recipient:")), 1, 0);
    edtRecipient_ = new QLineEdit;
    edtRecipient_->setLayoutDirection(Qt::LeftToRight);
    edtRecipient_->setObjectName("sendRecipient");
    edtRecipient_->setPlaceholderText(tr("din1p... (Taproot) or din1r... (Quantum-Safe)"));
    sendLayout->addWidget(edtRecipient_, 1, 1);
    
    // Amount
    sendLayout->addWidget(new QLabel(tr("Amount (DIN):")), 2, 0);
    auto *amountLayout = new QHBoxLayout;
    edtAmount_ = new QLineEdit;
    edtAmount_->setLayoutDirection(Qt::LeftToRight);
    edtAmount_->setObjectName("sendAmount");
    edtAmount_->setPlaceholderText("0.00000000");
    // Validate decimal syntax only. Spendability and amount-range limits are
    // determined from the wallet balance, fees, and daemon consensus checks;
    // the obsolete 99-million-DIN UI cap was not a consensus rule.
    edtAmount_->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("^(?:0|[1-9][0-9]*)(?:\\.[0-9]{0,8})?$")),
        this));
    amountLayout->addWidget(edtAmount_);
    
    btnUseMax_ = new QPushButton(tr("Max"));
    btnUseMax_->setObjectName("sendMax");
    btnUseMax_->setStyleSheet("QPushButton { padding: 5px; }");
    connect(btnUseMax_, &QPushButton::clicked, this, &MainWindow::onUseMaxAmount);
    amountLayout->addWidget(btnUseMax_);
    sendLayout->addLayout(amountLayout, 2, 1);
    
    // Fee priority selector (Phase 35)
    sendLayout->addWidget(new QLabel(tr("Fee Priority:")), 3, 0);
    auto *feeLayout = new QHBoxLayout;
    cmbFeePreset_ = new QComboBox;
    cmbFeePreset_->addItem(tr("Low (25+ blocks)"), 25);      // ~25 blocks to confirm
    cmbFeePreset_->addItem(tr("Normal (6 blocks)"), 6);      // ~6 blocks to confirm (default)
    cmbFeePreset_->addItem(tr("High (2 blocks)"), 2);        // ~2 blocks to confirm
    cmbFeePreset_->addItem(tr("Custom"), -1);                // Manual fee entry
    cmbFeePreset_->setCurrentIndex(1);  // Default to Normal
    cmbFeePreset_->setToolTip(tr("Select transaction priority (confirmation target)"));
    connect(cmbFeePreset_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onFeePresetChanged);
    feeLayout->addWidget(cmbFeePreset_);
    // rc8: setCurrentIndex(1) above doesn't fire currentIndexChanged because
    // it ran before the connect, so the estimate cache stays empty. Trigger
    // an initial estimate ~3 s after construction (gives the daemon RPC time
    // to come up); collectSendForm() then has a real rate to apply.
    QTimer::singleShot(3000, this, [this]() { updateFeeEstimate(); });

    // Custom fee input (hidden by default)
    edtFee_ = new QLineEdit;
    edtFee_->setLayoutDirection(Qt::LeftToRight);
    edtFee_->setPlaceholderText(tr("una/vB"));
    edtFee_->setValidator(new QDoubleValidator(1.0, 10000.0, 2, this));
    edtFee_->setMaximumWidth(100);
    edtFee_->setVisible(false);  // Show only when "Custom" is selected
    feeLayout->addWidget(edtFee_);

    // Estimated fee display
    lblEstimatedFee_ = new QLabel(tr("Est: ~0.00001 DIN"));
    lblEstimatedFee_->setStyleSheet("QLabel { color: #666; font-size: 11px; }");
    feeLayout->addWidget(lblEstimatedFee_);
    feeLayout->addStretch();
    sendLayout->addLayout(feeLayout, 3, 1);

    // === Contract template section (Phase 2: Private Contract path) ===
    contractGroup_ = new QGroupBox(QString::fromUtf8("Contract Template"));
    auto *contractLayout = new QVBoxLayout(contractGroup_);

    auto *templateRow = new QHBoxLayout;
    templateRow->addWidget(new QLabel(tr("Template:")));
    cmbContractTemplate_ = new QComboBox;
    cmbContractTemplate_->setObjectName("contractTemplate");
    cmbContractTemplate_->addItem(tr("Simple Lock"), "vault");
    cmbContractTemplate_->addItem(tr("Batch Payment"), "payroll");
    // Templates that are not usable yet sit in one greyed group below a separator.
    cmbContractTemplate_->insertSeparator(cmbContractTemplate_->count());
    const struct { const char* text; const char* key; const char* why; } comingSoon[] = {
      {"Lock with Recovery Key", "conditional", "Needs a descriptor-backed multi-path Taproot profile"},
      {"Time Lock", "timelock", "Requires active Core contextual lock enforcement"},
      {"Custom script", "custom", "Arbitrary scripts are disabled in the consumer wallet"},
    };
    for (const auto& entry : comingSoon) {
      cmbContractTemplate_->addItem(QString::fromUtf8("%1 \xE2\x80\x94 coming soon").arg(entry.text), entry.key);
      if (auto* model = qobject_cast<QStandardItemModel*>(cmbContractTemplate_->model())) {
        if (auto* item = model->item(cmbContractTemplate_->count() - 1)) {
          item->setEnabled(false);
          item->setToolTip(entry.why);
        }
      }
    }
    cmbContractTemplate_->setToolTip(tr("Simple Lock: funds locked to one withdrawal address (CTV)\n"
                                     "Batch Payment: payment to multiple recipients (CTV)\n"
                                     "Recovery key, time lock and custom scripts are coming soon"));
    templateRow->addWidget(cmbContractTemplate_);
    templateRow->addStretch();
    contractLayout->addLayout(templateRow);

    // Stacked widget for template-specific fields
    contractTemplateStack_ = new QStackedWidget;
    contractTemplateStack_->setObjectName("contractTemplateStack");

    // Page 0: Vault — no extra fields
    contractVaultPage_ = new QWidget;
    auto *vaultPageLayout = new QVBoxLayout(contractVaultPage_);
    auto *vaultInfo = new QLabel(tr("Your funds will be locked to a specific withdrawal destination.\n"
                                 "Only the preset recipient can receive them."));
    vaultInfo->setWordWrap(true);
    vaultInfo->setStyleSheet("QLabel { color: #9fb3c8; padding: 4px; }");
    vaultPageLayout->addWidget(vaultInfo);
    contractTemplateStack_->addWidget(contractVaultPage_);

    // Page 1: Conditional Vault (CTV + CHECKSIG recovery)
    contractConditionalPage_ = new QWidget;
    auto *condPageLayout = new QVBoxLayout(contractConditionalPage_);
    auto *condInfo = new QLabel(tr(
        "Unavailable in this build. Recovery contracts require a descriptor-backed\n"
        "multi-path Taproot profile. The former prototype was not safe for funds."));
    condInfo->setWordWrap(true);
    condInfo->setStyleSheet("QLabel { color: #9fb3c8; padding: 4px; }");
    condPageLayout->addWidget(condInfo);

    auto *recoveryRow = new QHBoxLayout;
    recoveryRow->addWidget(new QLabel(tr("Recovery key:")));
    edtRecoveryPubkey_ = new QLineEdit;
    edtRecoveryPubkey_->setLayoutDirection(Qt::LeftToRight);
    edtRecoveryPubkey_->setPlaceholderText(tr("Paste your recovery key here (64 characters)"));
    edtRecoveryPubkey_->setMaxLength(64);
    edtRecoveryPubkey_->setStyleSheet("QLineEdit { font-family: monospace; font-size: 11px; }");
    edtRecoveryPubkey_->setEnabled(false);
    recoveryRow->addWidget(edtRecoveryPubkey_);
    condPageLayout->addLayout(recoveryRow);
    condPageLayout->addStretch();
    contractTemplateStack_->addWidget(contractConditionalPage_);

    // Page 2: Timelock
    contractTimelockPage_ = new QWidget;
    auto *timelockPageLayout = new QHBoxLayout(contractTimelockPage_);
    timelockPageLayout->addWidget(new QLabel(tr("Lock duration:")));
    spnTimelockDuration_ = new QSpinBox;
    spnTimelockDuration_->setMinimum(1);
    spnTimelockDuration_->setMaximum(100000);
    spnTimelockDuration_->setValue(144);
    timelockPageLayout->addWidget(spnTimelockDuration_);
    cmbTimelockUnit_ = new QComboBox;
    cmbTimelockUnit_->addItem(tr("blocks"), "blocks");
    cmbTimelockUnit_->addItem(tr("hours (estimated)"), "hours");
    cmbTimelockUnit_->addItem(tr("days (estimated)"), "days");
    cmbTimelockUnit_->setToolTip(tr("Estimated from the network's current block time. The lock starts at funding confirmation and is enforced in blocks, not wall-clock time."));
    timelockPageLayout->addWidget(cmbTimelockUnit_);
    timelockPageLayout->addStretch();
    contractTemplateStack_->addWidget(contractTimelockPage_);

    // Page 2: Payroll — batch payment to multiple recipients
    contractPayrollPage_ = new QWidget;
    auto *payrollPageLayout = new QVBoxLayout(contractPayrollPage_);

    auto *payrollInfo = new QLabel(tr(
        "Payroll: batch payment locked to multiple recipients.\n"
        "The CTV template commits to the exact output set.\n"
        "Amounts and recipients are public. Choose Private covenants for payments to one or two fixed shielded recipients."));
    payrollInfo->setWordWrap(true);
    payrollInfo->setStyleSheet("QLabel { color: #9fb3c8; padding: 4px; }");
    payrollPageLayout->addWidget(payrollInfo);

    // Recipient table
    tblPayrollRecipients_ = new QTableWidget;
    tblPayrollRecipients_->setColumnCount(2);
    tblPayrollRecipients_->setHorizontalHeaderLabels({tr("Address"), tr("Amount (DIN)")});
    tblPayrollRecipients_->horizontalHeader()->setStretchLastSection(true);
    tblPayrollRecipients_->setRowCount(3); // Start with 3 empty rows
    for (int r = 0; r < 3; ++r) {
        tblPayrollRecipients_->setItem(r, 0, new QTableWidgetItem(""));
        tblPayrollRecipients_->setItem(r, 1, new QTableWidgetItem(""));
    }
    tblPayrollRecipients_->setMaximumHeight(180);
    payrollPageLayout->addWidget(tblPayrollRecipients_);

    // Add/Remove row buttons
    auto *payrollBtnRow = new QHBoxLayout;
    auto *btnAddRecipient = new QPushButton(tr("+ Add Recipient"));
    connect(btnAddRecipient, &QPushButton::clicked, this, [this]() {
        int row = tblPayrollRecipients_->rowCount();
        tblPayrollRecipients_->insertRow(row);
        tblPayrollRecipients_->setItem(row, 0, new QTableWidgetItem(""));
        tblPayrollRecipients_->setItem(row, 1, new QTableWidgetItem(""));
    });
    payrollBtnRow->addWidget(btnAddRecipient);

    auto *btnRemoveRecipient = new QPushButton(tr("- Remove Last"));
    connect(btnRemoveRecipient, &QPushButton::clicked, this, [this]() {
        int rows = tblPayrollRecipients_->rowCount();
        if (rows > 1) tblPayrollRecipients_->removeRow(rows - 1);
    });
    payrollBtnRow->addWidget(btnRemoveRecipient);

    lblPayrollTotal_ = new QLabel(tr("Total: 0.00000000 DIN"));
    lblPayrollTotal_->setStyleSheet("QLabel { font-weight: bold; }");
    payrollBtnRow->addWidget(lblPayrollTotal_);
    payrollBtnRow->addStretch();
    payrollPageLayout->addLayout(payrollBtnRow);

    // Update total when cells change
    connect(tblPayrollRecipients_, &QTableWidget::cellChanged, this, [this](int, int col) {
        if (col != 1) return;
        qint64 total = 0, value = 0;
        for (int r = 0; r < tblPayrollRecipients_->rowCount(); ++r) {
            auto *item = tblPayrollRecipients_->item(r, 1);
            if (!item || item->text().trimmed().isEmpty()) continue;
            if (!CovenantFormPolicy::appendAmount(item->text(), total, value)) {
                lblPayrollTotal_->setText("Invalid amount in row " + QString::number(r + 1));
                return;
            }
        }
        if (lblPayrollTotal_)
            lblPayrollTotal_->setText("Outputs: " + CovenantFormPolicy::formatUna(total) +
                " DIN + 0.00001000 DIN reserved spend fee; funding fee additional");
    });

    contractTemplateStack_->addWidget(contractPayrollPage_);

    // Page 3: Custom Script (Advanced)
    contractCustomPage_ = new QWidget;
    auto *customPageLayout = new QVBoxLayout(contractCustomPage_);
    lblCustomScriptWarning_ = new QLabel(QString::fromUtf8(
      "Unavailable: arbitrary Tapscript funding is disabled. "
      "Use a versioned, descriptor-backed covenant profile."));
    lblCustomScriptWarning_->setWordWrap(true);
    lblCustomScriptWarning_->setStyleSheet("QLabel { color: #ffa94d; padding: 4px; font-weight: bold; }");
    customPageLayout->addWidget(lblCustomScriptWarning_);
    edtCustomScript_ = new QLineEdit;
    edtCustomScript_->setLayoutDirection(Qt::LeftToRight);
    edtCustomScript_->setPlaceholderText(tr("Enter Tapscript hex..."));
    edtCustomScript_->setStyleSheet("QLineEdit { font-family: monospace; }");
    edtCustomScript_->setEnabled(false);
    customPageLayout->addWidget(edtCustomScript_);
    contractTemplateStack_->addWidget(contractCustomPage_);

    contractLayout->addWidget(contractTemplateStack_);

    // Pages are matched by template key: menu order no longer equals page order.
    const QHash<QString, QWidget*> templatePages{
      {"vault", contractVaultPage_}, {"conditional", contractConditionalPage_},
      {"timelock", contractTimelockPage_}, {"payroll", contractPayrollPage_},
      {"custom", contractCustomPage_}};
    connect(cmbContractTemplate_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this, templatePages](int) {
      if (auto* page = templatePages.value(cmbContractTemplate_->currentData().toString()))
        contractTemplateStack_->setCurrentWidget(page);
      updateSendModeUi();
    });
    cmbContractTemplate_->setCurrentIndex(0);  // Default: Vault
    contractTemplateStack_->setCurrentWidget(contractVaultPage_);

    contractGroup_->setVisible(false);  // Hidden by default, shown when contract mode selected
    sendLayout->addWidget(contractGroup_, 4, 0, 1, 2);

    // Send buttons row
    auto *sendBtnLayout = new QHBoxLayout;

    btnSend_ = new QPushButton(tr("Send transaction"));
    btnSend_->setObjectName("walletSendButton");
    btnSend_->setStyleSheet(chromeButtonStyle());
    btnSend_->setToolTip(tr("Sign and broadcast with software wallet"));
    connect(btnSend_, &QPushButton::clicked, this, &MainWindow::onSendTransaction);
    sendBtnLayout->addWidget(btnSend_);

    // Create PSBT for hardware wallet
    btnHardwareWalletSend_ = new QPushButton(navigationIcon(NavigationGlyph::Hardware), tr("Hardware wallet PSBT"));
    btnHardwareWalletSend_->setStyleSheet(chromeButtonStyle());
    btnHardwareWalletSend_->setToolTip(hardwareWalletPsbtTooltip());
    connect(btnHardwareWalletSend_, &QPushButton::clicked, this, &MainWindow::onCreatePSBT);
    sendBtnLayout->addWidget(btnHardwareWalletSend_);

    sendLayout->addLayout(sendBtnLayout, 5, 0, 1, 2);

    // Keep the Covenants review in step with every input it summarizes.
    auto refreshReview = [this]() { updateCovenantReview(); };
    connect(edtRecipient_, &QLineEdit::textChanged, this, refreshReview);
    connect(edtAmount_, &QLineEdit::textChanged, this, refreshReview);
    connect(edtFee_, &QLineEdit::textChanged, this, refreshReview);
    connect(cmbFeePreset_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, refreshReview);
    connect(tblPayrollRecipients_, &QTableWidget::cellChanged, this, refreshReview);

    layout->addWidget(sendGroup);
    
    // Status label
    lblSendStatus_ = new QLabel();
    lblSendStatus_->setObjectName("sendStatus");
    lblSendStatus_->setWordWrap(true);
    lblSendStatus_->setStyleSheet("QLabel { padding: 10px; }");
    layout->addWidget(lblSendStatus_);
    
    // Result display
    auto *resultGroup = new QGroupBox(tr("Transaction Result"));
    auto *resultLayout = new QVBoxLayout(resultGroup);
    txtSendResult_ = new QTextEdit;
    txtSendResult_->setReadOnly(true);
    txtSendResult_->setMaximumHeight(150);
    txtSendResult_->setPlaceholderText(tr("Transaction details will appear here after sending..."));
    resultLayout->addWidget(txtSendResult_);
    resultGroup->setVisible(false);
    connect(txtSendResult_, &QTextEdit::textChanged, resultGroup, [this, resultGroup]() {
      resultGroup->setVisible(!txtSendResult_->toPlainText().isEmpty());
    });
    layout->addWidget(resultGroup);
    
    layout->addStretch();
    
    addNamedMainTab(tabs, makeScrollableTab(sendPage), navigationIcon(NavigationGlyph::Send), tr("Send"), "Send");
  }
  
  // === Receive Tab (HD Address List) ===
  {
    auto *receive = new QWidget;
    auto *layout = new QVBoxLayout(receive);
    
    auto *headerLayout = new QHBoxLayout;
    auto *lblHeader = new QLabel(tr("Receive"));
    lblHeader->setStyleSheet(chromeSectionLabelStyle());
    headerLayout->addWidget(lblHeader);
    headerLayout->addStretch();

    cmbReceiveMode_ = new QComboBox;
    cmbReceiveMode_->addItem(tr("All"), "all");
    cmbReceiveMode_->addItem(tr("Taproot"), "taproot");
    cmbReceiveMode_->addItem(tr("Quantum-safe (P2MR)"), "p2mr");
    connect(cmbReceiveMode_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
              updateReceiveModeUi();
              rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
            });
    headerLayout->addWidget(cmbReceiveMode_);

    btnDeriveAddress_ = new QPushButton(tr("New address"));
    btnDeriveAddress_->setStyleSheet(chromeButtonStyle());
    btnDeriveAddress_->setToolTip(tr("Derive a new address of the currently selected type"));
    connect(btnDeriveAddress_, &QPushButton::clicked, this, &MainWindow::onDeriveNewAddress);
    headerLayout->addWidget(btnDeriveAddress_);
    headerLayout->addWidget(btnConsolidate_);

    layout->addLayout(headerLayout);

    lblAddressListStatus_ = new QLabel(receive);
    lblAddressListStatus_->setObjectName("addressListStatus");
    lblAddressListStatus_->setStyleSheet(
        "QLabel { color: #f0b429; padding: 6px; background: #2c2618; border-radius: 4px; }");
    lblAddressListStatus_->setVisible(false);
    layout->addWidget(lblAddressListStatus_);

    // Single unified address table. Filter is applied in the listaddresses
    // response handler based on cmbReceiveMode_'s current value.
    tblAddresses_ = new QTableWidget(0, 6);
    tblAddresses_->setHorizontalHeaderLabels({tr("Index"), tr("Address"), tr("Label"), tr("Balance (DIN)"), tr("Path"), tr("Actions")});
    tblAddresses_->horizontalHeader()->setStretchLastSection(false);
    tblAddresses_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    tblAddresses_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Interactive);
    tblAddresses_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    tblAddresses_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblAddresses_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblAddresses_->setSortingEnabled(true);
    tblAddresses_->setAlternatingRowColors(true);
    tblAddresses_->setStyleSheet(chromeTableStyle());
    tblAddresses_->setColumnWidth(2, 120);

    labelEditInProgress_ = false;
    connect(tblAddresses_, &QTableWidget::cellDoubleClicked, this, &MainWindow::onAddressLabelDoubleClicked);
    connect(tblAddresses_, &QTableWidget::itemChanged, this, &MainWindow::onAddressLabelChanged);

    layout->addWidget(tblAddresses_, 1);

    btnLoadAllAddresses_ = new QPushButton(tr("Reload"));
    btnLoadAllAddresses_->setStyleSheet(chromeButtonStyle());
    connect(btnLoadAllAddresses_, &QPushButton::clicked, [this]() {
      rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
    });
    layout->addWidget(btnLoadAllAddresses_);

    addNamedMainTab(tabs, makeScrollableTab(receive), navigationIcon(NavigationGlyph::Receive), tr("Receive"), "Receive");
  }
  
  // === Transactions Tab (History) ===
  {
    auto *transactions = new QWidget;
    auto *layout = new QVBoxLayout(transactions);
    
    auto *headerLayout = new QHBoxLayout;
    auto *lblHeader = new QLabel(tr("Transaction history"));
    lblHeader->setStyleSheet(chromeSectionLabelStyle());
    headerLayout->addWidget(lblHeader);
    headerLayout->addStretch();

    auto *lblTypeFilter = new QLabel(tr("View:"));
    headerLayout->addWidget(lblTypeFilter);

    cmbTxTypeFilter_ = new QComboBox;
    cmbTxTypeFilter_->addItem(tr("All"), "all");
    cmbTxTypeFilter_->addItem(tr("Mined"), "mined");
    cmbTxTypeFilter_->addItem(tr("Sent"), "sent");
    cmbTxTypeFilter_->addItem(tr("Received"), "received");
    cmbTxTypeFilter_->addItem(tr("Shield (into Orchard)"), "shield");
    cmbTxTypeFilter_->addItem(tr("Unshield (out of Orchard)"), "unshield");
    cmbTxTypeFilter_->addItem(tr("Contract"), "contract");
    cmbTxTypeFilter_->setObjectName("transactionTypeFilter");
    headerLayout->addWidget(cmbTxTypeFilter_);
    connect(cmbTxTypeFilter_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) { historyCount_ = 200; loadTransactionHistory(); });
    
    auto *btnRefreshTxs = new QPushButton(tr("Refresh"));
    btnRefreshTxs->setStyleSheet(chromeButtonStyle());
    connect(btnRefreshTxs, &QPushButton::clicked, this, &MainWindow::loadTransactionHistory);
    headerLayout->addWidget(btnRefreshTxs);
    
    layout->addLayout(headerLayout);

    lblTransactionListStatus_ = new QLabel(transactions);
    lblTransactionListStatus_->setObjectName("transactionListStatus");
    lblTransactionListStatus_->setStyleSheet(
        "QLabel { color: #f0b429; padding: 6px; background: #2c2618; border-radius: 4px; }");
    lblTransactionListStatus_->setVisible(false);
    layout->addWidget(lblTransactionListStatus_);
    
    // Transaction table
    tblTransactions_ = new QTableWidget(0, 7);
    tblTransactions_->setObjectName("tblTransactions");
    tblTransactions_->setHorizontalHeaderLabels({tr("Date"), tr("Time"), tr("Type"), tr("Amount (DIN)"), tr("Address"), tr("Confirmations"), "TxID"});
    tblTransactions_->horizontalHeader()->setStretchLastSection(false);
    tblTransactions_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch); // Address column
    tblTransactions_->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Stretch); // TxID column
    tblTransactions_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblTransactions_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblTransactions_->setSortingEnabled(true);
    tblTransactions_->setAlternatingRowColors(true);
    tblTransactions_->setStyleSheet(chromeTableStyle());
    layout->addWidget(tblTransactions_);

    // The list holds the newest rows only. A miner adds one row a minute, so
    // say how many are shown and offer the older ones.
    auto *historyFooter = new QHBoxLayout;
    lblTransactionFooter_ = new QLabel(transactions);
    lblTransactionFooter_->setObjectName("transactionListFooter");
    lblTransactionFooter_->setStyleSheet("QLabel { color: #9aa4b2; }");
    historyFooter->addWidget(lblTransactionFooter_, 1);
    btnShowOlderTxs_ = new QPushButton(tr("Show older"));
    btnShowOlderTxs_->setObjectName("transactionsShowOlder");
    btnShowOlderTxs_->setStyleSheet(chromeButtonStyle());
    btnShowOlderTxs_->setToolTip(tr("Load more of this wallet's earlier transactions."));
    btnShowOlderTxs_->setVisible(false);
    connect(btnShowOlderTxs_, &QPushButton::clicked, this, [this] {
      historyCount_ = std::min(historyCount_ + 400, 5000);  // the node's own limit
      loadTransactionHistory();
    });
    historyFooter->addWidget(btnShowOlderTxs_);
    layout->addLayout(historyFooter);
    
    // Auto-load transaction history after 5 seconds
    QTimer::singleShot(5000, this, &MainWindow::loadTransactionHistory);
    
    addNamedMainTab(tabs, transactions, navigationIcon(NavigationGlyph::Transactions), tr("Transactions"), "Transactions");
  }
  
  // === UTXOs Tab (Advanced) ===
  {
    auto *utxos = new QWidget;
    utxoTabWidget_ = utxos;
    auto *layout = new QVBoxLayout(utxos);
    
    auto *headerLayout = new QHBoxLayout;
    auto *lblHeader = new QLabel(tr("Unspent outputs (UTXOs)"));
    lblHeader->setStyleSheet(chromeSectionLabelStyle());
    headerLayout->addWidget(lblHeader);
    headerLayout->addStretch();
    
    auto *btnRefreshUTXOs = new QPushButton(tr("Refresh"));
    btnRefreshUTXOs->setStyleSheet(chromeButtonStyle());
    connect(btnRefreshUTXOs, &QPushButton::clicked, this,
            [this]() { requestUtxoRefresh(true); });
    headerLayout->addWidget(btnRefreshUTXOs);
    
    layout->addLayout(headerLayout);
    
    // UTXO table (added "Maturity" column for coinbase tracking)
    tblUTXOs_ = new QTableWidget(0, 7);
    tblUTXOs_->setHorizontalHeaderLabels({"TxID", "Vout", tr("Amount"), tr("Confirmations"), tr("Maturity"), tr("Address"), tr("Spendable")});
    tblUTXOs_->horizontalHeader()->setStretchLastSection(true);
    tblUTXOs_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    tblUTXOs_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblUTXOs_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblUTXOs_->setAlternatingRowColors(true);
    tblUTXOs_->setStyleSheet(chromeTableStyle());
    tblUTXOs_->setObjectName("tblUTXOs");
    layout->addWidget(tblUTXOs_);

    auto* pageLayout = new QHBoxLayout;
    lblUtxoPage_ = new QLabel(tr("Open this tab to load unspent outputs."));
    btnPrevUtxoPage_ = new QPushButton(tr("Previous"));
    btnNextUtxoPage_ = new QPushButton(tr("Next"));
    btnPrevUtxoPage_->setEnabled(false);
    btnNextUtxoPage_->setEnabled(false);
    connect(btnPrevUtxoPage_, &QPushButton::clicked, this, [this]() {
      currentUtxoPage_ = std::max(0, currentUtxoPage_ - 1);
      renderUtxoPage();
    });
    connect(btnNextUtxoPage_, &QPushButton::clicked, this, [this]() {
      ++currentUtxoPage_;
      renderUtxoPage();
    });
    pageLayout->addWidget(lblUtxoPage_);
    pageLayout->addStretch();
    pageLayout->addWidget(btnPrevUtxoPage_);
    pageLayout->addWidget(btnNextUtxoPage_);
    layout->addLayout(pageLayout);
    
    tabs->addTab(utxos, navigationIcon(NavigationGlyph::Link), "UTXOs");
  }

  // === Hardware Wallet Tab (Production-Ready) ===
  // Supports: Coldcard (SD card), Ledger, Trezor, Keystone, Passport (QR)
  {
    hardwareWalletWidget_ = new HardwareWalletWidget(rpc_);
    connect(hardwareWalletWidget_, &HardwareWalletWidget::transactionBroadcasted,
            this, &MainWindow::handleHardwareWalletBroadcast);
    // Scrollable like the other tall pages: its content must never force the
    // whole window taller than the screen.
    addNamedMainTab(tabs, makeScrollableTab(hardwareWalletWidget_), navigationIcon(NavigationGlyph::Hardware), tr("Hardware"), "Hardware");  // short: every name fits at 1440 px
  }

  // === DPI Pay/Collect Tab ===
  {
    dpiWidget_ = new DpiWidget(rpc_, this);
    addNamedMainTab(tabs, dpiWidget_, navigationIcon(NavigationGlyph::Card), tr("Pay/Collect"), "Pay/Collect");
    // Payment links and plain addresses are paid through Send, which owns fee
    // choice, confirmation and the wallet checks.
    connect(dpiWidget_, &DpiWidget::payToAddressRequested, this,
            [this](const QString& address, const QString& amount, const QString& note) {
      if (!mainTabs_ || !cmbSendAction_ || !edtRecipient_ || !edtAmount_) return;
      for (int i = 0; i < mainTabs_->count(); ++i)
        if (mainTabName(mainTabs_, i) == "Send") mainTabs_->setCurrentIndex(i);
      cmbSendAction_->setCurrentIndex(cmbSendAction_->findData("public_transfer"));
      edtRecipient_->setText(address);
      edtAmount_->setText(amount);
      if (lblSendStatus_) {
        lblSendStatus_->setText(note);
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      }
      (amount.isEmpty() ? edtAmount_ : edtRecipient_)->setFocus();
    });
  }

#ifdef DIN_EXPERIMENTAL_FEATURES
  // ═══════════════════════════════════════════════════════════════════
  // 🧪 EXPERIMENTAL FEATURES (disabled in production builds)
  // ═══════════════════════════════════════════════════════════════════
  // These tabs are under development and not ready for mainnet deployment.
  // To enable: cmake -DDIN_EXPERIMENTAL_FEATURES=ON
  // ═══════════════════════════════════════════════════════════════════

  // === Payments Tab ===
  {
    paymentsWidget_ = new PaymentsWidget(rpc_, ws_, this);
    tabs->addTab(paymentsWidget_, navigationIcon(NavigationGlyph::Card), "Payments");
  }

  // === Escrow Tab ===
  {
    escrowWidget_ = new EscrowWidget(rpc_, ws_, this);
    tabs->addTab(escrowWidget_, navigationIcon(NavigationGlyph::Document), "Escrow");
  }

  // === Marketplace Tab ===
  {
    marketplaceWidget_ = new MarketplaceWidget(rpc_, ws_, this);
    tabs->addTab(marketplaceWidget_, navigationIcon(NavigationGlyph::Transactions), "Marketplace");
  }

  // ═══════════════════════════════════════════════════════════════════
  // END EXPERIMENTAL FEATURES
  // ═══════════════════════════════════════════════════════════════════
#endif // DIN_EXPERIMENTAL_FEATURES

#if defined(DIN_ENABLE_SWAP_UI) && DIN_ENABLE_SWAP_UI
  // === Swap Tab: DIN <-> BTC atomic swaps via the local node's swap.* RPCs ===
  // Off in release builds until the swap code has had external review.
  {
    addNamedMainTab(tabs, makeScrollableTab(new SwapWidget(rpc_, this)), navigationIcon(NavigationGlyph::Swap), tr("Swap"), "Swap");
  }
#endif

#if defined(DIN_ENABLE_LIQUIDITY_VAULT_UI) && DIN_ENABLE_LIQUIDITY_VAULT_UI
  // === Liquidity Vault Tab (daemon-side custodial vault) ===
  // Disabled in normal builds until its consumer product model is finalized.
  // Explicit operator/developer builds may opt in at configure time.
  {
    vaultPanel_ = new VaultPanel(rpc_, this);
    tabs->addTab(vaultPanel_, navigationIcon(NavigationGlyph::Shield), "Liquidity Vault");
  }
#endif

  // Pool operator dashboard. This is independent of the disabled custodial
  // Liquidity Vault product. Scrollable because the explainer, live status,
  // and contributor table together exceed a laptop viewport.
  {
    poolPanel_ = new PoolPanel(rpc_, this);
    // Opens the Mining page with the Dinero pool chosen. Nothing starts by
    // itself, and a miner that is running keeps its settings.
    connect(poolPanel_, &PoolPanel::joinRequested, this, [this, tabs] {
      if (!isMining_ && miningSource_ && cmbMiningMode_) {
        miningSource_->setCurrentIndex(1);
        cmbMiningMode_->setCurrentIndex(cmbMiningMode_->findData("sv2_pool"));
      }
      for (int i = 0; i < tabs->count(); ++i)
        if (mainTabName(tabs, i) == QLatin1String("Mining")) tabs->setCurrentIndex(i);
    });
    addNamedMainTab(tabs, makeScrollableTab(poolPanel_), navigationIcon(NavigationGlyph::Pool), tr("Pool"), "Pool");
  }

  // === Shielded Tab (Phase 5 — daemon shielded pool, gated by
  // chainparams.shielded_activation_height). On mainnet/testnet the
  // RPCs return shielded_not_active and the widget surfaces that as a
  // banner; on regtest it is fully functional.
  {
    shieldedWidget_ = new ShieldedWidget(rpc_, this);
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
    {
      // Preview: the new Orchard screens sit beside the current pool, so the
      // main tab bar keeps its width.
      // v8.2.4: Orchard is the shielded pool. The pre-Orchard pool is
      // retired (read-only) after activation; its tab appears only for a
      // wallet that still holds notes there (regtest keeps it as before).
      auto* shieldedTabs = new QTabWidget(this);
      shieldedTabs->setObjectName("shieldedSubTabs");
      orchardWidget_ = new OrchardWidget(rpc_, this);
      connect(orchardWidget_, &OrchardWidget::balanceChanged, this, &MainWindow::onOrchardBalanceChanged);
      shieldedTabs->addTab(makeScrollableTab(orchardWidget_), "Orchard");
      auto* legacyPage = makeScrollableTab(shieldedWidget_);
      const int legacyTab = shieldedTabs->addTab(legacyPage, "Retired pool");
      shieldedTabs->setTabVisible(legacyTab, false);
      shieldedTabs->setCurrentIndex(0);
      shieldedTabs->tabBar()->hide();
      connect(shieldedWidget_, &ShieldedWidget::retiredPoolVisibilityChanged, shieldedTabs,
              [shieldedTabs, legacyPage](bool visible, const QString& label) {
                const int index = shieldedTabs->indexOf(legacyPage);
                if (index < 0) return;
                shieldedTabs->setTabText(index, label);
                if (!visible && shieldedTabs->currentIndex() == index) shieldedTabs->setCurrentIndex(0);
                shieldedTabs->setTabVisible(index, visible);
                shieldedTabs->tabBar()->setVisible(visible);
              });
      addNamedMainTab(tabs, shieldedTabs, navigationIcon(NavigationGlyph::Shield), tr("Shielded"), "Shielded");
    }
#else
    addNamedMainTab(tabs, shieldedWidget_, navigationIcon(NavigationGlyph::Shield), tr("Shielded"), "Shielded");
#endif
  }

  // === ⚡ Lightning Network Tab (Phase 7) ===
  // NOTE: Lightning Network moved to separate lightning-main branch (L2)
  // REMOVED for L1 purity - uncomment on lightning-main branch only
  // {
  //   lightningWidget_ = new dinero::LightningWidget(rpc_, this);
  //   tabs->addTab(lightningWidget_, "⚡ Lightning");
  // }

  // === Bridge Tab (DISABLED - Not ready for production) ===
  // TODO: Re-enable when custodial provider APIs are implemented
  // {
  //   bridgeWidget_ = new BridgeWidget(rpc_, ws_, this);
  //   tabs->addTab(bridgeWidget_, "💱 Bridge");
  // }

  // === Explorer Tab ===
  {
    auto *explorer = new QWidget;
    auto *layout = new QVBoxLayout(explorer);
    layout->setSpacing(12);

    auto styleExplorerTable = [](QTableWidget* table) {
      table->setSelectionBehavior(QTableWidget::SelectRows);
      table->setEditTriggers(QTableWidget::NoEditTriggers);
      table->setAlternatingRowColors(true);
      table->verticalHeader()->setVisible(false);
      table->horizontalHeader()->setStretchLastSection(true);
      table->setStyleSheet(
          "QTableWidget { gridline-color: #343a43; background: #1d2126; "
          "alternate-background-color: #20252b; color: #d8dee7; } "
          "QHeaderView::section { background: #272c33; color: #d8dee7; padding: 5px; "
          "font-weight: bold; border: 1px solid #373d46; }");
    };

    auto makeExplorerStat = [](const QString& label, QLabel** valueOut) {
      auto* box = new QWidget;
      auto* boxLayout = new QVBoxLayout(box);
      boxLayout->setContentsMargins(12, 9, 12, 9);
      boxLayout->setSpacing(2);
      auto* title = new QLabel(label);
      title->setStyleSheet("QLabel { color: #99a4b3; font-size: 11px; }");
      auto* value = new QLabel("-");
      value->setTextInteractionFlags(Qt::TextSelectableByMouse);
      value->setStyleSheet("QLabel { color: #eef3f8; font-size: 15px; font-weight: 700; }");
      boxLayout->addWidget(title);
      boxLayout->addWidget(value);
      box->setStyleSheet("QWidget { background: #242a31; border: 1px solid #353c46; border-radius: 8px; }");
      *valueOut = value;
      return box;
    };

    auto *searchGroup = new QGroupBox(tr("Chain Explorer"));
    auto *searchLayout = new QVBoxLayout(searchGroup);

    auto *searchRow = new QHBoxLayout;
    edtBlockHash_ = new QLineEdit;
    edtBlockHash_->setLayoutDirection(Qt::LeftToRight);
    edtBlockHash_->setPlaceholderText(tr("Search block height, transaction hash, block hash, or din1/tdin1/rdin1 address..."));
    edtBlockHash_->setMinimumHeight(34);
    btnGetBlock_ = new QPushButton(tr("Search"));
    btnGetBlock_->setMinimumHeight(34);

    searchRow->addWidget(edtBlockHash_, 1);
    searchRow->addWidget(btnGetBlock_);
    searchLayout->addLayout(searchRow);

    lblExplorerStatus_ = new QLabel(tr("Search a block, transaction, or address. Latest blocks load from the connected daemon."));
    lblExplorerStatus_->setWordWrap(true);
    lblExplorerStatus_->setStyleSheet(
        "QLabel { color: #aab4c2; background: #20252b; border: 1px solid #333a43; "
        "border-radius: 8px; padding: 8px 10px; }");
    searchLayout->addWidget(lblExplorerStatus_);

    auto *statsGrid = new QGridLayout;
    statsGrid->setHorizontalSpacing(8);
    statsGrid->setVerticalSpacing(8);
    statsGrid->addWidget(makeExplorerStat("Block Height", &lblExplorerHeight_), 0, 0);
    statsGrid->addWidget(makeExplorerStat("Difficulty", &lblExplorerDifficulty_), 0, 1);
    statsGrid->addWidget(makeExplorerStat("Hashrate", &lblExplorerHashrate_), 0, 2);
    statsGrid->addWidget(makeExplorerStat("Money Supply", &lblExplorerSupply_), 0, 3);
    searchLayout->addLayout(statsGrid);

    lblBestBlock_ = new QLabel(tr("Best Block: -"));
    lblBestBlock_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lblBestBlock_->setStyleSheet("QLabel { color: #9da8b6; font-family: monospace; padding-top: 2px; }");
    searchLayout->addWidget(lblBestBlock_);

    layout->addWidget(searchGroup);

    // The live row on Overview shows the same blocks as they arrive.
    tblRecentBlocks_ = new QTableWidget(0, 5);
    tblRecentBlocks_->setHorizontalHeaderLabels({tr("Height"), "Hash", tr("Time"), tr("Txns"), "Nonce"});
    styleExplorerTable(tblRecentBlocks_);
    tblRecentBlocks_->setColumnWidth(0, 85);
    tblRecentBlocks_->setColumnWidth(1, 230);
    tblRecentBlocks_->setColumnWidth(2, 125);
    tblRecentBlocks_->setColumnWidth(3, 60);
    tblRecentBlocks_->setColumnWidth(4, 120);
    // Five rows are visible and the remaining five are scrollable: the detail
    // below stays in view.
    tblRecentBlocks_->verticalHeader()->setDefaultSectionSize(26);
    tblRecentBlocks_->setFixedHeight(26 * 5 + 30);
    tblRecentBlocks_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    tblRecentBlocks_->setAlternatingRowColors(false);
    tblRecentBlocks_->setStyleSheet(
        "QTableWidget { gridline-color: #343a43; background-color: #1d2126; "
        "color: #d8dee7; selection-background-color: #3e4550; "
        "selection-color: #f1f4f7; } "
        "QTableWidget::item { background-color: #1d2126; padding: 4px; } "
        "QTableWidget::item:selected { background-color: #3e4550; color: #f1f4f7; } "
        "QHeaderView::section { background-color: #272c33; color: #d8dee7; "
        "padding: 5px; font-weight: bold; border: 1px solid #373d46; }");
    // Let Hash absorb the width instead of Nonce, which otherwise stretches
    // into a column of mostly empty space.
    tblRecentBlocks_->horizontalHeader()->setStretchLastSection(false);
    tblRecentBlocks_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    tblRecentBlocks_->setToolTip(tr("Double-click a row to open block detail in the explorer."));
    auto* blocksGroup = new QGroupBox(tr("Latest Blocks"));
    auto* blocksLayout = new QVBoxLayout(blocksGroup);
    blocksLayout->addWidget(tblRecentBlocks_);
    layout->addWidget(blocksGroup);

    connect(tblRecentBlocks_, &QTableWidget::cellDoubleClicked, this,
        [this](int row, int) {
          auto *item = tblRecentBlocks_->item(row, 1);
          if (!item) return;
          openBlockInExplorer(item->data(Qt::UserRole).toString());
        });

    auto *detailGroup = new QGroupBox(tr("Explorer Detail"));
    auto *detailLayout = new QVBoxLayout(detailGroup);

    lblExplorerSummary_ = new QLabel;
    lblExplorerSummary_->setWordWrap(true);
    lblExplorerSummary_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lblExplorerSummary_->setStyleSheet(
        "QLabel { color: #d8dee7; background: #232932; border: 1px solid #343c47; "
        "border-radius: 8px; padding: 10px; }");
    lblExplorerSummary_->hide();
    detailLayout->addWidget(lblExplorerSummary_);

    txtBlockData_ = new QTextEdit;
    txtBlockData_->setLayoutDirection(Qt::LeftToRight);
    txtBlockData_->setReadOnly(true);
    txtBlockData_->setMinimumHeight(180);
    txtBlockData_->setStyleSheet(
        "QTextEdit { background: #1d2126; color: #d8dee7; border: 1px solid #343c47; "
        "border-radius: 8px; padding: 10px; font-family: monospace; }");
    txtBlockData_->setHtml("<p style='color:#9da8b6'>Select a latest block or search for a transaction, block, or address.</p>");
    detailLayout->addWidget(txtBlockData_);

    tblExplorerTransactions_ = new QTableWidget(0, 5);
    tblExplorerTransactions_->setHorizontalHeaderLabels({"TXID", tr("Type"), tr("Inputs"), tr("Outputs"), tr("Total Out")});
    styleExplorerTable(tblExplorerTransactions_);
    tblExplorerTransactions_->setColumnWidth(0, 320);
    tblExplorerTransactions_->setColumnWidth(1, 110);
    tblExplorerTransactions_->setColumnWidth(2, 70);
    tblExplorerTransactions_->setColumnWidth(3, 70);
    tblExplorerTransactions_->setColumnWidth(4, 120);
    tblExplorerTransactions_->hide();
    detailLayout->addWidget(tblExplorerTransactions_);

    connect(tblExplorerTransactions_, &QTableWidget::cellDoubleClicked, this,
        [this](int row, int) {
          auto *item = tblExplorerTransactions_->item(row, 0);
          if (!item) return;
          const QString txid = item->data(Qt::UserRole).toString();
          if (txid.isEmpty()) return;
          edtBlockHash_->setText(txid);
          pendingExplorerTxLookup_ = txid;
          pendingExplorerTxFallbackBlockHash_.clear();
          pendingExplorerBlockHash_.clear();
          pendingExplorerTxAliasTried_ = false;
          resetExplorerDetailTables();
          setExplorerStatus(QString("Loading transaction %1...").arg(explorerShortValue(txid)));
          rpc_->call("gettransaction", QJsonArray{txid});
        });

    auto *ioRow = new QHBoxLayout;
    tblExplorerInputs_ = new QTableWidget(0, 3);
    tblExplorerInputs_->setHorizontalHeaderLabels({tr("Input"), tr("Type"), tr("Amount")});
    styleExplorerTable(tblExplorerInputs_);
    tblExplorerInputs_->setColumnWidth(0, 320);
    tblExplorerInputs_->setColumnWidth(1, 120);
    tblExplorerInputs_->setColumnWidth(2, 120);
    tblExplorerInputs_->hide();
    ioRow->addWidget(tblExplorerInputs_);

    tblExplorerOutputs_ = new QTableWidget(0, 4);
    tblExplorerOutputs_->setHorizontalHeaderLabels({tr("Output"), tr("Type"), tr("Address / Script"), tr("Amount")});
    styleExplorerTable(tblExplorerOutputs_);
    tblExplorerOutputs_->setColumnWidth(0, 60);
    tblExplorerOutputs_->setColumnWidth(1, 110);
    tblExplorerOutputs_->setColumnWidth(2, 320);
    tblExplorerOutputs_->setColumnWidth(3, 120);
    tblExplorerOutputs_->hide();
    ioRow->addWidget(tblExplorerOutputs_);
    detailLayout->addLayout(ioRow);

    tblExplorerUTXOs_ = new QTableWidget(0, 5);
    tblExplorerUTXOs_->setHorizontalHeaderLabels({"TXID", tr("Block"), tr("Status"), tr("Amount"), tr("Extra")});
    styleExplorerTable(tblExplorerUTXOs_);
    tblExplorerUTXOs_->setColumnWidth(0, 340);
    tblExplorerUTXOs_->setColumnWidth(1, 90);
    tblExplorerUTXOs_->setColumnWidth(2, 110);
    tblExplorerUTXOs_->setColumnWidth(3, 130);
    tblExplorerUTXOs_->hide();
    detailLayout->addWidget(tblExplorerUTXOs_);

    connect(tblExplorerUTXOs_, &QTableWidget::cellDoubleClicked, this,
        [this](int row, int) {
          auto *item = tblExplorerUTXOs_->item(row, 0);
          if (!item) return;
          const QString txid = item->data(Qt::UserRole).toString();
          if (txid.isEmpty()) return;
          edtBlockHash_->setText(txid);
          pendingExplorerTxLookup_ = txid;
          pendingExplorerTxFallbackBlockHash_.clear();
          pendingExplorerBlockHash_.clear();
          pendingExplorerTxAliasTried_ = false;
          resetExplorerDetailTables();
          setExplorerStatus(QString("Loading transaction %1...").arg(explorerShortValue(txid)));
          rpc_->call("gettransaction", QJsonArray{txid});
        });

    layout->addWidget(detailGroup);

    connect(btnGetBlock_, &QPushButton::clicked, this, &MainWindow::onRefreshBlocks);
    connect(edtBlockHash_, &QLineEdit::returnPressed, this, &MainWindow::onRefreshBlocks);

    // Deliberately NOT added as a tab. The top bar is the scarcest space in
    // this window, and the newest blocks are on Overview.
    // Parented to `this` so it is owned and destroyed with the window.
    explorerWindow_ = makeScrollableTab(explorer);
    explorerWindow_->setParent(this);
    explorerWindow_->setWindowFlags(Qt::Window);
    explorerWindow_->setWindowTitle(tr("Dinero Chain Explorer"));
    explorerWindow_->setWindowIcon(navigationIcon(NavigationGlyph::Explorer));
    explorerWindow_->resize(1100, 820);
    explorerWindow_->hide();
  }
  
  // === Mining Tab ===
  {
    miningTabWidget_ = nullptr;
    miningInfoGroup_ = nullptr;
    miningControlsGroup_ = nullptr;
    lblMiningOutputSection_ = nullptr;

#ifdef HAVE_QT_QUICK
    // QML mining widget (if Qt Quick is available)
    try {
        miningWidget_ = new QQuickWidget;
        miningWidget_->setResizeMode(QQuickWidget::SizeRootObjectToView);
        
        // Set context properties for paths
        QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        if (dataDir.isEmpty()) {
#if defined(Q_OS_MAC)
            dataDir = QDir::homePath() + "/Library/Application Support/Dinero";
#elif defined(Q_OS_WIN)
            dataDir = QDir::homePath() + "/AppData/Roaming/Dinero";
#else
            dataDir = QDir::homePath() + "/.local/share/dinero";
#endif
        }
        
        QString minerPath;
#if defined(Q_OS_MAC)
        minerPath = QCoreApplication::applicationDirPath() + "/../Resources/dinero-miner";
#elif defined(Q_OS_WIN)
        minerPath = QCoreApplication::applicationDirPath() + "/dinero-miner.exe";
#else
        minerPath = QCoreApplication::applicationDirPath() + "/dinero-miner";
#endif
        
        miningWidget_->rootContext()->setContextProperty("DefaultDataDir", dataDir);
        miningWidget_->rootContext()->setContextProperty("DefaultMinerPath", minerPath);
        
        // Load QML
        miningWidget_->setSource(QUrl("qrc:/MinerPane.qml"));
        
        if (miningWidget_->status() == QQuickWidget::Error) {
            qWarning() << "QML Errors:";
            for (const auto& err : miningWidget_->errors()) {
                qWarning() << err.toString();
            }
            // Fall back to message tab
            delete miningWidget_;
            miningWidget_ = nullptr;
            throw std::runtime_error("QML failed to load");
        }
        
        addNamedMainTab(tabs, miningWidget_, navigationIcon(NavigationGlyph::Mining), tr("Mining"), "Mining");
        miningTabWidget_ = miningWidget_;
    } catch (...) {
        // Fallback to simple message if QML fails
        qWarning() << "QML mining tab failed, using fallback";
        auto *mining = new QWidget;
        auto *layout = new QVBoxLayout(mining);
        auto *label = new QLabel(tr(
          "<h2>Mining</h2>"
          "<p><b>Use command-line miner:</b></p>"
          "<p>1. Generate address in Wallet tab</p>"
          "<p>2. Run in terminal:</p>"
          "<pre>./build/dinero-miner --rpc http://127.0.0.1:20998/ \\\n"
          "  --address YOUR_ADDRESS --threads 8</pre>"
        ));
        label->setWordWrap(true);
        label->setTextFormat(Qt::RichText);
        layout->addWidget(label);
        layout->addStretch();
        auto* miningPage = makeScrollableTab(mining);
        addNamedMainTab(tabs, miningPage, navigationIcon(NavigationGlyph::Mining), tr("Mining"), "Mining");
        miningTabWidget_ = miningPage;
    }
#else
    // Widgets-based mining tab
    auto *mining = new QWidget;
    mining->setObjectName("miningContent");
    mining->setStyleSheet("QWidget#miningContent { background: #000000; }");
    auto *layout = new QVBoxLayout(mining);
    layout->setSpacing(6); // Compact spacing

    const int miningControlHeight = 27;
    auto* quickMineGroup = new QFrame;
    quickMineGroup->setObjectName("miningSetup");
    miningControlsGroup_ = quickMineGroup;
    quickMineGroup->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    quickMineGroup->setStyleSheet(
      "QFrame#miningSetup { border: 1px solid #323b45; border-radius: 8px; background: #1b2027; } "
      "QFrame#miningSetup QLabel { background: transparent; color: #b5c3d1; font-size: 12px; } "
      "QTabBar#miningSource { background: transparent; border: none; } "
      "QTabBar#miningSource::tab { background: #12181f; color: #b5c3d1; font-size: 12px; "
      "font-weight: 600; border: 1px solid #394552; padding: 0 16px; height: 25px; } "
      "QTabBar#miningSource::tab:first { border-top-left-radius: 6px; border-bottom-left-radius: 6px; } "
      "QTabBar#miningSource::tab:last { border-top-right-radius: 6px; border-bottom-right-radius: 6px; } "
      "QTabBar#miningSource::tab:hover { background: #293440; } "
      "QTabBar#miningSource::tab:selected { background: #442f20; color: #ffb96e; border-color: #b47c44; } "
      "QTabBar#miningSource::tab:disabled:!selected { color: #788696; }");
    auto* quickMineLayout = new QVBoxLayout(quickMineGroup);
    quickMineLayout->setSpacing(5);
    quickMineLayout->setContentsMargins(9, 6, 9, 6);

    auto* modeRow = new QHBoxLayout;
    modeRow->setSpacing(6);
    quickMineLayout->addLayout(modeRow);
    miningSource_ = new QTabBar;
    miningSource_->setObjectName("miningSource");
    miningSource_->setAccessibleName(tr("Mode:"));
    miningSource_->setDrawBase(false);
    miningSource_->setExpanding(false);
    miningSource_->setUsesScrollButtons(false);
    miningSource_->addTab(tr("Solo"));
    miningSource_->addTab(tr("Pool"));
    miningSource_->setCurrentIndex(0);
    miningSource_->setFixedHeight(miningControlHeight);
    miningSource_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    modeRow->addWidget(miningSource_);

    const auto selector = [](const QString& name) {
      auto* combo = new MiningDropdown<QComboBox>;
      combo->setAccessibleName(name);
      combo->setFixedHeight(miningControlHeight);
      combo->setStyleSheet(miningComboStyle());
      combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
      combo->setMinimumContentsLength(2);
      return combo;
    };
    cmbMiningMode_ = selector(tr("Pool"));
    cmbMiningMode_->addItem(QStringLiteral("Dinero · SV2"), "sv2_pool");
    cmbMiningMode_->addItem(tr("Custom") + " · SV2", "sv2_custom");
    cmbMiningMode_->addItem(QStringLiteral("Stratum V1"), "pool");
    cmbMiningMode_->setItemData(0, sv2PoolEndpointDefault(), Qt::ToolTipRole);
    cmbMiningMode_->setItemData(2, tr("Legacy Stratum V1 uses an unencrypted connection."), Qt::ToolTipRole);
    cmbMiningMode_->addItem(tr("Discovered · SV2"), "sv2_discovered");
    cmbMiningMode_->setItemData(cmbMiningMode_->count() - 1,
        tr("Approve pools under Network → P2P pools and watchtowers."), Qt::ToolTipRole);
    modeRow->addWidget(cmbMiningMode_, 3);
    auto* poolRow = new QHBoxLayout;
    poolRow->setSpacing(7);
    quickMineLayout->addLayout(poolRow);

    lblStratumEndpoint_ = new QLabel(tr("Pool Endpoint:"));
    lblStratumEndpoint_->setVisible(false);
    poolRow->addWidget(lblStratumEndpoint_);

    edtStratumEndpoint_ = new QLineEdit;
    edtStratumEndpoint_->setLayoutDirection(Qt::LeftToRight);
    edtStratumEndpoint_->setPlaceholderText("127.0.0.1:3333");
    edtStratumEndpoint_->setStyleSheet(miningControlFieldStyle());
    edtStratumEndpoint_->setFixedHeight(miningControlHeight);
    edtStratumEndpoint_->setVisible(false);
    const QString savedOrEnvEndpoint = explicitStratumEndpoint();
    if (!savedOrEnvEndpoint.isEmpty()) {
      edtStratumEndpoint_->setText(savedOrEnvEndpoint);
    }
    if (qEnvironmentVariableIsSet("DINERO_STRATUM_ENDPOINT")) {
      edtStratumEndpoint_->setToolTip(tr(
        "Endpoint currently overridden by DINERO_STRATUM_ENDPOINT environment variable."));
    }
    connect(edtStratumEndpoint_, &QLineEdit::editingFinished, this, [this]() {
      if (!edtStratumEndpoint_) {
        return;
      }
      const QString endpoint = edtStratumEndpoint_->text().trimmed();
      if (dinero::qt::pool::validEndpoint(dinero::qt::pool::stratumSocket(endpoint)))
        QSettings().setValue("mining/stratum_endpoint", endpoint);
      updateStratumIdentityLabel();
    });
    poolRow->addWidget(edtStratumEndpoint_, 2);

    btnLocalStratum_ = new QPushButton(tr("Start Local"));
    btnLocalStratum_->setStyleSheet(miningButtonStyle());
    btnLocalStratum_->setFixedSize(104, miningControlHeight);
    btnLocalStratum_->setVisible(false);
    btnLocalStratum_->setToolTip(tr(
      "Start a localhost dinero-stratum server and use it as this pool endpoint."));
    connect(btnLocalStratum_, &QPushButton::clicked,
            this, &MainWindow::onToggleLocalStratumServer);
    poolRow->addWidget(btnLocalStratum_);

    // ── SV2 pool endpoint (separate from V1, own settings keys) ──
    lblSv2Endpoint_ = new QLabel(tr("SV2 Pool:"));
    lblSv2Endpoint_->setVisible(false);
    poolRow->addWidget(lblSv2Endpoint_);

    edtSv2Endpoint_ = new QLineEdit;
    edtSv2Endpoint_->setLayoutDirection(Qt::LeftToRight);
    edtSv2Endpoint_->setPlaceholderText(QStringLiteral("host:port"));
    edtSv2Endpoint_->setStyleSheet(miningControlFieldStyle());
    edtSv2Endpoint_->setFixedHeight(miningControlHeight);
    poolRow->addWidget(edtSv2Endpoint_, 1);
    lblSv2Pubkey_ = new QLabel(tr("SV2 Pubkey:"));
    poolRow->addWidget(lblSv2Pubkey_);
    edtSv2Pubkey_ = new QLineEdit;
    edtSv2Pubkey_->setLayoutDirection(Qt::LeftToRight);
    edtSv2Pubkey_->setPlaceholderText(tr("64 hexadecimal characters"));
    edtSv2Pubkey_->setStyleSheet(miningControlFieldStyle());
    edtSv2Pubkey_->setFixedHeight(miningControlHeight);
    edtSv2Pubkey_->setToolTip(tr("64 hexadecimal characters"));
    poolRow->addWidget(edtSv2Pubkey_, 3);

    // Keep a custom endpoint and pin together. Never mix a custom host with
    // the reference pool's key when the input is incomplete.
    const auto endpoint = sv2PoolEndpoint();
    const auto key = sv2PoolServerPubkey();
    const bool hasCustom = endpoint != sv2PoolEndpointDefault() || key != sv2PoolServerPubkeyDefault();
    if (hasCustom) {
      edtSv2Endpoint_->setText(endpoint);
      if (key != sv2PoolServerPubkeyDefault() || !qEnvironmentVariableIsEmpty("DINERO_SV2_SERVER_PUBKEY")
          || QSettings().contains("mining/sv2_server_pubkey")) edtSv2Pubkey_->setText(key);
      if (!qEnvironmentVariableIsEmpty("DINERO_SV2_POOL") || !qEnvironmentVariableIsEmpty("DINERO_SV2_SERVER_PUBKEY")
          || QSettings().value("mining/sv2_use_custom", true).toBool()) cmbMiningMode_->setCurrentIndex(1);
    }

    if (QSettings().value(ServiceDiscoveryPolicy::usePoolKey(), false).toBool())
      cmbMiningMode_->setCurrentIndex(cmbMiningMode_->findData("sv2_discovered"));

    cmbSv2Backend_ = selector(tr("Miner:"));
    cmbSv2Backend_->addItem("CPU", "cpu");
    connect(cmbSv2Backend_, &QComboBox::currentIndexChanged, this, [this](int) {
      QSettings().setValue("mining/sv2_backend", cmbSv2Backend_->currentData());
      onMinerTypeChanged(cmbMinerType_->currentIndex());
    });
    modeRow->addWidget(cmbSv2Backend_, 2);


    cmbSv2RewardMode_ = selector(tr("Rewards:"));
    cmbSv2RewardMode_->addItem(tr("Pool Shared"), "shared");
    cmbSv2RewardMode_->addItem(tr("Pool Solo"), "solo");
    {
      const QString saved =
        QSettings().value("mining/sv2_reward_mode", "shared").toString();
      const int idx = cmbSv2RewardMode_->findData(saved);
      cmbSv2RewardMode_->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    cmbSv2RewardMode_->setToolTip(tr(
      "Pool Shared = each accepted share contributes to the pool's PPLNS window.\n"
      "Pool Solo = the miner owns the block coinbase, but receives nothing unless it finds a block."));
    cmbSv2RewardMode_->setVisible(false);
    connect(cmbSv2RewardMode_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
      if (!cmbSv2RewardMode_) return;
      QSettings().setValue(
        "mining/sv2_reward_mode",
        cmbSv2RewardMode_->currentData().toString());
    });
    modeRow->addWidget(cmbSv2RewardMode_, 3);

    // Row 1: Solo miner engine, or pool worker binary when Pool mode is selected.
    auto *row0 = new QHBoxLayout;
    row0->setSpacing(6);
    lblMinerType_ = new QLabel(tr("Miner:"));
    modeRow->addWidget(lblMinerType_);
    cmbMinerType_ = selector(tr("Miner:"));
    cmbMinerType_->addItem(tr("Solo CPU"), "internal");
#ifdef Q_OS_WIN
    cmbMinerType_->addItem(tr("Solo GPU (NVIDIA CUDA)"), "internal_gpu");
#endif
#ifdef Q_OS_MAC
    cmbMinerType_->addItem(tr("Solo GPU (Metal)"), "internal_gpu");
#endif
    // "External (RPC Solo Miner)" dropdown option removed 2026-04-20.
    // It launched `dinero-miner` as a subprocess, which is another CPU miner
    // using a different codebase than the in-process CPU miner — so the UI
    // effectively offered two CPU miner entries with different names and
    // no user-visible difference in function. The in-process "CPU Mining
    // (Built-in)" path (via the dinero-solo-miner library) is the modern,
    // maintained path. Existing code paths that check minerType == "external"
    // in handlers below become unreachable after this removal but are left
    // in place — they're dead-code-safe and removing them is a separate
    // cleanup slice. The "external" value cannot be produced from the UI
    // anymore and the setting isn't persisted between launches.
    cmbMinerType_->setCurrentIndex(0); // Default to internal
    cmbMinerType_->setToolTip(tr("Choose the solo mining engine"));
    connect(cmbMinerType_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onMinerTypeChanged);
    modeRow->addWidget(cmbMinerType_, 3);

    lblMinerPath_ = new QLabel(tr("Worker:"));
    lblMinerPath_->setVisible(false);
    row0->addWidget(lblMinerPath_);

    edtMinerPath_ = new QLineEdit;
    edtMinerPath_->setLayoutDirection(Qt::LeftToRight);
    edtMinerPath_->setPlaceholderText(tr("Path to dinero-stratum-worker binary..."));
    edtMinerPath_->setStyleSheet(miningControlFieldStyle());
    edtMinerPath_->setFixedHeight(miningControlHeight);
    edtMinerPath_->setVisible(false); // Hidden by default (solo built-in miner)
    row0->addWidget(edtMinerPath_, 2);

    btnBrowseMiner_ = new QPushButton(tr("Browse..."));
    btnBrowseMiner_->setStyleSheet(miningButtonStyle());
    btnBrowseMiner_->setFixedSize(84, miningControlHeight);
    btnBrowseMiner_->setVisible(false); // Hidden by default
    connect(btnBrowseMiner_, &QPushButton::clicked, this, &MainWindow::onBrowseMinerBinary);
    row0->addWidget(btnBrowseMiner_);
    quickMineLayout->addLayout(row0);

    // Row 1: Address and threads
    auto *row1 = new QHBoxLayout;
    row1->setSpacing(6);
    row1->addWidget(new QLabel(tr("Address:")));
    edtMiningAddress_ = new QLineEdit;
    edtMiningAddress_->setLayoutDirection(Qt::LeftToRight);
    edtMiningAddress_->setPlaceholderText(tr("din1p... (Taproot only)"));
    edtMiningAddress_->setStyleSheet(miningControlFieldStyle());
    edtMiningAddress_->setFixedHeight(miningControlHeight);
    row1->addWidget(edtMiningAddress_, 2);
    lblAddressRewards_ = new QLabel;
    lblAddressRewards_->setObjectName("miningAddressRewards");
    lblAddressRewards_->setTextFormat(Qt::PlainText);
    lblAddressRewards_->setStyleSheet(
        "QLabel { color: #ffc07a; font-size: 12px; font-weight: 600; padding: 0 5px; }");
    lblAddressRewards_->hide();
    row1->addWidget(lblAddressRewards_);
    miningBlockSources_.restore(QSettings().value("mining/blockSources").toByteArray());
    auto* earnings = new QPushButton(tr("Earnings"));
    earnings->setObjectName("miningEarnings");
    auto updateEarningsButton = [this, earnings] {
      const bool hasAddress = !earningsAddress().isEmpty();
      earnings->setEnabled(hasAddress);
      earnings->setToolTip(hasAddress ? tr("My mining rewards") : tr("Mining Address Required"));
    };
    updateEarningsButton();
    connect(edtMiningAddress_, &QLineEdit::textChanged, earnings, updateEarningsButton);
    earnings->setStyleSheet(miningButtonStyle());
    earnings->setFixedHeight(miningControlHeight);
    connect(earnings, &QPushButton::clicked, this, &MainWindow::showMiningEarnings);
    connect(edtMiningAddress_, &QLineEdit::textChanged, this, &MainWindow::refreshMiningEarnings);
    row1->addWidget(earnings);
    btnUseWalletAddr_ = new QPushButton(tr("Use Wallet"));
    btnUseWalletAddr_->setStyleSheet(miningButtonStyle());
    btnUseWalletAddr_->setFixedSize(100, miningControlHeight);
    btnUseWalletAddr_->setToolTip(tr("Use your wallet's first Taproot receive address (requires unlock)"));
    connect(btnUseWalletAddr_, &QPushButton::clicked, this, &MainWindow::onSetMiningAddress);
    row1->addWidget(btnUseWalletAddr_);
    btnWorkerOptions_ = new QPushButton(tr("Worker:").remove(':'));
    btnWorkerOptions_->setToolTip(tr("Worker path"));
    btnWorkerOptions_->setStyleSheet(miningButtonStyle());
    btnWorkerOptions_->setCheckable(true);
    btnWorkerOptions_->setFixedHeight(miningControlHeight);
    row1->addWidget(btnWorkerOptions_);
    connect(btnWorkerOptions_, &QPushButton::toggled, this, [this](bool show) {
      lblMinerPath_->setVisible(show);
      edtMinerPath_->setVisible(show);
      btnBrowseMiner_->setVisible(show);
    });
    lblThreads_ = new QLabel(tr("Threads:"));
    modeRow->addWidget(lblThreads_);
    auto* threadsEdit = new ScoreboardNumberEdit(QString::number(kDefaultMiningThreads));
    edtMiningThreads_ = threadsEdit;
    edtMiningThreads_->setObjectName("miningThreads");
    threadsEdit->setControlStyleSheet(miningControlFieldStyle());
    edtMiningThreads_->setAlignment(Qt::AlignCenter);
    edtMiningThreads_->setFixedSize(50, miningControlHeight);
    modeRow->addWidget(edtMiningThreads_);
    quickMineLayout->addLayout(row1);

    lblStratumIdentity_ = new QLabel;
    lblStratumIdentity_->setStyleSheet("QLabel { font-size: 10px; color: #6e7781; }");
    lblStratumIdentity_->setWordWrap(true);
    lblStratumIdentity_->setTextFormat(Qt::PlainText);
    lblStratumIdentity_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lblStratumIdentity_->setVisible(false);
    quickMineLayout->addWidget(lblStratumIdentity_);

    connect(edtMiningAddress_, &QLineEdit::textChanged, this, [this](const QString&) {
      updateStratumIdentityLabel();
    });
    soloStats_ = new QWidget;
    soloStats_->setObjectName("soloStats");
    soloStats_->setStyleSheet("QWidget#soloStats { background: transparent; }");
    auto* row2 = new QHBoxLayout(soloStats_);
    row2->setContentsMargins(0, 0, 0, 0);
    row2->setSpacing(5);
    // v0.14.0.4: Single toggle button for Start/Stop mining
    btnStartMining_ = new QPushButton(tr("Start Mining"));
    btnStartMining_->setObjectName("miningStart");
    btnStartMining_->setStyleSheet(miningButtonStyle());
    // CRITICAL: Start disabled - will be enabled when daemon connects
    btnStartMining_->setEnabled(false);
    btnStartMining_->setToolTip(tr("Start daemon first to enable mining"));
    btnStartMining_->setFixedHeight(miningControlHeight);
    btnStartMining_->setMinimumWidth(110);
    // v0.14.0.4: Toggle button handler - toggles between start and stop
    connect(btnStartMining_, &QPushButton::clicked, this, &MainWindow::onToggleMining);
    modeRow->addWidget(btnStartMining_);
    // Legacy stop button - hidden but kept for internal use
    btnStopMining_ = new QPushButton(tr("Stop"));
    btnStopMining_->setVisible(false);  // Hidden - we use toggle button instead

    lblMiningStatus_ = new QLabel(miningStatusInactiveText());
    lblMiningStatus_->setObjectName("miningStatusLine");
    QFont miningStatusFont = lblMiningStatus_->font();
    if (miningStatusFont.pointSizeF() > 0) {
      miningStatusFont.setPointSizeF(miningStatusFont.pointSizeF() * 0.9);
    } else if (miningStatusFont.pixelSize() > 0) {
      miningStatusFont.setPixelSize(qMax(1, qRound(miningStatusFont.pixelSize() * 0.9)));
    }
    lblMiningStatus_->setFont(miningStatusFont);
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
    lblMiningStatus_->setFixedHeight(miningControlHeight);
    lblMiningStatus_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    lblMiningStatus_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    row2->addWidget(lblMiningStatus_, 1);

    connect(miningSource_, &QTabBar::currentChanged, this, &MainWindow::onMiningModeChanged);
    connect(cmbMiningMode_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onMiningModeChanged);

    // Tiny stats
    auto* blocksScoreboard = new MiningScoreboardLabel("0");
    blocksScoreboard->setFitToWidth(true);
    lblBlocksFound_ = blocksScoreboard;
    lblBlocksFound_->setStyleSheet(miningStatStyle("#bec8d0", true));
    lblBlocksCaption_ = new QLabel(tr("Blocks:"));
    lblBlocksCaption_->setStyleSheet(miningStatStyle());
    row2->addWidget(lblBlocksCaption_);
    row2->addWidget(lblBlocksFound_);

    auto* lblHeightCaption = new QLabel(tr("Height:"));
    lblHeightCaption->setStyleSheet(miningStatStyle());
    row2->addSpacing(5);
    row2->addWidget(lblHeightCaption);
    auto* heightScoreboard = new MiningScoreboardLabel("-");
    heightScoreboard->setFitToWidth(true);
    lblMiningHeight_ = heightScoreboard;
    lblMiningHeight_->setStyleSheet(miningStatStyle("#bec8d0", true));
    row2->addWidget(lblMiningHeight_);

    auto* lblTargetBitsCaption = new QLabel(tr("Target:"));
    lblTargetBitsCaption->setStyleSheet(miningStatStyle());
    lblTargetBitsCaption->setToolTip(tr(
      "Compact proof-of-work target (nBits); this can stay at the network's easiest allowed target."));
    row2->addSpacing(5);
    row2->addWidget(lblTargetBitsCaption);
    constexpr qreal kTargetMiningStatScale = 0.7;
    constexpr qreal kSecondaryMiningStatScale = 0.75;
    auto* targetScoreboard = new MiningScoreboardLabel("-");
    targetScoreboard->setGlyphScale(kTargetMiningStatScale);
    targetScoreboard->setFitToWidth(true);
    lblMiningDifficulty_ = targetScoreboard;
    lblMiningDifficulty_->setStyleSheet(miningStatStyle("#bec8d0", true));
    row2->addWidget(lblMiningDifficulty_);
    
    auto* hashRateScoreboard = new MiningScoreboardLabel("0.00");
    hashRateScoreboard->setGlyphScale(kSecondaryMiningStatScale);
    hashRateScoreboard->setFitToWidth(true);
    lblCurrentHash_ = hashRateScoreboard;
    lblCurrentHash_->setStyleSheet(miningStatStyle("#bec8d0", true));
    auto* lblHashrateCaption = new QLabel(tr("MH/s:"));
    lblHashrateCaption->setStyleSheet(miningStatStyle());
    row2->addSpacing(5);
    row2->addWidget(lblHashrateCaption);
    row2->addWidget(lblCurrentHash_);
    
    auto* runtimeScoreboard = new MiningScoreboardLabel("-");
    runtimeScoreboard->setGlyphScale(kSecondaryMiningStatScale);
    runtimeScoreboard->setFitToWidth(true);
    lblMiningUptime_ = runtimeScoreboard;
    lblMiningUptime_->setStyleSheet(miningStatStyle("#bec8d0", true));
    lblMiningUptimeCaption_ = new QLabel(tr("Run:"));
    lblMiningUptimeCaption_->setStyleSheet(miningStatStyle());
    row2->addSpacing(5);
    row2->addWidget(lblMiningUptimeCaption_);
    row2->addWidget(lblMiningUptime_);

    btnMiningSessionFinds_ = new SessionFindsButton;
    btnMiningSessionFinds_->setToolTip(tr("Blocks found this mining session"));
    btnMiningSessionFinds_->setAccessibleName(tr("Session"));
    btnMiningSessionFinds_->setStyleSheet(miningButtonStyle());
    btnMiningSessionFinds_->setFixedHeight(miningControlHeight);
    btnMiningSessionFinds_->setMinimumWidth(110);
    auto* sessionContents = new QHBoxLayout(btnMiningSessionFinds_);
    sessionContents->setContentsMargins(9, 0, 9, 0);
    sessionContents->setSpacing(3);
    const QString sessionTextStyle = QStringLiteral(
        "QLabel { font-size: 12px; font-weight: 600; color: #c2cbd2; "
        "background: transparent; } QLabel:disabled { color: #747e86; }");
    auto* sessionCaption = new QLabel(tr("Session"), btnMiningSessionFinds_);
    sessionCaption->setStyleSheet(sessionTextStyle);
    sessionCaption->setAttribute(Qt::WA_TransparentForMouseEvents);
    sessionContents->addWidget(sessionCaption);
    miningSessionCountGroup_ = new QWidget(btnMiningSessionFinds_);
    miningSessionCountGroup_->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* countContents = new QHBoxLayout(miningSessionCountGroup_);
    countContents->setContentsMargins(0, 0, 0, 0);
    countContents->setSpacing(0);
    auto* openParen = new QLabel("(", miningSessionCountGroup_);
    openParen->setStyleSheet(sessionTextStyle);
    countContents->addWidget(openParen);
    auto* sessionCount = new MiningScoreboardLabel("0", miningSessionCountGroup_);
    sessionCount->setGlyphScale(kSecondaryMiningStatScale);
    sessionCount->setFitToWidth(true);
    sessionCount->setStyleSheet(sessionTextStyle);
    lblMiningSessionCount_ = sessionCount;
    countContents->addWidget(sessionCount);
    auto* closeParen = new QLabel(")", miningSessionCountGroup_);
    closeParen->setStyleSheet(sessionTextStyle);
    countContents->addWidget(closeParen);
    miningSessionCountGroup_->hide();
    sessionContents->addWidget(miningSessionCountGroup_);
    btnMiningSessionFinds_->setEnabled(false);
    connect(btnMiningSessionFinds_, &QPushButton::clicked, this, [this]() {
      if (miningSessionFinds_.isEmpty()) return;

      auto* dialog = new QDialog(this);
      dialog->setAttribute(Qt::WA_DeleteOnClose);
      dialog->setWindowTitle(tr("Blocks Found This Session"));
      auto* dialogLayout = new QVBoxLayout(dialog);
      auto* table = new QTableWidget(miningSessionFinds_.size(), 6, dialog);
      table->setHorizontalHeaderLabels(
        {tr("Height"), "Hash", "Merkle Root", "Utreexo Root", "Nonce", tr("Target Bits")});
      table->setEditTriggers(QAbstractItemView::NoEditTriggers);
      table->setSelectionBehavior(QAbstractItemView::SelectRows);
      table->setWordWrap(false);
      table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
      table->verticalHeader()->setVisible(false);
      table->verticalHeader()->setDefaultSectionSize(28);
      table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
      for (int row = 0; row < miningSessionFinds_.size(); ++row) {
        const auto& found = miningSessionFinds_.at(row);
        const QStringList values = {
          QString::number(found.height), found.hash, found.merkleRoot,
          found.utreexoRoot,
          QString("0x%1").arg(found.nonce, 8, 16, QChar('0')),
          QString("0x%1").arg(found.difficultyBits, 8, 16, QChar('0'))};
        for (int column = 0; column < values.size(); ++column) {
          auto* item = new QTableWidgetItem(values.at(column));
          item->setTextAlignment(Qt::AlignVCenter | Qt::AlignLeft);
          table->setItem(row, column, item);
        }
      }
      dialogLayout->addWidget(table);
      auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
      connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
      dialogLayout->addWidget(buttons);
      const QRect available = screen() ? screen()->availableGeometry() : QRect(0, 0, 1440, 900);
      dialog->resize(qMin(1500, available.width() - 80),
                     qMin(300, 150 + 28 * qMin(5, miningSessionFinds_.size())));
      dialog->show();
    });
    row2->addWidget(btnMiningSessionFinds_);
    
    lblTotalHashes_ = new QLabel("0");
    lblTotalHashes_->setStyleSheet("QLabel { font-size: 10px; }");
    lblHashrate_ = new QLabel("-");
    lblHashrate_->setStyleSheet("QLabel { font-size: 10px; }");

    quickMineLayout->addWidget(soloStats_);
    // Mining readiness is surfaced only when it is actionable. The previous
    // permanent placeholder contradicted a visibly running embedded miner.
    lblMiningReadiness_ = nullptr;
    layout->addWidget(quickMineGroup);

    // Keep share telemetry visible above the log even in detached full screen.
    lblPoolReadout_ = new QLabel;
    lblPoolReadout_->setObjectName("poolReadout");
    lblPoolReadout_->setTextFormat(Qt::PlainText);
    lblPoolReadout_->setStyleSheet(
      "QLabel { color: #c4e8da; background: #142522; padding: 5px 10px; "
      "border: 1px solid #2a4840; border-radius: 6px; font-size: 12px; font-weight: 600; }");
    lblPoolReadout_->setWordWrap(true);
    lblPoolReadout_->hide();
    layout->addWidget(lblPoolReadout_);

    poolNotice_ = new QFrame;
    poolNotice_->setObjectName("poolNotice");
    poolNotice_->setStyleSheet(
      "QFrame#poolNotice { background: #32271d; border: 1px solid #694928; border-radius: 7px; } "
      "QFrame#poolNotice QLabel { background: transparent; color: #ffd29e; font-size: 12px; }");
    auto* noticeRow = new QHBoxLayout(poolNotice_);
    noticeRow->setContentsMargins(10, 4, 6, 4);
    lblPoolNotice_ = new QLabel;
    lblPoolNotice_->setWordWrap(true);
    noticeRow->addWidget(lblPoolNotice_, 1);
    auto* solo = new QPushButton(tr("Select Solo CPU"));
    solo->setObjectName("selectSoloCpu");
    solo->setToolTip(tr("Stop retrying and select Solo CPU without starting it."));
    solo->setStyleSheet(miningButtonStyle());
    solo->setFixedHeight(miningControlHeight);
    noticeRow->addWidget(solo);
    connect(solo, &QPushButton::clicked, this, [this] {
      if (isMining_ && isPoolProcessMinerType(activeMinerType_)) stopExternalMiner();
      if (isMining_) return;
      if (desktop_ && miningControlsGroup_->isHidden()) desktop_->exitMiningFullscreen();
      miningSource_->setCurrentIndex(0);
      cmbMinerType_->setCurrentIndex(cmbMinerType_->findData("internal"));
      edtMiningThreads_->setText(QString::number(kDefaultMiningThreads));
      btnStartMining_->setFocus();
    });
    poolNotice_->hide();
    layout->addWidget(poolNotice_);
    onMiningModeChanged(0);
    
    // Mining output (label intentionally removed for cleaner layout)
    
    txtMiningOutput_ = new QTextEdit;
    txtMiningOutput_->setLayoutDirection(Qt::LeftToRight);
    txtMiningOutput_->setObjectName("miningOutput");
    txtMiningOutput_->setReadOnly(true);
    txtMiningOutput_->setMinimumHeight(250); // Ensure minimum decent size
    txtMiningOutput_->setLineWrapMode(QTextEdit::NoWrap);
    const QString miningFontFamily = miningConsoleFontFamily();
    txtMiningOutput_->setStyleSheet(QString(
      "QTextEdit { color: %2; font-family: \"%1\", \"SF Mono\", Menlo, monospace; "
      "font-size: 10px; background-color: %3; }")
      .arg(miningFontFamily,
           QString::fromLatin1(kMiningOutputTextColor),
           QString::fromLatin1(kMiningOutputIdleBackground)));
    txtMiningOutput_->setFont(miningConsoleFont(10, QFont::Medium));
    txtMiningOutput_->setTextColor(QColor(kMiningOutputTextColor));

    QPalette miningOutputPalette = txtMiningOutput_->palette();
    miningOutputPalette.setColor(QPalette::Base, QColor(kMiningOutputIdleBackground));
    miningOutputPalette.setColor(QPalette::Window, QColor(kMiningOutputIdleBackground));
    miningOutputPalette.setColor(QPalette::Text, QColor(kMiningOutputTextColor));
    txtMiningOutput_->setPalette(miningOutputPalette);

    QWidget* miningOutputViewport = txtMiningOutput_->viewport();
    miningOutputViewport->setPalette(miningOutputPalette);
    txtMiningOutput_->viewport()->setAutoFillBackground(true);
    txtMiningOutput_->viewport()->setBackgroundRole(QPalette::Base);
    txtMiningOutput_->setPlaceholderText(tr("Mining output will appear here when you start mining..."));
    // QTextEdit's styled document paints above its viewport palette on macOS.
    // Keep a dedicated transparent paint layer for the live Hash Engine so
    // candidate rows remain visible without replacing the preserved log.
    miningHashOverlay_ = new QLabel(txtMiningOutput_->viewport());
    miningHashOverlay_->setAttribute(Qt::WA_TransparentForMouseEvents);
    miningHashOverlay_->setStyleSheet("background: transparent;");
    miningHashOverlay_->hide();

    // Keep the controls at the right of the document's first line. As children
    // of the edit, they can stay above the live hash overlay in its viewport.
    const struct { const char* name; QString label; quint32 rgb; } hashChoices[] = {
      {"miningHashColorGreen", tr("Green mining hashes"), 0x00ff00},
      {"miningHashColorBlue", tr("Blue mining hashes"), 0x489cff},
      {"miningHashColorWhite", tr("White mining hashes"), 0xffffff},
      {"miningHashColorRed", tr("Red mining hashes"), 0xff5050},
    };
    auto* hashColorGroup = new QButtonGroup(txtMiningOutput_);
    hashColorGroup->setExclusive(true);
    QVector<QPushButton*> hashColorButtons;
    for (const auto& choice : hashChoices) {
      auto* swatch = new QPushButton(txtMiningOutput_);
      swatch->setObjectName(QString::fromLatin1(choice.name));
      swatch->setToolTip(choice.label);
      swatch->setAccessibleName(swatch->toolTip());
      swatch->setFixedSize(12, 20);
      // The 10x10 visible square has just 2px between adjacent choices.
      swatch->setIconSize(QSize(12, 12));
      swatch->setCheckable(true);
      swatch->setFlat(true);
      swatch->setFocusPolicy(Qt::NoFocus);
      swatch->setCursor(Qt::PointingHandCursor);
      const auto square = [rgb = choice.rgb](const QColor& border) {
        QPixmap pixmap(24, 24);
        pixmap.setDevicePixelRatio(2);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.fillRect(QRectF(1, 1, 10, 10), QColor::fromRgb(rgb));
        painter.setPen(QPen(border, 1));
        painter.drawRect(QRectF(1.5, 1.5, 9, 9));
        return pixmap;
      };
      QIcon icon;
      icon.addPixmap(square(QColor("#5d6871")), QIcon::Normal, QIcon::Off);
      icon.addPixmap(square(QColor("#e1e8ed")), QIcon::Normal, QIcon::On);
      swatch->setIcon(icon);
      swatch->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; padding: 0; } "
        "QPushButton:hover { background: #10161a; }"));
      hashColorGroup->addButton(swatch);
      hashColorButtons.append(swatch);
      connect(swatch, &QPushButton::clicked, this, [this, rgb = choice.rgb]() {
        miningHashColorRgb_ = rgb;
        updateMiningOutputCinematicFrame();
      });
    }
    hashColorButtons.first()->setChecked(true);

    // Text size controls stay in the top-right corner of the same first line.
    const QString zoomStyle = QStringLiteral(
      "QPushButton { background: transparent; color: #bec8d0; border: none; "
      "padding: 0; font-weight: 700; } "
      "QPushButton:hover { color: #d4dce2; } "
      "QPushButton:pressed { color: #f0bf68; } "
      "QPushButton:disabled { color: #59616b; }");
    btnMiningZoomOut_ = new QPushButton(QString::fromUtf8("\xE2\x88\x92"), txtMiningOutput_);
    btnMiningZoomOut_->setObjectName("miningZoomOut");
    btnMiningZoomOut_->setToolTip(tr("Smaller text (%1)").arg(
        QKeySequence(QKeySequence::ZoomOut).toString(QKeySequence::NativeText)));
    btnMiningZoomIn_ = new QPushButton("+", txtMiningOutput_);
    btnMiningZoomIn_->setObjectName("miningZoomIn");
    btnMiningZoomIn_->setToolTip(tr("Larger text (%1)").arg(
        QKeySequence(QKeySequence::ZoomIn).toString(QKeySequence::NativeText)));
    for (QPushButton* zoom : {btnMiningZoomOut_, btnMiningZoomIn_}) {
      zoom->setFixedSize(22, 20);
      zoom->setFlat(true);
      zoom->setFocusPolicy(Qt::NoFocus);
      zoom->setCursor(Qt::PointingHandCursor);
      zoom->setStyleSheet(zoomStyle);
    }
    connect(btnMiningZoomOut_, &QPushButton::clicked, this,
            [this]() { applyMiningOutputFontSize(miningOutputFontPx_ - 1); });
    connect(btnMiningZoomIn_, &QPushButton::clicked, this,
            [this]() { applyMiningOutputFontSize(miningOutputFontPx_ + 1); });
    // Keeps the buttons in the corner on resize and handles Cmd -, Cmd + and
    // Cmd = while the mining output has focus (Ctrl on other platforms).
    class MiningOutputControlsFilter : public QObject {
    public:
      MiningOutputControlsFilter(QTextEdit* out, QVector<QPushButton*> swatches,
                                 QPushButton* minus, QPushButton* plus,
                                 std::function<void(int)> step)
          : QObject(out), out_(out), swatches_(std::move(swatches)),
            minus_(minus), plus_(plus), step_(std::move(step)) {
        out->installEventFilter(this);
        out->viewport()->installEventFilter(this);
        place();
      }
      bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::Resize || event->type() == QEvent::Show) {
          // QTextEdit resizes its viewport after its own resize event. Place
          // again when that viewport changes, and once layout settles.
          if (watched == out_->viewport()) place();
          else QTimer::singleShot(0, this, [this] { place(); });
        } else if (event->type() == QEvent::KeyPress) {
          auto* key = static_cast<QKeyEvent*>(event);
          if (key->modifiers() & Qt::ControlModifier) {
            if (key->key() == Qt::Key_Plus || key->key() == Qt::Key_Equal) { step_(+1); return true; }
            if (key->key() == Qt::Key_Minus) { step_(-1); return true; }
          }
        }
        return false;
      }
    private:
      void place() {
        const QRect area = out_->viewport()->geometry();
        const int y = 5;
        plus_->move(area.right() - plus_->width() - 6, y);
        minus_->move(plus_->x() - minus_->width() - 4, y);
        // Place the compact color choices beside the zoom controls, with
        // green through red reading left to right.
        int x = minus_->x() - 6;
        for (int i = swatches_.size() - 1; i >= 0; --i) {
          QPushButton* swatch = swatches_.at(i);
          x -= swatch->width();
          swatch->move(x, y);
          swatch->raise();
        }
        minus_->raise();
        plus_->raise();
      }
      QTextEdit* out_;
      QVector<QPushButton*> swatches_;
      QPushButton* minus_;
      QPushButton* plus_;
      std::function<void(int)> step_;
    };
    new MiningOutputControlsFilter(txtMiningOutput_, std::move(hashColorButtons),
                                   btnMiningZoomOut_, btnMiningZoomIn_,
                                   [this](int delta) { applyMiningOutputFontSize(miningOutputFontPx_ + delta); });
    applyMiningOutputFontSize(QSettings().value("mining/outputFontPx", 10).toInt());
    layout->addWidget(txtMiningOutput_, 10); // HUGE stretch factor = takes all remaining space!
    setMiningOutputCinematicEnabled(false);
    
    auto* miningPage = makeScrollableTab(mining);
    miningPage->setObjectName("miningScrollArea");
    miningPage->setStyleSheet("QScrollArea#miningScrollArea { background: #000000; border: none; }");
    QPalette miningPagePalette = miningPage->palette();
    miningPagePalette.setColor(QPalette::Window, QColor("#000000"));
    miningPagePalette.setColor(QPalette::Base, QColor("#000000"));
    miningPage->setPalette(miningPagePalette);
    miningPage->viewport()->setPalette(miningPagePalette);
    miningPage->viewport()->setAutoFillBackground(true);
    addNamedMainTab(tabs, miningPage, navigationIcon(NavigationGlyph::Mining), tr("Mining"), "Mining");
    miningTabWidget_ = miningPage;

    // Create embedded miner controller (in-process via dinero-solo-miner library)
    minerCtrl_ = new MinerController(this);

    // Wire MinerController signals to existing Widgets UI
    connect(minerCtrl_, &MinerController::statsChanged, this, [this]() {
        // Keep mining_stats_.current_hashrate fresh so the Cmd+K dashboard's
        // currentHashrate() accessor returns live data (the internal-miner
        // path doesn't go through the stdout-regex updater that other miner
        // types use to write this field).
        if (minerCtrl_) {
            mining_stats_.current_hashrate = minerCtrl_->hashrate();
        }
        if (lblCurrentHash_) {
            double hr = minerCtrl_->hashrate();
            lblCurrentHash_->setText(QString::number(hr / 1e6, 'f', 2));
        }
        if (lblBlocksFound_) {
            mining_stats_.blocks_found = minerCtrl_->accepted();
            lblBlocksFound_->setText(QString::number(mining_stats_.blocks_found));
        }
        if (lblHashrate_ && minerCtrl_->currentHeight() > 0) {
            lblHashrate_->setText(QString("Height: %1").arg(minerCtrl_->currentHeight()));
        }
        if (lblMiningHeight_ && minerCtrl_->currentHeight() > 0) {
            lblMiningHeight_->setText(QString::number(minerCtrl_->currentHeight()));
        }
        if (lblMiningDifficulty_ && minerCtrl_->currentDifficultyBits() != 0) {
            lblMiningDifficulty_->setText(
              dinero::qt::compactDifficultyText(minerCtrl_->currentDifficultyBits()));
        }
        setOverviewLocalHashrate(minerCtrl_->hashrate(), "Embedded CPU miner hashrate");
        updateMiningRuntimeLabel();
    });

    connect(minerCtrl_, &MinerController::logLine, this, [this](const QString& line) {
        // The embedded GPU startup state is already part of the persistent
        // one-line session header. Do not spend a second console row saying
        // the same thing again.
        if (line.startsWith(QStringLiteral("GPU miner started successfully"))) {
            return;
        }
        const bool transientError = dinero::qt::isTransientMiningError(line);
        if (desktop_ && miningCinema_ && !miningCinema_->isHidden() &&
            (transientError || line.contains("Error:", Qt::CaseInsensitive))) {
            desktop_->miningAlert();
        }
        const QString displayLine = dinero::qt::miningOutputDisplayText(line);
        if (txtMiningOutput_) {
            // Keep a recurring recoverable template failure to one compact
            // status line. The miner continues retrying and the Hash Engine
            // remains live; internal exception chains belong in daemon logs.
            if (transientError) {
                removeMiningOutputLine(txtMiningOutput_, displayLine);
            }
            appendMiningOutputLine(txtMiningOutput_, displayLine);
            QTextCursor c = txtMiningOutput_->textCursor();
            c.movePosition(QTextCursor::End);
            txtMiningOutput_->setTextCursor(c);
        }
        if (transientError) {
            const quint64 generation =
              transientMiningErrorGenerations_.value(displayLine, 0) + 1;
            transientMiningErrorGenerations_.insert(displayLine, generation);
            QTimer::singleShot(dinero::qt::kTransientMiningErrorMs, this,
              [this, displayLine, generation]() {
                if (transientMiningErrorGenerations_.value(displayLine) != generation) {
                  return;
                }
                transientMiningErrorGenerations_.remove(displayLine);
                removeMiningOutputLine(txtMiningOutput_, displayLine);
              });
        }
    });

    connect(minerCtrl_, &MinerController::blockFound, this, [this](const QString& /*hash*/, int /*height*/) {
        // Only statsChanged publishes the accepted count. A discovery
        // arrives before the node has replied to the submission.
        // Refresh balance after block found
        QTimer::singleShot(1000, this, [this]() { requestWalletBalance(); });
    });

    connect(minerCtrl_, &MinerController::templateChanged, this,
            [this](int height, quint32 difficultyBits) {
      miningFoundPendingTemplate_ = false;
      if (!miningSessionHeader_.isEmpty()) {
        replaceMiningOutputFirstLine(txtMiningOutput_, miningSessionHeader_);
      }
      // A fresh template is authoritative evidence that the miner recovered.
      // Remove prior recoverable rejection/template errors from the live view;
      // their full diagnostics remain available in the daemon log.
      const auto recoveredErrors = transientMiningErrorGenerations_.keys();
      transientMiningErrorGenerations_.clear();
      for (const QString& displayLine : recoveredErrors) {
        removeMiningOutputLine(txtMiningOutput_, displayLine);
      }
      if (lblMiningHeight_) lblMiningHeight_->setText(QString::number(height));
      if (lblMiningDifficulty_) {
        lblMiningDifficulty_->setText(dinero::qt::compactDifficultyText(difficultyBits));
      }
    });

    connect(minerCtrl_, &MinerController::blockFoundDetailed, this,
            [this](const QString& hash, int height, quint32 nonce,
                   const QString& prevHash,
                   const QString& merkleRoot, const QString& utreexoRoot,
                   quint32 version, quint64 timestamp,
                   quint32 difficultyBits) {
      rememberMiningBlock(height, hash, RewardOrigin::Solo);
      miningSessionFinds_.append(
        {height, hash, merkleRoot, utreexoRoot, nonce, difficultyBits});
      showMiningCandidate(height);
      if (!miningSessionHeader_.isEmpty()) {
        replaceMiningOutputFirstLine(
          txtMiningOutput_,
          miningSessionHeader_ +
            QStringLiteral(" · Block found — confirming and loading next template…"));
      }
      if (btnMiningSessionFinds_) {
        btnMiningSessionFinds_->setEnabled(true);
        const QString count = QString::number(miningSessionFinds_.size());
        lblMiningSessionCount_->setText(count);
        miningSessionCountGroup_->show();
        btnMiningSessionFinds_->updateGeometry();
        btnMiningSessionFinds_->setAccessibleName(tr("Session (%1)").arg(count));
      }
      miningFoundPendingTemplate_ = true;
      // The live hash field is only for the visible mining session. Keeping
      // offscreen find rows made a return to this tab show hours of old hits
      // as if they were live; the Session button preserves their history.
      if (!miningOutputVisible() || miningLogOnly_ || DesktopStyle::reducedMotion()) return;
      const QString liveRecord = QString(
        "nonce=0x%1 hash=%2 prev=%3 merkle=%4 utreexo=%5 version=0x%6 "
        "time=%7 bits=0x%8 reserved=000000000000000000000000 height=%9")
          .arg(nonce, 8, 16, QChar('0'))
          .arg(hash, prevHash, merkleRoot, utreexoRoot)
          .arg(version, 8, 16, QChar('0'))
          .arg(timestamp)
          .arg(difficultyBits, 8, 16, QChar('0'))
          .arg(height);
      MiningHashSample foundSample;
      foundSample.nonce = nonce;
      foundSample.hash = hash;
      foundSample.headerFields = liveRecord;
      foundSample.renderedLine.setText(liveRecord);
      foundSample.renderedLine.setPerformanceHint(QStaticText::AggressiveCaching);
      for (auto& sample : miningHashSamples_) sample.blockFound = false;
      foundSample.blockFound = true;
      foundSample.highlightUntilMs = QDateTime::currentMSecsSinceEpoch() +
                                     dinero::qt::kBlockFoundHighlightMs;
      miningHashSamples_.append(std::move(foundSample));
      updateMiningOutputCinematicFrame();
    });

    // Forward embedded miner state into the daemon's relay auto-mode so
    // p2p.relay=auto advertises NODE_RELAY while we're mining. The daemon
    // handler is idempotent and p2p.relay=0/1 overrides still win.
    connect(minerCtrl_, &MinerController::miningRelayStateRequested, this, [this](bool active) {
        if (rpc_) {
            rpc_->call(QStringLiteral("mining.setrelayactive"), QJsonArray{active});
        }
    });

    connect(minerCtrl_, &MinerController::runningChanged, this, [this]() {
        isMining_ = minerCtrl_->running();
        miningFoundPendingTemplate_ = false;
        if (isMining_) {
            miningSessionFinds_.clear();
            miningHashSamples_.clear();
            if (btnMiningSessionFinds_) {
                miningSessionCountGroup_->hide();
                lblMiningSessionCount_->setText("0");
                btnMiningSessionFinds_->setAccessibleName(tr("Session"));
                btnMiningSessionFinds_->setEnabled(false);
            }
            if (mining_stats_.mining_started <= 0) {
                mining_stats_.mining_started = QDateTime::currentMSecsSinceEpoch();
            }
            updateMiningRuntimeLabel();
            if (btnStartMining_) {
                btnStartMining_->setText(tr("Stop Mining"));
                btnStartMining_->setStyleSheet(miningButtonStyle());
                btnStartMining_->setToolTip(tr("Click to stop mining"));
            }
            if (lblMiningStatus_) {
                lblMiningStatus_->setText(miningStatusActiveText());
                lblMiningStatus_->setStyleSheet(miningStatusStyle());
            }
            updateOverviewHardwareTelemetry();
        } else {
            if (btnStartMining_) {
                btnStartMining_->setText(tr("Start Mining"));
                btnStartMining_->setStyleSheet(miningButtonStyle());
                btnStartMining_->setToolTip(tr("Click to start mining"));
            }
            if (lblMiningStatus_) {
                lblMiningStatus_->setText(miningStatusInactiveText());
                lblMiningStatus_->setStyleSheet(miningStatusStyle());
            }
            miningSessionHeader_ = QString("Embedded solo miner · %1 · Stopped")
                                       .arg(MinerController::versionLabel());
            if (txtMiningOutput_) replaceMiningOutputFirstLine(txtMiningOutput_, miningSessionHeader_);
            activeMinerType_ = "none";
            mining_stats_.mining_started = 0;
            if (lblMiningUptime_) {
                lblMiningUptime_->setText("-");
                lblMiningUptime_->setStyleSheet(miningStatStyle("#868e96"));
            }
            setMiningModeControlsLocked(false);
            resetOverviewMiningTelemetry();
            miningHashSamples_.clear();
        }
        setMiningOutputCinematicEnabled(isMining_);
    });

#endif
  }

  // === Utreexo proof-service diagnostics ===
  {
    auto *bridge = new QWidget;
    auto *layout = new QVBoxLayout(bridge);
    layout->setSpacing(12);
    layout->setContentsMargins(20, 20, 20, 20);

    auto *lblHeader = new QLabel(tr("Utreexo Proof Service"));
    lblHeader->setStyleSheet("QLabel { font-size: 16px; font-weight: bold; color: #d6dde6; }");
    layout->addWidget(lblHeader);

    auto *lblDesc = new QLabel(tr(
        "Live daemon diagnostics for Utreexo proof caching and proof serving. "
        "This is not the asset bridge; it shows whether this node can serve "
        "compact proof data to stateless/mobile peers."));
    lblDesc->setWordWrap(true);
    lblDesc->setStyleSheet("QLabel { color: #868e96; font-size: 12px; margin-bottom: 8px; }");
    layout->addWidget(lblDesc);

    lblBridgeSummary_ = new QLabel(tr("Waiting for Utreexo proof metrics..."));
    lblBridgeSummary_->setWordWrap(true);
    lblBridgeSummary_->setStyleSheet(
        "QLabel { background: #232930; color: #cdd6e0; border: 1px solid #353c46; "
        "padding: 10px 12px; border-radius: 8px; font-size: 12px; }");
    layout->addWidget(lblBridgeSummary_);

    QString formStyle = QStringLiteral(
        "QLabel { color: #d6dde6; font-size: 13px; font-family: \"Space Mono\", \"SF Mono\", Menlo, monospace; }");

    auto *grid = new QFormLayout;
    grid->setSpacing(8);
    grid->setLabelAlignment(Qt::AlignRight);

    auto makeValueLabel = [&]() {
        auto *lbl = new QLabel("--");
        lbl->setStyleSheet(formStyle);
        return lbl;
    };

    lblBridgeStatus_ = new QLabel("--");
    lblBridgeStatus_->setStyleSheet("QLabel { font-size: 13px; font-weight: bold; }");
    grid->addRow(new QLabel(tr("Status:")), lblBridgeStatus_);

    lblBridgeRequests_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Requests:")), lblBridgeRequests_);

    lblBridgeQueue_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Queue:")), lblBridgeQueue_);

    lblBridgeCacheHits_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Cache Hits:")), lblBridgeCacheHits_);

    lblBridgeCacheMisses_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Cache Misses:")), lblBridgeCacheMisses_);

    lblBridgeHitRate_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Hit Rate:")), lblBridgeHitRate_);

    lblBridgeBlockEntries_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Block Cache:")), lblBridgeBlockEntries_);

    lblBridgeTxEntries_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Tx Cache:")), lblBridgeTxEntries_);

    lblBridgeIndexed_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Indexed History:")), lblBridgeIndexed_);

    lblBridgeEvictions_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Evictions / TTL:")), lblBridgeEvictions_);

    lblBridgeWorkers_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Proof Workers:")), lblBridgeWorkers_);

    lblBridgeActiveGens_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Active Generations:")), lblBridgeActiveGens_);

    lblBridgeLatency_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Proof Latency:")), lblBridgeLatency_);

    lblBridgeQueueWait_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Queue Wait:")), lblBridgeQueueWait_);

    lblBridgePriority_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Priority Routing:")), lblBridgePriority_);

    lblBridgeTasks_ = makeValueLabel();
    grid->addRow(new QLabel(tr("Tasks:")), lblBridgeTasks_);

    // Style the row labels
    for (int i = 0; i < grid->rowCount(); ++i) {
        auto *label = qobject_cast<QLabel*>(grid->itemAt(i, QFormLayout::LabelRole)->widget());
        if (label) {
            label->setStyleSheet("QLabel { color: #868e96; font-size: 13px; }");
        }
    }

    layout->addLayout(grid);
    layout->addStretch();

    const int bridgeTabIndex = tabs->addTab(makeScrollableTab(bridge), navigationIcon(NavigationGlyph::Proof), "Utreexo Proofs");
    tabs->setTabVisible(bridgeTabIndex, false);  // Advanced diagnostics; surfaced on Overview.
  }

  // === Peers Tab (Network Monitoring) ===
  {
    auto *peers = new QWidget;
    auto *layout = new QVBoxLayout(peers);

    // Header with refresh button
    auto *headerLayout = new QHBoxLayout;
    auto *lblHeader = new QLabel(tr("Connected Peers"));
    lblHeader->setStyleSheet("QLabel { font-size: 16px; font-weight: bold; }");
    headerLayout->addWidget(lblHeader);
    headerLayout->addStretch();

    btnRefreshPeers_ = new QPushButton(tr("Refresh"));
    btnRefreshPeers_->setToolTip(tr("Refresh peer list from daemon"));
    connect(btnRefreshPeers_, &QPushButton::clicked, [this]() {
      rpc_->call("getpeerinfo", QJsonArray{});
      rpc_->call("getnetworkinfo", QJsonArray{});
    });
    headerLayout->addWidget(btnRefreshPeers_);
    layout->addLayout(headerLayout);

    auto *statusGroup = new QGroupBox(tr("Network Status"));
    auto *statusGrid = new QGridLayout(statusGroup);
    lblPeerSummary_ = new QLabel(tr("Connections: -"));
    lblPeerReachability_ = new QLabel(tr("Listening: -"));
    lblPeerPortMapping_ = new QLabel(tr("Port mapping: -"));
    lblPeerRelay_ = new QLabel(tr("Relay: -"));
    lblPeerAdvertised_ = new QLabel(tr("Advertised: -"));
    lblPeerReachabilityAdvice_ = new QLabel(tr("Reachability: checking"));
    lblPeerReachabilityAdvice_->setWordWrap(true);
    lblPeerReachabilityAdvice_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lblPeerReachabilityAdvice_->setStyleSheet("QLabel { color: #aeb8c2; font-size: 12px; }");
    for (auto *label : {lblPeerSummary_, lblPeerReachability_, lblPeerPortMapping_, lblPeerRelay_, lblPeerAdvertised_}) {
      label->setTextInteractionFlags(Qt::TextSelectableByMouse);
      label->setStyleSheet("QLabel { color: #cfd7df; font-size: 12px; }");
    }
    statusGrid->addWidget(lblPeerSummary_, 0, 0);
    statusGrid->addWidget(lblPeerReachability_, 0, 1);
    statusGrid->addWidget(lblPeerPortMapping_, 1, 0);
    statusGrid->addWidget(lblPeerRelay_, 1, 1);
    statusGrid->addWidget(lblPeerAdvertised_, 2, 0, 1, 2);
    statusGrid->addWidget(lblPeerReachabilityAdvice_, 3, 0, 1, 2);
    statusGrid->setColumnStretch(0, 1);
    statusGrid->setColumnStretch(1, 1);
    layout->addWidget(statusGroup);

    // Peer table
    tblPeers_ = new QTableWidget(0, 8);
    tblPeers_->setHorizontalHeaderLabels(
        {"ID", peerColumnTitle(), tr("Type"), tr("Client"), tr("Blocks Adv."), tr("Headers Adv."), tr("Validated"), tr("Direction")});
    for (int column : {4, 5}) {
      if (auto* seenHeader = tblPeers_->horizontalHeaderItem(column)) {
        seenHeader->setToolTip(tr(
            "Observed through this local node's P2P connection.\n"
            "This is not the remote node's active validated tip.\n"
            "Validation requires that node's authenticated blockchain RPC."));
      }
    }
    if (auto* validatedHeader = tblPeers_->horizontalHeaderItem(6)) {
      validatedHeader->setToolTip(tr(
          "Validated chain height self-reported by the peer (extended ping).\n"
          "Shows — for peers on older builds that do not report it."));
    }
    tblPeers_->horizontalHeader()->setStretchLastSection(true);
    tblPeers_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tblPeers_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tblPeers_->sortByColumn(6, Qt::DescendingOrder);
    tblPeers_->setSortingEnabled(true);
    layout->addWidget(tblPeers_);

    // Action buttons
    auto *btnLayout = new QHBoxLayout;
    btnDisconnectPeer_ = new QPushButton(tr("Disconnect"));
    btnDisconnectPeer_->setToolTip(tr("Disconnect from selected peer"));
    connect(btnDisconnectPeer_, &QPushButton::clicked, this, &MainWindow::onDisconnectPeer);
    btnLayout->addWidget(btnDisconnectPeer_);

    btnBanPeer_ = new QPushButton(tr("Ban"));
    btnBanPeer_->setToolTip(tr("Ban selected peer (blocks reconnection)"));
    btnBanPeer_->setStyleSheet(chromeButtonStyle());
    connect(btnBanPeer_, &QPushButton::clicked, this, &MainWindow::onBanPeer);
    btnLayout->addWidget(btnBanPeer_);

    btnReconnectAllPeers_ = new QPushButton(tr("Reconnect All"));
    btnReconnectAllPeers_->setToolTip(tr("Disconnect and reconnect all peers (refreshes peer heights)"));
    btnReconnectAllPeers_->setStyleSheet(chromeButtonStyle());
    connect(btnReconnectAllPeers_, &QPushButton::clicked, this, &MainWindow::onReconnectAllPeers);
    btnLayout->addWidget(btnReconnectAllPeers_);

    btnCopyNetworkDiagnostics_ = new QPushButton(tr("Copy Diagnostics"));
    btnCopyNetworkDiagnostics_->setToolTip(tr("Copy P2P status, port mapping, advertised addresses, and peers"));
    btnCopyNetworkDiagnostics_->setStyleSheet(chromeButtonStyle());
    connect(btnCopyNetworkDiagnostics_, &QPushButton::clicked, this, &MainWindow::onCopyNetworkDiagnostics);
    btnLayout->addWidget(btnCopyNetworkDiagnostics_);

    btnLayout->addStretch();
    layout->addLayout(btnLayout);

    const int peersTabIndex = tabs->addTab(makeScrollableTab(peers), navigationIcon(NavigationGlyph::Peers), "Peers");
    tabs->setTabVisible(peersTabIndex, false);  // Advanced diagnostics; surfaced on Overview.
  }

  // === Block Template Tab (Mining Info) ===
  {
    auto *templateWidget = new QWidget;
    auto *layout = new QVBoxLayout(templateWidget);

    // Header with stats
    auto *headerLayout = new QHBoxLayout;
    auto *lblHeader = new QLabel(tr("Block Template"));
    lblHeader->setStyleSheet("QLabel { font-size: 16px; font-weight: bold; }");
    headerLayout->addWidget(lblHeader);
    headerLayout->addStretch();

    btnRefreshTemplate_ = new QPushButton(tr("Refresh"));
    btnRefreshTemplate_->setToolTip(tr("Fetch latest block template from daemon"));
    connect(btnRefreshTemplate_, &QPushButton::clicked, this, &MainWindow::onRefreshTemplate);
    headerLayout->addWidget(btnRefreshTemplate_);
    layout->addLayout(headerLayout);

    // Template stats
    auto *statsGroup = new QGroupBox(tr("Template Stats"));
    auto *statsLayout = new QGridLayout(statsGroup);

    statsLayout->addWidget(new QLabel(tr("Height:")), 0, 0);
    lblTemplateHeight_ = new QLabel("-");
    lblTemplateHeight_->setStyleSheet("QLabel { font-weight: bold; }");
    statsLayout->addWidget(lblTemplateHeight_, 0, 1);

    statsLayout->addWidget(new QLabel(tr("Transactions:")), 0, 2);
    lblTemplateTxCount_ = new QLabel("-");
    lblTemplateTxCount_->setStyleSheet("QLabel { font-weight: bold; }");
    statsLayout->addWidget(lblTemplateTxCount_, 0, 3);

    statsLayout->addWidget(new QLabel(tr("Total Fees:")), 1, 0);
    lblTemplateFees_ = new QLabel("-");
    lblTemplateFees_->setStyleSheet("QLabel { font-weight: bold; color: #d6dde6; }");
    statsLayout->addWidget(lblTemplateFees_, 1, 1);

    auto *lblTemplateTargetBits = new QLabel(tr("Target bits:"));
    lblTemplateTargetBits->setToolTip(tr("Compact proof-of-work target (nBits)."));
    statsLayout->addWidget(lblTemplateTargetBits, 1, 2);
    lblTemplateDifficulty_ = new QLabel("-");
    lblTemplateDifficulty_->setStyleSheet("QLabel { font-weight: bold; }");
    statsLayout->addWidget(lblTemplateDifficulty_, 1, 3);

    statsLayout->setColumnStretch(1, 1);
    statsLayout->setColumnStretch(3, 1);
    layout->addWidget(statsGroup);

    // Template JSON display
    auto *jsonGroup = new QGroupBox(tr("Raw Template (JSON)"));
    auto *jsonLayout = new QVBoxLayout(jsonGroup);
    txtBlockTemplate_ = new QTextEdit;
    txtBlockTemplate_->setLayoutDirection(Qt::LeftToRight);
    txtBlockTemplate_->setReadOnly(true);
    txtBlockTemplate_->setFont(QFont("Courier", 10));
    txtBlockTemplate_->setPlaceholderText(tr("Click 'Refresh' to fetch block template..."));
    jsonLayout->addWidget(txtBlockTemplate_);
    layout->addWidget(jsonGroup);

    const int templateTabIndex = tabs->addTab(makeScrollableTab(templateWidget), navigationIcon(NavigationGlyph::Template), "Template");
    tabs->setTabVisible(templateTabIndex, false);  // Advanced mining diagnostics; Mining tab covers normal use.
  }

  // === Settings Tab (Backup & Maintenance) ===
  {
    auto *settings = new QWidget;
    auto *layout = new QVBoxLayout(settings);
    layout->setSpacing(12);

    auto *languageGroup = new QGroupBox(tr("Language"));
    auto *languageLayout = new QVBoxLayout(languageGroup);
    auto *languageForm = new QFormLayout;
    auto *languageCombo = new QComboBox;
    languageCombo->setObjectName("interfaceLanguage");
    languageCombo->setAccessibleName(tr("Interface language:"));
    languageCombo->setIconSize(QSize(24, 18));
    for (const auto &language : dinero::qt::i18n::AvailableLanguages()) {
      languageCombo->addItem(QIcon(language.flagIconPath), language.nativeName,
                             language.code);
    }
    const int storedLanguage =
        languageCombo->findData(dinero::qt::i18n::CurrentLanguageCode());
    if (storedLanguage >= 0) languageCombo->setCurrentIndex(storedLanguage);
    languageForm->addRow(new QLabel(tr("Interface language:")), languageCombo);
    languageLayout->addLayout(languageForm);

    auto *languageNote = new QLabel(
        tr("Untranslated text stays in English. Amounts always use a dot decimal separator, in every language."));
    languageNote->setWordWrap(true);
    languageLayout->addWidget(languageNote);
    auto *languageRestartHint = new QLabel;
    languageRestartHint->setWordWrap(true);
    languageRestartHint->hide();
    languageLayout->addWidget(languageRestartHint);
    auto *languageRestartButton = new QPushButton(tr("Restart Dinero Now"));
    languageRestartButton->hide();
    languageLayout->addWidget(languageRestartButton);
    connect(languageCombo, &QComboBox::currentIndexChanged, this,
            [languageCombo, languageRestartHint, languageRestartButton](int index) {
      if (index < 0) return;
      dinero::qt::i18n::SetLanguageCode(languageCombo->itemData(index).toString());
      languageRestartHint->setText(tr("Language saved. Restart Dinero to apply it."));
      languageRestartHint->show();
      languageRestartButton->show();
    });
    connect(languageRestartButton, &QPushButton::clicked, this, [this]() {
      QMessageBox confirm(this);
      confirm.setIcon(QMessageBox::Question);
      confirm.setWindowTitle(tr("Restart Dinero"));
      confirm.setText(tr("Restart Dinero now to apply the new language?"));
      confirm.setInformativeText(tr("The wallet and its built-in node shut down cleanly and start again. Any sync or mining in progress pauses until Dinero is back up."));
      QPushButton *restart = confirm.addButton(tr("Restart Now"), QMessageBox::AcceptRole);
      confirm.addButton(tr("Later"), QMessageBox::RejectRole);
      confirm.setDefaultButton(restart);
      confirm.exec();
      if (confirm.clickedButton() == restart) dinero::qt::apprestart::RequestRestart();
    });
    layout->addWidget(languageGroup);

    auto actualDataDir = [this]() {
      QString dataDir = rpc_ ? rpc_->datadir() : QString();
      if (dataDir.trimmed().isEmpty()) {
        dataDir = defaultDineroDataDir();
      }
      return QDir::cleanPath(dataDir);
    };

    auto backupPanelStyle = []() {
      return QStringLiteral(
        "QLabel { padding: 8px; background: #171b20; color: #d6dde6; "
        "border: 1px solid #2f363f; border-radius: 6px; }");
    };

    auto mutedLabelStyle = []() {
      return QStringLiteral("QLabel { font-size: 11px; color: #9aa4af; }");
    };

    auto copyFileIntoBackup = [](const QString& srcPath, const QString& dstPath, QStringList& errors) {
      if (!QFile::exists(srcPath)) {
        return false;
      }
      QDir().mkpath(QFileInfo(dstPath).absolutePath());
      if (QFile::exists(dstPath) && !QFile::remove(dstPath)) {
        errors << QString("Could not replace %1").arg(dstPath);
        return false;
      }
      if (!QFile::copy(srcPath, dstPath)) {
        errors << QString("Could not copy %1").arg(srcPath);
        return false;
      }
      return true;
    };

    auto copyDirectoryIntoBackup = [copyFileIntoBackup](auto&& self,
                                                        const QString& srcPath,
                                                        const QString& dstPath,
                                                        QStringList& errors) -> int {
      QDir srcDir(srcPath);
      if (!srcDir.exists()) {
        return 0;
      }
      if (!QDir().mkpath(dstPath)) {
        errors << QString("Could not create %1").arg(dstPath);
        return 0;
      }

      int copied = 0;
      const QFileInfoList entries = srcDir.entryInfoList(
        QDir::NoDotAndDotDot | QDir::AllEntries | QDir::Hidden | QDir::System);
      for (const QFileInfo& entry : entries) {
        const QString dst = QDir(dstPath).filePath(entry.fileName());
        if (entry.isSymbolicLink()) {
          errors << QString("Wallet backup source contains a symlink: %1").arg(entry.absoluteFilePath());
        } else if (entry.isDir()) {
          copied += self(self, entry.absoluteFilePath(), dst, errors);
        } else if (copyFileIntoBackup(entry.absoluteFilePath(), dst, errors)) {
          ++copied;
        }
      }
      return copied;
    };

    // Header
    auto *headerLayout = new QHBoxLayout;
    auto *lblHeader = new QLabel(tr("Settings & Backup"));
    lblHeader->setStyleSheet("QLabel { font-size: 16px; font-weight: bold; }");
    headerLayout->addWidget(lblHeader);
    headerLayout->addStretch();
    layout->addLayout(headerLayout);

    // Node runtime section
    auto *runtimeGroup = new QGroupBox(tr("Node Runtime"));
    auto *runtimeLayout = new QGridLayout(runtimeGroup);
    runtimeLayout->setColumnStretch(1, 1);
    runtimeLayout->setHorizontalSpacing(10);
    runtimeLayout->setVerticalSpacing(8);

    const QString initialDataDir = actualDataDir();
    QString savedDaemonPath = QSettings().value("daemon/custom_path").toString().trimmed();
    const QString currentAppDir = QCoreApplication::applicationDirPath();
    const QString bundledResourceDaemon = QDir(currentAppDir).absoluteFilePath("../Resources/dinerod");
    const QString bundledMacDaemon = QDir(currentAppDir).absoluteFilePath("dinerod");
    if (!savedDaemonPath.isEmpty() &&
        (savedDaemonPath.contains("/AppTranslocation/", Qt::CaseInsensitive) ||
         !QFile::exists(savedDaemonPath))) {
      QSettings().remove("daemon/custom_path");
      savedDaemonPath.clear();
    }
    const QString currentAppContentsDir = QFileInfo(
      QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("..")).absoluteFilePath();
    const bool savedDaemonIsBundled = !savedDaemonPath.isEmpty() &&
      QFileInfo(savedDaemonPath).absoluteFilePath().startsWith(currentAppContentsDir + "/", Qt::CaseInsensitive);
    const QString daemonText = (savedDaemonPath.isEmpty() || savedDaemonIsBundled)
      ? QStringLiteral("Bundled dinerod (inside app)")
      : savedDaemonPath;

    btnStartDaemon_ = new QPushButton(tr("Start Daemon"));
    btnStartDaemon_->setStyleSheet(chromeButtonStyle());
    btnStartDaemon_->setFixedWidth(136);
    btnStartDaemon_->setToolTip(tr("Start local dinerod daemon"));
    connect(btnStartDaemon_, &QPushButton::clicked, this, &MainWindow::onStartDaemon);

    btnStopDaemon_ = new QPushButton(tr("Stop Daemon"));
    btnStopDaemon_->setStyleSheet(chromeButtonStyle());
    btnStopDaemon_->setFixedWidth(136);
    btnStopDaemon_->setToolTip(tr("Stop local dinerod daemon"));
    btnStopDaemon_->setVisible(false);
    connect(btnStopDaemon_, &QPushButton::clicked, this, &MainWindow::onStopDaemon);

    edtDaemonPath_ = new QLineEdit(settings);
    edtDaemonPath_->setLayoutDirection(Qt::LeftToRight);
    edtDaemonPath_->setPlaceholderText(tr("dinerod path (optional)..."));
    edtDaemonPath_->setStyleSheet(
      "QLineEdit { background: #1f2328; color: #d7dde5; border: 1px solid #353b44; "
      "border-radius: 8px; padding: 0 10px; font-size: 12px; }");
    edtDaemonPath_->setToolTip(tr("Custom path to dinerod binary (optional)"));
    edtDaemonPath_->setVisible(false);

    btnBrowseDaemon_ = new QPushButton(tr("Browse Daemon…"));
    btnBrowseDaemon_->setStyleSheet(chromeButtonStyle());
    btnBrowseDaemon_->setFixedWidth(148);
    btnBrowseDaemon_->setToolTip(tr("Select a custom dinerod binary"));
    connect(btnBrowseDaemon_, &QPushButton::clicked, this, &MainWindow::onBrowseDaemonBinary);

    lblConnectionStatus_ = new QLabel(tr("Disconnected"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
    lblConnectionStatus_->setMinimumWidth(120);
    lblConnectionStatus_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);

    lblNetworkInfo_ = new QLabel(tr("Network: -"));
    lblNetworkInfo_->setStyleSheet(headerPillStyle());
    lblNetworkInfo_->setMinimumWidth(210);
    lblNetworkInfo_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);

    lblDaemonVersion_ = new QLabel(tr("Core: -"));
    lblDaemonVersion_->setStyleSheet(headerPillStyle());
    lblDaemonVersion_->setMinimumWidth(110);
    lblDaemonVersion_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);

    lblDbHealth_ = new QLabel(tr("DB: -"));
    lblDbHealth_->setStyleSheet(headerPillStyle());
    lblDbHealth_->setMinimumWidth(150);
    lblDbHealth_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);

    if (!savedDaemonPath.isEmpty() && QFile::exists(savedDaemonPath)) {
      edtDaemonPath_->setText(savedDaemonPath);
      btnBrowseDaemon_->setToolTip(QString("Daemon binary: %1").arg(QFileInfo(savedDaemonPath).fileName()));
      qDebug() << "Loaded saved daemon path:" << savedDaemonPath;
    } else if (QFile::exists(bundledResourceDaemon)) {
      edtDaemonPath_->setText(bundledResourceDaemon);
    } else if (QFile::exists(bundledMacDaemon)) {
      edtDaemonPath_->setText(bundledMacDaemon);
    }

    auto addRuntimeRow = [&](int row, const QString& title, const QString& value) {
      auto *titleLabel = new QLabel(title);
      titleLabel->setStyleSheet("QLabel { color: #9aa4af; font-weight: 600; }");
      auto *valueLabel = new QLabel(value);
      valueLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
      valueLabel->setWordWrap(true);
      valueLabel->setStyleSheet(
        "QLabel { padding: 6px 8px; background: #171b20; color: #d6dde6; "
        "border: 1px solid #2f363f; border-radius: 6px; }");
      runtimeLayout->addWidget(titleLabel, row, 0);
      runtimeLayout->addWidget(valueLabel, row, 1);
    };

    addRuntimeRow(0, "Data directory", initialDataDir);
    addRuntimeRow(1, "Chain database", QDir(initialDataDir).filePath("blockchain/chaindb"));
    addRuntimeRow(2, "Daemon binary", daemonText);

    auto *runtimeButtons = new QHBoxLayout;
    auto *btnOpenDataDir = new QPushButton(tr("Open Data Directory"));
    btnOpenDataDir->setStyleSheet(chromeButtonStyle());
    connect(btnOpenDataDir, &QPushButton::clicked, [actualDataDir]() {
      QDesktopServices::openUrl(QUrl::fromLocalFile(actualDataDir()));
    });
    runtimeButtons->addWidget(btnOpenDataDir);

    auto *btnOpenChainDir = new QPushButton(tr("Open Chain Database"));
    btnOpenChainDir->setStyleSheet(chromeButtonStyle());
    connect(btnOpenChainDir, &QPushButton::clicked, [actualDataDir]() {
      QDesktopServices::openUrl(QUrl::fromLocalFile(QDir(actualDataDir()).filePath("blockchain/chaindb")));
    });
    runtimeButtons->addWidget(btnOpenChainDir);

    if (!savedDaemonPath.isEmpty() && !savedDaemonIsBundled) {
      auto *btnClearDaemonPath = new QPushButton(tr("Reset Daemon Path"));
      btnClearDaemonPath->setStyleSheet(chromeButtonStyle());
      btnClearDaemonPath->setToolTip(tr("Return to the bundled or system dinerod on the next daemon start."));
      connect(btnClearDaemonPath, &QPushButton::clicked, [this]() {
        QSettings().remove("daemon/custom_path");
        QMessageBox::information(this, tr("Daemon Path Reset"),
          tr("Dinero-Qt will use the bundled or system dinerod the next time the daemon is started."));
      });
      runtimeButtons->addWidget(btnClearDaemonPath);
    }

    runtimeButtons->addStretch();
    runtimeLayout->addLayout(runtimeButtons, 3, 0, 1, 2);
    layout->addWidget(runtimeGroup);

    auto* networkPrivacyGroup = new QGroupBox(tr("Network & Privacy").replace("&", "&&"));
    auto* networkPrivacyLayout = new QVBoxLayout(networkPrivacyGroup);
    networkPrivacyLayout->setSpacing(8);
    auto* networkPrivacySummary = new QLabel(
        "Choose how this node connects privately and whether it contributes relay capacity. "
        "These settings affect Dinero P2P traffic only.", networkPrivacyGroup);
    networkPrivacySummary->setWordWrap(true);
    networkPrivacySummary->setStyleSheet(backupPanelStyle());
    networkPrivacyLayout->addWidget(networkPrivacySummary);
    overviewConnectivityCard_ = new dinero::qt::OverviewConnectivityCard(networkPrivacyGroup);
    networkPrivacyLayout->addWidget(overviewConnectivityCard_);
    connect(overviewConnectivityCard_, &dinero::qt::OverviewConnectivityCard::torModeRequested,
            this, [this](const QString& mode) {
      rpc_->callNamed("network.setonionservice", QJsonObject{{"mode", mode}});
    });
    connect(overviewConnectivityCard_, &dinero::qt::OverviewConnectivityCard::relayModeRequested,
            this, [this](const QString& mode) {
      rpc_->callNamed("network.setrelayservice", QJsonObject{{"mode", mode}});
    });
    layout->addWidget(networkPrivacyGroup);

    auto *developerGroup = new QGroupBox(tr("Developer Menu"));
    auto *developerLayout = new QVBoxLayout(developerGroup);
    developerLayout->setSpacing(10);

    auto *developerSummary = new QLabel(tr(
      "Advanced local daemon controls, reconnect tools, and runtime diagnostics. "
      "Hidden by default so the main wallet stays calm."
    ));
    developerSummary->setWordWrap(true);
    developerSummary->setStyleSheet(backupPanelStyle());
    developerLayout->addWidget(developerSummary);

    const QString developerToggleStyle =
      chromeButtonStyle() +
      "QPushButton:checked { background: #343b45; border: 1px solid #4a5461; }";
    auto *btnDeveloperToggle = new QPushButton;
    btnDeveloperToggle->setCheckable(true);
    btnDeveloperToggle->setStyleSheet(developerToggleStyle);
    btnDeveloperToggle->setFixedWidth(156);
    developerLayout->addWidget(btnDeveloperToggle, 0, Qt::AlignLeft);

    auto *developerPanel = new QWidget(developerGroup);
    auto *developerPanelLayout = new QVBoxLayout(developerPanel);
    developerPanelLayout->setContentsMargins(0, 0, 0, 0);
    developerPanelLayout->setSpacing(10);

    auto *developerActions = new QHBoxLayout;
    developerActions->setSpacing(8);
    developerActions->addWidget(btnStartDaemon_);
    developerActions->addWidget(btnStopDaemon_);
    developerActions->addWidget(btnBrowseDaemon_);

    auto *btnReconnect = new QPushButton(tr("Reconnect"));
    btnReconnect->setToolTip(tr("Force reconnection (reload cookie & retry)"));
    btnReconnect->setFixedWidth(108);
    btnReconnect->setStyleSheet(chromeButtonStyle());
    connect(btnReconnect, &QPushButton::clicked, this, [this]() {
      lblConnectionStatus_->setText(tr("Reconnecting..."));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      rpc_->reconnect();
      QTimer::singleShot(2000, this, &MainWindow::refresh);
    });
    developerActions->addWidget(btnReconnect);
    developerActions->addStretch();
    developerPanelLayout->addLayout(developerActions);

    auto *developerStatusGrid = new QGridLayout;
    developerStatusGrid->setHorizontalSpacing(8);
    developerStatusGrid->setVerticalSpacing(8);
    developerStatusGrid->addWidget(lblConnectionStatus_, 0, 0);
    developerStatusGrid->addWidget(lblNetworkInfo_, 0, 1);
    developerStatusGrid->addWidget(lblDaemonVersion_, 1, 0);
    developerStatusGrid->addWidget(lblDbHealth_, 1, 1);
    auto *lblVaultDeveloperMetrics = new QLabel(
      vaultPanel_ ? vaultPanel_->developerSummary()
                  : QStringLiteral("Vault raw metrics: unavailable"));
    lblVaultDeveloperMetrics->setWordWrap(true);
    lblVaultDeveloperMetrics->setStyleSheet(mutedLabelStyle());
    developerStatusGrid->addWidget(lblVaultDeveloperMetrics, 2, 0, 1, 2);
    developerPanelLayout->addLayout(developerStatusGrid);

    if (vaultPanel_) {
      connect(vaultPanel_, &VaultPanel::developerSummaryChanged, this,
              [lblVaultDeveloperMetrics](const QString& summary) {
        lblVaultDeveloperMetrics->setText(summary);
      });
    }

    auto *developerNote = new QLabel(tr(
      "Use these controls when testing daemon startup, connection recovery, or local runtime health."
    ));
    developerNote->setWordWrap(true);
    developerNote->setStyleSheet(mutedLabelStyle());
    developerPanelLayout->addWidget(developerNote);

    const bool showDeveloperMenu = QSettings().value("ui/show_settings_developer_menu", false).toBool();
    developerPanel->setVisible(showDeveloperMenu);
    btnDeveloperToggle->setChecked(showDeveloperMenu);
    auto updateDeveloperToggle = [btnDeveloperToggle](bool expanded) {
      btnDeveloperToggle->setText(expanded ? QStringLiteral("Hide Developer Menu")
                                           : QStringLiteral("Show Developer Menu"));
    };
    updateDeveloperToggle(showDeveloperMenu);
    connect(btnDeveloperToggle, &QPushButton::toggled, this,
            [developerPanel, updateDeveloperToggle](bool checked) {
      developerPanel->setVisible(checked);
      QSettings().setValue("ui/show_settings_developer_menu", checked);
      updateDeveloperToggle(checked);
    });

    developerLayout->addWidget(developerPanel);
    layout->addWidget(developerGroup);

    // Backup section
    auto *backupGroup = new QGroupBox(tr("Backup"));
    auto *backupLayout = new QVBoxLayout(backupGroup);
    backupLayout->setSpacing(10);

    auto *backupInfoLabel = new QLabel(tr(
      "<b>Wallet backup:</b> stop the daemon first, then copy wallet databases, HD wallet state, and wallet registry. "
      "Back up P2MR keys imported from a separate seed. This wallet's recovery phrase does not restore those keys. "
      "<b>Chain backup:</b> optional; it can be large and can always be rebuilt by syncing again."
    ));
    backupInfoLabel->setWordWrap(true);
    backupInfoLabel->setStyleSheet(backupPanelStyle());
    backupLayout->addWidget(backupInfoLabel);

    auto *backupGrid = new QGridLayout;
    backupGrid->setColumnStretch(1, 1);
    backupGrid->setHorizontalSpacing(12);
    backupGrid->setVerticalSpacing(10);

    auto *btnBackupWallet = new QPushButton(tr("Backup Wallet Data"));
    btnBackupWallet->setStyleSheet(chromeButtonStyle());
    btnBackupWallet->setToolTip(tr("Stop the daemon, then back up wallets/, hd_wallet/, and wallet_registry.db from its data directory."));
    connect(btnBackupWallet, &QPushButton::clicked,
            [this, actualDataDir, copyFileIntoBackup, copyDirectoryIntoBackup]() {
      if ((daemonProcess_ && daemonProcess_->state() != QProcess::NotRunning) ||
          (connectionMgr_ && connectionMgr_->isConnected())) {
        QMessageBox::warning(this, tr("Stop Daemon Before Backup"),
          tr("Wallet databases can change while the daemon is running. Use Stop Daemon, "
          "wait for it to finish, then run Backup Wallet Data again."));
        return;
      }
      const QString backupDir = QFileDialog::getExistingDirectory(this, "Select Wallet Backup Location");
      if (backupDir.isEmpty()) return;

      const QString dataDir = actualDataDir();
      const QString sourceRoot = QFileInfo(dataDir).canonicalFilePath();
      const QString destinationRoot = QFileInfo(backupDir).canonicalFilePath();
      if (sourceRoot.isEmpty() || destinationRoot.isEmpty()) {
        QMessageBox::warning(this, tr("Backup Failed"), tr("Could not resolve the wallet or backup directory."));
        return;
      }
#ifdef Q_OS_WIN
      const auto pathComparison = Qt::CaseInsensitive;
#else
      const auto pathComparison = Qt::CaseSensitive;
#endif
      if (destinationRoot.compare(sourceRoot, pathComparison) == 0 ||
          destinationRoot.startsWith(sourceRoot + QLatin1Char('/'), pathComparison)) {
        QMessageBox::warning(this, tr("Choose Another Backup Location"),
          tr("Save the backup outside the daemon's data directory."));
        return;
      }
      const QDir walletsDir(QDir(dataDir).filePath("wallets"));
      if (walletsDir.entryList(QStringList{QStringLiteral("wallet_*.db")}, QDir::Files).isEmpty()) {
        QMessageBox::warning(this, tr("Backup Failed"),
          QString("No wallet database was found in %1. Nothing was backed up.")
            .arg(walletsDir.path()));
        return;
      }
      if (!QFile::exists(QDir(dataDir).filePath("wallet_registry.db"))) {
        QMessageBox::warning(this, tr("Backup Failed"),
          tr("The wallet registry is missing. No complete wallet backup can be made."));
        return;
      }
      WalletBackupDatadirLock datadirLock(dataDir);
      if (!datadirLock.held()) {
        QMessageBox::warning(this, tr("Stop Daemon Before Backup"),
          tr("The selected data directory is in use or cannot be locked. "
          "Stop every daemon using it, then retry the backup."));
        return;
      }
      const QString timestamp = QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
      const QString backupPath = QDir(backupDir).filePath("dinero_wallet_backup_" + timestamp);
      if (!QDir().mkpath(backupPath)) {
        QMessageBox::warning(this, tr("Backup Failed"), QString("Could not create:\n%1").arg(backupPath));
        return;
      }

      QStringList errors;
      int copiedCount = 0;
      copiedCount += copyDirectoryIntoBackup(copyDirectoryIntoBackup,
                                             QDir(dataDir).filePath("wallets"),
                                             QDir(backupPath).filePath("wallets"),
                                             errors);
      copiedCount += copyDirectoryIntoBackup(copyDirectoryIntoBackup,
                                             QDir(dataDir).filePath("hd_wallet"),
                                             QDir(backupPath).filePath("hd_wallet"),
                                             errors);

      const QStringList walletFiles = {
        "wallet_registry.db", "wallet_registry.db-wal", "wallet_registry.db-shm",
        "dinero-sv2-pool.key"
      };
      for (const QString& file : walletFiles) {
        if (copyFileIntoBackup(QDir(dataDir).filePath(file), QDir(backupPath).filePath(file), errors)) {
          ++copiedCount;
        }
      }

      if (copiedCount > 0 && errors.isEmpty()) {
        QString message = QString("Wallet backup complete.\n\nItems copied: %1\nLocation: %2")
          .arg(copiedCount)
          .arg(backupPath);
        QMessageBox::information(this, tr("Backup Complete"), message);
      } else if (!errors.isEmpty()) {
        QMessageBox::warning(this, tr("Backup Incomplete"),
          QString("Some wallet files could not be copied to %1. Do not rely on this backup.\n\n%2")
            .arg(backupPath, errors.join("\n")));
      } else {
        QMessageBox::warning(this, tr("Backup Failed"),
          QString("No wallet data was found in:\n%1").arg(dataDir));
      }
    });
    backupGrid->addWidget(btnBackupWallet, 0, 0);

    auto *lblWalletBackup = new QLabel(tr("After stopping the daemon, copies wallets/, hd_wallet/, wallet registry, and the local SV2 pool key."));
    lblWalletBackup->setWordWrap(true);
    lblWalletBackup->setStyleSheet(mutedLabelStyle());
    backupGrid->addWidget(lblWalletBackup, 0, 1);

    auto *btnBackupChain = new QPushButton(tr("Backup Chain Data"));
    btnBackupChain->setStyleSheet(chromeButtonStyle());
    btnBackupChain->setToolTip(tr("Backup blockchain/, blocks/, and headers/ from the daemon data directory."));
    connect(btnBackupChain, &QPushButton::clicked,
            [this, actualDataDir, copyDirectoryIntoBackup]() {
      const auto reply = QMessageBox::question(this, tr("Backup Chain Data"),
        tr("Chain data can be large and may take several minutes to copy.\n\n"
        "This is optional because the node can resync from the network.\n\n"
        "Continue?"),
        QMessageBox::Yes | QMessageBox::No);
      if (reply != QMessageBox::Yes) return;

      const QString backupDir = QFileDialog::getExistingDirectory(this, "Select Chain Backup Location");
      if (backupDir.isEmpty()) return;

      const QString dataDir = actualDataDir();
      const QString timestamp = QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
      const QString backupPath = QDir(backupDir).filePath("dinero_chain_backup_" + timestamp);
      if (!QDir().mkpath(backupPath)) {
        QMessageBox::warning(this, tr("Backup Failed"), QString("Could not create:\n%1").arg(backupPath));
        return;
      }

      QStringList errors;
      int copiedCount = 0;
      const QStringList chainDirs = {"blockchain", "blocks", "headers"};
      for (const QString& dir : chainDirs) {
        copiedCount += copyDirectoryIntoBackup(copyDirectoryIntoBackup,
                                               QDir(dataDir).filePath(dir),
                                               QDir(backupPath).filePath(dir),
                                               errors);
      }

      if (copiedCount > 0) {
        QString message = QString("Chain data backup complete.\n\nItems copied: %1\nLocation: %2")
          .arg(copiedCount)
          .arg(backupPath);
        if (!errors.isEmpty()) {
          message += QString("\n\nSkipped: %1 item(s)").arg(errors.size());
        }
        QMessageBox::information(this, tr("Backup Complete"), message);
      } else {
        QMessageBox::warning(this, tr("Backup Failed"),
          QString("No chain data was found in:\n%1").arg(dataDir));
      }
    });
    backupGrid->addWidget(btnBackupChain, 1, 0);

    auto *lblChainBackup = new QLabel(tr("Copies blockchain/, blocks/, and headers/. Wallet backup is the critical one."));
    lblChainBackup->setWordWrap(true);
    lblChainBackup->setStyleSheet(mutedLabelStyle());
    backupGrid->addWidget(lblChainBackup, 1, 1);

    backupLayout->addLayout(backupGrid);
    layout->addWidget(backupGroup);

    auto *note = new QLabel(tr(
      "Backups are created as timestamped folders. For the cleanest filesystem snapshot, stop mining first and avoid closing the app during the copy."
    ));
    note->setWordWrap(true);
    note->setStyleSheet(backupPanelStyle());
    layout->addWidget(note);

    auto *updatesGroup = new QGroupBox(tr("Updates"));
    auto *updatesLayout = new QVBoxLayout(updatesGroup);
    auto *chkCheckUpdates = new QCheckBox(tr("Check for updates and network upgrades"));
    chkCheckUpdates->setChecked(QSettings().value("updates/check_enabled", true).toBool());
    connect(chkCheckUpdates, &QCheckBox::toggled, this, [this](bool on) {
      QSettings().setValue("updates/check_enabled", on);
      if (on && updateChecker_) updateChecker_->checkNow();
    });
    updatesLayout->addWidget(chkCheckUpdates);
    auto *lblUpdatesNote = new QLabel(tr("Asks GitHub for the latest Dinero release and any scheduled network upgrade. Nothing about you or your wallet is sent."));
    lblUpdatesNote->setWordWrap(true);
    lblUpdatesNote->setStyleSheet(mutedLabelStyle());
    updatesLayout->addWidget(lblUpdatesNote);
    layout->addWidget(updatesGroup);

    layout->addStretch();
    addNamedMainTab(tabs, makeScrollableTab(settings), navigationIcon(NavigationGlyph::Settings), tr("Settings"), "Settings");
  }

  // === Error Message Bar (at very bottom) ===
  lblErrorMessage_ = new QLabel("");
  lblErrorMessage_->setObjectName("walletGlobalError");
  lblErrorMessage_->setVisible(false);  // Hidden by default, shown when error occurs
  lblErrorMessage_->setStyleSheet(
    "QLabel { "
    "  padding: 8px; "
    "  background: #2c3036; "
    "  color: #d6dde6; "
    "  font-weight: bold; "
    "  border-top: 1px solid #3d434d; "
    "}"
  );
  // One fixed line whose space is kept while hidden: messages coming and
  // going must never resize (and so jump) the page above. Long messages are
  // elided by the label's width; the full text stays in the tooltip.
  lblErrorMessage_->setWordWrap(false);
  lblErrorMessage_->setFixedHeight(lblErrorMessage_->sizeHint().height() + 4);
  {
    QSizePolicy keep = lblErrorMessage_->sizePolicy();
    keep.setHorizontalPolicy(QSizePolicy::Ignored);
    keep.setRetainSizeWhenHidden(true);
    lblErrorMessage_->setSizePolicy(keep);
  }
  mainLayout->addWidget(lblErrorMessage_);
  desktop_ = new DesktopShell(this, mainLayout, contentLayout);
}

void MainWindow::refresh() {
  // DON'T make RPC calls if daemon is not connected - this prevents error spam
  // Use ConnectionManager state (authoritative connection verifier)
  if (!connectionMgr_ || !connectionMgr_->isConnected()) {
    qDebug() << "⏸️ Skipping refresh - daemon not connected";
    return;
  }

  // Check wallet status on first refresh
  static bool firstRun = true;
  if (firstRun) {
    firstRun = false;
    rpc_->getWalletInfo(); // Check if wallet exists
  }

  // Check rescan status periodically (affects wallet lock/unlock)
  checkRescanStatus();

  // Get comprehensive network info
  rpc_->getBlockCount();
  rpc_->call("getnetworkinfo", QJsonArray());     // Get P2P listen/port-map status
  if (overviewRelayRpcSupported_) {
    rpc_->callNamed("network.getrelayservice", QJsonObject{}); // Overview relay preference/state
  }
  rpc_->call("getpeerinfo", QJsonArray());        // Get connection count
  rpc_->call("economics.getinfo", QJsonArray());       // Get phase & reward
  rpc_->call("getconsensusinfo", QJsonArray());        // Scheduled network upgrade (newer nodes only)
  rpc_->call("economics.getsupply", QJsonArray());          // Get total supply
  rpc_->call("mempool.getinfo", QJsonArray());     // Get mempool stats
  rpc_->call("mempool.getrawmempool", QJsonArray{true}); // Visible pending rows + change detection
  rpc_->call("blockchain.getinfo", QJsonArray());  // Get headers vs blocks (headers-first sync)
  rpc_->call("blockchain.getutreexocommitment", QJsonArray()); // Validation role + accumulator telemetry
  rpc_->call("blockchain.getmininginfo", QJsonArray());  // Get current difficulty & network mining stats

  // Status bar info: daemon version and DB health
  rpc_->call("rpc.version", QJsonArray());        // Get daemon version
  rpc_->call("consensus.checkdb", QJsonArray());  // Get database health

  // Phase X.1: CPU monitoring and resource pressure
  rpc_->call("node.getcpustats", QJsonArray());        // Get real CPU usage
  rpc_->call("node.getresourcepressure", QJsonArray()); // Get resource health

  // v7: recent blocks for Overview/Explorer tabs
  rpc_->call("getblockcount", QJsonArray());

  // Phase X.2: Disk space monitoring
  rpc_->call("node.getdiskstats", QJsonArray());       // Get disk space stats

  // Utreexo proof-service cache/serving stats
  rpc_->getUtreexoCacheStats();

  // Phase X.3: Enhanced wallet sync status
  rpc_->call("wallet.getsyncstatus", QJsonArray());    // Get comprehensive sync status
  if (walletReorgInfoSupported_) {
    rpc_->call("wallet.getreorginfo", QJsonArray());   // Optional: older daemons may not expose this
  }

  // Get wallet balance (real HD wallet balance)
  requestWalletBalance();
  refreshShieldedBalanceSummary();
  rpc_->call("wallet.listwallets", QJsonArray());

  // History and address reads can briefly refuse while a newly mined block
  // is delivered. Retry while their panel is visible, without polling hidden
  // tables or surfacing a global error on every block.
  const QString selectedTab = mainTabs_
      ? mainTabName(mainTabs_, mainTabs_->currentIndex()) : QString();
  if (selectedTab == QStringLiteral("Receive"))
    rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
  else if (selectedTab == QStringLiteral("Transactions"))
    loadTransactionHistory();
  else if (selectedTab == QStringLiteral("Wallet") && restoreStatusUnfinished_ && !currentWalletName_.isEmpty())
    rpc_->call("wallet.getrestorestatus", QJsonArray());  // until the restore has finished
  // Large mining wallets may contain thousands of UTXOs. Fetch them only
  // while their panel is visible instead of rebuilding a hidden table every
  // five seconds on Qt's UI thread.
  requestUtxoRefresh();
  rpc_->getBestBlockHash();  // Load explorer data

  // Auto-refresh block template when mining is active
  if (isMining_ && txtBlockTemplate_ && txtBlockTemplate_->isVisible() &&
      edtMiningAddress_ && !edtMiningAddress_->text().trimmed().isEmpty()) {
    QJsonArray tplParams;
    QJsonObject tplReq;
    tplReq["address"] = edtMiningAddress_->text().trimmed();
    tplParams.append(tplReq);
    rpc_->call("mining.getjob", tplParams);
  }
}

QString MainWindow::currentWalletAddressMode() const {
  if (!cmbWalletAddressMode_) {
    return "standard";
  }
  const QString mode = cmbWalletAddressMode_->currentData().toString();
  return mode.isEmpty() ? QStringLiteral("standard") : mode;
}

QString MainWindow::currentReceiveMode() const {
  if (!cmbReceiveMode_) {
    return "all";
  }
  const QString mode = cmbReceiveMode_->currentData().toString();
  return mode.isEmpty() ? QStringLiteral("all") : mode;
}

QString MainWindow::currentSendMode() const {
  if (!cmbSendMode_) {
    return "public_transfer";
  }
  const QString mode = cmbSendMode_->currentData().toString();
  return mode.isEmpty() ? QStringLiteral("public_transfer") : mode;
}

// Helper: does the current send mode behave like the old "standard" transparent send?
static bool isSendModePublic(const QString& mode) {
  return mode == "public_transfer" || mode == "public_contract";
}
// Helper: does the current send mode behave like the old "confidential" private send?
static bool isSendModeConfidential(const QString& mode) {
  return mode == "confidential_transfer" || mode == "confidential_contract";
}
// Helper: does the current send mode behave like the old private send?
static bool isSendModePrivate(const QString& mode) {
  return mode == "private_transfer" || mode == "private_contract";
}
// Helper: is this a contract mode?
static bool isSendModeContract(const QString& mode) {
  return mode == "public_contract" || mode == "confidential_contract" || mode == "private_contract" || mode == "shield_covenant";
}

void MainWindow::updateWalletAddressModeUi() {
  const QString mode = currentWalletAddressMode();
  const bool confidentialMode = (mode == "confidential");
  const bool p2mrMode = (mode == "p2mr");

  if (edtAddress_) {
    edtAddress_->setPlaceholderText(
        confidentialMode ? "dina1..." : p2mrMode ? "din1r..." : "din1p...");
  }
  if (lblReceivePathHint_) {
    if (p2mrMode) {
      lblReceivePathHint_->setText(tr("Path: m/88'/1448'/0'/0/i | din1r"));
      lblReceivePathHint_->setToolTip(tr(
          "Purpose 88 P2MR lane.\n"
          "Quantum-safe ML-DSA-65 receive addresses derive from the same BIP39 seed."));
    } else {
      lblReceivePathHint_->setText(tr("Path: m/86'/1448'/0'/0/i | din1p"));
      lblReceivePathHint_->setToolTip(tr(
          "BIP86 Taproot lane.\n"
          "Mobile-friendly receive addresses derive from the same BIP39 seed."));
    }
  }
  if (btnNewAddress_) {
    btnNewAddress_->setText(
        confidentialMode ? "Generate Private Address"
        : p2mrMode       ? "Generate Quantum-Safe Address"
        :                   "Generate Taproot Address");
    btnNewAddress_->setToolTip(
        confidentialMode ? "Generate a new private receive address"
        : p2mrMode       ? "Generate a new ML-DSA-65 quantum-resistant address"
        :                   "Generate a new Taproot (secp256k1) address");
  }
  if (btnValidate_) {
    btnValidate_->setToolTip(confidentialMode
      ? "Private addresses are wallet-generated and not validated with the standard address RPC"
      : "Validate the current receive address");
  }
  if (txtValidation_ && txtValidation_->toPlainText().isEmpty()) {
    txtValidation_->setText(
        confidentialMode
        ? QString::fromUtf8("Private receive addresses hide amounts on-chain while still locking funds to Taproot keys.")
        : p2mrMode
        ? QString::fromUtf8("Quantum-safe addresses use ML-DSA-65 (NIST FIPS 204). Larger signatures (~5 KB) but resistant to quantum computing.")
        : "Generate a receive address, then copy or validate it here.");
  }
}

void MainWindow::applyPrimaryAddressesToReceiveTab() {
  // v7: only transparent address types (Taproot din1p, P2MR din1r). No private
  // dina1 cache. The standard receive page covers both.
  if (!cachedPrimaryAddress_.isEmpty()) {
    if (edtAddress_)
      edtAddress_->setText(cachedPrimaryAddress_);
  }
}

void MainWindow::updateReceiveModeUi() {
  const QString mode = currentReceiveMode();  // "all" | "taproot" | "p2mr"
  if (btnDeriveAddress_) {
    if (mode == "p2mr") {
      btnDeriveAddress_->setText(tr("New P2MR Address"));
      btnDeriveAddress_->setToolTip(tr("Generate a quantum-safe ML-DSA-65 receive address (din1r...)"));
    } else {
      // "all" and "taproot" both default-derive to Taproot
      btnDeriveAddress_->setText(tr("New Taproot Address"));
      btnDeriveAddress_->setToolTip(tr("Generate a new Taproot receive address (din1p...)"));
    }
  }
  applyPrimaryAddressesToReceiveTab();
}

void MainWindow::updateSendModeUi() {
  // Guard: called during setupUI before widgets are fully created
  if (!btnSend_ || !edtRecipient_ || !edtAmount_) return;

  const QString mode = currentSendMode();
  if (walletTransparentV3SendReady_) {
    btnSend_->setEnabled(mode == "public_transfer" && !currentWalletName_.isEmpty() &&
        walletUnlocked_ && !walletRescanning_ && !sendSubmissionPending_);
  }
  const bool publicMode = isSendModePublic(mode);
  const bool confidentialMode = isSendModeConfidential(mode);
  const bool privateMode = isSendModePrivate(mode);
  const bool shieldMode = mode == "shield";
  const bool shieldToMode = mode == "shield_to";
  const bool unshieldMode = mode == "unshield";
  const bool shieldCovenantMode = mode == "shield_covenant";
  const bool contractMode = isSendModeContract(mode);
  if (composerContractDraft_ != contractMode) {
    if (composerContractDraft_) {
      covenantRecipientDraft_ = edtRecipient_->text();
      covenantAmountDraft_ = edtAmount_->text();
      edtRecipient_->setText(paymentRecipientDraft_);
      edtAmount_->setText(paymentAmountDraft_);
    } else {
      paymentRecipientDraft_ = edtRecipient_->text();
      paymentAmountDraft_ = edtAmount_->text();
      edtRecipient_->setText(covenantRecipientDraft_);
      edtAmount_->setText(covenantAmountDraft_);
    }
    composerContractDraft_ = contractMode;
  }
  const bool privateComposer = mode == "private_composer";
  if (privateCovenantWidget_) privateCovenantWidget_->setVisible(mode == "private_contract");
  if (sendComposer_) sendComposer_->setSizePolicy(QSizePolicy::Preferred, contractMode ? QSizePolicy::Maximum : QSizePolicy::Preferred);
  if (auto* grid = sendFormGroup_ ? qobject_cast<QGridLayout*>(sendFormGroup_->layout()) : nullptr) {
    for (int i=0;i<grid->count();++i) {
      int row,column,rowSpan,columnSpan; grid->getItemPosition(i,&row,&column,&rowSpan,&columnSpan);
      if (row==0) continue;
      auto* item=grid->itemAt(i);
      if (item->widget()) item->widget()->setVisible(mode != "private_contract");
      if (item->layout()) for(int j=0;j<item->layout()->count();++j)
        if(auto* widget=item->layout()->itemAt(j)->widget()) widget->setVisible(mode != "private_contract");
    }
  }
  const bool batch = contractMode && cmbContractTemplate_ &&
      cmbContractTemplate_->currentData().toString() == "payroll";
  const bool inputsEnabled = (!btnSend_ || btnSend_->isEnabled()) && !privateComposer;
  edtAmount_->setEnabled(inputsEnabled && !batch);
  if (btnUseMax_) btnUseMax_->setEnabled(inputsEnabled && !batch);

  if (sendFormGroup_) sendFormGroup_->setTitle(contractMode ? "Create Covenant" : "Send / Convert");
  if (contractTemplateStack_) contractTemplateStack_->setFixedHeight(batch ? 340 : 100);

  // Show/hide the contract template section
  if (contractGroup_) {
    contractGroup_->setVisible(contractMode && mode != "private_contract");
  }

  if (edtRecipient_) {
    edtRecipient_->setEnabled(inputsEnabled && !unshieldMode && !batch);
    if (publicMode) {
      edtRecipient_->setPlaceholderText(tr("din1p... (Taproot) or din1r... (P2MR public)"));
    } else if (privateMode) {
      edtRecipient_->setPlaceholderText(tr("dins1... (shielded)"));
    } else if (shieldToMode) {
      edtRecipient_->setPlaceholderText(tr("dins1... (shielded destination)"));
    } else if (unshieldMode) {
      edtRecipient_->setPlaceholderText(tr("Fresh wallet Taproot address will be generated"));
    } else {
      edtRecipient_->setPlaceholderText(tr("din1p... or din1r..."));
    }
  }

  if (btnSend_) {
    if (privateComposer) {
      btnSend_->setText(tr("Open private send / convert"));
      btnSend_->setToolTip(tr("Continue in Shielded. Availability depends on network activation."));
    } else if (contractMode) {
      btnSend_->setText(tr("Create Contract"));
      btnSend_->setToolTip(tr("Create an on-chain contract lock with spending rules"));
    } else if (privateMode) {
      btnSend_->setText(tr("Send Privately"));
      btnSend_->setToolTip(tr("Spend shielded notes to a shielded address"));
    } else if (shieldToMode) {
      btnSend_->setText(tr("Send to Shielded"));
      btnSend_->setToolTip(tr("Fund a shielded dins1 address from your transparent balance"));
    } else if (unshieldMode) {
      btnSend_->setText(tr("Convert to Public"));
      btnSend_->setToolTip(tr("Unshield selected private value to a fresh wallet Taproot address"));
    } else {
      btnSend_->setText(tr("Send"));
      btnSend_->setToolTip(tr("Send DIN transparently from public Taproot/P2MR funds"));
    }
  }

  if (btnHardwareWalletSend_) {
    btnHardwareWalletSend_->setVisible(!contractMode && !privateComposer);
    const bool hwSupported = (mode == "public_transfer");
    btnHardwareWalletSend_->setEnabled(!walletTransparentV3SendReady_ &&
        hwSupported && btnSend_ && btnSend_->isEnabled());
    btnHardwareWalletSend_->setToolTip(hwSupported
      ? hardwareWalletPsbtTooltip()
      : "Hardware-wallet signing is currently wired only for public Taproot transfers");
  }

  if (lblSendStatus_) {
    const QString status = lblSendStatus_->text();
    const bool isModeHint =
      privateComposer || status.isEmpty() ||
      status.startsWith(QString::fromUtf8("Wallet unlocked. Ready to send transactions.")) ||
      status.startsWith(QString::fromUtf8("Create or restore a wallet")) ||
      status.startsWith(QString::fromUtf8("Blockchain rescan in progress")) ||
      status.startsWith(QString::fromUtf8("Wallet is locked")) ||
      status.startsWith(QString::fromUtf8("Contract options")) ||
      // The per-mode hints below, so switching tabs or modes replaces them.
      status == "Create an on-chain contract with spending rules." ||
      status == "Send DIN publicly from transparent Taproot/P2MR funds." ||
      status == "This recovered wallet supports public transfers only." ||
      status.startsWith("From Pay: ");
    if (isModeHint) {
      if (privateComposer) {
        lblSendStatus_->setText(tr("Open Shielded to send privately or convert funds. The daemon reports activation availability. Use Covenants for private contract controls when activated."));
      } else if (contractMode) {
        lblSendStatus_->setText(tr("Create an on-chain contract with spending rules."));
      } else if (privateMode) {
        lblSendStatus_->setText(tr(
          "Spend shielded balance privately. Recipient must be a dins1 shielded address."));
      } else if (shieldToMode) {
        lblSendStatus_->setText(tr(
          "Send transparent balance into a shielded address. Recipient must be a dins1 shielded address."));
      } else if (unshieldMode) {
        lblSendStatus_->setText(tr(
          "Convert shielded balance to public Taproot. The daemon sends it to a fresh wallet address."));
      } else {
        lblSendStatus_->setText(tr("Send DIN publicly from transparent Taproot/P2MR funds."));
      }
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
    }
  }
  if (walletTransparentV3SendReady_ && mode != "public_transfer") {
    btnSend_->setToolTip(tr("This recovered wallet supports public transfers only"));
    if (lblSendStatus_)
      lblSendStatus_->setText(tr("This recovered wallet supports public transfers only."));
  }
  if (!walletSendReady_) {
    btnSend_->setEnabled(false);
    btnSend_->setToolTip(walletSendUnavailableReason_);
    if (btnHardwareWalletSend_) {
      btnHardwareWalletSend_->setEnabled(false);
      btnHardwareWalletSend_->setToolTip(walletSendUnavailableReason_);
    }
  }
  updateCovenantReview();
}

void MainWindow::updateCovenantReview() {
  if (!covenantReviewBox_ || !edtRecipient_ || !edtAmount_ || !cmbContractTemplate_) return;
  const QString mode = currentSendMode();
  // Private covenants bring their own controls; this review covers public ones.
  covenantReviewBox_->setVisible(mode != "private_contract");

  const QString key = cmbContractTemplate_->currentData().toString();
  const bool batch = key == "payroll";
  QList<CovenantFormPolicy::BatchRow> rows;
  if (batch && tblPayrollRecipients_) {
    for (int r = 0; r < tblPayrollRecipients_->rowCount(); ++r) {
      auto* address = tblPayrollRecipients_->item(r, 0);
      auto* amount = tblPayrollRecipients_->item(r, 1);
      rows.append({address ? address->text() : QString(), amount ? amount->text() : QString()});
    }
  }
  const auto review = CovenantFormPolicy::review(key, edtRecipient_->text(), edtAmount_->text(), rows,
                                                 isTransparentDineroAddress);
  const QString none = QString::fromUtf8("\xE2\x80\x94");
  const auto din = [](qint64 una) { return CovenantFormPolicy::formatUna(una) + " DIN"; };

  lblReviewTemplate_->setText(cmbContractTemplate_->currentText());
  const QString recipient = edtRecipient_->text().trimmed();
  if (batch) {
    lblReviewRecipient_->setText(review.recipients > 0 ? QString("%1 recipient(s)").arg(review.recipients) : none);
  } else {
    lblReviewRecipient_->setText(recipient.isEmpty() ? none
        : (recipient.length() > 24 ? recipient.left(12) + QString::fromUtf8("\xE2\x80\xA6") + recipient.right(8) : recipient));
    lblReviewRecipient_->setToolTip(recipient);
  }
  lblReviewDeliveredName_->setText(batch ? "Recipients receive" : "Recipient can withdraw");
  lblReviewLocked_->setText(review.lockedUna > 0 ? din(review.lockedUna) : none);
  lblReviewDelivered_->setText(review.deliveredUna > 0 ? din(review.deliveredUna) : none);

  // Same rate the create path uses: a custom rate when chosen, else the estimate.
  const bool customFee = cmbFeePreset_ && cmbFeePreset_->currentData().toInt() == -1;
  const double rate = customFee && edtFee_ && !edtFee_->text().isEmpty() ? edtFee_->text().toDouble()
                                                                         : currentEstimatedFeeRate_;
  const qint64 feeUna = rate > 0.0 ? qRound64(rate * kPublicSendEstimateVbytes) : 0;
  lblReviewFee_->setText(feeUna > 0 ? "~" + din(feeUna) : QString::fromUtf8("estimating\xE2\x80\xA6"));
  lblReviewTotal_->setText(review.lockedUna > 0 && feeUna > 0 ? "~" + din(review.lockedUna + feeUna) : none);

  if (batch) {
    lblReviewRule_->setText(tr("Funds can only go to the listed recipients, in exactly these amounts. "
                            "Everything is visible on-chain."));
  } else if (key == "timelock") {
    lblReviewRule_->setText(tr("Only the address above can receive these funds, after the lock period. "
                            "Everything is visible on-chain."));
  } else {
    lblReviewRule_->setText("Only the address above can ever receive these funds, minus the " +
                            din(CovenantFormPolicy::spendFeeUna) + " withdrawal fee. "
                            "Everything is visible on-chain.");
  }

  // Say why Create Contract is unavailable instead of leaving a greyed button.
  QStringList blockers;
  if (currentWalletName_.isEmpty()) blockers << "Create or load a wallet first";
  else if (walletRescanning_) blockers << "Wait for the wallet rescan to finish";
  else if (!walletUnlocked_) blockers << "Unlock your wallet";
  else if (!walletSendReady_) blockers << walletSendUnavailableReason_;
  else if (walletTransparentV3SendReady_) blockers << "Recovered wallet supports public transfers only";
  else if (sendSubmissionPending_) blockers << "Wait for the previous transaction to be sent";
  if (!review.blocker.isEmpty()) blockers << review.blocker;
  if (blockers.isEmpty()) {
    lblReviewStatus_->setText(tr("Ready. Create Contract shows a final confirmation before anything is sent."));
    lblReviewStatus_->setStyleSheet("QLabel { color: #2ecc71; padding: 8px; background: #1f2a22; border-radius: 6px; }");
  } else {
    lblReviewStatus_->setText("To continue: " + blockers.join(QString::fromUtf8(" \xC2\xB7 ")));
    lblReviewStatus_->setStyleSheet("QLabel { color: #f0b429; padding: 8px; background: #2c2618; border-radius: 6px; }");
  }
}

void MainWindow::updateWalletBalanceDisplay() {
  if (btnCopyOldWallet_) btnCopyOldWallet_->setVisible(walletIsOld_);
  if (lblBalanceScope_) {
    const bool stale = walletBalanceAccepted_ && walletBalanceUnavailable_;
    const bool limited = walletBalanceAccepted_ &&
        (!walletSendReady_ || walletTransparentV3SendReady_ || stale);
    const bool catchingUpBeforeFirstBalance = !walletBalanceAccepted_ &&
        walletBalanceUnavailable_ && walletCatchUp_.has_value();
    lblBalanceScope_->setVisible(limited || catchingUpBeforeFirstBalance);
    if (catchingUpBeforeFirstBalance) {
      lblBalanceScope_->setText(WalletCatchUp::balanceStatus(*walletCatchUp_));
    } else if (stale) {
      const QString verifiedAt = QDateTime::fromMSecsSinceEpoch(walletBalanceVerifiedAtMs_)
                                     .toUTC().toString("yyyy-MM-dd HH:mm:ss 'UTC'");
      lblBalanceScope_->setText(walletCatchUpIsProgress()
          ? QString("Last verified %1 · this node is still syncing; the balance refreshes as it catches up · Sending paused")
                .arg(verifiedAt)
          : QString("Last verified %1 · waiting for current wallet balance · Sending paused")
                .arg(verifiedAt));
    } else if (walletTransparentV3SendReady_) {
      lblBalanceScope_->setText(tr("This older wallet can hold and send public coins only."));
    } else if (limited) {
      lblBalanceScope_->setText("Balance observed · Sending paused: " + walletSendUnavailableReason_);
    }
  }
  // A refused balance cannot authorize combining cached transparent amounts
  // with later independent shielded replies. Keep the last displayed wallet
  // snapshot frozen until a new named getbalance response is accepted.
  if (walletBalanceAccepted_ && walletBalanceUnavailable_) return;
  if (!walletBalanceAccepted_) {
    // No amount from the newly selected wallet has been accepted yet. Clear
    // every visible amount so the previous wallet cannot bleed across a switch.
    const QString state = checkingRecoveredHistory_ && !walletRecoveryUnlockNeeded_
        ? tr("Checking wallet history…") : walletBalanceUnavailable_
        ? QStringLiteral("Balance unavailable") : QStringLiteral("Loading...");
    for (QLabel* label : {lblBalance_, lblTotalWalletBalance_,
                          lblTransparentTaprootBalance_, lblTransparentP2mrBalance_,
                          lblShieldedBalance_, lblOrchardBalance_, findChild<QLabel*>("lblUnconfirmed"),
                          findChild<QLabel*>("lblImmature")}) {
      if (label) label->setText(state);
    }
    // The Orchard line is an amount like the others: the previous wallet's
    // figure (and the tooltip that explained it) must not outlive the switch.
    if (lblOrchardBalance_) lblOrchardBalance_->setToolTip(QString());
    if (barPqRatio_) barPqRatio_->setValue(0);
    return;
  }
  const double transparent = std::max(0.0, cachedTransparentBalance_);
  const double p2mr = std::clamp(cachedP2mrBalance_, 0.0, transparent);
  const double taproot = std::max(0.0, transparent - p2mr);
  const double shielded = std::max(0.0, cachedShieldedBalance_);
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
  const bool orchardOffered = orchardWidget_ != nullptr;
#else
  const bool orchardOffered = false;
#endif
  const auto privateView = OrchardDisplay::walletPrivate(orchardOffered, cachedOrchard_, shielded, cachedShieldedRetired_);
  // Shielding moves money, it does not remove it: the Orchard balance is part
  // of the wallet's total as soon as the node has reported it.
  const double total = transparent + shielded + privateView.countedDin;
  const QString lockedNote = cachedShieldedRetired_ && shielded > 0.0
      ? " (includes retired, locked shielded funds)" : QString();
  // Thousands separators, as on the Overview.
  const QLocale grouped(QLocale::English);
  auto din = [&grouped](double value) { return grouped.toString(value, 'f', 8) + " DIN"; };

  if (lblBalance_) {
    lblBalance_->setText(din(total) + lockedNote);
    lblBalance_->setToolTip(walletTransparentV3SendReady_
        ? "Recovered transparent balance; only verified public sends are available."
        : walletSendReady_
        ? "Total wallet balance: public and shielded funds, including covenant-locked value."
        : "Observed wallet balance; sending is unavailable: " + walletSendUnavailableReason_);
  }
  if (lblTotalWalletBalance_) {
    lblTotalWalletBalance_->setText(din(total) + lockedNote);
  }
  if (lblTransparentTaprootBalance_) {
    lblTransparentTaprootBalance_->setText(din(taproot));
    lblTransparentTaprootBalance_->setToolTip(walletTransparentV3SendReady_
        ? "Recovered public Taproot balance; available coins can be sent publicly."
        : walletSendReady_
        ? "Public Taproot spendable balance"
        : "Observed public Taproot balance; sending is unavailable");
  }
  if (lblTransparentP2mrBalance_) {
    lblTransparentP2mrBalance_->setText(din(p2mr));
  }
  if (lblOrchardBalance_) {
    lblOrchardBalance_->setText(privateView.orchardText);
    lblOrchardBalance_->setToolTip(privateView.orchardTip);
  }
  if (lblShieldedBalance_) {
    lblShieldedBalance_->setText(privateView.showRetired ? privateView.retiredText : din(0.0));
    lblShieldedBalance_->setVisible(privateView.showRetired);
    if (lblRetiredPoolCaption_) lblRetiredPoolCaption_->setVisible(privateView.showRetired);
  }

  auto lblUnconfirmed = findChild<QLabel*>("lblUnconfirmed");
  if (lblUnconfirmed) {
    lblUnconfirmed->setText(pendingPublicText_.isEmpty() ? tr("Not reported") : pendingPublicText_);
  }

  auto lblImmature = findChild<QLabel*>("lblImmature");
  if (lblImmature) {
    lblImmature->setText(cachedMiningBalance_ == 0 ? tr("None") : din(cachedMiningBalance_));
  }

  if (barPqRatio_) {
    const double pqRatio = transparent > 0.0 ? (p2mr / transparent) : 0.0;
    barPqRatio_->setValue(static_cast<int>(std::round(pqRatio * 100.0)));
    // A nudge toward quantum-safe outputs, not an alarm: amber below half, green above.
    const QString chunkColor = pqRatio < 0.50 ? "#f0b429" : "#51cf66";
    barPqRatio_->setStyleSheet(
        "QProgressBar { border: 1px solid #343b45; border-radius: 4px; "
        "background: #1a1f27; text-align: center; color: #9fb3c8; font-size: 10px; }"
        "QProgressBar::chunk { background: " + chunkColor + "; border-radius: 3px; }");
  }
}

void MainWindow::showWalletBalanceUnavailable(bool transientCatchUp) {
  const bool firstUnavailable = !walletBalanceUnavailable_;
  walletStaleFromCatchUp_ = transientCatchUp;
  walletBalanceUnavailable_ = true;
  walletSendReady_ = false;
  walletTransparentV3SendReady_ = false;
  walletSendUnavailableReason_ = "Waiting for a current wallet balance";
  updateWalletBalanceDisplay();
  updateWalletUIState();
  if (transientCatchUp && walletBalanceAccepted_) {
    // A newly mined block can briefly make getinfo and getbalance refuse in
    // either order. Pause sending now, retry the financial read, and reserve
    // the global warning for a balance that stays stale beyond one refresh.
    if (firstUnavailable) {
      const QString wallet = currentWalletName_;
      const qint64 verifiedAt = walletBalanceVerifiedAtMs_;
      QTimer::singleShot(1500, this, [this, wallet, verifiedAt]() {
        if (rpc_ && currentWalletName_ == wallet && walletBalanceUnavailable_ &&
            walletBalanceVerifiedAtMs_ == verifiedAt)
          requestWalletBalance();
      });
      QTimer::singleShot(6000, this, [this, wallet, verifiedAt]() {
        if (currentWalletName_ == wallet && walletBalanceUnavailable_ &&
            walletBalanceVerifiedAtMs_ == verifiedAt) {
          // Still the same stale balance: warn, keeping why it is stale.
          showWalletUnavailableBanner();
          askWalletCatchUp();
        }
      });
    }
    return;
  }
  showWalletUnavailableBanner();
  askWalletCatchUp();
}

void MainWindow::showWalletUnavailableBanner() {
  if (!lblErrorMessage_ || !walletBalanceUnavailable_) return;
  // While the node itself is far behind, each new block makes the wallet
  // catch up again; the balance line already says so. Not a warning.
  if (walletBalanceAccepted_ && walletCatchUpIsProgress()) return;
  errorMessageMethod_.clear();
  lblErrorMessage_->setText(walletRecoveryUnlockNeeded_ && !walletUnlocked_
      ? "Wallet history is incomplete. Unlock this wallet to finish recovery; sending is paused."
      : walletBalanceAccepted_
        ? "Wallet balance unavailable; showing the last verified amount. Sending paused."
        : walletCatchUp_
          ? WalletCatchUp::banner(*walletCatchUp_)
          : "Wallet balance unavailable; waiting for a complete wallet response.");
  lblErrorMessage_->setVisible(true);
}

QString MainWindow::syncProgressText(int blocks, int headers) const {
  const double progress = headers > 0 ? (blocks * 100.0) / headers : 0.0;
  QString text = QString("Syncing: %1% (%2 / %3)")
      .arg(progress, 0, 'f', 1)
      .arg(blocks)
      .arg(headers);
  // Speed over the last few minutes only; no time estimate, because it
  // changes a lot over a sync and depends mostly on the disk.
  if (const auto rate = syncRate_.BlocksPerMinute())
    text += QString(" · %1 blocks/min").arg(*rate, 0, 'f', *rate < 10.0 ? 1 : 0);
  return text;
}

bool MainWindow::nodeStillSyncing() const {
  return nodeBlocks_ >= 0 && nodeHeaders_ > nodeBlocks_ + 1;
}

bool MainWindow::walletCatchUpIsProgress() const {
  return walletStaleFromCatchUp_ && nodeStillSyncing();
}

void MainWindow::noteNodeChainHeights(int blocks, int headers) {
  const bool wasSyncing = nodeStillSyncing();
  nodeBlocks_ = blocks;
  nodeHeaders_ = headers;
  syncRate_.Add(QDateTime::currentMSecsSinceEpoch(), blocks);
  const bool syncing = nodeStillSyncing();
  if (wasSyncing == syncing || !walletBalanceAccepted_ || !walletBalanceUnavailable_ ||
      !walletStaleFromCatchUp_) return;
  updateWalletBalanceDisplay();
  if (syncing) return;
  // The node reached the tip with the wallet still stale. Give the wallet the
  // same grace as a one-block catch-up before warning.
  const QString wallet = currentWalletName_;
  const qint64 verifiedAt = walletBalanceVerifiedAtMs_;
  QTimer::singleShot(6000, this, [this, wallet, verifiedAt]() {
    if (currentWalletName_ == wallet && walletBalanceUnavailable_ &&
        walletBalanceVerifiedAtMs_ == verifiedAt)
      showWalletUnavailableBanner();
  });
}

// While a newly selected wallet's balance is refused, ask the node how far
// its catch-up has got, now and every few seconds. One request at a time.
void MainWindow::askWalletCatchUp() {
  if (!rpc_ || !walletBalanceUnavailable_ || walletBalanceAccepted_ || currentWalletName_.isEmpty()) return;
  if (!walletCatchUpTimer_) {
    walletCatchUpTimer_ = new QTimer(this);
    walletCatchUpTimer_->setInterval(5000);
    connect(walletCatchUpTimer_, &QTimer::timeout, this, &MainWindow::askWalletCatchUp);
  }
  if (!walletCatchUpTimer_->isActive()) walletCatchUpTimer_->start();
  if (walletCatchUpInFlight_) return;
  walletCatchUpInFlight_ = true;
  rpc_->call("wallet.getsyncstate");
}

// The balance was accepted, or another wallet was selected. A reply still on
// its way for the previous wallet must not be shown for the new one.
void MainWindow::forgetWalletCatchUp(bool walletChanged) {
  // The banner may be showing this wallet's progress: it goes with it.
  if (walletCatchUp_ && lblErrorMessage_ && lblErrorMessage_->text() == WalletCatchUp::banner(*walletCatchUp_)) {
    lblErrorMessage_->clear();
    lblErrorMessage_->setVisible(false);
  }
  walletCatchUp_.reset();
  if (walletCatchUpTimer_) walletCatchUpTimer_->stop();
  if (walletChanged && walletCatchUpInFlight_) walletCatchUpDiscardNext_ = true;
}

void MainWindow::refreshShieldedBalanceSummary() {
  if (!rpc_ || currentWalletName_.isEmpty()) {
    cachedShieldedBalance_ = 0.0;
    updateWalletBalanceDisplay();
    return;
  }
  if (legacyShieldedBalanceUnsupported_) return;
  rpc_->call("wallet.shieldedbalance", QJsonArray());
}

void MainWindow::refreshConfidentialWalletState() {
  if (!rpc_ || currentWalletName_.isEmpty()) {
    cachedTransparentBalance_ = 0.0;
    cachedP2mrBalance_ = 0.0;
    cachedShieldedBalance_ = 0.0;
    pendingPublicText_.clear();
    cachedMiningBalance_ = 0.0;
    updateWalletBalanceDisplay();
    return;
  }
  requestWalletBalance();
  refreshShieldedBalanceSummary();
}

void MainWindow::onNewAddress() {
  if (walletTransparentV3SendReady_) {
    if (txtValidation_) txtValidation_->setText(tr(
        "This older wallet keeps the addresses it has. For new ones, make a new wallet from it with the button under its balance."));
    return;
  }

  // Disable button to prevent double-clicks
  if (btnNewAddress_) {
    btnNewAddress_->setEnabled(false);
    btnNewAddress_->setText(tr("Generating..."));
  }

  // P2MR mode: use the direct RPC path with positional params (matches
  // onDeriveNewAddress pattern). Falls through to the same rpcResult
  // handler that refreshes the address table.
  if (currentWalletAddressMode() == "p2mr") {
    rpc_->call("wallet.getnewaddress", QJsonArray{"p2mr"});
    auto pqConn = std::make_shared<QMetaObject::Connection>();
    *pqConn = connect(rpc_, &RpcClient::rpcResult, this,
      [this, pqConn](const QString& method, const QJsonValue& result) {
        if (method != "wallet.getnewaddress") return;
        QObject::disconnect(*pqConn);
        if (result.isObject()) {
          QString addr = result.toObject().value("address").toString();
          if (!addr.isEmpty()) {
            edtAddress_->setText(addr);
            txtValidation_->setText(QString::fromUtf8(
                "Quantum-safe address generated (ML-DSA-65)"));
            rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
          }
        }
        if (btnNewAddress_) {
          btnNewAddress_->setEnabled(walletSendReady_ && !walletTransparentV3SendReady_ &&
              walletUnlocked_ && !walletRescanning_);
          updateWalletAddressModeUi();
        }
      });
    return;
  }

  connectionMgr_->call("getnewaddress", QJsonObject{},
    // Success callback
    [this](QJsonObject result) {
      QString address = result["address"].toString();
      
      if (!address.isEmpty()) {
        edtAddress_->setText(address);
        txtValidation_->setText(tr("New address generated successfully!"));
        txtValidation_->setStyleSheet("QTextEdit { color: #d6dde6; }");
        qDebug() << "MainWindow: Generated new address:" << address;
        
        // ✅ Auto-refresh the address table to show the new address
        rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
        
        // ✅ Also update mining address if empty
        if (edtMiningAddress_ && edtMiningAddress_->text().isEmpty()) {
          edtMiningAddress_->setText(address);
          qDebug() << "MainWindow: Set mining address to new address:" << address;
        }
      } else {
        txtValidation_->setText(tr("Address generation returned empty result"));
        txtValidation_->setStyleSheet("QTextEdit { color: #f59f00; }");
      }
      
      // Re-enable button
      if (btnNewAddress_) {
        btnNewAddress_->setEnabled(walletSendReady_ && !walletTransparentV3SendReady_ &&
            walletUnlocked_ && !walletRescanning_);
        updateWalletAddressModeUi();
      }
    },
    // Error callback
    [this](QString error) {
      txtValidation_->setText("Error generating address: " + error);
      txtValidation_->setStyleSheet("QTextEdit { color: #c2cad3; }");
      qWarning() << "MainWindow: Failed to generate address:" << error;
      
      // Re-enable button with error tooltip
      if (btnNewAddress_) {
        btnNewAddress_->setEnabled(walletSendReady_ && !walletTransparentV3SendReady_ &&
            walletUnlocked_ && !walletRescanning_);
        updateWalletAddressModeUi();
        btnNewAddress_->setToolTip(tr("Previous attempt failed: %1 (click to retry)").arg(error));
      }
    }
  );
}

void MainWindow::onValidateAddress() {
  if (currentWalletAddressMode() == "confidential") {
    if (txtValidation_) {
      txtValidation_->setText(tr("Private receive addresses are wallet-generated private addresses. Copy the address directly or view its underlying Taproot details above."));
    }
    return;
  }
  if (!edtAddress_->text().isEmpty()) {
    rpc_->validateAddress(edtAddress_->text());
  }
}

void MainWindow::onCopyAddress() {
  if (!edtAddress_->text().isEmpty()) {
    QApplication::clipboard()->setText(edtAddress_->text());
    txtValidation_->setText(tr("Address copied to clipboard!"));
  }
}

void MainWindow::onRefreshBlocks() {
  QString input = edtBlockHash_->text().trimmed();

  resetExplorerDetailTables();

  if (input.isEmpty()) {
    setExplorerStatus("Refreshing best block and latest blocks...");
    rpc_->getBestBlockHash();
    if (cachedHeight_ > 0) {
      updateExplorerRecentBlocks(cachedHeight_);
    }
    return;
  }

  if (explorerIsAddress(input)) {
    if (desktop_) desktop_->recordLookup(input);
    pendingExplorerAddress_ = input;
    pendingExplorerAddressBalance_ = QJsonValue();
    pendingExplorerAddressHistory_ = QJsonValue();
    pendingExplorerAddressBalanceReady_ = false;
    pendingExplorerAddressHistoryReady_ = false;
    explorerAddressBalanceAliasTried_ = false;
    explorerAddressHistoryAliasTried_ = false;
    explorerAddressScantxFallbackTried_ = false;
    setExplorerStatus(QString("Loading address %1...").arg(explorerShortValue(input, 22)));
    rpc_->call("blockchain.getaddressbalance", QJsonArray{input});
    rpc_->call("blockchain.getaddresshistory", QJsonArray{input});
    return;
  }

  bool isNumber = false;
  const int height = input.toInt(&isNumber);
  if (isNumber && height >= 0) {
    if (desktop_) desktop_->recordLookup(input);
    pendingExplorerHeightLookup_ = input;
    pendingExplorerBlockHash_.clear();
    pendingExplorerTxLookup_.clear();
    pendingExplorerTxFallbackBlockHash_.clear();
    setExplorerStatus(QString("Loading block height %1...").arg(input));
    rpc_->call("blockchain.getblockhash", QJsonArray{height});
    return;
  }

  if (explorerIsHex64(input)) {
    if (desktop_) desktop_->recordLookup(input);
    pendingExplorerTxLookup_ = input.toLower();
    pendingExplorerTxFallbackBlockHash_ = input;
    pendingExplorerTxAliasTried_ = false;
    pendingExplorerBlockHash_.clear();
    setExplorerStatus(QString("Loading transaction %1...").arg(explorerShortValue(input)));
    rpc_->call("gettransaction", QJsonArray{input});
    return;
  }

  setExplorerStatus("Enter a block height, 64-character transaction/block hash, or Dinero address.", true);
}

void MainWindow::requestWalletBalance() {
  if (!checkingRecoveredHistory_) {
    rpc_->getBalance();
    return;
  }
  // Never queue a routine balance during recovery. A slow reply could
  // otherwise replace the first verified balance after the node catches up.
  if (overviewNodeSynced_ && !walletSwitchInFlight_ && !recoveryStatusPending_ &&
      !recoveryBalancePending_ && !currentWalletName_.isEmpty()) {
    recoveryStatusPending_ = true;
    rpc_->callAs("blockchain.getsynchealth", {}, "recovery.sync");
  }
}

void MainWindow::onRpcResult(const QString& method, const QJsonValue& result) {
  // Guard: if RPC client has been destroyed (app shutting down), bail out
  if (!rpc_) return;

  if (method.startsWith(QLatin1String("mining.payout:"))) {
    handlePayoutCheck(method, result);
    return;
  }
  // A node replaying the chain can return a perfectly valid zero for
  // yesterday's tip. Wait for the scheduler, then request a new named
  // balance. Never accept a response sent before that checkpoint.
  if (method == "recovery.sync") {
    if (!recoveryStatusPending_) return;
    recoveryStatusPending_ = false;
    const auto status = result.toObject();
    const auto height = status.value("active_height").toInt(-1);
    const auto download = status.value("block_download").toObject();
    if (checkingRecoveredHistory_ && !walletSwitchInFlight_ && !recoveryBalancePending_ && height > 0 &&
        height >= nodeHeaders_ && !nodeStillSyncing() &&
        !status.value("initialblockdownload").toBool(true) &&
        download.value("is_fully_synchronized").toBool(false)) {
      recoveryBalancePending_ = true;
      rpc_->callNamedAs("wallet.getbalance", {{"include_pending_public", true}}, "recovery.balance");
    }
    return;
  }
  if (method == QLatin1String("wallet.rename")) {
    handleWalletRenamed(result.toObject());
    return;
  }

  if (method == QLatin1String("wallet.getsyncstate")) {
    walletCatchUpInFlight_ = false;
    if (walletCatchUpDiscardNext_) { walletCatchUpDiscardNext_ = false; return; }
    if (!walletBalanceUnavailable_ || walletBalanceAccepted_) { walletCatchUp_.reset(); return; }
    walletCatchUp_ = WalletCatchUp::parse(result);
    updateWalletBalanceDisplay();
    showWalletUnavailableBanner();
    return;
  }

  if (method == QLatin1String("mining.use_wallet_address")) {
    miningWalletAddressPending_ = false;
    const QString requestedWallet = miningWalletAddressRequestWallet_;
    miningWalletAddressRequestWallet_.clear();
    updateWalletUIState();
    if (walletSwitchInFlight_ || !walletUnlocked_ || currentWalletName_ != requestedWallet)
      return;

    if (!result.isArray()) {
      const QString detail = result.isObject()
          ? result.toObject().value("error").toString() : QString();
      QMessageBox::warning(this, tr("Mining Address Unavailable"),
          detail.isEmpty() ? "Could not read your wallet's addresses. Please try again."
                           : detail);
      return;
    }

    QString firstTaprootAddress;
    for (const QJsonValue& value : result.toArray()) {
      if (!value.isObject()) continue;
      const QJsonObject row = value.toObject();
      const QString address = row.value("address").toString();
      const QString label = row.value("label").toString();
      if (row.value("account").toInt(-1) != 0 ||
          row.value("change").toInt(-1) != 0 ||
          row.value("index").toInt(-1) != 0 ||
          (label == QLatin1String("shieldcoins") ||
           label == QLatin1String("consolidate") ||
           label == QLatin1String("shield_change") ||
           label == QLatin1String("consolidation")))
        continue;
      if (address.startsWith(QLatin1String("din1p")) ||
          address.startsWith(QLatin1String("tdin1p")) ||
          address.startsWith(QLatin1String("rdin1p"))) {
        firstTaprootAddress = address;
        break;
      }
    }

    if (firstTaprootAddress.isEmpty()) {
      QMessageBox::warning(this, tr("No Taproot Wallet Address"),
          tr("The wallet's first Taproot receive address is unavailable. "
          "Check the Receive tab before using this wallet for mining."));
      return;
    }
    // A user may have pasted a different address while the RPC was in flight.
    if (edtMiningAddress_ && edtMiningAddress_->text() == miningWalletAddressPriorText_)
      edtMiningAddress_->setText(firstTaprootAddress);
    return;
  }

  // A call that failed earlier has now succeeded: its error is resolved.
  if (!errorMessageMethod_.isEmpty() && method == errorMessageMethod_ && lblErrorMessage_ &&
      !(result.isObject() && result.toObject().contains(QStringLiteral("error")) &&
        !result.toObject().value(QStringLiteral("error")).isNull())) {
    lblErrorMessage_->setVisible(false);
    lblErrorMessage_->clear();
    errorMessageMethod_.clear();
  }

  // Any reply proving the active wallet is encrypted retires the Encrypt
  // action, including the setup wizard's own wallet.encrypt (issue #939).
  if (btnEncryptWallet_ && result.isObject()) {
    const auto obj = result.toObject();
    if (method == "wallet.encrypt" && !obj.contains("error") && obj.value("success").toBool(false))
      btnEncryptWallet_->setVisible(false);
    else if ((method == "wallet.getinfo" || method == "getwalletinfo" ||
              method == "wallet.open" || method == "wallet.load") &&
             !obj.contains("error") && obj.value("encrypted").isBool())
      btnEncryptWallet_->setVisible(!obj.value("encrypted").toBool());
  }

  if (method.startsWith(QLatin1String("overview.miningrewards:"))) {
    if (walletSwitchInFlight_ || method != miningRewardsReplyAlias()) return;
    if (result.isArray()) updateMiningRewards(result.toArray());
    else if (result.isObject() &&
             ((result.toObject().value("error_code").toString() == QLatin1String("wallet_balance_not_current") &&
               result.toObject().value("retryable").toBool()) ||
              result.toObject().value("error_code").toString() == QLatin1String("wallet_unlock_required")))
      showMiningRewardsWaiting();
    else showMiningRewardsUnavailable();
    return;
  }

  if (method.startsWith(QLatin1String("overview.payments:"))) {
    if (walletSwitchInFlight_ || method != recentPaymentsReplyAlias()) return;
    if (result.isArray()) updateRecentPayments(result.toArray());
    else recentPaymentsRefused(result.toObject().value("error").toString());
    return;
  }

  if (shouldIgnoreWalletScopedResult(method)) {
    qDebug() << "Ignoring wallet-scoped RPC result during wallet switch:" << method
             << "pending=" << pendingWalletOpenName_;
    return;
  }
  if (method == QLatin1String("sendmax.coins")) {
    fillMaxAmount(result);
    return;
  }

  // WebSocket discovery
  if (method == "server.getinfo") {
    if (result.isObject()) {
      auto obj = result.toObject();

      // Extract WebSocket port from result
      if (obj.contains("websocket") && obj["websocket"].isObject()) {
        auto wsObj = obj["websocket"].toObject();
        int wsPort = wsObj["port"].toInt();
        QString wsBind = wsObj["bind"].toString("127.0.0.1");

        if (wsPort > 0) {
          QString wsUrl = QString("ws://%1:%2").arg(wsBind).arg(wsPort);
          qDebug() << "MainWindow: Discovered WebSocket at" << wsUrl;

#ifdef DIN_EXPERIMENTAL_FEATURES
          // Update WebSocket URL and connect
          ws_->setServerUrl(wsUrl);
          ws_->connectToServer();
          ws_->subscribe("newblock");
          ws_->subscribe("newtx");
          ws_->subscribe("mining");
          ws_->subscribe("network");
          ws_->subscribe("mempool");
          ws_->subscribe("sync");
#endif

          return;  // Early return after handling discovery
        }
      }

      // Fallback: If discovery failed, try convention (RPC port + 3)
      qWarning() << "MainWindow: getserverinfo missing WebSocket info, using fallback";
      QString fallbackUrl = "ws://127.0.0.1:21000";  // Default WebSocket port
      qDebug() << "MainWindow: Using fallback WebSocket URL:" << fallbackUrl;

#ifdef DIN_EXPERIMENTAL_FEATURES
      ws_->setServerUrl(fallbackUrl);
      ws_->connectToServer();
      ws_->subscribe("newblock");
      ws_->subscribe("newtx");
      ws_->subscribe("mining");
      ws_->subscribe("network");
      ws_->subscribe("mempool");
      ws_->subscribe("sync");
#endif
    }
  }
  // Status bar: Daemon version (git hash is the version)
  else if (method == "rpc.version") {
    if (result.isObject()) {
      auto obj = result.toObject();
      QString hash = obj["version"].toString();
      lblDaemonVersion_->setText(QString("Core %1").arg(hash));
      lblDaemonVersion_->setStyleSheet(headerPillStyle());
      lblDaemonVersion_->setToolTip(QString("Daemon commit %1").arg(hash));
    }
  }
  // Status bar: Database health
  else if (method == "consensus.checkdb") {
    if (result.isObject()) {
      auto obj = result.toObject();
      bool healthy = obj["healthy"].toBool();
      if (healthy) {
        int tipHeight = obj["tip_height"].toInt();
        lblDbHealth_->setText(QString("DB healthy | H:%1").arg(tipHeight));
        lblDbHealth_->setStyleSheet(headerPillStyle());
        lblDbHealth_->setToolTip(tr("Database is healthy."));
      } else {
        QString error = obj["error"].toString();
        lblDbHealth_->setText(tr("DB issue"));
        lblDbHealth_->setStyleSheet(headerPillStyle());
        lblDbHealth_->setToolTip(error);
      }
    }
  }
  else if (method == "getconsensusinfo") {
    nodeReleaseHeight_ = UpgradePolicy::parseReleaseActivationHeight(result.toObject());
    evaluateUpgradeBanner();
  }
  else if (method == "blockchain.getinfo") {
    if (result.isObject()) {
      auto obj = result.toObject();
      updateStatus(obj);
      cachedHeight_ = obj["blocks"].toInt();
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
      // Orchard data changes with a block: the Orchard page reads on this.
      if (orchardWidget_) orchardWidget_->setTipHeight(static_cast<quint64>(std::max(0, cachedHeight_)));
#endif
      cachedHeaders_ = obj["headers"].toInt();
      if (networkPulse_ && cachedHeaders_ > 0) networkPulse_->setChain(cachedHeight_, cachedHeaders_);
      evaluateUpgradeBanner();
      requestMiningRewards();
      requestRecentPayments();
      overviewNodeSynced_ = cachedHeaders_ > 0 && cachedHeight_ >= cachedHeaders_;
      // The short GUI getinfo reply only supplies heights. The separate
      // sync-health reply is authoritative for IBD and scheduler completion.
      if (checkingRecoveredHistory_) requestWalletBalance();
      refreshAiStatusStrip();

      // v7 Overview: Utreexo health from blockchain info
      if (lblUtreexoHealth_) {
        int blocks = obj["blocks"].toInt();
        int headers = obj["headers"].toInt();
        bool synced = (blocks >= headers && headers > 0);
        lblUtreexoHealth_->setText(synced ? "Health: HEALTHY" : "Health: SYNCING");
        lblUtreexoHealth_->setStyleSheet(synced
            ? "QLabel { font-size: 12px; font-weight: bold; color: #2d8a4e; }"
            : "QLabel { font-size: 12px; font-weight: bold; color: #d4a017; }");
      }
      updateExplorerRecentBlocks(cachedHeight_);
    }
  } else if (method == "blockchain.getutreexocommitment") {
    if (result.isObject()) {
      const auto obj = result.toObject();
      const QString role = obj.value("validation_role").toString();
      const bool bridgeActive = obj.value("bridge_active").toBool(false);
      const bool bridgeEnabled = obj.value("bridge_enabled").toBool(false);
      const qint64 bridgePeers = static_cast<qint64>(obj.value("bridge_peer_count").toDouble());
      const qint64 verifiedHeight = static_cast<qint64>(obj.value("verified_height").toDouble());
      const qint64 leaves = static_cast<qint64>(obj.value("num_leaves").toDouble());
      const qint64 compactBytes = static_cast<qint64>(obj.value("compact_state_bytes").toDouble());
      const qint64 forestBytes = static_cast<qint64>(obj.value("forest_memory_bytes_estimate").toDouble());
      const bool fullState = obj.value("retains_full_state").toBool(true);

      if (lblUtreexoRole_) {
        QString roleText = "Full validator";
        if (role == "compact_validator") roleText = "Compact validator";
        else if (role == "proof_bridge") roleText = "Full validator";
        QString bridgeText;
        if (role == "compact_validator") {
          bridgeText = bridgePeers == 1
              ? "1 bridge connected"
              : QString("%1 bridges connected").arg(bridgePeers);
        } else {
          bridgeText = bridgeActive
              ? "Proof serving active"
              : (bridgeEnabled ? "Proof serving starting" : "Proof serving off");
        }
        lblUtreexoRole_->setText(QString("Role: %1 · %2").arg(roleText, bridgeText));
      }
      if (lblUtreexoState_) {
        lblUtreexoState_->setText(QString("Verified: %1 · UTXOs: %2")
            .arg(QLocale().toString(verifiedHeight))
            .arg(QLocale().toString(leaves)));
      }
      if (lblUtreexoStorage_) {
        const QString storageText = fullState
            ? QString("Forest: ~%1 · compact verifier: %2")
                  .arg(formatBytesText(forestBytes), formatBytesText(compactBytes))
            : QString("Compact verifier: %1 · disk savings: measuring")
                  .arg(formatBytesText(compactBytes));
        lblUtreexoStorage_->setText(storageText);
      }

      QString root = obj.value("commitment").toString();
      if (!root.isEmpty()) {
        const QString tooltip = QString("Current Utreexo commitment\n%1").arg(root);
        if (lblUtreexoHealth_) lblUtreexoHealth_->setToolTip(tooltip);
        if (lblUtreexoState_) lblUtreexoState_->setToolTip(tooltip);
      }
    }
  } else if (method == "economics.getinfo") {
    if (result.isObject()) {
      updateEconomics(result.toObject());
    }
  } else if (method == "economics.getsupply") {
    if (result.isObject()) {
      auto obj = result.toObject();
      QString issued = overviewDinText(obj.value("total_issued_din"));
      if (issued.isEmpty()) {
        issued = overviewDinText(obj.value("current_supply_din"));
      }
      if (issued.isEmpty()) {
        issued = overviewDinTextFromUna(obj.value("total_issued_una"));
      }

      if (!issued.isEmpty()) {
        const QString hardCap = overviewDinText(obj.value("hard_cap_din"));
        lblSupply_->setText(hardCap.isEmpty()
            ? QString("Supply: %1 DIN").arg(issued)
            : QString("Supply: %1 / %2 DIN").arg(issued, hardCap));
        lblSupply_->setToolTip(
            QString("Issued supply from economics.getsupply.\nHeight: %1\nReward: %2 DIN\nPolicy: %3")
                .arg(obj.value("height").toVariant().toString(),
                     obj.value("current_block_reward_din").toString("-"),
                     obj.value("monetary_policy").toString("PoW mining")));
        if (lblExplorerSupply_) {
          lblExplorerSupply_->setText(issued + " DIN");
        }
      } else {
        qWarning() << "getsupply missing issued supply fields";
        lblSupply_->setText(tr("Supply: unavailable"));
      }
    }
  } else if (method == "wallet.getnewaddress") {
    QString addr = result.toString();
    if (addr.isEmpty() && result.isObject()) {
      addr = result.toObject()["address"].toString();
    }
    updateWallet(addr);
  } else if (method == "wallet.validateaddress") {
    if (result.isObject()) {
      auto obj = result.toObject();
      QJsonDocument doc(obj);
      txtValidation_->setText(doc.toJson(QJsonDocument::Indented));
    }
  } else if (method == "wallet.getbalance" || method == "recovery.balance") {
    const bool afterSync = method == "recovery.balance";
    if (afterSync && !recoveryBalancePending_) return;
    if (afterSync) recoveryBalancePending_ = false;
    if (checkingRecoveredHistory_ && (!afterSync || !overviewNodeSynced_ || nodeStillSyncing())) return;
    // A successful reply must identify the wallet it was read from. A reply
    // from the previously selected wallet may arrive after a switch completes.
    if (result.isObject()) {
      auto obj = result.toObject();
      const auto replyWallet = obj.value("walletname");
      if (replyWallet.isString() && replyWallet.toString() != currentWalletName_) {
        return;
      }
      if (obj.contains("error") || !replyWallet.isString() ||
          !obj.value("confirmed").isDouble() ||
          !obj.value("unconfirmed").isDouble() || !obj.value("immature").isDouble()) {
        showWalletBalanceUnavailable();
        return;
      }
      if (checkingRecoveredHistory_) {
        // A recovered legacy wallet can permanently be transparent-only.
        // Core certifies that precise amount at the selected tip even though
        // the whole-wallet flag stays false. Keep Core's scope and send gate.
        const auto whole = obj.value("whole_wallet_ready");
        const auto ready = obj.value("send_ready");
        const bool verifiedTransparent = whole.isBool() && !whole.toBool() &&
            obj.value("wallet_scope").toString() == "legacy_transparent_only" &&
            obj.value("balance_scope").toString() == "transparent_current_tip" &&
            ready.isBool() && (!ready.toBool() ||
                obj.value("send_scope").toString() == "transparent_recovered_v3");
        if (replyWallet.toString().isEmpty() ||
            (!whole.isUndefined() && !whole.toBool() && !verifiedTransparent)) return;
        checkingRecoveredHistory_ = false;
      }
      const bool recoveringFromLockedWallet = walletRecoveryUnlockNeeded_;
      forgetWalletCatchUp(false);
      walletBalanceAccepted_ = true;
      walletBalanceUnavailable_ = false;
      walletStaleFromCatchUp_ = false;
      walletRecoveryUnlockNeeded_ = false;
      walletBalanceVerifiedAtMs_ = QDateTime::currentMSecsSinceEpoch();
      const auto sendReady = obj.value("send_ready");
      walletSendReady_ = sendReady.isUndefined() ||
          (sendReady.isBool() && sendReady.toBool());
      walletTransparentV3SendReady_ = walletSendReady_ &&
          obj.value("send_scope").toString() == "transparent_recovered_v3";
      walletIsOld_ = obj.value("wallet_scope").toString() == "legacy_transparent_only";
      const QString sendScope = obj.value("send_scope").toString();
      const bool nativeOrTransparentOnly =
          sendScope == "transparent_native_v3" ||
          obj.value("wallet_scope").toString() == "legacy_transparent_only" ||
          obj.value("send_unavailable_code").toString() == "wallet_native_send_unavailable_on_v3";
      if (nativeOrTransparentOnly) legacyShieldedBalanceUnsupported_ = true;
      else if (!sendScope.isEmpty() || obj.contains("wallet_scope"))
        legacyShieldedBalanceUnsupported_ = false;
      if (legacyShieldedBalanceUnsupported_) cachedShieldedBalance_ = 0.0;
      walletSendUnavailableReason_ = walletSendReady_ ? QString() :
          obj.value("send_unavailable_reason").toString(
              "Sending is unavailable for this wallet");
      if (lblErrorMessage_ &&
          (lblErrorMessage_->text().startsWith("Wallet balance unavailable;") ||
           lblErrorMessage_->text().startsWith("Wallet history is incomplete."))) {
        lblErrorMessage_->setVisible(false);
      }
      if (lblErrorMessage_) {
        // An error that is shown keeps the line; the next balance asks again.
        const QString notice = tr("Public coins may be missing from this balance.");
        const bool shown = lblErrorMessage_->text() == notice;
        if (!obj.value("public_coins_incomplete").toBool()) {
          if (shown) {
            lblErrorMessage_->clear();
            lblErrorMessage_->setToolTip(QString());
            lblErrorMessage_->setVisible(false);
          }
        } else if (shown || lblErrorMessage_->isHidden()) {
          errorMessageMethod_.clear();
          lblErrorMessage_->setText(notice);
          lblErrorMessage_->setToolTip(restoreNeedsFullHistoryText());
          lblErrorMessage_->setVisible(true);
        }
      }
      if (recoveringFromLockedWallet && lblConnectionStatus_ &&
          lblConnectionStatus_->text().startsWith("Wallet selected;"))
        lblConnectionStatus_->setText(tr("Wallet selected; balance current"));
      double confirmed = obj["confirmed"].toDouble();
      double unconfirmed = obj["unconfirmed"].toDouble();
      double immature = obj["immature"].toDouble();
      cachedBalance_ = confirmed;  // Cache confirmed-only for AI status strip
      cachedTransparentBalance_ = confirmed;
      // This node's pending transactions can include both wallet inputs and
      // change. Never add the signed effect to an overlapping stored balance.
      pendingPublicText_.clear();
      const auto count = obj.value("pending_public_count").toInteger(-1);
      const auto delta = obj.value("pending_public_delta_una").toInteger(INT64_MIN);
      if (count == 0 && delta == 0) {
        pendingPublicText_ = tr("None");
      } else if (count > 0 && delta != INT64_MIN) {
        const auto magnitude = qAbs(delta);
        pendingPublicText_ = delta == 0 ? tr("Net zero") :
            QStringLiteral("%1%2.%3 DIN").arg(delta > 0 ? "+" : "-")
                .arg(QLocale(QLocale::English).toString(magnitude / 100000000))
                .arg(magnitude % 100000000, 8, 10, QChar('0'));
      } else if (!obj.contains("pending_public_delta_una") &&
                 !obj.contains("pending_public_count") && unconfirmed != 0) {
        // Older daemons report stored pending outputs only.
        pendingPublicText_ = (unconfirmed > 0 ? QStringLiteral("+") : QString()) +
            QLocale(QLocale::English).toString(unconfirmed, 'f', 8) + " DIN";
      }
      cachedMiningBalance_ = immature;
      cachedP2mrBalance_ = obj.contains("pq_balance_din")
          ? obj["pq_balance_din"].toDouble()
          : 0.0;
      refreshAiStatusStrip();
      updateWalletBalanceDisplay();
      updateWalletUIState();

      // v7 Overview tab: update PQ status from getbalance response
      if (obj.contains("pq_ratio") && lblPqOverviewRatio_) {
        double pqRatio = obj["pq_ratio"].toDouble();
        double pqDin   = obj["pq_balance_din"].toDouble();
        lblPqOverviewRatio_->setText(QString("PQ Ratio: %1%").arg(
            static_cast<int>(pqRatio * 100)));
        if (pqRatio >= 0.50) {
          lblPqOverviewRatio_->setStyleSheet("QLabel { font-size: 12px; font-weight: bold; color: #2d8a4e; }");
        } else if (pqRatio >= 0.10) {
          lblPqOverviewRatio_->setStyleSheet("QLabel { font-size: 12px; font-weight: bold; color: #d4a017; }");
        } else {
          lblPqOverviewRatio_->setStyleSheet("QLabel { font-size: 12px; font-weight: bold; color: #c0392b; }");
        }
        if (lblPqOverviewUtxos_) {
          lblPqOverviewUtxos_->setText(QString("P2MR: %1 DIN").arg(pqDin, 0, 'f', 2));
        }
      }

      // Phase 35: Display multi-asset balances (Taproot assets)
      auto lblAssets = findChild<QLabel*>("lblAssets");
      if (lblAssets && obj.contains("assets")) {
        auto assetsObj = obj["assets"].toObject();
        if (assetsObj.isEmpty()) {
          lblAssets->setText("");  // No assets
          lblAssets->setVisible(false);
        } else {
          QStringList assetLines;
          for (auto it = assetsObj.begin(); it != assetsObj.end(); ++it) {
            QString assetId = it.key();
            double amount = it.value().toDouble();
            // Truncate asset ID for display (first 8 + last 4 chars)
            QString shortId = assetId.length() > 16
                ? assetId.left(8) + "..." + assetId.right(4)
                : assetId;
            assetLines << QString("%1: %2").arg(shortId).arg(amount, 0, 'f', 4);
          }
          lblAssets->setText("Assets: " + assetLines.join(" | "));
          lblAssets->setVisible(true);
        }
      } else if (lblAssets) {
        lblAssets->setText("");  // No assets field in response
        lblAssets->setVisible(false);
      }
    } else {
      // Scalar replies have no wallet identity and cannot be correlated after
      // a wallet switch. Require the named object reply from the paired node.
      showWalletBalanceUnavailable();
    }
  } else if (method == "wallet.shieldedbalance") {
    if (result.isObject()) {
      const auto obj = result.toObject();
      const QString innerError = obj.value("error").toString();
      const auto replyWallet = obj.value("walletname");
      if (replyWallet.isString() && replyWallet.toString() != currentWalletName_) return;
      if (walletBalanceUnavailable_) return;
      if (innerError == "shielded_not_active") {
        // The pre-activation reply has no wallet identity. A late reply from
        // the previous wallet must not erase the newly selected one's amount.
        if (!replyWallet.isString()) return;
        cachedShieldedBalance_ = 0.0;
        cachedShieldedRetired_ = false;
      } else if (innerError.isEmpty()) {
        if (!replyWallet.isString()) return;
        bool amountOk = false;
        const qint64 balanceUna = obj.value("balance_una").toVariant().toLongLong(&amountOk);
        if (!amountOk || balanceUna < 0) return;
        cachedShieldedBalance_ = static_cast<double>(balanceUna) / 100000000.0;
        cachedShieldedRetired_ = !obj.value("spend_enabled").toBool(false) &&
            obj.value("spend_disabled_reason").toString().contains("retired", Qt::CaseInsensitive);
      }
      updateWalletBalanceDisplay();
    }
  } else if (method == "wallet.gettotalbalance") {
    if (result.isObject()) {
      if (walletBalanceUnavailable_) return;
      const auto obj = result.toObject();
      const auto replyWallet = obj.value("walletname");
      if (!replyWallet.isString() || replyWallet.toString() != currentWalletName_) return;
      const auto amount = obj.contains("total_balance")
          ? obj.value("total_balance") : obj.value("total");
      if (obj.contains("error") || !amount.isDouble()) return;
      const auto transparent = obj.value("transparent").toObject();
      const double total = amount.toDouble();
      if (lblTotalWalletBalance_) {
        const QString lockedNote = cachedShieldedRetired_ && cachedShieldedBalance_ > 0.0
            ? " (includes retired, locked shielded funds)" : QString();
        lblTotalWalletBalance_->setText(QString("%1 DIN").arg(total, 0, 'f', 8) + lockedNote);
      }
    }
  } else if (method == "wallet.rescanblockchain") {
    if (result.isObject()) {
      const auto obj = result.toObject();
      const bool success = obj.value("success").toBool(false);
      if (success) {
        clearSafeModeRescanRetry();
        // Rescan finished (or started, depending on daemon mode). Refresh wallet data.
        walletRescanning_ = false;
        updateWalletUIState();
        if (lblSyncProgress_) {
          lblSyncProgress_->setText(tr("Wallet scan complete"));
        }
        requestWalletBalance();
        rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
        rpc_->call("wallet.listunspent", QJsonArray());
        rpc_->call("wallet.getrestorestatus", QJsonArray());  // a full rescan may finish a restore
      } else {
        const QString error = obj.value("error").toString("Unknown error");
        if (isRescanSafeModeError(error)) {
          walletRescanning_ = true;
          updateWalletUIState();
          scheduleSafeModeRescanRetry(error);
          return;
        }
        clearSafeModeRescanRetry();
        walletRescanning_ = false;
        updateWalletUIState();
        QMessageBox::warning(this, tr("Wallet Scan Failed"),
          QString("Wallet restore succeeded, but blockchain scan failed:\n\n%1\n\n"
                  "You can retry with RPC method wallet.rescanblockchain.")
            .arg(error));
      }
    }
  } else if (method == "wallet.sendtoaddress" || method == "sendtoaddress") {
    sendSubmissionPending_ = false;
    // Handle sendtoaddress response.
    // New daemon behavior: signs + submits and returns txid/status directly.
    // Legacy behavior: may return tx_hex for a second broadcast step.
    if (result.isObject()) {
      auto obj = result.toObject();
      QString txHex = obj["tx_hex"].toString();
      QString txid = obj["txid"].toString();
      QString status = obj["status"].toString();
      bool accepted = obj["accepted"].toBool(true);
      QString rejectReason = obj["reject_reason"].toString();
      QString error = obj["error"].toString();
      
      if (btnSend_) {
        btnSend_->setEnabled(true);
        btnSend_->setText(tr("Send transaction"));
        updateSendModeUi();
      }
      
      if (!error.isEmpty()) {
        // Phase 6: Release reservation on error
        if (changeAddrMgr_ && !activeReservationId_.isEmpty()) {
          changeAddrMgr_->release(activeReservationId_);
          activeReservationId_.clear();
        }
        if (isInputUtxoMissingError(error)) {
          handleSpendInputMissing(error);
        } else {
          lblSendStatus_->setText(QString("Error: %1").arg(error));
          lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        }
      } else if (!txid.isEmpty() || status == "signed_and_submitted") {
        if (!accepted) {
          // Phase 6: Release reservation on rejection
          if (changeAddrMgr_ && !activeReservationId_.isEmpty()) {
            changeAddrMgr_->release(activeReservationId_);
            activeReservationId_.clear();
          }
          QString reason = rejectReason.isEmpty() ? "Transaction rejected by mempool policy" : rejectReason;
          if (isInputUtxoMissingError(reason)) {
            handleSpendInputMissing(reason);
          } else {
            lblSendStatus_->setText(QString("Broadcast failed: %1").arg(reason));
            lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
          }
          return;
        }

        // Phase 6: Mark reservation used on success, trust backend change_address
        QString reservationId = activeReservationId_;
        if (changeAddrMgr_ && !reservationId.isEmpty()) {
          changeAddrMgr_->markUsed(reservationId);
          activeReservationId_.clear();
        }

        // Phase 4: Create tracked transaction from enhanced response
        {
          TrackedTransaction tracked;
          tracked.txid = txid;
          tracked.isIncoming = false;
          tracked.address = edtRecipient_ ? edtRecipient_->text().trimmed() : QString();
          tracked.amountUna = static_cast<qint64>(
              (edtAmount_ ? edtAmount_->text().toDouble() : 0.0) * 1e8);
          tracked.status = TxStatus::Pending;
          tracked.createdAt = QDateTime::currentDateTimeUtc();
          tracked.changeAddress = obj["change_address"].toString();
          tracked.changeAmountUna = obj["change_amount_una"].toVariant().toLongLong();
          tracked.feePaidUna = obj["fee_paid_una"].toVariant().toLongLong();
          tracked.reservationId = reservationId;

          QJsonArray selectedInputs = obj["selected_inputs"].toArray();
          for (const auto& inp : selectedInputs) {
            QJsonObject inpObj = inp.toObject();
            QString outpoint = QString("%1:%2")
                .arg(inpObj["txid"].toString())
                .arg(inpObj["vout"].toInt());
            tracked.selectedInputOutpoints.append(outpoint);
            tracked.selectedInputAmountsUna[outpoint] =
                inpObj["amount_una"].toVariant().toLongLong();
          }

          txTracker_->trackSend(tracked);
        }

        lblSendStatus_->setText(tr("Transaction sent successfully!"));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; font-weight: 600; }");

        if (txtSendResult_) {
          txtSendResult_->setHtml(QString(
            "<b>Transaction Broadcast Successfully</b><br><br>"
            "<b>Transaction ID:</b><br>"
            "<span style='font-family: monospace; font-size: 11px;'>%1</span><br><br>"
            "<b>Status:</b> Pending confirmation<br>"
            "<b>Recipient:</b> %2<br>"
            "<b>Amount:</b> %3 DIN<br><br>"
            "<i>Your transaction has been broadcast to the network. "
            "It will appear in your transaction history once confirmed.</i>"
          ).arg(txid).arg(edtRecipient_ ? edtRecipient_->text() : "").arg(edtAmount_ ? edtAmount_->text() : ""));
        }

        // Clear form
        if (edtRecipient_) edtRecipient_->clear();
        if (edtAmount_) edtAmount_->clear();

        // Refresh wallet state
        refresh();
      } else if (!txHex.isEmpty()) {
        // Legacy daemon path: created transaction and requires explicit broadcast.
        lblSendStatus_->setText(tr("Transaction created and signed! Broadcasting..."));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        
        // Broadcast the transaction
        rpc_->sendRawTransaction(txHex);
      }
    }
  } else if (method == "wallet.transfer" || method == "wallet.unshield" || method == "wallet.shield") {
    if (result.isObject()) {
      const auto obj = result.toObject();
      const QString error = obj.value("error").toString();
      const QString txid = obj.value("txid").toString();

      if (btnSend_) {
        btnSend_->setEnabled(true);
        updateSendModeUi();
      }

      if (!error.isEmpty()) {
        const QString detail = obj.value("error_message").toString(error);
        if (lblSendStatus_) {
          lblSendStatus_->setText(QString("Error: %1").arg(detail));
          lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        }
        return;
      }

      const bool unshield = method == "wallet.unshield";
      const bool shieldTo = method == "wallet.shield";
      if (lblSendStatus_) {
        lblSendStatus_->setText(unshield
            ? "Converted shielded balance to public Taproot."
            : shieldTo
            ? "Sent to shielded address."
            : "Private spend submitted.");
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; font-weight: 600; }");
      }

      if (txtSendResult_) {
        const QString recipientLine = unshield
            ? QString("<b>Public address:</b> %1<br>").arg(obj.value("recipient_address").toString("fresh wallet Taproot address"))
            : shieldTo
            ? QString("<b>Shielded recipient:</b> %1<br>").arg(edtRecipient_ ? edtRecipient_->text().toHtmlEscaped() : QString())
            : QString("<b>Private recipient:</b> %1<br>").arg(edtRecipient_ ? edtRecipient_->text().toHtmlEscaped() : QString());
        txtSendResult_->setHtml(QString(
          "<b>%1</b><br><br>"
          "<b>Transaction ID:</b><br>"
          "<span style='font-family: monospace; font-size: 11px;'>%2</span><br><br>"
          "%3"
          "<b>Amount:</b> %4 DIN<br>"
          "<b>Fee:</b> 0.00001000 DIN<br><br>"
          "<i>%5</i>"
        ).arg(unshield ? "Convert to Public Submitted" : shieldTo ? "Send to Shielded Submitted" : "Private Spend Submitted",
              txid.toHtmlEscaped(),
              recipientLine,
              edtAmount_ ? edtAmount_->text().toHtmlEscaped() : QString(),
              unshield ? "The output is now transparent/public once confirmed."
                       : shieldTo ? "The transparent balance is now shielded at the destination once confirmed."
                       : "Amounts and sender remain shielded on-chain."));
      }

      if (edtRecipient_) edtRecipient_->clear();
      if (edtAmount_) edtAmount_->clear();
      refreshShieldedBalanceSummary();
      refresh();
    }
  } else if (method == "wallet.sendrawtransaction" || method == "sendrawtransaction") {
    // Handle broadcast response
    if (result.isObject()) {
      auto obj = result.toObject();
      QString txid = obj["txid"].toString();
      QString error = obj["error"].toString();

      if (pendingHardwareWalletSend_.active && error.isEmpty() && !txid.isEmpty()) {
        // Hardware-wallet broadcasts raised from the dedicated widget are
        // completed via transactionBroadcasted() so the send flow can reuse
        // the linked recipient/amount context without double-rendering here.
        return;
      }
      
      if (!error.isEmpty()) {
        if (isInputUtxoMissingError(error)) {
          handleSpendInputMissing(error);
        } else {
          lblSendStatus_->setText(QString("Broadcast failed: %1").arg(error));
          lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        }
      } else if (!txid.isEmpty()) {
        lblSendStatus_->setText(tr("Transaction sent successfully!"));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; font-weight: 600; }");
        
        if (txtSendResult_) {
          txtSendResult_->setHtml(QString(
            "<b>Transaction Broadcast Successfully</b><br><br>"
            "<b>Transaction ID:</b><br>"
            "<span style='font-family: monospace; font-size: 11px;'>%1</span><br><br>"
            "<b>Status:</b> Pending confirmation<br>"
            "<b>Recipient:</b> %2<br>"
            "<b>Amount:</b> %3 DIN<br><br>"
            "<i>Your transaction has been broadcast to the network. "
            "It will appear in your transaction history once confirmed.</i>"
          ).arg(txid).arg(edtRecipient_ ? edtRecipient_->text() : "").arg(edtAmount_ ? edtAmount_->text() : ""));
        }
        
        // Clear form
        if (edtRecipient_) edtRecipient_->clear();
        if (edtAmount_) edtAmount_->clear();
        
        // Refresh balance
        refresh();
      }
    }
  } else if (method == "estimatesmartfee") {
    // Phase 35: Handle fee estimation response
    if (result.isObject()) {
      auto obj = result.toObject();
      double feeRate = obj["feerate"].toDouble(0.0);
      int confTarget = obj["conf_target"].toInt(6);
      bool fallback = obj["using_fallback"].toBool(false);
      QString errors = obj["errors"].toString();

      if (lblEstimatedFee_ && feeRate > 0) {
        // feeRate is in DIN/kB, convert to una/vB for display
        // DIN/kB * 1e8 / 1000 = una/vB
        double unaPerVb = feeRate * 1e8 / 1000.0;

        // Estimate total fee for typical tx (250 vB)
        double estTotalFee = unaPerVb * 250.0 / 1e8;  // Back to DIN

        QString feeText = QString("Est: %1 una/vB (~%2 DIN)")
            .arg(unaPerVb, 0, 'f', 1)
            .arg(estTotalFee, 0, 'f', 8);

        if (fallback) {
          feeText += " [fallback]";
        }

        lblEstimatedFee_->setText(feeText);
        lblEstimatedFee_->setStyleSheet("QLabel { color: #cfd6de; font-size: 11px; }");
      } else if (lblEstimatedFee_) {
        // No fee estimate available
        QString msg = errors.isEmpty() ? "Insufficient data" : errors;
        lblEstimatedFee_->setText("Est: " + msg);
        lblEstimatedFee_->setStyleSheet("QLabel { color: #b4bec9; font-size: 11px; }");
      }
    }
  } else if (method == "blockchain.getbestblockhash") {
    QString hash = result.toString();
    if (lblBestBlock_) {
      lblBestBlock_->setText("Best Block: " + explorerShortValue(hash));
      lblBestBlock_->setToolTip(hash);
    }
    setExplorerStatus("Best block refreshed.");
  } else if (method == "blockchain.getblock") {
    if (result.isObject()) {
      const QJsonObject block = result.toObject();
      const QString hash = block.value("hash").toString();
      const bool recentOnly =
          explorerRecentBlockRows_.contains(hash) && pendingExplorerBlockHash_.isEmpty();
      const bool mainDetail = !recentOnly && (pendingExplorerBlockHash_.isEmpty() || hash == pendingExplorerBlockHash_);
      displayExplorerBlock(block, mainDetail);
      if (mainDetail) {
        pendingExplorerBlockHash_.clear();
      }
    } else {
      updateExplorer(result);
    }
  } else if (method == "blockchain.getblockhash") {
    QString hash = result.toString();
    if (pendingExplorerRecentHeight_ >= 0) {
      const int row = explorerRecentBlockRows_.value(QString::number(pendingExplorerRecentHeight_), -1);
      if (row >= 0 && tblRecentBlocks_) {
        auto* item = explorerItem(explorerShortValue(hash), hash);
        item->setData(Qt::UserRole, hash);
        tblRecentBlocks_->setItem(row, 1, item);
      }
      explorerRecentBlockRows_.insert(hash, row);
      pendingExplorerRecentHeight_ = -1;
      if (!hash.isEmpty()) {
        rpc_->call("blockchain.getblock", QJsonArray{hash, 1});
      } else {
        requestNextExplorerRecentBlock();
      }
    } else if (!pendingExplorerHeightLookup_.isEmpty()) {
      pendingExplorerBlockHash_ = hash;
      pendingExplorerHeightLookup_.clear();
      if (!hash.isEmpty()) {
        rpc_->call("blockchain.getblock", QJsonArray{hash, 1});
      }
    } else if (!hash.isEmpty()) {
      pendingExplorerBlockHash_ = hash;
      rpc_->call("blockchain.getblock", QJsonArray{hash, 1});
    }
  } else if (method == "gettransaction" || method == "mempool.gettransaction") {
    if (result.isObject()) {
      displayExplorerTransaction(result.toObject());
    }
  } else if (method == "blockchain.getaddressbalance" || method == "getaddressbalance") {
    pendingExplorerAddressBalance_ = result;
    pendingExplorerAddressBalanceReady_ = true;
    if (pendingExplorerAddressHistoryReady_) {
      displayExplorerAddress();
    }
  } else if (method == "blockchain.getaddresshistory" || method == "getaddresshistory") {
    pendingExplorerAddressHistory_ = result;
    pendingExplorerAddressHistoryReady_ = true;
    if (pendingExplorerAddressBalanceReady_) {
      displayExplorerAddress();
    }
  } else if (method == "blockchain.scantxoutset") {
    if (result.isObject()) {
      displayAddressResult(result.toObject());
    }
  } else if (method == "blockchain.getblockcount") {
    int height = result.toInt();
    lblHeight_->setText(QString("Height: %1").arg(height));
    if (lblExplorerHeight_) {
      lblExplorerHeight_->setText(explorerIntegerText(height));
    }
    updateExplorerRecentBlocks(height);
    // Update connection status to green when we get a successful response
    lblConnectionStatus_->setText(tr("Connected"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
  } else if (method == "blockchain.getmininginfo") {
    if (result.isObject()) {
      auto mobj = result.toObject();
      updateMining(mobj);
      setOverviewNetworkHashrate(
        mobj["networkhashps"].toDouble(0.0),
        "Estimated network hashrate from blockchain.getmininginfo");
      if (lblExplorerHashrate_) {
        lblExplorerHashrate_->setText(formatHashrateText(mobj["networkhashps"].toDouble(0.0)));
      }
      // Cache for AI status strip
      cachedMiningActive_ = mobj["mining"].toBool();
      cachedNetworkHashrate_ = mobj["networkhashps"].toDouble(0.0);
      refreshAiStatusStrip();
    }
  }
  // Phase X.1: CPU Stats Integration
  else if (method == "node.getcpustats") {
    if (result.isObject()) {
      auto obj = result.toObject();

      // Update CPU usage with real data (not simulated!)
      if (cpuProgressBar_ && lblCpuUsage_) {
        double cpuLoad = obj["cpu_load_percent"].toDouble(0.0);
        int cpuUsage = static_cast<int>(cpuLoad);
        cpuProgressBar_->setValue(cpuUsage);
        lblCpuUsage_->setText(QString("%1%").arg(cpuUsage));

        // Update progress bar color based on status
        QString status = obj["status"].toString("OK");
        QString color = "#3a4048"; // Neutral for OK
        if (status == "WARNING") {
          color = "#4a4f57";
        } else if (status == "CRITICAL") {
          color = "#525760";
        } else if (status == "EXHAUSTED") {
          color = "#5a606a";
        }
        cpuProgressBar_->setStyleSheet(chromeProgressBarStyle(color));
      }

      updateOverviewCpuTelemetry(obj);
      updateOverviewGpuTelemetry(obj.value("gpu").toObject());

      // TODO Phase X.1.1: Add timeout stats display
      // auto scriptStats = obj["script_validation"].toObject();
      // auto blockStats = obj["block_validation"].toObject();
      // auto sigStats = obj["signature_verification"].toObject();
    }
  }
  // Phase X.1: Resource Pressure Monitoring
  else if (method == "node.getresourcepressure") {
    if (result.isObject()) {
      auto obj = result.toObject();

      // Phase X.2: Display disk warnings in alerts
      QString diskStatus = obj["disk"].toString("OK");
      QString overallStatus = obj["overall"].toString("OK");

      if (diskStatus == "CRITICAL" || diskStatus == "FULL") {
        if (txtAlerts_) {
          QString alertMsg = QString("Disk space %1 - Check available storage")
            .arg(diskStatus == "FULL" ? "FULL" : "CRITICAL");
          txtAlerts_->append(alertMsg);
        }
      }

      // TODO Phase X.1.2: Add resource health traffic light display
      // QString cpuStatus = obj["cpu"].toString("OK");
      // QString memoryStatus = obj["memory"].toString("OK");
      // 🟢 OK / 🟡 WARNING / 🔴 CRITICAL / ⚫ EXHAUSTED
    }
  }
  // Phase X.2: Disk Space Monitoring
  else if (method == "node.getdiskstats") {
    if (result.isObject()) {
      auto obj = result.toObject();

      // Extract disk space information
      qint64 totalBytes = obj["total_bytes"].toVariant().toLongLong();
      qint64 availableBytes = obj["available_bytes"].toVariant().toLongLong();
      double usagePercent = obj["usage_percent"].toDouble(0.0);
      double availablePercent = obj["available_percent"].toDouble(100.0);
      QString status = obj["status"].toString("OK");

      // Log disk stats for monitoring (Phase X.2.1: Add disk widgets later)
      if (status != "OK") {
        qDebug() << "⚠️ Disk Status:" << status
                 << "| Used:" << QString::number(usagePercent, 'f', 1) << "%"
                 << "| Available:" << QString::number(availableBytes / (1024.0 * 1024 * 1024), 'f', 2) << "GB";
      }

      // TODO Phase X.2.1: Add dedicated disk space widgets
      // - QProgressBar for disk usage
      // - QLabel showing available space in GB
      // - Color coding: green (OK), yellow (LOW), orange (CRITICAL), red (FULL)
    }
  }
  // Utreexo proof-service stats
  else if (method == "blockchain.getutreexocachestats") {
    if (result.isObject()) {
      auto obj = result.toObject();
      cachedBridgeActive_ = obj["bridge_enabled"].toBool();
      cachedProofCacheEntries_ =
          obj["block_cache_entries"].toInt() + obj["tx_cache_entries"].toInt();
      refreshAiStatusStrip();
      updateBridgeTab(obj);
    }
  }
  // Phase X.3: Enhanced Wallet Sync Status
  else if (method == "wallet.getsyncstatus") {
    if (result.isObject()) {
      auto obj = result.toObject();

      // Extract comprehensive sync information
      QString phase = obj["phase"].toString("unknown");
      QString phaseName = obj["phase_name"].toString("Unknown");
      QString progressPercent = obj["overall_progress_percent"].toString("0.0%");
      QString etaFormatted = obj["eta_formatted"].toString("Estimating...");
      // Wallet delivery progress is a different measure from the node's
      // block/header progress. The Overview node labels are owned by
      // blockchain.getinfo, so asynchronous wallet replies cannot replace a
      // real chain percentage with an unrelated value or a false "synced".

      // Extract slow reason information
      if (obj.contains("slow_reason") && obj["slow_reason"].isObject()) {
        auto slowReason = obj["slow_reason"].toObject();
        QString reason = slowReason["reason"].toString("none");
        QString description = slowReason["description"].toString("");
        QString suggestion = slowReason["suggestion"].toString("");

        // Show slow reason in alerts if not "none"
        if (reason != "none" && !description.isEmpty()) {
          if (txtAlerts_) {
            QString alertMsg = QString("Sync: %1 - %2").arg(description).arg(suggestion);
            // Only append if not already shown (avoid spam)
            QString currentAlerts = txtAlerts_->toPlainText();
            if (!currentAlerts.contains(description)) {
              txtAlerts_->append(alertMsg);
            }
          }
        }
      }

      // Log comprehensive sync status for debugging
      qDebug() << "Phase X.3 Sync Status:" << phase << "|" << progressPercent << "| ETA:" << etaFormatted;
    }
  }
  // Phase X.3: Reorg Detection
  else if (method == "wallet.getreorginfo") {
    if (result.isObject()) {
      auto obj = result.toObject();

      bool inProgress = obj["in_progress"].toBool(false);
      int depth = obj["depth"].toInt(0);
      int affectedTxs = obj["affected_transactions"].toInt(0);

      // Show reorg alert if in progress
      if (inProgress && depth > 0) {
        if (txtAlerts_) {
          QString alertMsg = QString("Reorg detected! Depth: %1 blocks, Affected txs: %2")
            .arg(depth).arg(affectedTxs);
          txtAlerts_->append(alertMsg);
        }
        qWarning() << "Phase X.3: Reorg in progress - Depth:" << depth << "Affected:" << affectedTxs;
      }
    }
  }
  // Phase X.4: Fee Estimation
  else if (method == "wallet.estimatefee") {
    if (result.isObject()) {
      auto obj = result.toObject();

      double feerateUnaPerVb = obj["feerate"].toDouble(1.0);
      int blocks = obj["blocks"].toInt(6);
      QString confidence = obj["confidence"].toString("medium");
      QString source = obj["source"].toString("unknown");

      // rc8: persist the rate so collectSendForm() can pass it to the actual
      // send RPC. Without this cache, the preset combo (Low/Normal/High) was
      // purely cosmetic — the fee estimate showed in the label but never
      // reached the transaction.
      currentEstimatedFeeRate_ = feerateUnaPerVb;
      currentEstimatedFeeBlocks_ = blocks;
      updateCovenantReview();

      // Update estimated fee label in Send tab
      if (lblEstimatedFee_) {
        // rc8: include the absolute fee estimate for the currently-entered
        // amount, not just the rate. Tx size approximation: 250 vB for
        // public sends, 1000 vB for confidential/private modes.
        const QString mode = currentSendMode();
        const int txSizeVb =
          (isSendModeConfidential(mode) || isSendModePrivate(mode) ||
           mode == "shield" || mode == "shield_to" || mode == "unshield" || mode == "shield_covenant")
          ? kPrivateSendEstimateVbytes : kPublicSendEstimateVbytes;
        const double feeDin = estimatedFeeDin(feerateUnaPerVb, txSizeVb);

        QString statusText = QStringLiteral("Estimated fee");
        if (source == "fallback" || confidence == "low") {
          statusText = QStringLiteral("Minimum fee");
        } else if (confidence == "medium") {
          statusText = QStringLiteral("Fee estimate");
        }

        QString feeText = QString("%1: %2 una/vB ~ %3 DIN (%4 blocks)")
          .arg(statusText)
          .arg(QString::number(feerateUnaPerVb, 'f', 2))
          .arg(QString::number(feeDin, 'f', 8))
          .arg(blocks);

        lblEstimatedFee_->setText(feeText);

        // Keep fee confidence readable without saturated warning colors.
        QString color = "#d6dde6";
        if (confidence == "medium") {
          color = "#c5ced8";
        } else if (confidence == "low") {
          color = "#b3bdc8";
        }
        lblEstimatedFee_->setStyleSheet(QString("QLabel { color: %1; font-size: 11px; }").arg(color));
      }

      qDebug() << "rc8 Fee Estimate:" << feerateUnaPerVb << "una/vB |" << confidence << "confidence |" << source;
    }
  }
  else if (method == "mining.info") {
    if (result.isObject()) {
      updateMiningStats(result.toObject());

      // Phase X.1: CPU usage now comes from node.getcpustats (real data)
      // Removed simulated CPU calculation (threads * 10%)
      // Real CPU monitoring provides actual load percentage from CPUBudgetMonitor
    }
  } else if (method == "mining.start") {
    if (result.isObject()) {
      auto obj = result.toObject();
      bool mining = obj["mining"].toBool();
      QString message = obj["message"].toString();

      if (mining && txtMiningOutput_) {
        txtMiningOutput_->append(message);
        lblMiningStatus_->setText(miningStatusActiveText());
      }
    }
  } else if (method == "mining.stop") {
    if (result.isObject()) {
      auto obj = result.toObject();
      QString message = obj["message"].toString();

      if (txtMiningOutput_) {
        txtMiningOutput_->append(message);
      }
      activeMinerType_ = "none";
      isMining_ = false;
      setMiningOutputCinematicEnabled(false);
      resetOverviewMiningTelemetry();
    }
  } else if (method == "mining.setaddress") {
    if (result.isObject()) {
      auto obj = result.toObject();
      QString address = obj["address"].toString();
      QString message = obj["message"].toString();

      if (txtMiningOutput_) {
        txtMiningOutput_->append(QString("Mining address set: %1").arg(address));
      }
    }
  } else if (method == "mining.getaddress") {
    if (result.isObject()) {
      auto obj = result.toObject();
      QString address = obj["address"].toString();

      if (!address.isEmpty() && edtMiningAddress_) {
        edtMiningAddress_->setText(address);
      }
    }
  } else if (method == "mining.getstatus") {
    // Phase Y: Integrated CPU miner status updates
    // mining.getstatus reflects daemon-side mining only — skip when a local embedded/process miner owns the UI.
    const bool embeddedMinerActive = minerCtrl_ && minerCtrl_->running();
    const bool processMinerActive = miningProcess_ && miningProcess_->state() == QProcess::Running;
    if (embeddedMinerActive || processMinerActive) {
      return;
    }
    if (result.isObject()) {
      auto obj = result.toObject();
      bool is_mining = obj["is_mining"].toBool();

      // Parse metrics_raw JSON string
      QString metrics_raw = obj["metrics_raw"].toString();
      QJsonDocument metricsDoc = QJsonDocument::fromJson(metrics_raw.toUtf8());
      if (metricsDoc.isObject()) {
        auto metrics = metricsDoc.object();
        double hashrate = metrics["hashrate"].toDouble();
        mining_stats_.current_hashrate = is_mining ? hashrate : 0.;
        activeMinerType_ = is_mining ? "daemon" : "none";
        qint64 total_hashes = metrics["total_hashes"].toVariant().toLongLong();
        int blocks_found = metrics["blocks_found"].toInt();

        // Update UI labels
        if (lblHashrate_) {
          if (hashrate > 1000000) {
            lblHashrate_->setText(QString("%1 MH/s").arg(hashrate / 1000000.0, 0, 'f', 2));
          } else if (hashrate > 1000) {
            lblHashrate_->setText(QString("%1 kH/s").arg(hashrate / 1000.0, 0, 'f', 1));
          } else {
            lblHashrate_->setText(QString("%1 H/s").arg(hashrate, 0, 'f', 0));
          }
        }

        if (lblTotalHashes_) {
          lblTotalHashes_->setText(QString::number(total_hashes));
        }

        if (lblBlocksFound_) {
          lblBlocksFound_->setText(QString::number(blocks_found));
        }

        // v0.14.0.4: Update mining status AND toggle button state from RPC
        if (is_mining != isMining_) {
          isMining_ = is_mining;
          if (btnStartMining_) {
            if (is_mining) {
              btnStartMining_->setText(tr("Stop Mining"));
              btnStartMining_->setStyleSheet(miningButtonStyle());
              btnStartMining_->setToolTip(tr("Click to stop mining"));
            } else {
              btnStartMining_->setText(tr("Start Mining"));
              btnStartMining_->setStyleSheet(miningButtonStyle());
              btnStartMining_->setToolTip(tr("Click to start mining"));
            }
          }
        }

        if (lblMiningStatus_) {
          if (is_mining) {
            lblMiningStatus_->setText(miningStatusActiveText());
            lblMiningStatus_->setStyleSheet(miningStatusStyle());
          } else {
            lblMiningStatus_->setText(miningStatusInactiveText());
            lblMiningStatus_->setStyleSheet(miningStatusStyle());
          }
        }

        setMiningOutputCinematicEnabled(isMining_);
      }
    }
  } else if (method == "mining.getexternalstats") {
    // External miner stats from daemon protocol events
    if (result.isObject()) {
      handleExternalMinerStats(result.toObject());
    }
  } else if (method == "mempool.getinfo") {
    if (result.isObject()) {
      auto obj = result.toObject();
      if (obj.contains("size") && obj.contains("bytes")) {
        int size = obj["size"].toInt();
        int bytes = obj["bytes"].toInt();

        // Phase X.6: Enhanced mempool stats
        double avgFeeRate = obj["avg_fee_rate"].toDouble(0.0);
        int minFeeRate = obj["min_fee_rate"].toInt(0);
        int maxFeeRate = obj["max_fee_rate"].toInt(0);
        int oldestTxAge = obj["oldest_tx_age_seconds"].toInt(0);

        // Format mempool text with fee rate info
        QString mempoolText = QString("Mempool: %1 txs, %2 bytes").arg(size).arg(bytes);
        if (avgFeeRate > 0) {
          mempoolText += QString(" | Avg fee: %1 una/vB").arg(QString::number(avgFeeRate, 'f', 2));
        }
        lblMempool_->setText(mempoolText);

        // Update the Overview mempool tiles and activity line.
        const auto shortAge = [](int seconds) {
          return seconds >= 3600 ? QString("%1h").arg(seconds / 3600)
               : seconds >= 60 ? QString("%1m").arg(seconds / 60)
               : QString("%1s").arg(seconds);
        };
        if (lblMempoolSize_) lblMempoolSize_->setText(QString::number(size));
        if (networkPulse_) networkPulse_->setFact(NetworkPulse::Waiting, QLocale().toString(size));
        if (lblMempoolBytes_) {
          lblMempoolBytes_->setText(bytes >= 1024 * 1024 ? QString("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 2)
                                    : bytes >= 1024 ? QString("%1 KB").arg(bytes / 1024.0, 0, 'f', 1)
                                    : QString("%1 B").arg(bytes));
        }
        if (lblMempoolFeeRate_) {
          lblMempoolFeeRate_->setText(size > 0 && avgFeeRate > 0 ? QString::number(avgFeeRate, 'f', 1) : QString("—"));
          lblMempoolFeeRate_->setToolTip(tr("Average fee rate, una per virtual byte"));
        }
        if (lblMempoolFeeRange_) {
          lblMempoolFeeRange_->setText(size > 0 && maxFeeRate > 0
              ? QString("una/vB · %1–%2").arg(minFeeRate).arg(maxFeeRate) : QString("una/vB"));
        }
        if (lblMempoolOldest_) lblMempoolOldest_->setText(size > 0 && oldestTxAge > 0 ? shortAge(oldestTxAge) : QString("—"));
      } else {
        qWarning() << "getmempoolinfo missing required fields";
        lblMempool_->setText(tr("Mempool: N/A"));
      }
    }
  } else if (method == "mempool.getrawmempool") {
    if (!result.isObject() || !tblMempoolOverview_) {
      if (lblMempoolSize_) lblMempoolSize_->setText(tr("Mempool unavailable"));
      if (lblMempoolBytes_) lblMempoolBytes_->setText(tr("Local node returned an invalid response"));
      return;
    }

    const QJsonObject entries = result.toObject();
    if (entries.contains("error")) {
      if (lblMempoolSize_) lblMempoolSize_->setText(tr("Mempool unavailable"));
      if (lblMempoolBytes_) lblMempoolBytes_->setText(entries.value("error").toString());
      overviewMempoolInitialized_ = false;
      return;
    }
    const QStringList entryKeys = entries.keys();
    const QSet<QString> newTxids(entryKeys.cbegin(), entryKeys.cend());
    const bool changed = overviewMempoolInitialized_ && newTxids != overviewMempoolTxids_;
    overviewMempoolTxids_ = newTxids;
    overviewMempoolInitialized_ = true;

    struct MempoolRow {
      QString txid;
      QJsonObject details;
    };
    QVector<MempoolRow> rows;
    rows.reserve(entries.size());
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      if (it.value().isObject()) rows.push_back({it.key(), it.value().toObject()});
    }
    std::sort(rows.begin(), rows.end(), [](const MempoolRow& a, const MempoolRow& b) {
      return a.details.value("time").toDouble() > b.details.value("time").toDouble();
    });

    tblMempoolOverview_->setSortingEnabled(false);
    tblMempoolOverview_->setRowCount(0);
    const int visibleRows = std::min<int>(static_cast<int>(rows.size()), 25);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (int row = 0; row < visibleRows; ++row) {
      const auto& entry = rows.at(row);
      const qint64 timestamp = static_cast<qint64>(entry.details.value("time").toDouble());
      const qint64 ageSeconds = timestamp > 0 ? std::max<qint64>(0, now - timestamp) : 0;
      const QString age = timestamp <= 0 ? QStringLiteral("—")
                         : ageSeconds < 60 ? QStringLiteral("%1s").arg(ageSeconds)
                         : ageSeconds < 3600 ? QStringLiteral("%1m").arg(ageSeconds / 60)
                         : QStringLiteral("%1h").arg(ageSeconds / 3600);
      const QString shortTxid = entry.txid.size() > 18
          ? entry.txid.left(10) + QStringLiteral("…") + entry.txid.right(6)
          : entry.txid;
      tblMempoolOverview_->insertRow(row);
      auto* txidItem = new QTableWidgetItem(shortTxid);
      txidItem->setToolTip(entry.txid);
      tblMempoolOverview_->setItem(row, 0, txidItem);
      {
        // Compact fee: trailing zeros trimmed; the exact value is the tooltip.
        const double fee = entry.details.value("fee").toDouble();
        QString compact = QString::number(fee, 'f', 8);
        while (compact.contains('.') && (compact.endsWith('0') || compact.endsWith('.'))) compact.chop(1);
        auto* feeItem = new QTableWidgetItem(compact);
        feeItem->setTextAlignment(Qt::AlignCenter);
        feeItem->setToolTip(QString::number(fee, 'f', 8) + " DIN");
        tblMempoolOverview_->setItem(row, 1, feeItem);
      }
      tblMempoolOverview_->setItem(row, 2, new QTableWidgetItem(
          QStringLiteral("%1 B").arg(static_cast<qint64>(entry.details.value("size").toDouble()))));
      tblMempoolOverview_->setItem(row, 3, new QTableWidgetItem(age));
    }
    // Empty pool: the quiet empty-state line replaces the table.
    tblMempoolOverview_->setVisible(!rows.isEmpty());
    if (lblMempoolEmpty_) {
      lblMempoolEmpty_->setText(overviewNodeSynced_
          ? "No pending transactions in this local node"
          : "No pending transactions shown while the local node is syncing");
      lblMempoolEmpty_->setVisible(rows.isEmpty());
    }
    tblMempoolOverview_->setSortingEnabled(true);

    // Refresh wallet history immediately on arrivals, removals, replacements,
    // or confirmations. The ordinary five-second poll remains the fallback
    // when production builds do not include WebSocket support.
    if (changed) loadTransactionHistory();
    if (changed) requestRecentPayments(true);
  } else if (method == "getnetworkinfo" || method == "network.info") {
    if (result.isObject()) {
      const auto info = result.toObject();
      if (info.value("storage_upgrade_refused").toBool(false) &&
          !orchardStorageUpgradeAlertShown_ && txtAlerts_) {
        orchardStorageUpgradeAlertShown_ = true;
        txtAlerts_->append(QStringLiteral(
            "Orchard storage upgrade refused. This node cannot follow Orchard activation. "
            "Check the local daemon log, resolve the cause, and restart."));
      }
      updateNetworkInfo(info);
      if (overviewConnectivityCard_) overviewConnectivityCard_->setNetworkInfo(info);
    }
  } else if (method == "network.getrelayservice" || method == "network.setrelayservice") {
    if (overviewConnectivityCard_ && result.isObject()) {
      const QJsonObject status = result.toObject();
      overviewConnectivityCard_->setRelayServiceStatus(status);
      overviewRelayActive_ = status["enabled"].toBool(false);
      updateOverviewContribution();
    }
  } else if (method == "network.setonionservice") {
    if (overviewConnectivityCard_ && result.isObject()) {
      const QJsonObject status = result.toObject();
      overviewConnectivityCard_->setOnionServiceStatus(status);
      overviewTorActive_ = status["active"].toBool(false);
      updateOverviewContribution();
    }
  } else if (method == "getpeerinfo" || method == "getpeerinfo") {
    // Week 7: Backend returns { "peers": [...], "connected_peers": N }
    QJsonArray peers;
    int peerCount = 0;

    if (result.isObject()) {
      QJsonObject obj = result.toObject();
      peers = obj["peers"].toArray();
      peerCount = obj["connected_peers"].toInt(peers.size());
      lblConnections_->setText(QString("Connections: %1").arg(peerCount));
      // Update peer table tab
      updatePeerTable(peers);
    } else if (result.isArray()) {
      // Fallback: if backend returns array directly (legacy format)
      peers = result.toArray();
      peerCount = peers.size();
      lblConnections_->setText(QString("Connections: %1").arg(peerCount));
      updatePeerTable(peers);
    }
    
    // Feed real peer count to AI tools + status strip
    cachedPeerCount_ = peerCount;
    overviewInboundPeers_ = 0;
    for (const QJsonValue& value : peers) {
      const QJsonObject peer = value.toObject();
      if (peer["inbound"].toBool(false) ||
          peer["direction"].toString().compare("inbound", Qt::CaseInsensitive) == 0) {
        ++overviewInboundPeers_;
      }
    }
    if (networkPulse_ && peers.size() == peerCount)
      networkPulse_->setPeers(peerCount, overviewInboundPeers_, peerCount - overviewInboundPeers_);
    updateOverviewContribution();
    refreshAiStatusStrip();

    if (networkPulse_) {
      std::vector<int> heights;
      for (const QJsonValue& value : peers) {
        const QJsonObject peer = value.toObject();
        const int checked = peer["validated_height"].toInt(-1);
        heights.push_back(checked >= 0 ? checked
            : dinero::qt::peerHeadersSeen(peer["startingheight"].toInt(-1), peer["synced_headers"].toInt(-1),
                                          peer["best_known_height"].toInt(-1)));
      }
      networkPulse_->setNetworkHeight(dinero::qt::heightMostPeersHave(std::move(heights)));
    }
    if (lblPeersCount_) {
      lblPeersCount_->setProperty("peerCount", peerCount);
      lblPeersCount_->setText(tr("%1 peers").arg(peerCount));
    }

    // Update overview peers table (every peer)
    if (tblPeersOverview_) {
      tblPeersOverview_->setSortingEnabled(false);
      // The rows are used again, and a row can hold another peer now.
      tblPeersOverview_->clearSelection();
      tblPeersOverview_->setRowCount(int(peers.size()));
      for (int row = 0; row < peers.size(); ++row) {
        auto peer = peers[row].toObject();

        // Location
        QString addr = peer["addr"].toString();
        const auto display = peerDisplay(peer, row);
        auto* locationItem = new NumberedItem(display.label);
        locationItem->setData(Qt::UserRole, addr);
        locationItem->setToolTip(display.tooltip);
        tblPeersOverview_->setItem(row, 0, locationItem);
        
        // Activity: the daemon does not expose ping latency, so show recent message activity.
        qint64 lastMsg = peer["lastrecv"].toVariant().toLongLong();
        if (lastMsg <= 0) lastMsg = peer["last_message_at"].toVariant().toLongLong();
        qint64 nowSecs = QDateTime::currentSecsSinceEpoch();
        qint64 agoSecs = (lastMsg > 0 && nowSecs >= lastMsg) ? (nowSecs - lastMsg) : -1;
        QString activity;
        if (agoSecs < 0) {
          activity = "Connected";
        } else if (agoSecs <= 60) {
          activity = "Active";
        } else if (agoSecs <= 300) {
          activity = "Idle";
        } else {
          activity = "Quiet";
        }
        auto* activityItem = new QTableWidgetItem(activity);
        activityItem->setToolTip(tr(
            "Dinero Core currently reports peer activity timestamps, not per-peer ping latency."));
        tblPeersOverview_->setItem(row, 1, activityItem);

        // Last Seen: time since last message from this peer.
        QString lastSeen;
        if (agoSecs < 0) {
          lastSeen = "-";
        } else if (agoSecs >= 3600) {
          lastSeen = QString("%1 h ago").arg(agoSecs / 3600);
        } else if (agoSecs >= 60) {
          lastSeen = QString("%1 min ago").arg(agoSecs / 60);
        } else {
          lastSeen = QString("%1 s ago").arg(agoSecs);
        }
        // Tooltip shows full uptime
        qint64 conntime = peer["conntime"].toVariant().toLongLong();
        qint64 uptimeSecs = (conntime > 0 && nowSecs >= conntime) ? (nowSecs - conntime) : -1;
        auto* lastSeenItem = new QTableWidgetItem(lastSeen);
        if (uptimeSecs >= 0) {
          QString uptimeStr = uptimeSecs >= 3600 ? QString("%1 h").arg(uptimeSecs / 3600) :
                              uptimeSecs >= 60 ? QString("%1 min").arg(uptimeSecs / 60) :
                              QString("%1 s").arg(uptimeSecs);
          lastSeenItem->setToolTip(QString("Connected for %1").arg(uptimeStr));
        }
        tblPeersOverview_->setItem(row, 2, lastSeenItem);
        
        // Keep observed block and header progress separate. Taking the maximum
        // of these fields previously made a header-only peer look fully
        // validated in the dashboard.
        const int syncedBlocks = peer["synced_blocks"].toInt(-1);
        const int syncedHeaders = peer["synced_headers"].toInt(-1);
        const int startHeight = peer["startingheight"].toInt(-1);
        const int bestKnown = peer["best_known_height"].toInt(-1);
        const int blocksSeen = dinero::qt::peerBlocksSeen(startHeight, syncedBlocks);
        const int headersSeen = dinero::qt::peerHeadersSeen(startHeight, syncedHeaders, bestKnown);
        auto* blocksItem = new QTableWidgetItem(peerHeightDisplayText(blocksSeen, cachedHeight_));
        blocksItem->setToolTip(peerSeenHeightTooltip("Blocks", blocksSeen, startHeight,
                                                     syncedHeaders, syncedBlocks, bestKnown,
                                                     cachedHeight_));
        if (cachedHeight_ > 0 && blocksSeen >= 0 && blocksSeen + 2 < cachedHeight_) {
          blocksItem->setForeground(attentionColor());
        }
        tblPeersOverview_->setItem(row, 3, blocksItem);

        auto* headersItem = new QTableWidgetItem(peerHeightDisplayText(headersSeen, cachedHeaders_));
        headersItem->setToolTip(peerSeenHeightTooltip("Headers", headersSeen, startHeight,
                                                      syncedHeaders, syncedBlocks, bestKnown,
                                                      cachedHeight_));
        if (cachedHeaders_ > 0 && headersSeen >= 0 && headersSeen + 2 < cachedHeaders_) {
          headersItem->setForeground(attentionColor());
        }
        tblPeersOverview_->setItem(row, 4, headersItem);

        // Validated: the peer's self-reported validated height (extended
        // ping). — when the peer runs an older build that never reports it.
        const int validatedHeight = peer["validated_height"].toInt(-1);
        auto* validatedItem = new PeerHeightItem(validatedHeight, addr);
        validatedItem->setToolTip(peerValidatedHeightTooltip(validatedHeight, cachedHeight_));
        if (cachedHeight_ > 0 && validatedHeight >= 0 && validatedHeight + 2 < cachedHeight_) {
          validatedItem->setForeground(attentionColor());
        }
        tblPeersOverview_->setItem(row, 5, validatedItem);

        // Client
        const QString rawClient = peer["subver"].toString();
        auto* clientItem = new QTableWidgetItem(display.client);
        clientItem->setToolTip(peerClientTooltip(rawClient));
        tblPeersOverview_->setItem(row, 6, clientItem);
      }
      
      tblPeersOverview_->setSortingEnabled(true);
      static_cast<PeersTable*>(tblPeersOverview_)->fitColumns();
    }
  } else if (method == "mining.getjob" || method == "mining.getblocktemplate") {
    if (result.isObject()) {
      updateBlockTemplate(result.toObject());
    }
  } else if (method == "blockchain.getinfo") {
    if (result.isObject()) {
      auto obj = result.toObject();
      if (!obj.contains("blocks") || !obj.contains("headers")) {
        qWarning() << "blockchain.getinfo missing required fields";
        return;
      }
      
      int blocks = obj["blocks"].toInt();
      int headers = obj["headers"].toInt();
      
      lblHeight_->setText(QString("Height: %1 blocks").arg(blocks));
      lblHeaders_->setText(QString("Headers: %1").arg(headers));
      
      // Show sync progress if headers > blocks (headers-first sync in progress)
      if (headers > blocks && headers > 0) {
        double progress = (blocks * 100.0) / headers;
        lblSyncProgress_->setText(QString("Syncing: %1% (%2 / %3)")
          .arg(progress, 0, 'f', 1)
          .arg(blocks)
          .arg(headers));
        lblSyncProgress_->setStyleSheet("QLabel { color: #d0d7df; font-weight: 600; background: #262b32; border: 1px solid #373d46; border-radius: 6px; padding: 5px; }");
      } else if (headers == blocks && blocks > 0) {
        lblSyncProgress_->setText(fullySyncedBadgeText());
        lblSyncProgress_->setStyleSheet("QLabel { color: #e1e6ec; font-weight: 600; background: #2b3037; border: 1px solid #3a4048; border-radius: 6px; padding: 5px; }");
      } else {
        lblSyncProgress_->setText("");
      }
    }
  } else if (method == "wallet.getrestorestatus") {
    if (result.isObject()) updateRestoreRecoveryNotice(result.toObject());
  } else if (method == "wallet.getwalletinfo") {
    // Asked for the set-aside notice only (askSetAsideNotice): the node puts
    // recovery_set_aside in getwalletinfo, never in wallet.getinfo.
    if (result.isObject() && setAsideNotice_ && !walletSwitchInFlight_ && !currentWalletName_.isEmpty()) {
      const auto obj = result.toObject();
      if (!obj.contains("error") && obj.value("walletname").toString() == currentWalletName_) {
        updateSetAsideNotice(obj);
        if (WalletSetAside::parse(obj)) setAsideNoticeKnownFor_ = currentWalletName_;
      }
    }
  } else if (method == "wallet.getinfo" || method == "getwalletinfo") {
    // Check if HD wallet is enabled
    if (result.isObject()) {
      auto obj = result.toObject();
      // A retryable wallet-delivery refusal is not evidence that the wallet
      // was unloaded or locked. Keep the last known identity/security state.
      if (obj.contains("error")) return;
      if (recoveryReminder_ && !walletSwitchInFlight_ &&
          !currentWalletName_.isEmpty() &&
          obj.value("wallet_name").toString() == currentWalletName_) {
        recoveryReminder_->setVisible(RecoveryWordsPolicy::reminderNeeded(obj));
      }
      bool hdEnabled = obj["hd_enabled"].toBool(false);
      bool unlocked = walletUnlockedFromRpc(obj);
      
      // Avoid auto-launching restore/create flow; keep wallet actions explicit.
      if (!hdEnabled && lblConnectionStatus_) {
        lblConnectionStatus_->setText(tr("No wallet loaded"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
        lblConnectionStatus_->setToolTip(tr("No active wallet is loaded."));
      }
      
      // Keep connection pill stable; expose wallet state in tooltip only.
      if (hdEnabled && lblConnectionStatus_) {
        lblConnectionStatus_->setToolTip(
          QString("Wallet state: %1").arg(unlocked ? "unlocked" : "locked"));
      }

      // Cache primary address from daemon (deterministic from seed)
      QString pa = obj.value("primary_address").toString();
      if (!pa.isEmpty()) cachedPrimaryAddress_ = pa;

      const QString fingerprint = obj.value("fingerprint").toString();
      const QString infoWallet = obj.value("wallet_name").toString().trimmed();
      if (!fingerprint.isEmpty() && !infoWallet.isEmpty()) {
        walletFingerprints_.insert(infoWallet, fingerprint);
        updateWalletFingerprintLabel();
      }
      const int accountIndex = obj.value("account_index").toInt(0);
      if (!fingerprint.isEmpty() && changeAddrMgr_) {
        changeAddrMgr_->setWalletIdentityKey(
            QString("%1:%2").arg(fingerprint).arg(accountIndex));
        changeAddrMgr_->reconcileStaleReservations();
      }

      // Apply to receive tab
      applyPrimaryAddressesToReceiveTab();
    }
  } else if (method == "wallet.listwallets") {
    if (cmbWalletSelector_) {
      QString selectedBefore = cmbWalletSelector_->currentText();
      bool blocked = cmbWalletSelector_->blockSignals(true);
      cmbWalletSelector_->clear();

      QJsonArray wallets;
      if (result.isArray()) {
        wallets = result.toArray();
      } else if (result.isObject()) {
        const auto obj = result.toObject();
        if (obj.value("wallets").isArray()) {
          wallets = obj.value("wallets").toArray();
        }
      }

      // The list is the record of every wallet's fingerprint: rebuild it, so a
      // wallet deleted and created again under the same name never shows the
      // old wallet's fingerprint.
      walletFingerprints_.clear();
      if (!wallets.isEmpty()) {
        for (const auto& walletVal : wallets) {
          QString walletName;
          if (walletVal.isObject()) {
            walletName = walletVal.toObject().value("name").toString().trimmed();
          } else if (walletVal.isString()) {
            walletName = walletVal.toString().trimmed();
          }

          if (!walletName.isEmpty() && cmbWalletSelector_->findText(walletName) < 0) {
            cmbWalletSelector_->addItem(walletName);
          }
          const QString fingerprint =
              walletVal.isObject() ? walletVal.toObject().value("fingerprint").toString() : QString();
          if (!walletName.isEmpty() && !fingerprint.isEmpty()) walletFingerprints_.insert(walletName, fingerprint);
          const int item = cmbWalletSelector_->findText(walletName);
          if (item >= 0 && walletFingerprints_.contains(walletName)) {
            cmbWalletSelector_->setItemData(item, tr("Fingerprint %1").arg(walletFingerprints_.value(walletName)),
                                            Qt::ToolTipRole);
          }
        }
      }

      QString desiredSelection;
      if (!pendingWalletOpenName_.isEmpty()) {
        desiredSelection = pendingWalletOpenName_;
      } else if (!currentWalletName_.isEmpty()) {
        desiredSelection = currentWalletName_;
      } else {
        desiredSelection = selectedBefore;
      }

      if (!desiredSelection.isEmpty()) {
        int idx = cmbWalletSelector_->findText(desiredSelection);
        if (idx >= 0) {
          cmbWalletSelector_->setCurrentIndex(idx);
        }
      }

      cmbWalletSelector_->blockSignals(blocked);
      updateWalletSwitcherState();

      if (!walletSwitchInFlight_ &&
          currentWalletName_.isEmpty() &&
          !autoLoadDefaultAttempted_ &&
          cmbWalletSelector_->count() == 1) {
        const int defaultIdx = 0;
        if (defaultIdx >= 0) {
          autoLoadDefaultAttempted_ = true;
          cmbWalletSelector_->setCurrentIndex(defaultIdx);
          onLoadSelectedWallet();
        }
      }
    }
  } else if (method == "wallet.open" || method == "wallet.load") {
    QString errorText;
    QString openedWalletName = pendingWalletOpenName_;
    if (result.isObject()) {
      const auto obj = result.toObject();
      bool loadSucceeded = false;
      if (obj.contains("success")) {
        loadSucceeded = obj.value("success").toBool(false);
      } else if (obj.contains("active")) {
        loadSucceeded = obj.value("active").toBool(false);
      }

      if (loadSucceeded) {
        QString confirmedName;
        if (obj.contains("wallet_name")) {
          confirmedName = obj.value("wallet_name").toString();
        } else if (obj.contains("name")) {
          confirmedName = obj.value("name").toString();
        }
        // Only the daemon's named success reply can establish the new
        // wallet identity if the later financial wallet.getinfo is refused.
        if (!confirmedName.isEmpty() && confirmedName == pendingWalletOpenName_) {
          confirmedWalletOpenName_ = confirmedName;
          confirmedWalletOpenUnlocked_ = obj.contains("locked") &&
              obj.value("locked").isBool() && !obj.value("locked").toBool();
        }
        if (!confirmedName.isEmpty()) openedWalletName = confirmedName;
        pendingWalletOpenName_ = openedWalletName;
        updateWalletSwitcherState();

        if (lblErrorMessage_) {
          lblErrorMessage_->setVisible(false);
        }

        lblConnectionStatus_->setText(tr("Switching wallet"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
        lblConnectionStatus_->setToolTip(QString("Binding active wallet: %1").arg(openedWalletName));

        checkRescanStatus();
        requestWalletBalance();
        rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
        rpc_->call("wallet.listunspent", QJsonArray());
        loadTransactionHistory();
        rpc_->call("wallet.getsyncstatus", QJsonArray());
        return;
      }

      errorText = obj.value("error").toString("Unknown error while loading wallet");
    } else {
      errorText = "Invalid response while loading wallet";
    }

    walletSwitchInFlight_ = false;
    pendingWalletOpenName_.clear();
    confirmedWalletOpenName_.clear();
    confirmedWalletOpenUnlocked_ = false;
    updateWalletSwitcherState();
    if (!currentWalletName_.isEmpty()) {
      checkRescanStatus();
      requestWalletBalance();
      rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
      rpc_->call("wallet.listunspent", QJsonArray());
      loadTransactionHistory();
    }
    QMessageBox::warning(this, tr("Wallet Load Failed"),
      QString("Could not load selected wallet.\n\n%1").arg(errorText));
  } else if (method == "wallet.unload") {
    QString errorText;
    bool unloadSucceeded = false;

    if (result.isObject()) {
      const auto obj = result.toObject();
      unloadSucceeded = obj.value("success").toBool(false);
      if (!unloadSucceeded) {
        errorText = obj.value("error").toString("Unknown error while unloading wallet");
      }
    } else {
      errorText = QStringLiteral("Invalid response while unloading wallet");
    }

    if (unloadSucceeded) {
      walletSwitchInFlight_ = false;
      pendingWalletOpenName_.clear();
      walletRescanning_ = false;
      walletUnlocked_ = false;
      unlockSecondsRemaining_ = 0;
      if (unlockCountdownTimer_) {
        unlockCountdownTimer_->stop();
      }
      activeReservationId_.clear();
      currentWalletName_.clear();
      autoLoadDefaultAttempted_ = true;

      bindWalletScopedState(QString());
      if (changeAddrMgr_) {
        changeAddrMgr_->setWalletIdentityKey(QString());
      }
      if (lblWalletName_) {
        lblWalletName_->setText(tr("Wallet: none"));
        lblWalletName_->setStyleSheet(headerPillStyle());
        lblWalletName_->setToolTip(tr("No wallet loaded. Create or restore a wallet to get started."));
      }

      clearWalletScopedUiState();
      refreshWalletMiningAddress();
      updateWalletUIState();
      updateWalletSwitcherState();

      if (lblErrorMessage_) {
        lblErrorMessage_->setVisible(false);
      }
      lblConnectionStatus_->setText(tr("No wallet loaded"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      lblConnectionStatus_->setToolTip(tr("No active wallet is loaded."));
      return;
    }

    lblConnectionStatus_->setText(tr("Wallet unload failed"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
    lblConnectionStatus_->setToolTip(errorText);
  } else if (method == "wallet.covenant.ctvfund") {
    sendSubmissionPending_ = false;
    // Handle descriptor-backed, consensus-enforced CTV funding.
    if (btnSend_) {
      btnSend_->setEnabled(true);
      updateSendModeUi();
    }

    if (result.isObject()) {
      const auto obj = result.toObject();
      const QString error = obj.value("error").toString();
      if (!error.isEmpty()) {
        if (lblSendStatus_) {
          lblSendStatus_->setText(QString::fromUtf8("Public contract error: %1").arg(error));
          lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        }
        return;
      }

      const QJsonObject funding = obj.value("funding").toObject();
      const QString txid = funding.value("txid").toString();
      const double amountSent = obj.value("funding_value_una").toDouble() / 100000000.0;
      const double fee = funding.value("fee").toDouble(0.0);
      const QString descriptorId = obj.value("descriptor_id").toString();
      const QString descriptor = obj.value("recovery_descriptor").toString();
      const QString status = funding.value("status").toString("broadcast");

      if (lblSendStatus_) {
        lblSendStatus_->setText(status == "broadcast"
          ? QString::fromUtf8("Covenant funded and recovery descriptor saved.")
          : QString::fromUtf8("Covenant funding transaction created."));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; font-weight: 600; }");
      }

      if (txtSendResult_) {
        txtSendResult_->setHtml(QString(
          "<b>Consensus-Enforced CTV Contract Created</b><br><br>"
          "<b>Transaction ID:</b><br>"
          "<span style='font-family: monospace; font-size: 11px;'>%1</span><br><br>"
          "<b>Amount:</b> %2 DIN<br>"
          "<b>Fee:</b> %3 DIN<br>"
          "<b>Descriptor ID:</b><br><span style='font-family: monospace; font-size: 10px;'>%4</span><br><br>"
          "<b>Status:</b> %5<br><br>"
          "<b>Recovery descriptor:</b><br><span style='font-family: monospace; font-size: 9px;'>%6</span>"
        ).arg(txid,
              QString::number(amountSent, 'f', 8),
              QString::number(fee, 'f', 8),
              descriptorId,
              status,
              descriptor.toHtmlEscaped()));
      }

      if (edtRecipient_) edtRecipient_->clear();
      if (edtAmount_) edtAmount_->clear();
      if (edtCustomScript_) edtCustomScript_->clear();
      refresh();
      loadTransactionHistory();
    }
  } else if (method == "wallet.consolidate") {
    QJsonObject obj = result.toObject();
    const bool isPreview = obj.value("dry_run").toBool(false) && obj.value("ok").toBool(false);
    const int sel = obj.value("selected_inputs").toInt(0);

    if (isPreview && sel == 0) {
      consolidationInFlight_ = false;
      pendingConsolidateParams_ = {};
      if (btnConsolidate_) btnConsolidate_->setEnabled(
        walletSendReady_ && !walletTransparentV3SendReady_ &&
        dinero::qt::shouldEnableConsolidation(cachedUtxoCount_, consolidationInFlight_));
      // Daemon found nothing eligible to consolidate.
      QMessageBox::information(this, tr("Consolidation"),
        tr("Nothing to consolidate — no eligible UTXOs."));
    } else if (isPreview) {
      // Dry-run plan accepted: confirm the real numbers, then broadcast.
      const double fee = obj.value("estimated_fee").toDouble();
      const double out = obj.value("output_value").toDouble();
      QMessageBox box(this);
      box.setWindowTitle(tr("Confirm Consolidation"));
      box.setText(QString("Consolidate %1 UTXOs into one output.").arg(sel));
      box.setInformativeText(QString("Estimated fee: %1 DIN\nResulting output: %2 DIN")
                               .arg(fee, 0, 'f', 8).arg(out, 0, 'f', 8));
      QPushButton* go = box.addButton("Consolidate", QMessageBox::AcceptRole);
      box.addButton("Cancel", QMessageBox::RejectRole);
      box.exec();
      if (box.clickedButton() == go) {
        QJsonObject p = pendingConsolidateParams_;
        if (p.isEmpty()) p["address_type"] = "auto";
        p["dry_run"] = false;
        p["broadcast"] = true;
        if (btnConsolidate_) btnConsolidate_->setEnabled(false);
        rpc_->callNamed("wallet.consolidate", p);
      } else {
        consolidationInFlight_ = false;
        pendingConsolidateParams_ = {};
        if (btnConsolidate_) btnConsolidate_->setEnabled(
          walletSendReady_ && !walletTransparentV3SendReady_ &&
          dinero::qt::shouldEnableConsolidation(cachedUtxoCount_, consolidationInFlight_));
        if (btnConsolidate_ && cachedUtxoCount_ > 50) {
          btnConsolidate_->setText(QString("Consolidate (%1 UTXOs)").arg(cachedUtxoCount_));
        }
      }
    } else if (!obj.value("ok").toBool(true)) {
      consolidationInFlight_ = false;
      pendingConsolidateParams_ = {};
      if (btnConsolidate_) btnConsolidate_->setEnabled(
        walletSendReady_ && !walletTransparentV3SendReady_ &&
        dinero::qt::shouldEnableConsolidation(cachedUtxoCount_, consolidationInFlight_));
      // Fee gate or execution error — surface the daemon's reason.
      QMessageBox::warning(this, tr("Consolidation Failed"),
        obj.value("reason").toString(obj.value("error").toString("Consolidation could not be completed.")));
    } else {
      consolidationInFlight_ = false;
      pendingConsolidateParams_ = {};
      // Executed + broadcast.
      const QString txid = obj.value("txid").toString();
      QMessageBox::information(this, tr("Consolidation Complete"),
        txid.isEmpty() ? QString("Consolidation submitted.")
                       : QString("Consolidation broadcast.\nTXID: %1").arg(txid));
      refresh();
      loadTransactionHistory();
    }
  } else if (method == "wallet.covenant.list") {
    pendingContractsRefresh_ = false;
    updateContractsTable(result);
  } else if (method == "wallet.covenant.inspect") {
    const QJsonObject obj = result.toObject();
    if (!obj.value("success").toBool(false)) {
      QMessageBox::warning(this, tr("Contract Inspection"),
        obj.value("error").toString("Unable to inspect descriptor."));
    } else {
      QMessageBox::information(this, tr("Verified Contract Descriptor"),
        QString("<b>Profile:</b> %1<br><b>Descriptor ID:</b><br><span style='font-family:monospace'>%2</span><br><br>"
                "<b>Template hash:</b><br><span style='font-family:monospace'>%3</span><br><br>"
                "The descriptor checksum and Taproot artifacts were re-derived successfully.")
          .arg(obj.value("profile").toString().toHtmlEscaped(),
               obj.value("descriptor_id").toString().toHtmlEscaped(),
               obj.value("template_hash").toString().toHtmlEscaped()));
    }
  } else if (method == "wallet.listtransactions") {
    if (result.isArray()) {
      if (lblTransactionListStatus_) lblTransactionListStatus_->setVisible(false);
      updateTransactionTable(result.toArray());
    } else {
      qWarning() << "listtransactions returned non-array result";
      if (lblTransactionListStatus_) {
        lblTransactionListStatus_->setText(tr("Transaction history is unavailable. Refresh to try again."));
        lblTransactionListStatus_->setVisible(true);
      }
    }
  } else if (method == "wallet.listunspent") {
    utxoRequestPending_ = false;
    if (result.isArray()) {
      const QJsonArray incoming = result.toArray();
      cachedUtxos_ = incoming;
      if (isUtxoTabActive()) {
        updateUTXOTable(cachedUtxos_);
      }
    } else {
      qWarning() << "listunspent returned non-array result";
      cachedUtxos_ = {};
      cachedUtxoCount_ = 0;
      auto *tblUTXOs = tblUTXOs_;
      if (tblUTXOs && isUtxoTabActive()) {
        tblUTXOs->setRowCount(0);
        tblUTXOs->insertRow(0);
        auto *item = new QTableWidgetItem("UTXO data is unavailable");
        item->setForeground(QBrush(QColor("#868e96")));
        item->setTextAlignment(Qt::AlignCenter);
        tblUTXOs->setItem(0, 0, item);
        tblUTXOs->setSpan(0, 0, 1, 7);
        if (lblUtxoPage_) lblUtxoPage_->setText(tr("UTXOs unavailable"));
        if (btnConsolidate_) btnConsolidate_->setVisible(false);
      }
    }
  } else if (method == "wallet.listaddresses") {
    if (result.isArray()) {
      if (lblAddressListStatus_) lblAddressListStatus_->setVisible(false);
      tblAddresses_->setSortingEnabled(false);
      tblAddresses_->setUpdatesEnabled(false);
      tblAddresses_->blockSignals(true);
      tblAddresses_->setRowCount(0);

      // Receive-tab filter: "all" / "taproot" / "p2mr"
      const QString receiveFilter = currentReceiveMode();

      auto addresses = result.toArray();
      constexpr int MAX_DISPLAY_ADDRESSES = 200;
      int displayed = 0;
      int skipped_zero = 0;
      for (const auto& addrVal : addresses) {
        if (displayed >= MAX_DISPLAY_ADDRESSES) break;
        if (!addrVal.isObject()) continue;
        auto obj = addrVal.toObject();

        QString address = obj["address"].toString();
        int index = obj["index"].toInt();
        QString label = obj["label"].toString();
        // Skip shieldcoins/consolidate entries entirely — they're internal
        // change addresses from pool bootstrap, not user-facing receive addresses
        if (label == "shieldcoins" || label == "consolidate" ||
            label == "shield_change" || label == "consolidation") {
          skipped_zero++;
          continue;
        }

        // Use daemon-provided path if available; otherwise derive from type.
        int account = obj["account"].toInt();
        int change = obj["change"].toInt();
        QString type = obj["type"].toString().toLower();
        QString path = obj["path"].toString();

        // Apply receive-tab filter by scheme.
        const bool p2mrPrefix = address.startsWith("din1r") ||
                                address.startsWith("tdin1r") ||
                                address.startsWith("rdin1r");
        const bool taprootPrefix = address.startsWith("din1p") ||
                                   address.startsWith("tdin1p") ||
                                   address.startsWith("rdin1p");
        const bool isP2mrRow   = (type == "p2mr")   || p2mrPrefix;
        const bool isTaprootRow= (type == "p2tr" || type == "taproot") || taprootPrefix;
        if (receiveFilter == "p2mr" && !isP2mrRow) continue;
        if (receiveFilter == "taproot" && !isTaprootRow) continue;
        if (path.isEmpty()) {
          if (account < 0) {
            path = "imported";
          } else {
            const bool p2mrPrefix = address.startsWith("din1r") || address.startsWith("tdin1r") || address.startsWith("rdin1r");
            const bool taprootPrefix = address.startsWith("din1p") || address.startsWith("tdin1p") || address.startsWith("rdin1p");
            int purpose;
            if (type == "p2mr" || p2mrPrefix) {
              purpose = 88;  // P2MR (ML-DSA-65)
            } else if (type == "p2tr" || type == "taproot" || taprootPrefix) {
              purpose = 86;  // Taproot
            } else {
              purpose = 84;  // legacy fallback
            }
            path = QString("m/%1'/1448'/%2'/%3/%4").arg(purpose).arg(account).arg(change).arg(index);
          }
        }

        double balance = obj["balance"].toDouble(0.0);
        
        int row = tblAddresses_->rowCount();
        tblAddresses_->insertRow(row);

        // Column 0: Index
        auto *indexItem = new QTableWidgetItem(QString::number(index));
        indexItem->setTextAlignment(Qt::AlignCenter);
        tblAddresses_->setItem(row, 0, indexItem);

        // Column 1: Address
        tblAddresses_->setItem(row, 1, new QTableWidgetItem(address));

        // Column 2: Label (user-defined, editable via double-click)
        auto *labelItem = new QTableWidgetItem(label);
        labelItem->setForeground(label.isEmpty() ? QBrush(QColor("#868e96")) : QBrush(QColor("#c6ced8")));
        if (label.isEmpty()) {
          labelItem->setText(tr("(no label)"));
          labelItem->setToolTip(tr("Double-click to add a label"));
        }
        tblAddresses_->setItem(row, 2, labelItem);

        // Column 3: Balance
        auto *balanceItem = new QTableWidgetItem(QString("%1").arg(balance, 0, 'f', 8));
        balanceItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        if (balance > 0.0) {
          balanceItem->setForeground(QBrush(QColor("#d6dde6"))); // Active balance
          QFont font = balanceItem->font();
          font.setBold(true);
          balanceItem->setFont(font);
        } else {
          balanceItem->setForeground(QBrush(QColor("#868e96"))); // Gray for zero
        }
        tblAddresses_->setItem(row, 3, balanceItem);

        // Column 4: Path
        auto *pathItem = new QTableWidgetItem(path);
        pathItem->setForeground(QBrush(QColor("#868e96")));
        tblAddresses_->setItem(row, 4, pathItem);

        // Column 5: Copy button
        auto *btnCopy = new QPushButton(tr("Copy"));
        connect(btnCopy, &QPushButton::clicked, [address]() {
          QApplication::clipboard()->setText(address);
        });
        tblAddresses_->setCellWidget(row, 5, btnCopy);
        displayed++;
      }

      tblAddresses_->blockSignals(false);        // Re-enable itemChanged signals
      tblAddresses_->setUpdatesEnabled(true);   // Re-enable UI updates
      tblAddresses_->setSortingEnabled(true);
      tblAddresses_->sortByColumn(0, Qt::AscendingOrder); // Sort by index

      if (addresses.size() > MAX_DISPLAY_ADDRESSES) {
        qDebug() << "Showing" << displayed << "of" << addresses.size() << "addresses (limited to" << MAX_DISPLAY_ADDRESSES << ")";
      } else {
        qDebug() << "Loaded" << addresses.size() << "addresses";
      }
    } else if (lblAddressListStatus_) {
      lblAddressListStatus_->setText(tr("Addresses are unavailable. Reload to try again."));
      lblAddressListStatus_->setVisible(true);
    }
  } else if (method == "wallet.listaddresseswithbalances") {
    // Update address table with balances
    if (result.isArray()) {
      tblAddresses_->setSortingEnabled(false);
      tblAddresses_->blockSignals(true);  // Suppress itemChanged during bulk fill
      tblAddresses_->setRowCount(0);

      auto addresses = result.toArray();
      for (const auto& addrVal : addresses) {
        if (!addrVal.isObject()) continue;
        auto obj = addrVal.toObject();

        QString address = obj["address"].toString();
        int index = obj["index"].toInt();
        QString label = obj["label"].toString();
        double balance = obj["balance"].toDouble();
        int account = obj["account"].toInt();
        int change = obj["change"].toInt();
        QString type = obj["type"].toString().toLower();
        QString path = obj["path"].toString();
        if (path.isEmpty()) {
          if (account < 0) {
            path = "imported";
          } else {
            const bool p2mrPrefix = address.startsWith("din1r") || address.startsWith("tdin1r") || address.startsWith("rdin1r");
            const bool taprootPrefix = address.startsWith("din1p") || address.startsWith("tdin1p") || address.startsWith("rdin1p");
            int purpose;
            if (type == "p2mr" || p2mrPrefix) {
              purpose = 88;  // P2MR (ML-DSA-65)
            } else if (type == "p2tr" || type == "taproot" || taprootPrefix) {
              purpose = 86;  // Taproot
            } else {
              purpose = 84;  // legacy fallback
            }
            path = QString("m/%1'/1448'/%2'/%3/%4").arg(purpose).arg(account).arg(change).arg(index);
          }
        }

        int row = tblAddresses_->rowCount();
        tblAddresses_->insertRow(row);

        // Column 0: Index
        auto *indexItem = new QTableWidgetItem(QString::number(index));
        indexItem->setTextAlignment(Qt::AlignCenter);
        tblAddresses_->setItem(row, 0, indexItem);

        // Column 1: Address
        tblAddresses_->setItem(row, 1, new QTableWidgetItem(address));

        // Column 2: Label
        auto *labelItem = new QTableWidgetItem(label);
        labelItem->setForeground(label.isEmpty() ? QBrush(QColor("#868e96")) : QBrush(QColor("#c6ced8")));
        if (label.isEmpty()) {
          labelItem->setText(tr("(no label)"));
          labelItem->setToolTip(tr("Double-click to add a label"));
        }
        tblAddresses_->setItem(row, 2, labelItem);

        // Column 3: Balance
        auto *balanceItem = new QTableWidgetItem(QString("%1").arg(balance, 0, 'f', 8));
        balanceItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        if (balance > 0) {
          balanceItem->setForeground(QBrush(QColor("#d6dde6"))); // Active balance
          QFont font = balanceItem->font();
          font.setBold(true);
          balanceItem->setFont(font);
        } else {
          balanceItem->setForeground(QBrush(QColor("#868e96"))); // Gray
        }
        tblAddresses_->setItem(row, 3, balanceItem);

        // Column 4: Path
        auto *pathItem = new QTableWidgetItem(path);
        pathItem->setForeground(QBrush(QColor("#868e96")));
        tblAddresses_->setItem(row, 4, pathItem);

        // Column 5: Copy button
        auto *btnCopy = new QPushButton(tr("Copy"));
        connect(btnCopy, &QPushButton::clicked, [address]() {
          QApplication::clipboard()->setText(address);
        });
        tblAddresses_->setCellWidget(row, 5, btnCopy);
      }

      tblAddresses_->blockSignals(false);  // Re-enable itemChanged signals
      tblAddresses_->setSortingEnabled(true);
      tblAddresses_->sortByColumn(0, Qt::AscendingOrder); // Sort by index

      qDebug() << "Loaded" << addresses.size() << "addresses with balances";
    }
  }
}

void MainWindow::onRpcError(const QString& method, int code, const QString& message) {
  if (method.startsWith(QLatin1String("mining.payout:"))) {
    handlePayoutCheck(method, {});
    return;
  }
  // A payment that waits is in no block yet, and the node calls that an error.
  if (method.startsWith(QLatin1String("tracker."))) return;
  // The restore status is optional (older daemons do not have it): never an error bar.
  if (method == QStringLiteral("wallet.getrestorestatus")) return;
  if (method == QStringLiteral("wallet.copyopen")) return;  // OldWalletCopyDialog shows it
  if (method == "wallet.sendtoaddress" || method == "sendtoaddress" || method == "wallet.covenant.ctvfund")
    sendSubmissionPending_ = false;
  if (!rpc_) return;  // Guard: shutting down
  if (method == QLatin1String("wallet.rename")) {
    QMessageBox::warning(this, tr("Rename Wallet"), tr("The wallet was not renamed: %1").arg(message));
    return;
  }
  if (method == QLatin1String("wallet.getsyncstate")) {
    // No progress to show; the balance banner says what it said before.
    walletCatchUpInFlight_ = false;
    if (walletCatchUpDiscardNext_) { walletCatchUpDiscardNext_ = false; return; }
    if (walletCatchUp_) {
      walletCatchUp_.reset();
      updateWalletBalanceDisplay();
      showWalletUnavailableBanner();
    }
    return;
  }
  if (method == QLatin1String("mining.use_wallet_address")) {
    miningWalletAddressPending_ = false;
    const QString requestedWallet = miningWalletAddressRequestWallet_;
    miningWalletAddressRequestWallet_.clear();
    updateWalletUIState();
    if (!walletSwitchInFlight_ && walletUnlocked_ && currentWalletName_ == requestedWallet)
      QMessageBox::warning(this, tr("Mining Address Unavailable"),
          "Could not read your wallet's addresses: " + message);
    return;
  }
  // A background probe can race the embedded daemon's first RPC listener.
  // The startup dialog already explains this state; don't turn it into a
  // frightening global error. After the first connection, show refusals.
  if (RpcConnectionPolicy::ShouldSuppressStartupRefusal(
        daemonEverConnected_, connectionMgr_ && connectionMgr_->isConnected(),
        code, message)) return;
  if (method == "wallet.encrypt" && btnEncryptWallet_ &&
      message.contains("already encrypted", Qt::CaseInsensitive))
    btnEncryptWallet_->setVisible(false);

  // PoolPanel owns these per-call routes and shows their errors in its own
  // earnings card. An explorer request for the same address has a different
  // route and must not turn a pool-only error into a global error banner.
  if (method.startsWith(QStringLiteral("pool.earnings."))) return;

  // The same for the Orchard tab (every call is tagged "orchardtab|...") and
  // the shielded pool view's background reads: each widget shows its own
  // state and explains it there. A poll failing every few seconds must not
  // become a sticky global "Error" bar.
  if (method.startsWith(QStringLiteral("orchardtab|")) ||
      method == QStringLiteral("wallet.getshieldedaddress") ||
      method == QStringLiteral("wallet.listshielded") ||
      method == QStringLiteral("orchard.getactivationstatus"))
    return;

  if (method == QStringLiteral("wallet.shieldedbalance")) {
    if (!walletSwitchInFlight_ && code == -32603 &&
        message.contains("wallet index v3", Qt::CaseInsensitive)) {
      legacyShieldedBalanceUnsupported_ = true;
      cachedShieldedBalance_ = 0.0;
      updateWalletBalanceDisplay();
    }
    return;
  }

  // The Swap tab owns its routes and says in its own words what went wrong.
  // It asks for the swap list every few seconds, and a node with swaps off
  // (the default) refuses each time: that is not an error to raise here.
  if (method == QLatin1String("sendmax.coins")) {
    if (!walletSwitchInFlight_) fillMaxAmount(QJsonObject{{"error", message}});
    return;
  }
  if (method.startsWith(QStringLiteral("swaptab.")) || method.startsWith(QStringLiteral("portfolio."))) return;

  if (method.startsWith(QLatin1String("overview.payments:"))) {
    if (!walletSwitchInFlight_ && method == recentPaymentsReplyAlias()) recentPaymentsRefused(message);
    return;
  }

  if (method.startsWith(QLatin1String("overview.miningrewards:"))) {
    if (!walletSwitchInFlight_ && method == miningRewardsReplyAlias()) {
      // The HTTP dispatcher normalizes a wallet_balance_not_current result to
      // this JSON-RPC error without forwarding the handler's retryable fields.
      if (code == -32603 && isWalletBalancePendingRefusal(message))
        showMiningRewardsWaiting();
      else showMiningRewardsUnavailable();
    }
    return;
  }

  // Older nodes (v8.1.12 and earlier) do not have this method; that is not an error.
  if (method == "getconsensusinfo") return;

  if (method == "wallet.listunspent") {
    utxoRequestPending_ = false;
    cachedUtxos_ = {};
    cachedUtxoCount_ = 0;
    if (btnConsolidate_) btnConsolidate_->setVisible(false);
    if (isUtxoTabActive() && tblUTXOs_) {
      const bool catchingUp = code == -32603 && isWalletBalancePendingRefusal(message);
      tblUTXOs_->setRowCount(0);
      tblUTXOs_->setRowCount(1);
      auto* item = new QTableWidgetItem(catchingUp
          ? "Wallet is catching up. UTXOs are temporarily unavailable."
          : "UTXO data is unavailable. Refresh to try again.");
      item->setForeground(QBrush(QColor(catchingUp ? "#fab005" : "#868e96")));
      item->setTextAlignment(Qt::AlignCenter);
      tblUTXOs_->setItem(0, 0, item);
      tblUTXOs_->setSpan(0, 0, 1, 7);
      if (lblUtxoPage_) lblUtxoPage_->setText(tr("UTXOs unavailable"));
    }
    if (code == -32603 && isWalletBalancePendingRefusal(message)) return;
  }

  if (code == -32603 && isWalletBalancePendingRefusal(message)) {
    if (method == "wallet.listaddresses") {
      if (lblAddressListStatus_) {
        lblAddressListStatus_->setText(tr("Wallet is catching up. Addresses will refresh automatically."));
        lblAddressListStatus_->setVisible(true);
      }
      return;
    }
    if (method == "wallet.listtransactions") {
      if (lblTransactionListStatus_) {
        lblTransactionListStatus_->setText(tr("Wallet is catching up. Transaction history will refresh automatically."));
        lblTransactionListStatus_->setVisible(true);
      }
      return;
    }
  }

  if (method == "network.setonionservice" || method == "network.setrelayservice" ||
      method == "network.getrelayservice") {
    const QString lowerMessage = message.toLower();
    const bool unsupported = code == -32601 || lowerMessage.contains("unknown method") ||
                             (lowerMessage.contains("method") && lowerMessage.contains("not found"));
    if (unsupported && method != "network.setonionservice") {
      overviewRelayRpcSupported_ = false;
    }
    if (overviewConnectivityCard_) {
      if (method == "network.setonionservice") {
        overviewConnectivityCard_->setTorActionError(unsupported);
      } else {
        overviewConnectivityCard_->setRelayActionError(unsupported);
      }
    }
    qWarning() << "Overview network control RPC failed:" << method << code;
    return;
  }

  // ALWAYS log errors to console so user can see them
  qDebug() << "🔴 RPC Error:" << method << "Code:" << code << "Message:" << message;

  if (method == "mempool.getinfo" || method == "mempool.getrawmempool") {
    if (lblMempool_) lblMempool_->setText(tr("Mempool: unavailable"));
    if (lblMempoolSize_) lblMempoolSize_->setText(tr("Unavailable"));
    if (lblMempoolBytes_) lblMempoolBytes_->setText(tr("Local node did not answer"));
    if (tblMempoolOverview_) {
      tblMempoolOverview_->setRowCount(1);
      auto* item = new QTableWidgetItem(message.isEmpty() ? "Mempool data unavailable" : message);
      item->setForeground(QBrush(QColor("#c0392b")));
      item->setTextAlignment(Qt::AlignCenter);
      tblMempoolOverview_->setItem(0, 0, item);
      tblMempoolOverview_->setSpan(0, 0, 1, 4);
    }
    overviewMempoolInitialized_ = false;
    overviewMempoolTxids_.clear();
    return;
  }

  // Compatibility: some deployed daemons may not expose wallet.getreorginfo yet.
  // Disable this optional poll after first "method not found" to avoid refresh spam.
  if (method == "wallet.getreorginfo") {
    const QString lowerMessage = message.toLower();
    const bool methodMissing =
      (code == -32601) ||
      lowerMessage.contains("unknown method") ||
      (lowerMessage.contains("method") && lowerMessage.contains("not found"));
    if (methodMissing) {
      if (walletReorgInfoSupported_) {
        walletReorgInfoSupported_ = false;
        qWarning() << "wallet.getreorginfo unsupported by daemon; disabling periodic reorg probe";
      }
      return;
    }
  }

  if (shouldIgnoreWalletScopedResult(method)) {
    qDebug() << "Ignoring wallet-scoped RPC error during wallet switch:" << method
             << "pending=" << pendingWalletOpenName_;
    return;
  }

  if (method == "wallet.getinfo" && code == -32603 && isNativeWalletUnsupportedRefusal(message)) {
    walletRecoveryUnlockNeeded_ = false;
    if (lblConnectionStatus_) {
      lblConnectionStatus_->setText(tr("Wallet not supported on this node yet"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      lblConnectionStatus_->setToolTip(message);
    }
    showWalletBalanceUnavailable();
    lblErrorMessage_->setText(QString("%1").arg(message));
    lblErrorMessage_->setVisible(true);
    return;
  }

  if (method == "wallet.getinfo" && code == -32603 && isWalletSetupStoppedRefusal(message)) {
    walletRecoveryUnlockNeeded_ = false;
    if (lblConnectionStatus_) {
      lblConnectionStatus_->setText(tr("Wallet setup stopped"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      lblConnectionStatus_->setToolTip(message);
    }
    showWalletBalanceUnavailable();
    lblErrorMessage_->setText(QString("%1").arg(message));
    lblErrorMessage_->setToolTip(message);
    lblErrorMessage_->setVisible(true);
    // Cleared by the next successful wallet.getinfo once the node finishes.
    errorMessageMethod_ = method;
    return;
  }

  if (method == "wallet.getinfo" && code == -32603 && isWalletBalancePendingRefusal(message)) {
    // The selected wallet is known, but its balance is not current. The
    // financial-state banner is more useful than a raw RPC exception here.
    if (isWalletUnlockRequiredRefusal(message)) {
      // The daemon says the wallet is locked. Never keep showing a stale
      // "Unlocked" state from an earlier wallet or session (#939).
      walletUnlocked_ = false;
      walletRecoveryUnlockNeeded_ = true;
      if (btnWalletLock_) updateWalletLockDisplay();
      if (lblConnectionStatus_) {
        lblConnectionStatus_->setText(tr("Unlock wallet to finish setup"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
        lblConnectionStatus_->setToolTip(message);
      }
      updateWalletSwitcherState();
    }
    showWalletBalanceUnavailable(!isWalletUnlockRequiredRefusal(message));
    return;
  }

  if (method == "recovery.sync") {
    recoveryStatusPending_ = false;
    return;
  }
  if (method == "wallet.getbalance" || method == "recovery.balance") {
    if (method == "recovery.balance") recoveryBalancePending_ = false;
    showWalletBalanceUnavailable(code == -32603 &&
                                 message == kWalletCatchingUpRefusal);
    return;
  }

  if (handleExplorerRpcError(method, code, message)) {
    return;
  }

  // ALWAYS show error in dedicated error bar at bottom (doesn't overlap connection status).
  // Remember which call produced it: the bar clears as soon as that same call
  // succeeds, so a resolved condition never leaves a stale error behind.
  lblErrorMessage_->setText(QString("Error: %1 failed - %2 (code: %3)").arg(method).arg(message).arg(code));
  lblErrorMessage_->setToolTip(lblErrorMessage_->text());
  lblErrorMessage_->setVisible(true);
  errorMessageMethod_ = method;

  // Keep send UI usable after RPC failures.
  if (method == "wallet.sendtoaddress" || method == "sendtoaddress" ||
      method == "wallet.covenant.ctvfund" ||
      method == "wallet.transfer" || method == "wallet.unshield" || method == "wallet.shield" ||
      method == "wallet.sendrawtransaction" || method == "sendrawtransaction") {
    // Only a public payment reserves a change address. While it is reserved, a send counts as in progress.
    if (method.endsWith("sendtoaddress") && changeAddrMgr_ && !activeReservationId_.isEmpty()) {
      changeAddrMgr_->release(activeReservationId_);
      activeReservationId_.clear();
    }
    if (btnSend_) {
      btnSend_->setEnabled(true);
      updateSendModeUi();
    }
    if (lblSendStatus_) {
      if (isInputUtxoMissingError(message)) {
        handleSpendInputMissing(message);
      } else {
        lblSendStatus_->setText(QString("Error: %1").arg(message));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      }
    }
  }

  if (method == "wallet.consolidate") {
    consolidationInFlight_ = false;
    pendingConsolidateParams_ = {};
    // Re-enable the consolidate button on error
    if (btnConsolidate_) {
      btnConsolidate_->setEnabled(walletSendReady_ && !walletTransparentV3SendReady_);
      if (cachedUtxoCount_ > 50) {
        btnConsolidate_->setText(QString("Consolidate (%1 UTXOs)").arg(cachedUtxoCount_));
      }
    }
    QMessageBox::warning(this, tr("Consolidation Failed"),
      QString("Could not consolidate UTXOs.\n\n%1").arg(message));
    return;
  }

  if (method == "wallet.open") {
    const QString lowerMessage = message.toLower();
    const bool methodMissing =
      (code == -32601) ||
      lowerMessage.contains("unknown method") ||
      (lowerMessage.contains("method") && lowerMessage.contains("not found"));

    // Compatibility fallback for daemons that expose wallet.load instead of wallet.open.
    if (methodMissing && !pendingWalletOpenName_.isEmpty()) {
      const QString walletName = pendingWalletOpenName_;
      qWarning() << "wallet.open unavailable, retrying wallet.load for" << walletName;
      lblConnectionStatus_->setText(tr("Retrying wallet load"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      lblConnectionStatus_->setToolTip(QString("Retrying wallet: %1").arg(walletName));
      rpc_->callNamed("wallet.load", QJsonObject{{"name", walletName}});
      return;
    }
  }

  if (method == "wallet.open" || method == "wallet.load") {
    walletSwitchInFlight_ = false;
    pendingWalletOpenName_.clear();
    confirmedWalletOpenName_.clear();
    confirmedWalletOpenUnlocked_ = false;
    updateWalletSwitcherState();
    if (!currentWalletName_.isEmpty()) {
      checkRescanStatus();
      requestWalletBalance();
      rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
      rpc_->call("wallet.listunspent", QJsonArray());
      loadTransactionHistory();
    }
    QMessageBox::warning(this, tr("Wallet Load Failed"),
      QString("Could not load selected wallet.\n\n%1").arg(message));
    return;
  }

  // Deep reorg safe mode can temporarily block rescans; keep trying automatically.
  if (method == "wallet.rescanblockchain" && isRescanSafeModeError(message)) {
    walletRescanning_ = true;
    updateWalletUIState();
    scheduleSafeModeRescanRetry(message);
    return;
  }

  // Don't update connection status here - let ConnectionManager handle it
  // ConnectionManager provides more accurate and consistent state updates

  // Suppress error DIALOGS during daemon startup (but error bar still visible)
  if (suppressErrorDialogs_) {
    qDebug() << "  (Dialog suppressed during daemon startup)";
    return;
  }

  // Handle Taproot-required errors from mining RPCs
  if ((method == "mining.setaddress" || method == "mining.start" || method == "generatetoaddress") &&
      (message.contains("TAPROOT_REQUIRED", Qt::CaseInsensitive) ||
       message.contains("Taproot", Qt::CaseInsensitive) ||
       message.contains("P2TR", Qt::CaseInsensitive) ||
       code == -5)) {
    QMessageBox::warning(this, tr("Mining Address Not Eligible"),
      QString("<h3>Mining Requires a Taproot or P2MR Address</h3>"
              "<p>%1</p>"
              "<hr>"
              "<p><b>Solution:</b></p>"
              "<ol>"
              "<li>Go to Receive tab</li>"
              "<li>Generate a Taproot (din1p...) or Quantum-Safe P2MR (din1r...) address</li>"
              "<li>Return to Mining and click 'Use Wallet'</li>"
              "</ol>").arg(message));

    // Reset mining UI state
    isMining_ = false;
    activeMinerType_ = "none";
    setMiningModeControlsLocked(false);
    setMiningOutputCinematicEnabled(false);
    if (btnStartMining_) btnStartMining_->setEnabled(true);
    if (btnStopMining_) btnStopMining_->setEnabled(false);
    if (btnStartMining_) {
      btnStartMining_->setText(tr("Start Mining"));
      btnStartMining_->setStyleSheet(miningButtonStyle());
      btnStartMining_->setToolTip(tr("Click to start mining"));
    }
    if (lblMiningStatus_) {
      lblMiningStatus_->setText(miningStatusInactiveText() + " | Taproot address required");
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
    }
    return;
  }

  // DISABLED: First-run daemon start dialog (user reported as annoying/duplicate)
  // User should use the "▶️ Start Daemon" toolbar button instead
  if (false) {  // Permanently disabled - keep only toolbar button
    static bool shownFirstRunDialog = false;
    static bool showingDialog = false;

    if (showingDialog) {
      return;
    }

    if (!shownFirstRunDialog &&
        (message.contains("Connection refused", Qt::CaseInsensitive) ||
         message.contains("Unauthorized", Qt::CaseInsensitive) ||
         message.contains("cookie", Qt::CaseInsensitive))) {

    shownFirstRunDialog = true;
    showingDialog = true; // Block re-entry

    // Show friendly first-run dialog
    QMessageBox msgBox(this);
    msgBox.setWindowTitle(tr("Welcome to Dinero"));
    msgBox.setIcon(QMessageBox::Information);
    msgBox.setText(tr("<h2>Welcome to Dinero!</h2>"));
    msgBox.setInformativeText(
      "<p>The Dinero daemon (dinerod) is not running yet.</p>"
      "<p><b>Would you like to start it now?</b></p>"
      "<p style='font-size: 11px; color: #666;'>"
      "The daemon syncs the blockchain and processes transactions. "
      "It runs in the background and the GUI connects to it via RPC.</p>"
    );

    QPushButton *startBtn = msgBox.addButton("Start Daemon", QMessageBox::AcceptRole);
    QPushButton *cancelBtn = msgBox.addButton("Not Now", QMessageBox::RejectRole);
    msgBox.setDefaultButton(startBtn);

    msgBox.exec();

    if (msgBox.clickedButton() == startBtn) {
      // Start daemon in background
      QString appDir = QCoreApplication::applicationDirPath();
      QString daemonPath;

#if defined(Q_OS_MAC)
      // Priority 1: Bundled daemon in Resources (production)
      daemonPath = QDir(appDir).absoluteFilePath("../Resources/dinerod");

      // Priority 2: Same directory as GUI (development)
      if (!QFile::exists(daemonPath)) {
        daemonPath = QDir(appDir).absoluteFilePath("dinerod");
      }

      // Priority 3: Parent build directory (build/gui/dinero-qt -> build/dinerod)
      if (!QFile::exists(daemonPath)) {
        daemonPath = QDir(appDir).absoluteFilePath("../dinerod");
      }

      // Priority 4: Go up from app bundle (build/gui/dinero-qt -> ../../dinerod)
      if (!QFile::exists(daemonPath)) {
        daemonPath = QDir(appDir).absoluteFilePath("../../dinerod");
      }

      // Priority 5: Try system PATH
      if (!QFile::exists(daemonPath)) {
        daemonPath = QStandardPaths::findExecutable("dinerod");
      }
#elif defined(Q_OS_WIN)
      // Priority 1: Bundled daemon
      daemonPath = QDir(appDir).absoluteFilePath("dinerod.exe");

      // Priority 2: Parent build directory
      if (!QFile::exists(daemonPath)) {
        daemonPath = QDir(appDir).absoluteFilePath("../dinerod.exe");
      }

      // Priority 3: System PATH
      if (!QFile::exists(daemonPath)) {
        daemonPath = QStandardPaths::findExecutable("dinerod");
      }
#else
      // Priority 1: Bundled daemon
      daemonPath = QDir(appDir).absoluteFilePath("dinerod");

      // Priority 2: Parent build directory
      if (!QFile::exists(daemonPath)) {
        daemonPath = QDir(appDir).absoluteFilePath("../dinerod");
      }

      // Priority 3: System PATH
      if (!QFile::exists(daemonPath)) {
        daemonPath = QStandardPaths::findExecutable("dinerod");
      }
#endif

      if (QFile::exists(daemonPath)) {
        qDebug() << "✅ Found daemon at:" << daemonPath;

        // Store daemon process so we can shut it down cleanly on exit
        daemonProcess_ = new QProcess(this);

        // CRITICAL: use the same datadir that RpcClient expects.
        QString datadir = rpc_ ? rpc_->datadir() : QString();
        if (datadir.trimmed().isEmpty()) {
            datadir = defaultDineroDataDir();
        }

        qDebug() << "🗂️ Using datadir:" << datadir;

        QString outputError;
        if (!dinero::qt::configureDaemonOutput(daemonProcess_, datadir, &outputError)) {
          qWarning() << "Cannot configure daemon output:" << outputError;
          lblConnectionStatus_->setText(tr("Daemon start failed"));
          lblConnectionStatus_->setStyleSheet(headerPillStyle());
          delete daemonProcess_;
          daemonProcess_ = nullptr;
          showingDialog = false;
          return;
        }

        daemonProcess_->setProgram(daemonPath);
        daemonProcess_->setArguments(QStringList()
          << QString("--datadir=%1").arg(datadir)
          << dinero::qt::daemonLifetimeArgs()
          << QStringLiteral("--lightning.oracles.enable=0"));

        qDebug() << "🚀 Starting embedded daemon:" << daemonPath
                 << "--datadir=" << datadir
                 << "--embedded-parent-pid=" << QCoreApplication::applicationPid();

        connect(daemonProcess_, &QProcess::errorOccurred, [this](QProcess::ProcessError error) {
          qWarning() << "❌ Daemon process error:" << error;
          lblConnectionStatus_->setText(tr("Daemon start failed"));
          lblConnectionStatus_->setStyleSheet(headerPillStyle());
          // Don't show dialog - would create nested dialog crash
        });

        daemonProcess_->start();

        if (!daemonProcess_->waitForStarted(5000)) {
          qWarning() << "❌ Daemon failed to start!";
          lblConnectionStatus_->setText(tr("Daemon start failed"));
          lblConnectionStatus_->setStyleSheet(headerPillStyle());
          // Don't show dialog - would create nested dialog crash
          // Error is visible in status bar and user can see terminal output
          showingDialog = false;
          return;
        }

        qDebug() << "✅ Daemon process started successfully, PID:" << daemonProcess_->processId();

        lblConnectionStatus_->setText(tr("Starting daemon..."));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());

        // Give daemon time to start and write cookie, then try connecting
        QTimer::singleShot(5000, [this]() {
          qDebug() << "⏰ Attempting to load cookie and connect...";
          rpc_->loadCookie();
          refresh();
          lblConnectionStatus_->setText(tr("Connecting..."));
        });
      } else {
        QString appDir = QCoreApplication::applicationDirPath();
        QMessageBox::warning(this, tr("Daemon Not Found"),
          QString("Could not find dinerod.\n\n"
                  "Searched locations:\n"
                  "• %1\n"
                  "• System PATH\n\n"
                  "Please start the daemon manually or install it to your system PATH.\n\n"
                  "You can set DINERO_DAEMON_PATH environment variable to specify the location.").arg(daemonPath));
        lblConnectionStatus_->setText(tr("Daemon not found"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
      }
    } else {
      lblConnectionStatus_->setText(tr("Daemon not running"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
    }
    showingDialog = false; // Reset flag before returning
    return;
    }  // End of disabled first-run dialog (if false)
  }

  // Don't update connection status here - let ConnectionManager handle it
  // ConnectionManager provides more accurate and consistent state updates
  // The error is already shown in lblErrorMessage_ at the bottom
}

void MainWindow::updateStatus(const QJsonObject& info) {
  lblConnectionStatus_->setText(tr("Connected"));
  lblConnectionStatus_->setStyleSheet(headerPillStyle());
  lblConnectionStatus_->setToolTip(tr("Connected to local daemon."));

  // Clear any previous error messages on successful update
  lblErrorMessage_->setVisible(false);

  // Display network chain and connection info
  QString chain = info["chain"].toString("unknown");

  // Extract RPC/WS ports from current connections
  QString rpcServer = rpc_->currentServer();  // e.g., "http://127.0.0.1:20998/"
#ifdef DIN_EXPERIMENTAL_FEATURES
  QString wsServer = ws_->serverUrl();         // e.g., "ws://127.0.0.1:21001"
#else
  QString wsServer = "ws://disabled";          // WebSockets disabled in production
#endif

  // Parse ports
  QUrl rpcUrl(rpcServer);
  QUrl wsUrl(wsServer);
  int rpcPort = rpcUrl.port(20998);
  int wsPort = wsUrl.port(21001);

  lblNetworkInfo_->setText(QString("%1 | RPC %2 | WS %3")
    .arg(chain.toUpper())
    .arg(rpcPort)
    .arg(wsPort));
  lblNetworkInfo_->setStyleSheet(headerPillStyle());
  lblNetworkInfo_->setToolTip(QString("Chain: %1\nRPC: %2\nWS: %3").arg(chain, QString::number(rpcPort), QString::number(wsPort)));

  const int blocks = info.value("blocks").toInt(-1);
  const int headers = info.contains("headers") ? info.value("headers").toInt(blocks) : -1;
  if (blocks >= 0) {
    lblHeight_->setText(QString("Height: %1").arg(blocks));
    if (lblExplorerHeight_) {
      lblExplorerHeight_->setText(explorerIntegerText(blocks));
    }
  }
  if (headers >= 0) {
    if (blocks >= 0) noteNodeChainHeights(blocks, headers);
    lblHeaders_->setText(QString("Headers: %1").arg(headers));

    // Fallback sync status when wallet.getsyncstatus is unavailable.
    if (headers > blocks && blocks >= 0) {
      double progress = (blocks * 100.0) / headers;
      lblSyncProgress_->setText(syncProgressText(blocks, headers));
      lblSyncProgress_->setStyleSheet("QLabel { color: #d0d7df; font-weight: 600; background: #262b32; border: 1px solid #373d46; border-radius: 6px; padding: 5px; }");
    } else if (headers == blocks && blocks > 0) {
      lblSyncProgress_->setText(fullySyncedBadgeText());
      lblSyncProgress_->setStyleSheet("QLabel { color: #e1e6ec; font-weight: 600; background: #2b3037; border: 1px solid #3a4048; border-radius: 6px; padding: 5px; }");
    }
  }

  // Do not force connection count from blockchain.getinfo when field is absent.
  // Connections are sourced from getpeerinfo for consistency.
  if (info.contains("connections")) {
    lblConnections_->setText(QString("Connections: %1").arg(info["connections"].toInt()));
  }
  if (lblExplorerDifficulty_) {
    bool ok = false;
    const double difficulty = explorerJsonDouble(info.value("difficulty"), &ok);
    lblExplorerDifficulty_->setText(ok ? QLocale().toString(difficulty, 'f', 3) : "-");
  }
  if (lblExplorerSupply_) {
    const QString supply = explorerJsonString(info.value("moneysupply"));
    if (!supply.isEmpty()) {
      lblExplorerSupply_->setText(explorerDinString(supply) + " DIN");
    }
  }
}

void MainWindow::updateCompactTabs() {
  if (!mainTabs_) return;
  QTabBar* bar = mainTabs_->tabBar();
  // Restore every name (recording it first), then measure the full-name width.
  for (int i = 0; i < mainTabs_->count(); ++i) {
    if (bar->tabData(i).toString().isEmpty()) bar->setTabData(i, mainTabs_->tabText(i));
    const QString name = bar->tabData(i).toString();
    mainTabs_->setTabToolTip(i, name);
    if (mainTabs_->tabText(i) != name) mainTabs_->setTabText(i, name);
  }
  const bool compact = isVisible() && bar->sizeHint().width() > (bar->isHidden() ? width() : mainTabs_->width()) - 8;
  if (compact) {
    for (int i = 0; i < mainTabs_->count(); ++i) mainTabs_->setTabText(i, QString());
  }
}

void MainWindow::startUpdateChecks() {
  QUrl noticeUrl = UpdateChecker::defaultNoticeUrl();
#ifndef NDEBUG
  // Development only: point at a local notice file to exercise the banner.
  const QByteArray overrideUrl = qgetenv("DINERO_UPDATE_NOTICE_URL");
  if (!overrideUrl.isEmpty()) noticeUrl = QUrl::fromUserInput(QString::fromUtf8(overrideUrl));
#endif
  updateChecker_ = new UpdateChecker(new QNetworkAccessManager(this), UpdateChecker::defaultReleaseUrl(),
                                     noticeUrl, this);
  connect(updateChecker_, &UpdateChecker::resultReady, this,
          [this](const QString& tag, const QJsonObject& notice) {
            latestReleaseTag_ = tag;
            upgradeNotice_ = UpgradePolicy::parseNotice(notice, QStringLiteral("dinero-qt"));
            evaluateUpgradeBanner();
          });
  auto runCheck = [this]() {
    if (QSettings().value("updates/check_enabled", true).toBool()) updateChecker_->checkNow();
  };
  auto *timer = new QTimer(this);
  timer->setInterval(6 * 60 * 60 * 1000);
  connect(timer, &QTimer::timeout, this, runCheck);
  timer->start();
  QTimer::singleShot(5000, this, runCheck);
}

void MainWindow::evaluateUpgradeBanner() {
  if (!upgradeBanner_) return;
  const quint32 tip = quint32(qMax(0, cachedHeight_));
  const auto r = UpgradePolicy::evaluate(QStringLiteral(DINERO_QT_VERSION), latestReleaseTag_, upgradeNotice_, tip,
                                         nodeReleaseHeight_);
  quint32 activation = upgradeNotice_.present ? upgradeNotice_.activationHeight
                                              : (nodeReleaseHeight_ ? *nodeReleaseHeight_ : 0);
  if (r.state == UpgradePolicy::State::ScheduledReady && nodeReleaseHeight_) activation = *nodeReleaseHeight_;
  upgradeBanner_->setActivationHeight(activation);
  QString release = r.state == UpgradePolicy::State::UpdateAvailable ? latestReleaseTag_ : upgradeNotice_.minVersion;
  if (release.startsWith('v')) release.remove(0, 1);
  upgradeBanner_->present(r, release, chainTiming_.approxDuration(qMax<qint64>(0, r.blocksLeft)));
}

void MainWindow::requestMiningRewards(bool force) {
  if (!rpc_ || !lblRewardsHeadline_ || walletSwitchInFlight_) return;
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  if (!force) {
    if (now - miningRewardsRequestedAtMs_ < 20 * 1000) return;  // at most every 20 s
    // Same tip: refresh only every 5 minutes so "last found … ago" stays honest.
    if (cachedHeight_ == miningRewardsRequestedHeight_ && now - miningRewardsRequestedAtMs_ < 5 * 60 * 1000) return;
  }
  miningRewardsRequestedAtMs_ = now;
  miningRewardsRequestedHeight_ = cachedHeight_;
  rpc_->callNamedAs("wallet.listtransactions",
                    QJsonObject{{"count", kMiningRewardsPage}, {"offset", 0}, {"type", "mined"}},
                    miningRewardsReplyAlias());
}

// The newest payments of the open wallet, asked for when a block or the mempool
// changed something. The node leaves out the block rewards; one of an older
// version cannot, so its newest rows are looked through here.
void MainWindow::requestRecentPayments(bool force) {
  if (!rpc_ || !lblRecentPayments_ || walletSwitchInFlight_) return;
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  if (!force && (now - recentPaymentsRequestedAtMs_ < 20 * 1000 || cachedHeight_ == recentPaymentsRequestedHeight_)) return;
  recentPaymentsRequestedAtMs_ = now;
  recentPaymentsRequestedHeight_ = cachedHeight_;
  rpc_->callNamedAs("wallet.listtransactions",
                    recentPaymentsFromAll_ ? QJsonObject{{"count", 200}, {"offset", 0}, {"type", "all"}}
                                           : QJsonObject{{"count", kRecentPayments}, {"offset", 0}, {"type", "payments"}},
                    recentPaymentsReplyAlias());
}

QString MainWindow::recentPaymentsReplyAlias() const {
  return QStringLiteral("overview.payments:%1").arg(miningRewardsScopeGeneration_);
}

void MainWindow::updateRecentPayments(const QJsonArray& transactions) {
  int row = 0;
  for (const auto& entry : transactions) {
    const auto tx = entry.toObject();
    const auto payment = dinero::qt::describePayment(tx);
    if (payment.kind == QLatin1String("mined")) continue;
    if (row == kRecentPayments) break;
    const auto when = QDateTime::fromSecsSinceEpoch(tx.value("time").toVariant().toLongLong());
    const QString words[] = {when.toString("yyyy-MM-dd  HH:mm"), payment.type, payment.amount + " DIN",
                             payment.expired || payment.confirmations == 0 ? payment.status()
                             : payment.settled() ? tr("Confirmed")
                                                 : tr("%1 of %2 confirmations").arg(payment.confirmations).arg(payment.needed)};
    const QString looks[] = {"color: #9aa4b2;", "font-weight: 600;", "font-weight: 600; color: " + payment.color + ";",
                             payment.settled() ? "color: #9aa4b2;" : "color: #f0b429;"};
    for (int column = 0; column < 4; ++column) {
      auto* cell = recentPaymentCells_.at(row * 4 + column);
      cell->setText(words[column]);
      cell->setStyleSheet("QLabel { font-size: 12px; " + looks[column] + " }");
      cell->show();
    }
    ++row;
  }
  for (int i = row * 4; i < recentPaymentCells_.size(); ++i) recentPaymentCells_.at(i)->hide();
  lblRecentPayments_->setText(row > 0 ? tr("What you sent and received last.")
      : transactions.isEmpty() ? tr("Nothing sent or received yet.")
                               : tr("Only mining rewards lately. Older payments are under All payments."));
}

// The rows that are shown stay: a wallet that is catching up says so elsewhere.
void MainWindow::recentPaymentsRefused(const QString& message) {
  if (!recentPaymentsFromAll_ && message.contains(QLatin1String("Invalid type"))) {
    recentPaymentsFromAll_ = true;
    requestRecentPayments(true);
    return;
  }
  recentPaymentsRequestedHeight_ = -1;  // ask again with the next poll
}

// The technical state of this node's validation. It is kept up to date with
// everything else and shown in the My node window.
void MainWindow::createValidationValues() {
  const auto value = [this](const QString& text, const char* style) {
    auto* label = new QLabel(text, this);
    label->setStyleSheet(QLatin1String(style));
    label->hide();
    return label;
  };
  // Values come from one guarded accumulator snapshot via
  // blockchain.getutreexocommitment.
  lblUtreexoHealth_ = value(tr("Health: --"), "QLabel { font-size: 12px; font-weight: bold; color: #2d8a4e; }");
  lblUtreexoRole_ = value(tr("Role: --"), "QLabel { font-size: 11px; color: #c5ced8; }");
  lblUtreexoState_ = value(tr("State: --"), "QLabel { font-size: 11px; color: #c5ced8; }");
  lblUtreexoStorage_ = value(tr("Storage: --"), "QLabel { font-size: 11px; color: #868e96; }");
  lblPqOverviewRatio_ = value(tr("PQ Ratio: --"), "QLabel { font-size: 12px; font-weight: bold; color: #d6dde6; }");
  lblPqOverviewUtxos_ = value(tr("P2MR UTXOs: --"), "QLabel { font-size: 11px; color: #c5ced8; }");
  lblPqOverviewScheme_ = value(tr("Active: ML-DSA-65"), "QLabel { font-size: 11px; color: #868e96; }");
}

QWidget* MainWindow::validationPage() {
  auto* page = new QWidget;
  page->setObjectName("nodeValidation");
  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(0, 8, 0, 0);
  layout->setSpacing(10);
  QList<QPair<QLabel*, QLabel*>> pairs;
  const auto box = [&](const QString& title, const QString& note, std::initializer_list<QLabel*> values) {
    auto* group = new QGroupBox(title);
    auto* column = new QVBoxLayout(group);
    column->setContentsMargins(12, 12, 12, 10);
    column->setSpacing(5);
    auto* hint = new QLabel(note);
    hint->setWordWrap(true);
    hint->setStyleSheet("QLabel { font-size: 11px; color: #9aa4b2; }");
    column->addWidget(hint);
    for (auto* value : values) {
      auto* shown = new QLabel;
      shown->setWordWrap(true);
      column->addWidget(shown);
      pairs.append(qMakePair(value, shown));
    }
    layout->addWidget(group);
  };
  box(tr("Utreexo Validation"), tr("How this node checks the coins of every block, and what it needs for that."),
      {lblUtreexoHealth_, lblUtreexoRole_, lblUtreexoState_, lblUtreexoStorage_});
  box(tr("Post-Quantum"), tr("The share of this wallet's coins on quantum-resistant (P2MR) addresses."),
      {lblPqOverviewRatio_, lblPqOverviewUtxos_, lblPqOverviewScheme_});
  layout->addStretch(1);
  const auto copy = [pairs] {
    for (const auto& [from, to] : pairs) {
      if (to->text() != from->text()) to->setText(from->text());
      if (to->toolTip() != from->toolTip()) to->setToolTip(from->toolTip());
      const auto look = from->property("dineroNightQss").isValid() ? from->property("dineroNightQss").toString() : from->styleSheet();
      if (to->property("validationLook").toString() != look) {
        to->setProperty("validationLook", look);
        to->setStyleSheet(look);
      }
    }
  };
  copy();
  auto* timer = new QTimer(page);
  connect(timer, &QTimer::timeout, page, copy);
  timer->start(1000);
  return page;
}

QString MainWindow::miningRewardsReplyAlias() const {
  return QStringLiteral("overview.miningrewards:%1").arg(miningRewardsScopeGeneration_);
}

void MainWindow::updateMiningRewards(const QJsonArray& rewards) {
  if (!lblRewardsHeadline_) return;
  const MiningRewardsSummary summary =
      summarizeMiningRewards(rewards, QDateTime::currentSecsSinceEpoch(), kMiningRewardsPage);
  const MiningRewardsText text = miningRewardsText(summary, chainTiming_);
  miningRewardsVerifiedAtMs_ = QDateTime::currentMSecsSinceEpoch();
  miningRewardsVerifiedAny_ = summary.any;
  miningRewardsVerifiedMaturing_ = text.maturing;
  miningRewardsVerifiedLastFound_ = text.lastFound;
  lblRewardsHeadline_->setText(text.headline);
  lblRewardsPeriod_->setText(text.period);
  lblRewardsMaturing_->setText(text.maturing);
  lblRewardsMaturing_->setVisible(!text.maturing.isEmpty());
  lblRewardsLastFound_->setText(text.lastFound);
  lblRewardsLastFound_->setVisible(!text.lastFound.isEmpty());

  // Forget cached matches as soon as a payment leaves the selected
  // history, changes height or loses confirmations during a reorg.
  if (!verifiedMiningBlocks_.isEmpty()) {
    QHash<QString, QPair<int, int>> before;
    for (const auto& tx : std::as_const(miningHistory_)) {
      const auto row = tx.toObject();
      before.insert(row.value("txid").toString().toLower(),
                    {row.value("height").toInt(), row.value("confirmations").toInt()});
    }
    QHash<QString, QString> continuous;
    for (const auto& tx : rewards) {
      const auto row = tx.toObject();
      const auto id = row.value("txid").toString().toLower();
      const auto prior = before.value(id);
      if (verifiedMiningBlocks_.contains(id) && prior.first == row.value("height").toInt() &&
          prior.second <= row.value("confirmations").toInt() && row.value("category") != "orphan")
        continuous.insert(id, verifiedMiningBlocks_.value(id));
    }
    verifiedMiningBlocks_.swap(continuous);
  }
  miningHistory_ = rewards;
  miningHistoryReady_ = true;
  if (networkPulse_) {
    QHash<int, double> paid;
    for (const auto& tx : rewards) {
      const auto row = tx.toObject();
      if (row.value("category") != "orphan" && row.value("height").toInt() > 0) paid[row.value("height").toInt()] += row.value("amount").toDouble();
    }
    networkPulse_->ribbon()->setRewards(paid);
  }
  refreshMiningEarnings();
}

void MainWindow::publishMiningEarnings() {
  if (!lblAddressRewards_) return;
  lblAddressRewards_->hide();
  if (isMining_ && isPoolProcessMinerType(activeMinerType_) && pendingPayoutChecks_.isEmpty() &&
      poolPayoutAddress_ == earningsAddress() && !miningPayouts_.isEmpty()) {
    const auto now = QDateTime::currentSecsSinceEpoch();
    MiningRewardsSummary pool;
    for (const auto& p : std::as_const(miningPayouts_)) {
      if (p.origin != RewardOrigin::Pool) continue;
      pool.any = true;
      if (p.time > 0 && now - p.time <= 86400) pool.una24h += p.una;
      if (p.confirmations < kMiningRewardMaturity) {
        pool.maturingUna += p.una;
        pool.nextUnlockBlocks = qMin(kMiningRewardMaturity - p.confirmations,
                                     pool.nextUnlockBlocks.value_or(kMiningRewardMaturity));
      }
    }
    const bool incomplete = summarizeMiningRewards(miningHistory_, now, kMiningRewardsPage).truncated;
    if (pool.any && !incomplete) {
      lblAddressRewards_->setText(tr("Pool") + "  ·  24h  " + formatDinAmount(pool.una24h));
      lblAddressRewards_->setToolTip(tr("Address:") + " " + poolPayoutAddress_ + "\n" +
          miningRewardsText(pool, chainTiming_).maturing + "\n" +
          tr("Each mining reward becomes available after 100 confirmations."));
      lblAddressRewards_->show();
    }
  }
  Q_EMIT miningEarningsChanged();
}

void MainWindow::showMiningRewardsWaiting() {
  if (!lblRewardsHeadline_) return;
  if (miningRewardsVerifiedAtMs_ == 0) {
    showMiningRewardsUnavailable();
    lblRewardsPeriod_->setText(QStringLiteral("Waiting for current wallet history"));
    return;
  }
  resetMiningEarnings();
  const QString verifiedAt = QDateTime::fromMSecsSinceEpoch(miningRewardsVerifiedAtMs_)
                                 .toUTC().toString("yyyy-MM-dd HH:mm:ss 'UTC'");
  lblRewardsPeriod_->setText(
      QString(miningRewardsVerifiedAny_
                  ? "Last 24 hours as of %1 · waiting for current wallet history"
                  : "Wallet history as of %1 · waiting for current wallet history")
          .arg(verifiedAt));
  lblRewardsMaturing_->setText(miningRewardsVerifiedMaturing_.isEmpty()
                                  ? QString()
                                  : miningRewardsVerifiedMaturing_ + " (at last verification)");
  lblRewardsMaturing_->setVisible(!miningRewardsVerifiedMaturing_.isEmpty());
  lblRewardsLastFound_->setText(miningRewardsVerifiedLastFound_.isEmpty()
                                   ? QString()
                                   : miningRewardsVerifiedLastFound_ + " (at last verification)");
  lblRewardsLastFound_->setVisible(!miningRewardsVerifiedLastFound_.isEmpty());
}

void MainWindow::showMiningRewardsUnavailable() {
  resetMiningEarnings();
  if (!lblRewardsHeadline_) return;
  miningRewardsVerifiedAtMs_ = 0;
  miningRewardsVerifiedAny_ = false;
  miningRewardsVerifiedMaturing_.clear();
  miningRewardsVerifiedLastFound_.clear();
  lblRewardsHeadline_->setText(QStringLiteral("Mining rewards unavailable"));
  lblRewardsPeriod_->setText(QStringLiteral("Wallet history is not ready"));
  lblRewardsMaturing_->clear();
  lblRewardsMaturing_->setVisible(false);
  lblRewardsLastFound_->clear();
  lblRewardsLastFound_->setVisible(false);
}

void MainWindow::refreshTimingText() {
  // Block targets stay fixed; only the time estimates follow the node's block time.
  if (cmbFeePreset_ && cmbFeePreset_->count() >= 3) {
    cmbFeePreset_->setItemText(0, tr("Low (25+ blocks, %1)").arg(chainTiming_.approxDuration(25)));
    cmbFeePreset_->setItemText(1, tr("Normal (6 blocks, %1)").arg(chainTiming_.approxDuration(6)));
    cmbFeePreset_->setItemText(2, tr("High (2 blocks, %1)").arg(chainTiming_.approxDuration(2)));
  }
  if (cmbTimelockUnit_) {
    cmbTimelockUnit_->setToolTip(QString("Estimated from the network's current block time (%1 s). "
                                         "The lock starts at funding confirmation and is enforced in "
                                         "blocks, not wall-clock time.").arg(chainTiming_.blockSeconds));
  }
}

void MainWindow::updateEconomics(const QJsonObject& economics) {
  chainTiming_ = ChainTiming::fromEconomics(economics);
  refreshTimingText();
  // Update Overview tab labels
  if (lblPhase_) {
    // Use halving epoch instead of non-existent "phase"
    if (economics.contains("current_halving_epoch")) {
      // Next halving block and roughly when, at the node's block time.
      const qint64 interval = economics.value("halving_interval").toInteger(1314000);
      const qint64 epoch = economics["current_halving_epoch"].toInt();
      const qint64 nextHalving = (epoch + 1) * interval + 1;  // halvings = (height - 1) / interval
      const qint64 blocksLeft = nextHalving - qMax(0, cachedHeight_);
      QString until = chainTiming_.approxDuration(blocksLeft);
      until.replace(QStringLiteral(" years"), QStringLiteral(" Years"));
      until.replace(QStringLiteral(" year"), QStringLiteral(" Year"));
      lblPhase_->setText(cachedHeight_ > 0 && blocksLeft > 0
          ? QString("Next halving: Block %1 · %2").arg(nextHalving).arg(until)
          : QString("Next halving: Block %1").arg(nextHalving));
      const double reward = economics.value("next_block_reward_din").toString().toDouble();
      const double done = cachedHeight_ > 0 && blocksLeft > 0 && blocksLeft <= interval ? double(interval - blocksLeft) / interval : 0;
      const double first = economics.value("initial_reward_din").toString().toDouble();
      const double tail = economics.value("tail_emission_una").toDouble() / 1e8;
      QVector<int> years;
      const auto now = QDateTime::currentDateTime();
      for (qint64 step = 0; step < 12; ++step)
        years.append(step <= epoch || cachedHeight_ <= 0 ? 0
            : now.addSecs((blocksLeft + (step - epoch - 1) * interval) * chainTiming_.blockSeconds).date().year());
      rewardSteps_->setSchedule(first, tail, int(epoch), done, years);
      rewardSteps_->setVisible(!rewardSteps_->steps().isEmpty());
      lblHalvingNote_->setText(reward > 0 && cachedHeight_ > 0
          ? tr("%1% of the way. A block pays %2 DIN now and %3 DIN after it.")
                .arg(QLocale().toString(100 * done, 'f', 1), QLocale().toString(reward, 'g', 10), QLocale().toString(qMax(reward / 2, tail), 'g', 10))
          : QString());
      if (networkPulse_)
        networkPulse_->setFact(NetworkPulse::Halving, cachedHeight_ > 0 && blocksLeft > 0 ? chainTiming_.approxDuration(blocksLeft)
                                                                                         : QString());
    } else {
      lblPhase_->setVisible(false); // Hide if not available
    }
  }
  if (networkPulse_ && economics.contains("next_block_reward_din"))
    networkPulse_->setFact(NetworkPulse::Reward, overviewDinText(economics.value("next_block_reward_din")) + " DIN");
  if (lblReward_) {
    lblReward_->setText(QString("Next Reward: %1 DIN").arg(economics["next_block_reward_din"].toString()));
  }
  if (lblSupply_ && economics.contains("current_supply_din")) {
    const QString supply = overviewDinText(economics.value("current_supply_din"));
    if (!supply.isEmpty()) {
      lblSupply_->setText(QString("Supply: %1 DIN").arg(supply));
      lblSupply_->setToolTip(
          QString("Current issued supply from economics.getinfo.\nMonetary policy: %1")
              .arg(economics.value("monetary_policy").toString("PoW mining")));
    }
  }

  // Update mining tab labels (if mining tab exists)
  if (lblMiningPhase_) {
    // Use halving epoch instead of non-existent "phase"
    if (economics.contains("current_halving_epoch")) {
      lblMiningPhase_->setText(QString("Halving Epoch: %1").arg(economics["current_halving_epoch"].toInt()));
    } else {
      lblMiningPhase_->setVisible(false);
    }
  }
  if (lblNextReward_) {
    lblNextReward_->setText(QString("Next Reward: %1 DIN").arg(economics["next_block_reward_din"].toString()));
  }
  if (txtMiningInfo_) {
    QJsonDocument doc(economics);
    txtMiningInfo_->setText(doc.toJson(QJsonDocument::Indented));
  }
}

int MainWindow::livePeerCountForStatusStrip() const {
  bool ok = false;

  if (lblConnections_) {
    const QString text = lblConnections_->text();
    const int count = text.section(':', 1).trimmed().section(' ', 0, 0).toInt(&ok);
    if (ok) {
      return count;
    }
  }

  if (lblPeersCount_) {
    const int count = lblPeersCount_->property("peerCount").toInt(&ok);
    if (ok) {
      return count;
    }
  }

  if (tblPeers_) {
    return tblPeers_->rowCount();
  }

  return cachedPeerCount_;
}

void MainWindow::refreshAiStatusStrip() {
  if (!aiStatusStrip_) {
    return;
  }

  aiStatusStrip_->updateStatus(cachedHeight_, cachedHeaders_, livePeerCountForStatusStrip(),
                               cachedBalance_, cachedMiningActive_, cachedHashrate_,
                               cachedBridgeActive_, cachedProofCacheEntries_);
}

void MainWindow::updateBridgeTab(const QJsonObject& stats) {
  const bool active = stats["bridge_enabled"].toBool();
  const qint64 proofRequestsTotal = stats["proof_requests_total"].toVariant().toLongLong();
  const qint64 proofRequestsRejected = stats["proof_requests_rejected"].toVariant().toLongLong();
  const qint64 proofRequestsCoalesced = stats["proof_requests_coalesced"].toVariant().toLongLong();
  const qint64 proofQueueDepth = stats["proof_queue_depth"].toVariant().toLongLong();
  const qint64 proofQueueCapacity = stats["proof_queue_capacity"].toVariant().toLongLong();
  const qint64 activeGenerations = stats["active_generations"].toVariant().toLongLong();
  const qint64 blockCacheEntries = stats["block_cache_entries"].toVariant().toLongLong();
  const qint64 txCacheEntries = stats["tx_cache_entries"].toVariant().toLongLong();
  const qint64 indexedHeights = stats["indexed_heights"].toVariant().toLongLong();
  const qint64 indexedBlocks = stats["indexed_blocks"].toVariant().toLongLong();
  const qint64 evictions = stats["evictions"].toVariant().toLongLong();
  const double hitRate = stats["hit_rate"].toDouble();
  const double proofP50 = stats["proof_generation_p50_ms"].toDouble();
  const double proofP95 = stats["proof_generation_p95_ms"].toDouble();
  const double queueP50 = stats["queue_wait_p50_ms"].toDouble();
  const double queueP95 = stats["queue_wait_p95_ms"].toDouble();
  const bool busy = proofQueueDepth > 0 || activeGenerations > 0;
  const bool backpressure = proofRequestsRejected > 0 || (proofQueueCapacity > 0 && proofQueueDepth >= proofQueueCapacity);
  const bool hasTraffic = proofRequestsTotal > 0 || blockCacheEntries > 0 || txCacheEntries > 0;

  if (lblBridgeStatus_) {
    if (!active) {
      lblBridgeStatus_->setText(tr("Disabled"));
      lblBridgeStatus_->setStyleSheet("QLabel { color: #868e96; font-size: 13px; font-weight: bold; }");
    } else if (backpressure) {
      lblBridgeStatus_->setText(tr("Enabled / Backpressure"));
      lblBridgeStatus_->setStyleSheet("QLabel { color: #ff922b; font-size: 13px; font-weight: bold; }");
    } else if (busy) {
      lblBridgeStatus_->setText(tr("Enabled / Serving"));
      lblBridgeStatus_->setStyleSheet("QLabel { color: #51cf66; font-size: 13px; font-weight: bold; }");
    } else if (hasTraffic) {
      lblBridgeStatus_->setText(tr("Enabled / Warm"));
      lblBridgeStatus_->setStyleSheet("QLabel { color: #74c0fc; font-size: 13px; font-weight: bold; }");
    } else {
      lblBridgeStatus_->setText(tr("Enabled / Idle"));
      lblBridgeStatus_->setStyleSheet("QLabel { color: #74c0fc; font-size: 13px; font-weight: bold; }");
    }
  }

  if (lblBridgeSummary_) {
    QString summary;
    QString style =
        "QLabel { background: #232930; color: #cdd6e0; border: 1px solid #353c46; "
        "padding: 10px 12px; border-radius: 8px; font-size: 12px; }";
    if (!active) {
      summary = "Utreexo proof serving is disabled in this daemon. This node can still validate locally, but it is not advertising proof-serving capacity to stateless peers.";
      style =
          "QLabel { background: #2a2e35; color: #adb5bd; border: 1px solid #3b414b; "
          "padding: 10px 12px; border-radius: 8px; font-size: 12px; }";
    } else if (!hasTraffic) {
      summary = "Proof serving is enabled and ready. No proof requests have been served in this process yet, so zero counters here mean idle traffic, not a broken wallet.";
    } else if (backpressure) {
      summary = QString("Proof serving has seen backpressure: %1 request(s) rejected with queue depth %2/%3.")
          .arg(QLocale().toString(proofRequestsRejected))
          .arg(QLocale().toString(proofQueueDepth))
          .arg(QLocale().toString(proofQueueCapacity));
      style =
          "QLabel { background: #33270f; color: #ffd8a8; border: 1px solid #7a5a1f; "
          "padding: 10px 12px; border-radius: 8px; font-size: 12px; }";
    } else if (busy) {
      summary = QString("Proof service is actively working: queue %1/%2, active generations %3, P50 generation latency %4 ms.")
          .arg(QLocale().toString(proofQueueDepth))
          .arg(QLocale().toString(proofQueueCapacity))
          .arg(QLocale().toString(activeGenerations))
          .arg(QString::number(proofP50, 'f', 1));
    } else {
      summary = QString("Proof service is warm and idle: %1 request(s), %2 cached proof entries, hit rate %3%.")
          .arg(QLocale().toString(proofRequestsTotal))
          .arg(QLocale().toString(blockCacheEntries + txCacheEntries))
          .arg(QString::number(hitRate * 100.0, 'f', 1));
    }
    lblBridgeSummary_->setText(summary);
    lblBridgeSummary_->setStyleSheet(style);
  }

  auto fmtInt = [&](const QString& key) {
    return QLocale().toString(stats[key].toVariant().toLongLong());
  };

  if (lblBridgeRequests_)
    lblBridgeRequests_->setText(QString("%1 total, %2 coalesced, %3 rejected")
        .arg(fmtInt("proof_requests_total"))
        .arg(fmtInt("proof_requests_coalesced"))
        .arg(fmtInt("proof_requests_rejected")));
  if (lblBridgeQueue_)
    lblBridgeQueue_->setText(QString("%1 / %2")
        .arg(fmtInt("proof_queue_depth"))
        .arg(fmtInt("proof_queue_capacity")));
  if (lblBridgeCacheHits_)
    lblBridgeCacheHits_->setText(fmtInt("hits"));
  if (lblBridgeCacheMisses_)
    lblBridgeCacheMisses_->setText(fmtInt("misses"));
  if (lblBridgeHitRate_)
    lblBridgeHitRate_->setText(QString("%1%").arg(hitRate * 100.0, 0, 'f', 1));
  if (lblBridgeBlockEntries_)
    lblBridgeBlockEntries_->setText(QString("%1 / %2").arg(fmtInt("block_cache_entries")).arg(fmtInt("block_cache_capacity")));
  if (lblBridgeTxEntries_)
    lblBridgeTxEntries_->setText(QString("%1 / %2").arg(fmtInt("tx_cache_entries")).arg(fmtInt("tx_cache_capacity")));
  if (lblBridgeIndexed_)
    lblBridgeIndexed_->setText(QString("%1 heights, %2 blocks")
        .arg(fmtInt("indexed_heights"))
        .arg(fmtInt("indexed_blocks")));
  if (lblBridgeEvictions_)
    lblBridgeEvictions_->setText(QString("%1 evictions, TTL %2s / %3s")
        .arg(fmtInt("evictions"))
        .arg(fmtInt("block_cache_ttl_seconds"))
        .arg(fmtInt("tx_cache_ttl_seconds")));
  if (lblBridgeWorkers_)
    lblBridgeWorkers_->setText(fmtInt("proof_workers"));
  if (lblBridgeActiveGens_)
    lblBridgeActiveGens_->setText(fmtInt("active_generations"));
  if (lblBridgeLatency_)
    lblBridgeLatency_->setText(QString("P50: %1ms  P95: %2ms  P99: %3ms")
        .arg(proofP50, 0, 'f', 1)
        .arg(proofP95, 0, 'f', 1)
        .arg(stats["proof_generation_p99_ms"].toDouble(), 0, 'f', 1));
  if (lblBridgeQueueWait_)
    lblBridgeQueueWait_->setText(QString("P50: %1ms  P95: %2ms  P99: %3ms")
        .arg(queueP50, 0, 'f', 1)
        .arg(queueP95, 0, 'f', 1)
        .arg(stats["queue_wait_p99_ms"].toDouble(), 0, 'f', 1));
  if (lblBridgePriority_)
    lblBridgePriority_->setText(QString("tip %1/%2  recent %3/%4  historical %5/%6")
        .arg(fmtInt("tip_priority_accepted"))
        .arg(fmtInt("tip_priority_rejected"))
        .arg(fmtInt("recent_priority_accepted"))
        .arg(fmtInt("recent_priority_rejected"))
        .arg(fmtInt("historical_priority_accepted"))
        .arg(fmtInt("historical_priority_rejected")));
  if (lblBridgeTasks_)
    lblBridgeTasks_->setText(QString("%1 completed, %2 failed")
        .arg(fmtInt("proof_tasks_completed")).arg(fmtInt("proof_tasks_failed")));
}

void MainWindow::updateWallet(const QString& address) {
  edtAddress_->setText(address);
  txtValidation_->setText(tr("New address generated!"));
}

void MainWindow::setExplorerStatus(const QString& text, bool warning) {
  if (!lblExplorerStatus_) {
    return;
  }
  lblExplorerStatus_->setText(text);
  lblExplorerStatus_->setStyleSheet(warning
      ? "QLabel { color: #f2d2a0; background: #2f2820; border: 1px solid #5a4630; border-radius: 8px; padding: 8px 10px; }"
      : "QLabel { color: #aab4c2; background: #20252b; border: 1px solid #333a43; border-radius: 8px; padding: 8px 10px; }");
}

void MainWindow::resetExplorerDetailTables() {
  if (lblExplorerSummary_) {
    lblExplorerSummary_->clear();
    lblExplorerSummary_->hide();
  }
  if (tblExplorerTransactions_) {
    tblExplorerTransactions_->setRowCount(0);
    tblExplorerTransactions_->hide();
  }
  if (tblExplorerInputs_) {
    tblExplorerInputs_->setRowCount(0);
    tblExplorerInputs_->hide();
  }
  if (tblExplorerOutputs_) {
    tblExplorerOutputs_->setRowCount(0);
    tblExplorerOutputs_->hide();
  }
  if (tblExplorerUTXOs_) {
    tblExplorerUTXOs_->setRowCount(0);
    tblExplorerUTXOs_->hide();
  }
  if (txtBlockData_) {
    txtBlockData_->show();
    txtBlockData_->clear();
  }
  explorerBlockTransactionRows_.clear();
}

void MainWindow::updateExplorer(const QJsonValue& block) {
  if (block.isObject()) {
    displayExplorerBlock(block.toObject(), true);
    return;
  }

  QJsonDocument doc(QJsonObject{{"result", block}});
  txtBlockData_->setText(doc.toJson(QJsonDocument::Indented));
}

void MainWindow::showExplorerWindow() {
  if (!explorerWindow_) {
    return;
  }
  // show() leaves a window minimized to the Dock where it is; restore it.
  explorerWindow_->setWindowState(explorerWindow_->windowState() & ~Qt::WindowMinimized);
  explorerWindow_->show();
  explorerWindow_->raise();
  explorerWindow_->activateWindow();
}

void MainWindow::openBlockInExplorer(const QString& hash) {
  if (hash.isEmpty()) return;
  edtBlockHash_->setText(hash);
  pendingExplorerBlockHash_ = hash;
  pendingExplorerTxLookup_.clear();
  pendingExplorerTxFallbackBlockHash_.clear();
  resetExplorerDetailTables();
  setExplorerStatus(QString("Loading block %1...").arg(explorerShortValue(hash)));
  rpc_->call("blockchain.getblock", QJsonArray{hash, 1});
  // Pressed on Overview, the detail this loads is in a window the user cannot
  // see yet. Bring it up.
  showExplorerWindow();
}

void MainWindow::updateExplorerRecentBlocks(int height) {
  if (!tblRecentBlocks_ || height < 0) {
    return;
  }
  if (explorerLatestBlocksHeight_ == height && tblRecentBlocks_->rowCount() > 0) {
    return;
  }

  explorerLatestBlocksHeight_ = height;
  pendingExplorerRecentHeights_.clear();
  explorerRecentBlockRows_.clear();
  pendingExplorerRecentHeight_ = -1;

  // Retain ten recent blocks; the compact Overview card shows five at once
  // and exposes the rest through its vertical scrollbar.
  const int rowCount = std::min(10, height + 1);
  tblRecentBlocks_->setRowCount(rowCount);
  for (int row = 0; row < rowCount; ++row) {
    const int blockHeight = height - row;
    explorerRecentBlockRows_.insert(QString::number(blockHeight), row);
    pendingExplorerRecentHeights_.append(blockHeight);
    tblRecentBlocks_->setItem(row, 0, explorerItem(explorerIntegerText(blockHeight)));
    tblRecentBlocks_->setItem(row, 1, explorerItem("loading..."));
    tblRecentBlocks_->setItem(row, 2, explorerItem("-"));
    tblRecentBlocks_->setItem(row, 3, explorerItem("-"));
    tblRecentBlocks_->setItem(row, 4, explorerItem("-"));
  }

  requestNextExplorerRecentBlock();
}

void MainWindow::requestNextExplorerRecentBlock() {
  if (!rpc_ || pendingExplorerRecentHeight_ >= 0 || pendingExplorerRecentHeights_.isEmpty()) {
    return;
  }
  pendingExplorerRecentHeight_ = pendingExplorerRecentHeights_.takeFirst();
  rpc_->call("blockchain.getblockhash", QJsonArray{pendingExplorerRecentHeight_});
}

void MainWindow::displayExplorerBlock(const QJsonObject& block, bool mainDetail) {
  const QString hash = block.value("hash").toString();
  const qint64 height = explorerJsonInt64(block.value("height"));
  const qint64 time = explorerJsonInt64(block.value("time"));
  const QJsonArray txValues = block.value("tx").toArray(block.value("transactions").toArray());

  QStringList txids;
  for (const QJsonValue& value : txValues) {
    if (value.isString()) {
      txids.append(value.toString());
    } else if (value.isObject()) {
      const QJsonObject obj = value.toObject();
      const QString txid = obj.value("txid").toString(obj.value("hash").toString());
      if (!txid.isEmpty()) {
        txids.append(txid);
      }
    }
  }

  const int recentRow = explorerRecentBlockRows_.value(hash, -1);
  if (recentRow >= 0 && tblRecentBlocks_) {
    tblRecentBlocks_->setItem(recentRow, 0, explorerItem(explorerIntegerText(height)));
    auto* hashItem = explorerItem(explorerShortValue(hash), hash);
    hashItem->setData(Qt::UserRole, hash);
    tblRecentBlocks_->setItem(recentRow, 1, hashItem);
    tblRecentBlocks_->setItem(recentRow, 2, explorerItem(explorerRelativeTime(time), explorerFullDate(time)));
    tblRecentBlocks_->setItem(recentRow, 3, explorerItem(QString::number(txids.size())));
    tblRecentBlocks_->setItem(recentRow, 4, explorerItem(explorerJsonString(block.value("nonce"))));
    if (networkPulse_) networkPulse_->ribbon()->setBlock({int(height), time, int(txids.size()), hash});
  }

  if (!mainDetail) {
    requestNextExplorerRecentBlock();
    return;
  }

  resetExplorerDetailTables();

  const QString previous = block.value("previousblockhash").toString("genesis");
  const QString bits = explorerJsonString(block.value("bits"));
  const QString merkle = block.value("merkleroot").toString("-");
  const QString utreexo =
      block.value("utreexocommitment").toString(
      block.value("utreexo_commitment").toString(
      block.value("utreexoRoot").toString(
      block.value("utreexo_root").toString("-"))));

  lblExplorerSummary_->setText(
      QString("<b>Block #%1</b><br>"
              "<b>Hash:</b> %2<br>"
              "<b>Previous:</b> %3<br>"
              "<b>Time:</b> %4 (%5)<br>"
              "<b>Transactions:</b> %6 &nbsp;&nbsp; <b>Nonce:</b> %7 &nbsp;&nbsp; <b>Bits:</b> %8<br>"
              "<b>Merkle Root:</b> %9<br>"
              "<b>Utreexo Root:</b> %10")
          .arg(explorerIntegerText(height),
               hash.toHtmlEscaped(),
               previous.toHtmlEscaped(),
               explorerFullDate(time).toHtmlEscaped(),
               explorerRelativeTime(time).toHtmlEscaped())
          .arg(txids.size())
          .arg(explorerJsonString(block.value("nonce")).toHtmlEscaped(),
               bits.toHtmlEscaped(),
               merkle.toHtmlEscaped(),
               utreexo.toHtmlEscaped()));
  lblExplorerSummary_->show();

  txtBlockData_->setText(QJsonDocument(block).toJson(QJsonDocument::Indented));
  setExplorerStatus(QString("Showing block #%1 with %2 transaction%3.")
      .arg(explorerIntegerText(height))
      .arg(txids.size())
      .arg(txids.size() == 1 ? "" : "s"));

  requestExplorerBlockTransactions(block);
}

void MainWindow::requestExplorerBlockTransactions(const QJsonObject& block) {
  if (!tblExplorerTransactions_) {
    return;
  }

  const QJsonArray txValues = block.value("tx").toArray(block.value("transactions").toArray());
  const int shown = std::min<int>(20, static_cast<int>(txValues.size()));
  tblExplorerTransactions_->setRowCount(shown);
  explorerBlockTransactionRows_.clear();

  for (int row = 0; row < shown; ++row) {
    const QJsonValue value = txValues.at(row);
    QString txid;
    QJsonObject txObject;
    if (value.isString()) {
      txid = value.toString();
    } else if (value.isObject()) {
      txObject = value.toObject();
      txid = txObject.value("txid").toString(txObject.value("hash").toString());
    }

    auto* txidItem = explorerItem(explorerShortValue(txid), txid);
    txidItem->setData(Qt::UserRole, txid);
    tblExplorerTransactions_->setItem(row, 0, txidItem);
    tblExplorerTransactions_->setItem(row, 1, explorerItem(txObject.isEmpty() ? "loading..." : explorerTransactionType(txObject)));
    tblExplorerTransactions_->setItem(row, 2, explorerItem(txObject.isEmpty() ? "-" : QString::number(txObject.value("inputs").toArray(txObject.value("vin").toArray()).size())));
    tblExplorerTransactions_->setItem(row, 3, explorerItem(txObject.isEmpty() ? "-" : QString::number(txObject.value("outputs").toArray(txObject.value("vout").toArray()).size())));
    tblExplorerTransactions_->setItem(row, 4, explorerItem("-"));

    if (!txid.isEmpty()) {
      explorerBlockTransactionRows_.insert(txid, row);
      if (txObject.isEmpty()) {
        rpc_->call("gettransaction", QJsonArray{txid});
      } else {
        displayExplorerTransaction(txObject);
      }
    }
  }

  tblExplorerTransactions_->show();
  if (txValues.size() > shown) {
    setExplorerStatus(QString("Showing first %1 of %2 block transactions. Double-click a row for full detail.")
        .arg(shown)
        .arg(txValues.size()));
  }
}

void MainWindow::displayExplorerTransaction(const QJsonObject& tx) {
  const QString txid = tx.value("txid").toString(tx.value("hash").toString(pendingExplorerTxLookup_));
  const QJsonArray inputs = tx.value("inputs").toArray(tx.value("vin").toArray());
  const QJsonArray outputs = tx.value("outputs").toArray(tx.value("vout").toArray());

  qint64 outputTotalUna = 0;
  bool hasOutputUna = false;
  for (const QJsonValue& value : outputs) {
    qint64 una = 0;
    explorerOutputAmount(value.toObject(), &una);
    if (una > 0) {
      outputTotalUna += una;
      hasOutputUna = true;
    }
  }

  QString totalOutput = tx.value("total_output_value_din").isUndefined()
      ? QString()
      : explorerDinString(explorerJsonString(tx.value("total_output_value_din"))) + " DIN";
  if (totalOutput.isEmpty() || totalOutput == "- DIN") {
    bool ok = false;
    const qint64 totalUna = explorerJsonInt64(tx.value("total_output_value"), &ok);
    totalOutput = ok ? explorerDinFromUna(totalUna) + " DIN" :
        hasOutputUna ? explorerDinFromUna(outputTotalUna) + " DIN" : "-";
  }

  const int row = explorerBlockTransactionRows_.value(txid, -1);
  if (row >= 0 && tblExplorerTransactions_) {
    auto* txidItem = explorerItem(explorerShortValue(txid), txid);
    txidItem->setData(Qt::UserRole, txid);
    tblExplorerTransactions_->setItem(row, 0, txidItem);
    tblExplorerTransactions_->setItem(row, 1, explorerItem(explorerTransactionType(tx)));
    tblExplorerTransactions_->setItem(row, 2, explorerItem(QString::number(inputs.size())));
    tblExplorerTransactions_->setItem(row, 3, explorerItem(QString::number(outputs.size())));
    tblExplorerTransactions_->setItem(row, 4, explorerItem(totalOutput));
  }

  const bool isMainLookup =
      !pendingExplorerTxLookup_.isEmpty() &&
      (txid.isEmpty() || txid.compare(pendingExplorerTxLookup_, Qt::CaseInsensitive) == 0);
  if (!isMainLookup) {
    return;
  }

  resetExplorerDetailTables();
  pendingExplorerTxLookup_.clear();
  pendingExplorerTxFallbackBlockHash_.clear();

  const QString type = explorerTransactionType(tx);
  const QString blockHash = tx.value("blockhash").toString();
  const qint64 blockHeight = explorerJsonInt64(tx.value("blockheight").isUndefined()
      ? tx.value("height")
      : tx.value("blockheight"));
  const qint64 confirmations = explorerJsonInt64(tx.value("confirmations"));
  const QString status = tx.value("status").toString(confirmations > 0 ? "Confirmed" : "Pending");

  lblExplorerSummary_->setText(
      QString("<b>%1 Transaction</b><br>"
              "<b>TXID:</b> %2<br>"
              "<b>Block:</b> %3<br>"
              "<b>Confirmations:</b> %4 &nbsp;&nbsp; <b>Status:</b> %5<br>"
              "<b>Version:</b> %6 &nbsp;&nbsp; <b>Type:</b> %7<br>"
              "<b>Total Output:</b> %8")
          .arg(type.toHtmlEscaped(),
               txid.toHtmlEscaped(),
               (blockHash.isEmpty()
                    ? QStringLiteral("unconfirmed")
                    : QString("#%1 %2").arg(explorerIntegerText(blockHeight), explorerShortValue(blockHash))).toHtmlEscaped(),
               explorerIntegerText(confirmations),
               status.toHtmlEscaped(),
               explorerJsonString(tx.value("version")).toHtmlEscaped(),
               tx.value("classification").toString(type).toHtmlEscaped(),
               totalOutput.toHtmlEscaped()));
  lblExplorerSummary_->show();
  txtBlockData_->setText(QJsonDocument(tx).toJson(QJsonDocument::Indented));

  tblExplorerInputs_->setRowCount(inputs.isEmpty() && tx.value("is_coinbase").toBool(false) ? 1 : inputs.size());
  if (inputs.isEmpty() && tx.value("is_coinbase").toBool(false)) {
    tblExplorerInputs_->setItem(0, 0, explorerItem("Coinbase"));
    tblExplorerInputs_->setItem(0, 1, explorerItem("New coins"));
    tblExplorerInputs_->setItem(0, 2, explorerItem("-"));
  } else {
    for (int row = 0; row < inputs.size(); ++row) {
      const QJsonObject input = inputs.at(row).toObject();
      const QString prevTx = input.value("prevout_txid").toString(
          input.value("prev_txid").toString(input.value("txid").toString()));
      const QString prevVout = explorerJsonString(input.value("prevout_vout").isUndefined()
          ? input.value("vout")
          : input.value("prevout_vout"));
      const bool isPrivate = input.value("is_private").toBool(false) || input.contains("ring_size");
      tblExplorerInputs_->setItem(row, 0, explorerItem(prevTx.isEmpty() ? "unknown" : explorerShortValue(prevTx) + ":" + (prevVout.isEmpty() ? "0" : prevVout), prevTx));
      tblExplorerInputs_->setItem(row, 1, explorerItem(isPrivate ? "Private input" : "Transparent"));
      tblExplorerInputs_->setItem(row, 2, explorerItem(isPrivate ? input.value("ring_size").toVariant().toString() : "-"));
    }
  }
  tblExplorerInputs_->show();

  tblExplorerOutputs_->setRowCount(outputs.size());
  for (int row = 0; row < outputs.size(); ++row) {
    const QJsonObject output = outputs.at(row).toObject();
    const QString address = explorerOutputAddress(output);
    const QString script = explorerScriptPubKey(output);
    const QString display = !address.isEmpty()
        ? explorerShortValue(address, 22)
        : script.startsWith("6a", Qt::CaseInsensitive) ? QStringLiteral("OP_RETURN") : explorerShortValue(script, 14);
    tblExplorerOutputs_->setItem(row, 0, explorerItem(QString::number(row)));
    tblExplorerOutputs_->setItem(row, 1, explorerItem(explorerOutputType(output)));
    tblExplorerOutputs_->setItem(row, 2, explorerItem(display, address.isEmpty() ? script : address));
    tblExplorerOutputs_->setItem(row, 3, explorerItem(explorerOutputAmount(output)));
  }
  tblExplorerOutputs_->show();
  setExplorerStatus(QString("Showing transaction %1.").arg(explorerShortValue(txid)));
}

void MainWindow::displayAddressResult(const QJsonObject& result) {
  // Check for error
  if (result.contains("error")) {
    txtBlockData_->setText("Error: " + result["error"].toObject()["message"].toString());
    return;
  }

  QString address = result["address"].toString();
  QString totalDin = result["total_din"].toString();
  int utxoCount = result["total_count"].toInt();
  int height = result["height"].toInt();

  lblExplorerSummary_->setText(
    QString("<b>%1</b><br>"
            "<b>Address:</b> %2<br>"
            "<b>Balance:</b> %3 DIN<br>"
            "<b>UTXOs:</b> %4 &nbsp;&nbsp; <b>Chain Height:</b> %5")
      .arg(explorerAddressType(address), address.toHtmlEscaped(), totalDin.toHtmlEscaped())
      .arg(utxoCount)
      .arg(height));
  lblExplorerSummary_->show();

  QJsonArray utxos = result["utxos"].toArray();
  tblExplorerUTXOs_->setRowCount(utxos.size());

  for (int i = 0; i < utxos.size(); i++) {
    QJsonObject utxo = utxos[i].toObject();
    QString txid = utxo["txid"].toString();
    int vout = utxo["vout"].toInt();
    double amount = utxo["amount"].toDouble() / 100000000.0;
    int ht = utxo["height"].toInt();
    bool coinbase = utxo["coinbase"].toBool();

    auto* txidItem = explorerItem(explorerShortValue(txid), txid);
    txidItem->setData(Qt::UserRole, txid);
    tblExplorerUTXOs_->setItem(i, 0, txidItem);
    tblExplorerUTXOs_->setItem(i, 1, explorerItem(QString("#%1").arg(ht)));
    tblExplorerUTXOs_->setItem(i, 2, explorerItem(ht > 0 ? "Confirmed" : "Pending"));
    tblExplorerUTXOs_->setItem(i, 3, explorerItem(QString::number(amount, 'f', 8) + " DIN"));
    tblExplorerUTXOs_->setItem(i, 4, explorerItem(QString("vout %1%2").arg(vout).arg(coinbase ? " coinbase" : "")));
  }

  tblExplorerUTXOs_->show();
  txtBlockData_->setText(QJsonDocument(result).toJson(QJsonDocument::Indented));
  setExplorerStatus(QString("Showing UTXO scan fallback for %1.").arg(explorerShortValue(address, 22)));
}

void MainWindow::displayExplorerAddress() {
  if (pendingExplorerAddress_.isEmpty()) {
    return;
  }

  auto payloadObject = [](const QJsonValue& value) {
    if (value.isObject()) {
      const QJsonObject obj = value.toObject();
      if (obj.value("result").isObject()) {
        return obj.value("result").toObject();
      }
      return obj;
    }
    return QJsonObject();
  };

  const QJsonObject balance = payloadObject(pendingExplorerAddressBalance_);
  QJsonValue balanceValue = balance.value("estimated_balance");
  if (balanceValue.isUndefined()) balanceValue = balance.value("balance");
  if (balanceValue.isUndefined()) balanceValue = balance.value("confirmed");
  if (balanceValue.isUndefined()) balanceValue = balance.value("total");

  QString balanceDisplay = "-";
  bool balanceOk = false;
  const QString balanceText = explorerJsonString(balanceValue);
  if (!balanceText.isEmpty() && balanceText.contains('.')) {
    balanceDisplay = explorerDinString(balanceText);
    balanceOk = true;
  } else {
    const qint64 una = explorerJsonInt64(balanceValue, &balanceOk);
    if (balanceOk) {
      balanceDisplay = explorerDinFromUna(una);
    }
  }

  QString unconfirmedDisplay;
  bool unconfirmedOk = false;
  const qint64 unconfirmed = explorerJsonInt64(balance.value("unconfirmed"), &unconfirmedOk);
  if (unconfirmedOk && unconfirmed != 0) {
    const qint64 absUnconfirmed = unconfirmed < 0 ? -unconfirmed : unconfirmed;
    unconfirmedDisplay = QString("%1%2 DIN unconfirmed")
        .arg(unconfirmed > 0 ? "+" : "-")
        .arg(explorerDinFromUna(absUnconfirmed));
  }

  QJsonArray history;
  if (pendingExplorerAddressHistory_.isArray()) {
    history = pendingExplorerAddressHistory_.toArray();
  } else if (pendingExplorerAddressHistory_.isObject()) {
    const QJsonObject obj = payloadObject(pendingExplorerAddressHistory_);
    history = obj.value("transactions").toArray();
    if (history.isEmpty()) {
      history = obj.value("txids").toArray();
    }
  }

  if (balance.isEmpty() && history.isEmpty() && !explorerAddressScantxFallbackTried_) {
    explorerAddressScantxFallbackTried_ = true;
    setExplorerStatus("Address-index RPCs were unavailable or empty; scanning UTXO set as fallback...", true);
    rpc_->call("blockchain.scantxoutset", QJsonArray{pendingExplorerAddress_});
    return;
  }

  lblExplorerSummary_->setText(
      QString("<b>%1</b><br>"
              "<b>Address:</b> %2<br>"
              "<b>Balance:</b> %3 DIN%4<br>"
              "<b>Transactions:</b> %5")
          .arg(explorerAddressType(pendingExplorerAddress_).toHtmlEscaped(),
               pendingExplorerAddress_.toHtmlEscaped(),
               balanceDisplay.toHtmlEscaped(),
               unconfirmedDisplay.isEmpty() ? QString() : "<br><b>Unconfirmed:</b> " + unconfirmedDisplay.toHtmlEscaped())
          .arg(history.size()));
  lblExplorerSummary_->show();

  tblExplorerUTXOs_->setRowCount(history.size());
  for (int row = 0; row < history.size(); ++row) {
    const QJsonValue value = history.at(row);
    QJsonObject item;
    if (value.isString()) {
      item.insert("txid", value.toString());
    } else {
      item = value.toObject();
    }
    const QString txid = item.value("txid").toString(item.value("hash").toString());
    bool hasHeight = false;
    const qint64 height = explorerJsonInt64(item.value("height").isUndefined()
        ? item.value("blockheight")
        : item.value("height"), &hasHeight);
    const bool hasDinAmount = !item.value("amount").isUndefined();
    const QJsonValue amountValue = hasDinAmount ? item.value("amount") : item.value("value");
    auto* txidItem = explorerItem(explorerShortValue(txid), txid);
    txidItem->setData(Qt::UserRole, txid);
    tblExplorerUTXOs_->setItem(row, 0, txidItem);
    tblExplorerUTXOs_->setItem(row, 1, explorerItem(hasHeight ? QString("#%1").arg(explorerIntegerText(height)) : "unconfirmed"));
    tblExplorerUTXOs_->setItem(row, 2, explorerItem(hasHeight ? "Confirmed" : "Pending"));
    tblExplorerUTXOs_->setItem(row, 3, explorerItem(explorerAddressAmount(amountValue, hasDinAmount)));
    tblExplorerUTXOs_->setItem(row, 4, explorerItem(item.value("category").toString("-")));
  }
  tblExplorerUTXOs_->show();

  QJsonObject raw;
  raw.insert("address", pendingExplorerAddress_);
  raw.insert("balance", pendingExplorerAddressBalance_);
  raw.insert("history", pendingExplorerAddressHistory_);
  txtBlockData_->setText(QJsonDocument(raw).toJson(QJsonDocument::Indented));
  setExplorerStatus(QString("Showing address %1.").arg(explorerShortValue(pendingExplorerAddress_, 22)));
}

bool MainWindow::handleExplorerRpcError(const QString& method, int code, const QString& message) {
  const QString lowerMessage = message.toLower();
  const bool methodMissing =
      code == -32601 ||
      lowerMessage.contains("unknown method") ||
      (lowerMessage.contains("method") && lowerMessage.contains("not found"));

  if (method == "gettransaction" || method == "mempool.gettransaction") {
    if (!pendingExplorerTxLookup_.isEmpty()) {
      if (method == "gettransaction" && !pendingExplorerTxAliasTried_) {
        pendingExplorerTxAliasTried_ = true;
        setExplorerStatus("Transaction lookup missed gettransaction; trying mempool.gettransaction...");
        rpc_->call("mempool.gettransaction", QJsonArray{pendingExplorerTxLookup_});
        return true;
      }
      if (!pendingExplorerTxFallbackBlockHash_.isEmpty()) {
        const QString hash = pendingExplorerTxFallbackBlockHash_;
        pendingExplorerTxLookup_.clear();
        pendingExplorerTxFallbackBlockHash_.clear();
        pendingExplorerBlockHash_ = hash;
        setExplorerStatus(QString("Transaction not found; trying %1 as a block hash...").arg(explorerShortValue(hash)));
        rpc_->call("blockchain.getblock", QJsonArray{hash, 1});
        return true;
      }
      setExplorerStatus(QString("Transaction lookup failed: %1").arg(message), true);
      pendingExplorerTxLookup_.clear();
      return true;
    }

    if (!explorerBlockTransactionRows_.isEmpty()) {
      setExplorerStatus("Some transaction summaries were unavailable from this daemon.", true);
      return true;
    }
  }

  if (method == "blockchain.getaddressbalance" || method == "getaddressbalance") {
    if (!pendingExplorerAddress_.isEmpty()) {
      if (method == "blockchain.getaddressbalance" && methodMissing && !explorerAddressBalanceAliasTried_) {
        explorerAddressBalanceAliasTried_ = true;
        rpc_->call("getaddressbalance", QJsonArray{pendingExplorerAddress_});
        return true;
      }
      pendingExplorerAddressBalanceReady_ = true;
      pendingExplorerAddressBalance_ = QJsonValue(QJsonObject{});
      if (pendingExplorerAddressHistoryReady_) {
        displayExplorerAddress();
      }
      return true;
    }
  }

  if (method == "blockchain.getaddresshistory" || method == "getaddresshistory") {
    if (!pendingExplorerAddress_.isEmpty()) {
      if (method == "blockchain.getaddresshistory" && methodMissing && !explorerAddressHistoryAliasTried_) {
        explorerAddressHistoryAliasTried_ = true;
        rpc_->call("getaddresshistory", QJsonArray{pendingExplorerAddress_});
        return true;
      }
      pendingExplorerAddressHistoryReady_ = true;
      pendingExplorerAddressHistory_ = QJsonValue(QJsonArray{});
      if (pendingExplorerAddressBalanceReady_) {
        displayExplorerAddress();
      }
      return true;
    }
  }

  if (method == "blockchain.getblockhash" && pendingExplorerRecentHeight_ >= 0) {
    pendingExplorerRecentHeight_ = -1;
    requestNextExplorerRecentBlock();
    return true;
  }

  if (method == "blockchain.getblock" && !pendingExplorerBlockHash_.isEmpty()) {
    setExplorerStatus(QString("Block lookup failed: %1").arg(message), true);
    pendingExplorerBlockHash_.clear();
    return true;
  }

  return false;
}

void MainWindow::updateMining(const QJsonObject& miningInfo) {
  // Check if mining tab exists (it's disabled if QML not available)
  if (lblDifficulty_) {
    lblDifficulty_->setText(QString("Difficulty: %1").arg(miningInfo["difficulty"].toDouble(), 0, 'f', 12));
  }
}

void MainWindow::setOverviewLocalHashrate(double hashrateHps, const QString& tooltip) {
  if (!lblLocalHashrate_) {
    return;
  }
  lblLocalHashrate_->setText(QString("Local: %1").arg(formatHashrateText(std::max(0.0, hashrateHps))));
  lblLocalHashrate_->setToolTip(tooltip.isEmpty() ? QString("Local miner/session hashrate") : tooltip);
  overviewLocalHashrate_ = std::max(0.0, hashrateHps);
  refreshMiningHeadline();
  cachedHashrate_ = std::max(0.0, hashrateHps);
  refreshAiStatusStrip();
}

void MainWindow::setOverviewNetworkHashrate(double hashrateHps, const QString& tooltip) {
  if (!lblNetworkHashrate_) {
    return;
  }
  const double safeHashrate = std::max(0.0, hashrateHps);
  lblNetworkHashrate_->setText(QString("Network: %1").arg(formatHashrateText(safeHashrate)));
  lblNetworkHashrate_->setToolTip(tooltip.isEmpty() ? QString("Estimated network hashrate from blockchain difficulty") : tooltip);
  cachedNetworkHashrate_ = safeHashrate;
  if (networkPulse_) networkPulse_->setFact(NetworkPulse::Speed, formatHashrateText(safeHashrate));
  refreshMiningHeadline();
}

// The speed of this computer in large figures, and what it means: the share of
// the network, and how often that share finds a block.
void MainWindow::refreshMiningHeadline() {
  if (!lblMiningSpeed_) return;
  const QString speed = formatHashrateText(overviewLocalHashrate_);
  lblMiningSpeed_->setText(overviewLocalHashrate_ > 0 ? speed.section(' ', 0, 0) : QStringLiteral("0"));
  lblMiningUnit_->setText(speed.section(' ', 1));
  if (overviewLocalHashrate_ <= 0) {
    lblMiningNote_->setText(tr("This computer is not mining."));
    return;
  }
  const double share = cachedNetworkHashrate_ > 0 ? overviewLocalHashrate_ / cachedNetworkHashrate_ : 0;
  if (share <= 0 || share > 1) {
    lblMiningNote_->clear();
    return;
  }
  const QString part = tr("%1% of the network speed.").arg(QLocale().toString(share * 100, 'g', 2));
  const bool pool = isPoolProcessMinerType(activeMinerType_);
  lblMiningNote_->setText(pool ? part : part + ' ' + tr("On average one block in %1.").arg(chainTiming_.approxDuration(qRound64(1 / share))));
}

void MainWindow::updateOverviewCpuTelemetry(const QJsonObject& cpuStats) {
  if (!lblCpuTemp_ || !lblPowerStatus_) {
    return;
  }

  const double cpuTemp = cpuStats.value("cpu_temp_c").toDouble(std::numeric_limits<double>::quiet_NaN());
  const bool thermalThrottling = cpuStats.value("thermal_throttling").toBool(false);
  const bool tempAvailable = std::isfinite(cpuTemp) && cpuTemp > 0.0;

  if (tempAvailable) {
    QString tempText = QString("Temp: %1 °C").arg(cpuTemp, 0, 'f', 1);
    if (thermalThrottling) {
      tempText += " • throttling";
      lblCpuTemp_->setStyleSheet("QLabel { font-size: 11px; color: #d6dde6; font-weight: 600; }");
    } else {
      lblCpuTemp_->setStyleSheet("QLabel { font-size: 11px; color: #c5ced8; }");
    }
    lblCpuTemp_->setText(tempText);
  } else {
    lblCpuTemp_->setText(tr("Temp: unavailable"));
    lblCpuTemp_->setStyleSheet("QLabel { font-size: 11px; color: #868e96; }");
  }

  const bool onBattery = cpuStats.value("on_battery").toBool(false);
  const int batteryPercent = cpuStats.value("battery_percent").toInt(-1);
  QString powerText = onBattery ? "Power: Battery" : "Power: AC";
  if (batteryPercent >= 0) {
    powerText += QString(" (%1%)").arg(batteryPercent);
  }
  lblPowerStatus_->setText(powerText);
  lblPowerStatus_->setToolTip(cpuStats.value("battery_reason").toString());
}

void MainWindow::updateOverviewGpuTelemetry(const QJsonObject& gpuStats) {
  if (!lblGpuLoadOverview_ || !lblGpuMemoryOverview_ || !lblGpuThermalsOverview_) {
    return;
  }

  overviewGpuStatsAvailable_ = gpuStats.value("supported").toBool(false);

  const QString backend = gpuStats.value("backend").toString();
  if (!backend.isEmpty()) {
    overviewGpuBackend_ = backend;
  }

  const QString model = gpuStats.value("model").toString();
  const int coreCount = gpuStats.value("core_count").toInt(0);
  if (!model.isEmpty()) {
    overviewGpuDevice_ = coreCount > 0
      ? QString("%1 (%2 cores)").arg(model).arg(coreCount)
      : model;
  }

  overviewGpuDeviceUtilization_ = gpuStats.value("device_utilization_percent").toDouble(0.0);
  overviewGpuRendererUtilization_ = gpuStats.value("renderer_utilization_percent").toDouble(0.0);
  overviewGpuTilerUtilization_ = gpuStats.value("tiler_utilization_percent").toDouble(0.0);
  overviewGpuMemoryInUse_ = static_cast<qint64>(gpuStats.value("memory_in_use_bytes").toDouble(0.0));
  overviewGpuMemoryAllocated_ = static_cast<qint64>(gpuStats.value("memory_allocated_bytes").toDouble(0.0));
  overviewGpuTempAvailable_ = gpuStats.value("temp_available").toBool(false);
  overviewGpuTempC_ = gpuStats.value("temp_c").toDouble(0.0);
  overviewGpuFanAvailable_ = gpuStats.value("fan_available").toBool(false);
  overviewGpuFanRpm_ = static_cast<qint64>(gpuStats.value("fan_rpm").toDouble(0.0));
  overviewGpuThermalReason_ = gpuStats.value("temp_reason").toString(gpuStats.value("reason").toString());
  if (overviewGpuThermalReason_.isEmpty()) {
    overviewGpuThermalReason_ = gpuStats.value("fan_reason").toString();
  }

  if (overviewGpuStatsAvailable_) {
    lblGpuLoadOverview_->setText(
      QString("GPU Load: %1% • Render %2% • Tiler %3%")
        .arg(overviewGpuDeviceUtilization_, 0, 'f', 0)
        .arg(overviewGpuRendererUtilization_, 0, 'f', 0)
        .arg(overviewGpuTilerUtilization_, 0, 'f', 0));
    lblGpuLoadOverview_->setToolTip(tr("System-wide GPU telemetry. It may be active even when the selected miner is CPU."));

    QString memoryText = QString("GPU Mem: %1 in use").arg(formatBytesText(overviewGpuMemoryInUse_));
    if (overviewGpuMemoryAllocated_ > 0) {
      memoryText += QString(" / %1 alloc").arg(formatBytesText(overviewGpuMemoryAllocated_));
    }
    lblGpuMemoryOverview_->setText(memoryText);
    lblGpuMemoryOverview_->setToolTip(tr("System-wide GPU memory from macOS AGX PerformanceStatistics"));
  } else {
    lblGpuLoadOverview_->setText(tr("GPU Load: unavailable"));
    lblGpuMemoryOverview_->setText(tr("GPU Mem: unavailable"));
    const QString reason = gpuStats.value("reason").toString();
    lblGpuLoadOverview_->setToolTip(reason);
    lblGpuMemoryOverview_->setToolTip(reason);
  }

  if (overviewGpuTempAvailable_ || overviewGpuFanAvailable_) {
    QStringList parts;
    if (overviewGpuTempAvailable_) {
      parts << QString("GPU Temp %1 °C").arg(overviewGpuTempC_, 0, 'f', 1);
    }
    if (overviewGpuFanAvailable_) {
      parts << QString("GPU Fan %1 RPM").arg(overviewGpuFanRpm_);
    }
    lblGpuThermalsOverview_->setText(parts.join(" • "));
    lblGpuThermalsOverview_->setToolTip(tr("GPU thermal telemetry"));
  } else {
    QString thermalSummary = "GPU Temp/Fan: unavailable";
    if (overviewGpuThermalReason_.contains("not GPU temperature or fan RPM", Qt::CaseInsensitive) ||
        overviewGpuThermalReason_.contains("temperature or fan", Qt::CaseInsensitive)) {
      thermalSummary = "GPU Temp/Fan: not exposed by macOS";
    }
    lblGpuThermalsOverview_->setText(thermalSummary);
    lblGpuThermalsOverview_->setToolTip(
      overviewGpuThermalReason_.isEmpty()
        ? QString("GPU temperature/fan telemetry unavailable")
        : overviewGpuThermalReason_);
  }

  updateOverviewHardwareTelemetry();
}

void MainWindow::updateOverviewHardwareTelemetry() {
  if (!lblMinerModeOverview_ || !lblGpuBackendOverview_ || !lblGpuDeviceOverview_) {
    return;
  }

  QString minerText = "Miner: Idle";
  if (isMining_) {
    if (activeMinerType_ == "gpu") {
      minerText = "Miner: Solo GPU";
    } else if (activeMinerType_ == "internal_gpu") {
      minerText = "Miner: Solo GPU (embedded)";
    } else if (activeMinerType_ == "sv2_pool_gpu") {
      minerText = "Miner: SV2 Pool GPU";
    } else if (activeMinerType_ == "sv2_pool") {
      minerText = "Miner: SV2 Pool CPU";
    } else if (activeMinerType_ == "stratum_worker") {
      minerText = "Miner: Pool Worker";
    } else if (activeMinerType_ == "external") {
      minerText = "Miner: Solo CPU";
    } else if (activeMinerType_ == "internal") {
      minerText = "Miner: Solo CPU (embedded)";
    } else if (activeMinerType_ == "daemon") {
      minerText = "Miner: Daemon";
    } else {
      minerText = "Miner: Daemon";
    }
  }
  lblMinerModeOverview_->setText(minerText);

  const bool activeGpuMiner =
      activeMinerType_ == "gpu" || activeMinerType_ == "internal_gpu" ||
      activeMinerType_ == "sv2_pool_gpu";
  const bool activeCpuMiner =
      activeMinerType_ == "internal" || activeMinerType_ == "external" ||
      activeMinerType_ == "sv2_pool";

  QString backendText = "Mining: idle";
  if (activeGpuMiner) {
    backendText = QString("Mining: %1").arg(
        overviewGpuBackend_.isEmpty() ? QStringLiteral("GPU") : titleCaseWord(overviewGpuBackend_));
  } else if (activeCpuMiner) {
    backendText = "Mining: CPU";
  } else if (activeMinerType_ == "stratum_worker") {
    backendText = "Mining: stratum worker";
  } else if (activeMinerType_ == "daemon") {
    backendText = "Mining: daemon";
  }
  if (activeGpuMiner && overviewGpuDeviceCount_ > 0) {
    backendText += QString(" • %1 device%2")
                     .arg(overviewGpuDeviceCount_)
                     .arg(overviewGpuDeviceCount_ == 1 ? "" : "s");
  }

  QString deviceText = "GPU: --";
  if (activeGpuMiner && !overviewGpuDevice_.isEmpty()) {
    deviceText = QString("GPU: %1").arg(overviewGpuDevice_);
  } else if (!overviewGpuDevice_.isEmpty()) {
    deviceText = QString("GPU: %1 (available)").arg(overviewGpuDevice_);
  } else if (!isMining_) {
    deviceText = "GPU: idle";
  } else if (activeGpuMiner) {
    deviceText = "GPU: waiting for device info";
  } else if (activeMinerType_ == "stratum_worker") {
    deviceText = "GPU: not used";
  } else if (activeMinerType_ == "external") {
    deviceText = "GPU: not used by selected miner";
  } else {
    deviceText = "GPU: not used";
  }

  lblGpuBackendOverview_->setText(backendText);
  lblGpuDeviceOverview_->setText(deviceText);
}

void MainWindow::resetOverviewMiningTelemetry() {
  overviewGpuStatsAvailable_ = false;
  overviewGpuDeviceUtilization_ = 0.0;
  overviewGpuRendererUtilization_ = 0.0;
  overviewGpuTilerUtilization_ = 0.0;
  overviewGpuMemoryInUse_ = 0;
  overviewGpuMemoryAllocated_ = 0;
  overviewGpuTempAvailable_ = false;
  overviewGpuTempC_ = 0.0;
  overviewGpuFanAvailable_ = false;
  overviewGpuFanRpm_ = 0;
  overviewGpuThermalReason_.clear();
  overviewGpuBackend_.clear();
  overviewGpuDevice_.clear();
  overviewGpuDeviceCount_ = 0;
  overviewGpuTelemetrySeen_ = false;
  setOverviewLocalHashrate(0.0, "Local miner/session hashrate");
  if (lblGpuLoadOverview_) {
    lblGpuLoadOverview_->setText(tr("GPU Load: --"));
    lblGpuLoadOverview_->setToolTip({});
  }
  if (lblGpuMemoryOverview_) {
    lblGpuMemoryOverview_->setText(tr("GPU Mem: --"));
    lblGpuMemoryOverview_->setToolTip({});
  }
  if (lblGpuThermalsOverview_) {
    lblGpuThermalsOverview_->setText(tr("GPU Temp/Fan: --"));
    lblGpuThermalsOverview_->setToolTip({});
  }
  updateOverviewHardwareTelemetry();
}

void MainWindow::resetMiningReadinessDisplay(const QString& summary, const QString& detail) {
  if (!lblMiningReadiness_) {
    return;
  }
  lblMiningReadiness_->setText(summary);
  lblMiningReadiness_->setToolTip(detail.isEmpty() ? summary : detail);
  lastMiningReadinessFingerprint_.clear();
}

void MainWindow::updateMiningReadinessDisplay(const QJsonObject& readiness) {
  if (!lblMiningReadiness_) {
    return;
  }

  const QString summary = miningReadinessSummaryText(readiness);
  const QString tooltip = miningReadinessTooltipText(readiness);
  lblMiningReadiness_->setText(summary);
  lblMiningReadiness_->setToolTip(tooltip);

  const QString fingerprint = miningReadinessFingerprint(readiness);
  if (fingerprint != lastMiningReadinessFingerprint_) {
    lastMiningReadinessFingerprint_ = fingerprint;
    if (txtMiningOutput_) {
      txtMiningOutput_->append(QString("[Daemon readiness] %1").arg(summary));
      const QString message = readiness.value("message").toString().trimmed();
      if (!message.isEmpty()) {
        txtMiningOutput_->append(QString("[Daemon readiness] %1").arg(message));
      }
    }
  }
}

void MainWindow::updateMiningStats(const QJsonObject& miningInfo) {
  // Update mining status from mining.info RPC result
  if (!lblMiningStatus_ || !lblBlocksFound_ || !lblCurrentHash_) {
    return;
  }

  const QJsonObject readiness = miningInfo.value("mining_readiness").toObject();
  updateMiningReadinessDisplay(readiness);

  // A locally-owned miner (embedded CPU or external process) should drive the UI directly.
  const bool embeddedMinerActive = minerCtrl_ && minerCtrl_->running();
  const bool processMinerActive = miningProcess_ && miningProcess_->state() == QProcess::Running;
  if (embeddedMinerActive || processMinerActive) {
    setMiningOutputCinematicEnabled(true);
    return;
  }

  bool mining = miningInfo["mining"].toBool();
  int threads = miningInfo["threads"].toInt();
  double hashrate = miningInfo["hashrate"].toDouble();
  int blocksFound = miningInfo["blocks_found"].toInt();
  mining_stats_.current_hashrate = mining ? hashrate : 0.;
  setOverviewLocalHashrate(hashrate, "Local hashrate from mining.info");

  // Update status
  if (mining) {
    lblMiningStatus_->setText(miningStatusActiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
    isMining_ = true;
    if (activeMinerType_ == "none") {
      activeMinerType_ = "daemon";
      setMiningModeControlsLocked(true);
    }
    if (btnStartMining_) {
      btnStartMining_->setText(tr("Stop Mining"));
      btnStartMining_->setStyleSheet(miningButtonStyle());
      btnStartMining_->setToolTip(tr("Click to stop mining"));
    }
  } else {
    lblMiningStatus_->setText(miningStatusInactiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
    if (activeMinerType_ != "external" && activeMinerType_ != "stratum_worker" && activeMinerType_ != "gpu") {
      isMining_ = false;
      activeMinerType_ = "none";
      setMiningModeControlsLocked(false);
      if (btnStartMining_) {
        btnStartMining_->setText(tr("Start Mining"));
        btnStartMining_->setStyleSheet(miningButtonStyle());
        btnStartMining_->setToolTip(tr("Click to start mining"));
      }
    }
  }

  // Update stats
  lblBlocksFound_->setText(QString::number(blocksFound));

  // Convert hashrate to MH/s
  double mhs = hashrate / 1000000.0;
  lblCurrentHash_->setText(QString::number(mhs, 'f', 2));

  // Add mining output log
  if (txtMiningOutput_ && mining) {
    QString logLine = QString("[%1] Mining: %2 threads, %3 MH/s, %4 blocks found")
      .arg(QTime::currentTime().toString("HH:mm:ss"))
      .arg(threads)
      .arg(mhs, 0, 'f', 2)
      .arg(blocksFound);
    txtMiningOutput_->append(logLine);

    // Auto-scroll to bottom
    QTextCursor cursor = txtMiningOutput_->textCursor();
    cursor.movePosition(QTextCursor::End);
    txtMiningOutput_->setTextCursor(cursor);
  }

  setMiningOutputCinematicEnabled(isMining_);
}

// The node reports records a recovered wallet's setup set aside in
// getwalletinfo. The setup may finish long after the wallet opens, so ask
// at most once a minute while it is open, until the notice has come.
void MainWindow::askSetAsideNotice() {
  if (!rpc_ || !setAsideNotice_ || walletSwitchInFlight_ || currentWalletName_.isEmpty()) return;
  if (setAsideNoticeKnownFor_ == currentWalletName_) return;
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  if (setAsideAskedFor_ == currentWalletName_ && now - setAsideAskedAtMs_ < 60000) return;
  setAsideAskedFor_ = currentWalletName_;
  setAsideAskedAtMs_ = now;
  rpc_->call("wallet.getwalletinfo", QJsonArray{});
}

void MainWindow::updateSetAsideNotice(const QJsonObject& walletinfo) {
  if (!setAsideNotice_) return;
  const auto notice = WalletSetAside::parse(walletinfo);
  if (!notice) {
    setAsideSeenKey_.clear();
    setAsideNotice_->setVisible(false);
    return;
  }
  setAsideSeenKey_ = WalletSetAside::seenKey(currentWalletName_, *notice);
  if (QSettings().value(setAsideSeenKey_, false).toBool()) {
    setAsideNotice_->setVisible(false);
    return;
  }
  // Payments the node counted, or sends in its list. A list this window
  // cannot read (a node elsewhere) counts as having them: the caution costs
  // a sentence, leaving it out can cost a second payment.
  bool payments = notice->payments > 0;
  if (!payments) {
    const QString datadir = rpc_ ? rpc_->datadir() : QString();
    QFile list(QDir(QDir(datadir).filePath("wallets")).filePath(notice->file));
    payments = datadir.isEmpty() || !list.open(QIODevice::ReadOnly) ||
               WalletSetAside::listHasPayments(list.read(16 * 1024 * 1024));
  }
  lblSetAsideNotice_->setText(WalletSetAside::text(*notice, payments));
  setAsideNotice_->setVisible(true);
}

void MainWindow::setDatadir(const QString& datadir) {
  rpc_->setDatadir(datadir);
  rpc_->loadCookie();

  // Update ConnectionManager with new datadir
  QString cookiePath = QDir(datadir).filePath(".cookie");
  connectionMgr_->setCookiePath(cookiePath);

  // Reconnect to apply new settings
  if (connectionMgr_->isConnected()) {
    connectionMgr_->reconnect();
  }

  // WebSockets disabled - no discovery needed
  // discoverAndConnectWebSocket();

  // Phase 6: Initialize change address manager with wallet datadir
  if (changeAddrMgr_) {
    changeAddrMgr_->deleteLater();
  }
  changeAddrMgr_ = new ChangeAddressManager(datadir, this);

  // Phase 4: Initialize transaction tracker with wallet datadir
  txTracker_->setDataDir(datadir);
  txTracker_->setWalletScope(currentWalletName_);

  // Phase 5: Initialize advisory banner queue and replay persisted events
  if (bannerQueue_) {
    bannerQueue_->setDataDir(datadir);
    bannerQueue_->setWalletScope(currentWalletName_);
    if (!currentWalletName_.isEmpty()) {
      bannerQueue_->replayOnStartup();
    }
  }
}

void MainWindow::onSetMiningAddress() {
  // Check wallet state first
  if (!walletUnlocked_) {
    QMessageBox::StandardButton reply = QMessageBox::warning(this,
      tr("Wallet Locked"),
      tr("Your wallet must be unlocked to use wallet addresses for mining.\n\n"
      "Would you like to unlock your wallet now?"),
      QMessageBox::Yes | QMessageBox::No,
      QMessageBox::Yes);

    if (reply == QMessageBox::Yes) {
      onUnlockWallet();
    }
    return;
  }

  if (!rpc_ || miningWalletAddressPending_ || currentWalletName_.isEmpty()) return;
  miningWalletAddressPending_ = true;
  miningWalletAddressRequestWallet_ = currentWalletName_;
  miningWalletAddressPriorText_ = edtMiningAddress_ ? edtMiningAddress_->text() : QString();
  updateWalletUIState();
  // The Receive table may be empty or filtered even when this wallet owns
  // addresses. Ask the wallet directly and select its first Taproot receive row.
  rpc_->callNamedAs("wallet.listaddresses", QJsonObject{}, "mining.use_wallet_address");
}

void MainWindow::onBrowseMinerBinary() {
  QString defaultPath = QCoreApplication::applicationDirPath();
  const QString mode = currentMiningMode();
  const bool poolV1  = (mode == "pool");
  const bool poolSv2 = (mode == "sv2_pool");
  const bool sv2UseGpu = poolSv2 &&
    cmbSv2Backend_ &&
    cmbSv2Backend_->currentData().toString() != QStringLiteral("cpu");
  const QString binaryName = poolSv2
    ? sv2MinerBinaryNameForBackend(sv2UseGpu)
    : externalMinerBinaryName(poolV1);
  const QString settingsKey = poolSv2
    ? sv2MinerSettingsKeyForBackend(sv2UseGpu)
    : externalMinerSettingsKey(poolV1);
  const QString displayName = poolSv2
    ? sv2MinerDisplayNameForBackend(sv2UseGpu)
    : externalMinerDisplayName(poolV1);
  const bool poolMode = poolV1;  // legacy name retained in the code below

  // Try to find the relevant external miner in common locations first.
  QStringList searchPaths;
#ifdef Q_OS_MAC
  searchPaths = {
    defaultPath + "/../../../" + binaryName,
    defaultPath + "/../Resources/" + binaryName,
    defaultPath + "/" + binaryName
  };
#elif defined(Q_OS_WIN)
  searchPaths = {
    defaultPath + "/" + binaryName,
    defaultPath + "/../" + binaryName
  };
#else
  searchPaths = {
    defaultPath + "/" + binaryName,
    defaultPath + "/../" + binaryName
  };
#endif

  // Check if we have a saved path
  QString savedPath = QSettings().value(settingsKey).toString();
  if (!savedPath.isEmpty() &&
      QFile::exists(savedPath) &&
      (!poolSv2 || sv2PathMatchesBackend(savedPath, sv2UseGpu))) {
    defaultPath = QFileInfo(savedPath).absolutePath();
  } else {
    // Check common paths
    for (const QString& path : searchPaths) {
      if (QFile::exists(path)) {
        defaultPath = QFileInfo(path).absolutePath();
        edtMinerPath_->setText(QFileInfo(path).absoluteFilePath());
        break;
      }
    }
  }

  // A custom installation may have no GPU selector until we probe its worker.
  const bool canAddGpu = poolSv2 && !sv2UseGpu && cmbSv2Backend_->count() == 1 &&
                         !poolBackendProbe_ && configuredSv2MinerPath(true, false).isEmpty();
  const QString names = canAddGpu ? binaryName + " " + sv2GpuMinerBinaryName() : binaryName;
  const QString filter = QString("Executables (%1);;All Files (*)").arg(names);

  QString path = QFileDialog::getOpenFileName(
    this,
    poolSv2
      ? QString("Select %1 Binary").arg(canAddGpu ? "SV2 CPU / GPU" : displayName)
      : poolMode ? "Select Dinero Stratum Worker Binary" : "Select Dinero External Miner Binary",
    defaultPath,
    filter
  );

  if (!path.isEmpty()) {
    if (canAddGpu && sv2PathMatchesBackend(path, true) && QFileInfo(path).isExecutable()) {
      QSettings().setValue(sv2GpuMinerSettingsKey(), path);
      discoverPoolBackends();
      return;  // Keep the CPU field intact until a GPU backend is selected.
    }
    if (poolSv2 && !sv2PathMatchesBackend(path, sv2UseGpu)) {
      QMessageBox::warning(this, tr("Wrong SV2 Miner"),
        QString("The selected file does not match the current backend.\n\n"
                "Backend: %1\nExpected binary: %2\nSelected: %3")
          .arg(cmbSv2Backend_->currentText(),
               binaryName,
               QFileInfo(path).fileName()));
      return;
    }
    edtMinerPath_->setText(path);
    // Save to settings for next time
    QSettings().setValue(settingsKey, path);
    qDebug() << displayName << "path set to:" << path;
    if (poolSv2) return;

    QString helpText;
    QString probeError;
    const QString profile = probeExternalMinerProfile(path, &helpText, &probeError);
    if (profile != "unknown") {
      const QString profileText = (profile == "rpc") ? "RPC-style external miner detected" :
                                                    "Stratum-style external miner detected";
      if (txtMiningOutput_) {
        txtMiningOutput_->append(QString("[Miner Detection] %1").arg(profileText));
      }
      if (lblMiningStatus_ && !isMining_) {
        lblMiningStatus_->setText(miningStatusInactiveText());
        lblMiningStatus_->setToolTip(profileText);
        lblMiningStatus_->setStyleSheet(miningStatusStyle());
      }
    } else if (!probeError.isEmpty() && txtMiningOutput_) {
      txtMiningOutput_->append(QString("[Miner Detection] Auto-detect uncertain: %1").arg(probeError));
    }
  }
}

void MainWindow::onToggleLocalStratumServer() {
  if (localStratumProcess_ && localStratumProcess_->state() == QProcess::Running) {
    stopLocalStratumServer();
    return;
  }

  if (!rpc_ || !rpc_->isConnected()) {
    QMessageBox::warning(this, tr("Daemon Required"),
      tr("Start and connect the daemon before starting the local Stratum server."));
    return;
  }

  const QString payoutAddress = edtMiningAddress_ ? edtMiningAddress_->text().trimmed() : QString();
  const bool isTaproot = payoutAddress.startsWith("din1p") ||
                         payoutAddress.startsWith("tdin1p") ||
                         payoutAddress.startsWith("rdin1p");
  const bool isP2mr = payoutAddress.startsWith("din1r") ||
                      payoutAddress.startsWith("tdin1r") ||
                      payoutAddress.startsWith("rdin1r");
  if (!isTaproot && !isP2mr) {
    QMessageBox::warning(this, tr("Mining Address Required"),
      tr("Set a Taproot or P2MR mining address before starting the local Stratum server."));
    return;
  }

  rpc_->loadCookie();
  const QString dataDir = rpc_->datadir();
  const QString cookiePath = QDir(dataDir).filePath(".cookie");
  if (!QFile::exists(cookiePath)) {
    QMessageBox::warning(this, tr("RPC Cookie Missing"),
      "Could not find the daemon RPC cookie at:\n\n" + cookiePath);
    return;
  }

  const QString stratumPath = findLocalStratumServerBinary();
  if (stratumPath.isEmpty()) {
    QMessageBox::critical(this, tr("Stratum Server Not Found"),
      tr("Could not find dinero-stratum.\n\n"
      "Build the Stratum server or set DINERO_STRATUM_PATH."));
    return;
  }

  if (!localStratumProcess_) {
    localStratumProcess_ = new QProcess(this);
    localStratumProcess_->setProcessChannelMode(QProcess::MergedChannels);

    connect(localStratumProcess_, &QProcess::readyReadStandardOutput, this, [this]() {
      if (!localStratumProcess_ || !txtMiningOutput_) {
        return;
      }
      const QString output = QString::fromUtf8(localStratumProcess_->readAllStandardOutput());
      const QStringList lines = output.split('\n', Qt::SkipEmptyParts);
      for (const QString& line : lines) {
        appendMiningOutputLine(txtMiningOutput_, "[Local Stratum] " + line);
      }
    });

    connect(localStratumProcess_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int exitCode, QProcess::ExitStatus) {
      if (btnLocalStratum_) {
        btnLocalStratum_->setText(tr("Start Local"));
        btnLocalStratum_->setToolTip(tr(
          "Start a localhost dinero-stratum server and use it as this pool endpoint."));
      }
      if (txtMiningOutput_ && !shuttingDown_) {
        txtMiningOutput_->append(QString("[Local Stratum] stopped (exit=%1)").arg(exitCode));
      }
      if (lblMiningStatus_ && !isMining_ && currentMiningMode() == "pool") {
        lblMiningStatus_->setText(tr("Pool mode ready (Stratum stopped)"));
        lblMiningStatus_->setStyleSheet(miningStatusStyle());
      }
    });

    connect(localStratumProcess_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
      if (txtMiningOutput_ && localStratumProcess_) {
        txtMiningOutput_->append("[Local Stratum] error: " + localStratumProcess_->errorString());
      }
    });
  }

  if (edtStratumEndpoint_) {
    edtStratumEndpoint_->setText(localStratumEndpoint());
    QSettings().setValue("mining/stratum_endpoint", localStratumEndpoint());
  }
  if (cmbMiningMode_ && currentMiningMode() != "pool") {
    miningSource_->setCurrentIndex(1);
    const int poolIndex = cmbMiningMode_->findData("pool");
    if (poolIndex >= 0) {
      cmbMiningMode_->setCurrentIndex(poolIndex);
    }
  }

  const QStringList args = {
    "--rpchost=127.0.0.1",
    "--rpcport=20998",
    "--rpccookie=" + cookiePath,
    "--stratumhost=127.0.0.1",
    "--stratumport=" + QString::number(localStratumPort()),
    "--maxconnections=16",
    "--payout=" + payoutAddress + ":1"
  };

  if (txtMiningOutput_) {
    txtMiningOutput_->append("=== Starting local Stratum server ===");
    appendBinaryIdentityToMiningLog(txtMiningOutput_, "Local Stratum", stratumPath);
    txtMiningOutput_->append("Endpoint: " + localStratumEndpoint());
    txtMiningOutput_->append("Payout: " + payoutAddress);
    txtMiningOutput_->append("Cookie: " + cookiePath);
  }

  localStratumProcess_->start(stratumPath, args);
  if (!localStratumProcess_->waitForStarted(3000)) {
    QMessageBox::critical(this, tr("Stratum Server Failed"),
      "Failed to start dinero-stratum:\n\n" + localStratumProcess_->errorString());
    return;
  }

  if (btnLocalStratum_) {
    btnLocalStratum_->setText(tr("Stop Local"));
    btnLocalStratum_->setToolTip(tr("Stop the localhost Stratum server."));
  }
  if (lblMiningStatus_) {
    lblMiningStatus_->setText(tr("Local Stratum ready"));
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
  }
  updateStratumIdentityLabel();
}

void MainWindow::stopLocalStratumServer() {
  if (!localStratumProcess_) {
    return;
  }

  if (localStratumProcess_->state() == QProcess::Running) {
    if (txtMiningOutput_) {
      txtMiningOutput_->append("[Local Stratum] stopping...");
    }
    localStratumProcess_->terminate();
    if (!localStratumProcess_->waitForFinished(3000)) {
      localStratumProcess_->kill();
      localStratumProcess_->waitForFinished(1000);
    }
  }

  if (btnLocalStratum_) {
    btnLocalStratum_->setText(tr("Start Local"));
    btnLocalStratum_->setToolTip(tr(
      "Start a localhost dinero-stratum server and use it as this pool endpoint."));
  }
  if (lblMiningStatus_ && !isMining_ && currentMiningMode() == "pool") {
    lblMiningStatus_->setText(tr("Pool mode ready (Stratum stopped)"));
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
  }
}

QString MainWindow::currentMiningMode() const {
  if (!miningSource_ || miningSource_->currentIndex() == 0) return "solo";
  return cmbMiningMode_->currentData() == "pool" ? "pool" : "sv2_pool";
}

bool MainWindow::customPoolSelected() const {
  return cmbMiningMode_ && cmbMiningMode_->currentData() == "sv2_custom";
}

QString MainWindow::selectedPoolEndpoint() const {
  return customPoolSelected() ? edtSv2Endpoint_->text().trimmed() : sv2PoolEndpointDefault();
}

QString MainWindow::selectedPoolKey() const {
  return customPoolSelected() ? edtSv2Pubkey_->text().trimmed() : sv2PoolServerPubkeyDefault();
}

void MainWindow::discoverPoolBackends() {
  if (poolBackendProbe_ || isMining_ || cmbSv2Backend_->count() > 1) return;
  const QString binary = configuredSv2MinerPath(true);
  cmbSv2Backend_->setToolTip(tr("No compatible GPU worker available."));
  if (binary.isEmpty()) return;

  auto* probe = poolBackendProbe_ = new QProcess(this);
  connect(probe, &QProcess::errorOccurred, this, [this, probe](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart) return;
    poolBackendProbe_ = nullptr;
    probe->deleteLater();
  });
  connect(probe, &QProcess::finished, this, [this, probe](int code, QProcess::ExitStatus status) {
    poolBackendProbe_ = nullptr;
    probe->deleteLater();
    if (code || status != QProcess::NormalExit || isMining_ || shuttingDown_) return;
    const auto report = QJsonDocument::fromJson(probe->readAllStandardOutput()).object();
    const auto backends = dinero::qt::pool::availableBackends(report);
    if (backends.isEmpty()) return;
    for (const auto& id : backends)
      cmbSv2Backend_->addItem(QString("GPU (%1)").arg(dinero::qt::pool::backendName(id)), id);
    const int saved = cmbSv2Backend_->findData(QSettings().value("mining/sv2_backend", "cpu"));
    if (saved > 0) cmbSv2Backend_->setCurrentIndex(saved);
    cmbSv2Backend_->setToolTip(QStringLiteral("CPU / GPU"));
  });
  QTimer::singleShot(5000, probe, [probe] {
    if (probe->state() != QProcess::NotRunning) probe->kill();
  });
  probe->start(binary, {"--print-backends"});
}

void MainWindow::setPoolNotice(const QString& message) {
  if (!poolNotice_) return;
  lblPoolNotice_->setText(message);
  poolNotice_->setVisible(!message.isEmpty());
}

void MainWindow::onMiningModeChanged(int index) {
  Q_UNUSED(index);
  const QString mode = currentMiningMode();
  const bool poolV1  = (mode == "pool");
  const bool poolSv2 = (mode == "sv2_pool");
  const bool anyPool = poolV1 || poolSv2;

  const bool custom = poolSv2 && customPoolSelected();
  cmbMiningMode_->setVisible(anyPool);
  cmbMiningMode_->setToolTip(cmbMiningMode_->currentData(Qt::ToolTipRole).toString());
  soloStats_->setVisible(!anyPool);
  setPoolNotice({});
  if (poolSv2) discoverPoolBackends();
  if (!isMining_) {
    const bool ready = anyPool || (connectionMgr_ && connectionMgr_->isConnected());
    btnStartMining_->setEnabled(ready);
    btnStartMining_->setToolTip(ready ? tr("Click to start mining") : tr("Start daemon first to enable mining"));
  }

  if (lblMinerType_) {
    lblMinerType_->setVisible(!anyPool);
  }
  if (cmbMinerType_) {
    cmbMinerType_->setVisible(!anyPool);
    if (!anyPool) cmbMinerType_->setEnabled(true);
  }

  if (lblStratumEndpoint_) {
    lblStratumEndpoint_->setVisible(poolV1);
  }
  if (edtStratumEndpoint_) {
    edtStratumEndpoint_->setVisible(poolV1);
  }
  if (btnLocalStratum_) {
    btnLocalStratum_->setVisible(poolV1);
    const bool localRunning = localStratumProcess_ &&
      localStratumProcess_->state() == QProcess::Running;
    btnLocalStratum_->setText(localRunning ? "Stop Local" : "Start Local");
  }
  if (lblSv2Endpoint_)  lblSv2Endpoint_->setVisible(custom);
  if (edtSv2Endpoint_)  edtSv2Endpoint_->setVisible(custom);
  if (lblSv2Pubkey_)    lblSv2Pubkey_->setVisible(custom);
  if (edtSv2Pubkey_)    edtSv2Pubkey_->setVisible(custom);
  if (cmbSv2Backend_)   cmbSv2Backend_->setVisible(poolSv2);
  if (cmbSv2RewardMode_) cmbSv2RewardMode_->setVisible(poolSv2);
  if (lblMiningUptimeCaption_) lblMiningUptimeCaption_->setVisible(true);
  if (lblMiningUptime_) lblMiningUptime_->setVisible(true);
  // The "Readiness: waiting for daemon mining state" row tracks local
  // solo-mining readiness. It's meaningless for SV2 pool mining where
  // readiness is pool-side and the ChannelOpen / SetNewPrevHash frames
  // in the output panel convey the equivalent state.
  if (lblMiningReadiness_)  lblMiningReadiness_->setVisible(!anyPool);
  if (lblStratumIdentity_) {
    lblStratumIdentity_->setVisible(poolV1);
  }

  if (!isMining_ && lblMiningStatus_) {
    lblMiningStatus_->setText(miningStatusInactiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
  }

  onMinerTypeChanged(cmbMinerType_ ? cmbMinerType_->currentIndex() : 0);
  updateStratumIdentityLabel();
  qDebug() << "Mining mode changed to:" << mode;
}

void MainWindow::onMinerTypeChanged(int index) {
  Q_UNUSED(index);
  const QString mode = currentMiningMode();
  const bool poolV1  = (mode == "pool");
  const bool poolSv2 = (mode == "sv2_pool");
  const bool anyPool = poolV1 || poolSv2;
  QString minerType = cmbMinerType_ ? cmbMinerType_->currentData().toString() : "internal";
  const bool isExternal = anyPool || (minerType == "external") || (minerType == "stratum_worker");
  const bool sv2UseGpu = poolSv2 && cmbSv2Backend_->currentData() != "cpu";
  const bool isGPU = sv2UseGpu || (!anyPool && (minerType == "gpu" || minerType == "internal_gpu"));
  btnWorkerOptions_->setVisible(isExternal);
  const bool showPath = isExternal && btnWorkerOptions_->isChecked();
  lblThreads_->setVisible(!isGPU);

  if (lblMinerType_) lblMinerType_->setVisible(!anyPool);
  if (cmbMinerType_) cmbMinerType_->setVisible(!anyPool);
  if (lblMinerPath_) {
    lblMinerPath_->setText(poolSv2 ? "SV2 Miner:" : anyPool ? "Worker:" : "Miner:");
    lblMinerPath_->setVisible(showPath);
  }
  if (edtMinerPath_) edtMinerPath_->setVisible(showPath);
  if (btnBrowseMiner_) btnBrowseMiner_->setVisible(showPath);
  if (lblStratumIdentity_) lblStratumIdentity_->setVisible(poolV1);
  if (edtMiningThreads_) edtMiningThreads_->setVisible(!isGPU);

  // Load saved path for the right binary based on mode.
  if (isExternal && edtMinerPath_) {
    const QString key = poolSv2
      ? sv2MinerSettingsKeyForBackend(sv2UseGpu)
      : externalMinerSettingsKey(poolV1);
    const QString savedPath = QSettings().value(key).toString().trimmed();
    if (poolSv2) {
      const QString minerPath = discoverSv2MinerPath(sv2UseGpu);
      if (!minerPath.isEmpty()) {
        edtMinerPath_->setText(minerPath);
      } else {
        edtMinerPath_->clear();
      }
    } else if (!savedPath.isEmpty() && QFile::exists(savedPath)) {
      edtMinerPath_->setText(savedPath);
    } else {
      edtMinerPath_->clear();
    }
    edtMinerPath_->setPlaceholderText(
      poolSv2
        ? QString("Path to %1 binary...").arg(sv2MinerBinaryNameForBackend(sv2UseGpu))
      : poolV1 ? "Path to dinero-stratum-worker binary..."
               : "Path to external RPC miner binary...");
  }

  // The engine selector stays enabled while mining (see setMiningModeControlsLocked),
  // but a switch only applies on the next Start — say so instead of silently no-op'ing.
  if (isMining_ && !anyPool && txtMiningOutput_) {
    txtMiningOutput_->append(
      "Note: mining engine changed to \"" + (cmbMinerType_ ? cmbMinerType_->currentText() : minerType) +
      "\" — Stop and Start mining to apply it.");
  }

  qDebug() << "Miner type changed to:" << minerType << "(mode =" << mode << ")";
}

void MainWindow::setMiningModeControlsLocked(bool locked) {
  if (miningSource_) miningSource_->setEnabled(!locked);
  const bool poolLocked = locked && !miningModeNeedsDaemon(currentMiningMode());
  if (poolLocked && connectionMgr_ && connectionMgr_->isConnected()) requestMiningRewards(true);
  if (edtMiningThreads_) edtMiningThreads_->setReadOnly(poolLocked);
  if (edtMiningAddress_) edtMiningAddress_->setReadOnly(poolLocked);
  if (btnUseWalletAddr_) {
    if (poolLocked) btnUseWalletAddr_->setEnabled(false);
    else if (!locked && !miningModeNeedsDaemon(currentMiningMode())) updateWalletUIState();
  }
  if (cmbMiningMode_) {
    cmbMiningMode_->setEnabled(!locked);
  }
  if (cmbMinerType_) {
    // Pool mode keeps miner type fixed to the dedicated Stratum worker.
    // In solo mode, keep the engine selector enabled even while mining so it
    // stays visibly a dropdown the user can open. Changing it mid-run only
    // updates the pending selection/visibility (onMinerTypeChanged); it does
    // not restart the running miner, so leaving it live is safe — the new
    // engine takes effect on the next Stop/Start.
    cmbMinerType_->setEnabled(currentMiningMode() != "pool");
  }
  if (edtMinerPath_) {
    edtMinerPath_->setEnabled(!locked);
  }
  if (btnBrowseMiner_) {
    btnBrowseMiner_->setEnabled(!locked);
  }
  if (edtStratumEndpoint_) {
    edtStratumEndpoint_->setEnabled(!locked);
  }
  if (edtSv2Endpoint_) {
    edtSv2Endpoint_->setEnabled(!locked);
  }
  if (edtSv2Pubkey_) {
    edtSv2Pubkey_->setEnabled(!locked);
  }
  if (cmbSv2Backend_) {
    cmbSv2Backend_->setEnabled(!locked);
  }
  if (cmbSv2RewardMode_) {
    cmbSv2RewardMode_->setEnabled(!locked);
  }
  if (btnLocalStratum_) {
    btnLocalStratum_->setEnabled(!locked ||
      (localStratumProcess_ && localStratumProcess_->state() == QProcess::Running));
  }
}

void MainWindow::applyMiningFocusDim(bool enabled) {
  auto ensureEffect = [](QWidget* widget, QGraphicsColorizeEffect*& effect) -> QGraphicsColorizeEffect* {
    if (!widget) {
      return nullptr;
    }
    if (!effect) {
      effect = qobject_cast<QGraphicsColorizeEffect*>(widget->graphicsEffect());
      if (!effect) {
        effect = new QGraphicsColorizeEffect(widget);
        widget->setGraphicsEffect(effect);
      }
    }
    return effect;
  };

  const auto applyStrength = [enabled](QGraphicsColorizeEffect* effect, double strength) {
    if (!effect) {
      return;
    }
    effect->setColor(QColor(0, 0, 0));
    effect->setStrength(enabled ? strength : 0.0);
  };

  bool anyTarget = false;
  if (auto* effect = ensureEffect(miningInfoGroup_, miningInfoDimEffect_)) {
    applyStrength(effect, 0.48);
    anyTarget = true;
  }
  if (auto* effect = ensureEffect(miningControlsGroup_, miningControlsDimEffect_)) {
    applyStrength(effect, 0.12);
    anyTarget = true;
  }
  if (auto* effect = ensureEffect(lblMiningOutputSection_, miningOutputLabelDimEffect_)) {
    applyStrength(effect, 0.45);
    anyTarget = true;
  }

  miningFocusDimApplied_ = enabled && anyTarget;
}

void MainWindow::updateMiningFocusDimState() {
  const bool shouldDim = isMining_ && miningOutputVisible() && !DesktopStyle::reducedMotion();

  if (!shouldDim) {
    if (miningFocusDimTimer_ && miningFocusDimTimer_->isActive()) {
      miningFocusDimTimer_->stop();
    }
    if (miningFocusDimApplied_) {
      applyMiningFocusDim(false);
    }
    return;
  }

  if (miningFocusDimApplied_) {
    return;
  }

  if (miningFocusDimTimer_) {
    if (!miningFocusDimTimer_->isActive()) {
      miningFocusDimTimer_->start(3000);
    }
    return;
  }

  applyMiningFocusDim(true);
}

bool MainWindow::miningOutputVisible() const {
  // The page moves between windows. Tab selection no longer describes its
  // visibility once detached, especially when monitoring a second screen.
  if (shuttingDown_ || !txtMiningOutput_ || (desktop_ && desktop_->covered())) return false;
  const QWidget* surface = miningCinema_ && !miningCinema_->isHidden()
      ? static_cast<QWidget*>(miningCinema_) : static_cast<QWidget*>(txtMiningOutput_);
  return surface->isVisible() && !surface->window()->isMinimized();
}

void MainWindow::updateMiningCinemaReadings() {
  if (!miningCinema_ || miningCinema_->isHidden()) return;
  MiningCinema::Readings data;
  data.running = isMining_;
  data.reducedMotion = DesktopStyle::reducedMotion();
  if (isMining_) {
    data.hashesPerSecond = currentHashrate();
    const bool embedded = minerCtrl_ && minerCtrl_->running();
    if (embedded) {
      data.source = tr("SOLO MINING");
      data.height = minerCtrl_->currentHeight();
    } else if (isPoolProcessMinerType(activeMinerType_)) {
      data.source = poolSource();
      data.height = sv2JobHeight_;
      data.acceptedShares = mining_stats_.pool_shares_accepted;
      data.awaitingPool = !poolChannelOpen_;
      data.poolRewards = data.awaitingPool
          ? (poolNotice_->isHidden() ? tr("Connecting...") : tr("Reconnecting..."))
          : poolRewardSummary();
    } else {
      data.source = activeMinerType_ == "daemon" ? tr("DAEMON MINING") : tr("MINING");
    }
    if (!miningHashSamples_.isEmpty() && !data.reducedMotion) {
      const auto& sample = miningHashSamples_.last();
      data.hash = sample.hash;
      data.nonce = sample.nonce;
    }
    // A miner discovered by polling may have started before the app.
    if (activeMinerType_ != "daemon" && mining_stats_.mining_started > 0) {
      data.sessionSeconds = qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() -
                                         mining_stats_.mining_started) / 1000;
    }
  }
  miningCinema_->setReadings(data);
}

QString MainWindow::poolSource() const {
  if (activeMinerType_ == "stratum_worker") return tr("Pool").toUpper() + "  /  V1  ·  CPU";
  return tr("POOL  /  SV2") + (activeMinerType_ == "sv2_pool_gpu" ? "  ·  GPU" : "  ·  CPU");
}

QString MainWindow::poolRewardSummary() const {
  if (activeMinerType_ == "stratum_worker") return QStringLiteral("Stratum V1");
  if (cmbSv2RewardMode_->currentData() == "solo") return tr("Pool Solo");
  if (mining_stats_.sv2_window_bps < 0) return tr("Pool Shared");
  return QStringLiteral("PPLNS  %1%").arg(mining_stats_.sv2_window_bps / 100., 0, 'f', 2);
}

void MainWindow::updatePoolReadout() {
  if (!lblPoolReadout_) return;
  const bool pool = isMining_ && isPoolProcessMinerType(activeMinerType_);
  const bool classic = !miningCinema_ || miningCinema_->isHidden();
  lblPoolReadout_->setVisible(pool && classic);
  if (!pool) {
    lblAddressRewards_->hide();
    return;
  }
  if (!classic) {
    updateMiningCinemaReadings();
    return;
  }
  const QString height = sv2JobHeight_ > 0 ? QString::number(sv2JobHeight_) : QStringLiteral("—");
  const auto link = poolChannelOpen_ ? tr("Connected") :
      poolNotice_->isHidden() ? tr("Connecting...") : tr("Reconnecting...");
  QStringList fields{poolSource(), link, tr("Accepted shares") + "  " +
                     QLocale().toString(mining_stats_.pool_shares_accepted)};
  if (mining_stats_.pool_shares_rejected > 0)
    fields << tr("Rejected shares") + "  " + QLocale().toString(mining_stats_.pool_shares_rejected);
  if (activeMinerType_ != "stratum_worker") fields << tr("Height") + "  " + height;
  if (currentHashrate() > 0) fields << formatHashrateText(currentHashrate());
  fields << tr("Session") + "  " + lblMiningUptime_->text();
  if (miningControlsGroup_->isHidden()) fields << poolRewardSummary();
  lblPoolReadout_->setToolTip(poolRewardSummary());
  lblPoolReadout_->setText(fields.join(QStringLiteral("   ·   ")));
}

void MainWindow::resetPoolSession() {
  setPoolNotice({});
  poolPayoutAddress_ = edtMiningAddress_->text().trimmed();
  refreshMiningEarnings();
  poolChannelOpen_ = false;
  sv2JobHeight_ = 0;
  sv2SeparateHeight_ = false;
  mining_stats_.pool_shares_accepted = 0;
  mining_stats_.pool_shares_rejected = 0;
  miningHashSamples_.clear();
  mining_stats_.sv2_candidates_submitted = 0;
  mining_stats_.sv2_hashrate_updates = 0;
  mining_stats_.sv2_window_bps = -1;
  mining_stats_.sv2_window_shares = 0;
  mining_stats_.current_hashrate = 0;
  if (lblMiningHeight_) lblMiningHeight_->setText("-");
}

void MainWindow::updateSv2Display(const QString& event, const QJsonObject& data) {
  if (event == "hash_sample") {
    if (!poolChannelOpen_) return;
    // Samples are display-only. Don't put 10 records/second in the miner log.
    if (!miningCinematicTimer_->isActive()) return;
    const auto hash = data.value("hash").toString();
    const auto fields = data.value("fields").toString();
    const auto nonce = data.value("nonce").toVariant().toLongLong();
    static const QRegularExpression hex(QStringLiteral(R"(\A[0-9a-fA-F]{64}\z)"));
    if (data.value("nonce").isDouble() && nonce >= 0 && nonce <= std::numeric_limits<quint32>::max() && hex.match(hash).hasMatch()
        && !fields.isEmpty() && fields.size() <= 1024)
      addMiningSample(quint32(nonce), hash, fields);
    return;
  }
  if (event == "channel_open") {
    poolChannelOpen_ = true;
    setPoolNotice({});
  } else if (event == "new_job" || event == "job_height") {
    poolChannelOpen_ = true;
    setPoolNotice({});
    // Current SV2 workers send job_height BEFORE a shared new_job which
    // omits height. Older workers only provide a height on new_job itself.
    if (event == "job_height") sv2SeparateHeight_ = true;
    if (!sv2SeparateHeight_ || data.contains("height") || event == "job_height")
      sv2JobHeight_ = data.value("height").toVariant().toLongLong();
  } else if (event == "set_new_prev_hash") {
    miningHashSamples_.clear();
    sv2JobHeight_ = 0;
  } else if (event == "session_end" || event == "reconnect_wait") {
    miningHashSamples_.clear();
    if (!externalMinerStopRequested_ && !shuttingDown_) {
      setPoolNotice(event == "reconnect_wait"
        ? tr("Pool unavailable. Retrying automatically.")
        : tr("Pool disconnected. See Log for details."));
    }
    poolChannelOpen_ = false;
    sv2JobHeight_ = 0;
    sv2SeparateHeight_ = false;
    mining_stats_.current_hashrate = 0;
    mining_stats_.sv2_window_bps = -1;
    if (lblCurrentHash_) lblCurrentHash_->setText(QStringLiteral("-"));
  } else if (event == "share_accepted") {
    // Current workers coalesce acknowledgements. Older workers sent one
    // event per share with no count. Reconnects keep the session total.
    const auto count = data.value("accepted_count");
    const qint64 batch = count.isUndefined() ? 1 : count.toVariant().toLongLong();
    if (batch <= 0 || batch > std::numeric_limits<qint64>::max() - mining_stats_.pool_shares_accepted) return;
    mining_stats_.pool_shares_accepted += batch;
  } else if (event == "share_rejected") {
    ++mining_stats_.pool_shares_rejected;
  } else if (event == "window_status") {
    mining_stats_.sv2_window_bps = data.value("window_bps").toVariant().toLongLong();
    mining_stats_.sv2_window_shares = data.value("window_shares").toVariant().toLongLong();
  } else if (event == "hashrate") {
    const double hps = data.value("mhs").toDouble() * 1e6;
    mining_stats_.sv2_hashrate_updates += 1;
    mining_stats_.current_hashrate = hps;
    if (lblCurrentHash_) lblCurrentHash_->setText(formatHashrateText(hps));
    setOverviewLocalHashrate(hps, poolSource());
  } else if (event == "share_submitted" && data.value("meets_block_target").toBool()) {
    const qint64 height = data.value("height").toInteger(sv2JobHeight_);
    if (height > 0 && height <= std::numeric_limits<int>::max())
      rememberMiningBlock(int(height), data.value("hash").toString(), RewardOrigin::Pool);
    ++mining_stats_.sv2_candidates_submitted;
    showMiningCandidate(data.value("height").toVariant().toLongLong());
    return;
  } else {
    return;
  }
  if (lblMiningHeight_) {
    lblMiningHeight_->setText(sv2JobHeight_ > 0 ? QString::number(sv2JobHeight_) : QStringLiteral("-"));
  }
  updatePoolReadout();
}

void MainWindow::showMiningCandidate(qint64 height) {
  if (desktop_) desktop_->blockFound();
  if (miningCinema_ && miningCinema_->isVisible() && miningOutputVisible() &&
      isMining_ && !DesktopStyle::reducedMotion()) {
    updateMiningCinemaReadings();
    miningCinema_->candidate(miningCinemaClock_.elapsed(), height);
  }
}

void MainWindow::setMiningOutputCinematicEnabled(bool enabled) {
  if (!txtMiningOutput_ || !miningCinematicTimer_ || shuttingDown_) return;
  updateMiningFocusDimState();
  updatePoolReadout();
  const bool immersive = miningCinema_ && !miningCinema_->isHidden();
  const bool visible = miningOutputVisible();
  const bool run = dinero::qt::shouldRunHashEngine(
      enabled && isMining_ && !DesktopStyle::reducedMotion() && !miningLogOnly_, visible, false);
  // A single timer drives both presentations. Redraw speed never controls
  // how often we ask the miner for new work samples.
  const int interval = immersive ? qRound(1000. / miningCinemaFps_)
                                 : dinero::qt::kHashEngineIntervalMs;
  const bool wasActive = miningCinematicTimer_->isActive();
  if (run && wasActive && miningCinematicTimer_->interval() == interval &&
      immersiveTimer_ == immersive) {
    return;
  }
  miningCinematicTimer_->stop();
  miningHashSamples_.clear();
  nextMiningSampleMs_ = 0;
  if (immersive) updateMiningCinemaReadings();
  if (!run && !wasActive) return;
  QWidget* viewport = txtMiningOutput_->viewport();
  if (mottoTickerLabel_) {
    mottoTickerLabel_->hide();
  }
  if (miningHashOverlay_) {
    miningHashOverlay_->hide();
    miningHashOverlay_->clear();
  }
  miningCinematicFrame_ = 0;

  QPalette palette = viewport->palette();
  palette.setColor(QPalette::Base, QColor(kMiningOutputIdleBackground));
  palette.setColor(QPalette::Window, QColor(kMiningOutputIdleBackground));
  palette.setColor(QPalette::Text, QColor(kMiningOutputTextColor));
  viewport->setAutoFillBackground(true);
  viewport->setPalette(palette);
  viewport->update();

  if (run) {
    immersiveTimer_ = immersive;
    miningCinematicTimer_->start(interval);
    updateMiningOutputCinematicFrame();
  }
}

void MainWindow::applyMiningOutputFontSize(int px) {
  constexpr int kMinPx = 6;
  constexpr int kMaxPx = 18;
  if (!txtMiningOutput_) return;
  miningOutputFontPx_ = std::clamp(px, kMinPx, kMaxPx);
  txtMiningOutput_->setStyleSheet(QString(
    "QTextEdit { color: %2; font-family: \"%1\", \"SF Mono\", Menlo, monospace; "
    "font-size: %4px; background-color: %3; }")
    .arg(miningConsoleFontFamily(),
         QString::fromLatin1(kMiningOutputTextColor),
         QString::fromLatin1(kMiningOutputIdleBackground))
    .arg(miningOutputFontPx_));
  txtMiningOutput_->setFont(miningConsoleFont(miningOutputFontPx_, QFont::Medium));
  if (btnMiningZoomOut_) btnMiningZoomOut_->setEnabled(miningOutputFontPx_ > kMinPx);
  if (btnMiningZoomIn_) btnMiningZoomIn_->setEnabled(miningOutputFontPx_ < kMaxPx);
  QSettings().setValue("mining/outputFontPx", miningOutputFontPx_);
}

void MainWindow::addMiningSample(quint32 nonce, const QString& hash, const QString& fields) {
  if (!miningHashSamples_.isEmpty() && miningHashSamples_.last().nonce == nonce &&
      miningHashSamples_.last().hash == hash) return;
  // Worker samples can arrive faster than the redraw timer.
  if (miningHashSamples_.size() >= 256) miningHashSamples_.removeFirst();
  MiningHashSample sample;
  sample.nonce = nonce;
  sample.hash = hash;
  sample.headerFields = fields;
  sample.renderedLine.setTextFormat(Qt::PlainText);
  sample.renderedLine.setText(fields);
  sample.renderedLine.setPerformanceHint(QStaticText::AggressiveCaching);
  miningHashSamples_.append(std::move(sample));
}

void MainWindow::updateMiningOutputCinematicFrame() {
  if (!miningCinematicTimer_->isActive()) return;
  if (!isMining_ || !miningOutputVisible() || miningLogOnly_ || DesktopStyle::reducedMotion()) {
    setMiningOutputCinematicEnabled(false);
    return;
  }

  const bool immersive = miningCinema_ && miningCinema_->isVisible();
  const qint64 now = miningCinemaClock_.elapsed();
  if (immersive) {
    miningCinema_->present(now);
    ++miningCinematicFrame_;
    if (now < nextMiningSampleMs_) return;
    nextMiningSampleMs_ = now + dinero::qt::kHashEngineIntervalMs;
  }
  QWidget* viewport = txtMiningOutput_->viewport();
  if (!viewport) {
    return;
  }

  const QSize frameSize = viewport->size();
  if (!immersive && frameSize.isEmpty()) {
    return;
  }

  const bool pool = isPoolProcessMinerType(activeMinerType_);
  const bool embedded = minerCtrl_ && minerCtrl_->running();
  if (embedded) {
    quint32 nonce = 0;
    quint32 difficultyBits = 0;
    int height = 0;
    QString hash;
    QString headerFields;
    if (minerCtrl_->sampleCandidate(nonce, hash, headerFields, height, difficultyBits) &&
        !hash.isEmpty()) {
      // A sample can only come from newly published work after a find: the
      // miner retires the solved template before submitting it. This also
      // clears the temporary status if queued template/find signals arrive
      // in the opposite order.
      if (miningFoundPendingTemplate_) {
        miningFoundPendingTemplate_ = false;
        if (!miningSessionHeader_.isEmpty())
          replaceMiningOutputFirstLine(txtMiningOutput_, miningSessionHeader_);
      }
      addMiningSample(nonce, hash, headerFields);
      if (lblMiningHeight_) lblMiningHeight_->setText(QString::number(height));
      if (lblMiningDifficulty_) {
        lblMiningDifficulty_->setText(dinero::qt::compactDifficultyText(difficultyBits));
      }
    } else if (immersive) {
      // During template turnover, a previous nonce is no longer current.
      miningHashSamples_.clear();
    }

  }

  // Use the same header stream for solo and for SV2's terminal samples.
  if (embedded || (pool && !miningHashSamples_.isEmpty())) {
    if (immersive) {
      if (miningHashSamples_.size() > 1) miningHashSamples_.remove(0, miningHashSamples_.size() - 1);
      updateMiningCinemaReadings();
      return;
    }
    const qreal dpr = viewport->devicePixelRatioF();
    QPixmap frame(frameSize * dpr);
    frame.setDevicePixelRatio(dpr);
    // Pool logs include executable paths and addresses. Cover the entire
    // viewport until Log is explicitly selected.
    frame.fill(pool ? QColor("#020b08") : QColor(Qt::transparent));
    QPainter painter(&frame);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    const QFont font = miningConsoleFont(miningOutputFontPx_, QFont::Medium);
    painter.setFont(font);
    const QFontMetrics metrics(font);
    const int rowHeight = qMax(12, metrics.height() + 2);
    // Reserve one unobscured line for the startup/status record at the top.
    const int rows = dinero::qt::hashSampleCapacity(frameSize.height() - (pool ? 8 : 32), rowHeight);
    const int capacity = rows;
    if (miningHashSamples_.size() > capacity) {
      miningHashSamples_.remove(0, miningHashSamples_.size() - capacity);
    }

    const int count = miningHashSamples_.size();
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (int visual = 0; visual < count; ++visual) {
      const int sampleIndex = count - 1 - visual;
      const MiningHashSample& sample = miningHashSamples_.at(sampleIndex);
      // The chosen session hue applies to regular rows and older finds.
      // Only the current find is orange.
      const qint64 remainingMs = sample.highlightUntilMs - nowMs;
      const auto colour = dinero::qt::hashRowColor(
        sample.blockFound, remainingMs > 0, miningHashColorRgb_);
      QColor rowColor(colour.r, colour.g, colour.b, colour.a);
      qreal brightness = 0;
      if (sample.blockFound && remainingMs > 0 &&
          remainingMs <= dinero::qt::kBlockFoundHighlightMs) {
        // The winning row keeps glowing as new template samples move it up.
        // Its orange light swells four times, fading fully between glows.
        const qreal progress = 1.0 - static_cast<qreal>(remainingMs) /
                                   dinero::qt::kBlockFoundHighlightMs;
        constexpr qreal kPi = 3.14159265358979323846;
        const qreal wave = std::sin(progress * 4.0 * kPi);
        brightness = wave * wave;
        rowColor.setGreen(qRound(176 + 44 * brightness));
        rowColor.setBlue(qRound(48 + 48 * brightness));
        rowColor.setAlpha(qRound(225 + 30 * brightness));
      }
      const qreal textTop = frameSize.height() - 6 - visual * rowHeight - metrics.ascent();
      if (brightness > 0) {
        // Four translucent copies give this one cached row a brief warm halo.
        // No extra frame timer or moving text is needed.
        painter.setPen(QColor(255, 128, 16, qRound(60 * brightness)));
        painter.drawStaticText(QPointF(6.5, textTop), sample.renderedLine);
        painter.drawStaticText(QPointF(9.5, textTop), sample.renderedLine);
        painter.drawStaticText(QPointF(8, textTop - 1.5), sample.renderedLine);
        painter.drawStaticText(QPointF(8, textTop + 1.5), sample.renderedLine);
      }
      painter.setPen(rowColor);
      painter.drawStaticText(QPointF(8, textTop), sample.renderedLine);
    }
    if (miningHashOverlay_) {
      miningHashOverlay_->setGeometry(viewport->rect());
      miningHashOverlay_->setPixmap(frame);
      miningHashOverlay_->show();
      miningHashOverlay_->raise();
    }
    ++miningCinematicFrame_;
    return;
  }
  if (immersive) {
    updateMiningCinemaReadings();
    return;
  }
  if (miningHashOverlay_ && !pool) miningHashOverlay_->hide();
  const qreal dpr = viewport->devicePixelRatioF();
  QPixmap frame(frameSize * dpr);
  frame.setDevicePixelRatio(dpr);
  frame.fill(QColor(kMiningOutputMatrixBackground));

  QPainter painter(&frame);
  painter.setRenderHint(QPainter::Antialiasing, false);
  painter.setRenderHint(QPainter::TextAntialiasing, false);

  QFont hashFont = miningConsoleFont(miningOutputFontPx_, QFont::Medium);
  painter.setFont(hashFont);

  const QFontMetrics hashMetrics(hashFont);
  const int rowHeight = qMax(10, hashMetrics.height());
  const int charWidth = qMax(1, hashMetrics.horizontalAdvance(QLatin1Char('0')));
  const int charsPerLine = qMax(96, (frameSize.width() / charWidth) + 14);
  const int visibleRows = qMax(1, (frameSize.height() / rowHeight) + 4);
  const double verticalSpeedPxPerFrame = 0.35; // Single-field slow upward drift.
  const double totalScroll = static_cast<double>(miningCinematicFrame_) * verticalSpeedPxPerFrame;
  const int pixelOffset = static_cast<int>(std::fmod(totalScroll, static_cast<double>(rowHeight)));
  const qint64 firstRow = static_cast<qint64>(std::floor(totalScroll / static_cast<double>(rowHeight)));

  const int flickerEpoch = miningCinematicFrame_ / 2; // Slow temporal jitter bucket.

  auto lineForRow = [charsPerLine, flickerEpoch](qint64 rowIndex) -> QString {
    static const char hexChars[] = "0123456789abcdef";
    quint64 state = 0xA24BAED4963EE407ULL ^
                    (static_cast<quint64>(rowIndex) * 0x9E3779B97F4A7C15ULL);
    QString line;
    line.reserve(charsPerLine + 8);

    for (int i = 0; i < charsPerLine; ++i) {
      if (i > 0 && (i % 65) == 64) {
        line.append(QLatin1Char('|'));
        continue;
      }
      state ^= (state >> 12);
      state ^= (state << 25);
      state ^= (state >> 27);
      const quint64 mixed = state * 0x2545F4914F6CDD1DULL;
      int nibble = static_cast<int>(mixed & 0x0F);

      // Rare per-glyph mutation to make the field feel alive while scrolling.
      quint64 jitter = static_cast<quint64>(rowIndex) * 0x94D049BB133111EBULL;
      jitter ^= static_cast<quint64>(i) * 0xBF58476D1CE4E5B9ULL;
      jitter ^= static_cast<quint64>(flickerEpoch) * 0x369DEA0F31A53F85ULL;
      jitter ^= (jitter >> 27);
      if ((jitter & 0x7FULL) < 3ULL) { // ~2.3% of glyphs mutate per epoch.
        nibble = static_cast<int>((jitter >> 17) & 0x0FULL);
      }

      line.append(QLatin1Char(hexChars[nibble]));
    }
    return line;
  };

  for (int row = -1; row < visibleRows; ++row) {
    const qint64 rowIndex = firstRow + row;
    const int y = row * rowHeight - pixelOffset + hashMetrics.ascent();
    const QString line = lineForRow(rowIndex);
    const quint64 rowTintSeed = static_cast<quint64>(rowIndex) * 0xBF58476D1CE4E5B9ULL;
    // Pool mode uses the same session color as the embedded miner.
    const int alpha = (pool && !poolChannelOpen_ ? 23 : 175) + static_cast<int>((rowTintSeed >> 19) % 25ULL);
    QColor rowColor = QColor::fromRgb(miningHashColorRgb_);
    rowColor.setAlpha(alpha);
    painter.setPen(rowColor);
    painter.drawText(0, y, line);
  }

  // Before the first sample, or for a legacy worker, use the decorative
  // background alone. Connection and job details live in the strip above.
  if (pool && miningHashOverlay_) {
    painter.end();
    miningHashOverlay_->setGeometry(viewport->rect());
    miningHashOverlay_->setPixmap(frame);
    miningHashOverlay_->show();
    miningHashOverlay_->raise();
    ++miningCinematicFrame_;
    return;
  }

  // Comet/spark effects are intentionally disabled. They were barely visible
  // but multiplied per-frame text draws enough to make the hash field stutter.
#if 0
  // Sparse highlight layer: random bright glyph sparks + comet streaks.
  auto spawnSpark = [&](int lifetimeMin, int lifetimeMax, int streakMin, int streakMax) {
    if (charsPerLine <= 0 || visibleRows <= 0) {
      return;
    }

    MiningCinematicSpark spark;
    spark.worldRow = firstRow + static_cast<qint64>(QRandomGenerator::global()->bounded(visibleRows + 2)) - 1;
    spark.col = QRandomGenerator::global()->bounded(charsPerLine);
    if (spark.col > 0 && (spark.col % 65) == 64) {
      --spark.col; // avoid separators most of the time
    }
    spark.bornFrame = miningCinematicFrame_;
    spark.lifetimeFrames = QRandomGenerator::global()->bounded(lifetimeMin, lifetimeMax);
    spark.streakLength = QRandomGenerator::global()->bounded(streakMin, streakMax);
    miningCinematicSparks_.append(spark);
  };

  auto spawnPrimaryPulse = [&]() {
    // Replace remaining single-glyph flare behavior with extra-long comets.
    if (QRandomGenerator::global()->bounded(1000) < 500) {
      spawnSpark(14, 28, 3, 7);
    } else {
      spawnSpark(64, 108, 100, 103); // ~100-char comet body
    }
  };

  if (QRandomGenerator::global()->bounded(1000) < 430) { // ~12 pulses/sec @28fps
    spawnPrimaryPulse();
  }
  if (QRandomGenerator::global()->bounded(1000) < 120) { // occasional extra pulse
    spawnPrimaryPulse();
  }
  if (QRandomGenerator::global()->bounded(1000) < 24) {  // ~3x short comet frequency
    spawnSpark(18, 34, 3, 9);
  }

  // Additional rare long comet, boosted to roughly ~3x prior rate.
  const int longCometCooldownFrames = 28 * 7; // ~7s cooldown
  const bool longCometReady =
    (miningCinematicFrame_ - miningCinematicLastLongCometFrame_) >= longCometCooldownFrames;
  if (longCometReady && QRandomGenerator::global()->bounded(10000) < 65) {
    spawnSpark(28, 56, 18, 24); // ~20-char feel, longer persistence
    miningCinematicLastLongCometFrame_ = miningCinematicFrame_;
  }

  // Extra-long comet (~40 chars) approximately every 60 seconds.
  const int ultraCometIntervalFrames = 28 * 60;
  const bool ultraCometDue =
    (miningCinematicFrame_ - miningCinematicLastUltraCometFrame_) >= ultraCometIntervalFrames;
  if (ultraCometDue) {
    spawnSpark(46, 78, 38, 43);
    miningCinematicLastUltraCometFrame_ = miningCinematicFrame_;
  }

  // Keep a bounded, active spark set.
  QVector<MiningCinematicSpark> activeSparks;
  activeSparks.reserve(miningCinematicSparks_.size());
  for (const MiningCinematicSpark& spark : std::as_const(miningCinematicSparks_)) {
    const int age = miningCinematicFrame_ - spark.bornFrame;
    if (age >= 0 && age < spark.lifetimeFrames) {
      activeSparks.append(spark);
    }
  }
  if (activeSparks.size() > 120) {
    activeSparks = activeSparks.mid(activeSparks.size() - 120);
  }
  miningCinematicSparks_ = activeSparks;

  for (const MiningCinematicSpark& spark : std::as_const(miningCinematicSparks_)) {
    const int age = miningCinematicFrame_ - spark.bornFrame;
    const double lifeT = qBound(0.0,
                                static_cast<double>(age) / qMax(1, spark.lifetimeFrames),
                                1.0);
    const double fade = 1.0 - lifeT;
    if (fade <= 0.0) {
      continue;
    }

    const int baseRow = static_cast<int>(spark.worldRow - firstRow);
    const int baseY = baseRow * rowHeight - pixelOffset + hashMetrics.ascent();
    if (baseY < -rowHeight || baseY > frameSize.height() + rowHeight) {
      continue;
    }

    const QString rowLine = lineForRow(spark.worldRow);
    const int safeCol = qBound(0, spark.col, qMax(0, rowLine.size() - 1));
    const QChar glyph = rowLine.isEmpty() ? QLatin1Char('a') : rowLine.at(safeCol);
    const int x = safeCol * charWidth;

    const int glowAlpha = qBound(0, static_cast<int>(150.0 * fade), 255);
    const int coreAlpha = qBound(0, static_cast<int>(255.0 * fade), 255);

    painter.setPen(QColor(197, 207, 216, glowAlpha));
    painter.drawText(x - 1, baseY, QString(glyph));
    painter.drawText(x + 1, baseY, QString(glyph));
    painter.drawText(x, baseY - 1, QString(glyph));
    painter.drawText(x, baseY + 1, QString(glyph));

    painter.setPen(QColor(241, 245, 249, coreAlpha));
    painter.drawText(x, baseY, QString(glyph));

    // Optional short downward tail for comet-like streaks.
    if (spark.streakLength > 1) {
      for (int t = 1; t < spark.streakLength; ++t) {
        const qint64 tailRowWorld = spark.worldRow + t;
        const int tailRow = static_cast<int>(tailRowWorld - firstRow);
        const int tailY = tailRow * rowHeight - pixelOffset + hashMetrics.ascent();
        if (tailY < -rowHeight || tailY > frameSize.height() + rowHeight) {
          continue;
        }

        const QString tailLine = lineForRow(tailRowWorld);
        const int tailCol = qBound(0, spark.col, qMax(0, tailLine.size() - 1));
        const QChar tailGlyph = tailLine.isEmpty() ? glyph : tailLine.at(tailCol);
        const double tailFade = fade * (1.0 - (static_cast<double>(t) / (spark.streakLength + 1.0)));
        const int tailAlpha = qBound(0, static_cast<int>(170.0 * tailFade), 255);

        painter.setPen(QColor(184, 194, 203, tailAlpha));
        painter.drawText(tailCol * charWidth, tailY, QString(tailGlyph));
      }
    }
  }

#endif

  // ── Motto ticker as floating overlay (not in background pixmap) ──
  {
    const QString motto = QStringLiteral("Dinero: Real Money\u2014For Free People");
    if (!mottoTickerLabel_) {
      mottoTickerLabel_ = new QLabel(viewport);
      mottoTickerLabel_->setAttribute(Qt::WA_TransparentForMouseEvents);
      mottoTickerLabel_->setStyleSheet(
        "background: transparent; color: #ffbd4a; font-size: 12pt; font-weight: 600;");
    }
    mottoTickerLabel_->setText(motto);
    mottoTickerLabel_->adjustSize();
    const int mottoWidth = mottoTickerLabel_->width();
    const double travel = static_cast<double>(frameSize.width() + mottoWidth + 24);
    const double tick = std::fmod(static_cast<double>(miningCinematicFrame_) * 2.55, travel);
    const int tickerX = static_cast<int>(tick) - mottoWidth;
    const int tickerY = frameSize.height() - mottoTickerLabel_->height() - 4;
    mottoTickerLabel_->move(tickerX, tickerY);
    mottoTickerLabel_->show();
    mottoTickerLabel_->raise();
  }

  QPalette palette = viewport->palette();
  palette.setBrush(QPalette::Base, QBrush(frame));
#if defined(Q_OS_WIN)
  palette.setBrush(QPalette::Window, QBrush(frame));
#endif
  viewport->setAutoFillBackground(true);
  viewport->setPalette(palette);
  viewport->update();

  ++miningCinematicFrame_;
}

void MainWindow::updateStratumIdentityLabel() {
  if (!lblStratumIdentity_) return;

  const bool poolMode = (currentMiningMode() == "pool");
  if (!poolMode) {
    lblStratumIdentity_->setText("");
    return;
  }

  QString user = "";
  if (edtMiningAddress_) {
    user = edtMiningAddress_->text().trimmed();
  }
  if (user.isEmpty()) {
    user = "<address>";
  }

  QString endpoint = explicitStratumEndpoint();
  if (edtStratumEndpoint_) {
    const QString uiEndpoint = edtStratumEndpoint_->text().trimmed();
    if (!uiEndpoint.isEmpty()) {
      endpoint = uiEndpoint;
    }
  }
  if (endpoint.isEmpty()) {
    endpoint = "<set endpoint>";
  }

  lblStratumIdentity_->setText(
    QString("Pool identity: user=%1, pass=x | endpoint=%2").arg(user, endpoint));
}

void MainWindow::onBrowseDaemonBinary() {
  QString defaultPath = QCoreApplication::applicationDirPath();

  // Try to find dinerod in common locations first
  QStringList searchPaths;
#ifdef Q_OS_MAC
  searchPaths = {
    defaultPath + "/../../../dinerod",
    defaultPath + "/../Resources/dinerod",
    defaultPath + "/dinerod"
  };
#elif defined(Q_OS_WIN)
  searchPaths = {
    defaultPath + "/dinerod.exe",
    defaultPath + "/../dinerod.exe"
  };
#else
  searchPaths = {
    defaultPath + "/dinerod",
    defaultPath + "/../dinerod"
  };
#endif

  // Check if we have a saved path
  QString savedPath = QSettings().value("daemon/custom_path").toString();
  if (savedPath.contains("/AppTranslocation/", Qt::CaseInsensitive) || !QFile::exists(savedPath)) {
    QSettings().remove("daemon/custom_path");
    savedPath.clear();
  }
  if (!savedPath.isEmpty() && QFile::exists(savedPath)) {
    defaultPath = QFileInfo(savedPath).absolutePath();
  } else {
    // Check common paths
    for (const QString& path : searchPaths) {
      if (QFile::exists(path)) {
        defaultPath = QFileInfo(path).absolutePath();
        edtDaemonPath_->setText(QFileInfo(path).absoluteFilePath());
        if (btnBrowseDaemon_) {
          btnBrowseDaemon_->setToolTip(QString("Daemon binary: %1").arg(QFileInfo(path).fileName()));
        }
        break;
      }
    }
  }

  QString filter;
#ifdef Q_OS_WIN
  filter = "Executables (dinerod.exe);;All Files (*)";
#else
  filter = "Executables (dinerod);;All Files (*)";
#endif

  QString path = QFileDialog::getOpenFileName(
    this,
    "Select Dinerod Daemon Binary",
    defaultPath,
    filter
  );

  if (!path.isEmpty()) {
    edtDaemonPath_->setText(path);
    if (btnBrowseDaemon_) {
      btnBrowseDaemon_->setToolTip(QString("Daemon binary: %1").arg(QFileInfo(path).fileName()));
    }
    // Save to settings for next time
    QSettings().setValue("daemon/custom_path", path);
    qDebug() << "Custom daemon path set to:" << path;
  }
}

void MainWindow::updateMiningStats() {
  // =========================================================================
  // EXTERNAL MINER STATS - Display process state, NOT invented data
  // =========================================================================
  // For external miners, the daemon doesn't know mining stats.
  // We can only display: (1) process running state, (2) uptime since start
  // Hashrate/blocks come from miner stdout and are labeled as "miner-reported"
  // =========================================================================

  if (!miningProcess_ || !lblMiningUptime_ || !lblMiningStatus_) {
    return;
  }

  // Check if external miner process is actually running
  bool processRunning = (miningProcess_->state() == QProcess::Running);

  if (!processRunning) {
    // Process stopped - update UI to reflect reality
    isMining_ = false;
    lblMiningStatus_->setText(miningStatusInactiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
    setMiningOutputCinematicEnabled(false);
    return;
  }

  updateMiningRuntimeLabel();
  updatePoolReadout();

  // Query daemon for verifiable Stratum V1 external miner activity.
  // SV2 has its own stdout/JSON telemetry and can run without daemon-side
  // external miner stats, so avoid a meaningless RPC there.
  if (!activeMinerType_.startsWith("sv2_pool")) {
    rpc_->call("mining.getexternalstats", QJsonArray{});
  }
}

void MainWindow::updateMiningRuntimeLabel() {
  if (!lblMiningUptime_) {
    return;
  }

  if (mining_stats_.mining_started <= 0) {
    lblMiningUptime_->setText("-");
    lblMiningUptime_->setStyleSheet(miningStatStyle("#868e96"));
    return;
  }

  const qint64 elapsedMs =
      std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - mining_stats_.mining_started);
  const int seconds = static_cast<int>(elapsedMs / 1000);
  const int hours = seconds / 3600;
  const int minutes = (seconds % 3600) / 60;
  const int secs = seconds % 60;

  lblMiningUptime_->setText(QString("%1:%2:%3")
                                .arg(hours, 2, 10, QChar('0'))
                                .arg(minutes, 2, 10, QChar('0'))
                                .arg(secs, 2, 10, QChar('0')));
  lblMiningUptime_->setStyleSheet(miningStatStyle("#bec8d0", true));
}

// Handle external miner stats response from daemon
void MainWindow::handleExternalMinerStats(const QJsonObject& stats) {
  if (!lblHashrate_ || !lblBlocksFound_) return;

  // Protocol event counters from daemon (verifiable, not invented)
  int templates = stats["templates_served"].toInt(0);
  int lastAgo = stats["last_template_ago"].toInt(-1);
  bool active = stats["external_miner_active"].toBool(false);

  // Block submission stats from MetricsRegistry (daemon-verified)
  int submitAttempts = stats["submit_attempts"].toInt(0);
  int acceptedBlocks = stats["accepted_blocks"].toInt(0);
  int rejectedBlocks = stats["rejected_blocks"].toInt(0);

  // Display verifiable protocol events (NOT invented hashrate)
  QString statusText;
  if (active) {
    statusText = QString("External miner active | Templates: %1 | Last: %2s ago")
                   .arg(templates)
                   .arg(lastAgo);
    lblHashrate_->setStyleSheet("QLabel { color: #bec8d0; font-weight: bold; }");
  } else if (templates > 0) {
    statusText = QString("External miner idle | Templates: %1 | Last: %2s ago")
                   .arg(templates)
                   .arg(lastAgo);
    lblHashrate_->setStyleSheet("QLabel { color: #b7c0ca; }");
  } else {
    statusText = "No external miner detected (waiting for getblocktemplate)";
    lblHashrate_->setStyleSheet("QLabel { color: #868e96; font-style: italic; }");
  }

  lblHashrate_->setText(statusText);

  // Display daemon-verified block submission stats
  QString lastReason = stats["last_rejection_reason"].toString();

  if (submitAttempts > 0 || acceptedBlocks > 0 || rejectedBlocks > 0) {
    QString blocksText = QString("Submitted: %1 | Accepted: %2 | Rejected: %3")
                           .arg(submitAttempts)
                           .arg(acceptedBlocks)
                           .arg(rejectedBlocks);

    // Show last rejection reason if there were rejections
    if (rejectedBlocks > 0 && !lastReason.isEmpty()) {
      blocksText += QString(" (last: %1)").arg(lastReason);
    }

    lblBlocksFound_->setText(blocksText);

    // Color: green if accepted, red if rejections, neutral otherwise
    if (acceptedBlocks > 0 && rejectedBlocks == 0) {
      lblBlocksFound_->setStyleSheet(miningStatStyle("#bec8d0", true));
    } else if (rejectedBlocks > 0) {
      lblBlocksFound_->setStyleSheet(miningStatStyle("#b7c0ca"));
    } else {
      lblBlocksFound_->setStyleSheet(miningStatStyle());
    }
  } else {
    lblBlocksFound_->setText(tr("No block submissions yet"));
    lblBlocksFound_->setStyleSheet(miningStatStyle("#868e96", false, true));
  }

  // Build detailed tooltip with rejection reasons breakdown
  QString tooltip = "External miner stats from daemon protocol events:\n"
                    "• Templates served = getblocktemplate requests\n"
                    "• Active = template requested within 60 seconds\n"
                    "• Submit attempts = submitblock calls to daemon\n"
                    "• Accepted/Rejected = consensus validation result";

  // Add rejection reasons breakdown if available
  QJsonObject rejectionReasons = stats["rejection_reasons"].toObject();
  if (!rejectionReasons.isEmpty()) {
    tooltip += "\n\nRejection breakdown:";
    for (const QString& reason : rejectionReasons.keys()) {
      int count = rejectionReasons[reason].toInt();
      tooltip += QString("\n  • %1: %2").arg(reason).arg(count);
    }
  }

  lblHashrate_->setToolTip(tooltip);
}

// Phase Y: Poll integrated CPU miner status via RPC
void MainWindow::updateMiningStatsRPC() {
  // Call mining.getstatus RPC to get current stats
  rpc_->call("mining.getstatus", QJsonArray());
}

void MainWindow::parseMiningOutput(const QString& line) {
  // CRITICAL: Check if widgets still exist before accessing them
  if (!lblBlocksFound_ || !lblMiningStatus_ || !lblCurrentHash_ || !lblTotalHashes_ || !lblHashrate_) {
    return;
  }
  
  // =========================================================================
  // TRUTHFUL OUTPUT PARSING - GUI displays miner output, does NOT invent data
  // =========================================================================
  // The GUI NEVER decides if a block was accepted. Only the daemon knows.
  // We display miner output verbatim and query daemon for authoritative stats.
  // =========================================================================

  // Block candidate detection (informational only - NOT a confirmed acceptance)
  // The miner may report "block found" but consensus may reject it.
  // DO NOT increment blocks_found counter here - that's daemon authority.
  static const QRegularExpression discovery(
      QStringLiteral(R"(^(?:\[[^\]]{1,48}\]\s*)*[\W_]*(?:block found|new block mined)\b)"),
      QRegularExpression::CaseInsensitiveOption);
  if (discovery.match(normalizeMiningOutputLine(line)).hasMatch()) {
    showMiningCandidate(0);

    // Show visual feedback but make clear this is unconfirmed
    lblMiningStatus_->setText(miningStatusActiveText() + " | Candidate solved - verifying with consensus...");
    lblMiningStatus_->setStyleSheet(miningStatusStyle());

    // After 3 seconds, query daemon for actual chain state
    // The daemon is the ONLY authority on block acceptance
    QTimer::singleShot(3000, this, [this]() {
      rpc_->call("getblockchaininfo", QJsonArray{});
      // Result handled in onRpcResult - will update UI with real chain tip
      lblMiningStatus_->setText(miningStatusActiveText());
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
    });

    // Reload transaction history to check for new coinbase rewards
    QTimer::singleShot(5000, this, &MainWindow::loadTransactionHistory);
  }

  // Hashrate display from miner output (informational - miner-reported, not daemon)
  // NOTE: This is the miner's self-reported hashrate, displayed as-is
  // For authoritative stats, use mining.getstatus RPC (internal miner only)
  QRegularExpression hashRegex(R"((\d+\.?\d*)\s*(MH/s|H/s|KH/s|GH/s))");
  QRegularExpressionMatch match = hashRegex.match(line);
  if (match.hasMatch()) {
    QString hashStr = match.captured(1) + " " + match.captured(2);
    mining_stats_.current_hashrate = parseHashrateToHps(match.captured(1), match.captured(2));
    // Display miner-reported hashrate (clearly labeled as miner output)
    lblCurrentHash_->setText(hashStr);
    lblHashrate_->setText(hashStr);
    lblCurrentHash_->setToolTip(tr("Hashrate reported by external miner (self-reported)"));
    setOverviewLocalHashrate(mining_stats_.current_hashrate,
                             "Local hashrate reported by the active miner process");
  }

  if (activeMinerType_ == "stratum_worker" || (currentMiningMode() == "pool" && miningProcess_)) {
    if (line.contains("Stratum connect failed:") || line.contains("Stratum connection lost:") ||
        line.contains("Stratum authorize failed:")) {
      poolChannelOpen_ = false;
      mining_stats_.current_hashrate = 0;
      setPoolNotice(tr("Pool unavailable. Retrying automatically."));
      updatePoolReadout();
    } else if (line.contains("Authorized as ")) {
      poolChannelOpen_ = true;
      setPoolNotice({});
      updatePoolReadout();
    }
    // V1 worker status lines contain a cumulative count, unlike SV2 batches.
    static const QRegularExpression rejected(R"(\bShares rejected[:=]\s*(\d+))");
    const auto rejectedTotal = rejected.match(line);
    if (rejectedTotal.hasMatch()) mining_stats_.pool_shares_rejected = rejectedTotal.captured(1).toLongLong();
    static const QRegularExpression accepted(R"(\bShares accepted[:=]\s*(\d+))");
    const auto total = accepted.match(line);
    if (total.hasMatch()) {
      mining_stats_.pool_shares_accepted = total.captured(1).toLongLong();
    }
    if (total.hasMatch() || rejectedTotal.hasMatch() || match.hasMatch()) updatePoolReadout();
  }

  // GPU miner session blocks-found (from stats line: "... | Blocks: 5")
  // Authoritative: GPU miner only increments after mining.submit returns accepted
  QRegularExpression blocksRegex(R"(Blocks:\s*(\d+))");
  QRegularExpressionMatch blocksMatch = blocksRegex.match(line);
  if (blocksMatch.hasMatch()) {
    int gpu_blocks = blocksMatch.captured(1).toInt();
    mining_stats_.blocks_found = gpu_blocks;
    if (lblBlocksFound_) {
      lblBlocksFound_->setText(QString::number(gpu_blocks));
    }
  }

  QRegularExpression totalHashesRegex(R"(Total:\s*(\d+)\s*MH)");
  QRegularExpressionMatch totalMatch = totalHashesRegex.match(line);
  if (totalMatch.hasMatch()) {
    bool ok = false;
    const qint64 totalMegaHashes = totalMatch.captured(1).toLongLong(&ok);
    if (ok) {
      mining_stats_.total_hashes = totalMegaHashes * 1000000LL;
      lblTotalHashes_->setText(QString("%1 hashes").arg(QLocale().toString(mining_stats_.total_hashes)));
    }
  }

  QRegularExpression gpuDeviceCountRegex(R"(\[GPU\]\s+Found\s+(\d+)\s+device)");
  QRegularExpressionMatch gpuDeviceCountMatch = gpuDeviceCountRegex.match(line);
  if (gpuDeviceCountMatch.hasMatch()) {
    overviewGpuTelemetrySeen_ = true;
    overviewGpuDeviceCount_ = gpuDeviceCountMatch.captured(1).toInt();
    updateOverviewHardwareTelemetry();
  }

  QRegularExpression gpuBackendRegex(R"(\[GPU\]\s+Selected backend:\s+([A-Za-z0-9_+-]+))");
  QRegularExpressionMatch gpuBackendMatch = gpuBackendRegex.match(line);
  if (gpuBackendMatch.hasMatch()) {
    overviewGpuTelemetrySeen_ = true;
    overviewGpuBackend_ = gpuBackendMatch.captured(1).trimmed();
    updateOverviewHardwareTelemetry();
  }

  QRegularExpression gpuReadyRegex(R"(\[GPU\]\s+Ready to mine on\s+(.+)\s+\(([^)]+)\))");
  QRegularExpressionMatch gpuReadyMatch = gpuReadyRegex.match(line);
  if (gpuReadyMatch.hasMatch()) {
    overviewGpuTelemetrySeen_ = true;
    overviewGpuDevice_ = gpuReadyMatch.captured(1).trimmed();
    overviewGpuBackend_ = gpuReadyMatch.captured(2).trimmed();
    updateOverviewHardwareTelemetry();
  }

  QRegularExpression gpuSummaryRegex(R"(GPU READY:\s+(.+)\s+\(([^)]+)\))");
  QRegularExpressionMatch gpuSummaryMatch = gpuSummaryRegex.match(line);
  if (gpuSummaryMatch.hasMatch()) {
    overviewGpuTelemetrySeen_ = true;
    overviewGpuDevice_ = gpuSummaryMatch.captured(1).trimmed();
    overviewGpuBackend_ = gpuSummaryMatch.captured(2).trimmed();
    updateOverviewHardwareTelemetry();
  }
}

void MainWindow::onOrchardBalanceChanged(bool known, quint64 confirmedUna, bool current, quint64 height) {
  if (known) cachedOrchard_ = OrchardDisplay::KnownBalance{confirmedUna, height, true, current};
  else cachedOrchard_.reset();
  updateWalletBalanceDisplay();
}

void MainWindow::loadTransactionHistory() {
  QString txType = "all";
  if (cmbTxTypeFilter_) {
    txType = cmbTxTypeFilter_->currentData().toString();
    if (txType.isEmpty()) {
      txType = "all";
    }
  }

  if (txType == "private" || txType == "confsend" || txType == "confreceive" || txType == "contract") {
    txType = "all";
  }

  QJsonObject params{
    {"count", historyCount_},
    {"offset", 0},
    {"type", txType}
  };

  if (lblTransactionFooter_) {  // what was asked for, for the footer and for tests
    lblTransactionFooter_->setProperty("askedCount", historyCount_);
    lblTransactionFooter_->setProperty("askedType", txType);
  }
  qDebug() << "Loading transaction history with type filter:" << txType;
  rpc_->callNamed("wallet.listtransactions", params);
}

void MainWindow::updateTransactionTable(const QJsonArray& transactions) {
  tblTransactions_->setSortingEnabled(false); // Disable while updating
  tblTransactions_->setRowCount(0); // Clear existing rows
  
  qDebug() << "Updating transaction table with" << transactions.size() << "transactions";
  const QString activeFilter = cmbTxTypeFilter_ ? cmbTxTypeFilter_->currentData().toString() : QStringLiteral("all");
  if (lblTransactionFooter_) {
    const int received = static_cast<int>(transactions.size());
    const bool more = received >= historyCount_ && historyCount_ < 5000;
    lblTransactionFooter_->setText(OrchardDisplay::historyFooter(
        received, more ? received : received + 1,
        cmbTxTypeFilter_ ? cmbTxTypeFilter_->currentText().section(" (", 0, 0) : QStringLiteral("All")));
    if (btnShowOlderTxs_) btnShowOlderTxs_->setVisible(more);
  }
  
  for (const QJsonValue& txVal : transactions) {
    if (!txVal.isObject()) continue;
    
    QJsonObject tx = txVal.toObject();
    
    const auto payment = dinero::qt::describePayment(tx);
    if ((activeFilter == "sent" || activeFilter == "received" ||
         activeFilter == "mined" || activeFilter == "contract") && payment.kind != activeFilter) {
      continue;
    }
    const QString txid = tx["txid"].toString();
    const double amount = tx["amount"].toDouble(0.0);
    const qint64 timestamp = tx["time"].toVariant().toLongLong();
    const QString address = tx["address"].toString("-");
    const QDateTime dateTime = QDateTime::fromSecsSinceEpoch(timestamp);
    const QString date = dateTime.toString("yyyy-MM-dd");
    const QString time = dateTime.toString("HH:mm:ss");

    // Add row
    int row = tblTransactions_->rowCount();
    tblTransactions_->insertRow(row);
    
    // Date
    auto *dateItem = new QTableWidgetItem(date);
    dateItem->setData(Qt::UserRole, timestamp); // Store timestamp for sorting
    tblTransactions_->setItem(row, 0, dateItem);
    
    // Time
    tblTransactions_->setItem(row, 1, new QTableWidgetItem(time));
    
    // Type
    auto *typeItem = new QTableWidgetItem(payment.type);
    tblTransactions_->setItem(row, 2, typeItem);
    
    // Amount
    auto *amountItem = new QTableWidgetItem(payment.amount);
    amountItem->setData(Qt::UserRole, amount); // Store number for sorting
    amountItem->setForeground(QBrush(QColor(payment.color)));
    QFont amountFont("monospace");
    amountFont.setBold(true);
    amountItem->setFont(amountFont);
    tblTransactions_->setItem(row, 3, amountItem);
    
    // Address
    tblTransactions_->setItem(row, 4, new QTableWidgetItem(address));
    
    // Confirmations
    tblTransactions_->setItem(row, 5, new QTableWidgetItem(payment.status()));
    
    // TxID
    auto *txidItem = new QTableWidgetItem(txid.left(16) + "...");
    txidItem->setToolTip(txid); // Full TxID in tooltip
    txidItem->setData(Qt::UserRole, txid); // Store full txid
    tblTransactions_->setItem(row, 6, txidItem);
  }
  
  // Sort by date (newest first)
  tblTransactions_->sortByColumn(0, Qt::DescendingOrder);
  tblTransactions_->setSortingEnabled(true);
  
  qDebug() << "Transaction table updated with" << tblTransactions_->rowCount() << "rows";
}

bool MainWindow::isUtxoTabActive() const {
  return mainTabs_ && utxoTabWidget_ && mainTabs_->currentWidget() == utxoTabWidget_;
}

void MainWindow::requestUtxoRefresh(bool explicitRefresh) {
  if (!rpc_ || utxoRequestPending_ ||
      !dinero::qt::shouldPollUtxos(isUtxoTabActive(), explicitRefresh)) {
    return;
  }
  utxoRequestPending_ = true;
  rpc_->call("wallet.listunspent", QJsonArray());
}

void MainWindow::renderUtxoPage() {
  if (!tblUTXOs_ || !isUtxoTabActive()) return;
  updateUTXOTable(cachedUtxos_);
}

void MainWindow::updateUTXOTable(const QJsonArray& utxos) {
  if (!tblUTXOs_ || !isUtxoTabActive()) {
    return;
  }

  const auto page = dinero::qt::paginateUtxos(utxos, currentUtxoPage_);
  currentUtxoPage_ = page.page_index;
  auto* tblUTXOs = tblUTXOs_;
  if (!tblUTXOs) {
    qWarning() << "tblUTXOs not found!";
    return;
  }
  
  tblUTXOs->setSortingEnabled(false); // Disable while updating
  tblUTXOs->setRowCount(0); // Clear existing rows
  
  qDebug() << "Updating UTXO page" << page.page_index + 1 << "of"
           << page.page_count << "from" << page.total_rows << "UTXOs";
  
  double totalAmount = 0.0;
  
  for (const QJsonValue& utxoVal : page.rows) {
    if (!utxoVal.isObject()) continue;
    
    QJsonObject utxo = utxoVal.toObject();
    
    // Extract UTXO data
    QString txid = utxo["txid"].toString();
    int vout = utxo["vout"].toInt(0);
    double amount = utxo["amount"].toDouble(0.0);
    int confirmations = utxo["confirmations"].toInt(0);
    QString address = utxo["address"].toString("-");
    bool spendable = utxo["spendable"].toBool(true);
    bool isCoinbase = utxo["is_coinbase"].toBool(false);
    bool isMature = utxo["is_mature"].toBool(true);
    int maturityRemaining = utxo["maturity_remaining"].toInt(0);
    
    totalAmount += amount;
    
    // Add row
    int row = tblUTXOs->rowCount();
    tblUTXOs->insertRow(row);
    
    // TxID (shortened with tooltip)
    auto *txidItem = new QTableWidgetItem(txid.left(16) + "...");
    txidItem->setToolTip(txid); // Full TxID in tooltip
    txidItem->setData(Qt::UserRole, txid);
    tblUTXOs->setItem(row, 0, txidItem);
    
    // Vout
    auto *voutItem = new QTableWidgetItem(QString::number(vout));
    voutItem->setData(Qt::UserRole, vout);
    tblUTXOs->setItem(row, 1, voutItem);
    
    // Amount
    auto *amountItem = new QTableWidgetItem(QString::number(amount, 'f', 8) + " DIN");
    amountItem->setData(Qt::UserRole, amount);
    amountItem->setForeground(QBrush(QColor("#51cf66"))); // Green
    QFont amountFont("monospace");
    amountFont.setBold(true);
    amountItem->setFont(amountFont);
    tblUTXOs->setItem(row, 2, amountItem);
    
    // Confirmations
    const int needed = isCoinbase ? PaymentFinality::kRewardConfirmations
                                  : PaymentFinality::confirmationsNeededForListed(amount);
    const QString confirmStatus = confirmations == 0 ? tr("Pending")
        : confirmations < needed ? tr("%1 of %2").arg(confirmations).arg(needed)
                                 : QString("✓ %1").arg(confirmations);
    tblUTXOs->setItem(row, 3, new QTableWidgetItem(confirmStatus));

    // Maturity (column 4) - show progress bar for coinbase UTXOs
    QString maturityStatus;
    if (!isCoinbase) {
      // Regular transaction - always mature
      maturityStatus = "-";
    } else if (isMature) {
      // Coinbase with >= 100 confirmations
      maturityStatus = "Mature";
    } else {
      // Coinbase with < 100 confirmations - show progress
      int progress = confirmations;
      int required = 100;
      double percent = (progress * 100.0) / required;

      // Create visual progress bar using blocks
      int barLength = 10;
      int filled = (progress * barLength) / required;
      QString progressBar;
      for (int i = 0; i < barLength; i++) {
        progressBar += (i < filled) ? "█" : "░";
      }

      maturityStatus = QString("%1/%2 [%3] %4%")
        .arg(progress)
        .arg(required)
        .arg(progressBar)
        .arg(static_cast<int>(percent));
    }

    auto *maturityItem = new QTableWidgetItem(maturityStatus);
    if (isCoinbase && !isMature) {
      maturityItem->setForeground(QBrush(QColor("#fab005"))); // Orange for immature
      maturityItem->setToolTip(QString("Coinbase requires 100 confirmations. %1 blocks remaining (%2)")
        .arg(maturityRemaining)
        .arg(chainTiming_.approxDuration(maturityRemaining)));
    } else if (isCoinbase && isMature) {
      maturityItem->setForeground(QBrush(QColor("#51cf66"))); // Green for mature
      maturityItem->setToolTip(tr("Coinbase output is fully mature and spendable"));
    } else {
      maturityItem->setToolTip(tr("Regular transaction (not coinbase)"));
    }
    tblUTXOs->setItem(row, 4, maturityItem);

    // Address (column 5)
    auto *addrItem = new QTableWidgetItem(address.left(20) + "...");
    addrItem->setToolTip(address);
    tblUTXOs->setItem(row, 5, addrItem);

    // Spendable (column 6)
    QString spendableIcon = spendable ? "Yes" : "No";
    auto *spendableItem = new QTableWidgetItem(spendableIcon);
    spendableItem->setForeground(QBrush(spendable ? QColor("#51cf66") : QColor("#868e96")));
    tblUTXOs->setItem(row, 6, spendableItem);
  }
  
  // Sort by amount (largest first)
  tblUTXOs->sortByColumn(2, Qt::DescendingOrder);
  tblUTXOs->setSortingEnabled(true); // Re-enable sorting
  
  // If no UTXOs, show helpful message
  if (page.total_rows == 0) {
    tblUTXOs->setRowCount(1);
    auto *item = new QTableWidgetItem(
        "No mature UTXOs yet. Mined rewards appear here after 100 confirmations.");
    item->setForeground(QBrush(QColor("#868e96")));
    item->setTextAlignment(Qt::AlignCenter);
    tblUTXOs->setItem(0, 0, item);
    tblUTXOs->setSpan(0, 0, 1, 7);  // Updated for 7 columns
  } else {
    qDebug() << "Total UTXO amount:" << QString::number(totalAmount, 'f', 8) << "DIN";
  }

  // Track UTXO count and update Consolidate button visibility
  cachedUtxoCount_ = page.total_rows;
  if (lblUtxoPage_) {
    const int first = page.total_rows == 0 ? 0 : page.first_row + 1;
    const int last = page.first_row + page.rows.size();
    lblUtxoPage_->setText(QString("Showing %1–%2 of %3 · Page %4 of %5")
      .arg(first).arg(last).arg(page.total_rows)
      .arg(page.page_index + 1).arg(page.page_count));
  }
  if (btnPrevUtxoPage_) btnPrevUtxoPage_->setEnabled(page.page_index > 0);
  if (btnNextUtxoPage_) btnNextUtxoPage_->setEnabled(page.page_index + 1 < page.page_count);
  if (btnConsolidate_) {
    if (cachedUtxoCount_ > 50) {
      btnConsolidate_->setText(QString("Consolidate (%1 UTXOs)").arg(cachedUtxoCount_));
      btnConsolidate_->setVisible(true);
      btnConsolidate_->setEnabled(
        walletSendReady_ && !walletTransparentV3SendReady_ &&
        dinero::qt::shouldEnableConsolidation(cachedUtxoCount_, consolidationInFlight_));
    } else {
      btnConsolidate_->setVisible(false);
    }
  }
}

// ═══════════════════════════════════════════════════════════════════
// Phase 4: Contracts Management Tab
// ═══════════════════════════════════════════════════════════════════

void MainWindow::refreshContractsList() {
  if (privateCovenantWidget_) privateCovenantWidget_->refresh();
  pendingContractsRefresh_ = true;
  rpc_->callNamed("wallet.covenant.list", QJsonObject{});
}

void MainWindow::updateContractsTable(const QJsonValue& txList) {
  if (!tblContracts_) return;
  tblContracts_->setRowCount(0);

  // Production covenant inventory is descriptor-backed. Transaction-history
  // heuristics cannot prove ownership, recovery, or spending conditions.
  if (txList.isObject() && txList.toObject().contains("descriptors")) {
    const QJsonArray descriptors = txList.toObject().value("descriptors").toArray();
    for (const auto& value : descriptors) {
      const QJsonObject descriptor = value.toObject();
      const int row = tblContracts_->rowCount();
      tblContracts_->insertRow(row);
      const QString profile = descriptor.value("profile").toString("unknown");
      const QString label = descriptor.value("label").toString();
      tblContracts_->setItem(row, 0, new QTableWidgetItem(
        label.isEmpty() ? profile.toUpper() : label));
      tblContracts_->setItem(row, 1, new QTableWidgetItem(tr("Public / Taproot")));
      tblContracts_->setItem(row, 2, new QTableWidgetItem(tr("descriptor tracked")));
      const qint64 created = descriptor.value("created_at").toVariant().toLongLong();
      tblContracts_->setItem(row, 3, new QTableWidgetItem(
        created > 0 ? QDateTime::fromSecsSinceEpoch(created).toString(Qt::ISODate) : tr("Unknown")));
      auto *status = new QTableWidgetItem(tr("Tracked"));
      status->setData(Qt::UserRole, QStringLiteral("Tracked"));
      status->setToolTip(tr("Recovery descriptor and watch script are persisted in the active wallet."));
      status->setForeground(QColor("#2ecc71"));
      tblContracts_->setItem(row, 4, status);
      auto *inspect = new QPushButton(tr("Inspect"));
      inspect->setStyleSheet(chromeButtonStyle());
      const QString recovery = descriptor.value("recovery_descriptor").toString();
      connect(inspect, &QPushButton::clicked, this, [this, recovery]() {
        rpc_->callNamed("wallet.covenant.inspect", QJsonObject{{"descriptor", recovery}});
      });
      tblContracts_->setCellWidget(row, 5, inspect);
    }
    if (lblContractsSummary_) {
      lblContractsSummary_->setText(tr("%1 descriptor-backed contract(s). Spending is offered only when a confirmed matching covenant UTXO is discovered.")
        .arg(descriptors.size()));
    }
    updateContractsEmptyState();
    return;
  }

  int contractCount = 0;
  double totalLocked = 0.0;

  QJsonArray txs = txList.toArray();
  for (const auto& txVal : txs) {
    QJsonObject tx = txVal.toObject();

    // Detect contract transactions by version, covenant fields, or classification
    int version = tx.value("tx_version").toInt(0);
    bool hasCovenant = tx.contains("covenant_script") || tx.contains("covenant");
    QString classification = tx.value("classification").toString();
    bool isContract = (version == 4) || hasCovenant ||
                     classification.contains("covenant") || classification.contains("contract");

    if (!isContract) continue;

    contractCount++;
    int row = tblContracts_->rowCount();
    tblContracts_->insertRow(row);

    // Type column
    QString type = tr("Simple Lock");
    if (tx.contains("covenant_type")) type = tx.value("covenant_type").toString();
    tblContracts_->setItem(row, 0, new QTableWidgetItem(type));

    // Visibility column
    QString visibility = tr("Private");
    if (version == 4) visibility = tr("Private");
    else if (version == 3) visibility = tr("Confidential");
    else visibility = tr("Public");
    tblContracts_->setItem(row, 1, new QTableWidgetItem(visibility));

    // Amount column
    double amount = tx.value("amount").toDouble(0);
    QString amountStr;
    if (version >= 3) {
      amountStr = tr("confidential");
    } else {
      amountStr = QString::number(qAbs(amount), 'f', 8) + " DIN";
    }
    auto *amountItem = new QTableWidgetItem(amountStr);
    QFont amountFont("monospace");
    amountFont.setBold(true);
    amountItem->setFont(amountFont);
    tblContracts_->setItem(row, 2, amountItem);

    // Created column (block height or time)
    int height = tx.value("blockheight").toInt(tx.value("height").toInt(0));
    int confirmations = tx.value("confirmations").toInt(0);
    QString created;
    if (height > 0) {
      created = tr("Block %1").arg(height);
    } else {
      created = tr("Unconfirmed");
    }
    tblContracts_->setItem(row, 3, new QTableWidgetItem(created));

    // Status column
    const int confirmationsNeeded = version >= 3 || !tx.value("amount").isDouble()
        ? PaymentFinality::kMostConfirmations : PaymentFinality::confirmationsNeededForListed(amount);
    QString status, displayStatus;
    if (confirmations == 0) {
      status = "Pending";
      displayStatus = tr("Pending");
    } else if (confirmations < confirmationsNeeded) {
      status = "Confirming";
      displayStatus = tr("Confirming (%1/%2)").arg(confirmations).arg(confirmationsNeeded);
    } else {
      bool spent = tx.value("spent").toBool(false);
      if (spent) {
        status = "Spent";
        displayStatus = tr("Spent");
      } else {
        status = "Active";
        displayStatus = tr("Active");
      }
    }
    auto *statusItem = new QTableWidgetItem(displayStatus);
    statusItem->setData(Qt::UserRole, status);
    if (status == "Active") statusItem->setForeground(QColor("#2ecc71"));
    else if (status == "Spent") statusItem->setForeground(QColor("#888"));
    else if (status == "Pending") statusItem->setForeground(QColor("#f39c12"));
    tblContracts_->setItem(row, 4, statusItem);

    // Actions column — Withdraw button for active contracts
    if (status == "Active") {
      auto *btnWithdraw = new QPushButton(tr("Withdraw"));
      btnWithdraw->setStyleSheet(chromeButtonStyle());
      btnWithdraw->setToolTip(tr("Spend from this contract (requires satisfying the covenant conditions)"));
      QString txid = tx.value("txid").toString();
      int txVersion = version;
      double contractAmount = qAbs(amount);
      int contractVout = tx.value("vout").toInt(0);
      connect(btnWithdraw, &QPushButton::clicked, this, [this, txid, contractAmount, contractVout]() {
        // v7: only transparent CTV vaults; private (ring-covenant) vaults are removed.
        bool ok = false;
        QString dest = QInputDialog::getText(this, tr("Spend Contract"),
          tr("Contract: %1 vout:%2\nAmount: %3 DIN\n\nEnter destination address:")
            .arg(txid.left(16) + "...").arg(contractVout).arg(contractAmount, 0, 'f', 8),
          QLineEdit::Normal, QString(), &ok);
        if (!ok || dest.trimmed().isEmpty()) return;

        QMessageBox confirmBox(this);
        confirmBox.setWindowTitle(tr("Confirm Contract Spend"));
        confirmBox.setText(tr(
          "<b>Spend Contract</b><br><br>"
          "<b>Contract UTXO:</b> %1:%2<br>"
          "<b>Amount:</b> %3 DIN<br>"
          "<b>Destination:</b> %4<br><br>"
          "The full contract balance (minus network fee) will be sent to the destination.")
          .arg(txid.left(24) + "...").arg(contractVout)
          .arg(contractAmount, 0, 'f', 8).arg(dest.left(32) + "..."));
        confirmBox.setIcon(QMessageBox::Question);
        auto *confirmBtn = confirmBox.addButton(tr("Withdraw"), QMessageBox::AcceptRole);
        confirmBox.addButton(tr("Cancel"), QMessageBox::RejectRole);
        confirmBox.setDefaultButton(confirmBtn);
        confirmBox.exec();
        if (confirmBox.clickedButton() != confirmBtn) return;

        QMessageBox::warning(this, tr("Legacy Contract Record"),
          tr("This transaction-history record has no recovery descriptor. "
          "The wallet will not guess its spending conditions. Import the "
          "original descriptor before attempting a spend."));
      });
      tblContracts_->setCellWidget(row, 5, btnWithdraw);

      if (amount != 0) totalLocked += qAbs(amount);
    } else {
      tblContracts_->setItem(row, 5, new QTableWidgetItem(QString::fromUtf8("\xe2\x80\x94")));
    }
  }

  // Update summary
  QString summary;
  if (contractCount == 0) {
    summary = tr("No active contracts found. Open Covenants to create one.");
  } else {
    summary = tr("Contracts found: %1.").arg(contractCount);
    if (totalLocked > 0) {
      summary += " " + tr("Total visible value: %1 DIN.").arg(QString::number(totalLocked, 'f', 8));
    }
    summary += " " + tr("Contract locks are transparent on-chain.");
  }
  if (lblContractsSummary_) lblContractsSummary_->setText(summary);
  updateContractsEmptyState();
}

void MainWindow::updateContractsEmptyState() {
  if (!tblContracts_ || !lblContractsEmpty_) return;
  const bool any = tblContracts_->rowCount() > 0;
  tblContracts_->setVisible(any);
  lblContractsEmpty_->setVisible(!any);
}

void MainWindow::onStartMining() {
  const QString mode = currentMiningMode();

  // Local solo miners need the daemon RPC connection. Remote pool miners do
  // not, and should keep working through daemon reconnects or wallet changes.
  if (miningModeNeedsDaemon(mode) && (!connectionMgr_ || !connectionMgr_->isConnected())) {
    QMessageBox::warning(this, tr("Daemon Not Connected"),
      tr("Cannot start mining - daemon is not connected!\n\n"
      "Please start the daemon first:\n"
      "1. Click 'Start Daemon' button\n"
      "2. Wait for connection to establish\n"
      "3. Then try starting the miner again."));
    return;
  }

  QString addr = edtMiningAddress_->text().trimmed();
  if (addr.isEmpty()) {
    QMessageBox::warning(this, tr("No Mining Address"),
      tr("Please set a mining address first!\n\n"
      "Steps to set up mining:\n"
      "1. Go to the Receive tab\n"
      "2. Unlock your wallet (if encrypted)\n"
      "3. Click 'New Taproot Address' to generate a Taproot address\n"
      "4. Return here and click 'Use Wallet'\n\n"
      "Mining rewards will be sent to your wallet's Taproot address."));
    return;
  }

  // v7 coinbase policy: Taproot (din1p...) or P2MR (din1r...) only.
  const bool isTaproot = addr.startsWith("din1p") ||
                         addr.startsWith("tdin1p") ||
                         addr.startsWith("rdin1p");
  const bool isP2mr    = addr.startsWith("din1r") ||
                         addr.startsWith("tdin1r") ||
                         addr.startsWith("rdin1r");

  if (!isTaproot && !isP2mr) {
    QString currentType = "unknown";
    if (addr.startsWith("din1q") || addr.startsWith("tdin1q") || addr.startsWith("rdin1q")) {
      currentType = "P2WPKH (SegWit v0)";
    } else if (addr.startsWith("D") || addr.startsWith("T") || addr.startsWith("R")) {
      currentType = "P2PKH (Legacy)";
    }

    QMessageBox::warning(this, tr("Address Not Eligible for Mining"),
      QString("<h3>Mining Requires a Taproot or P2MR Address</h3>"
      "<p>v7 accepts Taproot (din1p...) or P2MR (din1r...) coinbase outputs.</p>"
      "<p><b>Your address:</b> %1</p>"
      "<p><b>Type detected:</b> %2</p>"
      "<p><b>Required format:</b> din1p... (Taproot) or din1r... (P2MR)</p>"
      "<hr>"
      "<p><b>How to get one:</b></p>"
      "<ol>"
      "<li>Go to Receive tab → pick Taproot or Quantum-Safe (P2MR) in the type combo</li>"
      "<li>Click 'New Address' to derive one</li>"
      "<li>Return here and click 'Use Wallet'</li>"
      "</ol>").arg(addr).arg(currentType));
    return;
  }

  // Route to appropriate miner based on mining mode and engine selection.
  if (mode == "pool") {
    startExternalMiner();
    return;
  }
  if (mode == "sv2_pool") {
    startSv2Miner();
    return;
  }

  QString minerType = cmbMinerType_ ? cmbMinerType_->currentData().toString() : "internal";
  if (minerType == "internal") {
    startInternalMiner(false);
  } else if (minerType == "internal_gpu") {
    startInternalMiner(true);
  } else if (minerType == "gpu") {
    startGPUMiner();
  } else {
    startExternalMiner();
  }
}

void MainWindow::startInternalMiner(bool useGpu) {
  QString addr = edtMiningAddress_->text().trimmed();

  // Get thread count from UI
  bool ok;
  int threads = edtMiningThreads_->text().toInt(&ok);
  if (!ok || threads < 1 || threads > 256) {
    threads = kDefaultMiningThreads;  // invalid entry: fall back to the default
    edtMiningThreads_->setText(QString::number(kDefaultMiningThreads));
  }

  // Build cookie path from datadir
  QString dataDirForMiner = rpc_->datadir();
  QString cookiePath;
  QDir dir(dataDirForMiner);
  if (dir.exists(".cookie")) {
    cookiePath = dir.filePath(".cookie");
  }

  if (txtMiningOutput_) {
    const QString identity = MinerController::versionLabel();
    const QString engine = useGpu ? QString("Embedded GPU solo miner · %1").arg(identity)
                                  : QString("Embedded CPU solo miner · %1 · %2 threads").arg(identity).arg(threads);
    const QString auth = cookiePath.isEmpty() ? QStringLiteral("cookie auth unavailable")
                                              : QStringLiteral("cookie auth active");
    miningSessionHeader_ = QString("%1 · payout %2 · %3 · Starting…")
                             .arg(engine, addr, auth);
    txtMiningOutput_->setPlainText(miningSessionHeader_);
  }

  mining_stats_.blocks_found = 0;
  mining_stats_.mining_started = QDateTime::currentMSecsSinceEpoch();
  mining_stats_.current_hashrate = 0.0;
  mining_stats_.total_hashes = 0;
  mining_stats_.hashrate_samples.clear();
  if (lblBlocksFound_) lblBlocksFound_->setText("0");
  if (lblCurrentHash_) lblCurrentHash_->setText(tr("0.00 MH/s"));
  updateMiningRuntimeLabel();

  // Use MinerController (in-process mining via dinero-solo-miner library)
  // MinerController::runningChanged signal handles UI state updates
  minerCtrl_->start("http://127.0.0.1:20998", cookiePath, addr, threads, useGpu);

  // A requested GPU is not proof that a GPU started. Read the selected backend
  // only after start(), and preserve any startup diagnostics below the header.
  const QString backend = minerCtrl_->activeBackend();
  miningSessionHeader_ = QString("Embedded solo miner · %1 · payout %2 · %3%4")
      .arg(MinerController::versionLabel(), addr,
           miningSessionStatus(minerCtrl_->running(), backend, useGpu),
           backend == "cpu" ? QString(" · %1 threads").arg(threads) : QString());
  if (txtMiningOutput_) replaceMiningOutputFirstLine(txtMiningOutput_, miningSessionHeader_);

  activeMinerType_ = !minerCtrl_->running() ? "none" : backend == "cpu" ? "internal" : "internal_gpu";
  setMiningModeControlsLocked(minerCtrl_->running());
  updateOverviewHardwareTelemetry();
}

void MainWindow::startGPUMiner() {
  QString addr = edtMiningAddress_->text().trimmed();

  if (miningProcess_ && miningProcess_->state() == QProcess::Running) {
    QMessageBox::information(this, tr("Already Mining"), tr("GPU mining is already running!"));
    return;
  }

  // Search for the platform GPU miner binary.
  QString gpuMinerPath;
  {
    QString appDir = QCoreApplication::applicationDirPath();
    QStringList candidates;
    auto addCandidate = [&candidates](const QString& path) {
      if (path.isEmpty()) return;
      const QString abs = QFileInfo(path).absoluteFilePath();
      if (QFile::exists(abs) && !candidates.contains(abs)) {
        candidates << abs;
      }
    };

    addCandidate(qEnvironmentVariable("DINERO_GPU_MINER_PATH"));
#if defined(Q_OS_MAC)
    addCandidate(QDir(appDir).absoluteFilePath("dinero-gpu-miner"));
    addCandidate(QDir(appDir).absoluteFilePath("../Resources/dinero-gpu-miner"));
    addCandidate(QDir(appDir).absoluteFilePath("../../../dinero-gpu-miner"));
    addCandidate(QDir(appDir).absoluteFilePath("../../../bin/dinero-gpu-miner"));
    addCandidate(QDir(appDir).absoluteFilePath("../../../../build/dinero-gpu-miner"));
    addCandidate(QStandardPaths::findExecutable("dinero-gpu-miner"));
#elif defined(Q_OS_WIN)
    addCandidate(qEnvironmentVariable("DINERO_CUDA_MINER_PATH"));
    addCandidate(QDir(appDir).absoluteFilePath("dinero-miner.exe"));
    addCandidate(QStandardPaths::findExecutable("dinero-miner.exe"));
    addCandidate(QDir(appDir).absoluteFilePath("dinero-gpu-miner.exe"));
    addCandidate(QStandardPaths::findExecutable("dinero-gpu-miner.exe"));
#else
    addCandidate(QDir(appDir).absoluteFilePath("dinero-gpu-miner"));
    addCandidate(QStandardPaths::findExecutable("dinero-gpu-miner"));
#endif
    if (!candidates.isEmpty()) gpuMinerPath = candidates.first();
  }

  if (gpuMinerPath.isEmpty()) {
    QMessageBox::critical(this, tr("GPU Miner Not Found"),
#if defined(Q_OS_WIN)
      "Could not find CUDA-capable dinero-miner.exe.\n\n"
      "Build it with:\n"
      "  cmake -B build-msvc-cuda -DMINER_ENABLE_CUDA=ON\n"
      "  cmake --build build-msvc-cuda --config Release --target dinero-miner");
#else
      "Could not find dinero-gpu-miner binary.\n\n"
      "Download it from the Dinero releases page or build with:\n"
      "  cmake --build build --target dinero-gpu-miner");
#endif
    return;
  }

  // Reset mining stats
  mining_stats_.blocks_found = 0;
  mining_stats_.mining_started = QDateTime::currentMSecsSinceEpoch();
  mining_stats_.current_hashrate = 0.0;
  mining_stats_.total_hashes = 0;
  mining_stats_.hashrate_samples.clear();

  // Update UI
  lblBlocksFound_->setText("0");
  updateMiningRuntimeLabel();
  lblCurrentHash_->setText(tr("0.00 MH/s"));
  lblTotalHashes_->setText(tr("0 hashes"));
  lblHashrate_->setText(tr("GPU Initializing..."));

  // Create process if needed (reuses same miningProcess_ as external miner)
  if (!miningProcess_) {
    miningProcess_ = new QProcess(this);
    miningProcess_->setProcessChannelMode(QProcess::MergedChannels);

    connect(miningProcess_, &QProcess::readyReadStandardOutput, this, [this]() {
      if (!miningProcess_ || !txtMiningOutput_ || !lblHashrate_) return;

      QString output = QString::fromUtf8(miningProcess_->readAllStandardOutput());
      QStringList lines = output.split('\n', Qt::SkipEmptyParts);
      for (const QString& line : lines) {
        parseMiningOutput(line);
        if (txtMiningOutput_) appendMiningOutputLine(txtMiningOutput_, line);
      }
      if (txtMiningOutput_) {
        QTextCursor cursor = txtMiningOutput_->textCursor();
        cursor.movePosition(QTextCursor::End);
        txtMiningOutput_->setTextCursor(cursor);
      }

      // Parse hashrate
      if (lblHashrate_) {
        QRegularExpression hashRateRegex(R"((\d+\.?\d*)\s*(K?M?G?)H/s)");
        QRegularExpressionMatch match = hashRateRegex.match(output);
        if (match.hasMatch()) {
          lblHashrate_->setText(QString("%1 %2H/s (GPU)").arg(match.captured(1)).arg(match.captured(2)));
        }
      }
      if (output.contains("BLOCK ACCEPTED") || output.contains("BLOCK FOUND")) {
        // The parsed miner stats line supplies the accepted count.
        QTimer::singleShot(1000, this, [this]() { requestWalletBalance(); });
      }
    });

    connect(miningProcess_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int, QProcess::ExitStatus) {
      if (!lblMiningStatus_ || !btnStartMining_ || !txtMiningOutput_) return;
      isMining_ = false;
      activeMinerType_ = "none";
      setMiningModeControlsLocked(false);
      setMiningOutputCinematicEnabled(false);
      btnStartMining_->setText(tr("Start Mining"));
      btnStartMining_->setStyleSheet(miningButtonStyle());
      btnStartMining_->setToolTip(tr("Click to start mining"));
      lblMiningStatus_->setText(miningStatusInactiveText());
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
      txtMiningOutput_->append("\n=== GPU Mining stopped ===\n");
      resetOverviewMiningTelemetry();
    });
  }

  // Build arguments
  QString dataDirForMiner = rpc_->datadir();
  QString cookiePath = QDir(dataDirForMiner).filePath(".cookie");

  QStringList args;
#if defined(Q_OS_WIN)
  QString stratumEndpoint = explicitStratumEndpoint();
  if (edtStratumEndpoint_) {
    const QString uiEndpoint = edtStratumEndpoint_->text().trimmed();
    if (!uiEndpoint.isEmpty()) {
      stratumEndpoint = uiEndpoint;
      QSettings().setValue("mining/stratum_endpoint", stratumEndpoint);
    }
  }

  if (stratumEndpoint.isEmpty()) {
    QMessageBox::warning(this, tr("Pool Endpoint Required"),
      tr("CUDA GPU mining on Windows uses the Stratum miner.\n\n"
      "Set the Pool Endpoint in the Mining tab, for example:\n"
      "127.0.0.1:3333"));
    return;
  }

  const QString threadCount = edtMiningThreads_->text().trimmed().isEmpty() ? "2" : edtMiningThreads_->text().trimmed();
  QString stratumUser;
  args = buildStratumMinerArgs(addr, stratumEndpoint, threadCount, &stratumUser);
  args.prepend("--gpu");
#else
  args << "--backend" << "metal"
       << "--address" << addr
       << "--cookie" << cookiePath;
#endif

  // Clear and launch
  txtMiningOutput_->clear();
  txtMiningOutput_->setProperty(kMiningBlockCardProperty, QVariant());
#if defined(Q_OS_WIN)
  txtMiningOutput_->append(QString("=== Starting GPU miner (CUDA) ==="));
#else
  txtMiningOutput_->append(QString("=== Starting GPU miner (Metal) ==="));
#endif
  appendBinaryIdentityToMiningLog(txtMiningOutput_, "GPU Miner", gpuMinerPath);
  txtMiningOutput_->append(QString("Address: %1").arg(addr));
#if defined(Q_OS_WIN)
  txtMiningOutput_->append(QString("Pool: %1").arg(stratumEndpoint));
  txtMiningOutput_->append(QString("Worker: %1\n").arg(stratumUser));
#else
  txtMiningOutput_->append(QString("Cookie: %1\n").arg(cookiePath));
#endif

  miningProcess_->start(gpuMinerPath, args);
  if (!miningProcess_->waitForStarted(5000)) {
    QMessageBox::critical(this, tr("GPU Miner Failed"),
      QString("Failed to start GPU miner:\n%1").arg(miningProcess_->errorString()));
    return;
  }

  isMining_ = true;
  activeMinerType_ = "gpu";
  btnStartMining_->setText(tr("Stop Mining"));
  btnStartMining_->setStyleSheet(miningButtonStyle());
#if defined(Q_OS_WIN)
  lblMiningStatus_->setText(tr("CUDA Mining Active"));
#else
  lblMiningStatus_->setText(tr("GPU Mining Active"));
#endif
  lblMiningStatus_->setStyleSheet(miningStatusStyle());
  setMiningModeControlsLocked(true);
  setMiningOutputCinematicEnabled(true);

  if (miningStatsTimer_) {
    miningStatsTimer_->start(5000);
  }
  updateOverviewHardwareTelemetry();
}

void MainWindow::startExternalMiner() {
  QString addr = edtMiningAddress_->text().trimmed();
  const bool poolMode = (currentMiningMode() == "pool");
  const auto stratumEndpoint = dinero::qt::pool::stratumSocket(edtStratumEndpoint_->text().trimmed());
  if (poolMode && !dinero::qt::pool::validEndpoint(stratumEndpoint)) {
    QMessageBox::warning(this, tr("Check pool settings"), tr("Pool Endpoint:") + " host:port");
    return;
  }
  if (poolMode) {
    QSettings().setValue("mining/stratum_endpoint", stratumEndpoint);
    setPoolNotice({});
  }
  const QString binaryName = externalMinerBinaryName(poolMode);
  const QString displayName = externalMinerDisplayName(poolMode);
  const QString settingsKey = externalMinerSettingsKey(poolMode);
  const QString envVar = externalMinerEnvVar(poolMode);

  // External miner process (reactivated from preserved code)
  if (miningProcess_ && miningProcess_->state() == QProcess::Running) {
    QMessageBox::information(this, tr("Already Mining"), tr("Mining is already running!"));
    return;
  }

  // Build miner path - use edtMinerPath_ if set, otherwise search
  QString minerPath = edtMinerPath_->text().trimmed();

  // If path not manually set, search for miner binary
  if (minerPath.isEmpty() || !QFile::exists(minerPath)) {
    QString appDir = QCoreApplication::applicationDirPath();
    QStringList candidatePaths;
    auto addCandidate = [&candidatePaths](const QString& path) {
      if (path.isEmpty()) return;
      const QString abs = QFileInfo(path).absoluteFilePath();
      if (!QFile::exists(abs)) return;
      if (!candidatePaths.contains(abs)) {
        candidatePaths << abs;
      }
    };

    // Check environment variable override first.
    QString envMinerPath = qEnvironmentVariable(envVar.toUtf8().constData());
    addCandidate(envMinerPath);
    if (poolMode) {
      addCandidate(qEnvironmentVariable("DINERO_MINER_PATH"));
    }

#if defined(Q_OS_MAC)
    addCandidate(QDir(appDir).absoluteFilePath("../../../" + binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../../../bin/" + binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../Resources/" + binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../../../../build/bin/" + binaryName));
    addCandidate(QStandardPaths::findExecutable(binaryName));
#elif defined(Q_OS_WIN)
    addCandidate(QDir(appDir).absoluteFilePath(binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../build/" + binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../build-clean/" + binaryName));
    addCandidate(QStandardPaths::findExecutable(binaryName));
#else  // Linux
    addCandidate(QDir(appDir).absoluteFilePath(binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../build/" + binaryName));
    addCandidate(QDir(appDir).absoluteFilePath("../build-clean/" + binaryName));
    addCandidate(QStandardPaths::findExecutable(binaryName));
#endif

    // Prefer miner binaries that match the selected mode.
    const QString preferredProfile = poolMode ? "stratum" : "rpc";
    for (const QString& candidate : candidatePaths) {
      QString helpText;
      QString probeError;
      const QString profile = probeExternalMinerProfile(candidate, &helpText, &probeError);
      if (profile == preferredProfile) {
        minerPath = candidate;
        break;
      }
    }

    // Fallback: first available binary (may be stratum-only; launch policy handles that).
    if (minerPath.isEmpty() && !candidatePaths.isEmpty()) {
      minerPath = candidatePaths.first();
    }
    if (!minerPath.isEmpty()) {
      edtMinerPath_->setText(minerPath);
      QSettings().setValue(settingsKey, minerPath);
    }
  }

  if (!QFile::exists(minerPath)) {
    QString appDir = QCoreApplication::applicationDirPath();
    QString notFoundMessage =
      QString("Could not find %1.\n\n").arg(displayName) +
      QString("Please use the 'Browse...' button to locate the %1 binary.\n\n").arg(displayName) +
      QStringLiteral("Searched locations:\n");
#if defined(Q_OS_MAC)
    notFoundMessage += QStringLiteral("• ") + QDir(appDir).absoluteFilePath("../../../" + binaryName) + "\n";
    notFoundMessage += QStringLiteral("• ") + QDir(appDir).absoluteFilePath("../../../bin/" + binaryName) + "\n";
    notFoundMessage += QStringLiteral("• ") + QDir(appDir).absoluteFilePath("../Resources/" + binaryName) + "\n";
#else
    notFoundMessage += QStringLiteral("• ") + QDir(appDir).absoluteFilePath(binaryName) + "\n";
    notFoundMessage += QStringLiteral("• ") + QDir(appDir).absoluteFilePath("../build/" + binaryName) + "\n";
#endif
    notFoundMessage += QString("\nYou can also set %1 environment variable.\n\n").arg(envVar);
    notFoundMessage += QStringLiteral("To build the miner:\n");
    notFoundMessage += QString("cmake --build build --target %1").arg(displayName);
    QMessageBox::critical(this, tr("Miner Not Found"), notFoundMessage);
    return;
  }
  
  // Reset mining stats
  resetPoolSession();
  mining_stats_.blocks_found = 0;
  mining_stats_.mining_started = QDateTime::currentMSecsSinceEpoch();
  mining_stats_.current_hashrate = 0.0;
  mining_stats_.total_hashes = 0;
  mining_stats_.hashrate_samples.clear();
  
  // Update UI
  lblBlocksFound_->setText("0");
  updateMiningRuntimeLabel();
  lblCurrentHash_->setText(tr("0.00 MH/s"));
  lblTotalHashes_->setText(tr("0 hashes"));
  lblHashrate_->setText(tr("Initializing..."));
  
  externalMinerStopRequested_ = false;
  // A stopped SV2 process has a different output parser.
  if (miningProcess_) miningProcess_->deleteLater();
  {
    miningProcess_ = new QProcess(this);
    miningProcess_->setProcessChannelMode(QProcess::MergedChannels);
    
    connect(miningProcess_, &QProcess::readyReadStandardOutput, this, [this]() {
      // CRITICAL: Check if widgets still exist (prevents crash during shutdown)
      if (!miningProcess_ || !txtMiningOutput_ || !lblHashrate_) {
        return;
      }
      
      while (miningProcess_->canReadLine()) {
        const QString line = QString::fromUtf8(miningProcess_->readLine()).trimmed();
        if (line.isEmpty()) continue;
        parseMiningOutput(line);
        if (activeMinerType_ == "external" && (line.contains("accepted") || line.contains("BLOCK FOUND")))
          QTimer::singleShot(1000, this, [this] { requestWalletBalance(); });

        // Append to output window (check again in case widgets were deleted during parsing)
        if (txtMiningOutput_) {
          appendMiningOutputLine(txtMiningOutput_, line);
        }
      }
      
      // Auto-scroll to bottom
      if (txtMiningOutput_) {
        QTextCursor cursor = txtMiningOutput_->textCursor();
        cursor.movePosition(QTextCursor::End);
        txtMiningOutput_->setTextCursor(cursor);
      }
      
    });
    
    connect(miningProcess_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int /*exitCode*/, QProcess::ExitStatus) {
      // Check if widgets still exist before updating (prevents crash during shutdown)
      if (!lblMiningStatus_ || !btnStartMining_ || !txtMiningOutput_) {
        return;
      }
      // v0.14.0.4: Reset mining state and toggle button
      if (activeMinerType_ == "stratum_worker" && !externalMinerStopRequested_ && !shuttingDown_)
        setPoolNotice(tr("Pool worker stopped. See Log for details."));
      isMining_ = false;
      activeMinerType_ = "none";
      setMiningModeControlsLocked(false);
      setMiningOutputCinematicEnabled(false);
      btnStartMining_->setText(tr("Start Mining"));
      btnStartMining_->setStyleSheet(miningButtonStyle());
      btnStartMining_->setToolTip(tr("Click to start mining"));

      lblMiningStatus_->setText(miningStatusInactiveText());
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
      resetOverviewMiningTelemetry();
      txtMiningOutput_->append("\n=== Mining stopped ===\n");
    });
  }
  
  // Clear previous output
  txtMiningOutput_->clear();
  txtMiningOutput_->setProperty(kMiningBlockCardProperty, QVariant());
  
  // Use the same datadir where RPC client successfully loaded the cookie
  // This ensures the miner can authenticate with the same daemon
  QString dataDirForMiner = rpc_->datadir();
  QString cookiePath = QDir(dataDirForMiner).filePath(".cookie");
  const QString threadCount = edtMiningThreads_->text().trimmed().isEmpty()
      ? QString::number(kDefaultMiningThreads) : edtMiningThreads_->text().trimmed();

  QString helpText;
  QString probeError;
  const QString detectedProfile = probeExternalMinerProfile(minerPath, &helpText, &probeError);

  QStringList profileOrder;
  if (poolMode) {
    profileOrder << "stratum";
  } else {
    profileOrder << "rpc";
  }

  if (txtMiningOutput_) {
    txtMiningOutput_->append(QString("=== External miner selected: %1 ===").arg(minerPath));
    appendBinaryIdentityToMiningLog(txtMiningOutput_, "External Miner", minerPath);
    txtMiningOutput_->append(QString("[Mode] %1").arg(poolMode ? "Pool (Stratum)" : "Solo (RPC)"));
    if (detectedProfile != "unknown") {
      txtMiningOutput_->append(QString("[Auto-detect] Miner profile: %1").arg(detectedProfile));
    }
    if (!probeError.isEmpty()) {
      txtMiningOutput_->append(QString("[Auto-detect] Probe note: %1").arg(probeError));
    }
    if (!poolMode && detectedProfile == "stratum") {
      txtMiningOutput_->append(
        "[Policy] Solo mode uses RPC only. Switch to Pool mode for Stratum mining.");
    }
    if (poolMode) {
      txtMiningOutput_->append(QString("[Pool] Endpoint: %1").arg(stratumEndpoint));
    }
  }

  auto stopProcessIfNeeded = [this]() {
    if (!miningProcess_) return;
    if (miningProcess_->state() == QProcess::Running) {
      miningProcess_->terminate();
      if (!miningProcess_->waitForFinished(1000)) {
        miningProcess_->kill();
        miningProcess_->waitForFinished(500);
      }
    }
  };

  auto tryLaunchProfile = [&](const QString& profile,
                              bool includeInsecureAck,
                              QString* failureOutput,
                              QString* endpointUsed,
                              QString* userUsed) -> bool {
    QStringList args;
    if (profile == "rpc") {
      args = buildRpcMinerArgs(cookiePath, addr, threadCount, includeInsecureAck);
    } else {
      args = buildStratumMinerArgs(addr, stratumEndpoint, threadCount, userUsed);
      if (endpointUsed) {
        *endpointUsed = stratumEndpoint;
      }
    }

    miningProcess_->start(minerPath, args);
    if (!miningProcess_->waitForStarted(3000)) {
      if (failureOutput) {
        *failureOutput = QString("start failed: %1").arg(miningProcess_->errorString());
      }
      return false;
    }

    // If process exits immediately, treat as profile mismatch and try another profile.
    if (miningProcess_->waitForFinished(1400)) {
      QString output = QString::fromUtf8(miningProcess_->readAllStandardOutput());
      if (output.trimmed().isEmpty()) {
        output = QString::fromUtf8(miningProcess_->readAllStandardError());
      }
      if (output.trimmed().isEmpty()) {
        output = QString("exited early with code %1").arg(miningProcess_->exitCode());
      }
      if (failureOutput) {
        *failureOutput = compactProcessOutput(output);
      }
      return false;
    }

    return true;
  };

  bool started = false;
  QString selectedProfile = "unknown";
  QString selectedEndpoint;
  QString selectedUser;
  QStringList attemptDiagnostics;

  for (const QString& profile : profileOrder) {
    QString failureOutput;
    QString endpointUsed;
    QString userUsed;

    const bool requireAckHint = (profile == "rpc") && rpcMinerRequiresInsecureAck(helpText);
    if (tryLaunchProfile(profile, requireAckHint, &failureOutput, &endpointUsed, &userUsed)) {
      started = true;
      selectedProfile = profile;
      selectedEndpoint = endpointUsed;
      selectedUser = userUsed;
      break;
    }

    attemptDiagnostics << QString("%1 attempt failed: %2").arg(profile, failureOutput);
    stopProcessIfNeeded();

    // Retry RPC profile with explicit acknowledgment if miner demands it.
    if (profile == "rpc" && !requireAckHint &&
        failureOutput.contains("--i-know-this-is-insecure", Qt::CaseInsensitive)) {
      QString ackFailureOutput;
      if (tryLaunchProfile(profile, true, &ackFailureOutput, &endpointUsed, &userUsed)) {
        started = true;
        selectedProfile = profile;
        selectedEndpoint = endpointUsed;
        selectedUser = userUsed;
        break;
      }
      attemptDiagnostics << QString("%1 retry with insecure-ack failed: %2").arg(profile, ackFailureOutput);
      stopProcessIfNeeded();
    }
  }

  if (started) {
    QSettings().setValue(settingsKey, minerPath);
    activeMinerType_ = (selectedProfile == "stratum") ? "stratum_worker" : "external";
    setMiningModeControlsLocked(true);

    // v0.14.0.4: Set mining state and update toggle button
    isMining_ = true;
    btnStartMining_->setText(tr("Stop Mining"));
    btnStartMining_->setStyleSheet(miningButtonStyle());
    btnStartMining_->setToolTip(tr("Click to stop mining"));

    lblMiningStatus_->setText(poolMode ? "Pool Mining Active" : miningStatusActiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
    setMiningOutputCinematicEnabled(true);
    txtMiningOutput_->append("=== Mining started ===");
    txtMiningOutput_->append(QString("Mode: %1").arg(poolMode ? "Pool (Stratum)" : "Solo (RPC)"));
    txtMiningOutput_->append(QString("Profile: %1").arg(selectedProfile));
    txtMiningOutput_->append(QString("Address: %1").arg(addr));
    txtMiningOutput_->append(QString("Threads: %1").arg(threadCount));
    if (selectedProfile == "rpc") {
      txtMiningOutput_->append("RPC: http://127.0.0.1:20998/");
      txtMiningOutput_->append(QString("Cookie: %1").arg(cookiePath));
      txtMiningOutput_->append(QString("Datadir: %1").arg(dataDirForMiner));
    } else if (selectedProfile == "stratum") {
      txtMiningOutput_->append(QString("Stratum endpoint: %1").arg(selectedEndpoint));
      txtMiningOutput_->append(QString("Worker: %1").arg(selectedUser));
      txtMiningOutput_->append("Password: x (static)");
      txtMiningOutput_->append("Tip: override endpoint via DINERO_STRATUM_ENDPOINT");
    }
    txtMiningOutput_->append("===================\n");

    // Start stats timer after miner process is confirmed running
    if (miningStatsTimer_) {
      miningStatsTimer_->start(1000);
    }
    updateOverviewHardwareTelemetry();
  } else {
    activeMinerType_ = "none";
    isMining_ = false;
    setMiningModeControlsLocked(false);
    setMiningOutputCinematicEnabled(false);
    if (miningStatsTimer_) {
      miningStatsTimer_->stop();
    }
    lblMiningStatus_->setText(miningStatusInactiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
    resetOverviewMiningTelemetry();

    QString detail = attemptDiagnostics.join("\n");
    if (detail.isEmpty()) {
      detail = "No compatible launch profile succeeded.";
    }
    if (!poolMode && detectedProfile == "stratum") {
      detail += "\n\nThis miner appears Stratum-oriented; switch to Pool mode for Stratum mining.";
    }
    QMessageBox::critical(this, tr("Failed to Start"),
      QString("Could not start external miner in %1 mode.\n\n")
        .arg(poolMode ? "Pool/Stratum" : "Solo/RPC") +
      "Details:\n" + detail);
  }
}

void MainWindow::onStopMining() {
  // Stop the miner mode that is actually active, not just currently selected in UI.
  QString minerType = activeMinerType_;
  if (minerType == "none" && cmbMinerType_) {
    minerType = cmbMinerType_->currentData().toString();
  }

  if (minerType == "internal" || minerType == "internal_gpu") {
    // Both internal lanes run inside this process via MinerController
    // (CPU SoloMiner or in-process CUDA backend). The Stop path must
    // call MinerController::stop() — terminating miningProcess_ is a
    // no-op for these because no QProcess was ever spawned.
    stopInternalMiner();
  } else if (minerType == "daemon") {
    rpc_->miningStop();
  } else {
    // External pool/SV2 miners and the Metal "gpu" lane use miningProcess_
    stopExternalMiner();
  }
}

void MainWindow::startSv2Miner() {
  const QString addr = edtMiningAddress_->text().trimmed();
  if (miningProcess_ && miningProcess_->state() == QProcess::Running) {
    QMessageBox::information(this, tr("Already Mining"), tr("Mining is already running!"));
    return;
  }

  const QString payoutScript = addressToScriptPubKeyHex(addr);
  if (payoutScript.isEmpty()) {
    QMessageBox::warning(this, tr("Address Not Decodable"),
      tr("Could not convert mining address to a scriptPubKey.\n\n"
      "SV2 pool mining requires a Taproot (din1p…) or P2MR (din1r…) "
      "bech32m address. Generate one in the Receive tab, then click "
      "'Use Wallet'."));
    return;
  }

  const QString rewardMode = cmbSv2RewardMode_
    ? cmbSv2RewardMode_->currentData().toString()
    : QStringLiteral("shared");
  if (rewardMode == QStringLiteral("shared") &&
      (payoutScript.size() != 68 ||
       !payoutScript.startsWith(QStringLiteral("5120"), Qt::CaseInsensitive))) {
    QMessageBox::warning(this, tr("Taproot Address Required"),
      tr("Pool Shared credits its PPLNS ledger to a Taproot (din1p...) address.\n\n"
      "Select a Taproot mining address, or choose Pool Solo to keep using "
      "this address."));
    return;
  }

  // Backend: CPU miner or GPU miner — different binaries.
  const QString backend = cmbSv2Backend_
    ? cmbSv2Backend_->currentData().toString()
    : QStringLiteral("cpu");
  const bool useGpu = !dinero::qt::pool::backendName(backend).isEmpty();
  const QString envVarName = sv2MinerEnvVarForBackend(useGpu);
  const QString humanName = sv2MinerDisplayNameForBackend(useGpu);
  const QString cargoBinName = sv2MinerCargoPackageForBackend(useGpu);
  QString minerPath = edtMinerPath_->text().trimmed();
  if (minerPath.isEmpty()) minerPath = discoverSv2MinerPath(useGpu);

  if (minerPath.isEmpty() || !QFile::exists(minerPath)) {
    QMessageBox::critical(this, QString("%1 Not Found").arg(humanName),
      QString("Could not locate the %1 binary.\n\n"
              "Build it with:\n"
              "  cd ~/src/dinero-sv2 && cargo build --release -p %2\n\n"
              "Or set %3 to the binary path.")
        .arg(humanName).arg(cargoBinName).arg(envVarName));
    return;
  }

  // Thread count — reuse the shared mining-threads field.
  int threads = 0;
  if (edtMiningThreads_) {
    bool ok = false;
    threads = edtMiningThreads_->text().toInt(&ok);
    if (!ok || threads < 0) threads = 0;
  }

  const bool discovered = cmbMiningMode_->currentData() == "sv2_discovered";
  QString endpoint, pubkey;
  QStringList args;
  if (discovered) {
    const auto saved = QSettings().value(ServiceDiscoveryPolicy::poolKey()).toString();
    args = ServiceDiscoveryPolicy::minerArgs(rpc_ ? rpc_->datadir() : QString(), saved);
    if (args.isEmpty()) {
      QMessageBox::warning(this, tr("Choose a pool"),
          tr("Approve a pool under Network → P2P pools and watchtowers first."));
      return;
    }
    endpoint = "p2p:" + saved.section(':', 0, 0);
    pubkey = saved.section(':', 1, 1);
  } else {
    endpoint = selectedPoolEndpoint();
    pubkey = selectedPoolKey();
    if (!dinero::qt::pool::validEndpoint(endpoint) || !dinero::qt::pool::validServerKey(pubkey)) {
      QMessageBox::warning(this, tr("Check pool settings"),
        tr("SV2 Pool:") + " host:port\n" + tr("SV2 Pubkey:") + " " + tr("64 hexadecimal characters"));
      return;
    }
    args << "--pool" << endpoint << "--server-pubkey" << pubkey;
  }
  args << "--payout-script-hex" << payoutScript
       << "--reward-mode" << rewardMode
       << "--user-agent" << "dinero-qt"
       << "--no-save" << "--json";
  if (useGpu) {
    // GPU batch-size: 1M nonces per dispatch (~2ms on M4 Max). Small
    // enough to respond to SetNewPrevHash within one dispatch.
    args << "--backend" << backend << "--batch-size" << QString::number(1 << 20);
  } else {
    if (threads > 0) args << "--threads" << QString::number(threads);
  }

  if (miningProcess_) {
    miningProcess_->deleteLater();
    miningProcess_ = nullptr;
  }
  miningProcess_ = new QProcess(this);
  miningProcess_->setProcessChannelMode(QProcess::MergedChannels);
  auto environment = QProcessEnvironment::systemEnvironment();
  environment.insert("DINERO_QT_HASH_SAMPLES", "1");
  miningProcess_->setProcessEnvironment(environment);

  connect(miningProcess_, &QProcess::readyReadStandardOutput, this, [this]() {
    if (!miningProcess_ || !txtMiningOutput_) return;
    // QProcess buffers incomplete JSON records across readyRead signals.
    while (miningProcess_->canReadLine()) {
      const QByteArray bytes = miningProcess_->readLine().trimmed();
      const QString raw = QString::fromUtf8(bytes);
      if (bytes.isEmpty()) continue;
      QJsonParseError err{};
      const QJsonDocument doc = QJsonDocument::fromJson(bytes, &err);
      if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        appendSv2EventLine(txtMiningOutput_, "raw", raw.trimmed(), "#b9c6cd", raw);
        continue;
      }
      const QJsonObject obj = doc.object();
      const QString event = obj.value("event").toString();
      const qint64 previousTotal = mining_stats_.pool_shares_accepted;
      updateSv2Display(event, obj);
      if (event == "hash_sample") continue;
      if (event == "share_accepted") {
        const qint64 total = mining_stats_.pool_shares_accepted;
        if (total > previousTotal && (previousTotal < 3 || total / 1000 > previousTotal / 1000)) {
          appendSv2EventLine(txtMiningOutput_, "share",
            QString("accepted seq=%1 total=%2")
              .arg(obj.value("last_seq").toVariant().toLongLong())
              .arg(total),
            "#95d66b",
            QString::number(total));
        }
      } else if (event == "window_status") {
        appendSv2EventLine(txtMiningOutput_, "pplns",
          QString("your share=%1% window=%2")
            .arg(mining_stats_.sv2_window_bps / 100.0, 0, 'f', 2)
            .arg(mining_stats_.sv2_window_shares),
          "#95d66b",
          QString::number(mining_stats_.sv2_window_bps));
      } else if (event == "hashrate") {
        // Backend-agnostic hashrate event from dinero-sv2-miner and
        // dinero-sv2-gpu-miner. Feeds the top-of-panel MH/s widget.
        const double mhs = obj.value("mhs").toDouble();
        if (mining_stats_.sv2_hashrate_updates == 1 ||
            (mining_stats_.sv2_hashrate_updates % 12) == 0) {
          const QString dispatch = obj.contains("dispatch_ms")
            ? QString(" dispatch=%1ms").arg(obj.value("dispatch_ms").toDouble(), 0, 'f', 2)
            : QString();
          appendSv2EventLine(txtMiningOutput_, "hash",
            QString("%1 MH/s%2 nonce=%3")
              .arg(mhs, 0, 'f', 2)
              .arg(dispatch)
              .arg(obj.value("nonce_start").toString(QStringLiteral("-"))),
            activeMinerType_ == "sv2_pool_gpu" ? "#6ee7f2" : "#95d66b",
            QString::number(mhs, 'f', 2));
        }
      } else if (event == "share_rejected") {
        appendSv2EventLine(txtMiningOutput_, "reject",
          QString("seq=%1 reason=%2")
            .arg(obj.value("sequence_number").toVariant().toLongLong())
            .arg(obj.value("error").toString()),
          "#ff8b8b",
          obj.value("error").toString());
      } else if (event == "share_submitted") {
        if (obj.value("meets_block_target").toBool()) {
          appendSv2EventLine(txtMiningOutput_, "candidate",
            QString("SUBMITTED hash=%1 nonce=%2 (node result unconfirmed)")
              .arg(obj.value("hash").toString())
              .arg(obj.value("nonce").toString()),
            "#f6c85f",
            obj.value("hash").toString());
        }
      } else if (event == "new_job") {
        appendSv2EventLine(txtMiningOutput_, "job",
          QString("%1 template=%2 target=%3")
            .arg(obj.contains("height")
              ? QString("height=%1").arg(obj.value("height").toVariant().toLongLong())
              : QStringLiteral("shared"))
            .arg(obj.value("template_id").toVariant().toLongLong())
            .arg(compactSv2Value(obj.value("share_target").toString(), 12, 8)),
          "#d8c27a",
          obj.value("block_target").toString());
      } else if (event == "pool_discovered") {
        appendSv2EventLine(txtMiningOutput_, "discovery",
          (obj.value("backup").toBool() ? tr("Backup pool %1, declared fee %2%")
                                       : tr("Primary pool %1, declared fee %2%"))
            .arg(obj.value("pool").toString())
            .arg(obj.value("fee_bps").toInt() / 100.0, 0, 'f', 2),
          "#78d6c6", obj.value("pool").toString());
      } else if (event == "connected") {
        const QString backendHint = obj.value("backend").toString();
        appendSv2EventLine(txtMiningOutput_, "link",
          backendHint.isEmpty()
            ? QString("connected %1").arg(obj.value("pool").toString())
            : QString("connected %1 backend=%2")
                .arg(obj.value("pool").toString())
                .arg(backendHint),
          "#78d6c6",
          obj.value("pool").toString());
      } else if (event == "gpu_ready") {
        appendSv2EventLine(txtMiningOutput_, "gpu",
          QString("%1 threads/group=%2 batch=%3")
            .arg(obj.value("device").toString())
            .arg(obj.value("max_threads_per_group").toVariant().toLongLong())
            .arg(obj.value("batch_size").toVariant().toLongLong()),
          "#6ee7f2",
          obj.value("device").toString());
      } else if (event == "channel_open") {
        appendSv2EventLine(txtMiningOutput_, "chan",
          QString("open id=%1 target=%2")
            .arg(obj.value("channel_id").toVariant().toLongLong())
            .arg(compactSv2Value(obj.value("share_target").toString(), 16, 8)),
          "#8fb4ff",
          obj.value("share_target").toString());
      } else if (event == "session_end") {
        appendSv2EventLine(txtMiningOutput_, "end",
          QString("reason=%1 %2")
            .arg(obj.value("reason").toString())
            .arg(obj.value("error").toString()),
          "#ffb86b",
          obj.value("error").toString());
      } else if (event == "set_new_prev_hash") {
        appendSv2EventLine(txtMiningOutput_, "prev",
          QString("%1 nbits=%2 min_ntime=%3")
            .arg(compactSv2Value(obj.value("prev_hash").toString(), 18, 8))
            .arg(obj.value("nbits").toString())
            .arg(obj.value("min_ntime").toVariant().toLongLong()),
          "#9db4c0",
          obj.value("prev_hash").toString());
      } else if (event == "startup") {
        appendSv2EventLine(txtMiningOutput_, "boot",
          QString("%1 batch=%2 pinned=%3")
            .arg(obj.value("backend").toString())
            .arg(obj.value("batch_size").toVariant().toLongLong())
            .arg(obj.value("server_pubkey_pinned").toBool() ? "yes" : "no"),
          "#b7d7a8",
          raw);
      } else if (event == "reconnect_wait") {
        appendSv2EventLine(txtMiningOutput_, "retry",
          QString("waiting %1s").arg(obj.value("seconds").toVariant().toLongLong()),
          "#ffb86b",
          raw);
      } else {
        appendSv2EventLine(txtMiningOutput_, event.isEmpty() ? "sv2" : event,
          QString::fromUtf8(bytes),
          "#b9c6cd",
          raw);
      }
    }
  });

  connect(miningProcess_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
          this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
    const bool expectedStop = externalMinerStopRequested_ || shuttingDown_;
    externalMinerStopRequested_ = false;
    if (!expectedStop) setPoolNotice(tr("Pool worker stopped. See Log for details."));
    if (txtMiningOutput_ && !shuttingDown_) {
      if (expectedStop) {
        appendSv2EventLine(txtMiningOutput_, "stop",
          QStringLiteral("miner stopped normally"),
          "#95d66b",
          QString::number(exitCode));
      } else {
        appendSv2EventLine(txtMiningOutput_, "exit",
          exitStatus == QProcess::CrashExit
            ? QString("miner terminated unexpectedly (signal/code %1)").arg(exitCode)
            : QString("miner exited unexpectedly (code %1)").arg(exitCode),
          "#ff8b8b",
          QString::number(exitCode));
      }
    }
    isMining_ = false;
    activeMinerType_.clear();
    setMiningModeControlsLocked(false);
    setMiningOutputCinematicEnabled(false);
    if (miningStatsTimer_) {
      miningStatsTimer_->stop();
    }
    if (lblMiningStatus_) {
      lblMiningStatus_->setText(miningStatusInactiveText());
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
    }
    if (btnStartMining_) btnStartMining_->setText(tr("Start Mining"));
  });

  if (txtMiningOutput_) {
    txtMiningOutput_->clear();
    txtMiningOutput_->setProperty(kMiningBlockCardProperty, QVariant());
    const QString workHint = useGpu
      ? QString("%1 nonces/dispatch").arg(1 << 20)
      : (threads > 0 ? QString("%1 CPU threads").arg(threads) : QStringLiteral("auto CPU threads"));
    appendSv2SessionHeader(txtMiningOutput_,
      useGpu ? QString("GPU / %1").arg(dinero::qt::pool::backendName(backend)) : QStringLiteral("CPU"),
      endpoint,
      pubkey,
      addr,
      payoutScript,
      workHint);
    appendSv2EventLine(txtMiningOutput_, "mode",
      rewardMode == QStringLiteral("shared")
        ? QStringLiteral("Pool Shared (PPLNS)")
        : QStringLiteral("Pool Solo (miner-owned coinbase)"),
      rewardMode == QStringLiteral("shared") ? "#95d66b" : "#f6c85f",
      rewardMode);
    appendSv2EventLine(txtMiningOutput_, "bin",
      compactSv2Value(minerPath, 54, 24),
      "#7d8b94",
      minerPath);
  }

  externalMinerStopRequested_ = false;
  miningProcess_->start(minerPath, args);
  if (!miningProcess_->waitForStarted(5000)) {
    QMessageBox::critical(this, tr("SV2 Miner Failed to Start"),
      QString("dinero-sv2-miner did not start:\n%1").arg(miningProcess_->errorString()));
    miningProcess_->deleteLater();
    miningProcess_ = nullptr;
    return;
  }

  isMining_ = true;
  activeMinerType_ = useGpu ? "sv2_pool_gpu" : "sv2_pool";
  QSettings settings;
  if (customPoolSelected() && qEnvironmentVariableIsEmpty("DINERO_SV2_POOL") &&
      qEnvironmentVariableIsEmpty("DINERO_SV2_SERVER_PUBKEY")) {
    settings.setValue("mining/sv2_endpoint", endpoint);
    settings.setValue("mining/sv2_server_pubkey", pubkey);
  }
  settings.setValue("mining/sv2_use_custom", customPoolSelected());
  settings.setValue(ServiceDiscoveryPolicy::usePoolKey(), discovered);
  resetPoolSession();
  mining_stats_.blocks_found = 0;
  mining_stats_.mining_started = QDateTime::currentMSecsSinceEpoch();
  if (lblCurrentHash_) lblCurrentHash_->setText("0.00");
  if (lblBlocksFound_) lblBlocksFound_->setText("0");
  updateMiningRuntimeLabel();
  setMiningModeControlsLocked(true);
  updateMiningStats();
  if (miningStatsTimer_) {
    miningStatsTimer_->start(1000);
  }
  if (btnStartMining_) btnStartMining_->setText(tr("Stop Mining"));
  if (lblMiningStatus_) {
    lblMiningStatus_->setText(rewardMode == QStringLiteral("shared")
      ? "Mining (SV2 Pool Shared)"
      : "Mining (SV2 Pool Solo)");
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
  }
  setMiningOutputCinematicEnabled(true);
}

// v0.14.0.4: Toggle button handler - Start or Stop mining based on current state
void MainWindow::onToggleMining() {
  if (isMining_) {
    // Currently mining -> stop
    onStopMining();
  } else {
    // Not mining -> start
    onStartMining();
  }
}

void MainWindow::stopInternalMiner() {
  // Use MinerController to stop (runningChanged signal handles UI updates)
  if (minerCtrl_) {
    minerCtrl_->stop();
  }

  if (txtMiningOutput_) {
    txtMiningOutput_->append("\n=== Mining stopped ===\n");
  }
}

void MainWindow::stopExternalMiner() {
  setPoolNotice({});
  // External miner process stop (reactivated from preserved code)
  // CRITICAL: Check if widgets exist before accessing them
  if (!lblMiningStatus_ || !btnStartMining_ || !btnStopMining_) {
    // Still try to stop the process even if widgets are gone
    if (miningProcess_ && miningProcess_->state() == QProcess::Running) {
      externalMinerStopRequested_ = true;
      miningProcess_->terminate();
      if (!miningProcess_->waitForFinished(3000)) {
        miningProcess_->kill();
      }
    }
    if (miningStatsTimer_) {
      miningStatsTimer_->stop();
    }
    setMiningOutputCinematicEnabled(false);
    return;
  }

  if (miningProcess_ && miningProcess_->state() == QProcess::Running) {
    lblMiningStatus_->setText(miningStatusInactiveText() + " | Stopping miner...");
    lblMiningStatus_->setStyleSheet(miningStatusStyle());

    externalMinerStopRequested_ = true;
    miningProcess_->terminate();
    if (!miningProcess_->waitForFinished(3000)) {
      // Force kill if it doesn't stop gracefully
      miningProcess_->kill();
      miningProcess_->waitForFinished(1000);
    }

    // Stop stats timer
    if (miningStatsTimer_) {
      miningStatsTimer_->stop();
    }

  }

  // v0.14.0.4: Reset mining state and toggle button
  isMining_ = false;
  activeMinerType_ = "none";
  setMiningModeControlsLocked(false);
  setMiningOutputCinematicEnabled(false);
  resetOverviewMiningTelemetry();
  btnStartMining_->setText(tr("Start Mining"));
  btnStartMining_->setStyleSheet(miningButtonStyle());
  btnStartMining_->setToolTip(tr("Click to start mining"));

  // Update status label
  lblMiningStatus_->setText(miningStatusInactiveText());
  lblMiningStatus_->setStyleSheet(miningStatusStyle());
  if (lblHashrate_) {
    lblHashrate_->setText(tr("0.00 MH/s"));
  }
  if (lblMiningUptime_) {
    lblMiningUptime_->setText("-");
    lblMiningUptime_->setStyleSheet(miningStatStyle("#868e96"));
  }
  resetOverviewMiningTelemetry();
}

void MainWindow::onCreateWallet() {
  if (walletSwitchInFlight_) {
    QMessageBox::information(this, tr("Wallet Switch In Progress"),
      tr("Wait for the current wallet switch to finish before creating or restoring another wallet."));
    return;
  }

  if (!activeReservationId_.isEmpty() || sendSubmissionPending_ || (privateCovenantWidget_ && privateCovenantWidget_->submissionPending())) {
    QMessageBox::warning(this, tr("Send In Progress"),
      tr("A send is in progress. Wait for it to finish before creating or restoring another wallet."));
    return;
  }

  if (walletRescanning_) {
    QMessageBox::warning(this, tr("Wallet Scan In Progress"),
      tr("Wait for the current wallet scan to finish before creating or restoring another wallet."));
    return;
  }

  // 🛡️ Pass ConnectionManager to wizard for bulletproof wallet creation
  auto* wizard = new WalletWizard(connectionMgr_, rpc_, this);
  wizard->setAttribute(Qt::WA_DeleteOnClose, true);
  wizard->setWindowModality(Qt::ApplicationModal);
  wizard->setProperty("setupPreviousWalletName", currentWalletName_);
  wizard->setProperty("walletWasUnloadedForSetup", false);

  connect(wizard, &WalletWizard::walletCreated, this, &MainWindow::onWalletCreated);
  connect(wizard, &QWizard::finished, this, [this, wizard](int result) {
    const bool walletWasUnloaded = wizard->property("walletWasUnloadedForSetup").toBool();
    const QString previousWallet = wizard->property("setupPreviousWalletName").toString().trimmed();

    if (result == QDialog::Accepted || !walletWasUnloaded || previousWallet.isEmpty() || !currentWalletName_.isEmpty()) {
      return;
    }

    if (cmbWalletSelector_) {
      int idx = cmbWalletSelector_->findText(previousWallet);
      if (idx < 0) {
        cmbWalletSelector_->addItem(previousWallet);
        idx = cmbWalletSelector_->findText(previousWallet);
      }
      if (idx >= 0) {
        cmbWalletSelector_->setCurrentIndex(idx);
      }
    }

    if (cmbWalletSelector_ && cmbWalletSelector_->currentText().trimmed() == previousWallet) {
      onLoadSelectedWallet();
      return;
    }

    if (walletSwitchInFlight_) {
      return;
    }

    walletSwitchInFlight_ = true;
    pendingWalletOpenName_ = previousWallet;
    confirmedWalletOpenName_.clear();
    confirmedWalletOpenUnlocked_ = false;
    updateWalletSwitcherState();
    clearWalletScopedUiState();
    if (changeAddrMgr_) {
      changeAddrMgr_->setWalletIdentityKey(QString());
    }
    lblConnectionStatus_->setText(tr("Reloading previous wallet"));
    lblConnectionStatus_->setStyleSheet(headerPillStyle());
    lblConnectionStatus_->setToolTip(QString("Reloading wallet: %1").arg(previousWallet));
    rpc_->call("wallet.open", QJsonArray{previousWallet});
  });

  wizard->show();
  wizard->raise();
  wizard->activateWindow();
}

void MainWindow::startWalletRescan(const QString& statusText) {
  if (walletRescanning_) {
    QMessageBox::information(this, tr("Rescan in Progress"),
      tr("Wallet blockchain scan is already running."));
    return;
  }

  clearSafeModeRescanRetry();
  walletRescanning_ = true;
  updateWalletUIState();

  if (lblSyncProgress_) {
    lblSyncProgress_->setText(statusText);
  }

  rpc_->call("wallet.rescanblockchain", QJsonArray());
}

void MainWindow::onRescanWallet() {
  if (currentWalletName_.isEmpty()) {
    QMessageBox::warning(this, tr("No Wallet Loaded"),
      tr("Load or create your wallet first, then run rescan."));
    return;
  }

  const auto reply = QMessageBox::question(
    this,
    tr("Rescan Wallet"),
    tr("Rescan blockchain for wallet balances and transaction history?\n\n"
    "Use this when balance/history appears missing.\n"
    "This can take time and lock some wallet actions until complete."),
    QMessageBox::Yes | QMessageBox::Cancel,
    QMessageBox::Cancel);
  if (reply != QMessageBox::Yes) {
    return;
  }

  startWalletRescan("Scanning blockchain for wallet funds...");
}

void MainWindow::onWalletCreated(const QString& walletName, const QString& fingerprint, bool restored) {
  const QString action = restored ? "restored" : "created";
  const QString walletDisplayName = walletName.isEmpty() ? QStringLiteral("active wallet") : walletName;
  QMessageBox::information(this, restored ? "Wallet Restored" : "Wallet Created",
    QString("Wallet '%1' has been %2 successfully.\n\n"
            "Fingerprint: %3\n\n"
            "You can now generate addresses and start mining.")
      .arg(walletDisplayName,
           action,
           fingerprint));

  adoptOpenWallet(walletName, fingerprint);

  // Critical UX fix: after restore, trigger a one-time rescan so historical
  // UTXOs are discovered without requiring manual CLI commands.
  if (restored) {
    startWalletRescan("Restored wallet: scanning blockchain for funds...");
  }
}

void MainWindow::adoptOpenWallet(const QString& walletName, const QString& fingerprint) {
  if (!walletName.isEmpty()) {
    currentWalletName_ = walletName;
    lblWalletName_->setText(QString("Wallet: %1").arg(walletName));
    lblWalletName_->setStyleSheet(headerPillStyle());
    lblWalletName_->setToolTip(QString("Active wallet: %1").arg(walletName));

    if (cmbWalletSelector_) {
      const bool blocked = cmbWalletSelector_->blockSignals(true);
      if (cmbWalletSelector_->findText(walletName) < 0) {
        cmbWalletSelector_->addItem(walletName);
      }
      cmbWalletSelector_->setCurrentText(walletName);
      cmbWalletSelector_->blockSignals(blocked);
    }

    pendingWalletOpenName_.clear();
    clearWalletScopedUiState();
    bindWalletScopedState(walletName);
    refreshWalletMiningAddress();
    updateWalletSwitcherState();
  }

  // Phase 6: wallet identity = fingerprint:accountIndex (matches DineroDPI model)
  // onWalletCreated always creates account 0 (BIP86 default)
  if (changeAddrMgr_ && !fingerprint.isEmpty()) {
    changeAddrMgr_->setWalletIdentityKey(QString("%1:0").arg(fingerprint));
    changeAddrMgr_->reconcileStaleReservations();
  }

  // Always refresh wallet data first.
  rpc_->call("wallet.getinfo", QJsonArray());
  rpc_->call("wallet.getrestorestatus", QJsonArray());  // restore status, once per open
  requestWalletBalance();
  rpc_->call("wallet.listwallets", QJsonArray());
  rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
  rpc_->call("wallet.listunspent", QJsonArray());
  loadTransactionHistory();

  // Primary addresses are now computed by the daemon on open/unlock
  // and returned via wallet.getinfo. No separate RPC call needed.
}

void MainWindow::onCopyOldWallet() {
  if (currentWalletName_.isEmpty() || walletSwitchInFlight_) return;
  if (!activeReservationId_.isEmpty() || sendSubmissionPending_ || (privateCovenantWidget_ && privateCovenantWidget_->submissionPending())) {
    QMessageBox::warning(this, tr("Send In Progress"),
      tr("A send is in progress. Wait for it to finish before creating or restoring another wallet."));
    return;
  }
  QStringList wallets{currentWalletName_};
  for (int i = 0; cmbWalletSelector_ && i < cmbWalletSelector_->count(); ++i) wallets << cmbWalletSelector_->itemText(i);
  const QString oldWallet = currentWalletName_;
  OldWalletCopyDialog dialog(rpc_, oldWallet, wallets, this);
  if (dialog.exec() != QDialog::Accepted) return;
  // The node has the new wallet open now.
  adoptOpenWallet(dialog.made().value("wallet_name").toString(), dialog.made().value("fingerprint").toString());
  if (!dialog.password().isEmpty()) unlockWallet(dialog.password(), true);
  QMessageBox::information(this, dialog.windowTitle(), OldWalletCopyDialog::readyText(oldWallet, dialog.made()));
}

bool MainWindow::isRescanSafeModeError(const QString& errorText) const {
  return errorText.contains("safe mode", Qt::CaseInsensitive) ||
         errorText.contains("deep reorg", Qt::CaseInsensitive) ||
         errorText.contains("rescan blocked", Qt::CaseInsensitive) ||
         errorText.contains("reorg detected", Qt::CaseInsensitive);
}

bool MainWindow::isInputUtxoMissingError(const QString& errorText) const {
  return errorText.contains("input utxo not found", Qt::CaseInsensitive) ||
         errorText.contains("inputs missing", Qt::CaseInsensitive) ||
         errorText.contains("missingorspent", Qt::CaseInsensitive) ||
         errorText.contains("utxo not found", Qt::CaseInsensitive);
}

void MainWindow::handleSpendInputMissing(const QString& errorText) {
  if (lblSendStatus_) {
    lblSendStatus_->setText(tr("Wallet out of sync with chain: selected inputs are not in active UTXO set. Rescan wallet and retry."));
    lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; font-weight: 600; }");
  }

  if (txtSendResult_) {
    txtSendResult_->setHtml(QString(
      "<b>Broadcast failed: input not found in active UTXO set</b><br><br>"
      "<b>Likely cause:</b> wallet view is stale after reorg/reindex/restore.<br>"
      "<b>Fix:</b> run wallet rescan, wait for completion, then retry send.<br><br>"
      "<span style='font-family: monospace; font-size: 11px;'>%1</span>"
    ).arg(errorText.toHtmlEscaped()));
  }

  const auto reply = QMessageBox::question(
    this,
    tr("Wallet Out Of Sync"),
    tr("This send failed because selected inputs are not present in the node's current UTXO set.\n\n"
    "Run wallet rescan now?"),
    QMessageBox::Yes | QMessageBox::No,
    QMessageBox::Yes);
  if (reply == QMessageBox::Yes) {
    startWalletRescan("Rescanning wallet after input/UTXO mismatch...");
  }
}

void MainWindow::scheduleSafeModeRescanRetry(const QString& errorText) {
  constexpr int kMaxRetries = 12;

  if (safeModeRescanRetryAttempts_ >= kMaxRetries) {
    clearSafeModeRescanRetry();
    walletRescanning_ = false;
    updateWalletUIState();
    QMessageBox::warning(this, tr("Wallet Scan Deferred"),
      QString("Wallet restore succeeded, but scan is still blocked by node safe mode:\n\n%1\n\n"
              "Try Sync Recovery:\n"
              "1. Settings -> Sync Settings -> Reindex Chainstate\n"
              "2. Retry wallet.rescanblockchain after sync recovers.")
        .arg(errorText));
    return;
  }

  if (safeModeRescanRetryScheduled_ && safeModeRescanRetryTimer_->isActive()) {
    return;
  }

  safeModeRescanRetryAttempts_++;
  safeModeRescanRetryScheduled_ = true;
  const int delaySeconds = qMin(30 + (safeModeRescanRetryAttempts_ - 1) * 15, 180);

  if (lblSyncProgress_) {
    lblSyncProgress_->setText(
      QString("Node safe mode (deep reorg). Auto-retrying wallet scan in %1s...")
        .arg(delaySeconds));
  }
  if (txtAlerts_) {
    txtAlerts_->append(
      QString("Wallet scan deferred by node safe mode. Retry %1/%2 in %3s.")
        .arg(safeModeRescanRetryAttempts_)
        .arg(kMaxRetries)
        .arg(delaySeconds));
  }

  safeModeRescanRetryTimer_->start(delaySeconds * 1000);
}

void MainWindow::clearSafeModeRescanRetry() {
  safeModeRescanRetryScheduled_ = false;
  safeModeRescanRetryAttempts_ = 0;
  if (safeModeRescanRetryTimer_ && safeModeRescanRetryTimer_->isActive()) {
    safeModeRescanRetryTimer_->stop();
  }
}

void MainWindow::onExportSeed() {
  if (currentWalletName_.isEmpty()) {
    QMessageBox::information(
      this,
      tr("Seed Backup"),
      tr("No wallet is loaded.\n\n"
      "Create or restore a wallet first. The BIP39 seed phrase is shown during setup and should be written down offline."));
    return;
  }

  if (walletUnlocked_ == false) {
    QMessageBox::information(
      this,
      tr("Seed Backup"),
      tr("Wallet seed export, when supported by the daemon, requires the wallet to be unlocked first.\n\n"
      "Unlock the wallet, then open Seed Backup / Mobile Restore again."));
    return;
  }

  auto exportSeedResultConn = std::make_shared<QMetaObject::Connection>();
  auto exportSeedErrorConn = std::make_shared<QMetaObject::Connection>();

  auto showBackupUnavailable = [this](const QString& detail, const QString& suggestion) {
    QDialog* dialog = new QDialog(this);
    dialog->setWindowTitle(tr("Seed Backup / Mobile Restore"));
    dialog->resize(620, 360);
    dialog->setStyleSheet(
      "QDialog { background: #1d2229; color: #dbe3ec; }"
      "QLabel { color: #dbe3ec; font-size: 13px; }"
      "QGroupBox { border: 1px solid #343b45; border-radius: 8px; margin-top: 10px; padding-top: 8px; background: #20262e; }"
      "QGroupBox::title { subcontrol-origin: margin; left: 10px; padding: 0 6px; color: #cbd5df; }");

    auto* layout = new QVBoxLayout(dialog);
    layout->setSpacing(10);

    auto* title = new QLabel(tr("Seed phrase re-export is not available for this wallet."));
    title->setStyleSheet("QLabel { font-size: 16px; font-weight: 700; color: #eef3f8; }");
    title->setWordWrap(true);
    layout->addWidget(title);

    auto* body = new QLabel(tr(
      "Dinero can restore from the BIP39 phrase you wrote down during setup, but this wallet storage cannot reconstruct those words later. "
      "The original phrase is converted into wallet seed material, and that conversion is one-way unless a future daemon explicitly stores an encrypted mnemonic backup."));
    body->setWordWrap(true);
    layout->addWidget(body);

    auto* restoreGroup = new QGroupBox(tr("Restore Paths"));
    auto* restoreLayout = new QVBoxLayout(restoreGroup);
    auto* restoreText = new QLabel(tr(
      "Use the original paper seed backup for mobile restore.\n\n"
      "Taproot payments: m/86'/1448'/0'/0/i, din1p...\n"
      "Quantum-safe P2MR: m/88'/1448'/0'/0/i, din1r..."));
    restoreText->setWordWrap(true);
    restoreLayout->addWidget(restoreText);
    layout->addWidget(restoreGroup);

    if (!detail.trimmed().isEmpty() || !suggestion.trimmed().isEmpty()) {
      auto* note = new QLabel;
      QString noteText;
      if (!detail.trimmed().isEmpty()) {
        noteText += "Backend note: " + detail.trimmed();
      }
      if (!suggestion.trimmed().isEmpty()) {
        if (!noteText.isEmpty()) noteText += "\n";
        noteText += "Suggestion: " + suggestion.trimmed();
      }
      note->setText(noteText);
      note->setWordWrap(true);
      note->setStyleSheet("QLabel { color: #9fabba; font-size: 11px; }");
      layout->addWidget(note);
    }

    auto* buttonRow = new QHBoxLayout;
    buttonRow->addStretch();
    auto* btnClose = new QPushButton(tr("OK"));
    btnClose->setStyleSheet(chromeButtonStyle());
    connect(btnClose, &QPushButton::clicked, dialog, &QDialog::accept);
    buttonRow->addWidget(btnClose);
    layout->addLayout(buttonRow);

    dialog->exec();
    delete dialog;
  };

  auto showSeedPhrase = [this](const QString& seedPhrase, const QJsonObject& obj) {
    QMessageBox::StandardButton reply = QMessageBox::warning(
      this,
      tr("Critical Security Warning"),
      tr("You are about to view your seed phrase.\n\n"
      "Anyone with this phrase can access your funds.\n\n"
      "Write it down on paper, store it offline, and never share it."),
      QMessageBox::Yes | QMessageBox::No,
      QMessageBox::No);

    if (reply != QMessageBox::Yes) {
      return;
    }

    QStringList words = seedPhrase.simplified().split(' ', Qt::SkipEmptyParts);

    QDialog* dialog = new QDialog(this);
    dialog->setWindowTitle(tr("Seed Phrase"));
    dialog->resize(640, 460);

    auto* layout = new QVBoxLayout(dialog);

    auto* warningLabel = new QLabel(tr(
      "<b>Write this phrase down on paper.</b><br>"
      "Do not screenshot it, upload it, paste it into chat, or store it in cloud notes."));
    warningLabel->setWordWrap(true);
    warningLabel->setStyleSheet(
      "QLabel { background: #2c3036; color: #e6ecf2; padding: 10px; "
      "border: 1px solid #3d434d; border-radius: 6px; }");
    layout->addWidget(warningLabel);

    auto* phraseGroup = new QGroupBox(tr("BIP39 Recovery Phrase"));
    phraseGroup->setLayoutDirection(Qt::LeftToRight);
    auto* phraseGrid = new QGridLayout(phraseGroup);
    phraseGrid->setHorizontalSpacing(16);
    phraseGrid->setVerticalSpacing(6);

    const int columns = 3;
    const int rows = (words.size() + columns - 1) / columns;
    for (int i = 0; i < words.size(); ++i) {
      const int col = i / rows;
      const int row = i % rows;
      auto* word = new QLabel(QString("%1. %2").arg(i + 1, 2, 10, QChar('0')).arg(words.at(i)));
      word->setTextInteractionFlags(Qt::TextSelectableByMouse);
      word->setStyleSheet(
        "QLabel { background: #171c23; color: #dfe7ef; padding: 7px 10px; "
        "border: 1px solid #303743; border-radius: 5px; font-family: monospace; }");
      phraseGrid->addWidget(word, row, col);
    }
    layout->addWidget(phraseGroup);

    auto* compat = new QLabel(tr(
      "Restore path notes:\n"
      "• Taproot payments: m/86'/1448'/0'/0/i, din1p...\n"
      "• Quantum-safe P2MR: m/88'/1448'/0'/0/i, din1r...\n"));
    compat->setWordWrap(true);
    layout->addWidget(compat);

    const QString fingerprint = obj.value("fingerprint").toString();
    if (!fingerprint.isEmpty()) {
      auto* fp = new QLabel("Master fingerprint: " + fingerprint);
      fp->setTextInteractionFlags(Qt::TextSelectableByMouse);
      layout->addWidget(fp);
    }

    // The node checks the words against the wallet's own before recording
    // confirmation. Keep this dialog open if that check fails.
    if (obj.value("backup_required").toBool(false)) {
      auto* btnConfirm = new QPushButton(RecoveryWordsPolicy::confirmButton(obj));
      btnConfirm->setObjectName("seedBackupConfirm");
      btnConfirm->setStyleSheet(chromeButtonStyle());
      connect(btnConfirm, &QPushButton::clicked, dialog, [this, dialog, btnConfirm, seedPhrase, obj]() {
        btnConfirm->setEnabled(false);
        const QString walletName = currentWalletName_;
        const QString replyAlias = QStringLiteral("wallet.backup-confirmation.%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        connect(rpc_, &RpcClient::rpcResult, dialog,
                [this, dialog, btnConfirm, replyAlias, walletName](const QString& method, const QJsonValue& result) {
          if (method != replyAlias) return;
          const QJsonObject response = result.toObject();
          if (!RecoveryWordsPolicy::confirmationRecorded(response, walletName)) {
            btnConfirm->setEnabled(true);
            QMessageBox::warning(dialog, tr("Recovery Words Not Confirmed"),
                response.value("error").toString(tr("The wallet did not record your backup. Please try again.")));
            return;
          }
          rpc_->call("wallet.getinfo", QJsonArray());
          dialog->accept();
        });
        connect(rpc_, &RpcClient::rpcError, dialog,
                [dialog, btnConfirm, replyAlias](const QString& method, int, const QString& message) {
          if (method != replyAlias) return;
          btnConfirm->setEnabled(true);
          QMessageBox::warning(dialog, tr("Recovery Words Not Confirmed"), message);
        });
        rpc_->callAs("wallet.acknowledgeseedbackup",
                     RecoveryWordsPolicy::confirmParams(seedPhrase, obj), replyAlias);
      });
      layout->addWidget(btnConfirm);
    }

    auto* btnClose = new QPushButton(tr("Close"));
    btnClose->setStyleSheet(chromeButtonStyle());
    connect(btnClose, &QPushButton::clicked, dialog, &QDialog::accept);
    layout->addWidget(btnClose);

    dialog->exec();
    delete dialog;
  };

  *exportSeedResultConn = connect(rpc_, &RpcClient::rpcResult, this,
      [this, exportSeedResultConn, exportSeedErrorConn, showBackupUnavailable, showSeedPhrase](const QString& method, const QJsonValue& result) {
    if (method != "wallet.exportseed") {
      return;
    }

    QObject::disconnect(*exportSeedResultConn);
    QObject::disconnect(*exportSeedErrorConn);

    if (!result.isObject()) {
      showBackupUnavailable("Invalid response from wallet.exportseed.", QString());
      return;
    }

    const QJsonObject obj = result.toObject();
    const QString backendError = obj.value("error").toString();
    if (!backendError.isEmpty()) {
      showBackupUnavailable(backendError, obj.value("suggestion").toString());
      return;
    }

    QString seedPhrase = obj.value("mnemonic").toString().trimmed();
    if (seedPhrase.isEmpty()) {
      seedPhrase = obj.value("seed_phrase").toString().trimmed();
    }
    if (seedPhrase.isEmpty()) {
      seedPhrase = obj.value("seedPhrase").toString().trimmed();
    }

    if (seedPhrase.isEmpty()) {
      showBackupUnavailable("wallet.exportseed returned no mnemonic.", QString());
      return;
    }

    showSeedPhrase(seedPhrase, obj);
  });
  
  *exportSeedErrorConn = connect(rpc_, &RpcClient::rpcError, this,
      [this, exportSeedResultConn, exportSeedErrorConn](const QString& method, int code, const QString& message) {
    Q_UNUSED(code);
    if (method != "wallet.exportseed") {
      return;
    }

    QObject::disconnect(*exportSeedResultConn);
    QObject::disconnect(*exportSeedErrorConn);

    QMessageBox::critical(this, tr("Error"),
      "Seed backup request failed:\n\n" + message + "\n\n"
      "If this daemon does not support encrypted mnemonic export, use the original paper seed backup from wallet setup.");
  });

  rpc_->call("wallet.exportseed", QJsonArray{});
}

static QString daemonDiagnosticLogPath(const QString& datadir) {
  const QStringList candidates = {
    QDir(datadir).filePath("debug.log"),
    QDir(datadir).filePath("dinero.log"),
    QDir(datadir).filePath("wallet.log"),
    QDir(datadir).filePath("p2p.log")};
  QString newest;
  for (const QString& path : candidates) {
    const QFileInfo info(path);
    if (!info.isFile()) continue;
    if (newest.isEmpty() || info.lastModified() > QFileInfo(newest).lastModified()) {
      newest = path;
    }
  }
  return newest;
}

// Last ~20 lines of the newest real daemon log for watchdog diagnostics.
static QString daemonDebugLogTail(const QString& datadir, int maxLines = 20) {
  const QString logPath = daemonDiagnosticLogPath(datadir);
  if (logPath.isEmpty()) {
    return QStringLiteral("(no daemon log found in %1)").arg(datadir);
  }
  QFile log(logPath);
  if (!log.open(QIODevice::ReadOnly | QIODevice::Text)) {
    return QStringLiteral("(could not read %1)").arg(logPath);
  }
  const qint64 kTailBytes = 64 * 1024;
  if (log.size() > kTailBytes) {
    log.seek(log.size() - kTailBytes);
  }
  const QStringList lines = QString::fromUtf8(log.readAll())
                                .split('\n', Qt::SkipEmptyParts);
  const int start = qMax(0, static_cast<int>(lines.size()) - maxLines);
  return QStringLiteral("Last lines of %1:\n%2")
      .arg(logPath, lines.mid(start).join('\n'));
}

void MainWindow::onStartupWatchdogTimeout() {
  if (shuttingDown_ || !connectionMgr_ || connectionMgr_->isConnected()) {
    return;
  }
  if (daemonStopRequested_) {
    return;  // User explicitly stopped the daemon — waiting is expected.
  }

  QString datadir = rpc_ ? rpc_->datadir() : QString();
  if (datadir.trimmed().isEmpty()) {
    datadir = defaultDineroDataDir();
  }
  const QString logPath = daemonDiagnosticLogPath(datadir);

  qWarning() << "Startup watchdog: no daemon RPC connection after 300s";

  // The node can finish reopening its database while this notice is visible.
  // Keep the wallet window active and dismiss the notice when RPC connects.
  auto* box = new QMessageBox(this);
  box->setAttribute(Qt::WA_DeleteOnClose);
  box->setModal(false);
  box->setIcon(QMessageBox::Information);
  box->setWindowTitle(tr("Node Still Starting"));
  box->setText(tr("Dinero has not connected to its local node after five minutes."));
  box->setInformativeText(
    "A large database may still be checking saved chain data. If the node "
    "stopped or could not open its port, Show Log provides the cause. "
    "Keep Waiting lets startup continue; Quit closes Dinero.");
  box->setDetailedText(daemonDebugLogTail(datadir));
  QPushButton* showLogBtn = box->addButton("Show Log", QMessageBox::ActionRole);
  QPushButton* waitBtn = box->addButton("Keep Waiting", QMessageBox::AcceptRole);
  QPushButton* quitBtn = box->addButton("Quit", QMessageBox::DestructiveRole);
  box->setDefaultButton(waitBtn);
  box->setEscapeButton(waitBtn);
  connect(connectionMgr_, &ConnectionManager::connected, box, [box]() { box->close(); });
  connect(box, &QMessageBox::finished, this, [this, box, showLogBtn, quitBtn, logPath](int) {
    if (box->clickedButton() == quitBtn) {
      close();
      return;
    }
    if (shuttingDown_ || (connectionMgr_ && connectionMgr_->isConnected())) {
      return;
    }
    if (box->clickedButton() == showLogBtn && !logPath.isEmpty()) {
      QDesktopServices::openUrl(QUrl::fromLocalFile(logPath));
    }
    QTimer::singleShot(kStartupWatchdogMs, this, &MainWindow::onStartupWatchdogTimeout);
  });
  box->show();
}

void MainWindow::maybeAutoStartDaemon() {
  if (autoStartDaemonAttempted_ || !connectionMgr_) {
    return;
  }

  const auto state = connectionMgr_->state();
  if (state == ConnectionManager::Connected) {
    return;
  }

  if (state == ConnectionManager::Connecting) {
    QTimer::singleShot(1500, this, &MainWindow::maybeAutoStartDaemon);
    return;
  }

  autoStartDaemonAttempted_ = true;
  if (!startDaemonWithOptions(false, false)) {
    qWarning() << "Silent auto-start of bundled dinerod failed";
  }
}

bool MainWindow::isP2PPortMappingEnabled() {
  return PortMapPolicy::enabled(QSettings());
}

// Defined in main.cpp: sweep any orphaned dinerod/dinero-seeder squatting the
// RPC port (127.0.0.1:20998). Used by the daemon-restart retry below so a held
// port can't make every retry fail and surface the "Daemon Failed" dialog.
void killStaleDinerodByPort();

bool MainWindow::startDaemonWithOptions(bool showFeedback, bool openLogWindow) {
  if (daemonProcess_ && daemonProcess_->state() == QProcess::Running) {
    if (showFeedback) {
      QMessageBox::information(this, tr("Daemon Running"), tr("Daemon is already running!"));
    }
    return true;
  }

  // Suppress error dialogs during daemon startup to prevent nested dialog crash
  suppressErrorDialogs_ = true;

  // Find dinerod binary - check custom path first
  QString dinerodPath = edtDaemonPath_ ? edtDaemonPath_->text().trimmed() : QString();

  // If custom path is set, verify it exists
  if (!dinerodPath.isEmpty()) {
    if (QFile::exists(dinerodPath)) {
      qDebug() << "Using custom daemon path:" << dinerodPath;
    } else if (showFeedback) {
      QMessageBox::critical(this, tr("Invalid Daemon Path"),
        QString("Custom daemon path not found:\n%1\n\n"
                "Please verify the path or use Browse button.").arg(dinerodPath));
      suppressErrorDialogs_ = false;
      return false;
    } else {
      qWarning() << "Saved daemon path missing, falling back to bundled search:" << dinerodPath;
      QSettings().remove("daemon/custom_path");
      if (edtDaemonPath_) {
        edtDaemonPath_->clear();
      }
      dinerodPath.clear();
    }
  }

  // If no custom path, search in standard locations
  if (dinerodPath.isEmpty()) {
    const QString appDir = QCoreApplication::applicationDirPath();
    QStringList searchPaths;

#ifdef Q_OS_MAC
    // macOS: Search in app bundle and common locations
    searchPaths = {
      // 1. Inside .app bundle: Dinero-qt.app/Contents/Resources/dinerod
      appDir + "/../Resources/dinerod",
      // 2. Inside .app bundle: Dinero-qt.app/Contents/MacOS/dinerod
      appDir + "/dinerod",
      // 3. Sibling to .app: DineroCoin/dinerod (distribution layout)
      appDir + "/../../../../dinerod",
      // 4. Parent directory bin folder: ../bin/dinerod (development)
      appDir + "/../../../bin/dinerod",
      // 5. System PATH
      QStandardPaths::findExecutable("dinerod")
    };
#elif defined(Q_OS_WIN)
    searchPaths = {
      appDir + "/dinerod.exe",
      appDir + "/../dinerod.exe",
      "C:/Program Files/DineroCoin/dinerod.exe",
      QStandardPaths::findExecutable("dinerod")
    };
#else
    searchPaths = {
      appDir + "/dinerod",
      appDir + "/../dinerod",
      "/usr/local/bin/dinerod",
      "/usr/bin/dinerod",
      QStandardPaths::findExecutable("dinerod")
    };
#endif

    for (const QString& path : searchPaths) {
      if (!path.isEmpty() && QFile::exists(path)) {
        dinerodPath = path;
        break;
      }
    }

    if (dinerodPath.isEmpty()) {
      if (showFeedback) {
        QMessageBox::critical(this, tr("Daemon Not Found"),
          "Could not find dinerod binary.\n\n"
          "Please use the 'Browse...' button to locate dinerod.\n\n"
          "Searched in:\n" + searchPaths.join("\n"));
      } else {
        qWarning() << "Could not find dinerod binary. Searched in:" << searchPaths;
      }
      suppressErrorDialogs_ = false;
      return false;
    }
  }

  const QString datadir = rpc_->datadir();

  // #295: pre-spawn port check. If something already listens on the RPC
  // port, a fresh dinerod cannot bind and will exit — ask the user instead
  // of failing silently. The listener might be a usable existing daemon,
  // so offer to connect to it.
  {
    const bool portInUse = tcpPortAccepts("127.0.0.1", 20998, 500);
    if (portInUse && showFeedback) {
      QMessageBox box(this);
      box.setIcon(QMessageBox::Warning);
      box.setWindowTitle(tr("Port Already in Use"));
      box.setText(tr("Port 20998 is already in use — another Dinero process "
                  "may be running."));
      box.setInformativeText(
        "If an existing Dinero daemon is running, the wallet can connect to "
        "it directly instead of starting a new one. If the port is held by a "
        "stale process, starting a new daemon will fail until it is cleared "
        "(lsof -i :20998).");
      QPushButton* connectBtn =
          box.addButton("Connect to Existing", QMessageBox::AcceptRole);
      QPushButton* startBtn =
          box.addButton("Start Anyway", QMessageBox::ActionRole);
      box.addButton("Cancel", QMessageBox::RejectRole);
      box.setDefaultButton(connectBtn);
      box.exec();
      if (box.clickedButton() == connectBtn) {
        suppressErrorDialogs_ = false;
        rpc_->loadCookie();
        connectionMgr_->connectToDaemon();
        return true;
      }
      if (box.clickedButton() != startBtn) {
        suppressErrorDialogs_ = false;
        return false;
      }
    }
  }

  const bool allowPortMapping = isP2PPortMappingEnabled();

  if (!daemonProcess_) {
    daemonProcess_ = new QProcess(this);
    // #295: fail loud if the daemon dies before RPC ever came up. Without
    // this the GUI sat in "Connecting..." forever when e.g. the RPC port
    // was squatted by an orphaned process. Connected once per QProcess
    // (the object is reused across restarts).
    connect(daemonProcess_,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this, [this](int exitCode, QProcess::ExitStatus status) {
      if (shuttingDown_ || daemonStopRequested_) {
        return;
      }
      if (connectionMgr_ && connectionMgr_->isConnected()) {
        return;  // RPC was up; ConnectionManager surfaces the disconnect.
      }
      if (status == QProcess::NormalExit && exitCode == 0) {
        return;  // Clean external stop (e.g. dinero-cli stop).
      }
      // Auto-retry transient launch races before alarming the user. On a large
      // datadir a prior dinerod can still be flushing state / holding the datadir
      // lock or P2P port when we relaunch, so the freshly-started process exits
      // non-zero; a short delay lets the old one finish and the retry then
      // succeeds silently. Only a persistent failure (retries exhausted) surfaces
      // the "Daemon Failed" dialog. Counter resets on successful connect and on
      // a user-initiated start.
      static constexpr int kMaxDaemonLaunchRetries = 3;
      if (daemonLaunchRetries_ < kMaxDaemonLaunchRetries) {
        ++daemonLaunchRetries_;
        qWarning() << "Daemon exited (code" << exitCode << ") before RPC came up — retry"
                   << daemonLaunchRetries_ << "of" << kMaxDaemonLaunchRetries
                   << "in 2.5s (likely a transient datadir-lock / port race)";
        // Our daemon exited non-zero before RPC ever came up — almost always an
        // orphaned dinerod/dinero-seeder still squatting RPC port 20998 (#295).
        // We are NOT connected here, so the port-holder is blocking us (not a
        // healthy daemon to adopt); clear it so the retry below can actually bind.
        killStaleDinerodByPort();
        if (lblConnectionStatus_) {
          lblConnectionStatus_->setText(tr("Starting daemon… (retry)"));
          lblConnectionStatus_->setStyleSheet(headerPillStyle());
        }
        QTimer::singleShot(2500, this, [this]() {
          if (!shuttingDown_ && !daemonStopRequested_ &&
              (!connectionMgr_ || !connectionMgr_->isConnected())) {
            startDaemonWithOptions(false, false);
          }
        });
        return;
      }
      QString dir = rpc_ ? rpc_->datadir() : QString();
      if (dir.trimmed().isEmpty()) {
        dir = defaultDineroDataDir();
      }
      // The scary Critical "Daemon Failed" modal was removed: a daemon that
      // exits before RPC during startup is usually a transient race (port
      // handoff from a still-running daemon, datadir-lock release), and the
      // retry logic above plus the ConnectionManager keep trying and adopt the
      // daemon once it is healthy. Interrupting the user with a modal here made
      // them force-quit mid-init, which only made things worse. Surface the
      // state quietly; a GENUINE, persistent failure is still reported by the
      // (non-modal) startup watchdog after five minutes.
      Q_UNUSED(dir);
      qWarning() << "Daemon exited before RPC came up, code:" << exitCode
                 << "(retries exhausted; ConnectionManager keeps trying, "
                    "watchdog will surface a persistent failure)";
      if (lblConnectionStatus_) {
        lblConnectionStatus_->setText(tr("Starting daemon…"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
      }
      btnStartDaemon_->setVisible(true);
      btnStopDaemon_->setVisible(false);
    });
  }
  daemonStopRequested_ = false;

  QStringList args = {
    QString("--datadir=%1").arg(datadir),
    QStringLiteral("--lightning.oracles.enable=0")
  };
  args << dinero::qt::daemonLifetimeArgs();
  args << "--listen" << "--p2pport" << QString::number(kDineroMainnetP2PPort)
       << "--rpc" << "--rpcport" << "20998";
  if (allowPortMapping) {
    args << "--portmap=auto";
  }
  // The Swap tab's "Enable swaps" switch.
  args << SwapLaunchPolicy::daemonArgs(QSettings().value(SwapLaunchPolicy::enabledKey(), false).toBool(),
                                        QSettings().value(SwapLaunchPolicy::bitcoinWalletKey(), false).toBool(),
                                        QSettings().value(SwapLaunchPolicy::discoveredKey()).toString());
  args << "-addnode=173.249.200.59:20999";
  args << "-addnode=172.93.167.32:20999";
  args << "-addnode=92.118.190.62:20999";

  qDebug() << "Starting daemon:" << dinerodPath << args << "showFeedback=" << showFeedback
           << "openLogWindow=" << openLogWindow;

  QString outputError;
  if (!dinero::qt::configureDaemonOutput(daemonProcess_, datadir, &outputError)) {
    suppressErrorDialogs_ = false;
    qWarning() << "Cannot configure daemon output:" << outputError;
    if (showFeedback) {
      QMessageBox::critical(this, tr("Start Failed"), outputError);
    }
    return false;
  }

  daemonProcess_->start(dinerodPath, args);

  if (!daemonProcess_->waitForStarted(3000)) {
    suppressErrorDialogs_ = false;
    qWarning() << "Failed to start daemon:" << daemonProcess_->errorString();
    if (showFeedback) {
      QMessageBox::critical(this, tr("Start Failed"),
        "Failed to start daemon:\n\n" + daemonProcess_->errorString());
    }
    return false;
  }

  btnStartDaemon_->setVisible(false);
  btnStopDaemon_->setVisible(true);
  lblConnectionStatus_->setText(tr("Starting daemon..."));
  lblConnectionStatus_->setStyleSheet(headerPillStyle());

  if (openLogWindow) {
    QString terminalCmd;
#ifdef Q_OS_MAC
    const QString debugLog = dinero::qt::daemonOutputLogPath(datadir);
    terminalCmd = QString("osascript -e 'tell application \"Terminal\" to do script \"echo \\\"Dinero Daemon Output\\\"; echo \\\"===================\\\"; tail -f %1\"'").arg(debugLog);
#else
    const QString debugLog = dinero::qt::daemonOutputLogPath(datadir);
    terminalCmd = QString("xterm -e 'tail -f %1' &").arg(debugLog);
#endif
    QProcess::startDetached("/bin/sh", QStringList() << "-c" << terminalCmd);
  }

  if (showFeedback) {
    const QString startedMessage = openLogWindow
      ? QStringLiteral("Dinerod daemon started successfully!\n\n"
                       "Terminal window opened showing daemon output.\n"
                       "Waiting for RPC to become available...")
      : QStringLiteral("Dinerod daemon started successfully!\n\n"
                       "Waiting for RPC to become available...");
    QMessageBox::information(this, tr("Daemon Started"), startedMessage);
  }

  // Wait longer for daemon to create cookie and start RPC server
  QTimer::singleShot(5000, this, [this, datadir, showFeedback]() {
    const QString cookiePath = datadir + "/.cookie";
    int attempts = 0;
    while (attempts < 10 && !QFile::exists(cookiePath)) {
      QThread::msleep(500);
      attempts++;
    }

    if (QFile::exists(cookiePath)) {
      rpc_->loadCookie();
#ifdef DIN_EXPERIMENTAL_FEATURES
      ws_->loadCookie();
#endif
      qDebug() << "✅ Reloaded cookie after daemon start";
      connectionMgr_->connectToDaemon();
      btnStartDaemon_->setVisible(false);
      btnStopDaemon_->setVisible(true);
    } else {
      qWarning() << "⚠️ Cookie file not created yet after 5 seconds";
      if (lblConnectionStatus_) {
        lblConnectionStatus_->setText(tr("Daemon started, waiting for RPC"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
      }
      if (showFeedback) {
        QMessageBox::warning(this, tr("Daemon Started"),
          tr("Daemon started but RPC not ready yet.\n\n"
          "Wait a few more seconds and click 'Reconnect' if needed."));
      }
    }

    refresh();
#ifdef DIN_EXPERIMENTAL_FEATURES
    ws_->connectToServer();
#endif

    QTimer::singleShot(10000, this, [this]() {
      suppressErrorDialogs_ = false;
      qDebug() << "✅ Error dialogs re-enabled after daemon startup";
    });
  });

  return true;
}

void MainWindow::onStartDaemon() {
  daemonLaunchRetries_ = 0;  // fresh user-initiated start — full retry budget
  startDaemonWithOptions(true, true);
}

void MainWindow::onStopDaemon() {
  auto reply = QMessageBox::question(this, tr("Stop Daemon"),
    tr("Are you sure you want to stop the daemon?\n\n"
    "This will:\n"
    "• Request the local dinerod for this wallet datadir to stop\n"
    "• Unlock database files\n"
    "• Disconnect GUI from blockchain\n\n"
    "Continue?"),
    QMessageBox::Yes | QMessageBox::No);

  if (reply != QMessageBox::Yes) {
    return;
  }

  // #295: user-requested stop — keep the unexpected-exit dialog quiet.
  daemonStopRequested_ = true;

  stopLocalStratumServer();

  const QString datadir = rpc_->datadir();
  auto resolveCliPath = []() -> QString {
    const QString appDir = QCoreApplication::applicationDirPath();
    QString cliPath;
#ifdef Q_OS_MAC
    cliPath = QDir(appDir).absoluteFilePath("../Resources/dinero-cli");
    if (!QFile::exists(cliPath)) cliPath = QDir(appDir).absoluteFilePath("dinero-cli");
    if (!QFile::exists(cliPath)) cliPath = QDir(appDir).absoluteFilePath("../dinero-cli");
    if (!QFile::exists(cliPath)) cliPath = QDir(appDir).absoluteFilePath("../../dinero-cli");
    if (!QFile::exists(cliPath)) cliPath = QStandardPaths::findExecutable("dinero-cli");
#elif defined(Q_OS_WIN)
    cliPath = QDir(appDir).absoluteFilePath("dinero-cli.exe");
    if (!QFile::exists(cliPath)) cliPath = QDir(appDir).absoluteFilePath("../dinero-cli.exe");
    if (!QFile::exists(cliPath)) cliPath = QStandardPaths::findExecutable("dinero-cli.exe");
#else
    cliPath = QDir(appDir).absoluteFilePath("dinero-cli");
    if (!QFile::exists(cliPath)) cliPath = QDir(appDir).absoluteFilePath("../dinero-cli");
    if (!QFile::exists(cliPath)) cliPath = QStandardPaths::findExecutable("dinero-cli");
#endif
    return cliPath;
  };

  bool stopRequested = false;
  const QString cliPath = resolveCliPath();
  if (!cliPath.isEmpty() && QFile::exists(cliPath) && !datadir.isEmpty()) {
    QProcess stopProcess;
    stopProcess.start(cliPath, QStringList() << QString("--datadir=%1").arg(datadir) << "stop");
    if (stopProcess.waitForFinished(15000) &&
        stopProcess.exitStatus() == QProcess::NormalExit &&
        stopProcess.exitCode() == 0) {
      stopRequested = true;
    } else {
      qWarning() << "Scoped daemon stop via dinero-cli failed:" << stopProcess.errorString()
                 << stopProcess.readAllStandardError();
    }
  }

  if (!stopRequested) {
    // Best-effort fallback for older/bundled setups where dinero-cli may not be present.
    rpc_->call("daemon.stop", QJsonArray());
    QThread::msleep(1000);
  }

  // Disconnect ConnectionManager after we've sent the stop request.
  connectionMgr_->disconnectFromDaemon();

  // Stop GUI-managed wrapper process (if any)
  dinero::qt::stopDaemonOrKill(daemonProcess_);

  // Update GUI state
  btnStartDaemon_->setVisible(true);
  btnStopDaemon_->setVisible(false);
  lblConnectionStatus_->setText(tr("Daemon stopped"));
  lblConnectionStatus_->setStyleSheet(headerPillStyle());

  QMessageBox::information(this, tr("Daemon Stopped"),
    tr("All daemon processes stopped\n\n"
    "Database files unlocked.\n"
    "Click 'Start Daemon' when ready to restart."));
}

void MainWindow::detectExistingDaemon() {
  // Intelligent daemon state detection on startup
  // Try to connect via RPC to see if daemon is already running
  
  QNetworkAccessManager* nam = new QNetworkAccessManager(this);
  QNetworkRequest request(QUrl("http://127.0.0.1:20998/"));
  request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
  
  // Read cookie for authentication
  const QString cookiePath = QDir(rpc_->datadir()).filePath(".cookie");
  QFile cookieFile(cookiePath);
  QString authHeader = "";
  if (cookieFile.open(QIODevice::ReadOnly)) {
    QString cookie = cookieFile.readAll().trimmed();
    authHeader = "Basic " + cookie.toUtf8().toBase64();
    cookieFile.close();
    request.setRawHeader("Authorization", authHeader.toUtf8());
  }
  
  // Send simple getblockcount request
  QJsonObject rpcRequest;
  rpcRequest["jsonrpc"] = "1.0";
  rpcRequest["id"] = "detect_daemon";
  rpcRequest["method"] = "getblockcount";
  rpcRequest["params"] = QJsonArray();
  
  QJsonDocument doc(rpcRequest);
  QByteArray data = doc.toJson();
  
  QNetworkReply* reply = nam->post(request, data);
  
  // Use QPointer to safely track reply lifetime (prevents crash if deleted)
  QPointer<QNetworkReply> replyPtr(reply);
  QPointer<QNetworkAccessManager> namPtr(nam);
  
  // Handle response
  connect(reply, &QNetworkReply::finished, this, [this, replyPtr, namPtr]() {
    // Check if reply still exists (might be deleted by timeout)
    if (!replyPtr) return;
    
    bool daemonRunning = false;
    
    if (replyPtr->error() == QNetworkReply::NoError) {
      // Daemon is running and responded
      daemonRunning = true;
    }
    
    // Update button states based on detection
    if (daemonRunning) {
      // Daemon is already running - show Stop button
      btnStartDaemon_->setVisible(false);
      btnStopDaemon_->setVisible(true);
      lblConnectionStatus_->setText(tr("Daemon running"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
    } else {
      // Daemon is not running - show Start button
      btnStartDaemon_->setVisible(true);
      btnStopDaemon_->setVisible(false);
      lblConnectionStatus_->setText(tr("Daemon not running"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
    }
    
    replyPtr->deleteLater();
    if (namPtr) namPtr->deleteLater();
  });
  
  // Set timeout for detection (use QPointer to avoid crash on deleted reply)
  QTimer::singleShot(2000, this, [replyPtr, namPtr]() {
    // Safely check if reply still exists before calling isRunning()
    if (replyPtr && replyPtr->isRunning()) {
      replyPtr->abort();
    }
  });
}

void MainWindow::onUnlockWallet() {
  bool ok;
  QString password = QInputDialog::getText(this, "Unlock Wallet",
    "Enter wallet password:", QLineEdit::Password, "", &ok);
  if (ok) unlockWallet(password);
}

void MainWindow::unlockWallet(const QString& password, bool quiet) {
  if (!password.isEmpty()) {
    auto isNotEncryptedError = [](const QString& rawError) -> bool {
      QString error = rawError.trimmed();
      const QString failedPrefix = "failed to unlock wallet:";
      if (error.toLower().startsWith(failedPrefix)) {
        error = error.mid(failedPrefix.size()).trimmed();
      }
      return error.toLower().contains("not encrypted");
    };

    auto buildUnlockErrorMessage = [](const QString& rawError) -> QString {
      QString error = rawError.trimmed();
      const QString failedPrefix = "failed to unlock wallet:";
      if (error.toLower().startsWith(failedPrefix)) {
        error = error.mid(failedPrefix.size()).trimmed();
      }

      const QString lower = error.toLower();
      if (lower.contains("invalid passphrase") ||
          lower.contains("invalid password") ||
          lower.contains("wrong password") ||
          lower.contains("incorrect password")) {
        return "Wrong password!\n\nThe password you entered is incorrect.\nPlease try again.";
      }
      if (lower.contains("not encrypted")) {
        return "Wallet is not encrypted.\n\nYou don't need a password to unlock an unencrypted wallet.\nConsider encrypting your wallet for security!";
      }
      if (lower.contains("no hd wallet")) {
        return "No wallet found!\n\nPlease create a new wallet or restore from seed phrase first.";
      }
      return "Failed to unlock wallet:\n\n" + error;
    };

    // Show unlocking spinner state
    btnWalletLock_->setEnabled(false);
    btnWalletLock_->setText(tr("Unlocking..."));
    btnWalletLock_->setStyleSheet(chromeButtonStyle());

    auto resultConn = std::make_shared<QMetaObject::Connection>();
    auto errorConn = std::make_shared<QMetaObject::Connection>();

    // Wait for wallet.unlock response only. Do not use SingleShotConnection:
    // unrelated RPC calls can arrive first and consume the callback.
    *resultConn = connect(rpc_, &RpcClient::rpcResult, this,
      [this, quiet, isNotEncryptedError, buildUnlockErrorMessage, resultConn, errorConn](const QString& method, const QJsonValue& result) {
        if (method != "wallet.unlock") return;
        QObject::disconnect(*resultConn);
        QObject::disconnect(*errorConn);

        // Re-enable button
        btnWalletLock_->setEnabled(true);

        // Check if result contains an error
        if (result.isObject() && result.toObject().contains("error")) {
          const QJsonValue rawErrorValue = result.toObject().value("error");
          QString error;
          if (rawErrorValue.isString()) {
            error = rawErrorValue.toString();
          } else if (rawErrorValue.isObject()) {
            error = rawErrorValue.toObject().value("message").toString("Unknown error");
          } else {
            error = "Unknown error";
          }
          if (isNotEncryptedError(error)) {
            walletUnlocked_ = true;
            unlockSecondsRemaining_ = 0;
            unlockCountdownTimer_->stop();
            updateWalletLockDisplay();
            btnWalletLock_->setToolTip(tr("Wallet is not encrypted. Encrypt wallet for stronger security."));
            updateWalletUIState();
            QMessageBox::information(this, tr("Wallet Unencrypted"),
              tr("Wallet is not encrypted.\n\n"
              "No unlock is required.\n"
              "Use Encrypt Wallet to protect private keys."));
          } else {
            QMessageBox::critical(this, tr("Unlock Failed"), buildUnlockErrorMessage(error));

            // Reset to locked state UI
            walletUnlocked_ = false;
            updateWalletLockDisplay();
          }

        } else {
          // SUCCESS: Wallet unlocked
          walletUnlocked_ = true;
          const bool restoringHistory = walletRecoveryUnlockNeeded_;
          if (restoringHistory) {
            lblConnectionStatus_->setText(tr("Wallet selected; history recovering"));
            showWalletBalanceUnavailable();
          }

          // Use the same one-hour timeout as the daemon unlock request.
          unlockSecondsRemaining_ = kWalletUnlockTimeoutSeconds;
          unlockCountdownTimer_->start(1000);  // Tick every second

          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet unlocked. Click to lock and secure private keys."));

          // Update all wallet-dependent UI
          updateWalletUIState();

          if (!quiet) QMessageBox::information(this, tr("Success"), restoringHistory
            ? "Wallet unlocked. History recovery is continuing. Sending will resume when the balance is current."
            : "Wallet unlocked successfully!\n\n"
              "• Taproot signing is now enabled\n"
              "• Wallet will auto-lock in 1 hour\n"
              "• You can now spend P2TR outputs and sign transactions");
        }
      });

    *errorConn = connect(rpc_, &RpcClient::rpcError, this,
      [this, isNotEncryptedError, buildUnlockErrorMessage, resultConn, errorConn](const QString& method, int code, const QString& message) {
        Q_UNUSED(code);
        if (method != "wallet.unlock") return;
        QObject::disconnect(*resultConn);
        QObject::disconnect(*errorConn);

        // Re-enable button
        btnWalletLock_->setEnabled(true);

        if (isNotEncryptedError(message)) {
          walletUnlocked_ = true;
          unlockSecondsRemaining_ = 0;
          unlockCountdownTimer_->stop();
          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet is not encrypted. Encrypt wallet for stronger security."));
          QMessageBox::information(this, tr("Wallet Unencrypted"),
            tr("Wallet is not encrypted.\n\n"
            "No unlock is required.\n"
            "Use Encrypt Wallet to protect private keys."));
        } else {
          QMessageBox::critical(this, tr("Unlock Failed"), buildUnlockErrorMessage(message));

          // Reset to locked state UI
          walletUnlocked_ = false;
          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet locked. Click to unlock for Taproot signing."));
        }

        updateWalletUIState();
      });

    rpc_->walletUnlock(password, kWalletUnlockTimeoutSeconds);
  }
}

void MainWindow::onWalletLockToggle() {
  // Single toggle button: calls unlock if locked, lock if unlocked
  if (walletUnlocked_) {
    onLockWallet();
  } else {
    onUnlockWallet();
  }
}

void MainWindow::onLockWallet() {
  rpc_->walletLock();

  // Stop countdown timer
  unlockCountdownTimer_->stop();
  unlockSecondsRemaining_ = 0;

  walletUnlocked_ = false;

  // Update button to show locked state
  updateWalletLockDisplay();
  btnWalletLock_->setToolTip(tr("Wallet locked. Click to unlock for Taproot signing."));

  // Update all wallet-dependent UI
  updateWalletUIState();

  QTimer::singleShot(0, this, [this]() {
    QMessageBox::information(this, tr("Locked"),
      tr("Wallet locked successfully!\n\n"
      "• Taproot signing is now disabled\n"
      "• Private keys are secured\n"
      "• Unlock to spend or sign transactions"));
  });
}

void MainWindow::onUnlockCountdownTick() {
  if (!walletUnlocked_ || unlockSecondsRemaining_ <= 0) {
    unlockCountdownTimer_->stop();
    return;
  }

  unlockSecondsRemaining_--;

  if (unlockSecondsRemaining_ > 0) {
    updateWalletLockDisplay();
  } else {
    // Timer expired - defer auto-lock out of the timer callback to avoid Qt reentrancy crash
    unlockCountdownTimer_->stop();
    QTimer::singleShot(0, this, &MainWindow::onLockWallet);
  }
}

void MainWindow::onRenameSelectedWallet() {
  if (!rpc_ || !cmbWalletSelector_) return;
  const QString oldName = cmbWalletSelector_->currentText().trimmed();
  if (oldName.isEmpty() || oldName == currentWalletName_) return;

  // Journals of operations still in progress are kept under the wallet name;
  // finishing them first means none of them has to move.
  QSettings settings;
  const auto pending = dinero::qt::PendingWalletOperations(settings, rpc_->datadir(), oldName);
  if (!pending.isEmpty()) {
    QStringList what;
    for (const auto op : pending) {
      switch (op) {
      case dinero::qt::PendingWalletOperation::VaultWithdrawal: what << tr("a vault withdrawal"); break;
      case dinero::qt::PendingWalletOperation::PrivateTransfer: what << tr("a private transfer"); break;
      case dinero::qt::PendingWalletOperation::ShieldOrUnshield: what << tr("a shield or unshield"); break;
      case dinero::qt::PendingWalletOperation::PrivateCovenant: what << tr("a private covenant operation"); break;
      }
    }
    QMessageBox::information(this, tr("Rename Wallet"),
        tr("Wallet '%1' still has an operation in progress: %2. Open the wallet and let it finish "
           "(or cancel it) before renaming the wallet.").arg(oldName, what.join(QStringLiteral(", "))));
    return;
  }

  bool ok = false;
  const QString typed = QInputDialog::getText(this, tr("Rename Wallet"),
      tr("New name for wallet '%1':").arg(oldName), QLineEdit::Normal, oldName, &ok);
  if (!ok) return;
  QString newName;
  const QString error = validateWalletNameInput(typed, &newName);
  if (!error.isEmpty()) {
    QMessageBox::warning(this, tr("Rename Wallet"), error);
    return;
  }
  if (newName == oldName) return;
  rpc_->call("wallet.rename", QJsonArray{oldName, newName});
}

void MainWindow::handleWalletRenamed(const QJsonObject& result) {
  const QString oldName = result.value("old_name").toString();
  const QString newName = result.value("name").toString();  // the name the node stored
  if (oldName.isEmpty() || newName.isEmpty()) return;

  QSettings settings;
  const QStringList failed =
      dinero::qt::MoveWalletScopedState(settings, rpc_ ? rpc_->datadir() : QString(), oldName, newName);

  if (cmbWalletSelector_) {
    const int idx = cmbWalletSelector_->findText(oldName);
    if (idx >= 0) {
      const QSignalBlocker block(cmbWalletSelector_);
      cmbWalletSelector_->setItemText(idx, newName);
      cmbWalletSelector_->setCurrentIndex(idx);
    }
  }
  updateWalletSwitcherState();
  if (rpc_) rpc_->call("wallet.listwallets", QJsonArray());

  if (!failed.isEmpty()) {
    QMessageBox::warning(this, tr("Rename Wallet"),
        tr("Wallet '%1' is now named '%2', but some of its records in this app could not be moved: %3")
            .arg(oldName, newName, failed.join(QStringLiteral(", "))));
  }
}

void MainWindow::updateWalletFingerprintLabel() {
  if (!lblWalletFingerprint_) return;
  // The selected wallet; with one wallet (no selector) the open one.
  QString wallet = (!singleWalletMode_ && cmbWalletSelector_) ? cmbWalletSelector_->currentText().trimmed()
                                                              : currentWalletName_;
  if (wallet.isEmpty()) wallet = currentWalletName_;
  if (wallet.isEmpty()) {
    lblWalletFingerprint_->clear();
    lblWalletFingerprint_->setVisible(false);
    return;
  }
  const QString fingerprint = walletFingerprints_.value(wallet);
  lblWalletFingerprint_->setVisible(true);
  if (fingerprint.isEmpty()) {
    lblWalletFingerprint_->setText(tr("Fingerprint —"));
    lblWalletFingerprint_->setToolTip(tr("Open and unlock wallet '%1' once to show its fingerprint.").arg(wallet));
  } else {
    lblWalletFingerprint_->setText(tr("Fingerprint %1").arg(fingerprint));
    lblWalletFingerprint_->setToolTip(tr("Fingerprint of wallet '%1'. It comes from the wallet's recovery words "
                                         "(and its extra passphrase, if it has one), so this wallet shows the same "
                                         "fingerprint on every device, whatever its name there.").arg(wallet));
  }
}

void MainWindow::updateWalletLockDisplay() {
  if (!walletLockState_) return;
  const bool active = !currentWalletName_.isEmpty() && !walletSwitchInFlight_;
  const bool selected = active && (singleWalletMode_ || !cmbWalletSelector_ ||
      cmbWalletSelector_->currentText().trimmed() == currentWalletName_);
  walletLockState_->setVisible(selected);
  btnWalletLock_->setVisible(selected);
  QString state = walletUnlocked_ ? tr("Unlocked") : tr("Locked");
  if (walletUnlocked_ && unlockSecondsRemaining_ > 0) {
    state += QStringLiteral("  %1:%2")
        .arg(unlockSecondsRemaining_ / 60, 2, 10, QChar('0'))
        .arg(unlockSecondsRemaining_ % 60, 2, 10, QChar('0'));
  }
  walletLockState_->setText(state);
  if (walletLockState_->property("unlocked").isNull() ||
      walletLockState_->property("unlocked").toBool() != walletUnlocked_) {
    walletLockState_->setProperty("unlocked", walletUnlocked_);
    walletLockState_->setStyleSheet(walletUnlocked_
      ? "QLabel {color:#80d9b2; background:#193b32; padding:3px 9px; border-radius:6px; font-weight:600;}"
      : "QLabel {color:#f6ba7c; background:#3d3026; padding:3px 9px; border-radius:6px; font-weight:600;}");
  }
  btnWalletLock_->setText(walletUnlocked_ ? tr("Lock Wallet") : tr("Unlock Wallet"));
}

void MainWindow::updateWalletSwitcherState() {
  updateWalletFingerprintLabel();
  if (!cmbWalletSelector_ || !btnLoadWallet_) {
    return;
  }

  updateWalletLockDisplay();
  if (singleWalletMode_) {
    cmbWalletSelector_->setVisible(false);
    btnLoadWallet_->setVisible(false);
    if (btnRenameWallet_) btnRenameWallet_->setVisible(false);
    return;
  }

  // The node renames only a wallet that is not open.
  if (btnRenameWallet_) {
    const QString selected = cmbWalletSelector_->currentText().trimmed();
    const bool renamable = !walletSwitchInFlight_ && !selected.isEmpty() && selected != currentWalletName_;
    btnRenameWallet_->setEnabled(renamable);
    btnRenameWallet_->setToolTip(selected.isEmpty() ? tr("Select a wallet to rename")
        : renamable ? tr("Rename wallet '%1'").arg(selected)
                    : tr("Open another wallet to rename '%1'").arg(selected));
  }

  // The lock action already unlocks the active wallet. A second Unlock
  // button here used to remain clickable even during a rescan.
  const bool selectedActive = !currentWalletName_.isEmpty() &&
      cmbWalletSelector_->currentText().trimmed() == currentWalletName_;
  btnLoadWallet_->setVisible(walletSwitchInFlight_ || !selectedActive || walletUnlocked_);
  if (walletSwitchInFlight_) {
    cmbWalletSelector_->setEnabled(false);
    btnLoadWallet_->setEnabled(false);
    btnLoadWallet_->setText(tr("Switching..."));
    btnLoadWallet_->setToolTip(tr("Switching active wallet..."));
    return;
  }

  const bool hasEntries = cmbWalletSelector_->count() > 0;
  const QString selectedWallet = cmbWalletSelector_->currentText().trimmed();
  const bool hasSelection = hasEntries && !selectedWallet.isEmpty();

  cmbWalletSelector_->setEnabled(hasEntries);
  btnLoadWallet_->setEnabled(hasSelection);

  if (!hasEntries) {
    btnLoadWallet_->setText(tr("Open Wallet"));
    btnLoadWallet_->setToolTip(tr("No wallets found"));
  } else if (!hasSelection) {
    btnLoadWallet_->setText(tr("Open Wallet"));
    btnLoadWallet_->setToolTip(tr("Select a wallet to load"));
  } else if (!currentWalletName_.isEmpty() && selectedWallet == currentWalletName_) {
    // Re-opening the active wallet makes the daemon close it and open a new,
    // LOCKED session, discarding the user's unlock (and restarting any v3
    // enrollment that waits for it). Offer unlock/refresh instead.
    btnLoadWallet_->setText(walletUnlocked_ ? tr("Refresh Wallet") : tr("Unlock Wallet"));
    btnLoadWallet_->setToolTip(walletUnlocked_
      ? QString("Refresh wallet '%1'").arg(selectedWallet)
      : QString("Unlock wallet '%1'").arg(selectedWallet));
  } else if (currentWalletName_.isEmpty()) {
    btnLoadWallet_->setText(tr("Open Wallet"));
    btnLoadWallet_->setToolTip(QString("Open wallet '%1'").arg(selectedWallet));
  } else {
    btnLoadWallet_->setText(tr("Switch Wallet"));
    btnLoadWallet_->setToolTip(QString("Switch from '%1' to '%2'")
      .arg(currentWalletName_, selectedWallet));
  }
}

bool MainWindow::shouldIgnoreWalletScopedResult(const QString& method) const {
  if (!walletSwitchInFlight_) {
    return false;
  }

  static const QSet<QString> walletScopedMethods = {
    QStringLiteral("wallet.getbalance"),
    QStringLiteral("recovery.balance"),
    QStringLiteral("wallet.shieldedbalance"),
    QStringLiteral("wallet.listaddresses"),
    QStringLiteral("wallet.listunspent"),
    QStringLiteral("sendmax.coins"),
    QStringLiteral("wallet.listtransactions"),
    QStringLiteral("wallet.getsyncstatus"),
    QStringLiteral("wallet.getreorginfo"),
    QStringLiteral("wallet.rescanblockchain"),
    QStringLiteral("wallet.getinfo"),
    QStringLiteral("getwalletinfo"),
    QStringLiteral("wallet.getwalletinfo"),
    QStringLiteral("wallet.getrestorestatus"),
    QStringLiteral("mining.getaddress"),
  };

  return walletScopedMethods.contains(method);
}

void MainWindow::bindWalletScopedState(const QString& walletName) {
  if (privateCovenantWidget_) privateCovenantWidget_->setWalletScope(walletName);
  if (txTracker_) {
    txTracker_->setWalletScope(walletName);
  }

  if (bannerQueue_) {
    bannerQueue_->setWalletScope(walletName);
    if (!walletName.isEmpty()) {
      bannerQueue_->replayOnStartup();
    }
  }

  if (shieldedWidget_) {
    shieldedWidget_->setWalletScope(walletName);
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
    if (orchardWidget_) orchardWidget_->setWalletScope(walletName);
#endif
  }

  if (vaultPanel_) {
    vaultPanel_->setWalletScope(walletName);
  }
}

void MainWindow::clearWalletScopedUiState() {
  checkingRecoveredHistory_ = recoveredProfile_;
  recoveryStatusPending_ = recoveryBalancePending_ = false;
  if (desktop_) desktop_->walletChanged();
  ++miningRewardsScopeGeneration_;
  miningRewardsRequestedAtMs_ = 0;
  miningRewardsRequestedHeight_ = -1;
  showMiningRewardsUnavailable();
  recentPaymentsRequestedAtMs_ = 0;
  recentPaymentsRequestedHeight_ = -1;
  for (auto* cell : std::as_const(recentPaymentCells_)) cell->hide();
  if (lblRecentPayments_) lblRecentPayments_->setText(tr("Waiting for your wallet"));
  if (networkPulse_) networkPulse_->ribbon()->setRewards({});
  forgetWalletCatchUp(true);
  walletBalanceAccepted_ = false;
  walletBalanceUnavailable_ = false;
  walletStaleFromCatchUp_ = false;
  walletRecoveryUnlockNeeded_ = false;
  walletBalanceVerifiedAtMs_ = 0;
  walletSendReady_ = false;
  walletTransparentV3SendReady_ = false;
  walletIsOld_ = false;
  legacyShieldedBalanceUnsupported_ = false;
  walletSendUnavailableReason_ = "Waiting for the selected wallet balance";
  if (recoveryReminder_) recoveryReminder_->setVisible(false);
  if (setAsideNotice_) setAsideNotice_->setVisible(false);
  setAsideSeenKey_.clear();
  setAsideNoticeKnownFor_.clear();
  setAsideAskedFor_.clear();
  if (lblRestoreRecovery_) lblRestoreRecovery_->setVisible(false);
  restoreStatusUnfinished_ = false;
  if (btnSend_) btnSend_->setEnabled(false);
  if (privateCovenantWidget_) privateCovenantWidget_->setWalletScope({});
  paymentRecipientDraft_.clear(); paymentAmountDraft_.clear();
  covenantRecipientDraft_.clear(); covenantAmountDraft_.clear();
  if (edtRecipient_) edtRecipient_->clear();
  if (edtAmount_) edtAmount_->clear();
  if (tblAddresses_) {
    tblAddresses_->setRowCount(0);
  }
  if (lblAddressListStatus_) lblAddressListStatus_->setVisible(false);
  if (tblTransactions_) {
    tblTransactions_->setRowCount(0);
  }
  if (lblTransactionListStatus_) lblTransactionListStatus_->setVisible(false);
  if (tblUTXOs_) tblUTXOs_->setRowCount(0);
  cachedUtxos_ = {};
  currentUtxoPage_ = 0;
  utxoRequestPending_ = false;
  cachedUtxoCount_ = 0;
  if (btnConsolidate_) {
    btnConsolidate_->setVisible(false);
  }
  if (lblBalance_) {
    lblBalance_->setText(tr("Loading..."));
  }
  cachedTransparentBalance_ = 0.0;
  cachedP2mrBalance_ = 0.0;
  cachedShieldedBalance_ = 0.0;
  cachedOrchard_.reset();  // the previous wallet's Orchard money is never shown for this one
  historyCount_ = 200;
  pendingPublicText_.clear();
  cachedMiningBalance_ = 0.0;
  if (edtAddress_) {
    edtAddress_->clear();
  }
  if (edtMiningAddress_) {
    edtMiningAddress_->clear();
  }
  if (edtRecipient_) {
    edtRecipient_->clear();
  }
  if (edtAmount_) {
    edtAmount_->clear();
  }
  if (edtFee_) {
    edtFee_->clear();
  }
  if (txtSendResult_) {
    txtSendResult_->clear();
  }
  if (lblTotalWalletBalance_) {
    lblTotalWalletBalance_->setText(tr("Loading..."));
  }
  updateWalletBalanceDisplay();
  if (lblSendStatus_) {
    lblSendStatus_->setText(tr("Select or unlock a wallet to send transactions"));
    lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
  }
  if (tblContracts_) {
    tblContracts_->setRowCount(0);
  }
  if (lblContractsSummary_) {
    lblContractsSummary_->setText(tr("Loading..."));
  }
  if (hardwareWalletWidget_) {
    hardwareWalletWidget_->clearWalletState();
  }
  if (dpiWidget_) {
    dpiWidget_->clearWalletState();
  }
  updateWalletAddressModeUi();
  updateReceiveModeUi();
  updateSendModeUi();
}

void MainWindow::refreshWalletMiningAddress() {
  if (edtMiningAddress_) {
    edtMiningAddress_->clear();
  }

  if (!currentWalletName_.isEmpty()) {
    rpc_->call("mining.getaddress", QJsonArray());
  }
}

void MainWindow::onLoadSelectedWallet() {
  if (!cmbWalletSelector_ || !btnLoadWallet_) {
    return;
  }

  if (walletSwitchInFlight_) {
    return;
  }

  // Block wallet switch while a send is in-flight (change reservation active)
  if (!activeReservationId_.isEmpty() || sendSubmissionPending_ || (privateCovenantWidget_ && privateCovenantWidget_->submissionPending())) {
    QMessageBox::warning(this, tr("Wallet Switch Blocked"),
        tr("A send is in progress. Wait for it to complete before switching wallets."));
    return;
  }

  const QString walletName = cmbWalletSelector_->currentText().trimmed();
  if (walletName.isEmpty()) {
    QMessageBox::warning(this, tr("Wallet Selection"), tr("Select a wallet to load first."));
    return;
  }

  // Never wallet.open the wallet that is already active: the daemon closes
  // it and reopens it locked in a new session (issue #939).
  if (!currentWalletName_.isEmpty() && walletName == currentWalletName_) {
    if (!walletUnlocked_) {
      onUnlockWallet();
      return;
    }
    checkRescanStatus();
    requestWalletBalance();
    rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});
    rpc_->call("wallet.listunspent", QJsonArray());
    loadTransactionHistory();
    return;
  }

  walletSwitchInFlight_ = true;
  pendingWalletOpenName_ = walletName;
  confirmedWalletOpenName_.clear();
  confirmedWalletOpenUnlocked_ = false;
  updateWalletSwitcherState();
  clearWalletScopedUiState();
  if (changeAddrMgr_) {
    changeAddrMgr_->setWalletIdentityKey(QString());
  }

  const bool switchingWallet = !currentWalletName_.isEmpty() && currentWalletName_ != walletName;
  lblConnectionStatus_->setText(switchingWallet ? "Switching wallet" : "Loading wallet");
  lblConnectionStatus_->setStyleSheet(headerPillStyle());
  lblConnectionStatus_->setToolTip(
    switchingWallet
      ? QString("Switching from '%1' to '%2'").arg(currentWalletName_, walletName)
      : QString("Loading wallet: %1").arg(walletName)
  );

  rpc_->call("wallet.open", QJsonArray{walletName});
}

void MainWindow::finishConfirmedWalletSwitchWithoutBalance(const QString& reason) {
  // wallet.getinfo includes a financial read. It can refuse while a selected
  // wallet is catching up, even though wallet.open already switched the
  // daemon. Bind only from that named wallet.open success, never from a stale
  // getinfo error or a locally selected combo-box value.
  if (!walletSwitchInFlight_ || confirmedWalletOpenName_.isEmpty() ||
      confirmedWalletOpenName_ != pendingWalletOpenName_) return;

  const QString walletName = confirmedWalletOpenName_;
  // The daemon's unlock-required refusal is authoritative over the open reply.
  const bool unlocked = confirmedWalletOpenUnlocked_ && !isWalletUnlockRequiredRefusal(reason);
  const bool unlockForRecovery = isWalletUnlockRequiredRefusal(reason) || (!unlocked &&
      reason.contains("Legacy transparent wallet is catching up", Qt::CaseInsensitive));
  walletSwitchInFlight_ = false;
  pendingWalletOpenName_.clear();
  confirmedWalletOpenName_.clear();
  confirmedWalletOpenUnlocked_ = false;

  currentWalletName_ = walletName;
  lblWalletName_->setText(QString("Wallet: %1").arg(walletName));
  lblWalletName_->setStyleSheet(headerPillStyle());
  lblWalletName_->setToolTip(QString("Active wallet: %1").arg(walletName));
  walletUnlocked_ = unlocked;
  walletRescanning_ = false;
  unlockSecondsRemaining_ = 0;
  unlockCountdownTimer_->stop();
  activeReservationId_.clear();
  cachedPrimaryAddress_.clear();
  btnWalletLock_->setEnabled(true);
  updateWalletLockDisplay();

  clearWalletScopedUiState();
  bindWalletScopedState(walletName);
  // A restored wallet waiting for its unlock is bound here (its
  // wallet.getinfo refuses): its restore status still answers.
  rpc_->call("wallet.getrestorestatus", QJsonArray());
  refreshWalletMiningAddress();
  if (vaultPanel_) vaultPanel_->refresh();
  if (shieldedWidget_) shieldedWidget_->refresh();
  if (tblContracts_) refreshContractsList();
  walletRecoveryUnlockNeeded_ = unlockForRecovery;
  showWalletBalanceUnavailable();
  lblConnectionStatus_->setText(unlockForRecovery
      ? "Wallet selected; unlock to finish recovery"
      : "Wallet selected; balance syncing");
  lblConnectionStatus_->setStyleSheet(headerPillStyle());
  lblConnectionStatus_->setToolTip(QString("Active wallet: %1. %2").arg(walletName, reason));
}

void MainWindow::updateRestoreRecoveryNotice(const QJsonObject& walletInfo) {
  if (!lblRestoreRecovery_) return;
  // Only the selected wallet's answer; a reply from before a switch is stale.
  if (walletSwitchInFlight_ || currentWalletName_.isEmpty() ||
      walletInfo.value("walletname").toString() != currentWalletName_)
    return;
  const RestoreRecoveryNotice notice = restoreRecoveryNotice(walletInfo);
  restoreStatusUnfinished_ = !notice.text.isEmpty() && !notice.complete;
  if (notice.complete && !restoreCompleteShown_.contains(currentWalletName_)) {
    // A completed restore is said once: in the session it is first seen.
    QSettings settings;
    const QString seenKey = restoreCompleteSeenKey(currentWalletName_);
    if (settings.value(seenKey).toBool()) {
      lblRestoreRecovery_->setVisible(false);
      return;
    }
    settings.setValue(seenKey, true);
    restoreCompleteShown_.insert(currentWalletName_);
  }
  lblRestoreRecovery_->setText(notice.text);
  lblRestoreRecovery_->setStyleSheet(notice.warning
      ? "QLabel#walletRestoreRecovery { background: #3a2f12; border: 1px solid #b8860b; border-radius: 8px;"
        " color: #f3e3b0; padding: 8px; }"
      : "QLabel#walletRestoreRecovery { background: #20252c; border: 1px solid #343b45; border-radius: 8px;"
        " color: #e1e6ec; padding: 8px; }");
  lblRestoreRecovery_->setVisible(!notice.text.isEmpty());
}

void MainWindow::checkRescanStatus() {
  // Query wallet info to check if rescan is in progress and get wallet name
  rpc_->call("wallet.getinfo", QJsonArray{});
  askSetAsideNotice();

  auto walletInfoResultConn = std::make_shared<QMetaObject::Connection>();
  auto walletInfoErrorConn = std::make_shared<QMetaObject::Connection>();

  *walletInfoResultConn = connect(rpc_, &RpcClient::rpcResult, this,
      [this, walletInfoResultConn, walletInfoErrorConn](const QString& method, const QJsonValue& result) {
    if (method != "wallet.getinfo" || !result.isObject()) {
      return;
    }

      auto obj = result.toObject();
      // Ignore a pre-switch wallet.getinfo response that arrived after the
      // named wallet.open result. It cannot confirm the new selection.
      if (!obj.contains("error") && walletSwitchInFlight_ &&
          !pendingWalletOpenName_.isEmpty() &&
          obj.value("wallet_name").toString() != pendingWalletOpenName_) return;
      QObject::disconnect(*walletInfoResultConn);
      QObject::disconnect(*walletInfoErrorConn);
      if (obj.contains("error")) {
        finishConfirmedWalletSwitchWithoutBalance(obj.value("error").toString());
        return;
      }
      const bool unlocked = walletUnlockedFromRpc(obj);

      // Update wallet name and detect wallet switch
      QString walletName = obj.value("wallet_name").toString();
      bool walletSwitched = false;

      if (!walletName.isEmpty() && walletName != currentWalletName_) {
        // CRITICAL: Wallet changed - reset security state
        walletSwitched = true;
        currentWalletName_ = walletName;
        lblWalletName_->setText(QString("Wallet: %1").arg(walletName));
        lblWalletName_->setStyleSheet(headerPillStyle());
        lblWalletName_->setToolTip(QString("Active wallet: %1").arg(walletName));
      } else if (walletName.isEmpty() && !currentWalletName_.isEmpty()) {
        // Wallet unloaded
        walletSwitched = true;
        currentWalletName_.clear();
        lblWalletName_->setText(tr("Wallet: none"));
        lblWalletName_->setStyleSheet(headerPillStyle());
        lblWalletName_->setToolTip(tr("No wallet loaded. Create or restore a wallet to get started."));
      }

      if (!pendingWalletOpenName_.isEmpty() && walletName == pendingWalletOpenName_) {
        walletSwitchInFlight_ = false;
        pendingWalletOpenName_.clear();
        confirmedWalletOpenName_.clear();
        confirmedWalletOpenUnlocked_ = false;
        lblConnectionStatus_->setText(tr("Wallet loaded"));
        lblConnectionStatus_->setStyleSheet(headerPillStyle());
        lblConnectionStatus_->setToolTip(QString("Active wallet: %1").arg(walletName));
      }

      updateWalletSwitcherState();

      // SECURITY FIX: Reset unlock state when wallet changes
      // New wallet must be explicitly unlocked - never inherit unlock from previous wallet
      if (walletSwitched) {
        walletUnlocked_ = unlocked;
        unlockSecondsRemaining_ = 0;
        unlockCountdownTimer_->stop();
        activeReservationId_.clear();

        // Sync lock button with daemon-reported state for the newly active wallet.
        if (walletUnlocked_) {
          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet unlocked. Click to lock and secure private keys."));
        } else {
          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet locked. Click to unlock for Taproot signing."));
        }

        // Clear the old scope before binding the newly reported wallet.
        clearWalletScopedUiState();
        bindWalletScopedState(currentWalletName_);
        // Startup, a restart, or an open from the selector: the wallet's
        // restore status (interrupted, waiting for unlock, incomplete).
        if (!currentWalletName_.isEmpty()) rpc_->call("wallet.getrestorestatus", QJsonArray());
        refreshWalletMiningAddress();
        if (currentWalletName_.isEmpty() && changeAddrMgr_) {
          changeAddrMgr_->setWalletIdentityKey(QString());
        }

        // Poke wallet-scoped tabs that don't refresh from the
        // standard wallet.* RPC fanout. Without this they'd keep
        // displaying the previous wallet's data until their own
        // poll timers fire (6s for both Vault and Shielded). The
        // Contracts table is keyed off pendingContractsRefresh_,
        // so re-arm it explicitly here.
        if (vaultPanel_) {
          vaultPanel_->refresh();
        }
        if (shieldedWidget_) {
          shieldedWidget_->refresh();
        }
        if (tblContracts_) {
          refreshContractsList();
        }
      } else if (unlockSecondsRemaining_ <= 0 && walletUnlocked_ != unlocked) {
        // Keep UI aligned with daemon state when no local countdown session is active.
        walletUnlocked_ = unlocked;
        btnWalletLock_->setEnabled(true);  // ensure button isn't stuck in disabled "Unlocking..." state
        if (walletUnlocked_) {
          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet unlocked. Click to lock and secure private keys."));
        } else {
          updateWalletLockDisplay();
          btnWalletLock_->setToolTip(tr("Wallet locked. Click to unlock for Taproot signing."));
        }
      }

      // Check for scanning status
      bool wasRescanning = walletRescanning_;
      walletRescanning_ = obj.value("scanning").toBool(false);

      // Update button state based on rescan
      if (walletRescanning_) {
        btnWalletLock_->setEnabled(false);
        btnWalletLock_->setToolTip(tr("Wallet lock/unlock disabled during blockchain rescan"));
      } else if (!wasRescanning || !walletRescanning_) {
        btnWalletLock_->setEnabled(true);
        // Restore appropriate tooltip
        if (walletUnlocked_) {
          btnWalletLock_->setToolTip(tr("Lock wallet to secure private keys"));
        } else {
          btnWalletLock_->setToolTip(tr("Unlock wallet to enable Taproot signing and transactions"));
        }
      }

      // Update all wallet-dependent UI
      if (recoveryReminder_ && !walletSwitchInFlight_ &&
          !walletName.isEmpty() && walletName == currentWalletName_) {
        recoveryReminder_->setVisible(RecoveryWordsPolicy::reminderNeeded(obj));
      }
      updateWalletUIState();
  });

  *walletInfoErrorConn = connect(rpc_, &RpcClient::rpcError, this,
      [this, walletInfoResultConn, walletInfoErrorConn](const QString& method, int code, const QString& message) {
    Q_UNUSED(code);
    if (method != "wallet.getinfo") {
      return;
    }

    QObject::disconnect(*walletInfoResultConn);
    QObject::disconnect(*walletInfoErrorConn);
    qWarning() << "wallet.getinfo failed during rescan status check:" << message;
    finishConfirmedWalletSwitchWithoutBalance(message);
  });
}

void MainWindow::updateWalletUIState() {
  bool hasWallet = !currentWalletName_.isEmpty();
  const bool canUseWalletAddress = hasWallet && walletUnlocked_ && !walletRescanning_;
  bool canTransact = canUseWalletAddress && walletSendReady_;
  if (shieldedWidget_) {
    shieldedWidget_->setWalletUnlocked(canTransact && !walletTransparentV3SendReady_);
  }
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
  // Orchard has its own activation, account and source-readiness gates. The
  // transparent-v3 send scope must not hide its account/address controls.
  if (orchardWidget_) orchardWidget_->setWalletUnlocked(canUseWalletAddress);
#endif
  const QString sendMode = currentSendMode();
  const bool standardSendMode = isSendModePublic(sendMode);
  updateWalletSwitcherState();

  if (btnRescanWallet_) {
    btnRescanWallet_->setEnabled(hasWallet && !walletRescanning_);
    if (!hasWallet) {
      btnRescanWallet_->setToolTip(tr("Create or load the default wallet first"));
    } else if (walletRescanning_) {
      btnRescanWallet_->setToolTip(tr("Rescan already running"));
    } else {
      btnRescanWallet_->setToolTip(tr("Rescan blockchain for wallet funds/history"));
    }
  }
  if (btnConsolidate_) {
    btnConsolidate_->setEnabled(walletSendReady_ && !walletTransparentV3SendReady_ &&
        dinero::qt::shouldEnableConsolidation(cachedUtxoCount_, consolidationInFlight_));
  }

  // Send tab controls
  if (btnSend_) {
    btnSend_->setEnabled(canTransact && !sendSubmissionPending_);
    updateCovenantReview();
    if (!hasWallet) {
      btnSend_->setToolTip(tr("Create or load a wallet first"));
    } else if (walletRescanning_) {
      btnSend_->setToolTip(tr("Wait for blockchain rescan to complete"));
    } else if (!walletUnlocked_) {
      btnSend_->setToolTip(tr("Unlock wallet to send transactions"));
    } else if (!walletSendReady_) {
      btnSend_->setToolTip(walletSendUnavailableReason_);
    } else {
      btnSend_->setToolTip(tr("Send DIN to another address"));
    }
  }
  if (btnHardwareWalletSend_) {
    btnHardwareWalletSend_->setEnabled(canTransact && standardSendMode && !walletTransparentV3SendReady_);
    if (!hasWallet) {
      btnHardwareWalletSend_->setToolTip(tr("Create or load a wallet first"));
    } else if (walletRescanning_) {
      btnHardwareWalletSend_->setToolTip(tr("Wait for blockchain rescan to complete"));
    } else if (!walletUnlocked_) {
      btnHardwareWalletSend_->setToolTip(tr("Unlock wallet to prepare a hardware-wallet send"));
    } else if (!walletSendReady_) {
      btnHardwareWalletSend_->setToolTip(walletSendUnavailableReason_);
    } else if (!standardSendMode) {
      btnHardwareWalletSend_->setToolTip(tr("Hardware-wallet signing is currently wired only for public Taproot transfers"));
    } else {
      btnHardwareWalletSend_->setToolTip(hardwareWalletPsbtTooltip());
    }
  }

  // Send form inputs (visual feedback)
  if (edtRecipient_) {
    edtRecipient_->setEnabled(canTransact && sendMode != "shield");
    if (!canTransact) {
      edtRecipient_->setPlaceholderText(!hasWallet ? "Load wallet first..." :
          !walletUnlocked_ ? "Unlock wallet to send..." :
          "Sending unavailable for this wallet");
    }
  }
  if (edtAmount_) {
    edtAmount_->setEnabled(canTransact);
  }
  if (btnUseMax_) {
    btnUseMax_->setEnabled(canTransact);
  }

  if (btnNewAddress_) {
    btnNewAddress_->setEnabled(canTransact && !walletTransparentV3SendReady_);
  }
  if (btnValidate_) {
    const QString wam = currentWalletAddressMode();
    btnValidate_->setEnabled(canUseWalletAddress && (wam == "standard" || wam == "p2mr"));
  }
  if (btnCopy_) {
    btnCopy_->setEnabled(hasWallet && edtAddress_ && !edtAddress_->text().isEmpty());
  }

  // Receive tab - New Address button
  if (btnDeriveAddress_) {
    btnDeriveAddress_->setEnabled(canTransact && !walletTransparentV3SendReady_);
    if (!hasWallet) {
      btnDeriveAddress_->setToolTip(tr("Create or load a wallet first"));
    } else if (!walletUnlocked_) {
      btnDeriveAddress_->setToolTip(tr("Unlock wallet to generate new addresses"));
    } else if (currentReceiveMode() == "p2mr") {
      btnDeriveAddress_->setToolTip(tr("Generate a new quantum-safe P2MR receiving address (din1r...)"));
    } else {
      btnDeriveAddress_->setToolTip(tr("Generate a new Taproot receiving address (din1p...)"));
    }
  }
  // Update Send status label with helpful hint.
  if (lblSendStatus_) {
    if (!canTransact) {
      if (!hasWallet) {
        lblSendStatus_->setText(tr("Create or restore a wallet to send transactions"));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      } else if (walletRescanning_) {
        lblSendStatus_->setText(tr("Blockchain rescan in progress... Please wait."));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      } else if (!walletUnlocked_) {
        lblSendStatus_->setText(tr("Wallet is locked. Unlock to send transactions."));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      } else if (!walletSendReady_) {
        lblSendStatus_->setText(QString("%1 %2.")
            .arg(walletBalanceAccepted_ ? "Wallet balance is viewable." : "Wallet balance is unavailable.",
                 walletSendUnavailableReason_));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d4348; border-radius: 6px; }");
      }
    } else {
      const QString status = lblSendStatus_->text();
      const bool isStateHint =
          status.isEmpty() ||
          status.startsWith("Create or restore a wallet") ||
          status.startsWith("Blockchain rescan in progress") ||
          status.startsWith("Wallet is locked") ||
          status.startsWith("Wallet balance is viewable.") ||
          status.startsWith("Wallet balance is unavailable.");
      if (isStateHint) {
        lblSendStatus_->setText(tr("Wallet unlocked. Ready to send transactions."));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      }
    }
  }

  updateWalletAddressModeUi();
  updateReceiveModeUi();
  updateSendModeUi();
  if (!walletSendReady_ && hasWallet) {
    if (btnSend_) btnSend_->setToolTip(walletSendUnavailableReason_);
    if (btnHardwareWalletSend_) btnHardwareWalletSend_->setToolTip(walletSendUnavailableReason_);
  }

  // =========================================================================
  // Mining tab - "Use Wallet" button requires unlocked wallet for address derivation
  // Note: Manual address entry and mining still work without wallet (pool mining)
  // =========================================================================
  if (btnUseWalletAddr_) {
    btnUseWalletAddr_->setEnabled(canUseWalletAddress && !miningWalletAddressPending_ && !edtMiningAddress_->isReadOnly());
    if (!hasWallet) {
      btnUseWalletAddr_->setToolTip(tr("Create or load a wallet first"));
      btnUseWalletAddr_->setStyleSheet(miningButtonStyle());
    } else if (walletRescanning_) {
      btnUseWalletAddr_->setToolTip(tr("Wait for blockchain rescan to complete"));
      btnUseWalletAddr_->setStyleSheet(miningButtonStyle());
    } else if (!walletUnlocked_) {
      btnUseWalletAddr_->setToolTip(tr("Unlock wallet to use your Taproot address"));
      btnUseWalletAddr_->setStyleSheet(miningButtonStyle());
    } else {
      btnUseWalletAddr_->setToolTip(tr("Use your wallet's first Taproot receive address"));
      btnUseWalletAddr_->setStyleSheet(miningButtonStyle()); // Uniform mining control style
    }
  }

}

void MainWindow::onEncryptWallet() {
  // Confirm action
  QMessageBox::StandardButton reply = QMessageBox::warning(this, 
    tr("Encrypt Wallet"),
    tr("You are about to encrypt your wallet.\n\n"
    "• You will need a password to unlock and spend coins\n"
    "• Your wallet will be locked after encryption\n"
    "• SAVE YOUR 12-WORD SEED PHRASE and keep a separate wallet backup for imported keys.\n\n"
    "Make sure you have written down your seed phrase.\n\n"
    "Do you want to continue?"),
    QMessageBox::Yes | QMessageBox::No,
    QMessageBox::No);
  
  if (reply != QMessageBox::Yes) {
    return;
  }
  
  // Get password
  bool ok;
  QString password = QInputDialog::getText(this, "Encrypt Wallet",
    "Enter a strong password to encrypt your wallet:\n"
    "(You will need this to unlock and spend coins)",
    QLineEdit::Password, "", &ok);
  
  if (!ok || password.isEmpty()) {
    return;
  }
  
  // Confirm password
  QString password2 = QInputDialog::getText(this, "Confirm Password",
    "Re-enter password to confirm:",
    QLineEdit::Password, "", &ok);
  
  if (!ok || password != password2) {
    QMessageBox::critical(this, tr("Error"), tr("Passwords do not match!"));
    return;
  }
  
  // Check password strength
  if (password.length() < 8) {
    QMessageBox::warning(this, tr("Weak Password"),
      tr("Password should be at least 8 characters for security.\n"
      "Consider using a longer, stronger password."));
  }
  
  // Call encryptwallet RPC
  QJsonArray params;
  params.append(password);
  rpc_->call("wallet.encrypt", params);
  
  // Wait for specific wallet.encrypt response.
  auto encryptResultConn = std::make_shared<QMetaObject::Connection>();
  auto encryptErrorConn = std::make_shared<QMetaObject::Connection>();

  *encryptResultConn = connect(rpc_, &RpcClient::rpcResult, this,
      [this, encryptResultConn, encryptErrorConn](const QString& method, const QJsonValue& result) {
    if (method != "wallet.encrypt") {
      return;
    }

    QObject::disconnect(*encryptResultConn);
    QObject::disconnect(*encryptErrorConn);

    if (result.isObject() && result.toObject().contains("error")) {
      QMessageBox::critical(this, tr("Error"),
        "Failed to encrypt wallet:\n" + result.toObject()["error"].toString());
    } else {
      // Hide encrypt button after successful encryption
      btnEncryptWallet_->setVisible(false);

      // Stop countdown timer if running
      unlockCountdownTimer_->stop();
      unlockSecondsRemaining_ = 0;

      // Update wallet status
      walletUnlocked_ = false;

      // Update button to show locked state
      updateWalletLockDisplay();
      btnWalletLock_->setToolTip(tr("Wallet encrypted and locked. Click to unlock for Taproot signing."));

      QMessageBox::information(this, tr("Success"),
        tr("Wallet encrypted successfully!\n\n"
        "• Your wallet is now locked and protected\n"
        "• Taproot signing requires password unlock\n"
        "• You will need your password to spend funds\n\n"
        "IMPORTANT: Make sure you have saved your 12-word seed phrase!"));
    }
  });

  *encryptErrorConn = connect(rpc_, &RpcClient::rpcError, this,
      [this, encryptResultConn, encryptErrorConn](const QString& method, int code, const QString& message) {
    Q_UNUSED(code);
    if (method != "wallet.encrypt") {
      return;
    }

    QObject::disconnect(*encryptResultConn);
    QObject::disconnect(*encryptErrorConn);

    QMessageBox::critical(this, tr("Error"), "Failed to encrypt wallet:\n" + message);
  });
}

void MainWindow::onDeriveNewAddress() {
  if (walletTransparentV3SendReady_) {
    QMessageBox::information(this, tr("Address Derivation Unavailable"),
      tr("This older wallet keeps the addresses it has. For new ones, make a new wallet from it with the button under its balance."));
    return;
  }
  if (!walletUnlocked_) {
    QMessageBox::warning(this, tr("Wallet Locked"),
      tr("Please unlock your wallet first to derive new addresses."));
    onUnlockWallet();
    return;
  }

  const QString receiveMode = currentReceiveMode();
  const bool p2mrMode = (receiveMode == "p2mr");

  rpc_->call("wallet.getnewaddress", QJsonArray{p2mrMode ? "p2mr" : "taproot"});

  // Wait for specific getnewaddress response and ignore unrelated RPC traffic.
  auto deriveResultConn = std::make_shared<QMetaObject::Connection>();
  auto deriveErrorConn = std::make_shared<QMetaObject::Connection>();

  *deriveResultConn = connect(rpc_, &RpcClient::rpcResult, this,
      [this, p2mrMode, deriveResultConn, deriveErrorConn](const QString& method, const QJsonValue& result) {
    if (method != "wallet.getnewaddress") {
      return;
    }

    QObject::disconnect(*deriveResultConn);
    QObject::disconnect(*deriveErrorConn);

    if (result.isObject()) {
      auto obj = result.toObject();

      if (obj.contains("error")) {
        QString error = obj.value("error").toString();
        QString errorMsg;
        if (error.contains("locked") || error.contains("Wallet is locked")) {
          errorMsg = "Wallet is locked!\n\nPlease unlock your wallet first to generate new addresses.";
          onUnlockWallet();
        } else if (error.contains("not encrypted")) {
          errorMsg = "Wallet is not encrypted.\n\nYour wallet will work but is not password-protected.\nConsider encrypting it for security!";
        } else if (error.contains("No HD wallet") || error.contains("No wallet loaded") || error.contains("No active wallet")) {
          errorMsg = "No wallet found!\n\nPlease create a new wallet or restore from seed phrase first.";
        } else {
          errorMsg = "Failed to generate address:\n\n" + error;
        }
        QMessageBox::critical(this, tr("Address Generation Failed"), errorMsg);
        return;
      }

      const QString address = obj.value("address").toString();
      if (address.isEmpty()) {
        QMessageBox::critical(this, tr("Address Generation Failed"),
          tr("Address generation returned an empty address.\n\n"
          "Please verify wallet state and try again."));
        return;
      }

      // Refresh address list from daemon as single source of truth (index/path/balance).
      rpc_->callNamed("wallet.listaddresses", QJsonObject{{"count", 200}});

      // Also update mining address if it's empty
      if (edtMiningAddress_ && edtMiningAddress_->text().isEmpty()) {
        edtMiningAddress_->setText(address);
      }

      if (p2mrMode) {
        QMessageBox::information(this, tr("New Quantum-Safe Address"),
          QString("New P2MR (ML-DSA-65) receive address generated:\n\n%1\n\n"
                  "This address is quantum-resistant. Funds sent here are "
                  "protected against future quantum computing threats.")
            .arg(address));
      } else {
        QMessageBox::information(this, tr("New Taproot Address"),
          QString("New transparent Taproot address generated:\n\n%1").arg(address));
      }
    }
  });

  *deriveErrorConn = connect(rpc_, &RpcClient::rpcError, this,
      [this, deriveResultConn, deriveErrorConn](const QString& method, int code, const QString& message) {
    Q_UNUSED(code);
    if (method != "wallet.getnewaddress") {
      return;
    }
    QObject::disconnect(*deriveResultConn);
    QObject::disconnect(*deriveErrorConn);
    QMessageBox::critical(this, tr("Address Generation Failed"),
      "Failed to generate address:\n\n" + message);
  });
}

// === Send Tab Handlers ===

bool MainWindow::collectSendForm(QString& recipient,
                                 QString& amountText,
                                 double& amount,
                                 double& feeRate,
                                 bool requireUnlocked) {
  const QString mode = currentSendMode();
  recipient = edtRecipient_ ? edtRecipient_->text().trimmed() : QString();
  amountText = edtAmount_ ? edtAmount_->text().trimmed() : QString();

  if (mode != "shield" && mode != "unshield" && mode != "shield_covenant" &&
      !isSendModeContract(mode) && recipient.isEmpty()) {
    lblSendStatus_->setText(tr("Error: Recipient address is required"));
    lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
    return false;
  }

  const bool batch = mode == "public_contract" && cmbContractTemplate_ &&
      cmbContractTemplate_->currentData().toString() == "payroll";
  if (batch) { recipient.clear(); amountText.clear(); }
  if (mode == "public_contract" && !batch && recipient.isEmpty()) {
    lblSendStatus_->setText(tr("A public withdrawal destination is required for this covenant."));
    return false;
  }
  qint64 exactAmount = 0;
  if (!batch && !ShieldedTransferPolicy::parseDinToUna(amountText, &exactAmount)) {
    lblSendStatus_->setText(tr("Error: Amount must be greater than 0"));
    lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
    return false;
  }

  amount = batch ? 0.0 : amountText.toDouble();

  if (isSendModePublic(mode) || mode == "unshield") {
    if (!recipient.isEmpty() && !isTransparentDineroAddress(recipient)) {
      lblSendStatus_->setText(QString::fromUtf8("Error: Invalid public Dinero address.\n"
        "Supported formats:\n"
        "\xE2\x80\xA2 Taproot (P2TR): din1p..., tdin1p..., rdin1p...\n"
        "\xE2\x80\xA2 Quantum-safe P2MR: din1r..., tdin1r..., rdin1r...\n"
        "\xE2\x80\xA2 SegWit (P2WPKH): din1q..., tdin1q..., rdin1q..."));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      return false;
    }
  } else if (isSendModeConfidential(mode)) {
    if (!recipient.isEmpty() && !isConfidentialDineroAddress(recipient)) {
      lblSendStatus_->setText(QString::fromUtf8("Error: Invalid private Dinero address.\n"
        "Supported formats:\n"
        "\xE2\x80\xA2 dina1..., tdina1..., rdina1...\n"
        "\xE2\x80\xA2 dinc1..., tdinc1..., rdinc1... (legacy)"));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      return false;
    }
  } else if (isSendModePrivate(mode)) {
    if (!recipient.isEmpty() && !isShieldedDineroAddress(recipient)) {
      lblSendStatus_->setText(QString::fromUtf8("Error: Invalid shielded Dinero address.\n"
        "Supported formats:\n"
        "\xE2\x80\xA2 dins1..., tdins1..., rdins1..."));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      return false;
    }
  } else if (mode == "shield_to") {
    if (recipient.isEmpty() || !isShieldedDineroAddress(recipient)) {
      lblSendStatus_->setText(QString::fromUtf8("Error: Send-to-shielded requires a valid shielded destination.\n"
        "Supported formats:\n"
        "\xE2\x80\xA2 dins1..., tdins1..., rdins1..."));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      return false;
    }
  } else if (mode == "shield" && !recipient.isEmpty()) {
    if (!isConfidentialDineroAddress(recipient)) {
      lblSendStatus_->setText(tr("Error: Shield destination must be a shielded dins1 address.\n"
        "Leave recipient blank to shield to your own private lane."));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      return false;
    }
  }

  if (requireUnlocked && !walletUnlocked_) {
    lblSendStatus_->setText(tr("Error: Wallet is locked. Please unlock it first."));
    lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
    QMessageBox::warning(this, tr("Wallet Locked"),
      tr("Please unlock your wallet before sending transactions."));
    onUnlockWallet();
    return false;
  }

  // rc8: actually consume the fee priority preset (was cosmetic before).
  // Custom (-1)            -> read edtFee_ (manual una/vB value)
  // Low / Normal / High    -> use currentEstimatedFeeRate_ (cached from
  //                           wallet.estimatefee response that fired when
  //                           the preset changed). If the cache is empty
  //                           (e.g. estimate hasn't returned yet), fall
  //                           through to feeRate=0.0 which makes the RPC
  //                           use dinerod's internal default.
  feeRate = 0.0;
  if (cmbFeePreset_) {
    const int preset = cmbFeePreset_->currentData().toInt();
    if (preset == -1) {
      if (edtFee_ && !edtFee_->text().isEmpty()) {
        feeRate = edtFee_->text().toDouble();
      }
    } else if (currentEstimatedFeeRate_ > 0.0) {
      feeRate = currentEstimatedFeeRate_;
    }
  }

  return true;
}

void MainWindow::clearPendingHardwareWalletSend() {
  pendingHardwareWalletSend_ = PendingHardwareWalletSend{};
}

void MainWindow::startHardwareWalletSendFlow(const QString& recipient,
                                             const QString& amountText,
                                             double amount,
                                             double feeRate) {
  lblSendStatus_->setText(tr("Creating PSBT for hardware wallet..."));
  lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
  txtSendResult_->clear();

  pendingHardwareWalletSend_.active = true;
  pendingHardwareWalletSend_.recipient = recipient;
  pendingHardwareWalletSend_.amountText = amountText;
  pendingHardwareWalletSend_.amountUna = static_cast<qint64>(std::llround(amount * 1e8));
  pendingHardwareWalletSend_.selectedInputOutpoints.clear();
  pendingHardwareWalletSend_.selectedInputAmountsUna.clear();
  pendingHardwareWalletSend_.changeAddress.clear();
  pendingHardwareWalletSend_.changeAmountUna = 0;
  pendingHardwareWalletSend_.feePaidUna = 0;

  QJsonObject outputs;
  outputs[recipient] = amount;

  QJsonObject options;
  options["fee_rate"] = feeRate > 0.0 ? feeRate : 1.0;

  auto resultConn = std::make_shared<QMetaObject::Connection>();
  auto errorConn = std::make_shared<QMetaObject::Connection>();

  *resultConn = connect(rpc_, &RpcClient::rpcResult, this,
    [this, resultConn, errorConn](const QString& method, const QJsonValue& result) {
      if (method != "wallet.createfundedpsbt") return;
      QObject::disconnect(*resultConn);
      QObject::disconnect(*errorConn);

      const QJsonObject obj = result.toObject();
      if (obj.contains("error")) {
        const QString errorMessage =
          obj["error"].isString()
            ? obj["error"].toString()
            : obj["error"].toObject().value("message").toString("Failed to create funded PSBT");
        clearPendingHardwareWalletSend();
        lblSendStatus_->setText(QString("Error: %1").arg(errorMessage));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        return;
      }

      const QString psbt = obj["psbt"].toString();

      if (psbt.isEmpty() || !hardwareWalletWidget_ || !mainTabs_) {
        clearPendingHardwareWalletSend();
        lblSendStatus_->setText(tr("Error: Failed to prepare hardware-wallet signing flow"));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        return;
      }

      pendingHardwareWalletSend_.changeAddress = obj["change_address"].toString();
      pendingHardwareWalletSend_.changeAmountUna = obj["change_amount_una"].toVariant().toLongLong();
      pendingHardwareWalletSend_.feePaidUna = obj["fee_paid_una"].toVariant().toLongLong();

      const QJsonArray selectedInputs = obj["selected_inputs"].toArray();
      for (const auto& entry : selectedInputs) {
        const QJsonObject inputObj = entry.toObject();
        const QString outpoint = QString("%1:%2")
          .arg(inputObj["txid"].toString())
          .arg(inputObj["vout"].toInt());
        pendingHardwareWalletSend_.selectedInputOutpoints.append(outpoint);
        pendingHardwareWalletSend_.selectedInputAmountsUna[outpoint] =
          inputObj["amount_una"].toVariant().toLongLong();
        const QString path = inputObj["path"].toString();
        if (path.startsWith("m/88'") || path.startsWith("88'")) {
          clearPendingHardwareWalletSend();
          lblSendStatus_->setText(tr("Hardware-wallet PSBT cannot spend P2MR inputs yet."));
          lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
          if (txtSendResult_) {
            txtSendResult_->setHtml(
              "<b>Hardware Wallet PSBT Not Available</b><br><br>"
              "The coin selector chose a P2MR quantum-safe input. Current hardware-wallet PSBT signing is "
              "Taproot/BIP86 only; P2MR spends require the Dinero software wallet because they use ML-DSA-65, "
              "not a BIP86 hardware-wallet signature path.");
          }
          return;
        }
      }

      const bool directUsbSigner = hardwareWalletWidget_->hasConnectedDirectSigner();
      const QString fileStatus = directUsbSigner
        ? QStringLiteral("Send flow loaded. Review and sign via connected USB")
        : QStringLiteral("Send flow loaded. Export, scan, or sign with your hardware wallet");
      hardwareWalletWidget_->loadPsbtForSigning(psbt, fileStatus);
      mainTabs_->setCurrentWidget(hardwareWalletWidget_);

      lblSendStatus_->setText(tr("Hardware-wallet send prepared. Continue in the Hardware tab."));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");

      if (txtSendResult_) {
        QStringList metadataLines;
        if (!pendingHardwareWalletSend_.selectedInputOutpoints.isEmpty()) {
          metadataLines << QString("Selected inputs: %1").arg(pendingHardwareWalletSend_.selectedInputOutpoints.size());
        }
        if (pendingHardwareWalletSend_.feePaidUna > 0) {
          metadataLines << QString("Estimated fee: %1 DIN")
            .arg(QString::number(pendingHardwareWalletSend_.feePaidUna / 1e8, 'f', 8));
        }
        if (pendingHardwareWalletSend_.changeAmountUna > 0 && !pendingHardwareWalletSend_.changeAddress.isEmpty()) {
          metadataLines << QString("Change: %1 DIN → %2")
            .arg(QString::number(pendingHardwareWalletSend_.changeAmountUna / 1e8, 'f', 8),
                 pendingHardwareWalletSend_.changeAddress);
        }

        const QString nextStep = directUsbSigner
          ? "A compatible USB signer is already connected. Review the PSBT in the Hardware Wallet tab and click Sign via Connected USB."
          : "The Hardware Wallet tab is preloaded with this PSBT. Continue there to export, scan, sign, finalize, and broadcast.";
        txtSendResult_->setHtml(QString(
          "<b>Hardware Wallet Send Ready</b><br><br>"
          "<b>Recipient:</b> %1<br>"
          "<b>Amount:</b> %2 DIN<br>%3<br><br>"
          "%4"
        ).arg(pendingHardwareWalletSend_.recipient,
              pendingHardwareWalletSend_.amountText,
              metadataLines.isEmpty() ? QString() : QString("<b>Tracking:</b> %1").arg(metadataLines.join(" • ")),
              nextStep));
      }
    });

  *errorConn = connect(rpc_, &RpcClient::rpcError, this,
    [this, resultConn, errorConn](const QString& method, int code, const QString& message) {
      Q_UNUSED(code);
      if (method != "wallet.createfundedpsbt") return;
      QObject::disconnect(*resultConn);
      QObject::disconnect(*errorConn);
      clearPendingHardwareWalletSend();
      lblSendStatus_->setText(QString("Error: %1").arg(message));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
    });

  rpc_->call("wallet.createfundedpsbt", QJsonArray{outputs, options});
}

void MainWindow::handleHardwareWalletBroadcast(const QString& txid, bool linkedSendFlow) {
  if (!linkedSendFlow || !pendingHardwareWalletSend_.active || txid.isEmpty()) {
    return;
  }

  if (txTracker_) {
    TrackedTransaction tracked;
    tracked.txid = txid;
    tracked.isIncoming = false;
    tracked.address = pendingHardwareWalletSend_.recipient;
    tracked.amountUna = pendingHardwareWalletSend_.amountUna;
    tracked.status = TxStatus::Pending;
    tracked.createdAt = QDateTime::currentDateTimeUtc();
    tracked.selectedInputOutpoints = pendingHardwareWalletSend_.selectedInputOutpoints;
    tracked.selectedInputAmountsUna = pendingHardwareWalletSend_.selectedInputAmountsUna;
    tracked.changeAddress = pendingHardwareWalletSend_.changeAddress;
    tracked.changeAmountUna = pendingHardwareWalletSend_.changeAmountUna;
    tracked.feePaidUna = pendingHardwareWalletSend_.feePaidUna;
    txTracker_->trackSend(tracked);
  }

  lblSendStatus_->setText(tr("Hardware-wallet transaction sent successfully!"));
  lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; font-weight: 600; }");

  if (txtSendResult_) {
    txtSendResult_->setHtml(QString(
      "<b>Transaction Broadcast Successfully</b><br><br>"
      "<b>Transaction ID:</b><br>"
      "<span style='font-family: monospace; font-size: 11px;'>%1</span><br><br>"
      "<b>Status:</b> Pending confirmation<br>"
      "<b>Recipient:</b> %2<br>"
      "<b>Amount:</b> %3 DIN<br><br>"
      "<i>The transaction was signed via your hardware wallet and broadcast to the network.</i>"
    ).arg(txid, pendingHardwareWalletSend_.recipient, pendingHardwareWalletSend_.amountText));
  }

  if (edtRecipient_) edtRecipient_->clear();
  if (edtAmount_) edtAmount_->clear();
  clearPendingHardwareWalletSend();
  refresh();
}

void MainWindow::onSendTransaction() {
  if (!walletSendReady_) {
    if (lblSendStatus_) lblSendStatus_->setText(walletSendUnavailableReason_);
    return;
  }
  if (walletTransparentV3SendReady_ && currentSendMode() != "public_transfer") {
    if (lblSendStatus_) lblSendStatus_->setText(tr(
        "This recovered wallet can send public transfers only."));
    return;
  }
  if (sendSubmissionPending_) return;
  if (currentSendMode() == "private_composer") {
    for (int i = 0; mainTabs_ && i < mainTabs_->count(); ++i) {
      if (mainTabName(mainTabs_, i).contains("Shielded")) {
        mainTabs_->setCurrentIndex(i);
        return;
      }
    }
    return;
  }
  if (currentSendMode() != "public_transfer" && currentSendMode() != "public_contract") {
    lblSendStatus_->setText(tr("Unsupported send mode. Select a public payment or open the Shielded composer."));
    return;
  }
  QString recipient;
  QString amountText;
  double amount = 0.0;
  double feeRate = 0.0;
  if (!collectSendForm(recipient, amountText, amount, feeRate, true)) {
    return;
  }
  
  if (currentSendMode() == "public_transfer") {
    // Show the exact form that the existing named-parameter RPC will use.
    // The wallet and the fee estimator can change during the nested event loop.
    const auto wallet = currentWalletName_;
    const auto generation = miningRewardsScopeGeneration_;
    const auto estimate = estimatedFeeDin(feeRate, kPublicSendEstimateVbytes);
    const QString cost = feeRate > 0.0
        ? tr("Estimated fee  %1 DIN at %2 una/vB\nEstimated total  %3 DIN")
              .arg(QString::number(estimate, 'f', 8), QString::number(feeRate, 'g', 12),
                   QString::number(amount + estimate, 'f', 8))
        : tr("The node sets the fee. The fee and final total are unknown.");
    if (!desktop_ || !desktop_->reviewPayment(wallet, recipient, amountText, cost)) return;
    QString checkedRecipient, checkedAmount;
    double checkedValue = 0, checkedFee = 0;
    if (shuttingDown_ || currentWalletName_ != wallet || walletSwitchInFlight_ ||
        generation != miningRewardsScopeGeneration_ || !walletSendReady_ ||
        sendSubmissionPending_ || currentSendMode() != "public_transfer" ||
        !collectSendForm(checkedRecipient, checkedAmount, checkedValue, checkedFee, true) ||
        checkedRecipient != recipient || checkedAmount != amountText || checkedFee != feeRate) {
      lblSendStatus_->setText(tr("The wallet, payment, or fee changed. Review the payment again."));
      return;
    }
  }

  // Show processing status
  lblSendStatus_->setText(tr("Processing transaction..."));
  lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
  txtSendResult_->clear();

  btnSend_->setEnabled(false);
  btnSend_->setText(tr("Processing..."));
  if (lblSendStatus_) {
    lblSendStatus_->setText(tr("Sending transaction..."));
    lblSendStatus_->setStyleSheet("QLabel { color: #9fb3c8; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
  }

  const QString mode = currentSendMode();

  // Phase 6: Reserve change address before send
  QString changeAddress;
  if (mode == "public_transfer" && !walletTransparentV3SendReady_ &&
      changeAddrMgr_ && !changeAddrMgr_->walletIdentityKey().isEmpty()) {
    auto reservation = changeAddrMgr_->reserve();
    activeReservationId_ = reservation.reservationId;
    // Derive the actual address via RPC synchronously is not possible;
    // pass the change index to the backend which will derive it.
    // The backend response will contain the actual change_address used.
  }

  if (mode == "public_contract") {
    // Public contracts use the descriptor-backed CTV profile. Never fall
    // back to metadata-only scripts: every enabled template must be enforced
    // by consensus and recoverable after restart.
    QString templateKey = cmbContractTemplate_ ? cmbContractTemplate_->currentData().toString() : "vault";
    QString templateLabel;
    QString covenantDescription;
    QJsonArray covenantOutputs;
    constexpr qint64 kContractSpendFeeUna = 1000;
    qint64 fundingValueUna = 0;
    ShieldedTransferPolicy::parseDinToUna(amountText, &fundingValueUna);
    quint32 covenantSequence = 0xfffffffeU;

    if (templateKey == "vault") {
      templateLabel = "Simple Lock";
      if (fundingValueUna <= kContractSpendFeeUna) {
        lblSendStatus_->setText(tr("Contract amount is too small after the fixed spend fee."));
        btnSend_->setEnabled(true); updateSendModeUi(); return;
      }
      covenantOutputs.append(QJsonObject{
        {"value_una", fundingValueUna - kContractSpendFeeUna},
        {"address", recipient}});
      covenantDescription = "CTV-enforced exact payment; recovery descriptor stored in this wallet";
    } else if (templateKey == "conditional") {
      lblSendStatus_->setText(QString::fromUtf8(
        "Recovery contracts are disabled until the multi-path descriptor profile is available."));
      btnSend_->setEnabled(true); updateSendModeUi(); return;
    } else if (templateKey == "timelock") {
      auto* model = qobject_cast<QStandardItemModel*>(cmbContractTemplate_->model());
      auto* item = model ? model->item(cmbContractTemplate_->currentIndex()) : nullptr;
      if (!item || !item->isEnabled()) {
        lblSendStatus_->setText(tr("Timelock funding requires an upgraded node with contextual lock enforcement active."));
        btnSend_->setEnabled(true); updateSendModeUi(); return;
      }
      templateLabel = "Timelock";
      int delay = spnTimelockDuration_ ? spnTimelockDuration_->value() : 144;
      const QString unit = cmbTimelockUnit_ ? cmbTimelockUnit_->currentData().toString() : "blocks";
      delay = CovenantFormPolicy::delayBlocks(delay, unit, chainTiming_.blockSeconds);
      if (delay <= 0 || delay > 65535) {
        lblSendStatus_->setText(tr("Relative timelock must be between 1 and 65,535 blocks."));
        btnSend_->setEnabled(true); updateSendModeUi(); return;
      }
      covenantSequence = static_cast<quint32>(delay);
      if (fundingValueUna <= kContractSpendFeeUna) {
        lblSendStatus_->setText(tr("Contract amount is too small after the fixed spend fee."));
        btnSend_->setEnabled(true); updateSendModeUi(); return;
      }
      covenantOutputs.append(QJsonObject{
        {"value_una", fundingValueUna - kContractSpendFeeUna},
        {"address", recipient}});
      covenantDescription = QString("CTV payment spendable %1 blocks after funding confirmation").arg(delay);
    } else if (templateKey == "payroll") {
      templateLabel = "Payroll";
      int recipientCount = 0;
      qint64 totalOutputUna = 0;
      if (tblPayrollRecipients_) {
        for (int r = 0; r < tblPayrollRecipients_->rowCount(); ++r) {
          auto *addrItem = tblPayrollRecipients_->item(r, 0);
          auto *amtItem = tblPayrollRecipients_->item(r, 1);
          const QString address = addrItem ? addrItem->text().trimmed() : QString();
          const QString value = amtItem ? amtItem->text().trimmed() : QString();
          if (address.isEmpty() && value.isEmpty()) continue;
          qint64 rowUna = 0;
          if (!isTransparentDineroAddress(address) ||
              !CovenantFormPolicy::appendAmount(value, totalOutputUna, rowUna)) {
            lblSendStatus_->setText(QString("Invalid batch row %1: enter a public address and a positive amount with at most 8 decimals.").arg(r + 1));
            btnSend_->setEnabled(true); updateSendModeUi(); return;
          }
          ++recipientCount;
          covenantOutputs.append(QJsonObject{{"value_una", rowUna}, {"address", address}});
        }
      }
      if (recipientCount == 0) {
        lblSendStatus_->setText(QString::fromUtf8("Error: Add at least one payroll recipient with address and amount."));
        lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
        btnSend_->setEnabled(true);
        updateSendModeUi();
        return;
      }
      fundingValueUna = totalOutputUna + kContractSpendFeeUna;
      covenantDescription = "Payroll batch payment: " + QString::number(recipientCount) +
        " recipients, exact output set committed by CTV";
    } else if (templateKey == "custom") {
      lblSendStatus_->setText(QString::fromUtf8(
        "Arbitrary scripts are disabled in the consumer wallet."));
      btnSend_->setEnabled(true); updateSendModeUi(); return;
    } else {
      lblSendStatus_->setText(tr("Unknown contract template; refusing to create a fallback script."));
      btnSend_->setEnabled(true); updateSendModeUi(); return;
    }

    // === Review dialog ===
    // rc8: compute a real fee estimate for the dialog based on the priority
    // preset's fee rate, instead of the hardcoded "~0.0001 DIN" string.
    // Public covenant tx size approx ~250 vB.
    QString covenantFeeText;
    if (feeRate > 0.0) {
      const double feeDin = estimatedFeeDin(feeRate, kPublicSendEstimateVbytes);
      covenantFeeText = QString("~%1 DIN @ %2 una/vB")
                            .arg(QString::number(feeDin, 'f', 8))
                            .arg(QString::number(feeRate, 'f', 2));
    } else {
      covenantFeeText = QStringLiteral("daemon default (no estimate yet)");
    }

    QMessageBox reviewBox(this);
    reviewBox.setWindowTitle(tr("Review Public Contract"));
    reviewBox.setIcon(QMessageBox::Information);
    reviewBox.setText(QString("<b>Review Public Contract</b>"));
    reviewBox.setInformativeText(
      QString(
        "<table style='border-spacing: 6px;'>"
        "<tr><td><b>Type:</b></td><td>Public Contract (auditable)</td></tr>"
        "<tr><td><b>Template:</b></td><td>%1</td></tr>"
        "<tr><td><b>Amount:</b></td><td>%2 DIN (visible on-chain)</td></tr>"
        "<tr><td><b>Destination:</b></td><td>%3</td></tr>"
        "<tr><td><b>Covenant:</b></td><td>%4</td></tr>"
        "<tr><td><b>Tx version:</b></td><td>v2 (standard SegWit)</td></tr>"
        "<tr><td><b>Estimated fee:</b></td><td>%5</td></tr>"
        "</table><br>"
        "<b>This transaction is irreversible once broadcast.</b><br>"
        "The amount and destination are visible on-chain. The covenant "
        "rules are recorded for auditing and wallet tracking."
      ).arg(templateLabel,
            CovenantFormPolicy::formatUna(fundingValueUna),
            templateKey == "payroll" ? "Batch recipients listed in the form" : recipient.toHtmlEscaped(),
            covenantDescription,
            covenantFeeText));

    QStringList reviewedOutputs;
    for (const QJsonValue& output : covenantOutputs) {
      const auto obj = output.toObject();
      reviewedOutputs.append(obj.value("address").toString() + "  " +
          CovenantFormPolicy::formatUna(obj.value("value_una").toInteger()) + " DIN");
    }
    reviewBox.setDetailedText("Committed withdrawal outputs:\n" + reviewedOutputs.join("\n") +
        "\nReserved withdrawal fee: 0.00001000 DIN. Funding transaction fee is additional.");
    QPushButton *broadcastBtn = reviewBox.addButton("Broadcast", QMessageBox::AcceptRole);
    reviewBox.addButton(QMessageBox::Cancel);
    reviewBox.setDefaultButton(QMessageBox::Cancel);
    reviewBox.exec();

    if (reviewBox.clickedButton() != broadcastBtn) {
      btnSend_->setEnabled(true);
      updateSendModeUi();
      lblSendStatus_->setText(QString::fromUtf8("Contract broadcast cancelled."));
      lblSendStatus_->setStyleSheet("QLabel { color: #d6dde6; padding: 10px; background: #2c3036; border: 1px solid #3d434d; border-radius: 6px; }");
      return;
    }

    // Atomically construct, persist, and fund the descriptor-backed CTV.
    QJsonObject params;
    params["outputs"] = covenantOutputs;
    params["spend_fee_una"] = kContractSpendFeeUna;
    params["sequence"] = static_cast<qint64>(covenantSequence);
    params["label"] = templateLabel;
    // rc8: pass through the priority-preset fee rate when present. The RPC
    // ignores fee_rate if it's omitted, so 0.0 falls back to daemon default.
    if (feeRate > 0.0) {
      params["fee_rate"] = feeRate;
    }
    sendSubmissionPending_ = true;
    rpc_->callNamed("wallet.covenant.ctvfund", params);
  } else {
    // public_transfer (default) — Use named-param sendtoaddress with optional change address
    sendSubmissionPending_ = true;
    rpc_->sendToAddressNamed(recipient, amount, feeRate, changeAddress);
  }

  // Note: Response is handled in onRpcResult via the main result handler
}

void MainWindow::onCreatePSBT() {
  if (walletTransparentV3SendReady_) {
    if (lblSendStatus_) lblSendStatus_->setText(tr(
        "Hardware-wallet sends are unavailable for this recovered wallet."));
    return;
  }
  if (!walletSendReady_) {
    if (lblSendStatus_) lblSendStatus_->setText(walletSendUnavailableReason_);
    return;
  }
  if (currentSendMode() != "public_transfer") {
    QMessageBox::information(this, tr("Hardware Wallet"),
      tr("Hardware-wallet signing is currently wired only for public Taproot transfers."));
    return;
  }
  QString recipient;
  QString amountText;
  double amount = 0.0;
  double feeRate = 0.0;
  if (!collectSendForm(recipient, amountText, amount, feeRate, true)) {
    return;
  }

  if (recipient.startsWith("din1r") || recipient.startsWith("tdin1r") || recipient.startsWith("rdin1r")) {
    QMessageBox::information(this, tr("Hardware Wallet PSBT"),
      tr("P2MR is a Dinero quantum-safe address type. Current hardware-wallet PSBT signing is "
      "Taproot/BIP86 only, so use the normal Send button for P2MR transfers."));
    return;
  }

  startHardwareWalletSendFlow(recipient, amountText, amount, feeRate);
}

void MainWindow::onConsolidateUTXOs() {
  if (walletTransparentV3SendReady_) {
    if (lblSendStatus_) lblSendStatus_->setText(tr(
        "Consolidation is unavailable for this recovered wallet."));
    return;
  }
  if (!walletSendReady_) {
    if (lblSendStatus_) lblSendStatus_->setText(walletSendUnavailableReason_);
    return;
  }
  if (consolidationInFlight_) {
    return;
  }
  // Check wallet unlock state
  if (!walletUnlocked_) {
    QMessageBox::StandardButton reply = QMessageBox::warning(this,
      tr("Wallet Locked"),
      tr("Your wallet must be unlocked to consolidate UTXOs.\n\n"
      "Would you like to unlock your wallet now?"),
      QMessageBox::Yes | QMessageBox::No,
      QMessageBox::Yes);

    if (reply == QMessageBox::Yes) {
      onUnlockWallet();
    }
    return;
  }

  // How many inputs a single consolidation transaction sweeps (matches the
  // RPC's max_inputs below). One run = ONE transaction over ONE address family
  // (Taproot OR Quantum-Safe) producing ONE output — NOT a full wallet sweep.
  int utxoCount = cachedUtxoCount_;
  int maxInputs = 200;

  // Confirmation dialog — describe what one run actually does. The real number
  // of coins and the exact fee are shown on the preview/confirm step that
  // follows (the daemon dry-runs first), so we do NOT invent estimates here.
  QMessageBox msgBox(this);
  msgBox.setWindowTitle(tr("Consolidate UTXOs"));
  msgBox.setIcon(QMessageBox::Question);
  msgBox.setText(QString("<b>Consolidate small coins</b>"));
  msgBox.setInformativeText(
    QString("Your wallet holds %1 coins. This combines up to %2 of your "
            "smallest coins from a single address type (Taproot or "
            "Quantum-Safe) into one new coin, reducing fees and improving "
            "performance.\n\n"
            "The next step previews the exact number of coins and the fee "
            "before anything is sent. To fully flatten a large wallet you may "
            "need to run this more than once, and once per address type.\n\n"
            "Continue?")
      .arg(utxoCount)
      .arg(maxInputs));

  QPushButton *consolidateBtn = msgBox.addButton("Preview\xE2\x80\xA6", QMessageBox::AcceptRole);
  msgBox.addButton("Cancel", QMessageBox::RejectRole);
  msgBox.setDefaultButton(consolidateBtn);

  msgBox.exec();

  if (msgBox.clickedButton() != consolidateBtn) {
    return;
  }

  // Disable button to prevent double-click
  if (btnConsolidate_) {
    btnConsolidate_->setEnabled(false);
    btnConsolidate_->setText(tr("Consolidating..."));
  }
  consolidationInFlight_ = true;

  // Preview first: dry-run plan drives the confirmation dialog, then broadcast.
  QJsonObject params;
  params["address_type"] = "auto";
  params["max_inputs"] = maxInputs;
  params["dry_run"] = true;
  params["broadcast"] = false;
  pendingConsolidateParams_ = params;
  rpc_->callNamed("wallet.consolidate", params);
}

void MainWindow::onListUTXOs() {
  rpc_->listUnspent();
}

void MainWindow::onUseMaxAmount() {
  // The balance on the page also has private, maturing and locked coins. Only
  // the node knows which coins a public payment can take now, and the fee
  // depends on how many they are.
  maxAmountScopeGeneration_ = miningRewardsScopeGeneration_;
  rpc_->callAs("wallet.listunspent", {}, "sendmax.coins");
}

void MainWindow::fillMaxAmount(const QJsonValue& result) {
  if (!edtAmount_ || maxAmountScopeGeneration_ != miningRewardsScopeGeneration_) return;
  if (!result.isArray()) {
    if (lblSendStatus_) lblSendStatus_->setText(result.toObject().value("error").toString());
    return;
  }
  SendMaxPolicy::Coins coins;
  for (const QJsonValue& value : result.toArray()) {
    const QJsonObject coin = value.toObject();
    // "spendable" is false for every coin of a wallet that was recovered on
    // the newer index, although its public payments work.
    if (!coin.value("safe").toBool() || !coin.value("is_mature").toBool() || coin.value("locked").toBool()) continue;
    (coin.value("scriptPubKey").toString().startsWith("5320") ? coins.quantumSafe : coins.taproot)
        .push_back(coin.value("amount_una").toInteger());
  }
  const double rate = edtFee_ && !edtFee_->text().isEmpty() ? edtFee_->text().toDouble() : currentEstimatedFeeRate_;
  const auto offer = SendMaxPolicy::offer(std::move(coins), rate);
  edtAmount_->setText(QString::number(offer.una / 1e8, 'f', 8));
  if (!lblSendStatus_) return;
  const QString part = tr("One payment can take only part of your coins. Send the rest with another payment.");
  if (!offer.all) {
    lblSendStatus_->setText(part);
  } else if (lblSendStatus_->text() == part) {
    lblSendStatus_->clear();
    updateSendModeUi();
  }
}

// === Fee Estimation (Phase 35) ===

void MainWindow::onFeePresetChanged(int index) {
  if (!cmbFeePreset_) return;

  int confTarget = cmbFeePreset_->currentData().toInt();

  if (confTarget == -1) {
    // Custom fee - show the input field
    edtFee_->setVisible(true);
    lblEstimatedFee_->setText(tr("Enter custom fee in una/vB"));
  } else {
    // Preset fee - hide input and fetch estimate
    edtFee_->setVisible(false);
    edtFee_->clear();
    updateFeeEstimate();
  }
}

void MainWindow::updateFeeEstimate() {
  if (!cmbFeePreset_ || !rpc_) return;

  int confTarget = cmbFeePreset_->currentData().toInt();
  if (confTarget <= 0) return;  // Don't estimate for custom

  // Update label to show we're fetching
  lblEstimatedFee_->setText(tr("Estimating..."));

  // Map preset to mode
  QString mode = (confTarget >= 12) ? "ECONOMICAL" : "CONSERVATIVE";

  // Request fee estimate from daemon
  rpc_->estimateSmartFee(confTarget, mode);

  // Note: Response handled in onRpcResult
}

// === Network Verification ===

void MainWindow::verifyProductionNetwork() {
  // Verify we're connected to production mainnet
  expectedGenesisHash_ = QString::fromLatin1(dinero::solo::kMainnetGenesisHash);

  // Request block 0 (genesis)
  QJsonArray params;
  params.append(0); // block height 0
  rpc_->call("blockchain.getblockhash", params);

  // Response will be handled in onRpcResult
  // Will compare returned hash with expectedGenesisHash_
}

// === Peer Management ===

void MainWindow::onDisconnectPeer() {
  if (!tblPeers_) return;

  int row = tblPeers_->currentRow();
  if (row < 0) {
    QMessageBox::warning(this, tr("No Peer Selected"), tr("Please select a peer to disconnect."));
    return;
  }

  auto* peerItem = tblPeers_->item(row, 1);
  QString addr = peerItem ? peerItem->data(Qt::UserRole).toString() : QString();
  if (addr.isEmpty() && peerItem) addr = peerItem->text();
  const QString label = peerItem ? peerItem->text() : addr;

  auto reply = QMessageBox::question(this, tr("Disconnect Peer"),
    QString("Disconnect from %1?").arg(label),
    QMessageBox::Yes | QMessageBox::No);

  if (reply == QMessageBox::Yes) {
    // Use disconnectnode RPC
    QJsonArray params;
    params.append(addr);
    rpc_->call("disconnectnode", params);

    // Refresh peer table after disconnect
    QTimer::singleShot(1000, this, [this]() {
      rpc_->call("getpeerinfo", QJsonArray());
      rpc_->call("getnetworkinfo", QJsonArray());
    });
  }
}

void MainWindow::onBanPeer() {
  if (!tblPeers_) return;

  int row = tblPeers_->currentRow();
  if (row < 0) {
    QMessageBox::warning(this, tr("No Peer Selected"), tr("Please select a peer to manage."));
    return;
  }

  auto* peerItem = tblPeers_->item(row, 1);
  QString addr = peerItem ? peerItem->data(Qt::UserRole).toString() : QString();
  if (addr.isEmpty() && peerItem) addr = peerItem->text();
  const QString label = peerItem ? peerItem->text() : addr;
  const QString ip = peerHostFromEndpoint(addr);
  if (ip.isEmpty()) {
    QMessageBox::warning(this, tr("Peer Address Missing"), tr("The selected peer does not have a usable address."));
    return;
  }

  QMenu menu(this);
  QAction* block24h = menu.addAction("Block for 24 hours");
  block24h->setData(86400);
  QAction* block7d = menu.addAction("Block for 7 days");
  block7d->setData(604800);
  QAction* blockLong = menu.addAction("Block permanently");
  blockLong->setData(315360000); // 10 years; effectively permanent for a desktop ban.
  menu.addSeparator();
  QAction* unblock = menu.addAction("Unblock this address");
  unblock->setData(QStringLiteral("remove"));

  QAction* chosen = menu.exec(btnBanPeer_
      ? btnBanPeer_->mapToGlobal(QPoint(0, btnBanPeer_->height()))
      : QCursor::pos());
  if (!chosen) {
    return;
  }

  const bool removing = chosen->data().toString() == QStringLiteral("remove");

  if (!removing && isDefaultBootstrapPeerHost(ip)) {
    auto reply = QMessageBox::question(this, tr("Block Bootstrap Peer"),
      QString("%1 is one of Dinero's default bootstrap peers.\n\nBlocking it is allowed, but it can reduce your node's ability to find peers automatically. Continue?")
        .arg(label),
      QMessageBox::Yes | QMessageBox::No);
    if (reply != QMessageBox::Yes) {
      return;
    }
  }

  if (!removing) {
    auto reply = QMessageBox::question(this, tr("Block Peer"),
      QString("%1\n\n%2 will disconnect this peer and prevent reconnection.")
        .arg(label, chosen->text()),
      QMessageBox::Yes | QMessageBox::No);
    if (reply != QMessageBox::Yes) {
      return;
    }
  }

  QJsonArray params;
  params.append(ip);
  if (removing) {
    params.append("remove");
  } else {
    params.append("add");
    params.append(chosen->data().toInt());
    params.append(false);
  }
  rpc_->call("setban", params);

  QTimer::singleShot(1000, this, [this]() {
    rpc_->call("getpeerinfo", QJsonArray());
    rpc_->call("getnetworkinfo", QJsonArray());
  });
}

void MainWindow::onReconnectAllPeers() {
  if (!tblPeers_) return;

  // Collect all peer addresses from the table
  QStringList peerAddrs;
  for (int i = 0; i < tblPeers_->rowCount(); i++) {
    auto* peerItem = tblPeers_->item(i, 1);
    if (!peerItem) continue;
    QString addr = peerItem->data(Qt::UserRole).toString();
    if (addr.isEmpty()) addr = peerItem->text();
    peerAddrs.append(addr);
  }

  if (peerAddrs.isEmpty()) {
    QMessageBox::information(this, tr("No Peers"), tr("No peers connected to reconnect."));
    return;
  }

  // Disconnect all peers
  for (const QString& addr : peerAddrs) {
    QJsonArray params;
    params.append(addr);
    rpc_->call("disconnectnode", params);
  }

  // Re-add all peers after a short delay
  QTimer::singleShot(3000, this, [this, peerAddrs]() {
    for (const QString& addr : peerAddrs) {
      QJsonArray params;
      params.append(addr);
      params.append("add");
      rpc_->call("addnode", params);
    }

    // Refresh peer table after reconnect
    QTimer::singleShot(3000, this, [this]() {
      rpc_->call("getpeerinfo", QJsonArray());
      rpc_->call("getnetworkinfo", QJsonArray());
    });
  });
}

void MainWindow::onCopyNetworkDiagnostics() {
  QApplication::clipboard()->setText(networkDiagnosticsText());
  if (lblPeerSummary_) {
    const QString previous = lblPeerSummary_->text();
    lblPeerSummary_->setText(tr("Diagnostics copied to clipboard"));
    QTimer::singleShot(1800, this, [this, previous]() {
      if (lblPeerSummary_) {
        lblPeerSummary_->setText(previous);
      }
    });
  }
}

// === Block Template Viewer ===

void MainWindow::onRefreshTemplate() {
  if (!edtMiningAddress_) return;

  QString addr = edtMiningAddress_->text().trimmed();
  if (addr.isEmpty()) {
    QMessageBox::warning(this, tr("Mining Address Required"),
      tr("To request a block template, enter a Taproot mining address first.\n\n"
      "Tip: Wallet → Receive → New Taproot Address generates a Taproot (din1p/tdin1p/rdin1p) address by default."));
    return;
  }

  // The inspector requests the same immutable work protocol as the embedded miner.
  QJsonArray params;
  QJsonObject req;
  req["address"] = addr;
  params.append(req);
  rpc_->call("mining.getjob", params);
}

// === QR Code Generator ===

void MainWindow::onGenerateQR() {
  if (!lblQRCode_ || !edtQRAddress_) return;

  QString address = edtQRAddress_->text().trimmed();

  if (address.isEmpty()) {
    QMessageBox::warning(this, tr("Empty Address"), tr("Please enter an address to generate QR code."));
    return;
  }

  // Validate address format
  if (!address.startsWith("din1") && !address.startsWith("tdin1") &&
      !address.startsWith("rdin1") && !address.startsWith("dins1") &&
      !address.startsWith("tdins1") && !address.startsWith("rdins1")) {
    QMessageBox::warning(this, tr("Invalid Address"),
      tr("Invalid Dinero address format.\n\nEnter a Dinero transparent or shielded address."));
    return;
  }

  // All Dinero QRs are generated with the centered brand mark and high error correction.
  QPixmap qrCode = QPixmap::fromImage(QrUtil::makeQr(address, 300, 4, /*ecLevel=*/3));

  if (qrCode.isNull()) {
    QMessageBox::critical(this, tr("QR Generation Failed"), tr("Failed to generate QR code."));
    return;
  }

  // Display QR code
  lblQRCode_->setPixmap(qrCode.scaled(lblQRCode_->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));

  // Add address text overlay for verification
  QPixmap withText(qrCode.size() + QSize(0, 40));
  withText.fill(Qt::white);

  QPainter painter(&withText);
  painter.drawPixmap(0, 0, qrCode);

  // Draw address below QR code
  QFont font = painter.font();
  font.setPointSize(8);
  font.setFamily("Courier");
  painter.setFont(font);
  painter.setPen(Qt::black);

  QRect textRect(0, qrCode.height(), withText.width(), 40);
  painter.drawText(textRect, Qt::AlignCenter, address);

  lblQRCode_->setPixmap(withText.scaled(lblQRCode_->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));

  // Show success message
  QMessageBox::information(this, tr("QR Code Generated"),
    QString("QR code generated successfully!\n\nAddress: %1\n\nScan this code with your mobile wallet to receive payments.").arg(address));
}

// === Address Book CSV Import/Export ===

void MainWindow::onImportAddresses() {
  QString filename = QFileDialog::getOpenFileName(this,
    "Import Watch-Only Addresses (CSV)",
    QDir::homePath(),
    "CSV Files (*.csv);;All Files (*)");

  if (filename.isEmpty()) return;

  QFile file(filename);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    QMessageBox::critical(this, tr("Error"), tr("Failed to open file for reading."));
    return;
  }

  QTextStream in(&file);
  QStringList validAddresses;
  QStringList labels;
  int lineNum = 0;

  // Parse CSV file
  while (!in.atEnd()) {
    QString line = in.readLine().trimmed();
    lineNum++;

    // Skip empty lines and header
    if (line.isEmpty() || line.startsWith("Label") || line.startsWith("#")) {
      continue;
    }

    QStringList fields = line.split(',');

    if (fields.size() >= 2) {
      QString label = fields[0].trimmed();
      QString address = fields[1].trimmed();

      // Validate address format
      if (address.startsWith("din1q") || address.startsWith("tdin1q") || address.startsWith("rdin1q")) {
        // Additional validation: check address length (Bech32 addresses are typically 42-62 chars)
        if (address.length() >= 42 && address.length() <= 62) {
          validAddresses.append(address);
          labels.append(label);
        }
      }
    }
  }

  file.close();

  if (validAddresses.isEmpty()) {
    QMessageBox::warning(this, tr("No Valid Addresses"),
      tr("No valid Dinero addresses found in CSV file.\n\nExpected format:\nLabel,Address"));
    return;
  }

  // Confirm import
  auto reply = QMessageBox::question(this, tr("Confirm Import"),
    QString("Found %1 valid addresses.\n\nImport as watch-only addresses?\n\n"
            "Watch-only addresses allow you to monitor balances and transactions "
            "without the ability to spend funds.")
      .arg(validAddresses.size()),
    QMessageBox::Yes | QMessageBox::No);

  if (reply != QMessageBox::Yes) {
    return;
  }

  // Import addresses using importaddress RPC call
  int imported = 0;
  int failed = 0;

  for (int i = 0; i < validAddresses.size(); ++i) {
    QString address = validAddresses[i];
    QString label = labels[i];

    // Use importaddress RPC (wallet must be unlocked if encrypted)
    // Format: importaddress "address" "label" rescan=false
    QJsonArray params;
    params.append(address);
    params.append(label.isEmpty() ? QString("Imported_%1").arg(i) : label);
    params.append(false); // Don't rescan (too slow for bulk import)

    // Call RPC asynchronously
    // Note: We can't easily track success/failure here without modifying RpcClient
    // For now, assume success and let user check wallet afterward
    rpc_->call("wallet.importwallet", params);
    imported++;

    // Add small delay to avoid overwhelming RPC
    QThread::msleep(10);
  }

  // Show completion message
  QMessageBox::information(this, tr("Import Complete"),
    QString("Imported %1 watch-only addresses.\n\n"
            "Note: Balances will update after blockchain rescan.\n"
            "Use 'rescanblockchain' RPC command if needed.")
      .arg(imported));

  // Refresh address table
  QTimer::singleShot(500, this, [this]() {
    // Request listreceivedbyaddress to update table
    rpc_->call("wallet.listreceivedbyaddress", QJsonArray() << 0 << true);
  });
}

void MainWindow::onExportAddresses() {
  QString filename = QFileDialog::getSaveFileName(this,
    "Export Addresses (CSV)",
    QDir::homePath() + "/dinero_addresses.csv",
    "CSV Files (*.csv);;All Files (*)");

  if (filename.isEmpty()) return;

  QFile file(filename);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QMessageBox::critical(this, tr("Error"), tr("Failed to open file for writing."));
    return;
  }

  QTextStream out(&file);

  // Write header
  out << "Index,Address,Label,Balance,Derivation Path\n";

  // Export from address table
  if (tblAddresses_) {
    for (int row = 0; row < tblAddresses_->rowCount(); ++row) {
      QString index = tblAddresses_->item(row, 0) ? tblAddresses_->item(row, 0)->text() : "";
      QString address = tblAddresses_->item(row, 1) ? tblAddresses_->item(row, 1)->text() : "";
      QString label = tblAddresses_->item(row, 2) ? tblAddresses_->item(row, 2)->text() : "";
      QString balance = tblAddresses_->item(row, 3) ? tblAddresses_->item(row, 3)->text() : "0";
      QString path = tblAddresses_->item(row, 4) ? tblAddresses_->item(row, 4)->text() : "";

      // Clean up "(no label)" placeholder for export
      if (label == "(no label)") label = "";

      // Escape commas in label if any
      if (label.contains(',') || label.contains('"')) {
        label = "\"" + label.replace("\"", "\"\"") + "\"";
      }

      out << QString("%1,%2,%3,%4,%5\n").arg(index).arg(address).arg(label).arg(balance).arg(path);
    }
  }

  file.close();

  QMessageBox::information(this, tr("Export Complete"),
    QString("Exported addresses to:\n%1").arg(filename));
}

// === Inline Label Editing ===

void MainWindow::onAddressLabelDoubleClicked(int row, int column) {
  // Only allow editing on the Label column (column 2)
  if (column != 2) return;

  QTableWidgetItem* item = tblAddresses_->item(row, column);
  if (!item) return;

  // If it's showing placeholder "(no label)", clear it for editing
  if (item->text() == "(no label)") {
    item->setText("");
  }

  // Store original value for cancel detection
  item->setData(Qt::UserRole, item->text());

  // Enable editing for this cell
  tblAddresses_->setEditTriggers(QAbstractItemView::DoubleClicked);
  tblAddresses_->editItem(item);
}

void MainWindow::onAddressLabelChanged(QTableWidgetItem* item) {
  // Only process Label column (column 2)
  if (!item || item->column() != 2) return;

  // Prevent re-entrancy during programmatic updates
  if (labelEditInProgress_) return;

  int row = item->row();
  QTableWidgetItem* addrItem = tblAddresses_->item(row, 1);
  if (!addrItem) return;

  QString address = addrItem->text();
  QString newLabel = item->text().trimmed();
  QString originalLabel = item->data(Qt::UserRole).toString();

  // If unchanged, just restore display
  if (newLabel == originalLabel) {
    // Disable editing triggers again
    tblAddresses_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    return;
  }

  labelEditInProgress_ = true;

  // Save label via RPC
  QJsonObject params;
  params["address"] = address;
  params["label"] = newLabel;

  connectionMgr_->call("wallet.setlabel", params,
    [this, item, newLabel](QJsonObject result) {
      qDebug() << "MainWindow: Label saved successfully for address";

      // Update display style
      if (newLabel.isEmpty()) {
        item->setText(tr("(no label)"));
        item->setForeground(QBrush(QColor("#868e96")));
        item->setToolTip(tr("Double-click to add a label"));
      } else {
        item->setForeground(QBrush(QColor("#c6ced8")));
        item->setToolTip("");
      }

      // Disable editing triggers
      tblAddresses_->setEditTriggers(QAbstractItemView::NoEditTriggers);
      labelEditInProgress_ = false;
    },
    [this, item, originalLabel](QString error) {
      qWarning() << "MainWindow: Failed to save label:" << error;

      // Restore original value on failure
      item->setText(originalLabel.isEmpty() ? "(no label)" : originalLabel);
      item->setForeground(originalLabel.isEmpty() ? QBrush(QColor("#868e96")) : QBrush(QColor("#c6ced8")));

      // Disable editing triggers
      tblAddresses_->setEditTriggers(QAbstractItemView::NoEditTriggers);
      labelEditInProgress_ = false;

      QMessageBox::warning(this, tr("Label Error"),
        QString("Failed to save label: %1").arg(error));
    }
  );
}

// === WebSocket Event Handlers ===

void MainWindow::onWsConnected() {
  // WebSocket status label removed (WebSockets disabled in production)
  // if (lblWsStatus_) {
  //   lblWsStatus_->setText(tr("🟢 WebSocket: Connected"));
  //   lblWsStatus_->setStyleSheet("QLabel { color: #51cf66; font-weight: bold; }");
  // }
}

void MainWindow::onWsDisconnected() {
  // WebSocket status label removed (WebSockets disabled in production)
  // if (lblWsStatus_) {
  //   lblWsStatus_->setText(tr("🔴 WebSocket: Disconnected"));
  //   lblWsStatus_->setStyleSheet("QLabel { color: #ff6b6b; font-weight: bold; }");
  // }
}

void MainWindow::onWsError(const QString& error) {
  // WebSocket status label removed (WebSockets disabled in production)
  // if (lblWsStatus_) {
  //   lblWsStatus_->setText(QString("⚠️ WebSocket Error: %1").arg(error));
  //   lblWsStatus_->setStyleSheet("QLabel { color: #fab005; font-weight: bold; }");
  // }
  Q_UNUSED(error);
}

void MainWindow::discoverAndConnectWebSocket() {
  qDebug() << "MainWindow: Discovering WebSocket port via RPC...";

  // Query getserverinfo to discover WebSocket port
  rpc_->call("server.getinfo");
}

void MainWindow::onWsNewBlock(const QJsonObject& blockData) {
  // Add new block to live events table
  if (!tblLiveEvents_) return;

  int row = tblLiveEvents_->rowCount();
  tblLiveEvents_->insertRow(0); // Insert at top

  QString height = QString::number(blockData["height"].toInt());
  QString hash = blockData["hash"].toString().left(16) + "...";
  QString time = QDateTime::currentDateTime().toString("HH:mm:ss");

  tblLiveEvents_->setItem(0, 0, new QTableWidgetItem(time));
  tblLiveEvents_->setItem(0, 1, new QTableWidgetItem("BLOCK"));
  tblLiveEvents_->setItem(0, 2, new QTableWidgetItem(QString("Height: %1  Hash: %2").arg(height).arg(hash)));

  // Limit table to 100 rows
  while (tblLiveEvents_->rowCount() > 100) {
    tblLiveEvents_->removeRow(tblLiveEvents_->rowCount() - 1);
  }

  // Trigger refresh of overview stats
  refresh();
}

void MainWindow::onWsNewTransaction(const QJsonObject& txData) {
  // Add new transaction to live events table
  if (!tblLiveEvents_) return;

  tblLiveEvents_->insertRow(0); // Insert at top

  QString txid = txData["txid"].toString().left(16) + "...";
  QString time = QDateTime::currentDateTime().toString("HH:mm:ss");

  tblLiveEvents_->setItem(0, 0, new QTableWidgetItem(time));
  tblLiveEvents_->setItem(0, 1, new QTableWidgetItem("TX"));
  tblLiveEvents_->setItem(0, 2, new QTableWidgetItem(QString("TXID: %1").arg(txid)));

  // Limit table to 100 rows
  while (tblLiveEvents_->rowCount() > 100) {
    tblLiveEvents_->removeRow(tblLiveEvents_->rowCount() - 1);
  }
}

void MainWindow::onWsMiningInfo(const QJsonObject& miningData) {
  // Update mining stats from WebSocket
  updateMiningStats(miningData);
}

void MainWindow::onWsNetworkInfo(const QJsonObject& networkData) {
  updateNetworkInfo(networkData);
  // Update network status
  if (lblConnections_) {
    int connections = networkData["connections"].toInt();
    lblConnections_->setText(QString("Connections: %1").arg(connections));
    cachedPeerCount_ = connections;
    refreshAiStatusStrip();
  }
}

void MainWindow::onWsMempoolUpdate(const QJsonObject& mempoolData) {
  // Update mempool stats
  if (lblMempool_) {
    int txCount = mempoolData["size"].toInt();
    int bytes = mempoolData["bytes"].toInt(0);
    lblMempool_->setText(QString("Mempool: %1 txs, %2 bytes").arg(txCount).arg(bytes));
  }
}

void MainWindow::onWsSyncProgress(const QJsonObject& syncData) {
  // Update sync progress
  if (lblSyncProgress_) {
    double progress = syncData["progress"].toDouble() * 100.0;
    lblSyncProgress_->setText(QString("%1%").arg(progress, 0, 'f', 2));
  }
}

// === Node Status Update (for status pill) ===

void MainWindow::updateNodeStatus(const QJsonObject& blockchainInfo, const QJsonObject& networkInfo, const QJsonObject& mempoolInfo) {
  if (cmbContractTemplate_) {
    const int index = cmbContractTemplate_->findData("timelock");
    if (auto* model = qobject_cast<QStandardItemModel*>(cmbContractTemplate_->model())) {
      if (auto* item = model->item(index)) {
        const bool active = blockchainInfo.value("contextual_locks_active").toBool(false);
        item->setEnabled(active);
        item->setText(active ? QString("Time Lock") : QString::fromUtf8("Time Lock \xE2\x80\x94 coming soon"));
        item->setToolTip(active ? "Delay measured from funding confirmation" : "Requires active Core contextual lock enforcement");
      }
    }
  }

  if (!lblNodeChain_ || !lblNodeHeight_ || !lblNodePeers_ || !lblNodeMempool_ || !lblNodeSyncStatus_) {
    return;
  }

  // Chain
  QString chain = blockchainInfo["chain"].toString("unknown");
  lblNodeChain_->setText(chain);

  // Height
  int height = blockchainInfo["blocks"].toInt();
  lblNodeHeight_->setText(QString::number(height));

  // Peers
  int connections = networkInfo["connections"].toInt();
  lblNodePeers_->setText(QString::number(connections));

  // Mempool
  int mempoolSize = mempoolInfo["size"].toInt();
  lblNodeMempool_->setText(QString::number(mempoolSize));

  // Sync status
  int headers = blockchainInfo["headers"].toInt();
  bool synced = (height >= headers - 1);

  if (synced) {
    lblNodeSyncStatus_->setText(tr("Synced"));
    lblNodeSyncStatus_->setStyleSheet("QLabel { color: #d6dde6; font-weight: 600; }");
  } else {
    double progress = (height * 100.0) / headers;
    lblNodeSyncStatus_->setText(QString("Syncing %1%").arg(progress, 0, 'f', 1));
    lblNodeSyncStatus_->setStyleSheet("QLabel { color: #b9c2cc; font-weight: 600; }");
  }
}

void MainWindow::updateNetworkInfo(const QJsonObject& networkInfo) {
  cachedNetworkInfo_ = networkInfo;

  const int connections = networkInfo["connections"].toInt(0);
  const int inbound = networkInfo["connections_in"].toInt(0);
  const int outbound = networkInfo["connections_out"].toInt(0);
  const bool networkActive = networkInfo["networkactive"].toBool(false);
  const bool listening = networkInfo["listen"].toBool(false);
  const int listenPort = networkInfo["listen_port"].toInt(kDineroMainnetP2PPort);
  const bool inboundObserved = networkInfo["inbound_observed"].toBool(inbound > 0);
  const bool directReachable = networkInfo["direct_reachable"].toBool(inboundObserved);
  const bool relayFallbackEligible = networkInfo["relay_fallback_eligible"].toBool(false);
  const QJsonObject relay = networkInfo["relay"].toObject();
  const QString relayMode = relay["mode"].toString(networkInfo["relay_mode"].toString("auto"));
  const bool localRelay = relay["local"].toBool(networkInfo["localrelay"].toBool(false));
  const bool miningRelayActive =
      relay["mining_active"].toBool(networkInfo["mining_relay_active"].toBool(false));
  const QJsonObject onionService = networkInfo["onion_service"].toObject();
  overviewNetworkActive_ = networkActive;
  overviewDirectReachable_ = directReachable;
  overviewTorActive_ = onionService["active"].toBool(false);
  overviewRelayActive_ = relay["enabled"].toBool(localRelay || miningRelayActive);
  overviewInboundPeers_ = inbound;

  cachedPeerCount_ = connections;
  if (networkPulse_) networkPulse_->setPeers(connections, inbound, outbound);
  if (lblConnections_) {
    lblConnections_->setText(QString("Connections: %1").arg(connections));
  }
  if (lblPeersCount_) {
    lblPeersCount_->setProperty("peerCount", connections);
    lblPeersCount_->setText(tr("%1 peers").arg(connections));
  }
  if (lblPeersStatus_) {
    if (!networkActive) {
      lblPeersStatus_->setText(tr("P2P disabled"));
      lblPeersStatus_->setStyleSheet("QLabel { font-size: 11px; color: #a9b2bc; }");
    } else if (connections == 0) {
      lblPeersStatus_->setText(tr("No peers"));
      lblPeersStatus_->setStyleSheet("QLabel { font-size: 11px; color: #a9b2bc; }");
    } else if (inboundObserved) {
      lblPeersStatus_->setText(QString("%1 outbound, %2 inbound").arg(outbound).arg(inbound));
      lblPeersStatus_->setStyleSheet("QLabel { font-size: 11px; color: #d0d7df; }");
    } else {
      lblPeersStatus_->setText(QString("%1 outbound, inbound not seen").arg(outbound));
      lblPeersStatus_->setStyleSheet("QLabel { font-size: 11px; color: #b8c0ca; }");
    }
  }

  if (lblPeerSummary_) {
    lblPeerSummary_->setText(QString("Connections: %1 (%2 outbound, %3 inbound)")
        .arg(connections).arg(outbound).arg(inbound));
  }
  if (lblPeerReachability_) {
    lblPeerReachability_->setText(QString("Listening: %1 on TCP %2%3")
        .arg(listening ? "yes" : "no")
        .arg(listenPort)
        .arg(inboundObserved ? " · inbound seen" : " · inbound not seen"));
  }

  const QJsonObject portMap = networkInfo["port_mapping"].toObject();
  const bool requested = portMap["requested"].toBool(false);
  const bool active = portMap["active"].toBool(false);
  const QString protocol = portMap["protocol"].toString();
  const QString mode = portMap["mode"].toString("disabled");
  const QString message = portMap["message"].toString();
  const QJsonObject onionTransport = networkInfo["onion_transport"].toObject();
  const bool onionConfigured = onionTransport["configured"].toBool(false);
  const bool onionEnabled = onionTransport["enabled"].toBool(false);
  const bool onionReachable = onionTransport["reachable"].toBool(false);
  const QString onionProxy = onionTransport["proxy"].toString();
  const QString onionNote = onionTransport["note"].toString();
  QString reachabilityAdvice;
  QString reachabilityAdviceColor = "#aeb8c2";
  if (!networkActive) {
    reachabilityAdvice = "Reachability: P2P is disabled.";
  } else if (!listening) {
    reachabilityAdvice = "Reachability: outbound peer connections only.";
  } else if (inboundObserved) {
    reachabilityAdvice = "Reachability: inbound peers are connecting normally.";
    reachabilityAdviceColor = "#9fd4a8";
  } else if (active) {
    reachabilityAdvice = QString("Reachability: router mapping is active%1.")
        .arg(protocol.isEmpty() ? QString() : QString(" via %1").arg(protocol));
    reachabilityAdviceColor = "#9fd4a8";
  } else if (onionReachable) {
    reachabilityAdvice = "Reachability: Tor fallback is ready for onion peers; clearnet may still be outbound-only.";
    reachabilityAdviceColor = "#c6d7ff";
  } else if (onionConfigured) {
    reachabilityAdvice = "Reachability: Tor fallback is configured but not reachable yet.";
    reachabilityAdviceColor = "#d8c08a";
  } else if (relayFallbackEligible) {
    reachabilityAdvice = localRelay
        ? "Reachability: direct inbound is blocked; relay fallback is eligible and this miner can help relay the network."
        : "Reachability: direct inbound is blocked; relay fallback is eligible.";
    reachabilityAdviceColor = "#d8c08a";
  } else if (requested) {
    reachabilityAdvice = "Reachability: outbound works; router mapping did not open inbound yet.";
    reachabilityAdviceColor = "#d8c08a";
  } else {
    reachabilityAdvice = "Reachability: outbound works; inbound may need router mapping or Tor fallback.";
  }

  if (lblPeerPortMapping_) {
    QString text;
    if (!requested) {
      text = "Port mapping: not requested";
    } else if (active) {
      text = QString("Port mapping: %1 active").arg(protocol.isEmpty() ? mode : protocol);
    } else {
      text = QString("Port mapping: %1").arg(message.isEmpty() ? "unavailable" : message);
    }
    if (onionEnabled) {
      text += QString(" · Tor: %1").arg(onionReachable ? "ready" : "not reachable");
      if (!onionProxy.isEmpty()) {
        text += QString(" (%1)").arg(onionProxy);
      }
    } else if (onionConfigured) {
      text += QString(" · Tor: %1").arg(onionNote.isEmpty() ? "not available" : onionNote);
    }
    lblPeerPortMapping_->setText(text);
  }
  if (lblPeerRelay_) {
    QString role;
    if (relayMode == "0" || relayMode == "off" || relayMode == "false" || relayMode == "no") {
      role = "off";
    } else if (localRelay) {
      role = miningRelayActive ? "helping while mining" : "helping";
    } else if (relayMode == "auto") {
      role = "auto, idle until mining";
    } else {
      role = relayMode;
    }

    QString fallback = directReachable
        ? "direct reachable"
        : (relayFallbackEligible ? "fallback eligible" : "fallback idle");
    lblPeerRelay_->setText(QString("Relay: %1 · %2").arg(role, fallback));
  }
  if (lblPeerReachabilityAdvice_) {
    lblPeerReachabilityAdvice_->setText(reachabilityAdvice);
    lblPeerReachabilityAdvice_->setStyleSheet(
        QString("QLabel { color: %1; font-size: 12px; }").arg(reachabilityAdviceColor));
  }

  const QJsonArray localAddresses = networkInfo["localaddresses"].toArray();
  QStringList advertised;
  for (const QJsonValue& value : localAddresses) {
    const QJsonObject obj = value.toObject();
    const QString address = obj["address"].toString();
    const int port = obj["port"].toInt(0);
    if (!address.isEmpty() && port > 0) {
      advertised << QString("%1:%2").arg(address).arg(port);
    }
  }
  if (lblPeerAdvertised_) {
    lblPeerAdvertised_->setText(advertised.isEmpty()
        ? "Advertised: none yet"
        : QString("Advertised: %1").arg(advertised.join(", ")));
  }

  refreshAiStatusStrip();
  updateOverviewContribution();
}

void MainWindow::updateOverviewContribution() {
  if (lblOverviewReachability_) {
    if (!overviewNetworkActive_) {
      lblOverviewReachability_->setText(tr("P2P disabled"));
      lblOverviewReachability_->setStyleSheet(
          "QLabel { color: #a9b2bc; font-size: 13px; font-weight: 600; border: none; background: transparent; }");
    } else if (overviewDirectReachable_) {
      lblOverviewReachability_->setText(tr("Direct inbound"));
      lblOverviewReachability_->setStyleSheet(
          "QLabel { color: #80d39b; font-size: 13px; font-weight: 600; border: none; background: transparent; }");
    } else if (overviewTorActive_) {
      lblOverviewReachability_->setText(tr("Tor available"));
      lblOverviewReachability_->setStyleSheet(
          "QLabel { color: #a9c5ff; font-size: 13px; font-weight: 600; border: none; background: transparent; }");
    } else {
      lblOverviewReachability_->setText(tr("Outbound only"));
      lblOverviewReachability_->setStyleSheet(
          "QLabel { color: #d8c08a; font-size: 13px; font-weight: 600; border: none; background: transparent; }");
    }
  }
  if (lblOverviewContribution_) {
    lblOverviewContribution_->setText(overviewRelayActive_ ? tr("Relay active") : tr("Ordinary peer"));
    lblOverviewContribution_->setStyleSheet(QString(
        "QLabel { color: %1; font-size: 13px; font-weight: 600; border: none; background: transparent; }")
        .arg(overviewRelayActive_ ? "#80d39b" : "#d6dde6"));
  }
  if (lblOverviewConnectivity_) {
    const int peers = std::max(0, cachedPeerCount_);
    lblOverviewConnectivity_->setText(tr("%1 peers · %2 inbound")
        .arg(peers).arg(std::max(0, overviewInboundPeers_)));
    lblOverviewConnectivity_->setStyleSheet(
        "QLabel { color: #d6dde6; font-size: 13px; font-weight: 600; border: none; background: transparent; }");
  }
}

QString MainWindow::networkDiagnosticsText() const {
  QJsonObject out;
  out["generated_at"] = QDateTime::currentDateTime().toString(Qt::ISODate);
  out["rpc_endpoint"] = rpc_ ? rpc_->currentServer() : QString();
  out["network_info"] = cachedNetworkInfo_;

  QJsonArray peers;
  if (tblPeers_) {
    for (int row = 0; row < tblPeers_->rowCount(); ++row) {
      QJsonObject peer;
      auto* locationItem = tblPeers_->item(row, 1);
      peer["location"] = locationItem ? locationItem->text() : "";
      peer["endpoint"] = locationItem ? locationItem->data(Qt::UserRole).toString() : "";
      peer["type"] = tblPeers_->item(row, 2) ? tblPeers_->item(row, 2)->text() : "";
      peer["client"] = tblPeers_->item(row, 3) ? tblPeers_->item(row, 3)->text() : "";
      peer["blocks_seen"] = tblPeers_->item(row, 4) ? tblPeers_->item(row, 4)->text() : "";
      peer["headers_seen"] = tblPeers_->item(row, 5) ? tblPeers_->item(row, 5)->text() : "";
      peer["validated"] = tblPeers_->item(row, 6) ? tblPeers_->item(row, 6)->text() : "";
      peer["direction"] = tblPeers_->item(row, 7) ? tblPeers_->item(row, 7)->text() : "";
      peers.append(peer);
    }
  }
  out["peers"] = peers;

  return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Indented));
}

// === Peer Table Update ===

void MainWindow::updatePeerTable(const QJsonArray& peers) {
  if (!tblPeers_) return;

  // Sorting during insertion can attach later cells to a different endpoint.
  tblPeers_->setSortingEnabled(false);
  tblPeers_->setRowCount(0); // Clear existing rows

  for (const QJsonValue& peerVal : peers) {
    QJsonObject peer = peerVal.toObject();

    int row = tblPeers_->rowCount();
    tblPeers_->insertRow(row);

    // Week 7: Backend doesn't provide id field, use row index instead
    int id = row;
    QString addr = peer["addr"].toString();
    QString rawClient = peer["subver"].toString();
    int startHeight = peer["startingheight"].toInt(-1);
    int syncedBlocks = peer["synced_blocks"].toInt(-1);
    int syncedHeaders = peer["synced_headers"].toInt(-1);
    int bestKnown = peer["best_known_height"].toInt(-1);
    bool inbound = peer["inbound"].toBool();

    const int blocksSeen = dinero::qt::peerBlocksSeen(startHeight, syncedBlocks);
    const int headersSeen = dinero::qt::peerHeadersSeen(startHeight, syncedHeaders, bestKnown);

    tblPeers_->setItem(row, 0, new QTableWidgetItem(QString::number(id)));
    const auto display = peerDisplay(peer, row);
    auto* locationItem = new QTableWidgetItem(display.label);
    locationItem->setData(Qt::UserRole, addr);
    locationItem->setToolTip(display.tooltip);
    tblPeers_->setItem(row, 1, locationItem);
    tblPeers_->setItem(row, 2, new QTableWidgetItem(inbound ? "In" : "Out"));
    auto* clientItem = new QTableWidgetItem(display.client);
    clientItem->setToolTip(peerClientTooltip(rawClient));
    tblPeers_->setItem(row, 3, clientItem);
    auto* blocksItem = new QTableWidgetItem(peerHeightDisplayText(blocksSeen, cachedHeight_));
    blocksItem->setToolTip(peerSeenHeightTooltip("Blocks", blocksSeen, startHeight,
                                                 syncedHeaders, syncedBlocks, bestKnown,
                                                 cachedHeight_));
    if (cachedHeight_ > 0 && blocksSeen >= 0 && blocksSeen + 2 < cachedHeight_) {
      blocksItem->setForeground(attentionColor());
    }
    tblPeers_->setItem(row, 4, blocksItem);
    auto* headersItem = new QTableWidgetItem(peerHeightDisplayText(headersSeen, cachedHeaders_));
    headersItem->setToolTip(peerSeenHeightTooltip("Headers", headersSeen, startHeight,
                                                  syncedHeaders, syncedBlocks, bestKnown,
                                                  cachedHeight_));
    if (cachedHeaders_ > 0 && headersSeen >= 0 && headersSeen + 2 < cachedHeaders_) {
      headersItem->setForeground(attentionColor());
    }
    tblPeers_->setItem(row, 5, headersItem);
    // Validated: the peer's self-reported validated height (extended ping).
    const int validatedHeight = peer["validated_height"].toInt(-1);
    auto* validatedItem = new PeerHeightItem(validatedHeight, addr);
    validatedItem->setToolTip(peerValidatedHeightTooltip(validatedHeight, cachedHeight_));
    if (cachedHeight_ > 0 && validatedHeight >= 0 && validatedHeight + 2 < cachedHeight_) {
      validatedItem->setForeground(attentionColor());
    }
    tblPeers_->setItem(row, 6, validatedItem);
    tblPeers_->setItem(row, 7, new QTableWidgetItem(inbound ? "Inbound" : "Outbound"));
  }
  tblPeers_->setSortingEnabled(true);
}

// === Block Template Update ===

void MainWindow::updateBlockTemplate(const QJsonObject& blockTemplate) {
  if (!txtBlockTemplate_) return;

  // Display formatted JSON
  QJsonDocument doc(blockTemplate);
  txtBlockTemplate_->setPlainText(doc.toJson(QJsonDocument::Indented));

  // Update template stats labels
  if (lblTemplateHeight_) {
    int height = blockTemplate["height"].toInt();
    lblTemplateHeight_->setText(QString::number(height));
  }

  if (lblTemplateTxCount_) {
    const int count = blockTemplate.contains("transaction_count")
        ? blockTemplate["transaction_count"].toInt() : blockTemplate["transactions"].toArray().size();
    lblTemplateTxCount_->setText(QString::number(count));
  }

  if (lblTemplateFees_) {
    // totalfees is in una, convert to DIN
    double feesUnas = blockTemplate.value(blockTemplate.contains("total_fees_una")
        ? "total_fees_una" : "totalfees").toDouble();
    double feesDIN = feesUnas / 100000000.0;  // 1 DIN = 100,000,000 unas
    lblTemplateFees_->setText(QString::number(feesDIN, 'f', 8) + " DIN");
  }

  if (lblTemplateDifficulty_) {
    // Use bits field (compact difficulty format like "1d31ffce")
    QString bits = blockTemplate["bits"].toString();
    if (!bits.isEmpty()) {
      lblTemplateDifficulty_->setText("0x" + bits);
    } else {
      lblTemplateDifficulty_->setText("-");
    }
  }
}

// ═══════════════════════════════════════════════════════════════════
// 📊 MONITORING DASHBOARD IMPLEMENTATION
// ═══════════════════════════════════════════════════════════════════

void MainWindow::updateMonitoringDashboard() {
  // Only update monitoring dashboard if daemon is connected
  if (!connectionMgr_ || connectionMgr_->state() != ConnectionManager::Connected) {
    // Daemon is not connected - skip monitoring updates to avoid "Connection refused" errors
    return;
  }
  
  // Update CPU / thermal / power telemetry
  rpc_->call("node.getcpustats", QJsonArray());

  // Update hashrate sources
  rpc_->call("blockchain.getmininginfo", QJsonArray());
  rpc_->call("mining.info", QJsonArray());
  
  // Update Peers (Overview compact table)
  rpc_->call("getpeerinfo", QJsonArray());  // Will update via onRpcResult
  
  // Update Mempool stats
  rpc_->call("mempool.getinfo", QJsonArray());  // Will update via onRpcResult
}

void MainWindow::onExportMetrics() {
  // Build metrics snapshot
  QJsonObject metrics;
  
  // System metrics
  QJsonObject system;
  system["cpu_usage"] = cpuProgressBar_ ? cpuProgressBar_->value() : 0;
  system["timestamp"] = QDateTime::currentDateTime().toString(Qt::ISODate);
  metrics["system"] = system;
  
  // Mining metrics
  QJsonObject mining;
  mining["local_hashrate"] = lblLocalHashrate_ ? lblLocalHashrate_->text() : "0 H/s";
  mining["network_hashrate"] = lblNetworkHashrate_ ? lblNetworkHashrate_->text() : "0 H/s";
  metrics["mining"] = mining;
  
  // Mempool metrics
  QJsonObject mempool;
  mempool["size"] = lblMempoolSize_ ? lblMempoolSize_->text() : "0 txs";
  mempool["bytes"] = lblMempoolBytes_ ? lblMempoolBytes_->text() : "0 bytes";
  metrics["mempool"] = mempool;
  
  // Network metrics
  QJsonObject network;
  network["peers_count"] = lblPeersCount_ ? lblPeersCount_->text() : "0 peers";
  network["status"] = lblPeersStatus_ ? lblPeersStatus_->text() : "Disconnected";
  network["p2p_status"] = cachedNetworkInfo_;
  
  // Peers list
  QJsonArray peers;
  if (tblPeersOverview_) {
    for (int i = 0; i < tblPeersOverview_->rowCount(); i++) {
      QJsonObject peer;
      auto* locationItem = tblPeersOverview_->item(i, 0);
      peer["location"] = locationItem ? locationItem->text() : "";
      peer["endpoint"] = locationItem ? locationItem->data(Qt::UserRole).toString() : "";
      peer["activity"] = tblPeersOverview_->item(i, 1) ? tblPeersOverview_->item(i, 1)->text() : "";
      peer["uptime"] = tblPeersOverview_->item(i, 2) ? tblPeersOverview_->item(i, 2)->text() : "";
      peer["blocks_seen"] = tblPeersOverview_->item(i, 3) ? tblPeersOverview_->item(i, 3)->text() : "";
      peer["headers_seen"] = tblPeersOverview_->item(i, 4) ? tblPeersOverview_->item(i, 4)->text() : "";
      peer["validated"] = tblPeersOverview_->item(i, 5) ? tblPeersOverview_->item(i, 5)->text() : "";
      peer["client"] = tblPeersOverview_->item(i, 6) ? tblPeersOverview_->item(i, 6)->text() : "";
      peers.append(peer);
    }
  }
  network["peers"] = peers;
  metrics["network"] = network;
  
  // Blockchain metrics
  QJsonObject blockchain;
  blockchain["height"] = lblHeight_ ? lblHeight_->text() : "-";
  blockchain["connections"] = lblConnections_ ? lblConnections_->text() : "-";
  const QString syncStatus = lblSyncProgress_ ? lblSyncProgress_->text() : QStringLiteral("-");
  blockchain["sync_progress"] = syncStatus == fullySyncedBadgeText()
      ? QStringLiteral("Fully synced!") : syncStatus;
  metrics["blockchain"] = blockchain;
  
  // Alerts
  QJsonArray alerts;
  if (txtAlerts_) {
    QString alertsText = txtAlerts_->toPlainText();
    QStringList alertLines = alertsText.split('\n', Qt::SkipEmptyParts);
    for (const QString& line : alertLines) {
      alerts.append(line);
    }
  }
  metrics["alerts"] = alerts;
  
  // Save dialog
  QString defaultFileName = QString("dinero-metrics-%1").arg(
    QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss")
  );
  
  QString filter = "JSON Files (*.json);;CSV Files (*.csv);;All Files (*)";
  QString selectedFilter;
  QString fileName = QFileDialog::getSaveFileName(
    this,
    "Export Metrics",
    defaultFileName,
    filter,
    &selectedFilter
  );
  
  if (fileName.isEmpty()) return;
  
  QFile file(fileName);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QMessageBox::warning(this, tr("Export Failed"), tr("Could not open file for writing"));
    return;
  }
  
  // Export based on file extension
  if (fileName.endsWith(".csv") || selectedFilter.contains("CSV")) {
    // CSV export
    QTextStream out(&file);
    out << "Metric,Value\n";
    out << "CPU Usage," << system["cpu_usage"].toInt() << "%\n";
    out << "Local Hashrate," << mining["local_hashrate"].toString() << "\n";
    out << "Network Hashrate," << mining["network_hashrate"].toString() << "\n";
    out << "Mempool Size," << mempool["size"].toString() << "\n";
    out << "Mempool Bytes," << mempool["bytes"].toString() << "\n";
    out << "Peers Count," << network["peers_count"].toString() << "\n";
    out << "Network Status," << network["status"].toString() << "\n";
    out << "Block Height," << blockchain["height"].toString() << "\n";
    out << "Connections," << blockchain["connections"].toString() << "\n";
    out << "Sync Progress," << blockchain["sync_progress"].toString() << "\n";
    out << "Timestamp," << system["timestamp"].toString() << "\n";
    
    // Add peers
    out << "\nPeers\n";
    out << "Location,Endpoint,Activity,Uptime,Blocks Advertised,Headers Advertised,Validated,Client\n";
    for (const QJsonValue& peerVal : peers) {
      QJsonObject peer = peerVal.toObject();
      out << peer["location"].toString() << ","
          << peer["endpoint"].toString() << ","
          << peer["activity"].toString() << ","
          << peer["uptime"].toString() << ","
          << peer["blocks_seen"].toString() << ","
          << peer["headers_seen"].toString() << ","
          << peer["validated"].toString() << ","
          << peer["client"].toString() << "\n";
    }
    
    // Add alerts
    if (!alerts.isEmpty()) {
      out << "\nAlerts\n";
      for (const QJsonValue& alert : alerts) {
        out << alert.toString() << "\n";
      }
    }
  } else {
    // JSON export (default)
    QJsonDocument doc(metrics);
    file.write(doc.toJson(QJsonDocument::Indented));
  }
  
  file.close();
  
  // Add alert
  QString alertMsg = QString("[%1] Metrics exported to %2").arg(
    QTime::currentTime().toString("HH:mm:ss"),
    QFileInfo(fileName).fileName()
  );
  if (txtAlerts_) {
    txtAlerts_->append(alertMsg);
  }
  
  QMessageBox::information(this, tr("Export Successful"),
    QString("Metrics exported to:\n%1").arg(fileName));
}

// ═══════════════════════════════════════════════════════════════════
// END MONITORING DASHBOARD IMPLEMENTATION
// ═══════════════════════════════════════════════════════════════════

// ═══════════════════════════════════════════════════════════════════
// 🛡️ CONNECTION MANAGER HANDLERS (Bulletproof Connection Management)
// ═══════════════════════════════════════════════════════════════════
// AI Assistant
// ═══════════════════════════════════════════════════════════════════

void MainWindow::onToggleAiPanel() {
  if (cmdKPanel_) {
    cmdKPanel_->togglePanel();
  }
}

// ═══════════════════════════════════════════════════════════════════

void MainWindow::onDaemonConnected() {
  qDebug() << "MainWindow: Daemon connected ✅";
  daemonEverConnected_ = true;
  daemonLaunchRetries_ = 0;  // connected — reset the launch-retry budget
  autoLoadDefaultAttempted_ = false;
  walletReorgInfoSupported_ = true;

  // Enable all tabs and controls
  setEnabled(true);

  // Update status bar
  lblConnectionStatus_->setText(tr("Connected"));
  lblConnectionStatus_->setStyleSheet(headerPillStyle());

  // Always show Stop button when connected
  btnStartDaemon_->setVisible(false);
  btnStopDaemon_->setVisible(true);

  // CRITICAL FIX: Enable mining buttons when daemon connects
  if (btnStartMining_) {
    btnStartMining_->setEnabled(true);
    btnStartMining_->setToolTip(tr("Start mining to this address"));
    if (!isMining_) {
      btnStartMining_->setText(tr("Start Mining"));
      btnStartMining_->setStyleSheet(miningButtonStyle());
    }
  }
  if (lblMiningStatus_) {
    lblMiningStatus_->setText(miningStatusInactiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
  }
  resetMiningReadinessDisplay("Readiness: waiting for daemon mining state",
                              "Daemon connected. Waiting for fresh mining.info.");
  if (!isMining_) {
    activeMinerType_ = "none";
    setMiningModeControlsLocked(false);
    setMiningOutputCinematicEnabled(false);
  }

  // Clear any previous error messages at bottom
  lblErrorMessage_->setVisible(false);

  // Trigger initial data refresh
  QTimer::singleShot(1000, this, &MainWindow::refresh);
}

void MainWindow::onDaemonDisconnected() {
  if (shuttingDown_) {
    return;
  }

  const bool poolMinerActive =
    isPoolProcessMinerType(activeMinerType_) &&
    miningProcess_ &&
    miningProcess_->state() != QProcess::NotRunning;

  qDebug() << "MainWindow: Daemon disconnected ⚪";
  if (networkPulse_) networkPulse_->setOffline();
  explorerLatestBlocksHeight_ = -1;  // asked again when the node is back
  // A node that no longer answers has no peers to show.
  if (tblPeersOverview_) {
    tblPeersOverview_->setRowCount(0);
    lblPeersCount_->setText(tr("%1 peers").arg(0));
    lblPeersCount_->setProperty("peerCount", 0);
    lblPeersStatus_->setText(tr("Disconnected"));
  }
  walletSwitchInFlight_ = false;
  pendingWalletOpenName_.clear();
  currentWalletName_.clear();
  autoLoadDefaultAttempted_ = false;
  activeReservationId_.clear();
  bindWalletScopedState(QString());
  if (changeAddrMgr_) {
    changeAddrMgr_->setWalletIdentityKey(QString());
  }
  if (lblWalletName_) {
    lblWalletName_->setText(tr("Wallet: none"));
    lblWalletName_->setStyleSheet(headerPillStyle());
    lblWalletName_->setToolTip(tr("No wallet loaded. Create or restore a wallet to get started."));
  }
  clearWalletScopedUiState();
  updateWalletUIState();

  // Update status bar
  lblConnectionStatus_->setText(tr("Disconnected"));
  lblConnectionStatus_->setStyleSheet(headerPillStyle());

  // Always show Start button when disconnected
  btnStartDaemon_->setVisible(true);
  btnStopDaemon_->setVisible(false);

  // Daemon-backed mining is unavailable while disconnected. Remote pool
  // miners keep running because their work comes from the pool connection.
  if (minerCtrl_ && minerCtrl_->running()) {
    qDebug() << "Stopping embedded miner due to daemon disconnect";
    minerCtrl_->stop();
  }
  if (btnStartMining_) {
    const bool poolModeSelected = !miningModeNeedsDaemon(currentMiningMode());
    btnStartMining_->setEnabled(poolMinerActive || poolModeSelected);
    btnStartMining_->setToolTip(poolMinerActive
      ? "Click to stop pool mining"
      : poolModeSelected
        ? "Start pool mining"
        : "Start daemon first to enable mining");
    btnStartMining_->setText(poolMinerActive ? "Stop Mining" : "Start Mining");
    btnStartMining_->setStyleSheet(miningButtonStyle());
  }
  if (btnStopMining_) {
    btnStopMining_->setEnabled(poolMinerActive);
  }
  if (lblMiningStatus_) {
    lblMiningStatus_->setText(poolMinerActive ? "Mining (Pool)" : miningStatusInactiveText());
    lblMiningStatus_->setStyleSheet(miningStatusStyle());
  }
  resetMiningReadinessDisplay("Readiness: daemon unavailable",
                              "Daemon disconnected. Mining readiness cannot be evaluated.");

  if (!poolMinerActive) {
    isMining_ = false;
    activeMinerType_ = "none";
    setMiningModeControlsLocked(false);
    setMiningOutputCinematicEnabled(false);
  } else {
    isMining_ = true;
    setMiningModeControlsLocked(true);
  }

  // Stop mining stats timer since we can't poll anymore
  if (!poolMinerActive && miningStatsTimer_ && miningStatsTimer_->isActive()) {
    miningStatsTimer_->stop();
  }

  // Kill daemon-backed external miners only. Pool workers do not depend on the
  // local daemon and should not be SIGTERM'd during a reconnect.
  if (miningProcess_ && miningProcess_->state() != QProcess::NotRunning) {
    if (poolMinerActive) {
      qDebug() << "Daemon disconnected; leaving pool miner running";
      if (txtMiningOutput_) {
        appendMiningOutputLine(txtMiningOutput_,
          "[Pool miner] local daemon disconnected; pool miner left running");
      }
    } else {
      qDebug() << "Terminating daemon-backed miner due to daemon disconnect";
      miningProcess_->terminate();
      if (!miningProcess_->waitForFinished(3000)) {
        qWarning() << "External miner did not terminate gracefully after daemon disconnect, force-killing";
        miningProcess_->kill();
        miningProcess_->waitForFinished(1000);
      }
    }
  }
}

void MainWindow::updateConnectionStatus(ConnectionManager::ConnectionState state, ConnectionManager::ConnectionState oldState) {
  Q_UNUSED(oldState);

  auto poolMinerActive = [this]() {
    return isPoolProcessMinerType(activeMinerType_) &&
           miningProcess_ &&
           miningProcess_->state() != QProcess::NotRunning;
  };

  auto selectedModeNeedsDaemon = [this]() {
    return miningModeNeedsDaemon(currentMiningMode());
  };

  // Helper lambda to disable daemon-backed mining when not connected. Remote
  // pool miners are intentionally left alone; they do not consume daemon RPC.
  auto disableMining = [this]() {
    const bool poolActive =
      isPoolProcessMinerType(activeMinerType_) &&
      miningProcess_ &&
      miningProcess_->state() != QProcess::NotRunning;
    const bool poolModeSelected = !miningModeNeedsDaemon(currentMiningMode());

    if (btnStartMining_) {
      btnStartMining_->setEnabled(poolActive || poolModeSelected);
      btnStartMining_->setToolTip(poolActive
        ? "Click to stop pool mining"
        : poolModeSelected
          ? "Start pool mining"
          : "Start daemon first to enable mining");
      btnStartMining_->setText(poolActive ? "Stop Mining" : "Start Mining");
      btnStartMining_->setStyleSheet(miningButtonStyle());
    }
    if (btnStopMining_) btnStopMining_->setEnabled(poolActive);
    if (lblMiningStatus_) {
      lblMiningStatus_->setText(poolActive ? "Mining (Pool)" : miningStatusInactiveText());
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
    }
    resetMiningReadinessDisplay("Readiness: daemon unavailable",
                                "Connection state is not connected. Mining readiness cannot be evaluated.");
    // Stop mining timer
    if (!poolActive && miningStatsTimer_ && miningStatsTimer_->isActive()) {
      miningStatsTimer_->stop();
    }
    if (minerCtrl_ && minerCtrl_->running()) {
      qDebug() << "Stopping embedded miner due to connection state transition";
      minerCtrl_->stop();
    }
    // Terminate daemon-backed external miners only.
    if (miningProcess_ && miningProcess_->state() != QProcess::NotRunning) {
      if (poolActive) {
        qDebug() << "Connection state changed; leaving pool miner running";
      } else {
        miningProcess_->terminate();
        if (!miningProcess_->waitForFinished(3000)) {
          qWarning() << "External miner did not terminate gracefully on disconnect state transition, force-killing";
          miningProcess_->kill();
          miningProcess_->waitForFinished(1000);
        }
      }
    }
    if (!poolActive) {
      isMining_ = false;
      activeMinerType_ = "none";
      setMiningModeControlsLocked(false);
      setMiningOutputCinematicEnabled(false);
      resetOverviewMiningTelemetry();
    } else {
      isMining_ = true;
      setMiningModeControlsLocked(true);
    }
  };

  // Helper lambda to enable mining when connected
  auto enableMining = [this]() {
    const bool poolActive =
      isPoolProcessMinerType(activeMinerType_) &&
      miningProcess_ &&
      miningProcess_->state() != QProcess::NotRunning;
    if (btnStartMining_) {
      btnStartMining_->setEnabled(true);
      btnStartMining_->setText(poolActive ? "Stop Mining" : "Start Mining");
      btnStartMining_->setToolTip(poolActive ? "Click to stop pool mining" : "Start mining to this address");
    }
    if (lblMiningStatus_) {
      lblMiningStatus_->setText(poolActive
        ? (activeMinerType_.startsWith("sv2_pool") ? "Mining (SV2 Pool)" : "Pool Mining Active")
        : miningStatusInactiveText());
      lblMiningStatus_->setStyleSheet(miningStatusStyle());
    }
    if (!poolActive) {
      resetMiningReadinessDisplay("Readiness: waiting for daemon mining state",
                                  "Daemon connected. Waiting for fresh mining.info.");
    }
  };

  switch (state) {
    case ConnectionManager::Disconnected:
      lblConnectionStatus_->setText(tr("Disconnected"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      // Always show Start button when disconnected
      btnStartDaemon_->setVisible(true);
      btnStopDaemon_->setVisible(false);
      // CRITICAL: Disable mining when disconnected
      disableMining();
      break;

    case ConnectionManager::Connecting:
      lblConnectionStatus_->setText(tr("Connecting..."));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      // Show Stop button while connecting (will be connected soon)
      btnStartDaemon_->setVisible(false);
      btnStopDaemon_->setVisible(true);
      // Mining disabled during connection attempt
      if (selectedModeNeedsDaemon() || poolMinerActive()) {
        disableMining();
      }
      break;

    case ConnectionManager::Connected:
      lblConnectionStatus_->setText(tr("Connected"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      // Always show Stop button when connected (regardless of who started daemon)
      btnStartDaemon_->setVisible(false);
      btnStopDaemon_->setVisible(true);
      // CRITICAL: Enable mining when connected
      enableMining();
      break;

    case ConnectionManager::Reconnecting:
      // Status is updated by reconnecting signal with attempt counter
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      // Show Stop button during reconnect (daemon is running)
      btnStartDaemon_->setVisible(false);
      btnStopDaemon_->setVisible(true);
      // Mining disabled during reconnect
      if (selectedModeNeedsDaemon() || poolMinerActive()) {
        disableMining();
      }
      break;

    case ConnectionManager::Failed:
      lblConnectionStatus_->setText(tr("Node unavailable — retrying"));
      lblConnectionStatus_->setStyleSheet(headerPillStyle());
      // Always show Start button on failure
      btnStartDaemon_->setVisible(true);
      btnStopDaemon_->setVisible(false);
      // CRITICAL: Disable mining on failure
      disableMining();
      break;
  }

  qDebug() << "MainWindow: Connection state changed to:" << connectionMgr_->stateString();
}

void MainWindow::onConnectionStatusMessage(QString message, QString level) {
  qDebug() << "MainWindow: Connection status [" << level << "]:" << message;
  
  // Show in status bar for important messages
  if (level == "error") {
    lblErrorMessage_->setText(message);
    lblErrorMessage_->setStyleSheet("QLabel { color: #d6dde6; background: #2c3036; border: 1px solid #3d434d; padding: 6px; border-radius: 6px; }");
    lblErrorMessage_->setVisible(true);
  } else if (level == "warning") {
    lblErrorMessage_->setText(message);
    lblErrorMessage_->setStyleSheet("QLabel { color: #d6dde6; background: #2c3036; border: 1px solid #3d434d; padding: 6px; border-radius: 6px; }");
    lblErrorMessage_->setVisible(true);
  }
}

void MainWindow::onBlockchainSyncUpdate(int blocks, int headers) {
  if (blocks >= 0 && headers >= 0) noteNodeChainHeights(blocks, headers);
  // Update block height display
  if (lblHeight_) {
    lblHeight_->setText(QString("Height: %1").arg(blocks));
  }
  
  // Always show headers; when equal, that means fully synced.
  if (lblHeaders_ && headers >= 0) {
    lblHeaders_->setText(QString("Headers: %1").arg(headers));
  }

  if (lblSyncProgress_ && headers > 0) {
    if (headers > blocks) {
      double progress = (blocks * 100.0) / headers;
      lblSyncProgress_->setText(syncProgressText(blocks, headers));
      lblSyncProgress_->setStyleSheet("QLabel { color: #d0d7df; font-weight: 600; background: #262b32; border: 1px solid #373d46; border-radius: 6px; padding: 5px; }");
    } else {
      lblSyncProgress_->setText(fullySyncedBadgeText());
      lblSyncProgress_->setStyleSheet("QLabel { color: #e1e6ec; font-weight: 600; background: #2b3037; border: 1px solid #3a4048; border-radius: 6px; padding: 5px; }");
    }
  }
  
  qDebug() << "MainWindow: Blockchain sync update - blocks:" << blocks << "headers:" << headers;
}

// ═══════════════════════════════════════════════════════════════════
// END CONNECTION MANAGER HANDLERS
// ═══════════════════════════════════════════════════════════════════
