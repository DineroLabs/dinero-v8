// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "desktopshell.h"
#include "nodeicon.h"
#include "desktopstyle.h"
#include "mainwindow.h"
#include "cmdkpanel.h"
#include "transactiontracker.h"
#include "rpcclient.h"
#include <QApplication>
#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QKeyEvent>
#include <QStyle>
#include <QTableWidget>
#include <QFrame>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenuBar>
#include "dinerosign.h"
#include "miningcinema.h"
#include <QTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QShortcut>
#include <QSignalBlocker>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QWindow>
#include <QDateTime>

namespace {
// A fixed minimum would prevent the window ever reaching its compact
// breakpoint when a wide page and the sidebar both demand their full width.
class NavigationRail final : public QScrollArea {
public:
    QSize sizeHint() const override {
        return {maximumWidth(), QScrollArea::sizeHint().height()};
    }
    QSize minimumSizeHint() const override {
        return {0, QScrollArea::minimumSizeHint().height()};
    }
};
} // namespace

QPushButton* DesktopShell::button(const QString& caption,const QString& id,std::function<void()> action) {
    auto* b=new QPushButton(caption);
    b->setObjectName(id);
    b->setAccessibleName(caption);
    b->setAutoDefault(false);
    connect(b,&QPushButton::clicked,this,std::move(action));
    return b;
}

QFrame* DesktopShell::card(const char* name) {
    auto* panel=new QFrame;
    panel->setObjectName(QString::fromLatin1(name));
    panel->setAttribute(Qt::WA_StyledBackground);
    return panel;
}

QLabel* DesktopShell::label(const QString& text,const char* name) {
    auto* l=new QLabel;
    l->setTextFormat(Qt::PlainText);
    l->setText(text);
    l->setSizePolicy(QSizePolicy::Preferred,QSizePolicy::Preferred);
    if(name) l->setObjectName(QString::fromLatin1(name));
    return l;
}

QWidget* DesktopShell::page(const QString& key) const {
    auto* w=pages->widget(indexes.value(key,-1));
    if(auto* scroll=qobject_cast<QScrollArea*>(w))return scroll->widget();
    return w;
}

DesktopShell::DesktopShell(MainWindow* owner,QVBoxLayout* main,QHBoxLayout* content)
    : QObject(owner), win(owner),pages(owner->mainTabs_) {
    QSettings prefs;
    classic=prefs.value("desktop/classicTabs",false).toBool();
    pinned=prefs.value("desktop/sidebar",true).toBool();
    advanced=prefs.value("desktop/advanced",true).toBool();
    main->setContentsMargins(9,8,9,5);
    main->setSpacing(7);
    auto* bar=card("desktopBar");
    auto* top=new QHBoxLayout(bar);
    top->setContentsMargins(12,7,10,7);
    railToggle=button(tr("Menu"),"desktopSidebar",[this]{
        pinned=!pinned;
        QSettings().setValue("desktop/sidebar",pinned);
        layoutShell();
    });
    top->addWidget(railToggle);
    top->addWidget(new DineroWordmark);
    picker=new QComboBox;
    picker->setObjectName("desktopPagePicker");
    picker->setAccessibleName(tr("Go to page"));
    picker->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    picker->setMinimumContentsLength(10);
    top->addWidget(picker);
    title=label({},"desktopTitle");
    top->addWidget(title);
    top->addStretch();
    identity=label({},"desktopWalletIdentity");
    identity->setProperty("muted",true);
    identity->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    top->addWidget(identity,2);
    events=button(tr("Notices"),"desktopNotices",[this]{showHistory();});
    top->addWidget(events);
    privacy=button(tr("Hide data"),"desktopPrivacy",[this]{setPrivacy(true);});
    DesktopStyle::name(privacy,tr("Hide wallet data in all Dinero windows"));
    top->addWidget(privacy);
    main->insertWidget(0,bar);
    buildRail(content);
    connect(picker,qOverload<int>(&QComboBox::activated),this,[this](int i){
        navigate(picker->itemData(i).toString());
    });
    connect(pages,&QTabWidget::currentChanged,this,[this]{syncNavigation();});
    connect(win->cmdKPanel_,&dinero::qt::dashboard::CmdKPanel::panelToggled,this,[this]{layoutShell();});
    auto* display=win->menuBar()->addMenu(tr("&View"));
    display->addAction(tr("My node"),this,[this]{openNode();});
    display->addAction(tr("Open explorer"),win,&MainWindow::showExplorerWindow);
    display->addAction(tr("Detach mining"),this,[this]{detachMining();});
    display->addAction(tr("Full-screen mining"),this,[this]{detachMining(true);});
    display->addSeparator();
    display->addAction(tr("Diagnostics console"),this,[this]{diagnostics();});
    display->addAction(tr("Notification history"),this,[this]{showHistory();});
    auto* blank=display->addAction(tr("Toggle privacy screen"),this,[this]{setPrivacy(!private_);});
    blank->setShortcut(QKeySequence("Ctrl+Shift+H"));
    blank->setShortcutContext(Qt::ApplicationShortcut);
    nodeLine=label({},"desktopFoot");
    nodeLine->setProperty("muted",true);
    nodeLine->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    main->addWidget(nodeLine);
    buildOverview();
    buildWallet();
    buildOperations();
    buildSettings();
    styleControls();
    syncNavigation();
    layoutShell();
    connect(win->txTracker_,&TransactionTracker::terminalEvent,this,[this](const TerminalAdvisoryEvent& e){
        switch(e.status) {
        case TxStatus::Replaced: notify(tr("Payment replaced")); break;
        case TxStatus::Failed: notify(tr("Payment failed")); break;
        case TxStatus::Evicted: notify(tr("Payment left the mempool")); break;
        default: notify(tr("Payment status changed")); break;
        }
    });
    auto* timer=new QTimer(this);
    connect(timer,&QTimer::timeout,this,&DesktopShell::refreshed);
    timer->start(1000);
    qApp->installEventFilter(this);
    refreshed();
}

