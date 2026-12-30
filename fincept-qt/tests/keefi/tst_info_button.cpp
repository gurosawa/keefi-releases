#include "TooltipTestSupport.h"
#include "keefi/DialogSizing.h"
#include "keefi/InfoButton.h"
#include "keefi/PlainToolTip.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTest>
#include <QTextDocument>
#include <QVBoxLayout>

#include <algorithm>
using namespace keefi;
class InfoButtonTest final : public QObject {
    Q_OBJECT
  private slots:
    void plainTooltipConversion_data();
    void plainTooltipConversion();
    void titleTooltipsKeepMarkupLiteral_data();
    void titleTooltipsKeepMarkupLiteral();
    void sourceTooltipsKeepMarkupLiteral_data();
    void sourceTooltipsKeepMarkupLiteral();
    void keyboardCanOpenAndCloseInformation_data();
    void keyboardCanOpenAndCloseInformation();
    void mouseUsesTheSamePlainInformation();
    void privateAccessDefaultsToDeniedAndLockPurgesOpenWidgets();
    void revokingAccessRejectsLatePrivateInformation();
    void revocationWhileUpdatingThePublicBodyCannotRestorePrivateText();
    void longSourceRowsKeepTheCloseButtonAndKeyboardAccess();
    void detailsPreparedForOpeningAreMeasured();
    void accountNotesAreMeasuredAndTheScreenLimitsTheHeight();
    void removingTheButtonWhileItPreparesDetailsIsSafe();
    void deletingTheTriggerClosesTheOwnedDialogSafely();
};
namespace {
const PublicSourceInformation SyntheticSource{"합성 기준", "합성 원천", "지연 없음", "합성 단위", "합성 주의"};
}
void InfoButtonTest::keyboardCanOpenAndCloseInformation_data() {
    QTest::addColumn<int>("key");
    QTest::newRow("space") << int(Qt::Key_Space);
    QTest::newRow("return") << int(Qt::Key_Return);
    QTest::newRow("enter") << int(Qt::Key_Enter);
}
void InfoButtonTest::keyboardCanOpenAndCloseInformation() {
    QFETCH(int, key);
    QWidget host;
    auto* layout = new QVBoxLayout(&host);
    auto* button = new InfoButton(&host);
    layout->addWidget(button);
    button->setInformation("시장 지표", "공개 원천 설명");
    host.show();
    host.activateWindow();
    button->setFocus();
    QVERIFY(button->focusPolicy() & Qt::TabFocus);
    QCOMPARE(button->accessibleName(), QString("시장 지표 정보 보기"));
    QSignalSpy opened(button, &InfoButton::informationOpened);
    QTest::keyClick(button, Qt::Key(key));
    QTRY_VERIFY(button->informationOpen());
    QCOMPARE(opened.count(), 1);
    auto* dialog = button->findChild<QDialog*>("infoDialog");
    QVERIFY(dialog);
    QVERIFY(dialog->isVisible());
    auto* buttons = dialog->findChild<QDialogButtonBox*>();
    QVERIFY(buttons && buttons->button(QDialogButtonBox::Close));
    QCOMPARE(buttons->button(QDialogButtonBox::Close)->text(), QStringLiteral("닫기"));
    QVERIFY(!button->icon().isNull());
    QVERIFY(button->width() >= 28 && button->height() >= 28);
    auto* text = dialog->findChild<QPlainTextEdit*>("infoPublicText");
    QVERIFY(text);
    QVERIFY(text->isReadOnly());
    QCOMPARE(text->toPlainText(), QString("공개 원천 설명"));
    QTest::keyClick(dialog, Qt::Key_Escape);
    QTRY_VERIFY(!button->informationOpen());
    QTRY_VERIFY(button->hasFocus());
}
void InfoButtonTest::mouseUsesTheSamePlainInformation() {
    InfoButton button;
    button.setInformation("<b>합성 제목</b>", "<script>synthetic</script> & https://example.invalid/public");
    button.show();
    QTest::mouseClick(&button, Qt::LeftButton);
    QTRY_VERIFY(button.informationOpen());
    auto* text = button.findChild<QPlainTextEdit*>("infoPublicText");
    QVERIFY(text);
    QCOMPARE(text->toPlainText(), QString("<script>synthetic</script> & https://example.invalid/public"));
    button.setInformation("새 공개 제목", "갱신된 공개 근거");
    QCOMPARE(text->toPlainText(), QString("갱신된 공개 근거"));
}
void InfoButtonTest::privateAccessDefaultsToDeniedAndLockPurgesOpenWidgets() {
    InfoButton button;
    button.setInformation("공개 지표", "PUBLIC_SOURCE_REMAINS");
    QVERIFY(!button.setPrivateInformation("FAKE_PRIVATE_CANARY"));
    button.setPrivateAccess(true);
    QVERIFY(button.setPrivateInformation("FAKE_PRIVATE_CANARY"));
    button.show();
    button.openInformation();
    QTRY_VERIFY(button.informationOpen());
    auto* privateText = button.findChild<QPlainTextEdit*>("infoPrivateText");
    QVERIFY(privateText);
    QVERIFY(privateText->toPlainText().contains("FAKE_PRIVATE_CANARY"));
    button.clearPrivate();
    QVERIFY(!button.informationOpen());
    for (const auto* text : button.findChildren<QPlainTextEdit*>())
        QVERIFY(!text->toPlainText().contains("FAKE_PRIVATE_CANARY"));
    QVERIFY(!button.setPrivateInformation("FAKE_PRIVATE_LATE"));
    QVERIFY(!button.accessibleDescription().contains("FAKE_PRIVATE"));
    QVERIFY(!button.toolTip().contains("FAKE_PRIVATE"));
    button.openInformation();
    QTRY_VERIFY(button.informationOpen());
    bool publicFound = false;
    for (const auto* text : button.findChildren<QPlainTextEdit*>()) {
        QVERIFY(!text->toPlainText().contains("FAKE_PRIVATE"));
        publicFound |= text->toPlainText().contains("PUBLIC_SOURCE_REMAINS");
    }
    QVERIFY(publicFound);
}
void InfoButtonTest::revocationWhileUpdatingThePublicBodyCannotRestorePrivateText() {
    InfoButton button;
    button.setInformation("공개 제목", "공개 화면");
    button.setPrivateAccess(true);
    QVERIFY(button.setPrivateInformation("SYNTHETIC_PRIVATE_ITEM"));
    button.show();
    button.openInformation();
    QTRY_VERIFY(button.informationOpen());
    auto* publicText = button.findChild<QPlainTextEdit*>("infoPublicText");
    QPointer<QPlainTextEdit> privateText = button.findChild<QPlainTextEdit*>("infoPrivateText");
    QVERIFY(publicText && privateText);
    QCOMPARE(privateText->toPlainText(), QStringLiteral("SYNTHETIC_PRIVATE_ITEM"));
    // The owner can lock synchronously while textChanged is delivered.
    connect(publicText, &QPlainTextEdit::textChanged, &button, &InfoButton::clearPrivate, Qt::SingleShotConnection);
    button.setInformation("새 제목", "새 원천 정보");
    QVERIFY(!button.informationOpen());
    QVERIFY(!privateText || (privateText->toPlainText().isEmpty() && !privateText->document()->isUndoAvailable()));
    QVERIFY(!button.setPrivateInformation("SYNTHETIC_LATE_ITEM"));
}

