#include "keefi/ReportRefresh.h"

#include "keefi/AccountBinding.h"
#include "keefi/AssetsLedger.h"
#include "keefi/CoinPerformance.h"
#include "keefi/FundFlowCollector.h"
#include "keefi/FundFlowTracking.h"
#include "keefi/PortfolioController.h"
#include "keefi/ReportRequests.h"
#include "keefi/Vault.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QTimeZone>
#include <QTimer>

#include <algorithm>
#include <array>
#include <optional>

namespace keefi::report {
namespace {
constexpr qint64 MinuteMs = 60000;
// How far from a midnight a balance and what happened to it can matter.
constexpr qint64 MidnightReachMs = 10 * MinuteMs;
// A futures balance contains the unrealized profit of the moment it was read.
// No price known later can value it again, so it must be read this shortly
// before midnight and may move by 1% at most until the first read after it.
constexpr qint64 OpenProfitMs = 30000;
// A recent date with something still on its way is read again after these
// pauses. After the last one it is kept as incomplete.
constexpr std::array<qint64, 4> RetryMinutes{2, 5, 15, 60};
constexpr int RetryDays = 3;
bool supportsHistory(const AccountRecord& account) {
    if (!account.readOnly || account.environment != "live")
        return false;
    if (account.provider == "binance")
        return account.market == "usdm_futures" && account.region.isEmpty();
    if (account.provider != "okx")
        return false;
    return (account.market == "spot" && okxFamilyAllowed("SPOT", account.region)) ||
           (account.market == "okx_futures" && okxFamilyAllowed("SWAP", account.region));
}

QString marketScope(const AccountRecord& account, const QString& ledger) {
    return idFor("account", {account.provider, account.environment, account.region, account.market, ledger});
}
QString dateText(const QDate& date) {
    return date.toString("yyyy-MM-dd");
}
QDate jsonDate(const QJsonValue& value) {
    return QDate::fromString(value.toString(), Qt::ISODate);
}
QDate availableSince(qint64 now) {
    const auto limit = QDateTime::fromMSecsSinceEpoch(now, seoul()).addMonths(-3);
    return limit.time() == QTime(0, 0) ? limit.date() : limit.date().addDays(1);
}
// Whether a balance was read with the credentials of this account.
bool belongs(const AssetSnapshot& row, const QString& binding, const AccountRecord* market) {
    // An OKX global balance includes the entire unified account. A
    // market-specific statement may not borrow it as its own endpoint.
    return !row.connectionBinding.isEmpty() && row.connectionBinding == binding && row.reconciled &&
           (!market || (row.provider == market->provider && row.market == market->market &&
                        row.environment == market->environment));
}
// Whether two amounts differ by no more than this share of the larger one.
bool closeTo(const QString& a, const QString& b, const QString& share, const QString& slack = "0") {
    const auto size = [](const QString& amount) { return amount.startsWith('-') ? amount.mid(1) : amount; };
    const auto gap = difference(a, b);
    if (gap.isEmpty())
        return false;
    const auto larger = decimal::compare(size(a), size(b)) > 0 ? size(a) : size(b);
    const auto limit = decimal::add(decimal::multiply(larger, share), slack);
    return !limit.isEmpty() && decimal::compare(size(gap), limit) <= 0;
}
const auto AmountSlack = QStringLiteral("0.0000001"); // Exchanges round to 8 digits.
// After a digest of transfers: the user has not said that this Upbit account uses neither pockets nor staking.
// What moves there is in no history, so the same transfers do not add up to a net deposit.
const auto Unconfirmed = QStringLiteral("?");
// What was held, without the unrealized profit that moves with the price.
QMap<QString, QString> holdings(const AssetSnapshot& row) {
    QMap<QString, QString> held;
    for (const auto& part : row.components) {
        if (part.kind != AssetComponentKind::Holding && part.kind != AssetComponentKind::Cash &&
            part.kind != AssetComponentKind::Equity && part.kind != AssetComponentKind::Liability &&
            part.kind != AssetComponentKind::PositionNotional)
            continue;
        auto quantity = number(part.quantity);
        if (part.kind == AssetComponentKind::Equity && !part.providerUnrealizedPnl.isEmpty())
            quantity = difference(quantity, number(part.providerUnrealizedPnl));
        held.insert(part.id, quantity);
        // A value the broker worked out itself has to stand still as well.
        if (part.kind != AssetComponentKind::PositionNotional && !part.reportedValue.isEmpty())
            held.insert(part.id + QChar(0) + "value", number(part.reportedValue));
    }
    return held;
}
bool sameHoldings(const AssetSnapshot& before, const AssetSnapshot& after) {
    const auto left = holdings(before), right = holdings(after);
    auto ids = left.keys();
    for (const auto& id : right.keys())
        if (!left.contains(id))
            ids.append(id);
    // Interest accrues between two reads. A trade, fee, deposit or withdrawal
    // of any relevance is larger.
    return std::all_of(ids.cbegin(), ids.cend(), [&](const QString& id) {
        return closeTo(left.value(id, "0"), right.value(id, "0"), "0.00001", AmountSlack);
    });
}
QString refusal(const QString& why) {
    return why + QStringLiteral(" 명세서로 보완할 수 있어요.");
}
// Why the value of the open futures positions cannot stand for midnight. Empty when it can.
QString openProfitIssue(const AssetSnapshot& before, const AssetSnapshot& after, qint64 age) {
    const auto open = [](const AssetSnapshot& row) {
        return std::any_of(row.components.cbegin(), row.components.cend(), [](const auto& part) {
            const auto size = part.kind == AssetComponentKind::PositionNotional ? part.quantity
                              : part.kind == AssetComponentKind::Equity         ? part.providerUnrealizedPnl
                                                                                : QString{};
            return !size.isEmpty() && number(size) != "0";
        });
    };
    if (!open(before) && !open(after))
        return {};
    if (age > OpenProfitMs)
        return refusal(QStringLiteral("0시 직전 30초 안에 읽은 선물 평가액이 없어 확정하지 못했어요."));
    // A contract in USDC may stand on a balance in USDT, so both dollars count together.
    const auto equity = [](const AssetSnapshot& row) {
        QMap<QString, QStringList> amounts;
        for (const auto& part : row.components)
            if (part.kind == AssetComponentKind::Equity)
                amounts[part.asset == "USDC" ? QStringLiteral("USDT") : part.asset].append(number(part.quantity));
        return amounts;
    };
    // A currency without a balance of its own is listed only once a position earns or loses in it.
    const auto closed = equity(before), reopened = equity(after);
    for (const auto& asset : closed.keys() + reopened.keys())
        if (!closeTo(sumAssetAmounts(closed.value(asset)), sumAssetAmounts(reopened.value(asset)), "0.01", AmountSlack))
            return refusal(QStringLiteral("0시 앞뒤로 선물 평가액이 1% 넘게 달라 확정하지 못했어요."));
    return {};
}
// The time in which something may have changed the balance after it was read
// and before midnight. The reply may be as old as its request.
ReadWindow untilMidnight(const ReadSpan& read, qint64 asked, qint64 at) {
    return {asked > 0 ? asked - ClockMarginMs : read.first - ReplyMarginMs, qMax(at, read.last + ClockMarginMs)};
}
// Only the exchange itself can say that a balance is the one of that very
// moment. A reply which merely arrives then was asked for earlier.
bool statedFor(const AssetSnapshot& row, qint64 at) {
    return row.evidence.sourceTimeMs == at &&
           std::all_of(row.components.cbegin(), row.components.cend(),
                       [at](const auto& part) { return part.evidence.sourceTimeMs == at; });
}
QString disturbed() {
    return refusal(QStringLiteral("0시 직전 잔고를 읽은 무렵에 체결·펀딩비·이체가 있어 확정하지 못했어요."));
}
QString wrongClock() {
    return refusal(QStringLiteral("0시 무렵에 기기 시계가 바뀌었거나 절전 상태여서 확정하지 못했어요."));
}
// No reader can promise a reply at exactly midnight. The last balance before it
// counts only when the first one asked for afterwards shows the same holdings,
// and it is valued with the prices known at midnight. A balance that changed in
// between, or that was read on one side only, never becomes a closing value.
Observation atBoundary(const Evidence& data, qint64 at, const AccountRecord* market, bool* awaiting = nullptr) {
    Observation point{{}, data.scope, "KRW", at, false};
    if (data.bindings.isEmpty())
        return point;
    const auto refuse = [&point](const QString& why) {
        point.reason = why;
        return point;
    };
    if (data.clockChangedAt == at)
        return refuse(wrongClock());
    QList<AssetSnapshot> held;
    QMap<QString, ReadWindow> reads;
    qint64 earliest = at, latest = at;
    bool waiting = false;
    for (auto account = data.bindings.cbegin(); account != data.bindings.cend(); ++account) {
        const AssetSnapshot *closing = nullptr, *next = nullptr;
        ReadSpan closed, reopened;
        // Two different balances may claim the same moment.
        bool closingDisputed = false, nextDisputed = false;
        for (const auto& row : data.snapshots) {
            if (row.accountScope != account.key() || !belongs(row, account.value(), market))
                continue;
            const auto span = readSpan(row);
            if (!span)
                continue;
            if (span->last <= at && at - span->first <= DisplayFreshnessMs) {
                if (!closing || span->last > closed.last) {
                    closing = &row;
                    closed = *span;
                    closingDisputed = false;
                } else if (span->last == closed.last && *closing != row) {
                    closingDisputed = true;
                }
            } else if (data.requestedAfter.contains(row.id) && span->first >= at &&
                       span->last - at <= DisplayFreshnessMs) {
                if (!next || span->first < reopened.first) {
                    next = &row;
                    reopened = *span;
                    nextDisputed = false;
                } else if (span->first == reopened.first && *next != row) {
                    nextDisputed = true;
                }
            }
        }
        if (!closing || closingDisputed)
            return point;
        if (closed.first < at || !statedFor(*closing, at)) {
            if (!next) {
                waiting = true;
                continue;
            }
            if (nextDisputed)
                return point;
            if (!sameHoldings(*closing, *next))
                return refuse(refusal(QStringLiteral("0시 앞뒤의 잔고가 달라 평가액을 확정하지 못했어요.")));
            const auto window = untilMidnight(closed, data.asked.value(closing->id), at);
            const auto moves = data.moves.values(account.key());
            if (std::any_of(moves.cbegin(), moves.cend(), [&](qint64 time) { return window.contains(time); }))
                return refuse(disturbed());
            if (const auto issue = openProfitIssue(*closing, *next, at - closed.first); !issue.isEmpty())
                return refuse(issue);
            reads.insert(account.key(), window);
            earliest = qMin(earliest, closed.first);
            latest = qMax(latest, reopened.last);
        }
        held.append(*closing);
    }
    if (waiting) {
        if (awaiting)
            *awaiting = true;
        return point;
    }
    const auto value = AssetValuation::value(held, data.quotes, "KRW", at, DisplayFreshnessMs);
    if (value.complete && value.reconciled && !value.netAssets.isEmpty()) {
        point.value = value.netAssets;
        point.complete = true;
        if (!reads.isEmpty()) {
            point.before = earliest;
            point.after = latest;
            point.reads = reads;
        }
    }
    return point;
}
QMap<QString, QString> membersOf(const Account& account) {
    return account.members.isEmpty() ? QMap<QString, QString>{{account.ledgerScope, account.binding}} : account.members;
}
bool includes(const QMap<QString, QString>& members, const QString& scope, const QString& binding) {
    return !binding.isEmpty() && members.value(scope) == binding;
}
// Whether every list of transfers the account has was read for that day.
bool transfersRead(const FlowAccountState& state, qint64 first, qint64 through) {
    for (const auto& source : FundFlowTracking::sources(state)) {
        const auto types =
            source == FlowSource::BinanceTransfers ? FundFlowTracking::transferTypes(state) : QStringList{QString{}};
        for (const auto& type : types)
            if (!FundFlowTracking::covers(state, source, type, first, through))
                return false;
    }
    return true;
}
bool conversionsRead(const EarnAccountState& state, qint64 first, qint64 through) {
    for (const auto source : {EarnSource::FlexibleSubscriptions, EarnSource::LockedSubscriptions,
                              EarnSource::FlexibleRedemptions, EarnSource::LockedRedemptions}) {
        QList<EarnWindow> windows;
        for (const auto& w : state.windows)
            if (w.source == source)
                windows.append(w);
        std::sort(windows.begin(), windows.end(), [](const auto& a, const auto& b) { return a.fromMs < b.fromMs; });
        auto end = first - 1;
        for (const auto& w : windows)
            if (w.fromMs <= end + 1)
                end = qMax(end, w.throughMs);
        if (end < through)
            return false;
    }
    return true;
}
// Whether something went into or out of Earn on that day, or may still turn out to have done so.
bool converted(const EarnRecord& r, qint64 first, qint64 through) {
    return !earnPositions(r.source) && !earnReward(r.source) &&
           ((r.timeMs >= first && r.timeMs <= through) || (r.deliveryMs >= first && r.deliveryMs <= through) ||
            (!r.complete && r.timeMs <= through));
}
// The result of a transfer may arrive long after it was asked for, and still counts for its day. The history
// looks for it no longer than that.
void awaitResult(Evidence& data, const FlowRecord& record, qint64 through) {
    data.transfersPending = through - record.createdMs <= FundFlowTracking::PendingRecheckMs;
    data.transferIssue = QStringLiteral("처리 중인 입출금이 있어 순입금을 확정하지 못했어요. 처리가 끝난 뒤 ‘마감 근거 "
                                        "확인’을 누르거나 명세서로 보완해 주세요.");
}
bool unsettled(const FlowObservation& item) {
    return item.conflict || !item.record.final;
}
// Whether this transfer may still turn out to count for that day. One between two wallets can only count for the
// day on which it was asked for, a deposit or withdrawal for any later one.
bool undecided(const FlowObservation& item, qint64 first, qint64 through) {
    const auto& r = item.record;
    return unsettled(item) && r.createdMs <= through &&
           (r.source != FlowSource::BinanceTransfers || r.createdMs >= first);
}
// What the history of each account says about a day, in short. A transfer can be listed or confirmed long after
// the day was settled, and then every report that did without it is out of date.
class TransferDigests {
  public:
    TransferDigests(const QList<FlowAccountState>& flows, const QList<EarnAccountState>& earn, QDate first, QDate last)
        : from_(midnight(first)), until_(midnight(last.addDays(1))) {
        // What a row says never changes once it is final. A second version of it is a conflict.
        for (const auto& state : flows) {
            History known{state};
            for (const auto& item : state.observations) {
                const auto& r = item.record;
                if (unsettled(item) && r.source != FlowSource::BinanceTransfers)
                    known.open.append({r.createdMs, item.key + "/open"});
                else if (unsettled(item))
                    add(known, r.createdMs, item.key + "/open");
                else if (r.success)
                    add(known, r.doneMs, item.key);
            }
            histories_.insert(state.accountScope, known);
        }
        for (const auto& state : earn) {
            const auto known = histories_.find(state.accountScope);
            if (known == histories_.end())
                continue;
            known->earn = state;
            for (const auto& item : EarnTracking::active(state)) {
                const auto& r = item.record;
                if (earnPositions(r.source) || earnReward(r.source))
                    continue;
                if (!r.complete) {
                    known->open.append({r.timeMs, item.key});
                    continue;
                }
                add(*known, r.timeMs, item.key);
                add(*known, r.deliveryMs, item.key + "/delivered");
            }
        }
    }
    // For a day in the range given above. Empty while the history of this account does not reach the whole of it.
    QString of(const QString& account, QDate date) const {
        const auto first = midnight(date), through = midnight(date.addDays(1)) - 1;
        const auto known = histories_.constFind(account);
        if (known == histories_.cend() || !transfersRead(known->flows, first, through) ||
            (known->flows.provider == "binance" && known->flows.market == "spot" &&
             !conversionsRead(known->earn, first, through)))
            return {};
        auto rows = known->rows.value(date);
        for (const auto& [since, row] : known->open)
            if (since <= through)
                rows << row;
        rows.sort();
        const bool unconfirmed = known->flows.provider == "upbit" && known->flows.upbitConfirmedAtMs <= 0;
        return idFor("transfers", rows).right(16) + (unconfirmed ? Unconfirmed : QString{});
    }

