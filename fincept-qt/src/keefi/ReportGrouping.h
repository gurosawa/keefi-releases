#pragma once
#include "keefi/ReportJournal.h"

namespace keefi::report {
// What a fill did beyond what its side and quantity tell.
struct FillRole {
    bool missed = false;  // What was open before it has ended in fills that are missing.
    bool earlier = false; // It closed something that was opened before the known fills.
    bool doubted = false; // Fills are missing later on, and nothing proves what was open here.
    bool feeOnly = false; // The amount it lists is just its fee.
    QString rest = {};    // The quantity that it opened after that, if it is known.
};
bool spotMarket(const QString& market);
// A one-way position can turn, the leg of a hedge cannot.
bool hedgeLeg(const Event&);
// A contract that settles in its own base coin earns in that coin. Its value is
// the quantity divided by the price, and its average price is harmonic.
bool inverseContract(const Event&);
// What a fill realized before its fee.
QString grossAmount(const Event&);
// Explains the fills of one instrument, in the order in which they happened.
// The amounts of doubtful rows are not relied on.
QList<FillRole> explainFills(const QList<Event>& fills, const QSet<QString>& doubtful);
} // namespace keefi::report