void InfoButtonTest::longSourceRowsKeepTheCloseButtonAndKeyboardAccess() {
    QWidget host;
    auto* layout = new QVBoxLayout(&host);
    auto* info = new InfoButton(&host);
    layout->addWidget(info);
    host.resize(340, 320);
    host.show();
    info->setPublicSourceInformation("확인할 근거", "짧은 도움말",
                                     {"기초 자료", "공개 자료", "없음", "원", "시각 확인"});
    info->openInformation();
    QTRY_VERIFY(info->informationOpen());
    auto* dialog = info->findChild<QDialog*>("infoDialog");
    QVERIFY(dialog);
    const auto longSource = QStringLiteral("가상 원천 응답 지연과 보정 기준을 확인하세요.\n").repeated(38);
    info->setPublicSourceInformation("새 근거", "변경된 짧은 도움말",
                                     {"종료 시각 기준", "합성 원천", longSource, "원", "마지막 주의 사항"},
                                     "갱신 중에도 닫을 수 있어요.");
    auto* close = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Close);
    QVERIFY(close && close->isVisible());
    QCoreApplication::processEvents();
    QVERIFY(dialog->width() <= 340 && dialog->height() <= 480);
    QVERIFY(dialog->rect().contains(QRect(close->mapTo(dialog, QPoint()), close->size())));
    auto* scroll = dialog->findChild<QScrollArea*>("infoSourceScroll");
    QVERIFY(scroll && scroll->isVisible());
    QTRY_VERIFY(scroll->verticalScrollBar()->maximum() > 0);
    scroll->setFocus();
    QTest::keyClick(scroll, Qt::Key_PageDown);
    QTRY_VERIFY(scroll->verticalScrollBar()->value() > 0);
    auto* table = dialog->findChild<QWidget*>("infoPublicSourceTable");
    QVERIFY(table);
    const auto values = table->findChildren<QLabel*>();
    QVERIFY(std::any_of(values.begin(), values.end(), [&](auto* label) { return label->text() == longSource; }));
    info->setInformation("간단한 설명", "최신 설명");
    QVERIFY(!scroll->isVisible());
    QCOMPARE(dialog->findChild<QPlainTextEdit*>("infoPublicText")->toPlainText(), QString("최신 설명"));
    info->setPublicSourceInformation("다시 표시", "한 줄", {"최근 근거", "공개", "없음", "원", "확인"});
    QVERIFY(scroll->isVisible());
    QTRY_COMPARE(scroll->verticalScrollBar()->value(), 0);
    QTest::keyClick(dialog, Qt::Key_Escape);
    QTRY_VERIFY(!info->informationOpen());
}

