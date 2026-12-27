// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "desktopshell.h"
#include "wraprow.h"
#include "desktopstyle.h"
#include "mainwindow.h"
#include "QrUtil.h"
#include "rpcclient.h"
#include "inforow.h"
#include <algorithm>
#include <QAbstractItemModel>
#include <QApplication>
#include <QBoxLayout>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFontDatabase>
#include <QTextOption>
#include <QScreen>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSettings>
#include <QTabWidget>
#include <QTableWidget>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QSplitter>

namespace {
QString cell(QTableWidget* t,int r,int c) {
    auto* item=t->item(r,c);
    if(!item)return {};
    if((t->objectName()=="tblTransactions" && c==6)||(t->objectName()=="tblUTXOs" && c==0))
        return item->data(Qt::UserRole).toString();
    if(t->objectName()=="tblUTXOs" && c==5)return item->toolTip();
    return item->text();
}

// Keep the identifier intact for copying. Qt's standard message box can
// clip an unbroken address on narrow or high-DPI displays.
QTextEdit* identifierField(const QString& value, const QString& title) {
    auto* edit = new QTextEdit;
    // The surrounding form can be RTL. Copy the exact identifier without
    // inserting direction controls into the value.
    edit->setLayoutDirection(Qt::LeftToRight);
    edit->setReadOnly(true);
    edit->setAcceptRichText(false);
    edit->setAccessibleName(title);
    edit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    edit->setLineWrapMode(QTextEdit::WidgetWidth);
    edit->setWordWrapMode(QTextOption::WrapAnywhere);
    edit->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    edit->setPlainText(value);
    edit->setMinimumWidth(100);
    edit->setFixedHeight(edit->fontMetrics().lineSpacing() * 3 + 30);
    return edit;
}

void loadRows(QTableWidget* table,const QString& search) {
    const auto query=search.trimmed();
    for(int r=0;r<table->rowCount();++r){
        bool match=query.isEmpty();
        for(int c=0;c<table->columnCount()&&!match;++c)
            match=cell(table,r,c).contains(query,Qt::CaseInsensitive);
        table->setRowHidden(r,!match);
    }
}
}

void DesktopShell::buildOverview(){
    auto* home=page("Overview");
    auto* layout=qobject_cast<QVBoxLayout*>(home->layout());
    if(!layout)return;
    auto* hero=card("desktopHero");
    auto* top=new QHBoxLayout(hero);
    top->setContentsMargins(20,15,18,15);
    auto* left=new QVBoxLayout;
    auto* caption=label(tr("WALLET TOTAL"));
    caption->setProperty("eyebrow",true);
    left->addWidget(caption);
    balance=label(tr("Awaiting wallet"),"desktopAmount");
    balance->setWordWrap(true);
    balance->setAccessibleName(tr("Reported wallet total"));
    left->addWidget(balance);
    hint=label({});
    hint->setProperty("muted",true);
    hint->setWordWrap(true);
    left->addWidget(hint);
    top->addLayout(left,1);
    auto* actions=new QGridLayout;
    auto* send=button(tr("Send"),"desktopSend",[this]{navigate("Send");});
    auto* receive=button(tr("Receive"),"desktopReceive",[this]{navigate("Receive");});
    send->setStyleSheet("QPushButton#desktopSend { color:#201813; background:#edb16d; padding:7px 14px; border-radius:7px; font-weight:600; } QPushButton#desktopSend:hover { background:#ffd296; }");
    receive->setIcon(pages->tabIcon(indexes.value("Receive")));
    actions->addWidget(send,0,0);
    actions->addWidget(receive,0,1);
    actions->addWidget(button(tr("Balance details"),"desktopBreakdown",[this]{navigate("Wallet");}),1,0);
    auto* config=new QPushButton(tr("Customize"));
    config->setObjectName("customizeOverview");
    auto* menu=new QMenu(config);
    config->setMenu(menu);
    actions->addWidget(config,1,1);
    top->addLayout(actions);
    layout->insertWidget(0,hero);

    auto* recent=card();
    recent->setObjectName("desktopRecent");
    auto* line=new QHBoxLayout(recent);
    latest=label({},"desktopLastPayment");
    latest->setWordWrap(true);
    line->addWidget(latest,1);
    line->addWidget(button(tr("Activity"),"desktopHistory",[this]{navigate("Transactions");}));
    layout->insertWidget(1,recent);
    // Reorder whole rows. Keep the paired diagnostics aligned for comparisons.
    const QList<QPair<QString,QString>> groups={
        {"desktopRecent",tr("Recent activity")},{"desktopConsensus",tr("Network and consensus")},
        {"desktopServices",tr("Node and rewards")},{"desktopActivity",tr("Blocks and resources")},
        {"overviewAlertsBox",tr("Recent alerts")}};
    const auto order=QSettings().value("desktop/overviewOrder").toStringList();
    int position=1;
    for(const auto& key:order){
        if(!std::any_of(groups.cbegin(),groups.cend(),[&](const auto& pair){return pair.first==key;}))continue;
        if(auto* row=home->findChild<QWidget*>(key))layout->insertWidget(position++,row);
    }
    for(const auto& [key,text]:groups){
        auto* w=home->findChild<QWidget*>(key);
        if(!w)continue;
        auto* submenu=menu->addMenu(text);
        const QString prefix="desktop/overview/"+key;
        auto* visible=submenu->addAction(tr("Show panel"));
        visible->setCheckable(true);
        visible->setChecked(QSettings().value(prefix+"/show",true).toBool());
        w->setVisible(visible->isChecked());
        connect(visible,&QAction::toggled,w,[w,prefix](bool show){
            w->setVisible(show);QSettings().setValue(prefix+"/show",show);
        });
        submenu->addAction(tr("Move to top"),w,[layout,w,visible,groups]{
            visible->setChecked(true);
            layout->insertWidget(1,w);
            QStringList keys;
            for(int i=1;i<layout->count();++i)if(auto* child=layout->itemAt(i)->widget())
                for(const auto& g:groups)if(child->objectName()==g.first)keys<<g.first;
            QSettings().setValue("desktop/overviewOrder",keys);
        });
        const auto size=[w,prefix](int px){
            w->setMinimumHeight(px);
            QSettings().setValue(prefix+"/height",px);
        };
        w->setMinimumHeight(qBound(0,QSettings().value(prefix+"/height",0).toInt(),500));
        submenu->addAction(tr("Fit content"),w,[size]{size(0);});
        submenu->addAction(tr("Make taller"),w,[w,size]{size(qMin(500,w->height()+60));});
    }
}

