#pragma once
#include "keefi/ReportAnalytics.h"

#include <QWidget>

#include <functional>
#include <memory>

namespace keefi::report {
class StatsView final : public QWidget {
    Q_OBJECT
  public:
    explicit StatsView(QWidget* parent = nullptr);
    ~StatsView() override;
    void display(const Journal&, const QList<Trade>&, const QString& scope, QDate);
    void clear();
    const Statistics& summary() const;
  signals:
    void daySelected(QDate);
    void rangeChanged();

  private:
    struct Private;
    std::unique_ptr<Private> d_;
};
} // namespace keefi::report