void InfoButtonTest::detailsPreparedForOpeningAreMeasured() {
    const auto details = QStringLiteral("합성 상세 설명 한 줄입니다.\n").repeated(6).trimmed();
    InfoButton ready;
    ready.setPublicSourceInformation("합성 원자재", "짧은 도움말", SyntheticSource, details);
    ready.show();
    ready.openInformation();
    QTRY_VERIFY(ready.informationOpen());
    const auto expected = ready.findChild<QDialog*>("infoDialog")->size();
    // An owner that gathers its details on demand gets the same room for them.
    InfoButton onDemand;
    onDemand.setPublicSourceInformation("합성 원자재", "짧은 도움말", SyntheticSource);
    QSignalSpy requested(&onDemand, &InfoButton::aboutToOpenInformation);
    connect(&onDemand, &InfoButton::aboutToOpenInformation, &onDemand, [&] {
        onDemand.setPublicSourceInformation("합성 원자재", "짧은 도움말", SyntheticSource, details);
    });
    onDemand.show();
    onDemand.openInformation();
    QTRY_VERIFY(onDemand.informationOpen());
    QCOMPARE(requested.count(), 1);
    auto* dialog = onDemand.findChild<QDialog*>("infoDialog");
    QCOMPARE(dialog->size(), expected);
    auto* notes = dialog->findChild<QPlainTextEdit*>("infoPublicText");
    QVERIFY(notes && notes->isVisible());
    QCOMPARE(notes->toPlainText(), details);
    onDemand.openInformation(); // Only raises the open dialog.
    QCOMPARE(requested.count(), 1);
    QCOMPARE(onDemand.findChildren<QDialog*>("infoDialog").size(), 1);
}
void InfoButtonTest::accountNotesAreMeasuredAndTheScreenLimitsTheHeight() {
    const auto openedHeight = [](const QString& account, const QString& details) {
        InfoButton button;
        button.setPublicSourceInformation("합성 시세", "짧은 도움말", SyntheticSource, details);
        button.setPrivateAccess(true);
        button.setPrivateInformation(account);
        button.show();
        button.openInformation();
        auto* dialog = button.findChild<QDialog*>("infoDialog");
        if (!dialog || !dialog->isVisible())
            return -1;
        const int limit = dialogSizeForScreen(&button, QSize(420, 480)).height();
        auto* close = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Close);
        const QRect closeArea(close->mapTo(dialog, QPoint()), close->size());
        if (dialog->maximumHeight() != limit || dialog->height() > limit || !dialog->rect().contains(closeArea))
            return -2;
        return dialog->height();
    };
    const int publicOnly = openedHeight({}, "합성 공개 설명");
    const int withAccount = openedHeight("FAKE_ACCOUNT_NOTE", "합성 공개 설명");
    QVERIFY2(publicOnly > 0 && withAccount > 0, qPrintable(QString("%1 %2").arg(publicOnly).arg(withAccount)));
    QVERIFY2(withAccount > publicOnly, qPrintable(QString("%1 %2").arg(publicOnly).arg(withAccount)));
    QVERIFY(openedHeight("FAKE_ACCOUNT_NOTE", QStringLiteral("합성 긴 설명\n").repeated(80)) > 0);
}
void InfoButtonTest::removingTheButtonWhileItPreparesDetailsIsSafe() {
    QWidget host;
    QPointer<InfoButton> button = new InfoButton(&host);
    button->setInformation("정보", "공개 본문");
    host.show();
    connect(button, &InfoButton::aboutToOpenInformation, &host, [&] { delete button; });
    button->openInformation();
    QVERIFY(button.isNull());
    QVERIFY(host.findChildren<QDialog*>().isEmpty());
}

