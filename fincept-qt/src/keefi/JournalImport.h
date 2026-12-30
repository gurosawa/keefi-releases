#pragma once

#include "keefi/AssetValuation.h"
#include "keefi/JournalFile.h"
#include "keefi/ReportJournal.h"

#include <QList>

#include <memory>

namespace keefi::report {
struct ImportMapping {
    enum class Kind { Automatic, Trades, Daily, Fills };
    Kind kind = Kind::Automatic;
    QStringList fields; // Semantic key or "extra" / "ignore" for each source column.
    QByteArray zone = "Asia/Seoul";
    QString currency = "KRW", scope = PersonalScope;
    bool includesCosts = true;
};
struct ImportRow {
    enum class Status { Ready, Duplicate, Conflict, Unknown };
    Status status = Status::Unknown;
    QString reason, key;
    QString label() const;
};
struct ImportPreview {
    QList<ImportRow> rows;
    int ready = 0, duplicates = 0, conflicts = 0, unknown = 0;
    QString error;
    QStringList omitted; // Identifier columns this row type does not store.
    int dateOnly = 0;    // Accepted trades whose entry or closing has no clock.
    int keptNotes = 0;   // Accepted fills whose trade already has another note.
    QStringList apart;   // Pairs of names that may be one instrument, while their executions are not grouped together.
    QString side;        // Direction named only by column titles such as 매수일 and 매도가.
    QStringList taxes;   // Columns with a tax that is missing from the results, as no field takes it.
    bool unpriced = false; // Accepted fills neither state what they realized nor are of a spot market.
    Journal candidate;
};

// All plaintext stays on the owning thread. Drop a scan on remap, cancel or
// lock; a partially inspected candidate can never be committed.
class ImportScan final {
  public:
    ImportScan(const Sheet&, const ImportMapping&, const Journal&, const QList<AssetRecordId>& ledgerIds = {},
               const QList<Trade>* projection = nullptr);
    ~ImportScan();
    bool advance(int rows);
    int processed() const;
    int total() const;
    ImportPreview takeResult();

  private:
    struct Private;
    std::unique_ptr<Private> d_;
};
QList<QPair<QString, QString>> journalFields();
bool sensitiveColumn(const QString& name);
// What a row of a file looks like while its header is searched.
struct RowKind {
    int titles = 0;       // How many journal fields its cells name.
    QList<int> dates;     // The cells that name a date or time, unless that date stands beside them.
    bool figures = false; // It holds an amount, a date or a time itself.
    bool record = false;  // It begins with a date, so a title in it is only a note.
};
RowKind rowKind(const QStringList& cells);
// Whether a column title says that the amounts below it are something else than those below `above`.
bool otherAmounts(const QString& title, const QString& above);
bool figureCell(const QString& cell); // An amount, a date or a time, also as it is shown.
// A date as it is written, or stored by a spreadsheet. A total such as 12,000 is a day long ago.
bool dateCell(const QString& cell);
// Both head the same columns. A later one may leave out or change what is no journal field.
bool sameTitles(const QStringList& header, const QStringList& row);
// The zones that the titles of the mapped times name, by field. Where they differ,
// each applies to its own column. Otherwise the zone of the mapping applies to all.
QMap<QString, QByteArray> statedZones(const QStringList& titles, const QStringList& fields);
QByteArray suggestZone(const QStringList& titles, const QStringList& fields);
ImportMapping suggestMapping(const Sheet&, const Journal&);
ImportPreview previewImport(const Sheet&, const ImportMapping&, const Journal&,
                            const QList<AssetRecordId>& ledgerIds = {});
qint64 parseTime(const QString& text, const QTimeZone& zone, bool date1904 = false, bool* dayOnly = nullptr);
Sheet exportTrades(const QList<Trade>&, const Journal&, bool aliases, bool notes);
Sheet exportDays(const QList<Day>&, const Journal&, bool notes);
bool withheld(const Day&); // It holds a balance or transfer that is not confirmed, so the export leaves it out.
QString zoneColumn();      // The title of the zone that a day of an export belongs to.
} // namespace keefi::report
