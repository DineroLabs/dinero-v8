#pragma once
// The dinero-qt side of the wallet.orchard.* RPC contract, in one place.
// Every method name, request field and result field the Orchard screens use
// is here; screens never build or read Orchard JSON themselves. Mirrors
// src/rpc/orchard_account_rpc.cpp on Codex's integration branch (ac5c81f76).
// Candidate discovery extensions and qualification limits are documented in
// docs/design/orchard-qt-rpc-contract.md.
#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRandomGenerator>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>
#include <cmath>

namespace OrchardContract {

// --- Method names --------------------------------------------------------
inline const QString kCreateAccount = QStringLiteral("wallet.orchard.createaccount");
inline const QString kNewAddress = QStringLiteral("wallet.orchard.getnewaddress");
inline const QString kQueueShield = QStringLiteral("wallet.orchard.queueshield");
inline const QString kFinishShield = QStringLiteral("wallet.orchard.finishshield");
inline const QString kQueueSpend = QStringLiteral("wallet.orchard.queuespend");
inline const QString kFinishSpend = QStringLiteral("wallet.orchard.finishspend");
inline const QString kListAccounts = QStringLiteral("wallet.orchard.listaccounts");
inline const QString kListReceived = QStringLiteral("wallet.orchard.listreceived");
inline const QString kListOperations = QStringLiteral("wallet.orchard.listoperations");
// Reports authenticated checkpoint balances; it is not lasting spend readiness.
inline const QString kBalance = QStringLiteral("wallet.orchard.getbalance");

inline const QString kWalletBinding = QStringLiteral("wallet.orchard.getwalletbinding");
inline const QString kActivationStatus = QStringLiteral("orchard.getactivationstatus");
inline bool ValidBinding(const QString& s) {
    if (s.size() != 64) return false;
    for (const QChar c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return s != QString(64, '0');
}
inline std::optional<QString> ParseBinding(const QJsonValue& v, const QString& wallet) {
    if (!v.isObject()) return {};
    const auto o = v.toObject();
    if (o.contains("error") || o.value("wallet_name").toString() != wallet ||
        !o.value("wallet_binding").isString() || !ValidBinding(o.value("wallet_binding").toString())) return {};
    return o.value("wallet_binding").toString();
}

// --- Limits the node enforces (shown before sending) ---------------------
constexpr int kMaxShieldedPayments = 8;
constexpr int kMaxTransparentOutputs = 1024;
constexpr int kMaxMemoBytes = 512;
constexpr quint64 kMaxAccount = 0x7FFFFFFFULL;

// One nonzero 32-byte id per payment, from the system CSPRNG. Reusing it with
// byte-identical parameters is how a retry never creates a second payment.
inline QString NewRequestId() {
    QByteArray bytes(32, '\0');
    do {
        for (int i = 0; i < 32; i += 4) {
            const quint32 r = QRandomGenerator::system()->generate();
            for (int b = 0; b < 4; ++b) bytes[i + b] = char((r >> (8 * b)) & 0xff);
        }
    } while (bytes.count('\0') == 32);
    return QString::fromLatin1(bytes.toHex());
}

struct Recipient {
    QString address;
    quint64 amountUna = 0;
    QByteArray memo;  // shielded payments only; empty = no memo
};

// What one payment asks the node for. Kept unchanged across every retry.
struct Request {
    enum class Kind { Shield, Spend };
    Kind kind = Kind::Spend;
    quint64 account = 0;
    QString requestId;
    quint64 expectedRevision = 0;
    QVector<Recipient> payments;  // Orchard (dinorch1…) recipients
    QVector<Recipient> outputs;   // transparent recipients (unshield); Spend only
    quint64 feeUna = 0;
};

inline QJsonArray RecipientsJson(const QVector<Recipient>& list, bool shielded) {
    QJsonArray out;
    for (const auto& r : list) {
        QJsonObject o{{"address", r.address}, {"amount_una", QJsonValue(qint64(r.amountUna))}};
        if (shielded && !r.memo.isEmpty()) o["memo_hex"] = QString::fromLatin1(r.memo.toHex());
        out.append(o);
    }
    return out;
}

// Exact field sets: the node rejects any extra or missing field.
inline QJsonObject QueueParams(const Request& r) {
    QJsonObject p{{"account", QJsonValue(qint64(r.account))},
                  {"request_id", r.requestId},
                  {"expected_revision", QJsonValue(qint64(r.expectedRevision))},
                  {"payments", RecipientsJson(r.payments, true)},
                  {"fee_una", QJsonValue(qint64(r.feeUna))}};
    if (r.kind == Request::Kind::Spend) p["outputs"] = RecipientsJson(r.outputs, false);
    return p;
}
// Complete the authenticated stored request without resending recipients.
inline QJsonObject FinishParams(const Request& r) {
    return {{"account", QJsonValue(qint64(r.account))}, {"request_id", r.requestId}};
}
inline QString QueueMethod(const Request& r) { return r.kind == Request::Kind::Shield ? kQueueShield : kQueueSpend; }
inline QString FinishMethod(const Request& r) { return r.kind == Request::Kind::Shield ? kFinishShield : kFinishSpend; }

inline QJsonObject AccountParams(quint64 account) { return QJsonObject{{"account", QJsonValue(qint64(account))}}; }

// What fee a send or unshield of this intent needs on this node, asked before
// anything is queued. Read-only on the node. A shield is not priced this way
// (its size depends on the public coins it spends, known only when it is
// signed). Exact field set, like the queue request without its id, revision
// and fee.
inline const QString kEstimateFee = QStringLiteral("wallet.orchard.estimatefee");
inline QJsonObject EstimateParams(const Request& r) {
    return QJsonObject{{"account", QJsonValue(qint64(r.account))},
                       {"payments", RecipientsJson(r.payments, true)},
                       {"outputs", RecipientsJson(r.outputs, false)}};
}

// Cancelling a saved request that was reserved but never signed. Nothing was
// sent for such a request; the node removes it and releases what it set
// aside. A signed request is refused by the node (operation_signed).
inline const QString kCancelReserved = QStringLiteral("wallet.orchard.cancelreserved");
// The account's full viewing key as text, for an auditor. The request must
// say that it shows every private payment; the page asks the user first.
inline const QString kExportViewingKey = QStringLiteral("wallet.orchard.exportviewingkey");
inline QJsonObject ViewingKeyParams(quint64 account) {
    return QJsonObject{{"account", QJsonValue(qint64(account))}, {"reveals_all_payments", true}};
}
// The key, only from a reply for THIS account that says it cannot spend and
// carries a key of this network's viewing-key form (never an address). With a
// second key for the payments after the switch, both, separated by a space.
inline std::optional<QString> ParseViewingKey(const QJsonValue& v, quint64 account, const QString& chain) {
    if (!v.isObject()) return {};
    const auto o = v.toObject();
    if (o.contains("error")) return {};
    if (!o.value("account").isDouble() || o.value("account").toDouble() != double(account)) return {};
    if (!o.value("can_spend").isBool() || o.value("can_spend").toBool()) return {};
    const QString c = chain.toLower();
    const QString network = (c == "main" || c == "mainnet") ? "" : (c == "test" || c == "testnet") ? "t" : "r";
    const auto valid = [](const QString& key, const QString& prefix) {
        if (!key.startsWith(prefix) || key.size() > 192 || key.size() < prefix.size() + 100) return false;
        for (const QChar ch : key) if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) return false;
        return true;
    };
    const auto key = o.value("viewing_key").toString();
    if (!valid(key, network + "dinview1")) return {};
    if (!o.contains("dinero_viewing_key")) return key;
    const auto dinero = o.value("dinero_viewing_key").toString();
    if (!valid(dinero, network + "dinshview1")) return {};
    return key + ' ' + dinero;
}
inline QJsonObject CancelParams(quint64 account, const QString& operationId) {
    return QJsonObject{{"account", QJsonValue(qint64(account))}, {"operation_id", operationId}};
}
// The new account revision, only for a reply that says THIS request on THIS
// account was cancelled.
inline std::optional<quint64> ParseCancelled(const QJsonValue& v, quint64 account, const QString& operationId) {
    if (!v.isObject()) return {};
    const auto o = v.toObject();
    if (o.contains("error") || !o.value("cancelled").isBool() || !o.value("cancelled").toBool()) return {};
    if (!o.value("account").isDouble() || o.value("account").toDouble() != double(account)) return {};
    if (o.value("operation_id").toString() != operationId || operationId.isEmpty()) return {};
    const auto revision = o.value("account_revision");
    if (!revision.isDouble() || revision.toDouble() < 1.0) return {};
    return static_cast<quint64>(revision.toDouble());
}

// --- Results ---------------------------------------------------------------
// swap.*/wallet.orchard.* report refusals in-band as {"error": "..."}.
inline std::optional<QString> InBandError(const QJsonValue& v) {
    if (v.isObject() && v.toObject().contains("error") && !v.toObject().value("error").isNull())
        return v.toObject().value("error").toVariant().toString();
    return std::nullopt;
}

// Monetary values are accepted only when the JSON integer is exactly representable.
inline std::optional<quint64> ReadUna(const QJsonValue& v) {
    if (!v.isDouble()) return {};
    const double d=v.toDouble();
    if (!std::isfinite(d) || d<0 || d>9007199254740991.0 || std::floor(d)!=d) return {};
    return quint64(d);
}
// Wire hashes are lowercase 32-byte hex; zero is allowed for a checkpoint
// digest. Operation/request IDs separately require a nonzero value.
inline bool ValidHash32(const QJsonValue& value) {
    if (!value.isString()) return false;
    const auto s=value.toString();
    if (s.size()!=64) return false;
    for (const QChar c:s) if (!((c>='0' && c<='9') || (c>='a' && c<='f'))) return false;
    return true;
}
struct CatalogAccount {
    quint64 account=0, revision=0, sequence=0, height=0;
    QString digest, blockHash, firstReceiveAddress;
};
struct AccountsReply {
    quint64 sourceSequence=0;
    QString sourceDigest;
    QVector<CatalogAccount> accounts;
};
inline std::optional<AccountsReply> ParseAccounts(const QJsonValue& v) {
    if(InBandError(v) || !v.isObject())return {};
    const auto o=v.toObject();const auto sequence=ReadUna(o.value("captured_source_sequence"));
    if(!sequence || !ValidHash32(o.value("captured_source_digest")) || !o.value("accounts").isArray())return {};
    const auto rows=o.value("accounts").toArray();if(rows.size()>1024)return {};
    AccountsReply result{*sequence,o.value("captured_source_digest").toString(),{}};QSet<quint64> ids;
    for(const auto& row:rows) {
        if(!row.isObject())return {};const auto a=row.toObject();
        const auto id=ReadUna(a.value("account")),revision=ReadUna(a.value("account_revision")),
            checkpoint=ReadUna(a.value("account_sequence")),height=ReadUna(a.value("checkpoint_height"));
        if(!id || *id>kMaxAccount || ids.contains(*id) || !revision || !*revision ||
           !checkpoint || *checkpoint>*sequence || !height || *height>0xffffffffULL ||
           !ValidHash32(a.value("account_digest")) || !ValidHash32(a.value("checkpoint_hash")) ||
           (*checkpoint==*sequence && a.value("account_digest")!=o.value("captured_source_digest")))return {};
        QString first;
        if(a.contains("first_receive_address")) {
            if(!a.value("first_receive_address").isString())return {};
            first=a.value("first_receive_address").toString();
            bool known=false;
            for(const char* prefix:{"dinorch1","tdinorch1","rdinorch1","dinsh1","tdinsh1","rdinsh1"})
                known=known || first.startsWith(QLatin1String(prefix));
            if(!known)return {};
        }
        ids.insert(*id);result.accounts.push_back({*id,*revision,*checkpoint,*height,
            a.value("account_digest").toString(),a.value("checkpoint_hash").toString(),first});
    }
    return result;
}


// A page is one authenticated account revision; callers must never combine
// pages from different revisions. These receipts include spent notes/change.
struct ReceivedNote {
    QString txid, scope, blockHash, recipientHex, memoHex;
    quint64 action=0, amount=0, height=0;
};
struct ReceivedReply {
    quint64 account=0, revision=0, sequence=0, sourceSequence=0, height=0;
    quint64 offset=0, limit=0, total=0;
    QString digest, sourceDigest, blockHash;
    bool caughtUp=false;
    std::optional<quint64> nextOffset;
    QVector<ReceivedNote> notes;
};
inline bool ExactHex(const QJsonValue& v,int bytes) {
    if(!v.isString() || v.toString().size()!=bytes*2)return false;
    for(const QChar c:v.toString())if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    return true;
}
inline QJsonObject ReceivedParams(quint64 account,quint64 offset=0,quint64 revision=0) {
    auto p=AccountParams(account);p["offset"]=QJsonValue(qint64(offset));p["limit"]=100;
    if(revision)p["expected_revision"]=QJsonValue(qint64(revision));
    return p;
}
inline std::optional<ReceivedReply> ParseReceived(const QJsonValue& v) {
    if(!v.isObject() || InBandError(v))return {};
    const auto o=v.toObject();const auto account=ReadUna(o.value("account")),revision=ReadUna(o.value("account_revision")),
        seq=ReadUna(o.value("account_sequence")),source=ReadUna(o.value("captured_source_sequence")),height=ReadUna(o.value("checkpoint_height")),
        offset=ReadUna(o.value("offset")),limit=ReadUna(o.value("limit")),total=ReadUna(o.value("total_count"));
    if(!account || *account>kMaxAccount || !revision || !*revision || !seq || !source || *seq>*source ||
       !height || *height>0xffffffffULL || !offset || !limit || !*limit || *limit>1000 || !total || *total>65536 || *offset>*total ||
       !ValidHash32(o.value("account_digest")) || !ValidHash32(o.value("captured_source_digest")) || !ValidHash32(o.value("checkpoint_hash")) ||
       !o.value("history_complete").isBool() || !o.value("history_complete").toBool() ||
       !o.value("account_caught_up_to_captured_source").isBool() || !o.value("received").isArray() || !o.contains("next_offset"))return {};
    const bool caughtUp=*seq==*source && o.value("account_digest")==o.value("captured_source_digest");
    if((*seq==*source && !caughtUp) || o.value("account_caught_up_to_captured_source").toBool()!=caughtUp)return {};
    const auto rows=o.value("received").toArray();const quint64 count=qMin(*limit,*total-*offset);
    if(quint64(rows.size())!=count)return {};
    ReceivedReply r;r.account=*account;r.revision=*revision;r.sequence=*seq;r.sourceSequence=*source;r.height=*height;
    r.offset=*offset;r.limit=*limit;r.total=*total;r.caughtUp=caughtUp;r.digest=o.value("account_digest").toString();
    r.sourceDigest=o.value("captured_source_digest").toString();r.blockHash=o.value("checkpoint_hash").toString();
    if(*offset+count<*total) {
        r.nextOffset=ReadUna(o.value("next_offset"));if(!r.nextOffset || *r.nextOffset!=*offset+count)return {};
    } else if(!o.value("next_offset").isNull())return {};
    QSet<QString> ids;quint64 priorHeight=0;QString priorBlock;
    for(const auto& row:rows) {
        if(!row.isObject())return {};const auto n=row.toObject();
        const auto action=ReadUna(n.value("action_index")),amount=ReadUna(n.value("amount_una")),at=ReadUna(n.value("height"));
        const auto scope=n.value("scope").toString(),txid=n.value("txid").toString(),block=n.value("block_hash").toString();
        if(!action || *action>0xffffffffULL || !amount || !*amount || !at || *at>*height || *at<priorHeight ||
           (scope!="external" && scope!="internal") || !ValidBinding(txid) || !ValidBinding(block) ||
           !ExactHex(n.value("recipient_hex"),43) || !ExactHex(n.value("memo_hex"),512) ||
           (*at==*height && block!=r.blockHash) ||
           (!priorBlock.isEmpty() && *at==priorHeight && block!=priorBlock))return {};
        const auto id=txid+":"+QString::number(*action);if(ids.contains(id))return {};ids.insert(id);priorHeight=*at;priorBlock=block;
        r.notes.push_back({txid,scope,block,n.value("recipient_hex").toString(),n.value("memo_hex").toString(),*action,*amount,*at});
    }
    return r;
}

struct AccountReply { QString address; quint64 account = 0; quint64 revision = 0; bool requiresSync = false; };
inline std::optional<AccountReply> ParseAccount(const QJsonValue& v, bool creating=false) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();const auto account=ReadUna(o.value("account")), revision=ReadUna(o.value("revision"));
    const auto address=o.value("address").toString();
    if (!account || *account>kMaxAccount || !revision || *revision==0 ||
        !o.value("address").isString() || address.isEmpty() || address.trimmed()!=address ||
        (o.contains("requires_sync") && !o.value("requires_sync").isBool()) ||
        (creating && (!o.value("requires_sync").isBool() || !o.value("requires_sync").toBool()))) return {};
    return AccountReply{address,*account,*revision,o.value("requires_sync").toBool()};
}

