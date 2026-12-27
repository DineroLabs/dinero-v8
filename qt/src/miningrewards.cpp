#include "miningrewards.h"
#include <QJsonObject>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <cmath>
#include <limits>
#include "chaintiming.h"

namespace {
bool isMiningReward(const QJsonObject& tx) {
    const QString category = tx.value("category").toString();
    if (category == QLatin1String("orphan")) return false;  // orphaned blocks pay nothing
    return tx.value("type").toString() == QLatin1String("mined") || tx.value("is_coinbase").toBool(false) ||
           category == QLatin1String("generate") || category == QLatin1String("immature");
}
}  // namespace

MiningRewardsSummary summarizeMiningRewards(const QJsonArray& transactions, qint64 nowSecs,
                                            int requestedCount, int maturity) {
    MiningRewardsSummary s;
    // The RPC returns newest transactions first. Even a full page gives an
    // exact 24-hour total once its oldest row predates that window.
    const qint64 oldestReturnedTime = transactions.isEmpty()
        ? 0 : qint64(transactions.last().toObject().value("time").toDouble());
    s.truncated = requestedCount > 0 && transactions.size() >= requestedCount &&
                  (oldestReturnedTime <= 0 || nowSecs - oldestReturnedTime <= 86'400);
    int oldestMaturingConfirmations = -1;
    qint64 newestTime = -1;
    for (const QJsonValue& v : transactions) {
        const QJsonObject tx = v.toObject();
        if (!isMiningReward(tx)) continue;
        s.any = true;
        const qint64 una = std::llround(std::fabs(tx.value("amount").toDouble()) * 100'000'000.0);
        const qint64 time = qint64(tx.value("time").toDouble());
        const int confirmations = tx.value("confirmations").toInt();
        if (time > 0 && nowSecs - time <= 86'400) {
            ++s.blocks24h;
            s.una24h += una;
        }
        if (confirmations >= 1 && confirmations < maturity) {
            s.maturingUna += una;
            oldestMaturingConfirmations = qMax(oldestMaturingConfirmations, confirmations);
        }
        if (time > newestTime) newestTime = time;
    }
    if (oldestMaturingConfirmations >= 1) s.nextUnlockBlocks = maturity - oldestMaturingConfirmations;
    if (newestTime > 0) s.lastFoundSecsAgo = qMax<qint64>(0, nowSecs - newestTime);
    return s;
}

QString formatDinAmount(qint64 una) {
    const bool negative = una < 0;
    const qint64 abs = negative ? -una : una;
    QString whole = QString::number(abs / 100'000'000);
    for (int i = whole.size() - 3; i > 0; i -= 3) whole.insert(i, ',');
    QString frac = QString::number(abs % 100'000'000).rightJustified(8, '0');
    while (frac.endsWith('0')) frac.chop(1);
    return QString("%1%2%3 DIN").arg(negative ? "-" : "", whole, frac.isEmpty() ? QString() : "." + frac);
}

MiningRewardsText miningRewardsText(const MiningRewardsSummary& s, const ChainTiming& timing) {
    MiningRewardsText t;
    if (!s.any) {
        t.headline = QStringLiteral("No mining rewards yet");
        t.period = QStringLiteral("in this wallet");
        return t;
    }
    // Mark only a 24-hour window that may continue beyond the fetched page.
    const QString plus = s.truncated ? QStringLiteral("+") : QString();
    QString amount = formatDinAmount(s.una24h);
    amount.insert(amount.size() - 4, plus);  // before " DIN"
    t.headline = QString("%1%2 block%3 · %4")
                     .arg(s.blocks24h).arg(plus).arg(s.blocks24h == 1 && !s.truncated ? "" : "s").arg(amount);
    t.period = QStringLiteral("found in the last 24 hours");
    if (s.maturingUna > 0 && s.nextUnlockBlocks) {
        const int n = *s.nextUnlockBlocks;
        t.maturing = QString("Maturing: %1 · next unlock in %2 block%3 (%4)")
                         .arg(formatDinAmount(s.maturingUna)).arg(n).arg(n == 1 ? "" : "s")
                         .arg(timing.approxDuration(n));
    } else {
        t.maturing = QStringLiteral("Nothing maturing");
    }
    if (s.lastFoundSecsAgo) t.lastFound = QString("Last block found %1 ago").arg(formatApproxSeconds(*s.lastFoundSecsAgo));
    return t;
}

namespace {
bool validId(const QString& id) {
    static const QRegularExpression hex(QStringLiteral(R"(\A[0-9a-fA-F]{64}\z)"));
    return hex.match(id).hasMatch() && id != QString(64, '0');
}
constexpr int kBlockHistoryLimit = 8192;
}

QVector<MiningPayout> confirmedMiningPayouts(const QJsonArray& history, const QString& address) {
    QVector<MiningPayout> payouts;
    if (address.isEmpty()) return payouts;
    QSet<QString> seen;
    qint64 total = 0;
    for (const auto& value : history) {
        const auto row = value.toObject();
        if (row.value("address").toString() != address || !isMiningReward(row)) continue;
        const double din = row.value("amount").toDouble();
        const auto txid = row.value("txid").toString().toLower();
        const int confirmations = row.value("confirmations").toInt();
        const int height = row.value("height").toInt();
        if (!validId(txid) || height <= 0 || confirmations < 1 || !(din > 0 && din <= 1e9)) continue;
        // wallet.listtransactions aggregates mining outputs by txid and address.
        const qint64 una = std::llround(din * 100'000'000.0);
        if (una < 1 || seen.contains(txid)) continue;
        if (total > std::numeric_limits<qint64>::max() - una) return {};
        total += una;
        seen.insert(txid);
        payouts.push_back({txid, height, confirmations, row.value("time").toInteger(), una});
    }
    return payouts;
}

bool MiningBlockSources::remember(int height, const QString& hash, RewardOrigin origin) {
    if (height <= 0 || !validId(hash)) return false;
    auto& atHeight = blocks_[height];
    const QString id = hash.toLower();
    if (atHeight.contains(id)) {
        // Contradictory evidence must not silently move a payout.
        if (atHeight[id] != origin) atHeight[id] = RewardOrigin::Unclassified;
    } else {
        if (atHeight.size() >= 4) return false;
        atHeight.insert(id, origin);
    }
    if (blocks_.size() > kBlockHistoryLimit) blocks_.erase(blocks_.begin());
    return true;
}

RewardOrigin MiningBlockSources::lookup(int height, const QString& hash) const {
    return blocks_.value(height).value(hash.toLower(), RewardOrigin::Unclassified);
}

bool MiningBlockSources::importPoolBlocks(const QByteArray& bytes) {
    if (bytes.isEmpty() || bytes.size() > 4 * 1024 * 1024) return false;
    QJsonArray rows;
    if (bytes.trimmed().startsWith('[')) {
        rows = QJsonDocument::fromJson(bytes).array();
    } else {
        for (const auto& line : bytes.split('\n')) {
            if (line.trimmed().isEmpty()) continue;
            const auto doc = QJsonDocument::fromJson(line);
            if (!doc.isObject() || rows.size() >= kBlockHistoryLimit) return false;
            rows.append(doc.object());
        }
    }
    if (rows.isEmpty() || rows.size() > kBlockHistoryLimit) return false;
    MiningBlockSources staged = *this;
    bool accepted = false;
    for (const auto& value : rows) {
        const auto block = value.toObject();
        const QString status = block.value("status").toString();
        if (status == "orphan" || status == "rejected") continue;
        if (status != "accepted" || !staged.remember(block.value("height").toInt(),
                block.value("hash").toString(), RewardOrigin::Pool)) return false;
        accepted = true;
    }
    if (accepted) *this = std::move(staged);
    return accepted;
}

QByteArray MiningBlockSources::save() const {
    QJsonArray rows;
    for (auto height = blocks_.cbegin(); height != blocks_.cend(); ++height) {
        for (auto it = height->cbegin(); it != height->cend(); ++it) {
            rows.append(QJsonArray{height.key(), it.key(), int(it.value())});
        }
    }
    return QJsonDocument(rows).toJson(QJsonDocument::Compact);
}

void MiningBlockSources::restore(const QByteArray& bytes) {
    blocks_.clear();
    const auto rows = QJsonDocument::fromJson(bytes).array();
    for (const auto& value : rows) {
        auto row = value.toArray();
        if (row.size() != 3) continue;
        const int source = row[2].toInt(-1);
        if (source >= 0 && source <= int(RewardOrigin::Unclassified))
            remember(row[0].toInt(), row[1].toString(), RewardOrigin(source));
    }
}
