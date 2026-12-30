#include "keefi/ReportProjection.h"

#include "keefi/AssetValuation.h"
#include "keefi/JournalMatch.h"
#include "keefi/ReportGrouping.h"
#include "keefi/TradingTypes.h"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>

#include <algorithm>
#include <array>
#include <map>
#include <utility>

namespace keefi::report {
namespace {
QString signedProduct(const QString& left, const QString& right) {
    if (left.isEmpty() || right.isEmpty())
        return {};
    const auto product = decimal::multiply(left.startsWith('-') ? left.mid(1) : left, right);
    if (!decimal::valid(product))
        return {};
    return left.startsWith('-') ? negate(product) : product;
}
QString portion(const QString& value, const QString& part, const QString& whole) {
    if (part == whole || value == "0" || value.isEmpty())
        return value;
    const auto amount = signedProduct(value, part);
    if (amount.isEmpty())
        return {};
    return amount.startsWith('-') ? negate(ratio(amount.mid(1), whole, 18)) : ratio(amount, whole, 18);
}
QString sum(const QString& a, const QString& b) {
    return a.isEmpty() || b.isEmpty() ? QString{} : sumAssetAmounts({a, b});
}
QString timeText(qint64 ms) {
    return ms ? QDateTime::fromMSecsSinceEpoch(ms, seoul()).toString("yyyy-MM-dd HH:mm:ss.zzz") : QStringLiteral("—");
}
QString providerTradeRef(const Event& e, const QString& id) {
    return e.scope + QChar(0) + e.provider + QChar(0) + e.market + QChar(0) + e.symbol + QChar(0) + id;
}
// One unreliable fill makes every partial close of its run unreliable. Keep the
// dates so the trade is still listed and counted as excluded, but no amount.
// Funding is an exact posting of its own and returns to the unassigned total.
void withdraw(Trade& trade) {
    trade.pnl.clear();
    trade.realizations.removeIf([](const Realization& r) { return !r.fundingEvent.isEmpty(); });
    for (auto& r : trade.realizations)
        r.amount.clear();
}
QString worth(const Event& e, const QString& qty) {
    return inverseContract(e) ? ratio(qty, e.price, 24) : decimal::multiply(e.price, qty);
}
QString averagePrice(const Event& e, const QString& value, const QString& qty) {
    // Some coins cost less than the last of the usual digits.
    const int digits = e.price.contains('.') ? int(e.price.size() - e.price.indexOf('.') - 1) : 0;
    const int precision = std::clamp(digits + 2, 12, 40);
    return inverseContract(e) ? ratio(qty, value, precision) : ratio(value, qty, precision);
}
struct Position {
    QString leg;
    Trade trade;
    QString remaining = "0", openedValue = "0", inventoryValue = "0";
    QString sold = "0", soldValue = "0", unallocatedFees = "0";
    bool priced = true, whole = true;
    // The quantity, basis or fee of a fill cannot be established.
    void exclude(const QString& why) {
        if (priced)
            trade.exclusion = why;
        priced = false;
    }
    // The fills are exact, but a funding posting has no single owner or a part
    // of the position is unknown. Only the net result of the trade is withheld.
    void withholdNet(const QString& why) {
        whole = false;
        if (trade.exclusion.isEmpty())
            trade.exclusion = why;
    }
    const Trade& settle() {
        if (!priced)
            withdraw(trade);
        else if (whole && trade.closed) {
            QStringList amounts;
            for (const auto& r : trade.realizations)
                amounts.append(r.amount);
            trade.pnl = sumAssetAmounts(amounts);
        }
        return trade;
    }
    void addCost(const Event& event, const QString& part) {
        if (part.isEmpty() || (part != "0" && event.costCurrency != trade.currency)) {
            exclude(QStringLiteral("수수료 금액 또는 환산 근거 부족"));
            trade.cost.clear();
        } else
            trade.cost = sum(trade.cost, part);
    }
    void start(const Event& e, const QString& qty, const QString& fee) {
        auto& t = trade;
        if (t.id.isEmpty()) {
            t.id = fillTradeId(e);
            t.scope = e.scope;
            t.provider = e.provider;
            t.market = e.market;
            t.symbol = e.symbol;
            t.side = e.side;
            t.currency = e.currency;
            t.opened = e.time;
            t.quantity = "0";
            t.cost = "0";
            t.sourceId = e.sourceId;
            if (t.currency.isEmpty())
                exclude(QStringLiteral("정산 통화 미확인"));
        }
        t.fills.append(e.id);
        t.quantity = decimal::add(t.quantity, qty);
        remaining = decimal::add(remaining, qty);
        const auto value = worth(e, qty);
        inventoryValue = sum(inventoryValue, value);
        openedValue = sum(openedValue, value);
        t.entryPrice = averagePrice(e, openedValue, t.quantity);
        addCost(e, fee);
        unallocatedFees = sum(unallocatedFees, fee);
        if (t.currency != e.currency || t.entryPrice.isEmpty())
            exclude(QStringLiteral("진입 금액의 통화나 자릿수 확인 필요"));
    }
    void reduce(const Event& e, const QString& qty, const QString& realized, const QString& fee) {
        auto& t = trade;
        t.fills.append(e.id);
        const auto basis = portion(inventoryValue, qty, remaining);
        const auto entryFee = portion(unallocatedFees, qty, remaining);
        const auto value = worth(e, qty);
        const auto gross = spotMarket(e.market) ? difference(value, basis) : realized;
        addCost(e, fee);
        soldValue = sum(soldValue, value);
        sold = decimal::add(sold, qty);
        t.exitPrice = averagePrice(e, soldValue, sold);
        remaining = decimal::subtract(remaining, qty);
        inventoryValue = difference(inventoryValue, basis);
        unallocatedFees = difference(unallocatedFees, entryFee);
        if (gross.isEmpty() || t.currency.isEmpty() || e.currency != t.currency)
            exclude(QStringLiteral("실현액 또는 환산 근거 부족"));
        const auto net = priced ? difference(difference(gross, entryFee), fee) : QString{};
        t.realizations.append({e.time, net, e.currency});
        if (net.isEmpty())
            exclude(QStringLiteral("비용 차감 손익 확인 필요"));
        if (remaining == "0")
            t.closed = e.time;
    }
};
// A close without its opening. What it realized still counts on its date.
Trade withoutEntry(const Event& e, const QString& qty, const QString& realized, const QString& cost) {
    Trade t;
    t.id = idFor("trade", {e.id, e.side, "close"}); // The same fill may have opened another trade.
    t.provider = e.provider;
    t.scope = e.scope;
    t.market = e.market;
    t.symbol = e.symbol;
    t.side = e.side;
    t.currency = e.currency;
    t.closed = e.time;
    t.exitPrice = e.price;
    t.quantity = qty;
    const bool priced = !cost.isEmpty() && (cost == "0" || e.costCurrency == e.currency);
    if (priced)
        t.cost = cost;
    t.fills = {e.id};
    t.exclusion = QStringLiteral("진입 체결·취득원가 미확인");
    if (!spotMarket(e.market) && !realized.isEmpty() && priced)
        t.realizations.append({e.time, difference(realized, cost), e.currency});
    return t;
}
// Rebuilds the trades of one instrument from its fills and funding in order.
class Replay {
  public:
    explicit Replay(const QSet<QString>& missing) : missing_(missing) {}
    void fill(const Event& e, const FillRole& role) {
        const auto leg = hedgeLeg(e) ? e.positionSide : QStringLiteral("NET");
        auto& run = open_[leg];
        const auto open = [&](const QString& qty, const QString& fee) {
            run.leg = leg;
            run.start(e, qty, fee);
        };
        if ((role.missed || role.doubted) && !run.trade.id.isEmpty())
            run.withholdNet(QStringLiteral("청산 체결 미확인"));
        if (role.missed && !run.trade.id.isEmpty()) {
            // End this run here, so that later trades of the same instrument do
            // not inherit the error.
            trades_.append(run.settle());
            run = {};
        }
        const bool spot = spotMarket(e.market);
        const auto realized = role.feeOnly ? QStringLiteral("0") : grossAmount(e);
        // Of a fill that turned an older position only the rest opened something.
        const auto closing = role.rest.isEmpty() ? e.quantity : decimal::subtract(e.quantity, role.rest);
        const auto paid = portion(e.cost, closing, e.quantity);
        if (run.trade.id.isEmpty() && (role.earlier || (spot && e.side == "SELL"))) {
            trades_.append(withoutEntry(e, closing, realized, paid));
            ++unlisted_;
            if (role.rest.isEmpty())
                open_.erase(leg);
            else
                open(role.rest, difference(e.cost, paid));
            return;
        }
        if (run.trade.id.isEmpty() || run.trade.side == e.side) {
            open(e.quantity, e.cost);
            return;
        }
        const auto part = decimal::compare(closing, run.remaining) > 0 ? run.remaining : closing;
        const bool surplus = part != closing;
        if (role.earlier) // OKX moves the entry price of a dated contract at its daily settlement.
            run.withholdNet(e.provider == "okx" && e.market == "FUTURES"
                                ? QStringLiteral("만기 선물 정산이나 조회 이전에 연 포지션 포함")
                                : QStringLiteral("조회 이전에 연 포지션 포함"));
        else if (surplus && spot)
            run.exclude(QStringLiteral("청산 수량이 확인된 보유량보다 많아요."));
        const auto cost = role.earlier ? paid : portion(e.cost, part, e.quantity);
        run.reduce(e, part, realized, cost);
        if (run.remaining != "0")
            return;
        closed_.append(std::exchange(run, {}));
        if (!role.rest.isEmpty())
            open(role.rest, difference(e.cost, cost));
        else if (surplus && !spot && !role.earlier)
            open(decimal::subtract(e.quantity, part), difference(e.cost, cost));
        else
            open_.erase(leg);
    }
    // An income posting is not a second trade. Allocate only to a unique
    // matching position, retaining its original settlement timestamp. Fills of
    // the same instant come first: their ledger does not tell the order.
    void fund(const Event& e) {
        QList<Position*> owners;
        for (auto& run : closed_)
            owners.append(&run);
        for (auto& [leg, run] : open_)
            owners.append(&run);
        if (hedgeLeg(e))
            owners.removeIf([&](const Position* run) { return run->leg != e.positionSide; });
        for (auto* run : std::as_const(owners)) {
            if (missing_.contains(e.id))
                run->withholdNet(QStringLiteral("이전 펀딩 자료 재확인 필요"));
            else if (owners.size() + unlisted_ != 1 || e.currency != run->trade.currency)
                run->withholdNet(QStringLiteral("펀딩비를 특정 매매에 배분할 근거 부족"));
            else
                run->trade.realizations.append({e.time, e.amount, e.currency, e.id});
        }
    }
    // Everything of one instant has been added.
    void settle() {
        for (auto& run : closed_)
            trades_.append(run.settle());
        closed_.clear();
        unlisted_ = 0;
    }
    QList<Trade> finish() {
        for (auto& [leg, run] : open_)
            trades_.append(run.settle());
        return std::move(trades_);
    }