struct ActivationReply {
    QString network, state;
    QString nodeNotice, storageUpgradeReason;
    quint64 tipHeight=0, nextHeight=0;
    bool activeAtTip=false, activeForNext=false, walletBackend=false;
    bool nodeSupported=false, storageUpgradeRefused=false;
};
inline QString CanonicalNetwork(const QString& name) {
    if(name=="main" || name=="mainnet")return "mainnet";
    if(name=="test" || name=="testnet")return "testnet";
    if(name=="regtest")return "regtest";
    return {};
}
inline std::optional<ActivationReply> ParseActivation(const QJsonValue& v,const QString& expectedNetwork) {
    if(InBandError(v) || !v.isObject())return {};
    const auto o=v.toObject();const auto network=o.value("network").toString(), state=o.value("activation_state").toString();
    const auto tip=ReadUna(o.value("tip_height")), next=ReadUna(o.value("next_block_height"));
    const auto mode=o.value("storage_mode").toString();
    if(CanonicalNetwork(expectedNetwork).isEmpty() || network!=CanonicalNetwork(expectedNetwork) ||
        !tip || *tip>0xffffffffULL || !next || *next!=*tip+1 || !ValidHash32(o.value("tip_hash")) ||
        !o.value("rule_active_at_tip").isBool() || !o.value("rule_active_for_next_block").isBool() ||
        !o.value("wallet_backend_compiled").isBool() || !o.value("node_supported").isBool() ||
        !o.value("node_notice").isString() || !o.value("storage_upgrade_refused").isBool() ||
        !o.value("storage_upgrade_reason").isString() ||
        (mode!="full" && mode!="compact" && mode!="stateless"))return {};
    const bool supported=o.value("node_supported").toBool(), refused=o.value("storage_upgrade_refused").toBool();
    const auto notice=o.value("node_notice").toString();
    const auto reason=o.value("storage_upgrade_reason").toString();
    if(reason!="none" && reason!="insufficient_disk" && reason!="open_file_limit" && reason!="other")return {};
    if(refused!=(reason!="none"))return {};
    if((refused || mode=="stateless") && supported) return {};
    if(!supported && notice.isEmpty()) return {};
    const bool active=o.value("rule_active_at_tip").toBool(), nextActive=o.value("rule_active_for_next_block").toBool();
    if(state=="unscheduled") {
        if(!o.contains("activation_height") || !o.value("activation_height").isNull() ||
            !o.contains("branch_id") || !o.value("branch_id").isNull() || active || nextActive)return {};
    } else if(state=="scheduled" || state=="active") {
        const auto height=ReadUna(o.value("activation_height")), branch=ReadUna(o.value("branch_id"));
        if(!height || *height>=0xffffffffULL || !branch || *branch==0 || *branch>0xffffffffULL ||
            active!=(*tip>=*height) || nextActive!=(*next>=*height) || (state=="active")!=active)return {};
    } else return {};
    return ActivationReply{network,state,notice,reason,*tip,*next,active,nextActive,
        o.value("wallet_backend_compiled").toBool(),supported,refused};
}

