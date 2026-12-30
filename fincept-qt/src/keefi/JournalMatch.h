#pragma once

#include "keefi/ReportJournal.h"

#include <QHash>
#include <QList>
#include <QSet>
#include <QVarLengthArray>

namespace keefi::report {
// What was traded and where, however a file writes it: BTCUSDT, BTC/USDT, BTC-USDT-SWAP or 비트코인, at Binance,
// 바이낸스 or Binance Futures. What the names leave open is empty and may be anything.
struct Listing {
    QString asset, quote, market, exchange;
    QString name = {};    // Beside a ticker, as in 아비트럼(ARB). In 삼성전자(KB) only this tells the stock.
    QString code = {};    // Of a Korean stock, alone or as in 삼성전자(005930), where the name is the asset.
    QString account = {}; // ISA or IRP, in which the same stock is another position.
    QString lot = {};     // Of the coins that count as one, as in 1000PEPE.
    bool apart = false;   // The words beside the ticker may tell another contract or position, as in NQ(마이크로).
    bool marked = false;  // Outside of a coin exchange the ticker may be a mark of the user, as in 삼성전자(KB).
    bool codeFirst = false; // So may the asset be, as in 005930(KB) or [KB] 005930. Then it is no name.
    bool operator==(const Listing&) const = default;
};
Listing listingOf(const QString& provider, const QString& market, const QString& symbol);
bool sameListing(const Listing& a, const Listing& b);
bool sameVenue(const Listing& a, const Listing& b); // The market and the exchange alone.
// Whether two times may be the same, although one file cut off or rounded what the other one writes.
bool sameTime(qint64 a, qint64 b);
// A journal repeats a handful of names over many thousand rows.
class Listings {
  public:
    Listing of(const QString& provider, const QString& market, const QString& symbol);
    // Every execution is learned before any is asked for. 애플(AAPL) and AAPL are one stock, and only a second name
    // tells that in 삼성전자(KB) and SK하이닉스(KB) it is no ticker that stands beside them. 삼성전자 and 005930 are
    // one as well, if some file writes 삼성전자(005930).
    void learn(const Event& execution);
    // What the executions of one position have in common, also if files write the instrument differently.
    QString instrument(const Event& execution);
    // Pairs of names that may be one instrument, but do not say so clearly enough to join their positions. One of each
    // was learned as number `first` or later.
    QStringList unclear(qsizetype first);
    qsizetype learned() const { return learned_.size(); }

  private:
    struct Place {
        QString key, name;
        bool marked = false; // The ticker may only be a mark.
    };
    struct Names {
        QStringList all;
        bool alone = false, differ = false; // Whether the ticker also stands alone, and beside different names.
    };
    struct Codes {
        QSet<QString> all;
        // Whether one stands behind the name, where nobody writes a mark, or in front, where nobody writes a date.
        bool behind = false, front = false;
    };
    Place placeOf(const Event& execution);
    QString assetOf(const Listing& listing) const;
    QHash<QString, Listing> known_;
    QHash<QString, Names> names_;  // Of each place.
    QHash<QString, Codes> stocks_; // Beside each name of a stock.
    QSet<QString> codes_;          // Those that also stand alone.
    QSet<QString> spelled_;
    QList<Event> learned_; // The first execution of each spelling.
};
// The numbers of executions, orders and trades. Each is unique only within one market of an exchange, and that of a
// trade only within the account that is named beside it.
class RecordedIds {
  public:
    void insert(const QString& id, const Listing& listing, const QString& alias = {});
    bool contains(const QString& id, const Listing& listing, const QString& alias = {}) const;

