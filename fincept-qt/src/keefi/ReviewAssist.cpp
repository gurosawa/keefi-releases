#include "keefi/ReviewAssist.h"

#include <QRegularExpression>
#include <QSet>
#include <QStringList>

#include <algorithm>

namespace keefi::report {
QList<PromptTemplate> promptTemplates() {
    return {{"convert", "기존 일지 변환",
             "내가 제공한 표의 열 이름을 매매일지 양식에 맞추는 절차를 한국어로 안내해 줘. "
             "진입과 종료 시각, 시간대, 종목, 방향, 수량, 비용 포함 여부를 구분해 줘. "
             "일별 합계와 개별 체결은 따로 분류하고 모호한 열은 확인 질문으로 남겨 줘. 민감한 원본은 요구하지 마."},
            {"weekly", "주간 결산",
             "이번 주의 매매를 복기해 줘. 손익, 승률, 평균 이익과 손실, 계획 준수 건수에서 관찰할 수 있는 내용과 "
             "확인할 질문을 구분해 줘. "
             "다음 주에 확인할 행동 한 가지를 제안해 줘.",
             true},
            {"monthly", "월간 결산",
             "한 달의 일별 자산 관측과 투자손익을 구분해서 한국어 결산 초안을 작성해 줘. 입출금과 관측 누락이 낙폭 "
             "해석에 미치는 한계를 먼저 밝혀 줘. 다음 달 복기할 원칙 세 가지를 제안해 줘."},
            {"plan", "계획 준수 비교",
             "계획대로, 일부 변경, 충동 매매의 표본 수와 손익을 나란히 비교해 줘. 계획과 성과의 인과관계를 단정하지 "
             "말고 복기 질문을 만들어 줘."},
            {"mistakes", "실수 비교",
             "익명화된 실수 분류별 표본 수와 결과를 비교하고 재발을 줄이기 위한 매매 전 점검 항목을 작성해 줘. "
             "미기록은 실수가 없었다는 의미로 해석하지 마."},
            {"strategy", "전략과 종목 비교",
             "익명화된 전략별, 종목별 표본 수와 평균 손익을 따로 비교해 줘. 표본이 편중됐는지 알려 줘. 매매를 제안하지 "
             "말고 확인할 가설을 적어 줘."},
            {"time", "시간대 비교",
             "한국 시간의 진입 시간대별 성과와 실제 청산·비용 발생 시간대별 실현손익을 서로 다른 표로 설명해 줘. "
             "자정에 걸친 매매, 분할 체결, 완전 종료 시점과 표본 수에 주의해 줘."},
            {"custom", "내 템플릿",
             "키파이의 집계표가 있으면 근거가 있는 관찰과 아직 모르는 점을 나눠 줘. 내 매매 원칙을 돌아볼 수 있는 질문 "
             "세 가지를 제시해 줘."}};
}
QString reviewRules() {
    return QStringLiteral(
        "키파이가 계산한 값만 사용해 줘. 집계표가 없으면 필요한 집계 항목만 질문하고 수치를 만들지 마. "
        "누락 자료를 추정하거나 소표본에서 결론을 단정하지 마. 표본 수와 제외 사유를 함께 설명해 줘. "
        "진입 기준과 실현 기준은 같은 거래를 다른 시각으로 본 값이므로 중복 합산하지 마. 원본 일간 합계나 별도 "
        "펀딩비를 매매 손익에 더하지 마. "
        "통화가 다른 금액을 더하거나 고정 환율을 가정하지 마. 비용을 두 번 차감하지 마. "
        "원본 계산값은 바꾸지 말고 검토용 복기 초안으로 작성해 줘.");
}
namespace {
QRegularExpression pattern(const char* text) {
    return QRegularExpression(QString::fromUtf8(text), QRegularExpression::CaseInsensitiveOption |
                                                           QRegularExpression::ExtendedPatternSyntaxOption);
}
// A search that had to give up has not shown that nothing is there.
bool found(const QRegularExpression& shape, const QString& text) {
    const auto match = shape.match(text);
    return match.hasMatch() || !match.isValid();
}
QSet<QString> words(const char* list) {
    const auto parts = QString::fromUtf8(list).split(' ');
    return {parts.begin(), parts.end()};
}
// The text as it reads, in one spelling: full-width letters, decomposed Hangul,
// digits of other scripts and typographic dashes are read like ordinary ones.
// Circled letters and the like only number a list. Nothing is returned for a
// text with a character that nobody can see.
QString readable(QString text) {
    static const auto numbering =
        pattern(R"([\x{2160}-\x{217F}\x{249C}-\x{24E9}\x{3200}-\x{321E}\x{3260}-\x{327E}\x{1F110}-\x{1F149}])");
    static const auto presentation = pattern(R"([\x{FE0E}\x{FE0F}])");
    static const auto joiner = pattern(R"((?<=[\p{So}\p{Sk}])\x{200D}(?=\p{So}))"); // Between two emoji.
    static const auto unseen = pattern(R"(
        (?![\n\t]) (?: [\p{Cc}\p{Cf}\p{Zl}\p{Zp}\x{034F}\x{115F}\x{1160}\x{17B4}\x{17B5}]
                    | [\x{180B}-\x{180F}\x{2800}\x{FE00}-\x{FE0F}\x{E0100}-\x{E01EF}] ))");
    // A dot in the middle may stand for a dash, unless it lists two codes of six digits.
    static const auto dash = pattern(R"([\x{2010}-\x{2015}\x{2212}]|(?<=[0-9])
        (?!(?<=(?<![0-9])[0-9]{6}).[0-9]{6}(?![0-9]))[\x{B7}\x{2022}\x{2219}\x{22C5}\x{30FB}](?=[0-9]))");
    text = text.replace(numbering, QStringLiteral(" ")).normalized(QString::NormalizationForm_KC);
    text.replace(presentation, QString{}).replace(joiner, QString{}).replace(dash, QStringLiteral("-"));
    if (found(unseen, text))
        return {};
    for (auto& c : text)
        if (c.category() == QChar::Number_DecimalDigit)
            c = QChar(u'0' + c.digitValue());
    return text;
}
// Credentials by name, web addresses and template variables. The exceptions are
// the same words in a request about trading.
bool namesASecret(const QString& text) {
    static const auto names = pattern(R"(
          api[\s_-]*(?:key|secret|키|토큰|시크릿)
        | app[ _-]*(?:secret|key(?!s?[ ]+(?:mistake|rule|metric|lesson|takeaway|point|feature|habit|issue|stat)))
        | (?:access|private|wallet)[\s_-]*key | (?:access|refresh|auth|bot)[\s_-]*token
        | session[\s_-]*token(?!s?[ ]+(?:trad|perform|result|return|volume|pump))
        | (?:recovery|backup|wallet)[\s_-]*(?:phrase|seed|word|code|key)
        | (?:verification|security|login|one[\s_-]*time|2fa|mfa)[\s_-]*code(?!s?[ ]+(?:column|field|header))
        | (?:account|acct)[ _-]*(?:number|num(?![a-z])) | client[\s_-]*(?:id|secret) | secret | bearer | mnemonic
        | pass[ _-]*(?:w(?:or)?d|phrase|code|key) | authorization | keystore | x-mbx | ok-access
        | token\s*[:=](?!\s*(?&coin)) | seed[\s_-]*(?:phrase|word|key|backup|code|list)
        | seed\s*[:=](?!\s*(?:(?:about|around|krw|usdt?)[ ]?)?[$₩€¥£]?[ ]?[0-9])
        | (?<![a-z])(?:pwd?|t?otp|pin(?![\s-]*(?:bars?|바|down|points?|risk|the|it|to)(?![a-z])))(?![a-z])
        | (?<![a-z0-9])(?:[2m]fa(?![a-z])|(?:sk|pk|rk)[_-](?:proj|live|test|ant|or)|gh[opsur]_|github_pat
                         |xox[abeprs]-|glpat-|akia[0-9a-z]{4})
        | (?:액세스|엑세스|접근|리프레[시쉬]|갱신|인증|세션|보안|봇)\s*토큰 | (?:토큰|시크릿)\s*[:=](?!\s*(?&coin))
        | 인증\s*(?:정보|키|코드|문구|번호) | (?:개인|구글|본인|추가|2차|2단계)\s*인증 | 보안\s*(?:코드|카드|번호|키)
        | 일회용\s*(?:코드|번호|비밀|암호) | 핀\s*번호 | 비밀\s*(?:번호|문구|구문|단어|복구)
        | 비번(?![ ]?(?:날|주|근무|때|이라|이었|이던|인[ ]?날|일[ ]?때)) | 패스\s*(?:워드|프레이즈|코드|키)
        | 암호(?![ ]?(?:화폐|자산|통화)) | 니모닉 | 키스토어 | 앱\s*시크릿 | 클라이언트\s*(?:아이디|id|시크릿|키)
        | (?:비밀|개인|액세스|엑세스|접근|시크릿|복구|복원|백업)\s*키(?![움우워웠울운])
        | 앱\s*키(?![움우워웠울운고면자기니던지]|는[ ]?(?:습관|버릇|횟수|빈도|순간|시간|때|날|일|게|것|건|행동))
        | 시드\s*(?:문구|구문|단어|워드|프레이즈|번호|문장|백업|키(?![움우워웠울운]))
        | 시드\s*[:=](?!\s*(?:약|대략|총)?[ ]?(?:[$₩€¥£]?[ ]?[0-9]|[일이삼사오육칠팔구십백천만억조 ]+원))
        | (?:복구|복원|백업)\s*(?:문구|구문|단어|코드|시드|문장) | (?:계좌|체결)\s*번호 | 주문\s*(?:번호|id)
        | https?:// | www\. | \{\{ | \$\{
        (?(DEFINE)(?<coin> (?:btc|eth|sol|xrp|bnb|doge|ada|usd[tc]|shib|pepe|bitcoin|ethereum|solana|ripple)(?![a-z0-9])
                          |비트|이더|솔라나|리플|도지|에이다|테더|알트|페페|시바|수이|트론)))");
    return found(names, text);
}
// A stock code looks like a one-time code. It is one only where the text itself calls
// it so: behind the word for it, in brackets behind a name, or before the word "종목".
// It may be in quotes, have its name behind it, and be one of several. A word about a
// login, an account or an order says that it is none. A list then reads like one word,
// and what its brackets hold is still to be read. Funds are named after an index, so
// their names may hold a short number: KODEX 200, 미국S&P500, AI반도체TOP3+ or
// 200선물인버스2X. Few stocks have a sign or a number in their names. Behind any other
// word of Latin letters it is an account.
QString withoutStockCodes(const QString& text) {
    static const auto stocks = pattern(R"(
        (?: (?:종목[ ]?(?:코드|번호)?|티커|(?<![a-z])(?:tickers?|symbols?|stock[ ]codes?|krx(?=[ ]?:)))
              (?:으?로[는도]?|별로?|[은는이가을를도])?(?:[ ]?[:=])?[ ]?(?:[(\[][ ]?)?\K(?&list)
          | (?:로그인|(?<!한국전자|한국정보)인증|번호|코드|계좌|계정|비번|비밀|암호|접속|확인|(?<!사이버)보안|주문|체결|지갑
               |(?<!삼성)카드|승인|입력|문자|핀|(?<!유)아이디|회원|고객|사용자
               |(?<![a-z])(?:login|[a-z]{0,8}code|auth|account|acct|order|id|user|key|sms))
              (?:[은는이가을를로]|[ ]?[:=])?[ ]?(?:[0-9]{1,3}[ ]?)?["'‘“「『(\[]{0,2}[ ]?(?&code)(*SKIP)(*FAIL)
          | (?:[가-힣]\+?|(?<![!-~])(?:[0-9]?[a-z]{1,17}|[a-z]{1,4}&[a-z]{1,4}|s-oil|ent\.|e[18]|m83|cnt85)
               |[가-힣]&[a-z]{1,4}|(?&fund))
              (?:\((?:h|tr|전환|합성(?:[ ]?h)?|[a-z]{1,3}~[a-z]{1,3})\)b?)?\K[ ]?[(\[][ ]?(?&code)[ ]?[)\]](?![0-9])
          | (?<![!-'*-~‘“「『])(?: (?&list)(?=[ ]?[)\]]?[ ]?종목)
                                 | (?&one)(?&more)+(?&end)(?=[ ](?:두|세|네|[2-9])[ ]?(?:개[ ]?)?종목) ) )
        (?(DEFINE)
          (?<code> ["'‘“「『]?[aq]?[0-9]{4}(?:[0-9][0-9a-z]|[a-z][0-9])(?:\.k[sq])?(?![0-9a-z_-]|[.:][0-9a-z])["'’”」』]?)
          (?<index> kodex|tiger|kbstar|rise|ace|kindex|arirang|plus|hanaro|sol|kosef|kiwoom|time(?:folio)?|koact|focus
                   |trex|woori|won|unicorn|kcgi|sky|ibk|hk|k?top|s&p|nasdaq|kospi|kosdaq|krx|k(?=200)|csi|msci|esg
                   |topix|nikkei|nifty|star|vn(?=30)|a(?=50))
          (?<fund> (?:[가-힣]|(?<![!-~])(?&index))[ ]?[0-9]{1,3}(?:x|h|it|\+|esg|&gold|(?:plus)?(?:tr)?)
                   |(?:러셀|trf)[ ]?[0-9]{4}|200extop)
          (?<note> [(\[](?:[^()\[\]\n]|[(\[][^()\[\]\n]{0,20}[)\]]){1,60}[)\]])
          (?<one> (?&code)(?:[ ]?(?&note))?)
          (?<more> (?: [ ]?[,/&+\x{B7}\x{2022}\x{2219}\x{22C5}\x{30FB}][ ]?|(?:이?랑|이?나|하고|[와과])[ ]?
                     | [ ](?:및|또는|혹은|and|or)[ ]|(?:일[ ]?때|인[ ]?(?:날|경우|거래|매매|것))(?:[와과]|이?랑|하고|,)[ ] )
                   (?&one))
          (?<end> (?![,/]?[0-9a-z]))
          (?<list> (?&one)(?&more)*(?&end))))");
    static const auto beside = pattern(R"((?<=.)[(\[](?:[^()\[\]]|[(\[][^()\[\]]*[)\]])*[)\]])");
    QString result;
    qsizetype read = 0;
    for (auto it = stocks.globalMatch(text); it.hasNext();) {
        const auto codes = it.next();
        result += text.sliced(read, codes.capturedStart() - read) + QStringLiteral(" 종목");
        for (auto notes = beside.globalMatch(codes.captured().trimmed()); notes.hasNext();)
            result += ' ' + notes.next().captured();
        read = codes.capturedEnd();
    }
    return result + text.sliced(read);
}
// Digits belong in a request when they are a date, a time, an amount with a unit,
// an indicator or an instrument, and signs when they stand between words. Any
// other run of signs, letters and digits is an identifier or a password once it is
// long enough. A unit follows at once or after one space, because the next line
// or the next column of a table is about something else. A remark in brackets may
// follow at once, as in 2026-12-28(월) or $1,234.56(수수료 제외).
bool holdsAnIdentifier(const QString& source) {
    const auto text = withoutStockCodes(source);
    // An account or order is called by its name. A currency behind its number does not make it an amount.
    static const auto numbered = pattern(R"(
        (?:계좌|(?:주문|체결)(?!가(?![가-힣])|[ ]?가격)|account|acct|order|fill)
        (?:(?!금액|대금|잔고|잔액|평가|총액|수익|손실|손익|한도|규모|자산|예수금|증거금|이익|원금|목표|시드
             |size|value|equity|amount|profit|loss|limit|balance|worth|total|over|above|below|under|least|than)
           [^0-9\n]){0,16}
        (?!0\.|20[0-4][0-9][./-][0-9]{1,2}(?:[./-][0-9]{1,2})?(?![0-9])|[0-9]{1,2}/[0-9]{1,2}/20[0-4][0-9](?![0-9])
          |[0-9]{1,6}\.[0-9]{1,8}[ ]?(?:krw|usd|btc|eth|원|엔|달러|불|유로))
        [0-9](?:[ ./-]?[0-9]){6,}+
        (?![ ]?[만억천]?(?:원|엔|주|개|달러|불)(?:(?![가-힣])|[을를은는이의에도만과와씩])
          |[ ]?(?:일선|이평|이동|[a-z]{0,2}ma(?![a-z]))))");
    // One-time codes are shown as 3 + 3 digits. An index, a price or an average in that form has a context.
    static const auto halved = pattern(R"(
        (?<![0-9.,])
        (?: (?<!s&p[ ]|kospi[ ]|nasdaq[ ]|kodex[ ]|tiger[ ]|코스피[ ]|코스닥[ ]|나스닥[ ])
            [0-9]{3}[ ][0-9]{3}(?![0-9]|[.,][0-9])
          | (?<!승률[ ]|비율[ ]|rate[ ])[0-9]{3}[/-][0-9]{3}(?![0-9]|[.,][0-9]|분봉|(?:/[0-9]{1,3})?[ ]?(?&unit))
          | (?<!가|단|가[ ]|단[ ]|price[ ]|at[ ]|@)[0-9]{3}\.[0-9]{3}(?![0-9]|[ ]?(?&unit)) )
        (?(DEFINE)(?<unit> 원|엔|주(?![가-힣])|개|건|회|달러|불|유로|포인트|틱|배|%|[일주월]선|이평|이동
                          |[a-z]{0,2}ma(?![a-z])|(?:krw|usd[tc]?|eur|jpy|btc|eth)(?![a-z0-9]))))");
    // Authenticator keys and backup codes are written in groups of equal length, also in brackets or quotes.
    static const auto grouped = pattern(R"(
        (?:(?<![!-~])|(?<=["'(\[{<]))
        (?: (?=(?:[a-z0-9]{4}[ ]){2,}[a-z0-9]{4}(?&end))
            (?:[a-z0-9]{4}[ ])*? (?&four)[ ] (?:[a-z0-9]{4}[ ])*? (?&four)(?![a-z0-9])
          | (?:(?&code)[ ]){2}(?&code)(?&end) )
        (?(DEFINE)
          (?<end> (?![!-~])|(?=[(\[][ ]?[가-힣]|[)\]}"'>.,:;!?]))
          (?<known> (?:[a-z]?ma|rsi|atr|adx|cci|mfi|tp|sl|[qhmdw])[0-9]{1,3}(?![a-z0-9])
                   |[0-9]{1,3}(?:st|nd|rd|th|am|pm|min|[a-z]?ma|[mhdwxkr])(?![a-z0-9]))
          (?<four> (?!(?&known))(?=[0-9]*[a-z])(?=[a-z]*[0-9])[a-z0-9]{4})
          (?<code> (?!(?&known))(?=[0-9]*[a-z])(?=[a-z]*[0-9])[a-z0-9]{4,8}) ))");
    // A pass phrase with spaces: a short line of capitalized words with a sign and a number.
    static const QRegularExpression titled(
        QStringLiteral("^ *(?:[A-Z][A-Za-z]* ){0,5}[A-Z][A-Za-z]*[!@#$%^&*] ?[0-9]{2,4}[!@#$%^&*]? *(?:[(\\[].*)?$"),
        QRegularExpression::MultilineOption);
    for (const auto* shape : {&numbered, &halved, &grouped, &titled})
        if (found(*shape, text))
            return true;

    static const auto ordinary = pattern(R"(
        (?: (?<=[₩€¥£]|[₩€¥£][ ])(?&full)(?:[-~][₩€¥£]?(?&full))?(?&scale)
          | (?<=코스피|코스닥|나스닥|니케이|항셍|다우|지수|코스피[ ]|코스닥[ ]|나스닥[ ]|니케이[ ]|항셍[ ]|다우[ ]|지수[ ])
            [0-9]{2,5}(?:[-~][0-9]{2,5})?(?:pt?)?
          | [-+~"'()\[\]{<*\#/,.:;=&|>]{0,4}
            (?: (?&phrase) | (?&facts) | (?&brief)(?:[/,+&-](?:(?&brief)|[a-z]{1,5}))?(?![!?*]) )
            [-~"')\]}>,.:;!?*+/=|]{0,4} )
        (?:(?<![!-~])|(?![!-~])|(?=[(\[][ ]?[가-힣]))
        (?(DEFINE)
          # Letters only. Camel case with many humps and groups of equal length are tokens.
          (?<word> (?!(?-i:(?:[a-z]+[A-Z]+){4}))(?:[a-z]{1,17}|(?-i:[A-Z]?[a-z]{17,21}))(?![a-z0-9])(?:'[a-z]{1,2})?%?)
          (?<phrase> (?!(?:[a-z]{4}[_-]){3}|(?:[a-z]{5}[_-]){3}|(?:[a-z]{6}[_-]){3}|(?:[a-z]{8}[_-]){2})
                     (?&word)(?:[-/&.,:;+|_()<>=*~"\[\]]{1,3}(?&word)){0,15})

          # What may stand beside a number, joined by signs that cannot chain digit groups.
          (?<facts> (?:(?:(?&word)[:=<>@(]{1,3}(?&unitful)|(?:[a-z]{1,5}(?&joint))?(?&fact))
                       (?:(?&joint)(?:(?&word)[:=<>@(]{1,3}(?&unitful)|(?&fact))){0,9})
                    (?:(?&joint)[a-z]{1,5}(?![a-z0-9]))?)
          (?<joint> [,/~:+=<>*&|()]{1,3}|(?<![0-9])[-._]{1,2}|[-._]{1,2}(?![0-9]))
          (?<fact> (?&unitful)|(?&moment)|(?&named)|(?&ticker)|(?&number))
          (?<unitful> (?&money)|(?&count)|(?&rate))

          (?<full> (?:[0-9]{1,3}(?:,[0-9]{3})+|0|[1-9][0-9]{0,8})(?:\.[0-9]{1,8})?(?![0-9]))
          (?<few> (?:0|[1-9][0-9]{0,4}|[0-9]{1,3},[0-9]{3})(?:\.[0-9]{1,8})?(?![0-9]))
          (?<small> [0-9]{1,3}(?:\.[0-9]{1,8})?(?![0-9]))
          (?<number> [-+]?(?:[0-9]{1,3}(?:,[0-9]{3})+(?:\.[0-9]{1,8})?|[0-9]{1,2}\.[0-9]{1,8}|[0-9]{3}\.[0-9]{1,5}
                            |[0-9]{4,5}\.[0-9]{1,4}|[0-9]{6}\.[0-9]{1,2}|[0-9]{1,3}(?:-[0-9]{1,3})?|[0-9]{1,2}(?:-[0-9]){2}
                            |[0-9](?:\.[0-9]{1,2}){2})(?![0-9]))

          # The syllables with which a word goes on after a unit, at once or after a space.
          (?<tail> (?![가-힣a-z0-9])|(?=[을를은는이의에도만과와씩쯤대당째전후선권뿐밖및]|으로|로[ ]|로$|까지|부터|보다|마다|정도|어치
                      |짜리|미만|초과|넘|가량|안팎|내외|규모|수준|남짓|단위|인(?:데|지|[ ]|$)|입니다|였|예요|라[고도면]|나[ ]|가[ ]|가$))
          (?<near> (?![가-힣a-z0-9])|(?=[을를은는씩쯤]|짜리|정도|이상|이하|미만|초과|보다|까지|부터|어치|넘|가량|안팎))
          (?<stop> (?![a-z0-9+_=@\#$%^&*]))
          (?<per> (?:/(?:day|week|month|year|trade|share|contract|coin|lot|hour)(?![a-z0-9])|/(?=[가-힣]))?)
          (?<scale> (?:[ ]?[만억천조](?:[ ]?(?:원|달러|불|엔|유로))?(?&tail)
                      |[ ]?(?:k|mn?|bn?|million|billion)(?![a-z0-9]))?)
          (?<cash> (?:[만억천조]{1,2}[ ]?)?(?:원(?!가)|엔|불|달러|유로|위안|파운드|테더|코인(?!베이스|원)|계약|포인트))
          (?<code> (?:krw|usd[tc]?|eur|jpy|gbp|chf|hkd|cny|cad|aud|dollars?|won|yen|euros?)(?&stop))
          (?<asset> (?:btc|eth|bnb|sol|xrp|doge|ada|avax|dot|link|ltc|bch|trx|shib|pepe|sui|apt|arb|op|pol|matic|atom
                      |near|fil|ton|uni|aave|etc|hbar|xlm|wld|ondo|sei|inj|tia)(?&stop))
          (?<noun> (?:trade|day|hour|hr|minute|min|second|sec|week|month|year|time|point|pt|pip|tick|bp|word|character
                     |char|letter|sentence|sample|share|contract|lot|order|fill|win|losse|coin|bar|candle|session
                     |position|percent|dollar)s?(?&stop))
          (?<counter> 건|회|번|분|초|일|월|년|점|배|명|위|틱|선|대|자|봉|주|개|차|핍|행|줄|칸|장|프로|퍼센트|시간|글자|단어|거래일
                     |종목|거래|일선|일째|주차|개월|분기)
          (?<money> [-+]?(?: [$](?&full)(?:[-~][$]?(?&full))?(?&scale)(?&per)(?&stop)
                           | (?:(?&full)[ ]?[-~][ ]?)?(?&full)
                             (?: (?&cash)(?&tail)|[ ](?&cash)(?&near)|[ ]?(?&code)(?&per)|[$](?&stop)
                               | [만억천조]{1,2}(?&tail)|[ ][만억천조]{1,2}(?&near)|[ ]?[주개](?&near) )
                           | [1-9][0-9]{3,5}[ ]?(?:이상(?![하한])|이하|초과|미만|넘)))
          (?<count> [-+]?(?:(?&few)[ ]?[-~][ ]?)?(?&few)
                    (?:(?&counter)(?&tail)|[ ](?&counter)(?&near)|[ -]?(?:(?&asset)|(?&noun))(?&per)))
          (?<rate> [-+]?(?: (?:[0-9]{1,4}[-~])?(?:[0-9]{1,4}|[0-9]{1,3},[0-9]{3})(?:\.[0-9]{1,8})?%p?(?&per)
                          | (?:(?&small)[-~])?(?&small)
                            (?:-?(?:x|r|[kmb]|bn|[hdwsy]|ms|mo|[ap]m|bps?|pts?|pips?|mins?|hrs?|secs?|st|nd|rd|th|lots?
                                  |[a-z]?ma)|/(?:day|week|month|year|trade|session|hour)))(?![a-z0-9]))

          (?<month> (?:0?[1-9]|1[0-2])(?![0-9]))
          (?<date> (?:0?[1-9]|[12][0-9]|3[01])(?![0-9]))
          (?<year> 20[0-4][0-9](?![0-9]))
          (?<day> (?&year)(?:-(?&month)(?:-(?&date))?|/(?&month)(?:/(?&date))?|\.(?&month)(?:\.(?&date))?)
                 |(?:(?&month)/(?&date)|(?&date)/(?&month))/(?&year)
                 |2[0-9](?:-(?&month)-(?&date)|/(?&month)/(?&date)|\.(?&month)\.(?&date)))
          (?<clock> (?:[01]?[0-9]|2[0-4]):[0-5][0-9](?::[0-5][0-9](?:\.[0-9]{1,6})?)?
                    (?:[ap]m|z|[-+][0-9]{2}:?[0-9]{2})?(?![0-9:]))
          (?<moment> (?&day)(?:[t_](?&clock)|[-~](?&day))?|(?&clock)|(?&year)[-~/](?&year)
                    |20[2-4][0-9](?:0[1-9]|1[0-2])(?![0-9])
                    |(?&year)(?:q[1-4]|h[12]|-?w[0-5][0-9]|[ef])?(?![a-z0-9]|[-/][0-9])
                    |(?:(?:q[1-4]|h[12]|fy)[ '-]?|[1-4]q[ '-]?)(?:20[0-4][0-9]|[0-9]{2})(?![0-9]))

          (?<indicator> (?:[ehkstvwdz]?|sm|vw|zl|te|de)ma|rsi|n?atr|adx|cci|mfi|obv|roc|macd|a?vwap|twap|bb|boll(?:inger)?
                       |kc|keltner|dc|donchian|stoch(?:astic|rsi)?|supertrend|ichimoku|p?sar|williams|fib(?:onacci)?
                       |pivot|mom(?:entum)?|trix|std(?:ev)?|sigma|vol(?:ume)?|delta|cvd|oi|gap)
          (?<index> s&p|spx|spy|ndx|nasdaq|nas|nq|es|us|kospi|kosdaq|krx|nikkei|russell|dow|dji|dax|cac|ftse|hsi|stoxx
                   |topix|vix|msci|kodex|tiger)
          (?<label> strat(?:egy)?|setup|rule|plan|trades?|entry|exit|target|stop|tp|sl|be|level|support|resistance|wave|leg
                   |group|type|class|case|step|phase|stage|week|day|month|quarter|year|breakout|pullback|reversal
                   |scalp(?:ing)?|swing|trend|range|note|item|question|table|chart|page|part|section|sheet|col(?:umn)?|row
                   |line|ver(?:sion)?|v|no|nr|top|bottom|first|last|min|max|avg|mean|pattern|signal|system|model|test|round
                   |session|account|acct|samples?|wins?|loss(?:es)?|lots?|size|risk|rr?|score|grade|rank|tier|tag|label
                   |category|option|mistake|habit|goal|task|check|lev(?:erage)?|price|close|open|high|low|profit|pnl|p&l
                   |roi|mdd|dd|win-?rate|rate|ratio|long|short|[a-z])
          (?<named> (?:s&p|kospi|kosdaq|nasdaq|nikkei|nifty|russell|dow|dax|ndx|spx|vix|hsi|ftse)[ ]?[0-9]{2,5}
                      (?:[-~][0-9]{2,5}|tr|esg)?(?![a-z0-9])
                   |top[0-9]{1,2}(?:plus)?(?:tr)?(?![a-z0-9])|200extop(?![a-z0-9])|t[dr]f[ ]?[0-9]{4}(?![a-z0-9])
                   |(?:(?&indicator)|(?&index)|(?&label))(?:[\#_-]?[0-9]{1,3}(?:\.[0-9]{1,2})?)?(?![a-z0-9]))
          (?<quote> (?:usd[tc]?|krw|btc|eth|busd|fdusd|perp))
          (?<ticker> (?:1(?:0{2,4}|m|k)?)?[a-z]{1,10}[0-9]{0,2}[-_/]?(?&quote)(?::(?&quote))?(?:[_-](?:swap|perp|spot))?
                       (?:[_-]?2[0-9](?:0[1-9]|1[0-2])(?:0[1-9]|[12][0-9]|3[01]))?
                       (?:[-_.:]?[0-9]{1,3}[mhdw]|\.p|[-_.]perp)?(?![a-z0-9])
                    |(?:krw|btc|usdt?)[-_/](?:1(?:0{2,4}|m|k)?)?[a-z]{1,10}[0-9]{0,2}(?![a-z0-9]))
          (?<brief> (?![a-z0-9]{7})(?:[a-z]{1,4}[0-9]{1,3}[a-z]{0,2}|[0-9]{1,2}[a-z]{1,4})(?![a-z0-9])) ))");
    static const auto run = pattern("[!-~]+");
    static const auto suspicious = pattern(R"(
        \A["'(\[{<,.:;]* (?: (?=[!-~]*[0-9])(?:[!-~]*[0-9]{4}|[!-~]{8})
                           | [!-~]{18} | (?=[!-~]{8})[!-~]*[a-z][!@\#$^%?]+[a-z] | (?-i:[!-~]*?(?:[a-z]+[A-Z]+){4}) ))");
    static const auto closing = pattern(R"(["')\]}>,.:;]+\z)");
    qsizetype read = 0;
    for (auto it = run.globalMatch(text); it.hasNext();) {
        const auto next = it.next();
        if (next.capturedStart() < read)
            continue; // The unit of the amount before it.
        const auto known = ordinary.match(text, next.capturedStart(), QRegularExpression::NormalMatch,
                                          QRegularExpression::AnchorAtOffsetMatchOption);
        if (known.hasMatch() && known.capturedLength())
            read = known.capturedEnd();
        else if (found(suspicious, next.captured().remove(closing)))
            return true;
    }
    return false;
}
// What a word says about the text around it. The standard recovery word lists
// hold no word that is a clue to a sentence here. A list word that only looks
// like one is named.
enum class Hint { None, Listed, Sentence };
Hint hintOf(const QString& word) {
    const auto syllables =
        std::count_if(word.begin(), word.end(), [](QChar c) { return c >= QChar(0xAC00) && c <= QChar(0xD7A3); });
    if (syllables == 0) {
        static const QSet<QString> english = words(
            "the and are but for from has had how its not our out per she than their them these those was were which "
            "while who whole why with within without would your should could did each ever every after against anyway "
            "both broke came cannot down even gave got her here his however itself least less let made many may maybe "
            "might mine none past see set some take taken through too went compare analyze summarize chart trader loss "
            "ratio leverage drawdown bitcoin week worse bad clear show performance summary previous monday tuesday "
            "thursday friday saturday sunday january june november breakout pullback reversal momentum discipline "
            "portfolio crypto percent median sum value bias fear stress revenge template korean english row graph "
            "evaluate assess separate rank onto higher lower highest lowest biggest smallest largest lose lost won "
            "held stop support slippage commission whether given five fewer count watch weak worst written plain plus "
            "period propose streak map mark data expiry app instead prompt usdt eth ema rsi atr macd vwap manager "
            "expert date format header gross grade equity buy bought sold candle wick low think bullish bearish broker "
            "goal overall strength weakness versus mindset");
        static const QSet<QString> listed = words(
            "amazing boring bring ceiling daring during morning nothing pudding ring sibling sing spring sting swing "
            "thing wedding wing amused armed dohled feed hundred ihned lidojed logoped mixed naposled need pared "
            "podhled posed red rotoped sed seed shed soused speed tired used barely early easily family fly jelly "
            "lonely multiply only rally rely silly supply truly ugly chrt skrz smrk srst tvrz always ethics jeans lens "
            "lyrics news scissors series stairs kolaps aries bokorys dnes dodnes jueves kongres konkurs lunes martes "
            "obrys okres oves pires ples pokles prales rorejs stres tres univers valores viernes");
        static const QSet<QString> brief = words(
            "to of in is my on it if or at by we me so do be as an no up go us he am vs pl tp sl de la le en un et "
            "es el al se du au di da");
        static const QRegularExpression shape(QStringLiteral(
            "\\A(?:[a-z]+(?:ing|ed|ly)|[a-z]{2,}(?:[b-df-hj-np-rtv-z]s|es)|[b-df-hj-np-tv-xz]+|[a-z]{8}[^aeio])\\z"));
        const auto plain = word.toLower();
        if (word.size() < 3) // Letters and Roman numerals only number a list.
            return word.at(0).unicode() > 0x17F || brief.contains(plain) ? Hint::Sentence : Hint::None;
        const bool known = english.contains(plain) || (shape.match(plain).hasMatch() && !listed.contains(plain));
        return word.size() > 9 || known ? Hint::Sentence : Hint::Listed;
    }
    static const QString ordinals("가나다라마바사아자차카타파하");
    if (word.size() == 1)
        return ordinals.contains(word) ? Hint::None : Hint::Sentence;
    if (syllables < word.size() || word.size() > 4)
        return Hint::Sentence;
    static const QSet<QString> listed =
        words("가을 마을 올가을 한꺼번에 강의 명의 편의 항의 불만 비만 하지만 결과 불과 산부인과 소아과 안과 통과 학과 "
              "견해 방해 손해 올해 담요 중요 필요 북한 제한 역할 몸무게 이렇게 저렇게 고구려 염려 오히려 모든 어쨌든 "
              "여든 국가 물가 바닷가 어쩌다가 작가 증가 참가 창가 평가 경고 광고 금고 냉장고 신고 원고 이윽고 창고 "
              "충고 냉면 방면 수면 왜냐하면 장면 정면 표면 화면 마누라 오페라 카메라 콜라 그제서야 분야 그러나 바나나 "
              "세미나 교과서 독서 문서 순서 아나운서 엽서 용서 원서 이력서 질서 바다 사과 강도 강원도 경상도 별도 복도 "
              "속도 인도 전라도 정도 제주도 철도 충청도 태권도 횡단보도 근로 맘대로 수시로 스스로 의외로 이대로 저절로 "
              "제대로 종로 진로 킬로 통로 함부로 홀로 같이 고양이 길이 나들이 넥타이 놀이 높이 딸아이 많이 먹이 모퉁이 "
              "목걸이 사나이 송이 쌍둥이 엉덩이 원숭이 호랑이 개별 구별 성별 이별 차별 특별 법률 국어 단어 미디어 언어 "
              "오징어 용어 하드웨어 복숭아 아시아 참여 기운 행운 기온 체온 부친 서른 어른 얼른 웃어른 가난 비난 가운데 "
              "그토록 기록 목록 강아지 금지 나머지 마사지 마찬가지 먼지 바가지 반지 방지 번지 봉지 설거지 송아지 "
              "시아버지 어쩐지 에너지 오렌지 오로지 왠지 잡지 정지 청바지 편지 할아버지 현지 홈페이지");
    static const QSet<QString> endings = words("부터 처럼 만큼 이하 중인");
    static const QSet<QString> terms = words(
        "매매 손익 승률 손절 익절 수익 수수료 펀딩 레버리지 진입 청산 종목 표본 코인 비트 이더 거래 전략 복기 "
        "결산 비교 요약 낙폭 보유 종료 준수 분류 최대 최소 매수 매도 투자 잔고 입금 출금 입출금 급등 급락 하락 "
        "상승 횡보 분할 누적 돌파 눌림 지지 저항 추세 포지션 원칙 체크 일지 메모 태그 가설 패턴 지표 현물 체결 "
        "수량 단가 평단 이번 지난 어제 오후 하루 각각 따로 그리고 또는 혹은 위주 중심 자주 항목 문장 이유 주간 "
        "월간 일간 충동 차이 차트 계좌 대비 변동성 확대 직후 직전 추격 반복 심층 시간대 구간 공통점 파악 기복 "
        "드림 여부 추이 초안 양식 신호 빈도 제시 사례 진단 회고 총평 요인 문제점 기대값 승패 증감 상위 하위 분포 "
        "효과 성향 성과 실적 집계 분산 자금 자산 원금 시드 증거금 스캘핑 스윙 단타 단기 중기 종가 시가 고가 저가 "
        "목표가 물타기 불타기 추종 역추세 박스권 이평선 뉴스 공시 장중 개장 마감 삼성 하이닉스 현대차 기아 네이버 "
        "카카오 셀트리온 포스코 한화 두산 에코프로 테슬라 엔비디아 애플 솔라나 리플 도지 에이다 아발란체 폴카닷 "
        "체인링크 라이트코인 업비트 빗썸 바이낸스 키움 코스피 코스닥 나스닥 원화 테더 분기 문단 한국어 그래프 도표");
    static const QString particles(
        "을를은는이에의와과던된될며줘다까네죠됨엔만해요한할게려든가고면라야나서도로별률폭값씩쯤"
        "어아여워봐둬뤄눠져켜쳐지데듯록운온린킨친른난긴쁜픈낀뀐갈릴볼꿀킬");
    if (particles.contains(word.back()))
        return listed.contains(word) ? Hint::Listed : Hint::Sentence;
    return std::any_of(terms.begin(), terms.end(), [&](const QString& term) { return word.startsWith(term); }) ||
                   std::any_of(endings.begin(), endings.end(), [&](const QString& end) { return word.endsWith(end); })
               ? Hint::Sentence
               : Hint::Listed;
}
// Two list words that belong together in a request: "next month", "원인 분석".
// Both next to each other in a phrase drawn by chance are rare, twice hardly happens.
bool belongTogether(const QString& first, const QString& second) {
    static const QSet<QString> lead = words(
        "give tell help find explain review describe suggest check avoid write list then when before after between "
        "during only also often never always must what this that next same any first second one two three six ten "
        "common "
        "total average better best good long short spot open more much risk profit entry exit price market trade time "
        "원인 분석 개선 방법 정리 결과 평가 기준 점검 판단 손실 이익 실수 감정 계획 행동 규칙 질문 목록 작성 설명 제안 "
        "검토 의견 확인 예방 문제 위험 관리 습관 비율 비중 특징 변화 평균 전체 최근 다음");
    static const QSet<QString> follow = words(
        "month year day trade time entry exit order profit risk pattern item rule habit mistake issue strategy window "
        "reason result step question margin return size level setup trend market price position session review cost "
        "fee "
        "rate plan column table before what common "
        "분석 개선 방법 정리 부탁 평가 기준 점검 판단 확인 작성 설명 제안 검토 요청 질문 목록 의견 결과 원인 실수 손실 "
        "이익 순서 비율 비중 관리 희망 필요 규칙 목표 습관 문제 기간");
    return lead.contains(first) && follow.contains(second);
}
// Hangul without spaces, or with one only every few words, and other words
// written together. Two clues in every 24 syllables, the length of twelve short
// words, tell a sentence apart: syllables and terms that no list word contains
// and that two of them hardly ever make up where they meet.
bool looksLikeJoinedWords(const QString& text) {
    constexpr qsizetype PhraseSyllables = 24, PhraseChunks = 6, SentenceClues = 2;
    constexpr qsizetype PhraseLetters = 44, LongWord = 7, VeryLongWord = 12;
    static const auto kana = pattern(R"((?:\p{Hiragana}\s?){24})");
    if (found(kana, text))
        return true;
    static const auto chunk = pattern(R"([가-힣]+|[^\P{L}가-힣]{2,})");
    static const auto speech = pattern(R"(
        [줘를는있으던했까않없었봐떤였겠됐갔왔썼샀된] | 하고|에서|부터|처럼|보다|마다|세요|니다|해요|하는|해서|하게|이랑|드려
        | 매매|손익|승률|손절|익절|거래|이번|정리해|비교|분석해|체크|포지션|수수료|계획대로|충동|원칙|전략|종목|진입|청산|수익
        | 펀딩|레버리지|결산|요약|낙폭|보유|표본|추세|돌파|눌림|저항|코인|비트|이더|매도|투자|잔고|급등|급락|차트|계좌|크로스
        | 지킨|알려|골라|찾아|어긴|들을|많은|많아|수렴|줄여|늘려|바꿀|고칠|잘한|못한|뽑아|타이밍|바랍|해주|작성해|확인할)");
    QList<bool> clue, start;
    const auto phrase = [&clue, &start] {
        qsizetype clues = 0, chunks = 0;
        for (qsizetype i = 0; i < clue.size(); ++i) {
            clues += clue.at(i);
            chunks += start.at(i);
            if (i >= PhraseSyllables) {
                clues -= clue.at(i - PhraseSyllables);
                chunks -= start.at(i - PhraseSyllables + 1); // The first chunk counts wherever it began.
            } else if (i == 0) {
                chunks = 0;
            }
            if (i + 1 >= PhraseSyllables && chunks < PhraseChunks && clues < SentenceClues)
                return true;
        }
        return false;
    };
    qsizetype letters = 0, longs = 0, sentence = 0;
    for (auto it = chunk.globalMatch(text); it.hasNext();) {
        const auto word = it.next().captured();
        if (word.at(0) >= QChar(0xAC00) && word.at(0) <= QChar(0xD7A3)) {
            const auto first = clue.size();
            for (qsizetype i = 0; i < word.size(); ++i) {
                clue.append(false);
                start.append(i == 0);
            }
            for (auto found = speech.globalMatch(word); found.hasNext();)
                clue[first + found.next().capturedStart()] = true;
            if (word.size() > 1 && word.size() < 4 && hintOf(word) == Hint::Sentence)
                clue.last() = true;
            letters = longs = sentence = 0;
            continue;
        }
        if (phrase())
            return true;
        clue.clear();
        start.clear();
        // Other languages: a row of long words without the endings of ordinary ones.
        static const QRegularExpression ending(QStringLiteral(
            "(?:ing|ed|ly|ity|[ae]ncy|[ae]nce|ism|ist|ive|ous|[ai]ble|ion|ment|ness|ship|ful|less|s)\\z"));
        const auto plain = word.toLower();
        if (word.size() < LongWord) {
            letters = longs = sentence = 0;
            continue;
        }
        letters += word.size();
        ++longs;
        sentence += ending.match(plain).hasMatch() || (word.size() < 10 && hintOf(plain) == Hint::Sentence);
        if (letters >= PhraseLetters && (letters >= VeryLongWord * longs || 2 * sentence < longs))
            return true;
    }
    return phrase();
}
// A phrase is a run of at least twelve list words, whatever stands between them:
// spaces, commas, quotes, numbering or a few words of one's own. A run of the
// same length in a sentence carries more clues. Chinese lists consist of single
// characters, with or without spaces.
bool looksLikeRecoveryPhrase(QString text) {
    constexpr int PhraseWords = 12, WordsBetween = 4;
    // One word of a phrase may be misread, and one pair may arise by chance.
    constexpr int WordClue = 2, PairClue = 1, SentenceClues = 4;
    if (looksLikeJoinedWords(text))
        return true;
    static const auto numbering = pattern(R"(
        (?<![\p{L}\p{N}])
        (?: (?:no|nr|w|word|set|row|line|part|group|단어|세트|묶음|그룹|줄|행|칸)?[.\#\s]{0,2}[0-9]{1,2}\s*(?:to|~|-|부터)\s*
              [0-9]{1,2}(?:까지)?(?!\p{L})
          | (?:no|nr|word|set|row|line|part|group|단어|세트|묶음|그룹|줄|행|칸|[a-z])[.\#\s]{0,2}[0-9]{1,2}(?!\p{L})
          | [0-9]{1,2}[ ]?(?:st|nd|rd|th|번째|번|째|줄|행|칸)(?:[ ]?(?:줄|행|칸|단어|묶음))?(?:은|는|이|가)?(?!\p{L})
          | (?:첫|두|세|네|다섯|여섯|일곱|여덟|아홉|열(?:한|두|세|네|다섯|여섯|일곱|여덟|아홉)?|스무|스물(?:한|두|세|네))[ ]?번째
              (?:[ ]?(?:줄|행|칸|단어|묶음))?(?:은|는|이|가)?(?!\p{L})
          | (?:앞|뒤|끝|첫)(?!\p{L}) | [a-z가나다라마바사아자차카타파하][.):\]] | [ivxl]{1,6}[.):\]] ))");
    static const auto letters = pattern(R"((\p{Han})|[^\P{L}\p{Han}]+)");
    static const auto kana = pattern(R"(\p{Hiragana})");
    const bool japanese = kana.match(text).hasMatch(); // Chinese characters are part of its words.
    text.replace(numbering, QStringLiteral(" "));
    QList<int> run;        // What the last words say about a sentence.
    QList<int> candidates; // Where the last words stood that may be from a list.
    int clues = 0, position = 0;
    QString before;
    for (auto it = letters.globalMatch(text); it.hasNext();) {
        const auto next = it.next();
        const bool han = next.hasCaptured(1);
        const auto word = next.captured().toLower();
        const auto hint = han ? Hint::Listed : hintOf(word);
        if (hint == Hint::None)
            continue;
        run.append(hint == Hint::Sentence ? WordClue : belongTogether(before, word) ? PairClue : 0);
        before = word;
        clues += run.last();
        if (run.size() > PhraseWords)
            clues -= run.takeFirst();
        if (run.size() == PhraseWords && clues < SentenceClues)
            return true;
        ++position;
        if (run.last() || (han && japanese))
            continue;
        candidates.append(position);
        if (candidates.size() == PhraseWords)
            candidates.removeFirst();
        if (candidates.size() == PhraseWords - 1 && candidates.last() - candidates.first() < PhraseWords + WordsBetween)
            return true;
    }
    return false;
}
} // namespace
bool safeTemplate(const QString& text) {
    if (text.trimmed().isEmpty() || text.size() > 8192 || !text.isValidUtf16())
        return false;
    const auto read = readable(text);
    return !read.isEmpty() && !namesASecret(read) && !holdsAnIdentifier(read) && !looksLikeRecoveryPhrase(read);
}
QString composePrompt(const QString& text, QString* error) {
    if (error)
        error->clear();
    if (!safeTemplate(text)) {
        if (error)
            *error =
                QStringLiteral("분석 목적만 문장으로 입력해 주세요. 인증정보, 웹 주소와 템플릿 변수, 긴 식별자나 복구 "
                               "문구로 보이는 내용은 저장하거나 복사하지 않아요. 네 자리 이상인 숫자는 1,000이나 "
                               "1000원처럼 쉼표나 단위를 넣고, 종목은 이름이나 ‘종목코드 005930’처럼 적어 주세요.");
        return {};
    }
    return text.trimmed() + "\n\n" + reviewRules();
}
namespace {
QString numeric(const QString& value) {
    const auto normalized = number(value);
    return normalized.isEmpty() ? QStringLiteral("미확인") : normalized;
}
QString percent(const QString& value) {
    return value.endsWith('%') && !number(value.chopped(1)).isEmpty() ? value : QStringLiteral("미확인");
}
QString groupCaption(const QString& code, const QString& original, int index) {
    // Group labels can contain user-entered notes, account aliases or keys.
    // Keep only closed vocabularies and assign deterministic local ordinals.
    if (original.isEmpty() || original == "미기록")
        return QStringLiteral("미기록");
    if (code == "plan" && QStringList{"계획대로", "일부 변경", "충동 매매"}.contains(original))
        return original;
    if (code == "weekday" && QStringList{"월", "화", "수", "목", "금", "토", "일"}.contains(original))
        return original;
    static const QRegularExpression hour(QStringLiteral("\\A(?:[01][0-9]|2[0-3])시\\z"));
    if ((code == "entryHour" || code == "realizationHour") &&
        (hour.match(original).hasMatch() || original == "시각 미기재"))
        return original;
    return QStringLiteral("분류 %1").arg(index);
}
QString currencyLabel(const QString& code) {
    static const QSet<QString> allowed{"KRW", "USD",  "EUR",  "JPY", "GBP", "CHF", "HKD", "CNY", "CAD",
                                       "AUD", "USDT", "USDC", "BTC", "ETH", "BNB", "SOL", "XRP"};
    return allowed.contains(code) ? code : QStringLiteral("선택 통화");
}
} // namespace
Sheet analysisSheet(const Statistics& stats) {
    Sheet out;
    out.name = QStringLiteral("복기 집계");
    out.headers = {"집계 기준", "구분", "표본 수", "합계", "평균", "승률", "단위"};
    if (stats.until <= stats.from || stats.from <= 0)
        return out;
    const auto unit = currencyLabel(stats.currency);
    const auto dates = dateKey(dayOf(stats.from)) + " ~ " + dateKey(dayOf(stats.until - 1));
    const auto append = [&](const QString& group, const QString& label, const Metric& m, bool outcome) {
        out.rows.append({group, label, QString::number(m.count), numeric(m.total), numeric(m.average()),
                         outcome ? percent(m.winRate()) : QStringLiteral("해당 없음"), unit});
    };
    append(QStringLiteral("진입 기준"), dates, stats.entered, false);
    append(QStringLiteral("실현 기준"), dates, stats.exited, false);
    append(QStringLiteral("완전 종료 기준"), dates, stats.completed, true);
    if (stats.unassignedFunding.count)
        append(QStringLiteral("별도 펀딩비"), QStringLiteral("매매 손익에 미포함"), stats.unassignedFunding, false);
    out.rows.append({"일별 최대 낙폭",
                     "입출금 포함",
                     QString::number(stats.observations),
                     percent(stats.maxDrawdown),
                     {},
                     {},
                     "%"});
    out.rows.append({"일별 평가 누락", "자료 부족", QString::number(stats.missingDays), {}, {}, {}, "일"});
    out.rows.append({"이익 거래",
                     "완전 종료",
                     QString::number(stats.completed.wins),
                     numeric(stats.completed.gains),
                     numeric(stats.completed.averageGain()),
                     {},
                     unit});
    out.rows.append({"손실 거래",
                     "완전 종료",
                     QString::number(stats.completed.losses),
                     numeric(stats.completed.lossesTotal),
                     numeric(stats.completed.averageLoss()),
                     {},
                     unit});
    const QList<QPair<QString, QString>> groups{{"plan", "계획 준수"},
                                                {"strategy", "전략"},
                                                {"mistake", "실수"},
                                                {"symbol", "종목"},
                                                {"weekday", "종료 요일"},
                                                {"entryHour", "진입 시간대"},
                                                {"realizationHour", "실현 시간대"}};
    for (const auto& [code, caption] : groups) {
        const auto values = stats.groups.value(code);
        int index = 0;
        for (auto it = values.cbegin(); it != values.cend(); ++it)
            append(caption, groupCaption(code, it.key(), ++index), it.value(),
                   code != "realizationHour" && code != "entryHour");
    }
    QMap<QString, int> reasons;
    for (auto it = stats.exclusions.cbegin(); it != stats.exclusions.cend(); ++it)
        reasons[knownExclusion(it.key()) ? it.key() : QStringLiteral("기타 근거 부족")] += it.value();
    for (auto it = reasons.cbegin(); it != reasons.cend(); ++it)
        out.rows.append({"승패 제외", it.key(), QString::number(it.value()), {}, {}, {}, "건"});
    for (auto it = stats.dailyProfit.cbegin(); it != stats.dailyProfit.cend(); ++it)
        out.rows.append({"일별 투자손익", dateKey(it.key()), "1", numeric(it.value()), {}, {}, unit});
    for (auto it = stats.reportedOnly.cbegin(); it != stats.reportedOnly.cend(); ++it)
        out.rows.append({"원본 일간 합계 · 참고", dateKey(it.key()), "1", numeric(it.value()), {}, {}, unit});
    return out;
}
QString previewTable(const Sheet& sheet) {
    QStringList lines{sheet.headers.join('\t')};
    for (const auto& row : sheet.rows)
        lines.append(row.join('\t'));
    return lines.join('\n');
}
} // namespace keefi::report
