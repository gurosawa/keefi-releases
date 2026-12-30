#pragma once

#include <QDate>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <QTimeZone>

#include <optional>

namespace keefi::report {
const QTimeZone& seoul();
qint64 midnight(QDate date);
QDate dayOf(qint64 ms);
QString idFor(const QString& type, const QStringList& parts);
QString number(const QString& text); // Signed, exact, non-exponential decimal. Empty means unknown.
QString negate(const QString& amount);
QString difference(const QString& left, const QString& right);
QString showMoney(const QString& value, const QString& currency);
bool validCurrency(const QString& code); // Exchanges list assets with a single letter, such as W or S.
QString dateKey(QDate date);
QString reviewKey(QDate date, const QString& scope);
QString newId();
inline const QString PersonalScope = QStringLiteral("personal");

// The source type of an imported fill whose amount is what was left after its fee.
inline const QString NetOfFee = QStringLiteral("NET");
// Immutable source rows are kept separate from projections and user annotations.
// The currency of the fee may differ from that of the realized amount.
struct Event {
    enum class Kind { Fill, Realized, Commission, Funding, Deposit, Withdrawal, Transfer, Other };
    Kind kind = Kind::Fill;
    QString id, sourceId, orderId, scope, provider, market, symbol, side, positionSide;
    QString tradeRef, sourceType;
    QString quantity, price, amount, currency, cost, costCurrency, transferRef, peerScope;
    qint64 time = 0, recorded = 0;
    bool operator==(const Event&) const = default;
};
struct Realization {
    qint64 time = 0;
    QString amount, currency;
    QString fundingEvent = {}; // Projection only. Never a second posting.
    bool operator==(const Realization&) const = default;
};
struct Trade {
    QString id, scope, alias, provider, market, symbol, side, currency;
    QString quantity, entryPrice, exitPrice, cost, pnl;
    qint64 opened = 0, closed = 0;
    // The source names a date without a clock. The time is the start of that
    // Korean day and never stands for an hour or a holding time.
    bool openedDay = false, closedDay = false;
    QString sourceId, exclusion;
    QStringList fills;
    QList<Realization> realizations;
    QMap<QString, QString> columns;
    bool operator==(const Trade&) const = default;
};
struct Review {
    QString plan, memo, strategy, reason, target, stop, risk, emotion, mistake, draft;
    QStringList tags, anchors;
    QMap<QString, QString> columns;
    QByteArray photo;
    bool operator==(const Review&) const = default;
    bool empty() const;
};
// Whatever happened to an account in this time may or may not be part of a balance read then.
struct ReadWindow {
    qint64 from = 0, until = 0;
    bool contains(qint64 time) const { return time > from && time < until; }
    bool operator==(const ReadWindow&) const = default;
};
struct Observation {
    QString value, scope, currency;
    qint64 time = 0;
    bool complete = false;
    // Equal balances read on either side of `time` establish what was held at
    // that moment. Both are 0 for a read at the moment itself or a statement.
    qint64 before = 0, after = 0;
    QString reason = {};                  // Why the reads around that moment could not establish it.
    QMap<QString, ReadWindow> reads = {}; // By verified account scope, for a value found by reads.
    bool operator==(const Observation&) const = default;
};
struct Day {
    QDate date;
    QString scope, currency;
    Observation opening, closing;
    QString netDeposit, flowScope, flowCurrency;
    qint64 flowStart = 0, flowEnd = 0, updated = 0;
    bool flowsComplete = false, finalRead = false;
    QString reportedPnl, source, issue;
    QString flowIssue = {}; // Why the net deposit is unknown.
    // By account, a digest of the transfers this day was read with. It is empty where the history did not reach the
    // whole day yet, and ends with a question mark while the user has not confirmed what no history of Upbit tells.
    // A history that says something else is newer.
    QMap<QString, QString> transferDigests = {};
    // Of a statement, and of a day completed with it: the transfers of that day changed after it was given. Its deposit
    // has to be confirmed again.
    bool outdated = false;
    QMap<QString, QString> columns;
    // Never stored. Another record of the same day or midnight contradicts it, so its profit is withheld.
    bool disputed = false;
    bool operator==(const Day&) const = default;
};
struct DailySummary {
    enum class State { Insufficient, Provisional, Corrected };
    State state = State::Insufficient;
    QString opening, closing, change, deposit, profit, reason;
    QString label() const;
};
DailySummary summarize(const Day&);
struct Journal {
    QMap<QString, Event> events;
    QMap<QString, Trade> trades;   // Handwritten or imported trades, never rebuilt from fills.
    QMap<QString, Day> days;       // Evidence and source totals. Aggregates are derived on demand.
    QMap<QString, Day> statements; // User-confirmed scope. A refresh never changes what they say.
    QMap<QString, Review> reviews; // Separate namespace for daily and trade notes.
    QStringList columns;
    QMap<QString, QString> templates;
    QJsonObject mappings;
    QJsonObject sync; // Per-scope durable cursors, independent of editable fields.
    bool operator==(const Journal&) const = default;
};
// Membership only filters trade records. Never add component account
// balances or daily profits to the independently valued portfolio.
QSet<QString> tradeScopes(const Journal&, const QString& scope);
Day effectiveDay(const Journal&, QDate date, const QString& scope);
// Fills what an automatic day lacks. Returns false, and says so in the day, when
// the statement of the same scope contradicts it.
bool completeWithStatement(Day& day, const Day& statement);
bool validDay(const Day&);
bool closesBeforeEntry(const Trade&); // By day when the closing has no clock.
bool validTrade(const Trade&, QString* error = nullptr);
bool validEvent(const Event&);
bool validReview(const Review&);
Review linkedReview(const Journal&, const Trade&);
QStringList unlinkedReviews(const Journal&, const QList<Trade>&);
bool relinkReview(Journal&, const QString& from, const Trade& target);
// Whether a trade was written or imported by hand. What was read from an
// exchange is evidence and stays.
bool removableTrade(const Journal&, const Trade&);
// Removes its fills and its own note. A note of a trade that shared one of the
// fills stays, and so does one that waits to be linked again.
bool removeTrade(Journal&, const Trade&);
QJsonObject encodeJournal(const Journal&);
bool decodeJournal(const QJsonObject&, Journal*, QString* error);
} // namespace keefi::report
