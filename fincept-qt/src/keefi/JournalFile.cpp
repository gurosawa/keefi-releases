#include "keefi/JournalFile.h"

#include "keefi/JournalImport.h"
#include "keefi/XmlInputGuard.h"

#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringConverter>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>
#include <zlib.h>

namespace keefi::report {
namespace {
constexpr qsizetype MaxExpanded = 64 * 1024 * 1024, MaxCells = 1000000;
constexpr int MaxSheets = 32, MaxTables = 64, SheetColumns = 16384, SheetRows = 1048576, HeaderSearch = 20,
              DelimiterSearch = 200, MaxTitle = 160;
// The records of a sheet, and above each of its tables the titles and a few other lines.
constexpr int MaxLines = MaxRows + MaxTables * (HeaderSearch + 1);
const QString MainNs = QStringLiteral("http://schemas.openxmlformats.org/spreadsheetml/2006/main");
const QString OfficeNs = QStringLiteral("http://schemas.openxmlformats.org/officeDocument/2006/relationships");
const QString PackageNs = QStringLiteral("http://schemas.openxmlformats.org/package/2006/relationships");
const QString NoResult = QStringLiteral("[결과 없는 수식]");
bool fail(QString* error, const QString& message) {
    if (error)
        *error = message;
    return false;
}
bool validSheet(const Sheet& sheet) {
    if (sheet.headers.isEmpty() || sheet.headers.size() > MaxColumns || sheet.rows.size() > MaxRows ||
        sheet.rows.size() * sheet.headers.size() > MaxCells)
        return false;
    for (const auto& text : sheet.headers)
        if (text.size() > MaxTitle || !text.isValidUtf16() || text.contains(QChar::Null))
            return false;
    qsizetype characters = 0;
    for (const auto& row : sheet.rows) {
        if (row.size() > sheet.headers.size())
            return false;
        for (const auto& cell : row) {
            characters += cell.size();
            if (cell.size() > MaxCell || characters > MaxExpanded || !cell.isValidUtf16() || cell.contains(QChar::Null))
                return false;
        }
    }
    return true;
}
int column(const QString& ref) {
    int result = 0;
    for (const auto c : ref) {
        if (c >= '0' && c <= '9')
            break;
        if (c < 'A' || c > 'Z')
            return -1;
        result = result * 26 + c.unicode() - 'A' + 1;
        if (result > SheetColumns)
            return -1;
    }
    return result - 1;
}
QString columnName(int index) {
    QString result;
    for (int n = index + 1; n > 0; n = (n - 1) / 26)
        result.prepend(QChar('A' + (n - 1) % 26));
    return result;
}

struct Row {
    QStringList cells;
    int number = 0; // Its place in the sheet.
    bool calculated = false;
    QMap<int, QString> exact{}; // By column of the sheet.
};
struct Grid {
    QList<Row> rows;
    QList<Sheet::Merge> merges; // In sheet columns and row numbers.
    bool fits = true;           // Small enough to be one table.
};
// Blank rows are layout, not data.
void keep(QList<Row>& rows, Row row) {
    if (std::any_of(row.cells.cbegin(), row.cells.cend(), [](const auto& cell) { return !cell.isEmpty(); }))
        rows.append(std::move(row));
}
// Spreadsheets compute in binary. They store 1.1000000000000001 for a typed 1.1
// and 300.29999999997381 for (70100.2 - 70000.1) * 3, and show neither. A number
// becomes the round one that it misses only by such a rounding error: beyond 15
// digits, or beyond 10 decimals if a formula left it and hardly a billionth of
// it is lost. Any other result keeps the 15 digits a cell can show, and any other
// typed number keeps all of its digits. What 0.1 + 0.2 - 0.3 leaves looks like a
// very small amount. Such a result keeps its exponent, and the import asks for it.
// A whole number may be an identifier and stays as it is written.
QString withoutNoise(const QString& text, bool calculated) {
    bool ok = false;
    const auto value = text.toDouble(&ok);
    if (!ok || (!text.contains('.') && !text.contains('e', Qt::CaseInsensitive)))
        return text;
    int digits = 0;
    for (const auto c : text) {
        if (c == 'e' || c == 'E')
            break;
        if (c.isDigit() && (digits || c != '0'))
            ++digits;
    }
    if (digits > 17)
        return text; // Never held in binary.
    if (value == 0)
        return QStringLiteral("0");
    const auto plain = [value](int decimals) {
        auto written = QString::number(value, 'f', decimals);
        while (written.contains('.') && (written.endsWith('0') || written.endsWith('.')))
            written.chop(1);
        return written == "-0" ? QStringLiteral("0") : written;
    };
    const int shown = 14 - int(std::floor(std::log10(std::abs(value))));
    for (const int decimals : {shown, 10}) {
        if (decimals < 4 || (decimals != shown && !calculated) ||
            !QString::number(value, 'f', decimals).endsWith("0000"))
            continue;
        const auto round = plain(decimals);
        if (decimals == shown || std::abs(round.toDouble() - value) <= std::abs(value) * 1e-9)
            return round;
    }
    if (calculated && std::abs(value) < 1e-13)
        return QString::number(value, 'E', 14);
    return calculated && shown >= 0 ? plain(shown) : QString::number(value, 'f', QLocale::FloatingPointShortest);
}
// Whether `text` is the whole number just above what is written. As a day it is the next
// one, even where binary numbers cannot tell the two apart.
bool roundedUp(const QString& written, const QString& text) {
    const auto exponent = written.indexOf('e', 0, Qt::CaseInsensitive);
    auto digits = written.left(exponent);
    const auto point = digits.indexOf('.');
    const auto size = (point < 0 ? digits.size() : point) + (exponent < 0 ? 0 : written.mid(exponent + 1).toInt());
    const auto rounded = text.toLongLong();
    if (rounded <= 0)
        return false;
    digits = digits.remove('.').left(qMax<qsizetype>(size, 0));
    return rounded > digits.leftJustified(size, '0').toLongLong();
}
// A hand-made journal may start with a title or totals. Where no title stands above
// the dates of its records, the header is the row that names the most known columns,
// above all a date and nothing but titles. Totals beside their labels and a trade
// noted in the same words are no header unless they name a date. If no row qualifies,
// the header is the first row about as wide as the table, or the line above when that
// row already holds figures.
qsizetype headerRow(const QList<Row>& rows) {
    const auto searched = qMin<qsizetype>(rows.size(), HeaderSearch);
    const auto filled = [&rows](qsizetype i) {
        const auto& cells = rows.at(i).cells;
        return cells.size() - cells.count(QString{});
    };
    QList<RowKind> kinds;
    qsizetype best = 0, widest = 0;
    std::pair<bool, int> most;
    for (qsizetype i = 0; i < searched; ++i) {
        const auto kind = rowKind(rows.at(i).cells);
        const bool dated = !kind.dates.isEmpty() && !kind.record;
        const std::pair score{dated && !kind.figures, kind.titles + (dated ? 2 : 0) + (kind.figures ? 0 : 1)};
        if (kind.titles > 1 && (dated || !kind.figures) && score > most) {
            most = score;
            best = i;
        }
        widest = qMax(widest, filled(i));
        kinds.append(kind);
    }
    if (most.second)
        return best;
    while (filled(best) * 2 < widest)
        ++best;
    for (auto i = best; i >= 0; --i)
        if (!kinds.at(i).figures)
            return i;
    return best;
}
struct Table {
    qsizetype header = 0, end = 0; // Its records are the rows between them.
    int titles = 0;
    QList<int> dates; // The columns that name a date or time.
    // A cell that holds the other separator of the file was not divided and is no date.
    bool holdsDate(const QStringList& cells, QChar other = QChar::Null) const {
        return std::any_of(dates.cbegin(), dates.cend(), [&cells, other](int column) {
            const auto cell = cells.value(column);
            return !cell.contains(other) &&
                   std::any_of(cell.cbegin(), cell.cend(), [](QChar c) { return c.isDigit(); });
        });
    }
};
// A row of words below a table may head the next one although nobody knows all of its
// titles. It stands where the table above has its dates, and names a date there or stands
// right above a record. If only one title is known, one that gives the amounts below it
// another meaning tells the row from a note. So does a gap, another width or other amounts
// than above, unless there are only two words or a value of that record has no title.
bool otherTitles(const QList<Row>& rows, const Table& above, Table& table) {
    const auto& cells = rows.at(table.header).cells;
    const auto lettered = [](const QString& cell) {
        return std::any_of(cell.cbegin(), cell.cend(), [](QChar c) { return c.isLetter(); });
    };
    const auto words = std::count_if(cells.cbegin(), cells.cend(), lettered);
    const auto dated = [&table](int column) { return table.dates.contains(column); };
    if (words < 2 || table.header + 1 >= rows.size() || std::any_of(above.dates.cbegin(), above.dates.cend(), dated))
        return words > 1 && table.header + 1 < rows.size();
    table.dates.clear();
    for (const int column : above.dates)
        if (lettered(cells.value(column)))
            table.dates.append(column);
    if (table.dates.isEmpty())
        return false;
    // The unit of the amounts may stand in between.
    auto first = table.header + 1;
    const auto undated = [&](int column) { return rows.at(first).cells.value(column).isEmpty(); };
    while (first + 1 < rows.size() && std::all_of(table.dates.cbegin(), table.dates.cend(), undated))
        ++first;
    const auto& below = rows.at(first).cells;
    if (!table.holdsDate(below))
        return false;
    if (table.titles > 1)
        return true;
    // The first days may have no amount, or a stroke for it.
    const auto holdsAmounts = [&](qsizetype column) {
        for (auto row = first; row < rows.size(); ++row) {
            const auto& record = rows.at(row).cells;
            const auto noted = [&](int date) {
                return lettered(record.value(date)) && !figureCell(record.value(date));
            };
            if (row > first && std::any_of(table.dates.cbegin(), table.dates.cend(), noted))
                break;
            if (figureCell(record.value(column)))
                return true;
        }
        return false;
    };
    const auto& titles = rows.at(above.header).cells;
    for (qsizetype i = 0; i < cells.size(); ++i)
        if (otherAmounts(cells.at(i), titles.value(i)) && holdsAmounts(i))
            return true;
    if (words < 3)
        return false;
    bool apart = rows.at(table.header).number - rows.at(table.header - 1).number > 1;
    for (qsizetype i = 0; i < qMax(cells.size(), below.size()); ++i) {
        if (cells.value(i).isEmpty() && !below.value(i).isEmpty())
            return false;
        bool before = false;
        for (auto row = table.header - 1; !before && row > above.header && row > table.header - 4; --row)
            before = figureCell(rows.at(row).cells.value(i));
        apart |= (figureCell(below.value(i)) && !before) || (titles.value(i).isEmpty() && !cells.value(i).isEmpty());
    }
    return apart;
}
// Tables may stand one below the other, such as the totals of each day above the
// trades. The next one begins at a row that names a date and more in other columns
// than before, above records with a date in its own column. A title that is noted
// beside the date of a record begins nothing. No record is ever read under the
// columns of another table.
QList<Table> tablesOf(const QList<Row>& rows) {
    QList<Table> tables;
    const auto heads = [](const RowKind& kind) { return kind.titles > 1 && !kind.dates.isEmpty() && !kind.record; };
    const auto leads = [&](const Table& table) {
        for (auto next = table.header + 1; next < qMin(rows.size(), table.header + 1 + HeaderSearch); ++next) {
            const auto& below = rows.at(next).cells;
            if (table.holdsDate(below))
                return true;
            if (heads(rowKind(below)))
                break;
        }
        return false;
    };
    const auto search = [&](qsizetype from) {
        for (auto i = from; i < rows.size(); ++i) {
            const auto& cells = rows.at(i).cells;
            const auto dates = tables.isEmpty() ? QList<int>{} : tables.last().dates;
            if (std::any_of(dates.cbegin(), dates.cend(), [&](int column) { return figureCell(cells.value(column)); }))
                continue;
            const auto kind = rowKind(cells);
            Table table{i, rows.size(), kind.titles, kind.dates};
            const bool begins =
                (heads(kind) && leads(table)) ||
                (!tables.isEmpty() && !kind.figures && otherTitles(rows, tables.last(), table) && leads(table));
            if (begins && (tables.isEmpty() || !sameTitles(rows.at(tables.last().header).cells, cells)))
                tables.append(table);
        }
    };
    search(0);
    if (tables.isEmpty() || tables.first().header >= HeaderSearch) {
        const auto header = headerRow(rows);
        const auto kind = rowKind(rows.at(header).cells);
        tables = {{header, rows.size(), kind.titles, kind.dates}};
        // Where its records have their dates, whatever that column is called.
        if (kind.dates.isEmpty() && header + 1 < rows.size()) {
            const auto& below = rows.at(header + 1).cells;
            for (int column = 0; column < below.size(); ++column)
                if (dateCell(below.at(column)))
                    tables.first().dates.append(column);
        }
        search(header + 1);
        tables.first().dates = kind.dates;
    }
    for (qsizetype i = 1; i < tables.size(); ++i)
        tables[i - 1].end = tables.at(i).header;
    return tables;
}
// Values without a column name keep the letter of their column. A CSV row wider
// than its header has a stray separator, so its values may have moved.
bool makeTable(QList<Row> rows, const QStringList& titles, const QList<Sheet::Merge>& merges, bool spreadsheet,
               Sheet& sheet) {
    auto width = titles.size();
    for (auto& row : rows) {
        while (row.cells.last().isEmpty())
            row.cells.removeLast();
        width = qMax(width, row.cells.size());
    }
    if (rows.size() > MaxRows || rows.size() * width > MaxCells || (!spreadsheet && width > titles.size()))
        return false;
    QList<bool> used(width, false);
    for (const auto& row : std::as_const(rows))
        for (qsizetype i = 0; i < row.cells.size(); ++i)
            if (!row.cells.at(i).isEmpty())
                used[i] = true;
    QList<qsizetype> columns;
    for (qsizetype i = 0; i < width; ++i) {
        // A title cell may contain a line break. A column name is one line.
        auto title = titles.value(i).simplified();
        if (unreadableCell(title))
            title.clear();
        if (title.isEmpty() && !used.at(i))
            continue;
        if (title.size() > MaxTitle)
            title.truncate(title.at(MaxTitle).isLowSurrogate() ? MaxTitle - 1 : MaxTitle);
        sheet.headers.append(title.isEmpty() ? QStringLiteral("%1열").arg(columnName(int(i))) : title);
        columns.append(i);
    }
    for (const auto& merge : merges) {
        const auto place = [&rows](int number) {
            return int(std::lower_bound(rows.cbegin(), rows.cend(), number,
                                        [](const Row& row, int number) { return row.number < number; }) -
                       rows.cbegin());
        };
        const auto left = columns.indexOf(merge.column);
        const auto right = std::upper_bound(columns.cbegin(), columns.cend(), merge.lastColumn) - columns.cbegin() - 1;
        const Sheet::Merge merged{int(left), int(right), place(merge.first), place(merge.last + 1) - 1};
        // Without text there, or above the table, a merged cell says nothing.
        if (left >= 0 && merged.first < rows.size() && rows.at(merged.first).number == merge.first &&
            (right > left || merged.last > merged.first))
            sheet.merges.append(merged);
    }
    sheet.rows.reserve(rows.size());
    for (auto& row : rows) {
        sheet.calculated |= row.calculated;
        for (auto it = row.exact.cbegin(); it != row.exact.cend(); ++it)
            sheet.exact.insert({int(sheet.rows.size()), int(columns.indexOf(it.key()))}, it.value());
        QStringList cells;
        if (columns.size() == width) {
            cells = std::move(row.cells);
            cells.resize(width);
        } else
            for (const auto i : std::as_const(columns))
                cells.append(row.cells.value(i));
        sheet.rows.append(std::move(cells));
    }
    // Text that a file keeps under a merged cell is not shown and does not count.
    qsizetype covered = 0;
    for (const auto& merge : std::as_const(sheet.merges)) {
        covered += qsizetype(merge.last - merge.first + 1) * (merge.lastColumn - merge.column + 1);
        if (covered > MaxCells)
            return false; // In a sound file merged cells never overlap.
        for (int row = merge.first; row <= merge.last; ++row)
            for (int column = merge.column; column <= merge.lastColumn; ++column)
                if (row != merge.first || column != merge.column)
                    sheet.rows[row][column].clear();
    }
    return validSheet(sheet);
}
// Every table of a sheet, the one with the most known columns and records first.
bool makeTables(Grid grid, bool spreadsheet, const Sheet& base, QList<Sheet>& sheets) {
    const auto tables = tablesOf(grid.rows);
    if (tables.size() > MaxTables)
        return false;
    QList<Sheet> made;
    qsizetype fullest = 0, most = 0;
    for (const auto& table : tables) {
        const auto header = grid.rows.at(table.header);
        const auto first = grid.rows.begin() + table.header + 1, end = grid.rows.begin() + table.end;
        const auto dated = std::count_if(first, end, [&table](const Row& row) { return table.holdsDate(row.cells); });
        auto sheet = base;
        sheet.name = QStringLiteral("%1 · %2행부터").arg(base.name).arg(header.number);
        sheet.leadingRows = made.isEmpty() ? int(table.header) : 0;
        if (!makeTable(QList<Row>(std::move_iterator(first), std::move_iterator(end)), header.cells, grid.merges,
                       spreadsheet, sheet)) {
            if (&table == &tables.last() || !table.dates.isEmpty())
                return false;
            continue; // Lines of text above the first table with dates.
        }
        if (const auto weight = dated * table.titles; weight > most) {
            most = weight;
            fullest = made.size();
        }
        made.append(std::move(sheet));
    }
    made.move(fullest, 0);
    for (int i = 0; i < made.size(); ++i) {
        made[i].table = i;
        made[i].tables = int(made.size());
    }
    if (made.size() == 1)
        made.first().name = base.name;
    sheets.append(made);
    return true;
}

// RFC 4180-style quoted fields, including embedded newlines and doubled quotes.
// Reject malformed quoting instead of shifting the following columns. Stops once
// there are as many filled rows as asked for.
bool readRows(const QString& input, QChar separator, qsizetype most, QList<Row>& rows) {
    QStringList row;
    QString cell;
    int number = 0;
    bool quoted = false, closed = false;
    for (qsizetype i = 0; i <= input.size() && rows.size() < most; ++i) {
        const auto c = i == input.size() ? QChar('\n') : input.at(i);
        if (quoted) {
            if (c == '"') {
                if (i + 1 < input.size() && input.at(i + 1) == '"') {
                    cell += c;
                    ++i;
                } else {
                    quoted = false;
                    closed = true;
                }
            } else if (c == '\r') {
                cell += '\n';
                if (i + 1 < input.size() && input.at(i + 1) == '\n')
                    ++i;
            } else
                cell += c;
        } else if (c == separator || c == '\n' || c == '\r') {
            if (row.size() >= MaxColumns)
                return false;
            row.append(cell);
            cell.clear();
            closed = false;
            if (c != separator) {
                keep(rows, {std::exchange(row, {}), ++number});
                if (c == '\r' && i + 1 < input.size() && input.at(i + 1) == '\n')
                    ++i;
            }
        } else if (closed)
            return false;
        else if (c == '"') {
            if (!cell.isEmpty())
                return false;
            quoted = true;
        } else
            cell += c;
        if (cell.size() > MaxCell)
            return false;
    }
    return !quoted && !rows.isEmpty();
}
// Titles and amounts may hold commas, and notes may hold tabs. The delimiter is the
// one that gives the best table: the most records with a date below its title, then
// the most known columns, then the most cells in rows as wide as the header.
QChar delimiter(const QString& input) {
    using Merit = std::tuple<qsizetype, int, qsizetype>;
    const auto best = [&input](QChar separator, QChar other) {
        Merit best;
        QList<Row> rows;
        if (!readRows(input, separator, DelimiterSearch, rows))
            return best;
        for (const auto& table : tablesOf(rows)) {
            const auto width = rows.at(table.header).cells.size();
            if (width < 2)
                continue;
            qsizetype dated = 0, cells = 0;
            for (auto i = table.header; i < table.end; ++i) {
                const auto& row = rows.at(i).cells;
                dated += i > table.header && row.size() <= width && table.holdsDate(row, other);
                cells += row.size() == width ? width : 0;
            }
            best = qMax(best, Merit{dated, table.titles, cells});
        }
        return best;
    };
    return best('\t', ',') > best(',', '\t') ? QChar('\t') : QChar(',');
}
bool parseCsv(const QString& input, QList<Sheet>& sheets) {
    Grid grid;
    Sheet sheet;
    sheet.name = QStringLiteral("CSV");
    // One line more than allowed tells that the file goes on.
    return !input.contains(QChar::Null) && readRows(input, delimiter(input), MaxLines + 1, grid.rows) &&
           grid.rows.size() <= MaxLines && makeTables(std::move(grid), false, sheet, sheets);
}

using Entries = QMap<QString, QByteArray>;
quint16 u16(const QByteArray& bytes, qsizetype pos) {
    return qFromLittleEndian<quint16>(bytes.constData() + pos);
}
quint32 u32(const QByteArray& bytes, qsizetype pos) {
    return qFromLittleEndian<quint32>(bytes.constData() + pos);
}
quint32 crc(const QByteArray& bytes) {
    return quint32(crc32(0, reinterpret_cast<const Bytef*>(bytes.constData()), uInt(bytes.size())));
}
bool span(qsizetype pos, qsizetype count, qsizetype end) {
    return pos >= 0 && pos <= end && count >= 0 && count <= end - pos;
}
bool safePart(const QString& name) {
    if (name.isEmpty() || name.size() > 512 || name.startsWith('/') || name.contains('\\') || name.contains(':') ||
        name.contains(QChar::Null) || name.contains('%'))
        return false;
    const auto parts = name.split('/');
    return !parts.contains("..") && !parts.contains(".") && !name.contains("//");
}

// No extraction, subprocesses, embedded objects or network access. Validate
// central and local headers, budgets and CRC before using any workbook part.
bool readZip(const QByteArray& bytes, Entries& entries, bool& active) {
    const auto end = bytes.lastIndexOf(QByteArray("PK\x05\x06", 4));
    if (!span(end, 22, bytes.size()) || end + 22 + u16(bytes, end + 20) != bytes.size() || u16(bytes, end + 4) ||
        u16(bytes, end + 6) || u16(bytes, end + 8) != u16(bytes, end + 10))
        return false;
    const auto count = u16(bytes, end + 10);
    const qsizetype central = u32(bytes, end + 16);
    if (!count || count > 512 || central + u32(bytes, end + 12) != end)
        return false;
    qsizetype pos = central, total = 0;
    QSet<QString> names;
    QList<QPair<qsizetype, qsizetype>> ranges;
    for (int i = 0; i < count; ++i) {
        if (!span(pos, 46, end) || u32(bytes, pos) != 0x02014b50)
            return false;
        const auto flags = u16(bytes, pos + 8), method = u16(bytes, pos + 10);
        const qsizetype packed = u32(bytes, pos + 20), size = u32(bytes, pos + 24), local = u32(bytes, pos + 42);
        const auto nameLen = u16(bytes, pos + 28), extra = u16(bytes, pos + 30), comment = u16(bytes, pos + 32);
        const auto mode = (u32(bytes, pos + 38) >> 16) & 0170000;
        if (!span(pos + 46, nameLen + extra + comment, end) || nameLen > 512 || (flags & ~0x080e) ||
            (method != 0 && method != 8) || u16(bytes, pos + 34) || size > MaxExpanded - total ||
            (mode && mode != 0100000 && mode != 0040000))
            return false;
        const auto rawName = bytes.mid(pos + 46, nameLen);
        const auto name = QString::fromUtf8(rawName);
        const auto lower = name.toLower();
        // Excel stores the page setup of a printed sheet as a binary part.
        const bool forbidden = (lower.endsWith(".bin") && !lower.startsWith("xl/printersettings/")) ||
                               lower.contains("vbaproject") || lower.contains("externallinks/") ||
                               lower.contains("embeddings/") || lower.contains("activex/");
        active |= forbidden;
        if (forbidden || name.toUtf8() != rawName || !safePart(name) || names.contains(lower))
            return false;
        names.insert(lower);
        if (!span(local, 30, central) || u32(bytes, local) != 0x04034b50 || u16(bytes, local + 6) != flags ||
            u16(bytes, local + 8) != method || u16(bytes, local + 26) != nameLen)
            return false;
        const auto start = local + 30 + nameLen + u16(bytes, local + 28);
        if (!span(start, packed, central) || bytes.mid(local + 30, nameLen) != rawName)
            return false;
        if (!(flags & 8) && (u32(bytes, local + 14) != u32(bytes, pos + 16) || u32(bytes, local + 18) != packed ||
                             u32(bytes, local + 22) != size))
            return false;
        for (const auto& other : ranges)
            if (local < other.second && other.first < start + packed)
                return false;
        ranges.append({local, start + packed});
        total += size;
        QByteArray expanded;
        if (method == 0) {
            if (packed != size)
                return false;
            expanded = bytes.mid(start, size);
        } else {
            expanded.resize(size + 1);
            z_stream stream{};
            stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.constData() + start));
            stream.avail_in = uInt(packed);
            stream.next_out = reinterpret_cast<Bytef*>(expanded.data());
            stream.avail_out = uInt(expanded.size());
            if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
                return false;
            const auto result = inflate(&stream, Z_FINISH);
            const bool ok =
                result == Z_STREAM_END && stream.total_in == uLong(packed) && stream.total_out == uLong(size);
            inflateEnd(&stream);
            if (!ok)
                return false;
            expanded.resize(size);
        }
        if (crc(expanded) != u32(bytes, pos + 16))
            return false;
        if (!name.endsWith('/'))
            entries.insert(name, std::move(expanded));
        pos += 46 + nameLen + extra + comment;
    }
    return pos == end;
}
void put16(QByteArray& bytes, quint16 n) {
    char code[2];
    qToLittleEndian(n, code);
    bytes.append(code, 2);
}
void put32(QByteArray& bytes, quint32 n) {
    char code[4];
    qToLittleEndian(n, code);
    bytes.append(code, 4);
}
QByteArray zip(const Entries& entries) {
    QByteArray files, central;
    for (auto i = entries.cbegin(); i != entries.cend(); ++i) {
        const auto path = i.key().toUtf8();
        const auto& data = i.value();
        if (data.size() > MaxExchangeBytes - files.size())
            return {};
        const auto offset = quint32(files.size());
        const auto checksum = crc(data);
        for (auto* block : {&files, &central}) {
            const bool index = block == &central;
            put32(*block, index ? 0x02014b50u : 0x04034b50u);
            if (index)
                put16(*block, 20);
            put16(*block, 20);
            put16(*block, 0x800);
            put16(*block, 0);
            put16(*block, 0);
            put16(*block, 33);
            put32(*block, checksum);
            put32(*block, quint32(data.size()));
            put32(*block, quint32(data.size()));
            put16(*block, quint16(path.size()));
            put16(*block, 0);
            if (index) {
                put16(*block, 0);
                put16(*block, 0);
                put16(*block, 0);
                put32(*block, 0);
                put32(*block, offset);
            }
            block->append(path);
        }
        files.append(data);
    }
    const auto offset = quint32(files.size());
    files.append(central);
    put32(files, 0x06054b50u);
    put16(files, 0);
    put16(files, 0);
    put16(files, quint16(entries.size()));
    put16(files, quint16(entries.size()));
    put32(files, quint32(central.size()));
    put32(files, offset);
    put16(files, 0);
    return files.size() <= MaxExchangeBytes ? files : QByteArray{};
}