bool DesktopShell::reviewPayment(const QString& wallet, const QString& recipient,
                                 const QString& amount, const QString& feeText) {
    if (private_) return false;
    QDialog box(win);
    box.setWindowTitle(tr("Review public payment"));
    box.setObjectName("desktopPaymentReview");
    auto* root = new QVBoxLayout(&box);
    root->setContentsMargins(20, 16, 20, 16);
    root->setSpacing(10);
    auto* heading = label(tr("Send %1 DIN").arg(amount), "desktopTitle");
    heading->setWordWrap(true);
    root->addWidget(heading);
    auto* source = label(tr("From  %1").arg(wallet.isEmpty() ? tr("Default wallet") : wallet));
    source->setWordWrap(true);
    root->addWidget(source);
    root->addWidget(label(tr("Recipient address")));
    auto* target = identifierField(recipient, tr("Full recipient address"));
    target->setObjectName("desktopReviewAddress");
    root->addWidget(target);
    for (const auto& line : {feeText, tr("The destination and amount are public. Check the full address before sending.")}) {
        auto* note = label(line);
        note->setWordWrap(true);
        root->addWidget(note);
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    auto* confirm = buttons->addButton(tr("Send payment"), QDialogButtonBox::AcceptRole);
    confirm->setAutoDefault(false);
    auto* cancel = buttons->button(QDialogButtonBox::Cancel);
    cancel->setText(tr("Cancel"));
    cancel->setDefault(true);
    cancel->setFocus();
    connect(buttons, &QDialogButtonBox::accepted, &box, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &box, &QDialog::reject);
    root->addWidget(buttons);
    box.resize(qMin(535, win->screen()->availableGeometry().width() - 36), box.sizeHint().height());
    return box.exec() == QDialog::Accepted && !private_;
}

void DesktopShell::showRecord(QTableWidget* table,int r,bool receive){
    if(private_||r<0||r>=table->rowCount())return;
    if(viewer)viewer->close();
    auto* dialog=new QDialog(win);
    viewer=dialog;
    dialog->setObjectName("desktopRecord");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(receive?tr("Receive address"):table==win->tblUTXOs_?tr("Output details"):tr("Transaction receipt"));
    auto* layout=new QVBoxLayout(dialog);
    if(receive){
        const auto address=cell(table,r,1).trimmed();
        if(address.isEmpty()){dialog->deleteLater();return;}
        auto* qr=label({},"desktopReceiveQR");
        qr->setAlignment(Qt::AlignCenter);
        qr->setAccessibleName(tr("QR code for the full address below"));
#if defined(DIN_HAVE_QRENCODE) || defined(Q_OS_MACOS)
        auto image=QrUtil::makeQr(address,288,4,3);
        if(!image.isNull())qr->setPixmap(QPixmap::fromImage(image));
        else qr->setText(tr("QR unavailable. Check the full address below."));
#else
        qr->setText(tr("No QR backend in this build. Use the address below."));
#endif
        layout->addWidget(qr);
        layout->addWidget(label(tr("Public receive address · Check the network and address before sharing.")));
        auto* copy=button(tr("Copy address"),"desktopCopyAddress",[address]{QApplication::clipboard()->setText(address);});
        layout->addWidget(copy);
    }
    auto* fields=new QFormLayout;
    fields->setRowWrapPolicy(QFormLayout::WrapLongRows);
    for(int i=0;i<table->columnCount();++i){
        if(!table->horizontalHeaderItem(i)||!table->item(r,i))continue;
        const auto raw = cell(table,r,i);
        const auto title = table->horizontalHeaderItem(i)->text();
        if (raw.size() > 32 || (receive && i == 1)) {
            fields->addRow(title, identifierField(raw, title));
            continue;
        }
        auto* value=label(raw);
        value->setWordWrap(true);
        value->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse|Qt::TextSelectableByKeyboard);
        fields->addRow(table->horizontalHeaderItem(i)->text(),value);
    }
    layout->addLayout(fields);
    auto* footer=new QDialogButtonBox(QDialogButtonBox::Close);
    footer->button(QDialogButtonBox::Close)->setText(tr("Close"));
    connect(footer,&QDialogButtonBox::rejected,dialog,&QDialog::close);
    if(!receive){
        const auto txid=cell(table,r,table==win->tblUTXOs_?0:6);
        if(QRegularExpression("^[a-fA-F0-9]{64}$").match(txid).hasMatch()){
            auto* open=footer->addButton(tr("Open in Explorer"),QDialogButtonBox::ActionRole);
            connect(open,&QPushButton::clicked,dialog,[this,txid]{
                win->edtBlockHash_->setText(txid);win->showExplorerWindow();win->onRefreshBlocks();
            });
        }
    }
    layout->addWidget(footer);
    dialog->resize(530,receive?585:340);
    dialog->show();
}

