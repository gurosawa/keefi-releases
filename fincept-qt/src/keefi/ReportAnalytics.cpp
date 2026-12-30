#include "keefi/ReportAnalytics.h"

#include "keefi/AssetValuation.h"
#include "keefi/ReportProjection.h"
#include "keefi/TradingTypes.h"

#include <QDateTime>
#include <QJsonArray>
#include <QLocale>

#include <algorithm>

namespace keefi::report {
namespace {
// An average is as precise as its total. A coin result can be far below 0.000001.
QString divide(const QString& value, int count) {
    if (count < 2 || value.isEmpty())
        return count ? value : QString{};
    const auto divisor = QString::number(count);
    const auto digits = value.contains('.') ? value.size() - value.indexOf('.') - 1 : 0;
    const int precision = std::clamp(int(digits + divisor.size()), 6, 18);
    return value.startsWith('-') ? negate(ratio(value.mid(1), divisor, precision)) : ratio(value, divisor, precision);
}
const QString NoClock = QStringLiteral("시각 미기재");
QString hour(qint64 ms, bool dayOnly) {
    return dayOnly ? NoClock : QDateTime::fromMSecsSinceEpoch(ms, seoul()).toString("HH시");
}
QString add(const QString& amount, const QString& increment) {
    return sumAssetAmounts({amount.isEmpty() ? QStringLiteral("0") : amount, increment});
}
} // namespace
void Metric::append(const QString& net) {
    if (net.isEmpty())
        return;
    total = sumAssetAmounts({count ? total : QString("0"), net});
    ++count;
    if (net == "0")
        ++ties;
    else if (net.startsWith('-')) {
        lossesTotal = add(lossesTotal, net);
        ++losses;
    } else {
        gains = add(gains, net);
        ++wins;
    }
}
QString Metric::average() const {
    return divide(total, count);
}
QString Metric::averageGain() const {
    return divide(gains, wins);
}
QString Metric::averageLoss() const {
    return divide(lossesTotal, losses);
}
QString Metric::winRate() const {
    return count ? QString::number(100.0 * wins / count, 'f', 1) + "%" : QString{};
}

Statistics statistics(const QList<Trade>& trades, const Journal& book, const QString& scope, const QString& currency,
                      qint64 from, qint64 until) {
    Statistics out;
    out.currency = currency;
    out.from = from;
    out.until = until;
    if (from <= 0 || until <= from || dayOf(from).daysTo(dayOf(until - 1)) > 3660)
        return out;
    const auto markets = tradeScopes(book, scope);
    QSet<QString> attributedFunding;
    const auto inside = [=](qint64 t) { return from <= t && t < until; };
    // A date without a clock belongs to its whole day, never to some hours of it.
    const bool wholeDays = from == midnight(dayOf(from)) && until == midnight(dayOf(until));
    const auto counts = [&](qint64 t, bool dayOnly) { return (wholeDays || !dayOnly) && inside(t); };
    const auto undecided = [&](qint64 t, bool dayOnly) {
        return dayOnly && !wholeDays && t < until && midnight(dayOf(t).addDays(1)) > from;
    };
    for (const auto& trade : trades) {
        if (!markets.contains(trade.scope))
            continue;
        const bool entered = counts(trade.opened, trade.openedDay), closed = counts(trade.closed, trade.closedDay);
        const bool partial = std::any_of(trade.realizations.cbegin(), trade.realizations.cend(),
                                         [&](const auto& r) { return inside(r.time); });
        // Without a result a trade belongs to no hour, whatever its clock says.
        if (trade.currency == currency && trade.closed && !trade.pnl.isEmpty() &&
            (undecided(trade.opened, trade.openedDay) || undecided(trade.closed, trade.closedDay)))
            ++out.exclusions[NoClock];
        if (!entered && !closed && !partial)
            continue;
        if (trade.currency != currency) {
            ++out.exclusions[QStringLiteral("다른 통화")];
            continue;
        }
        const auto addGroup = [&](const QString& group, const QString& value, const QString& net) {
            out.groups[group][value.isEmpty() ? QStringLiteral("미기록") : value].append(net);
        };
        // Settlement includes partial closes at their real timestamps. A trade
        // contributes at most once to each exit bucket, however many fills it has.
        auto realized = trade.realizations;
        if (realized.isEmpty() && trade.closed && !trade.pnl.isEmpty())
            realized.append({trade.closed, trade.pnl, trade.currency});
        QMap<QString, QString> hours;
        QStringList amounts;
        const bool dayOnly = trade.realizations.isEmpty() && trade.closedDay;
        for (const auto& e : realized) {
            if (!counts(e.time, dayOnly) || e.amount.isEmpty() || e.currency != currency)
                continue;
            if (!e.fundingEvent.isEmpty())
                attributedFunding.insert(e.fundingEvent);
            ++out.realizationCount;
            amounts.append(e.amount);
            const auto day = dayOf(e.time);
            out.dailyRealized[day] = add(out.dailyRealized.value(day), e.amount);
            auto& bucket = hours[hour(e.time, dayOnly)];
            bucket = add(bucket, e.amount);
        }
        if (!amounts.isEmpty())
            out.exited.append(sumAssetAmounts(amounts));
        for (auto i = hours.begin(); i != hours.end(); ++i)
            addGroup("realizationHour", i.key(), i.value());
        if (!trade.exclusion.isEmpty() || !trade.closed || !trade.opened || trade.pnl.isEmpty()) {
            const auto why = !trade.exclusion.isEmpty() ? trade.exclusion
                             : !trade.closed            ? QStringLiteral("미청산")
                                                        : QStringLiteral("손익·원가 미확인");
            ++out.exclusions[why];
            continue;
        }
        if (entered) {
            out.entered.append(trade.pnl);
            addGroup("entryHour", hour(trade.opened, trade.openedDay), trade.pnl);
        }
        if (!closed)
            continue;
        out.completed.append(trade.pnl);
        const auto review = linkedReview(book, trade);
        addGroup("strategy", review.strategy, trade.pnl);
        addGroup("symbol", trade.symbol, trade.pnl);
        addGroup("weekday", QLocale(QLocale::Korean).dayName(dayOf(trade.closed).dayOfWeek(), QLocale::ShortFormat),
                 trade.pnl);
        addGroup("plan", review.plan, trade.pnl);
        addGroup("mistake", review.mistake, trade.pnl);
    }
    // A fee posted before the observed opening, or without a unique hedge
    // leg, is a known cash entry but must not manufacture a trade or a win.
    QSet<QString> withdrawn;
    for (const auto& market : markets) {
        const auto pending = book.sync.value(market).toObject().value("missingSourceRows").toObject();
        for (const auto& list : pending)
            for (const auto& id : list.toArray())
                withdrawn.insert(id.toString());
    }
    for (const auto& event : book.events) {
        if (event.kind != Event::Kind::Funding || !markets.contains(event.scope) || event.currency != currency ||
            !inside(event.time) || attributedFunding.contains(event.id) || withdrawn.contains(event.id))
            continue;
        out.unassignedFunding.append(event.amount);
    }
    QString peak, drop;
    for (QDate date = dayOf(from); date <= dayOf(until - 1); date = date.addDays(1)) {
        const auto day = effectiveDay(book, date, scope);
        const auto summary = summarize(day);
        const auto begin = midnight(date), end = midnight(date.addDays(1));
        const bool entireDate = begin >= from && end <= until;
        // A diary containing only daily totals is useful for review, but is
        // not equivalent to a verified return or a collection of trades.
        if (entireDate && scope == PersonalScope && day.currency == currency && summary.profit.isEmpty() &&
            !day.reportedPnl.isEmpty() && day.flowStart == begin && day.flowEnd == end)
            out.reportedOnly.insert(date, day.reportedPnl);
        if (day.currency != currency || summary.closing.isEmpty() || !entireDate) {
            ++out.missingDays;
            continue;
        }
        out.balances.insert(date, summary.closing);
        if (!summary.profit.isEmpty())
            out.dailyProfit.insert(date, summary.profit);
        ++out.observations;
        const auto value = summary.closing;
        if (!value.startsWith('-') && decimal::positive(value) && (peak.isEmpty() || decimal::compare(value, peak) > 0))
            peak = value;
        if (peak.isEmpty())
            continue;
        const auto delta = difference(peak, value);
        const auto percent = ratio(decimal::multiply(delta, "100"), peak, 4);
        if (!percent.isEmpty() && (drop.isEmpty() || decimal::compare(percent, drop) > 0))
            drop = percent;
    }
    if (out.observations >= 2 && !drop.isEmpty())
        out.maxDrawdown = drop + '%';
    return out;
}
QString exclusionSummary(const Statistics& summary) {
    QStringList lines;
    for (auto i = summary.exclusions.begin(); i != summary.exclusions.end(); ++i)
        lines << QStringLiteral("%1 %2건").arg(i.key()).arg(i.value());
    return lines.isEmpty() ? QStringLiteral("제외한 매매 없음") : QStringLiteral("승패 제외 · ") + lines.join(" · ");
}
bool knownExclusion(const QString& reason) {
    static const QSet<QString> reasons{NoClock,
                                       "미청산",
                                       "다른 통화",
                                       "손익·원가 미확인",
                                       "정산 통화 미확인",
                                       "진입 금액의 통화나 자릿수 확인 필요",
                                       "진입 체결·취득원가 미확인",
                                       "수수료 금액 또는 환산 근거 부족",
                                       "실현액 또는 환산 근거 부족",
                                       "비용 차감 손익 확인 필요",
                                       "청산 체결 미확인",
                                       "청산 수량이 확인된 보유량보다 많아요.",
                                       "조회 이전에 연 포지션 포함",
                                       "만기 선물 정산이나 조회 이전에 연 포지션 포함",
                                       "펀딩비를 특정 매매에 배분할 근거 부족",
                                       "이전 체결 재확인 필요",
                                       "이전 펀딩 자료 재확인 필요",
                                       "수익·비용 대조 필요"};
    return reasons.contains(reason);
}
} // namespace keefi::report