struct QueueReply {
    QString operationId, durableState;
    quint64 accountRevision = 0;
    bool proofQueued = false, existingRequest = false, archived = false;
    quint64 account = 0;
};
inline std::optional<QueueReply> ParseQueue(const QJsonValue& v) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();
    const auto account=ReadUna(o.value("account")), revision=ReadUna(o.value("account_revision"));
    const auto state=o.value("durable_state").toString();
    if (!account || *account>kMaxAccount || !revision ||
        !o.value("operation_id").isString() || !ValidBinding(o.value("operation_id").toString()) ||
        (state!="reserved" && state!="signed") || !o.value("proof_queued").isBool() ||
        !o.value("existing_request").isBool() || !o.value("archived").isBool()) return {};
    return QueueReply{o.value("operation_id").toString(),state,*revision,
        o.value("proof_queued").toBool(),o.value("existing_request").toBool(),o.value("archived").toBool(),*account};
}

struct FinishReply {
    QString operationId, txid, submissionCode, submissionMessage;
    bool admitted = false, alreadyInMempool = false;
    quint64 account = 0;
};
inline std::optional<FinishReply> ParseFinish(const QJsonValue& v) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();const auto account=ReadUna(o.value("account"));
    if (!account || *account>kMaxAccount || !o.value("operation_id").isString() ||
        !ValidBinding(o.value("operation_id").toString()) || o.value("durable_state").toString()!="signed" ||
        !ValidHash32(o.value("txid")) || !o.value("admitted").isBool() ||
        !o.value("already_in_mempool").isBool() || !o.value("submission_code").isString() ||
        o.value("submission_code").toString().isEmpty() || !o.value("submission_message").isString()) return {};
    // Spend completion reports this field; shield completion currently does not.
    if (o.contains("account_revision") && !ReadUna(o.value("account_revision"))) return {};
    return FinishReply{o.value("operation_id").toString(),o.value("txid").toString(),
        o.value("submission_code").toString(),o.value("submission_message").toString(),
        o.value("admitted").toBool(),o.value("already_in_mempool").toBool(),*account};
}