void DesktopShell::addSearch(QTableWidget* table,const QString& name,bool receive){
    auto* parent=table->parentWidget();
    auto* layout=qobject_cast<QVBoxLayout*>(parent->layout());
    if(!layout)return;
    const bool outputs=table==win->tblUTXOs_;
    auto* filter=new QLineEdit;
    filter->setObjectName("desktopSearch"+table->objectName());
    filter->setProperty("desktopFilter",true);
    filter->setAccessibleName(name);
    filter->setClearButtonEnabled(true);
    filter->setPlaceholderText(name);
    auto* row=new QHBoxLayout;
    row->addWidget(filter,1);
    auto* details=button(receive?tr("Show QR and address"):tr("View details"),"desktopDetails"+table->objectName(),
        [this,table,receive]{showRecord(table,table->currentRow(),receive);});
    details->setEnabled(false);
    row->addWidget(details);
    connect(table,&QTableWidget::itemSelectionChanged,details,[table,details]{
        details->setEnabled(table->currentRow()>=0&&!table->isRowHidden(table->currentRow())&&
                            !table->selectedItems().isEmpty());
    });
    auto* delay=new QTimer(table);
    delay->setSingleShot(true);
    connect(delay,&QTimer::timeout,table,[table,filter,details]{
        loadRows(table,filter->text());
        details->setEnabled(table->currentRow()>=0&&!table->isRowHidden(table->currentRow())&&
                            !table->selectedItems().isEmpty());
    });
    connect(filter,&QLineEdit::textChanged,delay,[delay]{delay->start(65);});
    connect(table->model(),&QAbstractItemModel::dataChanged,delay,[delay,filter]{
        if(!filter->text().isEmpty())delay->start(0);
    });
    connect(table,&QTableWidget::cellDoubleClicked,this,[this,table,receive](int r,int col){
        if(!receive||col==1)showRecord(table,r,receive);
    });
    if(outputs){
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::ExtendedSelection);
        auto* selected=label(tr("No selection"),"desktopSelectedCoins");
        row->addWidget(selected);
        connect(table,&QTableWidget::itemSelectionChanged,selected,[table,selected]{
            const auto list=table->selectionModel()->selectedRows(2);
            double sum=0;
            for(const auto& index:list) sum+=index.data(Qt::UserRole).toDouble();
            selected->setText(list.isEmpty()?tr("No selection"):
                tr("%1 selected · %2 DIN").arg(list.size()).arg(sum,0,'f',8));
        });
        auto* preview=button(tr("Preview consolidation"),"desktopPreviewCoins",[this]{win->btnConsolidate_->click();});
        preview->setToolTip(tr("Daemon selects the inputs. Row selection is for comparison only."));
        row->addWidget(preview);
        auto* note=label(tr("Selection totals are for inspection. Consolidation chooses eligible coins automatically and previews its fee."));
        note->setWordWrap(true);note->setProperty("muted",true);
        layout->insertWidget(layout->indexOf(table),note);
    }
    layout->insertLayout(layout->indexOf(table),row);
}

