#pragma once
#include "keefi/ReviewAssist.h"

#include <QWidget>

#include <memory>

namespace keefi::report {
class Store;
class ReviewPanel final : public QWidget {
    Q_OBJECT
  public:
    explicit ReviewPanel(Store&, QWidget* parent = nullptr);
    ~ReviewPanel() override;
    void setContext(QDate, const QString& scope, const QStringList& currencies);
    void clear();

  private:
    struct Private;
    std::unique_ptr<Private> d_;
};
} // namespace keefi::report
