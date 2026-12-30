#pragma once
#include "keefi/JournalImport.h"
#include "keefi/ReportStore.h"

#include <QWidget>

#include <functional>

namespace keefi::report {
void editTrade(QWidget* parent, Store&, const Trade& existing, QDate day, bool create,
               const std::function<void(QString, QDate)>& saved);
void editReadSymbols(QWidget* parent, Store&, const QString& scope);
void editDailyReview(QWidget* parent, Store&, QDate date, const QString& scope);
void confirmRelink(QWidget* parent, Store&, const QStringList& missing, const QList<Trade>&);
void openImport(QWidget* parent, Store&, const Workbook&, const QList<AssetRecordId>& ledgerIds,
                const std::function<void(QDate, const QString&)>& imported, const QString& selectedScope = {},
                const QString& scopeLabel = {});
void openExchange(QWidget* parent, Store&, const QList<Trade>& trades, const QList<Day>& days, QDate date);
void chooseLocalFile(QWidget* parent, Store&, const QString& title, const QString& filters, const QString& suggested,
                     const std::function<void(const QString&)>& selected);
QString shareHtml(const Sheet&, const QString& title, bool print = false);
} // namespace keefi::report