// Only queued/running is progress. Missing/failed/cancelled must not spin.
inline bool IsProofNotReady(const QJsonValue& reply) {
    if (!reply.isObject()) return false;
    const auto o=reply.toObject();const auto state=o.value("proof_state").toString();
    return o.value("error_code").toString()=="proof_not_ready" &&
        o.value("reservation_retained").isBool() && o.value("reservation_retained").toBool() &&
        (state=="queued" || state=="running");
}
// The node reports stale_account_revision, request_id_conflict and
// request_not_current separately. These refusals do not authorize a new ID
// or imply that a reservation was released.

struct Operation {
    QString operationId, durableState, txid;
    QString outcome;  // empty means no recorded observation at this checkpoint
    quint64 height = 0;
    QString completionMethod; // absent for old intents; never infer it
    // Only what the node said. Absent (an older node) is not "false".
    std::optional<bool> mayHaveLeft;
    // Made before the switch to the Dinero pool and in no block: it cannot be sent any more.
    bool missedSwitch = false;
};
// What the account itself did in the Dinero pool, except for deposits (they are operations).
struct PrivateTransaction {
    QString txid, kind;  // "update", "payment" or "withdrawal"
    quint64 amount = 0, fee = 0, height = 0;  // height 0: waits for a block
};
// An old payment that missed the switch and was dropped. Nothing was sent.
struct ExpiredOperation { QString operationId, kind, txid; };
// Reserved, not signed, and nothing observed on chain for it.
inline bool Cancellable(const Operation& op) {
    return op.durableState == "reserved" && op.outcome.isEmpty() && op.txid.isEmpty() && op.operationId.size() == 64;
}
// A signed payment (never a shield) that the node says it never handed to
// the network, with nothing observed on chain for it.
inline bool CancellableSigned(const Operation& op) {
    return op.durableState == "signed" && op.outcome.isEmpty() && op.operationId.size() == 64 &&
        op.completionMethod == QStringLiteral("wallet.orchard.finishspend") && op.mayHaveLeft.has_value() && !*op.mayHaveLeft;
}
inline const QString kCancelSigned = QStringLiteral("wallet.orchard.cancelsigned");
inline QJsonObject CancelSignedParams(quint64 account, const QString& operationId) {
    return QJsonObject{{"account", QJsonValue(qint64(account))}, {"operation_id", operationId}, {"may_still_confirm", true}};
}
struct OperationsReply {
    quint64 accountRevision = 0, accountSequence = 0, sourceSequence = 0;
    QVector<Operation> operations;
    QVector<PrivateTransaction> transactions;
    QVector<ExpiredOperation> expired;
    quint64 account = 0;
    bool syncing() const { return accountSequence < sourceSequence; }
};
inline std::optional<OperationsReply> ParseOperations(const QJsonValue& v) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();
    const auto account=ReadUna(o.value("account")), revision=ReadUna(o.value("account_revision")),
        sequence=ReadUna(o.value("account_sequence")), source=ReadUna(o.value("captured_source_sequence"));
    if (!account || *account>kMaxAccount || !revision || !sequence || !source || *sequence>*source ||
        !ValidHash32(o.value("account_digest")) || !ValidHash32(o.value("captured_source_digest")) ||
        (*sequence==*source && o.value("account_digest")!=o.value("captured_source_digest")) ||
        !o.value("operations").isArray()) return {};
    OperationsReply r;
    r.account=*account;r.accountRevision=*revision;r.accountSequence=*sequence;r.sourceSequence=*source;
    QSet<QString> seen;
    // Validate every row before returning a result; a malformed late row must
    // not publish an apparently complete prefix or an invented empty list.
    for (const auto& value:o.value("operations").toArray()) {
        if (!value.isObject()) return {};
        const auto op=value.toObject();
        if (!op.value("operation_id").isString() || !ValidBinding(op.value("operation_id").toString()) ||
            seen.contains(op.value("operation_id").toString()) || !op.value("durable_state").isString() ||
            !op.contains("chain_observation")) return {};
        const auto phase=op.value("durable_state").toString();
        if (phase!="reserved" && phase!="signed") return {};
        if (phase=="signed" ? !ValidHash32(op.value("txid")) : op.contains("txid")) return {};
        Operation x{op.value("operation_id").toString(),phase,
            phase=="signed"?op.value("txid").toString():QString(),{},0};
        if(op.contains("completion_method")) {
            if(!op.value("completion_method").isString())return {};
            x.completionMethod=op.value("completion_method").toString();
            if(x.completionMethod!=kFinishShield && x.completionMethod!=kFinishSpend)return {};
        }
        if(op.contains("may_have_left")) {
            if(phase!="signed" || !op.value("may_have_left").isBool())return {};
            x.mayHaveLeft=op.value("may_have_left").toBool();
        }
        if(op.contains("missed_switch")) {
            if(!op.value("missed_switch").isBool())return {};
            x.missedSwitch=op.value("missed_switch").toBool();
        }
        seen.insert(x.operationId);
        const auto obs=op.value("chain_observation");
        if (!obs.isNull()) {
            if (!obs.isObject()) return {};
            const auto observation=obs.toObject();
            const auto height=ReadUna(observation.value("height"));
            const auto outcome=observation.value("outcome").toString();
            if (!height || *height>0xffffffffULL ||
                (outcome!="confirmed" && outcome!="conflicted") ||
                !ValidHash32(observation.value("block_hash")) ||
                !ValidHash32(observation.value("transaction_id"))) return {};
            if (outcome=="confirmed" && (phase!="signed" ||
                observation.value("transaction_id").toString()!=x.txid)) return {};
            x.outcome=outcome;x.height=*height;
            // A conflicting transaction belongs to the observation, not to
            // this payment. Never use it as the operation's own transaction ID.
        }
        r.operations.append(x);
    }
    // Absent on a node without the Dinero pool.
    for (const char* list:{"dinero_transactions","expired"})
        if (o.contains(list) && !o.value(list).isArray()) return {};
    seen.clear();
    for (const auto& value:o.value("dinero_transactions").toArray()) {
        const auto t=value.toObject();
        const auto amount=ReadUna(t.value("amount_una")), fee=ReadUna(t.value("fee_una"));
        const auto height=t.value("height").isNull()?std::optional<quint64>(0):ReadUna(t.value("height"));
        PrivateTransaction x{t.value("txid").toString(),t.value("kind").toString()};
        if (!ValidHash32(t.value("txid")) || seen.contains(x.txid) || !t.contains("height") || !amount || !fee ||
            !height || *height>0xffffffffULL ||
            (x.kind!="update" && x.kind!="payment" && x.kind!="withdrawal")) return {};
        x.amount=*amount;x.fee=*fee;x.height=*height;seen.insert(x.txid);r.transactions.append(x);
    }
    seen.clear();
    for (const auto& value:o.value("expired").toArray()) {
        const auto e=value.toObject();
        const ExpiredOperation x{e.value("operation_id").toString(),e.value("kind").toString(),e.value("txid").toString()};
        if (!ValidBinding(x.operationId) || seen.contains(x.operationId) || (x.kind!="shield" && x.kind!="spend") ||
            (!e.value("txid").isNull() && !ValidHash32(e.value("txid")))) return {};
        seen.insert(x.operationId);r.expired.append(x);
    }
    return r;
}

