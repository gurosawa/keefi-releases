#include "keefi/ReviewPanel.h"

#include "keefi/ActionControls.h"
#include "keefi/CompactControls.h"
#include "keefi/JournalDialogs.h"
#include "keefi/LocalCheckBox.h"
#include "keefi/LocalComboBox.h"
#include "keefi/LocalWindowHelpers_p.h"
#include "keefi/ReportProjection.h"
#include "keefi/ReportStore.h"

#include <QAbstractTableModel>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QHeaderView>
#include <QLabel>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableView>
#include <QUuid>
#include <QVBoxLayout>

namespace keefi::report {
namespace {
const auto marker = QStringLiteral("application/x-keefi-local-review");
using local_window_detail::textLabel;
QPushButton* control(QWidget* parent, const char* name, const QString& text, bool primary = false) {
    auto* button = new QPushButton(text, parent);
    button->setObjectName(name);
    button->setAutoDefault(false);
    if (primary)
        setActionRole(button, ActionRole::Primary);
    applyCompactButton(button);
    return button;
}
LocalComboBox* choice(QWidget* parent, const char* name, const QString& caption) {
    auto* box = new LocalComboBox(parent);
    box->setObjectName(name);
    box->setAccessibleName(caption);
    box->setCompact();
    return box;
}

// Preview, copy and CSV all read the same immutable projection. The model
// never receives the names behind anonymous groups, even in a hidden role.
class PreviewModel final : public QAbstractTableModel {
  public:
    using QAbstractTableModel::QAbstractTableModel;
    const Sheet& sheet() const { return sheet_; }
    void replace(Sheet next) {
        beginResetModel();
        sheet_ = std::move(next);
        endResetModel();
    }
    int rowCount(const QModelIndex& parent = {}) const override {
        return parent.isValid() ? 0 : int(sheet_.rows.size());
    }
    int columnCount(const QModelIndex& parent = {}) const override {
        return parent.isValid() ? 0 : int(sheet_.headers.size());
    }
    QVariant data(const QModelIndex& index, int role) const override {
        if (!index.isValid() || index.row() >= rowCount() || index.column() >= columnCount())
            return {};
        if (role == Qt::TextAlignmentRole && index.column() >= 2 && index.column() <= 5)
            return int(Qt::AlignRight | Qt::AlignVCenter);
        if (role == Qt::DisplayRole)
            return sheet_.rows.at(index.row()).value(index.column());
        return {};
    }
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override {
        if (orientation == Qt::Horizontal && role == Qt::DisplayRole)
            return sheet_.headers.value(section);
        return {};
    }

