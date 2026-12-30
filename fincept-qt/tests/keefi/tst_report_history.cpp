#include "fixtures/ReportDay.h"
#include "keefi/AccountBinding.h"
#include "keefi/AssetsLedger.h"
#include "keefi/EarnTracking.h"
#include "keefi/FundFlowTracking.h"
#include "keefi/JournalImport.h"
#include "keefi/PortfolioController.h"
#include "keefi/ReportAnalytics.h"
#include "keefi/ReportProjection.h"
#include "keefi/ReportRefresh.h"
#include "keefi/ReportRequests.h"
#include "keefi/Vault.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrlQuery>

#include <array>
#include <memory>

using namespace keefi;
using namespace keefi::report;
namespace {
const QDate base(2026, 12, 26);
const auto password = QStringLiteral("Fake Report Calendar! 2026");
const auto start = midnight(base);
constexpr qint64 hourMs = 3600000, minuteMs = 60000, dayMs = 86400000;
Account sample(const QString& provider = "binance") {
    Account a;
    a.registration.provider = provider;
    a.registration.alias = "FAKE_REPORT";
    a.registration.market = provider == "binance" ? "usdm_futures" : "okx_futures";
    a.registration.currency = "USDT";
    a.registration.environment = "live";
    a.ledgerScope = "fake-ledger";
    a.scope = "fake-report";
    a.binding = "fake-binding";
    if (provider == "okx") {
        a.registration.region = "global";
        a.markets = {"SWAP", "FUTURES"};
    }
    return a;
}
using keefi::report::fixtures::balance;
using keefi::report::fixtures::evidence;
using keefi::report::fixtures::flow;

// The transfers of an account, read from the start of the first day until then.
FlowAccountState transfersOf(const QString& scope, const QString& provider, const QString& market, qint64 until) {
    FlowAccountState state;
    state.accountScope = scope;
    state.connectionId = "fake-connection";
    state.binding = "fake-binding";
    state.provider = provider;
    state.market = market;
    state.upbitConfirmedAtMs = provider == "upbit" ? start : 0;
    for (const auto source : FundFlowTracking::sources(state)) {
        const auto types =
            source == FlowSource::BinanceTransfers ? FundFlowTracking::transferTypes(state) : QStringList{QString{}};
        for (const auto& type : types)
            state.windows.append({source, type, start, until, until});
    }
    return state;
}
// What went into and out of Earn, which tells the rest of a Binance spot wallet.
EarnAccountState conversionsOf(const QString& scope, qint64 until) {
    EarnAccountState state;
    state.accountScope = scope;
    state.binding = "fake-binding";
    for (const auto source : {EarnSource::FlexibleSubscriptions, EarnSource::LockedSubscriptions,
                              EarnSource::FlexibleRedemptions, EarnSource::LockedRedemptions})
        state.windows.append({source, start, until, until});
    return state;
}
FlowObservation transfer(FlowSource source, qint64 created, qint64 done, bool final = true, const QString& amount = "1",
                         const QString& asset = "BTC") {
    FlowObservation item;
    item.key = QStringLiteral("fake-transfer/%1").arg(created);
    item.record.source = source;
    item.record.asset = asset;
    item.record.amount = amount;
    item.record.fee = "0";
    item.record.createdMs = created;
    item.record.doneMs = done;
    item.record.receivedAtMs = start + 2 * dayMs;
    item.record.final = item.record.success = final;
    return item;
}
// A statement that names only the net deposit of a day.
Day depositOf(QDate date, const QString& scope, const QString& amount) {
    Day day;
    day.date = date;
    day.scope = day.flowScope = scope;
    day.currency = day.flowCurrency = "KRW";
    day.flowStart = midnight(date);
    day.flowEnd = midnight(date.addDays(1));
    day.netDeposit = amount;
    day.flowsComplete = true;
    return day;
}
Trade traded(int opened, int closed, const QString& net) {
    Trade t;
    t.id = newId();
    t.scope = "fake-report";
    t.provider = "fake";
    t.side = "BUY";
    t.symbol = "AAA";
    t.opened = start + minuteMs * opened;
    t.closed = start + minuteMs * closed;
    t.pnl = net;
    t.currency = "KRW";
    t.cost = "0";
    return t;
}
Event fill(QString id, int time, QString side, QString qty, QString price, QString realized = "0") {
    Event e;
    e.kind = Event::Kind::Fill;
    e.provider = "binance";
    e.market = "usdm_futures";
    e.scope = "fake-report";
    e.symbol = "BTCUSDT";
    e.sourceId = id;
    e.id = "event/" + id;
    e.side = side;
    e.positionSide = "BOTH";
    e.time = e.recorded = start + time * minuteMs;
    e.price = price;
    e.quantity = qty;
    e.amount = realized;
    e.cost = "1";
    e.currency = e.costCurrency = "USDT";
    return e;
}
// Read from Binance: every fill comes with the income rows that confirm it.
Event exact(Event e) {
    e.sourceType = "TRADE";
    return e;
}
// Read from OKX, which counts in contracts of a size it does not tell.
Event swap(Event e, const QString& fee = "0") {
    e.provider = "okx";
    e.market = "SWAP";
    e.symbol = "BTC-USDT-SWAP";
    e.positionSide = "NET";
    e.sourceType = "1";
    e.cost = fee;
    return e;
}
Event paying(Event e, const QString& fee) {
    e.cost = fee;
    return e;
}
// From a file whose results are what was left after the fee of the row.
Event afterFee(Event e, const QString& fee) {
    e.cost = fee;
    e.sourceType = NetOfFee;
    return e;
}
Journal book(const QList<Event>& fills) {
    Journal journal;
    for (const auto& e : fills) {
        journal.events[e.id] = e;
        for (const auto kind : {Event::Kind::Commission, Event::Kind::Realized}) {
            const bool cost = kind == Event::Kind::Commission;
            if (e.sourceType != "TRADE" || (!cost && e.amount == "0"))
                continue;
            auto row = e;
            row.kind = kind;
            row.sourceType = cost ? "COMMISSION" : "REALIZED_PNL";
            row.tradeRef = e.sourceId;
            row.sourceId = (cost ? "8" : "9") + e.sourceId;
            row.id = "event/" + row.sourceId;
            row.amount = cost ? negate(e.cost) : e.amount;
            row.quantity.clear();
            row.price.clear();
            row.side.clear();
            row.cost.clear();
            journal.events[row.id] = row;
        }
    }
    return journal;
}
Statistics firstDay(const Journal& journal, const QString& currency = "USDT") {
    const auto result = statistics(projectTrades(journal), journal, "fake-report", currency, start, start + dayMs);
    for (auto it = result.exclusions.cbegin(); it != result.exclusions.cend(); ++it)
        if (!knownExclusion(it.key()))
            QTest::qFail(qPrintable("unlisted reason: " + it.key()), __FILE__, __LINE__);
    return result;
}
const auto earlier = QStringLiteral("조회 이전에 연 포지션 포함");
const auto unopened = QStringLiteral("진입 체결·취득원가 미확인");
HttpResult body(const QJsonArray& rows, bool okx = false) {
    HttpResult http;
    http.status = 200;
    const auto doc = okx ? QJsonDocument(QJsonObject{{"code", "0"}, {"data", rows}}) : QJsonDocument(rows);
    http.body = doc.toJson(QJsonDocument::Compact);
    return http;
}
QJsonObject binanceTrade(qint64 at, const QString& id, const QString& side = "BUY") {
    return {{"id", id},
            {"orderId", "789"},
            {"symbol", "BTCUSDT"},
            {"side", side},
            {"positionSide", "BOTH"},
            {"price", "100.012300"},
            {"qty", "2"},
            {"realizedPnl", "0.0000"},
            {"commission", "1.00"},
            {"commissionAsset", "USDT"},
            {"marginAsset", "USDT"},
            {"time", at}};
}
QJsonObject income(qint64 at, const QString& type, const QString& amount) {
    return {{"incomeType", type},
            {"income", amount},
            {"asset", "USDT"},
            {"time", at},
            {"symbol", "BTCUSDT"},
            {"tradeId", "101"},
            {"tranId", "9988123456789012345"}};
}
QJsonObject okxTrade(int id) {
    return {{"instType", "SWAP"},
            {"instId", "BTC-USDT-SWAP"},
            {"side", "sell"},
            {"posSide", "long"},
            {"ordId", "9876543210"},
            {"billId", QString::number(id)},
            {"tradeId", QString::number(id + 1)},
            {"subType", "5"},
            {"fillPx", "102.10"},
            {"fillSz", "2"},
            {"fillTime", QString::number(start + 17)},
            {"ts", QString::number(start + 28)},
            {"fillPnl", "4.20"},
            {"fee", "-0.05"},
            {"feeCcy", "USDT"}};
}
class FakeHistory final : public TradingTransport {
  public:
    qint64 now = start + dayMs + 15 * minuteMs;
    QList<Operation> sent;
    QStringList queried;
    bool hold = false, limited = false, unauthorized = false, noTrades = false;
    quint64 last = 0;
    int aborted = 0;
    void abort() override { ++aborted; }
    void send(quint64 token, const RequestSpec& request) override {
        QVERIFY(NetworkTradingTransport::allowed(request));
        QVERIFY(!isMutation(request.operation));
        sent.append(request.operation);
        last = token;
        if (hold)
            return;
        HttpResult response;
        response.status = 200;
        if (request.operation == Operation::Time) {
            response.body = QJsonDocument(QJsonObject{{"serverTime", now}}).toJson();
        } else if (limited) {
            response.status = 429;
            response.headers.insert("retry-after", "180");
        } else if (unauthorized) {
            response.status = 403;
            response.body = "FAKE_PRIVATE_PROVIDER_TEXT";
        } else {
            const auto query = QUrlQuery(request.url);
            if (request.operation == Operation::FillHistory)
                queried.append(query.queryItemValue("symbol"));
            const auto at = query.queryItemValue("startTime").toLongLong();
            if (noTrades)
                response = body({});
            else if (request.operation == Operation::ReportIncome)
                response = body({income(at, "COMMISSION", "-1.00")});
            else {
                QCOMPARE(request.operation, Operation::FillHistory);
                QCOMPARE(query.queryItemValue("symbol"), QString("BTCUSDT"));
                response = body({binanceTrade(at, "101")});
            }
        }
        QTimer::singleShot(0, this, [this, token, response] { emit finished(token, response); });
    }
};
QJsonObject posting(qint64 at, const QString& type, const QString& amount, const QString& trade, int serial,
                    const QString& symbol = "BTCUSDT") {
    auto row = income(at, type, amount);
    row["tradeId"] = trade;
    row["tranId"] = QString::number(700000 + serial);
    row["symbol"] = symbol;
    return row;
}
// Answers like the exchange: every row whose own time falls inside the request.
class FakeLedger final : public TradingTransport {
  public:
    struct Call {
        Operation operation = Operation::Time;
        QString symbol;
        qint64 from = 0, to = 0;
    };
    qint64 now = start + dayMs + 15 * minuteMs;
    QList<QJsonObject> trades, postings;
    QSet<qint64> broken; // Requests starting at these times fail.
    QList<Call> calls;
    void abort() override {}
    void send(quint64 token, const RequestSpec& request) override {
        QVERIFY(NetworkTradingTransport::allowed(request));
        QVERIFY(!isMutation(request.operation));
        HttpResult response;
        response.status = 200;
        if (request.operation == Operation::Time) {
            response.body = QJsonDocument(QJsonObject{{"serverTime", now}}).toJson();
        } else {
            const QUrlQuery query(request.url);
            const Call call{request.operation, query.queryItemValue("symbol"),
                            query.queryItemValue("startTime").toLongLong(),
                            query.queryItemValue("endTime").toLongLong()};
            calls.append(call);
            QJsonArray rows;
            for (const auto& row : call.operation == Operation::ReportIncome ? postings : trades) {
                const auto at = row.value("time").toInteger();
                if (at >= call.from && at <= call.to && (call.symbol.isEmpty() || row["symbol"] == call.symbol))
                    rows.append(row);
            }
            response = body(rows);
            if (broken.contains(call.from))
                response.status = 500;
        }
        QTimer::singleShot(0, this, [this, token, response] { emit finished(token, response); });
    }
};
Account registered(Vault& vault) {
    auto a = sample();
    if (!vault.create(password))
        return {};
    if (!vault.addAccount(a.registration, {{"api_key", "FakeHistoryKey123"}, {"secret", "FakeHistorySecret123"}},
                          StorageMode::EncryptedVault))
        return {};
    a.registration = vault.accounts().first();
    vault.withCredentials(a.registration.id, [&](const CredentialSet& values) {
        a.binding = assetsCredentialBinding(a.registration, values);
    });
    return a;
}
QJsonObject okxFillRow(const QString& instType, const QString& instId, int billId, qint64 fillTime, qint64 ts,
                       const QString& side = "sell", const QString& posSide = "long", const QString& fillPnl = "4.20",
                       const QString& fee = "-0.05", const QString& feeCcy = "USDT") {
    return {{"instType", instType},
            {"instId", instId},
            {"side", side},
            {"posSide", posSide},
            {"ordId", "9876543210"},
            {"billId", QString::number(billId)},
            {"tradeId", QString::number(billId + 10000)},
            {"subType", instType == "SPOT" ? "1" : "5"},
            {"fillPx", "102.10"},
            {"fillSz", "2"},
            {"fillTime", QString::number(fillTime)},
            {"ts", QString::number(ts)},
            {"fillPnl", fillPnl},
            {"fee", fee},
            {"feeCcy", feeCcy}};
}
QJsonObject okxFundingRow(int billId, qint64 ts, const QString& subType, const QString& pnl) {
    return {{"instType", "SWAP"}, {"instId", "BTC-USDT-SWAP"}, {"billId", QString::number(billId)},
            {"ccy", "USDT"},      {"ts", QString::number(ts)}, {"pnl", pnl},
            {"balChg", pnl},      {"subType", subType}};
}
struct OkxCall {
    Operation operation = Operation::Time;
    QString host, path, instType, subType, after, begin, end, limit;
    bool authenticated = false;
};
class FakeOkxHistory final : public TradingTransport {
  public:
    qint64 now = start + dayMs + 12 * hourMs + 5 * minuteMs;
    QList<OkxCall> calls;
    quint64 last = 0;
    int aborted = 0;
    std::function<std::optional<HttpResult>(const OkxCall&, const RequestSpec&, quint64)> responder;
    void abort() override { ++aborted; }
    void send(quint64 token, const RequestSpec& request) override {
        QVERIFY(NetworkTradingTransport::allowed(request));
        QVERIFY(!isMutation(request.operation));
        QCOMPARE(request.method, QByteArray("GET"));
        QVERIFY(request.body.isEmpty());
        QCOMPARE(request.url.scheme(), QString("https"));
        QCOMPARE(request.url.port(443), 443);
        const QUrlQuery query(request.url);
        OkxCall call;
        call.operation = request.operation;
        call.host = request.url.host();
        call.path = request.url.path(QUrl::FullyEncoded);
        call.instType = query.queryItemValue("instType");
        call.subType = query.queryItemValue("subType");
        call.after = query.queryItemValue("after");
        call.begin = query.queryItemValue("begin");
        call.end = query.queryItemValue("end");
        call.limit = query.queryItemValue("limit");
        call.authenticated = request.authenticated;
        if (request.operation == Operation::Time) {
            QVERIFY(!request.authenticated);
            QCOMPARE(call.path, QString("/api/v5/public/time"));
            QVERIFY(!request.url.hasQuery());
            for (auto it = request.headers.cbegin(); it != request.headers.cend(); ++it)
                QVERIFY(!it.key().toLower().startsWith("ok-access-"));
        } else {
            QVERIFY(request.authenticated);
            QVERIFY(allowedReportRead(request));
            QVERIFY(request.operation == Operation::FillHistory || request.operation == Operation::FundingHistory);
            QCOMPARE(call.path, request.operation == Operation::FundingHistory
                                    ? QString("/api/v5/account/bills-archive")
                                    : QString("/api/v5/trade/fills-history"));
            QCOMPARE(call.limit, QString("100"));
            QCOMPARE(request.headers.value("OK-ACCESS-KEY"), QByteArray("FakeOkxKey123"));
            QCOMPARE(request.headers.value("OK-ACCESS-PASSPHRASE"), QByteArray("FakeOkxPass123"));
            QVERIFY(!request.headers.value("OK-ACCESS-SIGN").isEmpty());
            QVERIFY(!request.headers.value("OK-ACCESS-TIMESTAMP").isEmpty());
        }
        calls.append(call);
        last = token;
        std::optional<HttpResult> reply;
        if (responder)
            reply = responder(call, request, token);
        else if (request.operation == Operation::Time)
            reply = body({QJsonObject{{"ts", QString::number(now)}}}, true);
        else
            reply = body({}, true);
        if (!reply.has_value())
            return;
        QTimer::singleShot(0, this, [this, token, response = *reply] { emit finished(token, response); });
    }
};
Account registerOkxAccount(Vault& vault, const QString& region, const QString& market, const QStringList& markets) {
    auto a = sample("okx");
    a.registration.alias = QString("FAKE_OKX_%1_%2").arg(region, market);
    a.registration.region = region;
    a.registration.market = market;
    a.ledgerScope = QString("fake-okx-ledger-%1-%2").arg(region, market);
    a.scope = QString("fake-okx-scope-%1-%2").arg(region, market);
    a.markets = markets;
    if (!vault.addAccount(
            a.registration,
            {{"api_key", "FakeOkxKey123"}, {"secret", "FakeOkxSecret123"}, {"passphrase", "FakeOkxPass123"}},
            StorageMode::EncryptedVault))
        return {};
    a.registration = vault.accounts().last();
    vault.withCredentials(a.registration.id, [&](const CredentialSet& values) {
        a.binding = assetsCredentialBinding(a.registration, values);
    });
    return a;
}

struct OkxSession {
    QTemporaryDir dir;
    Vault vault{dir.filePath("profile/okx-history")};
    Account globalFutures, globalSpot, usSpot, eeaSpot, usFutures, eeaFutures;

