#pragma once

#include <QWidget>

#include <memory>

namespace keefi {
class Vault;
class PortfolioController;
namespace report {
class Store;

class ReportPage final : public QWidget {
    Q_OBJECT
  public:
    explicit ReportPage(Vault&, PortfolioController*, QWidget* parent = nullptr);
    ~ReportPage() override;
    void setSecurityReady(bool ready);
    void enableAutomaticRefresh();
    Store& store();
  signals:
    void vaultRequested();

  protected:
    void showEvent(QShowEvent*) override;
    void resizeEvent(QResizeEvent*) override;

  private:
    struct Private;
    std::unique_ptr<Private> d_;
};
} // namespace report
} // namespace keefi
