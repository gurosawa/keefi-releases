#pragma once
#include "keefi/ReportJournal.h"

namespace keefi::report {
struct Metric {
    int count = 0, wins = 0, losses = 0, ties = 0;
    QString total, gains, lossesTotal;
    void append(const QString& net);
    QString average() const;
    QString averageGain() const;
    QString averageLoss() const;
    QString winRate() const;
};
struct Statistics {
    QString currency;
    qint64 from = 0, until = 0;
    Metric entered, exited, completed, unassignedFunding;
    QMap<QString, QMap<QString, Metric>> groups;
    QMap<QString, int> exclusions;
    QMap<QDate, QString> dailyRealized;
    QMap<QDate, QString> balances, dailyProfit, reportedOnly;
    int observations = 0, missingDays = 0, realizationCount = 0;
    QString maxDrawdown;
};
Statistics statistics(const QList<Trade>& trades, const Journal&, const QString& scope, const QString& currency,
                      qint64 from, qint64 until);
QString exclusionSummary(const Statistics&);
// True for the reasons this program writes itself. An imported record may hold
// any text there, which must not leave with a copied table.
bool knownExclusion(const QString& reason);
} // namespace keefi::report
