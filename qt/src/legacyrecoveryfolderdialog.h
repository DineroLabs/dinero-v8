#pragma once

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QGridLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QShortcut>
#include <QStringList>
#include <QStyle>
#include <QTranslator>

namespace dinero::qt {

inline QString rtlRecoveryFolderForDisplay(const QString& nativePath, QChar separator) {
    constexpr QChar ltrIsolate(0x2066);
    constexpr QChar firstStrongIsolate(0x2068);
    constexpr QChar popIsolate(0x2069);

    // An LTR isolate around the whole path is not enough: Qt can still reorder
    // adjacent RTL names and a following numeric folder within that isolate.
    // Keep separators in LTR order and let each name shape in its own direction.
    QStringList components = nativePath.split(separator);
    for (QString& component : components) {
        if (component.isEmpty()) continue;  // Leading /, UNC, trailing separator.
        QString visible;
        for (const QChar c : component) {
            const auto u = c.unicode();
            if (u == 0x061c || u == 0x200e || u == 0x200f ||
                (u >= 0x2028 && u <= 0x202e) || (u >= 0x2066 && u <= 0x2069) ||
                u == '\n' || u == '\r') {
                // A filename can contain these characters on Unix. Don't let
                // them terminate or override the display-only isolation.
                visible += QStringLiteral("\\u%1").arg(static_cast<unsigned int>(u), 4, 16, QLatin1Char('0'));
            } else {
                visible += c;
            }
        }
        component = firstStrongIsolate + visible + popIsolate;
    }
    return ltrIsolate + components.join(separator) + popIsolate;
}

class RtlRecoveryFolderDialog final : public QDialog {
public:
    RtlRecoveryFolderDialog(const QString& title, const QString& description,
                            const QString& nativePath, QChar separator,
                            const QTranslator& startupCatalog) {
        setWindowTitle(title);
        setLayoutDirection(Qt::RightToLeft);
        auto* layout = new QGridLayout(this);
        auto* icon = new QLabel(this);
        const int iconSize = style()->pixelMetric(QStyle::PM_MessageBoxIconSize, nullptr, this);
        icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxInformation, nullptr, this)
                            .pixmap(iconSize));
        layout->addWidget(icon, 0, 0, Qt::AlignTop);

        auto* text = new QLabel(this);
        text->setObjectName(QStringLiteral("legacyRecoveryFolderDescription"));
        text->setTextFormat(Qt::PlainText);
        text->setWordWrap(true);
        text->setMaximumWidth(560);
        text->setText(description.arg(rtlRecoveryFolderForDisplay(nativePath, separator)));
        layout->addWidget(text, 0, 1);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, this);
        // The app-wide translator is not installed until startup recovery closes.
        const QString copyLabel = startupCatalog.translate("MainWindow", "Copy");
        auto* copyButton = buttons->addButton(copyLabel.isEmpty() ? QStringLiteral("Copy") : copyLabel,
                                              QDialogButtonBox::ActionRole);
        copyButton->setObjectName(QStringLiteral("copyLegacyRecoveryFolder"));
        copyButton->setAutoDefault(false);
        buttons->button(QDialogButtonBox::Ok)->setDefault(true);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        layout->addWidget(buttons, 1, 0, 1, 2);

        // Never put the display-only controls on the clipboard.
        const auto copyPath = [nativePath]() { QApplication::clipboard()->setText(nativePath); };
        connect(copyButton, &QPushButton::clicked, this, copyPath);
        auto* shortcut = new QShortcut(QKeySequence::Copy, this);
        connect(shortcut, &QShortcut::activated, this, copyPath);
    }
};

inline void showLegacyRecoveryFolder(const QString& title, const QString& description,
                                     const QString& folder, Qt::LayoutDirection direction,
                                     const QTranslator& startupCatalog) {
    const QString nativePath = QDir::toNativeSeparators(folder);
    if (direction != Qt::RightToLeft) {
        QMessageBox::information(nullptr, title, description.arg(nativePath));
        return;
    }
    RtlRecoveryFolderDialog dialog(title, description, nativePath, QDir::separator(), startupCatalog);
    dialog.exec();
}

}  // namespace dinero::qt