bool safeXml(const QByteArray& bytes) {
    return xmlAttributeBudgetAllows(bytes) && !bytes.contains("<!DOCTYPE") && !bytes.contains("<!ENTITY");
}
template <typename Fn>
bool parseXml(const QByteArray& bytes, Fn visit) {
    if (!safeXml(bytes))
        return false;
    QXmlStreamReader xml(bytes);
    xml.setEntityExpansionLimit(1024);
    int depth = 0;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isDTD() || xml.isEntityReference() || xml.isProcessingInstruction())
            return false;
        if (xml.isStartElement() && ++depth > 64)
            return false;
        if (xml.isEndElement())
            --depth;
        if (!visit(xml))
            return false;
    }
    return !xml.hasError() && depth == 0;
}
QString attr(const QXmlStreamReader& reader, const char* name) {
    return reader.attributes().value(QLatin1String(name)).toString();
}
// Returns false for a damaged part or an exceeded workbook budget. A formula is
// never evaluated. Its cell holds the result it had when the file was saved,
// unless the program that wrote the file marked all results as `outdated`.
bool readSheet(const QByteArray& bytes, const QStringList& strings, bool outdated, Grid& grid, qsizetype& cells,
               qsizetype& characters) {
    bool inRow = false, inCell = false, value = false, stored = false, formula = false, calculated = false,
         reading = false;
    QString type, text;
    QStringList row;
    QMap<int, QString> exact;
    int col = 0, next = 0, number = 0;
    const bool ok = parseXml(bytes, [&](const QXmlStreamReader& xml) {
        const auto tag = xml.name();
        if (xml.isStartElement()) {
            if (tag == u"row") {
                if (inRow)
                    return false;
                inRow = true;
                row.clear();
                exact.clear();
                next = 0;
                number = qMax(number + 1, attr(xml, "r").toInt());
                if (number > SheetRows)
                    return false;
                calculated = false;
            } else if (tag == u"mergeCell") {
                const auto ends = attr(xml, "ref").split(':');
                const auto line = [](const QString& ref) {
                    const auto digits = std::find_if(ref.cbegin(), ref.cend(), [](QChar c) { return c.isDigit(); });
                    return ref.mid(digits - ref.cbegin()).toInt();
                };
                const Sheet::Merge merge{column(ends.first()), column(ends.last()), line(ends.first()),
                                         line(ends.last())};
                if (merge.column >= 0 && merge.column < MaxColumns && merge.lastColumn >= merge.column &&
                    merge.first > 0 && merge.last >= merge.first && merge.last <= SheetRows)
                    grid.merges.append(merge);
                grid.fits = grid.fits && grid.merges.size() <= MaxRows;
            } else if (tag == u"c") {
                if (!inRow || inCell || ++cells > MaxCells)
                    return false;
                inCell = true;
                formula = stored = false;
                text.clear();
                const auto ref = attr(xml, "r");
                col = ref.isEmpty() ? next : column(ref);
                if (col < next)
                    return false;
                next = col + 1;
                while (row.size() < qMin(col, MaxColumns)) {
                    if (++cells > MaxCells)
                        return false;
                    row.append(QString{});
                }
                type = attr(xml, "t");
            } else if (inCell && tag == u"f")
                formula = true;
            else if (inCell && tag == u"rPh")
                reading = true; // Phonetic guide of an East Asian input method, not cell text.
            else if (inCell && !reading && (tag == u"v" || (type == "inlineStr" && tag == u"t")))
                value = stored = true;
        } else if (xml.isCharacters() && value) {
            if (text.size() + xml.text().size() > MaxCell)
                return false;
            text += xml.text();
        } else if (xml.isEndElement()) {
            if (tag == u"t" || tag == u"v")
                value = false;
            else if (tag == u"rPh")
                reading = false;
            else if (tag == u"c") {
                if (!inCell)
                    return false;
                inCell = false;
                // A text formula may result in nothing, but it says so. A result that is absent was never calculated.
                if (type == "e") {
                    if (!unreadableCell(text))
                        text = NoResult;
                } else if (formula && (outdated || !stored || (text.isEmpty() && type != "str")))
                    text = NoResult;
                else if (type.isEmpty() || type == "n") {
                    const auto written = std::exchange(text, withoutNoise(text, formula));
                    if (!formula && col < MaxColumns && roundedUp(written, text))
                        exact.insert(col, written);
                } else if (type == "b" && !text.isEmpty()) // Shown as a word, never as an amount of 1.
                    text = text == "1" || text == "true" ? QStringLiteral("TRUE") : QStringLiteral("FALSE");
                else if (type == "s" && !text.isEmpty()) {
                    bool valid = false;
                    const int index = text.toInt(&valid);
                    if (!valid || index < 0 || index >= strings.size())
                        return false;
                    text = strings[index];
                }
                calculated |= formula;
                // Shared strings can be referenced many times in a tiny ZIP.
                // Bound the logical content across all worksheets as well.
                characters += text.size();
                if (characters > MaxExpanded)
                    return false;
                if (col < MaxColumns)
                    row.append(text);
                else if (!text.isEmpty())
                    grid.fits = false;
            } else if (tag == u"row") {
                if (!inRow || inCell)
                    return false;
                if (grid.fits)
                    keep(grid.rows, {std::exchange(row, {}), number, calculated, std::exchange(exact, {})});
                grid.fits = grid.fits && grid.rows.size() <= MaxLines;
                inRow = false;
            }
        }
        return true;
    });
    return ok && !inRow && !inCell;
}

