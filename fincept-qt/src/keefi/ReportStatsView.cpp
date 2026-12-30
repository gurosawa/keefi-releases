#include "keefi/ReportStatsView.h"

#include "keefi/ActionControls.h"
#include "keefi/CompactControls.h"
#include "keefi/KeefiFonts.h"
#include "keefi/LocalComboBox.h"
#include "keefi/LocalWindowHelpers_p.h"
#include "keefi/MovementColorPolicy.h"
#include "keefi/PlainToolTip.h"
#include "keefi/ReportTable.h"

#include <QDateTime>
#include <QGridLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace keefi::report {
namespace {
using local_window_detail::textLabel;
class EquityCurve final : public QWidget {
  public:
    explicit EquityCurve(QWidget* parent) : QWidget(parent) {
        setObjectName("reportCurve");
        setAccessibleName(tr("일별 기말 평가액 곡선"));
        setMinimumHeight(142);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        bindThemePresentation(this, [this] { update(); });
    }
    void display(const Statistics& data) {
        values_ = data.balances;
        currency_ = data.currency;
        first_ = dayOf(data.from);
        last_ = dayOf(data.until - 1);
        QStringList description;
        for (auto i = values_.cbegin(); i != values_.cend(); ++i)
            description << dateKey(i.key()) + " " + showMoney(i.value(), currency_);
        setAccessibleDescription(description.join(", "));
        update();
    }

  protected:
    void paintEvent(QPaintEvent*) override {
        const auto& theme = themeColors();
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(theme.surface);
        painter.drawRoundedRect(rect(), 9, 9);
        painter.setFont(KeefiFonts::font(FontRole::Caption12));
        painter.setPen(theme.text2);
        if (values_.isEmpty()) {
            painter.drawText(rect().adjusted(16, 6, -16, -6), Qt::AlignCenter | Qt::TextWordWrap,
                             tr("마감 평가액이 있는 날부터 자산 곡선을 표시해요."));
            return;
        }
        const auto low = std::min_element(values_.cbegin(), values_.cend(), [](const QString& a, const QString& b) {
            return a.toDouble() < b.toDouble();
        });
        const auto high = std::max_element(values_.cbegin(), values_.cend(), [](const QString& a, const QString& b) {
            return a.toDouble() < b.toDouble();
        });
        const double ymin = low->toDouble(), ymax = high->toDouble();
        const QRectF plot = QRectF(rect()).adjusted(14, 30, -14, -26);
        const auto firstLabel = first_.toString("MM.dd"), lastLabel = last_.toString("MM.dd");
        painter.drawText(
            rect().adjusted(14, 6, -14, 0), Qt::AlignTop | Qt::AlignLeft,
            painter.fontMetrics().elidedText(
                tr("일별 기말 평가액  ·  %1 – %2").arg(showMoney(*low, currency_), showMoney(*high, currency_)),
                Qt::ElideRight, width() - 30));
        painter.drawText(rect().adjusted(14, 0, -14, -5), Qt::AlignBottom | Qt::AlignLeft, firstLabel);
        painter.drawText(rect().adjusted(14, 0, -14, -5), Qt::AlignBottom | Qt::AlignRight, lastLabel);
        painter.setPen(QPen(theme.rule, 1, Qt::DashLine));
        for (int n = 0; n <= 2; ++n) {
            const auto y = plot.top() + n * .5 * plot.height();
            painter.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
        }
        QDate prev;
        QPointF before;
        painter.setPen(QPen(theme.accentText, 2, Qt::SolidLine, Qt::RoundCap));
        painter.setBrush(theme.accentText);
        for (auto i = values_.cbegin(); i != values_.cend(); ++i) {
            const double x =
                plot.left() + plot.width() * first_.daysTo(i.key()) / qMax<qint64>(1, first_.daysTo(last_));
            const double y = ymax > ymin ? plot.bottom() - plot.height() * (i->toDouble() - ymin) / (ymax - ymin)
                                         : plot.center().y();
            if (!std::isfinite(x) || !std::isfinite(y))
                continue;
            const QPointF pt(x, y);
            if (prev.isValid() && prev.daysTo(i.key()) == 1)
                painter.drawLine(before, pt);
            painter.drawEllipse(pt, 2.3, 2.3);
            prev = i.key();
            before = pt;
        }
    }

