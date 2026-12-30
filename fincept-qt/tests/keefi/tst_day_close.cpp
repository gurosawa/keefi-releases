#include "fixtures/PortfolioWires.h"
#include "keefi/AssetsLedger.h"
#include "keefi/FundFlowCollector.h"
#include "keefi/FuturesTradingController.h"
#include "keefi/PortfolioController.h"
#include "keefi/PublicMarketCatalog.h"
#include "keefi/PublicQuoteStream.h"
#include "keefi/ReportRefresh.h"
#include "keefi/ReportStore.h"
#include "keefi/TradingController.h"
#include "keefi/Vault.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <memory>

using namespace keefi;
using keefi::test::AccountTransport;
using keefi::test::binance;
using keefi::test::FuturesReadTransport;
using keefi::test::Password;
using keefi::test::PublicPriceTransport;
// How the balances and prices around 00:00 KST are gathered. Reads and replies are real, midnight is seconds away.
namespace {
class FlowCountTransport final : public TradingTransport {
  public:
    int requests = 0;
    void abort() override {}
    void send(quint64 token, const RequestSpec& request) override {
        QVERIFY(!isMutation(request.operation));
        ++requests;
        HttpResult response;
        response.status = 503;
        QTimer::singleShot(1, this, [this, token, response] { emit finished(token, response); });
    }
};
class LiveSocket final : public PublicTickerSocket {
  public:
    qint64 opened = 0;
    void open(const QUrl&) override {
        opened = QDateTime::currentMSecsSinceEpoch();
        emit connected();
    }
    void send(const QByteArray&) override {}
    void ping() override {}
    void abort() override {}
};
// A computer that was started a few seconds before its midnight.
struct Night {
    QTemporaryDir dir;
    Vault vault{dir.filePath("profile/synthetic-night")};
    AccountTransport wire, second;
    QElapsedTimer age;
    qint64 midnight = 0, shift = 0, passed = 0; // Its clock was set by `shift`. Later, `passed` went by.
    std::unique_ptr<PortfolioController> portfolio;
    bool add(const QString& name) {
        return vault.addAccount(binance(name),
                                {{"api_key", "SyntheticClockKey1234" + name}, {"secret", "SyntheticClockSecret1234"}},
                                StorageMode::EncryptedVault);
    }
    bool prepare() { return vault.create(Password) && add("first"); }
    void begin(qint64 in) {
        midnight = QDateTime::currentMSecsSinceEpoch() + in;
        age.start();
        PortfolioController::Factories f;
        f.trading = [this](const AccountRecord& account) { return account.alias == "first" ? &wire : &second; };
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.wallClockMs = [this] { return QDateTime::currentMSecsSinceEpoch() + shift + passed; };
        f.monotonicMs = [this] { return age.elapsed() + passed; };
        f.dayEndMs = [this](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        portfolio = std::make_unique<PortfolioController>(vault, nullptr, f);
        portfolio->setAutomaticRefresh(true);
    }
    void set(qint64 fromMidnight) { shift = midnight + fromMidnight - QDateTime::currentMSecsSinceEpoch(); }
    DayClose close() const { return portfolio->lastDayClose(); }
};
} // namespace
class DayCloseTests final : public QObject {
    Q_OBJECT
  private slots:
    void balancesAreReadOnBothSidesOfMidnight() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic-midnight-vault"));
        QVERIFY(vault.create(Password));
        QVERIFY(vault.addAccount(binance("Synthetic midnight"),
                                 {{"api_key", "SyntheticNightKey123"}, {"secret", "SyntheticNightSecret123"}},
                                 StorageMode::EncryptedVault));
        const auto krw = [](const char* free) {
            return QJsonArray{QJsonObject{{"asset", "KRW"}, {"free", free}, {"locked", "0"}}};
        };
        const auto held = [](const QList<AssetSnapshot>& rows) {
            return rows.size() == 1 && rows.first().components.size() == 1 ? rows.first().components.first().quantity
                                                                           : QString{};
        };
        AccountTransport wire;
        wire.balances = krw("100");
        // The day ends a few seconds from now. Reads, replies and clocks are the real ones.
        const qint64 midnight = QDateTime::currentMSecsSinceEpoch() + 5000;
        PortfolioController::Factories f;
        f.trading = [&](const AccountRecord&) { return &wire; };
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.dayEndMs = [midnight](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        PortfolioController portfolio(vault, nullptr, f);
        QCOMPARE(portfolio.lastDayClose().atMs, 0);
        portfolio.setAutomaticRefresh(true);
        QTRY_COMPARE_WITH_TIMEOUT(wire.sent.count(Operation::Account), 2, 4000); // At start and again for the day end.
        QTRY_COMPARE_WITH_TIMEOUT(portfolio.connections().first().state, QString("complete"), 1000);
        QCOMPARE(portfolio.lastDayClose().atMs, midnight);
        QCOMPARE(held(portfolio.lastDayClose().before), QString("100"));
        QVERIFY(portfolio.lastDayClose().before.first().evidence.receivedAtMs <= midnight);
        QVERIFY(portfolio.lastDayClose().after.isEmpty());
        // Asked for before midnight and answered after it: nobody knows on which side it was taken.
        wire.hold = true;
        portfolio.refreshConnection(vault.accounts().first().id);
        QTRY_COMPARE_WITH_TIMEOUT(wire.sent.count(Operation::Time), 3, 1000);
        QVERIFY(QDateTime::currentMSecsSinceEpoch() < midnight);
        QTRY_VERIFY_WITH_TIMEOUT(QDateTime::currentMSecsSinceEpoch() > midnight + 100, 6000);
        wire.balances = krw("150");
        wire.hold = false;
        emit wire.finished(wire.pending, wire.answer);
        QTRY_COMPARE_WITH_TIMEOUT(wire.sent.count(Operation::Account), 3, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(portfolio.connections().first().state, QString("complete"), 1000);
        QVERIFY(portfolio.lastDayClose().after.isEmpty());
        QCOMPARE(held(portfolio.lastDayClose().before), QString("100"));
        QCOMPARE(held(portfolio.snapshots()), QString("150"));
        // Asked for again after midnight.
        wire.balances = krw("200");
        QTRY_COMPARE_WITH_TIMEOUT(portfolio.lastDayClose().after.size(), 1, 4000);
        const auto close = portfolio.lastDayClose();
        QCOMPARE(close.atMs, midnight);
        QCOMPARE(held(close.before), QString("100"));
        QCOMPARE(held(close.after), QString("200"));
        QVERIFY(close.after.first().evidence.receivedAtMs >= midnight + 1000);
        QCOMPARE(wire.sent.count(Operation::Account), 4);
        // One read after midnight is enough, and a later one does not replace it.
        QTest::qWait(1200);
        QCOMPARE(wire.sent.count(Operation::Account), 4);
        wire.balances = krw("300");
        portfolio.refreshConnection(vault.accounts().first().id);
        QTRY_COMPARE_WITH_TIMEOUT(held(portfolio.snapshots()), QString("300"), 2000);
        QCOMPARE(held(portfolio.lastDayClose().after), QString("200"));
        QVERIFY(!portfolio.lastDayClose().clockChanged);
        QTRY_VERIFY_WITH_TIMEOUT(portfolio.latestLedger()->snapshots() == portfolio.snapshots(), 3000);
        vault.lock();
        const auto locked = portfolio.lastDayClose();
        QVERIFY(!locked.atMs && locked.before.isEmpty() && locked.after.isEmpty() && locked.quotes.isEmpty());
        QVERIFY(vault.unlock(Password));
        QCOMPARE(portfolio.lastDayClose().atMs, 0);
    }
    void futuresAreReadOnceMoreRightBeforeMidnight() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic-midnight-futures"));
        QVERIFY(vault.create(Password));
        auto account = keefi::test::usdmAccount();
        account.id.clear();
        QVERIFY(vault.addAccount(account,
                                 {{"api_key", "SyntheticNightFutures1"}, {"secret", "SyntheticNightFuturesSecret"}},
                                 StorageMode::EncryptedVault));
        FuturesReadTransport futures;
        const qint64 midnight = QDateTime::currentMSecsSinceEpoch() + 9000;
        PortfolioController::Factories f;
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.trading = [&](const AccountRecord&) { return &futures; };
        f.dayEndMs = [midnight](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        PortfolioController portfolio(vault, nullptr, f);
        portfolio.setAutomaticRefresh(true);
        QTRY_VERIFY_WITH_TIMEOUT(QDateTime::currentMSecsSinceEpoch() >= midnight - 6000, 5000);
        const auto earlier = futures.sent.count(Operation::Account);
        QVERIFY(earlier > 0 && !portfolio.connections().first().active);
        // The value of an open position keeps moving, so it is read again as late as possible.
        QTRY_COMPARE_WITH_TIMEOUT(futures.sent.count(Operation::Account), earlier + 1, 3000);
        const auto read = [&] {
            for (const auto& row : portfolio.lastDayClose().before)
                if (row.market == "usdm_futures")
                    return row.evidence.receivedAtMs;
            return qint64(0);
        };
        QTRY_VERIFY_WITH_TIMEOUT(read() >= midnight - 6000 && read() < midnight, 1000);
        QTest::qWait(1200);
        QCOMPARE(futures.sent.count(Operation::Account), earlier + 1);
        QVERIFY(QDateTime::currentMSecsSinceEpoch() < midnight);
        portfolio.stopReads();
    }
    void aReadThatHasJustEndedIsRepeatedBeforeMidnight() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic-midnight-pause"));
        QVERIFY(vault.create(Password));
        auto account = keefi::test::usdmAccount();
        account.id.clear();
        QVERIFY(vault.addAccount(account,
                                 {{"api_key", "SyntheticNightPause12"}, {"secret", "SyntheticNightPauseSecret"}},
                                 StorageMode::EncryptedVault));
        const auto id = vault.accounts().first().id;
        FuturesReadTransport futures;
        qint64 midnight = QDateTime::currentMSecsSinceEpoch() + 3600000;
        PortfolioController::Factories f;
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.trading = [&](const AccountRecord&) { return &futures; };
        f.dayEndMs = [&midnight](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        PortfolioController portfolio(vault, nullptr, f);
        const auto state = [&] { return portfolio.connections().first().state; };
        // Midnight comes near in the very moment a read ends. The exchange must not be asked again at once.
        bool close = false, paused = false;
        connect(&portfolio, &PortfolioController::changed, &portfolio, [&] {
            if (close || state() != "complete")
                return;
            close = true;
            paused = !portfolio.futures(id)->canReconnectAssets();
            midnight = QDateTime::currentMSecsSinceEpoch() + 5500;
            portfolio.refreshCoinFlows();
        });
        portfolio.setAutomaticRefresh(true);
        QTRY_VERIFY_WITH_TIMEOUT(close, 3000);
        QVERIFY(paused);
        QCOMPARE(futures.sent.count(Operation::Account), 1);
        QCOMPARE(state(), QString("complete"));
        const auto last = portfolio.snapshots().first().evidence.receivedAtMs;
        QTRY_COMPARE_WITH_TIMEOUT(futures.sent.count(Operation::Account), 2, 2500);
        QTRY_COMPARE_WITH_TIMEOUT(state(), QString("complete"), 2000);
        const auto before = portfolio.lastDayClose().before;
        QCOMPARE(before.size(), 1);
        QVERIFY(before.first().evidence.receivedAtMs > last && before.first().evidence.receivedAtMs < midnight);
        QTest::qWait(1200);
        QCOMPARE(futures.sent.count(Operation::Account), 2);
        portfolio.stopReads();
    }
    void aFuturesBalanceReadAcrossMidnightIsNoEvidence() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic-midnight-halves"));
        QVERIFY(vault.create(Password));
        auto account = keefi::test::usdmAccount();
        account.id.clear();
        QVERIFY(vault.addAccount(account,
                                 {{"api_key", "SyntheticNightHalves1"}, {"secret", "SyntheticNightHalvesSecret"}},
                                 StorageMode::EncryptedVault));
        FuturesReadTransport futures;
        const auto now = [] { return QDateTime::currentMSecsSinceEpoch(); };
        const qint64 midnight = now() + 6000;
        PortfolioController::Factories f;
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.trading = [&](const AccountRecord&) { return &futures; };
        f.dayEndMs = [midnight](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        PortfolioController portfolio(vault, nullptr, f);
        portfolio.setAutomaticRefresh(true);
        const auto state = [&] { return portfolio.connections().first().state; };
        QTRY_VERIFY_WITH_TIMEOUT(now() >= midnight - 1900, 5000);
        QCOMPARE(state(), QString("complete"));
        const auto known = portfolio.lastDayClose().before;
        QCOMPARE(known.size(), 1);
        // The balance arrives before midnight and the positions after it: together they belong to neither side.
        futures.late = Operation::Positions;
        portfolio.refreshConnection(vault.accounts().first().id);
        QTRY_VERIFY_WITH_TIMEOUT(futures.lateToken > 0, 1800);
        QVERIFY(now() < midnight);
        QTRY_VERIFY_WITH_TIMEOUT(now() > midnight + 100, 3000);
        futures.late.reset();
        emit futures.finished(futures.lateToken, futures.lateAnswer);
        QTRY_COMPARE_WITH_TIMEOUT(state(), QString("complete"), 1000);
        const auto split = portfolio.snapshots().first();
        QVERIFY(split.evidence.receivedAtMs < midnight && split.timeMs > midnight);
        QTRY_COMPARE_WITH_TIMEOUT(portfolio.lastDayClose().after.size(), 1, 5000);
        const auto close = portfolio.lastDayClose();
        QCOMPARE(close.before, known);
        QVERIFY(close.after.first().id != split.id && close.after.first().evidence.receivedAtMs >= midnight + 1000);
        portfolio.stopReads();
    }
    void theLastPricesOfTheFinishedDayAreKept() {
        // Two screens pass the same midnight. The prices they asked for hours before never arrive on one of them and
        // are older than what the stream has brought since on the other one.
        struct Screen {
            QTemporaryDir dir;
            Vault vault{dir.filePath("profile/synthetic-midnight-price")};
            AccountTransport wire;
            PublicPriceTransport* prices = new PublicPriceTransport;
            std::unique_ptr<PortfolioController> portfolio;
            void tick(const QString& coin, const char* price, qint64 received, qint64 source) {
                portfolio->setPublicPrices({{coin,
                                             "KRW",
                                             price,
                                             {"업비트 공식 KRW 현재가", "wss://api.upbit.com/websocket/v1",
                                              "public:upbit:KRW-" + coin, source, received, true}}},
                                           prices->markets);
            }
        } failed, outdated;
        const QList<Screen*> both{&failed, &outdated};
        for (auto* screen : both) {
            screen->wire.balances = {QJsonObject{{"asset", "USDT"}, {"free", "1"}, {"locked", "0"}},
                                     QJsonObject{{"asset", "BTC"}, {"free", "1"}, {"locked", "0"}}};
            screen->prices->markets = {"KRW-USDT", "KRW-BTC"};
            screen->prices->holdQuote = true;
            QVERIFY(screen->vault.create(Password));
            QVERIFY(screen->vault.addAccount(binance("Synthetic midnight price"),
                                             {{"api_key", "SyntheticPriceKey123"}, {"secret", "SyntheticPriceSecret1"}},
                                             StorageMode::EncryptedVault));
        }
        const auto now = [] { return QDateTime::currentMSecsSinceEpoch(); };
        const auto shown = [](const QList<AssetQuote>& quotes) {
            QMap<QString, QString> result;
            for (const auto& quote : quotes)
                result.insert(quote.baseAsset, quote.price);
            return result;
        };
        const qint64 midnight = now() + 6000;
        for (auto* screen : both) {
            PortfolioController::Factories f;
            f.trading = [screen](const AccountRecord&) { return &screen->wire; };
            f.prices = [screen] { return screen->prices; };
            f.dayEndMs = [midnight](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
            screen->portfolio = std::make_unique<PortfolioController>(screen->vault, nullptr, f);
            // One price is known when the other is asked for.
            screen->tick("USDT", "1390", now(), now());
            screen->portfolio->setAutomaticRefresh(true);
        }
        for (auto* screen : both) {
            QTRY_VERIFY_WITH_TIMEOUT(screen->prices->heldToken > 0, 3000);
            const auto& body = screen->prices->held.body;
            QVERIFY(body.contains("KRW-BTC") && !body.contains("KRW-USDT"));
        }
        QThread::msleep(2);
        for (auto* screen : both) {
            screen->tick("USDT", "1400", now(), now());
            screen->tick("BTC", "100", now(), now());
        }
        // The clock of the exchange runs a little ahead: its first price of the next day arrives before midnight.
        QTRY_VERIFY_WITH_TIMEOUT(now() >= midnight - 1000, 6000);
        for (auto* screen : both)
            screen->tick("USDT", "1401", midnight - 1000, midnight + 200);
        // The last price of that day may be replaced at once. Nothing else has a chance to look at it in between.
        QTRY_VERIFY_WITH_TIMEOUT(now() >= midnight - 10, 1500);
        while (now() <= midnight + 10)
            QThread::msleep(1);
        for (auto* screen : both) {
            screen->tick("BTC", "105", midnight - 10, midnight - 10);
            screen->tick("BTC", "110", midnight + 10, midnight + 10);
        }
        const auto kept = [&](const Screen* screen) {
            return shown(screen->portfolio->quotes()) == QMap<QString, QString>{{"BTC", "110"}, {"USDT", "1401"}} &&
                   shown(screen->portfolio->lastDayClose().quotes) ==
                       QMap<QString, QString>{{"BTC", "105"}, {"USDT", "1400"}};
        };
        for (auto* screen : both) {
            QTRY_COMPARE_WITH_TIMEOUT(screen->portfolio->lastDayClose().after.size(), 1, 5000);
            QVERIFY(kept(screen) && screen->portfolio->pricingBusy());
            bool always = true;
            const auto look = [&, screen] { always = always && kept(screen); };
            const auto changes = connect(screen->portfolio.get(), &PortfolioController::changed, this, look);
            const auto assets = connect(screen->portfolio.get(), &PortfolioController::assetsChanged, this, look);
            screen->prices->held.status = screen == &failed ? 503 : 200;
            emit screen->prices->finished(screen->prices->heldToken, screen->prices->held);
            QTRY_VERIFY(!screen->portfolio->pricingBusy());
            QVERIFY(always && kept(screen));
            disconnect(changes);
            disconnect(assets);
        }
        for (auto* screen : both)
            screen->vault.lock();
    }
    void theLastSecondOfALiveStreamIsKept() {
        // From the socket on, everything passes its prices along once a second. Within that second one connection
        // breaks, and on two other screens a reply brings a newer price than the one that is still on its way, once
        // before and once after midnight. The market list asks for prices as well: after midnight its reply brings the
        // next price to one screen, and to another one the very price that is on its way.
        static const auto now = [] { return QDateTime::currentMSecsSinceEpoch(); };
        static const auto row = [](const QString& price, qint64 at) {
            return QJsonObject{{"type", "ticker"},         {"code", "KRW-USDT"},
                               {"market", "KRW-USDT"},     {"timestamp", QString::number(at)},
                               {"korean_name", "테더"},    {"english_name", "Tether"},
                               {"trade_price", price},     {"prev_closing_price", "1399"},
                               {"signed_change_rate", "0"}};
        };
        qint64 midnight = now() + 3600000;
        const auto dayEnd = [&](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        struct Screen {
            PublicPriceTransport rest, *prices = new PublicPriceTransport;
            LiveSocket* live = new LiveSocket;
            std::unique_ptr<PublicQuoteStream> stream;
            PublicMarketCatalog catalog{&rest};
            QTemporaryDir dir;
            Vault vault{dir.filePath("profile/synthetic-live-price")};
            AccountTransport wire;
            std::unique_ptr<PortfolioController> portfolio;
            qint64 tick(const char* price) {
                const auto at = now();
                emit live->received(QJsonDocument(row(price, at)).toJson(QJsonDocument::Compact));
                return at;
            }
            QString shown() const {
                return portfolio->quotes().isEmpty() ? QString{} : portfolio->quotes().first().price;
            }
        } steady, broken, overtaken, late, listed, repeated;
        const QList<Screen*> all{&steady, &broken, &overtaken, &late, &listed, &repeated};
        const auto answer = [&](PublicPriceTransport& transport, const QString& price, qint64 at) {
            transport.held.body = QJsonDocument(QJsonArray{row(price, at)}).toJson();
            emit transport.finished(transport.heldToken, transport.held);
        };
        const auto reply = [&](Screen& screen, const QString& price) { answer(*screen.prices, price, now()); };
        for (auto* screen : all) {
            screen->rest.transform = [](Operation, HttpResult& response) {
                response.body = QJsonDocument(QJsonArray{row("1399", now() - 600000)}).toJson();
            };
            screen->stream = std::make_unique<PublicQuoteStream>(
                PublicQuoteStream::Provider::Upbit, std::unique_ptr<PublicTickerSocket>(screen->live), nullptr, dayEnd);
            screen->catalog.setStream(screen->stream.get());
            QVERIFY(screen->vault.create(Password));
            QVERIFY(
                screen->vault.addAccount(binance("Synthetic live price"),
                                         {{"api_key", "SyntheticLiveKey1234"}, {"secret", "SyntheticLiveSecret1234"}},
                                         StorageMode::EncryptedVault));
            screen->wire.balances = {QJsonObject{{"asset", "USDT"}, {"free", "1000"}, {"locked", "0"}}};
            screen->prices->holdQuote = true;
        }
        for (auto* screen : all)
            screen->catalog.refresh();
        for (auto* screen : all)
            QTRY_VERIFY_WITH_TIMEOUT(
                screen->live->opened > 0 && !screen->catalog.busy() && !screen->catalog.quotes().isEmpty(), 2500);
        midnight = steady.live->opened + 4500; // Half a second after one round and before the next.
        for (auto* screen : all) {
            PortfolioController::Factories f;
            f.trading = [screen](const AccountRecord&) { return &screen->wire; };
            f.prices = [screen] { return screen->prices; };
            f.dayEndMs = dayEnd;
            screen->portfolio = std::make_unique<PortfolioController>(screen->vault, nullptr, f);
            screen->portfolio->setPublicMarketCatalog(&screen->catalog);
            screen->portfolio->setAutomaticRefresh(true);
        }
        for (auto* screen : all)
            QTRY_VERIFY_WITH_TIMEOUT(screen->prices->heldToken > 0, 3000);
        for (auto* screen : {&listed, &repeated}) {
            screen->rest.holdQuote = true;
            screen->catalog.refresh();
            QTRY_VERIFY_WITH_TIMEOUT(screen->rest.heldToken > 0, 1000);
        }
        QTRY_VERIFY_WITH_TIMEOUT(now() >= midnight - 350, 5000);
        overtaken.tick("1404");
        QThread::msleep(2);
        reply(overtaken, "1405");
        QCOMPARE(overtaken.shown(), "1405");
        bool backwards = false;
        QObject watch;
        connect(overtaken.portfolio.get(), &PortfolioController::assetsChanged, &watch,
                [&] { backwards = backwards || overtaken.shown() == "1404"; });
        steady.tick("1405");
        broken.tick("1405");
        late.tick("1405");
        listed.tick("1405");
        const auto last = repeated.tick("1405");
        emit broken.live->failed();
        QCOMPARE(broken.shown(), "1405");
        QVERIFY(now() < midnight);
        QTRY_VERIFY_WITH_TIMEOUT(now() > midnight + 50, 1000);
        steady.tick("1410");
        overtaken.tick("1410");
        reply(late, "1410");
        answer(listed.rest, "1410", now());
        for (auto* screen : {&late, &listed}) {
            QCOMPARE(screen->shown(), "1410");
            connect(screen->portfolio.get(), &PortfolioController::assetsChanged, &watch,
                    [&, screen] { backwards = backwards || screen->shown() == "1405"; });
        }
        answer(repeated.rest, "1405", last);
        QCOMPARE(repeated.shown(), "1405");
        repeated.tick("1410");
        QTRY_VERIFY_WITH_TIMEOUT(broken.live->opened > midnight, 1500);
        broken.tick("1410");
        for (auto* screen : all) {
            QTRY_VERIFY_WITH_TIMEOUT(!screen->portfolio->lastDayClose().after.isEmpty(), 5000);
            QTRY_COMPARE_WITH_TIMEOUT(screen->shown(), "1410", 1500);
            const auto close = screen->portfolio->lastDayClose();
            QCOMPARE(close.quotes.size(), 1);
            QCOMPARE(close.quotes.first().price, "1405");
            const auto quotes =
                close.quotes + screen->portfolio->latestLedger()->quotes() + screen->portfolio->quotes();
            QCOMPARE(AssetValuation::value(close.before, quotes, "KRW", midnight, DisplayFreshnessMs).netAssets,
                     "1405000");
        }
        QVERIFY(!backwards);
        for (auto* screen : all)
            screen->portfolio->setPublicMarketCatalog(nullptr);
    }
    void aMidnightWithAChangedClockIsGivenUp() {
        // Several computers pass their midnight at the same time.
        Night early, slow, slewed, fast, slept, screen;
        const QList<Night*> all{&early, &slow, &slewed, &fast, &slept, &screen};
        const auto now = [] { return QDateTime::currentMSecsSinceEpoch(); };
        for (auto* night : all)
            QVERIFY(night->prepare());
        for (auto* night : all)
            night->begin(night == &early ? 9000 : 3500);
        QTRY_VERIFY_WITH_TIMEOUT(std::all_of(all.cbegin(), all.cend(),
                                             [](auto* n) {
                                                 return n->close().before.size() == 1 &&
                                                        !n->portfolio->connections().first().active;
                                             }),
                                 3000);
        for (auto* night : all)
            QVERIFY(QDateTime::currentMSecsSinceEpoch() < night->midnight && !night->close().clockChanged);
        // An open trading screen asks by itself and nobody notes when, so its replies tell nothing about midnight.
        const auto id = screen.vault.accounts().first().id, known = screen.close().before.first().id;
        screen.portfolio->suspend(id, true);
        const auto shown = [&] { return screen.portfolio->snapshots().first(); };
        QTimer asking;
        connect(&asking, &QTimer::timeout, &asking, [&] { screen.portfolio->trading(id)->refreshAssets(); });
        asking.start(300);
        // Set back before midnight was reached: it comes again, and only what is read from now on counts for it.
        // The clock of another one was behind and jumps over midnight.
        early.set(-17000);
        slow.set(2000);
        QTRY_COMPARE_WITH_TIMEOUT(early.close().atMs, 0, 1500);
        QTRY_VERIFY_WITH_TIMEOUT(slow.close().clockChanged, 1500);
        QCOMPARE(slow.close().atMs, slow.midnight);
        QTRY_VERIFY_WITH_TIMEOUT(shown().id != known, 1500);
        QVERIFY(shown().evidence.receivedAtMs < screen.midnight);
        QTRY_VERIFY_WITH_TIMEOUT(early.close().atMs == early.midnight && early.close().before.size() == 1, 4500);
        QVERIFY(!early.close().clockChanged);
        for (auto* night : {&slewed, &fast, &slept}) {
            QTRY_COMPARE_WITH_TIMEOUT(night->close().after.size(), 1, 5000);
            QVERIFY(!night->close().clockChanged);
        }
        // Set back after midnight had passed: a report may rely on it, so its second coming does not count.
        fast.set(-60000);
        slept.passed = 10LL * 3600000;
        slewed.shift -= 600;
        QTest::qWait(1100);
        QVERIFY(fast.close().clockChanged);
        QCOMPARE(fast.close().atMs, fast.midnight);
        // Bit by bit it counts as well. Hours later a sleep means nothing, but a clock set back was wrong.
        QVERIFY(!slewed.close().clockChanged);
        slewed.shift -= 600;
        slept.shift += 8LL * 3600000;
        QTest::qWait(1100);
        QVERIFY(slewed.close().clockChanged);
        QVERIFY(!slept.close().clockChanged);
        // Small steps add up, and what the sleep added does not make up for them.
        const auto step = [&] {
            slept.passed += 1000;
            slept.shift -= 600;
            slept.portfolio->refreshCoinFlows();
            return slept.close().clockChanged;
        };
        for (int i = 0; i < 3; ++i)
            QVERIFY(!step());
        QVERIFY(step());
        // However long ago it was, a reply to the trading screen does not count, and neither do those before midnight.
        QTRY_VERIFY_WITH_TIMEOUT(shown().evidence.receivedAtMs >= screen.midnight + 11000, 12000);
        QVERIFY(shown().id != known);
        QVERIFY(screen.close().after.isEmpty());
        QCOMPARE(screen.close().before.first().id, known);
        // The last one may arrive once the screen is closed. Should the next read fail, that reply is not its result.
        asking.stop();
        auto& wire = screen.wire;
        QTRY_VERIFY_WITH_TIMEOUT(!screen.portfolio->trading(id)->busy(), 1000);
        wire.hold = true;
        QVERIFY(QTest::qWaitFor([&] { return screen.portfolio->trading(id)->refreshAssets(); }, 2000));
        QTRY_COMPARE_WITH_TIMEOUT(wire.sent.last(), Operation::Time, 1000);
        screen.portfolio->suspend(id, false);
        emit wire.finished(wire.pending, wire.answer);
        QTRY_COMPARE_WITH_TIMEOUT(wire.sent.last(), Operation::Account, 1000);
        wire.hold = false;
        wire.fail = true;
        emit wire.finished(wire.pending, wire.answer);
        QTRY_COMPARE_WITH_TIMEOUT(screen.portfolio->connections().first().state, QString("failed"), 3000);
        QVERIFY(screen.close().after.isEmpty());
        // The account counts again with the first read of its own.
        wire.fail = false;
        const auto asked = now();
        QVERIFY(QTest::qWaitFor([&] { return screen.portfolio->reconnectConnection(id); }, 3000));
        QTRY_COMPARE_WITH_TIMEOUT(screen.close().after.size(), 1, 3000);
        const auto close = screen.close();
        QVERIFY(!close.clockChanged && close.after.first().evidence.receivedAtMs >= asked);
        QVERIFY(qAbs(close.asked.value(close.after.first().id) - now()) < 4000 &&
                close.asked.value(close.after.first().id) >= asked - 1);
        QVERIFY(close.asked.value(known) < screen.midnight && close.asked.value(known) > screen.midnight - 4000);
    }
    void aReportGivesUpTheMidnightOfAWrongClock() {
        struct Office : Night {
            std::unique_ptr<report::Store> store;
            std::unique_ptr<report::Refresh> refresh;
        };
        Office open, away, locked, joined;
        const QList<Office*> all{&open, &away, &locked, &joined};
        report::Refresh::Inputs hooks;
        hooks.accounts = [] { return QList<report::Account>{}; }; // No date is due.
        const auto closing = [](const Office& office) { return office.store->journal().days.first().closing; };
        for (auto* office : all) {
            QVERIFY(office->prepare());
            office->store = std::make_unique<report::Store>(office->vault);
            QVERIFY(office->store->load());
        }
        for (auto* office : all) { // Creating a vault takes a while, and midnight does not wait for the next one.
            office->begin(3500);
            office->refresh =
                std::make_unique<report::Refresh>(office->vault, *office->store, office->portfolio.get(), hooks);
            office->refresh->setActive(true);
        }
        for (auto* office : all) {
            QTRY_COMPARE_WITH_TIMEOUT(office->close().after.size(), 1, 8000);
            QVERIFY(!office->close().clockChanged);
            // A report has relied on it.
            report::Day day;
            day.date = QDate(2026, 12, 26);
            day.scope = day.flowScope = "fake-report";
            day.currency = day.flowCurrency = "KRW";
            day.closing = {"100",
                           day.scope,
                           "KRW",
                           office->midnight,
                           true,
                           office->midnight - 2000,
                           office->midnight + 2000,
                           {},
                           {{"fake-ledger", {office->midnight - 4000, office->midnight}}}};
            auto book = office->store->journal();
            book.days.insert(report::reviewKey(day.date, day.scope), day);
            QString error;
            QVERIFY2(office->store->commit(book, office->store->generation(), &error), qPrintable(error));
        }
        away.refresh->setActive(false);
        // A lock and another account take the balances away, but not the clock.
        locked.vault.lock();
        QVERIFY(locked.vault.unlock(Password) && locked.store->load());
        QVERIFY(joined.add("second"));
        QTRY_VERIFY_WITH_TIMEOUT(
            locked.portfolio->connections().size() == 1 && joined.portfolio->connections().size() == 2, 2000);
        QVERIFY(locked.close().before.isEmpty() && joined.close().before.isEmpty());
        // Hours later all clocks turn out to have been fast.
        for (auto* office : all)
            office->passed = 5 * 3600000;
        QTest::qWait(1100);
        for (auto* office : all)
            QVERIFY(!office->close().clockChanged && closing(*office).complete);
        for (auto* office : all)
            office->shift = -3 * 3600000;
        QTRY_VERIFY_WITH_TIMEOUT(
            std::all_of(all.cbegin(), all.cend(), [](auto* office) { return office->close().clockChanged; }), 2500);
        const auto refused = closing(open);
        QVERIFY(!refused.complete && refused.value.isEmpty() && refused.reason.startsWith("0시 무렵에 기기 시계가"));
        QCOMPARE(closing(locked).reason, refused.reason);
        QCOMPARE(closing(joined).reason, refused.reason);
        QVERIFY(closing(away).complete);
        away.refresh->setActive(true);
        away.refresh->check();
        QCOMPARE(closing(away).reason, refused.reason);
    }
    void halfOfAFuturesBalanceIsNoBalance() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic-half"));
        QVERIFY(vault.create(Password));
        auto account = keefi::test::usdmAccount();
        account.id.clear();
        QVERIFY(vault.addAccount(account,
                                 {{"api_key", "SyntheticHalfFutures12"}, {"secret", "SyntheticHalfFuturesSecret"}},
                                 StorageMode::EncryptedVault));
        const auto id = vault.accounts().first().id;
        FuturesReadTransport wire;
        PortfolioController::Factories f;
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.trading = [&](const AccountRecord&) { return &wire; };
        PortfolioController portfolio(vault, nullptr, f);
        portfolio.setAutomaticRefresh(true);
        const auto state = [&] { return portfolio.connections().first().state; };
        // The pause between two requests is over.
        const auto rested = [&] { return portfolio.futures(id)->canReconnectAssets(); };
        QTRY_COMPARE_WITH_TIMEOUT(state(), QString("complete"), 3000);
        QCOMPARE(portfolio.snapshots().size(), 1);
        // The other half is still known from before, but it belongs to another moment.
        for (const auto half : {Operation::Positions, Operation::Account}) {
            const auto known = portfolio.snapshots();
            QTRY_VERIFY_WITH_TIMEOUT(rested(), 1500);
            wire.failing = half;
            wire.sent.clear();
            portfolio.refreshConnection(id);
            QTRY_COMPARE_WITH_TIMEOUT(state(), QString("failed"), 3000);
            QVERIFY(wire.sent.contains(half));
            QVERIFY(portfolio.snapshots() == known);
            QVERIFY(portfolio.futures(id)->assetCapture().snapshot.id.isEmpty());
            QTRY_VERIFY_WITH_TIMEOUT(rested(), 1500);
            wire.failing = {};
            portfolio.refreshConnection(id);
            QTRY_COMPARE_WITH_TIMEOUT(state(), QString("complete"), 3000);
            QVERIFY(portfolio.snapshots().first().id != known.first().id);
        }
        QTRY_VERIFY_WITH_TIMEOUT(rested(), 1500);
        wire.silent = Operation::Positions;
        wire.sent.clear();
        QVERIFY(portfolio.futures(id)->refreshAssets());
        QTRY_VERIFY_WITH_TIMEOUT(wire.sent.contains(Operation::Positions), 3000);
        QVERIFY(portfolio.futures(id)->interruptRead());
        QVERIFY(portfolio.futures(id)->assetCapture().snapshot.id.isEmpty());
    }
    void transfersAreReadAgainOnceTheFinishedDayIsListed() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/synthetic-midnight-flows"));
        QVERIFY(vault.create(Password));
        QVERIFY(vault.addAccount(binance("Synthetic midnight flows"),
                                 {{"api_key", "SyntheticFlowKey1234"}, {"secret", "SyntheticFlowSecret1234"}},
                                 StorageMode::EncryptedVault));
        AccountTransport wire;
        wire.balances = {QJsonObject{{"asset", "KRW"}, {"free", "100"}, {"locked", "0"}}};
        FlowCountTransport flows;
        const qint64 start = QDateTime::currentMSecsSinceEpoch(), midnight = start + 10000;
        qint64 shift = 0;
        PortfolioController::Factories f;
        f.trading = [&](const AccountRecord&) { return &wire; };
        f.flow = [&] { return &flows; };
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        f.wallClockMs = [&] { return QDateTime::currentMSecsSinceEpoch() + shift; };
        f.dayEndMs = [midnight](qint64 at) { return at < midnight ? midnight : midnight + 86400000; };
        PortfolioController portfolio(vault, nullptr, f);
        portfolio.setAutomaticRefresh(true);
        QTRY_COMPARE_WITH_TIMEOUT(portfolio.lastDayClose().before.size(), 1, 4000);
        QTRY_VERIFY_WITH_TIMEOUT(flows.requests > 0 && !portfolio.flowCollector()->busy(), 4000);
        const auto first = flows.requests;
        shift = midnight + 55000 - QDateTime::currentMSecsSinceEpoch();
        QTest::qWait(1300);
        QCOMPARE(flows.requests, first); // Exchanges list a transfer up to a minute late.
        shift = midnight + 61000 - QDateTime::currentMSecsSinceEpoch();
        QTRY_VERIFY_WITH_TIMEOUT(flows.requests > first && !portfolio.flowCollector()->busy(), 4000);
        const auto second = flows.requests;
        QTest::qWait(1300);
        QCOMPARE(flows.requests, second);
        QCOMPARE(portfolio.lastDayClose().atMs, midnight);
        QVERIFY(portfolio.lastDayClose().clockChanged); // It jumped over midnight.
    }
};
QTEST_MAIN(DayCloseTests)
#include "tst_day_close.moc"
