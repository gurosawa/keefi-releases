#pragma once
#include "BinanceUsdmResponses.h"
#include "keefi/TradingTransport.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QTest>
#include <QTimer>
#include <QUrlQuery>

#include <functional>
#include <optional>

namespace keefi::test {
inline const QString Password = "Fake Portfolio Password! 2026";
// One spot account of Binance.
class AccountTransport final : public TradingTransport {
  public:
    QList<Operation> sent;
    bool fail = false, hold = false;
    quint64 pending = 0;
    HttpResult answer;
    QJsonArray balances{QJsonObject{{"asset", "BTC"}, {"free", "0.125"}, {"locked", "0.025"}}};
    void abort() override {}
    void send(quint64 token, const RequestSpec& r) override {
        sent.append(r.operation);
        QVERIFY(!isMutation(r.operation));
        QVERIFY(r.operation == Operation::Time || r.operation == Operation::Account);
        answer = {};
        answer.status = fail ? 503 : 200;
        if (r.operation == Operation::Time)
            answer.body =
                QJsonDocument(QJsonObject{{"serverTime", QString::number(QDateTime::currentMSecsSinceEpoch())}})
                    .toJson();
        else
            answer.body =
                QJsonDocument(QJsonObject{{"canTrade", true}, {"accountType", "SPOT"}, {"balances", balances}})
                    .toJson();
        pending = token;
        if (!hold)
            QTimer::singleShot(1, this, [this, token, response = answer] { emit finished(token, response); });
    }
};
class FuturesReadTransport final : public TradingTransport {
  public:
    bool hold = false, zeroBalances = false;
    QList<Operation> sent;
    std::optional<Operation> failing, silent, late;
    quint64 lateToken = 0;
    HttpResult lateAnswer;
    void abort() override {}
    void send(quint64 token, const RequestSpec& request) override {
        QVERIFY(!isMutation(request.operation));
        sent.append(request.operation);
        if (silent == request.operation)
            return;
        auto response = usdmResponse(request);
        if (failing == request.operation)
            response = usdmJson(QJsonObject{}, 500);
        if (zeroBalances && request.operation == Operation::Account) {
            auto object = QJsonDocument::fromJson(response.body).object();
            auto assets = object["assets"].toArray();
            for (qsizetype i = 0; i < assets.size(); ++i) {
                auto row = assets[i].toObject();
                row["walletBalance"] = "0";
                row["marginBalance"] = "0";
                row["availableBalance"] = "0";
                row["unrealizedProfit"] = "0";
                assets[i] = row;
            }
            object["assets"] = assets;
            response = usdmJson(object);
        }
        if (zeroBalances && request.operation == Operation::Positions)
            response = usdmJson(QJsonArray{});
        if (late == request.operation) {
            lateToken = token;
            lateAnswer = response;
            return;
        }
        if (!hold)
            QTimer::singleShot(1, this, [this, token, response] { emit finished(token, response); });
    }
};
class PublicPriceTransport final : public TradingTransport {
  public:
    int calls = 0;
    bool stale = false, holdQuote = false;
    int status = 200;
    quint64 heldToken = 0;
    HttpResult held;
    QStringList markets{"KRW-USDT"}, binanceAssets;
    QSet<QString> staleMarkets;
    QString fault;
    std::function<void(Operation, HttpResult&)> transform;
    void abort() override {}
    void send(quint64 token, const RequestSpec& request) override {
        QVERIFY(!request.authenticated);
        QVERIFY(request.headers.isEmpty());
        QVERIFY(NetworkTradingTransport::allowed(request));
        ++calls;
        if (request.url.host() == "api.binance.com" && request.operation == Operation::Markets) {
            QJsonArray symbols;
            for (const auto& asset : binanceAssets)
                symbols.append(QJsonObject{{"symbol", asset + "USDT"},
                                           {"baseAsset", asset},
                                           {"quoteAsset", "USDT"},
                                           {"status", "TRADING"},
                                           {"isSpotTradingAllowed", true}});
            HttpResult response;
            response.status = 200;
            response.body = QJsonDocument(QJsonObject{{"symbols", symbols}}).toJson();
            QTimer::singleShot(1, this, [this, token, response] { emit finished(token, response); });
            return;
        }
        const auto now = QDateTime::currentMSecsSinceEpoch();
        QJsonArray rows;
        const auto requested = request.operation == Operation::Markets
                                   ? markets
                                   : QUrlQuery(request.url).queryItemValue("markets").split(',');
        for (const auto& market : requested)
            rows.append(
                request.operation == Operation::Markets
                    ? QJsonObject{{"market", market}}
                    : QJsonObject{
                          {"market", market},
                          {"trade_price", "1400"},
                          {"timestamp", QString::number(stale || staleMarkets.contains(market) ? now - 600000 : now)}});
        if (request.operation == Operation::Quote && !rows.isEmpty()) {
            if (fault == "missing")
                rows.removeLast();
            else if (fault == "duplicate")
                rows.append(rows.first());
            else if (!fault.isEmpty()) {
                auto row = rows.last().toObject();
                if (fault == "invalid-price")
                    row["trade_price"] = "invalid";
                if (fault == "future-time")
                    row["timestamp"] = QString::number(now + 60000);
                if (fault == "unexpected-market")
                    row["market"] = "KRW-UNREQUESTED";
                rows[rows.size() - 1] = row;
            }
        }
        auto response = usdmJson(rows);
        if (request.operation == Operation::Quote) {
            response.status = status;
            if (status == 429) {
                response.headers["Retry-After"] = "90";
                response.body = "FAKE_PRIVATE_ERROR_MUST_NOT_BE_SHOWN";
            }
            if (holdQuote) {
                heldToken = token;
                held = response;
                return;
            }
        }
        if (transform)
            transform(request.operation, response);
        QTimer::singleShot(1, this, [this, token, response] { emit finished(token, response); });
    }
};
inline AccountRecord binance(QString alias) {
    AccountRecord a;
    a.provider = "binance";
    a.alias = alias;
    a.environment = "live";
    a.market = "spot";
    a.currency = "USDT";
    return a;
}
} // namespace keefi::test
