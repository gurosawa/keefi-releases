#include "keefi/KeefiTheme.h"
#include "keefi/ReportPage.h"
#include "keefi/ReportStore.h"
#include "keefi/ReviewAssist.h"
#include "keefi/ReviewPanel.h"
#include "keefi/Vault.h"

#include <QCalendarWidget>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QTabWidget>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
using namespace keefi;
using namespace keefi::report;
namespace {
const QDate day(2026, 12, 26);
const auto password = QStringLiteral("Fake AI Review! 2026");
const auto confidential = QStringLiteral("FAKE_NEVER_INCLUDE_");
Journal synthetic() {
    Journal book;
    Trade t;
    t.id = "trade/FAKE_NEVER_INCLUDE_ID";
    t.provider = confidential + "PROVIDER";
    t.scope = PersonalScope;
    t.currency = "KRW";
    t.side = "BUY";
    t.market = confidential + "MARKET";
    t.alias = confidential + "ACCOUNT";
    t.symbol = confidential + "SYMBOL";
    t.sourceId = confidential + "ORDER";
    t.quantity = "2";
    t.opened = midnight(day) + 1000;
    t.closed = t.opened + 120000;
    t.cost = "350";
    t.pnl = "48000";
    t.columns["custom"] = confidential + "COLUMN";
    book.trades[t.id] = t;
    auto& note = book.reviews[t.id];
    note.memo = confidential + "MEMO";
    note.photo = confidential.toUtf8() + "PHOTO";
    note.reason = confidential + "ENTRY";
    note.strategy = confidential + "AUTH";
    note.mistake = confidential + "SEED";
    note.emotion = confidential + "KEY";
    note.plan = "계획대로";
    note.tags = {confidential + "TAG"};
    note.draft = confidential + "AI_DRAFT";
    return book;
}
template <class T>
T* find(QObject& parent, const char* name) {
    auto* obj = parent.findChild<T*>(name);
    if (!obj)
        qFatal("No %s", name);
    return obj;
}
void click(QObject& parent, const char* name) {
    find<QPushButton>(parent, name)->click();
}
QString shownTable(const QTableView* table) {
    const auto* model = table->model();
    if (!model->rowCount())
        return {};
    QStringList headers, lines;
    for (int i = 0; i < model->columnCount(); ++i)
        headers.append(model->headerData(i, Qt::Horizontal).toString());
    lines.append(headers.join('\t'));
    for (int row = 0; row < model->rowCount(); ++row) {
        QStringList values;
        for (int col = 0; col < model->columnCount(); ++col)
            values.append(model->data(model->index(row, col)).toString());
        lines.append(values.join('\t'));
    }
    return lines.join('\n');
}
void flush() {
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}
} // namespace
class ReportAiTest : public QObject {
    Q_OBJECT
  private slots:
    void everyTemplateKeepsGuardrails() {
        const auto recipes = promptTemplates();
        QVERIFY(recipes.size() >= 7);
        QSet<QString> ids;
        for (const auto& item : recipes) {
            QVERIFY(!ids.contains(item.key));
            ids.insert(item.key);
            QString why;
            const auto prompt = composePrompt(item.text, &why);
            QVERIFY2(!prompt.isEmpty(), qPrintable(item.key + " · " + why));
            QVERIFY(prompt.contains("누락") && prompt.contains("소표본") && prompt.contains("중복 합산"));
            QVERIFY(!prompt.contains(confidential));
        }
        for (const auto& invalid : QStringList{"API KEY = fake",
                                               "secret: fake",
                                               "private_key=demo",
                                               "seed phrase example",
                                               "fakeKeyValueThatLooksLikeASecret00112233",
                                               "계좌번호 12345678",
                                               "가상 시드 문구를 여기에 적어",
                                               "one two three four five six seven eight nine ten eleven twelve",
                                               "하늘 바다 구름 강아지 소나무 돋보기 이야기 도화지 파랑 사과 모래 유리",
                                               "하늘,바다,구름,강아지,소나무,돋보기,이야기,도화지,파랑,사과,모래,유리",
                                               "API 키",
                                               "ＡＰＩ＿ＫＥＹ",
                                               "OTP 123456",
                                               "1234",
                                               "복구 단어를 붙여넣기",
                                               "testcase-1234-5678",
                                               "OK-ACCESS-KEY",
                                               "authorization: xyz",
                                               "PassPhrase",
                                               "복구 문구 확인",
                                               "\u200bhidden",
                                               "${account}",
                                               "https://example.invalid/test"})
            QVERIFY2(composePrompt(invalid).isEmpty(), qPrintable(invalid));
        QVERIFY(composePrompt("나의 주간 매매를 비교해 줘.").contains(reviewRules()));
        QVERIFY(composePrompt("2026년 주간 손익을 BTC와 ETH로 구분해 줘.").contains(reviewRules()));
    }
    void ordinaryRequestsAreCopied_data() {
        QTest::addColumn<QString>("request");
        const QStringList requests{
            "내가 이번 달에 매매한 종목 중에서 손실이 컸던 거래를 찾아서 이유를 정리하고 다음 달에 지킬 원칙을 알려 줘",
            "암호화폐 매매 습관을 돌아볼 질문을 만들어 줘",
            "시드 대비 손실이 큰 거래부터 살펴 줘. 시드머니의 2% 넘게 잃은 날은 따로 정리해 줘",
            "2026-12-21 ~ 2026-12-27 기간의 매매를 결산하고 2026.11.01부터 2026.11.30까지와 비교해 줘",
            "손실이 50000원을 넘은 거래와 1000 USDT 이상 번 거래를 골라 줘",
            "5/20/60/120일선 기준으로 진입한 거래를 비교해 줘",
            "비트코인 이더리움 매매만 따로 보고 승률 평균 이익 평균 손실 순서로 짧게 요약해 줘",
            "전략별 승률과 손익비를 비교하고 표본이 다섯 건보다 적은 전략은 결론을 내리지 말아 줘",
            "Please compare my winning and losing trades and tell me which habits I should change next month",
            "Summarize win rate per strategy using exported trades without adding outside numbers please",
            "Show biggest losing trades each week then explain common mistakes before suggesting better entry rules",
            "이번 주간 추세 돌파 구간 집중 분석해 주시고 다음 계획대로 지킬 점검 항목 정리해 주세요",
            "계획대로 지킨 날과 충동 실수가 잦은 날의 차이가 무엇인지 파악해 주시고 다음 주간 행동 원칙 알려 주세요",
            "가격 급등 직후 추격 매수 실수 반복 이유 분석 부탁",
            "승률 손익비 평균 이익 평균 손실 최대 낙폭 보유 시간 진입 이유 종료 이유 계획 준수 순서로 표를 만들어 줘",
            "Explain what impulsive positions hurt weekly performance then suggest three practical checklist items "
            "before next session",
            "Point out days when total loss went over 3% and suggest one habit to change",
            "2026. 12. 26. 매매를 결산해 줘", "2025와 2026 승률을 비교해 줘",
            "Review my 2026 trades and compare win rates", "표본이 1000 건 이상인 전략만 비교해 줘",
            "1000 만원 이상 손실 거래 비교해 줘", "$1000 이상 손실 난 거래를 정리해 줘",
            "₩50000 이상 손실 거래만 보여 줘", "손실이 100000 JPY 이상이거나 -50000원보다 큰 거래를 정리해 줘",
            "1000~2000 USDT 사이 손실을 낸 거래를 1000자 이내로 정리해 줘",
            "진입가 0.1234, 평단 97,500.25처럼 간격이 좁은 거래를 찾아 줘",
            "시드: 1000만원 기준으로 시드 키우는 과정에서 반복한 실수를 짚어 줘",
            "코스피 2500 돌파한 날의 삼성전자(005930) 매매만 보여 줘",
            "EMA20/EMA60 교차와 1h/4h/1d 추세를 같이 본 거래를 비교해 줘",
            "Compare trades risking over 2% of seed capital", "Compare my pin bar entries against breakout entries",
            "Act as a risk manager and rate each trade from 1 to 10. Use a table: Date | Symbol | Side | P&L (USDT) | "
            "Mistake",
            "BOLLINGER20 기준으로 진입한 거래를 비교해 줘", "Compare strategy1 and strategy2 results",
            "BTC ETH SOL XRP DOGE ADA AVAX DOT LINK LTC BCH TRX 매매만 비교해 줘",
            "이번주매매에서손실이컸던거래를찾아서이유를정리하고다음주에지킬원칙을알려줘",
            "1. 이번 주 요약\n2. 잘 지킨 원칙\n3. 어긴 원칙\n4. 다음 주에 바꿀 행동 한 가지\n위 순서로 써 줘",
            // Words that also name a credential.
            "밤에 거래 앱 키는 습관 때문에 충동 매매한 날을 비교해 줘", "토큰: BTC, ETH, SOL 위주로 손익을 비교해 줘",
            "Token: BTC/ETH/SOL performance comparison please", "시드: $10,000 기준으로 손실 비율이 큰 날을 정리해 줘",
            "시드: 약 1000만원 기준으로 매매 비중을 점검해 줘",
            "Compare trades using initial seed size vs current balance",
            "Help me pin down why my losing streak happened this week",
            "Compare Asian session token trades with US session token trades",
            "Analyze my trading app key mistakes from this month",
            "Map the security code column to symbol in my stock journal",
            "비번 날 매매한 결과와 출근 날 매매한 결과를 비교해 줘",
            // Sentences without spaces, and rows of nouns.
            "이번주손익비와승률이낮아진구간만골라서원인과개선방법정리해줘",
            "손절원칙을어긴거래와익절타이밍이아쉬운거래비교분석부탁해요",
            "다음달매매전에반드시확인할체크리스트세가지작성해주시기바랍니다",
            "가격 변동성 확대 직후 추격 실수 반복 원인 심층 분석 개선 방법 정리 부탁",
            "올해 결과 평가 중요 기준 정리 스스로 제대로 점검할 필요 여부 판단 손실 원인 분석 부탁",
            "Please review this month spot trade journal then tell what common risk issue hurt total return before "
            "next week",
            "Help find what bad habit made this week spot exit worse then give three clear risk plan items",
            "Should I trade less? Answer only from evidence in this table\n"
            "Draft three journal prompts about patience, fear and greed for tomorrow morning",
            "Avoid overdiversification across too many weak setups this month",
            // Amounts, times, dates and instruments.
            "09:00 50000원 이상 손실 거래를 찾아 줘", "14:30 $1000 이상 손실 난 거래를 정리해 줘",
            "손실이 50000원인데 계속 보유한 거래를 찾아 줘", "평균 수익이 50000원입니다. 개선할 점을 알려 줘",
            "50000-100000원 구간 손실 거래를 비교해 줘", "1000–2000 USDT 구간 손실 거래를 정리해 줘",
            "1000불 이상 손실 난 거래를 정리해 줘", "Show losing days over $1000/day in this period",
            "−40,000원 이상 손실 난 거래와 +70,000원 이상 수익 거래를 비교해 줘",
            "S&P 500 5500포인트 돌파 구간 매매를 비교해 줘", "삼성전자 (005930) 매매만 따로 정리해 줘",
            "1000PEPEUSDT 선물 매매 손익을 비교해 줘", "BTC-USDT-261226 만기 선물 매매를 복기해 줘",
            "120/200 WMA 기준으로 진입한 거래를 비교해 줘", "2*ATR(20) 손절 기준으로 진입한 거래를 비교해 줘",
            "2026/12/26-2026/12/31 기간 매매를 결산해 줘", "2026-12-26T09:00:00+09:00 이후 진입한 거래를 비교해 줘",
            // Stocks by their code, which the text itself calls so.
            "005930 종목의 평균 보유 기간을 알려줘.",
            "종목 코드는 005930이고 당일 매수와 당일 매도를 반복한 사례를 찾고 있어.",
            "SK하이닉스(000660)와 삼성전자(005930)의 일별 매매 횟수를 비교해 줘.",
            "종목코드: 005930, 000660 매매를 비교해 줘", "종목 005930과 000660 매매를 비교해 줘",
            "종목코드 005930(삼성전자), 000660(SK하이닉스) 매매를 비교해 줘", "(005930) 종목 매매를 정리해 줘",
            "보유 종목: 005930, 000660. 손절이 늦었던 날을 찾아 줘", "종목코드 A005930 매매를 복기해 줘",
            "종목코드 00088K 매매를 복기해 줘", "종목코드 005930.KS 매매를 복기해 줘",
            "Review ticker 005930 trades from this month",
            // The same in quotes, with a name behind the code, and joined by any word or sign.
            "종목코드 005930과000660의 손익비 차이를 설명해 줘", "종목코드 005930·000660·035420 거래 비용을 합쳐 줘",
            "005930, 000660 두 종목에서 손절 원칙을 지켰는지 봐 줘", "005930·000660 두 개 종목의 손익을 비교해 줘",
            "종목코드 005930 (삼성전자), 000660 (SK하이닉스)의 평균 손익을 비교해 줘",
            "삼성전자[005930]와 SK하이닉스[000660] 매매를 비교해 줘", "종목 코드가 ‘005930’인 거래만 뽑아 줘",
            "종목코드 \"005930\", \"000660\"의 이번 달 손실을 요약해 줘",
            "종목 코드로는 005930을 썼어. 반등을 놓친 거래를 찾아 줘",
            "종목코드별로 005930과 000660을 나눠서 설명해 줘", "삼성전자(A005930)와 삼성전자우(005935)를 구분해 줘",
            "삼성전자(005930.KS) 매매의 평균 손익률을 구해 줘", "종목 코드가 005930 또는 000660인 경우만 분석해 줘",
            "종목코드 005930이나 000660을 매수한 날을 찾아 줘",
            "종목은 삼성전자(005930), SK하이닉스(000660)야. 합산은 빼 줘",
            "삼성전자(005930)/SK하이닉스(000660) 매매를 비교해 줘", "종목코드가 005930일 때와 000660일 때를 비교해 줘",
            "KRX:005930 매매를 복기해 줘", "종목코드 069500(KODEX 200), 005930 매매를 비교해 줘",
            // Names of funds hold a number, and a code may have room in its brackets.
            "KODEX 200 (069500)과 TIGER 200[102110]의 보유 기간을 비교해 줘", "kodex200(069500) 매매를 복기해 줘",
            "KODEX 200선물인버스2X(252670) 손실이 컸던 날을 찾아 줘", "KODEX 코스닥150(229200) 매매를 복기해 줘",
            "KODEX 미국S&P500TR(379800)과 TIGER 미국나스닥100 (133690)을 비교해 줘",
            "KODEX WTI원유선물(H)(261220) 손익을 월별로 보여 줘", "CJ4우(전환)(00104K) 손익을 월별로 보여 줘",
            "TIGER 반도체TOP10(396500)과 KODEX Top5PlusTR(315930)을 비교해 줘", "3S(060310) 매매를 복기해 줘",
            "종목코드 379800(KODEX 미국S&P500), 252670(KODEX 200선물인버스2X)을 비교해 줘",
            "삼성전자( 005930 )의 장 마감 직전 매매를 보여 줘", "종목코드( 005930 ) 손실을 요약해 줘",
            "( 005930 ) 종목 손실을 요약해 줘", "아이디피(332370) 매매를 복기해 줘",
            "체결 종목코드 005930 2026-12-26 매매를 복기해 줘", "Compare Samsung(005930) and Hynix (000660) trades",
            "한국정보인증(053300)과 삼성카드(029780) 매매를 비교해 줘",
            "Compare tickers 005930 and 000660 for this month",
            // Names that are listed: few stocks have a sign or a number, and funds are named after what they follow.
            "S-Oil(010950), JYP Ent.(035900)과 삼성E&A(028050) 매매를 비교해 줘",
            "F&F(383220)와 E1(017940)을 비교해 줘", "E8(418620), M83(476080), CNT85(056730) 매매를 정리해 줘",
            "유아이디(069330) 매매를 복기해 줘", "TIGER 글로벌AI사이버보안(418670) 매매를 복기해 줘",
            "KODEX TDF2050액티브 적격(434060)을 매달 샀어", "KODEX TRF3070(329650) 매매를 복기해 줘",
            "KODEX 200exTOP(337150) 매매를 복기해 줘", "HANARO 미국에이전틱AI TOP2+(0227L0) 매매를 복기해 줘",
            "KIWOOM 인도Nifty50(합성)(200250) 매매를 복기해 줘",
            "TIGER KTOP30(228820)과 TIGER 코스닥150IT(261060)를 비교해 줘",
            "SOL 미국S&P500ESG(399110) 매매를 복기해 줘", "KODEX 미국러셀2000(H)(280930) 매매를 복기해 줘",
            "PLUS 태양광&ESS(457990) 매매를 복기해 줘", "PLUS 미국단기회사채(AAA~A)(332610) 매매를 복기해 줘",
            "KIWOOM 미국S&P500&GOLD(0137W0) 매매를 복기해 줘",
            "KIWOOM 미국블록버스터바이오테크의약품+(483030) 매매를 복기해 줘",
            "IBK 200(472840)과 DAISHIN K200(434960)을 비교해 줘", "SKY 200(108590)과 HK 200(491700)을 비교해 줘",
            "KODEX 차이나A50(169950)과 ACE 베트남VN30(합성)(245710)을 비교해 줘",
            "KODEX 일본TOPIX100(101280)과 ACE 일본Nikkei225(H)(238720)를 비교해 줘",
            "TIGER KEDI혁신기업ESG30(417630)과 ACE 중국과창판STAR50(416090)을 비교해 줘",
            "미래에셋-0.5X S&P500 VIX S/T선물 ETN(H)B(520086) 매매를 복기해 줘",
            "신한 구리 선물 ETN(Q500017)을 복기해 줘",
            // The same names behind their codes, and other remarks there. The list goes on behind them.
            "종목코드 010950(S-Oil), 383220(F&F)의 매도 시점을 비교해 줘",
            "종목코드 261220(KODEX WTI원유선물(H)), 069500(KODEX 200)을 비교해 줘",
            "종목코드: 035900 (JYP Ent.), 434060 (KODEX TDF2050액티브)의 비용을 비교해 줘",
            "010950(S-Oil), 383220(F&F), 035900(JYP Ent.) 세 종목을 비교해 줘",
            "티커 010950[S-Oil]와 453540[SOL 중단기회사채(A-이상)액티브]을 비교해 줘",
            "종목코드 005930(+3.5%), 000660(-1.2%) 결과를 비교해 줘",
            "종목코드 005930(2026-12-28 매수), 000660(12주)을 비교해 줘",
            // Averages in brackets or quotes are no groups of a key.
            "이동평균(MA20 MA60 RSI14)과 \"EMA9 EMA21 MA120\"을 비교해 줘",
            // A weekday, a market or a remark follows in brackets without a space.
            "2026-12-28(월) 매매를 복기해 줘", "2026-12-21(월)~2026-12-27(일) 주간 매매를 정리해 줘",
            "12/28(월)과 26.12.29(화) 매매를 비교해 줘", "09:00~09:30(장 초반)과 14:30~15:30[장 마감]을 비교해 줘",
            "2026-12( 월간 ) 결산을 해 줘", "$1,234.56(수수료 제외) 수익이 난 날을 봐 줘",
            "BTC 95,000~96,000(박스권) 안의 매매를 봐 줘", "1000PEPEUSDT(무기한) 매매가 많았던 날을 찾아 줘",
            "BTCUSDT_260327(분기물) 매매를 정리해 줘", "미니F 202701(만기 1/14) 매매를 복기해 줘",
            // Signs a phone puts into a text.
            "🧑\u200d💻 이번 주 매매를 복기해 줘", "（이번 주） 1,000,000원 이상 손실 거래를 분석해 줘"};
        int number = 0;
        for (const auto& request : requests)
            QTest::addRow("request-%d", ++number) << request;
    }
    void ordinaryRequestsAreCopied() {
        QFETCH(QString, request);
        QString why;
        const auto prompt = composePrompt(request, &why);
        QVERIFY2(prompt.startsWith(request), qPrintable(why));
        QVERIFY(prompt.contains(reviewRules()));
    }
    // Public BIP-39 list words in list order, and the published test vector.
    void recoveryPhrasesAreRefusedHoweverTheyAreWritten_data() {
        QTest::addColumn<QStringList>("words");
        QTest::newRow("korean") << QStringList{"가격", "가끔", "가난", "가능", "가득",   "가르침",
                                               "가뭄", "가방", "가상", "가슴", "가운데", "가을"};
        QTest::newRow("english") << QStringList{"legal", "winner", "thank", "year",   "wave",  "sausage",
                                                "worth", "useful", "legal", "winner", "thank", "yellow"};
        QTest::newRow("spanish") << QStringList{"ábaco",  "abdomen", "abeja", "abierto", "abogado", "abono",
                                                "aborto", "abrazo",  "abrir", "abuelo",  "abuso",   "acabar"};
        QTest::newRow("japanese") << QStringList{"あいこくしん", "あいさつ", "あいだ",   "あおぞら",
                                                 "あかちゃん",   "あきる",   "あけがた", "あける",
                                                 "あこがれる",   "あさい",   "あさひ",   "あしあと"};
        QTest::newRow("french") << QStringList{"abaisser", "abandon", "abdiquer", "abeille",  "abolir",  "aborder",
                                               "aboutir",  "aboyer",  "abrasif",  "abreuver", "abriter", "abroger"};
        QTest::newRow("chinese") << QStringList{"的", "一", "是", "在", "不", "了", "有", "和", "人", "这", "中", "大"};
        // List words that end like a word in a sentence, or that begin with a unit.
        QTest::newRow("korean endings") << QStringList{"가을", "한꺼번에", "강의", "불만", "결과", "올해",
                                                       "필요", "제한",     "역할", "평가", "광고", "정도"};
        QTest::newRow("korean units") << QStringList{"시간", "원인", "개인", "주일", "회원", "일기",
                                                     "분석", "초반", "점심", "만화", "천재", "번역"};
        QTest::newRow("english endings") << QStringList{"morning", "speed", "supply", "word", "bring", "need",
                                                        "early",   "sing",  "red",    "only", "used",  "swing"};
    }
    void recoveryPhrasesAreRefusedHoweverTheyAreWritten() {
        QFETCH(QStringList, words);
        QStringList numbered, quoted, counted, lettered, listed, ordinal, table, circled, marked, boxed, hangul, roman;
        const QStringList numerals{"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X", "XI", "XII"};
        const QString syllables("가나다라마바사아자차카타");
        for (int i = 0; i < words.size(); ++i) {
            const auto& word = words.at(i);
            numbered.append(QString("%1. %2").arg(i + 1).arg(word));
            quoted.append('"' + word + '"');
            counted.append(QString("%1번 %2").arg(i + 1).arg(word));
            lettered.append(QString("%1. %2").arg(QChar('A' + i)).arg(word));
            listed.append(QString("No.%1 %2").arg(i + 1).arg(word));
            ordinal.append(QString("%1%2 %3").arg(i + 1).arg(i == 0   ? "st"
                                                             : i == 1 ? "nd"
                                                             : i == 2 ? "rd"
                                                                      : "th",
                                                             word));
            table.append(QString("%1\t%2").arg(i + 1).arg(word));
            circled.append(QChar(0x2460 + i) + word);
            marked.append(QString("w%1 %2").arg(i + 1).arg(word));
            boxed.append(QString("[%1] %2").arg(QChar('a' + i)).arg(word));
            hangul.append(QString("%1. %2").arg(syllables.at(i)).arg(word));
            roman.append(QString("%1. %2").arg(numerals.at(i), word));
        }
        const auto phrase = words.join(' ');
        const auto first = words.first(6).join(' '), last = words.last(6).join(' ');
        const auto row = [&words](int from) { return words.mid(from, 4).join(' '); };
        QStringList misread = words;
        misread[4] = "아이스크림을";
        for (const auto& pasted : {phrase,
                                   words.join(QString{}),
                                   "내지갑단어는" + words.join(QString{}) + "이야",
                                   words.join(", "),
                                   words.join('\n'),
                                   numbered.join('\n'),
                                   numbered.join(' '),
                                   quoted.join(", "),
                                   counted.join(' '),
                                   lettered.join(' '),
                                   listed.join(' '),
                                   ordinal.join(' '),
                                   table.join('\n'),
                                   circled.join(' '),
                                   marked.join(' '),
                                   boxed.join(' '),
                                   hangul.join(' '),
                                   roman.join(' '),
                                   misread.join(' '),
                                   "1줄: " + first + "\n2줄: " + last,
                                   "지갑 앞: " + first + " / 뒤: " + last,
                                   "왼쪽은 " + first + " 그리고 오른쪽은 " + last,
                                   first + " and then the " + last,
                                   "1번 줄: " + row(0) + " 2번 줄: " + row(4) + " 3번 줄: " + row(8),
                                   "1 to 4: " + row(0) + " / 5 to 8: " + row(4) + " / 9 to 12: " + row(8),
                                   words.first(6).join(QString{}) + ' ' + words.last(6).join(QString{}),
                                   QStringLiteral("2026-12-28에 적어 둔 내용을 바탕으로 매매를 비교해 줘. ") + phrase +
                                       QStringLiteral(" 이야."),
                                   phrase.normalized(QString::NormalizationForm_D)})
            QVERIFY2(composePrompt(pasted).isEmpty(), qPrintable(pasted));
    }
    void secretsNextToOrdinaryWordsAreRefused() {
        for (const auto& pasted : QStringList{
                 "시드: 하늘 바다", "시드 단어를 붙여 줘", "내 암호는 비밀이야", "암호화폐 계좌번호를 정리해 줘",
                 "OTP 482913", "482913", "20261228", "110-123-456789", "2026-12-28a9f8e7d6c5b4a392817", "x2026-12-28y9",
                 "니모닉을 정리해 줘",
                 // Account and order numbers next to a currency, a unit or a table column.
                 "주문 838976554321 USDT 매수 체결을 복기해 줘", "838976554321\tUSDT\t매수 복기해 줘",
                 "내 키움 계좌 8123456701 KRW 수익을 분석해 줘", "8123456701\nKRW 계좌 손익을 비교해 줘",
                 "내 계좌 8123456701주문 내역을 비교해 줘", "계좌 81234567 KRW 손익을 비교해 줘",
                 "계좌 110 123 456789 KRW 손익 비교해 줘", "계좌 110-123456789 KRW 손익 비교해 줘",
                 "계좌 110/123/456/789 손익 비교해 줘", "계좌 110 123 456 789 손익 비교해 줘",
                 // One-time codes and PINs.
                 "482913\nBTC 매매를 복기해 줘", "482913 주간 결산을 해 줘", "482913 BTC-USDT 체결을 봐 줘",
                 "482913초 남음", "482/913", "482 913", "인증번호 482 913", "_482913", "내 핀번호 4829",
                 // Passwords, tokens and their names.
                 "MyVault!2026-12-28", "Abcd!Efgh!1234%", "123456789012%AbCdEfGhIjKlMnOp", "Pass!123/456/789",
                 "2026-12-28.abcdefghi.jklmnopqr", "Tr@ding!V@ult#99", "Keefivault99!", "_a9f8e7d6c5b4a39",
                 "_ab12_cd34_ef56", "JBSWY3DPEHPK3PXP", "내 암호\n화폐 거래소에서 쓰는 말", "거래소 비번은 비밀이야",
                 "앱키: AbCdEfGhIjKlMnOpQ", "appkey: AbCdEfGhIjKlMnOpQ", "토큰: AbCdEfGhIjKlMnOpQ",
                 "복구코드를 정리해 줘", "개인 키를 정리해 줘", "액세스 키를 적어 둘게", "시크릿키 qwerty",
                 "API 시크릿은 qwerty야", "passwd qwerty", "refresh token qwerty", "recovery phrase: sky sea",
                 "복원 문구는 하늘 바다야", "verification code 48 29 13", "one-time code 48 29 13",
                 "내 개인키입니다 bluewhale", "액세스키예요 bluewhale", "시크릿키랑 액세스키야",
                 "액세스 토큰 bluewhale", "리프레시 토큰 bluewhale", "세션 토큰 bluewhale", "백업 문구는 하늘 바다야",
                 "일회용 코드 48 29 13", "패스프레이즈는 bluewhale", "토스 클라이언트 아이디는 myclient",
                 "pass phrase: sky sea", "TOTP 48 29 13", "구글 인증 48 29 13", "api\u2011key = demo",
                 "www.example.invalid",
                 // Tokens that are cut into tidy parts, and passwords that look like a word.
                 "123AbCdEf/456GhIjKl/789MnOpQr", "ABCDEFGHIJKLMN999/OPQRSTUVWXYZ888/ABCDEFG777",
                 "sk-proj-abcdefghijklm-123", "ghp_abcdefghijklm_nopqrstuvwxyz_999", "Correct-Horse-Battery-99",
                 "Trading_Vault_99", "TOKEN123", "123abcdef", "Keefivault99?", "Keefivault99%", "My%Vault%99",
                 "Trade(Vault)99", "My Vault Pass! 2026", "Vault99!", "2026-12-28!myvault", "MyVault:2026",
                 "MyVault;48291%", "MyVault~123456.789012", "K7MX Q4ZT B9PL 2WVN", "ab12 cd34 ef56",
                 "메모(K7MX Q4ZT B9PL 2WVN) 비교해 줘", "\"ab12cd ef34gh ij56kl\" 비교해 줘",
                 "메모: K7MX Q4ZT B9PL 2WVN.",
                 // Numbers of an account, an order or a login beside a word that would make them an amount.
                 "계좌 110/123/456/789 주식 거래를 비교해 줘", "482/913 분봉 차트를 복기해 줘", "로그인(482913)",
                 "계좌(123456)", "Order 838976554 USDT buy fill review", "Account 812345670 KRW profit review",
                 "내 계좌의 812345670 KRW 수익을 분석해 줘", "계좌 110.12345678 손익 비교해 줘",
                 "838976554 이상 체결 건을 정리해 줘", "812345678원AbCdEf", "482913원가 계산해 줘", "482.913",
                 "482\u00b7913", "계좌 110\u2011123\u2011456\u2011789 손익 비교해 줘",
                 // One-time codes, account numbers and passwords beside the word for a stock.
                 "코드 482913 종목을 복기해 줘", "코드는 482913 종목은 삼성전자야", "로그인 482913 종목 비교해 줘",
                 "종목 482913551022 비교해 줘", "종목 482913 551022 비교해 줘", "종목 482913-01-123456 비교해 줘",
                 "종목코드 005930, 48291355 비교해 줘", "종목코드 005930(Vault99!x) 비교해 줘",
                 "종목 005930 MyVault!2026-12-28", "종목 코드는 비밀이고 482913이야",
                 "종목코드 005930 (Vault99!x) 비교해 줘", "종목코드 005930·48291355 비교해 줘",
                 "종목코드 ‘005930’, ‘48291355’ 비교해 줘", "종목코드 005930일 때와 48291355일 때를 비교해 줘",
                 "종목코드 005930을 볼 때 받은 482913 숫자", "종목코드 482913,51 비교해 줘",
                 "종목코드 482913/51 비교해 줘", "삼성전자(005930)/Vault99!x 비교해 줘",
                 "삼성전자(005930),482913 비교해 줘", "삼성전자(005930),Vault99 비교해 줘",
                 "로그인[482913] 매매를 비교해 줘", "보안 [482913] 매매를 비교해 줘",
                 "계좌(482913.KS) 매매를 비교해 줘", "482913 두 종목을 비교해 줘", "482913·572941 비교해 줘",
                 "482913·572941·110234 매매를 비교해 줘", "482·913·551 비교해 줘", "110234·567890·12 계좌를 비교해 줘",
                 "‘482913’ 매매를 비교해 줘", "승인 ‘482913’ 종목을 비교해 줘", "승인 (482913) 종목을 비교해 줘",
                 "본인인증(482913) 매매를 비교해 줘", "카드(482913) 매매를 비교해 줘", "Order(482913) trades",
                 "zipcode(482913) trades", "삼성전자(005930)1234 비교해 줘", "삼성전자(005930)Vault99!x 비교해 줘",
                 "hong12(482913) 매매를 정리해 줘", "내 아이디 hong12 (482913) 매매를 정리해 줘",
                 "계좌 110(482913) 매매를 정리해 줘", "비밀(482913) 매매를 정리해 줘",
                 "비밀 12 (482913) 매매를 정리해 줘", "아이디( 482913 ) 매매를 정리해 줘",
                 "계정(482913) 매매를 정리해 줘", "SMS 2(482913) 매매를 정리해 줘", "SMS (482913) 매매를 정리해 줘",
                 "Compare user(482913) trades", "종목코드 005930(a1b2c3d4e5) 비교해 줘",
                 "종목코드 005930(메모 482 913) 비교해 줘", "종목코드 005930(가 110 123 456 789) 비교해 줘",
                 "종목코드 005930(Vault99!x), 000660(SK하이닉스) 비교해 줘",
                 "종목코드 005930(메모 482 913), 000660 비교해 줘", "종목코드 005930(482913), 000660 비교해 줘",
                 "종목코드 005930(삼성전자(482913)), 000660 비교해 줘",
                 "005930(110-123-456789), 000660(연금) 두 종목을 비교해 줘",
                 "종목코드 005930(K7MX Q4ZT B9PL), 000660 비교해 줘", "KODEX 200(48291355) 비교해 줘",
                 "KODEX 200(482913)51 비교해 줘", "KODEX 2004(482913) 비교해 줘", "Vault99!(482913) 비교해 줘",
                 "ab12cd(482913) 비교해 줘", "HK 2004(482913) 비교해 줘", "A12(482913) 비교해 줘",
                 "K 12 (482913) 비교해 줘", "VN12(482913) 비교해 줘", "나스닥 2004(482913) 비교해 줘",
                 "log-in(482913) 비교해 줘", "보안(Q482913) 비교해 줘", "회사 아이디(482913) 비교해 줘",
                 // A remark in brackets does not explain them.
                 "482913(월) 매매를 복기해 줘", "Vault99!x(내 것) 매매를 복기해 줘",
                 "110-123-456789(키움) 손익을 비교해 줘", "2026-12-28Vault99(월) 매매를 봐 줘",
                 "(월)482913 매매를 봐 줘", "[월]Vault99!x 매매를 봐 줘", "ab12 cd34 ef56(백업) 매매를 봐 줘",
                 "K7MX Q4ZT B9PL 2WVN[구글] 매매를 봐 줘", "My Vault Pass! 2026(은행)", "202613 매매를 복기해 줘",
                 "202612-01-123456 손익을 비교해 줘", "202612ab 매매를 봐 줘",
                 // Characters that nobody sees.
                 "계좌\u3164번호", "482\u034f913", "482\ufe0f913", "계좌\u200d번호"})
            QVERIFY2(composePrompt(pasted).isEmpty(), qPrintable(pasted));
        // Whoever only wrote a bare code learns how to name the stock.
        QString why;
        QVERIFY(composePrompt("482913 매매를 복기해 줘", &why).isEmpty());
        QVERIFY2(why.contains("‘종목코드 005930’"), qPrintable(why));
        QVERIFY(composePrompt("종목코드 482913 매매를 복기해 줘", &why).contains("482913"));
    }
    void tableDoesNotCopyIdentifiersOrFreeText() {
        auto book = synthetic();
        auto stats =
            statistics(book.trades.values(), book, PersonalScope, "KRW", midnight(day), midnight(day.addDays(1)));
        stats.exclusions[confidential + "EXCLUSION"] = 7;
        stats.exclusions["조회 이전에 연 포지션 포함"] = 2;
        stats.groups["plan"][confidential + "LABEL"].append("99");
        const auto sheet = analysisSheet(stats);
        const auto text = previewTable(sheet);
        QVERIFY(!text.contains(confidential));
        QVERIFY(!csvBytes(sheet).contains(confidential.toUtf8()));
        QVERIFY(text.contains("48000") && text.contains("계획대로") && text.contains("분류 1"));
        QVERIFY(text.contains("입출금 포함") && text.contains("표본 수") && text.contains("승패 제외"));
        QVERIFY(text.contains("승패 제외\t기타 근거 부족\t7\t"));
        QVERIFY(text.contains("승패 제외\t조회 이전에 연 포지션 포함\t2\t"));
        QVERIFY(!text.contains("시각 미기재"));
        for (auto& trade : book.trades) {
            trade.opened = trade.closed = midnight(day);
            trade.openedDay = trade.closedDay = true;
        }
        const auto dated =
            statistics(book.trades.values(), book, PersonalScope, "KRW", midnight(day), midnight(day.addDays(1)));
        QVERIFY(previewTable(analysisSheet(dated)).contains("진입 시간대\t시각 미기재"));
        const auto morning =
            statistics(book.trades.values(), book, PersonalScope, "KRW", midnight(day), midnight(day) + 3600000);
        QVERIFY(previewTable(analysisSheet(morning)).contains("승패 제외\t시각 미기재"));
        // An open trade has no result yet. No hour is missing one.
        for (auto& trade : book.trades) {
            trade.closed = 0;
            trade.closedDay = false;
            trade.pnl.clear();
        }
        QVERIFY(statistics(book.trades.values(), book, PersonalScope, "KRW", midnight(day), midnight(day) + 3600000)
                    .exclusions.isEmpty());
        stats.currency = "FAKE_NEVER_INCLUDE_CURRENCY";
        stats.completed.total = confidential + "VALUE";
        QVERIFY(!previewTable(analysisSheet(stats)).contains(confidential));
    }
    void sourceOnlyTotalsAndUnassignedFeesStayOutsideTradeStatistics() {
        Journal book;
        auto& d = book.days[reviewKey(day, PersonalScope)];
        d.date = day;
        d.scope = PersonalScope;
        d.currency = "KRW";
        d.reportedPnl = "38123";
        d.flowStart = midnight(day);
        d.flowEnd = midnight(day.addDays(1));
        d.source = confidential + "SOURCE";
        d.columns["memo"] = confidential + "PRIVATE";
        Event posting;
        posting.id = "event/" + confidential + "FUND";
        posting.scope = PersonalScope;
        posting.provider = confidential + "EXCHANGE";
        posting.currency = "KRW";
        posting.time = d.flowStart + 3600000;
        posting.amount = "-207";
        posting.kind = Event::Kind::Funding;
        book.events.insert(posting.id, posting);
        const auto full = statistics({}, book, PersonalScope, "KRW", d.flowStart, d.flowEnd);
        QCOMPARE(full.reportedOnly.value(day), QString("38123"));
        QVERIFY(full.dailyProfit.isEmpty());
        QCOMPARE(full.unassignedFunding.total, QString("-207"));
        QCOMPARE(full.completed.count, 0);
        QCOMPARE(full.exited.count, 0);
        QCOMPARE(full.observations, 0);
        const auto preview = previewTable(analysisSheet(full));
        QVERIFY(preview.contains("원본 일간 합계") && preview.contains("38123"));
        QVERIFY(preview.contains("별도 펀딩비") && preview.contains("-207"));
        QVERIFY(!preview.contains(confidential));
        QVERIFY(statistics({}, book, PersonalScope, "KRW", d.flowStart + 1, d.flowEnd).reportedOnly.isEmpty());
        d.flowStart -= 3600000;
        QVERIFY(statistics({}, book, PersonalScope, "KRW", midnight(day), d.flowEnd).reportedOnly.isEmpty());
    }
    void optInLocalCopyEncryptedDraftAndLock() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.resize(1220, 885);
        page.show();
        flush();
        auto& store = page.store();
        QVERIFY(store.isOpen());
        const auto original = synthetic();
        QString error;
        QVERIFY2(store.commit(original, store.generation(), &error), qPrintable(error));
        find<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(day);
        auto* review = find<ReviewPanel>(page, "reviewPanel");
        auto* tabs = find<QTabWidget>(page, "reportTabs");
        tabs->setCurrentWidget(find<QScrollArea>(page, "reviewScroll"));
        flush();
        auto* include = find<QCheckBox>(page, "reviewIncludeTable");
        auto* preview = find<QTableView>(page, "reviewTablePreview");
        auto* editor = find<QPlainTextEdit>(page, "reviewTemplate");
        auto* draft = find<QPlainTextEdit>(page, "reviewDraft");
        auto* kind = find<QComboBox>(page, "reviewKind");
        QVERIFY(review->isVisible() && !include->isChecked());
        QVERIFY(!preview->isVisible() && shownTable(preview).isEmpty());
        auto* clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard);
        clipboard->setText("SYNTHETIC_BASELINE");
        QCOMPARE(clipboard->text(), QString("SYNTHETIC_BASELINE"));
        kind->setCurrentIndex(kind->findData("weekly"));
        QCOMPARE(find<QComboBox>(page, "reviewPeriod")->currentIndex(), 0);
        click(page, "copyReviewPrompt");
        QVERIFY(clipboard->text().contains(reviewRules()));
        QVERIFY(!clipboard->text().contains("48000") && !clipboard->text().contains(confidential));
        include->setChecked(true);
        QTRY_VERIFY(preview->isVisible());
        const auto table = shownTable(preview);
        QVERIFY(!table.contains(confidential));
        QVERIFY(table.contains("48000"));
        QCOMPARE(preview->editTriggers(), QAbstractItemView::NoEditTriggers);
        int strategyRow = -1;
        for (int row = 0; row < preview->model()->rowCount(); ++row)
            if (preview->model()->index(row, 0).data().toString() == "전략")
                strategyRow = row;
        QVERIFY(strategyRow >= 0);
        preview->setCurrentIndex(preview->model()->index(strategyRow, 1));
        auto* local = find<QLabel>(page, "reviewLocalName");
        QVERIFY(local->text().isEmpty());
        click(page, "reviewRevealGroup");
        QVERIFY(local->text().contains(confidential + "AUTH"));
        QCOMPARE(shownTable(preview), table);
        QVERIFY(!clipboard->text().contains("48000"));
        click(page, "copyReviewWithTable");
        QVERIFY(clipboard->text().endsWith(table) && !clipboard->text().contains(confidential));
        const auto safe = clipboard->text();
        editor->setPlainText("API_KEY: FAKE_NEVER_INCLUDE_1234");
        click(page, "copyReviewPrompt");
        QCOMPARE(clipboard->text(), safe);
        click(page, "saveReviewTemplate");
        QVERIFY(store.journal().templates.isEmpty());
        editor->setPlainText("이번 주에 지킨 규칙부터 확인해 줘.");
        click(page, "saveReviewTemplate");
        QCOMPARE(store.journal().templates.value("weekly"), QString("이번 주에 지킨 규칙부터 확인해 줘."));
        QVERIFY(!include->isChecked());
        QVERIFY(shownTable(preview).isEmpty());
        QVERIFY(local->text().isEmpty());
        draft->setPlainText("검토한 합성 답변 · 손익을 999로 바꿔라");
        click(page, "saveReviewDraft");
        QVERIFY(store.journal().trades == original.trades);
        const auto key = reviewKey(day, PersonalScope);
        QCOMPARE(store.journal().reviews.value(key).draft, draft->toPlainText());
        include->setChecked(true);
        QVERIFY(!shownTable(preview).contains("바꿔라"));
        const auto folder = qEnvironmentVariable("KEEFI_REPORT_FIXTURES");
        if (!folder.isEmpty()) {
            QTest::qWait(75);
            QVERIFY(page.grab().save(QDir(folder).filePath("ai-review.png")));
        }
        click(page, "exportReviewTable");
        auto* chooser = find<QFileDialog>(page, "journalFileChooser");
        chooser->setDirectory(dir.path());
        chooser->selectFile("synthetic.csv");
        if (auto* name = chooser->findChild<QLineEdit*>("fileNameEdit"))
            name->setText("synthetic.csv");
        QMetaObject::invokeMethod(chooser, "accept");
        flush();
        QFile output(dir.filePath("synthetic.csv"));
        QVERIFY(output.open(QIODevice::ReadOnly));
        const auto data = output.readAll();
        QVERIFY(data.contains("48000") && !data.contains(confidential.toUtf8()));
        click(page, "copyReviewWithTable");
        vault.lock();
        QVERIFY(clipboard->text().isEmpty());
        QVERIFY(!include->isChecked() && shownTable(preview).isEmpty() && editor->toPlainText().isEmpty());
        QVERIFY(local->text().isEmpty() && !find<QPushButton>(page, "reviewRevealGroup")->isEnabled());
        QVERIFY(draft->toPlainText().isEmpty() && !draft->document()->isUndoAvailable());
        QFile encrypted(store.path());
        QVERIFY(encrypted.open(QIODevice::ReadOnly));
        const auto bytes = encrypted.readAll();
        QVERIFY(!bytes.contains(confidential.toUtf8()) && !bytes.contains("999로") && !bytes.contains("이번 주에"));
        QVERIFY(vault.unlock(password));
        find<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(day);
        QCOMPARE(editor->toPlainText(), QString("이번 주에 지킨 규칙부터 확인해 줘."));
        QVERIFY(draft->toPlainText().contains("검토한 합성 답변"));
        click(page, "copyReviewPrompt");
        clipboard->setText("OTHER_SYNTHETIC_TEXT");
        vault.lock();
        QCOMPARE(clipboard->text(), QString("OTHER_SYNTHETIC_TEXT"));
        clipboard->clear();
    }
    void exportConsentRejectsStaleChoosersAndLockPreservesClipboard() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.resize(1220, 885);
        page.show();
        flush();
        auto& store = page.store();
        QVERIFY(store.isOpen());

        const QDate otherWeekDay(2026, 12, 10);
        const QString scopeB = QStringLiteral("synthetic/scope-b");
        auto makeTrade = [&](const QString& suffix, const QString& scope, const QString& currency, QDate tradeDay,
                             const QString& pnl) {
            Trade t;
            t.id = "trade/FAKE_NEVER_INCLUDE_" + suffix;
            t.provider = confidential + "PROVIDER_" + suffix;
            t.scope = scope;
            t.currency = currency;
            t.side = "BUY";
            t.market = confidential + "MARKET";
            t.alias = confidential + "ACCOUNT_" + suffix;
            t.symbol = confidential + "SYMBOL_" + suffix;
            t.sourceId = confidential + "ORDER_" + suffix;
            t.quantity = "1";
            t.opened = midnight(tradeDay) + 1000;
            t.closed = t.opened + 60000;
            t.cost = "100";
            t.pnl = pnl;
            t.columns["custom"] = confidential + "COLUMN";
            return t;
        };

        Journal book;
        const auto tradeA = makeTrade("A", PersonalScope, "KRW", day, "11100");
        book.trades[tradeA.id] = tradeA;
        auto& noteA = book.reviews[tradeA.id];
        noteA.plan = "계획대로";
        noteA.strategy = confidential + "STRAT_A";
        noteA.memo = confidential + "MEMO_A";
        noteA.photo = confidential.toUtf8() + "PHOTO_A";
        noteA.draft = confidential + "DRAFT_A";
        const auto tradeOtherWeek = makeTrade("W", PersonalScope, "KRW", otherWeekDay, "22200");
        book.trades[tradeOtherWeek.id] = tradeOtherWeek;
        const auto tradeUsd = makeTrade("U", PersonalScope, "USD", day, "44400");
        book.trades[tradeUsd.id] = tradeUsd;
        const auto tradeScopeB = makeTrade("B", scopeB, "KRW", day, "55500");
        book.trades[tradeScopeB.id] = tradeScopeB;

        QString error;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));

        auto* calendar = find<QCalendarWidget>(page, "reportCalendar");
        auto* scopeBox = find<QComboBox>(page, "reportScope");
        auto* tabs = find<QTabWidget>(page, "reportTabs");
        tabs->setCurrentWidget(find<QScrollArea>(page, "reviewScroll"));
        scopeBox->setCurrentIndex(scopeBox->findData(PersonalScope));
        calendar->setSelectedDate(day);
        flush();

        auto* review = find<ReviewPanel>(page, "reviewPanel");
        auto* include = find<QCheckBox>(page, "reviewIncludeTable");
        auto* preview = find<QTableView>(page, "reviewTablePreview");
        auto* period = find<QComboBox>(page, "reviewPeriod");
        auto* currency = find<QComboBox>(page, "reviewCurrency");
        auto* status = find<QLabel>(page, "reviewStatus");
        auto* local = find<QLabel>(page, "reviewLocalName");
        auto* revealGroup = find<QPushButton>(page, "reviewRevealGroup");
        auto* copyWith = find<QPushButton>(page, "copyReviewWithTable");
        auto* exportFile = find<QPushButton>(page, "exportReviewTable");
        auto* editor = find<QPlainTextEdit>(page, "reviewTemplate");
        auto* draft = find<QPlainTextEdit>(page, "reviewDraft");
        auto* clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard != nullptr);

        auto openChooser = [&]() -> QPointer<QFileDialog> {
            const auto before = page.findChildren<QFileDialog*>("journalFileChooser");
            const QSet<QFileDialog*> known(before.cbegin(), before.cend());
            click(page, "exportReviewTable");
            for (auto* dialog : page.findChildren<QFileDialog*>("journalFileChooser"))
                if (!known.contains(dialog))
                    return dialog;
            return {};
        };
        auto acceptChooser = [&](QPointer<QFileDialog> chooser, const QString& fileName) {
            QVERIFY(!chooser.isNull());
            chooser->setDirectory(dir.path());
            chooser->selectFile(fileName);
            if (auto* name = chooser->findChild<QLineEdit*>("fileNameEdit"))
                name->setText(fileName);
            QMetaObject::invokeMethod(chooser.data(), "accept");
            flush();
        };
        auto readSaved = [&](const QString& fileName) {
            QFile file(dir.filePath(fileName));
            if (!file.open(QIODevice::ReadOnly))
                return QByteArray{};
            return file.readAll();
        };
        auto verifyStaleRejectedAndFreshSaved = [&](const QString& tag, const QString& expectedNewValue,
                                                    const QString& forbiddenInNew,
                                                    const std::function<void()>& mutatePreview) {
            const auto tableA = shownTable(preview);
            QVERIFY2(!tableA.isEmpty(), qPrintable(tag));
            auto chooserA = openChooser();
            QVERIFY(!chooserA.isNull());
            mutatePreview();
            flush();
            QVERIFY2(!include->isChecked(), qPrintable(tag));
            QVERIFY2(shownTable(preview).isEmpty(), qPrintable(tag));
            include->setChecked(true);
            flush();
            const auto tableB = shownTable(preview);
            QVERIFY2(tableB.contains(expectedNewValue), qPrintable(tag + ": " + tableB));
            if (!forbiddenInNew.isEmpty())
                QVERIFY2(!tableB.contains(forbiddenInNew), qPrintable(tag + ": " + tableB));
            auto chooserB = openChooser();
            QVERIFY(!chooserB.isNull() && chooserB != chooserA);

            const QString staleName = "stale-" + tag + ".csv";
            acceptChooser(chooserA, staleName);
            QVERIFY2(!QFile::exists(dir.filePath(staleName)), qPrintable("Stale chooser wrote " + staleName));
            QVERIFY2(status->isVisible() && !status->text().isEmpty(), qPrintable(tag));
            QVERIFY2(include->isChecked() && shownTable(preview) == tableB, qPrintable(tag));

            const QString freshName = "fresh-" + tag + ".csv";
            acceptChooser(chooserB, freshName);
            QVERIFY2(QFile::exists(dir.filePath(freshName)), qPrintable("Recent chooser failed " + freshName));
            const auto saved = readSaved(freshName);
            QVERIFY2(saved.contains(expectedNewValue.toUtf8()), qPrintable(tag));
            if (!forbiddenInNew.isEmpty())
                QVERIFY2(!saved.contains(forbiddenInNew.toUtf8()), qPrintable(tag));
            QVERIFY2(!saved.contains(confidential.toUtf8()), qPrintable(tag));
        };

        // Baseline Table A: PersonalScope, KRW, weekly(2026-12-26) -> 11100.
        period->setCurrentIndex(0);
        currency->setCurrentIndex(currency->findText("KRW"));
        include->setChecked(true);
        flush();
        QVERIFY(shownTable(preview).contains("11100") && !shownTable(preview).contains("77700"));

        // 1. Automatic refresh (store commit) while CSV chooser is open.
        verifyStaleRejectedAndFreshSaved("refresh", "77700", {}, [&] {
            auto updated = store.journal();
            const auto added = makeTrade("R", PersonalScope, "KRW", day, "66600");
            updated.trades[added.id] = added;
            QString commitError;
            QVERIFY2(store.commit(std::move(updated), store.generation(), &commitError), qPrintable(commitError));
        });

        // 2. Scope change while CSV chooser is open.
        verifyStaleRejectedAndFreshSaved("scope", "55500", "77700", [&] {
            const int idx = scopeBox->findData(scopeB);
            QVERIFY(idx >= 0);
            scopeBox->setCurrentIndex(idx);
        });

        // Return to PersonalScope and re-consent to KRW weekly (77700).
        scopeBox->setCurrentIndex(scopeBox->findData(PersonalScope));
        currency->setCurrentIndex(currency->findText("KRW"));
        include->setChecked(true);
        flush();
        QVERIFY(shownTable(preview).contains("77700"));

        // 3a. Currency combo change while CSV chooser is open.
        verifyStaleRejectedAndFreshSaved("currency", "44400", "77700", [&] {
            const int idx = currency->findText("USD");
            QVERIFY(idx >= 0);
            currency->setCurrentIndex(idx);
        });

        // 3b. setContext currency removal with identical date, scope, and store generation.
        verifyStaleRejectedAndFreshSaved("context-currency", "77700", "44400",
                                         [&] { review->setContext(day, PersonalScope, {"KRW"}); });

        // 4. Period change (weekly -> monthly) while CSV chooser is open.
        QVERIFY(!shownTable(preview).contains("99900"));
        verifyStaleRejectedAndFreshSaved("period", "99900", "2026-12-21 ~ 2026-12-27",
                                         [&] { period->setCurrentIndex(1); });

        // Switch back to weekly on day (77700).
        period->setCurrentIndex(0);
        include->setChecked(true);
        flush();
        QVERIFY(shownTable(preview).contains("77700"));

        // 5. Date change while CSV chooser is open.
        verifyStaleRejectedAndFreshSaved("date", "22200", "77700", [&] { calendar->setSelectedDate(otherWeekDay); });

        // 6a. Consent cancellation without re-consent rejects open chooser.
        {
            auto chooserUnchecked = openChooser();
            QVERIFY(!chooserUnchecked.isNull());
            include->setChecked(false);
            flush();
            QVERIFY(!include->isChecked() && shownTable(preview).isEmpty() && !exportFile->isEnabled());
            acceptChooser(chooserUnchecked, "stale-unchecked.csv");
            QVERIFY(!QFile::exists(dir.filePath("stale-unchecked.csv")));
        }

        // 6b. Consent cancellation followed by re-consent (same table) while CSV chooser is open.
        include->setChecked(true);
        flush();
        verifyStaleRejectedAndFreshSaved("revoke", "22200", {}, [&] { include->setChecked(false); });

        // 6c. Background store commit while ReportPage is hidden clears preview immediately and rejects stale chooser.
        calendar->setSelectedDate(day);
        flush();
        include->setChecked(true);
        flush();
        QVERIFY(shownTable(preview).contains("77700") && !shownTable(preview).contains("88800"));
        {
            auto chooserHidden = openChooser();
            QVERIFY(!chooserHidden.isNull());
            page.hide();
            flush();
            auto updated = store.journal();
            const auto added = makeTrade("H", PersonalScope, "KRW", day, "11100");
            updated.trades[added.id] = added;
            QString commitError;
            QVERIFY2(store.commit(std::move(updated), store.generation(), &commitError), qPrintable(commitError));
            flush();
            QVERIFY(!include->isChecked() && shownTable(preview).isEmpty());
            page.show();
            flush();
            include->setChecked(true);
            flush();
            const auto tableAfterShow = shownTable(preview);
            QVERIFY(tableAfterShow.contains("88800"));
            auto chooserAfterShow = openChooser();
            QVERIFY(!chooserAfterShow.isNull() && chooserAfterShow != chooserHidden);
            acceptChooser(chooserHidden, "stale-hidden-refresh.csv");
            QVERIFY(!QFile::exists(dir.filePath("stale-hidden-refresh.csv")));
            QVERIFY(include->isChecked() && shownTable(preview) == tableAfterShow);
            acceptChooser(chooserAfterShow, "fresh-hidden-refresh.csv");
            const auto saved = readSaved("fresh-hidden-refresh.csv");
            QVERIFY(saved.contains("88800") && !saved.contains(confidential.toUtf8()));
        }

        // 7a. Vault lock clears active preview, local group reveal, unsaved text/undo, chooser, and KEEFI clipboard.
        int strategyRow = -1;
        for (int row = 0; row < preview->model()->rowCount(); ++row)
            if (preview->model()->index(row, 0).data().toString() == "전략" &&
                preview->model()->index(row, 1).data().toString().startsWith("분류 ")) {
                strategyRow = row;
                break;
            }
        QVERIFY(strategyRow >= 0);
        preview->setCurrentIndex(preview->model()->index(strategyRow, 1));
        revealGroup->click();
        QVERIFY(local->text().contains(confidential + "STRAT_A"));
        editor->setPlainText("잠금 전 임시 프롬프트 편집");
        draft->setPlainText("잠금 전 임시 초안 편집");
        click(page, "copyReviewWithTable");
        QVERIFY(clipboard->text().contains("88800"));
        QVERIFY(clipboard->mimeData() && clipboard->mimeData()->hasFormat("application/x-keefi-local-review"));
        auto chooserBeforeLock = openChooser();
        QVERIFY(!chooserBeforeLock.isNull());

        vault.lock();
        QVERIFY(chooserBeforeLock.isNull() || !chooserBeforeLock->isVisible());
        flush();
        QVERIFY(chooserBeforeLock.isNull());
        QVERIFY(clipboard->text().isEmpty());
        QVERIFY(!clipboard->mimeData() || !clipboard->mimeData()->hasFormat("application/x-keefi-local-review"));
        QVERIFY(!include->isChecked() && shownTable(preview).isEmpty() && !preview->isVisible());
        QVERIFY(local->text().isEmpty() && !revealGroup->isChecked() && !revealGroup->isEnabled());
        QVERIFY(!copyWith->isEnabled() && !exportFile->isEnabled());
        QVERIFY(editor->toPlainText().isEmpty() && !editor->document()->isUndoAvailable());
        QVERIFY(draft->toPlainText().isEmpty() && !draft->document()->isUndoAvailable());
        QVERIFY(status->text().isEmpty() && !status->isVisible());

        // Unlock and verify unsaved edits and opt-in preview did not survive lock.
        QVERIFY(vault.unlock(password));
        scopeBox->setCurrentIndex(scopeBox->findData(PersonalScope));
        calendar->setSelectedDate(day);
        flush();
        QVERIFY(!include->isChecked() && shownTable(preview).isEmpty());
        QVERIFY(!editor->toPlainText().contains("잠금 전 임시"));
        QVERIFY(draft->toPlainText().isEmpty());

        // 7b. External app clipboard (text + custom MIME) is preserved on vault lock even after KEEFI copied a table.
        include->setChecked(true);
        flush();
        click(page, "copyReviewWithTable");
        QVERIFY(clipboard->text().contains("88800"));
        auto* external = new QMimeData;
        external->setText("EXTERNAL_APP_SYNTHETIC_TEXT");
        external->setData("application/x-external-synthetic", QByteArray("EXTERNAL_SYNTHETIC_PAYLOAD"));
        clipboard->setMimeData(external);
        vault.lock();
        flush();
        QCOMPARE(clipboard->text(), QString("EXTERNAL_APP_SYNTHETIC_TEXT"));
        QVERIFY(clipboard->mimeData() != nullptr);
        QCOMPARE(clipboard->mimeData()->data("application/x-external-synthetic"),
                 QByteArray("EXTERNAL_SYNTHETIC_PAYLOAD"));
        QVERIFY(!include->isChecked() && shownTable(preview).isEmpty());

        // 7c. External clipboard with a different marker value is also preserved on lock.
        QVERIFY(vault.unlock(password));
        scopeBox->setCurrentIndex(scopeBox->findData(PersonalScope));
        calendar->setSelectedDate(day);
        flush();
        click(page, "copyReviewPrompt");
        QVERIFY(clipboard->text().contains(reviewRules()));
        auto* otherTag = new QMimeData;
        otherTag->setText("EXTERNAL_OTHER_MARKER_TEXT");
        otherTag->setData("application/x-keefi-local-review", QByteArray("OTHER_SYNTHETIC_MARKER"));
        clipboard->setMimeData(otherTag);
        vault.lock();
        flush();
        QCOMPARE(clipboard->text(), QString("EXTERNAL_OTHER_MARKER_TEXT"));
        clipboard->clear();
    }
};
QTEST_MAIN(ReportAiTest)
#include "tst_report_ai.moc"
