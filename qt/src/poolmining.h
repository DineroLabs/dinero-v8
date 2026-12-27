// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include <QHostAddress>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

namespace dinero::qt::pool {

// Workers take a socket address, not a URL. Connectivity and server identity
// are checked by the worker at connection time.
inline bool validEndpoint(const QString& endpoint) {
    const auto split = endpoint.lastIndexOf(':');
    if (split <= 0) return false;
    const auto host = endpoint.left(split);
    const auto port = endpoint.mid(split + 1);
    static const QRegularExpression digits(QStringLiteral(R"(\A[0-9]{1,5}\z)"));
    if (!digits.match(port).hasMatch() || port.toInt() < 1 || port.toInt() > 65535) return false;
    if (host.startsWith('[') && host.endsWith(']')) {
        const auto ip = host.mid(1, host.size() - 2);
        static const QRegularExpression literal(QStringLiteral(R"(\A[0-9a-fA-F:.]+\z)"));
        return literal.match(ip).hasMatch() && QHostAddress(ip).protocol() == QAbstractSocket::IPv6Protocol;
    }
    if (host.size() > 253) return false;
    static const QRegularExpression numeric(QStringLiteral(R"(\A[0-9.]+\z)"));
    if (numeric.match(host).hasMatch())
        return host.count('.') == 3 && QHostAddress(host).protocol() == QAbstractSocket::IPv4Protocol;
    static const QRegularExpression label(QStringLiteral(R"(\A[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\z)"));
    for (const auto& part : host.split('.'))
        if (!label.match(part).hasMatch()) return false;
    return true;
}

// V1 also accepts a stratum+tcp URL, including a trailing slash.
inline QString stratumSocket(QString endpoint) {
    const QString scheme = QStringLiteral("stratum+tcp://");
    if (endpoint.startsWith(scheme, Qt::CaseInsensitive)) endpoint.remove(0, scheme.size());
    if (endpoint.endsWith('/')) endpoint.chop(1);
    return endpoint;
}

inline bool validServerKey(const QString& key) {
    static const QRegularExpression hex(QStringLiteral(R"(\A[0-9a-fA-F]{64}\z)"));
    return hex.match(key).hasMatch() && key != QString(64, '0');
}

inline QString backendName(const QString& backend) {
    if (backend == "metal") return QStringLiteral("Metal");
    if (backend == "cuda") return QStringLiteral("CUDA");
    if (backend == "opencl") return QStringLiteral("OpenCL");
    return {};
}

inline QStringList availableBackends(const QJsonObject& report) {
    QStringList result;
    const auto available = report.value("available").toArray();
    for (const auto& value : available) {
        const auto id = value.toString();
        if (!backendName(id).isEmpty() && !result.contains(id)) result << id;
    }
    return result;
}

} // namespace dinero::qt::pool
