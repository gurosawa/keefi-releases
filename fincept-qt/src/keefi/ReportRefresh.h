#pragma once
#include "keefi/PortfolioCheckpoint.h"
#include "keefi/ReportHistory.h"
#include "keefi/ReportStore.h"

#include <QDateTime>

#include <functional>
#include <memory>

namespace keefi {
class PortfolioController;
struct EarnAccountState;
struct FlowAccountState;
namespace report {
struct Run {
    QDate date;
    bool correction = false;
    bool operator==(const Run&) const = default;
};
struct Plan {
    QList<Run> pending;
    QString issue;
    qint64 nextBoundary = 0;
};
Plan dueReports(qint64 nowMs, const QJsonObject& cursor);
QJsonObject touchCursor(QJsonObject cursor, qint64 nowMs); // Records a visit without completing any date.
QJsonObject advanceCursor(QJsonObject cursor, const Run&, qint64 nowMs);
// Makes one settled date due again. The dates after it stay settled.
QJsonObject reopenCursor(QJsonObject cursor, const Run&);
struct Evidence {
    QString scope;
    QMap<QString, QString> bindings; // verified account scope -> credential binding
    QList<AssetSnapshot> snapshots;
    QSet<QString> requestedAfter; // Ids of those asked for only once that day had ended.
    QMap<QString, qint64> asked;  // When each of them was asked for, where that is known.
    qint64 clockChangedAt = 0;    // The midnight around which the clock of this computer changed.
    QList<AssetQuote> quotes;
    QList<AssetEvent> transfers;            // What came into or left the accounts on that day.
    QMultiMap<QString, qint64> moves;       // When a transfer of any kind may have touched an account around midnight.
    QMap<QString, QString> transferDigests; // Day::transferDigests
    bool externalComplete = false;
    bool transfersPending = false; // A supported transfer history does not tell about all of this day yet.
    QString transferIssue;         // What only the user can add to it.
};
// Adds the balances read around the last midnight, the only ones whose order to it is known.
void addDayClose(Evidence&, const DayClose&);
// Adds the transfers of that day in or out of the accounts. `readable` names the
// verified accounts whose transfer history the app collects at all.
void addTransfers(Evidence&, const Account&, QDate, const QList<FlowAccountState>&, const QList<EarnAccountState>&,
                  const QSet<QString>& readable);
// awaitingClose is set while only the balance read after midnight is missing.
Day ledgerDay(const Run&, const Evidence&, qint64 received, const AccountRecord* market = nullptr,
              bool* awaitingClose = nullptr);
// settled = false stores what was read but leaves the date due for another read.
// `moves` are Evidence::moves. Every closing read around one of them is withdrawn.
bool mergeHistory(Journal& book, const Account&, const Run&, const QMap<QString, Event>& events, Day day, bool complete,
                  const QString& issue, QString* error, bool settled = true,
                  const QMultiMap<QString, qint64>& moves = {});
// Withdraws the deposit of every recent day that was read with an earlier state of these histories and makes the
// day due again. A closing with a transfer right beside its midnight goes as well. Where only the word of the user
// about an Upbit account has changed, the deposit stays and merely stops or begins to count. Returns the reads to
// repeat by scope.
QList<std::pair<QString, Run>> reopenChanged(Journal& book, const QList<FlowAccountState>&,
                                             const QList<EarnAccountState>&, qint64 now);
// Withdraws every balance that was read around this midnight, since the clock was wrong. False when there is none.
bool withdrawMidnight(Journal& book, qint64 at);
QList<Account> verifiedAccounts(const PortfolioController&, const Vault* vault = nullptr);
Account portfolioReport(const QMap<QString, QString>& balances, const QList<Account>& verified);

class Refresh final : public QObject {
    Q_OBJECT
  public:
    struct Inputs {
        std::function<qint64()> clock;
        std::function<qint64()> steady; // Monotonic milliseconds for pauses between reads.
        std::function<QList<Account>()> accounts;
        std::function<Evidence(const Account&, QDate)> evidence;
        TradingTransport* transport = nullptr;
    };
    Refresh(Vault&, Store&, PortfolioController*, Inputs inputs, QObject* parent = nullptr);
    ~Refresh() override;
    void setActive(bool enabled);
    void check();
    bool request(QDate, const QString& scope = {});
    void stop();
    bool busy() const;
    QString status() const;
  signals:
    void changed();
    void completed(QDate date, bool success);

  private:
    struct Private;
    std::unique_ptr<Private> d_;
};
} // namespace report
} // namespace keefi