// `active` tells whether the file was refused for a macro or an outside link.
bool parseXlsx(const QByteArray& bytes, Workbook& book, bool& active) {
    Entries files;
    if (!readZip(bytes, files, active))
        return false;
    const auto types = files.value("[Content_Types].xml");
    if (types.isEmpty() || !parseXml(types, [&active](const QXmlStreamReader& r) {
            if (!r.isStartElement())
                return true;
            const auto type = attr(r, "ContentType").toLower();
            active |= type.contains("macroenabled") || type.contains("vba") || type.contains("activex");
            return !active;
        }))
        return false;
    QMap<QString, QString> targets;
    QSet<QString> charts;
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        if (!it.key().endsWith(".rels", Qt::CaseInsensitive))
            continue;
        if (!parseXml(it.value(), [&](const QXmlStreamReader& r) {
                if (!r.isStartElement() || r.name() != u"Relationship")
                    return true;
                const auto mode = attr(r, "TargetMode");
                const auto path = attr(r, "Target");
                active |= (!mode.isEmpty() && mode != "Internal") || path.startsWith("//") || path.contains(':') ||
                          path.contains('\\') || path.contains(QChar::Null);
                if (active)
                    return false;
                if (it.key() == "xl/_rels/workbook.xml.rels" && attr(r, "Type").endsWith("/chartsheet"))
                    charts.insert(attr(r, "Id"));
                if (it.key() == "xl/_rels/workbook.xml.rels" && attr(r, "Type").endsWith("/worksheet")) {
                    const auto id = attr(r, "Id");
                    auto name = path.startsWith('/') ? path.mid(1) : "xl/" + path;
                    if (!safePart(name) || !name.startsWith("xl/worksheets/") || !name.endsWith(".xml") ||
                        id.isEmpty() || targets.contains(id) || !files.contains(name))
                        return false;
                    targets.insert(id, name);
                }
                return true;
            }))
            return false;
    }
    if (targets.isEmpty() || targets.size() > MaxSheets)
        return false;
    const auto isTrue = [](const QString& flag) { return flag == "1" || flag == "true"; };
    const auto isFalse = [](const QString& flag) { return flag == "0" || flag == "false"; };
    bool date1904 = false, outdated = false;
    QList<QPair<QString, QString>> sheets;
    QSet<QString> usedNames, usedPaths;
    if (!parseXml(files.value("xl/workbook.xml"), [&](const QXmlStreamReader& r) {
            if (!r.isStartElement())
                return true;
            if (r.name() == u"workbookPr")
                date1904 = isTrue(attr(r, "date1904"));
            // The file says that its results are to be renewed, that they were not
            // finished, or that nothing recalculates them, not even saving.
            if (r.name() == u"calcPr")
                outdated = isTrue(attr(r, "fullCalcOnLoad")) || isFalse(attr(r, "calcCompleted")) ||
                           (attr(r, "calcMode") == "manual" && isFalse(attr(r, "calcOnSave")));
            if (r.name() != u"sheet")
                return true;
            const auto name = attr(r, "name");
            const auto id = r.attributes().value(OfficeNs, "id").toString();
            if (charts.contains(id))
                return true; // A sheet that holds one chart and no cells.
            if (name.isEmpty() || name.size() > 128 || usedNames.contains(name) || !targets.contains(id) ||
                usedPaths.contains(targets[id]))
                return false;
            usedNames.insert(name);
            usedPaths.insert(targets[id]);
            sheets.append({name, targets[id]});
            return true;
        }))
        return false;

    QStringList strings;
    if (files.contains("xl/sharedStrings.xml")) {
        bool inItem = false, collect = false, reading = false;
        QString text;
        if (!parseXml(files["xl/sharedStrings.xml"], [&](const QXmlStreamReader& xml) {
                if (xml.isStartElement() && xml.name() == u"si") {
                    inItem = true;
                    text.clear();
                }
                if (xml.name() == u"rPh")
                    reading = xml.isStartElement();
                if (xml.isStartElement() && xml.name() == u"t")
                    collect = inItem && !reading;
                if (xml.isCharacters() && collect) {
                    if (text.size() + xml.text().size() > MaxCell)
                        return false;
                    text += xml.text();
                }
                if (xml.isEndElement() && xml.name() == u"t")
                    collect = false;
                if (xml.isEndElement() && xml.name() == u"si") {
                    if (strings.size() >= MaxCells)
                        return false;
                    strings.append(text);
                    inItem = false;
                }
                return true;
            }))
            return false;
    }
    qsizetype cells = 0, characters = 0;
    QStringList skipped;
    for (const auto& [name, path] : sheets) {
        Grid grid;
        if (!readSheet(files[path], strings, outdated, grid, cells, characters))
            return false;
        if (grid.fits && grid.rows.isEmpty())
            continue;
        Sheet sheet;
        sheet.name = name;
        sheet.date1904 = date1904;
        // A dashboard or a page of notes does not hide the sheets beside it.
        if (!grid.fits || !makeTables(std::move(grid), true, sheet, book.sheets))
            skipped.append(name);
    }
    if (!skipped.isEmpty())
        book.warning = QStringLiteral("표로 읽을 수 없는 시트는 제외했어요 · %1").arg(skipped.join(", "));
    return !book.sheets.isEmpty();
}
QString safeCsv(QString value) {
    static const QRegularExpression numeric(QStringLiteral("\\A-?[0-9]+(?:\\.[0-9]+)?\\z"));
    bool quote = false;
    for (const auto c : std::as_const(value)) {
        // Spreadsheets can strip whitespace, a BOM or zero-width formatting
        // before deciding whether an imported string is a formula.
        if (c == '\t' || c == '\r' || c == '\n') {
            quote = true;
            break;
        }
        if (c.isSpace() || c.category() == QChar::Other_Format || c.category() == QChar::Other_Control)
            continue;
        if (QStringLiteral("=+-@＝＋－＠").contains(c) && !numeric.match(value).hasMatch())
            quote = true;
        break;
    }
    if (quote)
        value.prepend('\'');
    return value.replace('"', "\"\"");
}
template <typename Fn>
QByteArray writeXml(Fn fill) {
    QByteArray result;
    QXmlStreamWriter xml(&result);
    xml.writeStartDocument();
    fill(xml);
    xml.writeEndDocument();
    return xml.hasError() ? QByteArray{} : result;
}
void relationship(QXmlStreamWriter& xml, const QString& id, const QString& type, const QString& target) {
    xml.writeEmptyElement("Relationship");
    xml.writeAttribute("Id", id);
    xml.writeAttribute("Type", OfficeNs + "/" + type);
    xml.writeAttribute("Target", target);
}
} // namespace

