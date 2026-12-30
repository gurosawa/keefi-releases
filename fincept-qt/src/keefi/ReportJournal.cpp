#include "keefi/ReportJournal.h"

#include "keefi/AssetValuation.h"
#include "keefi/TradingTypes.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUuid>

#include <algorithm>

namespace keefi::report {
namespace {
bool fail(QString* error, const QString& message) {
    if (error)
        *error = message;
    return false;
}
bool textOk(const QString& s, qsizetype limit = 256, bool multiline = false) {
    if (s.size() > limit || !s.isValidUtf16())
        return false;
    for (auto c : s)
        if ((c.category() == QChar::Other_Control && !(multiline && (c == '\n' || c == '\t'))) || c == QChar(0x202e) ||
            c == QChar(0x202d))
            return false;
    return true;
}
bool fieldsOk(const QMap<QString, QString>& fields) {
    if (fields.size() > 128)
        return false;
    for (auto it = fields.cbegin(); it != fields.cend(); ++it)
        if (it.key().trimmed().isEmpty() || !textOk(it.key(), 160) || !textOk(it.value(), 16384, true))
            return false;
    return true;
}
bool validAmount(const QString& text) {
    return text.isEmpty() || number(text) == text;
}
bool validPositive(const QString& text) {
    return text.isEmpty() || (number(text) == text && decimal::positive(text));
}
bool validTimestamp(qint64 time) {
    return time > 0 && time < 32503680000000LL; // Reject seconds misread as modern ms at the import boundary.
}
QJsonObject strings(const QMap<QString, QString>& values) {
    QJsonObject result;
    for (auto it = values.cbegin(); it != values.cend(); ++it)
        result.insert(it.key(), it.value());
    return result;
}
QMap<QString, QString> mapOf(const QJsonValue& value) {
    QMap<QString, QString> fields;
    const auto obj = value.toObject();
    for (auto i = obj.begin(); i != obj.end(); ++i)
        fields.insert(i.key(), i.value().toString());
    return fields;
}
QStringList listOf(const QJsonValue& value) {
    QStringList result;
    for (auto item : value.toArray())
        result.append(item.toString());
    return result;
}
QJsonObject observation(const Observation& o) {
    QJsonObject row{
        {"value", o.value}, {"scope", o.scope}, {"currency", o.currency}, {"time", o.time}, {"complete", o.complete}};
    if (o.before || o.after) {
        row["before"] = o.before;
        row["after"] = o.after;
    }
    if (!o.reason.isEmpty())
        row["reason"] = o.reason;
    if (!o.reads.isEmpty()) {
        QJsonObject reads;
        for (auto it = o.reads.cbegin(); it != o.reads.cend(); ++it)
            reads[it.key()] = QJsonArray{it->from, it->until};
        row["reads"] = reads;
    }
    return row;
}
Observation observation(const QJsonValue& value) {
    const auto o = value.toObject();
    Observation row{o["value"].toString(),  o["scope"].toString(),   o["currency"].toString(), o["time"].toInteger(),
                    o["complete"].toBool(), o["before"].toInteger(), o["after"].toInteger(),   o["reason"].toString()};
    const auto reads = o["reads"].toObject();
    for (auto it = reads.constBegin(); it != reads.constEnd(); ++it)
        row.reads.insert(it.key(), {it.value()[0].toInteger(), it.value()[1].toInteger()});
    return row;
}
} // namespace

bool validCurrency(const QString& code) {
    static const QRegularExpression rx(QStringLiteral("\\A[A-Z0-9]{1,16}\\z"));
    return rx.match(code).hasMatch();
}
const QTimeZone& seoul() {
    static const QTimeZone zone("Asia/Seoul");
    return zone;
}
qint64 midnight(QDate date) {
    return date.startOfDay(seoul()).toMSecsSinceEpoch();
}
QDate dayOf(qint64 ms) {
    return QDateTime::fromMSecsSinceEpoch(ms, seoul()).date();
}
QString dateKey(QDate date) {
    return date.toString(Qt::ISODate);
}
QString reviewKey(QDate date, const QString& scope) {
    return "day/" + dateKey(date) + "/" + scope;
}
QString newId() {
    return "trade/" + QUuid::createUuid().toString(QUuid::WithoutBraces);
}
QString idFor(const QString& type, const QStringList& parts) {
    // JSON length boundaries avoid collisions between adjacent user-defined fields.
    const auto bytes = QJsonDocument(QJsonArray::fromStringList(parts)).toJson(QJsonDocument::Compact);
    return type + "/" + QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
QString number(const QString& input) {
    const bool negative = input.startsWith('-');
    const auto digits = negative || input.startsWith('+') ? input.mid(1) : input;
    if (digits.size() > 161 || !decimal::valid(digits))
        return {};
    const auto normalized = decimal::normalize(digits);
    return negative && normalized != "0" ? '-' + normalized : normalized;
}
QString negate(const QString& value) {
    if (value.isEmpty() || value == "0")
        return value;
    return value.startsWith('-') ? value.mid(1) : '-' + value;
}
QString difference(const QString& left, const QString& right) {
    return left.isEmpty() || right.isEmpty() ? QString{} : sumAssetAmounts({left, negate(right)});
}
QString showMoney(const QString& value, const QString& currency) {
    if (value.isEmpty())
        return QStringLiteral("—");
    auto text = value;
    const auto end = text.indexOf('.');
    for (auto pos = (end < 0 ? text.size() : end) - 3; pos > (text.startsWith('-') ? 1 : 0); pos -= 3)
        text.insert(pos, ',');
    return text + (currency == "KRW" ? QStringLiteral("원") : " " + currency);
}
QString DailySummary::label() const {
    switch (state) {
        case State::Corrected:
            return QStringLiteral("보정 완료");
        case State::Provisional:
            return QStringLiteral("잠정");
        default:
            return QStringLiteral("자료 부족");
    }
}
DailySummary summarize(const Day& day) {
    DailySummary out;
    if (!day.date.isValid() || day.scope.isEmpty() || !validCurrency(day.currency)) {
        out.reason = QStringLiteral("기준 날짜와 조회 범위를 확인해 주세요.");
        return out;
    }
    const auto begin = midnight(day.date), end = midnight(day.date.addDays(1));
    auto at = [&](const Observation& o, qint64 boundary) {
        return o.complete && o.time == boundary && o.scope == day.scope && o.currency == day.currency ? number(o.value)
                                                                                                      : QString{};
    };
    out.opening = at(day.opening, begin);
    out.closing = at(day.closing, end);
    out.change = difference(out.closing, out.opening);
    if (day.flowsComplete && day.flowScope == day.scope && day.flowCurrency == day.currency && day.flowStart == begin &&
        day.flowEnd == end)
        out.deposit = number(day.netDeposit);
    out.profit = day.disputed ? QString{} : difference(out.change, out.deposit);
    if (out.profit.isEmpty()) {
        QStringList issues;
        if (out.opening.isEmpty())
            issues << QStringLiteral("기초 평가액");
        if (out.closing.isEmpty())
            issues << QStringLiteral("기말 평가액");
        if (out.deposit.isEmpty())
            issues << QStringLiteral("외부 입출금");
        const auto unread = out.closing.isEmpty() && !day.closing.reason.isEmpty() ? day.closing.reason
                            : out.opening.isEmpty()                                ? day.opening.reason
                            : out.closing.isEmpty()                                ? QString{}
                                                                                   : day.flowIssue;
        out.reason =
            !day.issue.isEmpty() ? day.issue
            : !unread.isEmpty()  ? unread
            : issues.isEmpty()
                ? QStringLiteral("금액 범위를 확인해 주세요.")
                : QStringLiteral("같은 범위의 %1 자료가 필요해요. 명세서를 가져와 주세요.").arg(issues.join(" · "));
    } else {
        out.state =
            day.finalRead && day.issue.isEmpty() ? DailySummary::State::Corrected : DailySummary::State::Provisional;
        out.reason = day.issue;
    }
    return out;
}
QSet<QString> tradeScopes(const Journal& book, const QString& scope) {
    if (scope.isEmpty())
        return {};
    const auto metadata = book.sync.value(scope).toObject();
    if (scope == PersonalScope || !metadata.value("aggregate").toBool())
        return {scope};
    // Older portfolio records lack membership evidence. Show their daily
    // valuations but do not guess the source of a trade from its alias.
    QSet<QString> result;
    static const QRegularExpression accountId(QStringLiteral("\\Aaccount/[0-9a-f]{64}\\z"));
    for (const auto& item : metadata.value("tradeScopes").toArray()) {
        const auto id = item.toString();
        if (id != scope && accountId.match(id).hasMatch() &&
            !book.sync.value(id).toObject().value("aggregate").toBool())
            result.insert(id);
    }
    return result;
}

namespace {
// Whether two amounts of the same thing contradict each other. A statement may leave out what is below one won
// or one cent.
bool contradicts(const QString& a, const QString& b, const QString& currency) {
    static const QMap<QString, QString> units{{"KRW", "1"}, {"USD", "0.01"}, {"USDT", "0.01"}, {"USDC", "0.01"}};
    if (a.isEmpty() || b.isEmpty() || a == b)
        return false;
    const auto gap = difference(a, b), unit = units.value(currency);
    return unit.isEmpty() || gap.isEmpty() || decimal::compare(gap.startsWith('-') ? gap.mid(1) : gap, unit) >= 0;
}
Day completedDay(const Journal& book, QDate date, const QString& scope) {
    const auto key = reviewKey(date, scope);
    auto day = book.days.value(key);
    // Correct asset arithmetic remains available even when an individual
    // market has not completed its noon history check. Never promote the
    // whole report on the strength of a different day's successful read.
    if (day.finalRead && book.sync.value(scope).toObject().value("aggregate").toBool()) {
        for (const auto& market : tradeScopes(book, scope)) {
            const auto meta = book.sync.value(market).toObject();
            const auto dateId = dateKey(date);
            if (meta.value("historyChecks").toObject().value(dateId).toInt() != 2 ||
                meta.value("missingSourceRows").toObject().contains(dateId)) {
                day.finalRead = false;
                if (day.issue.isEmpty())
                    day.issue = QStringLiteral(
                        "일부 시장의 정오 체결·비용 확인이 남아 있어요. 해당 계좌의 이력을 확인해 주세요.");
                break;
            }
        }
    }
    if (!book.statements.contains(key))
        return day;
    const auto statement = book.statements.value(key);
    if (!day.date.isValid())
        return statement;
    completeWithStatement(day, statement);
    return day;
}
} // namespace
Day effectiveDay(const Journal& book, QDate date, const QString& scope) {
    auto day = completedDay(book, date, scope);
    const auto stated = [&](int offset) { return book.statements.contains(reviewKey(date.addDays(offset), scope)); };
    // What the app read itself is shared by the days on both sides of a midnight.
    const bool personal = scope == PersonalScope;
    if (!day.date.isValid() || !(personal || stated(-1) || stated(0) || stated(1)))
        return day;
    // With a statement, or in the diary, they may have two different balances. Then either profit can be wrong.
    const auto own = summarize(day);
    const auto differs = [&](int offset) {
        const auto other = completedDay(book, date.addDays(offset), scope);
        const auto sums = summarize(other);
        return other.currency == day.currency && (offset < 0 ? contradicts(sums.closing, own.opening, day.currency)
                                                             : contradicts(own.closing, sums.opening, day.currency));
    };
    const bool before = differs(-1);
    if (before || differs(1)) {
        if (day.issue.isEmpty())
            day.issue = QStringLiteral("%1 두 날의 %2 대조해 주세요.")
                            .arg(before ? QStringLiteral("전날 기말과 이날 기초가 달라요.")
                                        : QStringLiteral("이날 기말과 다음 날 기초가 달라요."),
                                 personal ? QStringLiteral("기록을") : QStringLiteral("명세서를"));
        day.finalRead = false;
        day.disputed = true;
    }
    return day;
}
bool completeWithStatement(Day& day, const Day& statement) {
    const auto left = summarize(day), right = summarize(statement);
    day.outdated = statement.outdated;
    const auto disagrees = [&day](const QString& a, const QString& b) { return contradicts(a, b, day.currency); };
    if (day.currency != statement.currency || disagrees(left.opening, right.opening) ||
        disagrees(left.closing, right.closing) || disagrees(left.deposit, right.deposit) ||
        disagrees(left.profit, statement.reportedPnl)) {
        day.issue = QStringLiteral("명세서와 자동 조회 값이 다릅니다. 원본을 대조해 주세요.");
        day.finalRead = false;
        day.disputed = true;
        // The deposit is no less certain, unless it is what differs.
        if (day.currency == statement.currency && disagrees(left.deposit, right.deposit))
            day.flowsComplete = false;
        day.reportedPnl = statement.reportedPnl;
        return false;
    }
    if (left.opening.isEmpty() && !right.opening.isEmpty())
        day.opening = statement.opening;
    if (left.closing.isEmpty() && !right.closing.isEmpty())
        day.closing = statement.closing;
    if (left.deposit.isEmpty() && !right.deposit.isEmpty() && statement.outdated) {
        day.flowIssue = QStringLiteral(
            "명세서를 가져온 뒤에 이 날짜의 입출금 기록이 바뀌었어요. 새 명세서로 순입금을 확인해 주세요.");
    } else if (left.deposit.isEmpty() && !right.deposit.isEmpty()) {
        day.netDeposit = statement.netDeposit;
        day.flowStart = statement.flowStart;
        day.flowEnd = statement.flowEnd;
        day.flowScope = statement.flowScope;
        day.flowCurrency = statement.flowCurrency;
        day.flowsComplete = true;
        day.flowIssue.clear();
    }
    day.source = QStringLiteral("원장 및 확인한 명세서");
    day.updated = qMax(day.updated, statement.updated);
    day.reportedPnl = statement.reportedPnl;
    day.columns = statement.columns;
    if (disagrees(summarize(day).profit, day.reportedPnl)) {
        day.issue = QStringLiteral("보완 후 손익이 명세서와 달라요. 입출금과 마감 금액을 확인해 주세요.");
        day.finalRead = false;
        day.disputed = true;
        return false;
    }
    return true;
}

bool Review::empty() const {
    return plan.isEmpty() && memo.isEmpty() && strategy.isEmpty() && reason.isEmpty() && target.isEmpty() &&
           stop.isEmpty() && risk.isEmpty() && emotion.isEmpty() && mistake.isEmpty() && draft.isEmpty() &&
           tags.isEmpty() && columns.isEmpty() && photo.isEmpty();
}
bool validDay(const Day& d) {
    if (!d.date.isValid() || d.scope.isEmpty() || !textOk(d.scope) || !validCurrency(d.currency) ||
        !validAmount(d.netDeposit) || !validAmount(d.reportedPnl) || !textOk(d.source) ||
        !textOk(d.issue, 2048, true) || !textOk(d.flowIssue, 2048, true) || !fieldsOk(d.columns) ||
        !fieldsOk(d.transferDigests) || !textOk(d.flowScope) || !textOk(d.flowCurrency, 16) || d.updated < 0)
        return false;
    for (const auto& o : {d.opening, d.closing}) {
        if (!validAmount(o.value) || !textOk(o.scope) || !textOk(o.currency, 16) || !textOk(o.reason) || o.time < 0 ||
            ((o.before || o.after) && (o.before <= 0 || o.before > o.time || o.after < o.time)) ||
            (!o.reads.isEmpty() && !o.before))
            return false;
        for (auto it = o.reads.cbegin(); it != o.reads.cend(); ++it)
            if (it.key().isEmpty() || !textOk(it.key()) || it->from <= 0 || it->until <= it->from)
                return false;
    }
    return true;
}
bool closesBeforeEntry(const Trade& t) {
    return t.closed && (t.closedDay ? dayOf(t.closed) < dayOf(t.opened) : t.closed < t.opened);
}
bool validTrade(const Trade& t, QString* error) {
    const auto dated = [](bool dayOnly, qint64 time) { return !dayOnly || (time && time == midnight(dayOf(time))); };
    if (!t.id.startsWith("trade/") || t.scope.isEmpty() || t.symbol.trimmed().isEmpty() ||
        t.provider.trimmed().isEmpty() || t.side.isEmpty() || !validCurrency(t.currency) || !validTimestamp(t.opened) ||
        (t.closed && !validTimestamp(t.closed)) || closesBeforeEntry(t) || !dated(t.openedDay, t.opened) ||
        !dated(t.closedDay, t.closed))
        return fail(error, QStringLiteral("거래소·종목·방향·통화와 진입 및 종료 시각을 확인해 주세요."));
    if (!validPositive(t.quantity) || !validPositive(t.entryPrice) || !validPositive(t.exitPrice) ||
        !validAmount(t.pnl) || !validAmount(t.cost) || (!t.closed && !t.pnl.isEmpty()))
        return fail(error, QStringLiteral("수량·가격은 양수로 입력하고 실현손익에는 종료 시각을 지정해 주세요."));
    for (const auto& value : {t.id, t.scope, t.provider, t.alias, t.market, t.symbol, t.side, t.sourceId, t.exclusion})
        if (!textOk(value))
            return fail(error, QStringLiteral("거래 정보에 허용되지 않는 문자나 긴 값이 있어요."));
    if (!fieldsOk(t.columns))
        return fail(error, QStringLiteral("사용자 열 이름과 값의 길이를 확인해 주세요."));
    return true;
}
bool validEvent(const Event& e) {
    const bool fill = e.kind == Event::Kind::Fill;
    if (int(e.kind) < 0 || int(e.kind) > int(Event::Kind::Other) || !e.id.startsWith("event/") ||
        e.sourceId.isEmpty() || e.scope.isEmpty() || e.provider.isEmpty() || !validTimestamp(e.time) ||
        e.recorded < 0 || !validAmount(e.amount) || !validAmount(e.cost) || !validPositive(e.quantity) ||
        !validPositive(e.price) || (!e.currency.isEmpty() && !validCurrency(e.currency)) ||
        (!e.costCurrency.isEmpty() && !validCurrency(e.costCurrency)))
        return false;
    if (fill &&
        (e.quantity.isEmpty() || e.price.isEmpty() || e.symbol.isEmpty() || (e.side != "BUY" && e.side != "SELL")))
        return false;
    if (!fill && (e.amount.isEmpty() || e.currency.isEmpty()))
        return false;
    for (const auto& value : {e.id, e.sourceId, e.orderId, e.scope, e.provider, e.market, e.symbol, e.side,
                              e.positionSide, e.transferRef, e.peerScope, e.tradeRef, e.sourceType})
        if (!textOk(value))
            return false;
    return true;
}
bool validReview(const Review& r) {
    if (!r.plan.isEmpty() && !QStringList{"계획대로", "일부 변경", "충동 매매"}.contains(r.plan))
        return false;
    for (const auto& field : {r.memo, r.strategy, r.reason, r.emotion, r.mistake})
        if (!textOk(field, 8192, true))
            return false;
    for (const auto& value : {r.target, r.stop, r.risk})
        if (!validAmount(value))
            return false;
    if (r.tags.size() > 64 || r.anchors.size() > 50000)
        return false;
    for (const auto& tag : r.tags)
        if (!textOk(tag, 128))
            return false;
    for (const auto& id : r.anchors)
        if (!id.startsWith("event/") || !textOk(id))
            return false;
    return fieldsOk(r.columns) && textOk(r.draft, 65536, true) && r.photo.size() <= 4 * 1024 * 1024;
}
namespace {
bool coversReview(const Review& note, const Trade& trade) {
    if (note.anchors.isEmpty())
        return true;
    if (note.anchors.size() > trade.fills.size())
        return false;
    const QSet<QString> fills(trade.fills.cbegin(), trade.fills.cend());
    return std::all_of(note.anchors.cbegin(), note.anchors.cend(), [&](const auto& id) { return fills.contains(id); });
}
} // namespace
Review linkedReview(const Journal& book, const Trade& trade) {
    const auto found = book.reviews.constFind(trade.id);
    return found != book.reviews.cend() && coversReview(*found, trade) ? *found : Review{};
}
QStringList unlinkedReviews(const Journal& book, const QList<Trade>& trades) {
    QHash<QString, const Trade*> rows;
    for (const auto& trade : trades)
        if (book.reviews.contains(trade.id))
            rows.insert(trade.id, &trade);
    QStringList result;
    for (auto it = book.reviews.cbegin(); it != book.reviews.cend(); ++it) {
        if (it.key().startsWith("day/"))
            continue;
        const auto* trade = rows.value(it.key(), nullptr);
        if (!trade || !coversReview(*it, *trade))
            result.append(it.key());
    }
    return result;
}
bool relinkReview(Journal& book, const QString& from, const Trade& target) {
    if (!book.reviews.contains(from) || from.startsWith("day/") || target.id.isEmpty() ||
        (target.id != from && book.reviews.contains(target.id)))
        return false;
    auto review = book.reviews.take(from);
    review.anchors = target.fills;
    book.reviews.insert(target.id, review);
    return true;
}
bool removableTrade(const Journal& book, const Trade& trade) {
    if (trade.fills.isEmpty())
        return book.trades.contains(trade.id);
    return std::all_of(trade.fills.cbegin(), trade.fills.cend(),
                       [&](const auto& id) { return book.events.value(id).scope == PersonalScope; });
}
bool removeTrade(Journal& book, const Trade& trade) {
    if (!removableTrade(book, trade))
        return false;
    book.trades.remove(trade.id);
    for (const auto& id : trade.fills)
        book.events.remove(id);
    book.reviews.remove(trade.id);
    return true;
}

QJsonObject encodeJournal(const Journal& book) {
    QJsonObject events, trades, days, reviews;
    for (const auto& e : book.events) {
        events[e.id] = QJsonObject{{"kind", int(e.kind)},
                                   {"source", e.sourceId},
                                   {"order", e.orderId},
                                   {"tradeRef", e.tradeRef},
                                   {"sourceType", e.sourceType},
                                   {"scope", e.scope},
                                   {"provider", e.provider},
                                   {"market", e.market},
                                   {"symbol", e.symbol},
                                   {"side", e.side},
                                   {"position", e.positionSide},
                                   {"quantity", e.quantity},
                                   {"price", e.price},
                                   {"amount", e.amount},
                                   {"currency", e.currency},
                                   {"cost", e.cost},
                                   {"feeCurrency", e.costCurrency},
                                   {"transfer", e.transferRef},
                                   {"peer", e.peerScope},
                                   {"time", e.time},
                                   {"recorded", e.recorded}};
    }
    for (const auto& t : book.trades) {
        trades[t.id] = QJsonObject{{"scope", t.scope},
                                   {"alias", t.alias},
                                   {"provider", t.provider},
                                   {"market", t.market},
                                   {"symbol", t.symbol},
                                   {"side", t.side},
                                   {"currency", t.currency},
                                   {"quantity", t.quantity},
                                   {"entry", t.entryPrice},
                                   {"exit", t.exitPrice},
                                   {"cost", t.cost},
                                   {"pnl", t.pnl},
                                   {"opened", t.opened},
                                   {"closed", t.closed},
                                   {"openedDay", t.openedDay},
                                   {"closedDay", t.closedDay},
                                   {"source", t.sourceId},
                                   {"exclusion", t.exclusion},
                                   {"columns", strings(t.columns)}};
    }
    const auto encodeDays = [](const QMap<QString, Day>& records) {
        QJsonObject days;
        for (const auto& d : records) {
            QJsonObject row{{"date", dateKey(d.date)},
                            {"scope", d.scope},
                            {"currency", d.currency},
                            {"opening", observation(d.opening)},
                            {"closing", observation(d.closing)},
                            {"deposit", d.netDeposit},
                            {"flowScope", d.flowScope},
                            {"flowCurrency", d.flowCurrency},
                            {"flowStart", d.flowStart},
                            {"flowEnd", d.flowEnd},
                            {"flowsComplete", d.flowsComplete},
                            {"updated", d.updated},
                            {"final", d.finalRead},
                            {"reportedPnl", d.reportedPnl},
                            {"source", d.source},
                            {"issue", d.issue},
                            {"columns", strings(d.columns)}};
            if (!d.flowIssue.isEmpty())
                row["flowIssue"] = d.flowIssue;
            if (!d.transferDigests.isEmpty())
                row["transferDigests"] = strings(d.transferDigests);
            if (d.outdated)
                row["outdated"] = true;
            days[reviewKey(d.date, d.scope)] = row;
        }
        return days;
    };
    days = encodeDays(book.days);
    for (auto it = book.reviews.cbegin(); it != book.reviews.cend(); ++it) {
        const auto& r = it.value();
        reviews[it.key()] = QJsonObject{{"plan", r.plan},
                                        {"memo", r.memo},
                                        {"strategy", r.strategy},
                                        {"reason", r.reason},
                                        {"target", r.target},
                                        {"stop", r.stop},
                                        {"risk", r.risk},
                                        {"emotion", r.emotion},
                                        {"mistake", r.mistake},
                                        {"draft", r.draft},
                                        {"tags", QJsonArray::fromStringList(r.tags)},
                                        {"anchors", QJsonArray::fromStringList(r.anchors)},
                                        {"columns", strings(r.columns)},
                                        {"photo", QString::fromLatin1(r.photo.toBase64())}};
    }
    return {{"version", 1},
            {"events", events},
            {"trades", trades},
            {"days", days},
            {"statements", encodeDays(book.statements)},
            {"reviews", reviews},
            {"columns", QJsonArray::fromStringList(book.columns)},
            {"mappings", book.mappings},
            {"templates", strings(book.templates)},
            {"sync", book.sync}};
}

bool decodeJournal(const QJsonObject& doc, Journal* output, QString* error) {
    auto invalid = [&] {
        return fail(error,
                    QStringLiteral("리포트 저장 형식이나 데이터 범위를 확인해 주세요. 원본은 변경하지 않았어요."));
    };
    if (!output || doc["version"].toInt() != 1)
        return invalid();
    Journal book;
    auto compatible = doc;
    auto events = doc["events"].toObject();
    auto trades = doc["trades"].toObject();
    const auto days = doc["days"].toObject(), reviews = doc["reviews"].toObject();
    if (events.size() > 100000 || trades.size() > 50000 || days.size() > 50000 || reviews.size() > 50000)
        return invalid();
    for (auto it = events.begin(); it != events.end(); ++it) {
        auto o = it.value().toObject();
        if (!o.contains("tradeRef"))
            o["tradeRef"] = QString{};
        if (!o.contains("sourceType"))
            o["sourceType"] = QString{};
        it.value() = o;
        Event e;
        e.tradeRef = o["tradeRef"].toString();
        e.sourceType = o["sourceType"].toString();
        e.id = it.key();
        e.kind = Event::Kind(o["kind"].toInt(-1));
        e.sourceId = o["source"].toString();
        e.orderId = o["order"].toString();
        e.scope = o["scope"].toString();
        e.provider = o["provider"].toString();
        e.market = o["market"].toString();
        e.symbol = o["symbol"].toString();
        e.side = o["side"].toString();
        e.positionSide = o["position"].toString();
        e.quantity = o["quantity"].toString();
        e.price = o["price"].toString();
        e.amount = o["amount"].toString();
        e.currency = o["currency"].toString();
        e.cost = o["cost"].toString();
        e.costCurrency = o["feeCurrency"].toString();
        e.transferRef = o["transfer"].toString();
        e.peerScope = o["peer"].toString();
        e.time = o["time"].toInteger();
        e.recorded = o["recorded"].toInteger();
        if (!validEvent(e))
            return invalid();
        book.events.insert(e.id, e);
    }
    for (auto it = trades.begin(); it != trades.end(); ++it) {
        auto o = it.value().toObject();
        if (!o.contains("openedDay") && !o.contains("closedDay")) {
            o["openedDay"] = o["closedDay"] = false;
            it.value() = o;
        }
        Trade t;
        t.id = it.key();
        t.scope = o["scope"].toString();
        t.alias = o["alias"].toString();
        t.provider = o["provider"].toString();
        t.market = o["market"].toString();
        t.symbol = o["symbol"].toString();
        t.side = o["side"].toString();
        t.currency = o["currency"].toString();
        t.quantity = o["quantity"].toString();
        t.entryPrice = o["entry"].toString();
        t.exitPrice = o["exit"].toString();
        t.cost = o["cost"].toString();
        t.pnl = o["pnl"].toString();
        t.opened = o["opened"].toInteger();
        t.closed = o["closed"].toInteger();
        t.openedDay = o["openedDay"].toBool();
        t.closedDay = o["closedDay"].toBool();
        t.sourceId = o["source"].toString();
        t.exclusion = o["exclusion"].toString();
        t.columns = mapOf(o["columns"]);
        if (!validTrade(t))
            return invalid();
        book.trades.insert(t.id, t);
    }
    auto loadDays = [&](const QJsonObject& entries, QMap<QString, Day>& target) {
        if (entries.size() > 50000)
            return false;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            const auto o = it.value().toObject();
            Day d;
            d.date = QDate::fromString(o["date"].toString(), Qt::ISODate);
            d.scope = o["scope"].toString();
            d.currency = o["currency"].toString();
            d.opening = observation(o["opening"]);
            d.closing = observation(o["closing"]);
            d.netDeposit = o["deposit"].toString();
            d.flowScope = o["flowScope"].toString();
            d.flowCurrency = o["flowCurrency"].toString();
            d.flowStart = o["flowStart"].toInteger();
            d.flowEnd = o["flowEnd"].toInteger();
            d.flowsComplete = o["flowsComplete"].toBool();
            d.updated = o["updated"].toInteger();
            d.finalRead = o["final"].toBool();
            d.reportedPnl = o["reportedPnl"].toString();
            d.source = o["source"].toString();
            d.issue = o["issue"].toString();
            d.flowIssue = o["flowIssue"].toString();
            d.transferDigests = mapOf(o["transferDigests"]);
            d.outdated = o["outdated"].toBool();
            d.columns = mapOf(o["columns"]);
            if (!validDay(d) || reviewKey(d.date, d.scope) != it.key())
                return invalid();
            target.insert(it.key(), d);
        }
        return true;
    };
    if (!compatible.contains("statements"))
        compatible["statements"] = QJsonObject{};
    if (!loadDays(days, book.days) || !loadDays(doc["statements"].toObject(), book.statements))
        return invalid();
    for (auto it = reviews.begin(); it != reviews.end(); ++it) {
        const auto o = it.value().toObject();
        Review r;
        r.plan = o["plan"].toString();
        r.memo = o["memo"].toString();
        r.strategy = o["strategy"].toString();
        r.reason = o["reason"].toString();
        r.target = o["target"].toString();
        r.stop = o["stop"].toString();
        r.risk = o["risk"].toString();
        r.emotion = o["emotion"].toString();
        r.mistake = o["mistake"].toString();
        r.draft = o["draft"].toString();
        r.tags = listOf(o["tags"]);
        r.anchors = listOf(o["anchors"]);
        r.columns = mapOf(o["columns"]);
        r.photo = QByteArray::fromBase64(o["photo"].toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (!textOk(it.key(), 300) || (!it.key().startsWith("day/") && !it.key().startsWith("trade/")) ||
            !validReview(r))
            return invalid();
        book.reviews.insert(it.key(), r);
    }
    book.columns = listOf(doc["columns"]);
    book.mappings = doc["mappings"].toObject();
    book.templates = mapOf(doc["templates"]);
    book.sync = doc["sync"].toObject();
    if (book.columns.size() > 128 || book.templates.size() > 64 || book.mappings.size() > 128)
        return invalid();
    QSet<QString> columns;
    for (const auto& name : book.columns) {
        if (!textOk(name, 160) || name.trimmed().isEmpty() || columns.contains(name))
            return invalid();
        columns.insert(name);
    }
    for (auto it = book.templates.cbegin(); it != book.templates.cend(); ++it)
        if (!textOk(it.key(), 160) || !textOk(it.value(), 32768, true))
            return invalid();
    // Fail closed on unknown fields, missing values, lossy conversions or a newer schema.
    compatible["events"] = events;
    compatible["trades"] = trades;
    if (encodeJournal(book) != compatible)
        return invalid();
    *output = std::move(book);
    return true;
}
} // namespace keefi::report
