// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once
#include <QObject>
#include <QPointer>
#include <QHash>
#include <QVector>
#include <QStringList>
#include <functional>

class MainWindow;
class QVBoxLayout;
class QHBoxLayout;
class QWidget;
class QPushButton;
class QLabel;
class QTableWidget;
class QComboBox;
class QScrollArea;
class QTabWidget;
class QDialog;
class QMenu;
class QLineEdit;
class QFrame;
class QTimer;

class DesktopShell final : public QObject {
    Q_OBJECT
public:
    DesktopShell(MainWindow* owner, QVBoxLayout* main, QHBoxLayout* content);
    void walletChanged();
    bool reviewPayment(const QString& wallet, const QString& recipient,
                       const QString& amount, const QString& feeText);
    void refreshed();
    void blockFound();
    void miningAlert();
    void exitMiningFullscreen();
    void notify(const QString& kind);
    bool covered() const {return private_;}
    void recordLookup(const QString& query);
    void openPeers();  // My node, at its list of peers
protected:
    bool eventFilter(QObject*, QEvent*) override;
private:
    MainWindow* win;
    QTabWidget* pages;
    QScrollArea* rail=nullptr;
    QComboBox* picker=nullptr;
    QLabel *title=nullptr, *identity=nullptr, *balance=nullptr, *hint=nullptr, *nodeLine=nullptr;
    QPushButton *privacy=nullptr, *events=nullptr, *more=nullptr, *railToggle=nullptr;
    QHash<QString,int> indexes;
    QHash<int,QPushButton*> buttons;
    QHash<int,QString> titles;
    QList<QWidget*> extra;
    QPointer<QDialog> history;
    QPointer<QDialog> console;
    QPointer<QWidget> nodeWindow;
    QPointer<QDialog> minerWindow;
    QPointer<QLabel> miningCaption;
    QPointer<QWidget> miningSummary;
    QPointer<QWidget> miningBrand;
    QPointer<QPushButton> detachButton;
    QPointer<QPushButton> fullscreenButton;
    bool returnToDetached = false;
    QPointer<QWidget> viewer;
    QPointer<QLabel> rate;
    QPointer<QLabel> thermal;
    QPointer<QLabel> maturing;
    QPointer<QLabel> award;
    QPointer<QLabel> awardMark;
    QTimer* noticeExpiry = nullptr;
    QPointer<QComboBox> lookups;
    QStringList notifications;
    bool private_=false, advanced=true, pinned=true, classic=false;
    int unread=0;
    QString prevNetwork;
    QHash<QWidget*,QPointer<QWidget>> covers;
    void navigate(const QString&);
    void setPrivacy(bool on);
    void cover(QWidget*);
    void syncNavigation();
    void layoutShell();
    void buildRail(QHBoxLayout*);
    void buildSettings();
    void buildOverview();
    void buildWallet();
    void buildOperations();
    void showHistory();
    void diagnostics();
    void detachMining(bool large=false);
    void setMiningFullscreenUi(bool fullscreen);
    void openNode();
    void styleControls();
    void showRecord(QTableWidget*,int,bool receive=false);
    void addSearch(QTableWidget*,const QString&,bool receive=false);
    QWidget* page(const QString&) const;
    QPushButton* button(const QString&, const QString&, std::function<void()>);
    QFrame* card(const char* name="desktopCard");
    QLabel* label(const QString&,const char* name=nullptr);
};