  private:
    struct History {
        FlowAccountState flows;
        EarnAccountState earn = {};
        QMap<QDate, QStringList> rows = {};
        QList<std::pair<qint64, QString>> open = {}; // Since when it may count for a day.
    };
    void add(History& known, qint64 time, const QString& row) const {
        if (time >= from_ && time < until_)
            known.rows[dayOf(time)] << row;
    }
    qint64 from_, until_;
    QMap<QString, History> histories_;
};
void collectTransfers(const Account& account, const QList<FlowAccountState>& flows, QDate day, Evidence& data) {
    const auto first = midnight(day), through = midnight(day.addDays(1)) - 1;
    for (const auto& state : flows) {
        if (state.accountScope != account.ledgerScope || state.binding != account.binding ||
            state.connectionId != account.registration.id || state.market != account.registration.market)
            continue;
        // Only a single verified USD-M wallet is in this scope. Transfer from
        // another wallet is external to that wallet. Combined views require
        // both paired legs via AssetValuation::flows.
        if (state.provider != "binance" || state.market != "usdm_futures")
            return;
        if (!transfersRead(state, first, through)) {
            data.transfersPending = true;
            return;
        }
        for (const auto& item : state.observations) {
            const auto& record = item.record;
            if (undecided(item, first, through)) {
                if (!item.conflict)
                    awaitResult(data, record, through);
                return;
            }
            if (!record.success || record.doneMs < first || record.doneMs > through)
                continue;
            if (record.source != FlowSource::BinanceTransfers ||
                !FundFlowTracking::transferTypes(state).contains(record.type))
                return;
            AssetEvent event;
            event.id = event.officialId = item.key;
            event.accountScope = state.accountScope;
            event.asset = record.asset;
            event.quantity = record.amount;
            event.timeMs = record.doneMs;
            event.kind = record.type.endsWith("_UMFUTURE") ? AssetEventKind::ExternalIn : AssetEventKind::ExternalOut;
            event.evidence = {"Binance 지갑 이동", "https://api.binance.com/sapi/v1/asset/transfer",
                              state.accountScope,  record.doneMs,
                              record.receivedAtMs, true};
            data.transfers.append(event);
        }
        data.externalComplete = true;
        return;
    }
    // The very first read of this account may still be on its way.
    data.transfersPending = account.registration.provider == "binance" && account.registration.market == "usdm_futures";
}
// A coin deposit, a conversion into Earn or a transfer without a pair says
// nothing about the net deposit of the day, but any of them may have changed a
// balance between its read and midnight, whatever became of it. These are the
// times of all that happened close to any midnight, by account.
template <typename Wanted>
QMultiMap<QString, qint64> movesAtMidnight(const QList<FlowAccountState>& flows, const QList<EarnAccountState>& earn,
                                           Wanted wanted) {
    QMultiMap<QString, qint64> moves;
    const auto add = [&moves](const QString& scope, std::initializer_list<qint64> times) {
        for (const auto time : times)
            if (qAbs(time - midnight(dayOf(time + MidnightReachMs))) < MidnightReachMs)
                moves.insert(scope, time);
    };
    for (const auto& state : flows)
        if (wanted(state))
            for (const auto& item : state.observations)
                add(state.accountScope, {item.record.createdMs, item.record.doneMs});
    for (const auto& state : earn)
        if (wanted(state))
            for (const auto& item : EarnTracking::active(state))
                if (!earnPositions(item.record.source) && !earnReward(item.record.source))
                    add(state.accountScope, {item.record.timeMs, item.record.deliveryMs});
    return moves;
}
// The aggregate has its own identity, derived only from the entire verified
// account set. A missing registration must not silently shrink yesterday's book.
Account aggregateAccount(const PortfolioController& portfolio, const QList<Account>& verified) {
    QMap<QString, QString> balances;
    const auto snapshots = portfolio.snapshots();
    for (const auto& state : portfolio.connections()) {
        const auto& a = state.account;
        if (state.shared || AccountModel::isProviderSuspended(a.provider) || AccountModel::retiredEnvironment(a) ||
            a.provider == "jupiter" || !a.readOnly)
            continue;
        if (state.active || state.state != "complete")
            return {};
        bool found = false;
        for (const auto& snapshot : snapshots) {
            if ((snapshot.connectionId != a.id &&
                 (a.provider != "okx" || snapshot.accountScope != state.accountScope)) ||
                snapshot.accountScope.isEmpty() || snapshot.connectionBinding.isEmpty() || !snapshot.balanceComplete)
                continue;
            balances.insert(snapshot.accountScope, snapshot.connectionBinding);
            found = true;
        }
        if (!found)
            return {};
    }
    return portfolioReport(balances, verified);
}
QString pocketsUnconfirmed() {
    return QStringLiteral("업비트 포켓·스테이킹을 쓰지 않는지 확인이 필요해요. ‘자산과 성과’의 ‘코인 투자 손익’에서 "
                          "확인한 뒤 ‘마감 근거 확인’을 눌러 주세요.");
}
bool externalFlowsForPortfolio(const Account& selected, const QList<FlowAccountState>& flows,
                               const QList<EarnAccountState>& earn, const QSet<QString>& readable, QDate date,
                               Evidence& out) {
    const auto first = midnight(date), through = midnight(date.addDays(1)) - 1;
    QMap<QString, FlowAccountState> states;
    for (const auto& a : flows)
        if (selected.members.value(a.accountScope) == a.binding && !a.binding.isEmpty())
            states.insert(a.accountScope, a);
    if (states.isEmpty() || states.size() != selected.members.size()) {
        // The very first read of an account may still be on its way. Without a
        // readable history for every one of them the total stays unknown.
        const auto scopes = selected.members.keys();
        out.transfersPending =
            std::all_of(scopes.cbegin(), scopes.cend(), [&](const auto& scope) { return readable.contains(scope); });
        return false;
    }
    for (const auto& account : states) {
        if (account.provider == "upbit" && account.upbitConfirmedAtMs <= 0) {
            out.transferIssue = pocketsUnconfirmed();
            return false;
        }
        if (!transfersRead(account, first, through)) {
            out.transfersPending = true;
            return false;
        }
        if (account.provider == "binance" && account.market == "spot") {
            const auto matched = std::find_if(earn.cbegin(), earn.cend(), [&](const auto& state) {
                return state.accountScope == account.accountScope && state.binding == account.binding;
            });
            if (matched == earn.cend()) {
                // Its first read is started by hand. Later ones follow by themselves.
                out.transferIssue =
                    QStringLiteral("바이낸스 Earn 이동을 아직 확인하지 않았어요. ‘자산과 성과’의 ‘Earn 원금·보상’에서 "
                                   "기록을 조회한 뒤 ‘마감 근거 확인’을 눌러 주세요.");
                return false;
            }
            if (!conversionsRead(*matched, first, through)) {
                out.transfersPending = true;
                return false;
            }
            const auto moves = EarnTracking::active(*matched);
            if (std::any_of(moves.cbegin(), moves.cend(),
                            [&](const auto& item) { return converted(item.record, first, through); }))
                return false;
        }
        for (const auto& item : account.observations)
            if (undecided(item, first, through)) {
                if (!item.conflict)
                    awaitResult(out, item.record, through);
                return false;
            }
    }
    // Only now, since one side of a transfer between two accounts may be confirmed before the other.
    for (const auto& account : states) {
        for (const auto& item : account.observations) {
            const auto& r = item.record;
            if (!r.success || r.doneMs < first || r.doneMs > through)
                continue;
            AssetEvent e;
            e.id = e.officialId = item.key;
            e.accountScope = account.accountScope;
            e.quantity = r.amount;
            e.asset = r.asset;
            e.timeMs = r.doneMs;
            e.evidence = {FundFlowProtocol::label(r.source), {}, e.accountScope, r.doneMs, r.receivedAtMs, true};
            if (r.source == FlowSource::BinanceTransfers) {
                if (r.reference.isEmpty())
                    return false;
                QStringList peers;
                for (const auto& other : states) {
                    if (other.accountScope == e.accountScope || other.provider != "binance" ||
                        other.market == account.market)
                        continue;
                    for (const auto& leg : other.observations)
                        if (leg.record.reference == r.reference && leg.record.type == r.type && leg.record.success &&
                            leg.record.final && !leg.conflict && leg.record.asset == r.asset &&
                            leg.record.amount == r.amount)
                            peers.append(other.accountScope);
                }
                if (peers.size() != 1 || (r.type != "MAIN_UMFUTURE" && r.type != "UMFUTURE_MAIN"))
                    return false;
                e.transferReference = r.reference;
                e.peerAccountScope = peers.first();
                const bool received = (account.market == "spot") == r.type.endsWith("_MAIN");
                e.kind = received ? AssetEventKind::TransferIn : AssetEventKind::TransferOut;
            } else {
                // Do not infer an external flow from crypto deposits on one
                // exchange and withdrawals on another without matched evidence.
                if (!flowUpbit(r.source) || r.asset != "KRW" || decimal::positive(r.fee) || r.internal)
                    return false;
                e.kind =
                    r.source == FlowSource::UpbitDeposits ? AssetEventKind::ExternalIn : AssetEventKind::ExternalOut;
            }
            out.transfers << e;
        }
    }
    return true;
}
bool withdraw(Day& day, Observation& point, const QString& why) {
    point = {{}, point.scope, point.currency, point.time, false, 0, 0, why};
    day.finalRead = false;
    return true;
}
// Equal balances prove nothing about midnight when the account itself lists a
// trade or transfer between the first of them and midnight: a later one may have
// undone it. A history can arrive after the balances, so every report of these
// dates which already relies on such a midnight is looked at again. That includes
// the total of accounts that have changed since. `moves` are the times by account.
void withdrawDisturbed(Journal& book, QDate first, QDate last, const QMultiMap<QString, qint64>& moves) {
    if (moves.isEmpty())
        return;
    const auto disturbs = [&moves](const Observation& point) {
        return point.complete && std::any_of(moves.keyValueBegin(), moves.keyValueEnd(), [&point](const auto& move) {
                   return point.reads.value(move.first).contains(move.second);
               });
    };
    for (auto day = book.days.lowerBound(reviewKey(first, {})); day != book.days.end() && day->date <= last; ++day)
        for (auto* point : {&day->opening, &day->closing})
            if (disturbs(*point))
                withdraw(*day, *point, disturbed());
}
// Whether a read of that date is the one that corrects it.
bool corrects(QDate date, qint64 now) {
    return date < dayOf(now).addDays(-1) || QDateTime::fromMSecsSinceEpoch(now, seoul()).time() >= QTime(12, 0);
}
// A day that was read with an earlier state of these histories is due again. It keeps neither its deposit nor the
// one of a statement given before. The total of accounts that are no longer the connected ones waits for a new
// statement. Returns whether the day is due.
bool outdate(Journal& book, Day& day, const QMap<QString, QString>& digests, const Run& run) {
    const auto rows = [](QString digest) { return digest.remove(Unconfirmed); };
    bool changed = false, contradicted = false, confirmed = true;
    for (auto known = day.transferDigests.begin(); known != day.transferDigests.end(); ++known) {
        if (const auto now = digests.value(known.key()); !now.isEmpty() && now != known.value()) {
            changed = true;
            contradicted |= !known.value().isEmpty() && rows(now) != rows(known.value());
            known.value() = now;
        }
        confirmed &= !known.value().endsWith(Unconfirmed);
    }
    if (!changed)
        return false;
    const bool computed = !day.netDeposit.isEmpty();
    if (contradicted) {
        if (computed)
            day.flowIssue =
                QStringLiteral("입출금 기록이 나중에 바뀌어 이 날짜의 순입금을 거뒀어요. 명세서로 보완할 수 있어요.");
        day.netDeposit.clear();
        day.flowsComplete = day.finalRead = false;
        if (const auto given = book.statements.find(reviewKey(day.date, day.scope)); given != book.statements.end())
            given->outdated = !given->netDeposit.isEmpty();
    } else if (computed) {
        // The transfers still add up to the same. That counts only while the user stands by the rest, and no
        // statement depends on it.
        day.flowsComplete = confirmed;
        day.flowIssue = confirmed ? QString{} : pocketsUnconfirmed();
        if (!confirmed || day.finalRead)
            return false;
    }
    book.sync[day.scope] = reopenCursor(book.sync.value(day.scope).toObject(), run);
    return true;
}
} // namespace

void addDayClose(Evidence& data, const DayClose& close) {
    data.snapshots << close.before << close.after;
    for (const auto& row : close.after)
        data.requestedAfter.insert(row.id);
    data.asked.insert(close.asked);
    data.quotes << close.quotes;
    if (close.clockChanged)
        data.clockChangedAt = close.atMs;
}
void addTransfers(Evidence& data, const Account& account, QDate date, const QList<FlowAccountState>& flows,
                  const QList<EarnAccountState>& earn, const QSet<QString>& readable) {
    const auto members = membersOf(account);
    data.moves.unite(movesAtMidnight(
        flows, earn, [&](const auto& state) { return includes(members, state.accountScope, state.binding); }));
    const TransferDigests digests(flows, earn, date, date);
    for (const auto& scope : members.keys())
        if (const auto digest = digests.of(scope, date); !digest.isEmpty() || readable.contains(scope))
            data.transferDigests.insert(scope, digest);
    if (account.members.isEmpty())
        collectTransfers(account, flows, date, data);
    else
        data.externalComplete = externalFlowsForPortfolio(account, flows, earn, readable, date, data);
}
Account portfolioReport(const QMap<QString, QString>& balances, const QList<Account>& verified) {
    if (balances.isEmpty())
        return {};
    for (auto it = balances.constBegin(); it != balances.constEnd(); ++it)
        if (it.key().isEmpty() || it.value().isEmpty())
            return {};
    Account aggregate;
    aggregate.members = balances;
    aggregate.registration.alias = QStringLiteral("연결 계좌 전체");
    // A unified balance can cover multiple markets. Include only the markets
    // that were independently verified for read access in this account set.
    QSet<QString> scopes;
    for (const auto& account : verified) {
        const auto& a = account.registration;
        if (!balances.contains(account.ledgerScope) || account.binding.isEmpty() || !supportsHistory(a) ||
            !account.members.isEmpty())
            continue;
        // Only the regional OKX codec can verify a different market against
        // the same unified balance in verifiedAccounts().
        if (balances.value(account.ledgerScope) != account.binding && !(a.provider == "okx" && a.region == "global"))
            continue;
        const auto id = marketScope(a, account.ledgerScope);
        if (id == account.scope)
            scopes.insert(id);
    }
    aggregate.tradeScopes = scopes.values();
    aggregate.tradeScopes.sort();
    // Never reassign old reviews to a different set of history markets.
    auto identity = balances.keys();
    if (!aggregate.tradeScopes.isEmpty())
        identity << QStringLiteral("history") << aggregate.tradeScopes;
    aggregate.scope = idFor("portfolio", identity);
    return aggregate;
}

Plan dueReports(qint64 nowMs, const QJsonObject& cursor) {
    Plan plan;
    const auto local = QDateTime::fromMSecsSinceEpoch(nowMs, seoul());
    if (nowMs <= 0 || nowMs >= 32503680000000LL || !local.isValid()) {
        plan.issue = QStringLiteral("기기 날짜와 시간 설정을 확인해 주세요.");
        return plan;
    }
    const auto today = local.date();
    const auto noon = QDateTime(today, QTime(12, 0), seoul()).toMSecsSinceEpoch();
    plan.nextBoundary = nowMs < noon ? noon : midnight(today.addDays(1));
    if (cursor.value("lastRead").toInteger() > nowMs + 120000) {
        plan.issue = QStringLiteral("기기 시각이 이전 조회보다 앞서 있어요. 자동 시간 설정을 확인해 주세요.");
        return plan;
    }
    auto first = jsonDate(cursor.value("first"));
    if (!first.isValid())
        first = today.addDays(-2);
    const auto oldest = availableSince(nowMs);
    const auto finalDay = jsonDate(cursor.value("through"));
    if (finalDay.isValid())
        first = qMax(first, finalDay.addDays(1));
    if (first < oldest) {
        plan.issue = QStringLiteral("%1부터 %2까지 거래소 조회 가능 기간을 넘었어요. 명세서를 가져와 주세요.")
                         .arg(dateText(first), dateText(oldest.addDays(-1)));
        first = oldest;
    }
    const auto checked = cursor.value("checks").toObject();
    for (auto date = first; date < today; date = date.addDays(1)) {
        const bool correction = date < today.addDays(-1) || nowMs >= noon;
        const int completed = checked.value(dateKey(date)).toInt();
        if (completed < (correction ? 2 : 1))
            plan.pending.append({date, correction});
    }
    return plan;
}
QJsonObject touchCursor(QJsonObject cursor, qint64 nowMs) {
    auto first = jsonDate(cursor.value("first"));
    if (!first.isValid())
        first = dayOf(nowMs).addDays(-2);
    const auto oldest = availableSince(nowMs);
    const auto previous = jsonDate(cursor.value("through"));
    if (qMax(first, previous.isValid() ? previous.addDays(1) : first) < oldest) {
        cursor["gapThrough"] = dateKey(oldest.addDays(-1));
        first = oldest;
    }
    cursor["first"] = dateKey(first);
    cursor["lastRead"] = qMax(nowMs, cursor.value("lastRead").toInteger());
    return cursor;
}
QJsonObject advanceCursor(QJsonObject cursor, const Run& run, qint64 nowMs) {
    if (!run.date.isValid() || run.date >= dayOf(nowMs))
        return cursor;
    cursor = touchCursor(std::move(cursor), nowMs);
    const auto first = jsonDate(cursor.value("first")), previous = jsonDate(cursor.value("through"));
    auto checks = cursor.value("checks").toObject();
    const auto key = dateKey(run.date);
    checks[key] = qMax(checks.value(key).toInt(), run.correction ? 2 : 1);
    auto contiguous = previous.isValid() ? qMax(previous, first.addDays(-1)) : first.addDays(-1);
    while (checks.value(dateKey(contiguous.addDays(1))).toInt() == 2)
        contiguous = contiguous.addDays(1);
    if (contiguous >= first)
        cursor["through"] = dateKey(contiguous);
    for (const auto& entry : checks.keys())
        if (QDate::fromString(entry, Qt::ISODate) <= contiguous)
            checks.remove(entry);
    cursor["checks"] = checks;
    return cursor;
}
QJsonObject reopenCursor(QJsonObject cursor, const Run& run) {
    auto checks = cursor.value("checks").toObject();
    const auto through = jsonDate(cursor.value("through")), first = jsonDate(cursor.value("first"));
    // The dates before the first automatic one were never due. Only this one becomes it.
    const auto settled = through.isValid() || !first.isValid() ? through : first.addDays(-1);
    if (settled.isValid() && settled >= run.date) {
        for (auto date = run.date.addDays(1); date <= settled; date = date.addDays(1))
            checks[dateKey(date)] = 2;
        cursor["through"] = dateKey(run.date.addDays(-1));
    }
    if (first.isValid() && run.date < first)
        cursor["first"] = dateKey(run.date);
    checks[dateKey(run.date)] = run.correction ? 1 : 0;
    cursor["checks"] = checks;
    return cursor;
}

Day ledgerDay(const Run& run, const Evidence& data, qint64 received, const AccountRecord* market, bool* awaitingClose) {
    Day day;
    day.date = run.date;
    day.scope = data.scope;
    day.currency = day.flowCurrency = "KRW";
    day.flowScope = day.scope;
    day.updated = received;
    day.source = QStringLiteral("암호화 자산 원장");
    day.flowStart = midnight(day.date);
    day.flowEnd = midnight(day.date.addDays(1));
    if (data.scope.isEmpty() || data.bindings.isEmpty() || day.flowEnd > received)
        return day;
    if (market && market->provider == "okx" && market->region == "global")
        day.source = QStringLiteral("OKX 시장별 체결 · 통합 잔고 제외");
    day.opening = atBoundary(data, day.flowStart, market);
    day.closing = atBoundary(data, day.flowEnd, market, awaitingClose);
    // The legacy valuation API uses (from, to]. Shift only its query edges
    // by one millisecond to model [midnight, midnight), never event times.
    const auto flow = AssetValuation::flows(data.transfers, data.bindings.keys(), data.quotes, "KRW", day.flowStart - 1,
                                            day.flowEnd - 1, data.externalComplete, DisplayFreshnessMs);
    day.flowsComplete = flow.complete;
    day.transferDigests = data.transferDigests;
    if (flow.complete)
        day.netDeposit = flow.netExternal;
    else if (!data.transferIssue.isEmpty())
        day.flowIssue = data.transferIssue; // How the user can add what is missing.
    else if (!flow.issues.isEmpty())
        day.flowIssue = flow.issues.join(" · ") + QStringLiteral(" · 명세서를 확인해 주세요.");
    day.finalRead = run.correction && !summarize(day).profit.isEmpty();
    return day;
}
QList<std::pair<QString, Run>> reopenChanged(Journal& book, const QList<FlowAccountState>& flows,
                                             const QList<EarnAccountState>& earn, qint64 now) {
    const auto oldest = availableSince(now);
    const TransferDigests digests(flows, earn, oldest, dayOf(now));
    QList<std::pair<QString, Run>> due;
    QDate date;
    QMap<QString, QString> current; // Of that date. Its reports share their accounts.
    for (auto day = book.days.lowerBound(reviewKey(oldest, {})); day != book.days.end(); ++day) {
        if (day->date != date)
            current.clear();
        date = day->date;
        for (const auto& account : day->transferDigests.keys())
            if (!current.contains(account))
                current.insert(account, digests.of(account, date));
        const Run run{date, corrects(date, now)};
        if (outdate(book, *day, current, run))
            due.append({day->scope, run});
    }
    // No other read can establish such a midnight again.
    withdrawDisturbed(book, oldest, dayOf(now), movesAtMidnight(flows, earn, [](const auto&) { return true; }));
    return due;
}
bool withdrawMidnight(Journal& book, qint64 at) {
    bool found = false;
    for (auto& day : book.days)
        for (auto* point : {&day.opening, &day.closing})
            if (point->complete && point->time == at && !point->reads.isEmpty())
                found = withdraw(day, *point, wrongClock());
    return found;
}
bool mergeHistory(Journal& book, const Account& account, const Run& run, const QMap<QString, Event>& rows, Day day,
                  bool complete, const QString& issue, QString* error, bool settled,
                  const QMultiMap<QString, qint64>& moves) {
    const auto fail = [&] {
        if (error)
            *error = QStringLiteral("이력 식별자와 조회 범위가 일치하지 않아 저장하지 않았어요.");
        return false;
    };
    if (!run.date.isValid() || account.scope.isEmpty() || account.scope == PersonalScope || day.date != run.date ||
        day.scope != account.scope || (!account.members.isEmpty() && !rows.isEmpty()))
        return fail();
    for (auto i = rows.cbegin(); i != rows.cend(); ++i) {
        const auto& e = i.value();
        if (i.key() != e.id || e.scope != account.scope || e.provider != account.registration.provider ||
            dayOf(e.time) != run.date || !validEvent(e))
            return fail();
        auto before = book.events.constFind(e.id);
        if (before != book.events.cend() &&
            (before->scope != e.scope || before->sourceId != e.sourceId || before->provider != e.provider ||
             before->kind != e.kind || before->market != e.market || before->symbol != e.symbol))
            return fail();
    }
    const auto key = reviewKey(day.date, account.scope);
    const auto before = book.days.value(key);
    if (before.updated > day.updated || (before.finalRead && !run.correction))
        return fail();
    QJsonArray missing;
    for (const auto& e : std::as_const(book.events))
        if (e.scope == account.scope && dayOf(e.time) == run.date && !rows.contains(e.id))
            missing.append(e.id);
    if (!missing.isEmpty()) {
        complete = false;
        day.issue = QStringLiteral("이전에 확인된 이력이 누락돼 이전 기록을 유지합니다. 명세서를 확인해 주세요.");
    }
    // A verified endpoint stays when a later read has none, or only one pieced
    // together from balances read further from that midnight. One that is refused
    // for a reason stays refused, also when the reason only came to light later:
    // a transfer is listed after a minute, a wrong clock is corrected at any time.
    // Never carry an endpoint across a scope or to another moment.
    const auto keep = [&day](Observation& found, const Observation& known, qint64 at) {
        if (known.time != at || known.scope != day.scope || known.currency != day.currency)
            return;
        const bool exact = found.complete && !found.before;
        const bool closer =
            found.complete ? known.after - known.before < found.after - found.before : found.reason.isEmpty();
        if (known.complete ? closer : !known.reason.isEmpty() && !exact)
            found = known;
    };
    const auto begin = midnight(day.date), end = midnight(day.date.addDays(1));
    keep(day.opening, before.opening, begin);
    keep(day.closing, before.closing, end);
    // The day before ended at the moment this one began.
    keep(day.opening, book.days.value(reviewKey(day.date.addDays(-1), account.scope)).closing, begin);
    keep(day.closing, book.days.value(reviewKey(day.date.addDays(1), account.scope)).opening, end);
    if (!issue.isEmpty())
        day.issue = issue;
    day.finalRead = complete && run.correction && day.issue.isEmpty() && !summarize(day).profit.isEmpty();
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        const auto previous = book.events.constFind(it.key());
        if (previous == book.events.cend() || *previous != it.value())
            book.events.insert(it.key(), it.value());
    }
    const auto prefix = reviewKey(run.date, {});
    for (auto other = book.days.lowerBound(prefix); other != book.days.end() && other.key().startsWith(prefix); ++other)
        outdate(book, *other, day.transferDigests, run);
    book.days[key] = day;
    // The days on both sides of a midnight share it, whether it was established or refused.
    const auto share = [&](const Observation& point, int offset, Observation Day::*side) {
        const auto other = book.days.find(reviewKey(run.date.addDays(offset), account.scope));
        if (other == book.days.end() || other->currency != day.currency || (!point.complete && point.reason.isEmpty()))
            return;
        (*other).*side = point;
        other->finalRead &= !summarize(*other).profit.isEmpty();
    };
    share(day.opening, -1, &Day::closing);
    share(day.closing, 1, &Day::opening);
    auto cursor = book.sync.value(account.scope).toObject();
    cursor = settled ? advanceCursor(cursor, run, day.updated) : touchCursor(cursor, day.updated);
    auto gaps = cursor.value("missingSourceRows").toObject();
    if (missing.isEmpty())
        gaps.remove(dateKey(run.date));
    else
        gaps[dateKey(run.date)] = missing;
    if (gaps.isEmpty())
        cursor.remove("missingSourceRows");
    else
        cursor["missingSourceRows"] = gaps;
    cursor["provider"] = account.registration.provider;
    cursor["market"] = account.registration.market;
    if (account.members.isEmpty())
        cursor["ledger"] = account.ledgerScope;
    cursor["aggregate"] = !account.members.isEmpty();
    if (!account.members.isEmpty()) {
        cursor["tradeScopes"] = QJsonArray::fromStringList(account.tradeScopes);
    } else {
        auto checks = cursor.value("historyChecks").toObject();
        checks[dateKey(run.date)] = complete && issue.isEmpty() ? (run.correction ? 2 : 1) : 0;
        cursor["historyChecks"] = checks;
    }
    cursor["connection"] = account.registration.id;
    cursor["complete"] = complete;
    book.sync.insert(account.scope, cursor);
    auto touched = moves;
    for (const auto& e : std::as_const(book.events))
        if (qAbs(e.time - begin) < MidnightReachMs || qAbs(e.time - end) < MidnightReachMs)
            if (const auto ledger = book.sync.value(e.scope).toObject().value("ledger").toString(); !ledger.isEmpty())
                touched.insert(ledger, e.time);
    withdrawDisturbed(book, run.date.addDays(-1), run.date.addDays(1), touched);
    return true;
}