struct BalanceReply {
    quint64 confirmed=0, reserved=0, unreserved=0;
    bool caughtUp=false;
    quint64 account=0, accountRevision=0, accountSequence=0, sourceSequence=0;
    quint64 height=0;  // the wallet checkpoint this balance was read at
    // Parts of `confirmed` after the switch to the Dinero pool: what one press of the
    // update button moves, what is on its way, and what costs more to move than it is worth.
    quint64 needsUpdate=0, updating=0, tooSmall=0;
};
inline std::optional<BalanceReply> ParseBalance(const QJsonValue& v) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();
    const auto account=ReadUna(o.value("account")), revision=ReadUna(o.value("account_revision")),
        sequence=ReadUna(o.value("account_sequence")), source=ReadUna(o.value("captured_source_sequence")),
        height=ReadUna(o.value("checkpoint_height"));
    const auto confirmed=ReadUna(o.value("confirmed_una")), reserved=ReadUna(o.value("reserved_confirmed_una")),
        unreserved=ReadUna(o.value("unreserved_confirmed_una"));
    if (!account || *account>kMaxAccount || !revision || *revision==0 || !sequence || !source || *sequence>*source ||
        !height || *height>0xffffffffULL || !ValidHash32(o.value("checkpoint_hash")) ||
        !ValidHash32(o.value("account_digest")) || !ValidHash32(o.value("captured_source_digest")) ||
        (*sequence==*source && o.value("account_digest")!=o.value("captured_source_digest")) ||
        !confirmed || !reserved || !unreserved || *reserved>*confirmed ||
        *unreserved!=*confirmed-*reserved || !o.value("account_caught_up_to_captured_source").isBool() ||
        o.value("account_caught_up_to_captured_source").toBool()!=(*sequence==*source)) return {};
    quint64 parts[2]={0,0};
    for (int i=0;i<2;++i) {
        const char* name=i?"updating_una":"needs_update_una";
        if (!o.contains(name)) continue;  // a node without the Dinero pool
        const auto part=ReadUna(o.value(name));
        if (!part || *part>(i?*reserved:*unreserved)) return {};
        parts[i]=*part;
    }
    const auto small=o.contains("too_small_una")?ReadUna(o.value("too_small_una")):std::optional<quint64>(0);
    if (!small || *small>*confirmed) return {};
    return BalanceReply{*confirmed,*reserved,*unreserved,o.value("account_caught_up_to_captured_source").toBool(),
        *account,*revision,*sequence,*source,*height,parts[0],parts[1],*small};
}

