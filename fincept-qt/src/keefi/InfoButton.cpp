#include "keefi/InfoButton.h"

#include "keefi/ActionControls.h"
#include "keefi/CompactControls.h"
#include "keefi/DialogSizing.h"
#include "keefi/KeefiFonts.h"
#include "keefi/KeefiVisuals.h"
#include "keefi/PlainToolTip.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTextDocument>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
namespace keefi {
struct InfoButton::Private {
    InfoButton* q = nullptr;
    QString title, publicText, privateText;
    bool privateAllowed = false;
    QPointer<QDialog> dialog;
    QPointer<QPlainTextEdit> publicWidget, privateWidget;
    QPointer<QLabel> privateHeading;
    std::optional<PublicSourceInformation> publicSource;
    std::array<QPointer<QLabel>, 5> publicSourceValues;
    QPointer<QLabel> publicHeading;
    QPointer<QScrollArea> sourceArea;
    quint64 renderVersion = 0;

    // The source rows and both notes scroll, so a short display shortens them
    // instead of pushing the close button off the screen.
    void fitDialog(const QWidget* sourceTable, const QWidget* buttons) {
        const int room = std::max(280, q->window()->width() - 32);
        if (!publicSource) {
            dialog->resize(dialogSizeForScreen(q, QSize(std::min(520, room), 380)));
            return;
        }
        const auto* layout = dialog->layout();
        const auto margins = layout->contentsMargins();
        const int width = std::min(420, room);
        const int contentWidth = width - margins.left() - margins.right();
        const auto notesHeight = [contentWidth](const QPlainTextEdit* body) {
            QTextDocument notes;
            notes.setDefaultFont(body->font());
            notes.setPlainText(body->toPlainText());
            notes.setTextWidth(contentWidth - 12);
            const int wanted = std::max(body->minimumSizeHint().height(), int(std::ceil(notes.size().height())) + 4);
            return std::min(body->maximumHeight(), wanted);
        };
        int height = margins.top() + margins.bottom() + publicHeading->sizeHint().height() +
                     sourceTable->heightForWidth(contentWidth) + buttons->sizeHint().height() + 2 * layout->spacing();
        if (!publicWidget->isHidden())
            height += notesHeight(publicWidget) + layout->spacing();
        if (!privateWidget->isHidden())
            height += privateHeading->sizeHint().height() + notesHeight(privateWidget) + 2 * layout->spacing();
        const auto limit = dialogSizeForScreen(q, QSize(width, 480));
        dialog->setMaximumHeight(limit.height());
        dialog->resize(QSize(width, height).boundedTo(limit));
    }

