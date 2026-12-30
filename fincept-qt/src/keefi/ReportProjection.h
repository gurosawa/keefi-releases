#pragma once
#include "keefi/ReportJournal.h"

namespace keefi::report {
struct IncomeReconciliation {
    QSet<QString> disputedFills;
    QSet<QString> disputedAmounts; // Those of them whose realized amount is not confirmed, rather than just the fee.
    QString reason;
};
IncomeReconciliation reconcileIncome(const QMap<QString, Event>&);
QString fillTradeId(const Event&);
QString ratio(const QString& positiveNumerator, const QString& positiveDenominator, int precision = 12);
QList<Trade> projectTrades(const Journal&);
QStringList originalFills(const Trade&, const Journal&);
QString tradeDescription(const Trade&);
bool touchesDate(const Trade&, QDate);
} // namespace keefi::report
