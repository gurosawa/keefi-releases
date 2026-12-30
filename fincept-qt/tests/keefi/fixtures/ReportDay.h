#pragma once
#include "keefi/ReportRefresh.h"

namespace keefi::report::fixtures {
inline AssetSnapshot balance(qint64 at, const QString& value, const QString& ledger = "fake-ledger") {
    AssetSnapshot s;
    s.accountScope = ledger;
    s.provider = "binance";
    s.market = "usdm_futures";
    s.environment = "live";
    s.id = QString::number(at);
    s.connectionBinding = "fake-binding";
    s.timeMs = at;
    s.reconciled = s.balanceComplete = true;
    s.evidence = {"합성 마감", "https://example.invalid", ledger, at, at, true};
    AssetComponent cash;
    cash.id = "krw-cash";
    cash.asset = "KRW";
    cash.kind = AssetComponentKind::Cash;
    cash.quantity = value;
    cash.evidence = s.evidence;
    s.components.append(cash);
    return s;
}
inline AssetEvent flow(qint64 at, const QString& amount, const QString& id,
                       AssetEventKind kind = AssetEventKind::ExternalIn) {
    AssetEvent e;
    e.id = e.officialId = id;
    e.accountScope = "fake-ledger";
    e.asset = "KRW";
    e.quantity = amount;
    e.timeMs = at;
    e.kind = kind;
    e.evidence = {"합성 입금", "https://example.invalid", "fake-ledger", at, at, true};
    return e;
}
inline Evidence evidence(QDate date, const QString& closing) {
    const auto from = midnight(date), until = midnight(date.addDays(1));
    Evidence data;
    data.scope = "fake-report";
    data.externalComplete = true;
    data.bindings.insert("fake-ledger", "fake-binding");
    data.snapshots = {balance(from, "10000000"), balance(until, closing)};
    data.transfers = {flow(from, "300000", "deposit-at-start"), flow(until, "9000000", "next-day")};
    return data;
}
} // namespace keefi::report::fixtures