QList<Account> verifiedAccounts(const PortfolioController& portfolio, const Vault* vault) {
    QList<Account> result;
    QSet<QString> seen;
    const auto snapshots = portfolio.snapshots();
    for (const auto& c : portfolio.connections()) {
        const auto& a = c.account;
        if (c.shared || c.active || c.state != "complete" || c.accountScope.isEmpty() || !supportsHistory(a))
            continue;
        for (const auto& s : snapshots) {
            if (s.accountScope != c.accountScope || s.connectionBinding.isEmpty() || !s.balanceComplete)
                continue;
            Account item;
            item.registration = a;
            item.ledgerScope = s.accountScope;
            item.binding = s.connectionBinding;
            if (s.connectionId != a.id) {
                if (a.provider != "okx" || s.provider != "okx" || !vault)
                    continue;
                // OKX registrations for different markets may share a verified
                // unified balance. Bind this read to the selected credentials.
                if (!vault->withCredentials(
                        a.id, [&](const CredentialSet& c) { item.binding = assetsCredentialBinding(a, c); }))
                    continue;
            }
            item.scope = marketScope(a, s.accountScope);
            if (seen.contains(item.scope))
                continue;
            seen.insert(item.scope);
            if (a.provider == "okx")
                item.markets = a.market == "spot" ? QStringList{"SPOT"} : QStringList{"SWAP", "FUTURES"};
            if (a.provider == "binance")
                for (const auto& component : s.components)
                    if (component.kind == AssetComponentKind::PositionNotional &&
                        binanceUsdmSymbolValid(component.asset))
                        item.symbols.append(component.asset);
            result.append(std::move(item));
        }
    }
    return result;
}

