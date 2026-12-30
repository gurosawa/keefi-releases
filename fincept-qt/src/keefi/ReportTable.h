#pragma once

#include "keefi/KeefiTheme.h"
#include "keefi/PlainToolTip.h"

#include <QAbstractTableModel>
#include <QHeaderView>
#include <QSet>
#include <QTableView>

#include <functional>
#include <utility>

namespace keefi::report {

// A wide journal can have millions of cells. Keep a snapshot of its rows
// and format just the cells that Qt requests. Reset drops all captured data.
class ReportTable final : public QTableView {
  public:
    using Text = std::function<QString(int, int)>;
    using RowKey = std::function<QString(int)>;
    explicit ReportTable(QWidget* parent, const char* name) : QTableView(parent), rows_(new Model(this)) {
        setObjectName(name);
        setModel(rows_);
        setSelectionBehavior(SelectRows);
        setSelectionMode(SingleSelection);
        setEditTriggers(NoEditTriggers);
        setWordWrap(false);
        verticalHeader()->hide();
        verticalHeader()->setDefaultSectionSize(37);
        setShowGrid(false);
        setHorizontalScrollMode(ScrollPerPixel);
        setThemeStyle(this, QStringLiteral("QTableView::item { padding: 0 7px; }"));
    }
    void display(QStringList titles, int count, Text text, RowKey key = {}, QSet<int> numeric = {}) {
        rows_->replace(std::move(titles), count, std::move(text), std::move(key), std::move(numeric));
    }
    void clear() { display({}, 0, {}); }

  private:
    class Model final : public QAbstractTableModel {
      public:
        using QAbstractTableModel::QAbstractTableModel;
        void replace(QStringList titles, int count, Text text, RowKey key, QSet<int> numeric) {
            beginResetModel();
            titles_ = std::move(titles);
            count_ = count;
            value_ = std::move(text);
            key_ = std::move(key);
            numeric_ = std::move(numeric);
            endResetModel();
        }
        int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : count_; }
        int columnCount(const QModelIndex& parent = {}) const override {
            return parent.isValid() ? 0 : int(titles_.size());
        }
        QVariant headerData(int section, Qt::Orientation orientation, int role) const override {
            if (role == Qt::DisplayRole && orientation == Qt::Horizontal)
                return titles_.value(section);
            return {};
        }
        QVariant data(const QModelIndex& index, int role) const override {
            if (!index.isValid() || index.row() >= count_ || index.column() >= columnCount() || !value_)
                return {};
            const int row = index.row(), column = index.column();
            if (role == Qt::UserRole && column == 0 && key_)
                return key_(row);
            if (role == Qt::TextAlignmentRole && numeric_.contains(column))
                return int(Qt::AlignRight | Qt::AlignVCenter);
            if (role == Qt::ToolTipRole)
                return plainToolTip(value_(row, column));
            if (role == Qt::DisplayRole || role == Qt::AccessibleTextRole)
                return value_(row, column);
            return {};
        }

      private:
        QStringList titles_;
        int count_ = 0;
        Text value_;
        RowKey key_;
        QSet<int> numeric_;
    };
    Model* rows_;
};
} // namespace keefi::report