void DesktopShell::buildRail(QHBoxLayout* content) {
    // Keep the tab stack as the single owner of the pages, including the
    // shared Send/Covenants composer. Never expose hidden diagnostic tabs.
    for(int i=0;i<pages->count();++i){
        if(!pages->isTabVisible(i))continue;
        QString name=pages->tabBar()->tabData(i).toString();
        if(name.isEmpty())name=pages->tabText(i);
        QString key=pages->widget(i)->property("dineroMainTabKey").toString();
        if(key.isEmpty())key=name;
        titles.insert(i,name);
        indexes.insert(key,i);
    }
    pages->tabBar()->setVisible(classic);
    rail=new NavigationRail;
    rail->setObjectName("desktopNavigation");
    rail->setFrameShape(QFrame::NoFrame);
    rail->setWidgetResizable(true);
    rail->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* box=card("desktopRail");
    auto* stack=new QVBoxLayout(box);
    stack->setContentsMargins(8,8,8,8);
    stack->setSpacing(1);
    auto group=[&](const QString& s){
        auto* name=label(s);
        name->setProperty("eyebrow",true);
        name->setContentsMargins(8,9,2,4);
        stack->addWidget(name);
    };
    auto add=[&](const QString& key,const QString& name,bool optional=false){
        const int i=indexes.value(key,-1);
        if(i<0 && key!="node" && key!="explorer")return;
        auto* b=button(name,"desktopNav_"+key,[this,key]{navigate(key);});
        b->setProperty("rail",true);
        if(i>=0){
            buttons.insert(i,b);
            b->setCheckable(true);
            b->setIcon(pages->tabIcon(i));
        }else if(key=="node")b->setIcon(nodeIcon());
        else b->setIcon(pages->tabIcon(indexes.value("UTXOs",-1)));
        b->setToolTip(name);
        stack->addWidget(b);
        picker->addItem(b->icon(),name,key);
        if(optional)extra.append(b);
    };
    const auto addKey=[&](const QString& key,bool optional=false){
        if(indexes.contains(key))add(key,titles.value(indexes.value(key)),optional);
    };
    group(tr("WALLET"));
    for(const auto& k:{"Overview","Wallet","Send","Receive","Transactions","Pay/Collect","Shielded"})addKey(k);
    group(tr("NETWORK"));
    add("node",tr("My node"));
    addKey("Mining");addKey("Pool",true);
    add("explorer",tr("Explorer"));
    group(tr("MANAGE"));
    for(int i=0;i<pages->count();++i){
        if(!titles.contains(i)||buttons.contains(i)||indexes.value("Settings",-1)==i)continue;
        addKey(indexes.key(i),true);
    }
    more=button({},"desktopMode",[this]{
        advanced=!advanced;
        QSettings().setValue("desktop/advanced",advanced);
        syncNavigation();
    });
    more->setProperty("rail",true);
    stack->addWidget(more);
    stack->addStretch();
    addKey("Settings");
    rail->setWidget(box);
    rail->setMaximumWidth(qBound(182, box->sizeHint().width() +
                                rail->style()->pixelMetric(QStyle::PM_ScrollBarExtent), 270));
    rail->setSizePolicy(QSizePolicy::Preferred,QSizePolicy::Expanding);
    content->insertWidget(0,rail);
    content->setSpacing(9);
}

