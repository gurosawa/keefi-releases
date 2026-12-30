#pragma once

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QStringList>

#include <utility>

namespace keefi::report {
// A cell is always inert text. The header is separate from the data rows.
struct Sheet {
    // One cell over several rows or columns. Only the first of them holds its text.
    struct Merge {
        int column = 0, lastColumn = 0, first = 0, last = 0;
    };
    QString name;
    QStringList headers;
    QList<QStringList> rows;
    QList<Merge> merges;
    // What a file has written for a cell, by row and column, if it is a little less than the whole number in
    // `rows`. That is the last moment of a day where the cell holds a time, and a round amount anywhere else.
    QMap<std::pair<int, int>, QString> exact;
    bool date1904 = false;
    bool calculated = false; // Some cells hold the result their formula had when the file was saved.
    int leadingRows = 0;     // Titles or totals above the header, not imported.
    // Tables that stand one below the other on a sheet are read as a sheet each. The fullest is number 0.
    int table = 0, tables = 1;
};
struct Workbook {
    QList<Sheet> sheets;
    QString warning;
};
constexpr int MaxRows = 50000, MaxColumns = 128, MaxCell = 16384;
constexpr qsizetype MaxExchangeBytes = 32 * 1024 * 1024;
bool uncalculatedCell(const QString& text);                // A formula without a stored result.
bool unreadableCell(const QString& text);                  // The same or an error such as #DIV/0!.
QString cellText(const Sheet& sheet, int row, int column); // As seen, also below the first row of a merged cell.
bool readWorkbook(const QByteArray& bytes, bool xlsx, Workbook* out, QString* error);
bool openWorkbook(const QString& path, Workbook* out, QString* error);
QByteArray csvBytes(const Sheet& sheet);
QByteArray xlsxBytes(const QList<Sheet>& sheets);
bool saveWorkbook(const QString& path, const Sheet& sheet, QString* error);
} // namespace keefi::report
