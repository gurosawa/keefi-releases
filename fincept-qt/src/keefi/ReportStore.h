#pragma once
#include "keefi/ReportJournal.h"

#include <QObject>

namespace keefi {
class Vault;
namespace report {

// One authenticated current-format sidecar per vault. A transaction starts
// from the latest in-memory revision, and publishes all sections together.
class Store final : public QObject {
    Q_OBJECT
  public:
    explicit Store(Vault&, QObject* parent = nullptr);
    QString path() const;
    bool load(QString* error = nullptr);
    bool isOpen() const;
    quint64 generation() const { return generation_; }
    const Journal& journal() const { return journal_; }
    const QList<Trade>& projectedTrades() const;
    bool commit(Journal next, quint64 expectedGeneration, QString* error = nullptr);
    void clear();
  signals:
    void changed();
    void cleared();

  private:
    bool read(Journal*, QByteArray* digest, QString* error);
    Vault& vault_;
    Journal journal_;
    QByteArray digest_;
    quint64 generation_ = 0;
    bool loaded_ = false, stale_ = false;
    mutable std::optional<QList<Trade>> projected_;
};
} // namespace report
} // namespace keefi