    void render() {
        if (!dialog)
            return;
        // Text and focus changes can synchronously close, lock or replace the
        // dialog. Never restore an earlier render's content in that case.
        const QPointer<InfoButton> owner(q);
        const auto currentDialog = dialog;
        const auto version = ++renderVersion;
        const auto current = [&] {
            return owner && currentDialog && owner->d_->dialog == currentDialog && owner->d_->renderVersion == version;
        };
        const auto publicBody = publicWidget, privateBody = privateWidget;
        const auto heading = privateHeading, titleHeading = publicHeading;
        const auto publicCopy = publicText;
        const auto titleCopy = title.isEmpty() ? InfoButton::tr("정보") : title;
        const auto source = publicSource;
        const auto values = publicSourceValues;
        const auto scroll = sourceArea;
        currentDialog->setWindowTitle(titleCopy);
        if (!current())
            return;
        if (titleHeading)
            titleHeading->setText(titleCopy);
        if (!current())
            return;
        if (source) {
            const std::array<QString, 5> fields{source->basis, source->source, source->delay, source->unit,
                                                source->caution};
            for (size_t i = 0; i < fields.size(); ++i) {
                if (values[i] && values[i]->text() != fields[i])
                    values[i]->setText(fields[i]);
                if (!current())
                    return;
            }
        }
        if (scroll) {
            if (source && scroll->isHidden())
                scroll->verticalScrollBar()->setValue(0);
            if (!current())
                return;
            scroll->setVisible(source.has_value());
            if (!current())
                return;
        }
        if (publicBody && publicBody->toPlainText() != publicCopy)
            publicBody->setPlainText(publicCopy);
        if (!current())
            return;
        if (publicBody)
            publicBody->setVisible(!source || !publicCopy.isEmpty());
        if (!current())
            return;
        // Read the private input only after the public widgets finished
        // notifying their owners and the permission is still current.
        const auto privateCopy = privateAllowed ? privateText : QString{};
        if (privateBody && privateBody->toPlainText() != privateCopy)
            privateBody->setPlainText(privateCopy);
        if (!current())
            return;
        if (privateBody)
            privateBody->setVisible(!privateCopy.isEmpty());
        if (!current())
            return;
        if (heading)
            heading->setVisible(!privateCopy.isEmpty());
    }
};
InfoButton::InfoButton(QWidget* parent) : QToolButton(parent), d_(std::make_unique<Private>()) {
    d_->q = this;
    setObjectName("infoButton");
    applyCompactButton(this, true);
    setToolButtonStyle(Qt::ToolButtonIconOnly);
    setIconSize(QSize(18, 18));
    bindThemePresentation(this, [this] { setIcon(informationGlyph(themeColors().text)); });
    setAccessibleName(tr("정보 보기"));
    setAccessibleDescription(tr("정의와 원천 정보"));
    connect(this, &QToolButton::clicked, this, &InfoButton::openInformation);
}
InfoButton::~InfoButton() {
    // Disconnect while Private still exists, before QObject destroys child dialogs.
    const auto dialogs = findChildren<QDialog*>("infoDialog", Qt::FindDirectChildrenOnly);
    for (auto* dialog : dialogs) {
        disconnect(dialog, nullptr, this, nullptr);
        delete dialog;
    }
}
void InfoButton::setInformation(const QString& title, const QString& publicText) {
    d_->publicSource.reset();
    d_->title = title;
    d_->publicText = publicText;
    setAccessibleName(title.isEmpty() ? tr("정보 보기") : title + tr(" 정보 보기"));
    setToolTip(plainToolTip(accessibleName()));
    d_->render();
}
void InfoButton::setPublicSourceInformation(const QString& title, const QString& summary,
                                            const PublicSourceInformation& fields, const QString& supplementalText) {
    d_->publicSource = fields;
    d_->title = title;
    d_->publicText = supplementalText;
    const auto name = title.isEmpty() ? tr("정보 보기") : title + tr(" 정보 보기");
    if (accessibleName() != name)
        setAccessibleName(name);
    const auto tooltip = plainToolTip(summary);
    if (toolTip() != tooltip)
        setToolTip(tooltip);
    d_->render();
}
void InfoButton::setPrivateAccess(bool allowed) {
    if (!allowed) {
        clearPrivate();
        return;
    }
    d_->privateAllowed = true;
}
bool InfoButton::setPrivateInformation(const QString& text) {
    if (!d_->privateAllowed)
        return false;
    if (d_->privateText == text)
        return true;
    d_->privateText = text;
    d_->render();
    return true;
}
void InfoButton::clearPrivate() {
    ++d_->renderVersion;
    d_->privateAllowed = false;
    d_->privateText.clear();
    const QPointer<InfoButton> alive(this);
    const auto dialog = d_->dialog;
    if (d_->privateWidget)
        d_->privateWidget->clear();
    if (!alive)
        return;
    if (d_->privateHeading)
        d_->privateHeading->hide();
    if (dialog)
        dialog->close();
}
bool InfoButton::informationOpen() const {
    return d_->dialog && d_->dialog->isVisible();
}
void InfoButton::openInformation() {
    if (d_->dialog) {
        d_->dialog->raise();
        d_->dialog->activateWindow();
        return;
    }
    const QPointer<InfoButton> self(this);
    emit aboutToOpenInformation();
    if (!self || d_->dialog)
        return;
    auto* dialog = new QDialog(this);
    d_->dialog = dialog;
    dialog->setObjectName("infoDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    auto* layout = new QVBoxLayout(dialog);
    auto* sourceScroll = new QScrollArea(dialog);
    d_->sourceArea = sourceScroll;
    sourceScroll->setObjectName("infoSourceScroll");
    sourceScroll->setAccessibleName(tr("자료의 기준과 출처"));
    sourceScroll->setWidgetResizable(true);
    sourceScroll->setFrameShape(QFrame::NoFrame);
    sourceScroll->setFocusPolicy(Qt::StrongFocus);
    sourceScroll->setMinimumHeight(100);
    auto* sourceContent = new QWidget(sourceScroll);
    auto* sourceLayout = new QVBoxLayout(sourceContent);
    sourceLayout->setContentsMargins(0, 0, 0, 0);
    sourceLayout->setSizeConstraint(QLayout::SetMinAndMaxSize);
    auto* sourceTable = new QWidget(sourceContent);
    {
        auto* heading = new QLabel(sourceContent);
        heading->setWordWrap(true);
        heading->setTextFormat(Qt::PlainText);
        heading->setFont(KeefiFonts::font(FontRole::Title17));
        d_->publicHeading = heading;
        sourceLayout->addWidget(heading);
        sourceTable->setObjectName("infoPublicSourceTable");
        auto* table = new QGridLayout(sourceTable);
        table->setContentsMargins(0, 0, 0, 0);
        table->setColumnStretch(1, 1);
        table->setVerticalSpacing(8);
        const QStringList names{tr("기준"), tr("출처"), tr("지연"), tr("단위"), tr("주의")};
        for (qsizetype i = 0; i < names.size(); ++i) {
            auto* name = new QLabel(names[i], sourceTable);
            name->setFont(KeefiFonts::font(FontRole::CaptionStrong12));
            setThemeStyle(name, "color:${text2};");
            auto* value = new QLabel(sourceTable);
            value->setFont(KeefiFonts::font(FontRole::Body15));
            value->setTextFormat(Qt::PlainText);
            value->setWordWrap(true);
            value->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            table->addWidget(name, int(i), 0, Qt::AlignTop);
            table->addWidget(value, int(i), 1);
            d_->publicSourceValues[size_t(i)] = value;
        }
        sourceLayout->addWidget(sourceTable);
        sourceLayout->addStretch();
    }
    sourceScroll->setWidget(sourceContent);
    layout->addWidget(sourceScroll, 2);
    auto* publicBody = new QPlainTextEdit(dialog);
    d_->publicWidget = publicBody;
    publicBody->setObjectName("infoPublicText");
    publicBody->setReadOnly(true);
    publicBody->setAccessibleName(tr("공개 정의와 원천"));
    layout->addWidget(publicBody, 1);
    auto* privateHeading = new QLabel(tr("내 계좌"), dialog);
    d_->privateHeading = privateHeading;
    privateHeading->setTextFormat(Qt::PlainText);
    layout->addWidget(privateHeading);
    auto* privateBody = new QPlainTextEdit(dialog);
    d_->privateWidget = privateBody;
    privateBody->setObjectName("infoPrivateText");
    privateBody->setReadOnly(true);
    privateBody->setAccessibleName(tr("현재 내 계좌 정보"));
    privateBody->setMaximumHeight(140);
    layout->addWidget(privateBody);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    configureCloseButton(buttons);
    applyCompactButton(buttons->button(QDialogButtonBox::Close));
    publicBody->setFont(KeefiFonts::font(FontRole::Body15));
    privateBody->setFont(KeefiFonts::font(FontRole::Body15));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(dialog, &QDialog::finished, this, [self, dialog] {
        if (!self || self->d_->dialog != dialog)
            return;
        // A closed dialog can await deferred deletion during a subsequent vault lock.
        // Clear its private child synchronously so that the pending widget has no copy.
        ++self->d_->renderVersion;
        const auto privateBody = self->d_->privateWidget;
        self->d_->dialog.clear();
        self->d_->publicWidget.clear();
        self->d_->privateWidget.clear();
        self->d_->privateHeading.clear();
        self->d_->publicHeading.clear();
        self->d_->publicSourceValues = {};
        self->d_->sourceArea.clear();
        if (privateBody)
            privateBody->clear();
        if (!self)
            return;
        if (self->isVisible()) {
            self->window()->activateWindow();
            if (!self)
                return;
            self->setFocus(Qt::OtherFocusReason);
        }
        if (self)
            emit self->informationClosed();
    });
    d_->render();
    if (!self || self->d_->dialog != dialog)
        return;
    d_->fitDialog(sourceTable, buttons);
    dialog->open();
    if (self)
        emit self->informationOpened();
}
void InfoButton::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        event->accept();
        if (!event->isAutoRepeat())
            openInformation();
        return;
    }
    QToolButton::keyPressEvent(event);
}
} // namespace keefi