void InfoButtonTest::revokingAccessRejectsLatePrivateInformation() {
    InfoButton button;
    button.setPrivateAccess(true);
    QVERIFY(button.setPrivateInformation("FAKE_PRIVATE_LINK"));
    button.setPrivateAccess(false);
    QVERIFY(!button.setPrivateInformation("FAKE_PRIVATE_LATE"));
    button.setInformation("공개 제목", "공개 본문");
    button.show();
    button.openInformation();
    QTRY_VERIFY(button.informationOpen());
    for (const auto* text : button.findChildren<QPlainTextEdit*>())
        QVERIFY(!text->toPlainText().contains("FAKE_PRIVATE"));
}
void InfoButtonTest::deletingTheTriggerClosesTheOwnedDialogSafely() {
    QWidget host;
    auto* button = new InfoButton(&host);
    button->setInformation("정보", "공개 본문");
    host.show();
    button->openInformation();
    QTRY_VERIFY(button->informationOpen());
    QPointer<QDialog> dialog = button->findChild<QDialog*>("infoDialog");
    QVERIFY(dialog);
    delete button;
    QVERIFY(dialog.isNull());
}
void InfoButtonTest::titleTooltipsKeepMarkupLiteral_data() {
    QTest::addColumn<QString>("input");
    QTest::newRow("format") << QStringLiteral("<b>합성 제목</b>");
    QTest::newRow("image") << QStringLiteral("<img src='synthetic:pixel'>합성");
    QTest::newRow("anchor") << QStringLiteral("<a href='synthetic:link'>합성</a>");
}
void InfoButtonTest::titleTooltipsKeepMarkupLiteral() {
    QFETCH(QString, input);
    InfoButton button;
    button.setInformation(input, QStringLiteral("합성 공개 본문"));
    const auto expected = input + QStringLiteral(" 정보 보기");
    QCOMPARE(button.accessibleName(), expected);
    const auto shown = keefi::test::projectTooltip(button.toolTip());
    QCOMPARE(shown.text, expected);
    QVERIFY(!shown.image);
    QVERIFY(!shown.anchor);
    QCOMPARE(shown.resourceRequests, 0);
}
void InfoButtonTest::sourceTooltipsKeepMarkupLiteral_data() {
    titleTooltipsKeepMarkupLiteral_data();
}
void InfoButtonTest::sourceTooltipsKeepMarkupLiteral() {
    QFETCH(QString, input);
    InfoButton button;
    button.setPublicSourceInformation(QStringLiteral("합성 원천"), input, {});
    QCOMPARE(button.accessibleName(), QStringLiteral("합성 원천 정보 보기"));
    const auto shown = keefi::test::projectTooltip(button.toolTip());
    QCOMPARE(shown.text, input);
    QVERIFY(!shown.image);
    QVERIFY(!shown.anchor);
    QCOMPARE(shown.resourceRequests, 0);
}
void InfoButtonTest::plainTooltipConversion_data() {
    QTest::addColumn<QString>("input");
    QTest::newRow("empty") << QString{};
    QTest::newRow("plain") << QStringLiteral("S&P 500 · 100.00 USD");
    QTest::newRow("comparison") << QStringLiteral("A & B < 10");
    QTest::newRow("unicode") << QStringLiteral("합성 한국어 · € 1.25");
    QTest::newRow("unrecognized-tag") << QStringLiteral("<synthetic>literal</synthetic>");
    QTest::newRow("second-line-tag") << QStringLiteral("plain first\n<b>literal</b>");
    QTest::newRow("format") << QStringLiteral("<b>literal & text</b>");
    QTest::newRow("entities") << QStringLiteral("&lt;b&gt;literal&lt;/b&gt;");
    QTest::newRow("spaces") << QStringLiteral("<b>two  spaces</b>  retained");
    QTest::newRow("lines") << QStringLiteral("<b>one</b>\ntwo\n\nfour");
    QTest::newRow("image") << QStringLiteral("<img src='synthetic:pixel'>literal");
    QTest::newRow("anchor") << QStringLiteral("<a href='synthetic:link'>literal</a>");
}
void InfoButtonTest::plainTooltipConversion() {
    QFETCH(QString, input);
    const auto tooltip = plainToolTip(input);
    if (!Qt::mightBeRichText(input))
        QCOMPARE(tooltip, input);
    const auto shown = keefi::test::projectTooltip(tooltip);
    QCOMPARE(shown.text, input);
    QVERIFY(!shown.image);
    QVERIFY(!shown.anchor);
    QCOMPARE(shown.resourceRequests, 0);
}
QTEST_MAIN(InfoButtonTest)
#include "tst_info_button.moc"
