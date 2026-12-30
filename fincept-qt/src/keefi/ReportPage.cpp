#include "keefi/ReportPage.h"

#include "keefi/ActionControls.h"
#include "keefi/AssetsLedger.h"
#include "keefi/CompactControls.h"
#include "keefi/InfoButton.h"
#include "keefi/JournalDialogs.h"
#include "keefi/KeefiFonts.h"
#include "keefi/LocalComboBox.h"
#include "keefi/LocalWindowHelpers_p.h"
#include "keefi/PlainToolTip.h"
#include "keefi/PortfolioController.h"
#include "keefi/ReportProjection.h"
#include "keefi/ReportRefresh.h"
#include "keefi/ReportStatsView.h"
#include "keefi/ReportTable.h"
#include "keefi/ReviewPanel.h"
#include "keefi/SegmentedControlStyle.h"
#include "keefi/Vault.h"

#include <QCalendarWidget>
#include <QDateTime>
#include <QFrame>
#include <QGridLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QLabel>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTextCharFormat>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace keefi::report {
namespace {
using local_window_detail::button;
using local_window_detail::textLabel;
class Calendar final : public QCalendarWidget {
  public:
    explicit Calendar(QWidget* parent) : QCalendarWidget(parent) {
        setObjectName("reportCalendar");
        setAccessibleName(tr("매매일지 날짜 · 한국 시간"));
        setLocale(QLocale(QLocale::Korean, QLocale::SouthKorea));
        setVerticalHeaderFormat(NoVerticalHeader);
        setHorizontalHeaderFormat(ShortDayNames);
        setFirstDayOfWeek(Qt::Monday);
        bindThemePresentation(this, [this] {
            QTextCharFormat format;
            format.setForeground(themeColors().danger);
            setWeekdayTextFormat(Qt::Saturday, format);
            setWeekdayTextFormat(Qt::Sunday, format);
            for (bool next : {false, true}) {
                auto* action = findChild<QToolButton*>(next ? "qt_calendar_nextmonth" : "qt_calendar_prevmonth");
                if (!action)
                    continue;
                action->setAccessibleName(next ? tr("다음 달") : tr("이전 달"));
                action->setToolTip(action->accessibleName());
                action->setFocusPolicy(Qt::StrongFocus);
                action->setCursor(Qt::PointingHandCursor);
                const qreal scale = action->devicePixelRatioF();
                QPixmap icon(qRound(16 * scale), qRound(16 * scale));
                icon.setDevicePixelRatio(scale);
                icon.fill(Qt::transparent);
                QPainter painter(&icon);
                painter.setRenderHint(QPainter::Antialiasing);
                painter.setPen(QPen(themeColors().text2, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                const qreal side = next ? 6 : 10;
                painter.drawPolyline(QPolygonF{{side, 3}, {16 - side, 8}, {side, 13}});
                painter.end();
                action->setIcon(QIcon(icon));
            }
        });
        setSelectedDate(dayOf(QDateTime::currentMSecsSinceEpoch()));
        setMinimumDate(QDate(1970, 1, 2));
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        setThemeStyle(this, QStringLiteral(R"(
            QCalendarWidget QWidget#qt_calendar_navigationbar { background: ${surface}; border-radius: 6px; }
            QCalendarWidget QToolButton { color: ${text}; background: transparent; padding: 4px; min-height: 24px; }
            QCalendarWidget QToolButton:hover { background: ${rule}; }
            QCalendarWidget QToolButton:focus { border: 2px solid ${accent}; }
            QCalendarWidget QAbstractItemView { color: ${text}; selection-background-color: ${text};
                selection-color: ${bg}; border: 0; padding: 0; }
        )"));
    }
    void mark(const QSet<QDate>& entries) {
        dates_ = entries;
        updateCells();
    }
    void paintCell(QPainter* painter, const QRect& rect, QDate date) const override {
        QCalendarWidget::paintCell(painter, rect, date);
        if (!dates_.contains(date))
            return;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(Qt::NoPen);
        painter->setBrush(date == selectedDate() ? themeColors().bg : themeColors().accent);
        painter->drawEllipse(QPointF(rect.center().x(), rect.bottom() - 3), 2.1, 2.1);
        painter->restore();
    }

  private:
    QSet<QDate> dates_;
};
QString moneyOrDash(const QString& value, const QString& currency) {
    return showMoney(value, currency);
}
QString clockText(qint64 time) {
    return time ? QDateTime::fromMSecsSinceEpoch(time, seoul()).toString("HH:mm:ss") : QStringLiteral("—");
}
QString display(const QString& value) {
    return value.isEmpty() ? QStringLiteral("—") : value;
}
} // namespace

struct ReportPage::Private {
    ReportPage* q;
    Vault& vault;
    QPointer<PortfolioController> portfolio;
    Store store;
    std::unique_ptr<Refresh> refreshJob;
    std::unique_ptr<AssetsLedger> importReader;
    QPushButton* importButton = nullptr;
    StatsView* stats = nullptr;
    ReviewPanel* assistant = nullptr;
    QLabel* syncStatus = nullptr;
    QPushButton* syncButton = nullptr;
    QPushButton* symbolsButton = nullptr;
    QSet<QString> binanceScopes;
    bool initialDate = true;
    bool security = false, rebuilding = false;
    QStackedWidget* pages = nullptr;
    QWidget *locked = nullptr, *report = nullptr;
    QLabel *gateTitle = nullptr, *gateHint = nullptr, *notice = nullptr, *daily = nullptr;
    QPushButton *unlock = nullptr, *add = nullptr, *edit = nullptr, *relink = nullptr, *fills = nullptr;
    QLabel *date = nullptr, *state = nullptr, *coverage = nullptr, *problem = nullptr, *reported = nullptr;
    QLabel *change = nullptr, *deposit = nullptr, *profit = nullptr, *previous = nullptr;
    QWidget *sidebar = nullptr, *main = nullptr;
    QBoxLayout* columns = nullptr;
    Calendar* calendar = nullptr;
    QComboBox* selection = nullptr;
    QTabWidget* tabs = nullptr;
    ReportTable* table = nullptr;
    ReportTable* events = nullptr;
    QLabel* eventHint = nullptr;
    QLabel* empty = nullptr;
    QPlainTextEdit* details = nullptr;
    QList<Trade> trades;
    QStringList missing;
    QMap<QString, QString> liveScopes; // The connection that each scope of a verified account belongs to.
    QString selectedId;
    QString scope() const { return selection->currentData().toString(); }
    explicit Private(ReportPage* page, Vault& v, PortfolioController* controller)
        : q(page), vault(v), portfolio(controller), store(v) {}
    bool accessible() const { return security && store.isOpen(); }
    const Trade* current() const {
        if (selectedId.isEmpty())
            return nullptr;
        for (const auto& trade : trades)
            if (trade.id == selectedId)
                return &trade;
        return nullptr;
    }
    QString scopeName(const QString& scope) const {
        if (scope == PersonalScope)
            return tr("직접 작성·가져온 기록");
        const auto metadata = store.journal().sync.value(scope).toObject();
        if (metadata.value("aggregate").toBool()) {
            QStringList portfolios;
            const auto& sync = store.journal().sync;
            for (auto it = sync.constBegin(); it != sync.constEnd(); ++it)
                if (it.value().toObject().value("aggregate").toBool())
                    portfolios.append(it.key());
            if (portfolios.size() > 1)
                return tr("연결 계좌 전체 · 범위 %1").arg(portfolios.indexOf(scope) + 1);
            return tr("연결 계좌 전체");
        }
        // Looked up each time, as an account may be renamed while it is being read.
        const auto connection = liveScopes.value(scope, metadata.value("connection").toString());
        for (const auto& a : vault.accounts()) {
            if (a.id != connection)
                continue;
            const auto name = a.provider == "binance" ? QStringLiteral("USDⓈ-M")
                              : a.market == "spot"    ? tr("현물")
                                                      : tr("선물");
            return a.alias + " · " + name;
        }
        const auto index = store.journal().sync.keys().indexOf(scope);
        return index < 0 ? tr("이력 미확인") : tr("이전 연결 범위 %1").arg(index + 1);
    }
    QList<Trade> currentTrades() const {
        QList<Trade> result;
        const auto markets = tradeScopes(store.journal(), scope());
        for (const auto& t : trades)
            if (markets.contains(t.scope))
                result << t;
        return result;
    }
    QList<Day> currentDays() const {
        QList<Day> result;
        QSet<QDate> dates;
        for (const auto& d : store.journal().days)
            if (d.scope == scope())
                dates.insert(d.date);
        for (const auto& d : store.journal().statements)
            if (d.scope == scope())
                dates.insert(d.date);
        auto ordered = dates.values();
        std::sort(ordered.begin(), ordered.end());
        for (const auto& date : ordered)
            result << effectiveDay(store.journal(), date, scope());
        return result;
    }
    void message(const QString& text) {
        notice->setText(text);
        notice->setVisible(!text.isEmpty());
    }
    void arrange() {
        if (!columns)
            return;
        const bool narrow = q->width() < 890;
        columns->setDirection(narrow ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
        sidebar->setMaximumWidth(narrow ? QWIDGETSIZE_MAX : 346);
        sidebar->setMinimumWidth(narrow ? 0 : 310);
        calendar->setFixedHeight(narrow ? 230 : 295);
        table->setMinimumHeight(narrow ? 180 : 214);
    }
    void clear() {
        rebuilding = true;
        if (importReader)
            importReader->cancelWindowRead();
        setActionProgress(importButton, false, tr("가져오기"), tr("원장 확인 중…"));
        importButton->setEnabled(true);
        trades.clear();
        missing.clear();
        selectedId.clear();
        initialDate = true;
        liveScopes.clear();
        binanceScopes.clear();
        if (stats)
            stats->clear();
        if (syncStatus)
            syncStatus->clear();
        table->clear();
        events->clear();
        eventHint->clear();
        selection->clear();
        calendar->mark({});
        calendar->setSelectedDate(dayOf(QDateTime::currentMSecsSinceEpoch()));
        for (auto* field :
             {daily, date, state, coverage, reported, problem, change, deposit, profit, previous, notice, empty}) {
            field->clear();
            field->setToolTip({});
        }
        details->setPlainText({});
        fills->setChecked(false);
        pages->setCurrentWidget(locked);
        rebuilding = false;
    }
    void sync() {
        if (!security || !vault.isUnlocked()) {
            if (store.isOpen())
                store.clear();
            pages->setCurrentWidget(locked);
            gateTitle->setText(!security        ? tr("PC 잠금 보호를 확인해 주세요.")
                               : vault.exists() ? tr("금고가 잠겨 있어요")
                                                : tr("나만의 매매일지를 시작하세요"));
            gateHint->setText(tr("매매일지와 복기는 이 PC의 암호화 금고에서만 열 수 있어요."));
            unlock->setText(vault.exists() ? tr("금고 잠금 해제") : tr("금고 만들기"));
            unlock->setEnabled(security);
            return;
        }
        if (!q->isVisible())
            return;
        QString error;
        if (!store.load(&error)) {
            gateTitle->setText(tr("리포트를 열지 못했어요"));
            gateHint->setText(error);
            unlock->setText(tr("다시 열기"));
            unlock->setEnabled(true);
            pages->setCurrentWidget(locked);
            return;
        }
        pages->setCurrentWidget(report);
        refresh();
        refreshStatus();
    }
    void refresh() {
        // Scheduled reads may finish on the asset or chart page. The store
        // still commits there; defer expensive table projections until shown.
        if (!q->isVisible() || !accessible() || rebuilding)
            return;
        rebuilding = true;
        const auto& book = store.journal();
        trades = store.projectedTrades();
        missing = unlinkedReviews(book, trades);
        const auto before = scope();
        QStringList scopes{PersonalScope};
        if (refreshJob && portfolio) {
            for (const auto& account : verifiedAccounts(*portfolio, &vault)) {
                const auto& a = account.registration;
                if (a.provider == "binance")
                    binanceScopes.insert(account.scope);
                liveScopes.insert(account.scope, a.id);
            }
            scopes.append(liveScopes.keys());
        }
        QHash<QString, QString> names; // One account can hold thousands of trades.
        for (auto& t : trades) {
            if (!scopes.contains(t.scope))
                scopes << t.scope;
            if (!t.alias.isEmpty() || t.scope == PersonalScope)
                continue;
            if (!names.contains(t.scope))
                names.insert(t.scope, scopeName(t.scope));
            t.alias = names.value(t.scope);
        }
        for (const auto& d : book.days)
            if (!scopes.contains(d.scope))
                scopes << d.scope;
        for (const auto& d : book.statements)
            if (!scopes.contains(d.scope))
                scopes << d.scope;
        const QSignalBlocker block(selection);
        selection->clear();
        for (const auto& id : scopes)
            selection->addItem(scopeName(id), id);
        selection->setCurrentIndex(qMax(0, selection->findData(before)));
        if (initialDate && scopes.size() > 1 && book.trades.isEmpty() &&
            !book.days.contains(reviewKey(calendar->selectedDate(), PersonalScope))) {
            selection->setCurrentIndex(1);
            calendar->setSelectedDate(dayOf(QDateTime::currentMSecsSinceEpoch()).addDays(-1));
        }
        if (scopes.size() > 1 || !book.days.isEmpty() || !book.trades.isEmpty())
            initialDate = false;
        relink->setVisible(!missing.isEmpty());
        relink->setText(tr("복기 다시 연결 · %1건").arg(missing.size()));
        rebuilding = false;
        updateCalendar();
        renderDay();
        refreshStatus();
    }
    void updateCalendar() {
        if (!accessible() || rebuilding)
            return;
        QSet<QDate> marked;
        const auto markets = tradeScopes(store.journal(), scope());
        for (const auto& trade : trades)
            if (markets.contains(trade.scope)) {
                if (trade.opened)
                    marked.insert(dayOf(trade.opened));
                if (trade.closed)
                    marked.insert(dayOf(trade.closed));
                for (const auto& r : trade.realizations)
                    marked.insert(dayOf(r.time));
            }
        for (const auto& d : store.journal().days)
            if (d.scope == scope())
                marked.insert(d.date);
        for (const auto& d : store.journal().statements)
            if (d.scope == scope())
                marked.insert(d.date);
        for (auto it = store.journal().reviews.cbegin(); it != store.journal().reviews.cend(); ++it)
            if (it.key().startsWith("day/") && it.key().mid(15) == scope())
                marked.insert(QDate::fromString(it.key().mid(4, 10), Qt::ISODate));
        calendar->mark(marked);
    }
    void showDetails() {
        if (rebuilding || !accessible())
            return;
        selectedId = table->currentIndex().siblingAtColumn(0).data(Qt::UserRole).toString();
        const auto* t = current();
        edit->setEnabled(t != nullptr && !missing.contains(selectedId));
        fills->setVisible(t && !t->fills.isEmpty());
        if (!t) {
            details->clear();
            details->hide();
            return;
        }
        edit->setText(t->fills.isEmpty() ? tr("매매일지 수정") : tr("체결 복기"));
        auto text = tradeDescription(*t);
        if (!missing.contains(t->id)) {
            const auto r = store.journal().reviews.value(t->id);
            if (!r.memo.isEmpty())
                text += "\n" + r.memo;
            if (!r.tags.isEmpty())
                text += "\n#" + r.tags.join("  #");
            if (!r.draft.isEmpty())
                text += tr("\n검토 중인 복기 초안이 있어요.");
        }
        if (fills->isChecked())
            text += "\n\n" + originalFills(*t, store.journal()).join('\n');
        details->setPlainText(text);
        details->show();
    }
    void renderEvents(QDate day) {
        QList<Event> source;
        const auto target = scope();
        const auto markets = tradeScopes(store.journal(), target);
        QHash<QString, QString> names;
        if (store.journal().sync.value(target).toObject().value("aggregate").toBool())
            for (const auto& market : markets)
                names.insert(market, scopeName(market));
        for (const auto& e : store.journal().events)
            if (markets.contains(e.scope) && dayOf(e.time) == day)
                source.append(e);
        std::sort(source.begin(), source.end(),
                  [](const auto& a, const auto& b) { return a.time == b.time ? a.id < b.id : a.time < b.time; });
        const QStringList headers{
            tr("한국 시각"),     tr("구분"),     names.isEmpty() ? tr("거래소") : tr("거래소 · 계좌"),
            tr("시장"),          tr("종목"),     tr("원본 금액"),
            tr("체결 비용"),     tr("수량"),     tr("가격"),
            tr("체결·발생 UTC"), tr("기록 UTC"), tr("원본 ID"),
            tr("체결 ID"),       tr("주문 ID"),  tr("원본 유형")};
        events->display(
            headers, source.size(),
            [source, names](int i, int column) -> QString {
                const auto& e = source.at(i);
                switch (column) {
                    case 0:
                        return clockText(e.time);
                    case 1:
                        switch (e.kind) {
                            case Event::Kind::Fill:
                                return e.side == "BUY" ? tr("매수 체결") : tr("매도 체결");
                            case Event::Kind::Commission:
                                return tr("수수료 대조");
                            case Event::Kind::Realized:
                                return tr("실현손익 대조");
                            case Event::Kind::Funding:
                                return tr("펀딩비");
                            case Event::Kind::Deposit:
                                return tr("입금");
                            case Event::Kind::Withdrawal:
                                return tr("출금");
                            case Event::Kind::Transfer:
                                return tr("이체");
                            case Event::Kind::Other:
                                return display(e.sourceType);
                        }
                        return {};
                    case 2:
                        return names.isEmpty() ? e.provider : e.provider + " · " + names.value(e.scope);
                    case 3:
                        return e.market;
                    case 4:
                        return display(e.symbol);
                    case 5:
                        return showMoney(e.amount, e.currency);
                    case 6:
                        return showMoney(e.cost, e.costCurrency);
                    case 7:
                        return display(e.quantity);
                    case 8:
                        return display(e.price);
                    case 9:
                        return QDateTime::fromMSecsSinceEpoch(e.time, QTimeZone::UTC).toString(Qt::ISODateWithMs);
                    case 10:
                        return e.recorded ? QDateTime::fromMSecsSinceEpoch(e.recorded, QTimeZone::UTC)
                                                .toString(Qt::ISODateWithMs)
                                          : tr("—");
                    case 11:
                        return e.sourceId;
                    case 12:
                        return display(e.tradeRef);
                    case 13:
                        return display(e.orderId);
                    case 14:
                        return e.sourceType == NetOfFee ? tr("비용 뺀 손익") : display(e.sourceType);
                    default:
                        return {};
                }
            },
            {}, {5, 6, 7, 8});
        events->setColumnWidth(2, names.isEmpty() ? 94 : 184);
        events->setColumnWidth(9, 225);
        events->setColumnWidth(10, 225);
        eventHint->setText(source.isEmpty() ? tr("이 범위와 날짜에 확인된 원본 체결·수익 자료가 없어요.")
                                            : tr("체결 수수료는 양수가 비용, 음수가 환급입니다. 원장의 수수료와 "
                                                 "실현손익은 대조용으로만 쓰고 다시 더하거나 빼지 않아요."));
    }
    void renderDay() {
        if (rebuilding || !accessible())
            return;
        rebuilding = true;
        const auto day = calendar->selectedDate();
        const auto key = reviewKey(day, scope());
        const auto& book = store.journal();
        auto d = effectiveDay(book, day, scope());
        if (!d.date.isValid()) {
            d.date = day;
            d.scope = scope();
            d.currency = "KRW";
        }
        const auto summary = summarize(d);
        date->setText(QLocale(QLocale::Korean).toString(day, "yyyy년 M월 d일 dddd"));
        state->setText(summary.label());
        coverage->setText(
            tr("Asia/Seoul · %1 · %2 · %3")
                .arg(scopeName(scope()), d.source.isEmpty() ? tr("일간 기록") : d.source,
                     d.updated
                         ? tr("갱신 %1").arg(QDateTime::fromMSecsSinceEpoch(d.updated, seoul()).toString("MM-dd HH:mm"))
                         : tr("갱신 내역 없음")));
        const auto metadata = book.sync.value(scope()).toObject();
        const auto markets = tradeScopes(book, scope());
        const bool portfolioScope = metadata.value("aggregate").toBool();
        if (portfolioScope) {
            int observed = 0;
            QStringList labels;
            for (const auto& market : markets) {
                observed += book.days.contains(reviewKey(day, market));
                labels.append(scopeName(market));
            }
            labels.sort();
            auto detail =
                markets.isEmpty()
                    ? tr("이 범위에는 자산 마감 근거만 있어요. 시장별 거래는 위에서 계좌를 선택해 확인하세요.")
                    : tr("이력 조회 %1 / %2개 시장 · 확인한 거래만 표시 · %3")
                          .arg(observed)
                          .arg(markets.size())
                          .arg(labels.mid(0, 2).join(", "));
            if (markets.size() > 2)
                detail += tr(" 외 %1개").arg(markets.size() - 2);
            coverage->setText(coverage->text() + "\n" + detail);
        }
        const bool binance = binanceScopes.contains(scope()) || metadata.value("provider").toString() == "binance";
        symbolsButton->setVisible(binance && refreshJob);
        if (binance) {
            const auto names = metadata.value("queriedSymbols").toObject().value(dateKey(day)).toArray();
            QStringList shown;
            for (const auto& name : names)
                if (shown.size() < 4)
                    shown.append(name.toString());
            auto description = names.isEmpty()
                                   ? tr("확인한 체결 종목 없음 · 필요한 종목을 직접 추가할 수 있어요.")
                                   : tr("종목별 조회 %1개 · %2")
                                         .arg(names.size())
                                         .arg(shown.join(", ") + (names.size() > 4 ? tr(" 외") : QString{}));
            coverage->setText(coverage->text() + "\n" + description);
        }
        change->setText(moneyOrDash(summary.change, d.currency));
        deposit->setText(moneyOrDash(summary.deposit, d.currency));
        profit->setText(moneyOrDash(summary.profit, d.currency));
        for (auto* value : {change, deposit, profit})
            value->setToolTip(plainToolTip(value->text()));
        problem->setText(summary.reason);
        problem->setVisible(!summary.reason.isEmpty());
        reported->setVisible(!d.reportedPnl.isEmpty());
        reported->setText(d.reportedPnl.isEmpty()
                              ? QString{}
                              : tr("원본 일지에 적힌 손익  %1").arg(showMoney(d.reportedPnl, d.currency)));
        const auto prior = effectiveDay(book, day.addDays(-1), scope());
        const auto prev = summarize(prior);
        previous->setText(
            tr("기초 %1   →   기말 %2   ·   전날 투자손익 %3")
                .arg(showMoney(summary.opening, d.currency), showMoney(summary.closing, d.currency),
                     prior.currency == d.currency ? showMoney(prev.profit, d.currency) : QStringLiteral("—")));
        // No balance is read at exactly 00:00. Show when both sides of it were read.
        QStringList reads;
        const auto around = [&reads](const QString& name, const Observation& o) {
            if (o.complete && o.before > 0)
                reads << tr("%1 %2–%3").arg(name, clockText(o.before), clockText(o.after));
        };
        around(tr("기초"), d.opening);
        around(tr("기말"), d.closing);
        if (!reads.isEmpty())
            previous->setText(previous->text() + "\n" + tr("0시 앞뒤 잔고 확인 · %1").arg(reads.join(" · ")));
        previous->setToolTip(reads.isEmpty() ? QString{}
                                             : plainToolTip(tr("0시 직전과 직후에 읽은 잔고가 같을 때만 마감값으로 "
                                                               "인정하고, 0시 직전의 시세로 평가해요.")));
        const auto review = book.reviews.value(key);
        QStringList note;
        if (!review.plan.isEmpty())
            note << review.plan;
        if (!review.memo.isEmpty())
            note << review.memo;
        if (!review.tags.isEmpty())
            note << "#" + review.tags.join("  #");
        if (!review.draft.isEmpty())
            note << tr("검토 중인 복기 초안");
        daily->setText(note.isEmpty() ? tr("오늘 지킨 원칙과 다음 매매에서 바꿀 점을 적어 보세요.") : note.join("\n"));
        daily->setMaximumHeight(126);
        QStringList headings{tr("종목"), tr("거래소"), tr("방향"),      tr("진입"),
                             tr("종료"), tr("손익"),   tr("계획 준수"), tr("메모")};
        if (portfolioScope)
            headings[1] = tr("거래소 · 계좌");
        headings.append(book.columns);
        QList<int> visible;
        int select = 0;
        for (int i = 0; i < trades.size(); ++i) {
            const auto& trade = trades.at(i);
            if (!markets.contains(trade.scope) || !touchesDate(trade, day))
                continue;
            if (trade.id == selectedId)
                select = visible.size();
            visible.append(i);
        }
        // The table keeps no raw pointers into the store across a refresh.
        const auto pick = [visible, source = trades](int row) -> const Trade& { return source.at(visible.at(row)); };
        table->display(
            headings, visible.size(),
            [pick, portfolioScope, columns = book.columns, reviews = book.reviews,
             detached = QSet<QString>(missing.cbegin(), missing.cend())](int i, int j) -> QString {
                const auto& t = pick(i);
                switch (j) {
                    case 0:
                        return t.symbol;
                    case 1:
                        return portfolioScope && !t.alias.isEmpty() ? t.provider + " · " + t.alias : t.provider;
                    case 2:
                        return t.side == "BUY" ? tr("매수") : tr("매도");
                    case 3:
                        return t.openedDay ? tr("날짜만") : clockText(t.opened);
                    case 4:
                        return t.closedDay ? tr("날짜만") : clockText(t.closed);
                    case 5:
                        return showMoney(t.pnl, t.currency);
                    default:
                        break;
                }
                const auto review = detached.contains(t.id) ? Review{} : reviews.value(t.id);
                if (j == 6)
                    return display(review.plan);
                if (j == 7)
                    return review.memo;
                const auto& name = columns.at(j - 8);
                return review.columns.value(name, t.columns.value(name));
            },
            [pick](int row) { return pick(row).id; }, {5});
        const QList<int> widths{96, portfolioScope ? 184 : 94, 58, 84, 84, 119, 92, 128};
        for (int i = 0; i < headings.size(); ++i)
            table->setColumnWidth(i, widths.value(i, 124));
        table->horizontalHeader()->setStretchLastSection(true);
        empty->setText(scope() == PersonalScope
                           ? tr("이 날짜에 기록된 매매가 없어요.\n직접 추가하거나 기존 CSV·XLSX 일지를 가져오세요.")
                           : tr("이 날짜와 범위에서 확인한 매매가 없어요.\n직접 작성하거나 가져온 매매는 ‘직접 "
                                "작성·가져온 기록’에서 확인하세요."));
        empty->setVisible(visible.isEmpty());
        table->setVisible(!visible.isEmpty());
        if (!visible.isEmpty())
            table->setCurrentIndex(table->model()->index(select, 0));
        renderEvents(day);
        const auto scoped = currentTrades();
        stats->display(book, scoped, scope(), day);
        QStringList currencies;
        for (const auto& t : scoped)
            if (!t.currency.isEmpty() && !currencies.contains(t.currency))
                currencies.append(t.currency);
        for (const auto* days : {&book.days, &book.statements})
            for (const auto& value : *days)
                if (value.scope == scope() && !currencies.contains(value.currency))
                    currencies.append(value.currency);
        for (const auto& e : book.events)
            if (markets.contains(e.scope) && e.kind == Event::Kind::Funding && !currencies.contains(e.currency))
                currencies.append(e.currency);
        assistant->setContext(day, scope(), currencies);
        rebuilding = false;
        showDetails();
    }
    void refreshStatus() {
        if (!refreshJob)
            return;
        const bool working = refreshJob->busy();
        const bool eligible = !scope().isEmpty() && scope() != PersonalScope;
        const bool portfolioScope = store.journal().sync.value(scope()).toObject().value("aggregate").toBool();
        setActionProgress(syncButton, working, portfolioScope ? tr("마감 근거 확인") : tr("이력 다시 조회"),
                          tr("이력 조회 중…"));
        syncButton->setEnabled(accessible() && !working && eligible);
        syncButton->setToolTip(
            portfolioScope
                ? tr("선택한 날짜의 잔고·시세·입출금을 확인해요. 체결을 다시 조회하려면 해당 계좌를 선택하세요.")
            : eligible ? tr("선택한 범위와 날짜의 이력을 다시 확인해요.")
                       : tr("거래소 이력을 다시 조회하려면 위에서 연결 계좌를 선택하세요."));
        const auto message = refreshJob->status();
        syncStatus->setText(accessible() ? message : QString{});
        syncStatus->setVisible(!syncStatus->text().isEmpty());
    }
    void selectSaved(const QString& key, QDate day, const QString& destination = {}) {
        if (!accessible())
            return;
        // Change the range and date as a pair so an intermediate render
        // cannot replace the saved selection with a row from the old date.
        {
            const QSignalBlocker rangeBlock(selection);
            const QSignalBlocker dateBlock(calendar);
            if (!destination.isEmpty()) {
                const int row = selection->findData(destination);
                if (row >= 0)
                    selection->setCurrentIndex(row);
            }
            if (day.isValid())
                calendar->setSelectedDate(day);
        }
        selectedId = key;
        tabs->setCurrentIndex(0);
        updateCalendar();
        renderDay();
        refreshStatus();
        const auto saved = tr("이 PC의 암호화된 리포트에 저장했어요.");
        message(saved);
        QTimer::singleShot(3800, q, [this, saved] {
            if (notice->text() == saved)
                message({});
        });
    }
    void importFile() {
        if (!accessible())
            return;
        chooseLocalFile(
            q, store, tr("기존 매매일지 열기"), tr("일지 파일 (*.csv *.xlsx)"), {}, [this](const QString& path) {
                Workbook book;
                QString error;
                if (!openWorkbook(path, &book, &error)) {
                    message(error);
                    return;
                }
                const auto target = scope();
                const auto show = [this, target, book](bool ok, QList<AssetRecordId> ids, const QString& issue) {
                    if (!accessible())
                        return;
                    setActionProgress(importButton, false, tr("가져오기"), tr("원장 확인 중…"));
                    importButton->setEnabled(true);
                    if (!ok) {
                        message(tr("기존 원장과 대조하지 못해 가져오기를 중단했어요. %1").arg(issue));
                        return;
                    }
                    openImport(
                        q, store, book, ids,
                        [this](QDate first, const QString& destination) { selectSaved({}, first, destination); },
                        target, scopeName(target));
                };
                if (!portfolio || !portfolio->historyLedger()) {
                    show(true, {}, {});
                    return;
                }
                if (!importReader)
                    importReader = std::make_unique<AssetsLedger>(&vault, portfolio->historyLedger()->filePath());
                // The user may map any column to a provider ID in the next dialog.
                // Compare against all authenticated archives, without cancelling
                // the portfolio timeline or the background settlement reader.
                QSet<QString> candidates;
                for (const auto& sheet : std::as_const(book.sheets)) {
                    QSet<int> omitted;
                    for (int i = 0; i < sheet.headers.size(); ++i)
                        if (sensitiveColumn(sheet.headers.at(i)))
                            omitted.insert(i);
                    for (const auto& row : sheet.rows) {
                        for (int i = 0; i < row.size(); ++i) {
                            if (omitted.contains(i))
                                continue;
                            const auto value = row.at(i).trimmed();
                            if (!value.isEmpty() && value.size() <= 256)
                                candidates.insert(value);
                        }
                    }
                }
                setActionProgress(importButton, true, tr("가져오기"), tr("원장 확인 중…"));
                importReader->readMatchingIdsAsync(std::move(candidates), show);
            });
    }
};

ReportPage::ReportPage(Vault& vault, PortfolioController* controller, QWidget* parent)
    : QWidget(parent), d_(std::make_unique<Private>(this, vault, controller)) {
    setObjectName("reportPage");
    auto& d = *d_;
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    d.pages = new QStackedWidget(this);
    root->addWidget(d.pages);
    d.locked = new QWidget(d.pages);
    auto* lockedLayout = new QVBoxLayout(d.locked);
    lockedLayout->setAlignment(Qt::AlignCenter);
    d.gateTitle = textLabel({}, d.locked, "reportGateTitle");
    d.gateTitle->setProperty("type", "section");
    d.gateHint = textLabel({}, d.locked, "reportGateHint");
    d.gateHint->setProperty("type", "muted");
    d.unlock = button(tr("금고 열기"), "reportUnlock", d.locked);
    setActionRole(d.unlock, ActionRole::Primary);
    for (auto* l : {d.gateTitle, d.gateHint}) {
        l->setAlignment(Qt::AlignCenter);
        lockedLayout->addWidget(l);
    }
    lockedLayout->addWidget(d.unlock, 0, Qt::AlignHCenter);
    d.pages->addWidget(d.locked);
    connect(d.unlock, &QPushButton::clicked, this, [this] {
        if (d_->vault.isUnlocked())
            d_->sync();
        else if (d_->security)
            emit vaultRequested();
    });
    auto* scroll = new QScrollArea(d.pages);
    scroll->setObjectName("reportScroll");
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* canvas = new QWidget(scroll);
    auto* layout = new QVBoxLayout(canvas);
    layout->setContentsMargins(4, 8, 10, 10);
    layout->setSpacing(12);
    d.report = scroll;
    d.pages->addWidget(scroll);
    auto* actions = new QHBoxLayout;
    auto* title = textLabel(tr("리포트"), canvas);
    title->setProperty("type", "section");
    auto* info = new InfoButton(canvas);
    info->setObjectName("reportInfo");
    info->setInformation(
        tr("일간 손익과 매매 기록"),
        tr("기준 시간은 한국 표준시입니다. 하루는 00시부터 다음 날 00시 직전까지입니다.\n\n"
           "투자손익은 동일 범위의 기말 평가액에서 기초 평가액과 외부 순입금을 뺀 값입니다. "
           "마감 시각의 잔고·환율이나 입출금이 불완전하면 계산하지 않습니다.\n\n"
           "원본 일지의 손익은 별도로 표시합니다. 표에 나온 매매 손익과 일간 투자손익을 합산하지 마세요. "
           "CSV·XLSX 파일은 이 PC에서만 읽습니다. 옵션의 암호화 기록 이동에는 일지와 사진이 포함되지 않습니다. 앱을 "
           "닫고 같은 프로필의 금고와 리포트를 함께 백업하세요."));
    d.selection = new LocalComboBox(canvas);
    static_cast<LocalComboBox*>(d.selection)->setCompact();
    d.selection->setObjectName("reportScope");
    d.selection->setAccessibleName(tr("리포트 조회 범위"));
    d.selection->setMinimumWidth(140);
    actions->addWidget(title);
    actions->addWidget(info);
    actions->addSpacing(8);
    actions->addWidget(d.selection);
    actions->addStretch();
    auto* import = button(tr("가져오기"), "journalImportOpen", canvas);
    d.importButton = import;
    auto* out = button(tr("내보내기"), "journalExportOpen", canvas);
    d.add = button(tr("＋ 매매 기록"), "newJournalTrade", canvas);
    setActionRole(d.add, ActionRole::Primary);
    for (auto* b : {import, out, d.add}) {
        applyCompactButton(b);
        actions->addWidget(b);
    }
    layout->addLayout(actions);
    d.notice = textLabel({}, canvas, "reportNotice");
    d.notice->setProperty("type", "banner");
    d.notice->hide();
    layout->addWidget(d.notice);
    d.syncStatus = textLabel({}, canvas, "reportSyncStatus");
    d.syncStatus->setProperty("type", "muted");
    layout->addWidget(d.syncStatus);
    d.syncStatus->hide();
    d.relink = button({}, "reportRelink", canvas);
    d.relink->hide();
    layout->addWidget(d.relink, 0, Qt::AlignLeft);

    d.columns = new QHBoxLayout;
    d.columns->setSpacing(20);
    d.sidebar = new QWidget(canvas);
    auto* left = new QVBoxLayout(d.sidebar);
    left->setContentsMargins(0, 0, 0, 0);
    left->setSpacing(10);
    d.calendar = new Calendar(d.sidebar);
    left->addWidget(d.calendar);
    auto* dayActions = new QHBoxLayout;
    auto* yesterday = button(tr("어제"), "reportYesterday", d.sidebar);
    applyCompactButton(yesterday);
    d.syncButton = button(tr("이력 다시 조회"), "reportRefresh", d.sidebar);
    applyCompactButton(d.syncButton);
    d.syncButton->setToolTip(tr("선택한 날짜의 실제 체결과 비용 다시 조회"));
    d.syncButton->hide();
    d.symbolsButton = button(tr("조회 종목"), "reportSymbols", d.sidebar);
    applyCompactButton(d.symbolsButton);
    d.symbolsButton->hide();
    connect(d.symbolsButton, &QPushButton::clicked, this, [this] {
        if (d_->accessible())
            editReadSymbols(this, d_->store, d_->scope());
    });
    dayActions->addWidget(yesterday);
    dayActions->addWidget(d.syncButton);
    dayActions->addWidget(d.symbolsButton);
    dayActions->addStretch();
    left->addLayout(dayActions);
    connect(yesterday, &QPushButton::clicked, this,
            [this] { d_->calendar->setSelectedDate(dayOf(QDateTime::currentMSecsSinceEpoch()).addDays(-1)); });
    connect(d.syncButton, &QPushButton::clicked, this, [this] {
        if (!d_->refreshJob || !d_->accessible())
            return;
        if (d_->scope() != PersonalScope)
            d_->refreshJob->request(d_->calendar->selectedDate(), d_->scope());
        d_->refreshStatus();
    });
    auto* calendarHint = textLabel(tr("점이 있는 날짜에 기록이 있어요."), d.sidebar);
    calendarHint->setProperty("type", "muted");
    left->addWidget(calendarHint);
    auto* dailyHead = new QHBoxLayout;
    auto* review = textLabel(tr("일간 복기"), d.sidebar);
    review->setProperty("type", "section");
    auto* dailyEdit = button(tr("복기 작성"), "editDailyReview", d.sidebar);
    applyCompactButton(dailyEdit);
    dailyHead->addWidget(review);
    dailyHead->addStretch();
    dailyHead->addWidget(dailyEdit);
    left->addLayout(dailyHead);
    d.daily = textLabel({}, d.sidebar, "dailyJournalNote");
    d.daily->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    left->addWidget(d.daily);
    left->addStretch();
    d.columns->addWidget(d.sidebar);
    d.main = new QWidget(canvas);
    d.main->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    auto* right = new QVBoxLayout(d.main);
    right->setContentsMargins(0, 0, 0, 0);
    right->setSpacing(10);
    auto* dateRow = new QHBoxLayout;
    d.date = textLabel({}, d.main, "reportDate");
    d.date->setProperty("type", "section");
    d.state = textLabel({}, d.main, "reportStatus");
    d.state->setProperty("type", "badge");
    dateRow->addWidget(d.date);
    dateRow->addWidget(d.state);
    dateRow->addStretch();
    right->addLayout(dateRow);
    d.coverage = textLabel({}, d.main, "reportCoverage");
    d.coverage->setProperty("type", "muted");
    right->addWidget(d.coverage);
    auto* card = new QFrame(d.main);
    card->setProperty("card", true);
    auto* amounts = new QGridLayout(card);
    amounts->setContentsMargins(8, 8, 8, 8);
    amounts->setHorizontalSpacing(12);
    auto money = [&](int col, const QString& title, const char* name) {
        auto* caption = textLabel(title, card);
        caption->setProperty("type", "muted");
        auto* value = textLabel({}, card, name);
        value->setFont(KeefiFonts::font(FontRole::Title17));
        value->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        value->setAccessibleName(title);
        value->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        amounts->addWidget(caption, 0, col);
        amounts->addWidget(value, 1, col);
        amounts->setColumnStretch(col, 1);
        return value;
    };
    d.change = money(0, tr("총자산 변화"), "reportChange");
    d.deposit = money(1, tr("외부 순입금"), "reportDeposit");
    d.profit = money(2, tr("투자손익"), "reportProfit");
    right->addWidget(card);
    d.previous = textLabel({}, d.main, "reportPrevious");
    d.previous->setProperty("type", "muted");
    right->addWidget(d.previous);
    d.reported = textLabel({}, d.main, "reportImportedTotal");
    right->addWidget(d.reported);
    d.problem = textLabel({}, d.main, "reportProblem");
    d.problem->setProperty("type", "banner");
    right->addWidget(d.problem);
    d.tabs = new QTabWidget(d.main);
    d.tabs->setObjectName("reportTabs");
    d.tabs->setDocumentMode(true);
    d.tabs->tabBar()->setAccessibleName(tr("리포트 보기"));
    d.tabs->tabBar()->setExpanding(false);
    applySegmentedControlStyle(d.tabs->tabBar(), CompactButtonHeight);
    auto* journal = new QWidget(d.tabs);
    auto* rows = new QVBoxLayout(journal);
    rows->setContentsMargins(0, 8, 0, 0);
    d.table = new ReportTable(journal, "journalTrades");
    d.table->setAccessibleName(tr("선택한 날짜의 매매일지"));
    rows->addWidget(d.table, 1);
    d.empty = textLabel({}, journal, "reportEmpty");
    d.empty->setAlignment(Qt::AlignCenter);
    d.empty->setProperty("type", "muted");
    d.empty->setMinimumHeight(86);
    rows->addWidget(d.empty, 1);
    auto* selectionActions = new QHBoxLayout;
    d.edit = button(tr("매매일지 수정"), "editJournalTrade", journal);
    applyCompactButton(d.edit);
    d.fills = button(tr("원본 체결 보기"), "reportOriginalFills", journal);
    d.fills->setCheckable(true);
    applyCompactButton(d.fills);
    selectionActions->addWidget(d.edit);
    selectionActions->addWidget(d.fills);
    selectionActions->addStretch();
    rows->addLayout(selectionActions);
    d.details = new QPlainTextEdit(journal);
    d.details->setObjectName("reportTradeDetails");
    d.details->setAccessibleName(tr("진입·청산과 원본 체결 상세"));
    d.details->setReadOnly(true);
    d.details->setMinimumHeight(122);
    d.details->setMaximumHeight(210);
    setThemeStyle(
        d.details,
        QStringLiteral(
            "QPlainTextEdit { background: ${surface}; border: 1px solid ${rule}; padding: 8px; border-radius: 8px; }"
            "QPlainTextEdit:focus { border-color: ${accent}; }"));
    rows->addWidget(d.details);
    d.tabs->addTab(journal, tr("거래와 복기"));
    auto* statsScroll = new QScrollArea(d.tabs);
    statsScroll->setObjectName("reportStatsScroll");
    statsScroll->setWidgetResizable(true);
    statsScroll->setFrameShape(QFrame::NoFrame);
    d.stats = new StatsView(statsScroll);
    statsScroll->setWidget(d.stats);
    d.tabs->addTab(statsScroll, tr("주간·월간 통계"));
    auto* eventPage = new QWidget(d.tabs);
    auto* eventBody = new QVBoxLayout(eventPage);
    eventBody->setContentsMargins(0, 8, 0, 0);
    d.eventHint = textLabel({}, eventPage, "reportEventsHint");
    d.eventHint->setProperty("type", "muted");
    eventBody->addWidget(d.eventHint);
    d.events = new ReportTable(eventPage, "reportEvents");
    d.events->setAccessibleName(tr("거래소 체결·수익·비용 원본 대조"));
    eventBody->addWidget(d.events, 1);
    d.tabs->addTab(eventPage, tr("체결·비용 원장"));
    auto* reviewScroll = new QScrollArea(d.tabs);
    reviewScroll->setObjectName("reviewScroll");
    reviewScroll->setFrameShape(QFrame::NoFrame);
    reviewScroll->setWidgetResizable(true);
    d.assistant = new ReviewPanel(d.store, reviewScroll);
    reviewScroll->setWidget(d.assistant);
    d.tabs->addTab(reviewScroll, tr("내 AI로 복기하기"));
    connect(d.stats, &StatsView::daySelected, this, [this](QDate day) {
        d_->tabs->setCurrentIndex(0);
        d_->calendar->setSelectedDate(day);
        d_->table->setFocus();
    });
    right->addWidget(d.tabs, 1);
    d.columns->addWidget(d.main, 1);
    layout->addLayout(d.columns, 1);
    scroll->setWidget(canvas);
    connect(d.calendar, &QCalendarWidget::selectionChanged, this, [this] {
        d_->message({});
        d_->renderDay();
    });
    connect(d.selection, &QComboBox::currentIndexChanged, this, [this] {
        d_->updateCalendar();
        d_->renderDay();
        d_->refreshStatus();
    });
    connect(d.table->selectionModel(), &QItemSelectionModel::currentChanged, this, [this] { d_->showDetails(); });
    connect(d.table, &QTableView::activated, d.edit, [this] { d_->edit->click(); });
    connect(d.fills, &QPushButton::toggled, this, [this](bool open) {
        d_->fills->setText(open ? tr("원본 체결 접기") : tr("원본 체결 보기"));
        d_->showDetails();
    });
    connect(dailyEdit, &QPushButton::clicked, this, [this] {
        if (d_->accessible())
            editDailyReview(this, d_->store, d_->calendar->selectedDate(), d_->scope());
    });
    connect(import, &QPushButton::clicked, this, [this] { d_->importFile(); });
    connect(out, &QPushButton::clicked, this, [this] {
        if (d_->accessible())
            openExchange(this, d_->store, d_->currentTrades(), d_->currentDays(), d_->calendar->selectedDate());
    });
    connect(d.relink, &QPushButton::clicked, this, [this] {
        if (d_->accessible())
            confirmRelink(this, d_->store, d_->missing, d_->trades);
    });
    connect(d.add, &QPushButton::clicked, this, [this] {
        if (!d_->accessible())
            return;
        editTrade(this, d_->store, {}, d_->calendar->selectedDate(), true,
                  [this](const QString& key, QDate day) { d_->selectSaved(key, day, PersonalScope); });
    });
    connect(d.edit, &QPushButton::clicked, this, [this] {
        if (!d_->accessible() || !d_->current())
            return;
        editTrade(this, d_->store, *d_->current(), d_->calendar->selectedDate(), false,
                  [this](const QString& key, QDate day) { d_->selectSaved(key, day); });
    });
    connect(&d.store, &Store::cleared, this, [this] { d_->clear(); });
    connect(&d.store, &Store::changed, this, [this] { d_->refresh(); });
    connect(&vault, &Vault::stateChanged, this, [this] { d_->sync(); });
    connect(&vault, &Vault::accountAliasChanged, this, [this] { d_->refresh(); });
    d.arrange();
    d.sync();
}
ReportPage::~ReportPage() = default;
Store& ReportPage::store() {
    return d_->store;
}
void ReportPage::setSecurityReady(bool ready) {
    if (d_->security == ready)
        return;
    d_->security = ready;
    if (d_->refreshJob)
        d_->refreshJob->setActive(ready);
    d_->sync();
}
void ReportPage::enableAutomaticRefresh() {
    if (d_->refreshJob || !d_->portfolio)
        return;
    d_->refreshJob = std::make_unique<Refresh>(d_->vault, d_->store, d_->portfolio, Refresh::Inputs{});
    connect(d_->refreshJob.get(), &Refresh::changed, this, [this] { d_->refreshStatus(); });
    connect(&d_->vault, &Vault::accountsChanged, this, [this] {
        d_->liveScopes.clear();
        d_->binanceScopes.clear();
        d_->refresh();
    });
    connect(d_->refreshJob.get(), &Refresh::completed, this, [this](QDate, bool success) {
        // A successful commit has already emitted Store::changed.
        if (!success && isVisible())
            d_->refresh();
    });
    d_->syncButton->show();
    d_->refreshJob->setActive(d_->security);
    d_->refreshStatus();
}
void ReportPage::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    d_->sync();
}
void ReportPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    d_->arrange();
}

} // namespace keefi::report