// --- After the switch to the Dinero pool -----------------------------------
// The wallet picks its notes and the fee, and names them in a quote. Sending the
// reviewed quote again returns the same signed transaction.
inline const QString kUpdateOffer = QStringLiteral("wallet.orchard.migrationinfo");
inline const QString kUpdate = QStringLiteral("wallet.orchard.migrate");
inline const QString kPaymentOffer = QStringLiteral("wallet.orchard.dineropaymentinfo");
inline const QString kPay = QStringLiteral("wallet.orchard.senddinero");
inline const QString kWithdrawalOffer = QStringLiteral("wallet.orchard.withdrawalinfo");
inline const QString kWithdraw = QStringLiteral("wallet.orchard.withdraw");
struct UpdateOffer {
    QString quote;  // empty: nothing is left to move
    quint64 fee=0, receiving=0;                         // the next transaction
    quint64 count=0, totalFee=0, totalReceiving=0;      // all that are left, with it
};
inline std::optional<UpdateOffer> ParseUpdateOffer(const QJsonValue& v) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();
    const auto count=ReadUna(o.value("updates")), fees=ReadUna(o.value("total_fee_una")), all=ReadUna(o.value("total_receiving_una"));
    if (!o.value("active").isBool() || !count || !fees || !all) return {};
    if (!o.value("active").toBool() || !o.contains("quote")) return UpdateOffer{};
    const auto fee=ReadUna(o.value("fee_una")), receiving=ReadUna(o.value("receiving_una"));
    if (!ValidBinding(o.value("quote").toString()) || !fee || !receiving || !*count || *fee>*fees || *receiving>*all) return {};
    return UpdateOffer{o.value("quote").toString(),*fee,*receiving,*count,*fees,*all};
}
struct PaymentOffer {
    QString quote;  // empty: the free balance does not cover it
    quint64 fee=0, largest=0;
    quint64 waiting=0;  // free again with the next block, for example change
};
// Only an offer for exactly this address and amount.
inline std::optional<PaymentOffer> ParsePaymentOffer(const QJsonValue& v, const QString& address, quint64 amount) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();const auto largest=ReadUna(o.value("largest_payment_una"));
    const auto waiting=o.contains("waiting_una")?ReadUna(o.value("waiting_una")):std::optional<quint64>(0);
    if (!o.value("active").isBool() || !largest || !waiting) return {};
    if (!o.value("active").toBool() || !o.contains("quote")) return PaymentOffer{{},0,*largest,*waiting};
    const auto fee=ReadUna(o.value("fee_una"));
    if (!ValidBinding(o.value("quote").toString()) || !fee || !ReadUna(o.value("change_una")) ||
        o.value("receiver").toString()!=address || ReadUna(o.value("amount_una"))!=amount) return {};
    return PaymentOffer{o.value("quote").toString(),*fee,*largest,*waiting};
}
// The transaction, only when the node says that it is in the mempool or in a block.
inline std::optional<QString> ParseSent(const QJsonValue& v) {
    if (InBandError(v) || !v.isObject()) return {};
    const auto o=v.toObject();
    if (!ValidHash32(o.value("txid")) || !(o.value("admitted").toBool() || o.value("confirmed").toBool())) return {};
    return o.value("txid").toString();
}

}  // namespace OrchardContract