struct Refresh::Private {
    Refresh* q;
    Vault& vault;
    Store& store;
    QPointer<PortfolioController> portfolio;
    Inputs inputs;
    HistoryReader reader;
    // A separate read-only range reader cannot cancel PortfolioDayView's query.
    AssetsLedger ledger;
    QTimer timer;
    QElapsedTimer elapsed;
    QHash<QString, qint64> blockedUntil;
    // Pauses before one date of one account is read again, in this session only.
    // The stored cursor still waits for that date after a restart.
    struct Attempt {
        int partial = 0, failed = 0;
        qint64 readyAt = 0;
    };
    QHash<QString, Attempt> attempts;
    QSet<QString> denied;
    Account selected;
    Run run;
    QString status;
    quint64 epoch = 0;
    qint64 startedWall = 0, startedElapsed = 0;
    qint64 wrongMidnight = 0;     // Its balances were read by a wrong clock and still have to be withdrawn.
    bool transfersChanged = true; // Since the stored days were last compared with their history.
    bool active = false, paused = false, running = false;
    Private(Refresh* owner, Vault& v, Store& s, PortfolioController* p, Inputs injected)
        : q(owner),
          vault(v),
          store(s),
          portfolio(p),
          inputs(std::move(injected)),
          reader(v, inputs.transport, nullptr, inputs.clock),
          ledger(&v, p ? p->historyLedger()->filePath() : QFileInfo(v.filePath()).dir().filePath("assets.keefi")) {
        timer.setSingleShot(true);
        timer.setTimerType(Qt::PreciseTimer);
        elapsed.start();
    }
    qint64 now() const { return inputs.clock ? inputs.clock() : QDateTime::currentMSecsSinceEpoch(); }
    qint64 steady() const { return inputs.steady ? inputs.steady() : elapsed.elapsed(); }
    static QString taskKey(const QString& scope, const Run& task) {
        return reviewKey(task.date, scope) + (task.correction ? "/noon" : "/midnight");
    }
    bool available() const { return active && !paused && vault.isUnlocked() && !QCoreApplication::closingDown(); }
    void cancel() {
        ++epoch;
        timer.stop();
        reader.stop();
        ledger.cancelWindowRead();
        selected = {};
        run = {};
        running = false;
        status.clear();
        blockedUntil.clear();
        attempts.clear();
        denied.clear();
        transfersChanged = true;
    }
    void schedule(int delay = 60000) {
        if (!available())
            return;
        const auto at = now();
        const auto next = dueReports(at, {}).nextBoundary;
        timer.start(int(qBound<qint64>(1LL, qMin<qint64>(delay, next > at ? next - at : 60000), 60000LL)));
    }
    QList<Account> accounts() const {
        if (inputs.accounts)
            return inputs.accounts();
        if (!portfolio)
            return {};
        auto result = verifiedAccounts(*portfolio, &vault);
        const auto total = aggregateAccount(*portfolio, result);
        if (!total.scope.isEmpty())
            result.append(total);
        return result;
    }
    void finish(bool success, QString message, qint64 retry = 0) {
        const auto day = run.date;
        running = false;
        status = std::move(message);
        if (!success) {
            // The account rests for a minute. A date that keeps failing rests
            // longer, so it cannot hold back the dates after it.
            const auto pause = qMax<qint64>(retry, MinuteMs);
            auto& attempt = attempts[taskKey(selected.scope, run)];
            blockedUntil[selected.scope] = steady() + pause;
            attempt.readyAt = steady() + qMax(pause, MinuteMs << qMin(attempt.failed++, 4));
        }
        selected = {};
        run = {};
        reader.stop();
        schedule(700);
        emit q->changed();
        emit q->completed(day, success);
    }
    void commit(Evidence evidence, const QString& error = {}) {
        if (!available() || !running || !store.isOpen())
            return;
        if (!error.isEmpty()) {
            // An unreadable archive is a failed transaction. An authenticated
            // but incomplete set of observations is a valid, partial report.
            finish(false, QStringLiteral("자산 원장을 읽지 못해 기존 리포트를 유지했어요. %1").arg(error));
            return;
        }
        const auto at = now();
        const auto expected = startedWall + (steady() - startedElapsed);
        const auto previous = store.journal().sync.value(selected.scope).toObject().value("lastRead").toInteger();
        const auto settlement = QDateTime(run.date.addDays(1), QTime(12, 0), seoul()).toMSecsSinceEpoch();
        // A clock jump while a page or archive is outstanding must not advance
        // the successful cursor or mark a pre-noon observation as corrected.
        if (at <= 0 || at >= 32503680000000LL || qAbs(at - expected) > 120000 || run.date >= dayOf(at) ||
            previous > at + 120000 || (run.correction && at < settlement)) {
            finish(false, QStringLiteral("시계 변경을 감지해 갱신을 중단했어요. 날짜와 시간을 확인해 주세요."));
            return;
        }
        evidence.scope = selected.scope;
        bool awaitingClose = false;
        auto day =
            ledgerDay(run, evidence, at, selected.members.isEmpty() ? &selected.registration : nullptr, &awaitingClose);
        auto next = store.journal();
        QString reason;
        const auto capture = epoch;
        const auto complete = !selected.members.isEmpty() || reader.allSymbolsKnown();
        if (!mergeHistory(next, selected, run, reader.events(), day, complete, reader.message(), &reason, false,
                          evidence.moves)) {
            if (epoch == capture)
                finish(false, reason);
            return;
        }
        auto cursor = next.sync.value(selected.scope).toObject();
        if (selected.registration.provider == "binance") {
            auto coverage = cursor.value("queriedSymbols").toObject();
            coverage[dateKey(run.date)] = QJsonArray::fromStringList(reader.queriedSymbols());
            cursor["queriedSymbols"] = coverage;
        }
        const auto task = taskKey(selected.scope, run);
        const auto tried = attempts.value(task).partial;
        // A statement may already supply the balance. A transfer can still contradict the deposit it names.
        const auto known = summarize(effectiveDay(next, run.date, selected.scope));
        const bool coming = !cursor.value("complete").toBool() || evidence.transfersPending ||
                            (known.closing.isEmpty() && awaitingClose && at < day.flowEnd + 10 * MinuteMs);
        bool again = false;
        if (coming && tried < int(RetryMinutes.size()) && run.date >= dayOf(at).addDays(-RetryDays)) {
            // The date may have been settled before the user completed what was missing.
            const auto open = dueReports(at, cursor).pending.contains(run) ? cursor : reopenCursor(cursor, run);
            again = dueReports(at, open).pending.contains(run);
            if (again)
                cursor = open;
        }
        if (!again)
            cursor = advanceCursor(cursor, run, at);
        next.sync.insert(selected.scope, cursor);
        if (!store.commit(std::move(next), store.generation(), &reason)) {
            if (epoch == capture)
                finish(false, reason);
            return;
        }
        if (epoch != capture || !running || !available())
            return;
        if (again)
            attempts[task] = {tried + 1, 0, steady() + RetryMinutes[tried] * MinuteMs};
        else
            attempts.remove(task);
        const auto stored = effectiveDay(store.journal(), run.date, selected.scope);
        const auto summary = summarize(stored);
        auto text = selected.members.isEmpty()
                        ? QStringLiteral("%1 · %2 · %3건 확인 · %4")
                              .arg(dateKey(run.date), selected.registration.alias)
                              .arg(reader.events().size())
                              .arg(summary.label())
                        : QStringLiteral("%1 · 연결 계좌 전체 · %2").arg(dateKey(run.date), summary.label());
        if (!summary.reason.isEmpty())
            text += " · " + summary.reason;
        if (again)
            text += QStringLiteral(" · %1분 뒤 자동으로 다시 확인합니다.").arg(RetryMinutes[tried]);
        if (store.journal().sync.value(selected.scope).toObject().contains("gapThrough"))
            text += QStringLiteral(" · 거래소의 과거 조회 가능 기간을 넘긴 날짜는 명세서를 가져와 주세요.");
        finish(true, text);
    }
    void loaded(bool ok) {
        if (!running || !available())
            return;
        if (!ok) {
            if (reader.needsPermission())
                denied.insert(selected.scope);
            finish(false, reader.message(), reader.retryAfterMs());
            return;
        }
        if (inputs.evidence) {
            commit(inputs.evidence(selected, run.date));
            return;
        }
        if (!portfolio) {
            finish(false, QStringLiteral("계좌 조회가 준비되지 않았어요."));
            return;
        }
        const auto generation = epoch;
        const auto first = midnight(run.date) - DisplayFreshnessMs;
        const auto until = midnight(run.date.addDays(1)) + DisplayFreshnessMs;
        ledger.readWindowAsync(first, until,
                               [this, generation](bool ok, AssetsLedger::HistoryWindow rows, QString message) {
                                   if (generation != epoch || !available() || !running || !portfolio)
                                       return;
                                   Evidence data;
                                   if (!selected.members.isEmpty())
                                       data.bindings = selected.members;
                                   else
                                       data.bindings.insert(selected.ledgerScope, selected.binding);
                                   if (ok) {
                                       // The ledger keeps no order between a stored balance and
                                       // midnight, so only what this session read around it counts.
                                       data.quotes = std::move(rows.quotes);
                                       const auto inputs = portfolio->historyLedger()->coinInputs(&message);
                                       QSet<QString> readable;
                                       for (const auto& row : portfolio->snapshots())
                                           if (CoinPerformance::inScope(row))
                                               readable.insert(row.accountScope);
                                       addTransfers(data, selected, run.date, inputs.flows, inputs.earn, readable);
                                       if (auto* latest = portfolio->latestLedger(); latest && latest->isOpen())
                                           data.quotes.append(latest->quotes());
                                       addDayClose(data, portfolio->lastDayClose());
                                   }
                                   if (!ok && message.isEmpty())
                                       message = QStringLiteral("원장과 보관 파일의 상태를 확인해 주세요.");
                                   commit(std::move(data), message);
                               });
    }
    bool begin(Account candidate, Run task, bool manual) {
        if (running || !available() || !store.isOpen())
            return false;
        if (manual)
            denied.remove(candidate.scope);
        if (denied.contains(candidate.scope) || blockedUntil.value(candidate.scope) > steady())
            return false;
        startedWall = now();
        startedElapsed = steady();
        if (startedWall <= 0 || startedWall >= 32503680000000LL)
            return false;
        if (candidate.registration.provider == "binance") {
            QSet<QString> symbols(candidate.symbols.begin(), candidate.symbols.end());
            const auto cursor = store.journal().sync.value(candidate.scope).toObject();
            QStringList extra;
            if (extraReadSymbols(cursor.value("extraSymbols").toString(), &extra))
                for (const auto& name : extra)
                    symbols.insert(name);
            const auto prior = cursor.value("queriedSymbols").toObject().value(dateKey(task.date)).toArray();
            for (const auto& name : prior)
                if (binanceUsdmSymbolValid(name.toString()))
                    symbols.insert(name.toString());
            for (const auto& event : store.journal().events)
                if (event.scope == candidate.scope && event.kind == Event::Kind::Fill && !event.symbol.isEmpty() &&
                    dayOf(event.time) >= task.date.addDays(-7) && dayOf(event.time) <= task.date)
                    symbols.insert(event.symbol);
            candidate.symbols = symbols.values();
        }
        if (!candidate.members.isEmpty()) {
            reader.stop();
            selected = std::move(candidate);
            run = task;
            running = true;
            const auto capture = ++epoch;
            timer.stop();
            status = QStringLiteral("%1 · 전체 계좌 마감 근거 확인 중").arg(dateKey(task.date));
            QTimer::singleShot(0, q, [this, capture] {
                if (running && epoch == capture)
                    loaded(true);
            });
            emit q->changed();
            return true;
        }
        if (!reader.start(candidate, task.date))
            return false;
        selected = std::move(candidate);
        run = task;
        running = true;
        ++epoch;
        timer.stop();
        status = QStringLiteral("%1 · %2 · %3 이력 조회 중")
                     .arg(dateKey(task.date), selected.registration.alias,
                          task.correction ? QStringLiteral("보정") : QStringLiteral("잠정"));
        // A current balance refresh is useful to repair the local evidence set.
        // atBoundary never treats a later read alone as yesterday's close.
        if (portfolio && run.date == dayOf(now()).addDays(-1)) {
            portfolio->refreshConnection(selected.registration.id);
            if (selected.registration.provider == "binance" && manual)
                portfolio->refreshCoinFlows();
        }
        emit q->changed();
        return true;
    }
    // A clock that is set right hours later was wrong at the last midnight, too.
    // That date may be settled by now, so no other read would look at it again.
    void withdrawWrongMidnight() {
        if (!wrongMidnight || !available() || !store.load())
            return;
        auto next = store.journal();
        if (!withdrawMidnight(next, wrongMidnight) || store.commit(std::move(next), store.generation()))
            wrongMidnight = 0;
    }
    // A transfer can be listed or confirmed long after its day was settled, when nothing else would look at it again.
    void reopenChangedDays() {
        if (!transfersChanged || !portfolio)
            return;
        QString error;
        const auto stored = portfolio->historyLedger()->coinInputs(&error);
        if (!error.isEmpty())
            return;
        auto next = store.journal();
        const auto due = reopenChanged(next, stored.flows, stored.earn, now());
        if (!store.commit(std::move(next), store.generation())) // Writes nothing when nothing has changed.
            return;
        transfersChanged = false;
        for (const auto& [scope, task] : due)
            attempts.remove(taskKey(scope, task));
    }
    void check() {
        withdrawWrongMidnight();
        if (!available() || running)
            return;
        schedule();
        // What is stored is compared with the transfers even while no account can be read.
        const auto sources = accounts();
        if (sources.isEmpty() && !(portfolio && transfersChanged))
            return;
        QString error;
        if (!store.load(&error)) {
            status = error;
            emit q->changed();
            return;
        }
        reopenChangedDays();
        const auto at = now();
        for (const auto& account : sources) {
            const auto plan = dueReports(at, store.journal().sync.value(account.scope).toObject());
            if (!plan.issue.isEmpty() && plan.pending.isEmpty()) {
                status = plan.issue;
                emit q->changed();
            }
            if (denied.contains(account.scope) || blockedUntil.value(account.scope) > steady())
                continue;
            for (const auto& task : plan.pending) {
                if (attempts.value(taskKey(account.scope, task)).readyAt > steady())
                    continue;
                if (begin(account, task, false))
                    return;
                break; // Nothing of this account can start now.
            }
        }
    }
};