  private:
    const QSet<QString>& missing_;
    std::map<QString, Position> open_;
    QList<Position> closed_; // In this instant.
    int unlisted_ = 0;       // Closed in this instant without their opening.
    QList<Trade> trades_;
};
} // namespace
QString fillTradeId(const Event& e) {
    return idFor("trade", {e.id, e.side});
}

QString ratio(const QString& numerator, const QString& denominator, int precision) {
    if (!decimal::valid(numerator) || !decimal::positive(denominator) || precision < 0 || precision > 40)
        return {};
    auto integer = [](QString s) {
        s.remove('.');
        while (s.size() > 1 && s.front() == '0')
            s.remove(0, 1);
        return s;
    };
    auto fraction = [](const QString& s) { return s.contains('.') ? s.size() - s.indexOf('.') - 1 : 0; };
    auto digits = integer(numerator);
    auto divisor = integer(denominator);
    const int scale = int(fraction(denominator) - fraction(numerator)) + precision;
    if (scale >= 0)
        digits += QString(scale, '0');
    else
        divisor += QString(-scale, '0');
    // Long division, digit by digit. The remainder stays below ten times the
    // divisor. Both are held in groups of nine digits, the highest group first.
    constexpr quint32 GroupSize = 1000000000;
    using Groups = std::array<quint32, 9>;
    if (divisor.size() > 79)
        return {};
    const auto append = [](Groups& value, QChar digit) {
        quint64 carry = quint64(digit.digitValue());
        for (auto group = value.rbegin(); group != value.rend(); ++group) {
            carry += quint64(*group) * 10;
            *group = quint32(carry % GroupSize);
            carry /= GroupSize;
        }
    };
    Groups by{}, remainder{};
    for (const auto digit : divisor)
        append(by, digit);
    QString q;
    q.reserve(digits.size());
    for (const auto digit : digits) {
        append(remainder, digit);
        char times = '0';
        for (; remainder >= by; ++times) {
            quint32 borrow = 0;
            for (auto i = by.size(); i-- > 0;) {
                const auto taken = by[i] + borrow;
                borrow = remainder[i] < taken;
                remainder[i] += (borrow ? GroupSize : 0) - taken;
            }
        }
        q.append(QLatin1Char(times));
    }
    q = integer(q).rightJustified(precision + 1, '0');
    if (precision)
        q.insert(q.size() - precision, '.');
    return number(q);
}

IncomeReconciliation reconcileIncome(const QMap<QString, Event>& events) {
    // A trade number is unique only within its exchange, account and symbol.
    // Income rows confirm the fill amounts; they are never added as a second
    // realization. Never use an unrelated account to reconcile a fee.
    struct Match {
        const Event* fill = nullptr;
        QString fee, realized;
        bool conflict = false;
    };
    IncomeReconciliation out;
    QHash<QString, Match> matches;
    for (const auto& e : events) {
        if (e.provider != "binance" || e.kind != Event::Kind::Fill)
            continue;
        auto& match = matches[providerTradeRef(e, e.sourceId)];
        if (match.fill) {
            out.disputedFills.insert(match.fill->id);
            out.disputedAmounts.insert(match.fill->id);
            match.conflict = true;
        }
        match.fill = &e;
    }
    for (const auto& e : events) {
        if (e.provider != "binance" || (e.kind != Event::Kind::Commission && e.kind != Event::Kind::Realized))
            continue;
        auto match = matches.find(providerTradeRef(e, e.tradeRef));
        if (match == matches.end() || e.tradeRef.isEmpty()) {
            if (out.reason.isEmpty())
                out.reason = QStringLiteral("수익 원장에 대응하는 체결이 없어요. 명세서를 확인해 주세요.");
            continue;
        }
        const bool cost = e.kind == Event::Kind::Commission;
        auto& observed = cost ? match->fee : match->realized;
        if (e.currency != (cost ? match->fill->costCurrency : match->fill->currency))
            match->conflict = true;
        observed = observed.isEmpty() ? e.amount : sumAssetAmounts({observed, e.amount});
        if (observed.isEmpty())
            match->conflict = true;
    }
    for (const auto& match : std::as_const(matches)) {
        const auto& fill = *match.fill;
        // Only authenticated API fills claim a matching income stream.
        // Stand-alone user statements have their own explicit cost policy.
        const bool requirePair = fill.sourceType == "TRADE";
        const auto inconsistent = [requirePair](const QString& posted, const QString& expected) {
            return posted.isEmpty() ? requirePair && !expected.isEmpty() && expected != "0" : posted != expected;
        };
        const bool amount = match.conflict || inconsistent(match.realized, fill.amount);
        if (amount)
            out.disputedAmounts.insert(fill.id);
        if (amount || inconsistent(match.fee, negate(fill.cost))) {
            out.disputedFills.insert(fill.id);
            out.reason = QStringLiteral("체결과 수익 원장의 통화·금액을 대조하지 못했어요. 이력을 다시 확인해 주세요.");
        }
    }
    return out;
}

QList<Trade> projectTrades(const Journal& book) {
    const auto checked = reconcileIncome(book.events);
    QSet<QString> missing;
    for (const auto& scope : book.sync) {
        const auto dates = scope.toObject().value("missingSourceRows").toObject();
        for (const auto& date : dates)
            for (const auto& id : date.toArray())
                missing.insert(id.toString());
    }
    if (!missing.isEmpty()) {
        QSet<QString> absentPostings;
        for (const auto& id : std::as_const(missing)) {
            const auto it = book.events.constFind(id);
            if (it != book.events.cend() && (it->kind == Event::Kind::Commission || it->kind == Event::Kind::Realized))
                absentPostings.insert(providerTradeRef(*it, it->tradeRef));
        }
        if (!absentPostings.isEmpty())
            for (const auto& e : book.events)
                if (e.kind == Event::Kind::Fill && absentPostings.contains(providerTradeRef(e, e.sourceId)))
                    missing.insert(e.id);
    }
    QList<Trade> result = book.trades.values();
    QMap<QString, QList<Event>> instruments;
    Listings names;
    for (const auto& e : book.events)
        if (e.kind == Event::Kind::Fill || e.kind == Event::Kind::Funding)
            names.learn(e);
    for (auto e : book.events) {
        if ((e.kind != Event::Kind::Fill && e.kind != Event::Kind::Funding) || !validEvent(e))
            continue;
        // OKX SPOT may deduct the fee in units of the base asset received.
        // Project the resulting inventory and value that fee at this execution's
        // price. Preserve the original fee and quantity in the source ledger.
        if (e.kind == Event::Kind::Fill && e.provider == "okx" && spotMarket(e.market) && !e.cost.isEmpty() &&
            e.costCurrency != e.currency && e.symbol.count('-') == 1 && e.symbol.section('-', 0, 0) == e.costCurrency &&
            e.symbol.section('-', 1) == e.currency) {
            const auto net = e.side == "BUY" ? difference(e.quantity, e.cost) : sum(e.quantity, e.cost);
            const auto value = signedProduct(e.cost, e.price);
            if (!net.startsWith('-') && decimal::positive(net) && !value.isEmpty()) {
                e.quantity = net;
                e.cost = value;
                e.costCurrency = e.currency;
            }
        }
        instruments[names.instrument(e)].append(e);
    }
    for (auto& events : instruments) {
        std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
            if (a.time != b.time)
                return a.time < b.time;
            if (a.sourceId.size() != b.sourceId.size())
                return a.sourceId.size() < b.sourceId.size();
            return a.sourceId == b.sourceId ? a.id < b.id : a.sourceId < b.sourceId;
        });
        QList<Event> fills;
        for (const auto& e : std::as_const(events))
            if (e.kind == Event::Kind::Fill)
                fills.append(e);
        const auto roles = explainFills(fills, missing + checked.disputedAmounts);
        Replay replay(missing);
        for (qsizetype i = 0, filled = 0; i < events.size();) {
            const auto instant = i;
            for (; i < events.size() && events[i].time == events[instant].time; ++i)
                if (events[i].kind == Event::Kind::Fill)
                    replay.fill(events[i], roles[filled++]);
            for (auto at = instant; at < i; ++at)
                if (events[at].kind == Event::Kind::Funding)
                    replay.fund(events[at]);
            replay.settle();
        }
        result += replay.finish();
    }
    if (!missing.isEmpty() || !checked.disputedFills.isEmpty()) {
        for (auto& trade : result) {
            for (const auto& id : std::as_const(trade.fills)) {
                if (!missing.contains(id) && !checked.disputedFills.contains(id))
                    continue;
                trade.exclusion = missing.contains(id) ? QStringLiteral("이전 체결 재확인 필요")
                                                       : QStringLiteral("수익·비용 대조 필요");
                withdraw(trade);
                break;
            }
        }
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        const auto at = a.closed ? a.closed : a.opened, bt = b.closed ? b.closed : b.opened;
        return at == bt ? a.id < b.id : at > bt;
    });
    return result;
}