bool uncalculatedCell(const QString& text) {
    return text == NoResult;
}
bool unreadableCell(const QString& text) {
    static const QStringList errors{"#DIV/0!",   "#N/A",    "#NAME?",     "#NULL!",   "#NUM!",        "#REF!",
                                    "#VALUE!",   "#SPILL!", "#CALC!",     "#FIELD!",  "#CONNECT!",    "#BLOCKED!",
                                    "#UNKNOWN!", "#BUSY!",  "#EXTERNAL!", "#PYTHON!", "#GETTING_DATA"};
    return uncalculatedCell(text) || (text.startsWith('#') && errors.contains(text));
}
QString cellText(const Sheet& sheet, int row, int column) {
    const auto text = sheet.rows.value(row).value(column);
    if (text.isEmpty())
        for (const auto& merge : sheet.merges)
            if (merge.column == column && merge.first < row && row <= merge.last)
                return sheet.rows.at(merge.first).value(column);
    return text;
}
bool readWorkbook(const QByteArray& bytes, bool xlsx, Workbook* out, QString* error) {
    if (error)
        error->clear();
    if (!out)
        return false;
    *out = {};
    if (bytes.isEmpty() || bytes.size() > MaxExchangeBytes)
        return fail(error, QStringLiteral("비어 있지 않은 32MB 이하의 파일을 선택해 주세요."));
    Workbook book;
    if (xlsx) {
        bool active = false;
        if (!parseXlsx(bytes, book, active))
            return fail(error, active ? QStringLiteral("매크로나 웹 링크 등 외부 연결이 있는 파일은 열지 않아요. 새 "
                                                       "통합문서에 값만 붙여 넣은 사본을 골라 주세요.")
                                      : QStringLiteral("XLSX를 읽지 못했어요. 암호를 풀고, 시트마다 데이터 50,000행과 "
                                                       "128열 이하인지 확인해 주세요."));
    } else {
        QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
        const QString text = decoder.decode(bytes);
        if (decoder.hasError())
            return fail(error, QStringLiteral("UTF-8로 저장한 CSV만 읽을 수 있어요. 엑셀에서 ‘CSV UTF-8’로 "
                                              "저장하거나 XLSX 파일을 그대로 골라 주세요."));
        if (!parseCsv(text, book.sheets))
            return fail(error, QStringLiteral("열 이름이 있는 CSV를 선택해 주세요. 행마다 따옴표와 열 수가 맞아야 "
                                              "해요. 데이터는 50,000행까지 읽어요."));
    }
    *out = std::move(book);
    return true;
}
bool openWorkbook(const QString& path, Workbook* out, QString* error) {
    const QFileInfo info(path);
    const auto suffix = info.suffix().toLower();
    QFile file(path);
    if (!info.isFile() || (suffix != "xlsx" && suffix != "csv") || !file.open(QIODevice::ReadOnly) ||
        file.size() > MaxExchangeBytes)
        return fail(error, QStringLiteral("이 PC에서 열 수 있는 32MB 이하의 CSV 또는 XLSX 파일을 골라 주세요."));
    const auto data = file.read(MaxExchangeBytes + 1);
    if (file.error() != QFileDevice::NoError || data.size() != file.size())
        return fail(error, QStringLiteral("파일을 끝까지 읽지 못했어요. 복사한 파일로 다시 시도해 주세요."));
    return readWorkbook(data, suffix == "xlsx", out, error);
}
QByteArray csvBytes(const Sheet& sheet) {
    if (!validSheet(sheet))
        return {};
    QByteArray output("\xef\xbb\xbf", 3);
    const auto append = [&](const QStringList& values) {
        for (int i = 0; i < sheet.headers.size(); ++i) {
            if (i)
                output += ',';
            output += '"';
            output += safeCsv(values.value(i)).toUtf8();
            output += '"';
        }
        output += "\r\n";
        return output.size() <= MaxExchangeBytes;
    };
    if (!append(sheet.headers))
        return {};
    for (const auto& row : sheet.rows)
        if (!append(row))
            return {};
    return output;
}
QByteArray xlsxBytes(const QList<Sheet>& sheets) {
    if (sheets.isEmpty() || sheets.size() > MaxSheets)
        return {};
    Entries entries;
    QSet<QString> names;
    for (const auto& sheet : sheets) {
        if (!validSheet(sheet) || sheet.name.isEmpty() || sheet.name.size() > 31 ||
            names.contains(sheet.name.toLower()) ||
            sheet.name.contains(QRegularExpression(QStringLiteral(R"([\\/:?*\[\]])"))))
            return {};
        names.insert(sheet.name.toLower());
    }
    entries["[Content_Types].xml"] = writeXml([&](QXmlStreamWriter& xml) {
        xml.writeStartElement("Types");
        xml.writeDefaultNamespace("http://schemas.openxmlformats.org/package/2006/content-types");
        xml.writeEmptyElement("Default");
        xml.writeAttribute("Extension", "rels");
        xml.writeAttribute("ContentType", "application/vnd.openxmlformats-package.relationships+xml");
        xml.writeEmptyElement("Default");
        xml.writeAttribute("Extension", "xml");
        xml.writeAttribute("ContentType", "application/xml");
        xml.writeEmptyElement("Override");
        xml.writeAttribute("PartName", "/xl/workbook.xml");
        xml.writeAttribute("ContentType", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml");
        for (int i = 1; i <= sheets.size(); ++i) {
            xml.writeEmptyElement("Override");
            xml.writeAttribute("PartName", QString("/xl/worksheets/sheet%1.xml").arg(i));
            xml.writeAttribute("ContentType",
                               "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml");
        }
    });
    entries["_rels/.rels"] = writeXml([](QXmlStreamWriter& xml) {
        xml.writeStartElement("Relationships");
        xml.writeDefaultNamespace(PackageNs);
        relationship(xml, "rId1", "officeDocument", "xl/workbook.xml");
    });
    entries["xl/_rels/workbook.xml.rels"] = writeXml([&](QXmlStreamWriter& xml) {
        xml.writeStartElement("Relationships");
        xml.writeDefaultNamespace(PackageNs);
        for (int i = 1; i <= sheets.size(); ++i)
            relationship(xml, QString("rId%1").arg(i), "worksheet", QString("worksheets/sheet%1.xml").arg(i));
    });
    entries["xl/workbook.xml"] = writeXml([&](QXmlStreamWriter& xml) {
        xml.writeStartElement("workbook");
        xml.writeDefaultNamespace(MainNs);
        xml.writeNamespace(OfficeNs, "r");
        xml.writeStartElement("sheets");
        for (int i = 1; i <= sheets.size(); ++i) {
            xml.writeEmptyElement("sheet");
            xml.writeAttribute("name", sheets[i - 1].name);
            xml.writeAttribute("sheetId", QString::number(i));
            xml.writeAttribute(OfficeNs, "id", QString("rId%1").arg(i));
        }
    });
    qsizetype total = 0;
    for (int i = 0; i < sheets.size(); ++i) {
        const auto& sheet = sheets[i];
        auto bytes = writeXml([&](QXmlStreamWriter& xml) {
            xml.writeStartElement("worksheet");
            xml.writeDefaultNamespace(MainNs);
            xml.writeStartElement("sheetData");
            for (int row = 0; row <= sheet.rows.size(); ++row) {
                const auto& fields = row ? sheet.rows[row - 1] : sheet.headers;
                xml.writeStartElement("row");
                xml.writeAttribute("r", QString::number(row + 1));
                for (int col = 0; col < fields.size(); ++col) {
                    // Explicit strings preserve decimal precision and leading zeroes.
                    // Even a leading '=' can never create an Excel formula element.
                    xml.writeStartElement("c");
                    xml.writeAttribute("r", columnName(col) + QString::number(row + 1));
                    xml.writeAttribute("t", "inlineStr");
                    xml.writeStartElement("is");
                    xml.writeStartElement("t");
                    xml.writeAttribute("xml:space", "preserve");
                    xml.writeCharacters(fields[col]);
                    xml.writeEndElement();
                    xml.writeEndElement();
                    xml.writeEndElement();
                }
                xml.writeEndElement();
            }
        });
        if (bytes.isEmpty() || (total += bytes.size()) > MaxExchangeBytes)
            return {};
        entries[QString("xl/worksheets/sheet%1.xml").arg(i + 1)] = std::move(bytes);
    }
    return zip(entries);
}
bool saveWorkbook(const QString& path, const Sheet& sheet, QString* error) {
    const auto ext = QFileInfo(path).suffix().toLower();
    if (ext != "csv" && ext != "xlsx")
        return fail(error, QStringLiteral("파일 이름에 .csv 또는 .xlsx를 붙여 주세요."));
    const auto bytes = ext == "csv" ? csvBytes(sheet) : xlsxBytes({sheet});
    QSaveFile file(path);
    if (bytes.isEmpty() || !file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        return fail(error, QStringLiteral("파일 크기와 저장 위치를 확인한 뒤 다시 시도해 주세요."));
    return true;
}
} // namespace keefi::report
