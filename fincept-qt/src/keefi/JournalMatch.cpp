#include "keefi/JournalMatch.h"

#include <QRegularExpression>

#include <algorithm>
#include <limits>

namespace keefi::report {
namespace {
constexpr qint64 SecondMs = 1000, MinuteMs = 60 * SecondMs, DayMs = 24 * 60 * MinuteMs;
QString plain(const QString& name) {
    static const QRegularExpression gaps(QStringLiteral(R"([^\p{L}\p{N}]+)"));
    return name.normalized(QString::NormalizationForm_KC).toLower().remove(gaps);
}
// Where a stock is listed. It says nothing about the broker that holds it.
bool stockVenue(const QString& name) {
    static const QSet<QString> venues{"krx",  "xkrx", "kospi",  "kosdaq",   "konex",      "nxt",    "ks",     "kq",
                                      "nyse", "amex", "nasdaq", "nysearca", "한국거래소", "코스피", "코스닥", "코넥스"};
    return venues.contains(plain(name));
}
// What the column of a file says about it. Korean brokers send the orders for one stock to KRX, to NXT or to both.
bool venueColumn(const QString& name) {
    static const QSet<QString> routes{"넥스트레이드", "통합", "sor"};
    return stockVenue(name) || routes.contains(plain(name));
}
// What else an exchange or a broker is called, also before it was renamed. The longer name comes first, 신한투자증권
// is not 한투, and 삼성선물 is another firm than 삼성증권.
struct Exchange {
    QString name, id;
    bool coins = false; // Nothing else is traded there.
};
const QList<Exchange>& exchangeNames() {
    static const auto names = [] {
        QList<Exchange> result;
        const auto coins = QStringLiteral(
            "binance 바이낸스 바낸, okx 오케이엑스 오케이이엑스 okex, upbit 업비트, bithumb 빗썸, bybit 바이비트, "
            "bitget 비트겟, coinone 코인원, korbit 코빗, gopax 고팍스, coinbase 코인베이스, kraken 크라켄, "
            "kucoin 쿠코인, gateio 게이트아이오 게이트, mexc 멕스씨, bitmex 비트맥스, deribit 데리빗, "
            "bitfinex 비트파이넥스, bitstamp 비트스탬프, huobi 후오비 htx, bingx 빙엑스, hyperliquid 하이퍼리퀴드, "
            "bitmart 비트마트, bitflyer 비트플라이어, bitrue 비트루, bitbank 비트뱅크, coinex 코인엑스, "
            "coincheck 코인체크, cryptocom 크립토닷컴, dydx 디와이디엑스, gmx 지엠엑스, aster 아스터, "
            "lighter 라이터, flipster 플립스터, phemex 페멕스, lbank 엘뱅크, weex 위엑스, metamask 메타마스크, "
            "phantom 팬텀");
        const auto brokers = QStringLiteral(
            "신한 신한투자증권 신한투자, kis 한국투자증권 한국투자 한투, toss 토스증권 토스, "
            "kiwoom 키움증권 키움 영웅문, ls ls증권 이베스트, im 하이투자, 다올 ktb투자, 미래에셋 미래에셋대우, "
            "삼성f 삼성선물, nhf nh선물, 하나f 하나선물, 유진f 유진투자선물");
        for (const auto* group : {&coins, &brokers})
            for (const auto& exchange : group->split(QStringLiteral(", ")))
                for (const auto& name : exchange.split(' ').sliced(1))
                    result.append({name, exchange.section(' ', 0, 0), group == &coins});
        return result;
    }();
    return names;
}
QString exchangeOf(const QString& provider) {
    auto key = plain(provider);
    for (const auto& exchange : exchangeNames())
        key.replace(exchange.name, exchange.id);
    // Binance Futures and 바이낸스 선물 name the market beside the exchange.
    for (const QString word : {"선물", "현물", "futures", "spot"})
        if (key.size() > word.size())
            key.remove(word);
    // 신한증권 is 신한투자증권.
    static const QRegularExpression company(QStringLiteral(R"((?<=.)(?:투자증권|금융투자|증권)\z)"));
    key.remove(company);
    // 업비트(Upbit) is one exchange, and Binance USDⓈ-M a market of another.
    static const QRegularExpression once([] {
        QStringList ids;
        for (const auto& exchange : exchangeNames())
            ids.append(exchange.id);
        ids.removeDuplicates();
        return QStringLiteral(R"(\A(%1)(?:\1|usd[tcs]?m|coinm|perpetual|perp|swap|무기한)+\z)").arg(ids.join('|'));
    }());
    if (const auto known = once.match(key); known.hasMatch())
        key = known.captured(1);
    return key == plain(QStringLiteral("가져온 기록")) || venueColumn(key) ? QString{} : key;
}
// 한국투자증권 and 한국투자증권 뱅키스 are one. Two letters such as those of SK have to be a word, or MetaMask was one
// of its names.
bool sameExchange(const QString& a, const QString& b) {
    if (a.size() > b.size())
        return sameExchange(b, a);
    const auto latin = [&b](qsizetype i) { return i >= 0 && i < b.size() && b.at(i) >= 'a' && b.at(i) <= 'z'; };
    for (auto at = b.indexOf(a); at >= 0; at = b.indexOf(a, at + 1))
        if (a.isEmpty() || a.size() > 2 || (!latin(at - 1) && !latin(at + a.size())))
            return true;
    return false;
}
bool coinExchange(const QString& exchange) {
    const auto& known = exchangeNames();
    return !exchange.isEmpty() && std::any_of(known.cbegin(), known.cend(), [&exchange](const Exchange& e) {
        return e.coins && sameExchange(e.id, exchange);
    });
}
// Futures or spot. A market that says neither may be either.
QString marketOf(const QString& text) {
    static const QStringList futures{"선물",  "무기한", "future", "swap",  "perp",    "usdm",
                                     "usdsm", "usdtm",  "usdcm",  "coinm", "delivery"},
        spot{"현물", "spot"};
    const auto name = plain(text);
    const auto says = [&name](const QStringList& words) {
        return std::any_of(words.cbegin(), words.cend(), [&](const QString& word) { return name.contains(word); });
    };
    return says(futures) == says(spot) ? QString{} : says(spot) ? QStringLiteral("spot") : QStringLiteral("futures");
}
bool sameQuote(const QString& a, const QString& b) {
    // A diary may write BTCUSD for whatever dollar the exchange settles in.
    const auto dollars = [](const QString& any, const QString& coin) { return any == "USD" && coin.contains("USD"); };
    return a == b || a.isEmpty() || b.isEmpty() || dollars(a, b) || dollars(b, a);
}
// What one of them leaves out is no difference.
bool agree(const QString& a, const QString& b) {
    return a.isEmpty() || b.isEmpty() || a == b;
}
bool hangul(const QString& text) {
    static const QRegularExpression letter(QStringLiteral(R"(\p{Hangul})"));
    return text.contains(letter);
}
// Nor is a part of a name, as in 렌더(RENDER) for 렌더토큰(RENDER), or the name in another language.
bool sameName(const QString& a, const QString& b) {
    return agree(a, b) || a.contains(b) || b.contains(a) || hangul(a) != hangul(b);
}
// What the coins that are traded most are called in Korean. Beside its ticker a coin may have any name.
const QHash<QString, QString>& coinTickers() {
    static const auto tickers = [] {
        QHash<QString, QString> result;
        const auto coins = QStringLiteral(
            "BTC 비트코인 비트, ETH 이더리움 이더, XRP 리플 엑스알피, SOL 솔라나, DOGE 도지코인 도지, "
            "ADA 에이다, BCH 비트코인캐시, ETC 이더리움클래식, USDT 테더, BNB 비앤비 바이낸스코인, "
            "LTC 라이트코인, SHIB 시바이누, PEPE 페페, SUI 수이, AVAX 아발란체, LINK 체인링크, DOT 폴카닷, "
            "TRX 트론, XLM 스텔라루멘 스텔라, HBAR 헤데라, APT 앱토스, ARB 아비트럼, OP 옵티미즘, "
            "WLD 월드코인, ONDO 온도파이낸스 온도, ENA 에테나, SEI 세이, NEAR 니어프로토콜 니어, "
            "SAND 샌드박스, MANA 디센트럴랜드, AXS 엑시인피니티, ALGO 알고랜드, FIL 파일코인, UNI 유니스왑, "
            "AAVE 에이브, CHZ 칠리즈, VET 비체인, MNT 맨틀, IMX 이뮤터블엑스, STX 스택스, ATOM 코스모스, "
            "EOS 이오스, BSV 비트코인에스브이, TIA 셀레스티아, INJ 인젝티브, ICP 인터넷컴퓨터, TAO 비트텐서, "
            "RENDER 렌더토큰, GRT 더그래프, JUP 주피터, PENDLE 펜들, BONK 봉크, WIF 도그위프햇, "
            "PENGU 펏지펭귄, TRUMP 오피셜트럼프 트럼프, HYPE 하이퍼리퀴드, WLFI 월드리버티파이낸셜, "
            "KAIA 카이아, WEMIX 위믹스, ENS 이더리움네임서비스, USDC 유에스디코인, "
            "USD1 월드리버티파이낸셜유에스디");
        for (const auto& coin : coins.split(QStringLiteral(", ")))
            for (const auto& name : coin.split(' ').sliced(1))
                result.insert(name, coin.section(' ', 0, 0));
        return result;
    }();
    return tickers;
}
// Whether a chart was named by it, as in BINANCE:BTCUSDT.P or KRX:005930, instead of the pair by its coin.
bool chartVenue(const QString& name, const QString& provider) {
    const auto id = exchangeOf(name);
    return stockVenue(name) || provider.contains(id) ||
           std::any_of(exchangeNames().cbegin(), exchangeNames().cend(), [&id](const auto& e) { return e.id == id; });
}
// The code of a Korean stock. Brokers write 005930 also as A005930, and the notes of an index as Q530031.
QString stockCode(const QString& part) {
    static const QRegularExpression form(QStringLiteral(R"(\A[AQ]?([0-9]{4}[0-9A-Z]{2})\z)"));
    return form.match(part).captured(1);
}
// Some of the codes could be a date as well, such as 240810 of 원익IPS.
bool mayBeDate(const QString& code) {
    static const QRegularExpression date(QStringLiteral(R"(\A[23][0-9](?:0[1-9]|1[0-2])(?:0[1-9]|[12][0-9]|3[01])\z)"));
    return date.match(code).hasMatch();
}
// The expiry in 미니F 202701 or 위클리C 2701W1 only looks like a code.
bool mayBeMonth(const QString& part) {
    static const QRegularExpression month(QStringLiteral(R"(\A(?:20)?[23][0-9](?:0[1-9]|1[0-2])(?:W[1-6])?\z)"));
    return month.match(part).hasMatch();
}
bool accountKind(const QString& word) {
    return word == QLatin1String("ISA") || word == QLatin1String("IRP");
}
// The name of a Korean stock may stand beside its code, and the code beside the market where it is listed.
QStringList withoutStockCode(QStringList parts, bool contract, Listing& result) {
    const auto coded = [](const QString& part) { return !stockCode(part).isEmpty(); };
    const auto any = [&parts](const auto& is) { return std::any_of(parts.cbegin(), parts.cend(), is); };
    if (!any(coded))
        return parts;
    const bool named = any([&](const QString& part) { return !coded(part) && !stockVenue(part); });
    if (!named) {
        parts.removeIf(stockVenue);
        return parts;
    }
    // Nobody holds an index itself. Of the funds that are called 선물 only KODEX WTI원유선물(H) 261220 has such a code.
    static const QRegularExpression future(QStringLiteral(
        R"(\A(?:(?:미니|MINI|위클리)?(?:(?:코스피|KOSPI|K)?200|(?:코스닥|KOSDAQ)150)?F?|(?!KODEX).+선물)\z)"));
    auto others = parts;
    others.removeIf(mayBeDate);
    const bool dated = contract || !hangul(parts.join(QString{})) || future.match(others.join(QString{})).hasMatch();
    const auto beside = [&](const QString& part) {
        return coded(part) && !mayBeMonth(part) && !(dated && mayBeDate(part)); // BTC-270326
    };
    // KODEX 코스피(226490) and 삼성 KRX 금현물 ETN are called so.
    static const QStringList indices{"코스피", "코스닥", "KOSPI", "KOSDAQ"};
    for (qsizetype i = 0; i < parts.size();) {
        const auto& part = parts.at(i);
        const bool place =
            i ? beside(parts.at(i - 1)) || (beside(parts.value(i + 1)) && !indices.contains(part)) : any(beside);
        if (place && stockVenue(part))
            parts.removeAt(i);
        else
            ++i;
    }
    if (const auto written = std::find_if(parts.cbegin(), parts.cend(), beside); written != parts.cend()) {
        result.code = stockCode(*written);
        result.codeFirst = !beside(parts.last());
    }
    parts.removeIf(beside);
    return parts;
}
// The smallest part of a time that was written: the minute of 10:00, the second of 10:00:23 or a tenth of it.
qint64 unitOf(qint64 time) {
    for (const auto unit : {MinuteMs, SecondMs, SecondMs / 10, SecondMs / 100})
        if (time % unit == 0)
            return unit;
    return 1;
}
// How much later than written an entry or a closing may have been. A diary writes 10:00 for 10:00:23, also beside
// a closing with its seconds, and many tables leave out the milliseconds.
qint64 slack(qint64 time, bool dayOnly = false) {
    return (dayOnly ? DayMs : unitOf(time)) - 1;
}
// Whatever is left out of it, an entry lies before the closing beside it.
qint64 latestOpening(const Trade& t) {
    const auto latest = t.opened + slack(t.opened, t.openedDay);
    return t.closed <= t.opened ? latest : qMin(latest, t.closed + slack(t.closed, t.closedDay) - 1);
}
bool sameOpening(const Trade& a, const Trade& b) {
    return a.opened <= latestOpening(b) && b.opened <= latestOpening(a);
}
bool sameClosing(const Trade& a, const Trade& b) {
    const auto latest = [](const Trade& t) {
        // Beside an entry with its seconds a full minute is one. The next trade may end within it.
        const bool seconds = !t.openedDay && t.opened % MinuteMs;
        return t.closed + (seconds ? qMin(slack(t.closed), SecondMs - 1) : slack(t.closed));
    };
    return a.closed <= latest(b) && b.closed <= latest(a);
}
bool sameAmounts(const Trade& a, const Trade& b) {
    return a.quantity == b.quantity && a.entryPrice == b.entryPrice && a.exitPrice == b.exitPrice &&
           a.currency == b.currency && a.cost == b.cost && a.pnl == b.pnl;
}
bool sameOwner(const Trade& a, const Trade& b) {
    return agree(a.alias, b.alias) && agree(a.sourceId, b.sourceId);
}
// What stands beside two codes, as in 005930(KB) and 000660(KB), is no name. Behind one name they may be two dates
// instead, and beside two names the same one.
bool sameAsset(const Listing& a, const Listing& b) {
    const bool coded = !a.code.isEmpty() && !b.code.isEmpty(), equal = coded && a.code == b.code;
    const bool dates = mayBeDate(a.code) && mayBeDate(b.code) && (equal || !(a.codeFirst || b.codeFirst));
    if (coded && !dates)
        return equal;
    // Nor do 005930(KB) and SK하이닉스(KB) share more than the mark.
    if ((a.codeFirst && b.marked) || (b.codeFirst && a.marked))
        return false;
    return a.asset == b.asset || (equal && (a.asset == a.code || b.asset == b.code));
}
// A Korean stock has no letters for a ticker. In 삼성전자(KB) and 삼성전자우(KB) they name the account, so that every
// other name is another stock.
bool noTicker(const Listing& listing, const QString& currency) {
    return listing.marked && (listing.quote.isEmpty() ? currency : listing.quote) == QLatin1String("KRW");
}
bool mayBeSame(const RecordedTrade& a, const RecordedTrade& b) {
    const auto marks = [](const RecordedTrade& t) { return noTicker(t.listing, t.trade.currency); };
    return sameOwner(a.trade, b.trade) && sameListing(a.listing, b.listing) &&
           (a.listing.name == b.listing.name || !marks(a) || !marks(b));
}
// Trades of different instruments do not share all of these by chance.
bool listsPrices(const Trade& t) {
    return t.opened && t.closed && !t.quantity.isEmpty() && !t.entryPrice.isEmpty() && !t.exitPrice.isEmpty();
}
// The side of the entry. Executions that do not reach back to it show the side that closed the trade.
bool openedBySale(const Trade& t) {
    return (t.side == "SELL") == bool(t.opened);
}
// Whether one venue lists both with the same figures. Then each time only has to be as exact as it is written.
bool sameFigures(const RecordedTrade& a, const RecordedTrade& b) {
    const auto &own = a.trade, &other = b.trade;
    const auto same = [](qint64 x, qint64 y, bool day) { return day ? dayOf(x) == dayOf(y) : sameTime(x, y); };
    return listsPrices(own) && openedBySale(own) == openedBySale(other) && own.quantity == other.quantity &&
           own.entryPrice == other.entryPrice && own.exitPrice == other.exitPrice &&
           same(own.opened, other.opened, own.openedDay || other.openedDay) &&
           same(own.closed, other.closed, own.closedDay || other.closedDay) && sameVenue(a.listing, b.listing);
}
enum class Overlap { None, Possible, Certain };
// Of one instrument and direction an account holds only one position. Executions within the time of a trade that was
// written down as a whole are a part of it, whether they reach back to its entry and on to its closing or not.
Overlap overlapOf(const RecordedTrade& whole, const RecordedTrade& part) {
    const auto& w = whole.trade;
    const auto& p = part.trade;
    if (!p.opened) { // A closing without its entry. It may be of another trade on a day that has no clock.
        const bool started = p.closed >= w.opened + (w.openedDay ? DayMs - 1 : 0);
        const bool before = !w.closed || p.closed <= w.closed + (w.closedDay ? 0 : slack(w.closed));
        if (started && before)
            return Overlap::Certain;
        const bool until = before || (w.closedDay && dayOf(p.closed) == dayOf(w.closed));
        return w.opened <= p.closed && until ? Overlap::Possible : Overlap::None;
    }
    if (!w.closed)
        return Overlap::None;
    if (part.last > latestOpening(w) && part.first < w.closed)
        return Overlap::Certain;
    const auto from = w.openedDay ? w.opened : latestOpening(w);
    return (w.openedDay || w.closedDay) && part.last > from && part.first <= w.closed + slack(w.closed, w.closedDay)
               ? Overlap::Possible
               : Overlap::None;
}
} // namespace

bool sameTime(qint64 a, qint64 b) {
    const auto unit = unitOf(a), other = unitOf(b);
    if (unit < other)
        return sameTime(b, a);
    return unit == other ? a == b : b >= a - unit / 2 && b < a + unit;
}

Listing listingOf(const QString& provider, const QString& market, const QString& symbol) {
    static const QRegularExpression gaps(QStringLiteral(R"([^\p{L}\p{N}]+)"));
    static const QStringList contracts{"SWAP", "PERP", "PERPETUAL", "FUTURES", "SPOT", "선물", "무기한", "현물"};
    static const QStringList money{"KRW", "USDT", "USDC", "FDUSD", "BUSD", "TUSD", "USD", "USD1", "EUR", "JPY"};
    static const auto quotes = money + QStringList{"BTC", "ETH", "BNB"};
    const auto& coins = coinTickers();
    Listing result{{}, {}, marketOf(market), exchangeOf(provider)};
    const auto written = symbol.normalized(QString::NormalizationForm_KC).trimmed();
    auto name = written.toUpper();
    // A note of -2X falls when the one of 2X rises.
    static const QRegularExpression inverse(QStringLiteral(R"(-(?=[0-9]+(?:\.[0-9]+)?X))"));
    name.replace(inverse, QStringLiteral("마이너스"));
    // A ticker beside the name of its asset, as in 아비트럼(ARB), ARB(아비트럼)/KRW, 애플(AAPL) or Apple Inc. (AAPL).
    // 비트코인(USDT) names a quote instead, a fund with (H) is hedged, (ISA) is the kind of the account,
    // 삼성전자(005930) goes by its name, and SK(우) or an option is another instrument.
    static const QRegularExpression beside(QStringLiteral(R"(\A([^()]+)\(([^()]+)\)((?!\p{Hangul})[^()]*)\z)")),
        ticker(QStringLiteral(R"(\A(?=[^A-Z]*[A-Z])[A-Z0-9]+(?:[./-][A-Z0-9]+)*\z)")),
        another(QStringLiteral(R"(옵션|레버리지|인버스|\A(?:[0-9]?우[A-Z]?|우선주|콜|풋)\z)"
                               R"(|\A(?!.*\b(?:ETF|FUND)\b).*\b(?:CALL|PUT|OPTION)S?\b)")),
        // In capitals only such a word tells the name of a company or a fund from a remark, as in BTC USDT (LONG).
        company(QStringLiteral(R"((?:\W(?:INC|INCORPORATED|CORP|CORPORATION|CO|COMPANY|LTD|LIMITED|PLC|LLC|L\.?P|)"
                               R"(N\.?V|S\.?A|AG|SE|GROUP|HOLDINGS?|PARTNERS|BANCORP|TRUST|FUND|ETF|ETNS?|)"
                               R"(SH(?:ARE|R)?S|ADR)|\APROSHARES)\b)")),
        small(QStringLiteral("[a-z]")), digit(QStringLiteral("[0-9]")),
        remark(
            QStringLiteral(R"(\A(?:마이크로|MICRO|미니|MINI|[분반]기물?|(?:[0-9]*|[근차원])월물?|코인마진|스왑|곱버스)"
                           R"(|롱|숏|격리|교차|신용|공매도)\z)"));
    const auto pair = beside.match(name);
    if (stockVenue(pair.captured(2))) {
        name = pair.captured(1).trimmed() + pair.captured(3); // 삼성전자(KRX)
    } else if (pair.hasMatch()) {
        auto code = pair.captured(1).trimmed(), words = pair.captured(2).trimmed();
        const auto own = beside.match(written);
        const bool latin = own.captured(1).contains(small) && ticker.match(own.captured(2).trimmed()).hasMatch();
        const bool behind = !latin && ticker.match(code).hasMatch();
        if (!behind)
            code.swap(words);
        const auto others = words.split(gaps, Qt::SkipEmptyParts);
        // 삼성전자(005930.KS) as well, and beside a code, as in 삼성전자 005930(KB), stands no ticker.
        const bool stock = !stockCode(code.section('.', 0, 0)).isEmpty() ||
                           std::any_of(others.cbegin(), others.cend(), [](const QString& word) {
                               return !stockCode(word).isEmpty() && !mayBeDate(word) && !mayBeMonth(word);
                           });
        const bool noTicker = stock || money.contains(code) || contracts.contains(code) || code == QLatin1String("H") ||
                              accountKind(code);
        // SK(SK) is the stock of SK beside the mark of 삼성전자(SK).
        const bool named = latin || hangul(words) || words.contains(company) || words == code;
        if (ticker.match(code).hasMatch() && !noTicker && named && !words.contains(another)) {
            for (const auto& word : others) {
                // 비트코인 선물(BTC) names a contract as well, and [ISA] 애플(AAPL) an account.
                if (contracts.contains(word) || accountKind(word)) {
                    code.prepend(word + ' ');
                    continue;
                }
                result.name += word;
                result.apart |=
                    remark.match(word).hasMatch() || (behind && word.contains(digit) && !words.contains(company));
            }
            name = code + pair.captured(3);
        }
    }
    if (const auto colon = name.indexOf(':'); colon > 0 && chartVenue(name.left(colon), result.exchange)) {
        if (result.exchange.isEmpty())
            result.exchange = exchangeOf(name.left(colon));
        name.remove(0, colon + 1);
    }
    // BTCUSDT.P, BTCUSDTPERP and BTC-PERP are contracts. PERP/USDT and KRW-PERP are a coin of that name.
    const auto perpetual = QStringLiteral("PERP");
    QString stated;
    if (name.size() > 3 && name.endsWith(QStringLiteral(".P"))) {
        name.chop(2);
        stated = perpetual;
    }
    auto parts = name.split(gaps, Qt::SkipEmptyParts);
    // BTC선물 and 코스피200선물 270311 leave out a gap. The fund KODEX 은선물 does not.
    static const QRegularExpression joined(QStringLiteral(R"(\A(.+)(선물|현물|무기한)\z)")),
        coinOrIndex(QStringLiteral(R"(\A(?:[A-Z0-9]+|(?:미니|위클리)?(?:코스피|코스닥)[0-9]*)\z)"));
    if (const auto contract = joined.match(parts.value(0)); contract.hasMatch()) {
        const auto base = contract.captured(1);
        const bool alone = std::all_of(parts.cbegin() + 1, parts.cend(), [](const QString& part) {
            return std::all_of(part.cbegin(), part.cend(), [](QChar c) { return c.isDigit(); });
        });
        if (alone && (coins.contains(base) || coinOrIndex.match(base).hasMatch())) {
            parts.first() = base;
            parts.insert(1, contract.captured(2));
        }
    }
    const bool note = parts.contains(QStringLiteral("ETN")); // 신한 레버리지 금 선물 ETN is no contract.
    for (auto i = parts.size(); i-- > 0;) {
        const bool coin =
            parts.at(i) == perpetual && parts.size() == 2 && (i ? money : quotes).contains(parts.at(1 - i));
        if (parts.size() > 1 && contracts.contains(parts.at(i)) && !coin && !note) {
            stated += parts.takeAt(i);
        } else if (parts.at(i).size() > perpetual.size() + 1 && parts.at(i).endsWith(perpetual)) {
            stated += perpetual;
            parts[i].chop(perpetual.size());
        }
    }
    for (const auto& source : {stated, provider})
        if (result.market.isEmpty())
            result.market = marketOf(source);
    if (parts.isEmpty()) {
        result.asset = symbol.trimmed().toUpper();
        return result;
    }
    // BTC(비트코인) is one coin, and 비트코인 캐시 is another.
    if (const auto coin = coins.constFind(parts.join(QString{})); coin != coins.cend())
        parts = {*coin};
    for (auto& part : parts)
        part = coins.value(part, part);
    // F&F is a stock of its own.
    for (auto i = parts.size(); i-- > 1;)
        if (parts.at(i).size() > 1 && parts.indexOf(parts.at(i)) < i)
            parts.removeAt(i);
    // Upbit writes the quote first (KRW-BTC, USDT-USDC), others behind the asset, mostly without a gap. Of two
    // currencies that leaves the last one, except for won.
    const auto coin = [&](qsizetype i) { return money.contains(parts.value(i)) && parts.at(i) != money.first(); };
    if (coin(0) && coin(1) && result.exchange != QLatin1String("upbit"))
        result.quote = parts.takeAt(1);
    for (const auto& quote : quotes)
        for (qsizetype i = 0; result.quote.isEmpty() && parts.size() > 1 && i < 2; ++i)
            if (parts.at(i) == quote)
                result.quote = parts.takeAt(i);
    // BNBUSD and SHIBUSD are in dollars, not BN or SHI in BUSD.
    const auto inDollars = [](const QString& pair, const QString& quote) {
        static const auto known = coinTickers().values();
        const auto coin = pair.chopped(quote.size());
        return (quote == "BUSD" || quote == "TUSD") && !known.contains(coin) &&
               (coin.size() < 3 || known.contains(pair.chopped(3)));
    };
    for (const auto& quote : quotes) {
        const auto& pair = parts.first();
        // WBTC and BETH are no pairs.
        if (result.quote.isEmpty() && pair.endsWith(quote) && !inDollars(pair, quote) && !money.contains(pair) &&
            pair.size() - quote.size() >= (money.contains(quote) ? 1 : 3)) {
            result.quote = quote;
            parts.first().chop(quote.size());
        }
    }
    // An ISA is another account wherever it is written, and in [KB] 005930 the first word may be a mark.
    static const QRegularExpression bracket(QStringLiteral(R"(\A[\[(])"));
    const bool mark = name.contains(bracket) && !accountKind(parts.first()) && !stockVenue(parts.first());
    for (auto i = parts.size(); i-- > 0 && parts.size() > 1;)
        if (accountKind(parts.at(i)))
            result.account += parts.takeAt(i);
    // The numbers in the name of an option are its expiry and its strike. Only the market may tell a contract.
    static const QRegularExpression option(
        QStringLiteral(R"((?:\A|[\s_-])(?:CALL|PUT|C|P|콜|풋|콜옵션|풋옵션|옵션)(?:[\s_-]|\z))")),
        options(QStringLiteral("옵션|option")), derivatives(QStringLiteral("파생|derivative"));
    const auto column = plain(market);
    const bool contract = result.market == QLatin1String("futures") || column.contains(derivatives);
    if (note || !(name.contains(option) || column.contains(options)))
        parts = withoutStockCode(std::move(parts), contract, result);
    result.codeFirst |= mark && !result.code.isEmpty();
    const auto code = stockCode(parts.first());
    result.asset = parts.size() == 1 && !code.isEmpty() ? code : parts.join(QString{});
    // A spreadsheet takes 005930 for a number and writes 5930.
    static const QRegularExpression digits(QStringLiteral(R"(\A[0-9]{1,5}\z)"));
    if (digits.match(result.asset).hasMatch())
        result.asset = result.asset.rightJustified(6, '0');
    // 1000PEPE and 1MBABYDOGE are many coins that count as one.
    static const QRegularExpression many(QStringLiteral(R"(\A1(?:0{3,}|M)(?=[A-Z]{2}))"));
    result.lot = many.match(result.asset).captured();
    result.asset.remove(0, result.lot.size());
    if (result.code.isEmpty())
        result.code = stockCode(result.asset);
    if (coins.value(result.name) == result.asset)
        result.name.clear();
    result.marked = !result.name.isEmpty() && !coinExchange(result.exchange);
    return result;
}
bool sameVenue(const Listing& a, const Listing& b) {
    return agree(a.market, b.market) && sameExchange(a.exchange, b.exchange);
}
bool sameListing(const Listing& a, const Listing& b) {
    return sameAsset(a, b) && a.account == b.account && sameName(a.name, b.name) && sameQuote(a.quote, b.quote) &&
           sameVenue(a, b);
}
Listing Listings::of(const QString& provider, const QString& market, const QString& symbol) {
    const auto key = provider + QChar(0) + market + QChar(0) + symbol;
    const auto found = known_.constFind(key);
    return found != known_.cend() ? *found : *known_.insert(key, listingOf(provider, market, symbol));
}
// The code of a stock joins its names, but only where it stands alone as well. Behind a name six digits may be a date
// or a price, and beside several codes stands a mark instead of a name.
QString Listings::assetOf(const Listing& listing) const {
    const auto found = stocks_.constFind(listing.asset);
    if (found == stocks_.cend())
        return listing.asset;
    const auto& [codes, behind, front] = *found;
    if (codes.size() > 1) {
        const bool dates = !front && std::all_of(codes.cbegin(), codes.cend(), mayBeDate);
        return dates ? listing.asset : listing.asset + listing.code;
    }
    return behind && codes_.contains(*codes.cbegin()) ? *codes.cbegin() : listing.asset;
}
Listings::Place Listings::placeOf(const Event& e) {
    // An account always reports the same name. The files of two months may differ, and what a name leaves open could
    // be another instrument.
    const auto listing = e.scope == PersonalScope ? of(e.provider, e.market, e.symbol) : Listing{};
    // A stock that was bought at KRX and sold at NXT is one position.
    const auto venue = [](const QString& name) { return venueColumn(name) ? QStringLiteral("KRX") : name; };
    if (listing.exchange.isEmpty())
        return {QStringList{e.scope, venue(e.provider), venue(e.market), e.symbol}.join(QChar(0)), {}};
    QStringList names{e.scope,
                      listing.exchange,
                      listing.market.isEmpty() ? venue(e.market) : listing.market,
                      listing.lot + assetOf(listing),
                      listing.account,
                      listing.quote.isEmpty() ? e.currency : listing.quote};
    // Beside the code of a stock, as in 005930(KB), the same letters are no ticker of SK하이닉스(KB).
    const bool marked = noTicker(listing, e.currency),
               apart = listing.apart || (marked && stocks_.contains(listing.asset));
    if (apart)
        names.append(listing.name);
    return {names.join(QChar(0)), apart ? QString{} : listing.name, marked};
}
void Listings::learn(const Event& e) {
    if (e.scope != PersonalScope)
        return;
    const auto spelled = QStringList{e.provider, e.market, e.symbol, e.currency}.join(QChar(0));
    if (spelled_.contains(spelled))
        return;
    spelled_.insert(spelled);
    learned_.append(e);
    if (const auto listing = of(e.provider, e.market, e.symbol); listing.asset == listing.code) {
        codes_.insert(listing.code);
    } else if (!listing.code.isEmpty()) {
        auto& [codes, behind, front] = stocks_[listing.asset];
        codes.insert(listing.code);
        (listing.codeFirst ? front : behind) = true;
    }
    const auto place = placeOf(e);
    auto& names = names_[place.key];
    if (place.name.isEmpty())
        names.alone = true;
    else if (!names.all.contains(place.name)) {
        names.differ |= std::any_of(names.all.cbegin(), names.all.cend(),
                                    [&](const QString& other) { return !sameName(other, place.name); });
        names.all.append(place.name);
    }
}
QString Listings::instrument(const Event& e) {
    const auto place = placeOf(e);
    const auto names = names_.constFind(place.key);
    const bool told = names != names_.cend() && (place.marked ? names->all.size() > 1 : names->differ && !names->alone);
    return told ? place.key + QChar(0) + place.name : place.key;
}
QStringList Listings::unclear(qsizetype first) {
    const auto written = [](const Event& e) {
        QStringList words{e.provider, e.market, e.symbol};
        words.removeAll(QString{});
        return words.join(' ');
    };
    const auto quoteOf = [](const Listing& l, const Event& e) { return l.quote.isEmpty() ? e.currency : l.quote; };
    QStringList result;
    QSet<QString> told; // Two positions are one pair, however many spellings each has.
    QHash<QString, QList<qsizetype>> assets;
    // A journal has a handful of names for an asset. Another file must not hold up the window.
    int left = 10000;
    for (qsizetype i = 0; i < learned_.size(); ++i) {
        const auto& e = learned_.at(i);
        const auto own = of(e.provider, e.market, e.symbol);
        const auto names =
            own.code.isEmpty() || own.code == own.asset ? QStringList{own.asset} : QStringList{own.asset, own.code};
        for (const auto& name : names) {
            auto& earlier = assets[name];
            for (const auto k : i < first ? QList<qsizetype>{} : earlier) {
                if (--left < 0)
                    return result;
                const auto& other = learned_.at(k);
                const auto listing = of(other.provider, other.market, other.symbol);
                if (own.lot != listing.lot || !sameListing(own, listing) ||
                    !sameQuote(quoteOf(own, e), quoteOf(listing, other)))
                    continue;
                const auto key = instrument(e), another = instrument(other);
                const auto both = qMin(key, another) + QChar(1) + qMax(key, another);
                if (key == another || told.contains(both))
                    continue;
                told.insert(both);
                result.append(QStringLiteral("%1 · %2").arg(written(other), written(e)));
            }
            earlier.append(i);
        }
    }
    return result;
}

void RecordedIds::insert(const QString& id, const Listing& listing, const QString& alias) {
    if (id.isEmpty())
        return;
    auto& known = owners_[id];
    const auto same = [&](const Owner& other) { return other.alias == alias && other.listing == listing; };
    if (std::none_of(known.cbegin(), known.cend(), same))
        known.append({listing, alias});
}
bool RecordedIds::contains(const QString& id, const Listing& listing, const QString& alias) const {
    const auto found = id.isEmpty() ? owners_.cend() : owners_.constFind(id);
    return found != owners_.cend() && std::any_of(found->cbegin(), found->cend(), [&](const Owner& other) {
               return sameListing(other.listing, listing) &&
                      (alias.isEmpty() || other.alias.isEmpty() || alias == other.alias);
           });
}

bool matchingFigures(const Trade& a, const Trade& b) {
    const bool close = a.closedDay || b.closedDay ? dayOf(a.closed) == dayOf(b.closed) : a.closed == b.closed;
    return close && sameAmounts(a, b);
}
bool settles(const RecordedTrade& t, const RecordedTrade& recorded) {
    const bool built = !t.trade.fills.isEmpty(), executions = !recorded.trade.fills.isEmpty();
    if (!built && !executions)
        return true;
    const auto& w = built ? recorded.trade : t.trade;
    const auto& p = built ? t.trade : recorded.trade;
    if (!w.closed)
        return false;
    // The same position with other amounts.
    if (!w.openedDay && p.opened && p.closed && w.quantity == p.quantity && sameOpening(w, p) &&
        (w.closedDay ? dayOf(w.closed) == dayOf(p.closed) : sameClosing(w, p)))
        return true;
    // All executions lie within the time of the row.
    return executions && recorded.first >= w.opened + (w.openedDay ? DayMs - 1 : 0) &&
           recorded.last <= w.closed + (w.closedDay ? 0 : slack(w.closed));
}
size_t RecordedTrades::figuresOf(const Trade& t) {
    return qHashMulti(1, t.quantity, t.entryPrice, t.exitPrice, t.currency, t.cost, t.pnl,
                      dayOf(t.closed).toJulianDay());
}
size_t RecordedTrades::pricesOf(const Trade& t) {
    return qHashMulti(1, t.quantity, t.entryPrice, t.exitPrice);
}
RecordedTrades::Part RecordedTrades::partOf(const RecordedTrade& t) {
    return t.trade.fills.isEmpty() ? t.trade.closed ? Part::Whole : Part::Open
           : t.trade.opened        ? Part::Executions
                                   : Part::Exit;
}
// The time it may have taken at most.
RecordedTrades::Span RecordedTrades::spanOf(const RecordedTrade& t) {
    const auto& trade = t.trade;
    if (!trade.fills.isEmpty())
        return trade.opened ? Span{t.first, t.last} : Span{trade.closed, trade.closed};
    return {trade.opened,
            trade.closed ? trade.closed + slack(trade.closed, trade.closedDay) : std::numeric_limits<qint64>::max()};
}
RecordedTrades::Assets RecordedTrades::assetsOf(const RecordedTrade& t) const {
    Assets result;
    for (const auto& name : {t.listing.asset, t.listing.code})
        if (const auto known = assets_.constFind(name); known != assets_.cend() && !result.contains(*known))
            result.append(*known);
    return result;
}
void RecordedTrades::insert(const RecordedTrade& added, bool sameFile) {
    const auto& trade = added.trade;
    const int place = int(trades_.size());
    trades_.append(added);
    for (const auto& name : {added.listing.asset, added.listing.code})
        if (!name.isEmpty() && !assets_.contains(name))
            assets_.insert(name, int(assets_.size()));
    const auto assets = assetsOf(added);
    const bool sell = openedBySale(trade);
    const auto list = [&](Kind kind, qint64 time, size_t figures = 0) {
        for (const int asset : assets)
            places_[{asset, sell, kind, time, figures}].append(place);
    };
    if (trade.opened && !trade.openedDay) {
        list(Kind::Moment, trade.opened);
        if (trade.sourceId.isEmpty())
            list(Kind::Unnumbered, trade.opened);
    }
    if (sameFile)
        return;
    if (!trade.sourceId.isEmpty())
        numbers_[trade.sourceId].append(place);
    if (trade.opened) {
        const auto day = dayOf(trade.opened).toJulianDay();
        if (!trade.sourceId.isEmpty())
            places_[{0, false, Kind::Number, day, qHash(trade.sourceId)}].append(place);
        const auto figures = figuresOf(trade);
        for (const auto kind : {Kind::Date, Kind::DateOnly})
            if (kind == Kind::Date || trade.openedDay) {
                list(kind, day);
                list(kind, day, figures);
            }
        if (!trade.openedDay)
            list(Kind::Opening, trade.opened / MinuteMs);
    }
    if (trade.closed && !trade.closedDay)
        list(Kind::Closing, trade.closed / MinuteMs);
    if (trade.closed && trade.fills.isEmpty() && !trade.pnl.isEmpty()) {
        const auto figures = figuresOf(trade);
        if (!trade.closedDay)
            list(Kind::Closing, trade.closed / MinuteMs, figures);
        for (const auto kind : {Kind::ClosingDate, Kind::ClosingDateOnly})
            if (kind == Kind::ClosingDate || trade.closedDay)
                list(kind, dayOf(trade.closed).toJulianDay(), figures);
    }
    if (listsPrices(trade))
        places_[{0, sell, Kind::AnyName, dayOf(trade.closed).toJulianDay(), pricesOf(trade)}].append(place);
    auto span = spanOf(added);
    span.place = place;
    for (const int asset : assets) {
        auto& spans = spans_[{asset, sell, partOf(added)}];
        spans.spans.append(span);
        spans.reach.clear();
    }
}
QList<const RecordedTrade*> RecordedTrades::sameMoment(const RecordedTrade& t, bool unnumbered) const {
    QList<const RecordedTrade*> result;
    for (const int asset : assetsOf(t)) {
        const auto found = places_.constFind(
            {asset, openedBySale(t.trade), unnumbered ? Kind::Unnumbered : Kind::Moment, t.trade.opened, 0});
        if (found == places_.cend())
            continue;
        for (const int place : *found)
            if (const auto* other = &trades_.at(place); mayBeSame(*other, t) && !result.contains(other)) {
                result.append(other);
                if (result.size() > 1)
                    return result;
            }
    }
    return result;
}
template <typename Accept>
const RecordedTrade* RecordedTrades::unnamed(const Assets& assets, Slot slot, const QSet<QString>& named,
                                             const Accept& accept) {
    const auto isNamed = [&](int place) { return named.contains(trades_.at(place).trade.id); };
    for (const int asset : assets) {
        slot.asset = asset;
        const auto found = places_.find(slot);
        if (found == places_.end())
            continue;
        const auto match = std::find_if(found->begin(), found->end(),
                                        [&](int place) { return !isNamed(place) && accept(trades_.at(place)); });
        // No later row has to pass over a named one again.
        const auto left = std::remove_if(found->begin(), match, isNamed);
        const auto at = left - found->begin();
        found->erase(left, match);
        if (at < found->size())
            return &trades_.at(found->at(at));
    }
    return nullptr;
}
const RecordedTrade* RecordedTrades::onDate(const RecordedTrade& t, const QSet<QString>& named, bool sameFigures) {
    if (!t.trade.opened)
        return nullptr;
    return unnamed(assetsOf(t),
                   {0, openedBySale(t.trade), t.trade.openedDay ? Kind::Date : Kind::DateOnly,
                    dayOf(t.trade.opened).toJulianDay(), sameFigures ? figuresOf(t.trade) : 0},
                   named, [&](const RecordedTrade& other) {
                       return mayBeSame(other, t) && (!sameFigures || matchingFigures(other.trade, t.trade));
                   });
}
const RecordedTrade* RecordedTrades::sameResult(const RecordedTrade& t, const QSet<QString>& named) {
    const auto& own = t.trade;
    if (!own.closed || own.pnl.isEmpty())
        return nullptr;
    const auto figures = figuresOf(own);
    const auto assets = assetsOf(t);
    const auto find = [&](Kind kind, qint64 time) {
        return unnamed(assets, {0, openedBySale(own), kind, time, figures}, named, [&](const RecordedTrade& recorded) {
            const auto& other = recorded.trade;
            const bool ended = own.closedDay || other.closedDay || sameTime(own.closed, other.closed);
            // As they are written, one was open while the other was.
            const auto end = [](const Trade& trade) { return trade.closed + (trade.closedDay ? DayMs : 0); };
            return ended && mayBeSame(recorded, t) && sameAmounts(other, own) &&
                   (own.opened == other.opened || (own.opened < end(other) && other.opened < end(own)));
        });
    };
    const auto day = dayOf(own.closed).toJulianDay();
    if (own.closedDay)
        return find(Kind::ClosingDate, day);
    const auto minute = own.closed / MinuteMs;
    for (const auto near : {minute, minute - 1, minute + 1}) // One of them may be rounded.
        if (const auto* same = find(Kind::Closing, near))
            return same;
    return find(Kind::ClosingDateOnly, day);
}
const RecordedTrade* RecordedTrades::inAnotherAccount(const RecordedTrade& t, const QSet<QString>& named) {
    const auto& own = t.trade;
    if (own.sourceId.isEmpty())
        return nullptr;
    return unnamed({0}, {0, false, Kind::Number, dayOf(own.opened).toJulianDay(), qHash(own.sourceId)}, named,
                   [&](const RecordedTrade& recorded) {
                       const auto& other = recorded.trade;
                       return own.sourceId == other.sourceId && !agree(own.alias, other.alias) &&
                              (sameListing(recorded.listing, t.listing) || sameFigures(recorded, t));
                   });
}
const RecordedTrade* RecordedTrades::underAnyName(const RecordedTrade& t, const QSet<QString>& named) {
    const auto& own = t.trade;
    if (!listsPrices(own))
        return nullptr;
    return unnamed(
        {0}, {0, openedBySale(own), Kind::AnyName, dayOf(own.closed).toJulianDay(), pricesOf(own)}, named,
        [&](const RecordedTrade& recorded) { return sameOwner(own, recorded.trade) && sameFigures(recorded, t); });
}
template <typename Accept>
const RecordedTrade* RecordedTrades::within(const RecordedTrade& t, const QList<Part>& parts, const Accept& accept) {
    const auto own = spanOf(t);
    const auto assets = assetsOf(t);
    for (const auto part : parts)
        for (const int asset : assets) {
            const auto found = spans_.find({asset, openedBySale(t.trade), part});
            if (found == spans_.end())
                continue;
            auto& [spans, reach] = *found;
            if (reach.isEmpty()) {
                std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.from < b.from; });
                for (const auto& span : std::as_const(spans))
                    reach.append(reach.isEmpty() ? span.until : qMax(reach.last(), span.until));
            }
            auto next = std::upper_bound(spans.cbegin(), spans.cend(), own.until,
                                         [](qint64 until, const Span& span) { return until < span.from; }) -
                        spans.cbegin();
            while (next-- > 0 && reach.at(next) >= own.from)
                if (const auto& other = trades_.at(spans.at(next).place); mayBeSame(other, t) && accept(other))
                    return &other;
        }
    return nullptr;
}
const RecordedTrade* RecordedTrades::overlapping(const RecordedTrade& t) {
    const bool built = !t.trade.fills.isEmpty();
    const auto assets = assetsOf(t);
    const auto find = [&](Kind kind, qint64 time, const auto& same) -> const RecordedTrade* {
        for (const int asset : assets)
            for (const int place : places_.value({asset, openedBySale(t.trade), kind, time / MinuteMs, 0}))
                if (const auto& other = trades_.at(place); mayBeSame(other, t) && same(other.trade))
                    return &other;
        return nullptr;
    };
    if (t.trade.opened && !t.trade.openedDay)
        if (const auto* other =
                find(Kind::Opening, t.trade.opened, [&](const Trade& other) { return sameOpening(t.trade, other); }))
            return other;
    if (t.trade.closed && !t.trade.closedDay)
        if (const auto* other = find(Kind::Closing, t.trade.closed, [&](const Trade& other) {
                return (built || !other.fills.isEmpty()) && sameClosing(t.trade, other);
            }))
            return other;
    const auto certain = [&](const RecordedTrade& other) {
        return overlapOf(built ? other : t, built ? t : other) == Overlap::Certain;
    };
    if (built)
        return within(t, t.trade.opened ? QList{Part::Whole} : QList{Part::Whole, Part::Open}, certain);
    return within(t, t.trade.closed ? QList{Part::Executions, Part::Exit} : QList{Part::Exit}, certain);
}
const RecordedTrade* RecordedTrades::perhapsOverlapping(const RecordedTrade& t, const QSet<QString>& named) {
    const bool built = !t.trade.fills.isEmpty();
    if (!built && !t.trade.closedDay && !t.trade.openedDay)
        return nullptr;
    const auto possible = [&](const RecordedTrade& other) {
        return !named.contains(other.trade.id) && overlapOf(built ? other : t, built ? t : other) == Overlap::Possible;
    };
    if (built)
        return within(t, t.trade.opened ? QList{Part::Whole} : QList{Part::Whole, Part::Open}, possible);
    return within(t, t.trade.closed ? QList{Part::Executions, Part::Exit} : QList{Part::Exit}, possible);
}
const RecordedTrade* RecordedTrades::numbered(const QString& id, const Listing& listing) const {
    for (const int place : numbers_.value(id))
        if (sameListing(trades_.at(place).listing, listing))
            return &trades_.at(place);
    return nullptr;
}
} // namespace keefi::report