    bool open() {
        if (!dir.isValid() || !vault.create(password))
            return false;
        globalFutures = registerOkxAccount(vault, "global", "okx_futures", {"SWAP", "FUTURES"});
        globalSpot = registerOkxAccount(vault, "global", "spot", {"SPOT"});
        usSpot = registerOkxAccount(vault, "us", "spot", {"SPOT"});
        eeaSpot = registerOkxAccount(vault, "eea", "spot", {"SPOT"});
        usFutures = registerOkxAccount(vault, "us", "okx_futures", {"SWAP", "FUTURES"});
        eeaFutures = registerOkxAccount(vault, "eea", "okx_futures", {"SWAP", "FUTURES"});

        for (const auto& account : {globalFutures, globalSpot, usSpot, eeaSpot, usFutures, eeaFutures})
            if (account.registration.id.isEmpty() || account.binding.isEmpty())
                return false;
        return true;
    }
};

const qint64 okxDayEnd = start + dayMs;
const qint64 okxNoon = okxDayEnd + 12 * hourMs;
HttpResult okxTimeReply(qint64 nowMs) {
    return body({QJsonObject{{"ts", QString::number(nowMs)}}}, true);
}
} // namespace
class ReportHistoryTest : public QObject {
    Q_OBJECT
  private slots:
    void dailyEvidenceCannotBorrowAnotherTimestampOrScope() {
        auto data = evidence(base, "10350000");
        const auto provisional = ledgerDay({base, false}, data, start + dayMs);
        QCOMPARE(summarize(provisional).profit, "50000");
        QCOMPARE(summarize(provisional).state, DailySummary::State::Provisional);
        auto corrected = ledgerDay({base, true}, evidence(base, "10348000"), start + dayMs + 12 * hourMs);
        QCOMPARE(summarize(corrected).profit, "48000");
        QCOMPARE(summarize(corrected).state, DailySummary::State::Corrected);
        for (int scenario = 0; scenario < 8; ++scenario) {
            auto broken = data;
            if (scenario == 0)
                broken.snapshots[1].timeMs += 1;
            if (scenario == 1)
                broken.snapshots[1].evidence.sourceTimeMs -= 1;
            if (scenario == 2)
                broken.snapshots[1].connectionBinding = "other-revision";
            if (scenario == 3)
                broken.snapshots[1].components[0].asset = "USDT";
            if (scenario == 4)
                broken.snapshots[1].components[0].asset = "USDC";
            if (scenario == 5)
                broken.externalComplete = false;
            if (scenario == 6)
                broken.snapshots[1].components[0].evidence.receivedAtMs -= 1;
            if (scenario == 7)
                broken.snapshots[0].components[0].evidence.sourceTimeMs -= 1;
            const auto result = summarize(ledgerDay({base, true}, broken, start + dayMs + 12 * hourMs));
            QVERIFY2(result.profit.isEmpty(), qPrintable(QString::number(scenario)));
            QCOMPARE(result.state, DailySummary::State::Insufficient);
        }
        const auto binance = sample().registration;
        QCOMPARE(summarize(ledgerDay({base, true}, data, start + 2 * dayMs, &binance)).profit, "50000");
        auto unified = data;
        auto spot = sample("okx").registration;
        spot.market = "spot";
        for (auto& snapshot : unified.snapshots) {
            snapshot.provider = "okx";
            snapshot.market = "okx_unified";
        }
        const auto restricted = ledgerDay({base, true}, unified, start + 2 * dayMs, &spot);
        QVERIFY(!restricted.opening.complete && !restricted.closing.complete);
        QVERIFY(summarize(restricted).profit.isEmpty());
        QCOMPARE(summarize(ledgerDay({base, true}, unified, start + 2 * dayMs)).profit, "50000");
        auto out = flow(start + 10, "1234", "left", AssetEventKind::TransferOut);
        auto in = flow(start + 11, "1234", "right", AssetEventKind::TransferIn);
        out.transferReference = in.transferReference = "synthetic-transfer";
        out.peerAccountScope = in.accountScope = "other";
        in.peerAccountScope = out.accountScope;
        in.evidence.scope = "other";
        data.bindings["other"] = "fake-binding";
        data.snapshots.append(balance(start, "100", "other"));
        data.snapshots.append(balance(start + dayMs, "100", "other"));
        data.transfers.append(out);
        QVERIFY(summarize(ledgerDay({base, true}, data, start + dayMs)).profit.isEmpty());
        data.transfers.append(in);
        const auto complete = summarize(ledgerDay({base, true}, data, start + dayMs));
        QCOMPARE(complete.deposit, "300000");
        QCOMPARE(complete.profit, "50000");
        data.transfers.append(in);
        QVERIFY(summarize(ledgerDay({base, true}, data, start + dayMs)).profit.isEmpty());
    }
    void equalBalancesAroundMidnightEstablishTheClose() {
        const auto end = start + dayMs, later = end + 3 * minuteMs;
        const Run run{base, false};
        // Nothing was read at 00:00 itself: 8 s before it and 2 s after it.
        const auto around = [&](const QString& before, const QString& after, qint64 reply = 2000) {
            auto data = evidence(base, "0");
            data.snapshots = {balance(start, "10000000"), balance(end - 8000, before), balance(end + reply, after)};
            data.requestedAfter.insert(data.snapshots.last().id);
            return data;
        };
        bool awaiting = false;
        const auto equal = ledgerDay(run, around("10350000", "10350000"), later, nullptr, &awaiting);
        QVERIFY(!awaiting);
        QCOMPARE(summarize(equal).profit, "50000");
        QCOMPARE(equal.closing.time, end);
        QCOMPARE(equal.closing.before, end - 8000);
        QCOMPARE(equal.closing.after, end + 2000);
        QVERIFY(!equal.opening.before && !equal.opening.after); // Read at the moment itself.
        // Interest and rounding between two reads are not a change of holdings.
        QCOMPARE(summarize(ledgerDay(run, around("10350000", "10350090"), later)).closing, "10350000");
        const auto moved = ledgerDay(run, around("10350000", "10349000"), later, nullptr, &awaiting);
        QVERIFY(!awaiting && !moved.closing.complete);
        QVERIFY(summarize(moved).profit.isEmpty());
        QVERIFY(summarize(moved).reason.startsWith(QStringLiteral("0시 앞뒤의 잔고가 달라")));

        // A reply may answer a question asked before midnight, however late it comes.
        for (const auto reply : {2000, 60000}) {
            auto unknown = around("10350000", "10350000", reply);
            unknown.requestedAfter.clear();
            awaiting = false;
            QVERIFY(!ledgerDay(run, unknown, later, nullptr, &awaiting).closing.complete);
            QVERIFY(awaiting);
        }

        // One side alone, a stale read or another key never closes the day.
        for (int scenario = 0; scenario < 5; ++scenario) {
            auto data = around("10350000", "10350000");
            auto& before = data.snapshots[1];
            auto& after = data.snapshots[2];
            bool expectLater = false;
            if (scenario == 0) {
                data.snapshots.removeLast();
                expectLater = true;
            } else if (scenario == 1) {
                data.snapshots.removeAt(1);
            } else if (scenario == 2) {
                before = balance(end - DisplayFreshnessMs - 1, "10350000");
            } else if (scenario == 3) {
                after.connectionBinding = "other-key";
                expectLater = true;
            } else {
                after.balanceComplete = false;
                expectLater = true;
            }
            awaiting = false;
            const auto day = ledgerDay(run, data, later, nullptr, &awaiting);
            QVERIFY2(!day.closing.complete, qPrintable(QString::number(scenario)));
            QCOMPARE(awaiting, expectLater);
            QCOMPARE(day.closing.time, end);
        }

        // Every account of a combined view needs its own pair.
        auto both = around("10350000", "10350000");
        both.bindings["other"] = "fake-binding";
        for (const auto& [at, amount] :
             QList<std::pair<qint64, QString>>{{start, "100"}, {end - 12000, "100"}, {end + 1500, "100"}}) {
            both.snapshots.append(balance(at, amount, "other"));
            both.snapshots.last().id.prepend("other-");
        }
        both.requestedAfter.insert(both.snapshots.last().id);
        const auto joint = ledgerDay(run, both, later);
        QCOMPARE(joint.closing.value, "10350100");
        QCOMPARE(joint.closing.before, end - 12000);
        QCOMPARE(joint.closing.after, end + 2000);
        both.snapshots.last().components[0].quantity = "90";
        QVERIFY(!ledgerDay(run, both, later).closing.complete);

        Journal book, restored;
        QString error;
        QVERIFY(mergeHistory(book, sample(), run, {}, equal, true, {}, &error));
        QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
        QVERIFY(restored == book);
        // The day before ended at the moment this one began.
        const Run next{base.addDays(1), false};
        const auto opening = [&] { return book.days.value(reviewKey(next.date, "fake-report")).opening; };
        auto unread = around("10350000", "10350000");
        unread.snapshots.clear();
        QVERIFY(mergeHistory(book, sample(), next, {}, ledgerDay(next, unread, later + dayMs), true, {}, &error));
        QVERIFY(opening() == equal.closing);
        // Another read of that midnight which contradicts it counts for both days.
        QVERIFY(
            mergeHistory(book, sample(), next, {}, ledgerDay(next, around("1", "2"), later + dayMs), true, {}, &error));
        QVERIFY(!opening().complete && opening().reason.startsWith(QStringLiteral("0시 앞뒤의 잔고가 달라")));
        QVERIFY(book.days.value(reviewKey(base, "fake-report")).closing == opening());
        QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
        QVERIFY(restored == book);
        book.days[reviewKey(base, "fake-report")] = moved;
        QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
        QCOMPARE(restored.days.value(reviewKey(base, "fake-report")).closing.reason, moved.closing.reason);
    }
    void movingPricesDoNotHideOrInventAFuturesClose() {
        const auto end = start + dayMs;
        const auto wallet = [](qint64 at, const QString& equity, const QString& unrealized) {
            auto row = balance(at, equity);
            auto& part = row.components[0];
            part.id = "usdm_futures:USDT";
            part.asset = part.reportedValueCurrency = "USDT";
            part.kind = AssetComponentKind::Equity;
            part.providerUnrealizedPnl = unrealized;
            return row;
        };
        auto data = evidence(base, "0");
        data.transfers.clear();
        data.snapshots = {wallet(start, "1000", "0"), wallet(end - 6000, "1010", "10"),
                          wallet(end + 2500, "1015", "15")};
        data.requestedAfter = {data.snapshots.last().id};
        for (const auto at : {start, end - 1000, end + 3000})
            data.quotes.append({"USDT",
                                "KRW",
                                at > end ? "1500" : "1400",
                                {"합성 시세", "https://example.invalid", "public:upbit:KRW-USDT", at, at, true}});
        // The wallet is the same, only the open position moved with the price.
        const auto day = ledgerDay({base, false}, data, end + minuteMs);
        QCOMPARE(day.closing.value, "1414000"); // Valued with the last price before midnight.
        QCOMPARE(summarize(day).profit, "14000");
        data.snapshots.last().components[0].quantity = "1014"; // A fee or loss of 1 USDT.
        QVERIFY(!ledgerDay({base, false}, data, end + minuteMs).closing.complete);

        // The profit of an open position belongs to the moment it was read.
        const auto closing = [&](qint64 age, const QString& equity, const QString& unrealized, const QString& later,
                                 const QString& laterUnrealized, const QString& position = {}) {
            auto now = data;
            now.snapshots = {wallet(end - age, equity, unrealized), wallet(end + 2500, later, laterUnrealized)};
            for (auto& row : now.snapshots) {
                if (position.isEmpty())
                    continue;
                AssetComponent open;
                open.id = "position:BTCUSDT:BOTH";
                open.asset = "BTCUSDT";
                open.quantity = position;
                open.kind = AssetComponentKind::PositionNotional;
                open.evidence = row.evidence;
                row.components.append(open);
            }
            return ledgerDay({base, false}, now, end + minuteMs).closing;
        };
        const auto stale = QStringLiteral("0시 직전 30초 안에"), jumped = QStringLiteral("0시 앞뒤로 선물 평가액이 1%");
        QVERIFY(closing(30000, "1010", "10", "1010", "10").complete);
        QVERIFY(closing(30001, "1010", "10", "1010", "10").reason.startsWith(stale));
        QVERIFY(closing(30001, "1010", "0", "1010", "0", "2").reason.startsWith(stale));
        QVERIFY(closing(90000, "1010", "0", "1010", "0").complete); // Nothing is open.
        QVERIFY(closing(6000, "1000", "0", "1010", "10", "2").complete);
        QVERIFY(closing(6000, "1000", "0", "1011", "11", "2").reason.startsWith(jumped));
        QVERIFY(closing(6000, "105000", "5000", "92000", "-8000", "10").reason.startsWith(jumped));
        QVERIFY(closing(6000, "-1000", "-2000", "-1005", "-2005", "10").complete);
        QVERIFY(closing(6000, "10", "-2000", "-10", "-2020", "10").reason.startsWith(jumped));

        // The profit of a USDC contract is small beside the USDT that backs it.
        data.quotes.append(
            {"USDC",
             "KRW",
             "1400",
             {"합성 시세", "https://example.invalid", "public:upbit:KRW-USDC", end - 1000, end - 1000, true}});
        const auto backed = [&](const QString& profit, const QString& later) {
            auto now = data;
            now.snapshots = {wallet(end - 6000, "10000", "0"), wallet(end + 2500, "10000", "0")};
            for (auto& row : now.snapshots) {
                auto part = row.components[0];
                part.id = "usdm_futures:USDC";
                part.asset = part.reportedValueCurrency = "USDC";
                part.quantity = part.providerUnrealizedPnl = row.timeMs < end ? profit : later;
                row.components.append(part);
            }
            return ledgerDay({base, false}, now, end + minuteMs).closing;
        };
        QCOMPARE(backed("5", "6").value, "14007000");
        QVERIFY(backed("-5", "90").complete);
        QVERIFY(backed("5", "150").reason.startsWith(jumped));

        // With a coin as collateral the dollars are listed only once the position moved.
        data.quotes.append(
            {"BTC",
             "KRW",
             "100000000",
             {"합성 시세", "https://example.invalid", "public:upbit:KRW-BTC", end - 1000, end - 1000, true}});
        const auto covered = [&](const QString& earned, qint64 age = 6000) {
            auto now = data;
            now.snapshots = {wallet(end - age, "1", "0"), wallet(end + 2500, "1", "0")};
            for (auto& row : now.snapshots) {
                auto& coin = row.components[0];
                coin.id = "usdm_futures:BTC";
                coin.asset = coin.reportedValueCurrency = "BTC";
            }
            auto part = wallet(end + 2500, earned, earned).components[0];
            now.snapshots.last().components.append(part);
            return ledgerDay({base, false}, now, end + minuteMs).closing;
        };
        QCOMPARE(covered("0", 90000).value, "100000000"); // Nothing is open on either side.
        QVERIFY(covered("500").reason.startsWith(jumped));
        QVERIFY(covered("-500").reason.startsWith(jumped));
        QVERIFY(covered("500", 90000).reason.startsWith(stale));
    }
    void aValueFromTheBrokerHasToStandStillOverMidnight() {
        const auto end = start + dayMs;
        const auto closing = [&](const QString& before, const QString& after) {
            auto data = evidence(base, "0");
            data.snapshots = {balance(end - 8000, "100"), balance(end + 2000, "100")};
            data.requestedAfter = {data.snapshots.last().id};
            for (auto& row : data.snapshots) {
                AssetComponent stock;
                stock.id = "005930";
                stock.asset = "005930";
                stock.quantity = "10";
                stock.reportedValue = row.timeMs < end ? before : after;
                stock.reportedValueCurrency = "KRW";
                stock.evidence = row.evidence;
                row.components.append(stock);
            }
            return ledgerDay({base, false}, data, end + minuteMs).closing;
        };
        QCOMPARE(closing("700000", "700000").value, "700100");
        QVERIFY(closing("700000", "701000").reason.startsWith(QStringLiteral("0시 앞뒤의 잔고가 달라")));
        QVERIFY(!closing("700000", "invalid").complete);
    }
    void whatHappensBetweenTheReadsWithdrawsTheClose() {
        const auto end = start + dayMs;
        const Run run{base, false}, noon{base, true}, next{base.addDays(1), false};
        auto account = sample();
        account.scope = idFor("account", {"fake-report"});
        const auto around = [&](qint64 before) {
            auto data = evidence(base, "0");
            data.scope = account.scope;
            data.snapshots = {balance(start, "10000000"), balance(end - before, "10350000"),
                              balance(end + 2000, "10350000")};
            data.requestedAfter = {data.snapshots.last().id};
            return data;
        };
        const auto traded = [&](qint64 at) {
            auto e = fill("between-" + QString::number(at), 0, "BUY", "1", "100");
            e.scope = account.scope;
            e.time = e.recorded = at;
            return QMap<QString, Event>{{e.id, e}};
        };
        const auto key = reviewKey(base, account.scope), following = reviewKey(base.addDays(1), account.scope);
        const auto between = QStringLiteral("0시 직전 잔고를 읽은 무렵에");
        QString error;
        const auto closing = [&](qint64 before, qint64 at) {
            Journal book;
            const auto day = ledgerDay(run, around(before), end + minuteMs);
            return day.closing.complete && mergeHistory(book, account, run, traded(at), day, true, {}, &error)
                       ? book.days.value(key).closing
                       : Observation{};
        };
        // The balance may have been taken when its request was still on the way.
        QVERIFY(closing(8000, end - 19000).complete);
        QVERIFY(closing(8000, end - 18999).reason.startsWith(between));
        QVERIFY(closing(8000, end - 3000).reason.startsWith(between));
        QVERIFY(closing(8000, end - 1).reason.startsWith(between));

        // A fill which is only listed at noon takes back what relied on that midnight.
        Journal book;
        QVERIFY(mergeHistory(book, account, run, {}, ledgerDay(run, around(8000), end + minuteMs), true, {}, &error));
        auto total = account;
        total.scope = "portfolio/fake-total";
        total.members.insert("fake-ledger", "fake-binding");
        total.tradeScopes = {account.scope};
        auto all = around(8000);
        all.scope = total.scope;
        QVERIFY(mergeHistory(book, total, run, {}, ledgerDay(run, all, end + minuteMs), true, {}, &error));
        auto later = evidence(base.addDays(1), "10400000");
        later.scope = account.scope;
        later.snapshots.removeFirst();
        QVERIFY(mergeHistory(book, account, next, {}, ledgerDay(next, later, end + dayMs), true, {}, &error));
        QCOMPARE(book.days.value(key).closing.value, "10350000");
        QCOMPARE(book.days.value(following).opening.value, "10350000");
        const auto totals = reviewKey(base, total.scope);
        QCOMPARE(book.days.value(totals).closing.value, "10350000");
        const auto good = ledgerDay(noon, around(8000), end + 12 * hourMs);
        QVERIFY(mergeHistory(book, account, noon, traded(end - 3000), good, true, {}, &error));
        for (const auto& point :
             {book.days.value(key).closing, book.days.value(following).opening, book.days.value(totals).closing}) {
            QVERIFY(!point.complete && point.value.isEmpty() && !point.before && !point.after);
            QVERIFY(point.reason.startsWith(between));
            QCOMPARE(point.time, end);
        }
        QVERIFY(!book.days.value(key).finalRead);
        QVERIFY(summarize(book.days.value(key)).reason.startsWith(between));
        Journal restored;
        QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
        QVERIFY(restored == book);

        // The same balances cannot establish it again. A read at midnight itself can.
        auto fills = traded(end - 3000);
        QVERIFY(mergeHistory(book, account, noon, fills, good, true, {}, &error));
        QVERIFY(!book.days.value(key).closing.complete);
        QVERIFY(
            mergeHistory(book, account, noon, fills, ledgerDay(noon, around(0), end + 12 * hourMs), true, {}, &error));
        QCOMPARE(book.days.value(key).closing.value, "10350000");

        // Money which came and went over midnight, in this account and in another one.
        auto data = around(8000);
        data.moves = {{"fake-ledger", end - 40000}, {"another-ledger", end - 5000}};
        QVERIFY(ledgerDay(run, data, end + minuteMs).closing.complete);
        data.moves.insert("fake-ledger", end - 5000);
        QVERIFY(ledgerDay(run, data, end + minuteMs).closing.reason.startsWith(between));

        // Where it was noted when the balance was asked for, only what happened since then matters.
        // The clock of the exchange may be 2 s behind.
        data.asked.insert(data.snapshots[1].id, end - 8500);
        for (const auto& [at, kept] : QList<std::pair<qint64, bool>>{{end - 10500, true}, {end - 10499, false}}) {
            data.moves = {{"fake-ledger", at}};
            QCOMPARE(ledgerDay(run, data, end + minuteMs).closing.complete, kept);
        }
    }
    void aTransferListedLateTakesBackTheClose() {
        const auto end = start + dayMs;
        const Run run{base, false}, noon{base, true}, next{base.addDays(1), false};
        auto account = sample();
        account.members.insert("fake-ledger", "fake-binding");
        account.scope = "portfolio/fake-late-transfer";
        const auto key = reviewKey(base, account.scope), following = reviewKey(base.addDays(1), account.scope);
        const auto between = QStringLiteral("0시 직전 잔고를 읽은 무렵에");
        auto data = evidence(base, "0");
        data.scope = account.scope;
        data.transfers.clear();
        data.snapshots = {balance(start, "10000000"), balance(end - 8000, "10000000"), balance(end + 2000, "10000000")};
        data.requestedAfter = {data.snapshots.last().id};
        data.externalComplete = false;
        const auto confirmed = ledgerDay(run, data, end + 5000);
        QCOMPARE(confirmed.closing.value, "10000000");
        // A minute later the exchange lists a deposit made 5 s before midnight.
        const QMultiMap<QString, qint64> moves{{"fake-ledger", end - 5000}};
        data.transfers = {flow(end - 5000, "1000000", "in")};
        data.moves.insert("fake-ledger", moves.first());
        data.externalComplete = true;
        const auto refused = ledgerDay(run, data, end + 2 * minuteMs);
        QVERIFY(refused.closing.reason.startsWith(between));
        QCOMPARE(refused.netDeposit, "1000000");
        // By then the vault may have been locked. No balance of that midnight is left, only what was stored.
        auto forgotten = data;
        forgotten.snapshots.resize(1);
        const auto later = ledgerDay(noon, forgotten, end + 12 * hourMs);
        QVERIFY(!later.closing.complete && later.closing.reason.isEmpty());

        auto opened = evidence(base.addDays(1), "9000000");
        opened.scope = account.scope;
        opened.snapshots.removeFirst();
        QString error;
        for (const auto& [again, day] : QList<std::pair<Run, Day>>{{run, refused}, {noon, later}}) {
            Journal book;
            QVERIFY(mergeHistory(book, account, run, {}, confirmed, true, {}, &error, false));
            QVERIFY(
                mergeHistory(book, account, next, {}, ledgerDay(next, opened, end + dayMs), true, {}, &error, false));
            QCOMPARE(book.days.value(following).opening.value, "10000000");
            QVERIFY(mergeHistory(book, account, again, {}, day, true, {}, &error, false, moves));
            for (const auto& point : {book.days.value(key).closing, book.days.value(following).opening}) {
                QVERIFY(!point.complete && point.value.isEmpty());
                QVERIFY(point.reason.startsWith(between));
            }
            // Neither the loss of that day nor the profit of the next one ever existed.
            for (const auto& id : {key, following}) {
                QVERIFY(summarize(book.days.value(id)).profit.isEmpty());
                QVERIFY(!book.days.value(id).finalRead);
            }
            Journal restored;
            QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
            QVERIFY(restored == book);
        }
        // A transfer which the balance already contained changes nothing.
        Journal book;
        QVERIFY(mergeHistory(book, account, run, {}, confirmed, true, {}, &error, false));
        QVERIFY(mergeHistory(book, account, noon, {}, later, true, {}, &error, false, {{"fake-ledger", end - 19000}}));
        QCOMPARE(book.days.value(key).closing.value, "10000000");
    }
    void whatIsListedLateReachesEveryReportOfThatMidnight() {
        const auto end = start + dayMs;
        const Run run{base, false}, noon{base, true};
        auto market = sample(), former = sample(), total = sample();
        market.scope = idFor("account", {"fake-report"});
        former.scope = "portfolio/fake-former"; // The whole portfolio until another account was added.
        former.members = {{"fake-ledger", "fake-binding"}};
        total.scope = "portfolio/fake-total";
        total.members = {{"fake-ledger", "fake-binding"}, {"fake-krw", "fake-binding"}};
        total.tradeScopes = {market.scope};
        const QList<Account> all{market, former, total};
        // The futures were read 5 s before midnight and the other account 14 s before it.
        const auto around = [&](const Account& account) {
            auto data = evidence(base, "0");
            data.scope = account.scope;
            data.transfers.clear();
            data.snapshots = {balance(end - 5000, "100"), balance(end + 2000, "100")};
            if (account.members.size() > 1) {
                data.bindings = account.members;
                data.snapshots << balance(end - 14000, "700", "fake-krw") << balance(end + 3000, "700", "fake-krw");
            }
            for (const auto& row : data.snapshots)
                if (row.timeMs > end)
                    data.requestedAfter.insert(row.id);
            return data;
        };
        QString error;
        Journal established;
        for (const auto& account : all) {
            const auto day = ledgerDay(run, around(account), end + minuteMs);
            QCOMPARE(day.closing.value, account.members.size() > 1 ? "800" : "100");
            QVERIFY(mergeHistory(established, account, run, {}, day, true, {}, &error));
        }
        // Hours later only one of them is read again. The app was started anew, and no balance of that
        // midnight is left. What the futures listed since then matters for all, and only for their read.
        for (const auto& account : all)
            for (const auto& [at, kept] : QList<std::pair<qint64, bool>>{{end - 16000, true}, {end - 15999, false}}) {
                Journal book;
                QVERIFY2(decodeJournal(encodeJournal(established), &book, &error), qPrintable(error));
                QVERIFY(book == established);
                auto data = around(account);
                data.snapshots.clear();
                QVERIFY(mergeHistory(book, account, noon, {}, ledgerDay(noon, data, end + 12 * hourMs), true, {},
                                     &error, true, {{"fake-ledger", at}}));
                for (const auto& other : all) {
                    const auto closing = book.days.value(reviewKey(base, other.scope)).closing;
                    QCOMPARE(closing.complete, kept);
                    QCOMPARE(closing.reason.isEmpty(), kept);
                }
                // The same goes for the first read of the day that begins with it.
                book = established;
                const Run next{base.addDays(1), false};
                data.snapshots.clear();
                QVERIFY(mergeHistory(book, account, next, {}, ledgerDay(next, data, end + dayMs + minuteMs), true, {},
                                     &error, true, {{"fake-ledger", at}}));
                for (const auto& other : all)
                    QCOMPARE(book.days.value(reviewKey(base, other.scope)).closing.complete, kept);
            }
    }
    void everyMarketCountsFromItsOwnRead() {
        // The whole portfolio was read 14 s before midnight, its futures again 5 s before it.
        const auto end = start + dayMs;
        const Run run{base, false};
        auto single = sample(), total = sample();
        single.scope = idFor("account", {"fake-report"});
        total.scope = "portfolio/fake-total";
        total.members = {{"fake-ledger", "fake-binding"}, {"fake-krw", "fake-binding"}};
        total.tradeScopes = {single.scope};
        const auto around = [&](const QString& scope, qint64 before) {
            QList<AssetSnapshot> rows{balance(end - before, "100", scope), balance(end + 2000, "100", scope)};
            for (auto& row : rows)
                row.id.prepend(scope);
            return rows;
        };
        auto own = evidence(base, "0"), all = own;
        own.scope = single.scope;
        own.snapshots = around("fake-ledger", 5000);
        all.scope = total.scope;
        all.bindings = total.members;
        all.snapshots = own.snapshots + around("fake-krw", 14000);
        for (auto* data : {&own, &all})
            for (const auto& row : data->snapshots)
                if (row.timeMs > end)
                    data->requestedAfter.insert(row.id);
        const auto joint = ledgerDay(run, all, end + minuteMs);
        QCOMPARE(joint.closing.before, end - 14000);
        auto unanswered = own;
        unanswered.snapshots.removeLast();
        for (const auto& [at, kept] : QList<std::pair<qint64, bool>>{{end - 20000, true}, {end - 10000, false}})
            for (const bool totalFirst : {false, true}) {
                Journal book;
                QString error;
                auto e = fill("own-read", 0, "BUY", "1", "100");
                e.scope = single.scope;
                e.time = e.recorded = at;
                const QMap<QString, Event> fills{{e.id, e}};
                if (totalFirst) {
                    // The market has told its trade, but its own closing is still awaited.
                    const auto awaited = ledgerDay(run, unanswered, end + 500);
                    QVERIFY(!awaited.closing.complete && awaited.closing.reason.isEmpty());
                    QVERIFY(mergeHistory(book, single, run, fills, awaited, true, {}, &error, false));
                    QVERIFY(mergeHistory(book, total, run, {}, joint, true, {}, &error));
                }
                QVERIFY(mergeHistory(book, single, run, fills, ledgerDay(run, own, end + minuteMs), true, {}, &error));
                QVERIFY(mergeHistory(book, total, run, {}, joint, true, {}, &error));
                QCOMPARE(book.days.value(reviewKey(base, single.scope)).closing.complete, kept);
                QCOMPARE(book.days.value(reviewKey(base, total.scope)).closing.complete, kept);
            }
    }
    void readsOfUnknownOrderNeverEstablishTheClose() {
        const auto end = start + dayMs, later = end + 5 * minuteMs;
        const auto before = balance(end - 8000, "10350000"), after = balance(end + 1500, "10350000");
        const auto day = [&](const DayClose& close, bool* awaiting = nullptr) {
            auto data = evidence(base, "0");
            data.snapshots = {balance(start, "10000000")};
            addDayClose(data, close);
            return ledgerDay({base, false}, data, later, nullptr, awaiting);
        };
        DayClose around;
        around.atMs = end;
        around.before = {before};
        around.after = {after};
        QCOMPARE(day(around).closing.after, end + 1500);
        bool awaiting = false;
        auto half = around;
        half.after.clear();
        QVERIFY(!day(half, &awaiting).closing.complete && awaiting);

        // Only the exchange itself can name that very moment. What merely arrives then was asked for earlier.
        auto exact = around;
        exact.before = {balance(end, "10350000")};
        exact.after = {balance(end + 1500, "9000000")};
        QCOMPARE(day(exact).closing.value, "10350000");
        auto& received = exact.before.first();
        received.evidence.sourceTimeMs = received.components[0].evidence.sourceTimeMs = 0;
        QVERIFY(day(exact).closing.reason.startsWith(QStringLiteral("0시 앞뒤의 잔고가 달라")));
        exact.after = around.after;
        QCOMPARE(day(exact).closing.before, end);
        exact.after.clear();
        QVERIFY(!day(exact, &awaiting).closing.complete && awaiting);

        // By a corrected clock either read may lie on the other side of midnight.
        auto changed = around;
        changed.clockChanged = true;
        awaiting = false;
        const auto refused = day(changed, &awaiting);
        QVERIFY(!refused.closing.complete && !awaiting);
        const auto clock = QStringLiteral("0시 무렵에 기기 시계가");
        QVERIFY(refused.closing.reason.startsWith(clock));
        auto another = around;
        another.atMs = end + dayMs;
        another.clockChanged = true;
        QVERIFY(day(another).closing.complete);
        // That may come to light only after the close was confirmed, and the next day began with it.
        Journal book;
        QString error;
        const auto key = reviewKey(base, "fake-report"), following = reviewKey(base.addDays(1), "fake-report");
        auto next = evidence(base.addDays(1), "10400000");
        next.snapshots.removeFirst();
        QVERIFY(mergeHistory(book, sample(), {base, false}, {}, day(around), true, {}, &error));
        QVERIFY(mergeHistory(book, sample(), {base.addDays(1), false}, {},
                             ledgerDay({base.addDays(1), false}, next, end + dayMs), true, {}, &error));
        QCOMPARE(book.days.value(following).opening.value, "10350000");
        QVERIFY(mergeHistory(book, sample(), {base, true}, {}, refused, true, {}, &error));
        QVERIFY(book.days.value(key).closing.reason.startsWith(clock));
        QVERIFY(book.days.value(following).opening == book.days.value(key).closing);
        QVERIFY(summarize(book.days.value(following)).profit.isEmpty());
        // What is known about the clock now does not make those reads any better.
        QVERIFY(mergeHistory(book, sample(), {base, true}, {}, day(around), true, {}, &error));
        QVERIFY(!book.days.value(key).closing.complete);
        // Or it comes to light hours later, when no read of that date is due any more.
        for (const bool stated : {false, true}) {
            Journal settled;
            const auto closed = stated ? ledgerDay({base, true}, evidence(base, "10350000"), later) : day(around);
            QVERIFY(mergeHistory(settled, sample(), {base, true}, {}, closed, true, {}, &error));
            QVERIFY(mergeHistory(settled, sample(), {base.addDays(1), false}, {},
                                 ledgerDay({base.addDays(1), false}, next, end + dayMs), true, {}, &error));
            QVERIFY(!withdrawMidnight(settled, end + dayMs));
            QCOMPARE(withdrawMidnight(settled, end), !stated); // The exchange has its own clock.
            for (const auto& point : {settled.days.value(key).closing, settled.days.value(following).opening}) {
                QCOMPARE(point.complete, stated);
                QCOMPARE(point.reason.startsWith(clock), !stated);
            }
            QCOMPARE(settled.days.value(key).finalRead, stated);
            QVERIFY(!withdrawMidnight(settled, end));
        }

        // Two answers of the same moment contradict each other on either side.
        auto twice = around;
        twice.after.append(after);
        twice.after.last().components[0].quantity = "10350001";
        QVERIFY(!day(twice, &awaiting).closing.complete && !awaiting);
        twice.after.append(balance(end + 1000, "10350000"));
        QVERIFY(day(twice).closing.complete);
        twice = around;
        twice.before.append(before);
        twice.before.last().components[0].quantity = "10350001";
        QVERIFY(!day(twice).closing.complete);
        twice.before.append(balance(end - 5000, "10350000"));
        QVERIFY(day(twice).closing.complete);
    }
    void transfersAreAwaitedUntilTheirHistoryIsRead() {
        const auto from = midnight(base), through = midnight(base.addDays(1)) - 1;
        const auto collected = [&](const Account& account, const QList<FlowAccountState>& flows,
                                   const QList<EarnAccountState>& earn = {}, const QSet<QString>& readable = {}) {
            Evidence data;
            addTransfers(data, account, base, flows, earn, readable);
            return data;
        };
        auto futures = sample();
        futures.registration.id = "fake-connection";
        // Nothing has been stored yet, or it does not reach the end of the day.
        QVERIFY(collected(futures, {}).transfersPending);
        const auto partial = transfersOf("fake-ledger", "binance", "usdm_futures", through - 1);
        QVERIFY(collected(futures, {partial}).transfersPending);
        const auto full = transfersOf("fake-ledger", "binance", "usdm_futures", through);
        const auto complete = collected(futures, {full});
        QVERIFY(complete.externalComplete && !complete.transfersPending);
        const auto okx = collected(sample("okx"), {});
        QVERIFY(!okx.externalComplete && !okx.transfersPending); // Its transfers are never collected.

        auto total = futures;
        total.members = {{"fake-ledger", "fake-binding"}, {"fake-krw", "fake-binding"}};
        const auto krw = transfersOf("fake-krw", "upbit", "spot", through);
        const QSet<QString> both{"fake-ledger", "fake-krw"};
        QVERIFY(collected(total, {}, {}, both).transfersPending);
        QVERIFY(collected(total, {full}, {}, both).transfersPending);
        QVERIFY(!collected(total, {full}, {}, {"fake-ledger"}).transfersPending);
        const auto known = collected(total, {full, krw}, {}, both);
        QVERIFY(known.externalComplete && !known.transfersPending && known.transferIssue.isEmpty());
        auto unconfirmed = krw;
        unconfirmed.upbitConfirmedAtMs = 0;
        const auto asked = collected(total, {full, unconfirmed}, {}, both);
        QVERIFY(!asked.externalComplete && !asked.transfersPending);
        QVERIFY(asked.transferIssue.contains(QStringLiteral("업비트 포켓")));

        const auto spot = transfersOf("fake-krw", "binance", "spot", through);
        QVERIFY(collected(total, {full, spot}, {}, both).transferIssue.contains("Earn"));
        EarnAccountState earn;
        earn.accountScope = "fake-krw";
        earn.binding = "fake-binding";
        const auto unread = collected(total, {full, spot}, {earn}, both);
        QVERIFY(unread.transfersPending && unread.transferIssue.isEmpty());
        for (const auto source : {EarnSource::FlexibleSubscriptions, EarnSource::LockedSubscriptions,
                                  EarnSource::FlexibleRedemptions, EarnSource::LockedRedemptions})
            earn.windows.append({source, from, through, through});
        QVERIFY(collected(total, {full, spot}, {earn}, both).externalComplete);

        // Whatever becomes of a transfer, it may have changed a balance around either midnight.
        const auto end = through + 1;
        auto coins = krw;
        coins.observations = {transfer(FlowSource::UpbitDeposits, end - 90000, end - 5000),
                              transfer(FlowSource::UpbitWithdrawals, from - 4000, 0, false),
                              transfer(FlowSource::UpbitDeposits, from + 6 * hourMs, from + 7 * hourMs)};
        const auto moved = collected(total, {full, coins}, {}, both);
        QVERIFY(!moved.externalComplete && moved.transfers.isEmpty());
        auto times = moved.moves.values("fake-krw");
        std::sort(times.begin(), times.end());
        QCOMPARE(times, QList<qint64>({from - 4000, end - 90000, end - 5000}));
        QVERIFY(moved.moves.values("fake-ledger").isEmpty());
        coins.binding = "another-key";
        QVERIFY(collected(total, {full, coins}, {}, both).moves.isEmpty());
        EarnObservation subscribed;
        subscribed.key = "synthetic-subscription";
        subscribed.record.source = EarnSource::FlexibleSubscriptions;
        subscribed.record.timeMs = end - 3000;
        auto reward = subscribed;
        reward.key = "synthetic-reward";
        reward.record.source = EarnSource::FlexibleRewards;
        reward.record.timeMs = end - 2000;
        earn.observations = {subscribed, reward};
        QCOMPARE(collected(total, {full, spot}, {earn}, both).moves.values("fake-krw"), QList<qint64>{end - 3000});
        earn.binding = "another-key";
        QVERIFY(collected(total, {full, spot}, {earn}, both).moves.isEmpty());
        auto wallet = full;
        wallet.observations = {transfer(FlowSource::BinanceTransfers, end - 1000, end - 1000)};
        QVERIFY(collected(futures, {wallet}).moves.contains("fake-ledger", end - 1000));
    }
    void aTransferInProgressIsAskedForAgain() {
        // A deposit of the day may still be processed at noon. Once it is confirmed, it belongs to that day.
        const auto end = start + dayMs;
        const auto waiting = transfer(FlowSource::UpbitDeposits, end - 4 * minuteMs, 0, false, "300000", "KRW");
        auto krw = transfersOf("fake-ledger", "upbit", "spot", end - 1);
        krw.observations = {waiting};
        const auto total = portfolioReport({{"fake-ledger", "fake-binding"}}, {});
        const auto collected = [&](const Account& account, const FlowAccountState& state) {
            Evidence data;
            addTransfers(data, account, base, {state}, {}, {"fake-ledger"});
            return data;
        };
        auto futures = sample();
        futures.registration.id = "fake-connection";
        auto wallet = transfersOf("fake-ledger", "binance", "usdm_futures", end - 1);
        wallet.observations = {transfer(FlowSource::BinanceTransfers, end - 4 * minuteMs, 0, false)};
        for (const auto& data : {collected(total, krw), collected(futures, wallet)}) {
            QVERIFY(!data.externalComplete && data.transfersPending);
            QVERIFY(data.transferIssue.contains(QStringLiteral("처리 중인 입출금")));
        }
        // One that was listed in two different ways never settles by itself, and one of the next day does not matter.
        krw.observations[0].conflict = wallet.observations[0].conflict = true;
        for (const auto& data : {collected(total, krw), collected(futures, wallet)})
            QVERIFY(!data.externalComplete && !data.transfersPending && data.transferIssue.isEmpty());
        krw.observations = {transfer(FlowSource::UpbitDeposits, end + minuteMs, 0, false)};
        QVERIFY(collected(total, krw).externalComplete);
        // A deposit may be confirmed on any later day. A transfer between wallets counts for the day it was asked for.
        const auto old = start - 10 * dayMs;
        krw.observations = {transfer(FlowSource::UpbitDeposits, old, 0, false)};
        QVERIFY(!collected(total, krw).externalComplete);
        for (const bool conflict : {false, true}) {
            wallet.observations = {transfer(FlowSource::BinanceTransfers, old, 0, false)};
            wallet.observations[0].conflict = conflict;
            QVERIFY(collected(futures, wallet).externalComplete);
        }

        // A statement may name the deposit of that day meanwhile. Whether it is right shows only the transfer.
        for (const bool stated : {false, true}) {
            QTemporaryDir dir;
            Vault v(dir.filePath("profile/processing"));
            QVERIFY(v.create(password));
            Store store(v);
            QVERIFY(store.load());
            const auto now = end + 12 * hourMs;
            qint64 tick = 1000000;
            int reads = 0;
            krw.observations = {waiting};
            Refresh::Inputs hooks;
            hooks.accounts = [&] { return QList<Account>{total}; };
            hooks.clock = [&] { return now; };
            hooks.steady = [&] { return tick; };
            hooks.evidence = [&](const Account& account, QDate day) {
                ++reads;
                auto data = evidence(day, "10350000");
                data.transfers.clear();
                addTransfers(data, account, day, {krw}, {}, {"fake-ledger"});
                return data;
            };
            Refresh refresh(v, store, nullptr, hooks);
            auto seeded = store.journal();
            seeded.sync[total.scope] = advanceCursor({}, {base.addDays(-1), true}, now);
            if (stated)
                seeded.statements[reviewKey(base, total.scope)] = depositOf(base, total.scope, "0");
            QVERIFY(store.commit(seeded, store.generation()));
            const auto done = [&](int count) {
                return QTest::qWaitFor([&] { return !refresh.busy(); }, 5000) && reads == count;
            };
            const auto shown = [&] { return summarize(effectiveDay(store.journal(), base, total.scope)); };
            refresh.setActive(true);
            refresh.check();
            QVERIFY(done(1));
            QCOMPARE(shown().profit, stated ? "350000" : "");
            QCOMPARE(shown().reason.contains(QStringLiteral("처리 중인 입출금")), !stated);
            QCOMPARE(shown().state, stated ? DailySummary::State::Provisional : DailySummary::State::Insufficient);
            QVERIFY(refresh.status().contains(QStringLiteral("2분 뒤 자동으로 다시 확인")));
            krw.observations[0].record.final = krw.observations[0].record.success = true;
            krw.observations[0].record.doneMs = end - minuteMs;
            tick += 2 * minuteMs;
            refresh.check();
            QVERIFY(done(2));
            QCOMPARE(shown().deposit, stated ? "" : "300000");
            QCOMPARE(shown().profit, stated ? "" : "50000");
            QCOMPARE(shown().reason.contains(QStringLiteral("명세서와 자동 조회 값이 다릅니다")), stated);
            QCOMPARE(store.journal().days.first().netDeposit, "300000");
            refresh.stop();
        }
    }
    void bothSidesOfATransferAreAwaited() {
        // Each of two accounts lists a transfer between them. One of them may confirm it before the other.
        const auto end = start + dayMs;
        const auto total = portfolioReport({{"fake-first", "fake-binding"}, {"fake-second", "fake-binding"}}, {});
        for (const bool spotFirst : {true, false})
            for (const bool spotConfirmed : {true, false}) {
                auto spot = transfersOf(spotFirst ? "fake-first" : "fake-second", "binance", "spot", end - 1);
                auto futures =
                    transfersOf(spotFirst ? "fake-second" : "fake-first", "binance", "usdm_futures", end - 1);
                EarnAccountState earn;
                earn.accountScope = spot.accountScope;
                earn.binding = spot.binding;
                for (const auto source : {EarnSource::FlexibleSubscriptions, EarnSource::LockedSubscriptions,
                                          EarnSource::FlexibleRedemptions, EarnSource::LockedRedemptions})
                    earn.windows.append({source, start, end - 1, end});
                const auto collected = [&] {
                    Evidence data;
                    addTransfers(data, total, base, {spot, futures}, {earn}, {});
                    return data;
                };
                const auto at = end - hourMs;
                for (auto* state : {&spot, &futures}) {
                    const bool confirmed = (state == &spot) == spotConfirmed;
                    auto leg = transfer(FlowSource::BinanceTransfers, at, confirmed ? at : 0, confirmed, "100", "USDT");
                    leg.record.type = "MAIN_UMFUTURE";
                    leg.record.reference = "fake-reference";
                    state->observations = {leg};
                }
                const auto waiting = collected();
                QVERIFY(!waiting.externalComplete && waiting.transfersPending);
                QVERIFY(waiting.transferIssue.contains(QStringLiteral("처리 중인 입출금")));
                spot.observations[0].record.final = spot.observations[0].record.success = true;
                spot.observations[0].record.doneMs = at;
                futures.observations[0].record = spot.observations[0].record;
                const auto settled = collected();
                QVERIFY(settled.externalComplete && !settled.transfersPending);
                QCOMPARE(settled.transfers.size(), 2);
                QVERIFY(settled.transferDigests != waiting.transferDigests);
            }
    }
    void aTransferListedAfterTheCorrectionReachesItsDay() {
        // The day is settled at noon. Later its history lists a deposit, when nothing else would look at that day.
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/listed-late"));
        QVERIFY(v.create(password));
        PortfolioController::Factories wires;
        wires.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        PortfolioController portfolio(v, nullptr, wires);
        auto* ledger = portfolio.historyLedger();
        QVERIFY(ledger->open(true));
        Store store(v);
        QVERIFY(store.load());
        const QString scope(64, 'a'), binding(64, 'b');
        const auto total = portfolioReport({{scope, binding}}, {});
        const auto end = start + dayMs;
        auto history = transfersOf(scope, "upbit", "spot", end - 1);
        history.binding = binding;
        history.trackingStartMs = start;
        const auto save = [&](const QList<FlowObservation>& rows) {
            QSignalSpy saved(ledger, &AssetsLedger::collectionWriteFinished);
            history.observations = rows;
            ++history.revision;
            for (auto& window : history.windows)
                window.throughMs = window.receivedAtMs = window.throughMs + minuteMs;
            return ledger->saveFlowState(history, history.revision - 1, history.revision) ==
                       AssetsLedger::CollectionWrite::Pending &&
                   saved.wait(3000) && saved.first().at(1).toBool();
        };
        auto deposit = transfer(FlowSource::UpbitDeposits, end - hourMs, end - minuteMs, true, "300000", "KRW");
        deposit.key = deposit.record.id = QString(64, 'c');
        deposit.version = 1;
        deposit.record.state = "ACCEPTED";
        qint64 now = end + 12 * hourMs, tick = 1000000;
        int reads = 0;
        bool connected = true;
        Refresh::Inputs hooks;
        hooks.accounts = [&] { return connected ? QList<Account>{total} : QList<Account>{}; };
        hooks.clock = [&] { return now; };
        hooks.steady = [&] { return tick; };
        hooks.evidence = [&](const Account& account, QDate day) {
            ++reads;
            auto data = evidence(day, "10350000");
            for (auto& row : data.snapshots) {
                row.accountScope = scope;
                row.connectionBinding = binding;
            }
            data.transfers.clear();
            data.externalComplete = false;
            data.bindings = account.members;
            addTransfers(data, account, day, ledger->flowStates(), {}, {scope});
            return data;
        };
        auto seeded = store.journal();
        seeded.sync[total.scope] = advanceCursor({}, {base.addDays(-1), true}, now);
        QVERIFY(store.commit(seeded, store.generation()));
        auto refresh = std::make_unique<Refresh>(v, store, &portfolio, hooks);
        const auto checked = [&] {
            now += minuteMs;
            tick += minuteMs;
            refresh->check();
            return QTest::qWaitFor([&] { return !refresh->busy(); }, 5000) ? reads : -1;
        };
        const auto shown = [&] { return summarize(effectiveDay(store.journal(), base, total.scope)); };
        QVERIFY(save({}));
        refresh->setActive(true);
        QCOMPARE(checked(), 1);
        QCOMPARE(shown().profit, "350000");
        QCOMPARE(shown().state, DailySummary::State::Corrected);
        QCOMPARE(checked(), 1);
        QVERIFY(save({deposit}));
        QCOMPARE(checked(), 2);
        QCOMPARE(shown().profit, "50000");
        QCOMPARE(shown().state, DailySummary::State::Corrected);
        // The history is stored every few minutes. Nothing is read again unless it says something new about a day.
        QVERIFY(save({deposit}));
        QCOMPARE(checked(), 2);
        // Two others are still processed, and turn out to have failed, the second one after the app was closed.
        auto withdrawal = deposit;
        withdrawal.key = withdrawal.record.id = QString(64, 'd');
        withdrawal.record.source = FlowSource::UpbitWithdrawals;
        withdrawal.record.doneMs = 0;
        for (const bool closed : {false, true}) {
            const int before = reads;
            withdrawal.record.state = "PROCESSING";
            withdrawal.record.final = withdrawal.record.success = false;
            QVERIFY(save({deposit, withdrawal}));
            QCOMPARE(checked(), before + 1);
            QVERIFY(shown().profit.isEmpty() && shown().reason.contains(QStringLiteral("처리 중인 입출금")));
            // Without anything new it is only looked at again after a while, and then after a longer one.
            QCOMPARE(checked(), before + 1);
            QCOMPARE(checked(), before + 2);
            QCOMPARE(checked(), before + 2);
            if (closed)
                refresh.reset();
            withdrawal.record.state = "CANCELLED";
            withdrawal.record.final = true;
            QVERIFY(save({deposit, withdrawal}));
            if (closed) {
                refresh = std::make_unique<Refresh>(v, store, &portfolio, hooks);
                refresh->setActive(true);
            }
            QCOMPARE(checked(), before + 3);
            QCOMPARE(shown().profit, "50000");
            QCOMPARE(shown().state, DailySummary::State::Corrected);
            QCOMPARE(checked(), before + 3);
            withdrawal.key = withdrawal.record.id = QString(64, 'f');
        }
        // The app may also be closed right after the history of a settled day was stored.
        refresh.reset();
        auto second = deposit;
        second.key = second.record.id = QString(64, 'e');
        second.record.amount = "10000";
        QVERIFY(save({deposit, second}));
        refresh = std::make_unique<Refresh>(v, store, &portfolio, hooks);
        refresh->setActive(true);
        QCOMPARE(checked(), 9);
        QCOMPARE(shown().profit, "40000");
        // While one account cannot be read there is no total to read, but the stored one loses its deposit as well.
        connected = false;
        auto third = deposit;
        third.key = third.record.id = QString(64, '9');
        third.record.amount = "5000";
        QVERIFY(save({deposit, second, third}));
        QCOMPARE(checked(), 9);
        QVERIFY(shown().profit.isEmpty() && shown().deposit.isEmpty());
        QCOMPARE(shown().closing, "10350000");
        QVERIFY(shown().reason.contains(QStringLiteral("입출금 기록이 나중에 바뀌")));
        connected = true;
        QCOMPARE(checked(), 10);
        QCOMPARE(shown().profit, "35000");
        // The user takes back that Upbit has no pockets, and then says so again. The transfers are still the same.
        for (const bool confirmed : {false, true}) {
            history.upbitConfirmedAtMs = confirmed ? start : 0;
            QVERIFY(save({deposit, second, third}));
            QCOMPARE(checked(), 10);
            QCOMPARE(shown().profit, confirmed ? "35000" : "");
            QCOMPARE(shown().state, confirmed ? DailySummary::State::Corrected : DailySummary::State::Insufficient);
            QCOMPARE(shown().reason.contains(QStringLiteral("포켓·스테이킹")), !confirmed);
        }
        refresh->stop();
    }
    void aTransferListedAfterNoonTakesBackItsMidnight() {
        // The correction is done. Only then does the history list something from between the last balance and
        // midnight. That day may never be read again, so the comparison itself takes back what relied on it.
        const auto end = start + dayMs, noon = end + 12 * hourMs;
        const auto own = portfolioReport({{"fake-ledger", "fake-binding"}}, {});
        const auto both = portfolioReport({{"fake-ledger", "fake-binding"}, {"fake-other", "fake-binding"}}, {});
        const auto between = QStringLiteral("0시 직전 잔고를 읽은 무렵에");
        const auto upbit = transfersOf("fake-ledger", "upbit", "spot", end - 1);
        const auto spot = transfersOf("fake-other", "binance", "spot", end - 1);
        auto converted = conversionsOf("fake-other", end - 1);
        QString error;
        // The balance was read 5 s before midnight, and may be as old as the 11 s before that.
        const auto read = [&](Journal& book, const Account& account, QDate date) {
            const Run run{date, date == base};
            Evidence data;
            data.scope = account.scope;
            data.bindings = account.members;
            for (const auto& ledger : account.members.keys())
                data.snapshots << balance(midnight(date) - 5000, "100", ledger)
                               << balance(midnight(date) + 3000, "100", ledger)
                               << balance(midnight(date) + dayMs - 5000, "100", ledger)
                               << balance(midnight(date) + dayMs + 3000, "100", ledger);
            for (const auto& row : data.snapshots)
                if (dayOf(row.timeMs + minuteMs) == dayOf(row.timeMs))
                    data.requestedAfter.insert(row.id);
            addTransfers(data, account, date, {upbit, spot}, {converted}, {"fake-ledger", "fake-other"});
            return mergeHistory(book, account, run, {}, ledgerDay(run, data, date == base ? noon : end + dayMs), true,
                                {}, &error, true, data.moves);
        };
        Journal settled;
        for (const auto& account : {own, both}) {
            QVERIFY2(read(settled, account, base), qPrintable(error));
            QVERIFY2(read(settled, account, base.addDays(1)), qPrintable(error));
            settled.statements[reviewKey(base, account.scope)] = depositOf(base, account.scope, "0");
        }
        const auto closing = [&](const Journal& book, const Account& account) {
            return book.days.value(reviewKey(base, account.scope)).closing;
        };
        QVERIFY(closing(settled, own).complete && closing(settled, both).complete);
        auto unchanged = settled;
        QVERIFY(reopenChanged(unchanged, {upbit, spot}, {converted}, noon).isEmpty() && unchanged == settled);

        auto refused = transfer(FlowSource::UpbitWithdrawals, end - 2000, end + minuteMs);
        refused.record.success = false;
        struct Late {
            FlowObservation row;
            bool disturbs, counts; // For its midnight, and for the deposit of the day before it.
        };
        for (const auto& [row, disturbs, counts] :
             {Late{transfer(FlowSource::UpbitDeposits, end - 2000, end + minuteMs, true, "300000", "KRW"), true, false},
              Late{transfer(FlowSource::UpbitDeposits, end - hourMs, end - 2000, true, "300000", "KRW"), true, true},
              Late{transfer(FlowSource::UpbitDeposits, end - 2000, 0, false, "300000", "KRW"), true, true},
              Late{refused, true, false}, // The money was gone until it came back.
              Late{transfer(FlowSource::UpbitDeposits, end - hourMs, end - 16000, true, "300000", "KRW"), false, true},
              Late{transfer(FlowSource::UpbitDeposits, end, end + minuteMs, true, "300000", "KRW"), false, false}}) {
            auto history = upbit;
            history.observations = {row};
            auto book = settled;
            QCOMPARE(reopenChanged(book, {history, spot}, {converted}, noon).size(), counts ? 2 : 0);
            for (const auto& account : {own, both}) {
                const auto day = book.days.value(reviewKey(base, account.scope));
                const auto following = book.days.value(reviewKey(base.addDays(1), account.scope));
                for (const auto& point : {day.closing, following.opening}) {
                    QCOMPARE(point.complete, !disturbs);
                    QCOMPARE(point.reason.startsWith(between), disturbs);
                    QCOMPARE(point.time, end);
                }
                QVERIFY(day.opening.complete && following.closing.complete);
                QCOMPARE(day.finalRead, !disturbs && !counts);
                QCOMPARE(summarize(day).deposit, counts ? "" : "0");
                QCOMPARE(book.statements.value(reviewKey(base, account.scope)).outdated, counts);
            }
            Journal restored;
            QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
            QVERIFY(restored == book);
            QVERIFY(reopenChanged(book, {history, spot}, {converted}, noon).isEmpty() && book == restored);
        }
        // A conversion into Earn moves the other account, which only one of the totals contains.
        EarnObservation subscribed;
        subscribed.key = "synthetic-subscription";
        subscribed.record.source = EarnSource::FlexibleSubscriptions;
        subscribed.record.timeMs = end - 2000;
        subscribed.record.complete = true;
        converted.observations = {subscribed};
        auto book = settled;
        reopenChanged(book, {upbit, spot}, {converted}, noon);
        QVERIFY(closing(book, own).complete);
        QVERIFY(closing(book, both).reason.startsWith(between));
    }
    void aDepositOfUpbitCountsWhileTheUserStandsByIt() {
        // What moves into the pockets or the staking of Upbit is in no history. The user says that there is none,
        // and may take that back.
        const auto end = start + dayMs, noon = end + 12 * hourMs;
        const Run run{base, true};
        const auto total = portfolioReport({{"fake-ledger", "fake-binding"}, {"fake-other", "fake-binding"}}, {});
        const auto key = reviewKey(base, total.scope);
        auto own = transfersOf("fake-ledger", "upbit", "spot", end - 1);
        // Nobody has to say that of another exchange.
        const auto other = transfersOf("fake-other", "binance", "spot", end - 1);
        const auto converted = conversionsOf("fake-other", end - 1);
        const auto deposit = [&](int minutes, const QString& amount) {
            return transfer(FlowSource::UpbitDeposits, end - minutes * minuteMs, end - minuteMs, true, amount, "KRW");
        };
        own.observations = {deposit(60, "300000")};
        Journal book;
        QString error;
        const auto read = [&](int minutes) {
            Evidence data;
            data.scope = total.scope;
            data.bindings = total.members;
            data.snapshots = {balance(start, "9000000"), balance(start, "1000000", "fake-other"),
                              balance(end, "9350000"), balance(end, "1000000", "fake-other")};
            addTransfers(data, total, base, {own, other}, {converted}, {"fake-ledger", "fake-other"});
            return mergeHistory(book, total, run, {}, ledgerDay(run, data, noon + minutes * minuteMs), true, {},
                                &error);
        };
        const auto stands = [&](bool confirmed) {
            own.upbitConfirmedAtMs = confirmed ? start : 0;
            const auto due = reopenChanged(book, {own, other}, {converted}, noon);
            Journal restored;
            if (!decodeJournal(encodeJournal(book), &restored, &error) || restored != book)
                QTest::qFail(qPrintable("not stored " + error), __FILE__, __LINE__);
            return !due.isEmpty() && due.first() == std::pair{total.scope, run} &&
                   dueReports(noon, book.sync.value(total.scope).toObject()).pending.contains(run);
        };
        const auto shown = [&] { return summarize(effectiveDay(book, base, total.scope)); };
        const auto asked = [&] { return shown().reason.contains(QStringLiteral("포켓·스테이킹")); };
        QVERIFY2(read(0), qPrintable(error));
        QCOMPARE(shown().profit, "50000");
        const auto counted = book;

        // Another read would not tell anything else, and the total of former accounts cannot have one.
        QVERIFY(!stands(false));
        QVERIFY(shown().deposit.isEmpty() && shown().profit.isEmpty() && asked());
        QCOMPARE(shown().closing, "10350000");
        const auto withdrawn = book;
        QVERIFY(!stands(false) && book == withdrawn);
        QVERIFY(!stands(true));
        QVERIFY(book == counted);

        // A statement does not depend on what the user says about Upbit.
        book.statements[key] = depositOf(base, total.scope, "310000");
        QVERIFY(shown().profit.isEmpty() && !asked());
        QVERIFY(!stands(false));
        QCOMPARE(shown().profit, "40000");
        QVERIFY(!book.statements.value(key).outdated);

        // Meanwhile another deposit is listed. Neither the one before nor the statement knew of it.
        own.observations.append(deposit(30, "10000"));
        QVERIFY(stands(false));
        QVERIFY(shown().profit.isEmpty() && book.statements.value(key).outdated);
        QVERIFY(book.days.value(key).netDeposit.isEmpty());
        QVERIFY(book.days.value(key).flowIssue.contains(QStringLiteral("나중에 바뀌")));
        QVERIFY2(read(1), qPrintable(error));
        QVERIFY(shown().profit.isEmpty());

        // A day read without that word has no deposit yet. Then it is due once the user confirms.
        QVERIFY(stands(true));
        QVERIFY2(read(2), qPrintable(error));
        QCOMPARE(shown().profit, "40000");

        // The day beside it was read meanwhile, so this one no longer counts as corrected. It is read again.
        book.days[key].finalRead = false;
        QVERIFY(!stands(false));
        QVERIFY(stands(true));
        QCOMPARE(shown().profit, "40000");
    }
    void onlyDaysWithOtherTransfersAreReadAgain() {
        // Three months of settled days, each read with the history as it was then.
        const auto end = start + dayMs, noon = end + 12 * hourMs;
        const auto total = portfolioReport({{"fake-ledger", "fake-binding"}, {"fake-other", "fake-binding"}}, {});
        auto own = transfersOf("fake-ledger", "upbit", "spot", end - 1);
        auto other = transfersOf("fake-other", "binance", "usdm_futures", end - 1);
        for (auto* state : {&own, &other})
            for (auto& window : state->windows)
                window.fromMs = start - 120 * dayMs;
        QList<EarnAccountState> earn;
        const QList<int> days{-110, -9, -3, -1, 0};
        const auto settled = [&](qint64 at) {
            Journal book;
            for (const int offset : days) {
                const Run run{base.addDays(offset), offset < 0 || at >= noon};
                Evidence data;
                data.scope = total.scope;
                data.bindings = total.members;
                for (const auto* ledger : {"fake-ledger", "fake-other"})
                    for (const auto at : {midnight(run.date), midnight(run.date) + dayMs})
                        data.snapshots << balance(at, "10000000", ledger);
                addTransfers(data, total, run.date, {own, other}, earn, {"fake-ledger", "fake-other"});
                QString error;
                if (!mergeHistory(book, total, run, {}, ledgerDay(run, data, at), true, {}, &error))
                    QTest::qFail(qPrintable(error), __FILE__, __LINE__);
                book.statements[reviewKey(run.date, total.scope)] = depositOf(run.date, total.scope, "0");
            }
            return book;
        };
        const auto due = [&](Journal& book, qint64 at) {
            QList<int> offsets;
            for (const auto& [scope, run] : reopenChanged(book, {own, other}, earn, at)) {
                if (scope != total.scope || !dueReports(at, book.sync.value(scope).toObject()).pending.contains(run))
                    QTest::qFail("not due", __FILE__, __LINE__);
                offsets.append(int(base.daysTo(run.date)));
            }
            return offsets;
        };
        const auto deposit = [&](const Journal& book, int offset) {
            return summarize(book.days.value(reviewKey(base.addDays(offset), total.scope))).deposit;
        };
        const auto outdated = [&](const Journal& book) {
            QList<int> offsets;
            for (const int offset : days)
                if (book.statements.value(reviewKey(base.addDays(offset), total.scope)).outdated)
                    offsets.append(offset);
            return offsets;
        };
        const auto book = settled(noon);
        auto next = book;
        QVERIFY(due(next, noon).isEmpty() && next == book);
        // One day has another deposit. A day that no exchange can be asked for any more stays as it was.
        own.observations = {
            transfer(FlowSource::UpbitDeposits, start - 3 * dayMs, start - 3 * dayMs + hourMs, true, "300000", "KRW"),
            transfer(FlowSource::UpbitDeposits, start - 110 * dayMs, start - 110 * dayMs + hourMs, true, "1", "KRW")};
        QCOMPARE(due(next, noon), QList<int>{-3});
        QVERIFY(deposit(next, -3).isEmpty() && deposit(next, -1) == "0" && deposit(next, -110) == "0");
        const auto settledDay = [&](int offset) {
            return next.days.value(reviewKey(base.addDays(offset), total.scope));
        };
        QVERIFY(!settledDay(-3).finalRead && settledDay(-1).finalRead);
        QCOMPARE(outdated(next), QList<int>{-3});
        QVERIFY(due(next, noon).isEmpty());
        // Until it is confirmed, a deposit may count for any later day, but a transfer between wallets only for its
        // own.
        own.observations = {transfer(FlowSource::UpbitDeposits, start - 3 * dayMs + hourMs, 0, false, "300000", "KRW")};
        next = book;
        QCOMPARE(due(next, noon), QList<int>({-3, -1, 0}));
        own.observations.clear();
        other.observations = {transfer(FlowSource::BinanceTransfers, start - 9 * dayMs + hourMs, 0, false)};
        next = book;
        QCOMPARE(due(next, noon), QList<int>{-9});
        // The history had not reached the last day. Now it does, which makes no statement wrong.
        other.observations.clear();
        for (auto& window : other.windows)
            window.throughMs -= hourMs;
        next = settled(noon);
        QVERIFY(deposit(next, 0).isEmpty() && deposit(next, -1) == "0");
        QVERIFY(due(next, noon).isEmpty());
        for (auto& window : other.windows)
            window.throughMs += hourMs;
        QCOMPARE(due(next, noon), QList<int>{0});
        QVERIFY(outdated(next).isEmpty());
        // A spot account also needs its Earn history. When that gets there, it may list nothing.
        const auto futures = other;
        other = transfersOf("fake-other", "binance", "spot", end - 1);
        for (auto& window : other.windows)
            window.fromMs = start - 120 * dayMs;
        EarnAccountState converted;
        converted.accountScope = "fake-other";
        converted.binding = "fake-binding";
        for (const auto source : {EarnSource::FlexibleSubscriptions, EarnSource::LockedSubscriptions,
                                  EarnSource::FlexibleRedemptions, EarnSource::LockedRedemptions})
            converted.windows.append({source, start - 120 * dayMs, end - hourMs - 1, end});
        earn = {converted};
        next = settled(noon);
        QVERIFY(deposit(next, 0).isEmpty() && deposit(next, -1) == "0");
        QVERIFY(due(next, noon).isEmpty());
        for (auto& window : earn[0].windows)
            window.throughMs += hourMs;
        QCOMPARE(due(next, noon), QList<int>{0});
        // Until it is delivered, a redemption may count for any later day, and then for that day and its own.
        const auto unlisted = settled(noon);
        EarnObservation redeemed;
        redeemed.key = "synthetic-redemption";
        redeemed.record.source = EarnSource::LockedRedemptions;
        redeemed.record.timeMs = start - 9 * dayMs + hourMs;
        earn[0].observations = {redeemed};
        next = unlisted;
        QCOMPARE(due(next, noon), QList<int>({-9, -3, -1, 0}));
        redeemed.record.deliveryMs = start - dayMs + hourMs;
        redeemed.record.complete = true;
        earn[0].observations = {redeemed};
        QCOMPARE(due(next, noon), QList<int>({-3, -1, 0}));
        next = unlisted;
        QCOMPARE(due(next, noon), QList<int>({-9, -1}));
        other = futures;
        earn.clear();
        // Before noon, yesterday is due for its first read, and again for the one that corrects it.
        next = settled(end + minuteMs);
        QVERIFY(dueReports(end + hourMs, next.sync.value(total.scope).toObject()).pending.isEmpty());
        own.observations = {transfer(FlowSource::UpbitDeposits, end - hourMs, end - minuteMs, true, "300000", "KRW")};
        QCOMPARE(due(next, end + hourMs), QList<int>{0});
        const auto cursor = next.sync.value(total.scope).toObject();
        const auto read = advanceCursor(cursor, {base, false}, end + hourMs);
        QVERIFY(dueReports(end + hourMs, read).pending.isEmpty());
        QCOMPARE(dueReports(noon, read).pending, QList<Run>({{base, true}}));
    }
    void aStatementGivenBeforeALateTransferIsAskedForAgain() {
        const auto end = start + dayMs, noon = end + 12 * hourMs;
        const Run run{base, true};
        const auto total = portfolioReport({{"fake-ledger", "fake-binding"}}, {});
        const auto key = reviewKey(base, total.scope);
        auto own = transfersOf("fake-ledger", "upbit", "spot", end - 1);
        Journal book;
        const auto read = [&](int minutes, bool balances) {
            Evidence data;
            data.scope = total.scope;
            data.bindings = total.members;
            if (balances)
                data.snapshots = {balance(start, "10000000"), balance(end, "10350000")};
            addTransfers(data, total, base, {own}, {}, {"fake-ledger"});
            QString error;
            return mergeHistory(book, total, run, {}, ledgerDay(run, data, noon + minutes * minuteMs), true, {},
                                &error);
        };
        const auto shown = [&] { return summarize(effectiveDay(book, base, total.scope)); };
        const auto given = [&](const QStringList& headers, const QStringList& row) {
            Sheet sheet{"synthetic", headers, {row}};
            auto mapping = suggestMapping(sheet, book);
            mapping.kind = ImportMapping::Kind::Daily;
            mapping.scope = total.scope;
            return previewImport(sheet, mapping, book);
        };
        const QStringList headers{"날짜", "외부 순입금", "기말 평가액", "담당"},
            first{"2026-12-26", "0", "10350000", "A"};
        QVERIFY(read(0, false)); // The app was closed around both midnights.
        book.days[key].opening = {"10000000", total.scope, "KRW", start, true};
        auto worth = given({"날짜", "기말 평가액"}, {"2026-12-26", "10350000"}).candidate;
        auto file = given(headers, first);
        QCOMPARE(file.ready, 1);
        book = file.candidate;
        QCOMPARE(shown().profit, "350000");
        QCOMPARE(given(headers, first).duplicates, 1);
        own.observations = {transfer(FlowSource::UpbitDeposits, end - hourMs, end - minuteMs, true, "300000", "KRW")};
        QCOMPARE(reopenChanged(book, {own}, {}, noon).size(), 1);
        // A statement that names balances only has no deposit to withdraw.
        QCOMPARE(reopenChanged(worth, {own}, {}, noon).size(), 1);
        QCOMPARE(worth.statements.value(key).closing.value, "10350000");
        QVERIFY(!worth.statements.value(key).outdated);
        for (int restored = 0; restored < 2; ++restored) {
            QCOMPARE(shown().closing, "10350000"); // Only the deposit is in doubt.
            QVERIFY(shown().deposit.isEmpty() && shown().profit.isEmpty());
            QVERIFY(shown().reason.contains(QStringLiteral("새 명세서")));
            Journal copy;
            QString error;
            QVERIFY2(decodeJournal(encodeJournal(book), &copy, &error), qPrintable(error));
            QVERIFY(copy == book);
            book = copy;
        }
        // A newer one may be shorter. The user can also confirm the former one.
        const auto withdrawn = book;
        for (const auto& [titles, row, deposit] :
             {std::tuple{QStringList{"날짜", "외부 순입금"}, QStringList{"2026-12-26", "300000"}, "300000"},
              std::tuple{headers, first, "0"}}) {
            book = withdrawn;
            file = given(titles, row);
            QCOMPARE(file.ready, 1);
            book = file.candidate;
            QCOMPARE(shown().deposit, deposit);
            QCOMPARE(shown().closing, "10350000");
            QCOMPARE(book.statements.value(key).columns.value("담당"), "A");
            QCOMPARE(given(titles, row).duplicates, 1);
        }
        // Without a deposit it is no newer statement of one.
        book = withdrawn;
        QCOMPARE(given({"날짜", "기말 평가액"}, {"2026-12-26", "10350000"}).duplicates, 1);
        // The app reads the deposit itself. The former statement contradicts it, a newer one does not.
        QVERIFY(read(5, false));
        QCOMPARE(book.days.value(key).netDeposit, "300000");
        QVERIFY(shown().profit.isEmpty() &&
                shown().reason.contains(QStringLiteral("명세서와 자동 조회 값이 다릅니다")));
        QCOMPARE(given(headers, first).conflicts, 1);
        file = given(headers, {"2026-12-26", "300000", "10350000", "B"});
        QCOMPARE(file.ready, 1);
        book = file.candidate;
        QCOMPARE(shown().deposit, "300000");
        QCOMPARE(book.statements.value(key).columns.value("담당"), "B");
        // The next read of the same history changes nothing.
        QVERIFY(read(6, false));
        QVERIFY(!book.statements.value(key).outdated);
        // The read itself may be the first to see the change.
        own.observations.clear();
        QVERIFY(read(7, false));
        QVERIFY(book.statements.value(key).outdated);
    }
    void aLateTransferReachesEveryReportOfItsDay() {
        // A transfer came to light only after its day was settled, and meanwhile another account was added. The
        // total of the former accounts is not read again. It must not keep the deposit it had.
        const auto end = start + dayMs, noon = end + 12 * hourMs;
        const Run run{base, true};
        const auto former = portfolioReport({{"fake-ledger", "fake-binding"}}, {});
        const auto current = portfolioReport({{"fake-ledger", "fake-binding"}, {"fake-other", "fake-binding"}}, {});
        FlowAccountState own, other;
        QList<EarnAccountState> earn;
        Journal book;
        const auto read = [&](const Account& account, int minutes, const QString& closing = {}) {
            Evidence data;
            data.scope = account.scope;
            data.bindings = account.members;
            if (account.members.isEmpty())
                data.bindings = {{account.ledgerScope, account.binding}};
            if (!closing.isEmpty())
                data.snapshots = {balance(start, "10000000"), balance(end, closing)};
            addTransfers(data, account, base, {own, other}, earn, {"fake-ledger", "fake-other"});
            QString error;
            return mergeHistory(book, account, run, {}, ledgerDay(run, data, noon + minutes * minuteMs), true, {},
                                &error, true, data.moves);
        };
        const auto shown = [&](const Account& account) { return summarize(effectiveDay(book, base, account.scope)); };
        const auto due = [&](const Account& account) {
            return dueReports(noon + hourMs, book.sync.value(account.scope).toObject()).pending.contains(run);
        };
        const auto from = end - 2 * hourMs, late = end - hourMs;
        const auto deposit = transfer(FlowSource::UpbitDeposits, from, late, true, "300000", "KRW");
        auto refused = deposit, unclear = deposit;
        refused.record.success = false;
        unclear.conflict = true;
        struct Late {
            FlowObservation row;
            bool matters, complete;
        };
        for (const auto& [row, matters, complete] :
             {Late{deposit, true, true}, Late{deposit, true, false}, Late{unclear, true, true},
              Late{transfer(FlowSource::UpbitDeposits, from, 0, false), true, true}, // It may still count for that day.
              Late{refused, false, true}, Late{transfer(FlowSource::UpbitDeposits, from, end + 1), false, true}}) {
            book = {};
            own = transfersOf("fake-ledger", "upbit", "spot", end - 1);
            other = transfersOf("fake-other", "upbit", "spot", end - 1);
            QVERIFY(read(former, 0, "10350000"));
            QVERIFY(read(current, 1)); // The same history says the same to both.
            QCOMPARE(shown(former).profit, "350000");
            QCOMPARE(shown(former).state, DailySummary::State::Corrected);
            QVERIFY(!due(former));
            own.observations = {row};
            if (!complete)
                other.windows.clear(); // What is known about one account does not depend on the others.
            QVERIFY(read(current, 2));
            QCOMPARE(shown(former).closing, "10350000");
            QCOMPARE(shown(former).profit, matters ? "" : "350000");
            QCOMPARE(shown(former).deposit, matters ? "" : "0");
            QCOMPARE(shown(former).reason.contains(QStringLiteral("입출금 기록이 나중에 바뀌")), matters);
            QCOMPARE(due(former), matters); // Should those accounts be the connected ones again.
            Journal restored;
            QString error;
            QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
            QVERIFY(restored == book);
            if (row != deposit)
                continue;
            QVERIFY(read(former, 3, "10350000"));
            QCOMPARE(shown(former).profit, "50000");
            QCOMPARE(shown(former).state, DailySummary::State::Corrected);
            QVERIFY(read(current, 4));
            QCOMPARE(shown(former).profit, "50000");
        }

        // The report of a single account is still read, and is due again. So is any after a conversion into Earn.
        auto wallet = sample();
        wallet.registration.id = "fake-connection";
        book = {};
        own = transfersOf("fake-ledger", "binance", "usdm_futures", end - 1);
        other = transfersOf("fake-other", "binance", "spot", end - 1);
        EarnAccountState converted;
        converted.accountScope = "fake-other";
        converted.binding = "fake-binding";
        for (const auto source : {EarnSource::FlexibleSubscriptions, EarnSource::LockedSubscriptions,
                                  EarnSource::FlexibleRedemptions, EarnSource::LockedRedemptions})
            converted.windows.append({source, start, end - 1, end});
        earn = {converted};
        const auto spot = portfolioReport({{"fake-other", "fake-binding"}}, {});
        QVERIFY(read(wallet, 0, "10350000") && read(spot, 0) && read(current, 1));
        QCOMPARE(shown(wallet).profit, "350000");
        QCOMPARE(shown(spot).deposit, "0");
        QVERIFY(!due(wallet) && !due(spot));
        own.observations = {transfer(FlowSource::BinanceTransfers, from, late)};
        own.observations[0].record.type = "MAIN_UMFUTURE";
        QVERIFY(read(current, 2));
        QVERIFY(shown(wallet).profit.isEmpty() && due(wallet));
        QVERIFY(shown(spot).deposit == "0" && !due(spot));
        EarnObservation subscribed;
        subscribed.key = "synthetic-subscription";
        subscribed.record.source = EarnSource::FlexibleSubscriptions;
        subscribed.record.timeMs = from;
        subscribed.record.complete = true;
        earn[0].observations = {subscribed};
        QVERIFY(read(current, 3));
        QVERIFY(shown(spot).deposit.isEmpty() && due(spot));
    }
    void onlyTheMissingTransfersAreExplained() {
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/explained"));
        QVERIFY(v.create(password));
        Store store(v);
        QVERIFY(store.load());
        auto account = sample();
        account.members.insert("fake-ledger", "fake-binding");
        const auto now = start + 2 * dayMs + 20 * minuteMs;
        const auto hint = QStringLiteral("합성 안내: Earn 기록을 한 번 조회해 주세요.");
        Refresh::Inputs hooks;
        hooks.accounts = [&] { return QList<Account>{account}; };
        hooks.clock = [&] { return now; };
        hooks.evidence = [&](const Account&, QDate day) {
            auto data = evidence(day, "10350000");
            data.externalComplete = false;
            data.transferIssue = hint;
            if (day != base)
                data.snapshots = {balance(midnight(day), "10350000")}; // As the day before ended. No closing.
            return data;
        };
        Refresh refresh(v, store, nullptr, hooks);
        QSignalSpy done(&refresh, &Refresh::completed);
        auto seeded = store.journal();
        seeded.sync[account.scope] = advanceCursor({}, {base.addDays(-1), true}, now);
        QVERIFY(store.commit(seeded, store.generation()));
        refresh.setActive(true);
        for (const auto offset : {0, 1}) {
            refresh.check();
            QTRY_COMPARE(done.size(), offset + 1);
            const auto day = store.journal().days.value(reviewKey(base.addDays(offset), account.scope));
            QCOMPARE(day.flowIssue, hint);
            QVERIFY(day.issue.isEmpty());
            QCOMPARE(summarize(day).state, DailySummary::State::Insufficient);
            QCOMPARE(refresh.status().contains(hint), !offset); // The second closing is missing as well.
        }
        refresh.stop();

        // A statement completes either day. Only what is still missing is explained.
        auto book = store.journal();
        const auto statement = [&](QDate date, const QString& closing, const QString& deposit) {
            Day row;
            row.date = date;
            row.scope = row.flowScope = account.scope;
            row.currency = row.flowCurrency = "KRW";
            row.flowStart = midnight(date);
            row.flowEnd = midnight(date.addDays(1));
            row.closing = {closing, row.scope, "KRW", row.flowEnd, !closing.isEmpty()};
            row.netDeposit = deposit;
            row.flowsComplete = !deposit.isEmpty();
            book.statements[reviewKey(date, account.scope)] = row;
            return effectiveDay(book, date, account.scope);
        };
        const auto paid = statement(base, {}, "300000");
        QCOMPARE(summarize(paid).profit, "50000");
        QVERIFY(summarize(paid).reason.isEmpty() && paid.flowIssue.isEmpty());
        QCOMPARE(summarize(statement(base.addDays(1), "10400000", {})).reason, hint);
        Journal restored;
        QString error;
        QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
        QVERIFY(restored == book);
    }
    void aSettledDateIsReadAgainOnceItsTransfersCanArrive() {
        // One date in the middle is due again, whichever pass had settled it.
        const auto at = start + 3 * dayMs + 13 * hourMs;
        QJsonObject cursor;
        for (const auto offset : {0, 1, 2})
            cursor = advanceCursor(cursor, {base.addDays(offset), true}, at);
        QVERIFY(dueReports(at, cursor).pending.isEmpty());
        const Run middle{base.addDays(1), true};
        const auto reopened = reopenCursor(cursor, middle);
        QCOMPARE(dueReports(at, reopened).pending, QList<Run>{middle});
        QVERIFY(advanceCursor(reopened, middle, at) == cursor);
        const auto morning = start + dayMs + 9 * hourMs;
        const Run early{base, false};
        cursor = advanceCursor(advanceCursor({}, {base.addDays(-1), true}, morning), early, morning);
        QVERIFY(dueReports(morning, cursor).pending.isEmpty());
        QCOMPARE(dueReports(morning, reopenCursor(cursor, early)).pending, QList<Run>{early});

        // So is a date before the first automatic one. Those in between were never due and stay so.
        cursor = advanceCursor(advanceCursor({}, {base.addDays(1), true}, at), {base.addDays(2), true}, at);
        QVERIFY(dueReports(at, cursor).pending.isEmpty());
        for (const auto& known : {cursor, touchCursor({}, start + 3 * dayMs + hourMs)}) {
            const auto due = dueReports(at, known).pending;
            const Run old{base.addDays(-2), true};
            const auto extended = reopenCursor(known, old);
            QCOMPARE(dueReports(at, extended).pending, QList<Run>{old} + due);
            QCOMPARE(dueReports(at, advanceCursor(extended, old, at)).pending, due);
        }

        // The user confirms something by hand and asks again before the history has arrived.
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/reopened"));
        QVERIFY(v.create(password));
        Store store(v);
        QVERIFY(store.load());
        auto account = sample();
        account.members.insert("fake-ledger", "fake-binding");
        const auto now = start + dayMs + 13 * hourMs;
        qint64 tick = 1000000;
        int reads = 0;
        bool confirmed = false, arrived = false;
        Refresh::Inputs hooks;
        hooks.accounts = [&] { return QList<Account>{account}; };
        hooks.clock = [&] { return now; };
        hooks.steady = [&] { return tick; };
        hooks.evidence = [&](const Account&, QDate day) {
            ++reads;
            auto data = evidence(day, "10350000");
            data.externalComplete = arrived;
            data.transfersPending = confirmed && !arrived;
            if (!confirmed)
                data.transferIssue = QStringLiteral("합성 안내: 포켓 확인이 필요해요.");
            return data;
        };
        Refresh refresh(v, store, nullptr, hooks);
        auto seeded = store.journal();
        seeded.sync[account.scope] = advanceCursor({}, {base.addDays(-1), true}, now);
        QVERIFY(store.commit(seeded, store.generation()));
        const auto done = [&](int count) {
            return QTest::qWaitFor([&] { return !refresh.busy(); }, 5000) && reads == count;
        };
        const auto pending = [&] {
            return dueReports(now, store.journal().sync.value(account.scope).toObject()).pending.size();
        };
        refresh.setActive(true);
        refresh.check();
        QVERIFY(done(1));
        QCOMPARE(pending(), 0);
        QVERIFY(refresh.status().contains(QStringLiteral("포켓 확인")));
        confirmed = true;
        QVERIFY(refresh.request(base, account.scope));
        QVERIFY(done(2));
        QVERIFY(refresh.status().contains(QStringLiteral("2분 뒤 자동으로 다시 확인")));
        QCOMPARE(pending(), 1);
        arrived = true;
        tick += 2 * minuteMs;
        refresh.check();
        QVERIFY(done(3));
        QCOMPARE(pending(), 0);
        const auto day = summarize(store.journal().days.value(reviewKey(base, account.scope)));
        QCOMPARE(day.profit, "50000");
        QCOMPARE(day.state, DailySummary::State::Corrected);
        refresh.stop();
    }
    void transfersAreAwaitedWhateverElseIsMissing() {
        // Either the opening is unknown, or the user asked for a date before the first automatic one.
        for (const bool byHand : {false, true}) {
            QTemporaryDir dir;
            Vault v(dir.filePath("profile/awaited"));
            QVERIFY(v.create(password));
            Store store(v);
            QVERIFY(store.load());
            auto account = sample();
            account.members.insert("fake-ledger", "fake-binding");
            const auto now = byHand ? start + 3 * dayMs + 13 * hourMs : start + dayMs + 3 * minuteMs;
            qint64 tick = 1000000;
            int reads = 0;
            Refresh::Inputs hooks;
            hooks.accounts = [&] { return QList<Account>{account}; };
            hooks.clock = [&] { return now; };
            hooks.steady = [&] { return tick; };
            hooks.evidence = [&](const Account&, QDate day) {
                auto data = evidence(day, "10350000");
                if (!byHand)
                    data.snapshots.removeFirst();
                data.transfersPending = !reads++;
                data.externalComplete = !data.transfersPending;
                return data;
            };
            Refresh refresh(v, store, nullptr, hooks);
            const auto done = [&](int count) {
                return QTest::qWaitFor([&] { return !refresh.busy(); }, 5000) && reads == count;
            };
            auto seeded = store.journal();
            auto cursor = advanceCursor({}, {base.addDays(byHand ? 1 : -1), true}, now);
            if (byHand)
                cursor = advanceCursor(cursor, {base.addDays(2), true}, now);
            seeded.sync[account.scope] = cursor;
            QVERIFY(store.commit(seeded, store.generation()));
            refresh.setActive(true);
            refresh.check();
            QVERIFY(done(byHand ? 0 : 1));
            if (byHand)
                QVERIFY(refresh.request(base, account.scope));
            QVERIFY(done(1));
            QVERIFY(refresh.status().contains(QStringLiteral("2분 뒤 자동으로 다시 확인")));
            tick += 2 * minuteMs;
            refresh.check();
            QVERIFY(done(2));
            const auto day = summarize(store.journal().days.value(reviewKey(base, account.scope)));
            QCOMPARE(day.deposit, "300000");
            QCOMPARE(day.profit, byHand ? "50000" : "");
            tick += 2 * minuteMs;
            refresh.check();
            QVERIFY(done(2));
            refresh.stop();
        }
    }
    void bothDaysOfAMidnightHaveItsBalance() {
        const auto end = start + dayMs;
        const Run noon{base, true}, next{base.addDays(1), true};
        const auto account = sample();
        Journal book;
        QString error;
        const auto read = [&](const Run& run, const QList<AssetSnapshot>& rows) {
            auto data = evidence(run.date, "0");
            data.transfers.clear();
            data.snapshots = rows;
            for (const auto& row : rows)
                if (row.timeMs > end && row.timeMs < end + minuteMs)
                    data.requestedAfter.insert(row.id);
            const auto at = midnight(run.date.addDays(1)) + 12 * hourMs;
            return mergeHistory(book, account, run, {}, ledgerDay(run, data, at + dayMs), true, {}, &error);
        };
        const auto shown = [&](int offset) {
            return summarize(effectiveDay(book, base.addDays(offset), account.scope));
        };
        const auto opened = balance(start, "10000000"), closed = balance(end + dayMs, "10100000");
        QVERIFY(read(noon, {opened, balance(end - 5000, "10000000"), balance(end + 2000, "10000000")}));
        QVERIFY(read(next, {closed}));
        QCOMPARE(shown(1).profit, "100000");
        // One of the days learns what the exchange itself says about that moment.
        QVERIFY(read(noon, {opened, balance(end, "9700000")}));
        QCOMPARE(shown(1).opening, "9700000");
        QCOMPARE(shown(0).profit, "-300000");
        QCOMPARE(shown(1).profit, "400000");
        QVERIFY(read(next, {balance(end, "9800000"), closed}));
        QCOMPARE(shown(0).closing, "9800000");
        QCOMPARE(shown(0).profit, "-200000");
        QCOMPARE(shown(1).profit, "300000");
        for (const auto offset : {0, 1})
            QCOMPARE(shown(offset).state, DailySummary::State::Corrected);

        // The later day may be read first, while its midnight is still known. The earlier one ends with that.
        book = {};
        QVERIFY(read(next, {balance(end - 5000, "10000000"), balance(end + 2000, "10000000"), closed}));
        QVERIFY(read(noon, {opened}));
        QCOMPARE(shown(0).closing, "10000000");
        QCOMPARE(shown(0).profit, "0");

        // The statements of two days may contradict each other. Then neither profit can be trusted.
        const auto stated = [&](int offset, const QString& opening, const QString& closing) {
            Day row;
            row.date = base.addDays(offset);
            row.scope = row.flowScope = account.scope;
            row.currency = row.flowCurrency = "KRW";
            row.flowStart = midnight(row.date);
            row.flowEnd = midnight(row.date.addDays(1));
            row.opening = {opening, row.scope, "KRW", row.flowStart, true};
            row.closing = {closing, row.scope, "KRW", row.flowEnd, true};
            row.netDeposit = "0";
            row.flowsComplete = true;
            book.statements[reviewKey(row.date, account.scope)] = row;
        };
        book.days.clear();
        stated(0, "10000000", "9700000");
        QCOMPARE(shown(0).profit, "-300000");
        for (const auto* opening : {"10000000", "9700001", "9699999"}) {
            stated(1, opening, "10000000");
            QVERIFY(shown(0).profit.isEmpty() && shown(1).profit.isEmpty());
            QVERIFY(shown(0).reason.contains(QStringLiteral("다음 날 기초가 달라요")));
            QVERIFY(shown(1).reason.contains(QStringLiteral("전날 기말과 이날 기초가 달라요")));
        }
        // Some leave out what is below one won.
        for (const auto* opening : {"9700000.99", "9699999.01", "9700000"}) {
            stated(1, opening, "10000000");
            QCOMPARE(shown(0).profit, "-300000");
            QVERIFY(!shown(1).profit.isEmpty() && shown(1).reason.isEmpty());
        }
        // The same holds between a statement and what the app read itself.
        QVERIFY(read(noon, {opened, balance(end, "9700000.4")}));
        QCOMPARE(shown(0).profit, "-299999.6");
        QVERIFY(read(noon, {opened, balance(end, "9700001")}));
        QVERIFY(shown(0).profit.isEmpty());
    }
    void aDisputedMidnightWithholdsOnlyTheProfit() {
        // Two days of the diary, or two statements of an account, may disagree on the midnight between them.
        // Then neither profit can be trusted, but what is known about the deposits still is.
        const auto account = portfolioReport({{"fake-ledger", "fake-binding"}}, {});
        const QList<QDate> dates{base, base.addDays(1)};
        for (const auto& scope : {PersonalScope, account.scope}) {
            const bool personal = scope == PersonalScope;
            for (const auto* currency : {"KRW", "USDT"}) {
                if (!personal && currency == QByteArray("USDT"))
                    continue; // The value of an account is always in won.
                Journal book;
                QString error;
                if (!personal)
                    for (const auto& date : dates) {
                        Evidence data;
                        data.scope = scope;
                        data.bindings = account.members;
                        data.externalComplete = true;
                        data.transfers = {flow(midnight(date) + hourMs, "300000", "deposit/" + dateKey(date))};
                        const Run run{date, true};
                        QVERIFY(mergeHistory(book, account, run, {}, ledgerDay(run, data, start + 3 * dayMs), true, {},
                                             &error));
                    }
                const auto opened = [&](const QString& opening) {
                    Sheet sheet;
                    sheet.headers = QStringList{"날짜", "기초 평가액", "기말 평가액", "통화"};
                    sheet.rows = {{"2026-12-26", "10000000", "9700000", currency},
                                  {"2026-12-27", opening, "10000000", currency}};
                    if (personal) {
                        sheet.headers << "외부 순입금";
                        for (auto& row : sheet.rows)
                            row << "300000";
                    }
                    auto mapping = suggestMapping(sheet, book);
                    mapping.kind = ImportMapping::Kind::Daily;
                    mapping.scope = scope;
                    const auto result = previewImport(sheet, mapping, book);
                    return result.ready == 2 ? result.candidate : Journal{};
                };
                const auto check = [&](const QString& opening, bool agreed) {
                    const auto next = opened(opening);
                    QList<Day> days;
                    for (const auto& date : dates) {
                        days << effectiveDay(next, date, scope);
                        const auto sum = summarize(days.last());
                        QCOMPARE(sum.deposit, "300000");
                        QVERIFY(!sum.opening.isEmpty() && !sum.closing.isEmpty());
                        QCOMPARE(sum.profit.isEmpty(), !agreed);
                        QCOMPARE(sum.reason.isEmpty(), agreed);
                        QCOMPARE(sum.reason.contains(personal ? "두 날의 기록" : "두 날의 명세서"), !agreed);
                        QVERIFY(!withheld(days.last()));
                    }
                    const auto stats = statistics({}, next, scope, currency, start, start + 2 * dayMs);
                    QCOMPARE(stats.dailyProfit.size(), agreed ? 2 : 0);
                    QCOMPARE(stats.balances.size(), 2);
                    const auto out = exportDays(days, next, false);
                    for (const auto& row : out.rows) {
                        QCOMPARE(row.at(out.headers.indexOf("외부 순입금")), "300000");
                        QCOMPARE(row.at(out.headers.indexOf("손익")).isEmpty(), !agreed);
                    }
                    // Only the comparison says so. It is never stored.
                    Journal restored;
                    QVERIFY2(decodeJournal(encodeJournal(next), &restored, &error), qPrintable(error));
                    QVERIFY(restored == next);
                };
                check("9700000", true);
                check("9700000.004", true); // Less than any statement shows.
                check("9700000.4", currency == QByteArray("KRW"));
                check("10000000", false);
                if (QTest::currentTestFailed())
                    return;
            }
        }
        // A day whose own statement contradicts it is no different.
        auto known = evidence(base, "10350000");
        auto day = ledgerDay({base, true}, known, start + 2 * dayMs);
        QCOMPARE(summarize(day).profit, "50000");
        const auto stated = [&](const QString& closing, const QString& deposit, const QString& profit) {
            Day row;
            row.date = base;
            row.scope = row.flowScope = day.scope;
            row.currency = row.flowCurrency = "KRW";
            row.flowStart = start;
            row.flowEnd = start + dayMs;
            row.closing = {closing, row.scope, "KRW", row.flowEnd, !closing.isEmpty()};
            row.netDeposit = deposit;
            row.flowsComplete = !deposit.isEmpty();
            row.reportedPnl = profit;
            auto both = day;
            return completeWithStatement(both, row) ? DailySummary{} : summarize(both);
        };
        QCOMPARE(stated("10350000", "300000", "50000").reason, "");
        for (const auto& wrong : {stated("10360000", {}, {}), stated({}, {}, "60000")}) {
            QVERIFY(wrong.profit.isEmpty() &&
                    wrong.reason.contains(QStringLiteral("명세서와 자동 조회 값이 다릅니다")));
            QCOMPARE(wrong.deposit, "300000");
        }
        const auto other = stated("10350000", "200000", {});
        QVERIFY(other.profit.isEmpty() && other.deposit.isEmpty() && !other.reason.isEmpty());
        // What a statement adds may contradict its own profit.
        known.snapshots.removeLast();
        day = ledgerDay({base, true}, known, start + 2 * dayMs);
        const auto added = stated("10350000", {}, "60000");
        QVERIFY(added.profit.isEmpty() && added.reason.contains(QStringLiteral("보완 후 손익이 명세서와 달라요")));
        QCOMPARE(added.deposit, "300000");
    }
    void aClosingEstablishedAtMidnightSurvivesLaterReads() {
        const auto end = start + dayMs;
        const auto read = [&](qint64 before, qint64 after, const QString& value) {
            auto data = evidence(base, "0");
            data.snapshots = {balance(start, "10000000"), balance(end - before, value), balance(end + after, value)};
            data.requestedAfter.insert(data.snapshots.last().id);
            return data;
        };
        Journal book;
        QString error;
        const auto account = sample();
        const auto key = reviewKey(base, account.scope);
        const auto wide = ledgerDay({base, false}, read(90000, 60000, "10349000"), end + 2 * minuteMs);
        const auto tight = ledgerDay({base, false}, read(8000, 2000, "10350000"), end + 7 * minuteMs);
        QVERIFY(mergeHistory(book, account, {base, false}, {}, wide, true, {}, &error, false));
        QCOMPARE(book.days.value(key).closing.value, "10349000");
        QVERIFY(mergeHistory(book, account, {base, false}, {}, tight, true, {}, &error));
        QCOMPARE(book.days.value(key).closing.value, "10350000");
        // At noon only a balance read further away from midnight is left, or none.
        const auto noon = end + 12 * hourMs;
        for (const auto& data : {read(90000, 60000, "10349000"), read(DisplayFreshnessMs + 5, 1500, "1")}) {
            QVERIFY(
                mergeHistory(book, account, {base, true}, {}, ledgerDay({base, true}, data, noon), true, {}, &error));
            QCOMPARE(book.days.value(key).closing.value, "10350000");
            QCOMPARE(summarize(book.days.value(key)).state, DailySummary::State::Corrected);
        }
        // Another account never inherits it.
        auto stranger = account;
        stranger.scope = "another-report";
        auto other = ledgerDay({base.addDays(1), false}, evidence(base.addDays(1), "1"), end + 2 * dayMs);
        other.opening = {{}, stranger.scope, "KRW", end, false};
        other.scope = other.flowScope = other.closing.scope = stranger.scope;
        QVERIFY(mergeHistory(book, stranger, {base.addDays(1), false}, {}, other, true, {}, &error));
        QVERIFY(!book.days.value(reviewKey(base.addDays(1), stranger.scope)).opening.complete);
    }
    void seoulBoundariesLateNoonAndCatchup() {
        const auto at = start + dayMs;
        auto before = dueReports(at - 1, {});
        QCOMPARE(before.pending.last().date, base.addDays(-1));
        const auto first = dueReports(at, {});
        QCOMPARE(first.pending.size(), 2);
        QVERIFY(first.pending.first().correction && !first.pending.last().correction);
        QCOMPARE(first.nextBoundary, at + 12 * hourMs);
        auto cursor = advanceCursor({}, first.pending.first(), at);
        cursor = advanceCursor(cursor, first.pending.last(), at);
        QCOMPARE(dueReports(at + 12 * hourMs - 1, cursor).pending.size(), 0);
        auto noon = dueReports(at + 12 * hourMs, cursor);
        QCOMPARE(noon.pending.size(), 1);
        QCOMPARE(noon.pending.first().date, base);
        QVERIFY(noon.pending.first().correction);
        cursor = advanceCursor(cursor, noon.pending.first(), at + 12 * hourMs);
        QVERIFY(dueReports(at + 13 * hourMs, cursor).pending.isEmpty());
        const auto gap = dueReports(at + 4 * dayMs + 1, cursor);
        QCOMPARE(gap.pending.size(), 4);
        QCOMPARE(gap.pending.first().date, base.addDays(1));
        QVERIFY(gap.pending.first().correction);
        QVERIFY(!gap.pending.last().correction);
        const auto old = dueReports(at + 125 * dayMs, cursor);
        QVERIFY(old.issue.contains("명세서"));
        QVERIFY(old.pending.size() <= 93);
        const auto back = dueReports(at - 5 * dayMs, cursor);
        QVERIFY(back.pending.isEmpty() && !back.issue.isEmpty());
    }
    void entryAndRealizationAreDifferentPopulations() {
        const QList<Trade> trades{traded(35, 75, "-40000"), traded(95, 160, "10000"), traded(170, 190, "72000")};
        const auto band = statistics(trades, {}, "fake-report", "KRW", start + hourMs, start + 3 * hourMs);
        QCOMPARE(band.exited.total, "-30000");
        QCOMPARE(band.entered.total, "82000");
        QCOMPARE(band.entered.count, 2);
        QCOMPARE(band.exited.count, 2);
        const auto daily = statistics(trades, {}, "fake-report", "KRW", start, start + dayMs);
        QCOMPARE(daily.exited.total, "42000");
        QCOMPARE(daily.completed.total, "42000");
        QCOMPARE(daily.completed.average(), "14000");
        QCOMPARE(daily.completed.averageGain(), "41000");
        QCOMPARE(daily.completed.averageLoss(), "-40000");
        QCOMPARE(daily.completed.winRate(), "66.7%");
        Metric coin; // A result far below 0.000001 is still a result.
        coin.append("-0.0000005");
        QCOMPARE(coin.average(), "-0.0000005");
        QCOMPARE(coin.averageLoss(), "-0.0000005");
        for (const auto& net : {"0.0000008", "0.0000012"})
            coin.append(net);
        QCOMPARE(coin.average(), "0.0000005");
        QCOMPARE(coin.averageGain(), "0.000001");
        auto edges = trades;
        edges << traded(160, 180, "900") << traded(-1, 0, "10") << traded(1439, 1440, "17");
        QCOMPARE(statistics(edges, {}, "fake-report", "KRW", start + hourMs, start + 3 * hourMs).exited.total,
                 "-30000");
        QCOMPARE(statistics(edges, {}, "fake-report", "KRW", start, start + dayMs).exited.total, "42910");
        QCOMPARE(statistics(edges, {}, "fake-report", "KRW", start + dayMs, start + 2 * dayMs).exited.total, "17");
    }
    void splitFillsAndFundingCountOnce() {
        Journal j;
        Event f = fill("3", 65, "BUY", "1", "100");
        f.kind = Event::Kind::Funding;
        f.amount = "-2";
        f.cost.clear();
        auto fee = f;
        fee.kind = Event::Kind::Commission;
        fee.id = "event/income";
        fee.amount = "-1";
        fee.tradeRef = "1";
        for (const auto& e :
             QList<Event>{fill("1", 15, "BUY", "1", "100"), fill("2", 25, "BUY", "1", "120"), f, fee,
                          fill("4", 75, "SELL", "1", "130", "20"), fill("5", 180, "SELL", "1", "140", "30")})
            j.events[e.id] = e;
        QCOMPARE(checkIncome(j.events), QString{});
        const auto rows = projectTrades(j);
        QCOMPARE(rows.size(), 1);
        const auto t = rows.first();
        QCOMPARE(t.quantity, "2");
        QCOMPARE(t.entryPrice, "110");
        QCOMPARE(t.exitPrice, "135");
        QCOMPARE(t.cost, "4");
        QCOMPARE(t.pnl, "44");
        QCOMPARE(t.fills.size(), 4);
        QCOMPARE(t.realizations.size(), 3);
        const auto first = statistics(rows, j, "fake-report", "USDT", start, start + 2 * hourMs);
        QCOMPARE(first.unassignedFunding.count, 0);
        QVERIFY(tradeDescription(t).contains("펀딩비 -2 USDT"));
        auto early = f;
        early.id = "event/early";
        early.sourceId = "early";
        early.time = start + minuteMs;
        auto late = f;
        late.id = "event/late";
        late.sourceId = "late";
        late.time = start + dayMs;
        late.amount = "3";
        auto postings = j;
        postings.events[early.id] = early;
        postings.events[late.id] = late;
        const auto withFees = projectTrades(postings);
        QCOMPARE(withFees.size(), 1);
        QCOMPARE(withFees.first().pnl, QString("44"));
        const auto separate = statistics(withFees, postings, "fake-report", "USDT", start, start + dayMs);
        QCOMPARE(separate.unassignedFunding.count, 1);
        QCOMPARE(separate.unassignedFunding.total, QString("-2"));
        QCOMPARE(separate.exited.total, QString("44"));
        QCOMPARE(separate.completed.count, 1);
        const auto nextDay = statistics(withFees, postings, "fake-report", "USDT", start + dayMs, start + 2 * dayMs);
        QCOMPARE(nextDay.exited.count, 0);
        QCOMPARE(nextDay.completed.count, 0);
        QCOMPARE(nextDay.unassignedFunding.total, QString("3"));
        QCOMPARE(first.exited.total, "16");
        QCOMPARE(first.completed.count, 0);
        QCOMPARE(first.entered.total, "44");
        const auto last = statistics(rows, j, "fake-report", "USDT", start + 2 * hourMs, start + dayMs);
        QCOMPARE(last.exited.total, "28");
        QCOMPARE(last.completed.count, 1);
        QCOMPARE(last.completed.wins, 1);
        auto incomplete = j;
        incomplete.events["event/1"].costCurrency = "BNB";
        QVERIFY(projectTrades(incomplete).first().pnl.isEmpty());
        auto spot = fill("7", 90, "SELL", "1", "12");
        spot.market = "spot";
        spot.amount.clear();
        Journal unknown;
        unknown.events[spot.id] = spot;
        const auto sale = projectTrades(unknown).first();
        QVERIFY(sale.pnl.isEmpty() && !sale.exclusion.isEmpty());
    }
    void missingOrDisputedPostingsKeepSourcesButNeverInventNetProfit() {
        auto entry = fill("101", 5, "BUY", "2", "100");
        auto exit = fill("102", 55, "SELL", "2", "110", "20");
        entry.sourceType = exit.sourceType = "TRADE";
        const auto incomeRow = [](Event trade, const QString& id, Event::Kind kind, const QString& amount) {
            trade.kind = kind;
            trade.tradeRef = trade.sourceId;
            trade.sourceId = id;
            trade.id = "event/" + id;
            trade.amount = amount;
            trade.cost.clear();
            trade.costCurrency.clear();
            trade.sourceType = kind == Event::Kind::Commission ? "COMMISSION" : "REALIZED_PNL";
            return trade;
        };
        const auto first = incomeRow(entry, "201", Event::Kind::Commission, "-1");
        const auto last = incomeRow(exit, "202", Event::Kind::Commission, "-1");
        const auto gain = incomeRow(exit, "203", Event::Kind::Realized, "20");
        QMap<QString, Event> complete;
        for (const auto& row : {entry, exit, first, last, gain})
            complete.insert(row.id, row);
        QVERIFY(checkIncome(complete).isEmpty());
        Journal book;
        book.events = complete;
        const auto closed = projectTrades(book).first();
        QCOMPARE(closed.pnl, QString("18"));
        book.reviews[closed.id].memo = "FAKE_UNCHANGED_NOTE";
        book.reviews[closed.id].anchors = closed.fills;
        for (int fault = 0; fault < 5; ++fault) {
            auto invalid = book;
            if (fault == 0)
                invalid.events[first.id].amount = "-2";
            if (fault == 1)
                invalid.events.remove(last.id);
            if (fault == 2)
                invalid.events[gain.id].currency = "USDC";
            if (fault == 3)
                invalid.events[gain.id].scope = "another-account";
            if (fault == 4) {
                auto duplicate = first;
                duplicate.id = "event/999";
                duplicate.sourceId = "999";
                invalid.events.insert(duplicate.id, duplicate);
            }
            QVERIFY(!checkIncome(invalid.events).isEmpty());
            const auto projected = projectTrades(invalid);
            QCOMPARE(projected.size(), 1);
            QVERIFY(projected.first().pnl.isEmpty() && !projected.first().exclusion.isEmpty());
            const auto stats = statistics(projected, invalid, entry.scope, "USDT", start, start + dayMs);
            QCOMPARE(stats.completed.count, 0);
            QCOMPARE(stats.exited.count, 0);
            QCOMPARE(stats.entered.count, 0);
            QVERIFY(!stats.exclusions.isEmpty());
            QCOMPARE(invalid.reviews.value(closed.id).memo, QString("FAKE_UNCHANGED_NOTE"));
        }
        QString error;
        const auto day = ledgerDay({base, true}, evidence(base, "10348000"), start + 2 * dayMs);
        for (const auto& row : {first, exit}) {
            auto partial = complete;
            partial.remove(row.id);
            QVERIFY(mergeHistory(book, sample(), {base, true}, partial, day, false, {}, &error));
            QVERIFY(book.events == complete);
            QVERIFY(projectTrades(book).first().pnl.isEmpty());
            QCOMPARE(summarize(book.days.first()).state, DailySummary::State::Provisional);
            Journal restored;
            QVERIFY2(decodeJournal(encodeJournal(book), &restored, &error), qPrintable(error));
            QVERIFY(projectTrades(restored).first().pnl.isEmpty());
            QVERIFY(mergeHistory(book, sample(), {base, true}, complete, day, true, {}, &error));
            QCOMPARE(projectTrades(book).first().pnl, QString("18"));
            QCOMPARE(book.reviews.value(closed.id).memo, QString("FAKE_UNCHANGED_NOTE"));
        }
    }
    void hedgedLegsKeepTheirResultsWhenFundingHasNoSingleOwner() {
        const auto leg = [](Event e, const QString& position, const QString& fee = "1") {
            e.positionSide = position;
            e.cost = fee;
            return e;
        };
        auto funding = fill("4", 40, "BUY", "1", "100");
        funding.kind = Event::Kind::Funding;
        funding.amount = "-4";
        funding.cost.clear();
        Journal book;
        for (const auto& e : QList<Event>{leg(fill("1", 10, "BUY", "2", "100"), "LONG"),
                                          leg(fill("2", 20, "SELL", "2", "100"), "SHORT"),
                                          leg(fill("3", 30, "SELL", "1", "120", "20"), "LONG"), funding,
                                          leg(fill("5", 50, "SELL", "1", "80", "-20"), "LONG"),
                                          leg(fill("6", 60, "BUY", "2", "120", "-40"), "SHORT", "2")})
            book.events[e.id] = e;
        const auto trades = projectTrades(book);
        QCOMPARE(trades.size(), 2);
        const auto why = QStringLiteral("펀딩비를 특정 매매에 배분할 근거 부족");
        for (const auto& t : trades) {
            QVERIFY(t.closed && t.pnl.isEmpty());
            QCOMPARE(t.exclusion, why);
        }
        const auto stats = statistics(trades, book, "fake-report", "USDT", start, start + dayMs);
        QCOMPARE(stats.exited.count, 2);
        QCOMPARE(stats.exited.total, "-46");
        QCOMPARE(stats.dailyRealized.value(base), "-46");
        QCOMPARE(stats.unassignedFunding.total, "-4");
        QCOMPARE(stats.completed.count, 0);
        QCOMPARE(stats.exclusions.value(why), 2);
    }
    void positionsOpenedBeforeTheFirstReadNeverBecomeTrades() {
        // One contract bought at 90 before the first read, another at 100 after
        // it. The exchange closes both against its average of 95.
        auto journal = book({exact(fill("1", 10, "BUY", "1", "100")), exact(fill("2", 20, "SELL", "2", "110", "30")),
                             exact(fill("3", 30, "BUY", "1", "120")), exact(fill("4", 40, "SELL", "1", "130", "10"))});
        auto trades = projectTrades(journal);
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.first().pnl, QString("8"));
        QVERIFY(trades.last().pnl.isEmpty());
        QCOMPARE(trades.last().exclusion, earlier);
        QVERIFY(tradeDescription(trades.last()).contains("청산 손익 28 USDT"));
        QVERIFY(!tradeDescription(trades.first()).contains("청산 손익"));
        auto result = firstDay(journal);
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.wins, 1);
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        // What the exchange realized stays, less every fee.
        QCOMPARE(result.exited.total, QString("36"));

        // Five at 90 and one at 100, sold in two parts. Later trades are normal.
        journal =
            book({exact(fill("1", 10, "BUY", "1", "100")), exact(fill("2", 20, "SELL", "2", "110", "36.66666667")),
                  exact(fill("3", 30, "SELL", "4", "110", "73.33333333")), exact(fill("4", 40, "SELL", "1", "110")),
                  exact(fill("5", 50, "BUY", "1", "100", "10"))});
        result = firstDay(journal);
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.total, QString("8"));
        QCOMPARE(result.exited.total, QString("115"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}, {unopened, 1}}));

        // A fill that really turns the position keeps both trades.
        auto turn = exact(fill("2", 20, "SELL", "3", "110", "10"));
        turn.cost = "3";
        journal = book({exact(fill("1", 10, "BUY", "1", "100")), turn, exact(fill("3", 30, "BUY", "2", "100", "20"))});
        trades = projectTrades(journal);
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.first().pnl, QString("17"));
        QCOMPARE(trades.last().pnl, QString("8"));
        QVERIFY(firstDay(journal).exclusions.isEmpty());

        // A hedge leg cannot turn. Its realized amount is exact as well.
        auto open = exact(fill("1", 10, "BUY", "1", "100")), close = exact(fill("2", 20, "SELL", "2", "110", "30"));
        open.positionSide = close.positionSide = "LONG";
        journal = book({open, close});
        result = firstDay(journal);
        QCOMPARE(result.completed.count, 0);
        QCOMPARE(result.exited.total, QString("28"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));

        // OKX counts in contracts, but their size is always a power of ten. Any
        // other ratio shows that something else was closed as well.
        for (const bool reopened : {true, false}) {
            QList<Event> fills{swap(fill("1", 10, "BUY", "1", "100")), swap(fill("2", 20, "SELL", "2", "110", "0.3"))};
            if (reopened)
                fills << swap(fill("3", 30, "BUY", "1", "120")) << swap(fill("4", 40, "SELL", "1", "130", "0.1"));
            else
                fills << swap(fill("3", 30, "SELL", "4", "110", "0.7")) << swap(fill("4", 40, "SELL", "1", "110"))
                      << swap(fill("5", 50, "BUY", "1", "100", "0.1"));
            result = firstDay(book(fills));
            QCOMPARE(result.completed.count, 1);
            QCOMPARE(result.completed.total, QString("0.1"));
            QCOMPARE(result.exclusions,
                     reopened ? (QMap<QString, int>{{earlier, 1}}) : (QMap<QString, int>{{earlier, 1}, {unopened, 1}}));
            QCOMPARE(result.exited.total, QString(reopened ? "0.4" : "1.1"));
        }
        // The next trade starts where the earlier position ended. It is a win.
        result = firstDay(book(
            {swap(fill("1", 10, "BUY", "1", "100"), "0.05"), swap(fill("2", 20, "SELL", "2", "110", "0.3"), "0.05"),
             swap(fill("3", 30, "BUY", "1", "110"), "0.05"), swap(fill("4", 40, "SELL", "1", "130", "0.2"), "0.05")}));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.wins, 1);
        QCOMPARE(result.completed.total, QString("0.1"));
        QCOMPARE(result.exited.total, QString("0.3"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        // An amount that matches a contract size confirms the turn.
        trades = projectTrades(
            book({swap(fill("1", 10, "BUY", "1", "100")), swap(fill("2", 20, "SELL", "3", "110", "0.1"), "0.03"),
                  swap(fill("3", 30, "BUY", "2", "100", "0.2"))}));
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.first().pnl, QString("0.18"));
        QCOMPARE(trades.last().pnl, QString("0.09"));
        // A close on the wrong side of the known entry price has another basis.
        journal = book({swap(fill("1", 10, "BUY", "1", "100")), swap(fill("2", 20, "SELL", "1", "98", "0.04"))});
        QCOMPARE(projectTrades(journal).first().exclusion, earlier);
        // OKX also moves the entry price of a dated contract once a day.
        auto dated = journal;
        for (auto& e : dated.events) {
            e.market = "FUTURES";
            e.symbol = "BTC-USDT-270326";
        }
        QCOMPARE(projectTrades(dated).first().exclusion,
                 QStringLiteral("만기 선물 정산이나 조회 이전에 연 포지션 포함"));
    }
    void aTurnIsGivenUpWhenALaterFillContradictsIt() {
        // One at 110 before the first read and one at 100 after it. Both close at
        // 110, so the realized amount is exactly that of the known fill alone.
        const QList<Event> fills{
            exact(fill("1", 10, "BUY", "1", "100")), exact(paying(fill("2", 20, "SELL", "2", "110", "10"), "2")),
            exact(fill("3", 30, "BUY", "1", "110")), exact(fill("4", 40, "SELL", "1", "120", "10"))};
        auto result = firstDay(book(fills));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.wins, 1);
        QCOMPARE(result.completed.total, QString("8"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        QCOMPARE(result.exited.total, QString("15")); // 20 realized, less five in fees.
        // Until something contradicts it, the fill is taken for a turn.
        result = firstDay(book(fills.first(2)));
        QCOMPARE(result.completed.total, QString("8"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{QStringLiteral("미청산"), 1}}));

        // Funding in between had no position to belong to.
        auto funding = fill("5", 25, "BUY", "1", "100");
        funding.kind = Event::Kind::Funding;
        funding.sourceType = "FUNDING_FEE";
        funding.amount = "-0.5";
        funding.cost.clear();
        result = firstDay(book(fills + QList<Event>{funding}));
        QCOMPARE(result.completed.total, QString("8"));
        QCOMPARE(result.exited.total, QString("15"));
        QCOMPARE(result.unassignedFunding.count, 1);
        QCOMPARE(result.unassignedFunding.total, QString("-0.5"));

        // A close at the entry price tells nothing about the rest. Selling on
        // with a realized amount shows that the position was larger.
        result = firstDay(book({swap(fill("1", 10, "BUY", "1", "100")), swap(fill("2", 20, "SELL", "2", "100")),
                                swap(fill("3", 30, "SELL", "1", "110", "0.3"))}));
        QCOMPARE(result.completed.count, 0);
        QCOMPARE(result.exited.total, QString("0.3"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}, {unopened, 1}}));

        // A confirmed turn stays, whatever is missing after it.
        result = firstDay(
            book({exact(fill("1", 10, "BUY", "1", "100")), exact(paying(fill("2", 20, "SELL", "3", "110", "10"), "3")),
                  exact(fill("3", 30, "BUY", "1", "100", "10")), exact(fill("4", 40, "SELL", "1", "120", "25"))}));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.total, QString("8"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{QStringLiteral("청산 체결 미확인"), 1}, {unopened, 1}}));
    }
    void pricesThatCoincideNeverHideAnEarlierPosition() {
        const auto at = [](int id, const QString& side, const QString& qty, const QString& price,
                           const QString& realized = "0") {
            return exact(paying(fill(QString::number(id), id * 10, side, qty, price, realized), qty));
        };
        // Ten held at 100. Closes at that price say nothing until the last one.
        QList<Event> fills;
        for (int i = 0; i < 9; ++i)
            fills << at(2 * i + 1, "BUY", "1", "100") << at(2 * i + 2, "SELL", "2", "100");
        fills << at(19, "SELL", "1", "110", "10");
        auto result = firstDay(book(fills));
        QCOMPARE(result.completed.count, 0);
        QCOMPARE(result.exited.total, QString("-18"));
        result = firstDay(book(fills + QList<Event>{at(20, "BUY", "1", "110"), at(21, "SELL", "1", "120", "10")}));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.wins, 1);

        // Three held at 100. A second doubtful close follows before the first is settled.
        result = firstDay(book({at(1, "BUY", "1", "100"), at(2, "SELL", "2", "100"), at(3, "BUY", "2", "100"),
                                at(4, "SELL", "4", "110", "40")}));
        QCOMPARE(result.completed.count, 0);
        QCOMPARE(result.exited.total, QString("31"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 2}}));

        // One held at 100. The short that follows is opened at the same price, so
        // its first close fits a turned position as well.
        result = firstDay(book({at(1, "BUY", "1", "100"), at(2, "SELL", "2", "100"), at(3, "SELL", "1", "100"),
                                at(4, "BUY", "1", "90", "10"), at(5, "BUY", "1", "120")}));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.total, QString("8"));
        QCOMPARE(result.exited.total, QString("5"));

        // A hundredth of a coin a contract, and one contract held at 20. What it
        // earned makes the close look like one of a tenth of a coin.
        const QList<Event> coincidence{
            swap(fill("1", 10, "BUY", "1", "100"), "0.05"), swap(fill("2", 20, "SELL", "2", "110", "1"), "0.1"),
            swap(fill("3", 30, "BUY", "1", "110"), "0.05"), swap(fill("4", 40, "SELL", "1", "120", "0.1"), "0.05")};
        result = firstDay(book(coincidence));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.total, QString("0"));
        QCOMPARE(result.exited.total, QString("0.85"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        // The size is known from the other trades, before or after.
        const QList<Event> held{swap(fill("5", 50, "BUY", "1", "100")), swap(fill("6", 60, "SELL", "10", "110", "1")),
                                swap(fill("7", 70, "SELL", "1", "120")), swap(fill("8", 80, "BUY", "1", "110", "0.1"))};
        const QList<Event> plain{
            swap(fill("9", 90, "BUY", "1", "100")), swap(fill("10", 100, "SELL", "1", "110", "0.1")),
            swap(fill("11", 110, "BUY", "1", "100")), swap(fill("12", 120, "SELL", "1", "120", "0.2"))};
        result = firstDay(book(held + plain));
        QCOMPARE(result.completed.count, 3);
        QCOMPARE(result.completed.total, QString("0.4"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
    }
    void statementsKeepTheirSizeWhateverOneCloseSays() {
        const auto row = [](int id, const QString& side, const QString& qty, const QString& price,
                            const QString& realized = "0") {
            auto e = paying(fill(QString::number(id), id * 10, side, qty, price, realized), "0.1");
            e.provider = "bybit";
            return e;
        };
        // One held at 90 before the file begins. It earns at the entry price of
        // the known fill, which fits no size at all.
        const QList<Event> turned{row(4, "BUY", "1", "100"), row(5, "SELL", "2", "120", "20"),
                                  row(6, "BUY", "1", "110", "10")};
        auto result = firstDay(book(
            QList<Event>{row(1, "BUY", "1", "100"), row(2, "SELL", "1", "100", "5"), row(3, "SELL", "1", "100", "5")} +
            turned));
        QCOMPARE(result.completed.count, 2);
        QCOMPARE(result.completed.wins, 2);
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}, {unopened, 1}}));
        QCOMPARE(result.exited.total, QString("39.4")); // 40 realized, less six fees.
        // The first close looks like one of two units, a later one tells the size.
        result = firstDay(
            book({row(1, "BUY", "1", "100.01"), row(2, "SELL", "2", "110.01", "20"), row(3, "BUY", "1", "110.01"),
                  row(4, "SELL", "1", "130.02", "20.01"), row(5, "BUY", "1", "100.01"),
                  row(6, "SELL", "2", "120.01", "20"), row(7, "BUY", "1", "110.01", "10")}));
        QCOMPARE(result.completed.count, 3);
        QCOMPARE(result.completed.wins, 3);
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        // Amounts in another currency follow no size. They are taken as they are.
        result =
            firstDay(book({row(1, "BUY", "1", "100"), row(2, "SELL", "1", "110", "13905"), row(3, "BUY", "1", "100"),
                           row(4, "SELL", "2", "110", "14112"), row(5, "BUY", "1", "100", "14034")}));
        QCOMPARE(result.completed.count, 3);
        QVERIFY(result.exclusions.isEmpty());
        // Lots closed in the order they were opened: the first at its own price.
        result = firstDay(book({row(1, "BUY", "1", "100"), row(2, "SELL", "1", "104", "4"), row(3, "BUY", "1", "100"),
                                row(4, "BUY", "1", "120"), row(5, "SELL", "1", "100"), row(6, "SELL", "3", "130", "10"),
                                row(7, "BUY", "2", "120", "20")}));
        QCOMPARE(result.completed.count, 3);
        QCOMPARE(result.completed.wins, 3);
        QVERIFY(result.exclusions.isEmpty());
        QCOMPARE(result.exited.total, QString("33.3"));
    }
    void resultsAfterTheFeeCountItOnce() {
        const auto only = [](const QList<Event>& fills) {
            const auto trades = projectTrades(book(fills));
            return trades.size() == 1 ? trades.first().pnl + trades.first().exclusion : QString::number(trades.size());
        };
        const auto index = [](Event e) {
            e.provider = "CME";
            e.market = "futures";
            e.symbol = "ES";
            return e;
        };
        // Closes that earned just their own fee. Fifty a point, a small maker fee and a rebate.
        QCOMPARE(only({index(afterFee(fill("1", 10, "BUY", "1", "5000.25"), "100")),
                       index(afterFee(fill("2", 20, "SELL", "1", "5002.25"), "100"))}),
                 QString("-100"));
        QCOMPARE(only({afterFee(fill("1", 10, "BUY", "1", "60000"), "6"),
                       afterFee(fill("2", 20, "SELL", "1", "60006"), "6")}),
                 QString("-6"));
        QCOMPARE(
            only({afterFee(fill("1", 10, "BUY", "1", "100"), "-5"), afterFee(fill("2", 20, "SELL", "1", "95"), "-5")}),
            QString("5"));
        // The fee of a row covers both sides of a turn.
        const auto trades = projectTrades(
            book({afterFee(fill("1", 10, "BUY", "1", "100"), "10"), afterFee(fill("2", 20, "SELL", "2", "120"), "20"),
                  afterFee(fill("3", 30, "BUY", "1", "110"), "10")}));
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.last().pnl, QString("0"));
        QCOMPARE(trades.first().pnl, QString("-10"));
        // An opening may show its fee as a loss. A close at the entry price does as well.
        QCOMPARE(only({afterFee(fill("1", 10, "BUY", "1", "100", "-1"), "1"),
                       afterFee(fill("2", 20, "SELL", "1", "100", "-1"), "1")}),
                 QString("-2"));
        // A loss of twice the fee closed something that is not listed.
        auto result = firstDay(book({afterFee(fill("1", 10, "SELL", "1", "90", "-20"), "10")}));
        QCOMPARE(result.exited.total, QString("-20"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{unopened, 1}}));
        // Without that rule a row of zero earned nothing. It opened the other side.
        result = firstDay(
            book({paying(fill("1", 10, "BUY", "1", "100"), "10"), paying(fill("2", 20, "SELL", "1", "110"), "10")}));
        QCOMPARE(result.completed.count, 0);
        QVERIFY(result.exited.total.isEmpty());
        QCOMPARE(result.exclusions,
                 (QMap<QString, int>{{QStringLiteral("청산 체결 미확인"), 1}, {QStringLiteral("미청산"), 1}}));
        // Openings with zero show that a loss as large as the fee is a loss.
        result = firstDay(book({paying(fill("1", 10, "SELL", "1", "90", "-1"), "1"), fill("2", 20, "BUY", "1", "90")}));
        QCOMPARE(result.exited.total, QString("-2"));
    }
    void aLongHistoryIsGroupedInReasonableTime() {
        QList<Event> fills;
        const auto next = [&fills](const QString& side, const QString& qty, const QString& price,
                                   const QString& realized = "0") {
            auto e = exact(paying(fill(QString::number(100000 + fills.size()), 0, side, qty, price, realized), "0"));
            e.time = e.recorded = start + fills.size() * 1000;
            fills.append(e);
        };
        for (int i = 0; i < 1000; ++i) {
            next("BUY", "0.013", "60000.1");
            next("SELL", "0.013", "60010.1", "0.13");
        }
        // Closes at the entry price say nothing about the position. Every time
        // the last fill contradicts one of them, the next one looks like a turn.
        next("BUY", "1", "60000");
        next("SELL", "1002", "60000");
        for (int i = 0; i < 1000; ++i) {
            next("BUY", "1", "60000");
            next("SELL", "2", "60000");
        }
        next("BUY", "1", "60000", "5");
        QElapsedTimer timer;
        timer.start();
        const auto result = firstDay(book(fills));
        QVERIFY2(timer.elapsed() < 60000, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(result.completed.count, 1000);
        QCOMPARE(result.completed.wins, 1000);
        QCOMPARE(result.exited.total, QString("135"));
    }
    void contractsSettledInTheirCoinUseAHarmonicEntryPrice() {
        // 100 dollars a contract: 2,000 dollars for 15 BTC, sold for 14.28571429.
        const auto coin = [](Event e, const QString& symbol = "BTC-USD-SWAP") {
            e = swap(e);
            e.symbol = symbol;
            e.currency = e.costCurrency = "BTC";
            return e;
        };
        for (const auto& symbol : {QString("BTC-USD-SWAP"), QString("BTC-USD-270326")}) {
            const auto journal =
                book({coin(fill("1", 10, "BUY", "10", "100"), symbol), coin(fill("2", 20, "BUY", "10", "200"), symbol),
                      coin(fill("3", 30, "SELL", "20", "140", "0.71428571"), symbol)});
            const auto trades = projectTrades(journal);
            QCOMPARE(trades.size(), 1);
            QVERIFY2(trades.first().exclusion.isEmpty(), qPrintable(trades.first().exclusion));
            QCOMPARE(trades.first().pnl, QString("0.71428571"));
            QVERIFY(trades.first().entryPrice.startsWith("133.3333"));
            QCOMPARE(trades.first().exitPrice, QString("140"));
            QCOMPARE(firstDay(journal, "BTC").completed.wins, 1);
        }
        // A short earns when the coin falls, and a wrong amount is still noticed.
        auto trades = projectTrades(
            book({coin(fill("1", 10, "SELL", "10", "200")), coin(fill("2", 20, "BUY", "10", "100", "5"))}));
        QCOMPARE(trades.first().pnl, QString("5"));
        trades = projectTrades(
            book({coin(fill("1", 10, "SELL", "10", "200")), coin(fill("2", 20, "BUY", "10", "100", "3"))}));
        QCOMPARE(trades.first().exclusion, earlier);
        // Contracts settled in dollars are linear, whatever their name.
        auto linear = coin(fill("1", 10, "BUY", "10", "100"), "BTC-USD_UM-270326");
        auto exit = coin(fill("2", 20, "SELL", "10", "110", "1"), "BTC-USD_UM-270326");
        linear.currency = linear.costCurrency = exit.currency = exit.costCurrency = "USD";
        trades = projectTrades(book({linear, exit}));
        QCOMPARE(trades.first().pnl, QString("1"));
        QCOMPARE(trades.first().entryPrice, QString("100"));
    }
    void statementsAreTakenAsTheyAreUnlessTheQuantityIsInDoubt() {
        // The surplus realized 30 instead of 10: something older closed as well.
        auto result =
            firstDay(book({fill("1", 10, "BUY", "1", "100"), paying(fill("2", 20, "SELL", "2", "110", "30"), "2"),
                           fill("3", 30, "BUY", "1", "110"), fill("4", 40, "SELL", "1", "130", "20")}));
        QCOMPARE(result.completed.count, 1);
        QCOMPARE(result.completed.total, QString("18"));
        QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        QCOMPARE(result.exited.total, QString("45")); // 50 realized, less five in fees.
        // The same statement with a position that really turns.
        auto trades =
            projectTrades(book({fill("1", 10, "BUY", "1", "100"), paying(fill("2", 20, "SELL", "2", "110", "10"), "2"),
                                fill("3", 30, "BUY", "1", "100", "10")}));
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.first().pnl, QString("8"));
        QCOMPARE(trades.last().pnl, QString("8"));

        // An index future pays 50 a point. Its first plain close tells so, and
        // a later turn is measured with it.
        const auto index = [](QList<Event> more) {
            more = QList<Event>{fill("1", 10, "BUY", "1", "5000"), fill("2", 20, "SELL", "1", "5010", "500"),
                                fill("3", 30, "BUY", "1", "5000")} +
                   more;
            for (auto& e : more) {
                e.provider = "CME";
                e.market = "futures";
                e.symbol = "ES";
            }
            return book(more);
        };
        trades = projectTrades(
            index({paying(fill("4", 40, "SELL", "2", "5020", "1000"), "2"), fill("5", 50, "BUY", "1", "5010", "500")}));
        QCOMPARE(trades.size(), 3);
        QStringList results;
        for (const auto& t : std::as_const(trades))
            results << t.pnl + t.exclusion;
        QCOMPARE(results, (QStringList{"498", "998", "498"}));
        for (const auto& amount : {QString("2500"), QString("2000")}) { // 100 a point would be a power of ten.
            result = firstDay(index({paying(fill("4", 40, "SELL", "2", "5020", amount), "2")}));
            QCOMPARE(result.completed.count, 1);
            QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        }

        // An opening may show its fee as a loss.
        trades = projectTrades(book({fill("1", 10, "BUY", "1", "100", "-1"), fill("2", 20, "BUY", "1", "100", "-1"),
                                     fill("3", 30, "SELL", "2", "110", "20")}));
        QCOMPARE(trades.size(), 1);
        QCOMPARE(trades.first().pnl, QString("17"));
        // Without a fee there is no currency for it. Whole units hide a small gain.
        auto entry = paying(fill("1", 10, "BUY", "1", "100"), "0");
        auto exit = paying(fill("2", 20, "SELL", "1", "100.3"), "0");
        entry.costCurrency.clear();
        exit.costCurrency.clear();
        trades = projectTrades(book({entry, exit}));
        QCOMPARE(trades.size(), 1);
        QCOMPARE(trades.first().pnl, QString("0"));
    }
    void everyShortHistoryFromZeroIsGroupedExactly() {
        // All records of up to four fills that begin and end without a position,
        // as exchanges and statements write them.
        struct Style {
            QString provider, market, symbol, currency, source;
            double size, fee;
            bool inverse = false;
        };
        const QList<Style> styles{{"binance", "usdm_futures", "BTCUSDT", "USDT", "TRADE", 1, 0.1},
                                  {"okx", "SWAP", "BTC-USDT-SWAP", "USDT", "1", 0.01, 0.001},
                                  {"okx", "SWAP", "BTC-USD-SWAP", "BTC", "1", 100, 0.0001, true},
                                  {"bybit", "linear", "BTCUSDT", "USDT", "", 1, 0.1},
                                  {"CME", "futures", "ES", "USD", "", 50, 0.1},
                                  {"CME", "futures", "ES", "USD", NetOfFee, 50, 0.1}};
        const auto text = [](double value) { return number(QString::number(value, 'f', 8)); };
        for (const auto& style : styles) {
            int records = 0;
            for (int length = 2; length <= 4; ++length) {
                for (int index = 0; index < 1 << 3 * length; ++index) {
                    QList<Event> fills;
                    QStringList expected;
                    double open = 0, worth = 0, entryFees = 0, result = 0;
                    int first = 0;
                    for (int i = 0; i < length; ++i) {
                        const int code = index >> 3 * i & 7, side = code & 1 ? -1 : 1, quantity = code & 2 ? 2 : 1;
                        const double price = code & 4 ? 110.01 : 100.01, value = style.inverse ? 1 / price : price;
                        const double closed = open * side < 0 ? std::min<double>(quantity, std::abs(open)) : 0;
                        double gain = 0;
                        if (closed > 0) {
                            const double average = worth / std::abs(open);
                            gain = side * (style.inverse ? 1 : -1) * closed * (value - average) * style.size;
                            gain = std::round(gain * 1e8) / 1e8;
                            worth -= average * closed;
                            result += gain - closed * style.fee;
                            if (closed == std::abs(open))
                                expected << QString("%1-%2 %3").arg(first).arg(i).arg(result, 0, 'f', 5);
                        }
                        if (closed < quantity) {
                            if (open == 0 || closed > 0) {
                                first = i;
                                result = worth = 0;
                            }
                            worth += (quantity - closed) * value;
                            result -= (quantity - closed) * style.fee;
                        }
                        open += side * quantity;
                        const bool net = style.source == NetOfFee && closed > 0;
                        auto e = fill(QString::number(10 + i), i, side > 0 ? "BUY" : "SELL", QString::number(quantity),
                                      QString::number(price), text(net ? gain - quantity * style.fee : gain));
                        e.provider = style.provider;
                        e.market = style.market;
                        e.symbol = style.symbol;
                        e.sourceType = style.source;
                        e.currency = e.costCurrency = style.currency;
                        e.cost = text(quantity * style.fee);
                        fills << e;
                    }
                    if (open != 0)
                        continue;
                    ++records;
                    QStringList found;
                    const auto trades = projectTrades(book(fills));
                    for (auto t = trades.crbegin(); t != trades.crend(); ++t)
                        found << QString("%1-%2 %3")
                                     .arg((t->opened - start) / minuteMs)
                                     .arg((t->closed - start) / minuteMs)
                                     .arg(t->pnl.isEmpty() ? t->exclusion : QString::number(t->pnl.toDouble(), 'f', 5));
                    if (found != expected) {
                        QStringList rows{style.provider, style.source};
                        for (const auto& e : std::as_const(fills))
                            rows << e.side + e.quantity + "@" + e.price + "=" + e.amount;
                        QFAIL(qPrintable(rows.join(' ') + ": " + found.join(", ") + " not " + expected.join(", ")));
                    }
                }
            }
            QCOMPARE(records, 640);
        }
    }
    void aTurnTellsTheSizeOfAContract() {
        const auto index = [](Event e, const QString& symbol = "ES") {
            e.provider = "CME";
            e.market = "futures";
            e.symbol = symbol;
            e.currency = e.costCurrency = "USD";
            return e;
        };
        const auto results = [](const QList<Event>& fills) {
            QStringList out;
            const auto trades = projectTrades(book(fills));
            for (auto t = trades.crbegin(); t != trades.crend(); ++t)
                out << (t->closed && t->exclusion.isEmpty() ? t->pnl : t->exclusion + "?");
            return out;
        };
        // Fifty dollars a point. The only close that moved far enough also opened the other side.
        const auto entry = index(fill("1", 10, "BUY", "1", "5000"));
        const auto turn = index(paying(fill("2", 20, "SELL", "2", "5010", "500"), "2"));
        QCOMPARE(results({entry, turn, index(fill("3", 30, "BUY", "1", "5010"))}), (QStringList{"498", "-2"}));
        QCOMPARE(results({entry, turn, index(fill("3", 30, "BUY", "1", "5009", "50"))}), (QStringList{"498", "48"}));
        QCOMPARE(results({index(afterFee(fill("1", 10, "BUY", "1", "5000"), "1")),
                          index(afterFee(fill("2", 20, "SELL", "2", "5010", "498"), "2")),
                          index(afterFee(fill("3", 30, "BUY", "1", "5009", "49"), "1"))}),
                 (QStringList{"498", "48"}));
        // Closes that earned just their own fee, at whole prices and at 125,000 a point.
        QCOMPARE(results({index(afterFee(fill("1", 10, "BUY", "1", "5000"), "100")),
                          index(afterFee(fill("2", 20, "SELL", "1", "5002"), "100"))}),
                 QStringList{"-100"});
        QCOMPARE(results({index(afterFee(fill("1", 10, "BUY", "1", "1.1"), "6.25"), "6E"),
                          index(afterFee(fill("2", 20, "SELL", "1", "1.10005"), "6.25"), "6E")}),
                 QStringList{"-6.25"});
    }
    void aCoinResultTooSmallToShowStillClosesItsTrade() {
        // Ten dollars earned 0.000000003 BTC. The exchange shows eight digits.
        for (const auto& leg : {QString("NET"), QString("LONG")}) {
            QList<Event> fills{swap(fill("1", 10, "BUY", "0.1", "100000"), "0.0000005"),
                               swap(fill("2", 20, "SELL", "0.1", "100003"), "0.0000005")};
            for (auto& e : fills) {
                e.symbol = "BTC-USD-SWAP";
                e.currency = e.costCurrency = "BTC";
                e.positionSide = leg;
            }
            const auto result = firstDay(book(fills), "BTC");
            QCOMPARE(result.completed.count, 1);
            QCOMPARE(result.completed.losses, 1);
            QCOMPARE(result.exited.total, QString("-0.000001"));
            QVERIFY(result.exclusions.isEmpty());
        }
    }
    void fundingBetweenTwoTradesOfOneInstantBelongsToNeither() {
        // The two ledgers count separately, so their numbers tell no order.
        for (const auto& id : {QString("1"), QString("9999")}) {
            auto funding = fill(id, 20, "BUY", "1", "100");
            funding.kind = Event::Kind::Funding;
            funding.sourceType = "FUNDING_FEE";
            funding.amount = "-12";
            funding.cost.clear();
            const auto result = firstDay(book({exact(fill("10", 10, "BUY", "1", "100")),
                                               exact(paying(fill("11", 20, "SELL", "2", "110", "10"), "2")),
                                               exact(fill("12", 30, "BUY", "1", "100", "10")), funding}));
            QCOMPARE(result.completed.count, 0);
            QCOMPARE(result.exited.total, QString("16"));
            QCOMPARE(result.unassignedFunding.total, QString("-12"));
            QCOMPARE(result.exclusions,
                     (QMap<QString, int>{{QStringLiteral("펀딩비를 특정 매매에 배분할 근거 부족"), 2}}));
        }
    }
    void aLaterTurnSurvivesADoubtfulFirstOne() {
        // One held at 100 closes with the second fill. The third opens a short
        // that the fourth turns, as the last one proves.
        auto funding = fill("50", 45, "BUY", "1", "1");
        funding.kind = Event::Kind::Funding;
        funding.sourceType = "FUNDING_FEE";
        funding.amount = "-4";
        funding.cost.clear();
        const auto journal =
            book({exact(fill("1", 10, "BUY", "1", "100")), exact(paying(fill("2", 20, "SELL", "2", "100"), "2")),
                  exact(fill("3", 30, "SELL", "1", "100")), exact(paying(fill("4", 40, "BUY", "2", "100"), "2")),
                  funding, exact(fill("5", 50, "SELL", "1", "110", "10"))});
        const auto trades = projectTrades(journal);
        QCOMPARE(trades.size(), 3);
        QCOMPARE(trades[0].pnl, QString("4"));
        QCOMPARE(trades[1].pnl, QString("-2"));
        QCOMPARE(trades[2].exclusion, earlier);
        const auto result = firstDay(journal);
        QCOMPARE(result.exited.total, QString("-1"));
        QCOMPARE(result.unassignedFunding.count, 0);
    }
    void oneOddAmountDoesNotDecideTheSizeOfAContract() {
        // The daily settlement of a dated contract moved the entry price of the
        // last trade. Its amount looks like one of a contract ten times as large.
        const auto dated = [](int id, const QString& side, const QString& qty, const QString& price,
                              const QString& realized = "0") {
            auto e =
                swap(fill(QString::number(id), id * 10, side, qty, price, realized), qty == "1" ? "0.001" : "0.002");
            e.market = "FUTURES";
            e.symbol = "BTC-USDT-270326";
            return e;
        };
        const QList<Event> turns{dated(1, "BUY", "1", "100"), dated(2, "SELL", "2", "110", "0.1"),
                                 dated(3, "BUY", "2", "100", "0.1"), dated(4, "SELL", "2", "110", "0.1"),
                                 dated(5, "BUY", "1", "110")};
        auto journal =
            book(turns + QList<Event>{dated(6, "BUY", "1", "100"), dated(7, "SELL", "1", "101.23", "0.123")});
        auto result = firstDay(journal);
        QCOMPARE(result.completed.count, 4);
        QCOMPARE(result.completed.wins, 3);
        QCOMPARE(result.completed.total, QString("0.292"));
        QCOMPARE(result.exited.total, QString("0.413"));
        QCOMPARE(result.exclusions,
                 (QMap<QString, int>{{QStringLiteral("만기 선물 정산이나 조회 이전에 연 포지션 포함"), 1}}));
        journal.sync["fake-report"] =
            QJsonObject{{"missingSourceRows", QJsonObject{{dateKey(base), QJsonArray{"event/7"}}}}};
        result = firstDay(journal);
        QCOMPARE(result.completed.count, 4);
        QCOMPARE(result.exited.total, QString("0.292"));

        // The first close shows ten times what the other twelve do, with any
        // number of trades in between that tell nothing.
        for (const auto& source : {QString("1"), QString()}) {
            for (const int even : {0, 999}) {
                QList<Event> fills;
                const auto pair = [&](const QString& price, const QString& realized) {
                    for (const bool closes : {false, true}) {
                        auto e = swap(fill(QString::number(10000 + fills.size()), 0, closes ? "SELL" : "BUY", "1",
                                           closes ? price : "100", closes ? realized : "0"));
                        e.sourceType = source;
                        e.time = e.recorded = start + fills.size() * 1000;
                        fills << e;
                    }
                };
                pair("110", "1");
                for (int i = 0; i < even; ++i)
                    pair("100", "0");
                for (int i = 0; i < 12; ++i)
                    pair("110", "0.1");
                const auto counted = firstDay(book(fills));
                QCOMPARE(counted.completed.count, 13 + even);
                QCOMPARE(counted.completed.wins, 13);
                QCOMPARE(counted.completed.total, QString("2.2"));
            }
        }
    }
    void anOddLastAmountLeavesTheTradesBeforeIt() {
        // The same prices each time. A position from before the first read could
        // explain every amount, but only in a contract of another size.
        for (const auto& market : {QString("SWAP"), QString("FUTURES")}) {
            for (const int rounds : {1, 2, 5, 12}) {
                QList<Event> fills;
                for (int i = 0; i <= rounds; ++i)
                    for (const bool closes : {false, true}) {
                        auto e = swap(fill(QString::number(100 + fills.size()), int(fills.size()),
                                           closes ? "SELL" : "BUY", "1", closes ? "110" : "100",
                                           !closes       ? "0"
                                           : i == rounds ? "1"
                                                         : "0.1"));
                        e.market = market;
                        fills << e;
                    }
                const auto result = firstDay(book(fills));
                QCOMPARE(result.completed.count, rounds);
                QCOMPARE(result.completed.wins, rounds);
                QCOMPARE(result.completed.total, number(QString::number(rounds * 0.1)));
                QCOMPARE(result.exited.total, number(QString::number(rounds * 0.1 + 1)));
                QCOMPARE(result.exclusions.size(), 1);
                QCOMPARE(result.exclusions.first(), 1);
            }
        }
        // Really held before, in a contract of that other size.
        const auto trades = projectTrades(
            book({swap(fill("1", 10, "BUY", "1", "100")), swap(fill("2", 20, "SELL", "1", "110", "0.1")),
                  swap(fill("3", 30, "SELL", "2", "112", "4.2")), swap(fill("4", 40, "SELL", "3", "115", "15.3"))}));
        QCOMPARE(trades.size(), 3);
        for (const auto& trade : trades)
            QVERIFY(trade.pnl.isEmpty());
    }
    void aFillThatClosesAndOpensBelongsToTwoTrades() {
        // Three were bought at 100 before the first read. The second fill closes
        // the last two of them and opens one on the other side.
        const auto taken = [](int id, const QString& side, const QString& qty, const QString& price,
                              const QString& realized) {
            return exact(paying(fill(QString::number(id), id * 10, side, qty, price, realized), "0.0" + qty));
        };
        const auto turn = taken(2, "SELL", "3", "120", "40");
        auto journal = book({turn});
        for (const auto& trade : projectTrades(journal)) {
            auto& note = journal.reviews[trade.id];
            note.memo = "what was held before";
            note.strategy = "long";
            note.anchors = trade.fills;
        }
        QCOMPARE(journal.reviews.size(), 1);
        // The fills around it were read later.
        const auto notes = journal.reviews;
        journal = book({taken(1, "SELL", "1", "110", "10"), turn, taken(3, "BUY", "1", "110", "10")});
        journal.reviews = notes;
        const auto trades = projectTrades(journal);
        QCOMPARE(trades.size(), 3);
        QVERIFY(unlinkedReviews(journal, trades).isEmpty());
        const auto& next = trades.first();
        QCOMPARE(next.fills, (QStringList{"event/2", "event/3"}));
        QCOMPARE(next.pnl, QString("9.98"));
        QVERIFY(linkedReview(journal, next).empty());
        QCOMPARE(linkedReview(journal, trades.at(1)).memo, QString("what was held before"));
        auto& note = journal.reviews[next.id];
        note.strategy = "short";
        note.anchors = next.fills;
        const auto result = statistics(trades, journal, "fake-report", "USDT", start, start + dayMs);
        QCOMPARE(result.exited.total, QString("59.95"));
        QCOMPARE(result.groups["strategy"]["short"].total, QString("9.98"));
        QCOMPARE(result.groups["strategy"]["long"].count, 0);
        QVERIFY(unlinkedReviews(journal, trades).isEmpty());
        // Its opening turns up as well. The note is not taken for one of the short trade.
        journal = book({exact(paying(fill("0", 5, "BUY", "3", "100"), "0.03")), taken(1, "SELL", "1", "110", "10"),
                        turn, taken(3, "BUY", "1", "110", "10")});
        journal.reviews = notes;
        const auto complete = projectTrades(journal);
        QCOMPARE(complete.size(), 2);
        QCOMPARE(complete.first().id, next.id);
        QVERIFY(linkedReview(journal, complete.first()).empty());
        QCOMPARE(unlinkedReviews(journal, complete).size(), 1);
    }
    void aDisputedAmountDoesNotTellAnOpeningFromAClose() {
        // Two trades with exact closes. The ledger does not confirm the first
        // opening, whatever amount it lists.
        const auto paid = [](int id, int bought, const QString& price, int realized = 0) {
            const int quantity = std::abs(bought);
            return exact(paying(fill(QString::number(id), id * 10, bought > 0 ? "BUY" : "SELL",
                                     QString::number(quantity), price, QString::number(realized)),
                                number(QString::number(quantity * 0.01))));
        };
        const auto listing = [&](int opened, const QList<Event>& closes, const QString& amount) {
            auto journal = book(QList<Event>{paid(1, opened, "100")} + closes +
                                QList<Event>{paid(8, 1, "120"), paid(9, -1, "130", 10)});
            journal.events["event/1"].amount = amount;
            journal.events["event/81"].amount = "-0.2";
            return journal;
        };
        for (const auto& amount : {QString("0"), QString("5"), QString("-5")}) {
            // It is closed at once or in parts, each at ten more than it cost.
            for (const auto& parts : {QList<int>{1}, {2}, {1, 1}, {3}, {1, 2}, {10}, {1, 9}, {4, 5, 1}}) {
                QList<Event> closes;
                int opened = 0;
                for (const int part : parts) {
                    closes << paid(2 + int(closes.size()), -part, "110", 10 * part);
                    opened += part;
                }
                const auto journal = listing(opened, closes, amount);
                QCOMPARE(reconcileIncome(journal.events).disputedFills, QSet<QString>{"event/1"});
                const auto result = firstDay(journal);
                QCOMPARE(result.completed.count, 1);
                QCOMPARE(result.exited.total, QString("9.98"));
                QCOMPARE(result.exclusions, (QMap<QString, int>{{QStringLiteral("수익·비용 대조 필요"), 1}}));
            }
            // Or it is opened in parts and closed before the price has moved, so that no amount proves anything. The
            // quantities still match.
            for (const auto& parts : {QList<int>{1, 1}, {2, 1}, {1, 2, 3}}) {
                for (int doubtful = 1; doubtful <= parts.size(); ++doubtful) {
                    QList<Event> fills;
                    int opened = 0;
                    for (const int part : parts) {
                        fills << paid(1 + int(fills.size()), part, "100");
                        opened += part;
                    }
                    fills << paid(6, -1, "100") << paid(7, 1 - opened, "100") << paid(8, 1, "120")
                          << paid(9, -1, "130", 10);
                    auto journal = book(fills);
                    const auto id = QString::number(doubtful);
                    journal.events["event/" + id].amount = amount;
                    journal.events["event/8" + id].amount = "-0.2";
                    const auto result = firstDay(journal);
                    QCOMPARE(result.completed.count, 1);
                    QCOMPARE(result.exited.total, QString("9.98"));
                    QCOMPARE(result.exclusions, (QMap<QString, int>{{QStringLiteral("수익·비용 대조 필요"), 1}}));
                }
            }
            // Its close opens one on the other side.
            const auto result = firstDay(listing(2, {paid(2, -3, "110", 20), paid(3, 1, "100", 10)}, amount));
            QCOMPARE(result.completed.count, 2);
            QCOMPARE(result.exited.total, QString("19.96"));
            QCOMPARE(result.exclusions, (QMap<QString, int>{{QStringLiteral("수익·비용 대조 필요"), 1}}));
            // Or more is added to it after a part of it was closed.
            auto journal = book({paid(1, 2, "100"), paid(2, -1, "106", 6), paid(3, 1, "106"), paid(4, -1, "113", 10),
                                 paid(5, 1, "100"), paid(6, 1, "100")});
            journal.events["event/1"].amount = amount;
            journal.events["event/81"].amount = "-0.2";
            const auto open = projectTrades(journal);
            QCOMPARE(open.size(), 1);
            QCOMPARE(open.first().quantity, "5");
        }
        // Only two of three are closed. Then the amount is that of the third, which closed something older.
        const auto turned = firstDay(listing(3, {paid(2, -2, "110", 20)}, "5"));
        QCOMPARE(turned.completed.count, 1);
        QCOMPARE(turned.exited.total, QString("29.96"));
        struct Step {
            int bought;
            const char* price;
            int realized;
            bool disputed;
        };
        const auto told = [&](const QList<Step>& steps) {
            QList<Event> fills;
            for (const auto& step : steps)
                fills << paid(1 + int(fills.size()), step.bought, step.price, step.realized + step.disputed);
            auto journal = book(fills);
            for (qsizetype i = 0; i < steps.size(); ++i)
                journal.events["event/" + QString::number(i + 1)].amount = QString::number(steps.at(i).realized);
            QStringList trades;
            for (const auto& t : projectTrades(journal))
                trades << t.side + ' ' + t.quantity + (t.opened ? "" : " from before") + (t.closed ? "" : " open");
            trades.sort();
            return trades;
        };
        // With nothing else to tell, an amount still speaks for a close.
        QCOMPARE(told({{-1, "110", 10, true}}), QStringList{"SELL 1 from before"});
        QCOMPARE(told({{1, "100", 5, true}, {1, "100", 0, false}}), QStringList({"BUY 1 from before", "BUY 1 open"}));
        // Unless the quantities match to the end, also after it has turned.
        QCOMPARE(told({{1, "100", 5, true}, {-1, "100", 0, false}}), QStringList{"BUY 1"});
        QCOMPARE(told({{2, "110", -5, true}, {-3, "110", 0, false}, {1, "100", 10, false}}),
                 QStringList({"BUY 2", "SELL 1"}));
        QCOMPARE(told({{2, "90", 5, true}, {-3, "90", 0, false}, {3, "120", -30, false}, {-2, "90", -60, false}}),
                 QStringList({"BUY 2", "BUY 2", "SELL 1"}));
        // What matched once says nothing about the next one.
        QCOMPARE(told({{-1, "90", 10, true}, {3, "100", -10, false}, {-1, "120", 0, true}, {1, "120", 0, false}}),
                 QStringList({"BUY 3 open", "SELL 1"}));
        // Where only the fee is in doubt, the amount is known: the first one closed what was open before.
        auto journal = book({paid(1, 1, "100", 5), paid(2, 1, "100"), paid(3, -1, "100"), paid(4, -1, "100")});
        journal.events["event/81"].amount = "-0.2";
        const auto checked = reconcileIncome(journal.events);
        QCOMPARE(checked.disputedFills, QSet<QString>{"event/1"});
        QVERIFY(checked.disputedAmounts.isEmpty());
        const auto fee = firstDay(journal);
        QCOMPARE(fee.completed.count, 1);
        QCOMPARE(fee.exited.total, QString("-0.02"));
        journal.events["event/91"].amount = "4";
        QCOMPARE(reconcileIncome(journal.events).disputedAmounts, QSet<QString>{"event/1"});
        // Nor is that of two fills with one number.
        journal = book({paid(1, 1, "100"), paid(2, -1, "100")});
        auto again = journal.events.value("event/1");
        again.id = "event/1b";
        journal.events[again.id] = again;
        QCOMPARE(reconcileIncome(journal.events).disputedAmounts, (QSet<QString>{"event/1", "event/1b"}));
    }
    void theAveragePriceKeepsTheDigitsOfTinyPrices() {
        const auto coin = [](int id, const QString& side, const QString& price) {
            auto e = fill(QString::number(id), id, side, "2000000", price);
            e.market = "spot";
            return e;
        };
        for (const auto& price : {QString("0.0000000000125"), QString("0.0000000000000000001")}) {
            const auto trades = projectTrades(book({coin(1, "BUY", price), coin(2, "SELL", price)}));
            QCOMPARE(trades.size(), 1);
            QCOMPARE(trades.first().entryPrice, price);
            QCOMPARE(trades.first().exitPrice, price);
            QString error;
            QVERIFY2(validTrade(trades.first(), &error), qPrintable(error));
        }
    }
    void aTurnTellsTheMostThatIsLeftOpen() {
        // One was held before the first fill, which closes it and opens the other side with the rest. That is the most
        // a later fill can close, so the last one opens something as well.
        const auto taken = [](int id, const QString& side, const QString& qty, const QString& price,
                              const QString& realized = "0") {
            return paying(fill(QString::number(id), id * 10, side, qty, price, realized), "0.0" + qty);
        };
        const auto check = [](const Journal& journal, const QString& left, const QString& total) {
            QStringList open;
            for (const auto& trade : projectTrades(journal))
                if (!trade.closed)
                    open << trade.side + ' ' + trade.quantity;
            QCOMPARE(open, QStringList{left});
            QCOMPARE(firstDay(journal).exited.total, total);
        };
        check(book({exact(taken(1, "SELL", "3", "110")), exact(taken(2, "BUY", "1", "100", "10")),
                    exact(taken(3, "BUY", "5", "110")), exact(taken(4, "SELL", "5", "100", "-40"))}),
              "SELL 1", "-30.13");
        // The rows of a file, which also shows the end of the trade that the second fill opened.
        check(book({taken(1, "SELL", "2", "100", "-10"), taken(2, "BUY", "2", "100"),
                    taken(3, "SELL", "1", "110", "10"), taken(4, "SELL", "2", "110")}),
              "SELL 2", "-0.05");
        // Where fills are missing, as before the third one here, more can be open again.
        check(book({exact(taken(1, "SELL", "3", "100", "-10")), exact(taken(2, "BUY", "2", "90", "20")),
                    exact(taken(3, "SELL", "1", "100", "-10")), exact(taken(4, "SELL", "5", "97", "-26"))}),
              "SELL 3", "-26.08");
    }
    void aLossAsLargeAsItsFeeIsRealized() {
        // Before fees a loss of one, and a fee of one beside it. The entry is not listed.
        const auto close = fill("1", 10, "SELL", "1", "90", "-1");
        for (const auto& fills : {QList<Event>{close}, QList<Event>{close, fill("2", 20, "BUY", "1", "90")}}) {
            const auto result = firstDay(book(fills));
            QCOMPARE(result.completed.count, 0);
            QCOMPARE(result.exited.total, QString("-2"));
            QCOMPARE(result.exclusions.value(unopened), 1);
        }
        // Where openings list their fee as a loss, so does a close at the entry price.
        const auto trades =
            projectTrades(book({fill("1", 10, "BUY", "1", "100", "-1"), fill("2", 20, "SELL", "1", "100", "-1"),
                                fill("3", 30, "BUY", "1", "100", "-1"), fill("4", 40, "SELL", "1", "110", "10")}));
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.last().pnl, QString("-2"));
        QCOMPARE(trades.first().pnl, QString("8"));
    }
    void missingFillsWithdrawOnlyTheTradesAroundThem() {
        for (const auto& leg : {QString("BOTH"), QString("LONG")}) {
            const auto at = [&](int id, const QString& side, const QString& qty, const QString& price,
                                const QString& realized = "0") {
                auto e = exact(paying(fill(QString::number(id), id * 10, side, qty, price, realized), qty));
                e.positionSide = leg;
                return e;
            };
            const QList<Event> before{at(1, "BUY", "1", "90"), at(2, "SELL", "1", "95", "5")};
            // The close of the second position is missing. The third is complete.
            auto result = firstDay(book(before + QList<Event>{at(3, "BUY", "2", "104"), at(5, "BUY", "1", "100"),
                                                              at(6, "SELL", "1", "120", "20")}));
            QCOMPARE(result.completed.count, 2);
            QCOMPARE(result.completed.total, QString("21"));
            QCOMPARE(result.exclusions, (QMap<QString, int>{{QStringLiteral("청산 체결 미확인"), 1}}));
            // One closed and another opened out of sight. What follows is complete again.
            result = firstDay(book(before + QList<Event>{at(3, "BUY", "1", "104"), at(6, "SELL", "1", "120", "19"),
                                                         at(7, "BUY", "1", "110"), at(8, "SELL", "1", "115", "5"),
                                                         at(9, "BUY", "1", "111"), at(10, "SELL", "1", "117", "6")}));
            QCOMPARE(result.completed.count, 3);
            QCOMPARE(result.completed.total, QString("10"));
            QCOMPARE(result.exited.total, QString("27"));
            QCOMPARE(result.exclusions, (QMap<QString, int>{{earlier, 1}}));
        }
    }
    void anUnverifiedFillOrPostingWithdrawsOnlyWhatDependsOnIt() {
        // The first close alone is exact, but its trade ends in a fee that has
        // no price in the settlement currency.
        Journal foreign;
        auto last = fill("3", 180, "SELL", "1", "120", "20");
        last.cost = "0.01";
        last.costCurrency = "BNB";
        for (const auto& e : {fill("1", 15, "BUY", "2", "100"), fill("2", 60, "SELL", "1", "110", "10"), last})
            foreign.events[e.id] = e;
        const auto unpriced = projectTrades(foreign);
        QCOMPARE(unpriced.size(), 1);
        QVERIFY(unpriced.first().pnl.isEmpty());
        QCOMPARE(unpriced.first().realizations.size(), 2);
        for (const auto& [from, until] :
             QList<std::pair<qint64, qint64>>{{start, start + dayMs}, {start + hourMs / 2, start + 2 * hourMs}}) {
            const auto stats = statistics(unpriced, foreign, "fake-report", "USDT", from, until);
            QCOMPARE(stats.exited.count, 0);
            QVERIFY(stats.exited.total.isEmpty() && stats.dailyRealized.isEmpty());
            QCOMPARE(stats.exclusions.size(), 1);
            QCOMPARE(stats.exclusions.first(), 1);
        }

        // Selling more than was bought leaves the basis of every part unknown.
        Journal oversold;
        for (auto e : {fill("11", 12, "BUY", "2", "100"), fill("12", 16, "SELL", "1", "110"),
                       fill("13", 20, "SELL", "2", "120")}) {
            e.market = "SPOT";
            e.provider = "okx";
            e.symbol = "BTC-USDT";
            e.positionSide = "NET";
            e.amount.clear();
            oversold.events[e.id] = e;
        }
        const auto sold = projectTrades(oversold);
        QCOMPARE(sold.size(), 1);
        QVERIFY(sold.first().pnl.isEmpty());
        QCOMPARE(statistics(sold, oversold, "fake-report", "USDT", start, start + dayMs).exited.count, 0);

        // A funding row that vanished from a later read is not a fill. The exact
        // closes stay, only the result after funding is withheld.
        Journal gap;
        auto funding = fill("22", 30, "BUY", "1", "100");
        funding.kind = Event::Kind::Funding;
        funding.amount = "-2";
        funding.cost.clear();
        for (const auto& e : {fill("21", 15, "BUY", "1", "100"), funding, fill("23", 60, "SELL", "1", "110", "10")})
            gap.events[e.id] = e;
        gap.sync["fake-report"] =
            QJsonObject{{"missingSourceRows", QJsonObject{{dateKey(base), QJsonArray{funding.id}}}}};
        const auto unsettled = projectTrades(gap);
        QCOMPARE(unsettled.size(), 1);
        QVERIFY(unsettled.first().pnl.isEmpty());
        const auto kept = statistics(unsettled, gap, "fake-report", "USDT", start, start + dayMs);
        QCOMPARE(kept.exited.total, "8");
        QCOMPARE(kept.unassignedFunding.count, 0);
        QCOMPARE(kept.completed.count, 0);
        QCOMPARE(kept.exclusions.value(QStringLiteral("이전 펀딩 자료 재확인 필요")), 1);
    }
    void spotBaseFeeAdjustsInventoryWithoutChangingTheRawFill() {
        Journal j;
        auto buy = fill("11", 12, "BUY", "1", "100"), sell = fill("12", 16, "SELL", "0.999", "110");
        for (auto* e : {&buy, &sell}) {
            e->market = "SPOT";
            e->provider = "okx";
            e->symbol = "BTC-USDT";
            e->amount.clear();
        }
        buy.costCurrency = "BTC";
        buy.cost = "0.001";
        sell.cost = "0.1";
        j.events[buy.id] = buy;
        j.events[sell.id] = sell;
        const auto projected = projectTrades(j);
        QCOMPARE(projected.size(), 1);
        QCOMPARE(projected.first().closed, sell.time);
        QCOMPARE(projected.first().pnl, "9.79");
        QCOMPARE(projected.first().cost, "0.2");
        QCOMPARE(j.events.value(buy.id).quantity, "1");
        QCOMPARE(j.events.value(buy.id).costCurrency, "BTC");
        j.events[sell.id].quantity = "2";
        const auto mismatch = projectTrades(j);
        QVERIFY(mismatch.first().pnl.isEmpty());
        QVERIFY(statistics(mismatch, j, "fake-report", "USDT", start, start + dayMs).exited.total.isEmpty());
    }
    void protocolKeepsIdsFeesAndPages() {
        const auto binance = sample();
        Query q{Operation::ReportIncome, {}, {}, {}, {}, start, start + dayMs};
        auto page = historyResponse(binance, q, body({income(start, "COMMISSION", "-0.5")}));
        QCOMPARE(page.result, Page::Result::Complete);
        QCOMPARE(page.events.first().sourceId, "9988123456789012345");
        QCOMPARE(page.events.first().amount, "-0.5");
        q.operation = Operation::FillHistory;
        q.symbol = "BTCUSDT";
        const auto original = binanceTrade(start, "9007199254740993");
        page = historyResponse(binance, q, body({original, original}));
        QCOMPARE(page.events.size(), 1);
        QCOMPARE(page.events.first().cost, "1");
        QCOMPARE(page.events.first().sourceId, "9007199254740993");
        auto other = original;
        other["commission"] = "0.5";
        QCOMPARE(historyResponse(binance, q, body({original, other})).result, Page::Result::Error);
        QCOMPARE(historyResponse(binance, q, body({binanceTrade(start + dayMs, "99")})).result, Page::Result::Error);
        QJsonArray rows;
        for (int n = 0; n < 1000; ++n)
            rows.append(binanceTrade(start + 20, QString::number(n + 1)));
        page = historyResponse(binance, q, body(rows));
        QCOMPARE(page.result, Page::Result::Split);
        auto split = continueQuery(q, page);
        QCOMPARE(split.size(), 2);
        QCOMPARE(split.first().first, start);
        QCOMPARE(split.first().until, split.last().first);
        QCOMPARE(split.last().until, start + dayMs);
        q.first = start + 20;
        q.until = q.first + 1;
        QCOMPARE(historyResponse(binance, q, body(rows)).result, Page::Result::Error);
        auto okx = sample("okx");
        Query oq{Operation::FillHistory, {}, "SWAP", {}, {}, start, start + dayMs};
        rows = {};
        for (int i = 0; i < 100; ++i)
            rows.append(okxTrade(900 - i));
        page = historyResponse(okx, oq, body(rows, true));
        QCOMPARE(page.result, Page::Result::Next);
        QCOMPARE(page.after, "801");
        QCOMPARE(page.events.size(), 100);
        QCOMPARE(page.events.first().cost, "0.05");
        QCOMPARE(page.events.first().time, start + 17);
        QCOMPARE(page.events.first().recorded, start + 28);
        QCOMPARE(page.events.first().amount, "4.2");
        auto more = continueQuery(oq, page).first();
        QCOMPARE(more.after, "801");
        QCOMPARE(historyResponse(okx, more, body(rows, true)).result, Page::Result::Error);
        auto rebate = okxTrade(799);
        rebate["fee"] = "0.02";
        QCOMPARE(historyResponse(okx, more, body({rebate}, true)).events.first().cost, "-0.02");
        rebate["instType"] = "MARGIN";
        QCOMPARE(historyResponse(okx, more, body({rebate}, true)).result, Page::Result::Error);
        oq.operation = Operation::FundingHistory;
        oq.subtype = "173";
        QJsonObject funding{{"instType", "SWAP"},
                            {"instId", "BTC-USDT-SWAP"},
                            {"billId", "999"},
                            {"ccy", "USDT"},
                            {"ts", QString::number(start + 77)},
                            {"pnl", "-3.5"},
                            {"balChg", "-3.5"},
                            {"subType", "173"}};
        auto funded = historyResponse(okx, oq, body({funding}, true));
        QCOMPARE(funded.result, Page::Result::Complete);
        QCOMPARE(funded.events.first().amount, "-3.5");
        funding["pnl"] = "3.5";
        QCOMPARE(historyResponse(okx, oq, body({funding}, true)).result, Page::Result::Error);
    }
    void okxRowsMayOmitWhatDoesNotApply() {
        auto account = sample("okx");
        account.markets = {"SWAP"};
        auto spot = account;
        spot.registration.market = "spot";
        spot.markets = {"SPOT"};
        const Query spotFills{Operation::FillHistory, {}, "SPOT", {}, {}, start, start + dayMs};
        auto row = okxFillRow("SPOT", "BTC-USDT", 31, start + 5, start + 9, "buy", "", "", "0", "");
        const auto page = historyResponse(spot, spotFills, body({row}, true));
        QCOMPARE(page.result, Page::Result::Complete);
        QCOMPARE(page.events.first().positionSide, "NET");
        QCOMPARE(page.events.first().cost, "0");
        QCOMPARE(page.events.first().costCurrency, "USDT");
        row["fee"] = "-0.1"; // A fee without its currency cannot be deducted.
        QCOMPARE(historyResponse(spot, spotFills, body({row}, true)).result, Page::Result::Error);
        const Query swapFills{Operation::FillHistory, {}, "SWAP", {}, {}, start, start + dayMs};
        const auto unsided = okxFillRow("SWAP", "BTC-USDT-SWAP", 32, start + 5, start + 9, "buy", "");
        QCOMPARE(historyResponse(account, swapFills, body({unsided}, true)).result, Page::Result::Error);

        // Isolated margin changes the position balance and leaves the account at zero.
        const Query fundings{Operation::FundingHistory, {}, "SWAP", "173", {}, start, start + dayMs};
        auto isolated = okxFundingRow(33, start + 7, "173", "-3.5");
        isolated["balChg"] = "0";
        isolated["posBalChg"] = "-3.50";
        QCOMPARE(historyResponse(account, fundings, body({isolated}, true)).events.first().amount, "-3.5");
        isolated["posBalChg"] = "-3.4";
        QCOMPARE(historyResponse(account, fundings, body({isolated}, true)).result, Page::Result::Error);
    }
    void voluntarySymbolsCannotChangeTheRequestShape() {
        QStringList out;
        QVERIFY(extraReadSymbols("ETHUSDC, BTCUSDT  ETHUSDC, BTCUSDT_261225", &out));
        QCOMPARE(out, QStringList({"BTCUSDT", "BTCUSDT_261225", "ETHUSDC"}));
        for (const auto& bad : QStringList{"BTCUSDT&limit=10", "BTCUSDT/USDT", "BTCUSD", "USDT", "BTCUSDT_2026",
                                           "API_KEY = DO_NOT_SEND", "X\nPRIVATE", "BTCUSDT?mode=write"}) {
            QVERIFY(!extraReadSymbols(bad, &out));
            QVERIFY(out.isEmpty());
        }
        QStringList many;
        for (int i = 0; i < 33; ++i)
            many.append(QString("TEST%1USDT").arg(i));
        QVERIFY(!extraReadSymbols(many.join(","), &out));
        QVERIFY(extraReadSymbols({}, &out));
        QVERIFY(out.isEmpty());
    }
    void readerStopsForLockCooldownAndAuth() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic"));
        const auto account = registered(vault);
        QVERIFY(!account.binding.isEmpty());
        FakeHistory network;
        HistoryReader reader(vault, &network, nullptr, [&] { return network.now; });
        QSignalSpy finished(&reader, &HistoryReader::finished);
        QVERIFY(reader.start(account, base));
        QVERIFY(!reader.start(account, base));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().first().toBool());
        QCOMPARE(reader.events().size(), 2);
        QCOMPARE(network.sent, QList<Operation>({Operation::Time, Operation::ReportIncome, Operation::FillHistory}));
        network.limited = true;
        QVERIFY(reader.start(account, base));
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(!finished.last().first().toBool());
        QVERIFY(reader.events().isEmpty());
        QVERIFY(reader.retryAfterMs() >= 180000);
        network.limited = false;
        network.unauthorized = true;
        QVERIFY(reader.start(account, base));
        QTRY_COMPARE(finished.size(), 3);
        QVERIFY(reader.needsPermission());
        QVERIFY(!reader.message().contains("FAKE_PRIVATE"));
        network.unauthorized = false;
        network.hold = true;
        network.last = 0;
        QVERIFY(reader.start(account, base));
        QTRY_VERIFY(network.last != 0);
        vault.lock();
        QVERIFY(!reader.busy());
        QVERIFY(reader.events().isEmpty());
        emit network.finished(network.last, body({binanceTrade(start, "101")}));
        QCOMPARE(finished.size(), 3);
        QVERIFY(reader.events().isEmpty());
        QVERIFY(!reader.start(account, base));
        QVERIFY(vault.unlock(password));
        auto wrong = account;
        wrong.binding = "different";
        network.hold = false;
        QVERIFY(reader.start(wrong, base));
        QTRY_COMPARE(finished.size(), 4);
        QVERIFY(!finished.last().first().toBool());
        QCOMPARE(network.sent.last(), Operation::Time);
    }
    void postingsBelongToTheDayOfTheirFill() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/postings"));
        const auto account = registered(vault);
        QVERIFY(!account.binding.isEmpty());
        const auto end = start + dayMs;
        // One fill in the last millisecond, with both postings after midnight.
        auto trade = binanceTrade(end - 1, "101", "SELL");
        trade["realizedPnl"] = "20";
        const QList<QJsonObject> late{posting(end + 2, "COMMISSION", "-1", "101", 1),
                                      posting(end + 2, "REALIZED_PNL", "20", "101", 2)};
        struct Case {
            FakeLedger net;
            std::unique_ptr<HistoryReader> reader;
            std::unique_ptr<QSignalSpy> done;
        };
        // Every reader paces its own requests, so they can run side by side.
        std::array<Case, 7> cases;
        auto& [today, tomorrow, stray, midday, quiet, early, eve] = cases;
        for (auto* c : {&today, &tomorrow}) {
            c->net.trades = {trade};
            c->net.postings = late;
        }
        tomorrow.net.now = stray.net.now = end + dayMs + 15 * minuteMs;
        stray.net.postings = {posting(end + 2, "COMMISSION", "-1", "555", 3)};
        midday.net.postings = {posting(start + 9 * hourMs, "COMMISSION", "-1", "555", 4)};
        // The first fill of a new symbol, with its fee stamped before midnight.
        for (auto* c : {&early, &eve}) {
            auto opening = binanceTrade(start + 5, "301");
            opening["symbol"] = "SOLUSDT";
            c->net.trades = {opening};
            c->net.postings = {posting(start - 5, "COMMISSION", "-1", "301", 5, "SOLUSDT")};
        }
        for (auto& c : cases) {
            c.reader = std::make_unique<HistoryReader>(vault, &c.net, nullptr, [&c] { return c.net.now; });
            c.done = std::make_unique<QSignalSpy>(c.reader.get(), &HistoryReader::finished);
            QVERIFY(c.reader->start(account, &c == &tomorrow || &c == &stray ? base.addDays(1)
                                             : &c == &eve                    ? base.addDays(-1)
                                                                             : base));
        }
        for (auto& c : cases) {
            QTRY_COMPARE_WITH_TIMEOUT(c.done->size(), 1, 15000);
            QVERIFY(c.done->first().first().toBool());
        }
        // The symbol was known only from the late postings.
        QCOMPARE(today.reader->queriedSymbols(), QStringList{"BTCUSDT"});
        QVERIFY(today.reader->allSymbolsKnown());
        QVERIFY(today.reader->message().isEmpty());
        QCOMPARE(today.reader->events().size(), 3);
        for (const auto& e : today.reader->events()) {
            QCOMPARE(e.time, end - 1);
            QCOMPARE(e.recorded, e.kind == Event::Kind::Fill ? end - 1 : end + 2);
        }
        QVERIFY(!today.net.calls.isEmpty());
        QCOMPARE(today.net.calls.first().to, end + minuteMs - 1);
        QCOMPARE(today.net.calls.size(), 2);
        // The next day must not list them a second time.
        QVERIFY(tomorrow.reader->events().isEmpty());
        QVERIFY(tomorrow.reader->allSymbolsKnown() && tomorrow.reader->message().isEmpty());
        // Without any fill, the row next to midnight is reported but not filed.
        QVERIFY(stray.reader->events().isEmpty());
        QVERIFY(!stray.reader->allSymbolsKnown() && !stray.reader->message().isEmpty());
        QCOMPARE(midday.reader->events().size(), 1);
        QVERIFY(!midday.reader->allSymbolsKnown() && !midday.reader->message().isEmpty());
        // A day without any trade is a complete read.
        QVERIFY(quiet.reader->events().isEmpty() && quiet.reader->queriedSymbols().isEmpty());
        QVERIFY(quiet.reader->allSymbolsKnown() && quiet.reader->message().isEmpty());
        QCOMPARE(quiet.net.calls.size(), 1);
        QCOMPARE(early.reader->queriedSymbols(), QStringList{"SOLUSDT"});
        QVERIFY(early.reader->allSymbolsKnown() && early.reader->message().isEmpty());
        QCOMPARE(early.reader->events().size(), 2);
        for (const auto& e : early.reader->events())
            QCOMPARE(e.time, start + 5);
        QCOMPARE(early.net.calls.size(), 2);
        QVERIFY(eve.reader->events().isEmpty() && eve.reader->allSymbolsKnown() && eve.reader->message().isEmpty());
    }
    void theExchangeClockDecidesWhatCanBeAsked() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/server-clock"));
        const auto account = registered(vault);
        QVERIFY(!account.binding.isEmpty());
        const auto end = start + dayMs;
        struct Case {
            qint64 server, device;
            FakeLedger net = {};
            std::unique_ptr<HistoryReader> reader = {};
            std::unique_ptr<QSignalSpy> done = {};
        };
        std::array<Case, 4> cases{
            Case{end + 30000, end + 33000}, // This computer runs three seconds ahead.
            Case{end - 400, end},           // Midnight here, not yet at the exchange.
            Case{end - 90000, end},
            Case{end + 10 * minuteMs, end + 10 * minuteMs - 3000},
        };
        for (auto& c : cases) {
            c.net.now = c.server;
            c.reader = std::make_unique<HistoryReader>(vault, &c.net, nullptr, [&c] { return c.device; });
            c.done = std::make_unique<QSignalSpy>(c.reader.get(), &HistoryReader::finished);
            QVERIFY(c.reader->start(account, base));
        }
        for (auto& c : cases)
            QTRY_COMPARE_WITH_TIMEOUT(c.done->size(), 1, 8000);
        for (const int index : {0, 1, 3}) {
            QVERIFY(cases[index].done->first().first().toBool());
            QCOMPARE(cases[index].net.calls.size(), 1);
            QCOMPARE(cases[index].net.calls.first().from, start - minuteMs);
        }
        QCOMPARE(cases[0].net.calls.first().to, end + 30000 - 2001);
        QCOMPARE(cases[1].net.calls.first().to, end - 1);
        QCOMPARE(cases[3].net.calls.first().to, end + minuteMs - 1);
        QVERIFY(!cases[2].done->first().first().toBool());
        QVERIFY(cases[2].net.calls.isEmpty());
        QVERIFY(cases[2].reader->retryAfterMs() > 80000);
        QVERIFY(!cases[2].reader->needsPermission());
    }
    void clockJumpWhileLoadingDoesNotAdvanceTheCursor() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/clock"));
        QVERIFY(vault.create(password));
        Store store(vault);
        QVERIFY(store.load());
        const auto revision = store.generation();
        const auto prior = store.journal();
        for (const auto jump : {qint64(15 * dayMs), qint64(-minuteMs), qint64(-dayMs)}) {
            auto now = start + dayMs + 12 * hourMs + 500;
            auto aggregate = sample();
            aggregate.members.insert("fake-ledger", "fake-binding");
            Refresh::Inputs hooks;
            hooks.clock = [&] { return now; };
            hooks.accounts = [&] { return QList<Account>{aggregate}; };
            hooks.evidence = [&](const Account&, QDate day) {
                now += jump;
                return evidence(day, "10348000");
            };
            Refresh refresh(vault, store, nullptr, hooks);
            QSignalSpy done(&refresh, &Refresh::completed);
            refresh.setActive(true);
            QVERIFY(refresh.request(base, aggregate.scope));
            QTRY_COMPARE(done.size(), 1);
            QVERIFY(!done.first().at(1).toBool());
            QVERIFY(refresh.status().contains("시계"));
            QVERIFY(store.journal() == prior);
            QCOMPARE(store.generation(), revision);
            refresh.stop();
        }
    }
    void midnightAndNoonUseLatestJournalAndDoNotDoubleRun() {
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/calendar"));
        auto account = registered(v);
        QVERIFY(!account.binding.isEmpty());
        Store store(v);
        QVERIFY(store.load());
        FakeHistory net;
        net.noTrades = true;
        account.symbols = {"BTCUSDT"};
        Refresh::Inputs hooks;
        hooks.transport = &net;
        hooks.accounts = [&] { return QList<Account>{account}; };
        hooks.clock = [&] { return net.now; };
        hooks.evidence = [&](const Account&, QDate day) {
            return evidence(day, net.now < start + dayMs + 12 * hourMs ? "10350000" : "10348000");
        };
        Refresh refresh(v, store, nullptr, hooks);
        const auto key = reviewKey(base, account.scope);
        auto initial = store.journal();
        auto settings = advanceCursor({}, {base.addDays(-1), true}, net.now);
        settings["extraSymbols"] = "ETHUSDC, BTCUSDT";
        initial.sync[account.scope] = settings;
        initial.reviews[key].memo = "저장한 복기";
        QVERIFY(store.commit(initial, store.generation()));
        QSignalSpy done(&refresh, &Refresh::completed);
        refresh.setActive(true);
        refresh.check();
        QVERIFY(refresh.busy());
        QVERIFY(refresh.request(base, account.scope));
        QVERIFY(!refresh.request(base.addDays(-1), account.scope));
        auto edited = store.journal();
        edited.reviews[key].memo = "조회 중 수정한 복기";
        QVERIFY(store.commit(edited, store.generation()));
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(done.first()[1].toBool());
        QCOMPARE(net.queried, QStringList({"BTCUSDT", "ETHUSDC"}));
        const auto recorded = store.journal().sync.value(account.scope).toObject().value("queriedSymbols").toObject();
        QCOMPARE(recorded.value(dateKey(base)).toArray(), QJsonArray::fromStringList(net.queried));
        QCOMPARE(summarize(store.journal().days.value(key)).profit, "50000");
        QCOMPARE(summarize(store.journal().days.value(key)).state, DailySummary::State::Provisional);
        refresh.check();
        QVERIFY(!refresh.busy());
        const auto sent = net.sent.size();
        v.lock();
        net.now = start + dayMs + 12 * hourMs;
        refresh.check();
        QCOMPARE(net.sent.size(), sent);
        QVERIFY(v.unlock(password));
        refresh.check();
        QTRY_COMPARE(done.size(), 2);
        QVERIFY(done.last()[1].toBool());
        const auto corrected = summarize(store.journal().days.value(key));
        QCOMPARE(corrected.profit, "48000");
        QCOMPARE(corrected.state, DailySummary::State::Corrected);
        QCOMPARE(store.journal().reviews.value(key).memo, "조회 중 수정한 복기");
        const auto prior = store.journal();
        const auto revision = store.generation();
        QVERIFY(refresh.request(base, account.scope));
        QTRY_COMPARE(done.size(), 3);
        QVERIFY(prior == store.journal());
        QCOMPARE(revision, store.generation());
        refresh.check();
        QVERIFY(!refresh.busy());
        QVERIFY(!refresh.request(base.addDays(-125)));
        QVERIFY(refresh.status().contains("명세서"));
        refresh.stop();
        QVERIFY(!refresh.request(base));
    }
    void unfinishedDaysAreReadAgainAndThenAccepted() {
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/again"));
        QVERIFY(v.create(password));
        Store store(v);
        QVERIFY(store.load());
        auto account = sample(); // Without a history of its own, only the evidence decides.
        account.members.insert("fake-ledger", "fake-binding");
        const auto now = start + 2 * dayMs + 20 * minuteMs;
        qint64 tick = 1000000;
        QMap<QDate, int> reads;
        QDate unfinished = base;
        Refresh::Inputs hooks;
        hooks.accounts = [&] { return QList<Account>{account}; };
        hooks.clock = [&] { return now; };
        hooks.steady = [&] { return tick; };
        hooks.evidence = [&](const Account&, QDate day) {
            ++reads[day];
            auto data = evidence(day, "10350000");
            data.externalComplete = day != unfinished;
            data.transfersPending = day == unfinished;
            return data;
        };
        Refresh refresh(v, store, nullptr, hooks);
        auto seeded = store.journal();
        seeded.sync[account.scope] = advanceCursor({}, {base.addDays(-1), true}, now);
        QVERIFY(store.commit(seeded, store.generation()));
        const auto pending = [&] {
            return dueReports(now, store.journal().sync.value(account.scope).toObject()).pending.size();
        };
        const auto checked = [&](QDate day, int count) {
            refresh.check();
            return QTest::qWaitFor([&] { return !refresh.busy(); }, 5000) && reads.value(day) == count;
        };
        QCOMPARE(pending(), 2);
        refresh.setActive(true);
        QVERIFY(checked(base, 1));
        QVERIFY(refresh.status().contains(QStringLiteral("2분 뒤 자동으로 다시 확인")));
        QCOMPARE(pending(), 2);
        // The later date does not wait for the earlier one.
        QVERIFY(checked(base.addDays(1), 1));
        QCOMPARE(pending(), 1);
        QCOMPARE(reads.value(base), 1);
        int count = 1;
        for (const auto pause : {2, 5, 15, 60}) {
            tick += pause * minuteMs - 1;
            QVERIFY(checked(base, count));
            ++tick;
            QVERIFY(checked(base, ++count));
        }
        // After the last pause the day stays incomplete instead of repeating forever.
        QCOMPARE(pending(), 0);
        QVERIFY(!refresh.status().contains(QStringLiteral("자동으로 다시")));
        QVERIFY(summarize(store.journal().days.value(reviewKey(base, account.scope))).deposit.isEmpty());
        tick += dayMs;
        QVERIFY(checked(base, count));
        QCOMPARE(reads.value(base.addDays(1)), 1);
        refresh.stop();

        // Once the missing part arrives, the next read is the last one.
        auto again = store.journal();
        again.sync[account.scope] = advanceCursor({}, {base.addDays(-1), true}, now);
        QVERIFY(store.commit(again, store.generation()));
        reads.clear();
        refresh.setActive(true);
        QVERIFY(checked(base, 1));
        QVERIFY(checked(base.addDays(1), 1));
        unfinished = {};
        tick += 2 * minuteMs;
        QVERIFY(checked(base, 2));
        QCOMPARE(pending(), 0);
        QCOMPARE(summarize(store.journal().days.value(reviewKey(base, account.scope))).profit, "50000");
        refresh.stop();
    }
    void aFailingDateDoesNotHoldBackLaterOnes() {
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/failing"));
        const auto account = registered(v);
        QVERIFY(!account.binding.isEmpty());
        Store store(v);
        QVERIFY(store.load());
        FakeLedger net;
        net.now = start + 2 * dayMs + 20 * minuteMs;
        net.broken = {start - minuteMs}; // The ledger is read from a minute before the day.
        qint64 tick = 1000000;
        Refresh::Inputs hooks;
        hooks.transport = &net;
        hooks.accounts = [&] { return QList<Account>{account}; };
        hooks.clock = [&] { return net.now; };
        hooks.steady = [&] { return tick; };
        hooks.evidence = [](const Account&, QDate day) { return evidence(day, "10350000"); };
        Refresh refresh(v, store, nullptr, hooks);
        QSignalSpy done(&refresh, &Refresh::completed);
        auto seeded = store.journal();
        seeded.sync[account.scope] = advanceCursor({}, {base.addDays(-1), true}, net.now);
        QVERIFY(store.commit(seeded, store.generation()));
        refresh.setActive(true);
        for (int n = 1; n <= 2; ++n) {
            refresh.check();
            QTRY_COMPARE(done.size(), n);
            QCOMPARE(done.last().at(0).toDate(), base);
            QVERIFY(!done.last().at(1).toBool());
            refresh.check();
            QVERIFY(!refresh.busy()); // The account rests first.
            tick += minuteMs;
        }
        refresh.check();
        QTRY_COMPARE(done.size(), 3);
        QCOMPARE(done.last().at(0).toDate(), base.addDays(1));
        QVERIFY(done.last().at(1).toBool());
        refresh.stop();
    }
    void anUnsettledReadKeepsTheDateDue() {
        Journal book;
        QString error;
        const auto at = start + dayMs + minuteMs;
        const Run run{base, false};
        const auto day = ledgerDay(run, evidence(base, "10350000"), at);
        QVERIFY(mergeHistory(book, sample(), run, {}, day, false, {}, &error, false));
        auto cursor = book.sync.value("fake-report").toObject();
        QCOMPARE(cursor.value("lastRead").toInteger(), at);
        QVERIFY(!cursor.contains("checks") && !cursor.contains("through"));
        QVERIFY(dueReports(at, cursor).pending.contains(run));
        QVERIFY(mergeHistory(book, sample(), run, {}, day, false, {}, &error));
        cursor = book.sync.value("fake-report").toObject();
        QVERIFY(!dueReports(at, cursor).pending.contains(run));
        QVERIFY(dueReports(start + dayMs + 12 * hourMs, cursor).pending.contains(Run{base, true}));
    }
    void portfolioUsesOnlyItsVerifiedMarketsAndNeverSumsTheirCloses() {
        const auto bind = [](Account& a) {
            const auto& r = a.registration;
            a.scope = idFor("account", {r.provider, r.environment, r.region, r.market, a.ledgerScope});
        };
        auto usd = sample();
        bind(usd);
        auto swap = sample("okx");
        swap.ledgerScope = "unified";
        swap.binding = "swap-key";
        bind(swap);
        auto spot = swap;
        spot.registration.market = "spot";
        spot.binding = "spot-key";
        bind(spot);
        auto unrelated = usd;
        unrelated.ledgerScope = "unrelated";
        bind(unrelated);
        auto wrongBinding = usd;
        wrongBinding.binding = "not-this-wallet";
        auto forbidden = swap;
        forbidden.registration.region = "eea";
        bind(forbidden);
        auto writable = spot;
        writable.registration.readOnly = false;
        auto mistakenId = spot;
        mistakenId.scope = unrelated.scope;
        const QMap<QString, QString> balances{{usd.ledgerScope, usd.binding}, {spot.ledgerScope, spot.binding}};
        const auto total = portfolioReport(balances, {swap, spot, usd, unrelated, forbidden, mistakenId, spot});
        QCOMPARE(total.members.size(), 2);
        QCOMPARE(total.tradeScopes.size(), 3);
        QVERIFY(total.tradeScopes.contains(spot.scope) && total.tradeScopes.contains(swap.scope));
        QVERIFY(total.tradeScopes.contains(usd.scope));
        QVERIFY(!total.tradeScopes.contains(unrelated.scope) && !total.tradeScopes.contains(forbidden.scope));
        QVERIFY(portfolioReport(balances, {writable, wrongBinding, forbidden, mistakenId}).tradeScopes.isEmpty());
        usd.registration.alias = "NAME_CHANGED";
        QCOMPARE(portfolioReport(balances, {usd, swap, spot}).scope, total.scope);
        QVERIFY(portfolioReport(balances, {spot, usd}).scope != total.scope);
        QVERIFY(portfolioReport({}, {usd}).scope.isEmpty());

        auto proof = evidence(base, "10348000");
        proof.scope = total.scope;
        proof.bindings = balances;
        const auto closingTime = midnight(base.addDays(1));
        for (const auto time : {start, closingTime}) {
            auto unified = balance(time, "0", spot.ledgerScope);
            unified.id.prepend("unified-");
            unified.provider = "okx";
            unified.market = "okx_unified";
            unified.connectionBinding = spot.binding;
            proof.snapshots.append(unified);
        }
        const auto run = Run{base, true};
        const auto close = ledgerDay(run, proof, closingTime + 12 * hourMs);
        Journal book;
        QVERIFY(mergeHistory(book, total, run, {}, close, true, {}, nullptr));
        auto first = traded(10, 22, "14");
        first.scope = usd.scope;
        auto second = traded(11, 35, "-4");
        second.scope = swap.scope;
        auto excluded = traded(12, 36, "900");
        excluded.scope = unrelated.scope;
        auto typed = traded(13, 37, "800");
        typed.scope = PersonalScope;
        auto anotherCurrency = traded(14, 38, "20");
        anotherCurrency.currency = "USDT";
        anotherCurrency.scope = spot.scope;
        for (const auto& t : {first, second, excluded, typed, anotherCurrency})
            book.trades.insert(t.id, t);
        QCOMPARE(summarize(effectiveDay(book, base, total.scope)).state, DailySummary::State::Provisional);
        for (const auto& account : {usd, spot, swap}) {
            Day member = close;
            member.scope = member.flowScope = member.opening.scope = member.closing.scope = account.scope;
            QVERIFY(mergeHistory(book, account, run, {}, member, true, {}, nullptr));
        }
        QCOMPARE(summarize(effectiveDay(book, base, total.scope)).state, DailySummary::State::Corrected);
        auto fee = fill("extra-fee", 5, "BUY", "1", "1");
        fee.kind = Event::Kind::Funding;
        fee.scope = swap.scope;
        fee.currency = "KRW";
        fee.amount = "-2";
        book.events[fee.id] = fee;
        auto withdrawn = fee;
        withdrawn.id = "event/withdrawn";
        withdrawn.amount = "777";
        book.events[withdrawn.id] = withdrawn;
        book.sync[swap.scope] =
            QJsonObject{{"missingSourceRows", QJsonObject{{dateKey(base), QJsonArray{withdrawn.id}}}}};
        QCOMPARE(summarize(effectiveDay(book, base, total.scope)).state, DailySummary::State::Provisional);
        const auto stats = statistics(book.trades.values(), book, total.scope, "KRW", start, closingTime);
        QCOMPARE(stats.dailyProfit.value(base), QString("48000"));
        QCOMPARE(stats.balances.value(base), QString("10348000"));
        QCOMPARE(stats.completed.count, 2);
        QCOMPARE(stats.completed.total, QString("10"));
        QCOMPARE(stats.entered.total, QString("10"));
        QCOMPARE(stats.exited.total, QString("10"));
        QCOMPARE(stats.unassignedFunding.total, QString("-2"));
        QCOMPARE(stats.exclusions.value(QStringLiteral("다른 통화")), 1);
        QCOMPARE(statistics(book.trades.values(), book, total.scope, "USDT", start, closingTime).completed.total,
                 QString("20"));
        auto legacy = book.sync.value(total.scope).toObject();
        legacy.remove("tradeScopes");
        book.sync[total.scope] = legacy;
        const auto old = statistics(book.trades.values(), book, total.scope, "KRW", start, closingTime);
        QCOMPARE(old.completed.count, 0);
        QCOMPARE(old.dailyProfit.value(base), QString("48000"));
    }

    void dailyDrawdownRequiresTwoSameCurrencyObservations() {
        Journal book;
        int index = 0;
        for (const auto& amount : QStringList{"10000000", "9000000", "11000000", "8800000"}) {
            const auto d = base.addDays(index++);
            const auto day = ledgerDay({d, true}, evidence(d, amount), midnight(d.addDays(1)) + hourMs * 12);
            book.days[reviewKey(d, "fake-report")] = day;
        }
        const auto view = statistics({}, book, "fake-report", "KRW", start, start + 5 * dayMs);
        QCOMPARE(view.maxDrawdown, "20%");
        QCOMPARE(view.observations, 4);
        QCOMPARE(view.missingDays, 1);
        QVERIFY(statistics({}, book, "fake-report", "USDT", start, start + 5 * dayMs).maxDrawdown.isEmpty());
        QVERIFY(statistics({}, book, "fake-report", "KRW", start, start + dayMs).maxDrawdown.isEmpty());
    }

    void okxRegionalAndReadOnlyRestrictions() {
        OkxSession session;
        QVERIFY(session.open());
        // Regional SPOT and Global SWAP/FUTURES restrictions fail closed before any request is sent.
        {
            FakeOkxHistory net;
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            auto reject = [&](Account candidate) {
                QVERIFY(!reader.start(candidate, base));
                QVERIFY(!reader.busy());
                QVERIFY(net.calls.isEmpty());
            };
            reject(session.usFutures);
            reject(session.eeaFutures);
            auto usSwapOnly = session.usFutures;
            usSwapOnly.markets = {"SWAP"};
            reject(usSwapOnly);
            auto eeaFuturesOnly = session.eeaFutures;
            eeaFuturesOnly.markets = {"FUTURES"};
            reject(eeaFuturesOnly);
            auto spotWithSwap = session.globalSpot;
            spotWithSwap.markets = {"SWAP"};
            reject(spotWithSwap);
            auto spotWithBoth = session.globalSpot;
            spotWithBoth.markets = {"SPOT", "SWAP"};
            reject(spotWithBoth);
            auto futuresWithSpot = session.globalFutures;
            futuresWithSpot.markets = {"SPOT"};
            reject(futuresWithSpot);
            auto futuresWithMargin = session.globalFutures;
            futuresWithMargin.markets = {"SWAP", "MARGIN"};
            reject(futuresWithMargin);
            auto emptyMarkets = session.globalFutures;
            emptyMarkets.markets.clear();
            reject(emptyMarkets);
            auto missingRegion = session.globalSpot;
            missingRegion.registration.region.clear();
            reject(missingRegion);
            auto writable = session.globalSpot;
            writable.registration.readOnly = false;
            reject(writable);
            auto nonLive = session.globalSpot;
            nonLive.registration.environment = "demo";
            reject(nonLive);
        }
    }

    void okxPagesSeparateTradeTimeAndPostingTime() {
        OkxSession session;
        QVERIFY(session.open());
        // Global SWAP+FUTURES: Time -> SWAP fills (100+partial) -> SWAP funding (173, 174)
        //    -> FUTURES fills (100+empty) -> FUTURES funding (173, 174), with ts vs fillTime day separation.
        {
            FakeOkxHistory net;
            net.now = okxNoon + 5 * minuteMs;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.operation == Operation::FillHistory && call.instType == "SWAP") {
                    if (call.after.isEmpty()) {
                        QJsonArray rows;
                        // billId 1050: next-day execution recorded in overlap -> accepted page row, excluded by
                        // fillTime.
                        rows.append(okxFillRow("SWAP", "BTC-USDT-SWAP", 1050, okxDayEnd, okxDayEnd + 2000));
                        // billIds 1049..951 (99 rows): base-day fills crossing 4->3 digit billId boundary.
                        for (int id = 1049; id >= 951; --id) {
                            const qint64 fillAt = start + qint64(id - 900) * 1000;
                            rows.append(okxFillRow("SWAP", "BTC-USDT-SWAP", id, fillAt, fillAt + 11));
                        }
                        return body(rows, true);
                    }
                    if (call.after != "951")
                        return HttpResult{};
                    // Late-recorded base fill (ts on base+1, fillTime on base) + prev-day & next-day exclusions.
                    return body({okxFillRow("SWAP", "BTC-USDT-SWAP", 950, okxDayEnd - 250, okxDayEnd + 5000),
                                 okxFillRow("SWAP", "BTC-USDT-SWAP", 949, start - 1, start + 1000),
                                 okxFillRow("SWAP", "BTC-USDT-SWAP", 948, okxDayEnd + 100, okxDayEnd + 11 * hourMs)},
                                true);
                }
                if (call.operation == Operation::FundingHistory && call.instType == "SWAP") {
                    if (call.subType == "173") {
                        if (call.after.isEmpty()) {
                            QJsonArray rows;
                            for (int id = 5100; id >= 5001; --id)
                                rows.append(okxFundingRow(id, start + 8 * hourMs + qint64(id - 5000), "173", "-0.05"));
                            return body(rows, true);
                        }
                        if (call.after != "5001")
                            return HttpResult{};
                        return body({okxFundingRow(5000, start + 8 * hourMs, "173", "-3.50")}, true);
                    }
                    if (call.subType == "174")
                        return body({okxFundingRow(5200, start + 16 * hourMs, "174", "1.25")}, true);
                }
                if (call.operation == Operation::FillHistory && call.instType == "FUTURES") {
                    if (call.after.isEmpty()) {
                        QJsonArray rows;
                        for (int id = 300; id >= 201; --id) {
                            const qint64 fillAt = start + qint64(id) * 1000;
                            rows.append(okxFillRow("FUTURES", "BTC-USDT-261225", id, fillAt, fillAt + 15, "buy", "net",
                                                   "-1.25", "0.02", "USDT"));
                        }
                        return body(rows, true);
                    }
                    if (call.after != "201")
                        return HttpResult{};
                    return body({}, true);
                }
                if (call.operation == Operation::FundingHistory && call.instType == "FUTURES")
                    return body({}, true);
                return HttpResult{};
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QVERIFY(!reader.start(session.globalFutures, base));
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
            QVERIFY(finished.first().first().toBool());
            QVERIFY(reader.allSymbolsKnown());
            QVERIFY(reader.message().isEmpty());
            QVERIFY(!reader.needsPermission());
            QCOMPARE(reader.retryAfterMs(), 0);
            QCOMPARE(net.calls.size(), 10);
            for (const auto& call : net.calls)
                QCOMPARE(call.host, QString("openapi.okx.com"));
            QCOMPARE(net.calls[0].operation, Operation::Time);
            QCOMPARE(net.calls[1].operation, Operation::FillHistory);
            QCOMPARE(net.calls[1].instType, QString("SWAP"));
            QCOMPARE(net.calls[1].after, QString());
            QCOMPARE(net.calls[1].begin, QString::number(start));
            QCOMPARE(net.calls[1].end, QString::number(okxNoon - 1));
            QCOMPARE(net.calls[2].operation, Operation::FillHistory);
            QCOMPARE(net.calls[2].instType, QString("SWAP"));
            QCOMPARE(net.calls[2].after, QString("951"));
            QCOMPARE(net.calls[3].operation, Operation::FundingHistory);
            QCOMPARE(net.calls[3].instType, QString("SWAP"));
            QCOMPARE(net.calls[3].subType, QString("173"));
            QCOMPARE(net.calls[3].after, QString());
            QCOMPARE(net.calls[3].begin, QString::number(start));
            QCOMPARE(net.calls[3].end, QString::number(okxDayEnd - 1));
            QCOMPARE(net.calls[4].operation, Operation::FundingHistory);
            QCOMPARE(net.calls[4].instType, QString("SWAP"));
            QCOMPARE(net.calls[4].subType, QString("173"));
            QCOMPARE(net.calls[4].after, QString("5001"));
            QCOMPARE(net.calls[4].begin, QString::number(start));
            QCOMPARE(net.calls[4].end, QString::number(okxDayEnd - 1));
            QCOMPARE(net.calls[5].operation, Operation::FundingHistory);
            QCOMPARE(net.calls[5].instType, QString("SWAP"));
            QCOMPARE(net.calls[5].subType, QString("174"));
            QCOMPARE(net.calls[5].begin, QString::number(start));
            QCOMPARE(net.calls[5].end, QString::number(okxDayEnd - 1));
            QCOMPARE(net.calls[6].operation, Operation::FillHistory);
            QCOMPARE(net.calls[6].instType, QString("FUTURES"));
            QCOMPARE(net.calls[6].after, QString());
            QCOMPARE(net.calls[6].begin, QString::number(start));
            QCOMPARE(net.calls[6].end, QString::number(okxNoon - 1));
            QCOMPARE(net.calls[7].operation, Operation::FillHistory);
            QCOMPARE(net.calls[7].instType, QString("FUTURES"));
            QCOMPARE(net.calls[7].after, QString("201"));
            for (const int index : {8, 9}) {
                QCOMPARE(net.calls[index].operation, Operation::FundingHistory);
                QCOMPARE(net.calls[index].instType, QString("FUTURES"));
                QCOMPARE(net.calls[index].subType, QString(index == 8 ? "173" : "174"));
            }

            // 99 (SWAP p1 on base) + 1 (SWAP p2 late) + 101 (Funding 173 p1+p2) + 1 (Funding 174) + 100 (FUTURES) =
            // 302.
            QCOMPARE(reader.events().size(), 302);
            const auto eventKey = [&](const QString& family, const QString& billId) {
                return idFor("event", {session.globalFutures.scope, "okx", family, billId});
            };
            QVERIFY(reader.events().contains(eventKey("SWAP", "950")));
            const auto lateFill = reader.events().value(eventKey("SWAP", "950"));
            QCOMPARE(lateFill.time, okxDayEnd - 250);
            QCOMPARE(lateFill.recorded, okxDayEnd + 5000);
            QCOMPARE(lateFill.amount, QString("4.2"));
            QCOMPARE(lateFill.cost, QString("0.05"));
            QVERIFY(!reader.events().contains(eventKey("SWAP", "1050")));
            QVERIFY(!reader.events().contains(eventKey("SWAP", "949")));
            QVERIFY(!reader.events().contains(eventKey("SWAP", "948")));
            QCOMPARE(reader.events().value(eventKey("SWAP", "5000")).kind, Event::Kind::Funding);
            QCOMPARE(reader.events().value(eventKey("SWAP", "5000")).amount, QString("-3.5"));
            QCOMPARE(reader.events().value(eventKey("SWAP", "5200")).kind, Event::Kind::Funding);
            QCOMPARE(reader.events().value(eventKey("SWAP", "5200")).amount, QString("1.25"));
            const auto futuresFill = reader.events().value(eventKey("FUTURES", "201"));
            QCOMPARE(futuresFill.symbol, QString("BTC-USDT-261225"));
            QCOMPARE(futuresFill.cost, QString("-0.02"));
            QCOMPARE(futuresFill.amount, QString("-1.25"));
        }
    }

    void okxDollarContractsAreReadWithTheirFundingAndSpotSkipsIt() {
        OkxSession session;
        QVERIFY(session.open());
        // Perpetual-style contracts are dated ones that pay funding. They settle in dollars.
        {
            auto futuresOnly = session.globalFutures;
            futuresOnly.markets = {"FUTURES"};
            FakeOkxHistory net;
            net.now = okxNoon + 5 * minuteMs;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.operation == Operation::FundingHistory) {
                    auto row = okxFundingRow(501, start + 8 * hourMs, "173", "-0.75");
                    row["instType"] = "FUTURES";
                    row["instId"] = "BTC-USD_UM_XPERP-310912";
                    row["ccy"] = "USD";
                    return body(call.subType == "173" ? QJsonArray{row} : QJsonArray{}, true);
                }
                return body({okxFillRow("FUTURES", "BTC-USDT-261225", 401, start + 5000, start + 5020, "buy", "net",
                                        "2.50", "-0.04", "USDT"),
                             okxFillRow("FUTURES", "BTC-USD_UM_XPERP-310912", 402, start + 6000, start + 6020, "buy",
                                        "net", "0", "-0.04", "USD"),
                             okxFillRow("FUTURES", "BTC-USD_UM-270326", 403, start + 7000, start + 7020, "buy", "net",
                                        "0", "-0.04", "USD")},
                            true);
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(futuresOnly, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(finished.first().first().toBool());
            QCOMPARE(net.calls.size(), 4);
            QCOMPARE(net.calls[0].operation, Operation::Time);
            QCOMPARE(net.calls[1].operation, Operation::FillHistory);
            QCOMPARE(net.calls[1].instType, QString("FUTURES"));
            QCOMPARE(net.calls[2].operation, Operation::FundingHistory);
            QCOMPARE(net.calls[3].operation, Operation::FundingHistory);
            QCOMPARE(reader.events().size(), 4);
            Journal journal;
            journal.events = reader.events();
            for (const auto& trade : projectTrades(journal)) {
                const bool dollars = trade.symbol.contains("USD_UM");
                QCOMPARE(trade.currency, QString(dollars ? "USD" : "USDT"));
                QVERIFY(trade.exclusion.isEmpty() || !dollars);
                QCOMPARE(trade.realizations.size(), trade.symbol.contains("XPERP") ? 1 : trade.closed ? 1 : 0);
            }
            // An unknown quote still stops the page instead of guessing a currency.
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                return body({okxFillRow("FUTURES", "BTC-USD_NEW-310912", 404, start + 5000, start + 5020)}, true);
            };
            QVERIFY(reader.start(futuresOnly, base));
            QTRY_COMPARE(finished.size(), 2);
            QVERIFY(!finished.last().first().toBool());
        }
        struct SpotRegionCase {
            Account account;
            QString host;
            qint64 nowMs;
            qint64 expectedEnd;
        };
        const QList<SpotRegionCase> spotCases{
            {session.usSpot, "us.okx.com", okxDayEnd + 15 * minuteMs, okxDayEnd + 15 * minuteMs - 2001},
            {session.eeaSpot, "eea.okx.com", okxDayEnd, okxDayEnd - 1},
            {session.globalSpot, "openapi.okx.com", okxNoon + 5 * minuteMs, okxNoon - 1},
        };
        for (const auto& item : spotCases) {
            FakeOkxHistory net;
            net.now = item.nowMs;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                return body({okxFillRow("SPOT", "BTC-USDT", 601, start + 1000, start + 1020, "buy", "net", "0",
                                        "-0.001", "BTC")},
                            true);
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(item.account, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(finished.first().first().toBool());
            QCOMPARE(net.calls.size(), 2);
            QCOMPARE(net.calls[0].operation, Operation::Time);
            QCOMPARE(net.calls[0].host, item.host);
            QCOMPARE(net.calls[1].operation, Operation::FillHistory);
            QCOMPARE(net.calls[1].host, item.host);
            QCOMPARE(net.calls[1].instType, QString("SPOT"));
            QCOMPARE(net.calls[1].begin, QString::number(start));
            QCOMPARE(net.calls[1].end, QString::number(item.expectedEnd));
            QCOMPARE(reader.events().size(), 1);
            const auto spotFill = reader.events().first();
            QVERIFY(spotFill.amount.isEmpty());
            QCOMPARE(spotFill.cost, QString("0.001"));
            QCOMPARE(spotFill.costCurrency, QString("BTC"));
            QCOMPARE(spotFill.currency, QString("USDT"));
        }
    }

    void okxRejectsInvalidTimesAndStalledPages() {
        OkxSession session;
        QVERIFY(session.open());
        // Out-of-window ts, repeated 100-row cursor stall, and cross-page mutation fail closed and cancel remaining
        // calls.
        {
            FakeOkxHistory net;
            net.now = okxDayEnd + 15 * minuteMs;
            const qint64 through = net.now - 2000;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                // fillTime is on base, but ts == through violates the half-open query window [first, through).
                return body(
                    {okxFillRow("SPOT", "BTC-USDT", 701, okxDayEnd - 500, through, "buy", "net", "0", "-0.001", "BTC")},
                    true);
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.usSpot, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QVERIFY(!reader.needsPermission());
            QVERIFY(reader.events().isEmpty());
        }
        {
            // FundingHistory stays bounded to [first, okxDayEnd) even during the noon run and rejects ts == okxDayEnd.
            FakeOkxHistory net;
            net.now = okxNoon + 5 * minuteMs;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.operation == Operation::FillHistory)
                    return body({okxFillRow("SWAP", "BTC-USDT-SWAP", 711, start + 5000, start + 5010)}, true);
                return body({okxFundingRow(5301, okxDayEnd, "173", "-1.00")}, true);
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QCOMPARE(net.calls.size(), 3);
            QVERIFY(reader.events().isEmpty());
            QVERIFY(!reader.needsPermission());
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                QJsonArray rows;
                for (int id = 1050; id >= 951; --id) {
                    const qint64 fillAt = start + qint64(id - 900) * 1000;
                    rows.append(okxFillRow("SWAP", "BTC-USDT-SWAP", id, fillAt, fillAt + 11));
                }
                return body(rows, true);
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QCOMPARE(net.calls.size(), 3);
            QCOMPARE(net.calls[2].after, QString("951"));
            QVERIFY(reader.events().isEmpty());
            QVERIFY(!reader.needsPermission());
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.after.isEmpty()) {
                    QJsonArray rows;
                    for (int id = 1050; id >= 951; --id) {
                        const qint64 fillAt = start + qint64(id - 900) * 1000;
                        rows.append(
                            okxFillRow("SWAP", "BTC-USDT-SWAP", id, fillAt, fillAt + 11, "sell", "long", "4.20"));
                    }
                    return body(rows, true);
                }
                const qint64 fillAt = start + qint64(951 - 900) * 1000;
                return body({okxFillRow("SWAP", "BTC-USDT-SWAP", 951, fillAt, fillAt + 11, "sell", "long", "9.99")},
                            true);
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QCOMPARE(net.calls.size(), 3);
            QVERIFY(reader.events().isEmpty());
        }
    }

    void okxInterruptionsDiscardPartialHistory() {
        OkxSession session;
        QVERIFY(session.open());
        // Mid-sequence 429, OKX 50011, permission denied (OKX 50120 & HTTP 403), and cancellations discard partial
        // rows.
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.operation == Operation::FillHistory)
                    return body({okxFillRow("SWAP", "BTC-USDT-SWAP", 801, start + 5000, start + 5010)}, true);
                HttpResult limited;
                limited.status = 429;
                limited.headers.insert("retry-after", "180");
                limited.body = R"({"code":"50011","msg":"FAKE_PRIVATE_OKX_429","data":[]})";
                return limited;
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QVERIFY(!reader.busy());
            QVERIFY(reader.events().isEmpty());
            QVERIFY(!reader.needsPermission());
            QVERIFY(reader.retryAfterMs() >= 180000);
            QVERIFY(!reader.message().contains("FAKE_PRIVATE"));
            QVERIFY(net.aborted > 0);
            QCOMPARE(net.calls.size(), 3);
            QCOMPARE(net.calls[2].operation, Operation::FundingHistory);
            QCOMPARE(net.calls[2].subType, QString("173"));
            emit net.finished(net.last, body({okxFundingRow(5001, start + 8 * hourMs, "173", "-1.0")}, true));
            QCOMPARE(finished.size(), 1);
            QVERIFY(reader.events().isEmpty());
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.after.isEmpty()) {
                    QJsonArray rows;
                    for (int id = 1050; id >= 951; --id) {
                        const qint64 fillAt = start + qint64(id - 900) * 1000;
                        rows.append(okxFillRow("SWAP", "BTC-USDT-SWAP", id, fillAt, fillAt + 11));
                    }
                    return body(rows, true);
                }
                HttpResult throttled;
                throttled.status = 200;
                throttled.body = R"({"code":"50011","msg":"FAKE_PRIVATE_OKX_THROTTLE","data":[]})";
                return throttled;
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QVERIFY(!reader.busy());
            QVERIFY(reader.events().isEmpty());
            QVERIFY(!reader.needsPermission());
            QVERIFY(reader.retryAfterMs() >= 60000);
            QVERIFY(!reader.message().contains("FAKE_PRIVATE"));
            QCOMPARE(net.calls.size(), 3);
            QCOMPARE(net.calls[2].after, QString("951"));
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.operation == Operation::FillHistory)
                    return body({okxFillRow("SWAP", "BTC-USDT-SWAP", 802, start + 5000, start + 5010)}, true);
                HttpResult denied;
                denied.status = 200;
                denied.body = R"({"code":"50120","msg":"FAKE_PRIVATE_OKX_PERM","data":[]})";
                return denied;
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QVERIFY(!reader.busy());
            QVERIFY(reader.events().isEmpty());
            QVERIFY(reader.needsPermission());
            QVERIFY(!reader.message().contains("FAKE_PRIVATE"));
            QVERIFY(net.aborted > 0);
            QCOMPARE(net.calls.size(), 3);
            QCOMPARE(net.calls[2].operation, Operation::FundingHistory);
            QCOMPARE(net.calls[2].subType, QString("173"));
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                HttpResult denied;
                denied.status = 403;
                denied.body = "FAKE_PRIVATE_EEA_403";
                return denied;
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.eeaSpot, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QVERIFY(reader.needsPermission());
            QVERIFY(!reader.message().contains("FAKE_PRIVATE"));
            QVERIFY(reader.events().isEmpty());
            QCOMPARE(net.calls.size(), 2);
            QCOMPARE(net.calls[1].host, QString("eea.okx.com"));
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                if (call.operation == Operation::FillHistory)
                    return body({okxFillRow("SWAP", "BTC-USDT-SWAP", 803, start + 5000, start + 5010)}, true);
                return std::nullopt; // Hold FundingHistory 173 in flight.
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(net.calls.size(), 3);
            QCOMPARE(net.calls[2].operation, Operation::FundingHistory);
            const auto abortedBefore = net.aborted;
            reader.stop();
            QVERIFY(net.aborted > abortedBefore);
            QVERIFY(!reader.busy());
            QVERIFY(reader.events().isEmpty());
            emit net.finished(net.last, body({okxFundingRow(5003, start + 8 * hourMs, "173", "-1.0")}, true));
            QCOMPARE(finished.size(), 0);
            QCOMPARE(net.calls.size(), 3);
            QVERIFY(reader.events().isEmpty());
        }
        {
            FakeOkxHistory net;
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                return std::nullopt; // Hold FillHistory SWAP in flight.
            };
            HistoryReader reader(session.vault, &net, nullptr, [&] { return net.now; });
            QSignalSpy finished(&reader, &HistoryReader::finished);
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(net.calls.size(), 2);
            const auto abortedBefore = net.aborted;
            session.vault.lock();
            QVERIFY(net.aborted > abortedBefore);
            QVERIFY(!reader.busy());
            QVERIFY(reader.events().isEmpty());
            emit net.finished(net.last,
                              body({okxFillRow("SWAP", "BTC-USDT-SWAP", 804, start + 5000, start + 5010)}, true));
            QCOMPARE(finished.size(), 0);
            QVERIFY(reader.events().isEmpty());
            QVERIFY(!reader.start(session.globalFutures, base));
            QVERIFY(session.vault.unlock(password));
            // 429 on Operation::Time cancels immediately before sending any authenticated OKX request.
            {
                FakeOkxHistory clockLimit;
                clockLimit.responder = [](const OkxCall&, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                    HttpResult limited;
                    limited.status = 429;
                    limited.headers.insert("retry-after", "90");
                    return limited;
                };
                HistoryReader timeReader(session.vault, &clockLimit, nullptr, [&] { return clockLimit.now; });
                QSignalSpy timeFinished(&timeReader, &HistoryReader::finished);
                QVERIFY(timeReader.start(session.globalFutures, base));
                QTRY_COMPARE(timeFinished.size(), 1);
                QVERIFY(!timeFinished.first().first().toBool());
                QVERIFY(!timeReader.needsPermission());
                QVERIFY(timeReader.retryAfterMs() >= 90000);
                QVERIFY(timeReader.events().isEmpty());
                QCOMPARE(clockLimit.calls.size(), 1);
                QCOMPARE(clockLimit.calls[0].operation, Operation::Time);
            }
            // Rotating credentials while a request is in flight stops via accountsChanged and rejects stale binding.
            net.calls.clear();
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                if (call.operation == Operation::Time)
                    return okxTimeReply(net.now);
                return std::nullopt;
            };
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(net.calls.size(), 2);
            const auto abortedForRotation = net.aborted;
            QVERIFY(session.vault.replaceCredentials(
                session.globalFutures.registration.id,
                {{"api_key", "FakeOkxKey456"}, {"secret", "FakeOkxSecret456"}, {"passphrase", "FakeOkxPass456"}}));
            QVERIFY(net.aborted > abortedForRotation);
            QVERIFY(!reader.busy());
            emit net.finished(net.last,
                              body({okxFillRow("SWAP", "BTC-USDT-SWAP", 805, start + 5000, start + 5010)}, true));
            QCOMPARE(finished.size(), 0);
            QVERIFY(reader.events().isEmpty());
            net.calls.clear();
            net.responder = [&](const OkxCall& call, const RequestSpec&, quint64) -> std::optional<HttpResult> {
                return call.operation == Operation::Time ? std::optional<HttpResult>(okxTimeReply(net.now))
                                                         : std::optional<HttpResult>(body({}, true));
            };
            QVERIFY(reader.start(session.globalFutures, base));
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(!finished.first().first().toBool());
            QVERIFY(reader.needsPermission());
            QVERIFY(reader.events().isEmpty());
            QCOMPARE(net.calls.size(), 1);
            QCOMPARE(net.calls[0].operation, Operation::Time);
        }
    }
};
QTEST_GUILESS_MAIN(ReportHistoryTest)
#include "tst_report_history.moc"