  private:
    struct Owner {
        Listing listing;
        QString alias;
    };
    QHash<QString, QList<Owner>> owners_;
};

struct RecordedTrade {
    Trade trade;
    Listing listing;
    qint64 first = 0, last = 0; // Of its executions. A trade that was written down as a whole has none.
};
bool matchingFigures(const Trade& a, const Trade& b);
// Whether nothing else in a file can belong to the recorded trade that `t` meets. A trade that was written down as a
// whole has one row, while executions with a gap between them may reach over several.
bool settles(const RecordedTrade& t, const RecordedTrade& recorded);
// Finds a trade of the journal again in a file that names it differently, rounds its times, leaves out the clock or
// covers only some of its executions. Trades that both name another account or number are never the same.
class RecordedTrades {
  public:
    // Another row of the file that is being read is found only by its exact start.
    void insert(const RecordedTrade& trade, bool sameFile = false);
    // Up to two that began at the same moment, or only those without a number of their own.
    QList<const RecordedTrade*> sameMoment(const RecordedTrade& trade, bool unnumbered) const;
    // One of the same date that no row has named yet, if either of them has no clock.
    const RecordedTrade* onDate(const RecordedTrade& trade, const QSet<QString>& named, bool sameFigures);
    // One that ended together with it and with the same amounts, so that only the entry may have been corrected.
    const RecordedTrade* sameResult(const RecordedTrade& trade, const QSet<QString>& named);
    // One that began or ended in the same minute, or whose executions belong to the same position.
    const RecordedTrade* overlapping(const RecordedTrade& trade);
    // The same, if a closing without a clock leaves it open and no row has named that trade.
    const RecordedTrade* perhapsOverlapping(const RecordedTrade& trade, const QSet<QString>& named);
    // One with the same times, quantity and prices, whatever it is called. No list of names is complete.
    const RecordedTrade* underAnyName(const RecordedTrade& trade, const QSet<QString>& named);
    // One that began on the same date under the same number in another account, whatever it is called there if the rest
    // is the same.
    const RecordedTrade* inAnotherAccount(const RecordedTrade& trade, const QSet<QString>& named);
    const RecordedTrade* numbered(const QString& id, const Listing& listing) const;

  private:
    enum class Kind {
        Moment,
        Unnumbered,
        Opening,
        Closing,
        Date,
        DateOnly,
        ClosingDate,
        ClosingDateOnly,
        AnyName,
        Number
    };
    enum class Part { Whole, Open, Executions, Exit };
    struct Slot {
        int asset = 0;
        bool sell = false;
        Kind kind = Kind::Moment;
        qint64 time = 0;
        size_t figures = 0;
        bool operator==(const Slot&) const = default;
    };
    struct Row {
        int asset = 0;
        bool sell = false;
        Part part = Part::Whole;
        bool operator==(const Row&) const = default;
    };
    struct Span {
        qint64 from = 0, until = 0;
        int place = 0;
    };
    struct Spans {
        QList<Span> spans;   // By their start.
        QList<qint64> reach; // The latest end up to each of them.
    };
    friend size_t qHash(const Slot& s, size_t seed) {
        return qHashMulti(seed, s.asset, s.sell, int(s.kind), s.time, s.figures);
    }
    friend size_t qHash(const Row& r, size_t seed) { return qHashMulti(seed, r.asset, r.sell, int(r.part)); }
    using Assets = QVarLengthArray<int, 2>;
    Assets assetsOf(const RecordedTrade& trade) const;
    static size_t figuresOf(const Trade& trade);
    static size_t pricesOf(const Trade& trade);
    static Part partOf(const RecordedTrade& trade);
    static Span spanOf(const RecordedTrade& trade);
    template <typename Accept>
    const RecordedTrade* unnamed(const Assets& assets, Slot slot, const QSet<QString>& named, const Accept& accept);
    template <typename Accept>
    const RecordedTrade* within(const RecordedTrade& trade, const QList<Part>& parts, const Accept& accept);

    QList<RecordedTrade> trades_;
    QHash<QString, int> assets_; // By the name of a stock and by its code.
    QHash<Slot, QList<int>> places_;
    QHash<Row, Spans> spans_;
    QHash<QString, QList<int>> numbers_;
};
} // namespace keefi::report