  private:
    QDate first_, last_;
    QString currency_;
    QMap<QDate, QString> values_;
};
QString valueOrDash(const QString& v) {
    return v.isEmpty() ? QStringLiteral("—") : v;
}
QString money(const QString& amount, const Statistics& stats) {
    return showMoney(amount, stats.currency);
}
LocalComboBox* select(QWidget* parent, const char* name, const QString& caption) {
    auto* box = new LocalComboBox(parent);
    box->setObjectName(name);
    box->setAccessibleName(caption);
    box->setCompact();
    return box;
}
QTableWidget* grid(QWidget* parent, const char* name) {
    auto* table = new QTableWidget(parent);
    table->setObjectName(name);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setShowGrid(false);
    table->verticalHeader()->hide();
    table->setMinimumHeight(145);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->horizontalHeader()->setMinimumSectionSize(74);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    return table;
}
QTableWidgetItem* entry(const QString& value) {
    auto* item = new QTableWidgetItem(value);
    item->setToolTip(plainToolTip(value));
    return item;
}
} // namespace

struct StatsView::Private {
    StatsView* q;
    Journal journal;
    QList<Trade> trades;
    QString scope;
    QDate selected;
    Statistics stats;
    LocalComboBox *period = nullptr, *currency = nullptr, *group = nullptr, *basis = nullptr, *beginHour = nullptr,
                  *endHour = nullptr;
    QLabel *range = nullptr, *ledger = nullptr, *score = nullptr, *coverage = nullptr, *groupNote = nullptr,
           *band = nullptr;
    QTableWidget* calendar = nullptr;
    ReportTable* rows = nullptr;
    EquityCurve* curve = nullptr;
    void updateGroups() {
        const auto key = group->currentData().toString();
        const auto buckets = stats.groups.value(key);
        const bool partial = key == "realizationHour";
        QStringList columns{group->currentText(), tr("표본 수"), tr("손익 합계"), tr("평균 손익")};
        if (!partial)
            columns << tr("승률");
        auto order = buckets.keys();
        if (key == "weekday") {
            QStringList weekday;
            for (int i = 1; i <= 7; ++i) {
                const auto name = QLocale(QLocale::Korean).dayName(i, QLocale::ShortFormat);
                if (order.contains(name))
                    weekday.append(name);
            }
            order = weekday;
        }
        rows->display(columns, order.size(),
                      [order, buckets, unit = stats.currency](int row, int column) -> QString {
                          const auto& name = order.at(row);
                          if (!column)
                              return name;
                          const auto metric = buckets.value(name);
                          switch (column) {
                              case 1:
                                  return QString::number(metric.count);
                              case 2:
                                  return showMoney(metric.total, unit);
                              case 3:
                                  return showMoney(metric.average(), unit);
                              case 4:
                                  return metric.winRate();
                              default:
                                  return {};
                          }
                      },
                      {}, {1, 2, 3, 4});
        groupNote->setText(
            partial ? tr("실현 시각별 · 부분 청산과 펀딩은 발생 시점에 반영해요. 같은 매매가 여러 시간대에 포함될 수 "
                         "있어요.")
            : key == "entryHour"
                ? tr("진입 시각별 · 이 기간에 진입한 뒤 완전히 종료된 매매의 전체 손익입니다.")
                : tr("완전 종료 기준 · 승률은 승리 건수 ÷ 손익이 확인된 종료 건수입니다. 본전도 표본에 포함합니다."));
        if (buckets.isEmpty())
            groupNote->setText(tr("이 기준으로 집계할 표본이 없어요. ") + groupNote->text());
    }
    void updateBand() {
        if (!selected.isValid() || scope.isEmpty())
            return;
        const auto first = beginHour->currentData().toInt(), end = endHour->currentData().toInt();
        const auto span = statistics(trades, journal, scope, currency->currentText(),
                                     midnight(selected) + first * 3600000LL, midnight(selected) + end * 3600000LL);
        const auto noClock = span.exclusions.value(QStringLiteral("시각 미기재"));
        band->setText(first >= end ? tr("시작보다 늦은 종료 시각을 선택해 주세요.")
                                   : tr("%1 · %2시 이상 %3시 미만 · 진입 %4 (%5건) · 실현 %6 (%7건)")
                                             .arg(dateKey(selected))
                                             .arg(first)
                                             .arg(end)
                                             .arg(money(span.entered.total, span))
                                             .arg(span.entered.count)
                                             .arg(money(span.exited.total, span))
                                             .arg(span.exited.count) +
                                         (noClock ? tr(" · 시각 미기재 %1건 제외").arg(noClock) : QString{}));
    }
    void compute() {
        if (!selected.isValid() || scope.isEmpty() || currency->currentText().isEmpty())
            return;
        const bool weekly = period->currentIndex() == 0;
        const auto first =
            weekly ? selected.addDays(1 - selected.dayOfWeek()) : QDate(selected.year(), selected.month(), 1);
        const auto end = weekly ? first.addDays(7) : first.addMonths(1);
        stats = statistics(trades, journal, scope, currency->currentText(), midnight(first), midnight(end));
        range->setText(tr("%1 – %2 · 한국 시간").arg(dateKey(first), dateKey(end.addDays(-1))));
        ledger->setText(tr("진입 기준 %1 (%2건)    ·    실현 기준 %3 (%4건)\n같은 매매를 두 기준으로 나눠 봅니다. 두 "
                           "수치를 더하지 마세요.")
                            .arg(money(stats.entered.total, stats))
                            .arg(stats.entered.count)
                            .arg(money(stats.exited.total, stats))
                            .arg(stats.exited.count));
        if (stats.unassignedFunding.count)
            ledger->setText(ledger->text() + tr("\n매매에 연결하지 못한 펀딩비 %1 (%2건) · 위 손익과 별도 표시")
                                                 .arg(money(stats.unassignedFunding.total, stats))
                                                 .arg(stats.unassignedFunding.count));
        const auto& done = stats.completed;
        score->setText(tr("완전 종료 %1건   ·   승률 %2   ·   평균 %3   ·   평균 이익 %4   ·   평균 손실 %5")
                           .arg(done.count)
                           .arg(valueOrDash(done.winRate()), money(done.average(), stats),
                                money(done.averageGain(), stats), money(done.averageLoss(), stats)));
        coverage->setText(tr("일별 최대 낙폭 %1 · 관측 %2일, 누락 %3일 · 입출금 포함\n%4")
                              .arg(valueOrDash(stats.maxDrawdown))
                              .arg(stats.observations)
                              .arg(stats.missingDays)
                              .arg(exclusionSummary(stats)));
        curve->display(stats);
        calendar->clearContents();
        const int offset = first.dayOfWeek() - 1;
        const int weeks = (offset + int(first.daysTo(end)) + 6) / 7;
        calendar->setRowCount(weeks);
        calendar->setFixedHeight(weeks * 54 + 48);
        for (auto day = first; day < end; day = day.addDays(1)) {
            const int i = offset + int(first.daysTo(day));
            const auto alternative = stats.dailyRealized.value(day);
            const auto investment = stats.dailyProfit.value(day);
            const auto source = effectiveDay(journal, day, scope);
            const auto reported = source.currency == stats.currency ? source.reportedPnl : QString{};
            const auto value = basis->currentIndex() == 0   ? investment
                               : basis->currentIndex() == 1 ? alternative
                                                            : reported;
            const auto amount = showMoney(value, {}).trimmed();
            const auto formatted = !value.isEmpty() && value != "0" && !value.startsWith('-') ? "+" + amount : amount;
            auto* item = entry(day.toString("M/d") + "\n" + formatted);
            item->setTextAlignment(Qt::AlignCenter);
            item->setData(Qt::UserRole, day);
            item->setToolTip(plainToolTip(
                tr("%1 · 투자손익 %2 · 실현 기준 %3 · 원본 %4")
                    .arg(dateKey(day), money(investment, stats), money(alternative, stats), money(reported, stats))));
            item->setData(Qt::AccessibleTextRole, item->toolTip());
            if (!value.isEmpty() && value != "0")
                item->setForeground(MovementColorPolicy::colorFor(q, value.startsWith('-') ? MovementDirection::Down
                                                                                           : MovementDirection::Up));
            calendar->setItem(i / 7, i % 7, item);
            if (day == selected)
                calendar->setCurrentCell(i / 7, i % 7);
        }
        updateGroups();
        updateBand();
        emit q->rangeChanged();
    }
};
StatsView::StatsView(QWidget* parent) : QWidget(parent), d_(std::make_unique<Private>()) {
    d_->q = this;
    setObjectName("reportStats");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 8, 0, 0);
    layout->setSpacing(10);
    auto* controls = new QHBoxLayout;
    d_->period = select(this, "reportPeriod", tr("집계 기간"));
    d_->period->addItems({tr("주간"), tr("월간")});
    d_->period->setCurrentIndex(1);
    d_->currency = select(this, "reportCurrency", tr("통화별로 분리해 집계"));
    d_->range = textLabel({}, this, "reportStatsRange");
    controls->addWidget(d_->period);
    controls->addWidget(d_->currency);
    controls->addWidget(d_->range, 1);
    layout->addLayout(controls);
    d_->ledger = textLabel({}, this, "reportBasis");
    d_->ledger->setProperty("type", "banner");
    layout->addWidget(d_->ledger);
    d_->score = textLabel({}, this, "reportWinRate");
    layout->addWidget(d_->score);
    d_->coverage = textLabel({}, this, "reportExclusions");
    d_->coverage->setProperty("type", "muted");
    layout->addWidget(d_->coverage);
    d_->curve = new EquityCurve(this);
    layout->addWidget(d_->curve);
    auto* calendarTools = new QHBoxLayout;
    d_->basis = select(this, "reportCalendarBasis", tr("손익 달력 기준"));
    d_->basis->addItems({tr("투자손익"), tr("실현손익"), tr("원본 일간 합계")});
    calendarTools->addWidget(d_->basis);
    calendarTools->addWidget(textLabel(tr("손익 달력 · 금액 근거가 없는 날은 — 로 표시합니다."), this), 1);
    layout->addLayout(calendarTools);
    d_->calendar = grid(this, "reportPnlCalendar");
    d_->calendar->setColumnCount(7);
    d_->calendar->setAccessibleName(tr("일별 손익 · 날짜를 선택하면 거래를 봅니다."));
    d_->calendar->setHorizontalHeaderLabels({"월", "화", "수", "목", "금", "토", "일"});
    d_->calendar->verticalHeader()->setDefaultSectionSize(54);
    d_->calendar->setSelectionBehavior(QAbstractItemView::SelectItems);
    layout->addWidget(d_->calendar);
    const auto open = [this](QTableWidgetItem* item) {
        if (item && item->data(Qt::UserRole).toDate().isValid())
            emit daySelected(item->data(Qt::UserRole).toDate());
    };
    connect(d_->calendar, &QTableWidget::itemActivated, this, open);
    connect(d_->calendar, &QTableWidget::itemClicked, this, open);
    auto* hours = new QHBoxLayout;
    hours->addWidget(textLabel(tr("선택한 날짜의 시간대"), this));
    d_->beginHour = select(this, "reportBandStart", tr("시작 시각 · 포함"));
    d_->endHour = select(this, "reportBandEnd", tr("종료 시각 · 미포함"));
    for (int i = 0; i < 24; ++i) {
        d_->beginHour->addItem(tr("%1시").arg(i), i);
        d_->endHour->addItem(tr("%1시").arg(i + 1), i + 1);
    }
    d_->endHour->setCurrentIndex(23);
    hours->addWidget(d_->beginHour);
    hours->addWidget(textLabel(tr("부터"), this));
    hours->addWidget(d_->endHour);
    hours->addWidget(textLabel(tr("전까지"), this));
    hours->addStretch();
    layout->addLayout(hours);
    d_->band = textLabel({}, this, "reportHourBand");
    layout->addWidget(d_->band);
    d_->group = select(this, "reportBreakdown", tr("비교 기준"));
    for (const auto& [caption, key] : QList<QPair<QString, QString>>{{"전략", "strategy"},
                                                                     {"종목", "symbol"},
                                                                     {"종료 요일", "weekday"},
                                                                     {"진입 시간대", "entryHour"},
                                                                     {"실현 시간대", "realizationHour"},
                                                                     {"계획 준수", "plan"},
                                                                     {"실수", "mistake"}})
        d_->group->addItem(caption, key);
    layout->addWidget(d_->group, 0, Qt::AlignLeft);
    d_->groupNote = textLabel({}, this, "reportBreakdownNote");
    layout->addWidget(d_->groupNote);
    d_->rows = new ReportTable(this, "reportGroupTable");
    d_->rows->setMinimumHeight(145);
    d_->rows->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    d_->rows->horizontalHeader()->setMinimumSectionSize(86);
    d_->rows->setAccessibleName(tr("기준별 표본과 손익"));
    layout->addWidget(d_->rows, 1);
    connect(d_->period, &QComboBox::currentIndexChanged, this, [this] { d_->compute(); });
    connect(d_->currency, &QComboBox::currentIndexChanged, this, [this] { d_->compute(); });
    connect(d_->group, &QComboBox::currentIndexChanged, this, [this] { d_->updateGroups(); });
    connect(d_->basis, &QComboBox::currentIndexChanged, this, [this] { d_->compute(); });
    for (auto* box : {d_->beginHour, d_->endHour})
        connect(box, &QComboBox::currentIndexChanged, this, [this] { d_->updateBand(); });
    connect(KeefiTheme::instance(), &KeefiTheme::changed, this, [this] { d_->compute(); });
}
StatsView::~StatsView() = default;
const Statistics& StatsView::summary() const {
    return d_->stats;
}
void StatsView::display(const Journal& book, const QList<Trade>& trades, const QString& scope, QDate selected) {
    // Hold only the fields used by statistics, never photos or draft/memo text.
    d_->journal = {};
    for (auto day : book.days)
        if (day.scope == scope) {
            day.columns.clear();
            d_->journal.days.insert(reviewKey(day.date, scope), day);
        }
    for (auto day : book.statements)
        if (day.scope == scope) {
            day.columns.clear();
            d_->journal.statements.insert(reviewKey(day.date, scope), day);
        }
    const auto markets = tradeScopes(book, scope);
    d_->trades.clear();
    for (const auto& trade : trades)
        if (markets.contains(trade.scope))
            d_->trades.append(trade);
    d_->scope = scope;
    d_->selected = selected;
    QStringList currencies;
    for (auto& t : d_->trades) {
        t.columns.clear();
        t.alias.clear();
        if (!t.currency.isEmpty() && !currencies.contains(t.currency))
            currencies.append(t.currency);
        auto it = book.reviews.constFind(t.id);
        if (it == book.reviews.cend())
            continue;
        auto& review = d_->journal.reviews[t.id];
        review.anchors = it->anchors;
        review.plan = it->plan;
        review.strategy = it->strategy;
        review.mistake = it->mistake;
    }
    if (book.sync.value(scope).toObject().value("aggregate").toBool())
        d_->journal.sync[scope] =
            QJsonObject{{"aggregate", true}, {"tradeScopes", QJsonArray::fromStringList(markets.values())}};
    for (const auto& market : markets) {
        const auto member = book.sync.value(market).toObject();
        QJsonObject evidence;
        for (const auto& key : {QStringLiteral("missingSourceRows"), QStringLiteral("historyChecks")})
            if (member.contains(key))
                evidence[key] = member.value(key);
        if (!evidence.isEmpty())
            d_->journal.sync[market] = evidence;
    }
    for (const auto& e : book.events) {
        if (!markets.contains(e.scope) || e.kind != Event::Kind::Funding)
            continue;
        auto& fee = d_->journal.events[e.id];
        fee.kind = e.kind;
        fee.scope = e.scope;
        fee.id = e.id;
        fee.time = e.time;
        fee.currency = e.currency;
        fee.amount = e.amount;
        if (!currencies.contains(e.currency))
            currencies.append(e.currency);
    }
    for (const auto* days : {&book.days, &book.statements})
        for (const auto& d : *days)
            if (d.scope == scope && !currencies.contains(d.currency))
                currencies.append(d.currency);
    if (currencies.isEmpty())
        currencies << "KRW";
    {
        const QSignalBlocker block(d_->currency);
        const auto previous = d_->currency->currentText();
        d_->currency->clear();
        d_->currency->addItems(currencies);
        d_->currency->setCurrentIndex(qMax(0, d_->currency->findText(previous)));
    }
    d_->compute();
}
void StatsView::clear() {
    d_->stats = {};
    d_->selected = {};
    d_->scope.clear();
    d_->trades.clear();
    d_->journal = {};
    d_->currency->clear();
    for (auto* label : {d_->score, d_->range, d_->ledger, d_->coverage, d_->groupNote, d_->band})
        label->clear();
    d_->calendar->clearContents();
    d_->rows->clear();
    d_->curve->display({});
}
} // namespace keefi::report
