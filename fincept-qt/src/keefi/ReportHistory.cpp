#include "keefi/ReportHistory.h"

#include "keefi/AccountBinding.h"
#include "keefi/AssetValuation.h"
#include "keefi/BinanceUsdmAdapter.h"
#include "keefi/OkxAdapter.h"
#include "keefi/OkxProtocol.h"
#include "keefi/ReportProjection.h"
#include "keefi/ReportRequests.h"
#include "keefi/TradingRequestLimits.h"
#include "keefi/Vault.h"

#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QQueue>
#include <QTimer>

#include <algorithm>
#include <sodium.h>

namespace keefi::report {
namespace {
constexpr int MaxPages = 2048;
// Binance can stamp a commission or profit posting slightly away from its fill.
constexpr qint64 PostingSlackMs = 60000;
// OKX can record a fill after midnight. The noon run still finds it.
constexpr qint64 LateRecordMs = 12 * 3600000LL;
bool allowed(const Account& account, const Query& query) {
    const auto& record = account.registration;
    if (record.environment != "live" || !record.readOnly || account.scope.isEmpty() || account.ledgerScope.isEmpty() ||
        query.until <= 0 || !validWindow(query.first, query.until - 1))
        return false;
    if (record.provider == "binance")
        return record.market == "usdm_futures" && record.region.isEmpty() && query.after.isEmpty() &&
               query.family.isEmpty() && query.subtype.isEmpty() &&
               ((query.operation == Operation::ReportIncome && query.symbol.isEmpty()) ||
                (query.operation == Operation::FillHistory && binanceUsdmSymbolValid(query.symbol)));
    if (record.provider != "okx" || !account.markets.contains(query.family) ||
        !okxFamilyAllowed(query.family, record.region) ||
        (record.market == "spot" ? query.family != "SPOT" : record.market != "okx_futures" || query.family == "SPOT") ||
        !query.symbol.isEmpty() || (!query.after.isEmpty() && !okxOrderIdValid(query.after)))
        return false;
    return (query.operation == Operation::FillHistory && query.subtype.isEmpty()) ||
           (query.operation == Operation::FundingHistory && query.family != "SPOT" &&
            (query.subtype == "173" || query.subtype == "174"));
}
AccountRecord codecAccount(const Account& a) {
    auto record = a.registration;
    // Both OKX markets use the existing regional REST authentication codec.
    // The original registration is checked against the requested market above.
    if (record.provider == "okx")
        record.market = "spot";
    return record;
}
// Dated contracts margined and settled in dollars, plain and perpetual-style.
bool dollarSettled(const QString& quote) {
    return quote == "USD_UM" || quote == "USD_UM_XPERP";
}
bool okxInstrument(const QString& name, const QString& family) {
    const auto parts = name.split('-');
    if (parts.size() < 2 || !binanceIdentifierValid(parts[0]) ||
        (!binanceIdentifierValid(parts[1]) && !(family == "FUTURES" && dollarSettled(parts[1]))))
        return false;
    if (family == "SPOT")
        return parts.size() == 2;
    if (family == "SWAP")
        return parts.size() == 3 && parts.last() == "SWAP";
    static const QRegularExpression expiry(QStringLiteral("\\A[0-9]{6,8}\\z"));
    return family == "FUTURES" && parts.size() == 3 && expiry.match(parts.last()).hasMatch();
}
QString settlement(const QString& instrument, const QString& family, const QString& quote) {
    const auto parts = instrument.split('-');
    if (parts.size() < 2)
        return {};
    if (family == "SPOT")
        return quote.isEmpty() ? parts[1] : quote;
    if (parts[1] == "USD")
        return parts[0]; // Coin-margined inverse contracts settle in base.
    if (dollarSettled(parts[1]))
        return "USD";
    return parts[1] == "USDT" || parts[1] == "USDC" ? parts[1] : QString{};
}
qint64 timestamp(const QJsonValue& field) {
    const auto str = field.toString();
    bool ok = false;
    const auto n = str.toLongLong(&ok);
    return ok && n > 0 && QString::number(n) == str && n < 32503680000000LL ? n : 0;
}
void wipe(RequestSpec& request) {
    for (auto& h : request.headers) {
        if (!h.isEmpty())
            sodium_memzero(h.data(), std::size_t(h.size()));
    }
    request = {};
}
Page rejected(Page::Result result, const QString& message) {
    Page page;
    page.result = result;
    page.reason = message;
    return page;
}
Page malformed() {
    return rejected(Page::Result::Error,
                    QStringLiteral("거래소 이력의 기간·수량·식별자를 확인하지 못했어요. 이전 기록을 유지했습니다."));
}

bool binanceRow(const QJsonObject& row, const Query& q, Event& e) {
    const auto value = [&](const char* name) { return row[QLatin1String(name)].toString(); };
    e.market = "usdm_futures";
    e.symbol = value("symbol");
    e.time = timestamp(row["time"]);
    e.recorded = e.time;
    if (!e.symbol.isEmpty() && !binanceUsdmSymbolValid(e.symbol))
        return false;
    if (q.operation == Operation::ReportIncome) {
        e.sourceId = value("tranId");
        e.sourceType = value("incomeType");
        e.tradeRef = value("tradeId");
        e.amount = number(value("income"));
        e.currency = value("asset");
        static const QRegularExpression category(QStringLiteral("\\A[A-Z0-9_]{1,64}\\z"));
        if (!okxOrderIdValid(e.sourceId) || !category.match(e.sourceType).hasMatch() ||
            (!e.tradeRef.isEmpty() && !okxOrderIdValid(e.tradeRef)))
            return false;
        if (e.sourceType == "REALIZED_PNL")
            e.kind = Event::Kind::Realized;
        else if (e.sourceType == "COMMISSION")
            e.kind = Event::Kind::Commission;
        else if (e.sourceType == "FUNDING_FEE")
            e.kind = Event::Kind::Funding;
        else if (e.sourceType == "TRANSFER")
            e.kind = Event::Kind::Transfer;
        else
            e.kind = Event::Kind::Other;
        e.id = idFor("event", {e.scope, e.provider, e.market, e.sourceType, e.sourceId});
        return !e.amount.isEmpty();
    }
    e.sourceId = value("id");
    e.orderId = value("orderId");
    e.side = value("side");
    e.positionSide = value("positionSide");
    e.tradeRef = e.sourceId;
    e.sourceType = "TRADE";
    e.price = number(value("price"));
    e.quantity = number(value("qty"));
    e.amount = number(value("realizedPnl"));
    e.cost = number(value("commission"));
    e.costCurrency = value("commissionAsset");
    e.currency = value("marginAsset");
    if (e.currency.isEmpty()) {
        const auto pair = e.symbol.section('_', 0, 0);
        if (pair.endsWith("USDT"))
            e.currency = "USDT";
        else if (pair.endsWith("USDC"))
            e.currency = "USDC";
    }
    e.id = idFor("event", {e.scope, e.provider, e.market, e.symbol, e.sourceId});
    return e.symbol == q.symbol && okxOrderIdValid(e.sourceId) && okxOrderIdValid(e.orderId) &&
           QStringList{"BOTH", "LONG", "SHORT"}.contains(e.positionSide) && !e.amount.isEmpty() && !e.cost.isEmpty() &&
           !e.costCurrency.isEmpty() && !e.currency.isEmpty();
}

bool okxRow(const QJsonObject& row, const Query& q, Event& e) {
    const auto value = [&](const char* name) { return row[QLatin1String(name)].toString(); };
    e.market = value("instType");
    e.symbol = value("instId");
    e.sourceId = value("billId");
    e.sourceType = value("subType");
    e.recorded = timestamp(row["ts"]);
    if (e.market != q.family || !okxInstrument(e.symbol, q.family) || !okxOrderIdValid(e.sourceId) || !e.recorded)
        return false;
    e.id = idFor("event", {e.scope, e.provider, e.market, e.sourceId});
    if (q.operation == Operation::FundingHistory) {
        e.kind = Event::Kind::Funding;
        e.amount = number(value("pnl"));
        e.currency = value("ccy");
        e.time = e.recorded;
        if (e.sourceType != q.subtype || e.amount.isEmpty() ||
            (e.amount != "0" && e.amount.startsWith('-') != (q.subtype == "173")))
            return false;
        // Isolated margin posts the change on the position, not on the account.
        const auto balance = value("balChg");
        return balance.isEmpty() || number(balance) == e.amount || number(value("posBalChg")) == e.amount;
    }
    e.tradeRef = value("tradeId");
    e.orderId = value("ordId");
    e.time = timestamp(row["fillTime"]);
    e.side = value("side").toUpper();
    e.positionSide = value("posSide").toUpper();
    if (e.positionSide.isEmpty() && q.family == "SPOT")
        e.positionSide = "NET"; // Spot has no position side.
    e.price = number(value("fillPx"));
    e.quantity = number(value("fillSz"));
    e.currency = settlement(e.symbol, e.market, value("tradeQuoteCcy"));
    e.cost = negate(number(value("fee")));
    e.costCurrency = value("feeCcy");
    if (e.costCurrency.isEmpty() && e.cost == "0")
        e.costCurrency = e.currency; // A free fill needs no conversion.
    // OKX reports zero for spot fillPnl even when the acquisition price is unknown.
    // The spot position projector requires the actual opening fills.
    if (q.family != "SPOT")
        e.amount = number(value("fillPnl"));
    const auto tradeId = e.tradeRef.startsWith('-') ? e.tradeRef.mid(1) : e.tradeRef;
    return okxOrderIdValid(tradeId) && (e.orderId.isEmpty() || okxOrderIdValid(e.orderId)) &&
           QStringList{"NET", "LONG", "SHORT"}.contains(e.positionSide) && !e.cost.isEmpty() &&
           !e.costCurrency.isEmpty() && !e.currency.isEmpty() && (q.family == "SPOT" || !e.amount.isEmpty());
}
bool posting(const Event& e) {
    return e.kind == Event::Kind::Commission || e.kind == Event::Kind::Realized;
}
// A posting belongs to the day of its fill, even when the exchange stamped it on
// the other side of midnight. Its own time stays in `recorded`. Rows of the
// adjoining minute are only counterparts and never enter the day themselves.
// Returns the postings of this day whose fill was not found.
QSet<QString> matchPostings(QMap<QString, Event>& day, const QMap<QString, Event>& nearby) {
    const auto key = [](const Event& e, const QString& trade) { return e.symbol + QChar(0) + trade; };
    QHash<QString, qint64> fills;
    QSet<QString> elsewhere, open;
    for (const auto& e : std::as_const(day))
        if (e.kind == Event::Kind::Fill)
            fills.insert(key(e, e.sourceId), e.time);
    for (const auto& e : nearby)
        if (e.kind == Event::Kind::Fill)
            elsewhere.insert(key(e, e.sourceId));
    for (auto it = day.begin(); it != day.end();) {
        const auto trade = key(*it, it->tradeRef);
        if (posting(*it) && !fills.contains(trade)) {
            if (elsewhere.contains(trade)) {
                it = day.erase(it);
                continue;
            }
            open.insert(it->id);
        }
        ++it;
    }
    for (auto e : nearby) {
        const auto fill = posting(e) ? fills.constFind(key(e, e.tradeRef)) : fills.cend();
        if (fill == fills.cend())
            continue;
        e.time = fill.value();
        day.insert(e.id, e);
    }
    return open;
}
} // namespace

RequestSpec historyRequest(const Account& account, const Query& query, const CredentialSet& credentials,
                           qint64 serverNow, QString* error) {
    if (error)
        error->clear();
    if (!allowed(account, query)) {
        if (error)
            *error = QStringLiteral("계좌 지역, 시장 또는 조회 기간을 확인해 주세요.");
        return {};
    }
    const auto& record = account.registration;
    OrderInput input;
    input.symbol = query.symbol;
    input.startTimeMs = query.first;
    input.endTimeMs = query.until - 1;
    input.cursor = query.after;
    input.historyInstrumentType = query.family;
    input.historySubtype = query.subtype;
    auto request = record.provider == "binance"
                       ? BinanceUsdmAdapter(record).build(query.operation, record, input, credentials, serverNow, error)
                       : OkxAdapter(record).build(query.operation, record, input, credentials, serverNow, error);
    if (!allowedReportRead(request)) {
        wipe(request);
        return {};
    }
    return request;
}

Page historyResponse(const Account& account, const Query& query, const HttpResult& http) {
    if (!allowed(account, query))
        return malformed();
    if (http.status == 401 || http.status == 403)
        return rejected(Page::Result::Permission,
                        QStringLiteral("내 계좌에서 조회 전용 권한과 등록 지역·IP를 확인해 주세요."));
    if (http.status == 429 || http.status == 418 || http.localRetryAfterSeconds > 0)
        return rejected(Page::Result::Limited, QStringLiteral("거래소 요청 제한이 풀린 뒤 다시 확인합니다."));
    if (http.status != 200 || http.networkError || http.timedOut)
        return rejected(Page::Result::Error,
                        QStringLiteral("이력 조회가 지연됐어요. 연결을 확인한 후 다시 조회해 주세요."));
    const bool binance = account.registration.provider == "binance";
    QJsonArray rows;
    if (query.operation == Operation::ReportIncome) {
        // The account-wide income query reuses the existing strict parser.
        const auto parsed = BinanceUsdmAdapter(account.registration).parse(Operation::Income, http, {});
        if (!parsed.ok && parsed.code != "HISTORY_LIMIT")
            return malformed();
        rows = parsed.data.value("rows").toArray();
    } else {
        const auto doc = parseExactJson(http.body);
        if (binance) {
            if (!doc.isArray())
                return malformed();
            rows = doc.array();
        } else {
            const auto code = doc.object()["code"].toString();
            if (code == "50011" || code == "50061")
                return rejected(Page::Result::Limited, QStringLiteral("거래소 요청 제한 대기 중"));
            if (code.startsWith("501"))
                return rejected(Page::Result::Permission,
                                QStringLiteral("OKX의 조회 권한과 등록 지역을 확인해 주세요."));
            if (!doc.isObject() || code != "0" || !doc.object()["data"].isArray())
                return malformed();
            rows = doc.object()["data"].toArray();
        }
    }
    const int limit = binance ? 1000 : 100;
    if (rows.size() > limit)
        return malformed();
    Page page;
    QMap<QString, Event> records;
    QString oldest;
    for (const auto& value : rows) {
        Event e;
        e.scope = account.scope;
        e.provider = account.registration.provider;
        if (!value.isObject() ||
            !(binance ? binanceRow(value.toObject(), query, e) : okxRow(value.toObject(), query, e)) || !validEvent(e))
            return malformed();
        const auto filterTime = binance ? e.time : e.recorded;
        if (filterTime < query.first || filterTime >= query.until)
            return malformed();
        if (records.contains(e.id) && records[e.id] != e)
            return malformed();
        records.insert(e.id, e);
        if (!binance && (oldest.isEmpty() || decimal::compare(e.sourceId, oldest) < 0))
            oldest = e.sourceId;
    }
    page.events = records.values();
    page.result = Page::Result::Complete;
    if (rows.size() == limit) {
        if (binance) {
            // Never pair fromId with a time interval. Bisect rather than
            // skipping trades stamped in the same millisecond at a page edge.
            if (query.until - query.first <= 1)
                return rejected(Page::Result::Error,
                                QStringLiteral("같은 밀리초의 체결이 조회 상한을 넘었어요. 명세서를 가져와 주세요."));
            page.result = Page::Result::Split;
            page.events.clear();
        } else {
            if (oldest.isEmpty() || (!query.after.isEmpty() && decimal::compare(oldest, query.after) >= 0) ||
                query.pages >= MaxPages)
                return rejected(Page::Result::Error,
                                QStringLiteral("OKX 이력 페이지가 반복됐어요. 기존 기록을 유지합니다."));
            page.result = Page::Result::Next;
            page.after = oldest;
        }
    }
    return page;
}
QList<Query> continueQuery(const Query& q, const Page& page) {
    if (page.result == Page::Result::Next) {
        auto next = q;
        next.after = page.after;
        ++next.pages;
        return {next};
    }
    if (page.result == Page::Result::Split && q.until - q.first > 1) {
        auto left = q, right = q;
        left.until = right.first = q.first + (q.until - q.first) / 2;
        return {left, right};
    }
    return {};
}

bool extraReadSymbols(const QString& input, QStringList* symbols) {
    if (!symbols)
        return false;
    symbols->clear();
    if (input.size() > 2048)
        return false;
    QStringList checked;
    static const QRegularExpression separator(QStringLiteral("[,\\s]+"));
    const auto entries = input.split(separator, Qt::SkipEmptyParts);
    for (const auto& value : entries) {
        const auto pair = value.section('_', 0, 0);
        if (!binanceUsdmSymbolValid(value) || pair.size() <= 4 || (!pair.endsWith("USDT") && !pair.endsWith("USDC")))
            return false;
        if (!checked.contains(value))
            checked.append(value);
        if (checked.size() > 32)
            return false;
    }
    checked.sort();
    *symbols = checked;
    return true;
}

QString checkIncome(const QMap<QString, Event>& events) {
    return reconcileIncome(events).reason;
}

struct HistoryReader::Private {
    HistoryReader* owner;
    Vault& vault;
    QPointer<TradingTransport> transport;
    std::function<qint64()> wall;
    Account account;
    QDate date;
    QTimer pace;
    QElapsedTimer clockAge, requestAge, lastSend;
    qint64 serverTime = 0, retryMs = 0, dayStart = 0, dayEnd = 0;
    quint64 token = 0, awaiting = 0;
    int pages = 0;
    bool active = false, readingClock = false, discovered = false, permission = false, coverage = false;
    bool bounded = false, compared = false;
    QString status;
    QQueue<Query> queue;
    QSet<QString> symbols;
    QMap<QString, Event> result, nearby;
    Private(HistoryReader* q, Vault& v, TradingTransport* provider, std::function<qint64()> now)
        : owner(q), vault(v), transport(provider), wall(std::move(now)) {
        if (!transport)
            transport = new NetworkTradingTransport(q);
        pace.setSingleShot(true);
    }
    qint64 now() const { return wall ? wall() : QDateTime::currentMSecsSinceEpoch(); }
    bool binance() const { return account.registration.provider == "binance"; }
    void reset() {
        active = false;
        awaiting = 0;
        ++token;
        pace.stop();
        serverTime = 0;
        clockAge.invalidate();
        if (transport)
            transport->abort();
        result.clear();
        nearby.clear();
        account = {};
        date = {};
        queue.clear();
        symbols.clear();
        status.clear();
        readingClock = discovered = permission = coverage = bounded = compared = false;
        pages = 0;
        retryMs = dayStart = dayEnd = 0;
    }
    void fail(const QString& reason, bool denied = false, qint64 retry = 0) {
        reset();
        status = reason;
        permission = denied;
        retryMs = retry;
        emit owner->finished(false);
    }
    static QStringList sorted(const QSet<QString>& names) {
        auto out = names.values();
        out.sort();
        return out;
    }
    // A fill and its postings can fall on different sides of midnight. Only a
    // mismatch is worth asking for the fills of the minute before and after.
    void lookAround() {
        const auto open = matchPostings(result, nearby);
        if (checkIncome(result).isEmpty())
            return;
        QSet<QString> names;
        for (const auto& id : open)
            names.insert(result.value(id).symbol);
        const auto before = dayStart - PostingSlackMs;
        const auto after = qMin(dayEnd + PostingSlackMs, serverTime + clockAge.elapsed());
        for (const auto& symbol : sorted(names)) {
            queue.enqueue({Operation::FillHistory, symbol, {}, {}, {}, before, dayStart});
            if (after > dayEnd)
                queue.enqueue({Operation::FillHistory, symbol, {}, {}, {}, dayEnd, after});
        }
    }
    void complete() {
        const auto open = matchPostings(result, nearby);
        status = checkIncome(result);
        coverage = coverage && status.isEmpty();
        // Next to midnight, an unexplained posting may turn out to belong to the
        // adjoining day. Report the mismatch without filing it under this one.
        for (const auto& id : open) {
            const auto at = result.value(id).time;
            if (at < dayStart + PostingSlackMs || at >= dayEnd - PostingSlackMs)
                result.remove(id);
        }
        active = false;
        emit owner->finished(true);
    }
    void advance() {
        if (!active || awaiting || !vault.isUnlocked() || !transport)
            return;
        if (queue.isEmpty() && binance() && !discovered) {
            // The account-wide ledger has named every symbol with a cost or a
            // profit, so a day without any of them is a complete read as well.
            discovered = coverage = true;
            for (const auto& symbol : sorted(symbols))
                queue.enqueue({Operation::FillHistory, symbol, {}, {}, {}, dayStart, dayEnd});
        }
        if (queue.isEmpty() && binance() && !compared) {
            compared = true;
            lookAround();
        }
        if (queue.isEmpty()) {
            complete();
            return;
        }
        if (pages >= MaxPages || result.size() > 100000 || symbols.size() > 512) {
            fail(QStringLiteral("조회량이 많아 전체 기간을 확인할 수 없어요. 명세서를 나누어 가져와 주세요."));
            return;
        }
        // One request at a time. Leave room for the existing balance readers
        // and honor the same service-wide cooldown as every other transport.
        const qint64 spacing = binance() ? (queue.head().operation == Operation::ReportIncome ? 1500 : 300) : 500;
        if (lastSend.isValid() && lastSend.elapsed() < spacing) {
            pace.start(int(spacing - lastSend.elapsed()) + 1);
            return;
        }
        readingClock = !clockAge.isValid() || clockAge.elapsed() > 30000;
        const auto record = codecAccount(account);
        RequestSpec request;
        QString error;
        if (readingClock) {
            request = binance() ? BinanceUsdmAdapter(record).build(Operation::Time, record, {}, {}, 0, &error)
                                : OkxAdapter(record).build(Operation::Time, record, {}, {}, 0, &error);
        } else {
            const auto serverNow = serverTime + clockAge.elapsed();
            const auto early = queue.head().until - serverNow;
            if (qAbs(serverNow - now()) > 120000 || early > 5000) {
                fail(QStringLiteral("기기와 거래소 시간이 달라요. 자동 시간 설정을 확인한 뒤 다시 시도해 주세요."),
                     false, qMax<qint64>(60000, early));
                return;
            }
            if (early > 1) {
                pace.start(int(early)); // This clock runs slightly ahead; the day ends in a moment.
                return;
            }
            bool match = false;
            const bool borrowed = vault.withCredentials(
                account.registration.id,
                [&](const CredentialSet& values) {
                    match = assetsCredentialBinding(account.registration, values) == account.binding;
                    if (match)
                        request = historyRequest(account, queue.head(), values, serverNow, &error);
                },
                &error);
            if (!active || !borrowed || !match || !vault.isUnlocked()) {
                wipe(request);
                if (active)
                    fail(QStringLiteral("계좌 연결이 바뀌었어요. 내 계좌에서 다시 확인해 주세요."), true);
                return;
            }
        }
        if (request.url.isEmpty() || !NetworkTradingTransport::allowed(request)) {
            wipe(request);
            fail(QStringLiteral("허용된 조회 범위를 확인하지 못했어요. 내 계좌에서 연결을 확인해 주세요."), true);
            return;
        }
        const auto wait = TradingRequestLimits::shared()->remainingMs(request.url);
        if (wait > 0) {
            wipe(request);
            fail(QStringLiteral("거래소 요청 제한이 끝난 뒤 다시 조회합니다."), false, wait);
            return;
        }
        awaiting = ++token;
        requestAge.start();
        lastSend.start();
        transport->send(awaiting, request);
        wipe(request);
    }
    void receive(quint64 id, const HttpResult& response) {
        if (!active || !id || id != awaiting || !vault.isUnlocked())
            return;
        awaiting = 0;
        if (response.status == 429 || response.status == 418 || response.localRetryAfterSeconds > 0) {
            fail(QStringLiteral("거래소 요청 제한이 풀리면 다시 확인합니다."), false,
                 qMax<qint64>(60000, qMax(TradingRequestLimits::retryAfterMs(response),
                                          qint64(response.localRetryAfterSeconds) * 1000)));
            return;
        }
        if (readingClock) {
            const auto record = codecAccount(account);
            const auto parsed = binance() ? BinanceUsdmAdapter(record).parse(Operation::Time, response, {})
                                          : OkxAdapter(record).parse(Operation::Time, response, {});
            if (!parsed.ok || !binanceReadTimeUsable(requestAge.elapsed()) ||
                qAbs(parsed.serverTimeMs - now()) > 120000) {
                fail(QStringLiteral("거래소 기준 시간을 확인할 수 없어요. 기기 시간과 네트워크를 확인해 주세요."),
                     false, 60000);
                return;
            }
            serverTime = parsed.serverTimeMs;
            clockAge.start();
            readingClock = false;
            if (!bounded) {
                // The exchange clock, not this one, decides how much of the
                // time after midnight can be asked for already.
                bounded = true;
                for (auto& query : queue)
                    if (query.until > dayEnd)
                        query.until = qMax(dayEnd, qMin(query.until, serverTime - 2000));
            }
            // This time read does not count as a private-history page.
            lastSend.invalidate();
            pace.start(0);
            return;
        }
        ++pages;
        const auto query = queue.dequeue();
        const auto page = historyResponse(account, query, response);
        if (page.result == Page::Result::Error || page.result == Page::Result::Permission ||
            page.result == Page::Result::Limited) {
            fail(page.reason, page.result == Page::Result::Permission,
                 page.result == Page::Result::Limited ? 60000 : 0);
            return;
        }
        for (const auto& row : page.events) {
            // OKX filters on record production time. Assign a fill only by its
            // execution time after the late-arrival overlap has been fetched.
            const bool inside = dayOf(row.time) == date;
            const bool counterpart = binance() && (posting(row) || row.kind == Event::Kind::Fill);
            if (!inside && !counterpart)
                continue;
            auto& rows = inside ? result : nearby;
            if (rows.contains(row.id) && rows[row.id] != row) {
                fail(QStringLiteral("페이지 사이에 원본 금액이 달라졌어요. 전체 날짜를 다시 조회합니다."));
                return;
            }
            rows.insert(row.id, row);
            // The fill of a late posting may be the only trade in its symbol.
            if (query.operation == Operation::ReportIncome && !row.symbol.isEmpty() && !discovered)
                symbols.insert(row.symbol);
        }
        const auto continued = continueQuery(query, page);
        for (auto i = continued.crbegin(); i != continued.crend(); ++i)
            queue.prepend(*i);
        pace.start(0);
    }
};
HistoryReader::HistoryReader(Vault& vault, TradingTransport* transport, QObject* parent, std::function<qint64()> now)
    : QObject(parent), d_(std::make_unique<Private>(this, vault, transport, std::move(now))) {
    connect(&d_->pace, &QTimer::timeout, this, [this] { d_->advance(); });
    connect(d_->transport, &TradingTransport::finished, this,
            [this](quint64 token, const HttpResult& result) { d_->receive(token, result); });
    connect(&vault, &Vault::aboutToLock, this, &HistoryReader::stop);
    connect(&vault, &Vault::accountsChanged, this, &HistoryReader::stop);
}
HistoryReader::~HistoryReader() {
    if (d_->transport)
        disconnect(d_->transport, nullptr, this, nullptr);
    d_->reset();
}
void HistoryReader::stop() {
    d_->reset();
}
bool HistoryReader::busy() const {
    return d_->active;
}
bool HistoryReader::needsPermission() const {
    return d_->permission;
}
qint64 HistoryReader::retryAfterMs() const {
    return d_->retryMs;
}
bool HistoryReader::allSymbolsKnown() const {
    return d_->coverage;
}
QStringList HistoryReader::queriedSymbols() const {
    return Private::sorted(d_->symbols);
}
const QMap<QString, Event>& HistoryReader::events() const {
    return d_->result;
}
const QString& HistoryReader::message() const {
    return d_->status;
}
bool HistoryReader::start(const Account& account, QDate date) {
    if (!d_->vault.isUnlocked() || d_->active || !d_->transport || !date.isValid() || account.binding.isEmpty() ||
        account.registration.id.isEmpty())
        return false;
    const auto now = d_->now();
    const auto first = midnight(date), until = midnight(date.addDays(1));
    const auto oldest = QDateTime::fromMSecsSinceEpoch(now, seoul()).addMonths(-3).toMSecsSinceEpoch();
    if (first <= 0 || until > now || first < oldest)
        return false;
    d_->reset();
    d_->account = account;
    d_->date = date;
    d_->dayStart = first;
    d_->dayEnd = until;
    if (d_->binance()) {
        for (const auto& symbol : account.symbols)
            if (binanceUsdmSymbolValid(symbol))
                d_->symbols.insert(symbol);
        // Postings up to a minute away name the symbols of fills next to midnight.
        d_->queue.enqueue(
            {Operation::ReportIncome, {}, {}, {}, {}, qMax(first - PostingSlackMs, oldest), until + PostingSlackMs});
    } else if (account.registration.provider == "okx") {
        d_->coverage = true;
        for (const auto& family : account.markets) {
            // Allow late records through the correction run, without moving
            // their original fillTime into a different calendar day. The first
            // server time cuts both overlaps back to what already happened.
            d_->queue.enqueue({Operation::FillHistory, {}, family, {}, {}, first, until + LateRecordMs});
            if (family != "SPOT") // Perpetual-style contracts are listed as FUTURES.
                for (const auto& sub : QStringList{"173", "174"})
                    d_->queue.enqueue({Operation::FundingHistory, {}, family, sub, {}, first, until});
        }
    }
    if (d_->queue.isEmpty()) {
        d_->reset();
        return false;
    }
    for (const auto& q : std::as_const(d_->queue))
        if (!allowed(account, q)) {
            d_->reset();
            return false;
        }
    d_->active = true;
    d_->pace.start(0);
    return true;
}
} // namespace keefi::report
