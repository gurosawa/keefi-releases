#pragma once

#include "keefi/ReportJournal.h"
#include "keefi/TradingTransport.h"

#include <QObject>
#include <QPointer>

#include <functional>
#include <memory>

namespace keefi {
class Vault;
namespace report {
struct Account {
    AccountRecord registration;
    QString scope, ledgerScope, binding;
    QStringList markets, symbols;
    QMap<QString, QString> members; // Aggregate only. Never sent to an exchange.
    QStringList tradeScopes;        // Verified history markets, a subset of the balance coverage.
};
struct Query {
    Operation operation = Operation::ReportIncome;
    QString symbol, family, subtype, after;
    qint64 first = 0, until = 0; // Always half-open, including split windows.
    int pages = 0;
};
struct Page {
    enum class Result { Complete, Next, Split, Error, Permission, Limited };
    Result result = Result::Error;
    QString reason, after;
    QList<Event> events;
};
RequestSpec historyRequest(const Account&, const Query&, const CredentialSet&, qint64 serverNow, QString* error);
Page historyResponse(const Account&, const Query&, const HttpResult&);
QList<Query> continueQuery(const Query&, const Page&);
bool extraReadSymbols(const QString& input, QStringList* symbols);
QString checkIncome(const QMap<QString, Event>& events);

// Only this reader borrows credentials. It never retains them in a queue,
// authentication journal, retry job or UI message.
class HistoryReader final : public QObject {
    Q_OBJECT
  public:
    HistoryReader(Vault&, TradingTransport*, QObject* parent = nullptr, std::function<qint64()> now = {});
    ~HistoryReader() override;
    bool start(const Account&, QDate);
    void stop();
    bool busy() const;
    qint64 retryAfterMs() const;
    bool needsPermission() const;
    const QMap<QString, Event>& events() const;
    const QString& message() const;
    bool allSymbolsKnown() const;
    QStringList queriedSymbols() const;
  signals:
    void finished(bool success);

  private:
    struct Private;
    std::unique_ptr<Private> d_;
};
} // namespace report
} // namespace keefi
