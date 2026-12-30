#include "keefi/JournalDialogs.h"

#include "keefi/ActionControls.h"
#include "keefi/CompactControls.h"
#include "keefi/DialogSizing.h"
#include "keefi/KeefiFonts.h"
#include "keefi/LocalCheckBox.h"
#include "keefi/LocalComboBox.h"
#include "keefi/LocalTableWidget.h"
#include "keefi/ReportHistory.h"
#include "keefi/ReportProjection.h"

#include <QBuffer>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHeaderView>
#include <QImageIOHandler>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPdfWriter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QScreen>
#include <QScrollArea>
#include <QSet>
#include <QTextDocument>
#include <QTextOption>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>

namespace keefi::report {
namespace {
QString tr(const char* text) {
    return QObject::tr(text);
}
QLabel* label(QWidget* parent, const QString& text, const char* name = nullptr) {
    auto* value = new QLabel(text, parent);
    value->setWordWrap(true);
    value->setTextFormat(Qt::PlainText);
    if (name)
        value->setObjectName(name);
    return value;
}
void feedback(QLabel* status, const QString& text) {
    status->setText(text);
    status->setVisible(!text.isEmpty());
}
QDialog* dialogFor(QWidget* parent, Store& store, const QString& title, const char* name, QSize preferred) {
    auto* dialog = new QDialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(name);
    dialog->setWindowTitle(title);
    dialog->resize(dialogSizeForScreen(parent, preferred));
    QObject::connect(&store, &Store::cleared, dialog, [dialog] {
        dialog->reject();
        for (auto* edit : dialog->findChildren<QLineEdit*>())
            edit->setText({});
        for (auto* edit : dialog->findChildren<QPlainTextEdit*>())
            edit->setPlainText({});
        for (auto* table : dialog->findChildren<QTableWidget*>())
            table->clearContents();
        for (auto* l : dialog->findChildren<QLabel*>())
            l->clear();
    });
    return dialog;
}
QDialogButtonBox* actions(QDialog* dialog, QVBoxLayout* layout, QPushButton** submit, const QString& title,
                          const char* name) {
    auto* box = new QDialogButtonBox(dialog);
    *submit = box->addButton(title, QDialogButtonBox::AcceptRole);
    (*submit)->setObjectName(name);
    setActionRole(*submit, ActionRole::Primary);
    auto* cancel = box->addButton(tr("취소"), QDialogButtonBox::RejectRole);
    for (auto* b : {cancel, *submit}) {
        b->setAutoDefault(false);
        b->setMinimumHeight(36);
    }
    QObject::connect(box, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(box);
    return box;
}
QWidget* topField(QWidget* control, const QString& title) {
    auto* widget = new QWidget(control->parentWidget());
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    auto* caption = label(widget, title);
    caption->setBuddy(control);
    caption->setFont(KeefiFonts::font(FontRole::CaptionStrong12));
    control->setAccessibleName(title);
    layout->addWidget(caption);
    layout->addWidget(control);
    return widget;
}
QString timestamp(qint64 ms) {
    return ms ? QDateTime::fromMSecsSinceEpoch(ms, seoul()).toString("yyyy-MM-dd HH:mm:ss.zzz") : QString{};
}
QString moment(qint64 ms, bool dayOnly) {
    return dayOnly ? dateKey(dayOf(ms)) : timestamp(ms);
}
// Nothing deleted comes back, so Return and Escape both cancel.
void confirmDeletion(QDialog* dialog, Store& store, const QString& title, const QString& question,
                     const std::function<void()>& confirmed) {
    if (!store.isOpen() || dialog->findChild<QMessageBox*>("confirmJournalDeletion"))
        return;
    auto* box = new QMessageBox(QMessageBox::Warning, title, question, QMessageBox::NoButton, dialog);
    box->setObjectName("confirmJournalDeletion");
    box->setAttribute(Qt::WA_DeleteOnClose);
    auto* erase = configureDeletion(box, tr("삭제"));
    for (auto* choice : box->buttons())
        applyCompactButton(choice);
    QObject::connect(dialog, &QDialog::finished, box, &QDialog::reject);
    QObject::connect(box, &QMessageBox::buttonClicked, dialog, [=, &store](QAbstractButton* pressed) {
        if (pressed == erase && store.isOpen())
            confirmed();
    });
    box->open();
}
// At the far end of the row, away from the button that saves.
QPushButton* deleteButton(QDialogButtonBox* buttons, const QString& title, const char* name) {
    auto* erase = buttons->addButton(title, QDialogButtonBox::ResetRole);
    erase->setObjectName(name);
    setActionRole(erase, ActionRole::Destructive);
    erase->setAutoDefault(false);
    erase->setMinimumHeight(36);
    return erase;
}
bool photoBytes(const QString& path, QByteArray& photo) {
    constexpr qint64 MaxFileBytes = 12 * 1024 * 1024;
    constexpr qint64 MaxPixels = 24000000;
    constexpr qint64 MaxOutputBytes = 4 * 1024 * 1024;
    constexpr QSize MaxDisplay(1920, 1440);
    QImage image;
    {
        const QFileInfo info(path);
        QFile file(path);
        if (!info.isFile() || !file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > MaxFileBytes)
            return false;
        const auto raw = file.read(MaxFileBytes + 1);
        if (file.error() != QFileDevice::NoError || raw.isEmpty() || raw.size() > MaxFileBytes ||
            raw.size() != file.size())
            return false;
        QBuffer input;
        input.setData(raw);
        if (!input.open(QIODevice::ReadOnly))
            return false;
        QImageReader reader(&input);
        reader.setDecideFormatFromContent(true);
        const auto format = reader.format().toLower();
        const auto size = reader.size();
        if ((format != "png" && format != "jpeg" && format != "jpg") || !size.isValid() || size.width() <= 0 ||
            size.height() <= 0 || qint64(size.width()) * size.height() > MaxPixels)
            return false;
        reader.setAutoTransform(true);
        const auto rotated = (reader.transformation() & QImageIOHandler::TransformationRotate90) != 0;
        const auto preLimit = rotated ? MaxDisplay.transposed() : MaxDisplay;
        if (size.width() > preLimit.width() || size.height() > preLimit.height())
            reader.setScaledSize(size.scaled(preLimit, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
        image = reader.read();
    }
    if (image.isNull() || image.width() <= 0 || image.height() <= 0 ||
        qint64(image.width()) * image.height() > MaxPixels)
        return false;
    if (image.width() > MaxDisplay.width() || image.height() > MaxDisplay.height()) {
        const auto target = image.size().scaled(MaxDisplay, Qt::KeepAspectRatio).expandedTo(QSize(1, 1));
        image = image.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    // Re-render pixels only; source EXIF and free-form text fields stay out of the journal.
    QImage clean(image.size(), QImage::Format_RGB32);
    if (clean.isNull())
        return false;
    clean.fill(themeColors().bg);
    QPainter painter(&clean);
    if (!painter.isActive())
        return false;
    painter.drawImage(QPoint(), image);
    painter.end();
    QByteArray bytes;
    QBuffer output(&bytes);
    if (!output.open(QIODevice::WriteOnly) || !clean.save(&output, "JPEG", 88) || bytes.isEmpty() ||
        bytes.size() > MaxOutputBytes)
        return false;
    photo = std::move(bytes);
    return true;
}

struct Editor {
    QMap<QString, QLineEdit*> fields;
    QComboBox *plan = nullptr, *side = nullptr;
    QCheckBox* confirmed = nullptr;
    QPlainTextEdit *memo = nullptr, *draft = nullptr;
    QTableWidget* custom = nullptr;
    QLabel *preview = nullptr, *error = nullptr;
    Review original;
    QByteArray photo;
    bool locked = false;
    QWidget* more = nullptr;
    QPushButton* toggle = nullptr;
    QScrollArea* scroll = nullptr;
    ~Editor() {
        if (!photo.isEmpty())
            photo.fill('\0');
        if (!original.photo.isEmpty())
            original.photo.fill('\0');
    }
    QLineEdit* line(QWidget* parent, const QString& key, const QString& value, int maximum = 256) {
        auto* edit = new QLineEdit(value, parent);
        edit->setObjectName("journal_" + key);
        edit->setMaxLength(maximum);
        applyCompactInput(edit, 36); // As high as the selectors beside it.
        fields.insert(key, edit);
        QObject::connect(edit, &QLineEdit::textChanged, edit, [this, edit] {
            if (error && !edit->accessibleDescription().isEmpty()) {
                feedback(error, {});
                edit->setAccessibleDescription({});
            }
        });
        return edit;
    }
    QString get(const QString& key) const { return fields.value(key)->text().trimmed(); }
    void updatePhoto() {
        preview->clear();
        if (!photo.isEmpty()) {
            const auto pixmap = QPixmap::fromImage(QImage::fromData(photo, "JPEG"));
            if (!pixmap.isNull())
                preview->setPixmap(pixmap.scaled(460, 210, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        }
        preview->setVisible(!photo.isEmpty() && !preview->pixmap().isNull());
    }
    void invalid(const QString& message, QWidget* field = nullptr) {
        feedback(error, message);
        if (!field)
            return;
        if (more->isAncestorOf(field))
            toggle->setChecked(true);
        field->setFocus();
        field->setAccessibleDescription(message);
        scroll->ensureWidgetVisible(field);
    }
};

void openEditor(QWidget* parent, Store& store, Trade trade, QDate day, const QString& dailyScope, bool create,
                const std::function<void(QString, QDate)>& saved) {
    if (!store.isOpen())
        return;
    const bool daily = !dailyScope.isEmpty();
    if (create) {
        trade.id = newId();
        trade.scope = PersonalScope;
        trade.currency = "KRW";
        trade.side = "BUY";
        const auto now = QDateTime::currentDateTime().toTimeZone(seoul());
        trade.openedDay = now.date() != day;
        trade.opened = trade.openedDay ? midnight(day) : now.toMSecsSinceEpoch();
    }
    const auto key = daily ? reviewKey(day, dailyScope) : trade.id;
    const auto original = store.journal().reviews.value(key);
    const auto originalDay = store.journal().days.value(key);
    const auto statement = store.journal().statements.value(key);
    const bool manualDay = daily && dailyScope == PersonalScope;
    const bool editable = !daily && (create || store.journal().trades.contains(key));
    const auto title = daily      ? tr("일간 복기 · %1").arg(dateKey(day))
                       : create   ? tr("매매 기록 추가")
                       : editable ? tr("매매일지 수정")
                                  : tr("체결 복기");
    auto* dialog = dialogFor(parent, store, title, "journalEditor", QSize(680, 735));
    auto ui = std::make_shared<Editor>();
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18, 16, 18, 16);
    auto* scroll = new QScrollArea(dialog);
    ui->scroll = scroll;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    auto* body = new QWidget(scroll);
    auto* form = new QVBoxLayout(body);
    form->setContentsMargins(2, 2, 14, 2);
    form->setSpacing(12);
    auto* heading = label(body, daily    ? tr("%1 · 한국 시간").arg(dateKey(day))
                                : create ? tr("거래 내용 · 한국 시간")
                                         : tr("%1 · %2 · %3").arg(trade.provider, trade.market, trade.symbol));
    heading->setProperty("type", "section");
    form->addWidget(heading);
    if (editable) {
        auto* fields = new QGridLayout;
        auto add = [&](const QString& field, const QString& title, const QString& value, int row, int col) {
            fields->addWidget(topField(ui->line(body, field, value), title), row, col);
        };
        add("provider", tr("거래소·금융사"), trade.provider, 0, 0);
        add("market", tr("시장"), trade.market, 0, 1);
        add("symbol", tr("종목"), trade.symbol, 0, 2);
        ui->side = new LocalComboBox(body);
        ui->side->setObjectName("journal_side");
        ui->side->addItem(tr("매수 · 롱"), "BUY");
        ui->side->addItem(tr("매도 · 숏"), "SELL");
        ui->side->setCurrentIndex(trade.side == "SELL" ? 1 : 0);
        fields->addWidget(topField(ui->side, tr("방향")), 1, 0);
        add("quantity", tr("수량"), trade.quantity, 1, 1);
        add("currency", tr("손익 통화"), trade.currency, 1, 2);
        form->addLayout(fields);
        auto* times = new QHBoxLayout;
        times->addWidget(topField(ui->line(body, "opened", moment(trade.opened, trade.openedDay)), tr("진입 시각")));
        auto* exit = ui->line(body, "closed", moment(trade.closed, trade.closedDay));
        exit->setPlaceholderText(tr("미청산이면 비워 두세요"));
        times->addWidget(topField(exit, tr("종료 시각")));
        form->addLayout(times);
        auto* amounts = new QGridLayout;
        const QList<QStringList> rows{{"entry", tr("진입가"), trade.entryPrice},
                                      {"exit", tr("종료가"), trade.exitPrice},
                                      {"cost", tr("비용"), trade.cost},
                                      {"pnl", tr("비용 포함 손익"), trade.pnl}};
        int col = 0;
        for (const auto& row : rows)
            amounts->addWidget(topField(ui->line(body, row[0], row[2]), row[1]), 0, col++);
        form->addLayout(amounts);
        auto* hint = label(body, tr("모르는 금액은 비워 두세요. 시각을 모르면 날짜만 적으세요. 종료 전에는 손익을 "
                                    "입력하지 않아도 됩니다."));
        hint->setProperty("type", "muted");
        form->addWidget(hint);
    }
    ui->plan = new LocalComboBox(body);
    ui->plan->setObjectName("journalPlan");
    ui->plan->addItem(tr("선택 안 함"), QString{});
    for (const auto& plan : {tr("계획대로"), tr("일부 변경"), tr("충동 매매")})
        ui->plan->addItem(plan, plan);
    ui->plan->setCurrentIndex(qMax(0, ui->plan->findData(original.plan)));
    form->addWidget(topField(ui->plan, tr("계획 준수")));
    ui->memo = new QPlainTextEdit(original.memo, body);
    ui->memo->setObjectName("journalMemo");
    ui->memo->setPlaceholderText(tr("다음 매매를 위해 기억할 한 가지"));
    ui->memo->setFixedHeight(62);
    applyCompactText(ui->memo);
    form->addWidget(topField(ui->memo, tr("한 줄 메모")));

    ui->toggle = new QPushButton(tr("선택 사항 · 전략, 감정, 차트 캡처, 사용자 열"), body);
    ui->toggle->setCheckable(true);
    ui->toggle->setAutoDefault(false);
    ui->toggle->setObjectName("journalOptional");
    ui->toggle->setProperty("disclose", true);
    form->addWidget(ui->toggle);
    ui->more = new QWidget(body);
    auto* more = new QVBoxLayout(ui->more);
    more->setContentsMargins(0, 0, 0, 0);
    if (editable)
        more->addWidget(topField(ui->line(ui->more, "alias", trade.alias), tr("계좌 별칭")));
    if (manualDay) {
        auto* evidence = new QGridLayout;
        const QList<QStringList> amounts{
            {"dayCurrency", tr("일간 통화"), originalDay.currency.isEmpty() ? QString("KRW") : originalDay.currency},
            {"dayReported", tr("원본 일지 손익"), originalDay.reportedPnl},
            {"dayOpening", tr("기초 평가액"), originalDay.opening.value},
            {"dayClosing", tr("기말 평가액"), originalDay.closing.value},
            {"dayDeposit", tr("외부 순입금"), originalDay.netDeposit}};
        int i = 0;
        for (const auto& field : amounts) {
            evidence->addWidget(topField(ui->line(ui->more, field[0], field[2]), field[1]), i / 2, i % 2);
            ++i;
        }
        more->addLayout(evidence);
        ui->confirmed =
            new LocalCheckBox(tr("동일한 계좌 범위와 한국 시간 00시 기준의 명세서를 확인했어요."), ui->more);
        ui->confirmed->setObjectName("journalConfirmDay");
        ui->confirmed->setChecked(!summarize(originalDay).profit.isEmpty());
        more->addWidget(ui->confirmed);
        more->addWidget(label(
            ui->more, tr("내부 이체는 제외합니다. 확인된 외부 입출금이 없으면 0을 입력하고, 모르면 빈칸으로 두세요.")));
    }
    auto* grid = new QGridLayout;
    const QList<QStringList> optional{
        {"strategy", tr("전략"), original.strategy}, {"reason", tr("진입 이유"), original.reason},
        {"target", tr("목표가"), original.target},   {"stop", tr("손절가"), original.stop},
        {"risk", tr("위험액"), original.risk},       {"emotion", tr("감정"), original.emotion},
        {"mistake", tr("실수"), original.mistake},   {"tags", tr("태그 · 쉼표로 구분"), original.tags.join(", ")}};
    int n = 0;
    for (const auto& row : optional) {
        grid->addWidget(topField(ui->line(ui->more, row[0], row[2], 8192), row[1]), n / 2, n % 2);
        ++n;
    }
    more->addLayout(grid);
    ui->preview = label(ui->more, {}, "journalPhotoPreview");
    ui->original = original;
    ui->photo = original.photo;
    ui->updatePhoto();
    more->addWidget(ui->preview);
    auto* photoActions = new QHBoxLayout;
    auto* photo = new QPushButton(tr("차트 캡처 선택"), ui->more);
    photo->setObjectName("journalChoosePhoto");
    auto* remove = new QPushButton(tr("사진 빼기"), ui->more);
    remove->setObjectName("journalDropPhoto");
    photoActions->addWidget(photo);
    photoActions->addWidget(remove);
    photoActions->addStretch();
    more->addLayout(photoActions);
    QObject::connect(photo, &QPushButton::clicked, dialog, [ui, dialog, &store] {
        if (ui->locked || !store.isOpen())
            return;
        chooseLocalFile(
            dialog, store, tr("차트 캡처"), "PNG, JPEG (*.png *.jpg *.jpeg)", {}, [ui, &store](const QString& path) {
                if (ui->locked || !store.isOpen())
                    return;
                if (photoBytes(path, ui->photo)) {
                    ui->updatePhoto();
                    feedback(ui->error, {});
                } else
                    ui->invalid(tr("12MB 이하 PNG 또는 JPEG를 선택해 주세요. 사진 크기는 최대 2,400만 화소입니다."));
            });
    });
    QObject::connect(remove, &QPushButton::clicked, dialog, [ui, &store] {
        if (ui->locked || !store.isOpen())
            return;
        if (!ui->photo.isEmpty())
            ui->photo.fill('\0');
        ui->photo.clear();
        ui->updatePhoto();
    });
    ui->custom = new LocalTableWidget(ui->more);
    ui->custom->setObjectName("journalColumns");
    ui->custom->setColumnCount(2);
    ui->custom->setHorizontalHeaderLabels({tr("사용자 열"), tr("기록할 값")});
    ui->custom->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    ui->custom->setMaximumHeight(170);
    const auto sourceColumns = daily ? effectiveDay(store.journal(), day, dailyScope).columns : trade.columns;
    auto names = store.journal().columns;
    for (const auto& name : original.columns.keys())
        if (!names.contains(name))
            names.append(name);
    for (const auto& name : sourceColumns.keys())
        if (!names.contains(name))
            names.append(name);
    for (const auto& name : names) {
        const int i = ui->custom->rowCount();
        ui->custom->insertRow(i);
        auto* header = new QTableWidgetItem(name);
        header->setFlags(header->flags() & ~Qt::ItemIsEditable);
        ui->custom->setItem(i, 0, header);
        ui->custom->setItem(i, 1, new QTableWidgetItem(original.columns.value(name, sourceColumns.value(name))));
    }
    more->addWidget(ui->custom);
    auto* addColumn = new QPushButton(tr("사용자 열 추가"), ui->more);
    addColumn->setObjectName("journalAddColumn");
    more->addWidget(addColumn, 0, Qt::AlignLeft);
    QObject::connect(addColumn, &QPushButton::clicked, dialog, [ui, &store] {
        if (ui->locked || !store.isOpen())
            return;
        const auto row = ui->custom->rowCount();
        if (row >= 128) {
            ui->invalid(tr("사용자 열은 최대 128개까지 만들 수 있어요."));
            return;
        }
        ui->custom->insertRow(row);
        for (int col : {0, 1})
            ui->custom->setItem(row, col, new QTableWidgetItem);
        ui->custom->setCurrentCell(row, 0);
        ui->custom->editItem(ui->custom->item(row, 0));
    });
    ui->draft = new QPlainTextEdit(original.draft, ui->more);
    ui->draft->setObjectName("journalDraft");
    ui->draft->setMinimumHeight(90);
    applyCompactText(ui->draft);
    more->addWidget(topField(ui->draft, tr("복기 초안 · 거래 수치에는 반영되지 않아요")));
    form->addWidget(ui->more);
    ui->more->hide();
    QObject::connect(ui->toggle, &QPushButton::toggled, ui->more, &QWidget::setVisible);
    form->addStretch();
    scroll->setWidget(body);
    layout->addWidget(scroll, 1);
    ui->error = label(dialog, {}, "journalEditorError");
    ui->error->setProperty("tone", "error");
    layout->addWidget(ui->error);
    ui->error->hide();
    QPushButton* save = nullptr;
    auto* buttons = actions(dialog, layout, &save, tr("기록 저장"), "saveJournal");
    // Records of another scope or an exchange may have changed. Only this one counts.
    const auto unchanged = [=](const Journal& book) {
        return book.reviews.value(key) == ui->original && (!daily || book.statements.value(key) == statement) &&
               (!manualDay || book.days.value(key) == originalDay) &&
               (!editable || create || book.trades.value(key) == trade);
    };
    const auto changedMeanwhile = tr("편집하는 동안 이 기록이 바뀌었어요. 다시 열어 현재 값을 확인해 주세요.");
    const bool removable = daily ? (manualDay ? originalDay : statement).date.isValid()
                                 : !create && removableTrade(store.journal(), trade);
    if (removable) {
        // The fill that turned a position belongs to the trade before and after it.
        // A note written before the fills were grouped anew waits to be linked again.
        int joined = 0, waiting = 0;
        if (!daily && !editable) {
            const QSet<QString> fills(trade.fills.cbegin(), trade.fills.cend());
            const auto shares = [&](const QStringList& ids) {
                return std::any_of(ids.cbegin(), ids.cend(), [&](const auto& id) { return fills.contains(id); });
            };
            const auto& trades = store.projectedTrades();
            for (const auto& other : trades)
                joined += other.id != trade.id && shares(other.fills);
            for (const auto& id : unlinkedReviews(store.journal(), trades))
                waiting += id != trade.id && shares(store.journal().reviews.value(id).anchors);
        }
        auto* erase = deleteButton(buttons, tr("기록 삭제"), "deleteJournal");
        const auto question =
            manualDay ? tr("%1의 일간 금액과 사용자 열을 지울까요? 이 날짜에 쓴 복기는 남습니다. 되돌릴 수 없어요.")
                            .arg(dateKey(day))
            : daily ? tr("%1에 가져온 계좌 명세서를 지울까요? 자동으로 조회한 기록과 이 날짜에 쓴 복기는 남습니다. "
                         "되돌릴 수 없어요.")
                          .arg(dateKey(day))
            : editable
                ? tr("‘%1’ 매매 기록과 여기에 쓴 복기, 사진을 지울까요? 되돌릴 수 없어요.").arg(trade.symbol)
                : tr("‘%1’ 매매의 가져온 체결 %2건과 여기에 쓴 복기, 사진을 지울까요? %3남은 체결은 매매 단위로 "
                     "다시 묶습니다. 되돌릴 수 없어요.")
                      .arg(trade.symbol)
                      .arg(trade.fills.size())
                      .arg((joined ? tr("앞뒤로 이어진 매매 %1건과 함께 쓰는 체결도 지워져 그 매매의 손익도 계산할 수 "
                                        "없게 돼요. 그 매매의 복기는 남습니다. ")
                                         .arg(joined)
                                   : QString{}) +
                           (waiting ? tr("이 체결에 썼지만 대상이 바뀐 복기 %1건은 ‘복기 다시 연결’에 남습니다. ")
                                          .arg(waiting)
                                    : QString{}));
        QObject::connect(erase, &QPushButton::clicked, dialog, [=, &store] {
            if (ui->locked)
                return;
            confirmDeletion(dialog, store, tr("기록 삭제"), question, [=, &store] {
                if (ui->locked)
                    return;
                auto book = store.journal();
                const bool regrouped = !daily && !editable && !store.projectedTrades().contains(trade);
                if (!unchanged(book) || regrouped || (!daily && !removeTrade(book, trade))) {
                    ui->invalid(changedMeanwhile);
                    return;
                }
                if (daily)
                    (manualDay ? book.days : book.statements).remove(key);
                QString error;
                if (store.commit(std::move(book), store.generation(), &error))
                    dialog->accept();
                else
                    ui->invalid(error);
            });
        });
    }
    QObject::connect(&store, &Store::cleared, dialog, [ui] {
        ui->locked = true;
        if (!ui->photo.isEmpty())
            ui->photo.fill('\0');
        ui->photo.clear();
        if (!ui->original.photo.isEmpty())
            ui->original.photo.fill('\0');
        ui->original = {};
        ui->updatePhoto();
    });
    const auto submit = [=, &store](const auto& again, bool confirmed) -> void {
        if (ui->locked || !store.isOpen())
            return;
        auto book = store.journal();
        if (!unchanged(book)) {
            ui->invalid(changedMeanwhile);
            return;
        }
        auto updated = trade;
        auto numeric = [&](const QString& field, QString& target) {
            const auto input = ui->get(field);
            target = number(input);
            if (!input.isEmpty() && target.isEmpty()) {
                ui->invalid(tr("쉼표나 통화 기호 없이 숫자를 입력해 주세요."), ui->fields.value(field));
                return false;
            }
            return true;
        };
        auto selectedDay = day;
        auto inherited = sourceColumns;
        bool emptied = false;
        if (editable) {
            updated.provider = ui->get("provider");
            updated.market = ui->get("market");
            updated.alias = ui->get("alias");
            updated.symbol = ui->get("symbol");
            updated.currency = ui->get("currency").toUpper();
            updated.side = ui->side->currentData().toString();
            updated.opened = parseTime(ui->get("opened"), seoul(), false, &updated.openedDay);
            updated.closed = parseTime(ui->get("closed"), seoul(), false, &updated.closedDay);
            if (updated.provider.isEmpty() || updated.symbol.isEmpty()) {
                ui->invalid(tr("거래소와 종목을 입력해 주세요."),
                            ui->fields.value(updated.provider.isEmpty() ? "provider" : "symbol"));
                return;
            }
            if (updated.opened <= 0 || (!ui->get("closed").isEmpty() && updated.closed <= 0) ||
                closesBeforeEntry(updated)) {
                ui->invalid(tr("진입과 종료 시각을 연-월-일 시:분 형식으로 입력해 주세요. 시각을 모르면 날짜만 "
                               "적으세요."),
                            ui->fields.value(updated.opened <= 0 ? "opened" : "closed"));
                return;
            }
            if (!numeric("entry", updated.entryPrice) || !numeric("exit", updated.exitPrice) ||
                !numeric("quantity", updated.quantity) || !numeric("cost", updated.cost) ||
                !numeric("pnl", updated.pnl))
                return;
            QString invalid;
            if (!validTrade(updated, &invalid)) {
                ui->invalid(invalid);
                return;
            }
            book.trades.insert(key, updated);
            selectedDay = dayOf(updated.closed ? updated.closed : updated.opened);
        }
        if (manualDay) {
            const bool confirm = ui->confirmed->isChecked();
            Day d = originalDay;
            d.scope = PersonalScope;
            d.date = day;
            d.currency = ui->get("dayCurrency").toUpper();
            if (!validCurrency(d.currency)) {
                ui->invalid(tr("통화 코드를 확인해 주세요."), ui->fields.value("dayCurrency"));
                return;
            }
            if (!numeric("dayOpening", d.opening.value) || !numeric("dayClosing", d.closing.value) ||
                !numeric("dayDeposit", d.netDeposit) || !numeric("dayReported", d.reportedPnl))
                return;
            // A note is not a daily statement. An empty record would block
            // the import of the real one and appear as a blank exported row.
            if (d.opening.value.isEmpty() && d.closing.value.isEmpty() && d.netDeposit.isEmpty() &&
                d.reportedPnl.isEmpty()) {
                emptied = book.days.remove(key);
                if (emptied)
                    inherited.clear(); // Keep imported personal columns with the note.
            } else if (d != originalDay || confirm != !summarize(originalDay).profit.isEmpty()) {
                d.flowStart = midnight(day);
                d.flowEnd = midnight(day.addDays(1));
                d.flowScope = d.scope;
                d.flowCurrency = d.currency;
                d.opening = {d.opening.value, d.scope, d.currency, d.flowStart, confirm && !d.opening.value.isEmpty()};
                d.closing = {d.closing.value, d.scope, d.currency, d.flowEnd, confirm && !d.closing.value.isEmpty()};
                d.flowsComplete = confirm && !d.netDeposit.isEmpty();
                d.finalRead = false;
                d.source = tr("직접 작성");
                d.issue.clear();
                d.updated = QDateTime::currentMSecsSinceEpoch();
                book.days.insert(key, d);
            }
        }
        Review review;
        review.plan = ui->plan->currentData().toString();
        review.memo = ui->memo->toPlainText();
        review.strategy = ui->get("strategy");
        review.reason = ui->get("reason");
        review.emotion = ui->get("emotion");
        review.mistake = ui->get("mistake");
        review.draft = ui->draft->toPlainText();
        review.photo = ui->photo;
        if (!daily)
            review.anchors = trade.fills;
        for (const auto& tag : ui->get("tags").split(',', Qt::SkipEmptyParts))
            if (!tag.trimmed().isEmpty())
                review.tags.append(tag.trimmed());
        if (!numeric("target", review.target) || !numeric("stop", review.stop) || !numeric("risk", review.risk))
            return;
        QSet<QString> seen;
        for (int i = 0; i < ui->custom->rowCount(); ++i) {
            const auto name = ui->custom->item(i, 0)->text().trimmed();
            const auto value = ui->custom->item(i, 1)->text();
            if (name.isEmpty() && value.isEmpty())
                continue;
            if (name.isEmpty() || name.size() > 160 || seen.contains(name) || sensitiveColumn(name)) {
                ui->invalid(tr("사용자 열마다 서로 다른 이름을 지정하고 인증정보 열은 제외해 주세요."), ui->custom);
                return;
            }
            seen.insert(name);
            if (!book.columns.contains(name))
                book.columns.append(name);
            if (value != inherited.value(name))
                review.columns[name] = value;
        }
        if (!validReview(review)) {
            ui->invalid(tr("복기 내용과 사진·태그·사용자 열의 크기를 확인해 주세요."));
            return;
        }
        if (review.empty())
            book.reviews.remove(key);
        else
            book.reviews.insert(key, review);
        // A refresh may have regrouped the executions this note was opened for.
        if (!daily && !editable && unlinkedReviews(book, store.projectedTrades()).contains(key)) {
            ui->invalid(tr("편집하는 동안 체결 묶음이 바뀌었어요. 메모를 복사해 두고 다시 열어 주세요."));
            return;
        }
        if (emptied && !confirmed) {
            confirmDeletion(dialog, store, tr("기록 삭제"),
                            tr("금액을 모두 비우고 저장하면 %1의 일간 기록이 지워져요. 이 날짜의 복기와 사용자 열은 "
                               "남습니다. 되돌릴 수 없어요.")
                                .arg(dateKey(day)),
                            [again] { again(again, true); });
            return;
        }
        QString error;
        if (!store.commit(std::move(book), store.generation(), &error)) {
            ui->invalid(error);
            return;
        }
        dialog->accept();
        if (saved)
            saved(key, selectedDay);
    };
    QObject::connect(buttons, &QDialogButtonBox::accepted, dialog, [submit] { submit(submit, false); });
    dialog->open();
    (create ? static_cast<QWidget*>(ui->fields["provider"]) : static_cast<QWidget*>(ui->memo))->setFocus();
}
} // namespace

void editTrade(QWidget* parent, Store& store, const Trade& trade, QDate day, bool create,
               const std::function<void(QString, QDate)>& saved) {
    openEditor(parent, store, trade, day, {}, create, saved);
}
void editReadSymbols(QWidget* parent, Store& store, const QString& scope) {
    if (!store.isOpen() || scope.isEmpty() || scope == PersonalScope)
        return;
    auto* dialog = dialogFor(parent, store, tr("Binance USDⓈ-M 조회 종목"), "reportSymbolsDialog", QSize(510, 305));
    auto* body = new QVBoxLayout(dialog);
    body->addWidget(label(dialog, tr("수익 원장과 보유 포지션, 최근 체결에서 종목을 찾습니다. 수수료와 손익이 모두 "
                                     "0이라 빠진 종목이 있다면 여기에 추가하세요.")));
    auto* edit = new QLineEdit(dialog);
    edit->setObjectName("reportExtraSymbols");
    edit->setPlaceholderText("BTCUSDT, ETHUSDC");
    applyCompactInput(edit);
    const auto before = store.journal().sync.value(scope).toObject().value("extraSymbols").toString();
    edit->setText(before);
    body->addWidget(topField(edit, tr("추가할 종목 코드 · 쉼표나 공백으로 구분")));
    auto* notice = label(dialog, tr("이 계좌의 다음 이력 조회부터 Binance에 종목 코드만 추가로 보냅니다. 인증정보를 "
                                    "입력하지 마세요. 지난 날짜를 확인하려면 저장한 뒤 ‘이력 다시 조회’를 누르세요."));
    notice->setProperty("type", "muted");
    body->addWidget(notice);
    auto* error = label(dialog, {}, "reportSymbolError");
    error->setProperty("tone", "error");
    error->hide();
    body->addWidget(error);
    QPushButton* apply = nullptr;
    auto* controls = actions(dialog, body, &apply, tr("조회 종목 저장"), "saveReportSymbols");
    QObject::connect(edit, &QLineEdit::textEdited, dialog, [error] { feedback(error, {}); });
    QObject::connect(controls, &QDialogButtonBox::accepted, dialog, [=, &store] {
        if (!store.isOpen())
            return;
        QStringList symbols;
        if (!extraReadSymbols(edit->text(), &symbols)) {
            feedback(error, tr("USDT 또는 USDC로 끝나는 정확한 종목 코드를 32개까지 입력하세요."));
            edit->setFocus();
            return;
        }
        auto book = store.journal();
        auto cursor = book.sync.value(scope).toObject();
        if (cursor.value("extraSymbols").toString() != before) {
            feedback(error, tr("목록이 바뀌었어요. 창을 다시 열어 확인해 주세요."));
            return;
        }
        if (symbols.isEmpty())
            cursor.remove("extraSymbols");
        else
            cursor["extraSymbols"] = symbols.join(", ");
        if (cursor.isEmpty())
            book.sync.remove(scope);
        else
            book.sync[scope] = cursor;
        QString reason;
        if (!store.commit(std::move(book), store.generation(), &reason)) {
            feedback(error, reason);
            return;
        }
        dialog->accept();
    });
    dialog->open();
    edit->setFocus();
}
void editDailyReview(QWidget* parent, Store& store, QDate day, const QString& scope) {
    openEditor(parent, store, {}, day, scope, false, {});
}

void chooseLocalFile(QWidget* parent, Store& store, const QString& title, const QString& filters,
                     const QString& suggested, const std::function<void(const QString&)>& selected) {
    if (!store.isOpen())
        return;
    auto* chooser = new QFileDialog(parent, title, QString(), filters);
    chooser->setAttribute(Qt::WA_DeleteOnClose);
    chooser->setObjectName("journalFileChooser");
    chooser->setSupportedSchemes({"file"});
    chooser->setOption(QFileDialog::DontUseNativeDialog);
    chooser->setAcceptMode(suggested.isEmpty() ? QFileDialog::AcceptOpen : QFileDialog::AcceptSave);
    chooser->setFileMode(suggested.isEmpty() ? QFileDialog::ExistingFile : QFileDialog::AnyFile);
    chooser->resize(dialogSizeForScreen(parent, chooser->sizeHint()));
    chooser->setLabelText(QFileDialog::Accept, suggested.isEmpty() ? tr("열기") : tr("저장"));
    chooser->setLabelText(QFileDialog::Reject, tr("취소"));
    if (!suggested.isEmpty()) {
        chooser->selectFile(suggested);
        chooser->setDefaultSuffix(QFileInfo(suggested).suffix());
    }
    const auto valid = std::make_shared<bool>(true);
    const auto cancel = [valid, chooser] {
        if (!*valid)
            return;
        *valid = false;
        chooser->reject();
    };
    QObject::connect(&store, &Store::cleared, chooser, cancel);
    if (auto* owner = qobject_cast<QDialog*>(parent))
        QObject::connect(owner, &QDialog::finished, chooser, cancel);
    QObject::connect(chooser, &QDialog::rejected, chooser, [valid] { *valid = false; });
    QObject::connect(chooser, &QFileDialog::fileSelected, parent,
                     [valid, source = QPointer<Store>(&store), selected](const QString& path) {
                         if (!*valid || !source || !source->isOpen() || path.isEmpty())
                             return;
                         *valid = false;
                         selected(path);
                     });
    chooser->open();
}

void confirmRelink(QWidget* parent, Store& store, const QStringList& missing, const QList<Trade>& trades) {
    if (!store.isOpen() || missing.isEmpty())
        return;
    auto* dialog = dialogFor(parent, store, tr("복기 다시 연결"), "journalRelink", QSize(590, 490));
    auto* layout = new QVBoxLayout(dialog);
    layout->addWidget(
        label(dialog, tr("체결 묶음이 바뀌어 복기의 대상을 확인해야 해요. 기존 복기가 있는 매매는 덮어쓰지 않아요.")));
    auto* old = new LocalComboBox(dialog);
    old->setObjectName("journalOrphan");
    auto* target = new LocalComboBox(dialog);
    target->setObjectName("journalTarget");
    for (const auto& id : missing) {
        const auto review = store.journal().reviews.value(id);
        const auto summary = review.memo.isEmpty() ? review.plan : review.memo.simplified();
        old->addItem(tr("기록 %1 · %2").arg(old->count() + 1).arg(summary.left(28)), id);
    }
    target->addItem(tr("매매를 선택해 주세요"), QString{});
    const QSet<QString> detached(missing.cbegin(), missing.cend());
    QHash<QString, int> positions;
    for (int i = 0; i < trades.size(); ++i) {
        const auto& trade = trades[i];
        if (store.journal().reviews.contains(trade.id) && !detached.contains(trade.id))
            continue;
        const auto when = trade.opened ? moment(trade.opened, trade.openedDay) : timestamp(trade.closed);
        const auto name = trade.alias.isEmpty() ? trade.provider : trade.alias;
        target->addItem(
            tr("%1 · %2 · %3 · %4")
                .arg(when, name.left(12), trade.symbol.left(16), trade.side == "BUY" ? tr("매수") : tr("매도")),
            trade.id);
        positions.insert(trade.id, i);
    }
    layout->addWidget(topField(old, tr("대상이 바뀐 복기")));
    auto* sourceInfo = new QPlainTextEdit(dialog);
    sourceInfo->setObjectName("journalOrphanPreview");
    sourceInfo->setAccessibleName(tr("보존할 복기와 원본 체결"));
    sourceInfo->setReadOnly(true);
    sourceInfo->setMaximumHeight(92);
    applyCompactText(sourceInfo);
    layout->addWidget(sourceInfo);
    layout->addWidget(topField(target, tr("연결할 매매")));
    auto* destination = new QPlainTextEdit(dialog);
    destination->setObjectName("journalTargetPreview");
    destination->setAccessibleName(tr("선택한 계좌와 매매 상세"));
    destination->setReadOnly(true);
    destination->setMaximumHeight(134);
    applyCompactText(destination);
    layout->addWidget(destination);
    auto* error = label(dialog, {}, "journalRelinkError");
    layout->addWidget(error);
    QPushButton* ok = nullptr;
    auto* box = actions(dialog, layout, &ok, tr("이 매매에 연결"), "confirmJournalLink");
    auto* erase = deleteButton(box, tr("복기 삭제"), "deleteJournalNote");
    const auto preview = [=, &store] {
        ok->setEnabled(false);
        sourceInfo->setPlainText({});
        destination->setPlainText({});
        if (!store.isOpen())
            return;
        const auto source = old->currentData().toString();
        const auto id = target->currentData().toString();
        const auto& journal = store.journal();
        const auto note = journal.reviews.value(source);
        QStringList lines;
        for (const auto& field : {note.plan, note.memo, note.strategy})
            if (!field.isEmpty())
                lines.append(field);
        if (!note.photo.isEmpty())
            lines.append(tr("사진 첨부됨"));
        for (const auto& anchor : note.anchors) {
            const auto event = journal.events.constFind(anchor);
            if (event == journal.events.cend())
                continue;
            lines.append(tr("기존 체결 %1 · %2 · %3").arg(timestamp(event->time), event->provider, event->symbol));
            break;
        }
        sourceInfo->setPlainText(lines.join('\n'));
        feedback(error, {});
        if (id.isEmpty() || !positions.contains(id))
            return;
        const auto& trade = trades.at(positions.value(id));
        destination->setPlainText((trade.alias.isEmpty() ? QString{} : trade.alias + "\n") + tradeDescription(trade));
        if (source != id && journal.reviews.contains(id)) {
            feedback(error, tr("이미 복기가 있는 매매예요. 다른 대상을 선택해 주세요."));
            return;
        }
        ok->setEnabled(journal.reviews.contains(source));
    };
    QObject::connect(old, &QComboBox::currentIndexChanged, dialog, [target, preview] {
        target->setCurrentIndex(0);
        preview();
    });
    QObject::connect(target, &QComboBox::currentIndexChanged, dialog, preview);
    preview();
    const auto generation = store.generation();
    QObject::connect(
        box, &QDialogButtonBox::accepted, dialog, [&store, old, target, trades, generation, dialog, error] {
            auto book = store.journal();
            for (const auto& trade : trades)
                if (trade.id == target->currentData().toString()) {
                    QString reason;
                    if (relinkReview(book, old->currentData().toString(), trade) &&
                        store.commit(book, generation, &reason))
                        dialog->accept();
                    else
                        feedback(error, reason.isEmpty() ? tr("이미 복기가 있는 매매예요. 다른 대상을 선택해 주세요.")
                                                         : reason);
                    return;
                }
        });
    QObject::connect(erase, &QPushButton::clicked, dialog, [=, &store] {
        const auto id = old->currentData().toString();
        const auto name = old->currentText();
        confirmDeletion(
            dialog, store, tr("복기 삭제"),
            tr("‘%1’ 복기와 여기에 넣은 사진을 지울까요? 매매와 체결은 남습니다. 되돌릴 수 없어요.").arg(name),
            [=, &store] {
                auto book = store.journal();
                QString reason;
                if (book.reviews.remove(id) && store.commit(std::move(book), generation, &reason))
                    dialog->accept();
                else
                    feedback(error, reason.isEmpty() ? tr("기록이 바뀌었어요. 창을 다시 열어 확인해 주세요.") : reason);
            });
    });
    QObject::connect(&store, &Store::cleared, dialog, [old, target] {
        old->clear();
        target->clear();
    });
    dialog->open();
}

void openImport(QWidget* parent, Store& store, const Workbook& workbook, const QList<AssetRecordId>& ledgerIds,
                const std::function<void(QDate, const QString&)>& imported, const QString& selectedScope,
                const QString& scopeLabel) {
    if (!store.isOpen() || workbook.sheets.isEmpty())
        return;
    auto* dialog = dialogFor(parent, store, tr("매매일지 가져오기"), "journalImport", QSize(960, 720));
    auto* layout = new QVBoxLayout(dialog);
    auto* hint =
        label(dialog, tr("시트와 열을 확인하세요. 첫 5행만 미리 보여 드립니다. 중복·충돌·확인 필요 행은 건너뜁니다."));
    hint->setProperty("type", "banner");
    layout->addWidget(hint);
    auto* row = new QGridLayout;
    auto selector = [dialog](const char* name) {
        auto* box = new LocalComboBox(dialog);
        box->setObjectName(name);
        box->setCompact();
        box->setMaximumWidth(QWIDGETSIZE_MAX);
        box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        return box;
    };
    auto* sheet = selector("journalSheet");
    // Start with the sheet that names the most journal columns, and with its fullest table.
    int chosen = 0, most = 1;
    for (const auto& entry : workbook.sheets) {
        if (const auto names = entry.table ? 0 : rowKind(entry.headers).titles; names > most) {
            most = names;
            chosen = sheet->count();
        }
        sheet->addItem(entry.name);
    }
    sheet->setCurrentIndex(chosen);
    auto* kind = selector("journalImportType");
    kind->addItems({tr("자동 판별"), tr("매매 단위"), tr("일간 합계"), tr("원본 체결")});
    auto* zone = selector("journalZone");
    zone->addItems(
        {"Asia/Seoul", "UTC", "America/New_York", "Asia/Tokyo", "Europe/London", "Asia/Hong_Kong", "Asia/Singapore"});
    zone->setEditable(true);
    auto* currency = new QLineEdit("KRW", dialog);
    currency->setObjectName("journalCurrency");
    currency->setMaxLength(16);
    applyCompactInput(currency, CompactButtonHeight);
    auto* costs = new LocalCheckBox(tr("손익에 비용 포함"), dialog);
    costs->setObjectName("journalCostsIncluded");
    const auto costHint =
        tr("원본 손익이 비용을 뺀 금액이면 켜세요. 원본 체결에서는 그 행의 비용만 뺀 금액일 때 켭니다.");
    costs->setToolTip(costHint);
    costs->setAccessibleDescription(costHint);
    row->addWidget(topField(sheet, tr("시트")), 0, 0);
    row->addWidget(topField(kind, tr("행 유형")), 0, 1);
    row->addWidget(topField(zone, tr("원본 시간대")), 0, 2);
    row->addWidget(topField(currency, tr("기본 통화")), 0, 3);
    row->addWidget(costs, 0, 4, Qt::AlignBottom);
    row->setColumnStretch(0, 2);
    row->setColumnStretch(1, 2);
    row->setColumnStretch(2, 3);
    row->setColumnStretch(3, 1);
    layout->addLayout(row);
    auto* supplemental = new LocalCheckBox(tr("‘%1’와 동일한 계좌 범위의 일간 명세서로 보완").arg(scopeLabel), dialog);
    supplemental->setObjectName("journalScopeConfirmation");
    supplemental->setVisible(!selectedScope.isEmpty() && selectedScope != PersonalScope);
    layout->addWidget(supplemental);
    auto* preview = new QTableWidget(dialog);
    preview->setObjectName("journalPreview");
    preview->setAccessibleName(tr("원본 열과 매핑 · 첫 5행"));
    preview->setEditTriggers(QAbstractItemView::NoEditTriggers);
    preview->verticalHeader()->setDefaultSectionSize(40);
    preview->setTextElideMode(Qt::ElideRight);
    layout->addWidget(preview, 1);
    auto* status = label(dialog, {}, "journalImportSummary");
    layout->addWidget(status);
    auto* issues = new QPlainTextEdit(dialog);
    issues->setObjectName("journalImportIssues");
    issues->setReadOnly(true);
    issues->setAccessibleName(tr("가져오지 않는 행과 사유"));
    issues->setMaximumHeight(92);
    applyCompactText(issues);
    layout->addWidget(issues);
    auto* warning = label(dialog, {}, "journalImportNotes");
    warning->setProperty("tone", "warning");
    layout->addWidget(warning);
    QPushButton* apply = nullptr;
    auto* buttons = actions(dialog, layout, &apply, tr("확인 후 가져오기"), "confirmJournalImport");
    struct State {
        Workbook file;
        ImportPreview preview;
        std::unique_ptr<ImportScan> scan;
        quint64 generation = 0;
        bool filling = false;
        QDate firstDay;
        QString destination;
        QByteArray zone; // As the titles of the chosen times suggest it.
    };
    auto state = std::make_shared<State>();
    state->file = workbook;
    auto* timer = new QTimer(dialog);
    timer->setSingleShot(true);
    timer->setInterval(100);
    auto* nextPart = new QTimer(dialog);
    nextPart->setSingleShot(true);
    const auto advance = [=, &store] {
        if (!state->scan || !store.isOpen())
            return;
        if (!state->scan->advance(32)) {
            status->setText(tr("원장과 대조 중 · %1 / %2행").arg(state->scan->processed()).arg(state->scan->total()));
            nextPart->start(0);
            return;
        }
        state->preview = state->scan->takeResult();
        state->scan.reset();
        const auto& result = state->preview;
        apply->setEnabled(result.error.isEmpty() && result.ready > 0);
        status->setText(result.error.isEmpty() ? tr("가져오기 %1건  ·  중복 %2건  ·  충돌 %3건  ·  확인 필요 %4건")
                                                     .arg(result.ready)
                                                     .arg(result.duplicates)
                                                     .arg(result.conflicts)
                                                     .arg(result.unknown)
                                               : result.error);
        if (result.error.isEmpty() && !result.omitted.isEmpty())
            status->setText(status->text() + "\n" +
                            tr("이 유형에 저장하지 않는 열 · %1 (남기려면 ‘사용자 열로 보존’을 선택하세요)")
                                .arg(result.omitted.join(", ")));
        if (result.error.isEmpty() && !result.side.isEmpty())
            status->setText(status->text() + "\n" +
                            tr("방향 열이 없어 열 이름의 매수·매도 순서에 따라 모두 %1로 기록해요.")
                                .arg(result.side == "BUY" ? tr("매수") : tr("매도")));
        if (result.error.isEmpty() && result.keptNotes)
            status->setText(status->text() + "\n" +
                            tr("이미 복기를 쓴 매매 %1건은 그 복기를 그대로 두고 파일의 메모와 사용자 열은 가져오지 "
                               "않아요.")
                                .arg(result.keptNotes));
        if (result.error.isEmpty() && result.unpriced)
            status->setText(status->text() + "\n" +
                            tr("손익 열이 없어 시장이 ‘현물’인 매매만 가격으로 손익을 계산해요. 주식과 코인 현물은 "
                               "시장 열에 ‘현물’이라고 적고, 선물은 손익 열을 추가해 주세요."));
        if (result.error.isEmpty() && !result.taxes.isEmpty())
            status->setText(status->text() + "\n" +
                            tr("세금은 손익에서 빼지 않고 사용자 열로만 남겨요 · %1. 함께 빼려면 파일에서 수수료에 "
                               "더해 주세요.")
                                .arg(result.taxes.join(", ")));
        if (result.error.isEmpty() && !result.apart.isEmpty())
            status->setText(
                status->text() + "\n" +
                tr("같은 종목인지 확실하지 않아 매매를 따로 묶는 이름이 있어요 · %1. 같은 종목이라면 두 파일의 "
                   "거래소·시장·종목을 똑같이 적어 주세요.")
                    .arg(result.apart.first(qMin(3, int(result.apart.size()))).join(", ")));
        if (result.error.isEmpty() && result.dateOnly)
            status->setText(status->text() + "\n" +
                            tr("시각이 없는 매매 %1건은 날짜만 기록해요. 종료 열이 없으면 그 날짜에 종료한 것으로 "
                               "봅니다.")
                                .arg(result.dateOnly));
        QStringList problems;
        state->firstDay = {};
        for (int i = 0; i < result.rows.size(); ++i) {
            const auto& r = result.rows[i];
            if (r.status != ImportRow::Status::Ready) {
                if (problems.size() < 500)
                    problems << tr("데이터 %1행 · %2 · %3").arg(i + 1).arg(r.label(), r.reason);
                continue;
            }
            if (state->firstDay.isValid())
                continue;
            if (result.candidate.statements.contains(r.key))
                state->firstDay = result.candidate.statements.value(r.key).date;
            else if (result.candidate.days.contains(r.key))
                state->firstDay = result.candidate.days.value(r.key).date;
            else if (result.candidate.trades.contains(r.key)) {
                const auto t = result.candidate.trades.value(r.key);
                state->firstDay = dayOf(t.closed ? t.closed : t.opened);
            } else if (result.candidate.events.contains(r.key))
                state->firstDay = dayOf(result.candidate.events.value(r.key).time);
        }
        if (result.duplicates + result.conflicts + result.unknown > 500)
            problems << tr("처음 500건의 사유만 표시합니다.");
        issues->setPlainText(problems.join('\n'));
        issues->setVisible(!problems.isEmpty());
    };
    QObject::connect(nextPart, &QTimer::timeout, dialog, advance);
    const auto showNotes = [=](const Sheet& selected, const ImportMapping& mapping) {
        QStringList notes;
        if (!state->file.warning.isEmpty())
            notes << state->file.warning;
        if (selected.tables > 1)
            notes
                << tr("이 시트에는 표가 %1개 있어요. 지금 고른 표만 가져오니 나머지는 ‘시트’에서 골라 따로 가져오세요.")
                       .arg(selected.tables);
        if (selected.leadingRows)
            notes << tr("열 이름 위에 있는 %1개 행은 제목으로 보고 가져오지 않아요.").arg(selected.leadingRows);
        if (selected.calculated)
            notes << tr("수식은 실행하지 않고, 파일을 저장할 때의 결과값을 읽어요.");
        const auto stated = statedZones(selected.headers, mapping.fields);
        const auto zones = stated.values();
        const auto named = [&](const QString& field) { return selected.headers.value(mapping.fields.indexOf(field)); };
        if (QSet<QByteArray>(zones.cbegin(), zones.cend()).size() > 1) {
            QStringList columns;
            for (const auto& field : stated.keys())
                columns << named(field);
            notes << tr("시간대가 다른 열은 열 이름에 적힌 시간대로 각각 읽어요 · %1").arg(columns.join(", "));
        } else if (!zones.isEmpty() && zones.first() != mapping.zone)
            notes << tr("‘%1’ 열 이름의 시간대와 고른 원본 시간대(%2)가 달라요. 고른 시간대로 읽으니 확인해 주세요.")
                         .arg(named(stated.firstKey()), QString::fromUtf8(mapping.zone));
        warning->setText(notes.join('\n'));
        warning->setVisible(!notes.isEmpty());
    };
    const auto rebuild = [=, &store] {
        if (!store.isOpen() || state->file.sheets.isEmpty() || state->filling || sheet->currentIndex() < 0)
            return;
        const auto& selected = state->file.sheets.at(sheet->currentIndex());
        ImportMapping mapping;
        if (supplemental->isChecked())
            mapping.scope = selectedScope;
        mapping.currency = currency->text().trimmed().toUpper();
        mapping.kind = ImportMapping::Kind(kind->currentIndex());
        mapping.includesCosts = costs->isChecked();
        for (int i = 0; i < preview->rowCount(); ++i) {
            auto* combo = qobject_cast<QComboBox*>(preview->cellWidget(i, 1));
            if (!combo)
                return;
            mapping.fields.append(combo->currentData().toString());
        }
        // Another column of times may name another zone.
        if (const auto suggested = suggestZone(selected.headers, mapping.fields); suggested != state->zone) {
            state->zone = suggested;
            state->filling = true;
            zone->setCurrentText(QString::fromUtf8(suggested));
            state->filling = false;
        }
        mapping.zone = zone->currentText().trimmed().toUtf8();
        showNotes(selected, mapping);
        state->generation = store.generation();
        state->destination = mapping.scope;
        timer->stop();
        nextPart->stop();
        apply->setEnabled(false);
        issues->clear();
        issues->hide();
        state->preview = {};
        state->scan =
            std::make_unique<ImportScan>(selected, mapping, store.journal(), ledgerIds, &store.projectedTrades());
        advance();
    };
    const auto queue = [state, apply, timer, nextPart, status] {
        if (state->filling)
            return;
        apply->setEnabled(false);
        nextPart->stop();
        state->scan.reset();
        state->preview = {};
        status->setText(tr("새 열 설정으로 다시 확인합니다."));
        timer->start();
    };
    const auto loadSheet = [=, &store] {
        if (sheet->currentIndex() < 0 || state->file.sheets.isEmpty())
            return;
        state->filling = true;
        const auto& selected = state->file.sheets.at(sheet->currentIndex());
        const auto mapping = suggestMapping(selected, store.journal());
        kind->setCurrentIndex(int(mapping.kind));
        zone->setCurrentText(QString::fromUtf8(mapping.zone));
        state->zone = suggestZone(selected.headers, mapping.fields);
        currency->setText(mapping.currency);
        costs->setChecked(mapping.includesCosts);
        const auto count = qMin(5, int(selected.rows.size()));
        preview->clear();
        preview->setRowCount(selected.headers.size());
        preview->setColumnCount(2 + count);
        QStringList headers{tr("원본 열"), tr("가져올 항목")};
        for (int i = 0; i < count; ++i)
            headers.append(tr("%1행").arg(i + 1));
        preview->setHorizontalHeaderLabels(headers);
        preview->setColumnWidth(0, 150);
        preview->setColumnWidth(1, 172);
        for (int i = 0; i < selected.headers.size(); ++i) {
            preview->setItem(i, 0, new QTableWidgetItem(selected.headers[i]));
            auto* column = selector("journalMapping");
            column->setAccessibleName(tr("%1의 가져올 항목").arg(selected.headers[i]));
            for (const auto& field : journalFields())
                column->addItem(field.second, field.first);
            const bool sensitive = sensitiveColumn(selected.headers[i]);
            column->setCurrentIndex(column->findData(sensitive ? QString("ignore") : mapping.fields.value(i)));
            column->setEnabled(!sensitive);
            preview->setCellWidget(i, 1, column);
            const auto display = [column, preview, state, sheet, i, count] {
                if (state->file.sheets.isEmpty() || sheet->currentIndex() < 0)
                    return;
                const auto& selected = state->file.sheets.at(sheet->currentIndex());
                for (int j = 0; j < count; ++j)
                    preview->setItem(i, j + 2,
                                     new QTableWidgetItem(!column->isEnabled() || column->currentData() == "ignore"
                                                              ? QStringLiteral("—")
                                                              : cellText(selected, j, i).left(512)));
            };
            display();
            QObject::connect(column, &QComboBox::currentIndexChanged, dialog, [display, queue] {
                display();
                queue();
            });
        }
        state->filling = false;
        rebuild();
    };
    QObject::connect(timer, &QTimer::timeout, dialog, rebuild);
    QObject::connect(sheet, &QComboBox::currentIndexChanged, dialog, loadSheet);
    QObject::connect(kind, &QComboBox::currentIndexChanged, dialog, queue);
    QObject::connect(zone, &QComboBox::currentTextChanged, dialog, queue);
    QObject::connect(currency, &QLineEdit::textChanged, dialog, queue);
    QObject::connect(costs, &QCheckBox::toggled, dialog, queue);
    QObject::connect(supplemental, &QCheckBox::toggled, dialog, queue);
    const auto discard = [state, timer, nextPart, sheet, apply] {
        timer->stop();
        nextPart->stop();
        apply->setEnabled(false);
        state->scan.reset();
        state->destination.clear();
        state->file = {};
        state->preview = {};
        sheet->clear();
    };
    QObject::connect(&store, &Store::cleared, dialog, discard);
    QObject::connect(dialog, &QDialog::rejected, dialog, discard);
    QObject::connect(buttons, &QDialogButtonBox::accepted, dialog, [=, &store] {
        if (!apply->isEnabled() || !store.isOpen())
            return;
        if (state->generation != store.generation()) {
            rebuild();
            warning->setText(tr("기록이 갱신됐어요. 새 미리보기를 확인하고 다시 눌러 주세요."));
            warning->show();
            return;
        }
        QString error;
        if (!store.commit(state->preview.candidate, state->generation, &error)) {
            feedback(status, error);
            return;
        }
        dialog->accept();
        if (imported)
            imported(state->firstDay, state->destination);
    });
    loadSheet();
    dialog->open();
}

QString shareHtml(const Sheet& sheet, const QString& title, bool print) {
    QString html =
        "<!doctype html><html lang=\"ko\"><head><meta charset=\"utf-8\">"
        "<meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; style-src 'unsafe-inline'\">"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<style>body{font-family:sans-serif;line-height:1.45;margin:1.5em}table{border-collapse:collapse}"
        "th,td{padding:5px;border:1px solid silver;vertical-align:top}"
        "th{text-align:left}td{white-space:pre-wrap;overflow-wrap:anywhere}</style></head><body><h2>" +
        title.toHtmlEscaped() + "</h2>";
    // Days have their zone behind the currency. In a list of trades it is only a column of the user.
    const bool zones = sheet.headers.value(6) == zoneColumn();
    html += "<p>KEEFI · " +
            (zones ? tr("날짜는 각 행의 기준 시간대를 따릅니다 · — 표시는 미확인 값입니다.")
                   : tr("한국 시간 기준 · — 표시는 미확인 값입니다.")) +
            "</p>";
    // A 23+ column journal (including optional notes and custom fields) does
    // not fit on paper. Print labelled records instead of clipping columns.
    if (print && sheet.headers.size() > 8) {
        int rowNumber = 0;
        for (const auto& row : sheet.rows) {
            html += "<h3>" + tr("기록 %1 / %2").arg(++rowNumber).arg(sheet.rows.size()) + "</h3><table width='100%'>";
            for (int column = 0; column < sheet.headers.size(); ++column) {
                const auto value = row.value(column);
                html += "<tr><th width='24%'>" + sheet.headers.at(column).toHtmlEscaped() + "</th><td width='76%'>" +
                        (value.isEmpty() ? QStringLiteral("—") : value.toHtmlEscaped().replace('\n', "<br>")) +
                        "</td></tr>";
            }
            html += "</table>";
        }
        return html + "</body></html>";
    }
    html += "<table><thead><tr>";
    for (const auto& header : sheet.headers)
        html += "<th>" + header.toHtmlEscaped() + "</th>";
    html += "</tr></thead><tbody>";
    for (const auto& row : sheet.rows) {
        html += "<tr>";
        for (const auto& cell : row) {
            auto text = cell.isEmpty() ? QStringLiteral("—") : cell.toHtmlEscaped();
            // Browsers keep line breaks through pre-wrap. Qt's PDF tables do not.
            if (print)
                text.replace('\n', "<br>");
            html += "<td>" + text + "</td>";
        }
        html += "</tr>";
    }
    return html + "</tbody></table></body></html>";
}

void openExchange(QWidget* parent, Store& store, const QList<Trade>& trades, const QList<Day>& days, QDate date) {
    if (!store.isOpen())
        return;
    auto* dialog = dialogFor(parent, store, tr("리포트 내보내기"), "journalExport", QSize(620, 455));
    auto* layout = new QVBoxLayout(dialog);
    auto* info = label(dialog, tr("일반 교환 파일은 암호화된 백업과 다릅니다. 선택한 내용이 파일에 그대로 저장돼요. "
                                  "차트 사진과 복기 초안은 포함하지 않습니다."));
    info->setProperty("type", "banner");
    layout->addWidget(info);
    auto* kind = new LocalComboBox(dialog);
    kind->setObjectName("journalExportType");
    kind->addItems({tr("매매일지"), tr("일간 기록")});
    kind->setCurrentIndex(trades.isEmpty() ? 1 : 0);
    auto* format = new LocalComboBox(dialog);
    format->setObjectName("journalFileFormat");
    format->addItems({"XLSX", "CSV", "HTML", "PDF"});
    auto* period = new LocalComboBox(dialog);
    period->setObjectName("journalExportPeriod");
    period->addItems({date.toString("yyyy-MM"), tr("선택한 날짜"), tr("현재 조회 범위 전체")});
    auto* choices = new QHBoxLayout;
    choices->addWidget(topField(kind, tr("내용")));
    choices->addWidget(topField(period, tr("기간")));
    choices->addWidget(topField(format, tr("파일 형식")));
    layout->addLayout(choices);
    auto* includeAlias = new LocalCheckBox(tr("계좌 별칭 포함"), dialog);
    includeAlias->setObjectName("journalExportAlias");
    auto* includeNotes = new LocalCheckBox(tr("메모·태그·전략과 사용자 열 포함"), dialog);
    includeNotes->setObjectName("journalExportMemo");
    layout->addWidget(includeAlias);
    layout->addWidget(includeNotes);
    auto* summary = label(dialog, {}, "journalExportSummary");
    layout->addWidget(summary);
    layout->addStretch();
    auto* status = label(dialog, {}, "journalExportStatus");
    layout->addWidget(status);
    QPushButton* save = nullptr;
    auto* buttons = actions(dialog, layout, &save, tr("저장 위치 선택"), "confirmJournalExport");
    struct Exchange {
        QList<Trade> trades;
        QList<Day> days;
        Sheet preview;
        quint64 revision = 0;
        bool closed = false;
    };
    const auto session = std::make_shared<Exchange>();
    session->trades = trades;
    session->days = days;
    const auto generation = store.generation();
    const auto refresh = [=, &store] {
        if (session->closed || !store.isOpen())
            return;
        ++session->revision;
        const auto includes = [date, period](QDate day) {
            if (period->currentIndex() == 2)
                return true;
            if (period->currentIndex() == 1)
                return date == day;
            return day.year() == date.year() && day.month() == date.month();
        };
        includeAlias->setEnabled(kind->currentIndex() == 0);
        int blank = 0;
        if (kind->currentIndex() == 0) {
            QList<Trade> list;
            for (const auto& t : session->trades)
                if (includes(dayOf(t.closed ? t.closed : t.opened)))
                    list << t;
            session->preview =
                exportTrades(list, store.journal(), includeAlias->isChecked(), includeNotes->isChecked());
        } else {
            QList<Day> list;
            for (const auto& d : session->days)
                if (includes(d.date))
                    list << d;
            session->preview = exportDays(list, store.journal(), includeNotes->isChecked());
            blank = int(std::count_if(list.cbegin(), list.cend(), withheld));
        }
        summary->setText(tr("%1행 · %2").arg(session->preview.rows.size()).arg(session->preview.headers.join(", ")));
        if (blank)
            summary->setText(summary->text() + "\n" +
                             tr("확인하지 않은 평가액이나 입출금이 있는 %1일은 그 칸을 비워 둬요.").arg(blank));
        save->setEnabled(!session->preview.rows.isEmpty());
        if (session->preview.rows.isEmpty())
            feedback(status, tr("기간이나 내보낼 내용을 바꿔 주세요."));
        else if (format->currentIndex() >= 2 && session->preview.rows.size() > 1000) {
            feedback(status,
                     tr("공유 문서는 한 번에 1,000행까지 만들 수 있어요. 기간을 줄이거나 표 형식을 선택해 주세요."));
            save->setEnabled(false);
        } else
            feedback(status, {});
    };
    for (auto* choice : {kind, period, format})
        QObject::connect(choice, &QComboBox::currentIndexChanged, dialog, refresh);
    for (auto* box : {includeNotes, includeAlias})
        QObject::connect(box, &QCheckBox::toggled, dialog, refresh);
    // Do not leave export data in callbacks waiting for deferred deletion.
    QObject::connect(dialog, &QDialog::finished, dialog, [session, summary] {
        session->closed = true;
        session->trades.clear();
        session->days.clear();
        session->preview = {};
        summary->clear();
    });
    QObject::connect(buttons, &QDialogButtonBox::accepted, dialog, [=, &store] {
        if (!save->isEnabled() || session->closed || !store.isOpen())
            return;
        for (auto* chooser : dialog->findChildren<QFileDialog*>("journalFileChooser", Qt::FindDirectChildrenOnly)) {
            if (chooser->isVisible()) {
                chooser->raise();
                chooser->activateWindow();
                return;
            }
        }
        const auto choice = session->revision;
        const auto suffix = format->currentText().toLower();
        const auto name = tr("KEEFI-%1-%2.%3").arg(session->preview.name, dateKey(date), suffix);
        chooseLocalFile(
            dialog, store, tr("리포트 저장"), format->currentText() + " (*." + suffix + ")", name,
            [=, &store](const QString& path) {
                if (session->closed || !store.isOpen())
                    return;
                if (choice != session->revision) {
                    feedback(status,
                             tr("내보낼 내용이 바뀌었어요. 포함할 항목을 확인하고 저장 위치를 다시 선택해 주세요."));
                    return;
                }
                if (QFileInfo(path).suffix().toLower() != suffix) {
                    feedback(status, tr("선택한 형식의 파일 확장자를 확인해 주세요."));
                    return;
                }
                if (store.generation() != generation) {
                    feedback(status, tr("새 기록이 들어왔어요. 내보내기 창을 다시 열어 주세요."));
                    return;
                }
                bool ok = false;
                QString error;
                if (suffix == "csv" || suffix == "xlsx")
                    ok = saveWorkbook(path, session->preview, &error);
                else {
                    QSaveFile file(path);
                    if (file.open(QIODevice::WriteOnly)) {
                        const auto html = shareHtml(session->preview, session->preview.name, suffix == "pdf");
                        if (suffix == "html") {
                            const auto utf8 = html.toUtf8();
                            ok = file.write(utf8) == utf8.size();
                        } else {
                            {
                                QPdfWriter pdf(&file);
                                pdf.setCreator("KEEFI");
                                pdf.setTitle(session->preview.name);
                                pdf.setPageSize(QPageSize(QPageSize::A4));
                                pdf.setPageOrientation(session->preview.headers.size() > 8 ? QPageLayout::Portrait
                                                                                           : QPageLayout::Landscape);
                                pdf.setResolution(96);
                                QTextDocument doc;
                                QTextOption option;
                                option.setWrapMode(QTextOption::WrapAnywhere);
                                doc.setDefaultTextOption(option);
                                doc.setDefaultFont(KeefiFonts::font(FontRole::Caption12));
                                doc.setHtml(html);
                                doc.print(&pdf);
                            }
                            ok = file.error() == QFileDevice::NoError && file.size() > 0;
                        }
                        ok = ok && store.isOpen() && file.commit();
                    }
                }
                if (ok)
                    dialog->accept();
                else
                    feedback(status, error.isEmpty() ? tr("저장 위치와 파일 크기를 확인해 주세요.") : error);
            });
    });
    refresh();
    dialog->open();
}
} // namespace keefi::report
