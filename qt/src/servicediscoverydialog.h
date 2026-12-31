// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once
#include "servicediscoverypolicy.h"
#include "swaplaunchpolicy.h"
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFormLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QVBoxLayout>

namespace ServiceDiscoveryPolicy {
// All approval changes are explicit. Keep a previously approved identity
// visible through outages and key changes, even when the directory is empty.
inline bool editServices(QWidget *parent, const QString &datadir) {
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("P2P pools and watchtowers"));
    dialog.resize(690, 530);
    auto *box = new QVBoxLayout(&dialog);
    auto *intro = new QLabel(QObject::tr(
        "Compare each node ID and service key with the operator through a trusted channel. "
        "A signed listing proves who published it. Fees and uptime are claims by the operator."));
    intro->setWordWrap(true);
    box->addWidget(intro);
    auto *status = new QLabel;
    box->addWidget(status);
    auto *form = new QFormLayout;
    box->addLayout(form);
    QSettings settings;
    const auto oldPools = settings.value(poolKey()).toString();
    // A new wallet will offer the pair when swaps are enabled. Displaying
    // those defaults or saving a pool here does not turn on swap delivery.
    const auto fallback = settings.value(SwapLaunchPolicy::enabledKey(), false).toBool()
                              ? QString() : SwapLaunchPolicy::defaultTowers();
    const auto oldTowers = settings.value(SwapLaunchPolicy::discoveredKey(), fallback).toString();
    const QStringList saved{oldPools.section(',', 0, 0), oldPools.section(',', 1, 1),
                            oldTowers.section(',', 0, 0), oldTowers.section(',', 1, 1)};
    const QStringList labels{QObject::tr("SV2 pool"), QObject::tr("Backup pool"),
                             QObject::tr("Swap watchtower"), QObject::tr("Second tower")};
    QList<QComboBox *> options;
    for (const auto &label : labels) {
        auto *choice = new QComboBox;
        form->addRow(label, choice);
        options << choice;
    }
    auto *detail = new QPlainTextEdit;
    detail->setReadOnly(true);
    detail->setPlaceholderText(
        QObject::tr("Select a listing to inspect its full operator ID and service key."));
    box->addWidget(detail, 1);
    auto *note = new QLabel(QObject::tr(
        "The listed pool fee becomes your maximum for that pool. Mining changes apply on the next "
        "start. "
        "Both selected towers receive swap terms and pre-signed transactions after restarting Dinero. "
        "Keep your current towers until active swaps finish."));
    note->setWordWrap(true);
    box->addWidget(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    auto *refresh = buttons->addButton(QObject::tr("Refresh"), QDialogButtonBox::ActionRole);
    auto *both = buttons->addButton(QObject::tr("Use N5 and DineroTX"), QDialogButtonBox::ActionRole);
    box->addWidget(buttons);
    auto preview = [&] {
        QStringList lines;
        for (int i = 0; i < 4; ++i) {
            const auto data = options[i]->currentData().toString();
            if (data.isEmpty()) continue;
            const auto role =
                i < 2 ? QObject::tr("Noise public key") : QObject::tr("HTTPS SPKI SHA-256");
            lines << QString("%1   %2\n%3   %4")
                         .arg(labels[i], data.section(':', 0, 0), role, data.section(':', 1, 1));
        }
        detail->setPlainText(lines.join("\n\n"));
    };
    auto reload = [&] {
        QFile file(path(datadir));
        const auto rows =
            listings(!datadir.isEmpty() && file.open(QIODevice::ReadOnly) ? file.read(128 * 1024 + 1)
                                                                          : QByteArray(),
                     QDateTime::currentSecsSinceEpoch());
        status->setText(
            rows.isEmpty()
                ? QObject::tr("No current mainnet listings. Connect to a discovery peer and refresh.")
                : QObject::tr("%1 current listings. Times are local.").arg(rows.size()));
        for (int i = 0; i < 4; ++i) {
            auto *choice = options[i];
            const auto prior = choice->count() ? choice->currentData().toString() : saved[i];
            choice->clear();
            choice->addItem(i == 2 ? QObject::tr("DineroTX only (legacy HTTPS)")
                                   : QObject::tr("None"),
                            QString());
            for (const auto &row : rows) {
                if (row.pool != (i < 2)) continue;
                const auto fee =
                    row.pool ? QString("   %1%").arg(row.approval.section(':', 2, 2).toInt() / 100.0, 0,
                                                     'f', 2)
                             : QString();
                choice->addItem(
                    QObject::tr("%1   %2%3   expires %4")
                        .arg(row.approval.left(12), row.endpoint, fee,
                             QDateTime::fromSecsSinceEpoch(row.expires).toString("hh:mm:ss")),
                    row.approval);
            }
            if (i >= 2) {
                const auto defaults = SwapLaunchPolicy::defaultTowers().split(',');
                for (int j = 0; j < defaults.size(); ++j) {
                    const auto name = j == 0 ? QStringLiteral("N5") : QStringLiteral("DineroTX");
                    const int index = choice->findData(defaults[j]);
                    if (index >= 0) choice->setItemText(index, name + "   " + choice->itemText(index));
                    else choice->addItem(QObject::tr("%1   waiting for a signed listing").arg(name), defaults[j]);
                }
            }
            if (!prior.isEmpty()) {
                if (choice->findData(prior) < 0)
                    choice->addItem(
                        QObject::tr("%1   saved approval, no exact listing").arg(prior.left(12)), prior);
                choice->setCurrentIndex(choice->findData(prior));
            }
        }
        preview();
    };
    reload();
    for (auto *choice : options)
        QObject::connect(choice, &QComboBox::currentIndexChanged, &dialog, preview);
    QObject::connect(refresh, &QPushButton::clicked, &dialog, reload);
    QObject::connect(both, &QPushButton::clicked, &dialog, [&] {
        const auto pair = SwapLaunchPolicy::defaultTowers().split(',');
        for (int i = 0; i < 2; ++i)
            options[i + 2]->setCurrentIndex(options[i + 2]->findData(pair[i]));
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        QStringList selected;
        for (auto *option : options)
            selected << option->currentData().toString();
        if (!independent(selected[0], selected[1], true) ||
            !independent(selected[2], selected[3], false)) {
            QMessageBox::warning(
                &dialog, QObject::tr("Check services"),
                QObject::tr("Choose a primary first. Backups require distinct operator IDs and keys."));
            return;
        }
        auto pair = [&](int i) {
            return selected[i] + (selected[i + 1].isEmpty() ? QString() : "," + selected[i + 1]);
        };
        const auto pools = pair(0), towers = pair(2);
        if (pools == oldPools && towers == oldTowers) {
            dialog.reject();
            return;
        }
        auto question = QObject::tr(
            "Save these service choices? Addresses can change. A new key needs your approval.");
        if (oldTowers != towers && towers.isEmpty())
            question += "\n\n" +
                        QObject::tr("Swaps will use only the legacy DineroTX HTTPS address after restart.");
        if (oldTowers != towers && !towers.isEmpty())
            question += "\n\n" + SwapLaunchPolicy::towerNotice(towers);
        if (!detail->toPlainText().isEmpty()) question += "\n\n" + detail->toPlainText();
        if (QMessageBox::question(&dialog, QObject::tr("Confirm operator IDs and keys"), question,
                                  QMessageBox::Yes | QMessageBox::Cancel,
                                  QMessageBox::Cancel) != QMessageBox::Yes)
            return;
        if (pools != oldPools) {
            settings.setValue(poolKey(), pools);
            settings.setValue(usePoolKey(),
                              true); // clearing must never silently switch to a static pool
        }
        if (towers != oldTowers) settings.setValue(SwapLaunchPolicy::discoveredKey(), towers);
        dialog.accept();
    });
    return dialog.exec() == QDialog::Accepted && settings.value(poolKey()).toString() != oldPools;
}
} // namespace ServiceDiscoveryPolicy