bool touchesDate(const Trade& trade, QDate date) {
    if ((trade.closed && dayOf(trade.closed) == date) || (trade.opened && dayOf(trade.opened) == date))
        return true;
    for (const auto& r : trade.realizations)
        if (dayOf(r.time) == date)
            return true;
    return false;
}
QString tradeDescription(const Trade& t) {
    QString elapsed = t.closed ? QStringLiteral("진입 미확인") : QStringLiteral("보유 중");
    if (t.opened && t.closed) {
        const auto seconds = (t.closed - t.opened) / 1000;
        elapsed = t.openedDay || t.closedDay
                      ? QStringLiteral("시각 미기재")
                      : QStringLiteral("%1시간 %2분 %3초").arg(seconds / 3600).arg(seconds / 60 % 60).arg(seconds % 60);
    }
    const auto when = [](qint64 time, bool dayOnly) { return dayOnly ? dateKey(dayOf(time)) : timeText(time); };
    const auto empty = [](const QString& value) { return value.isEmpty() ? QStringLiteral("—") : value; };
    QStringList lines{QStringLiteral("%1 · %2 · %3 · %4 · 수량 %5")
                          .arg(t.provider, empty(t.market), t.symbol,
                               t.side == "BUY" ? QStringLiteral("매수") : QStringLiteral("매도"), empty(t.quantity)),
                      QStringLiteral("진입  %1   %2").arg(when(t.opened, t.openedDay), empty(t.entryPrice)),
                      QStringLiteral("종료  %1   %2").arg(when(t.closed, t.closedDay), empty(t.exitPrice)),
                      QStringLiteral("보유 %1   ·   비용 %2   ·   손익 %3")
                          .arg(elapsed, showMoney(t.cost, t.currency), showMoney(t.pnl, t.currency))};
    // Partial closes and closes without a known entry count by date, although
    // the trade itself has no result yet.
    QStringList funding, closes;
    for (const auto& amount : t.realizations)
        if (!amount.fundingEvent.isEmpty())
            funding.append(amount.amount);
        else if (t.pnl.isEmpty() && !amount.amount.isEmpty())
            closes.append(amount.amount);
    if (!closes.isEmpty())
        lines << QStringLiteral("실현 기준에 반영한 청산 손익 %1").arg(showMoney(sumAssetAmounts(closes), t.currency));
    if (!funding.isEmpty())
        lines << QStringLiteral("실현 기준에 반영한 펀딩비 %1").arg(showMoney(sumAssetAmounts(funding), t.currency));
    if (!t.exclusion.isEmpty())
        lines << t.exclusion;
    return lines.join('\n');
}
QStringList originalFills(const Trade& t, const Journal& book) {
    QStringList rows;
    for (const auto& id : t.fills) {
        auto i = book.events.constFind(id);
        if (i == book.events.cend())
            continue;
        rows << QStringLiteral("%1 · %2 · %3 × %4 · 비용 %5 · 원본 %6")
                    .arg(timeText(i->time), i->side, i->quantity, i->price, showMoney(i->cost, i->costCurrency),
                         i->sourceId);
    }
    return rows;
}
} // namespace keefi::report