void DesktopShell::buildWallet(){
    win->tblAddresses_->setObjectName("desktopAddresses");
    addSearch(win->tblAddresses_,tr("Find an address or label"),true);
    addSearch(win->tblTransactions_,tr("Search loaded activity by transaction ID, address, date or amount"));
    addSearch(win->tblUTXOs_,tr("Find an output on this page"));
    if(auto* contracts=win->tblContracts_){
        auto* layout=qobject_cast<QVBoxLayout*>(contracts->parentWidget()->layout());
        if(layout && layout->indexOf(contracts)>=0){
            auto* detail=label({},"desktopCovenantStatus");
            detail->setWordWrap(true);
            detail->setProperty("muted",true);
            auto update=[contracts,detail]{
                const int row=contracts->currentRow();
                auto* state=row>=0?contracts->item(row,4):nullptr;
                if(!state || contracts->selectedItems().isEmpty()){
                    detail->setText(tr("Select a contract to see its current stage."));
                    return;
                }
                const auto status=state->data(Qt::UserRole).toString();
                const auto next=status=="Tracked" ? tr("Descriptor saved. Inspect for a confirmed matching output.")
                    : status=="Spent" ? tr("The output has been spent.")
                    : status=="Active" ? tr("Review the spending conditions and any lock period.")
                    : status=="Pending" || status=="Confirming" ? tr("Waiting for confirmations.")
                    : tr("Spending conditions unverified.");
                detail->setText(state->text()+"   ·   "+next);
            };
            connect(contracts,&QTableWidget::itemSelectionChanged,detail,update);
            connect(contracts,&QTableWidget::cellChanged,detail,[update](int,int col){if(col==4)update();});
            layout->insertWidget(layout->indexOf(contracts)+1,detail);
            update();
        }
    }
    DesktopStyle::primary(win->btnSend_);
    DesktopStyle::primary(win->btnDeriveAddress_);
    DesktopStyle::name(win->edtRecipient_,tr("Payment recipient"));
    DesktopStyle::name(win->edtAmount_,tr("Amount in DIN"));
    DesktopStyle::name(win->cmbFeePreset_,tr("Fee priority"));
    DesktopStyle::name(win->cmbReceiveMode_,tr("Receive address type"));
    auto* receive=page("Receive");
    if(auto* layout=qobject_cast<QVBoxLayout*>(receive->layout())){
        auto* shortcuts=new QHBoxLayout;
        shortcuts->addWidget(button(tr("Create invoice"),"desktopInvoice",[this]{navigate("Pay/Collect");}));
        shortcuts->addWidget(button(tr("Private receiving"),"desktopShielded",[this]{navigate("Shielded");}));
        shortcuts->addStretch();
        layout->insertLayout(1,shortcuts);
    }
    // Rely on the accepted wallet snapshot. Never reconstruct a spendable
    // amount from total, locked, hidden, or pending amounts.
    auto* wallet=page("Wallet");
    if(auto* layout=qobject_cast<QVBoxLayout*>(wallet->layout())){
        auto* actions=new WrapRow;
        for(const auto& key:{"Send","Receive","Transactions","Shielded","UTXOs"}){
            if(!indexes.contains(key))continue;
            auto* open=button(titles.value(indexes.value(key)),QString("desktopWallet")+key,[this,key]{navigate(key);});
            open->setIcon(pages->tabIcon(indexes.value(key)));
            actions->addWidget(open);
        }
        layout->insertLayout(1,actions);
    }
}

void DesktopShell::walletChanged(){
    if(viewer)viewer->close();
    balance->setText(tr("Awaiting wallet"));
    hint->clear();
    identity->clear();
    identity->setToolTip({});
    latest->clear();
    if(lookups)lookups->clear();
    if(win->explorerWindow_ && win->explorerWindow_->isVisible())win->explorerWindow_->hide();
    for(auto* filter:win->findChildren<QLineEdit*>())if(filter->property("desktopFilter").toBool())filter->clear();
}