void DesktopShell::navigate(const QString& key) {
    if(key=="node")openNode();
    else if(key=="explorer")win->showExplorerWindow();
    else if(indexes.contains(key))pages->setCurrentIndex(indexes.value(key));
    syncNavigation();
}
void DesktopShell::syncNavigation(){
    const int index=pages->currentIndex();
    title->setText(titles.value(index));
    for(auto it=buttons.cbegin();it!=buttons.cend();++it)it.value()->setChecked(index==it.key());
    for(auto* b:extra)b->setVisible(advanced||b==buttons.value(index));
    more->setText(advanced?tr("Fewer tools"):tr("More tools"));
    more->setAccessibleName(more->text());
    const QSignalBlocker guard(picker);
    picker->setCurrentIndex(picker->findData(indexes.key(index)));
}
void DesktopShell::layoutShell() {
    const int available=win->width()-(win->cmdKPanel_->isPanelOpen()?520:0);
    const auto margins=win->centralWidget()->layout()->contentsMargins();
    const int gutter=margins.left()+margins.right()+2*pages->parentWidget()->layout()->spacing();
    const int pageWidth=qMax(pages->minimumWidth(),pages->minimumSizeHint().width());
    const bool wide=available>=qMax(1110,pageWidth+rail->maximumWidth()+gutter);
    railToggle->setVisible(!classic&&wide);
    rail->setVisible(!classic&&pinned&&wide);
    picker->setVisible(!classic&&(!pinned||!wide));
    title->setVisible(classic||(pinned&&wide));
    identity->setVisible(win->width()>=810);
    railToggle->setText(pinned?tr("Collapse"):tr("Expand"));
    railToggle->setAccessibleName(pinned ? tr("Collapse navigation") : tr("Expand navigation"));
    if(win->isVisible())win->updateCompactTabs();
}