Refresh::Refresh(Vault& vault, Store& store, PortfolioController* portfolio, Inputs inputs, QObject* parent)
    : QObject(parent), d_(std::make_unique<Private>(this, vault, store, portfolio, std::move(inputs))) {
    connect(&d_->timer, &QTimer::timeout, this, &Refresh::check);
    connect(&d_->reader, &HistoryReader::finished, this, [this](bool ok) { d_->loaded(ok); });
    connect(&vault, &Vault::aboutToLock, this, [this] {
        d_->cancel();
        emit changed();
    });
    connect(&vault, &Vault::accountsChanged, this, [this] {
        d_->cancel();
        d_->schedule(1000);
        emit changed();
    });
    connect(&vault, &Vault::stateChanged, this, [this] {
        if (!busy())
            d_->schedule(500);
    });
    connect(&store, &Store::cleared, this, [this] {
        d_->cancel();
        emit changed();
    });
    if (portfolio) {
        connect(portfolio, &PortfolioController::aboutToReset, this, [this] {
            d_->cancel();
            d_->schedule(1000);
        });
        connect(portfolio, &PortfolioController::midnightClockWrong, this, [this](qint64 at) {
            d_->wrongMidnight = at;
            d_->withdrawWrongMidnight();
        });
        connect(portfolio->historyLedger(), &AssetsLedger::collectionWriteFinished, this,
                [this](quint64, bool written, const QString&) { d_->transfersChanged |= written; });
        connect(portfolio, &PortfolioController::assetsChanged, this, [this] {
            if (!busy() && (!d_->timer.isActive() || d_->timer.remainingTime() > 2000))
                d_->schedule(1500);
        });
    }
    if (auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        d_->paused = app->applicationState() == Qt::ApplicationSuspended;
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            d_->paused = state == Qt::ApplicationSuspended;
            if (d_->paused)
                d_->cancel();
            else if (!busy())
                d_->schedule(200);
        });
    }
    if (auto* app = QCoreApplication::instance())
        connect(app, &QCoreApplication::aboutToQuit, this, &Refresh::stop);
}
Refresh::~Refresh() {
    d_->cancel();
}
bool Refresh::busy() const {
    return d_->running;
}
QString Refresh::status() const {
    return d_->status;
}
void Refresh::stop() {
    d_->active = false;
    d_->cancel();
    emit changed();
}
void Refresh::setActive(bool enabled) {
    if (d_->active == enabled)
        return;
    if (!enabled) {
        stop();
        return;
    }
    d_->active = true;
    d_->schedule(1);
}
void Refresh::check() {
    d_->check();
}
bool Refresh::request(QDate date, const QString& scope) {
    if (!d_->available())
        return false;
    if (busy())
        return d_->run.date == date && (scope.isEmpty() || scope == d_->selected.scope);
    const auto now = d_->now();
    auto reject = [this](const QString& text) {
        d_->status = text;
        emit changed();
        return false;
    };
    if (!date.isValid() || date >= dayOf(now))
        return reject(tr("하루가 끝난 뒤 조회할 수 있어요. 한국 시간으로 지난 날짜를 선택해 주세요."));
    if (date < availableSince(now))
        return reject(tr("거래소의 조회 가능 기간을 넘었어요. 명세서를 가져와 주세요."));
    QString error;
    if (!d_->store.load(&error))
        return reject(error);
    for (const auto& account : d_->accounts()) {
        if (!scope.isEmpty() && account.scope != scope)
            continue;
        if (d_->begin(account, {date, corrects(date, now)}, true))
            return true;
        return reject(tr("조회 제한이 풀린 뒤 다시 시도해 주세요."));
    }
    return reject(tr("내 계좌에서 잔고 조회를 완료한 Binance USDⓈ-M 또는 OKX 계좌가 필요해요."));
}
} // namespace keefi::report
