#include "keefi/JournalImport.h"

#include "keefi/AssetValuation.h"
#include "keefi/JournalMatch.h"
#include "keefi/ReportGrouping.h"
#include "keefi/ReportProjection.h"
#include "keefi/TradingTypes.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <optional>

namespace keefi::report {
namespace {
// Rounding must not carry the last moment of a day into the next one.
constexpr qint64 LastMoment = 24 * 60 * 60000 - 1;
const QStringList planLabels{"계획대로", "일부 변경", "충동 매매"};
QString normalized(QString name) {
    name = name.normalized(QString::NormalizationForm_KC).trimmed().toLower();
    static const QRegularExpression gaps(QStringLiteral(R"([\s\p{Cf}\p{P}·]+)"));
    return name.remove(gaps);
}
bool sensitiveHeader(const QString& name) {
    static const QStringList markers{
        "apikey",   "apisecret",      "api키",  "appkey",     "accesskey",  "accesssecret", "accesstoken",
        "clientid", "clientsecret",   "secret", "privatekey", "passphrase", "password",     "mnemonic",
        "seed",     "recoveryphrase", "인증키", "비밀키",     "비밀번호",   "시드",         "개인키",
        "복구문구", "복구단어",       "암호",   "인증정보",   "토큰"};
    const auto key = normalized(name);
    for (const auto& marker : markers)
        if (key.contains(marker, Qt::CaseInsensitive))
            return true;
    return false;
}
QString mappingKey(const Sheet& sheet) {
    return idFor("columns", sheet.headers);
}
QString withoutWon(QString input) {
    // Formatted cells write ₩1,000, -₩1,000 or a typographic minus.
    static const QRegularExpression won(QStringLiteral(R"(\A([+-]?)\s*[₩￦]\s*)"));
    input = input.trimmed().replace(QChar(0x2212), '-').replace(won, "\\1");
    return input.endsWith(QChar(0xc6d0)) ? input.chopped(1).trimmed() : input;
}
// Whatever the currency column says, this amount is in won.
bool statesWon(const QString& text) {
    return std::any_of(text.cbegin(), text.cend(), [](QChar c) { return c == u'₩' || c == u'￦' || c == u'원'; });
}
QString readNumber(QString input) {
    input = withoutWon(input);
    // Accounting files write a loss as (1,000), (1,000원) or (1,000) 원.
    if (input.startsWith('(') && input.endsWith(')')) {
        input = withoutWon(input.mid(1, input.size() - 2));
        if (input.startsWith('-') || input.startsWith('+'))
            return {};
        input.prepend('-');
    }
    if (input.isEmpty())
        return {};
    // XLSX stores small quantities in exponent notation. Move the decimal
    // point in text to preserve every significant digit supplied by the file.
    static const QRegularExpression scientific(
        QStringLiteral(R"(\A([+-]?)([0-9]+)(?:\.([0-9]+))?[eE]([+-]?[0-9]{1,3})\z)"));
    const auto match = scientific.match(input);
    if (match.hasMatch()) {
        QString digits = match.captured(2) + match.captured(3);
        const auto point = match.capturedLength(2) + match.captured(4).toInt();
        if (digits.size() > 160 || point < -80 || point > 80)
            return {};
        if (point <= 0)
            digits = "0." + QString(-point, '0') + digits;
        else if (point >= digits.size())
            digits += QString(point - digits.size(), '0');
        else
            digits.insert(point, '.');
        return number(match.captured(1) + digits);
    }
    static const QRegularExpression amount(
        QStringLiteral(R"(\A[+-]?(?:[0-9]+|[0-9]{1,3}(?:,[0-9]{3})+)(?:\.[0-9]+)?\z)"));
    if (!amount.match(input).hasMatch())
        return {};
    return number(input.remove(','));
}
// A calculated result that may be a rounding error instead of an amount. The file
// reader leaves its exponent.
bool nearlyZero(const QString& text) {
    static const QRegularExpression result(QStringLiteral(R"(\A-?[0-9]\.[0-9]{14}[eE]-[0-9]{2,3}\z)"));
    return result.match(text).hasMatch() && std::abs(text.toDouble()) < 1e-13;
}
// A time of day without its date: 0.5 as a spreadsheet stores it, 09:30 or 오후 3:05.
bool dayFraction(const QString& text) {
    static const QRegularExpression fraction(QStringLiteral(R"(\A0(?:\.[0-9]+)?\z)"));
    return fraction.match(text).hasMatch() || nearlyZero(text);
}
bool clockOnly(const QString& text) {
    return dayFraction(text) || (text.contains(':') && !text.contains('T') && !text.contains(' ')) ||
           text.startsWith("오전") || text.startsWith("오후");
}
QString iso(qint64 ms) {
    return ms ? QDateTime::fromMSecsSinceEpoch(ms, seoul()).toString(Qt::ISODateWithMs) : QString{};
}
QString translated(const QString& key) {
    for (const auto& field : journalFields())
        if (field.first == key)
            return field.second;
    return key;
}
QJsonObject saveMapping(const ImportMapping& mapping) {
    return {{"fields", QJsonArray::fromStringList(mapping.fields)},
            {"kind", int(mapping.kind)},
            {"zone", QString::fromUtf8(mapping.zone)},
            {"currency", mapping.currency},
            {"included", mapping.includesCosts}};
}
QString normalizedSide(QString side) {
    side = side.trimmed().toUpper();
    if (QStringList{"BUY", "LONG", "매수", "롱", "매수 진입", "현금매수"}.contains(side))
        return "BUY";
    if (QStringList{"SELL", "SHORT", "매도", "숏", "매도 진입", "현금매도"}.contains(side))
        return "SELL";
    return {};
}
// Fields that a row type cannot store. Their columns stay as user columns.
QStringList unstoredFields(ImportMapping::Kind kind) {
    switch (kind) {
        case ImportMapping::Kind::Daily:
            return {"provider", "market", "symbol", "side",   "quantity", "opened",
                    "closed",   "entry",  "exit",   "filled", "price"};
        case ImportMapping::Kind::Trades:
            return {"opening", "closing", "deposit", "reported", "price", "zone"};
        case ImportMapping::Kind::Fills:
            return {"opening", "closing", "deposit", "reported", "opened", "closed", "entry", "exit", "zone"};
        case ImportMapping::Kind::Automatic:
            break;
    }
    return {};
}
// A shared file may contain user columns, so an identifier never becomes one
// by itself. The preview names these columns instead.
QStringList omittedFields(ImportMapping::Kind kind) {
    switch (kind) {
        case ImportMapping::Kind::Daily:
            return {"alias", "id", "order"};
        case ImportMapping::Kind::Trades:
            return {"order"};
        case ImportMapping::Kind::Fills:
            return {"alias"};
        case ImportMapping::Kind::Automatic:
            break;
    }
    return {};
}
QString reviewPlan(QString source) {
    source = source.trimmed();
    if (source.isEmpty())
        return {};
    for (const auto& plan : planLabels)
        if (normalized(source) == normalized(plan))
            return plan;
    return source;
}

// Nothing but a clock tells whether a trade of that date is the same.
const QString withoutClock =
    QStringLiteral("같은 날짜에 시각 없이 기록한 매매가 있어요. 기존 기록에 시각을 적거나 지운 뒤 다시 가져와 주세요.");
// What tells another trade apart. A number or an account counts only if both name one, and the window of a trade has
// no field for its number.
QString otherwiseWrite(const Trade& row, const Trade& recorded, bool dates) {
    const auto missing = [](const QString& written, const QString& kept) {
        return written.isEmpty() && !kept.isEmpty();
    };
    if (missing(row.sourceId, recorded.sourceId))
        return QStringLiteral(" 별도 매매라면 파일에 원본 ID 열을 추가해 주세요.");
    if (missing(row.alias, recorded.alias))
        return QStringLiteral(" 별도 매매라면 파일에 계좌 별칭 열을 추가해 주세요.");
    if (dates)
        return recorded.openedDay
                   ? QStringLiteral(" 별도 매매라면 기존 기록과 파일 모두에 진입 시각이나 서로 다른 계좌 별칭을 적어 "
                                    "주세요.")
                   : QStringLiteral(" 별도 매매라면 파일에 진입 시각을 적어 주세요.");
    if (!recorded.fills.isEmpty())
        return QStringLiteral(" 이미 가져온 체결과 대조해 주세요.");
    return QStringLiteral(" 다른 계좌의 매매라면 기존 기록과 파일 모두에 서로 다른 계좌 별칭을 적어 주세요.");
}
// A trade built from executions shows the number of the first one. It is not a number of the trade.
Trade unnumbered(Trade trade) {
    if (!trade.fills.isEmpty())
        trade.sourceId.clear();
    return trade;
}
// Personal columns, notes and the origin label may change between an export and
// its re-import. Only a different figure is a conflict. A shared file may leave
// a figure out, but may not introduce one the journal does not have. What the
// diary says is `stated` when it has a column of its own beside the computed result.
bool matchingFigures(const Day& stored, const Day& next, bool stated) {
    const auto same = [](const QString& value, const QString& kept) { return value.isEmpty() || value == kept; };
    return stored.currency == next.currency && stored.flowStart == next.flowStart && stored.flowEnd == next.flowEnd &&
           same(next.opening.value, stored.opening.value) && same(next.closing.value, stored.closing.value) &&
           same(next.netDeposit, stored.netDeposit) &&
           (same(next.reportedPnl, stored.reportedPnl) ||
            (next.reportedPnl == summarize(stored).profit && (!stated || stored.reportedPnl.isEmpty())));
}
// Whether the statement of an account names what an earlier one of that day left open and differs in nothing else.
bool addsFigures(const Day& next, const Day& stored) {
    bool adds = false;
    for (const auto& [value, kept] :
         {std::pair{next.opening.value, stored.opening.value}, std::pair{next.closing.value, stored.closing.value},
          std::pair{next.netDeposit, stored.netDeposit}, std::pair{next.reportedPnl, stored.reportedPnl}}) {
        if (!value.isEmpty() && !kept.isEmpty() && value != kept)
            return false;
        adds |= !value.isEmpty() && kept.isEmpty();
    }
    return adds;
}
// What still holds of a statement. Once the transfers of its day have changed, neither its deposit nor the result
// that it drew from it does.
Day standing(Day statement) {
    if (statement.outdated) {
        statement.netDeposit.clear();
        statement.reportedPnl.clear();
        statement.flowsComplete = statement.outdated = false;
    }
    return statement;
}
// The figures of a newer statement, and those of the earlier one that it does not name.
Day filledFrom(Day next, const Day& stored) {
    if (next.opening.value.isEmpty())
        next.opening = stored.opening;
    if (next.closing.value.isEmpty())
        next.closing = stored.closing;
    if (next.netDeposit.isEmpty()) {
        next.netDeposit = stored.netDeposit;
        next.flowsComplete = stored.flowsComplete;
        next.outdated = stored.outdated;
    }
    if (next.reportedPnl.isEmpty())
        next.reportedPnl = stored.reportedPnl;
    return next;
}

} // namespace

bool sensitiveColumn(const QString& name) {
    return sensitiveHeader(name);
}

QList<QPair<QString, QString>> journalFields() {
    return {{"extra", "사용자 열로 보존"},
            {"ignore", "제외"},
            {"date", "날짜"},
            {"provider", "거래소"},
            {"alias", "계좌 별칭"},
            {"market", "시장"},
            {"symbol", "종목"},
            {"side", "방향"},
            {"quantity", "수량"},
            {"opened", "진입 시각"},
            {"closed", "종료 시각"},
            {"entry", "진입가"},
            {"exit", "종료가"},
            {"cost", "비용"},
            {"costCurrency", "비용 통화"},
            {"pnl", "손익"},
            {"currency", "통화"},
            {"id", "원본 ID"},
            {"opening", "기초 평가액"},
            {"closing", "기말 평가액"},
            {"deposit", "외부 순입금"},
            {"reported", "원본 일지 손익"},
            {"zone", "기준 시간대"},
            {"filled", "체결 시각"},
            {"price", "체결가"},
            {"order", "주문 ID"},
            {"plan", "계획 준수"},
            {"memo", "메모"},
            {"tags", "태그"},
            {"strategy", "전략"},
            {"reason", "진입 이유"},
            {"target", "목표가"},
            {"stop", "손절가"},
            {"risk", "위험액"},
            {"emotion", "감정"},
            {"mistake", "실수"}};
}
namespace {
const QHash<QString, QString>& titleAliases() {
    static const auto aliases = [] {
        QHash<QString, QString> aliases;
        for (const auto& [key, label] : journalFields()) {
            aliases[normalized(key)] = key;
            aliases[normalized(label)] = key;
        }
        const QMap<QString, QStringList> synonyms{
            {"date",
             {"거래일", "일자", "일시", "기준일", "거래일자", "거래일시", "거래날짜", "매매일", "매매일자", "매매일시",
              "매매날짜", "day", "tradedate", "datetime"}},
            {"provider", {"금융사", "증권사", "exchange", "broker"}},
            {"alias", {"별칭", "accountalias"}},
            {"symbol", {"종목명", "티커", "종목코드", "코인", "심볼", "ticker", "instrument", "instId"}},
            {"side",
             {"매수매도", "구분", "매매구분", "거래구분", "포지션", "direction", "position", "positionside", "롱숏"}},
            // "Amount" is not listed: exchanges use it for the value of the trade.
            {"quantity", {"qty", "체결수량", "거래수량", "매매수량", "매수수량", "size", "fillsz"}},
            {"entry",
             {"진입가격", "진입단가", "매수가", "매수가격", "매수단가", "평균진입가", "평균매수가", "매입가",
              "매입단가", "entryprice", "avgentryprice", "openprice", "buyprice"}},
            {"exit",
             {"청산가", "청산가격", "청산단가", "매도가", "매도가격", "매도단가", "평균청산가", "평균매도가",
              "exitprice", "avgexitprice", "closeprice", "avgcloseprice", "sellprice"}},
            {"opened",
             {"진입일시", "진입일", "진입일자", "시작일시", "매수시각", "매수일시", "매수일", "매수일자", "진입시간",
              "entrytime", "entrydate", "opentime", "openedat", "buydate"}},
            {"closed",
             {"청산일시", "청산일", "청산일자", "청산시각", "매도시각", "매도일시", "매도일", "매도일자", "종료일시",
              "종료일", "종료시간", "청산시간", "exittime", "exitdate", "closetime", "closedat", "selldate"}},
            {"filled", {"체결일시", "체결시간", "filltime", "timestamp"}},
            {"price", {"체결가격", "체결단가", "거래단가", "단가", "가격", "fillpx", "filledprice"}},
            {"cost", {"수수료", "비용합계", "거래수수료", "fee", "fees", "commission"}},
            {"costCurrency", {"수수료 통화", "수수료 자산", "feeCurrency", "feeCcy", "commissionAsset"}},
            {"pnl",
             {"일손익", "매매손익", "실현손익", "일간손익", "총손익", "투자손익", "순손익", "손익금", "손익금액",
              "netpnl", "realizedpnl", "realizedprofit", "closedpnl", "closingpnl", "pl", "profit", "수익금", "수익"}},
            {"currency", {"기준통화", "ccy", "quote"}},
            {"id", {"체결번호", "거래번호", "거래id", "체결id", "tradeid", "fillid"}},
            {"order", {"ordid", "orderid", "주문번호"}},
            {"deposit", {"순입금", "순입금액", "netdeposit", "netflow"}},
            {"opening", {"기초", "기초자산", "시작잔고", "openingbalance"}},
            {"closing", {"기말", "기말자산", "마감잔고", "closingbalance"}},
            {"zone", {"timezone"}},
            {"plan", {"계획", "계획준수여부"}},
            {"memo", {"한줄메모", "노트", "비고", "복기", "코멘트", "note", "notes", "comment"}},
            {"strategy", {"매매전략", "매매기법"}},
            {"reason", {"매매이유", "매수이유", "진입근거", "매수근거"}},
            {"stop", {"손절", "stoploss"}},
            {"target", {"목표", "takeprofit"}}};
        for (auto i = synonyms.cbegin(); i != synonyms.cend(); ++i)
            for (const auto& label : i.value())
                aliases[normalized(label)] = i.key();
        return aliases;
    }();
    return aliases;
}
// Exchanges state the zone of their times in the title, as in Date(UTC) or
// Time(UTC+9), and diaries write 한국시간. Without it every time would move by
// hours, and many to another day.
QByteArray takeZone(QString& title) {
    static const QRegularExpression full(QStringLiteral(R"((?<![\w/])[A-Z]\w*(?:/[\w+-]+)+)")),
        basis(QStringLiteral(R"(\A\s*기준(?!\p{L}))"));
    static const QRegularExpression zone(
        QStringLiteral(
            R"((?<![a-z])(?:kst|(?:utc|gmt)(?:\s*([+-])\s*(\d{1,2})(?::?(\d{2}))?)?)(?![a-z0-9]))"
            R"(|(?<!\p{L})(?:(한국|서울)|(?:협정\s*)?세계)\s*(?:표준\s*)?시(?:간대?|각)?(?:(?!\p{L})|(?=\s*기준)))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto take = [&title](const QRegularExpressionMatch& found) {
        title.remove(found.capturedStart(), found.capturedLength());
        if (const auto rest = basis.match(title.mid(found.capturedStart())); rest.hasMatch())
            title.remove(found.capturedStart(), rest.capturedLength());
    };
    // Etc/GMT+5 is behind UTC and not before it.
    if (const auto found = full.match(title); found.hasMatch())
        if (const auto id = found.captured().toUtf8(); QTimeZone(id).isValid()) {
            take(found);
            return id;
        }
    const auto found = zone.match(title);
    if (!found.hasMatch())
        return {};
    take(found);
    const int minutes = found.captured(2).toInt() * 60 + found.captured(3).toInt();
    if (found.captured().startsWith('k', Qt::CaseInsensitive) || found.hasCaptured(4) ||
        (found.captured(1) == "+" && minutes == 540))
        return "Asia/Seoul";
    if (!minutes)
        return "UTC";
    const auto id = QStringLiteral("UTC%1%2:%3")
                        .arg(found.captured(1))
                        .arg(minutes / 60, 2, 10, QChar('0'))
                        .arg(minutes % 60, 2, 10, QChar('0'))
                        .toLatin1();
    return QTimeZone(id).isValid() ? id : QByteArray{};
}
// Without a name Qt would take the zone of this computer.
QTimeZone zoneWithId(const QByteArray& id) {
    return id.isEmpty() ? QTimeZone{} : QTimeZone(id);
}
// Asia/Seoul, UTC, KST or UTC+05:30 in a cell of its own.
QTimeZone zoneNamed(const QString& text) {
    auto rest = text;
    const auto stated = takeZone(rest);
    return zoneWithId(rest.trimmed().isEmpty() ? stated : text.trimmed().toUtf8());
}
// The journal field that a title names, or nothing.
QString fieldOf(QString title, QByteArray* zone = nullptr) {
    const auto stated = takeZone(title);
    if (zone)
        *zone = stated;
    // 손익(%) and 수수료(%) are no amounts.
    return title.contains('%') || title.contains(u'％') ? QString{} : titleAliases().value(normalized(title));
}
// 거래대금(원), 수수료 [KRW] and 잔고(USDT) name the unit of their amounts. Won is the usual one.
QString takeUnit(QString& title) {
    static const QRegularExpression unit(
        QStringLiteral(
            R"(\s*[(\[](?:단위\s*:?)?\s*([십백천만억]*\s*원|krw|won|₩|usd[tc]?|달러|\$|btc|eth|%|주|개|건|회)\s*[)\]]\s*\z)"),
        QRegularExpression::CaseInsensitiveOption);
    title = title.normalized(QString::NormalizationForm_KC);
    const auto found = unit.match(title);
    const auto name = found.captured(1).toLower();
    title.truncate(found.hasMatch() ? found.capturedStart() : title.size());
    static const QStringList won{"원", "krw", "won", "₩"};
    return won.contains(name) ? QString{} : name;
}
bool taxTitle(QString title) {
    static const QSet<QString> taxes{"세금", "제세금", "거래세", "증권거래세", "농특세", "tax"};
    const bool rate = takeUnit(title) == QLatin1String("%");
    return !rate && taxes.contains(normalized(title));
}
// A user column may have the name of a field, such as the fees of a day. An exported file
// marks its title. Otherwise the import would take it for that field, or find it twice.
const QString userMark = QStringLiteral(" (사용자 열)");
bool namesField(QString column) {
    while (column.endsWith(userMark))
        column.chop(userMark.size());
    return !fieldOf(column).isEmpty();
}
QString markedColumn(const QString& name) {
    return namesField(name) ? name + userMark : name;
}
QString unmarkedColumn(const QString& title) {
    return title.endsWith(userMark) && namesField(title) ? title.chopped(userMark.size()) : title;
}
// Without a direction column, "bought on" beside "sold at" still tells which way
// every trade of the file went. The entry must say it, and the closing may not say
// otherwise. A wording that is no plain title, such as an oversold entry or the
// date on which a short sale was covered, tells nothing.
QString sideFromTitles(const QStringList& titles, const QStringList& keys) {
    static const QRegularExpression bought(QStringLiteral("매수|매입|buy"));
    static const QRegularExpression sold(QStringLiteral("매도|sell"));
    bool buy = false, sell = false, stated = false;
    for (int i = 0; i < titles.size(); ++i) {
        const bool entry = keys[i] == "opened" || keys[i] == "entry";
        if ((!entry && keys[i] != "closed" && keys[i] != "exit") || fieldOf(titles[i]).isEmpty())
            continue;
        const auto title = normalized(titles[i]);
        const bool purchase = title.contains(bought), sale = title.contains(sold);
        buy |= entry ? purchase : sale;
        sell |= entry ? sale : purchase;
        stated |= entry && (purchase || sale);
    }
    return !stated || buy == sell ? QString{} : buy ? QStringLiteral("BUY") : QStringLiteral("SELL");
}
bool timeField(const QString& key) {
    return key == "date" || key == "opened" || key == "closed" || key == "filled";
}
} // namespace
bool dateCell(const QString& cell) {
    const auto time = parseTime(cell, seoul());
    return time >= midnight(QDate(2000, 1, 1)) && time < midnight(QDate(2100, 1, 1));
}
bool figureCell(const QString& cell) {
    // 12,000, 50% and 2026. 12. 26. have no letters. 12,000원 and 오후 3:05 do.
    const bool digits = std::any_of(cell.cbegin(), cell.cend(), [](QChar c) { return c.isDigit(); });
    const bool letters = std::any_of(cell.cbegin(), cell.cend(), [](QChar c) { return c.isLetter(); });
    return digits && (!letters || !readNumber(cell).isEmpty() || parseTime(cell, seoul()) > 0);
}
RowKind rowKind(const QStringList& cells) {
    RowKind row;
    QSet<QString> found;
    int label = -1; // A title of a date, until the next cell tells whether it stands beside that date.
    bool named = false;
    for (int i = 0; i < cells.size(); ++i) {
        const auto& cell = cells.at(i);
        if (cell.isEmpty())
            continue;
        const auto key = cell.at(0).isDigit() ? QString{} : fieldOf(cell);
        const bool title = !key.isEmpty() && key != "extra" && key != "ignore";
        const bool figure = !title && figureCell(cell), date = figure && dateCell(cell);
        if (label >= 0 && !date)
            row.dates.append(label);
        label = title && timeField(key) ? i : -1;
        named |= label >= 0;
        row.record |= date && !named;
        row.figures |= figure;
        if (title)
            found.insert(key);
    }
    if (label >= 0)
        row.dates.append(label);
    row.titles = int(found.size());
    return row;
}
bool otherAmounts(const QString& title, const QString& above) {
    // What statements and diaries often list and no field of the journal takes.
    static const auto amounts = [] {
        QSet<QString> names;
        for (const auto* name :
             {"금액",     "거래금액",   "거래대금", "체결금액", "체결대금", "매매금액",   "매매대금", "매수금액",
              "매수대금", "매도금액",   "매도대금", "매입금액", "매입대금", "정산금액",   "정산대금", "결제금액",
              "결제대금", "약정금액",   "약정대금", "평가금액", "평가액",   "평가손익",   "누적손익", "미실현손익",
              "수익률",   "손익률",     "승률",     "잔고",     "잔고금액", "잔고수량",   "잔액",     "예수금",
              "증거금",   "자산",       "순자산",   "총자산",   "평가자산", "총평가금액", "총평가액", "투자금",
              "투자금액", "투자원금",   "원금",     "입금",     "입금액",   "출금",       "출금액",   "입출금",
              "입출금액", "이체금액",   "세금",     "거래세",   "제세금",   "이자",       "배당금",   "거래량",
              "보유수량", "횟수",       "건수",     "거래횟수", "매매횟수", "거래건수",   "매매건수", "환율",
              "펀딩비",   "펀딩수수료", "amount",   "value",    "volume",   "turnover",   "notional", "balance",
              "equity",   "margin",     "roi",      "win rate", "tax",      "count",      "funding",  "funding fee"})
            names.insert(normalized(QString::fromUtf8(name)));
        return names;
    }();
    // The other fields are words. A note may have such a word, and be noted below one.
    static const QSet<QString> numbers{"symbol",   "quantity", "entry", "exit",    "price",   "cost",
                                       "pnl",      "id",       "order", "opening", "closing", "deposit",
                                       "reported", "target",   "stop",  "risk"};
    auto own = title, earlier = above;
    const auto unit = takeUnit(own), before = takeUnit(earlier);
    const auto field = fieldOf(own), other = fieldOf(earlier);
    return (numbers.contains(field) || amounts.contains(normalized(own))) &&
           (other.isEmpty() || numbers.contains(other)) && (unit != before || !sameTitles({earlier}, {own}));
}
bool sameTitles(const QStringList& header, const QStringList& row) {
    for (int i = 0; i < qMax(header.size(), row.size()); ++i) {
        const auto ours = header.value(i), next = row.value(i);
        QByteArray zone, nextZone;
        const auto field = fieldOf(ours, &zone);
        if (field != fieldOf(next, &nextZone) || (!field.isEmpty() && zone != nextZone))
            return false;
        if (field.isEmpty() && !next.isEmpty() && !figureCell(next) && normalized(next) != normalized(ours))
            return false;
    }
    return true;
}
QMap<QString, QByteArray> statedZones(const QStringList& titles, const QStringList& fields) {
    QMap<QString, QByteArray> zones;
    for (int i = 0; i < titles.size(); ++i) {
        auto title = titles.at(i);
        if (const auto zone = takeZone(title); !zone.isEmpty() && timeField(fields.value(i)))
            zones.insert(fields.at(i), zone);
    }
    return zones;
}
QByteArray suggestZone(const QStringList& titles, const QStringList& fields) {
    const auto stated = statedZones(titles, fields).values();
    QSet<QByteArray> zones(stated.cbegin(), stated.cend());
    // Until a column of times is chosen, any title may be about it. The time of an
    // analysis beside the times of the trades is not.
    if (std::none_of(fields.cbegin(), fields.cend(), timeField))
        for (auto title : titles)
            if (const auto zone = takeZone(title); !zone.isEmpty())
                zones.insert(zone);
    return zones.size() == 1 ? *zones.cbegin() : QByteArray("Asia/Seoul");
}
ImportMapping suggestMapping(const Sheet& sheet, const Journal& book) {
    ImportMapping result;
    const auto saved = book.mappings.value(mappingKey(sheet)).toObject();
    if (saved["fields"].toArray().size() == sheet.headers.size() && !sheet.headers.isEmpty()) {
        // Titles count as credentials that did not when this choice was saved.
        for (const auto& key : saved["fields"].toArray()) {
            const auto& title = sheet.headers.at(result.fields.size());
            result.fields.append(title.trimmed().isEmpty() || sensitiveHeader(title) ? QStringLiteral("ignore")
                                                                                     : key.toString());
        }
        result.kind = ImportMapping::Kind(saved["kind"].toInt());
        result.currency = saved["currency"].toString("KRW");
        result.zone = saved["zone"].toString("Asia/Seoul").toUtf8();
        result.includesCosts = saved["included"].toBool(true);
        return result;
    }
    // A second note stays as a user column. Which of two amounts counts is for
    // the user to decide.
    static const QStringList notes{"memo", "tags", "strategy", "reason", "emotion", "mistake"};
    for (const auto& header : sheet.headers) {
        auto key = sensitiveHeader(header) ? QStringLiteral("ignore") : fieldOf(header);
        if (key.isEmpty() || (notes.contains(key) && result.fields.contains(key)))
            key = "extra";
        result.fields.append(key);
    }
    result.zone = suggestZone(sheet.headers, result.fields);
    // Exchanges list the fee of an execution beside the amount before fees.
    result.includesCosts = !result.fields.contains("filled");
    return result;
}

qint64 parseTime(const QString& source, const QTimeZone& zone, bool date1904, bool* dayOnly) {
    if (dayOnly)
        *dayOnly = false;
    if (!zone.isValid())
        return 0;
    const auto text = source.trimmed();
    static const QRegularExpression epoch(QStringLiteral(R"(\A[0-9]{10}(?:[0-9]{3})?\z)"));
    if (epoch.match(text).hasMatch())
        return text.toLongLong() * (text.size() == 10 ? 1000 : 1);
    static const QRegularExpression serial(QStringLiteral(R"(\A[0-9]{1,6}(?:\.[0-9]+)?\z)"));
    QDate date;
    QTime time;
    if (serial.match(text).hasMatch()) {
        // In binary the last moment of a day may already be the next one.
        const auto point = text.indexOf('.');
        const int whole = text.left(point < 0 ? text.size() : point).toInt();
        const auto fraction = point < 0 ? 0. : ('0' + text.mid(point)).toDouble();
        if (!date1904 && whole == 60)
            return 0; // Excel's nonexistent 1900-02-29.
        const auto base = date1904 ? QDate(1904, 1, 1) : whole < 60 ? QDate(1899, 12, 31) : QDate(1899, 12, 30);
        date = base.addDays(whole);
        time = QTime::fromMSecsSinceStartOfDay(int(qMin(qRound64(fraction * 86400000.), LastMoment)));
        if (dayOnly)
            *dayOnly = text.toDouble() == whole;
    } else {
        // An explicit UTC offset wins. A local spreadsheet timestamp must be
        // interpreted only in the selected zone, never the PC's local zone.
        if (text.endsWith('Z', Qt::CaseInsensitive) || text.indexOf('+', 10) > 0 || text.indexOf('-', 10) > 0) {
            static const QRegularExpression fraction(QStringLiteral(R"((\.\d{3})\d{1,6}(?=\D))"));
            const auto instant = QDateTime::fromString(QString(text).replace(fraction, "\\1"), Qt::ISODateWithMs);
            if (instant.isValid() && instant.timeSpec() != Qt::LocalTime)
                return instant.toMSecsSinceEpoch();
            return 0;
        }
        // Without separators only yyyyMMdd is unambiguous. Korean sheets also
        // write 2026. 12. 26. and 오후 3:05. Digits past the millisecond are
        // dropped, as a rounded time could change the date.
        static const QRegularExpression fmt(
            QStringLiteral(R"(\A(\d{4})(?|-(\d{1,2})-(\d{1,2})|/(\d{1,2})/(\d{1,2})|\.\s?(\d{1,2})\.\s?(\d{1,2})\.?)"
                           R"(|년\s?(\d{1,2})월\s?(\d{1,2})일|(\d{2})(\d{2})))"
                           R"((?:(?:T|\s+)(?:(오전|오후)\s?)?(\d{1,2}):(\d{2})(?::(\d{2})(?:\.(\d{1,9}))?)?)?\z)"));
        const auto m = fmt.match(text);
        if (!m.hasMatch())
            return 0;
        auto hour = m.captured(5).toInt();
        if (m.hasCaptured(4)) {
            if (hour < 1 || hour > 12)
                return 0;
            hour = hour % 12 + (m.captured(4) == "오후" ? 12 : 0);
        }
        if (dayOnly)
            *dayOnly = !m.hasCaptured(5);
        date = QDate(m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).toInt());
        time = QTime(hour, m.captured(6).toInt(), m.captured(7).toInt(),
                     m.captured(8).leftJustified(3, '0', true).toInt());
    }
    const QDateTime when(date, time, zone, QDateTime::TransitionResolution::Reject);
    return date.isValid() && time.isValid() && when.isValid() ? when.toMSecsSinceEpoch() : 0;
}
QString ImportRow::label() const {
    switch (status) {
        case Status::Ready:
            return QStringLiteral("가져오기");
        case Status::Duplicate:
            return QStringLiteral("중복");
        case Status::Conflict:
            return QStringLiteral("충돌");
        case Status::Unknown:
            return QStringLiteral("확인 필요");
    }
    return {};
}

struct ImportScan::Private {
    Sheet sheet;
    const ImportMapping mapping;
    const QTimeZone zone;
    QStringList keys;
    ImportMapping::Kind kind;
    ImportPreview out;
    QHash<QString, QList<Listing>> ledgerIds; // Where the orders of the asset ledger were seen. It names no instrument.
    Listings listings;
    qsizetype earlierNames = 0; // How many names the executions of the journal had before.
    RecordedIds recorded, observedOrders;
    QHash<QString, QStringList> executions; // Of files, by their number.
    // What the journal held before this file. It is made ready in steps, as a long one would hold up the window.
    QList<Trade> earlier;
    QMap<QString, Event> ledger;
    QMap<QString, Event>::const_iterator nextEvent = ledger.cend();
    qsizetype indexed = 0;
    // Without a clock, several trades of a symbol share one date. Such a row, and
    // a row with a clock beside such a trade, is compared with the journal's trades
    // that no other row has named yet. If any is left, the whole file decides.
    RecordedTrades trades;
    QSet<QString> noted, earlierNotes, passedNotes;
    QHash<QString, QTimeZone> ownZone; // Of each time, where the titles name different ones.
    struct Candidate {
        int row = 0;
        RecordedTrade entry;
        Review review;
        bool sourceListed = false, overlaps = false;
    };
    QSet<QString> named; // Trades of the journal that some row has named.
    QHash<QString, int> repeated;
    QHash<int, int> joined; // Rows that share one merged amount, with its column.
    QList<Candidate> waiting;
    qsizetype settled = 0; // Of the rows that waited for the whole file.
    // Executions become trades one instrument at a time, or a long file would hold up the window.
    struct Instrument {
        Journal part;              // Its executions, also the earlier ones.
        QHash<QString, int> added; // The row of each execution that is new here.
    };
    QList<Instrument> instruments; // Those that are not finished.
    bool divided = false;
    QList<int> taxColumns; // Among the user columns.
    bool resultByDate = false;
    bool feeUnits = false;   // Some fee is noted in another currency than its trade.
    bool twoResults = false; // Some day names two results and no balances. The second one became a user column.
    bool clocks = false;     // Some execution time has a fraction of a day, so a whole one is midnight.
    bool done = false;
    RecordedTrade described(const Trade& trade) {
        RecordedTrade result{unnumbered(trade), listings.of(trade.provider, trade.market, trade.symbol)};
        if (!trade.fills.isEmpty()) {
            const auto time = [this](const QString& fill) {
                const auto event = out.candidate.events.constFind(fill);
                return event == out.candidate.events.cend() ? 0 : event->time;
            };
            result.first = time(trade.fills.first());
            result.last = time(trade.fills.last());
        }
        return result;
    }
    // One trade or event of the journal. Returns whether there was any left.
    bool prepare() {
        if (indexed < earlier.size()) {
            const auto entry = described(earlier.at(indexed++));
            if (kind == ImportMapping::Kind::Trades)
                recorded.insert(earlier.at(indexed - 1).sourceId, entry.listing, entry.trade.alias);
            trades.insert(entry);
            return true;
        }
        if (nextEvent == ledger.cend())
            return false;
        const auto& e = *nextEvent++;
        const auto listing = listings.of(e.provider, e.market, e.symbol);
        for (const auto& id : {e.sourceId, e.tradeRef, e.orderId})
            recorded.insert(id, listing);
        if (e.scope != PersonalScope)
            observedOrders.insert(e.orderId, listing);
        if (kind == ImportMapping::Kind::Fills && e.kind == Event::Kind::Fill) {
            executions[e.sourceId].append(e.id);
            listings.learn(e);
        }
        return true;
    }
    const QTimeZone& zoneOf(const QString& key) const {
        const auto found = ownZone.constFind(key);
        return found == ownZone.cend() ? zone : *found;
    }
    // A day has no field for its fees, and a trade none for their currency. They
    // are checked and also kept as written.
    bool userColumn(int i) const {
        return keys[i] == "extra" || (keys[i] == "costCurrency" && feeUnits) ||
               (kind == ImportMapping::Kind::Daily && (keys[i] == "cost" || keys[i] == "costCurrency"));
    }
    QString columnName(int i) const { return unmarkedColumn(sheet.headers[i].trimmed()); }
    bool inLedger(const QString& id, const Listing& listing) const {
        const auto seen = ledgerIds.constFind(id);
        return seen != ledgerIds.cend() && std::any_of(seen->cbegin(), seen->cend(), [&listing](const Listing& venue) {
                   return sameVenue(venue, listing);
               });
    }
    bool listed(const QString& id, const Listing& listing, const QString& alias = {}) const {
        return !id.isEmpty() && (inLedger(id, listing) || recorded.contains(id, listing, alias));
    }
    // The same execution in a file that writes its instrument differently.
    const Event* sameExecution(const Event& e, const Listing& listing) {
        for (const auto& id : executions.value(e.sourceId))
            if (const auto kept = out.candidate.events.constFind(id);
                kept != out.candidate.events.cend() && kept->scope == e.scope &&
                sameListing(listings.of(kept->provider, kept->market, kept->symbol), listing))
                return &*kept;
        return nullptr;
    }
    // No list of names is complete. One number beside the same time, price and quantity is one execution.
    const Event* underAnyName(const Event& e, const Listing& listing) {
        for (const auto& id : executions.value(e.sourceId))
            if (const auto kept = out.candidate.events.constFind(id);
                kept != out.candidate.events.cend() && kept->side == e.side && kept->price == e.price &&
                kept->quantity == e.quantity && sameTime(kept->time, e.time) &&
                sameVenue(listings.of(kept->provider, kept->market, kept->symbol), listing))
                return &*kept;
        return nullptr;
    }
    Private(const Sheet& input, const ImportMapping& options, const Journal& source,
            const QList<AssetRecordId>& observed, const QList<Trade>* projection)
        : sheet(input), mapping(options), zone(zoneWithId(mapping.zone)), keys(mapping.fields), kind(mapping.kind) {
        if (!zone.isValid() || keys.size() != sheet.headers.size() || sheet.rows.isEmpty() || mapping.scope.isEmpty()) {
            out.error = QStringLiteral("열 이름과 데이터 행, 기준 시간대를 확인해 주세요.");
            return;
        }
        QSet<QString> fields, supported;
        for (const auto& pair : journalFields())
            supported.insert(pair.first);
        for (int i = 0; i < keys.size(); ++i) {
            if (keys[i] == "ignore")
                continue;
            const auto title = sheet.headers[i].trimmed();
            if (sensitiveHeader(title) || title.isEmpty() || !supported.contains(keys[i])) {
                out.error = QStringLiteral("빈 제목이나 인증정보 열은 ‘제외’로 설정해 주세요.");
                return;
            }
            if (keys[i] == "extra")
                continue;
            if (fields.contains(keys[i])) {
                out.error = QStringLiteral("‘%1’ 항목에 열을 하나만 지정해 주세요.").arg(translated(keys[i]));
                return;
            }
            fields.insert(keys[i]);
        }
        if (kind == ImportMapping::Kind::Automatic) {
            if (fields.contains("filled"))
                kind = ImportMapping::Kind::Fills;
            else if (fields.contains("symbol") || fields.contains("opened") || fields.contains("closed"))
                kind = ImportMapping::Kind::Trades;
            else
                kind = ImportMapping::Kind::Daily;
        }
        auto unstored = unstoredFields(kind);
        const auto omitted = omittedFields(kind);
        if (kind == ImportMapping::Kind::Trades && fields.contains("opened"))
            unstored.append("filled");
        for (auto& key : keys)
            if (unstored.contains(key))
                key = "extra";
        for (auto it = sheet.exact.cbegin(); it != sheet.exact.cend(); ++it) {
            const auto [row, column] = it.key();
            if (timeField(keys.at(column)) && !sheet.rows.at(row).at(column).isEmpty())
                sheet.rows[row][column] = it.value();
        }
        spreadMergedCells();
        // One date per trade: the result belongs to that date.
        resultByDate = fields.contains("date") && !fields.contains("closed") && !fields.contains("filled");
        // Beside an entry time, another date may complete 09:30 or an empty cell.
        // If it completes nothing, such as a settlement date, it is a user column.
        if (kind == ImportMapping::Kind::Trades && fields.contains("opened") && fields.contains("date")) {
            const auto entry = keys.indexOf("opened"), closing = keys.indexOf("closed");
            const bool completes = std::any_of(sheet.rows.cbegin(), sheet.rows.cend(), [&](const QStringList& row) {
                const auto opened = row.value(entry).trimmed();
                return opened.isEmpty() || clockOnly(opened) || clockOnly(row.value(closing).trimmed());
            });
            if (!resultByDate && !completes)
                keys[keys.indexOf("date")] = "extra";
        }
        if (kind == ImportMapping::Kind::Trades && fields.contains("costCurrency")) {
            const auto unit = keys.indexOf("costCurrency"), settled = keys.indexOf("currency");
            feeUnits = std::any_of(sheet.rows.cbegin(), sheet.rows.cend(), [&](const QStringList& row) {
                const auto fee = row.value(unit).trimmed(), own = row.value(settled).trimmed();
                return !fee.isEmpty() &&
                       fee.compare(own.isEmpty() ? mapping.currency.trimmed() : own, Qt::CaseInsensitive);
            });
        }
        // Also of times that became user columns. What the rows below hold must not decide it.
        const auto stated = statedZones(sheet.headers, mapping.fields);
        if (const auto zones = stated.values(); QSet<QByteArray>(zones.cbegin(), zones.cend()).size() > 1)
            for (auto it = stated.cbegin(); it != stated.cend(); ++it)
                ownZone.insert(it.key(), QTimeZone(it.value()));
        QSet<QString> custom;
        for (int i = 0; i < keys.size(); ++i) {
            if (omitted.contains(keys[i]))
                out.omitted.append(sheet.headers[i].trimmed());
            if (!userColumn(i))
                continue;
            const auto name = columnName(i);
            if (custom.contains(name)) {
                out.error =
                    QStringLiteral("사용자 열 이름이 중복돼요. 하나를 제외하거나 원본의 열 이름을 바꿔 주세요.");
                return;
            }
            custom.insert(name);
            if (taxTitle(name))
                taxColumns.append(i);
        }
        if (kind == ImportMapping::Kind::Daily &&
            (!fields.contains("date") || !fields.intersects({"pnl", "reported", "opening", "closing", "deposit"}))) {
            out.error = QStringLiteral("일간 기록에는 날짜와 손익 또는 평가액·순입금 열이 필요해요.");
            return;
        }
        if (kind == ImportMapping::Kind::Trades && !fields.contains("side"))
            out.side = sideFromTitles(sheet.headers, keys);
        // One date and one price per row: it may list whole trades, or buys and
        // sells. A sale must never become an open short.
        const auto names = [&fields](const char* field) { return fields.contains(QLatin1String(field)); };
        if (kind == ImportMapping::Kind::Trades && names("price") && !names("entry") && !names("exit") &&
            !names("opened") && !names("closed")) {
            out.error = QStringLiteral("가격 열이 하나뿐이라 진입과 종료를 구분할 수 없어요. 체결 목록이면 날짜 열을 "
                                       "‘체결 시각’에, 한 행이 매매 하나라면 가격 열을 ‘진입가’나 ‘종료가’에 "
                                       "연결해 주세요.");
            return;
        }
        if (kind != ImportMapping::Kind::Daily) {
            QStringList absent;
            if (!fields.contains("symbol"))
                absent.append(translated("symbol"));
            if (!fields.contains("side") && out.side.isEmpty())
                absent.append(translated("side"));
            if (kind == ImportMapping::Kind::Fills) {
                for (const auto& field : {"filled", "price", "quantity", "provider", "id"})
                    if (!names(field))
                        absent.append(translated(field));
            } else if (!fields.contains("opened") && !fields.contains("filled") && !fields.contains("date"))
                absent.append(translated("opened"));
            if (!absent.isEmpty()) {
                out.error = QStringLiteral("‘%1’ 항목에 열을 지정해 주세요. 파일에 없으면 열을 추가한 뒤 다시 여세요.")
                                .arg(absent.join("’, ‘"));
                return;
            }
        }

        if (mapping.scope != PersonalScope && kind != ImportMapping::Kind::Daily) {
            out.error = QStringLiteral("계좌별 보완은 일간 명세서에서만 사용할 수 있어요.");
            return;
        }
        if (const auto time = keys.indexOf("filled"); time >= 0 && kind == ImportMapping::Kind::Fills)
            clocks = std::any_of(sheet.rows.cbegin(), sheet.rows.cend(), [time](const QStringList& row) {
                static const QRegularExpression fraction(QStringLiteral(R"(\A[0-9]{1,6}\.[0-9]+\z)"));
                return fraction.match(row.value(time).trimmed()).hasMatch();
            });
        out.candidate = source;
        for (const auto& record : observed)
            ledgerIds[record.id].append(listings.of(record.provider, record.market, {}));
        const auto notes = source.reviews.keys();
        earlierNotes = QSet<QString>(notes.cbegin(), notes.cend());
        ledger = source.events;
        nextEvent = ledger.cbegin();
        if (kind == ImportMapping::Kind::Trades)
            earlier = projection ? *projection : projectTrades(source);
        else if (kind == ImportMapping::Kind::Fills)
            earlier = source.trades.values();
    }
    // One date, instrument or note over several rows holds for each of them. An
    // amount over several rows may be their total and is never repeated. A cell
    // that also covers the column beside it does not say what belongs there.
    void spreadMergedCells() {
        static const QStringList shared{"date",   "opened", "closed", "filled",   "provider",     "alias",
                                        "market", "symbol", "side",   "currency", "costCurrency", "zone"};
        static const QStringList single{"quantity", "entry",   "exit",    "cost", "pnl",   "price",
                                        "opening",  "closing", "deposit", "id",   "order", "reported"};
        for (const auto& merge : std::as_const(sheet.merges)) {
            const auto text = sheet.rows.at(merge.first).at(merge.column);
            if (text.isEmpty())
                continue;
            for (int row = merge.first; row <= merge.last; ++row) {
                if (merge.last > merge.first &&
                    (single.contains(keys.at(merge.column)) || keys.at(merge.column) == "risk"))
                    joined.insert(row, merge.column);
                else
                    sheet.rows[row][merge.column] = text;
                for (int column = merge.column + 1; column <= merge.lastColumn; ++column)
                    if (single.contains(keys.at(column)) || shared.contains(keys.at(column)))
                        joined.insert(row, column);
            }
        }
    }
    ImportRow convert(int rowIndex) {
        auto& candidate = out.candidate;
        using Status = ImportRow::Status;
        const auto unknown = [](const QString& why) { return ImportRow{Status::Unknown, why, {}}; };
        if (const auto column = joined.constFind(rowIndex); column != joined.cend())
            return unknown(QStringLiteral("‘%1’ 칸이 다른 칸과 병합돼 있어요. 병합을 풀고 칸마다 값을 적어 주세요.")
                               .arg(sheet.headers.at(*column)));
        const auto& raw = sheet.rows.at(rowIndex);
        QMap<QString, QString> values, extras;
        for (int i = 0; i < keys.size(); ++i) {
            if (keys[i] == "ignore")
                continue;
            // A user column keeps an error as it is shown. A result that is not in the file cannot be kept.
            if (keys[i] == "extra" ? uncalculatedCell(raw.value(i)) : unreadableCell(raw.value(i)))
                return unknown(
                    QStringLiteral("‘%1’ 칸에 오류가 있거나 저장된 수식 결과가 없어요. 엑셀의 자동 계산을 켜고 "
                                   "저장한 뒤 다시 가져와 주세요.")
                        .arg(sheet.headers.at(i)));
            if (userColumn(i))
                extras[columnName(i)] = raw.value(i);
            if (keys[i] != "extra")
                values[keys[i]] = raw.value(i);
        }
        const auto get = [&](const QString& key) { return values.value(key).trimmed(); };
        QStringList inWon;
        for (const QString key : {"opening", "closing", "deposit", "quantity", "entry", "exit", "pnl", "reported",
                                  "cost", "price", "target", "stop", "risk"}) {
            const auto text = get(key);
            if (text.isEmpty())
                continue;
            if (nearlyZero(text))
                return unknown(QStringLiteral("%1의 계산 결과가 0에 아주 가까워요(%2). 계산 오차라면 엑셀에서 ROUND로 "
                                              "정리하고, 실제 금액이라면 값을 직접 적어 주세요.")
                                   .arg(translated(key), text));
            const auto amount = readNumber(text);
            if (amount.isEmpty() || (key == "quantity" && statesWon(text)))
                return unknown(QStringLiteral("%1에 숫자만 입력해 주세요.").arg(translated(key)));
            if (statesWon(text))
                inWon.append(key);
            values[key] = amount;
        }
        auto currency = get("currency").toUpper();
        if (currency.isEmpty())
            currency = mapping.currency.trimmed().toUpper();
        if (!validCurrency(currency))
            return unknown(QStringLiteral("기준 통화를 확인해 주세요."));
        auto feeUnit = get("costCurrency").toUpper();
        if (!feeUnit.isEmpty() && !validCurrency(feeUnit))
            return unknown(QStringLiteral("비용 통화를 확인해 주세요."));
        if (inWon.removeAll("cost")) {
            if (feeUnit.isEmpty())
                feeUnit = "KRW";
            if (feeUnit != "KRW")
                return unknown(QStringLiteral("비용에 원화 표시가 있는데 비용 통화(%1)가 달라요. 통화나 금액을 확인해 "
                                              "주세요.")
                                   .arg(feeUnit));
        }
        if (!inWon.isEmpty() && currency != "KRW")
            return unknown(QStringLiteral("%1에 원화 표시가 있는데 통화(%2)가 달라요. 통화나 금액을 확인해 주세요.")
                               .arg(translated(inWon.first()), currency));
        const bool spot = kind == ImportMapping::Kind::Fills && spotMarket(get("market"));
        if (spot || !mapping.includesCosts)
            for (const int i : std::as_const(taxColumns))
                if (const auto tax = readNumber(raw.value(i));
                    !tax.isEmpty() && tax != "0" && !out.taxes.contains(columnName(i)))
                    out.taxes.append(columnName(i));
        const bool netOfFee = mapping.includesCosts && !get("pnl").isEmpty() && !get("cost").isEmpty();
        const bool otherFee = !feeUnit.isEmpty() && feeUnit != currency && !get("cost").isEmpty() && get("cost") != "0";
        if (otherFee && (kind != ImportMapping::Kind::Fills || (netOfFee && get("pnl") != "0")))
            return unknown(QStringLiteral("비용 통화가 달라요. 기준 통화로 확인한 비용을 입력해 주세요."));
        for (const QString key : {"opened", "closed", "filled"})
            if (!get("date").isEmpty() && clockOnly(get(key)) && zoneOf(key) != zoneOf("date"))
                return unknown(QStringLiteral("‘%1’ 열과 날짜 열의 시간대가 달라요. 시각 칸에 날짜까지 적어 주세요.")
                                   .arg(sheet.headers.at(keys.indexOf(key))));
        struct Moment {
            qint64 at = 0;
            bool dayOnly = false;
            QDate date; // As it is written in its own zone. No other zone can move it.
        };
        const auto when = [&](QString key) -> Moment {
            if (get(key).isEmpty() && key == "opened")
                key = get("filled").isEmpty() ? "date" : "filled";
            auto text = get(key);
            const auto& own = zoneOf(key);
            Moment result;
            if (key != "date" && !get("date").isEmpty() && clockOnly(text)) {
                const auto base = parseTime(get("date"), own, sheet.date1904);
                if (!base)
                    return {};
                result.date = QDateTime::fromMSecsSinceEpoch(base, own).date();
                if (dayFraction(text)) {
                    const auto ms = qMin(qRound64(text.toDouble() * 86400000.), LastMoment);
                    const QDateTime at(result.date, QTime::fromMSecsSinceStartOfDay(int(ms)), own,
                                       QDateTime::TransitionResolution::Reject);
                    result.at = at.isValid() ? at.toMSecsSinceEpoch() : 0;
                    return result;
                }
                text = dateKey(result.date) + " " + text;
            }
            result.at = parseTime(text, own, sheet.date1904, &result.dayOnly);
            result.date = QDateTime::fromMSecsSinceEpoch(result.at, own).date();
            return result;
        };
        Review r;
        r.plan = reviewPlan(get("plan"));
        r.memo = values.value("memo");
        r.strategy = get("strategy");
        r.reason = get("reason");
        r.emotion = get("emotion");
        r.mistake = get("mistake");
        r.target = get("target");
        r.stop = get("stop");
        r.risk = get("risk");
        static const QRegularExpression tags("[,;#]");
        for (auto tag : get("tags").split(tags, Qt::SkipEmptyParts))
            if (!tag.trimmed().isEmpty())
                r.tags.append(tag.trimmed());
        if (!validReview(r))
            return unknown(QStringLiteral("계획 준수·메모·태그를 확인해 주세요."));
        QString net = get("pnl"), stated = get("reported");
        if (!mapping.includesCosts && kind != ImportMapping::Kind::Fills)
            for (auto* result : {&net, &stated}) {
                if (result->isEmpty())
                    continue;
                if (get("cost").isEmpty())
                    return unknown(QStringLiteral("비용 전 손익에는 비용이 필요해요. 비용이 없으면 0을 명시하세요."));
                *result = difference(*result, get("cost"));
                if (result->isEmpty())
                    return unknown(QStringLiteral("손익의 숫자 범위를 확인해 주세요."));
            }
        QString key, label = QStringLiteral("일간 기록");
        if (kind == ImportMapping::Kind::Daily) {
            // A file that KEEFI exported names the zone of a day that is no Korean one.
            const auto dayZone = get("zone").isEmpty() ? zoneOf("date") : zoneNamed(get("zone"));
            if (!dayZone.isValid())
                return unknown(QStringLiteral("기준 시간대를 확인해 주세요. Asia/Seoul이나 UTC처럼 적어 주세요."));
            const auto time = parseTime(get("date"), dayZone, sheet.date1904);
            if (time <= 0)
                return unknown(QStringLiteral("일간 기록 날짜를 확인해 주세요."));
            Day d;
            d.date = QDateTime::fromMSecsSinceEpoch(time, dayZone).date();
            d.scope = mapping.scope;
            d.currency = currency;
            d.reportedPnl = stated.isEmpty() ? net : stated;
            d.columns = extras;
            if (get("opening").isEmpty() && get("closing").isEmpty() && d.reportedPnl.isEmpty() &&
                get("deposit").isEmpty())
                return unknown(QStringLiteral("날짜 외에 일간 합계가 필요해요."));
            const auto start = d.date.startOfDay(dayZone).toMSecsSinceEpoch();
            const auto end = d.date.addDays(1).startOfDay(dayZone).toMSecsSinceEpoch();
            d.opening = {get("opening"), d.scope, currency, start, !get("opening").isEmpty()};
            d.closing = {get("closing"), d.scope, currency, end, !get("closing").isEmpty()};
            d.flowScope = d.scope;
            d.flowCurrency = currency;
            d.flowStart = start;
            d.flowEnd = end;
            d.netDeposit = get("deposit");
            d.flowsComplete = !d.netDeposit.isEmpty();
            d.source = QStringLiteral("가져온 일간 기록 · ") + QString::fromUtf8(dayZone.id());
            if (start != midnight(d.date) || end != midnight(d.date.addDays(1)))
                d.issue = QStringLiteral("원본 날짜의 시간대가 달라 한국 시각의 마감으로 계산하지 않았어요.");
            const auto summary = summarize(d);
            if (!summary.profit.isEmpty() && !net.isEmpty() && summary.profit != net)
                return {Status::Conflict, QStringLiteral("원본 손익과 기초·기말·순입금 계산이 달라요."), {}};
            if (const auto own = keys.indexOf("reported"); own >= 0 && !summary.profit.isEmpty()) {
                // An exported file names what the balances give and what the diary says. The diary may say nothing.
                d.reportedPnl = stated;
            } else if (own >= 0 && !net.isEmpty() && !stated.isEmpty() && net != stated) {
                if (d.columns.contains(columnName(own)))
                    return unknown(QStringLiteral("서로 다른 손익이 여러 열에 있어요. 하나만 남기고 나머지는 ‘제외’나 "
                                                  "사용자 열로 바꿔 주세요."));
                d.reportedPnl = net;
                d.columns.insert(columnName(own), raw.value(own));
                twoResults = true;
            }
            key = reviewKey(d.date, d.scope);
            auto& destination = mapping.scope == PersonalScope ? candidate.days : candidate.statements;
            const auto kept = destination.constFind(key);
            // A newer statement replaces one of a day whose transfers have changed since. Another one can also add
            // what the first left open. Either way, what it does not name still holds.
            const bool stored = kept != destination.cend();
            const bool renewed = stored && kept->outdated && !d.netDeposit.isEmpty();
            const bool same = stored && !renewed && matchingFigures(*kept, d, !stated.isEmpty());
            const bool added =
                stored && !renewed && !same && mapping.scope != PersonalScope && addsFigures(d, standing(*kept));
            auto valid = d; // Without what has to be confirmed again.
            if (renewed || added) {
                valid = filledFrom(d, standing(*kept));
                // Another result than the former one is no longer drawn from the former deposit.
                const bool drawnAnew = !d.reportedPnl.isEmpty() && d.reportedPnl != kept->reportedPnl;
                d = renewed || drawnAnew ? valid : filledFrom(d, *kept);
                // An empty cell says nothing. Beside figures that are only added, the rest stays as it was.
                bool other = false;
                for (auto column = kept->columns.cbegin(); column != kept->columns.cend(); ++column) {
                    auto& value = d.columns[column.key()];
                    if (value.isEmpty() || (added && !column->isEmpty())) {
                        other |= !value.isEmpty() && value != *column;
                        value = *column;
                    }
                }
                label = renewed ? QStringLiteral("입출금이 나중에 바뀐 날의 새 명세서 · 기존 명세서를 대신해요")
                        : other ? QStringLiteral("기존 명세서에 빠진 항목을 더해요 · 이미 적힌 사용자 열은 그대로 둬요")
                                : QStringLiteral("기존 명세서에 빠진 항목을 더해요");
            }
            if (const auto profit = summarize(valid).profit;
                added && !profit.isEmpty() && !valid.reportedPnl.isEmpty() && profit != valid.reportedPnl)
                return {Status::Conflict, QStringLiteral("기존 명세서와 합친 금액이 원본 손익과 달라요."), key};
            if (!validDay(d))
                return unknown(QStringLiteral("사용자 열 이름과 값의 길이를 확인해 주세요."));
            if (mapping.scope != PersonalScope) {
                if (d.flowStart != midnight(d.date) || d.flowEnd != midnight(d.date.addDays(1)))
                    return unknown(QStringLiteral("선택한 계좌의 명세서는 한국 시간의 마감 자료여야 해요."));
                // The day would show an error as soon as this statement was saved.
                auto completed = candidate.days.value(key);
                if (currency != "KRW" || (completed.date.isValid() && !completeWithStatement(completed, valid)))
                    return {Status::Conflict,
                            currency != "KRW" ? QStringLiteral("계좌별 보완은 원화 명세서만 사용할 수 있어요.")
                                              : completed.issue,
                            key};
            }
            if (same)
                return {Status::Duplicate, QStringLiteral("같은 일간 기록 · 작성한 복기 유지"), key};
            if (stored && !renewed && !added)
                return {
                    Status::Conflict,
                    QStringLiteral("같은 날짜에 다른 일간 기록이 있어요. 이 파일이 맞다면 그 날짜의 ‘복기 작성’에서 "
                                   "기존 기록을 %1 뒤 다시 가져와 주세요.")
                        .arg(mapping.scope == PersonalScope ? QStringLiteral("고치거나 지운") : QStringLiteral("지운")),
                    key};
            d.updated = QDateTime::currentMSecsSinceEpoch();
            destination.insert(key, d);
        } else if (kind == ImportMapping::Kind::Fills) {
            Event e;
            const auto filled = when("filled");
            // The order of executions decides what they open and close. A spreadsheet
            // stores midnight like a date, so the rest of the column has to tell.
            static const QRegularExpression whole(QStringLiteral(R"(\A[0-9]{1,6}\z)"));
            if (filled.at > 0 && filled.dayOnly && !(clocks && whole.match(get("filled")).hasMatch()))
                return unknown(QStringLiteral("체결에는 날짜와 시각이 모두 필요해요."));
            e.time = filled.at;
            e.scope = mapping.scope;
            e.provider = get("provider");
            e.market = get("market");
            e.sourceId = get("id");
            e.orderId = get("order");
            e.price = get("price");
            e.quantity = get("quantity");
            e.side = normalizedSide(get("side"));
            e.symbol = get("symbol");
            e.currency = currency;
            e.cost = get("cost");
            e.costCurrency = feeUnit.isEmpty() ? currency : feeUnit;
            // The amount stays as it is written. An opening row shows zero or its
            // fee, so only the grouping can tell what a row realized.
            e.amount = get("pnl");
            if (netOfFee && !otherFee)
                e.sourceType = NetOfFee;
            e.id = idFor("event", {e.scope, e.provider, e.market, e.symbol, e.sourceId});
            if (!validEvent(e))
                return unknown(
                    QStringLiteral("체결에는 거래소·종목·방향(매수나 매도)·원본 ID·시각·가격·수량이 필요해요."));
            if (candidate.events.contains(e.id)) {
                if (candidate.events[e.id] == e)
                    return {Status::Duplicate, QStringLiteral("같은 체결"), e.id};
                return {Status::Conflict, QStringLiteral("같은 체결 ID에 다른 값이 있어요."), e.id};
            }
            const auto listing = listings.of(e.provider, e.market, e.symbol);
            if (listed(e.sourceId, listing) || inLedger(e.orderId, listing) ||
                observedOrders.contains(e.orderId, listing)) {
                if (const auto* kept = sameExecution(e, listing)) {
                    auto written = *kept;
                    written.id = e.id;
                    written.provider = e.provider;
                    written.market = e.market;
                    written.symbol = e.symbol;
                    if (written == e)
                        return {Status::Duplicate, QStringLiteral("종목이나 거래소를 다르게 적은 같은 체결"), kept->id};
                }
                return {Status::Conflict, QStringLiteral("기존 원장에 같은 체결 또는 주문 식별자가 있어요."), e.id};
            }
            if (const auto* kept = underAnyName(e, listing))
                return {Status::Conflict,
                        QStringLiteral("원본 ID와 시각·가격·수량이 모두 같은 체결이 다른 종목 이름(%1)으로 있어요. "
                                       "같은 종목이라면 이름을 똑같이 적어 주세요.")
                            .arg(kept->symbol),
                        e.id};
            if (!extras.isEmpty() || !r.empty()) {
                r.columns = extras;
                r.anchors = {e.id};
                if (!validReview(r))
                    return unknown(QStringLiteral("체결의 사용자 열을 확인해 주세요."));
                // The fill was deleted with another trade, the note of its own is
                // still there. What was written last counts.
                const auto reviewId = fillTradeId(e);
                if (auto kept = candidate.reviews.constFind(reviewId); kept != candidate.reviews.cend()) {
                    r.anchors = kept->anchors;
                    if (r != *kept)
                        passedNotes.insert(e.id);
                } else {
                    candidate.reviews.insert(reviewId, r);
                    noted.insert(reviewId);
                }
            }
            candidate.events.insert(e.id, e);
            recorded.insert(e.sourceId, listing);
            executions[e.sourceId].append(e.id);
            listings.learn(e);
            out.unpriced |= !spot && !keys.contains("pnl");
            return {Status::Ready, QStringLiteral("원본 체결"), e.id};
        } else {
            Trade t;
            t.scope = mapping.scope;
            t.provider = get("provider");
            t.alias = get("alias");
            t.market = get("market");
            if (t.provider.isEmpty())
                t.provider = QStringLiteral("가져온 기록");
            t.sourceId = get("id");
            t.currency = currency;
            t.symbol = get("symbol");
            t.side = out.side.isEmpty() ? normalizedSide(get("side")) : out.side;
            const auto opened = when("opened");
            t.openedDay = opened.at > 0 && opened.dayOnly;
            t.opened = t.openedDay ? midnight(opened.date) : opened.at;
            if (!get("closed").isEmpty()) {
                const auto closed = when("closed");
                if (closed.at <= 0)
                    return unknown(QStringLiteral("종료 시각을 확인해 주세요."));
                t.closedDay = closed.dayOnly;
                t.closed = t.closedDay ? midnight(closed.date) : closed.at;
            } else if (resultByDate && !net.isEmpty()) {
                // Sheets that calculate the result show 0 for a position that is still open.
                if (get("pnl") == "0" && get("exit").isEmpty())
                    return unknown(QStringLiteral("종료가와 종료일이 없는 손익 0은 아직 보유 중인지 알 수 없어요. "
                                                  "종료일을 적거나 손익 칸을 비워 주세요."));
                const auto date = when("date");
                t.closedDay = date.at > 0;
                t.closed = date.at <= 0 ? 0 : midnight(date.dayOnly ? date.date : dayOf(date.at));
            }
            t.quantity = get("quantity");
            t.entryPrice = get("entry");
            t.exitPrice = get("exit");
            t.cost = get("cost");
            t.pnl = net;
            t.columns = extras;
            QStringList identity{t.scope, t.provider, t.market, t.symbol};
            if (!t.sourceId.isEmpty())
                identity << "source" << t.sourceId;
            else
                identity << "times" << t.alias << t.side << QString::number(t.opened) << QString::number(t.closed);
            if (t.openedDay && t.sourceId.isEmpty()) {
                identity << t.currency << t.quantity << t.entryPrice << t.exitPrice << t.cost << t.pnl;
                identity << QString::number(++repeated[idFor("row", identity)]);
            }
            t.id = idFor("trade", identity);
            // Every account may count its trades from one.
            if (const auto kept = candidate.trades.constFind(t.id); !t.sourceId.isEmpty() && !t.alias.isEmpty() &&
                                                                    kept != candidate.trades.cend() &&
                                                                    !kept->alias.isEmpty() && kept->alias != t.alias)
                t.id = idFor("trade", identity << t.alias);
            QString invalid;
            if (!validTrade(t, &invalid))
                return unknown(invalid);
            Candidate row{rowIndex, described(t), r};
            row.sourceListed = listed(t.sourceId, row.entry.listing, t.alias);
            row.overlaps = row.sourceListed || listed(get("order"), row.entry.listing);
            if (const auto placed = place(row, false))
                return *placed;
            waiting.append(std::move(row));
            return unknown({});
        }
        if (!r.empty() && !candidate.reviews.contains(key))
            candidate.reviews.insert(key, r);
        return {Status::Ready, label, key};
    }
    std::optional<ImportRow> alreadyKept(const Trade& t) {
        const auto found = out.candidate.trades.constFind(t.id);
        // Rows with neither a clock nor a source number are only counted, so an
        // equal number does not mean the same trade. Another row may have named it.
        if (found == out.candidate.trades.cend() || (t.openedDay && t.sourceId.isEmpty() && named.contains(t.id)))
            return {};
        named.insert(t.id);
        const bool start = t.openedDay ? dayOf(found->opened) == dayOf(t.opened) : found->opened == t.opened;
        if (found->side == t.side && start && matchingFigures(*found, t))
            return ImportRow{ImportRow::Status::Duplicate, QStringLiteral("이미 가져온 매매 · 작성한 복기 유지"), t.id};
        return ImportRow{ImportRow::Status::Conflict,
                         QStringLiteral("같은 매매에 다른 값이 있어요. 기존 기록을 유지합니다."), t.id};
    }
    ImportRow keep(Trade t, const Review& r) {
        auto& candidate = out.candidate;
        while (candidate.trades.contains(t.id))
            t.id = idFor("trade", {t.id}); // The count began again after a trade was deleted.
        candidate.trades.insert(t.id, t);
        if (!t.openedDay)
            trades.insert(described(t), true);
        out.dateOnly += t.openedDay || t.closedDay;
        if (!r.empty() && !candidate.reviews.contains(t.id))
            candidate.reviews.insert(t.id, r);
        return {ImportRow::Status::Ready, QStringLiteral("매매일지"), t.id};
    }
    // The same moment and instrument. A file can contain thousands of fills with
    // one coarse time. New explicit IDs cannot duplicate different explicit IDs.
    // Only scan records whose sharing format might have omitted the ID.
    std::optional<ImportRow> atSameMoment(const RecordedTrade& t, bool sourceListed) {
        const auto peers = trades.sameMoment(t, !t.trade.sourceId.isEmpty() && !sourceListed);
        if (peers.isEmpty())
            return {};
        const auto& peer = peers.first()->trade;
        const bool equal = peers.size() == 1 && matchingFigures(t.trade, peer);
        if (equal || settles(t, *peers.first()))
            named.insert(peer.id);
        if (!equal)
            return ImportRow{ImportRow::Status::Conflict,
                             QStringLiteral("같은 시각과 종목의 매매가 있어요. 원본 ID와 금액을 대조해 주세요."),
                             t.trade.id};
        return ImportRow{ImportRow::Status::Duplicate,
                         QStringLiteral("같은 시각·종목·수량과 금액의 매매 · 기존 복기 유지"), peer.id};
    }
    // A corrected row looks like another trade of that date. It is one only if the
    // rest of the file named every trade the journal already had there. Until the
    // whole file `isRead`, such a row gets no answer.
    std::optional<ImportRow> place(const Candidate& row, bool isRead) {
        using Status = ImportRow::Status;
        const auto& t = row.entry.trade;
        if (const auto kept = alreadyKept(t))
            return kept;
        if (!t.openedDay)
            if (const auto same = atSameMoment(row.entry, row.sourceListed))
                return same;
        if (const auto* other = trades.onDate(row.entry, named, true)) {
            named.insert(other->trade.id);
            if (t.openedDay)
                return ImportRow{Status::Duplicate,
                                 QStringLiteral("같은 날짜·종목·수량과 금액의 매매 · 기존 복기 유지"), other->trade.id};
            return ImportRow{Status::Conflict,
                             QStringLiteral("시각 없이 기록한 같은 매매가 있어요. 기존 기록을 확인해 주세요."), t.id};
        }
        if (row.overlaps)
            return ImportRow{Status::Conflict, QStringLiteral("원장과 겹치는 거래예요. 원본 체결을 확인해 주세요."),
                             t.id};
        if (const auto* other = trades.overlapping(row.entry)) {
            if (settles(row.entry, *other))
                named.insert(other->trade.id);
            const bool here = row.entry.listing.exchange.isEmpty(), there = other->listing.exchange.isEmpty();
            return ImportRow{
                Status::Conflict,
                QStringLiteral("시각이 겹치는 같은 종목의 매매가 있어요.") +
                    (!here && !there ? otherwiseWrite(t, other->trade, false)
                     : !there ? QStringLiteral(" 다른 거래소의 매매라면 거래소 열을 추가해 주세요.")
                     : !here ? QStringLiteral(" 다른 거래소의 매매라면 기존 기록에 거래소를 적어 주세요.")
                             : QStringLiteral(" 다른 거래소의 매매라면 기존 기록과 파일 모두에 거래소를 적어 주세요.")),
                t.id};
        }
        // Every account may count its trades from one. The account may also have been renamed since that trade was
        // imported, and this file may write the rest differently.
        if (const auto* other = trades.inAnotherAccount(row.entry, named)) {
            if (!isRead)
                return {};
            return ImportRow{
                Status::Conflict,
                QStringLiteral("원본 ID와 진입 날짜가 같은 매매가 다른 계좌 별칭(%1)으로 있어요. 별도 매매라면 "
                               "원본 ID 열을 ‘제외’로 바꿔 주세요.")
                    .arg(other->trade.alias),
                t.id};
        }
        const auto* dated = trades.onDate(row.entry, named, false);
        const auto* corrected = dated ? nullptr : trades.sameResult(row.entry, named);
        const auto* perhaps = dated || corrected ? nullptr : trades.perhapsOverlapping(row.entry, named);
        const auto* renamed = dated || corrected || perhaps ? nullptr : trades.underAnyName(row.entry, named);
        if (!dated && !corrected && !perhaps && !renamed)
            return keep(t, row.review);
        if (!isRead)
            return {};
        if (renamed)
            return ImportRow{
                Status::Conflict,
                QStringLiteral("진입·종료 시점과 수량·가격이 모두 같은 매매가 다른 종목 이름(%1)으로 있어요. 같은 "
                               "종목이라면 이름을 똑같이 적어 주세요.")
                        .arg(renamed->trade.symbol) +
                    otherwiseWrite(t, renamed->trade, false),
                t.id};
        if (perhaps)
            return ImportRow{Status::Conflict,
                             QStringLiteral("날짜만 적힌 매매라 이미 기록한 체결과 같은지 알 수 없어요. 시각을 적은 "
                                            "뒤 다시 가져와 주세요."),
                             t.id};
        if (corrected)
            return ImportRow{
                Status::Conflict,
                QStringLiteral("종료 시각과 금액이 같고 진입 시각만 다른 매매가 있어요. 진입 시각을 바로잡은 "
                               "것이라면 기존 기록을 고쳐 주세요.") +
                    otherwiseWrite(t, corrected->trade, false),
                t.id};
        return ImportRow{Status::Conflict,
                         t.openedDay ? QStringLiteral("같은 날짜와 종목에 금액이 다른 매매가 있어요.") +
                                           otherwiseWrite(t, dated->trade, true)
                                     : withoutClock,
                         t.id};
    }
    void answer(int row, ImportRow result) {
        --tally(out.rows.at(row).status);
        ++tally(result.status);
        out.rows[row] = std::move(result);
    }
    // Only a journal with trades that were written down as a whole, or a new note, needs them grouped here.
    void listInstruments() {
        const auto& book = out.candidate;
        divided = true;
        if (kind != ImportMapping::Kind::Fills || (book.trades.isEmpty() && noted.isEmpty()))
            return;
        const auto name = [this](const Event& e) { return listings.instrument(e); };
        QHash<QString, int> places;
        for (int i = 0; i < out.rows.size(); ++i) {
            if (out.rows.at(i).status != ImportRow::Status::Ready)
                continue;
            const auto event = book.events.value(out.rows.at(i).key);
            auto place = places.constFind(name(event));
            if (place == places.cend()) {
                place = places.insert(name(event), int(instruments.size()));
                instruments.emplaceBack();
            }
            instruments[*place].added.insert(event.id, i);
        }
        for (const auto& event : book.events)
            if (const int place = event.scope == mapping.scope ? places.value(name(event), -1) : -1; place >= 0)
                instruments[place].part.events.insert(event.id, event);
    }
    // Returns whether the instrument is finished. Else the rest has to be grouped again.
    bool settleInstrument(Instrument& instrument) {
        const auto trades = projectTrades(instrument.part);
        if (!out.candidate.trades.isEmpty() && withdrawRecorded(instrument, trades))
            return instrument.added.isEmpty();
        attachNotes(trades);
        return true;
    }
    // The journal may hold a trade as a whole, such as one from a shared file or a
    // diary. Its executions are not counted beside it, nor are those that a turned
    // position ties to it. Returns whether there were any.
    bool withdrawRecorded(Instrument& instrument, const QList<Trade>& trades) {
        using Status = ImportRow::Status;
        auto& book = out.candidate;
        auto& added = instrument.added;
        QList<Trade> built;
        QHash<QString, QList<int>> holders;
        for (const auto& trade : trades) {
            bool fresh = false;
            for (const auto& fill : trade.fills)
                if (added.contains(fill)) {
                    holders[fill].append(int(built.size()));
                    fresh = true;
                }
            if (fresh)
                built.append(trade);
        }
        QList<int> found;
        QList<ImportRow> answers(built.size());
        for (const bool rest : {false, true}) // Equal trades take their dates before others do.
            for (int i = 0; i < built.size(); ++i)
                if (answers.at(i).status == Status::Unknown)
                    if (const auto row = counterpart(built.at(i), rest)) {
                        answers[i] = *row;
                        found.append(i);
                    }
        for (qsizetype at = 0; at < found.size(); ++at)
            for (const auto& fill : built.at(found.at(at)).fills)
                for (const int next : holders.value(fill))
                    if (answers.at(next).status == Status::Unknown) {
                        answers[next] = {Status::Conflict,
                                         QStringLiteral("이미 기록한 매매와 이어진 체결이에요. 그 매매를 지우면 함께 "
                                                        "가져올 수 있어요."),
                                         {}};
                        found.append(next);
                    }
        for (const auto status : {Status::Conflict, Status::Duplicate})
            for (const int i : std::as_const(found)) {
                if (answers.at(i).status != status)
                    continue;
                for (const auto& fill : built.at(i).fills) {
                    const auto row = added.constFind(fill);
                    if (row == added.cend())
                        continue;
                    answer(*row, {status, answers.at(i).reason, fill});
                    added.erase(row);
                    instrument.part.events.remove(fill);
                    if (const auto note = fillTradeId(book.events.take(fill)); noted.remove(note))
                        book.reviews.remove(note);
                    passedNotes.remove(fill);
                }
            }
        return !found.isEmpty();
    }
    // The recorded trade that these executions make up. A date alone may stand for
    // another trade of that day, so the `rest` waits until all equal ones are found.
    std::optional<ImportRow> counterpart(const Trade& built, bool rest) {
        using Status = ImportRow::Status;
        const auto t = described(built);
        const ImportRow differs{Status::Conflict,
                                QStringLiteral("이미 기록한 매매의 체결이에요. 체결로 바꾸려면 그 매매를 지운 뒤 다시 "
                                               "가져와 주세요."),
                                {}};
        const ImportRow equal{Status::Duplicate, QStringLiteral("이미 기록한 매매의 체결 · 기존 복기 유지"), {}};
        if (rest) {
            if (trades.onDate(t, named, false) || trades.perhapsOverlapping(t, named))
                return ImportRow{Status::Conflict, withoutClock, {}};
            if (const auto* renamed = trades.underAnyName(t, named))
                return ImportRow{
                    Status::Conflict,
                    QStringLiteral("진입·종료 시점과 수량·가격이 모두 같은 매매를 다른 종목 이름(%1)으로 기록했어요. "
                                   "같은 종목이라면 이름을 똑같이 적어 주세요.")
                        .arg(renamed->trade.symbol),
                    {}};
            return {};
        }
        for (const auto& fill : t.trade.fills) {
            const auto event = out.candidate.events.value(fill);
            for (const auto& id : {event.sourceId, event.tradeRef, event.orderId})
                if (const auto* other = trades.numbered(id, listings.of(event.provider, event.market, event.symbol))) {
                    const bool same = other->trade.opened == t.trade.opened && other->trade.side == t.trade.side &&
                                      matchingFigures(other->trade, t.trade);
                    if (same || settles(t, *other))
                        named.insert(other->trade.id);
                    return same ? equal : differs;
                }
        }
        if (const auto same = atSameMoment(t, true))
            return same->status == Status::Duplicate ? equal : differs;
        if (const auto* other = trades.onDate(t, named, true)) {
            named.insert(other->trade.id);
            return equal;
        }
        if (const auto* other = trades.overlapping(t)) {
            if (settles(t, *other))
                named.insert(other->trade.id);
            if (!t.listing.exchange.isEmpty() && !other->listing.exchange.isEmpty())
                return differs;
            return ImportRow{Status::Conflict,
                             QStringLiteral("기록한 매매와 시각이 겹치는 체결이에요. 다른 거래소의 체결이라면 기록과 "
                                            "파일에 거래소를 적은 뒤 다시 가져와 주세요."),
                             {}};
        }
        return {};
    }
    int& tally(ImportRow::Status status) {
        switch (status) {
            case ImportRow::Status::Ready:
                return out.ready;
            case ImportRow::Status::Duplicate:
                return out.duplicates;
            case ImportRow::Status::Conflict:
                return out.conflicts;
            case ImportRow::Status::Unknown:
                break;
        }
        return out.unknown;
    }
    // A note may be written on any execution. Attach it to the trade that holds
    // the execution, in order. A trade that was already reviewed takes only the
    // user columns of a later execution, such as its amount, beside the earlier ones.
    void attachNotes(const QList<Trade>& trades) {
        auto& book = out.candidate;
        QSet<QString> tradeIds;
        for (const auto& trade : trades)
            tradeIds.insert(trade.id);
        const auto join = [](QString& kept, const QString& next, const QString& separator) {
            if (!next.isEmpty() && !(separator + kept + separator).contains(separator + next + separator))
                kept = kept.isEmpty() ? next : kept + separator + next;
        };
        const auto differs = [](const QString& kept, const QString& next) {
            return !kept.isEmpty() && !next.isEmpty() && kept != next;
        };
        for (const auto& trade : trades) {
            const bool reviewed = earlierNotes.contains(trade.id);
            auto review = book.reviews.value(trade.id);
            QStringList merged;
            for (const auto& fill : trade.fills) {
                const auto key = fillTradeId(book.events.value(fill));
                if (!noted.contains(key) || tradeIds.contains(key) || merged.contains(key))
                    continue;
                const auto next = book.reviews.value(key);
                auto written = next;
                written.columns.clear();
                if (reviewed && !written.empty())
                    continue;
                // Only one plan or price level fits a trade. Leave a note that
                // disagrees unlinked so that nothing written is dropped.
                if (differs(review.plan, next.plan) || differs(review.target, next.target) ||
                    differs(review.stop, next.stop) || differs(review.risk, next.risk))
                    continue;
                auto joined = review;
                join(joined.memo, next.memo, "\n");
                join(joined.strategy, next.strategy, " / ");
                join(joined.reason, next.reason, " / ");
                join(joined.emotion, next.emotion, " / ");
                join(joined.mistake, next.mistake, " / ");
                if (joined.plan.isEmpty())
                    joined.plan = next.plan;
                if (joined.target.isEmpty())
                    joined.target = next.target;
                if (joined.stop.isEmpty())
                    joined.stop = next.stop;
                if (joined.risk.isEmpty())
                    joined.risk = next.risk;
                for (const auto& tag : next.tags)
                    if (!joined.tags.contains(tag))
                        joined.tags.append(tag);
                for (auto it = next.columns.cbegin(); it != next.columns.cend(); ++it)
                    join(joined.columns[it.key()], it.value(), " / ");
                joined.anchors.append(next.anchors);
                if (!validReview(joined))
                    break;
                review = std::move(joined);
                merged.append(key);
            }
            if (merged.isEmpty())
                continue;
            for (const auto& key : std::as_const(merged))
                book.reviews.remove(key);
            book.reviews.insert(trade.id, review);
        }
    }
    bool advance(int limit) {
        if (done || !out.error.isEmpty()) {
            done = true;
            return true;
        }
        const auto size = sheet.rows.size();
        QElapsedTimer timer;
        timer.start();
        int taken = 0, prepared = 0;
        const auto pause = [&] {
            if (taken && (taken >= limit || (size > 32 && timer.elapsed() >= 10)))
                return true;
            ++taken;
            return false;
        };
        // Hardly any step of this takes long. Only the time counts, and only for a journal with many of them.
        while (prepare())
            if (++prepared % 64 == 0 && earlier.size() + ledger.size() > 1000 && timer.elapsed() >= 10)
                return false;
        if (out.rows.isEmpty())
            earlierNames = listings.learned();
        while (out.rows.size() < size) {
            if (pause())
                return false;
            out.rows.append(convert(int(out.rows.size())));
            ++tally(out.rows.last().status);
        }
        for (; settled < waiting.size(); ++settled) {
            if (pause())
                return false;
            const auto& row = waiting.at(settled);
            answer(row.row, *place(row, true));
        }
        if (!divided)
            listInstruments();
        while (!instruments.isEmpty()) {
            if (pause())
                return false;
            if (settleInstrument(instruments.first()))
                instruments.removeFirst();
        }
        out.keptNotes = int(passedNotes.size());
        out.apart = listings.unclear(earlierNames);
        auto& candidate = out.candidate;
        if (out.ready) {
            for (int i = 0; i < keys.size(); ++i) {
                if ((userColumn(i) || (twoResults && keys[i] == "reported")) &&
                    !candidate.columns.contains(columnName(i)))
                    candidate.columns.append(columnName(i));
            }
            candidate.mappings.insert(mappingKey(sheet), saveMapping(mapping));
        }

        done = true;
        return true;
    }
};

ImportScan::ImportScan(const Sheet& sheet, const ImportMapping& mapping, const Journal& source,
                       const QList<AssetRecordId>& ledgerIds, const QList<Trade>* projection)
    : d_(std::make_unique<Private>(sheet, mapping, source, ledgerIds, projection)) {}
ImportScan::~ImportScan() = default;
bool ImportScan::advance(int rows) {
    return d_->advance(rows);
}
int ImportScan::processed() const {
    return int(d_->out.rows.size() - d_->waiting.size() + d_->settled);
}
int ImportScan::total() const {
    return int(d_->sheet.rows.size());
}
ImportPreview ImportScan::takeResult() {
    if (!d_->done) {
        ImportPreview pending;
        pending.error = QStringLiteral("파일 검사가 끝난 뒤 가져올 수 있어요.");
        return pending;
    }
    return std::move(d_->out);
}
ImportPreview previewImport(const Sheet& sheet, const ImportMapping& mapping, const Journal& source,
                            const QList<AssetRecordId>& ledgerIds) {
    ImportScan scan(sheet, mapping, source, ledgerIds);
    // Non-interactive consumers use the same validation and identity rules.
    while (!scan.advance(512)) {
    }
    return scan.takeResult();
}

namespace {
const QStringList noteFields{"plan",   "memo", "tags", "strategy", "reason",
                             "target", "stop", "risk", "emotion",  "mistake"};
QStringList noteValues(const Review& r) {
    return {r.plan, r.memo, r.tags.join(", "), r.strategy, r.reason, r.target, r.stop, r.risk, r.emotion, r.mistake};
}
// The user columns that some exported record or its note has, in the order of the journal.
QStringList columnsIn(const Journal& book, const QList<QMap<QString, QString>>& records) {
    QSet<QString> used;
    for (const auto& columns : records)
        for (auto it = columns.cbegin(); it != columns.cend(); ++it)
            used.insert(it.key());
    QStringList result;
    for (const auto& name : book.columns)
        if (used.remove(name))
            result.append(name);
    auto rest = used.values();
    rest.sort();
    return result + rest;
}
// The zone in which a day from a file begins and ends, or nothing for a Korean day.
QByteArray otherZone(const Day& day) {
    const auto spans = [&day](const QTimeZone& zone) {
        return zone.isValid() && day.date.startOfDay(zone).toMSecsSinceEpoch() == day.flowStart &&
               day.date.addDays(1).startOfDay(zone).toMSecsSinceEpoch() == day.flowEnd;
    };
    if (!day.date.isValid() || !day.flowStart || spans(seoul()))
        return {};
    const QTimeZone named(day.source.section(QStringLiteral(" · "), -1).toUtf8());
    const QTimeZone fixed(int((day.date.startOfDay(QTimeZone::utc()).toMSecsSinceEpoch() - day.flowStart) / 1000));
    return spans(named) ? named.id() : spans(fixed) ? fixed.id() : QByteArray{};
}
} // namespace
Sheet exportTrades(const QList<Trade>& trades, const Journal& book, bool aliases, bool notes) {
    Sheet sheet;
    sheet.name = QStringLiteral("매매일지");
    QStringList fields{"provider", "market", "symbol", "side", "quantity", "opened",
                       "closed",   "entry",  "exit",   "cost", "pnl",      "currency"};
    if (aliases)
        fields << "alias";
    if (notes)
        fields << noteFields;
    for (const auto& key : fields)
        sheet.headers.append(translated(key));
    QStringList extras;
    if (notes) {
        QList<QMap<QString, QString>> records;
        for (const auto& t : trades)
            records << t.columns << linkedReview(book, t).columns;
        extras = columnsIn(book, records);
    }
    for (const auto& name : std::as_const(extras))
        sheet.headers.append(markedColumn(name));
    const auto moment = [](qint64 time, bool dayOnly) { return dayOnly ? dateKey(dayOf(time)) : iso(time); };
    for (const auto& t : trades) {
        QStringList row{t.provider,
                        t.market,
                        t.symbol,
                        t.side,
                        t.quantity,
                        moment(t.opened, t.openedDay),
                        moment(t.closed, t.closedDay),
                        t.entryPrice,
                        t.exitPrice,
                        t.cost,
                        t.pnl,
                        t.currency};
        if (aliases)
            row.append(t.alias);
        if (notes) {
            const auto r = linkedReview(book, t);
            row << noteValues(r);
            for (const auto& key : extras)
                row.append(r.columns.value(key, t.columns.value(key)));
        }
        sheet.rows.append(row);
    }
    return sheet;
}
bool withheld(const Day& day) {
    const auto shown = summarize(day);
    const auto left = [](const QString& value, const QString& kept) { return value.isEmpty() && !kept.isEmpty(); };
    return otherZone(day).isEmpty() && (left(shown.opening, day.opening.value) ||
                                        left(shown.closing, day.closing.value) || left(shown.deposit, day.netDeposit));
}
QString zoneColumn() {
    return translated("zone");
}
Sheet exportDays(const QList<Day>& days, const Journal& book, bool notes) {
    Sheet sheet;
    sheet.name = QStringLiteral("일간 기록");
    // A day of another zone is no Korean closing, but the file it came from had its
    // figures. They are given back together with that zone.
    const bool zones = std::any_of(days.cbegin(), days.cend(), [](const Day& d) { return !otherZone(d).isEmpty(); });
    QStringList fields{"date", "opening", "closing", "deposit", "pnl", "currency"};
    if (zones)
        fields << "zone";
    // The diary may state another result than its balances give, as its owner can correct
    // either of them alone, or none at all. Then the file names both. It also does so when
    // the report withholds its own result, or when a statement drew its result from a deposit
    // that no longer holds. Neither may pass for the result of the day.
    const auto apart = [](Day day) {
        const bool doubtful = day.disputed;
        day.disputed = false; // What its own figures give, whatever the days beside it say.
        const auto profit = summarize(day).profit;
        if (day.reportedPnl.isEmpty())
            return !profit.isEmpty() && day.scope == PersonalScope; // An account has no diary.
        return profit.isEmpty() ? day.outdated : doubtful || day.reportedPnl != profit;
    };
    const bool reported = std::any_of(days.cbegin(), days.cend(), apart);
    if (reported)
        fields << "reported";
    QSet<QString> written{"memo"};
    QStringList extras;
    if (notes) {
        QList<QMap<QString, QString>> records;
        for (const auto& day : days) {
            const auto review = book.reviews.value(reviewKey(day.date, day.scope));
            const auto values = noteValues(review);
            for (qsizetype i = 0; i < values.size(); ++i)
                if (!values.at(i).isEmpty())
                    written.insert(noteFields.at(i));
            records << day.columns << review.columns;
        }
        extras = columnsIn(book, records);
        for (const auto& field : noteFields)
            if (written.contains(field))
                fields << field;
    }
    for (const auto& field : std::as_const(fields))
        sheet.headers.append(translated(field));
    for (const auto& name : std::as_const(extras))
        sheet.headers.append(markedColumn(name));
    for (const auto& day : days) {
        const auto summary = summarize(day);
        const auto zone = otherZone(day);
        const bool korean = zone.isEmpty();
        QStringList row{dateKey(day.date),
                        korean ? summary.opening : day.opening.value,
                        korean ? summary.closing : day.closing.value,
                        korean ? summary.deposit : day.netDeposit,
                        summary.profit.isEmpty() && !apart(day) ? day.reportedPnl : summary.profit,
                        day.currency};
        if (zones)
            row << QString::fromUtf8(korean ? seoul().id() : zone);
        if (reported)
            row << day.reportedPnl;
        if (notes) {
            const auto r = book.reviews.value(reviewKey(day.date, day.scope));
            const auto values = noteValues(r);
            for (qsizetype i = 0; i < values.size(); ++i)
                if (written.contains(noteFields.at(i)))
                    row << values.at(i);
            for (const auto& name : std::as_const(extras))
                row << r.columns.value(name, day.columns.value(name));
        }
        sheet.rows.append(row);
    }
    return sheet;
}
} // namespace keefi::report
