#pragma once
#include <QString>

// The app's standard button look, shared by MainWindow and the tab widgets.
inline QString chromeButtonStyle() {
  return QStringLiteral(
    "QPushButton { padding: 6px 12px; background: #2b3037; color: #e6ebf1; "
    "border: 1px solid #3c434d; border-radius: 7px; font-weight: 600; } "
    "QPushButton:hover { background: #333942; } "
    "QPushButton:pressed { background: #262b31; } "
    "QPushButton:disabled { background: #21252a; color: #7f8893; border: 1px solid #30353d; }");
}

// The app's page look (dark palette, cards, inputs, tabs, buttons), set once
// on the main window's central widget; every tab inherits it.
inline QString appPageStyle() {
  return QStringLiteral(
    "QWidget { background: #181b20; color: #d6dde6; } "
    // Text and plain containers show the card they are on, not a darker block.
    "QLabel, QCheckBox, QRadioButton { background: transparent; } QGroupBox .QWidget, QGroupBox QStackedWidget { background: transparent; } "
    // Boxes and dots that can be seen on a dark card on every system.
    "QCheckBox::indicator, QRadioButton::indicator { width: 14px; height: 14px; border: 1px solid #7b8694; background: #181b20; } "
    "QCheckBox::indicator { border-radius: 4px; } QRadioButton::indicator { border-radius: 8px; } "
    "QCheckBox::indicator:hover, QRadioButton::indicator:hover { border-color: #c9701f; } "
    "QCheckBox::indicator:checked { background: #c9701f; border-color: #c9701f; image: url(:/ui-icons/tick.png); } "
    "QRadioButton::indicator:checked { width: 6px; height: 6px; border: 5px solid #c9701f; background: white; } "
    "QCheckBox::indicator:disabled, QRadioButton::indicator:disabled { border-color: #3c434d; } "
    "QCheckBox::indicator:checked:disabled { background: #5d6671; } QRadioButton::indicator:checked:disabled { border-color: #5d6671; } "
    "QTabWidget::pane { border: 1px solid #2f343c; background: #1a1d22; border-radius: 8px; margin-top: 6px; } "
    "QTabWidget#mainNavigationTabs::tab-bar { alignment: center; } "
    "QTabWidget#mainNavigationTabs > QTabBar::tab { border-color: #4a525e; border-bottom: 3px solid #dfe5ec; } "
    "QScrollBar:vertical { background: transparent; width: 11px; margin: 0; border: none; } "
    "QScrollBar::handle:vertical { background: #3a414b; min-height: 28px; border-radius: 4px; margin: 2px 2px 2px 2px; } "
    "QScrollBar::handle:vertical:hover, QScrollBar::handle:vertical:pressed { background: #4f5865; } "
    "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; border: none; background: none; } "
    "QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: none; } "
    "QScrollBar:horizontal { background: transparent; height: 11px; margin: 0; border: none; } "
    "QScrollBar::handle:horizontal { background: #3a414b; min-width: 28px; border-radius: 4px; margin: 2px 2px 2px 2px; } "
    "QScrollBar::handle:horizontal:hover, QScrollBar::handle:horizontal:pressed { background: #4f5865; } "
    "QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; border: none; background: none; } "
    "QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal { background: none; } "
    "QScrollBar:horizontal { background: transparent; height: 11px; margin: 0; border: none; } "
    "QScrollBar::handle:horizontal { background: #3a414b; min-width: 28px; border-radius: 4px; margin: 2px 2px 2px 2px; } "
    "QScrollBar::handle:horizontal:hover, QScrollBar::handle:horizontal:pressed { background: #4f5865; } "
    "QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; border: none; background: none; } "
    "QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal { background: none; } "
    "QTabWidget#mainNavigationTabs > QTabBar::tab:hover { border-color: #5c6674; border-bottom: 3px solid #dfe5ec; } "
    "QTabWidget#mainNavigationTabs > QTabBar::tab:selected { border-color: #5c6674; border-bottom: 3px solid #d58a32; } "
    "QTabBar::tab { background: #242932; color: #d5dce5; border: 1px solid #353b45; border-bottom: 3px solid transparent; "
    "padding: 6px 8px; min-height: 20px; font-size: 12px; font-weight: 500; "
    "border-top-left-radius: 6px; border-top-right-radius: 6px; margin-right: 2px; } "
    "QTabBar::tab:hover { background: #2a3039; color: #e7ecf2; border-color: #46505d; border-bottom-color: #46505d; } "
    "QTabBar::tab:selected { background: #303844; color: #f2f5f8; border-color: #46505d; border-bottom: 3px solid #d58a32; } "
    "QGroupBox { border: 1px solid #30353d; border-radius: 10px; margin-top: 10px; padding-top: 8px; background: #20242a; font-weight: 600; } "
    "QGroupBox::title { subcontrol-origin: margin; left: 10px; padding: 0 6px; color: #cad2db; } "
    "QLineEdit, QComboBox, QSpinBox, QTextEdit, QPlainTextEdit { background: #1f2328; color: #d7dde5; "
    "border: 1px solid #353b44; border-radius: 6px; padding: 6px; selection-background-color: #3e4550; selection-color: #f1f4f7; } "
    "QPushButton { background: #2b3037; color: #e6ebf1; border: 1px solid #3c434d; border-radius: 7px; padding: 6px 12px; font-weight: 600; } "
    "QPushButton:hover { background: #333942; } "
    "QPushButton:pressed { background: #262b31; } "
    "QPushButton:disabled { background: #21252a; color: #7f8893; border: 1px solid #30353d; }");
}