  private:
    Sheet sheet_;
};
} // namespace

struct ReviewPanel::Private {
    ReviewPanel* q;
    QPointer<Store> store;
    const QList<PromptTemplate> templates = promptTemplates();
    QDate date;
    QString scope, current, draftKey;
    quint64 previewRevision = 0;
    quint64 previewConsent = 0;
    quint64 nextPreviewConsent = 0;
    QByteArray clipId;
    QMap<QString, QString> unsavedTemplates, unsavedDrafts;
    LocalComboBox *kind = nullptr, *period = nullptr, *currency = nullptr;
    QPlainTextEdit *editor = nullptr, *draft = nullptr;
    QTableView* preview = nullptr;
    PreviewModel* model = nullptr;
    QLabel* localName = nullptr;
    QPushButton* revealGroup = nullptr;
    QMap<QString, QStringList> groupNames;
    QLabel *status = nullptr, *periodLabel = nullptr, *draftTitle = nullptr, *draftStatus = nullptr;
    QPushButton *copy = nullptr, *copyWith = nullptr, *exportFile = nullptr, *save = nullptr, *saveDraft = nullptr;
    QWidget* optional = nullptr;
    QCheckBox* include = nullptr;
    bool updating = false;
    bool ready() const { return store && store->isOpen() && date.isValid() && !scope.isEmpty(); }
    void clearClipboard() {
        if (clipId.isEmpty() || !QGuiApplication::instance())
            return;
        auto* clipboard = QGuiApplication::clipboard();
        const auto* active = clipboard ? clipboard->mimeData() : nullptr;
        if (active && active->data(marker) == clipId)
            clipboard->clear();
        clipId.clear();
    }
    void message(const QString& text) {
        status->setText(text);
        status->setVisible(!text.isEmpty());
    }
    void showLocalName(bool checked) {
        localName->clear();
        const auto index = preview->currentIndex();
        if (!checked || !index.isValid() || index.row() >= model->rowCount())
            return;
        const auto& row = model->sheet().rows.at(index.row());
        if (!row.value(1).startsWith("분류 "))
            return;
        const int ordinal = row.at(1).mid(3).toInt();
        const auto label = groupNames.value(row.at(0)).value(ordinal - 1);
        if (!label.isEmpty())
            localName->setText(tr("%1 · %2  —  %3").arg(row.at(0), row.at(1), label));
    }
    void updatePeriod() {
        if (!ready())
            return;
        const bool weekly = period->currentIndex() == 0;
        const auto first = weekly ? date.addDays(1 - date.dayOfWeek()) : QDate(date.year(), date.month(), 1);
        const auto until = weekly ? first.addDays(7) : first.addMonths(1);
        periodLabel->setText(tr("%1 – %2 · 한국 시간").arg(dateKey(first), dateKey(until.addDays(-1))));
        if (!include->isChecked() || (previewRevision == store->generation() && model->rowCount() > 0))
            return;
        const auto& journal = store->journal();
        const auto stats = statistics(store->projectedTrades(), journal, scope, currency->currentText(),
                                      midnight(first), midnight(until));
        groupNames = {{tr("전략"), stats.groups.value("strategy").keys()},
                      {tr("실수"), stats.groups.value("mistake").keys()},
                      {tr("종목"), stats.groups.value("symbol").keys()}};
        model->replace(analysisSheet(stats));
        previewRevision = store->generation();
        preview->resizeColumnsToContents();
        const bool available = model->rowCount() > 0 && model->rowCount() <= MaxRows;
        previewConsent = available ? ++nextPreviewConsent : 0;
        copyWith->setEnabled(available);
        exportFile->setEnabled(available);
        if (!available)
            message(tr("기간과 통화에서 확인할 수 있는 표본이 부족하거나 표시 범위를 넘었어요."));
    }
    void forgetTable() {
        previewRevision = 0;
        previewConsent = 0;
        model->replace({});
        groupNames.clear();
        revealGroup->setChecked(false);
        revealGroup->setEnabled(false);
        localName->clear();
        copyWith->setEnabled(false);
        exportFile->setEnabled(false);
        const QSignalBlocker block(include);
        include->setChecked(false);
        optional->hide();
    }
    void chooseTemplate() {
        if (!ready() || updating || kind->currentIndex() < 0)
            return;
        const auto& item = templates.at(kind->currentIndex());
        current = item.key;
        const QSignalBlocker block(editor);
        editor->setPlainText(unsavedTemplates.value(current, store->journal().templates.value(current, item.text)));
        if (current == "weekly" || current == "monthly")
            period->setCurrentIndex(item.weekly ? 0 : 1);
        forgetTable();
        updatePeriod();
        message({});
    }
    bool previewValid() {
        if (ready() && include->isChecked() && previewConsent != 0 && model->rowCount() > 0 &&
            model->rowCount() <= MaxRows && previewRevision == store->generation() && preview->model() == model)
            return true;
        forgetTable();
        message(tr("기록이 변경됐어요. 새 집계표를 다시 확인해 주세요."));
        return false;
    }
    void copyPrompt(bool withData) {
        if (!ready() || (withData && !previewValid()))
            return;
        QString error;
        auto prompt = composePrompt(editor->toPlainText(), &error);
        if (prompt.isEmpty()) {
            message(error);
            editor->setFocus();
            return;
        }
        if (withData)
            prompt += "\n\n" + tr("키파이 집계표 · 한국 시간") + "\n" + previewTable(model->sheet());
        auto* clipboard = QGuiApplication::clipboard();
        if (!clipboard) {
            message(tr("이 환경에서 클립보드를 열 수 없어요."));
            return;
        }
        auto* data = new QMimeData;
        clipId = QUuid::createUuid().toRfc4122();
        data->setData(marker, clipId);
        data->setText(prompt);
        clipboard->setMimeData(data);
        if (!ready()) {
            clearClipboard();
            return;
        }
        message(withData ? tr("확인한 집계표와 프롬프트를 복사했어요.") : tr("프롬프트만 복사했어요."));
    }
    void saveTemplate(bool reset) {
        if (!ready())
            return;
        auto book = store->journal();
        const auto text = editor->toPlainText();
        QString error;
        if (!reset && composePrompt(text, &error).isEmpty()) {
            message(error);
            return;
        }
        if (reset)
            book.templates.remove(current);
        else
            book.templates.insert(current, text);
        if (!store->commit(std::move(book), store->generation(), &error)) {
            message(error);
            return;
        }
        unsavedTemplates.remove(current);
        chooseTemplate();
        message(reset ? tr("기본 문구를 복원했어요.") : tr("내 템플릿을 금고에 저장했어요."));
    }
    void storeDraft() {
        if (!ready() || draftKey != reviewKey(date, scope))
            return;
        const auto text = draft->toPlainText();
        auto book = store->journal();
        auto review = book.reviews.value(draftKey);
        review.draft = text;
        if (!validReview(review)) {
            draftStatus->setText(tr("복기 초안의 길이와 제어 문자를 확인해 주세요."));
            return;
        }
        if (review.empty())
            book.reviews.remove(draftKey);
        else
            book.reviews.insert(draftKey, review);
        QString error;
        if (!store->commit(std::move(book), store->generation(), &error)) {
            draftStatus->setText(error);
            return;
        }
        unsavedDrafts.remove(draftKey);
        draftStatus->setText(tr("검토용 초안을 저장했어요. 원본 수치는 유지됩니다."));
    }
};

ReviewPanel::ReviewPanel(Store& store, QWidget* parent) : QWidget(parent), d_(std::make_unique<Private>()) {
    auto& ui = *d_;
    ui.store = &store;
    ui.q = this;
    setObjectName("reviewPanel");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 8, 8, 8);
    layout->setSpacing(10);
    auto* notice =
        textLabel(tr("키파이에서 계산하고 내가 선택한 내용만 복사합니다. AI 서비스로 자동 전송하지 않아요."), this);
    notice->setProperty("type", "banner");
    layout->addWidget(notice);
    auto* header = new QHBoxLayout;
    ui.kind = choice(this, "reviewKind", tr("복기 목적"));
    ui.kind->setMaximumWidth(240);
    for (const auto& item : ui.templates)
        ui.kind->addItem(item.title, item.key);
    ui.period = choice(this, "reviewPeriod", tr("분석 기간"));
    ui.period->addItems({tr("주간"), tr("월간")});
    ui.period->setCurrentIndex(1);
    ui.currency = choice(this, "reviewCurrency", tr("분석할 통화"));
    header->addWidget(ui.kind);
    header->addWidget(ui.period);
    header->addWidget(ui.currency);
    header->addStretch();
    layout->addLayout(header);
    ui.periodLabel = textLabel({}, this, "reviewRange");
    layout->addWidget(ui.periodLabel);
    auto* editorLabel = textLabel(tr("프롬프트 · 인증정보나 개인 기록을 붙여넣지 마세요."), this);
    layout->addWidget(editorLabel);
    ui.editor = new QPlainTextEdit(this);
    ui.editor->setMinimumHeight(106);
    ui.editor->setMaximumHeight(182);
    applyCompactText(ui.editor);
    ui.editor->setTabChangesFocus(true);
    ui.editor->setObjectName("reviewTemplate");
    ui.editor->setAccessibleName(tr("편집할 프롬프트"));
    editorLabel->setBuddy(ui.editor);
    layout->addWidget(ui.editor);
    auto* rules = textLabel(reviewRules(), this, "reviewRules");
    rules->setProperty("type", "muted");
    rules->setAccessibleName(tr("항상 함께 복사하는 검토 기준"));
    layout->addWidget(rules);
    auto* controls = new QHBoxLayout;
    ui.copy = control(this, "copyReviewPrompt", tr("프롬프트 복사"), true);
    ui.save = control(this, "saveReviewTemplate", tr("템플릿 저장"));
    auto* restore = control(this, "resetReviewTemplate", tr("기본 문구 복원"));
    for (auto* button : {ui.copy, ui.save, restore})
        controls->addWidget(button);
    controls->addStretch();
    layout->addLayout(controls);
    ui.status = textLabel({}, this, "reviewStatus");
    ui.status->hide();
    layout->addWidget(ui.status);
    ui.include = new LocalCheckBox(tr("익명 집계표 미리보기"), this);
    ui.include->setObjectName("reviewIncludeTable");
    layout->addWidget(ui.include);
    ui.optional = new QWidget(this);
    auto* options = new QVBoxLayout(ui.optional);
    options->setContentsMargins(0, 0, 0, 0);
    options->addWidget(
        textLabel(tr("계좌·주문·체결 식별자, 메모와 사진은 제외됩니다. 전략·종목·실수 이름은 분류 번호로 바뀝니다."),
                  ui.optional));
    ui.preview = new QTableView(ui.optional);
    ui.preview->setObjectName("reviewTablePreview");
    ui.preview->setAccessibleName(tr("복사 또는 파일에 포함할 집계표"));
    ui.model = new PreviewModel(ui.preview);
    ui.preview->setModel(ui.model);
    ui.preview->setSelectionMode(QAbstractItemView::SingleSelection);
    ui.preview->setSelectionBehavior(QAbstractItemView::SelectRows);
    ui.preview->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ui.preview->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    ui.preview->horizontalHeader()->setMinimumSectionSize(72);
    ui.preview->horizontalHeader()->setResizeContentsPrecision(96);
    ui.preview->horizontalHeader()->setStretchLastSection(true);
    ui.preview->verticalHeader()->hide();
    ui.preview->setShowGrid(false);
    ui.preview->setWordWrap(false);
    ui.preview->setMinimumHeight(214);
    options->addWidget(ui.preview);
    auto* names = new QHBoxLayout;
    ui.revealGroup = control(ui.optional, "reviewRevealGroup", tr("분류 이름 확인"));
    ui.revealGroup->setCheckable(true);
    ui.localName = textLabel({}, ui.optional, "reviewLocalName");
    ui.localName->setTextInteractionFlags(Qt::NoTextInteraction);
    names->addWidget(ui.revealGroup);
    names->addWidget(ui.localName, 1);
    options->addLayout(names);
    options->addWidget(
        textLabel(tr("전략·종목·실수 행을 선택하면 이 화면에서만 분류 이름을 확인할 수 있어요."), ui.optional));
    connect(ui.preview->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
            [this](const QModelIndex& row) {
                d_->revealGroup->setChecked(false);
                d_->localName->clear();
                d_->revealGroup->setEnabled(row.isValid() &&
                                            d_->model->sheet().rows.value(row.row()).value(1).startsWith("분류 "));
            });
    connect(ui.revealGroup, &QPushButton::toggled, this, [this](bool checked) { d_->showLocalName(checked); });
    auto* tableActions = new QHBoxLayout;
    ui.copyWith = control(ui.optional, "copyReviewWithTable", tr("표와 함께 복사"));
    ui.exportFile = control(ui.optional, "exportReviewTable", tr("분석용 CSV 저장"));
    tableActions->addWidget(ui.copyWith);
    tableActions->addWidget(ui.exportFile);
    tableActions->addStretch();
    options->addLayout(tableActions);
    layout->addWidget(ui.optional);
    ui.forgetTable();
    ui.draftTitle = textLabel({}, this, "reviewDraftTitle");
    layout->addWidget(ui.draftTitle);
    ui.draft = new QPlainTextEdit(this);
    ui.draft->setObjectName("reviewDraft");
    ui.draft->setTabChangesFocus(true);
    ui.draft->setMinimumHeight(100);
    ui.draft->setMaximumHeight(180);
    applyCompactText(ui.draft);
    ui.draft->setAccessibleName(tr("검토한 AI 답변으로 작성한 복기 초안"));
    ui.draft->setPlaceholderText(tr("답변을 직접 검토한 뒤 여기에 붙여넣고 편집하세요."));
    ui.draftTitle->setBuddy(ui.draft);
    layout->addWidget(ui.draft);
    ui.saveDraft = control(this, "saveReviewDraft", tr("복기 초안 저장"));
    layout->addWidget(ui.saveDraft, 0, Qt::AlignLeft);
    ui.draftStatus = textLabel({}, this, "reviewDraftStatus");
    layout->addWidget(ui.draftStatus);
    layout->addStretch();
    connect(ui.kind, &QComboBox::currentIndexChanged, this, [this] { d_->chooseTemplate(); });
    for (auto* box : {ui.period, ui.currency})
        connect(box, &QComboBox::currentIndexChanged, this, [this] {
            if (d_->updating)
                return;
            d_->forgetTable();
            d_->updatePeriod();
        });
    connect(ui.editor, &QPlainTextEdit::textChanged, this, [this] {
        if (d_->ready() && !d_->updating) {
            d_->unsavedTemplates[d_->current] = d_->editor->toPlainText();
            d_->message({});
        }
    });
    connect(ui.draft, &QPlainTextEdit::textChanged, this, [this] {
        if (d_->ready() && !d_->updating) {
            d_->unsavedDrafts[d_->draftKey] = d_->draft->toPlainText();
            d_->draftStatus->clear();
        }
    });
    connect(ui.include, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked && d_->ready()) {
            d_->optional->show();
            d_->updatePeriod();
        } else
            d_->forgetTable();
    });
    connect(ui.copy, &QPushButton::clicked, this, [this] { d_->copyPrompt(false); });
    connect(ui.copyWith, &QPushButton::clicked, this, [this] { d_->copyPrompt(true); });
    connect(ui.save, &QPushButton::clicked, this, [this] { d_->saveTemplate(false); });
    connect(restore, &QPushButton::clicked, this, [this] { d_->saveTemplate(true); });
    connect(ui.saveDraft, &QPushButton::clicked, this, [this] { d_->storeDraft(); });
    connect(ui.exportFile, &QPushButton::clicked, this, [this] {
        if (!d_->previewValid())
            return;
        const auto consent = d_->previewConsent;
        chooseLocalFile(this, *d_->store, tr("분석용 집계표 저장"), "CSV (*.csv)",
                        "KEEFI-analysis-" + dateKey(d_->date) + ".csv", [this, consent](const QString& path) {
                            if (consent == 0 || d_->previewConsent != consent) {
                                if (d_->ready())
                                    d_->message(tr("미리보기가 바뀌어 이전 저장을 취소했어요. 현재 집계표를 확인한 뒤 "
                                                   "다시 저장해 주세요."));
                                return;
                            }
                            if (!d_->previewValid())
                                return;
                            QString error;
                            if (!path.endsWith(".csv", Qt::CaseInsensitive)) {
                                d_->message(tr("CSV 파일을 선택해 주세요."));
                                return;
                            }
                            d_->message(saveWorkbook(path, d_->model->sheet(), &error)
                                            ? tr("확인한 집계표만 로컬 파일로 저장했어요.")
                                            : error);
                        });
    });
    connect(&store, &Store::changed, this, [this] {
        if (d_->previewConsent != 0 || d_->previewRevision != 0 || d_->include->isChecked())
            d_->forgetTable();
    });
    connect(&store, &Store::cleared, this, &ReviewPanel::clear);
}
ReviewPanel::~ReviewPanel() {
    d_->clearClipboard();
}
void ReviewPanel::setContext(QDate date, const QString& scope, const QStringList& currencies) {
    if (!d_->store || !d_->store->isOpen()) {
        clear();
        return;
    }
    const bool switched = d_->scope != scope || d_->date != date;
    d_->updating = true;
    if (switched || d_->previewRevision != d_->store->generation())
        d_->forgetTable();
    d_->date = date;
    d_->scope = scope;
    d_->draftKey = reviewKey(date, scope);
    const auto currency = d_->currency->currentText();
    d_->currency->clear();
    d_->currency->addItems(currencies.isEmpty() ? QStringList{"KRW"} : currencies);
    d_->currency->setCurrentIndex(qMax(0, d_->currency->findText(currency)));
    if (d_->currency->currentText() != currency)
        d_->forgetTable();
    d_->draftTitle->setText(tr("%1 일간 복기 초안 · 원본과 별도 저장").arg(dateKey(date)));
    const auto previous = d_->store->journal().reviews.value(d_->draftKey).draft;
    const auto shown = d_->unsavedDrafts.value(d_->draftKey, previous);
    if (d_->draft->toPlainText() != shown)
        d_->draft->setPlainText(shown);
    if (switched) {
        d_->draftStatus->clear();
        d_->message({});
    }
    d_->updating = false;
    if (d_->current.isEmpty())
        d_->chooseTemplate();
    d_->updatePeriod();
}
void ReviewPanel::clear() {
    d_->updating = true;
    d_->clearClipboard();
    d_->forgetTable();
    d_->scope.clear();
    d_->current.clear();
    d_->date = {};
    d_->draftKey.clear();
    d_->unsavedDrafts.clear();
    d_->unsavedTemplates.clear();
    d_->currency->clear();
    d_->draft->setPlainText({});
    d_->editor->setPlainText({});
    d_->draftStatus->clear();
    d_->periodLabel->clear();
    d_->draftTitle->clear();
    d_->message({});
    d_->updating = false;
}
} // namespace keefi::report