void DesktopShell::notify(const QString& kind) {
    // Persist categories and times only. No RPC messages, amounts, paths or identifiers.
    if(notifications.isEmpty())notifications=QSettings().value("desktop/notices").toStringList();
    notifications.prepend(QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm  ·  ")+kind);
    while(notifications.size()>100)notifications.removeLast();
    QSettings().setValue("desktop/notices",notifications);
    if(history){
        if(auto* list=history->findChild<QListWidget*>())list->insertItem(0,notifications.first());
    }else events->setText(tr("Notices (%1)").arg(++unread));
}
void DesktopShell::showHistory() {
    if(history){history->raise();history->activateWindow();return;}
    history=new QDialog(win);
    history->setAttribute(Qt::WA_DeleteOnClose);
    history->resize(490,370);
    history->setWindowTitle(tr("Notification history"));
    auto* layout=new QVBoxLayout(history);
    auto* list=new QListWidget;
    list->setAccessibleName(tr("Recent events on this device"));
    notifications=QSettings().value("desktop/notices").toStringList();
    list->addItems(notifications);
    layout->addWidget(list);
    auto* footer=new QDialogButtonBox(QDialogButtonBox::Close);
    footer->button(QDialogButtonBox::Close)->setText(tr("Close"));
    connect(footer,&QDialogButtonBox::rejected,history.data(),&QDialog::close);
    auto* clear=footer->addButton(tr("Clear history"),QDialogButtonBox::ResetRole);
    connect(clear,&QPushButton::clicked,list,[this,list]{
        list->clear();notifications.clear();QSettings().remove("desktop/notices");
    });
    layout->addWidget(footer);
    unread=0;events->setText(tr("Notices"));
    history->show();
}

// This is a visual privacy curtain, never an unlock operation. Preserve the
// original widget trees, focus policies, RPC state and any unsent edits.
void DesktopShell::cover(QWidget* window) {
    if(!window || !window->isWindow() || window->windowType()==Qt::Desktop || covers.contains(window))return;
    if(window->windowType()==Qt::Popup || window->windowType()==Qt::ToolTip){
        window->hide();return;
    }
    auto* shield=card("desktopPrivacyCover");
    shield->setParent(window);
    shield->setStyleSheet("QFrame#desktopPrivacyCover {background:#171b21;} QLabel {color:#d6dde6; background:transparent;} QPushButton {color:#222222; background:#f1b875; border-radius:7px; padding:8px;}");
    auto* layout=new QVBoxLayout(shield);
    layout->addStretch();
    auto* show=button(tr("Show data"),"desktopReveal",[this]{setPrivacy(false);});
    show->setAutoDefault(false);
    layout->addWidget(show,0,Qt::AlignCenter);
    if(window->height()>140){
        auto* note=label(tr("Privacy screen · Wallet lock unchanged"));
        note->setAlignment(Qt::AlignCenter);
        note->setWordWrap(true);
        layout->addWidget(note);
    }
    layout->addStretch();
    covers.insert(window,shield);
    shield->setGeometry(window->rect());
    shield->show();shield->raise();
    show->setFocus();
    connect(shield,&QObject::destroyed,this,[this,window]{covers.remove(window);});
}
void DesktopShell::setPrivacy(bool on){
    if(private_==on)return;
    private_=on;
    win->setMiningOutputCinematicEnabled(win->isMining_);
    if(on){
        for(auto* widget:QApplication::topLevelWidgets())
            if(widget->isVisible())cover(widget);
    }else{
        const auto pending=covers;
        covers.clear();
        for(const auto& widget:pending)if(widget){
            disconnect(widget,nullptr,this,nullptr);
            widget->hide();
            widget->deleteLater();
        }
        privacy->setFocus();
    }
}

bool DesktopShell::eventFilter(QObject* obj,QEvent* event){
    const auto type=event->type();
    if(obj==win && type==QEvent::Resize)layoutShell();
    if (type == QEvent::WindowStateChange && obj == minerWindow.data())
        setMiningFullscreenUi(minerWindow->isFullScreen());
    // Wait for reparenting and native window transitions to settle.
    if (((type == QEvent::Show || type == QEvent::Hide) &&
         (obj == win->txtMiningOutput_ || obj == win->miningCinema_)) ||
        (type == QEvent::WindowStateChange && (obj == win || obj == minerWindow.data()))) {
        QTimer::singleShot(0, this, [this] { win->setMiningOutputCinematicEnabled(win->isMining_); });
    }
    if(!private_)return false;
    auto* w=qobject_cast<QWidget*>(obj);
    if(type==QEvent::Show && w && w->isWindow())cover(w);
    if(type==QEvent::Resize && w && covers.value(w))covers.value(w)->setGeometry(w->rect());
    if(type==QEvent::ToolTip||type==QEvent::Shortcut||type==QEvent::ContextMenu)return true;
    if(type==QEvent::KeyPress||type==QEvent::KeyRelease||type==QEvent::ShortcutOverride){
        auto* key=static_cast<QKeyEvent*>(event);
        if(type==QEvent::KeyPress && key->key()==Qt::Key_H &&
            key->modifiers()==(Qt::ControlModifier|Qt::ShiftModifier))setPrivacy(false);
        if(w && w->objectName()=="desktopReveal" && key->key()==Qt::Key_Space)return false;
        return w!=nullptr;
    }
    return false;
}

void DesktopShell::buildSettings(){
    auto* settings=page("Settings");
    auto* stack=qobject_cast<QVBoxLayout*>(settings->layout());
    if(!stack)return;
    auto* group=new QGroupBox(tr("Appearance and navigation"));
    auto* appearance=new QVBoxLayout(group);
    auto* row=new QHBoxLayout;
    auto* styles=new QComboBox;
    styles->setObjectName("desktopTheme");
    styles->setAccessibleName(tr("Theme"));
    styles->addItem(tr("Graphite and copper"),"graphite");
    styles->addItem(tr("Light"),"light");
    styles->addItem(tr("Follow system"),"system");
    styles->setCurrentIndex(qMax(0,styles->findData(DesktopStyle::theme())));
    row->addWidget(label(tr("Appearance")));
    row->addWidget(styles);
    auto* reduce=new QCheckBox(tr("Reduce motion"));
    reduce->setObjectName("desktopReduceMotion");
    reduce->setChecked(DesktopStyle::reducedMotion());
    row->addWidget(reduce);
    row->addStretch();
    appearance->addLayout(row);
    connect(styles,qOverload<int>(&QComboBox::currentIndexChanged),this,[styles]{
        QSettings().setValue("desktop/theme",styles->currentData());
        DesktopStyle::refresh();
    });
    connect(reduce,&QCheckBox::toggled,this,[this](bool on){
        QSettings().setValue("desktop/reducedMotion",on);
        DesktopStyle::refresh();
        win->setMiningOutputCinematicEnabled(win->isMining_&&!on);
    });
    auto* options=new QHBoxLayout;
    auto* mode=new QComboBox;
    mode->setAccessibleName(tr("Navigation mode"));
    mode->addItems({tr("Simple"),tr("Advanced"),tr("Classic tabs")});
    mode->setCurrentIndex(classic?2:advanced?1:0);
    options->addWidget(label(tr("Navigation")));
    options->addWidget(mode);
    connect(mode,qOverload<int>(&QComboBox::activated),this,[this](int i){
        classic=i==2;
        QSettings().setValue("desktop/classicTabs",classic);
        if(!classic&&advanced!=(i==1))more->click();
        pages->tabBar()->setVisible(classic);
        layoutShell();
    });
    connect(more,&QPushButton::clicked,mode,[this,mode]{mode->setCurrentIndex(advanced?1:0);});
    options->addWidget(button(tr("Diagnostics console"),"desktopDiagnostics",[this]{diagnostics();}));
    options->addStretch();
    appearance->addLayout(options);
    stack->insertWidget(0,group);
    auto* filter=new QLineEdit;
    filter->setObjectName("desktopSettingsSearch");
    filter->setPlaceholderText(tr("Find a setting or category"));
    filter->setAccessibleName(filter->placeholderText());
    filter->setClearButtonEnabled(true);
    stack->insertWidget(0,filter);
    // Filter top-level sections only. Child controls retain their permission,
    // platform and daemon-dependent visibility.
    const auto groups=settings->findChildren<QGroupBox*>(QString(),Qt::FindDirectChildrenOnly);
    auto* empty=label(tr("No matching settings"));
    empty->hide(); stack->insertWidget(1,empty);
    connect(filter,&QLineEdit::textChanged,settings,[groups,empty](const QString& query){
        bool any=false;
        for(auto* box:groups){
            QString text=box->title();
            for(auto* l:box->findChildren<QLabel*>())text+=" "+l->text();
            for(auto* b:box->findChildren<QAbstractButton*>())text+=" "+b->text();
            const bool match=text.contains(query.trimmed(),Qt::CaseInsensitive);
            box->setVisible(match);
            any|=match;
        }
        empty->setVisible(!any);
    });
}

void DesktopShell::styleControls(){
    for(auto* table:win->findChildren<QTableWidget*>()){
        table->setShowGrid(false);
        table->setAlternatingRowColors(true);
        if(table->accessibleName().isEmpty()){
            QStringList headers;
            for(int i=0;i<table->columnCount();++i)
                if(table->horizontalHeaderItem(i))headers<<table->horizontalHeaderItem(i)->text();
            table->setAccessibleName(headers.join(", "));
        }
    }
    for(auto* field:win->findChildren<QLineEdit*>())
        if(field->accessibleName().isEmpty()&&!field->placeholderText().isEmpty())
            field->setAccessibleName(field->placeholderText());
}
