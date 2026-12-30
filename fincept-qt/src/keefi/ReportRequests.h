#pragma once

#include "keefi/BinanceTiming.h"
#include "keefi/TradingTypes.h"

#include <QDateTime>
#include <QRegularExpression>
#include <QSet>
#include <QUrlQuery>

namespace keefi::report {
inline bool reportOperation(Operation operation) {
    return operation == Operation::FillHistory || operation == Operation::ReportIncome ||
           operation == Operation::FundingHistory;
}
inline bool validWindow(qint64 start, qint64 end) {
    return start > 0 && end >= start && end < 32503680000000LL && end - start < 7LL * 86400000;
}
inline bool okxFamilyAllowed(const QString& family, const QString& region) {
    return (family == "SPOT" && (region == "global" || region == "us" || region == "eea")) ||
           ((family == "SWAP" || family == "FUTURES") && region == "global");
}
// Deliberately narrower than the generic market/order history contract. These
// are the only parameters emitted by the three report readers.
inline bool allowedReportRead(const RequestSpec& request) {
    const auto& url = request.url;
    if (!reportOperation(request.operation) || !request.authenticated || request.method != "GET" ||
        !request.body.isEmpty() || !url.isValid() || url.scheme() != "https" || url.port(443) != 443 ||
        !url.userInfo().isEmpty() || url.hasFragment() || !url.hasQuery() || url.toEncoded().size() > 2048)
        return false;
    const auto path = url.path(QUrl::FullyEncoded);
    const bool binance = url.host() == "fapi.binance.com";
    const auto region = url.host() == "openapi.okx.com" ? QString("global")
                        : url.host() == "us.okx.com"    ? QString("us")
                        : url.host() == "eea.okx.com"   ? QString("eea")
                                                        : QString{};
    if (!binance && region.isEmpty())
        return false;

    QMap<QByteArray, QByteArray> headers;
    for (auto i = request.headers.cbegin(); i != request.headers.cend(); ++i) {
        const auto name = i.key().toLower();
        if (headers.contains(name) || i.value().isEmpty() || i.value().size() > 512)
            return false;
        for (const auto c : i.value())
            if (uchar(c) < 32 || uchar(c) == 127)
                return false;
        headers.insert(name, i.value());
    }
    QMap<QString, QString> params;
    QByteArray canonical;
    for (const auto& [name, value] : QUrlQuery(url).queryItems(QUrl::FullyDecoded)) {
        if (value.isEmpty() || value.size() > 160 || params.contains(name))
            return false;
        params.insert(name, value);
        if (!canonical.isEmpty())
            canonical += '&';
        canonical += QUrl::toPercentEncoding(name) + '=' + QUrl::toPercentEncoding(value);
    }
    if (canonical != url.query(QUrl::FullyEncoded).toLatin1())
        return false;
    const auto digits = [](const QString& s, int max) {
        if (s.isEmpty() || s.size() > max)
            return false;
        for (const auto c : s)
            if (c < '0' || c > '9')
                return false;
        return true;
    };
    const auto window = [&](const QString& first, const QString& last) {
        const auto a = params.value(first), b = params.value(last);
        return digits(a, 14) && digits(b, 14) && validWindow(a.toLongLong(), b.toLongLong());
    };
    if (binance) {
        if (headers.size() != 1 || !headers.contains("x-mbx-apikey") || !window("startTime", "endTime") ||
            params.value("limit") != "1000" || params.value("recvWindow") != QString::number(BinanceRecvWindowMs) ||
            !digits(params.value("timestamp"), 14) || params.value("timestamp").toLongLong() <= 0)
            return false;
        static const QRegularExpression signedHash(QStringLiteral("\\A[0-9a-f]{64}\\z"));
        if (!signedHash.match(params.value("signature")).hasMatch())
            return false;
        if (request.operation == Operation::ReportIncome)
            return path == "/fapi/v1/income" && params.size() == 6;
        return request.operation == Operation::FillHistory && path == "/fapi/v1/userTrades" && params.size() == 7 &&
               binanceUsdmSymbolValid(params.value("symbol"));
    }
    if (headers.size() != 6 || headers.value("accept") != "application/json" ||
        headers.value("content-type") != "application/json" || !headers.contains("ok-access-key") ||
        !headers.contains("ok-access-passphrase") || !headers.contains("ok-access-sign") ||
        !headers.contains("ok-access-timestamp"))
        return false;
    const auto stamp = QString::fromLatin1(headers.value("ok-access-timestamp"));
    if (!stamp.endsWith('Z') || !QDateTime::fromString(stamp, Qt::ISODateWithMs).isValid())
        return false;
    static const QRegularExpression encodedHash(QStringLiteral("\\A[A-Za-z0-9+/]{43}=\\z"));
    if (!encodedHash.match(QString::fromLatin1(headers.value("ok-access-sign"))).hasMatch())
        return false;
    if (!window("begin", "end") || params.value("limit") != "100" ||
        !okxFamilyAllowed(params.value("instType"), region))
        return false;
    if (params.contains("after") && !digits(params.value("after"), 128))
        return false;
    const int base = params.contains("after") ? 5 : 4;
    if (request.operation == Operation::FundingHistory) {
        const auto subtype = params.value("subType");
        return path == "/api/v5/account/bills-archive" && params.size() == base + 1 &&
               params.value("instType") != "SPOT" && (subtype == "173" || subtype == "174");
    }
    return request.operation == Operation::FillHistory && path == "/api/v5/trade/fills-history" &&
           params.size() == base;
}
} // namespace keefi::report
