// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "desktopstyle.h"
#include "chromestyle.h"

#include <QApplication>
#include <QColor>
#include <QDialog>
#include <QEvent>
#include <QLabel>
#include <QMainWindow>
#include <QPointer>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QSettings>
#include <QStyleHints>
#include <QWidget>

namespace DesktopStyle {
namespace {
bool day = false;
bool quiet = false;
bool updating = false;
QPointer<QObject> observer;
QPalette original;

// The original desktop pages also apply local QSS, including live RPC
// status updates. Adapt those at the widget boundary without changing their
// text, data, or the colors of QR images and pixel-rendered instruments.
QString adapt(const QString& source) {
    static const QRegularExpression hex(QStringLiteral("#[0-9a-fA-F]{6}\\b"));
    QString out;
    qsizetype start = 0;
    auto matches = hex.globalMatch(source);
    while (matches.hasNext()) {
        const auto match = matches.next();
        out += source.mid(start, match.capturedStart()-start);
        auto c = QColor(match.captured());
        const auto l = c.lightnessF();
        if (c.hslSaturationF() < .32 || l < .24 || l > .88) {
            const float tone = l < .12 ? .978f : l < .19 ? .953f :
                               l < .30 ? .86f : l < .52 ? .47f : l < .76 ? .34f : .15f;
            c = QColor::fromHslF(.59f, .145f, tone);
        } else if (l > .52) {
            c = QColor::fromHslF(c.hslHueF(), .74f, .33f);
        }
        out += c.name();
        start = match.capturedEnd();
    }
    return out + source.mid(start);
}

QString chrome() {
    return QString::fromUtf8(R"QSS(
QFrame#desktopBar { background: transparent; border: none }
QFrame#desktopBar QPushButton, QComboBox#desktopPagePicker {
    background:transparent; border:1px solid transparent; border-radius:6px;
    padding:0 7px; min-height:28px; font-size:13px; color:#d7e1eb; font-weight:500;
}
QFrame#desktopBar QPushButton#desktopSidebar {padding:0}
QFrame#desktopBar QPushButton#desktopNotices {color:#ffb366; font-weight:600}
QFrame#desktopBar QPushButton#desktopPrivacy, QComboBox#desktopPagePicker {
    background:#212831; border-color:#35404c; padding:0 10px;
}
QComboBox#desktopPagePicker::drop-down {width:0; border:none; background:transparent}
QComboBox#desktopPagePicker::down-arrow {image:none; width:0; height:0}
QFrame#desktopBar QPushButton:hover, QComboBox#desktopPagePicker:hover {background:#293440; border-color:#455367}
QFrame#desktopBar QPushButton:pressed {background:#343e48}
QFrame#desktopBar QPushButton:focus, QComboBox#desktopPagePicker:focus {border-color:#edaa64}
QFrame#desktopBar QLabel#desktopTitle {font-size:17px; font-weight:650; padding:0 3px 0 0}
QFrame#desktopBar QLabel#desktopWalletIdentity {font-size:13px; color:#b6c3cf; font-weight:500}
QWidget#desktopRail, QWidget#desktopFoot {
    background:#1c2026; border:1px solid #323842; border-radius:10px;
}
QWidget#desktopBar QLabel, QWidget#desktopRail QLabel, QWidget#desktopFoot QLabel,
QFrame#desktopHero QLabel, QFrame#desktopCard QLabel {background:transparent; border:none}
QLabel#miningBrand {font-size:18px; color:#ff993d; font-weight:650; letter-spacing:2px; margin-right:6px}
QLabel#desktopTitle {font-size:16px; color:#edf1f6; font-weight:600}
QLabel[muted="true"] {color:#aeb9c6}
QLabel[eyebrow="true"] {font-size:11px; color:#acb6c3; font-weight:600; letter-spacing:1px}
QPushButton[rail="true"] {text-align:left; padding:5px 9px; border:1px solid transparent;
    background:transparent; border-radius:7px; color:#c5cdd7; font-weight:500}
QPushButton[rail="true"]:hover {background:#292f39; color:#edf1f6}
QPushButton[rail="true"]:checked {background:#3d3026; color:#f2bb78; border-color:#61452b}
QFrame#desktopHero {background:qlineargradient(x1:0,y1:0,x2:1,y2:0,stop:0 #20252c,stop:1 #35291f);
    border:1px solid #464039; border-radius:13px}
QFrame#desktopCard {background:#20252c;border:1px solid #343b44; border-radius:10px}
QLabel#desktopAmount {font-size:25px; font-weight:600; color:#f8f3ee}
QFrame#miningToolbar {background:#1b2027; border:1px solid #323b45; border-radius:8px}
QFrame#miningToolbar QLabel, QWidget#miningSummary, QWidget#miningRatePlot {
    background:transparent; border:none}
QLabel#miningCaption {font-size:10px; font-weight:600; color:#aebbc9; letter-spacing:1px}
QLabel#desktopRate {font-size:18px; font-weight:600; color:#ffb362}
QLabel#desktopThermal {font-size:12px; color:#d5dde7; font-weight:500}
QLabel#miningMaturity {font-size:12px; color:#aebbc9}
QFrame#miningToolbar QComboBox, QFrame#miningToolbar QPushButton {
    background:#262e38; color:#dfe6ee; border:1px solid #3b4654; border-radius:6px;
    font-size:12px; font-weight:500; padding:0 10px}
QFrame#miningToolbar #miningDisplayMode, QFrame#miningToolbar #miningEffects {padding:0 26px 0 10px}
QComboBox#miningDisplayMode::drop-down {width:0; border:none; background:transparent}
QComboBox#miningDisplayMode::down-arrow, QPushButton#miningEffects::menu-indicator {
    image:none; width:0; height:0}
QFrame#miningToolbar #desktopDetach, QFrame#miningToolbar #desktopFullScreen {
    padding:0; background:transparent; border-color:transparent}
QFrame#miningToolbar QComboBox:hover, QFrame#miningToolbar QPushButton:hover {
    background:#303a46; border-color:#506073}
QFrame#miningToolbar QPushButton:checked, QFrame#miningToolbar QPushButton:pressed {
    background:#422e20; color:#ffbc79; border-color:#855630}
QFrame#miningToolbar QPushButton:disabled {color:#82909e; background:#1b2027; border-color:#313944}
QFrame#miningToolbar QComboBox:focus, QFrame#miningToolbar QPushButton:focus {border-color:#edaa64}
QWidget QPushButton[primaryAction="true"] {color:#21170d; background:#ecae6a; border:1px solid #f2be82;
    border-radius:7px; padding:7px 14px; font-weight:600}
QWidget QPushButton[primaryAction="true"]:hover {background:#fac78d}
QWidget QPushButton[primaryAction="true"]:disabled {color:#98a2af; background:#30363d;border-color:#3a4149}
QTableView {gridline-color:#323942; selection-background-color:#3b4857; selection-color:#f1f4f9;
    border-radius:7px; background:#191d23; alternate-background-color:#1e2329; border:1px solid #343a45}
QHeaderView::section {background:#252b33; padding:5px; color:#c5cfdd; border:0; border-bottom:1px solid #3a414b}
QPushButton:focus, QComboBox:focus, QLineEdit:focus, QPlainTextEdit:focus, QTableView:focus {
    border:1px solid #ecae6a}
QToolTip {background:#232a32;color:#eef2f6; padding:6px; border:1px solid #515d6d}
)QSS");
}

void localStyle(QWidget* widget) {
    if (updating || !widget) return;
    const auto css = widget->styleSheet();
    auto source = widget->property("dineroNightQss");
    if (day) {
        if (!css.contains('#') || (source.isValid() && css == widget->property("dineroDayQss").toString())) return;
        const QString mapped = adapt(css);
        if (css == mapped) return;
        QScopedValueRollback<bool> guard(updating,true);
        widget->setProperty("dineroNightQss",css);
        widget->setProperty("dineroDayQss",mapped);
        widget->setStyleSheet(mapped);
    } else if (source.isValid()) {
        QScopedValueRollback<bool> guard(updating,true);
        if (css == widget->property("dineroDayQss").toString()) widget->setStyleSheet(source.toString());
        widget->setProperty("dineroNightQss",QVariant());
        widget->setProperty("dineroDayQss",QVariant());
    }
}

class Observer final : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject* object,QEvent* e) override {
        if (updating) return false;
        if (e->type() == QEvent::Polish || e->type() == QEvent::Show ||
            (day && e->type() == QEvent::StyleChange)) {
            auto *w = qobject_cast<QWidget*>(object);
            if (!w) return false;
            if (w->isWindow() && e->type() == QEvent::Show && !qobject_cast<QMainWindow*>(w)
                && w->styleSheet().isEmpty() && w->windowType()!=Qt::ToolTip && w->windowType()!=Qt::Popup) {
                w->setStyleSheet(page());
            }
            if (day) localStyle(w);
        }
        return false;
    }
};
} // namespace

QString theme() { return QSettings().value("desktop/theme","graphite").toString(); }
bool light() { return day; }
bool reducedMotion() { return quiet; }
QString page() { return appPageStyle()+chrome(); }

void refresh() {
    const auto preference = theme();
    bool systemLight = original.color(QPalette::Window).lightnessF() > .5;
#if QT_VERSION >= QT_VERSION_CHECK(6,5,0)
    const auto scheme = QGuiApplication::styleHints()->colorScheme();
    if (scheme!=Qt::ColorScheme::Unknown) systemLight = scheme==Qt::ColorScheme::Light;
#endif
    day = preference=="light" || (preference=="system" && systemLight);
    quiet = QSettings().value("desktop/reducedMotion",false).toBool();
    auto palette = original;
    for (const auto role : {QPalette::Window,QPalette::Button,QPalette::Base,QPalette::AlternateBase}) {
        const bool base = role==QPalette::Base;
        palette.setColor(role,QColor(day?(base?"#ffffff":"#f3f5f7"):(base?"#181b20":"#20252a")));
    }
    for (const auto role : {QPalette::WindowText,QPalette::ButtonText,QPalette::Text}) {
        palette.setColor(role,QColor(day?"#1d2734":"#e4eaf1"));
        palette.setColor(QPalette::Disabled,role,QColor(day?"#677485":"#95a1b0"));
    }
    palette.setColor(QPalette::Highlight,QColor(day?"#87501e":"#4b3926"));
    palette.setColor(QPalette::HighlightedText,QColor("#ffffff"));
    palette.setColor(QPalette::Link,QColor(day?"#8a480d":"#f1b875"));
    QApplication::setPalette(palette);
    QList<QPointer<QWidget>> widgets;
    for (auto* w : QApplication::allWidgets()) widgets.append(w);
    for (const auto& w : widgets) localStyle(w);
}
void install() {
    if (observer) return;
    original = QApplication::palette();
    observer = new Observer(qApp);
    qApp->installEventFilter(observer);
#if QT_VERSION >= QT_VERSION_CHECK(6,5,0)
    QObject::connect(QGuiApplication::styleHints(),&QStyleHints::colorSchemeChanged,observer.data(),[]{
        if (theme()=="system") refresh();
    });
#endif
    refresh();
}
void primary(QWidget* w) {
    if (!w) return;
    w->setProperty("primaryAction",true);
    w->setStyleSheet(QString());
}
void name(QWidget* w,const QString& label) {
    if (!w) return;
    w->setAccessibleName(label);
    w->setToolTip(label);
}
} // namespace DesktopStyle
