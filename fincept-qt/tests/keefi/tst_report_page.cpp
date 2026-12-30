#include "fixtures/ReportDay.h"
#include "keefi/AssetsLedger.h"
#include "keefi/JournalDialogs.h"
#include "keefi/KeefiTheme.h"
#include "keefi/LocalWindow.h"
#include "keefi/PortfolioController.h"
#include "keefi/ReportPage.h"
#include "keefi/ReportRefresh.h"
#include "keefi/ReportStatsView.h"
#include "keefi/Vault.h"

#include <QBuffer>
#include <QCalendarWidget>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QImage>
#include <QImageIOHandler>
#include <QImageReader>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTableView>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>

using namespace keefi;
using namespace keefi::report;
namespace {
const auto password = QStringLiteral("Synthetic Screen Password! 2026");
template <class T>
T* ui(QObject& parent, const char* name) {
    auto* result = parent.findChild<T*>(name);
    if (!result)
        qFatal("Missing widget %s", name);
    return result;
}
void click(QObject& owner, const char* name) {
    ui<QPushButton>(owner, name)->click();
}
void set(QObject& owner, const char* name, const QString& value) {
    ui<QLineEdit>(owner, name)->setText(value);
}
void flush() {
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
}
// The question before something is deleted for good.
QMessageBox* deletion(QObject& dialog) {
    auto* box = ui<QMessageBox>(dialog, "confirmJournalDeletion");
    if (box->buttonRole(box->defaultButton()) != QMessageBox::RejectRole ||
        box->buttonRole(box->escapeButton()) != QMessageBox::RejectRole)
        qFatal("Return or Escape would delete");
    return box;
}
void answer(QMessageBox* box, QMessageBox::ButtonRole role) {
    for (auto* choice : box->buttons())
        if (box->buttonRole(choice) == role)
            choice->click();
}
void capture(QWidget& widget, const QString& name) {
    const auto dir = qEnvironmentVariable("KEEFI_REPORT_FIXTURES");
    if (!dir.isEmpty()) {
        QTest::qWait(60);
        QVERIFY(widget.grab().save(QDir(dir).filePath(name + ".png")));
    }
}
} // namespace
class ReportPageTest final : public QObject {
    Q_OBJECT
  private slots:
    void reportIsPartOfTheWorkbenchAndUsesTheVaultGate() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        AccountModel accounts(&vault);
        PortfolioController::Factories f;
        f.prices = [] { return static_cast<TradingTransport*>(nullptr); };
        PortfolioController portfolio(vault, nullptr, f);
        LocalWindow window(vault, accounts);
        window.setPortfolioController(&portfolio);
        window.setSecurityStatus(true);
        window.resize(720, 640);
        window.show();
        auto* pages = ui<QTabWidget>(window, "portfolioPages");
        auto* page = ui<ReportPage>(window, "reportPage");
        QCOMPARE(pages->tabText(pages->indexOf(page)), QStringLiteral("리포트"));
        pages->setCurrentWidget(page);
        flush();
        QVERIFY(ui<QPushButton>(window, "reportUnlock")->isVisible());
        QVERIFY(!ui<QPushButton>(window, "newJournalTrade")->isVisible());
        QVERIFY(!vault.exists() && !QFileInfo::exists(page->store().path()));
        QVERIFY(vault.create(password));
        QTRY_VERIFY(page->store().isOpen());
        QVERIFY(!QFileInfo::exists(page->store().path()));
        window.setSecurityStatus(false, "synthetic");
        QVERIFY(!vault.isUnlocked() && !page->store().isOpen());
        QVERIFY(!ui<QPushButton>(window, "reportUnlock")->isEnabled());
    }

    void manualEditRoundTripAndLockPurge() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1120, 780);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        calendar->setSelectedDate(QDate(2026, 12, 26));
        QVERIFY(ui<QLabel>(page, "reportEmpty")->isVisible());
        click(page, "newJournalTrade");
        auto* editor = ui<QDialog>(page, "journalEditor");
        QVERIFY(editor->isVisible());
        click(*editor, "saveJournal");
        QVERIFY(editor->isVisible());
        QVERIFY(!ui<QLabel>(*editor, "journalEditorError")->text().isEmpty());
        set(*editor, "journal_provider", "합성 거래소");
        set(*editor, "journal_market", "현물");
        set(*editor, "journal_symbol", "TEST");
        set(*editor, "journal_quantity", "1");
        set(*editor, "journal_entry", "50000");
        set(*editor, "journal_exit", "10000");
        set(*editor, "journal_opened", "2026-12-26 00:35");
        set(*editor, "journal_closed", "2026-12-26 01:15");
        set(*editor, "journal_pnl", "-40000");
        set(*editor, "journal_cost", "0");
        ui<QComboBox>(*editor, "journalPlan")->setCurrentIndex(2);
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("보존할 합성 기록");
        click(*editor, "journalOptional");
        set(*editor, "journal_strategy", "추세");
        set(*editor, "journal_tags", "테스트, 합성");
        capture(*editor, "report-editor");
        click(*editor, "saveJournal");
        QVERIFY(!editor->isVisible());
        flush();
        auto* trades = ui<QTableView>(page, "journalTrades");
        QCOMPARE(trades->model()->rowCount(), 1);
        QCOMPARE(trades->model()->index(0, 0).data().toString(), "TEST");
        QCOMPARE(trades->model()->index(0, 5).data().toString(), QStringLiteral("-40,000원"));
        QCOMPARE(trades->model()->index(0, 6).data().toString(), QStringLiteral("일부 변경"));
        QCOMPARE(page.store().journal().trades.size(), 1);
        const auto id = page.store().journal().trades.firstKey();
        QCOMPARE(page.store().journal().reviews[id].tags.size(), 2);
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        QCOMPARE(ui<QLineEdit>(*editor, "journal_strategy")->text(), QStringLiteral("추세"));
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("FAKE_EDITED_REVIEW");
        click(*editor, "saveJournal");
        flush();
        click(page, "editDailyReview");
        editor = ui<QDialog>(page, "journalEditor");
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("FAKE_DAY_REVIEW");
        click(*editor, "journalOptional");
        set(*editor, "journal_dayOpening", "10000000");
        set(*editor, "journal_dayClosing", "10350000");
        set(*editor, "journal_dayDeposit", "300000");
        ui<QCheckBox>(*editor, "journalConfirmDay")->setChecked(true);
        click(*editor, "saveJournal");
        flush();
        QCOMPARE(ui<QLabel>(page, "reportProfit")->text(), QStringLiteral("50,000원"));
        QVERIFY(ui<QLabel>(page, "dailyJournalNote")->text().contains("FAKE_DAY_REVIEW"));
        capture(page, "report-wide");
        KeefiTheme::instance()->setMode(ThemeMode::Dark);
        KeefiTheme::instance()->setHighContrast(true);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        capture(page, "report-dark-contrast");
        KeefiTheme::instance()->setHighContrast(false);
        KeefiTheme::instance()->setMode(ThemeMode::Light);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.resize(680, 545);
        flush();
        capture(page, "report-small");
        auto* scroll = ui<QScrollArea>(page, "reportScroll");
        QTRY_COMPARE(scroll->horizontalScrollBar()->maximum(), 0);
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        vault.lock();
        QVERIFY(!editor->isVisible());
        QVERIFY(ui<QPlainTextEdit>(*editor, "journalMemo")->toPlainText().isEmpty());
        QCOMPARE(trades->model()->rowCount(), 0);
        QVERIFY(ui<QPlainTextEdit>(page, "reportTradeDetails")->toPlainText().isEmpty());
        QVERIFY(ui<QLabel>(page, "dailyJournalNote")->text().isEmpty());
        QVERIFY(page.store().journal().reviews.isEmpty());
        flush();
        QVERIFY(vault.unlock(password));
        calendar->setSelectedDate(QDate(2026, 12, 26));
        QTRY_COMPARE(trades->model()->rowCount(), 1);
        QCOMPARE(trades->model()->index(0, 7).data().toString(), "FAKE_EDITED_REVIEW");
        QCOMPARE(page.store().journal().reviews[id].strategy, QStringLiteral("추세"));
        vault.lock();
    }

    void aTradeRecordedLaterNeedsNoInventedTime() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1120, 780);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        const auto edit = [&](const char* button) {
            flush();
            click(page, button);
            return ui<QDialog>(page, "journalEditor");
        };
        auto* editor = edit("newJournalTrade");
        QVERIFY(ui<QLineEdit>(*editor, "journal_opened")->text().contains(':'));
        editor->reject();
        const auto day = calendar->selectedDate().addDays(-3);
        calendar->setSelectedDate(day);
        editor = edit("newJournalTrade");
        QCOMPARE(ui<QLineEdit>(*editor, "journal_opened")->text(), dateKey(day));
        set(*editor, "journal_provider", "합성 거래소");
        set(*editor, "journal_symbol", "TEST");
        set(*editor, "journal_closed", dateKey(day.addDays(-1)));
        set(*editor, "journal_pnl", "5000");
        click(*editor, "saveJournal");
        QVERIFY(editor->isVisible());
        QVERIFY(ui<QLabel>(*editor, "journalEditorError")->text().contains("날짜만"));
        set(*editor, "journal_closed", dateKey(day));
        click(*editor, "saveJournal");
        QVERIFY(!editor->isVisible());
        const auto& trades = page.store().journal().trades;
        QCOMPARE(trades.size(), 1);
        QVERIFY(trades.first().openedDay && trades.first().closedDay);
        QCOMPARE(trades.first().opened, midnight(day));
        const auto cell = [&](int column) {
            flush();
            return ui<QTableView>(page, "journalTrades")->model()->index(0, column).data().toString();
        };
        QCOMPARE(cell(3), QString("날짜만"));
        QCOMPARE(cell(4), QString("날짜만"));
        QVERIFY(ui<QPlainTextEdit>(page, "reportTradeDetails")->toPlainText().contains("시각 미기재"));
        capture(page, "report-date-only");
        const auto band = [&] { return ui<QLabel>(page, "reportHourBand")->text(); };
        QVERIFY2(!band().contains("미기재"), qPrintable(band()));
        ui<QComboBox>(page, "reportBandEnd")->setCurrentIndex(9);
        QVERIFY2(band().contains("시각 미기재 1건 제외"), qPrintable(band()));

        // The hour can be added later and removed again.
        editor = edit("editJournalTrade");
        QCOMPARE(ui<QLineEdit>(*editor, "journal_closed")->text(), dateKey(day));
        set(*editor, "journal_opened", dateKey(day) + " 09:30");
        click(*editor, "saveJournal");
        QVERIFY(!trades.first().openedDay && trades.first().closedDay);
        QCOMPARE(cell(3), QString("09:30:00"));
        QCOMPARE(cell(4), QString("날짜만"));
        QVERIFY2(band().contains("5,000원 (1건)"), qPrintable(band()));
        editor = edit("editJournalTrade");
        set(*editor, "journal_opened", dateKey(day));
        click(*editor, "saveJournal");
        QVERIFY(trades.first().openedDay);
        QCOMPARE(trades.first().opened, midnight(day));
    }

    void changesWhileHiddenAppearOnReturnAndAreClearedEvenWhenNotVisible() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto* table = ui<QTableView>(page, "journalTrades");
        QSignalSpy resets(table->model(), &QAbstractItemModel::modelReset);
        page.hide();
        flush();
        resets.clear();
        auto& store = page.store();
        const auto day = ui<QCalendarWidget>(page, "reportCalendar")->selectedDate();
        Trade trade;
        trade.scope = PersonalScope;
        trade.id = "trade/hidden";
        trade.symbol = "FAKE";
        trade.provider = "합성";
        trade.side = "BUY";
        trade.currency = "KRW";
        trade.opened = midnight(day) + 1000;
        Journal book;
        book.trades.insert(trade.id, trade);
        book.reviews[trade.id].memo = "AFTER_BACKGROUND_COMMIT";
        QVERIFY(store.commit(book, store.generation()));
        QCOMPARE(resets.count(), 0);
        QCOMPARE(table->model()->rowCount(), 0);
        page.show();
        flush();
        QCOMPARE(table->model()->rowCount(), 1);
        QCOMPARE(table->model()->index(0, 7).data().toString(), QString("AFTER_BACKGROUND_COMMIT"));
        page.hide();
        vault.lock();
        QCOMPARE(table->model()->rowCount(), 0);
        QVERIFY(store.projectedTrades().isEmpty());
    }
    void editedCsvSurvivesMidnightLockNoonAndReimport() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Vault vault(dir.filePath("profile/credentials.keefi-vault"));
        QVERIFY(vault.create(password));
        const QDate day(2026, 12, 26);
        const auto fileName = QStringLiteral("previous-book.csv");
        const auto csv = dir.filePath(fileName);
        Sheet original;
        original.name = "지난 일지";
        original.headers = {"거래소", "시장",   "종목", "방향", "진입 시각", "종료 시각", "수량",
                            "진입가", "종료가", "비용", "손익", "메모",      "복기 점수", "원본 ID"};
        original.rows = {{"가상 거래소", "현물", "SYN", "매수", "2026-12-26 00:35", "2026-12-26 01:15", "1", "100000",
                          "60000", "0", "-40000", "처음 기록", "3", "synthetic-row-1"}};
        QString error;
        QVERIFY2(saveWorkbook(csv, original, &error), qPrintable(error));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1100, 720);
        page.show();
        flush();
        auto& store = page.store();
        auto* scopes = ui<QComboBox>(page, "reportScope");
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        auto* table = ui<QTableView>(page, "journalTrades");
        const auto chooseBook = [&] {
            click(page, "journalImportOpen");
            auto* chooser = ui<QFileDialog>(page, "journalFileChooser");
            chooser->setDirectory(dir.path());
            chooser->selectFile(fileName);
            if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
                edit->setText(fileName);
            QVERIFY(QMetaObject::invokeMethod(chooser, "accept"));
            flush();
            QTRY_VERIFY(page.findChild<QDialog*>("journalImport"));
        };
        chooseBook();
        auto* importDialog = ui<QDialog>(page, "journalImport");
        auto* preview = ui<QTableWidget>(*importDialog, "journalPreview");
        QCOMPARE(preview->rowCount(), original.headers.size());
        QCOMPARE(preview->columnCount(), 2 + original.rows.size());
        QCOMPARE(preview->item(original.headers.indexOf("복기 점수"), 2)->text(), QString("3"));
        QTRY_VERIFY(ui<QPushButton>(*importDialog, "confirmJournalImport")->isEnabled());
        QVERIFY(store.journal().trades.isEmpty());
        click(*importDialog, "confirmJournalImport");
        flush();
        QCOMPARE(calendar->selectedDate(), day);
        QCOMPARE(table->model()->rowCount(), 1);
        const auto tradeId = store.journal().trades.firstKey();
        const auto mapping = store.journal().mappings;
        QVERIFY(!mapping.isEmpty());
        click(page, "editJournalTrade");
        auto* editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        auto* columns = ui<QTableWidget>(*editor, "journalColumns");
        QCOMPARE(columns->rowCount(), 1);
        QCOMPARE(columns->item(0, 0)->text(), QStringLiteral("복기 점수"));
        columns->item(0, 1)->setText("5");
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("수정한 매매 기록");
        set(*editor, "journal_tags", "계획, 복기");
        click(*editor, "saveJournal");
        flush();
        const auto edited = store.journal().reviews.value(tradeId);
        QCOMPARE(edited.memo, QStringLiteral("수정한 매매 기록"));
        QCOMPARE(edited.columns.value("복기 점수"), QString("5"));
        QCOMPARE(edited.tags.size(), 2);

        Account combined;
        combined.scope = "fake-report";
        combined.members.insert("fake-ledger", "fake-binding");
        auto clock = midnight(day.addDays(1));
        auto book = store.journal();
        book.sync[combined.scope] = advanceCursor({}, {day.addDays(-1), true}, clock);
        QVERIFY(store.commit(book, store.generation()));
        Refresh::Inputs inputs;
        inputs.clock = [&] { return clock; };
        inputs.accounts = [&] { return QList<Account>{combined}; };
        inputs.evidence = [&](const Account&, QDate requested) {
            return keefi::report::fixtures::evidence(requested,
                                                     clock == midnight(day.addDays(1)) ? "10350000" : "10348000");
        };
        Refresh refresh(vault, store, nullptr, inputs);
        QSignalSpy completed(&refresh, &Refresh::completed);
        refresh.setActive(true);
        refresh.check();
        QTRY_COMPARE(completed.size(), 1);
        QVERIFY(completed.first().at(1).toBool());
        scopes->setCurrentIndex(scopes->findData(combined.scope));
        QCOMPARE(ui<QLabel>(page, "reportProfit")->text(), QStringLiteral("50,000원"));
        QCOMPARE(ui<QLabel>(page, "reportStatus")->text(), QStringLiteral("잠정"));
        click(page, "editDailyReview");
        editor = ui<QDialog>(page, "journalEditor");
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("계좌의 일간 복기");
        click(*editor, "saveJournal");
        flush();
        vault.lock();
        QCOMPARE(table->model()->rowCount(), 0);
        QVERIFY(!store.isOpen() && store.journal().reviews.isEmpty());
        clock += 12 * 3600000LL;
        refresh.check();
        QCOMPARE(completed.size(), 1);
        QVERIFY(vault.unlock(password));
        refresh.check();
        QTRY_COMPARE(completed.size(), 2);
        QVERIFY(completed.last().at(1).toBool());
        scopes->setCurrentIndex(scopes->findData(combined.scope));
        calendar->setSelectedDate(day);
        QCOMPARE(ui<QLabel>(page, "reportProfit")->text(), QStringLiteral("48,000원"));
        QCOMPARE(ui<QLabel>(page, "reportStatus")->text(), QStringLiteral("보정 완료"));
        QCOMPARE(store.journal().reviews.value(reviewKey(day, combined.scope)).memo,
                 QStringLiteral("계좌의 일간 복기"));
        capture(page, "report-day-corrected");
        const auto latest = store.journal();
        refresh.check();
        QVERIFY(!refresh.busy());
        QCOMPARE(completed.size(), 2);
        scopes->setCurrentIndex(scopes->findData(PersonalScope));
        QCOMPARE(table->model()->rowCount(), 1);
        QCOMPARE(table->model()->index(0, 7).data().toString(), edited.memo);
        chooseBook();
        importDialog = ui<QDialog>(page, "journalImport");
        QVERIFY(ui<QLabel>(*importDialog, "journalImportSummary")->text().contains("중복 1건"));
        QVERIFY(!ui<QPushButton>(*importDialog, "confirmJournalImport")->isEnabled());
        importDialog->reject();
        flush();
        QCOMPARE(store.journal().trades.size(), 1);
        QCOMPARE(store.journal().trades[tradeId].columns.value("복기 점수"), QString("3"));
        QCOMPARE(store.journal().reviews[tradeId].columns.value("복기 점수"), QString("5"));
        QVERIFY(store.journal().reviews[tradeId] == edited);
        QCOMPARE(store.journal().mappings, mapping);
        QVERIFY(store.journal() == latest);
        refresh.stop();

        // A manual correction changes the financial row, not the official
        // account close. Replaying the old CSV must now be a conflict.
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        set(*editor, "journal_exit", "61000");
        set(*editor, "journal_pnl", "-39000");
        click(*editor, "saveJournal");
        flush();
        QCOMPARE(store.journal().trades.value(tradeId).pnl, QString("-39000"));
        chooseBook();
        importDialog = ui<QDialog>(page, "journalImport");
        QVERIFY(ui<QLabel>(*importDialog, "journalImportSummary")->text().contains("충돌 1건"));
        QVERIFY(!ui<QPushButton>(*importDialog, "confirmJournalImport")->isEnabled());
        importDialog->reject();
        flush();
        vault.lock();
        QVERIFY(vault.unlock(password));
        QTRY_VERIFY(store.isOpen());
        QCOMPARE(store.journal().trades.size(), 1);
        QCOMPARE(store.journal().trades.value(tradeId).pnl, QString("-39000"));
        QVERIFY(store.journal().reviews.value(tradeId) == edited);
        QCOMPARE(summarize(store.journal().days.value(reviewKey(day, combined.scope))).profit, QString("48000"));
        vault.lock();
    }

    void wholePortfolioListsItsMarketsOnceAndExcludesPersonalTrades() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/fake-portfolio"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1100, 720);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        const QDate day(2026, 12, 26);
        const auto from = midnight(day);
        const auto total = idFor("portfolio", {"synthetic"});
        const auto left = idFor("account", {"first"});
        const auto right = idFor("account", {"second"});
        const auto outside = idFor("account", {"not-a-member"});
        Journal journal;
        journal.sync[total] = QJsonObject{
            {"aggregate", true}, {"tradeScopes", QJsonArray{left, right, right, total, PersonalScope, "invalid"}}};
        const auto add = [&](const QString& scope, const QString& symbol, const QString& pnl, int minute) {
            Trade t;
            t.id = newId();
            t.scope = scope;
            t.symbol = symbol;
            t.alias = "FAKE_ALIAS_" + symbol;
            t.provider = "합성";
            t.market = "현물";
            t.currency = "KRW";
            t.side = "BUY";
            t.opened = from + minute * 60000;
            t.closed = t.opened + 60000;
            t.pnl = pnl;
            journal.trades.insert(t.id, t);
            journal.reviews[t.id].memo = "PRIVATE_MEMO_" + symbol;
            journal.reviews[t.id].strategy = "PRIVATE_STRATEGY_" + symbol;
            Event fee;
            fee.kind = Event::Kind::Funding;
            fee.scope = scope;
            fee.id = "event/" + symbol;
            fee.provider = "합성";
            fee.sourceId = "PRIVATE_REF_" + symbol;
            fee.currency = "KRW";
            fee.amount = "-1";
            fee.time = t.closed;
            fee.recorded = t.closed + 5;
            journal.events.insert(fee.id, fee);
        };
        add(left, "LEFT", "14", 50);
        add(right, "RIGHT", "-4", 120);
        add(outside, "OTHER", "900", 180);
        add(PersonalScope, "PERSONAL", "800", 260);
        for (const auto& scope : {left, right, total}) {
            auto evidence = keefi::report::fixtures::evidence(day, "10348000");
            evidence.scope = scope;
            journal.days[reviewKey(day, scope)] = ledgerDay({day, true}, evidence, from + 36 * 3600000LL);
        }
        QString error;
        auto& store = page.store();
        QVERIFY2(store.commit(journal, store.generation(), &error), qPrintable(error));
        auto* scopes = ui<QComboBox>(page, "reportScope");
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        calendar->setSelectedDate(day);
        scopes->setCurrentIndex(scopes->findData(total));
        QCOMPARE(scopes->currentData().toString(), total);
        QCOMPARE(ui<QLabel>(page, "reportProfit")->text(), QStringLiteral("48,000원"));
        QVERIFY(ui<QLabel>(page, "reportCoverage")->text().contains("2 / 2"));
        auto* trades = ui<QTableView>(page, "journalTrades");
        auto* events = ui<QTableView>(page, "reportEvents");
        QCOMPARE(trades->model()->rowCount(), 2);
        QCOMPARE(events->model()->rowCount(), 2);
        QSet<QString> symbols;
        for (int row = 0; row < 2; ++row) {
            const auto symbol = trades->model()->index(row, 0).data().toString();
            symbols.insert(symbol);
            QVERIFY(trades->model()->index(row, 1).data().toString().contains("FAKE_ALIAS_" + symbol));
            QCOMPARE(trades->model()->index(row, 7).data().toString(), "PRIVATE_MEMO_" + symbol);
        }
        QCOMPARE(symbols, QSet<QString>({"LEFT", "RIGHT"}));
        auto* stats = ui<StatsView>(page, "reportStats");
        QCOMPARE(stats->summary().completed.count, 2);
        QCOMPARE(stats->summary().completed.total, QString("10"));
        QCOMPARE(stats->summary().unassignedFunding.total, QString("-2"));
        QCOMPARE(stats->summary().dailyProfit.value(day), QString("48000"));
        click(page, "journalExportOpen");
        auto* output = ui<QDialog>(page, "journalExport");
        QVERIFY(ui<QLabel>(*output, "journalExportSummary")->text().contains("2행"));
        QVERIFY(!ui<QCheckBox>(*output, "journalExportMemo")->isChecked());
        QVERIFY(!ui<QCheckBox>(*output, "journalExportAlias")->isChecked());
        output->reject();
        flush();
        auto* include = ui<QCheckBox>(page, "reviewIncludeTable");
        include->setChecked(true);
        auto* preview = ui<QTableView>(page, "reviewTablePreview")->model();
        QCOMPARE(preview->index(2, 2).data().toString(), QString("2"));
        QCOMPARE(preview->index(2, 3).data().toString(), QString("10"));
        for (int i = 0; i < preview->rowCount(); ++i)
            for (int j = 0; j < preview->columnCount(); ++j) {
                const auto value = preview->index(i, j).data().toString();
                QVERIFY(!value.contains("PRIVATE_") && !value.contains("FAKE_ALIAS_") && !value.contains("account/"));
            }
        scopes->setCurrentIndex(scopes->findData(left));
        QCOMPARE(trades->model()->rowCount(), 1);
        QCOMPARE(stats->summary().completed.total, QString("14"));
        QCOMPARE(events->model()->rowCount(), 1);
        QCOMPARE(preview->rowCount(), 0);
        QVERIFY(!include->isChecked());
        vault.lock();
        QCOMPARE(trades->model()->rowCount(), 0);
        QCOMPARE(events->model()->rowCount(), 0);
        QVERIFY(ui<QLabel>(page, "reportCoverage")->text().isEmpty());
    }

    void unreadableLedgerDoesNotMarkALocalRefreshSuccessful() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/credentials.keefi-vault"));
        QVERIFY(vault.create(password));
        PortfolioController portfolio(vault);
        auto* ledger = portfolio.historyLedger();
        QVERIFY(ledger);
        QVERIFY(ledger->open(true));
        ledger->lock();
        QFile file(ledger->filePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Append));
        QCOMPARE(file.write("bad", 3), 3);
        file.close();
        Store store(vault);
        QVERIFY(store.load());
        const QDate day(2026, 12, 26);
        Account aggregate;
        aggregate.scope = "fake-summary";
        aggregate.members.insert("synthetic-ledger", "synthetic-binding");
        auto previous = store.journal();
        previous.reviews[reviewKey(day, aggregate.scope)].memo = "BEFORE_FAILED_READ";
        QVERIFY(store.commit(previous, store.generation()));
        const auto revision = store.generation();
        Refresh::Inputs hooks;
        hooks.accounts = [&] { return QList<Account>{aggregate}; };
        hooks.clock = [&] { return midnight(day.addDays(1)) + 13 * 3600000LL; };
        Refresh refresh(vault, store, &portfolio, hooks);
        QSignalSpy done(&refresh, &Refresh::completed);
        refresh.setActive(true);
        QVERIFY(refresh.request(day, aggregate.scope));
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(!done.first().at(1).toBool());
        QVERIFY(refresh.status().contains("원장"));
        QVERIFY(store.journal() == previous);
        QCOMPARE(store.generation(), revision);
        refresh.check();
        QVERIFY(!refresh.busy());
        refresh.stop();
    }
    void virtualTablesKeepTheLastRowAndClearItOnLock() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1000, 800);
        page.show();
        flush();
        const QDate day(2026, 12, 26);
        ui<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(day);
        Journal book;
        for (int i = 0; i < 80; ++i)
            book.columns.append(QString("합성 열 %1").arg(i + 1));
        for (int i = 0; i < 1500; ++i) {
            Trade t;
            t.id = QString("trade/test%1").arg(i);
            t.provider = "합성 거래소";
            t.scope = PersonalScope;
            t.currency = "KRW";
            t.symbol = QString("FAKE%1").arg(i);
            t.side = "BUY";
            t.quantity = "1";
            t.opened = midnight(day) + i;
            t.closed = t.opened + 100000;
            t.pnl = "1";
            t.columns[book.columns.last()] = QString("끝 열 %1").arg(i);
            book.trades[t.id] = t;
        }
        for (int i = 0; i < 200; ++i) {
            Event e;
            e.scope = PersonalScope;
            e.kind = Event::Kind::Funding;
            e.provider = "fake";
            e.id = QString("event/test%1").arg(i);
            e.sourceId = "TEST-" + QString::number(i);
            e.currency = "KRW";
            e.amount = "1";
            e.time = midnight(day) + i;
            e.recorded = e.time + 1212;
            book.events.insert(e.id, e);
        }
        auto& store = page.store();
        QString error;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        auto* trades = ui<QTableView>(page, "journalTrades");
        auto* raw = ui<QTableView>(page, "reportEvents");
        QCOMPARE(trades->model()->rowCount(), 1500);
        QCOMPARE(trades->model()->columnCount(), 88);
        QCOMPARE(trades->model()->index(1499, 87).data().toString(), QString("끝 열 0"));
        trades->setCurrentIndex(trades->model()->index(1499, 87));
        QVERIFY(ui<QPlainTextEdit>(page, "reportTradeDetails")->toPlainText().contains("FAKE0"));
        QCOMPARE(raw->model()->rowCount(), 200);
        QCOMPARE(raw->model()->index(199, 11).data().toString(), QString("TEST-199"));
        QVERIFY(raw->model()->index(199, 9).data() != raw->model()->index(199, 10).data());
        QCOMPARE(store.projectedTrades().size(), 1500);
        vault.lock();
        QCOMPARE(trades->model()->rowCount(), 0);
        QCOMPARE(trades->model()->columnCount(), 0);
        QCOMPARE(raw->model()->rowCount(), 0);
        QCOMPARE(raw->model()->columnCount(), 0);
        QVERIFY(store.projectedTrades().isEmpty());
        QVERIFY(!trades->currentIndex().isValid());
    }
    void relinkRequiresReviewOfTheSpecificTradeAndRejectsAnOutdatedSelection() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        Trade selected;
        selected.scope = PersonalScope;
        selected.id = "trade/target";
        selected.alias = "FAKE_LOCAL_CUSTODY";
        selected.symbol = "TEST";
        selected.provider = "가상 거래소";
        selected.side = "SELL";
        selected.currency = "KRW";
        selected.opened = midnight(QDate(2026, 12, 26)) + 3000;
        const QString source = "trade/previous";
        Journal book;
        book.reviews[source].memo = "FAKE_PREVIOUS_REVIEW";
        book.reviews[source].anchors = {"event/old"};
        book.trades[selected.id] = selected;
        QVERIFY(store.commit(book, store.generation()));
        auto open = [&] {
            confirmRelink(&page, store, {source}, {selected});
            return ui<QDialog>(page, "journalRelink");
        };
        auto* dialog = open();
        auto* confirm = ui<QPushButton>(*dialog, "confirmJournalLink");
        QVERIFY(!confirm->isEnabled());
        auto* old = ui<QPlainTextEdit>(*dialog, "journalOrphanPreview");
        auto* current = ui<QPlainTextEdit>(*dialog, "journalTargetPreview");
        QVERIFY(old->toPlainText().contains("FAKE_PREVIOUS_REVIEW"));
        QVERIFY(current->toPlainText().isEmpty());
        ui<QComboBox>(*dialog, "journalTarget")->setCurrentIndex(1);
        QVERIFY(confirm->isEnabled() && current->toPlainText().contains("FAKE_LOCAL_CUSTODY"));
        auto newer = book;
        newer.columns.append("정오에 추가된 열");
        QVERIFY(store.commit(newer, store.generation()));
        confirm->click();
        QVERIFY(dialog->isVisible());
        QVERIFY(store.journal().reviews.contains(source));
        vault.lock();
        QVERIFY(!dialog->isVisible());
        QVERIFY(old->toPlainText().isEmpty() && current->toPlainText().isEmpty());
        flush();
        QVERIFY(vault.unlock(password));
        QTRY_VERIFY(store.isOpen());
        dialog = open();
        ui<QComboBox>(*dialog, "journalTarget")->setCurrentIndex(1);
        click(*dialog, "confirmJournalLink");
        flush();
        QVERIFY(!store.journal().reviews.contains(source));
        QCOMPARE(store.journal().reviews.value(selected.id).memo, QString("FAKE_PREVIOUS_REVIEW"));
        QVERIFY(store.journal().columns.contains("정오에 추가된 열"));
    }
    void aDailyNoteLeavesRoomForTheStatementOfThatDay() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const auto key = reviewKey(day, PersonalScope);
        editDailyReview(&page, store, day, PersonalScope);
        auto* editor = ui<QDialog>(page, "journalEditor");
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("메모만 남긴 날");
        click(*editor, "saveJournal");
        QVERIFY(!editor->isVisible() && !editor->findChild<QMessageBox*>());
        flush();
        QVERIFY(store.journal().days.isEmpty());
        QCOMPARE(store.journal().reviews.value(key).memo, QStringLiteral("메모만 남긴 날"));

        Sheet file;
        file.headers = {"날짜", "손익", "내 열"};
        file.rows = {{dateKey(day), "12345", "가"}};
        const auto statement = previewImport(file, suggestMapping(file, store.journal()), store.journal());
        QCOMPARE(statement.ready, 1);
        QVERIFY(store.commit(statement.candidate, store.generation()));
        QCOMPARE(store.journal().days.value(key).reportedPnl, QString("12345"));
        QCOMPARE(store.journal().reviews.value(key).memo, QStringLiteral("메모만 남긴 날"));

        // Clearing the only amount removes the daily record, so it asks first.
        auto book = store.journal();
        const auto empty = [&] {
            flush();
            editDailyReview(&page, store, day, PersonalScope);
            editor = ui<QDialog>(page, "journalEditor");
            ui<QLineEdit>(*editor, "journal_dayReported")->clear();
            click(*editor, "saveJournal");
            return deletion(*editor);
        };
        auto* box = empty();
        QVERIFY2(box->text().contains(dateKey(day)) && box->text().contains("일간 기록이 지워져요"),
                 qPrintable(box->text()));
        capture(*box, "report-empty-day");
        answer(box, QMessageBox::RejectRole);
        QVERIFY(editor->isVisible() && store.journal() == book);
        editor->reject();
        // The record changed while the question was open.
        box = empty();
        book.days[key].reportedPnl = "54321";
        QVERIFY(store.commit(book, store.generation()));
        answer(box, QMessageBox::DestructiveRole);
        QVERIFY(editor->isVisible() && store.journal() == book);
        QVERIFY(!ui<QLabel>(*editor, "journalEditorError")->text().isEmpty());
        editor->reject();
        // The personal column that came with the amount stays with the note.
        answer(empty(), QMessageBox::DestructiveRole);
        QVERIFY(!editor->isVisible());
        flush();
        QVERIFY(store.journal().days.isEmpty());
        QCOMPARE(store.journal().reviews.value(key).memo, QStringLiteral("메모만 남긴 날"));
        QCOMPARE(store.journal().reviews.value(key).columns.value("내 열"), QStringLiteral("가"));
        vault.lock();
    }
    void aNoteIsNotSavedToATradeThatWasRegroupedMeanwhile() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const auto fill = [day](const QString& number, int minute) {
            Event e;
            e.sourceId = number;
            e.scope = "fake-report";
            e.provider = "binance";
            e.market = "usdm_futures";
            e.symbol = "TESTUSDT";
            e.side = "BUY";
            e.quantity = "1";
            e.price = "100";
            e.amount = e.cost = "0";
            e.currency = e.costCurrency = "USDT";
            e.time = midnight(day) + minute * 60000LL;
            e.id = idFor("event", {e.scope, e.provider, e.market, e.symbol, e.sourceId});
            return e;
        };
        const auto later = fill("2", 60), earlier = fill("1", 30);
        auto book = store.journal();
        book.events.insert(later.id, later);
        QVERIFY(store.commit(book, store.generation()));
        QCOMPARE(store.projectedTrades().size(), 1);
        int saved = 0;
        const auto open = [&] {
            editTrade(&page, store, store.projectedTrades().first(), day, false, [&](QString, QDate) { ++saved; });
            return ui<QDialog>(page, "journalEditor");
        };
        auto* editor = open();
        auto* memo = ui<QPlainTextEdit>(*editor, "journalMemo");
        memo->setPlainText("쓰는 중인 메모");
        // The noon refresh finds an earlier execution, so the position now begins there.
        book = store.journal();
        book.events.insert(earlier.id, earlier);
        QVERIFY(store.commit(book, store.generation()));
        click(*editor, "saveJournal");
        QVERIFY(editor->isVisible());
        QVERIFY(!ui<QLabel>(*editor, "journalEditorError")->text().isEmpty());
        QCOMPARE(memo->toPlainText(), QStringLiteral("쓰는 중인 메모"));
        QVERIFY(store.journal().reviews.isEmpty());
        QCOMPARE(saved, 0);
        editor->close();
        flush();
        editor = open();
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("다시 연 메모");
        click(*editor, "saveJournal");
        flush();
        QCOMPARE(saved, 1);
        const auto& trades = store.projectedTrades();
        QCOMPARE(trades.size(), 1);
        QCOMPARE(linkedReview(store.journal(), trades.first()).memo, QStringLiteral("다시 연 메모"));
        QVERIFY(unlinkedReviews(store.journal(), trades).isEmpty());
        vault.lock();
    }
    void onlyOwnRecordsCanBeDeletedAndOnlyAfterConfirmation() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1120, 780);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const auto account = idFor("account", {"synthetic"});
        const auto ownDay = reviewKey(day, PersonalScope), accountDay = reviewKey(day, account);
        Journal book;
        for (const auto& scope : {PersonalScope, account})
            for (const auto& side : {QStringLiteral("BUY"), QStringLiteral("SELL")}) {
                Event e;
                e.sourceId = "fill-" + side;
                e.scope = scope;
                e.provider = "가상 거래소";
                e.market = "선물";
                e.symbol = scope == PersonalScope ? "IMPORTED" : "EXCHANGE";
                e.side = side;
                e.quantity = "1";
                e.price = side == "BUY" ? "100" : "110";
                e.amount = side == "BUY" ? "0" : "10";
                e.cost = "0";
                e.currency = e.costCurrency = "KRW";
                e.time = midnight(day) + (side == "BUY" ? 1800000 : 3600000);
                e.id = idFor("event", {scope, e.sourceId});
                book.events.insert(e.id, e);
            }
        for (const auto& symbol : {QStringLiteral("FIRST"), QStringLiteral("SECOND")}) {
            Trade own;
            own.id = "trade/" + symbol;
            own.scope = PersonalScope;
            own.provider = "가상 거래소";
            own.symbol = symbol;
            own.side = "BUY";
            own.currency = "KRW";
            own.opened = midnight(day) + 7200000;
            book.trades.insert(own.id, own);
            book.reviews[own.id].memo = "매매 복기";
        }
        Day amounts;
        amounts.date = day;
        amounts.scope = PersonalScope;
        amounts.currency = "KRW";
        amounts.reportedPnl = "7";
        book.days.insert(ownDay, amounts);
        amounts.scope = account;
        amounts.reportedPnl = "9";
        book.statements.insert(accountDay, amounts);
        book.reviews[ownDay].memo = book.reviews[accountDay].memo = "하루 복기";
        QString error;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        const auto trade = [&store](const QString& symbol) {
            for (const auto& t : store.projectedTrades())
                if (t.symbol == symbol)
                    return t;
            return Trade{};
        };
        book.reviews[trade("IMPORTED").id].memo = "체결 복기";
        book.reviews[trade("IMPORTED").id].anchors = trade("IMPORTED").fills;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        const auto editor = [&](const QString& symbol) {
            flush();
            editTrade(&page, store, trade(symbol), day, symbol.isEmpty(), [](const QString&, QDate) {});
            return ui<QDialog>(page, "journalEditor");
        };
        const auto daily = [&](const QString& scope) {
            flush();
            editDailyReview(&page, store, day, scope);
            return ui<QDialog>(page, "journalEditor");
        };
        const auto question = [](QDialog* dialog) {
            click(*dialog, "deleteJournal");
            return deletion(*dialog);
        };
        // A record that does not exist yet and one that an exchange reported.
        for (const auto& symbol : {QString{}, QStringLiteral("EXCHANGE")}) {
            auto* dialog = editor(symbol);
            QVERIFY(!dialog->findChild<QPushButton*>("deleteJournal"));
            dialog->reject();
        }

        auto* dialog = editor("FIRST");
        auto* box = question(dialog);
        QVERIFY(box->isVisible() && box->text().contains("FIRST"));
        capture(*dialog, "report-delete-editor");
        capture(*box, "report-delete-question");
        answer(box, QMessageBox::RejectRole);
        flush();
        QVERIFY(dialog->isVisible() && store.journal() == book);
        answer(question(dialog), QMessageBox::DestructiveRole);
        QVERIFY(!dialog->isVisible());
        book.trades.remove("trade/FIRST");
        book.reviews.remove("trade/FIRST");
        QVERIFY(store.journal() == book);

        // Other executions joined the trade while the question was open.
        const auto imported = trade("IMPORTED");
        QCOMPARE(imported.fills.size(), 2);
        dialog = editor("IMPORTED");
        box = question(dialog);
        QVERIFY(!box->text().contains("이어진"));
        auto regrouped = book;
        const auto join = [&](const QString& symbol, const QString& side, const QString& quantity, const QString& price,
                              const QString& amount, int minutes) {
            auto e = book.events.value(imported.fills.first());
            e.symbol = symbol;
            e.side = side;
            e.quantity = quantity;
            e.price = price;
            e.amount = amount;
            e.time = midnight(day) + minutes * 60000;
            e.sourceId = QString::number(minutes) + symbol;
            e.id = idFor("event", {PersonalScope, e.sourceId});
            regrouped.events.insert(e.id, e);
        };
        join("IMPORTED", "BUY", "1", "95", "0", 10);
        QVERIFY(store.commit(regrouped, store.generation()));
        answer(box, QMessageBox::DestructiveRole);
        QVERIFY(dialog->isVisible() && store.journal() == regrouped);
        QVERIFY(!ui<QLabel>(*dialog, "journalEditorError")->text().isEmpty());
        dialog->reject();
        // The execution that turned a position belongs to two trades.
        regrouped = book;
        join("TURNED", "BUY", "1", "100", "0", 10);
        join("TURNED", "SELL", "2", "110", "10", 20);
        join("TURNED", "BUY", "1", "90", "20", 30);
        QVERIFY(store.commit(regrouped, store.generation()));
        dialog = editor("TURNED");
        box = question(dialog);
        QVERIFY2(box->text().contains("이어진 매매 1건"), qPrintable(box->text()));
        capture(*box, "report-delete-joined");
        answer(box, QMessageBox::RejectRole);
        dialog->reject();
        QVERIFY(store.commit(book, store.generation()));

        dialog = editor("IMPORTED");
        answer(question(dialog), QMessageBox::DestructiveRole);
        QVERIFY(!dialog->isVisible());
        for (const auto& id : imported.fills)
            book.events.remove(id);
        book.reviews.remove(imported.id);
        QVERIFY(store.journal() == book);
        QCOMPARE(trade("EXCHANGE").fills.size(), 2);

        // The amounts of a day go, what was written about that day stays.
        for (const auto& scope : {PersonalScope, account}) {
            dialog = daily(scope);
            answer(question(dialog), QMessageBox::DestructiveRole);
            QVERIFY(!dialog->isVisible());
            book.days.remove(reviewKey(day, scope));
            book.statements.remove(reviewKey(day, scope));
            QVERIFY(store.journal() == book);
            QCOMPARE(store.journal().reviews.value(reviewKey(day, scope)).memo, QStringLiteral("하루 복기"));
            dialog = daily(scope);
            QVERIFY(!dialog->findChild<QPushButton*>("deleteJournal"));
            dialog->reject();
        }

        // The record changed while the question was open.
        dialog = editor("SECOND");
        box = question(dialog);
        book.trades["trade/SECOND"].quantity = "3";
        QVERIFY(store.commit(book, store.generation()));
        answer(box, QMessageBox::DestructiveRole);
        QVERIFY(dialog->isVisible() && store.journal() == book);
        QVERIFY(!ui<QLabel>(*dialog, "journalEditorError")->text().isEmpty());
        dialog->reject();
        dialog = editor("SECOND");
        box = question(dialog);
        vault.lock();
        QVERIFY(!dialog->isVisible() && !box->isVisible());
        QVERIFY(vault.unlock(password));
        QTRY_VERIFY(store.isOpen());
        QVERIFY(store.journal() == book);
    }
    void aNoteWithoutItsTradeStaysUntilItIsDeletedItself() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1120, 780);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const auto record = [&store](const QList<QStringList>& rows) {
            Sheet file;
            file.headers = {"거래소", "종목",   "방향",     "체결 시각", "체결가",
                            "수량",   "수수료", "실현손익", "통화",      "체결 ID"};
            file.rows = rows;
            const auto result = previewImport(file, suggestMapping(file, store.journal()), store.journal());
            return result.ready == rows.size() && store.commit(result.candidate, store.generation());
        };
        // One bought and two sold: the sale closed a long position and opened a short one.
        QVERIFY(record({{"가상", "FAKE", "매수", "2026-12-26 10:00:00", "100", "1", "0", "0", "USDT", "1"},
                        {"가상", "FAKE", "매도", "2026-12-26 11:00:00", "110", "2", "0", "10", "USDT", "2"}}));
        const auto open = [&](const Trade& trade) {
            flush();
            editTrade(&page, store, trade, day, false, [](const QString&, QDate) {});
            return ui<QDialog>(page, "journalEditor");
        };
        QCOMPARE(store.projectedTrades().size(), 2);
        const auto turned = store.projectedTrades().first();
        QCOMPARE(turned.side, QString("SELL"));
        auto* dialog = open(turned);
        ui<QPlainTextEdit>(*dialog, "journalMemo")->setPlainText("반전 뒤 숏에 쓴 메모");
        click(*dialog, "saveJournal");
        auto* relink = ui<QPushButton>(page, "reportRelink");
        QVERIFY(!relink->isVisible());
        // An earlier purchase shows that there never was a short position.
        QVERIFY(record({{"가상", "FAKE", "매수", "2026-12-26 09:00:00", "110", "1", "0", "0", "USDT", "0"}}));
        QCOMPARE(store.projectedTrades().size(), 1);
        const auto whole = store.projectedTrades().first();
        QCOMPARE(whole.side, QString("BUY"));
        QCOMPARE(unlinkedReviews(store.journal(), {whole}), QStringList{turned.id});
        dialog = open(whole);
        click(*dialog, "deleteJournal");
        auto* box = deletion(*dialog);
        QVERIFY2(box->text().contains("복기 1건은 ‘복기 다시 연결’에 남습니다"), qPrintable(box->text()));
        capture(*box, "report-delete-waiting-note");
        auto book = store.journal();
        answer(box, QMessageBox::DestructiveRole);
        book.events.clear();
        QVERIFY(store.journal() == book);
        QCOMPARE(book.reviews.value(turned.id).memo, QString("반전 뒤 숏에 쓴 메모"));

        // It can still be read, and it goes only when somebody deletes it there.
        const auto ask = [&] {
            flush();
            relink->click();
            dialog = ui<QDialog>(page, "journalRelink");
            click(*dialog, "deleteJournalNote");
            return deletion(*dialog);
        };
        QVERIFY(relink->isVisible() && relink->text().contains("1건"));
        box = ask();
        QVERIFY2(box->text().contains("반전 뒤 숏에 쓴 메모"), qPrintable(box->text()));
        capture(*dialog, "report-relink");
        capture(*box, "report-delete-note");
        answer(box, QMessageBox::RejectRole);
        QVERIFY(dialog->isVisible() && store.journal() == book);
        dialog->reject();
        box = ask();
        book.columns.append("정오에 추가된 열");
        QVERIFY(store.commit(book, store.generation()));
        answer(box, QMessageBox::DestructiveRole);
        QVERIFY(dialog->isVisible() && store.journal() == book);
        QVERIFY(!ui<QLabel>(*dialog, "journalRelinkError")->text().isEmpty());
        dialog->reject();
        box = ask();
        vault.lock();
        QVERIFY(!dialog->isVisible() && !box->isVisible());
        QVERIFY(vault.unlock(password));
        QTRY_VERIFY(store.isOpen());
        QVERIFY(store.journal() == book);
        answer(ask(), QMessageBox::DestructiveRole);
        QVERIFY(!dialog->isVisible());
        book.reviews.clear();
        QVERIFY(store.journal() == book);
        QVERIFY(!relink->isVisible());
        vault.lock();
    }
    void aRenamedAccountKeepsItsReportAndOffersEveryCurrency() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        AccountRecord registration;
        registration.provider = "okx";
        registration.alias = "이전 이름";
        registration.region = "global";
        registration.environment = "live";
        registration.market = "okx_futures";
        registration.currency = "USDT";
        registration.readOnly = true;
        QString error;
        QVERIFY2(vault.addAccount(registration,
                                  {{"api_key", "FakeRenameKey123"},
                                   {"secret", "FakeRenameSecret123"},
                                   {"passphrase", "FakeRenamePhrase123"}},
                                  StorageMode::EncryptedVault, &error),
                 qPrintable(error));
        const auto connection = vault.accounts().first().id;
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const auto account = idFor("account", {"synthetic"});
        Journal book;
        book.sync[account] = QJsonObject{{"connection", connection}};
        Trade trade;
        trade.id = "trade/synthetic";
        trade.scope = account;
        trade.provider = "okx";
        trade.symbol = "FAKE-USDT-SWAP";
        trade.side = "BUY";
        trade.currency = "USDT";
        trade.opened = midnight(day) + 3600000;
        book.trades.insert(trade.id, trade);
        Day statement;
        statement.date = day;
        statement.scope = account;
        statement.currency = "KRW";
        statement.reportedPnl = "12000";
        book.statements.insert(reviewKey(day, account), statement);
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        auto* scopes = ui<QComboBox>(page, "reportScope");
        ui<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(day);
        scopes->setCurrentIndex(scopes->findData(account));
        QCOMPARE(scopes->currentText(), QStringLiteral("이전 이름 · 선물"));
        QVERIFY2(vault.renameAccount(connection, "새 이름", &error), qPrintable(error));
        QCOMPARE(scopes->currentText(), QStringLiteral("새 이름 · 선물"));
        QCOMPARE(scopes->currentData().toString(), account);
        auto* trades = ui<QTableView>(page, "journalTrades")->model();
        QCOMPARE(trades->rowCount(), 1);
        // The account trades in USDT, but its statement is in won.
        for (const auto* name : {"reviewCurrency", "reportCurrency"}) {
            const auto* currency = ui<QComboBox>(page, name);
            QCOMPARE(currency->count(), 2);
            QVERIFY(currency->findText("USDT") >= 0 && currency->findText("KRW") >= 0);
        }
        vault.lock();
    }
    void aCloseReadAroundMidnightShowsItsReadTimes() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const QString scope = "fake-report";
        const auto observed = [&](const QString& value, QDate at, bool around) {
            Observation o{value, scope, "KRW", midnight(at), true};
            if (around) {
                o.before = o.time - 8000;
                o.after = o.time + 2000;
            }
            return o;
        };
        Journal book;
        book.sync[scope] = QJsonObject{{"provider", "binance"}, {"market", "usdm_futures"}};
        for (int i = 0; i < 2; ++i) {
            Day d;
            d.date = day.addDays(i);
            d.scope = d.flowScope = scope;
            d.currency = d.flowCurrency = "KRW";
            d.flowStart = midnight(d.date);
            d.flowEnd = midnight(d.date.addDays(1));
            d.netDeposit = "0";
            d.flowsComplete = true;
            d.opening = observed("100", d.date, i == 1);
            d.closing = observed("100", d.date.addDays(1), i == 0);
            book.days[reviewKey(d.date, scope)] = d;
        }
        QString error;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        auto* scopes = ui<QComboBox>(page, "reportScope");
        scopes->setCurrentIndex(scopes->findData(scope));
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        auto* previous = ui<QLabel>(page, "reportPrevious");
        calendar->setSelectedDate(day);
        QVERIFY2(previous->text().endsWith(QStringLiteral("0시 앞뒤 잔고 확인 · 기말 23:59:52–00:00:02")),
                 qPrintable(previous->text()));
        QVERIFY(!previous->toolTip().isEmpty());
        calendar->setSelectedDate(day.addDays(1));
        QVERIFY2(previous->text().endsWith(QStringLiteral("0시 앞뒤 잔고 확인 · 기초 23:59:52–00:00:02")),
                 qPrintable(previous->text()));
        calendar->setSelectedDate(day.addDays(2)); // Nothing was read for this date.
        QVERIFY(!previous->text().contains(QStringLiteral("0시 앞뒤")));
        QVERIFY(previous->toolTip().isEmpty());
        vault.lock();
        QVERIFY(!previous->text().contains(QStringLiteral("23:59")));
    }
    void extraSymbolsAreLocalPerScopeAndClearedOnLock() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        editReadSymbols(&page, store, "fake-scope");
        auto* dialog = ui<QDialog>(page, "reportSymbolsDialog");
        set(*dialog, "reportExtraSymbols", "BTCUSDT/INVALID");
        click(*dialog, "saveReportSymbols");
        QVERIFY(dialog->isVisible() && store.journal().sync.isEmpty());
        set(*dialog, "reportExtraSymbols", "ETHUSDC BTCUSDT, BTCUSDT");
        click(*dialog, "saveReportSymbols");
        flush();
        QCOMPARE(store.journal().sync.value("fake-scope").toObject()["extraSymbols"].toString(),
                 QString("BTCUSDT, ETHUSDC"));
        editReadSymbols(&page, store, "second-scope");
        dialog = ui<QDialog>(page, "reportSymbolsDialog");
        QVERIFY(ui<QLineEdit>(*dialog, "reportExtraSymbols")->text().isEmpty());
        set(*dialog, "reportExtraSymbols", "ETHUSDT");
        vault.lock();
        QVERIFY(!dialog->isVisible());
        QVERIFY(ui<QLineEdit>(*dialog, "reportExtraSymbols")->text().isEmpty());
        QVERIFY(store.journal().sync.isEmpty());
        flush();
    }
    void monthlyWeeklyAndHourBandStaySeparate() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.resize(1180, 840);
        page.show();
        flush();
        const QDate day(2026, 12, 26);
        ui<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(day);
        auto journal = page.store().journal();
        const auto from = midnight(day);
        auto add = [&](int opened, int closed, QString net) {
            Trade t;
            t.id = newId();
            t.provider = "테스트";
            t.market = "현물";
            t.symbol = "ABC";
            t.currency = "KRW";
            t.scope = PersonalScope;
            t.side = "BUY";
            t.opened = from + opened * 60000;
            t.closed = from + closed * 60000;
            t.pnl = net;
            journal.trades[t.id] = t;
            journal.reviews[t.id].strategy = "시험 전략";
        };
        add(35, 75, "-40000");
        add(95, 160, "10000");
        add(170, 190, "72000");
        for (int i = 0; i < 15; ++i) {
            Day d;
            d.scope = PersonalScope;
            d.currency = "KRW";
            d.date = day.addDays(-i);
            d.flowStart = midnight(d.date);
            d.flowEnd = midnight(d.date.addDays(1));
            d.flowScope = PersonalScope;
            d.flowCurrency = "KRW";
            d.flowsComplete = true;
            d.netDeposit = "0";
            d.opening = {"10000000", d.scope, d.currency, d.flowStart, true};
            d.closing = {QString::number(10250000 - i * 10000 + (i % 4) * 34000), d.scope, d.currency, d.flowEnd, true};
            journal.days[reviewKey(d.date, d.scope)] = d;
        }
        QVERIFY(page.store().commit(journal, page.store().generation()));
        auto* tabs = ui<QTabWidget>(page, "reportTabs");
        tabs->setCurrentIndex(1);
        flush();
        QCOMPARE(ui<QComboBox>(page, "reportPeriod")->currentText(), QStringLiteral("월간"));
        QVERIFY(ui<QLabel>(page, "reportBasis")->text().contains("42,000"));
        QVERIFY(ui<QLabel>(page, "reportWinRate")->text().contains("66.7%"));
        QVERIFY(ui<QLabel>(page, "reportExclusions")->text().contains("15일"));
        auto* calendar = ui<QTableWidget>(page, "reportPnlCalendar");
        QCOMPARE(calendar->rowCount(), 5);
        ui<QComboBox>(page, "reportBandStart")->setCurrentIndex(1);
        ui<QComboBox>(page, "reportBandEnd")->setCurrentIndex(2);
        const auto hourText = ui<QLabel>(page, "reportHourBand")->text();
        QVERIFY(hourText.contains("82,000원") && hourText.contains("-30,000원"));
        capture(page, "report-month");
        ui<QComboBox>(page, "reportPeriod")->setCurrentIndex(0);
        QCOMPARE(calendar->rowCount(), 1);
        ui<QComboBox>(page, "reportCalendarBasis")->setCurrentIndex(1);
        QCOMPARE(calendar->item(0, day.dayOfWeek() - 1)->text().section('\n', 1), QString("+42,000"));
        auto* group = ui<QComboBox>(page, "reportBreakdown");
        for (int i = 0; i < group->count(); ++i) {
            group->setCurrentIndex(i);
            QVERIFY(ui<QTableView>(page, "reportGroupTable")->model()->rowCount() > 0);
        }
        capture(page, "report-week");
        emit calendar->itemActivated(calendar->item(0, 1));
        QCOMPARE(tabs->currentIndex(), 0);
        QCOMPARE(ui<QCalendarWidget>(page, "reportCalendar")->selectedDate().dayOfWeek(), 2);
        vault.lock();
        QVERIFY(ui<QWidget>(page, "reportCurve")->accessibleDescription().isEmpty());
        QCOMPARE(ui<QTableView>(page, "reportGroupTable")->model()->rowCount(), 0);
        QVERIFY(ui<QLabel>(page, "reportHourBand")->text().isEmpty());
    }
    void widePdfKeepsTheLastColumnAndNeverIncludesAnUnselectedAlias() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1160, 820);
        page.show();
        flush();
        Journal source;
        const QDate day(2026, 12, 26);
        Trade t;
        t.scope = PersonalScope;
        t.id = "trade/print";
        t.provider = "합성";
        t.symbol = "TESTPRINT";
        t.side = "BUY";
        t.market = "현물";
        t.currency = "KRW";
        t.alias = "SYNTHETICEXCLUDED";
        t.opened = midnight(day) + 2500;
        t.closed = t.opened + 100000;
        t.pnl = "48000";
        for (int i = 0; i < 20; ++i) {
            const auto title = tr("사용자 열 %1").arg(i + 1);
            source.columns.append(title);
            t.columns[title] = i == 19 ? QString("LASTSPRINTFIELD") : QString::number(i);
        }
        source.trades.insert(t.id, t);
        source.reviews[t.id].memo = "SYNTHETICPRINTNOTE";
        source.reviews[t.id].draft = "NEVERINSHAREDDOCUMENT";
        auto& store = page.store();
        QVERIFY(store.commit(source, store.generation()));
        ui<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(day);
        const auto html = shareHtml(exportTrades({t}, store.journal(), false, true), "Test", true);
        QVERIFY(html.contains("LASTSPRINTFIELD") && html.contains("SYNTHETICPRINTNOTE"));
        QVERIFY(!html.contains("SYNTHETICEXCLUDED") && !html.contains("NEVERINSHAREDDOCUMENT"));
        click(page, "journalExportOpen");
        auto* dialog = ui<QDialog>(page, "journalExport");
        ui<QComboBox>(*dialog, "journalFileFormat")->setCurrentText("PDF");
        ui<QCheckBox>(*dialog, "journalExportMemo")->setChecked(true);
        click(*dialog, "confirmJournalExport");
        auto* chooser = ui<QFileDialog>(*dialog, "journalFileChooser");
        chooser->setDirectory(dir.path());
        chooser->selectFile("synthetic-wide.pdf");
        if (auto* editor = chooser->findChild<QLineEdit*>("fileNameEdit"))
            editor->setText("synthetic-wide.pdf");
        QMetaObject::invokeMethod(chooser, "accept");
        flush();
        QFile file(dir.filePath("synthetic-wide.pdf"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto bytes = file.readAll();
        QVERIFY(bytes.startsWith("%PDF-"));
        if (auto target = qEnvironmentVariable("KEEFI_REPORT_FIXTURES"); !target.isEmpty()) {
            QFile copy(QDir(target).filePath("synthetic-wide.pdf"));
            QVERIFY(copy.open(QIODevice::WriteOnly));
            QCOMPARE(copy.write(bytes), bytes.size());
        }
    }
    void importOpensItsActualDestinationWhenAnAccountStatementSharesTheDate() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1120, 740);
        page.show();
        flush();
        const QDate day(2026, 12, 26);
        const auto account = QStringLiteral("synthetic-account");
        auto& store = page.store();
        Sheet file;
        file.name = "합계";
        file.headers = {"날짜", "손익"};
        file.rows = {{dateKey(day), "11111"}};
        auto mapping = suggestMapping(file, {});
        mapping.scope = account;
        auto ledger = previewImport(file, mapping, {});
        QCOMPARE(ledger.ready, 1);
        ledger.candidate.sync[account] = QJsonObject{{"provider", "okx"}, {"market", "spot"}};
        QVERIFY(store.commit(ledger.candidate, store.generation()));
        auto* scope = ui<QComboBox>(page, "reportScope");
        scope->setCurrentIndex(scope->findData(account));
        QCOMPARE(scope->currentData().toString(), account);
        auto* tabs = ui<QTabWidget>(page, "reportTabs");
        tabs->setCurrentIndex(1);
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        calendar->setSelectedDate(day.addDays(1));
        file.rows = {{dateKey(day), "22222"}};
        QString error;
        const auto path = dir.filePath("personal.csv");
        QVERIFY2(saveWorkbook(path, file, &error), qPrintable(error));
        click(page, "journalImportOpen");
        auto* chooser = ui<QFileDialog>(page, "journalFileChooser");
        chooser->setDirectory(dir.path());
        chooser->selectFile("personal.csv");
        if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
            edit->setText("personal.csv");
        QMetaObject::invokeMethod(chooser, "accept");
        flush();
        auto* dialog = ui<QDialog>(page, "journalImport");
        auto* supplement = ui<QCheckBox>(*dialog, "journalScopeConfirmation");
        QVERIFY(supplement->isVisible() && !supplement->isChecked());
        click(*dialog, "confirmJournalImport");
        flush();
        QCOMPARE(store.journal().statements.value(reviewKey(day, account)).reportedPnl, QString("11111"));
        QCOMPARE(store.journal().days.value(reviewKey(day, PersonalScope)).reportedPnl, QString("22222"));
        QCOMPARE(calendar->selectedDate(), day);
        QCOMPARE(scope->currentData().toString(), PersonalScope);
        QCOMPARE(tabs->currentIndex(), 0);
        QVERIFY(ui<QLabel>(page, "reportImportedTotal")->text().contains("22,222"));

        const auto prior = day.addDays(-1);
        file.rows = {{dateKey(prior), "33333"}};
        QVERIFY(saveWorkbook(dir.filePath("statement.csv"), file, &error));
        scope->setCurrentIndex(scope->findData(account));
        click(page, "journalImportOpen");
        chooser = ui<QFileDialog>(page, "journalFileChooser");
        chooser->setDirectory(dir.path());
        chooser->selectFile("statement.csv");
        if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
            edit->setText("statement.csv");
        QMetaObject::invokeMethod(chooser, "accept");
        flush();
        dialog = ui<QDialog>(page, "journalImport");
        ui<QCheckBox>(*dialog, "journalScopeConfirmation")->setChecked(true);
        auto* confirm = ui<QPushButton>(*dialog, "confirmJournalImport");
        QVERIFY(!confirm->isEnabled());
        QTRY_VERIFY(confirm->isEnabled());
        confirm->click();
        flush();
        QCOMPARE(calendar->selectedDate(), prior);
        QCOMPARE(scope->currentData().toString(), account);
        QCOMPARE(store.journal().statements.value(reviewKey(prior, account)).reportedPnl, QString("33333"));
        QVERIFY(!store.journal().days.contains(reviewKey(prior, PersonalScope)));
        QVERIFY(ui<QLabel>(page, "reportImportedTotal")->text().contains("33,333"));
        vault.lock();
    }
    void largeImportCanBeRemappedCancelledOrLockedBetweenBatches() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        const auto initial = store.generation();
        Sheet many;
        many.name = "합성 대량 일지";
        many.headers = {"날짜", "손익", "메모"};
        for (int n = 0; n < 240; ++n)
            many.rows.append({dateKey(QDate(2025, 1, 1).addDays(n)), "38123", "PRIVATE_PREVIEW"});
        Sheet one = many;
        one.name = "다른 시트";
        one.rows = {{"2026-12-26", "7", "KEEP_ONLY_THIS"}};
        Workbook file;
        file.sheets = {many, one};
        auto open = [&] {
            openImport(&page, store, file, {}, {});
            return ui<QDialog>(page, "journalImport");
        };
        auto* dialog = open();
        auto* confirm = ui<QPushButton>(*dialog, "confirmJournalImport");
        QVERIFY(!confirm->isEnabled());
        QVERIFY(ui<QLabel>(*dialog, "journalImportSummary")->text().contains("원장과 대조 중"));
        dialog->reject();
        flush();
        QCOMPARE(store.generation(), initial);
        QVERIFY(store.journal().days.isEmpty());
        dialog = open();
        auto* sheet = ui<QComboBox>(*dialog, "journalSheet");
        sheet->setCurrentIndex(1);
        confirm = ui<QPushButton>(*dialog, "confirmJournalImport");
        QVERIFY(confirm->isEnabled());
        QVERIFY(ui<QLabel>(*dialog, "journalImportSummary")->text().contains("가져오기 1건"));
        sheet->setCurrentIndex(0);
        QVERIFY(!confirm->isEnabled());
        auto* values = ui<QTableWidget>(*dialog, "journalPreview");
        vault.lock();
        QVERIFY(!dialog->isVisible());
        QCOMPARE(sheet->count(), 0);
        QVERIFY(!values->item(2, 2));
        QVERIFY(!confirm->isEnabled());
        flush();
        QVERIFY(vault.unlock(password));
        QTRY_VERIFY(store.isOpen());
        QVERIFY(store.journal().days.isEmpty());
        dialog = open();
        confirm = ui<QPushButton>(*dialog, "confirmJournalImport");
        QVERIFY(!confirm->isEnabled());
        QTRY_VERIFY_WITH_TIMEOUT(confirm->isEnabled(), 5000);
        QVERIFY(ui<QLabel>(*dialog, "journalImportSummary")->text().contains("가져오기 240건"));
        ui<QComboBox>(*dialog, "journalSheet")->setCurrentIndex(1);
        confirm->click();
        flush();
        QCOMPARE(store.journal().days.size(), 1);
        QCOMPARE(store.journal().days.first().reportedPnl, QString("7"));
        QCOMPARE(store.journal().reviews.first().memo, QString("KEEP_ONLY_THIS"));
        // A column that this row type cannot store is named before the import.
        one.headers = {"날짜", "손익", "계좌 별칭"};
        file.sheets = {one};
        dialog = open();
        const auto notice = ui<QLabel>(*dialog, "journalImportSummary")->text();
        QVERIFY2(notice.contains("저장하지 않는 열 · 계좌 별칭"), qPrintable(notice));
        dialog->reject();
        flush();
        // So is a trade that names a date but no hour.
        Sheet dated;
        dated.headers = {"날짜", "종목", "방향", "손익"};
        dated.rows = {{"2026-12-26", "FAKE", "매수", "7"}, {"2026-12-26", "FAKE", "매수", "-3"}};
        file.sheets = {dated};
        dialog = open();
        const auto summary = ui<QLabel>(*dialog, "journalImportSummary")->text();
        QVERIFY2(summary.contains("가져오기 2건") && summary.contains("시각이 없는 매매 2건"), qPrintable(summary));
        QVERIFY(!summary.contains("방향 열이 없어"));
        dialog->reject();
        flush();
        dated.headers = {"매수일", "종목", "매도가", "손익"};
        dated.rows = {{"2026-12-26", "FAKE", "10", ""}};
        file.sheets = {dated};
        dialog = open();
        const auto direction = ui<QLabel>(*dialog, "journalImportSummary")->text();
        QVERIFY2(direction.contains("모두 매수로 기록해요"), qPrintable(direction));
        dialog->reject();
        flush();
        // So are two names that may be one instrument, while their executions are grouped apart.
        Sheet fills;
        fills.headers = {"거래소", "종목", "방향", "체결 시각", "체결가", "수량", "통화", "체결 ID"};
        fills.rows = {{"키움증권", "NQ", "매수", "2026-12-26 10:00:23", "100", "1", "USD", "1"},
                      {"키움증권", "NQ(마이크로)", "매수", "2026-12-26 10:00:24", "100", "1", "USD", "2"}};
        file.sheets = {fills};
        dialog = open();
        const auto apart = ui<QLabel>(*dialog, "journalImportSummary")->text();
        QVERIFY2(apart.contains("가져오기 2건") && apart.contains("키움증권 NQ · 키움증권 NQ(마이크로)."),
                 qPrintable(apart));
        dialog->reject();
        flush();
        fills.rows.last()[1] = "ES";
        file.sheets = {fills};
        dialog = open();
        const auto unpriced = ui<QLabel>(*dialog, "journalImportSummary")->text();
        QVERIFY(!unpriced.contains("확실하지 않아"));
        QVERIFY2(unpriced.contains("시장 열에 ‘현물’이라고 적고") && !unpriced.contains("세금"), qPrintable(unpriced));
        dialog->reject();
        flush();
        // So is a tax that the results leave out.
        fills.headers += {"시장", "제세금"};
        for (auto& row : fills.rows)
            row += {"현물", "15"};
        file.sheets = {fills};
        dialog = open();
        const auto taxed = ui<QLabel>(*dialog, "journalImportSummary")->text();
        QVERIFY2(taxed.contains("남겨요 · 제세금.") && !taxed.contains("시장 열에"), qPrintable(taxed));
        dialog->reject();
        flush();
        // Rows above the column names belong to the chosen sheet only.
        one.leadingRows = 2;
        one.calculated = true;
        file.sheets = {many, one};
        file.warning = "합성 안내";
        dialog = open();
        auto* notes = ui<QLabel>(*dialog, "journalImportNotes");
        QCOMPARE(notes->text(), QString("합성 안내"));
        ui<QComboBox>(*dialog, "journalSheet")->setCurrentIndex(1);
        QVERIFY2(notes->isVisibleTo(dialog) && notes->text().contains("2개 행"), qPrintable(notes->text()));
        QVERIFY2(notes->text().contains("수식은 실행하지 않고"), qPrintable(notes->text()));
        dialog->reject();
        flush();
        // A page of totals in front of the journal is not the first choice.
        Sheet totals;
        totals.name = "대시보드";
        totals.headers = {"A열", "손익"};
        totals.rows = {{"합계", "1"}};
        file.sheets = {totals, one};
        dialog = open();
        QCOMPARE(ui<QComboBox>(*dialog, "journalSheet")->currentIndex(), 1);
        dialog->reject();
        flush();
    }
    void theImportNamesTheChosenTableAndTheZonesOfItsColumns() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        auto& store = page.store();
        QDialog* dialog = nullptr;
        const auto open = [&](const QByteArray& lines) {
            flush();
            Workbook file;
            QString error;
            if (!readWorkbook(lines, false, &file, &error))
                qFatal("%s", qPrintable(error));
            openImport(&page, store, file, {}, {});
            dialog = ui<QDialog>(page, "journalImport");
        };
        const auto notes = [&] { return ui<QLabel>(*dialog, "journalImportNotes")->text(); };
        const auto confirm = [&] { return ui<QPushButton>(*dialog, "confirmJournalImport"); };
        // Daily totals above a fuller table of trades, whose titles name two zones.
        open("날짜,손익\n2026-12-20,5000\n"
             "종목,방향,진입 시각(UTC),종료 시각(KST),손익\n"
             "AAA,매수,2026-12-25 01:00:00,2026-12-25 12:00:00,7000\n"
             "BBB,매수,2026-12-26 01:00:00,2026-12-26 12:00:00,5000\n");
        auto* sheet = ui<QComboBox>(*dialog, "journalSheet");
        auto* zone = ui<QComboBox>(*dialog, "journalZone");
        auto* values = ui<QTableWidget>(*dialog, "journalPreview");
        QCOMPARE(sheet->count(), 2);
        QCOMPARE(sheet->currentIndex(), 0);
        QVERIFY2(sheet->currentText().endsWith("3행부터"), qPrintable(sheet->currentText()));
        QVERIFY2(notes().contains("표가 2개") && notes().contains("각각 읽어요 · 종료 시각(KST), 진입 시각(UTC)"),
                 qPrintable(notes()));
        QCOMPARE(zone->currentText(), QString("Asia/Seoul"));
        QVERIFY(confirm()->isEnabled());
        capture(*dialog, "report-import-tables");
        const auto choose = [values](int row, const char* field) {
            auto* column = qobject_cast<QComboBox*>(values->cellWidget(row, 1));
            column->setCurrentIndex(column->findData(field));
        };
        // Without the closing and its profit, the zone is the one of the entry.
        choose(3, "ignore");
        choose(4, "ignore");
        QVERIFY(!confirm()->isEnabled());
        QTRY_VERIFY(confirm()->isEnabled());
        QCOMPARE(zone->currentText(), QString("UTC"));
        QVERIFY2(!notes().contains("시각("), qPrintable(notes()));
        // Another choice counts, but it is named. It stays when a column without a time changes.
        zone->setCurrentText("Asia/Seoul");
        QVERIFY(!confirm()->isEnabled());
        QTRY_VERIFY(confirm()->isEnabled());
        QVERIFY2(notes().contains("‘진입 시각(UTC)’") && notes().contains("(Asia/Seoul)가 달라요"),
                 qPrintable(notes()));
        choose(4, "extra");
        QVERIFY(!confirm()->isEnabled());
        QTRY_VERIFY(confirm()->isEnabled());
        QCOMPARE(zone->currentText(), QString("Asia/Seoul"));
        // The other table, and only that one.
        sheet->setCurrentIndex(1);
        QVERIFY2(notes().contains("표가 2개") && !notes().contains("시각("), qPrintable(notes()));
        confirm()->click();
        QVERIFY(!dialog->isVisible());
        QVERIFY(store.journal().trades.isEmpty());
        QCOMPARE(store.journal().days.size(), 1);
        QCOMPARE(store.journal().days.first().reportedPnl, QString("5000"));
        // A small table does not come first because it has more titles.
        open("날짜,손익\n2026-12-20,5000\n2026-12-21,1\n2026-12-22,2\n"
             "종목,방향,진입 시각,종료 시각,손익\nAAA,매수,2026-12-25 01:00:00,2026-12-25 12:00:00,7000\n");
        QVERIFY(ui<QComboBox>(*dialog, "journalSheet")->currentText().endsWith("1행부터"));
        dialog->reject();
        // One table needs no such note.
        open("날짜,손익\n2026-12-20,5000\n");
        QVERIFY2(notes().isEmpty(), qPrintable(notes()));
        dialog->reject();
        flush();
        vault.lock();
    }
    void theExportNamesBlankedDaysAndOtherZones() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        Store store(vault);
        QVERIFY(store.load());
        // A day of another zone comes with its figures. A balance that nobody confirmed stays out.
        Sheet file;
        file.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금"};
        file.rows = {{"2026-12-25", "100", "125", "5"}, {"2026-12-26", "100", "130", "5"}};
        auto mapping = suggestMapping(file, {});
        mapping.zone = "UTC";
        auto days = previewImport(file, mapping, {}).candidate.days.values();
        QCOMPARE(days.size(), 2);
        mapping.zone = "Asia/Seoul";
        days[1] = previewImport(file, mapping, {}).candidate.days.last();
        QVERIFY(!withheld(days[1]));
        days[1].closing.complete = false;
        QWidget host;
        host.show();
        const auto open = [&](QDate date) {
            flush();
            openExchange(&host, store, {}, days, date);
            return ui<QDialog>(host, "journalExport");
        };
        auto* dialog = open(days[1].date);
        auto* period = ui<QComboBox>(*dialog, "journalExportPeriod");
        const auto summary = [&] { return ui<QLabel>(*dialog, "journalExportSummary")->text(); };
        QVERIFY2(summary().startsWith("2행") && summary().contains("기준 시간대") &&
                     summary().endsWith("입출금이 있는 1일은 그 칸을 비워 둬요."),
                 qPrintable(summary()));
        capture(*dialog, "report-export-blank-day");
        period->setCurrentIndex(1);
        QVERIFY2(summary().startsWith("1행") && !summary().contains("기준 시간대") && summary().contains("1일은"),
                 qPrintable(summary()));
        dialog->reject();
        dialog = open(days[0].date);
        ui<QComboBox>(*dialog, "journalExportPeriod")->setCurrentIndex(1);
        QVERIFY2(summary().startsWith("1행") && !summary().contains("비워"), qPrintable(summary()));
        dialog->reject();
        flush();
        const auto told = [](const Sheet& sheet) {
            const auto html = shareHtml(sheet, "Test");
            const bool own = html.contains("각 행의 기준 시간대"), korean = html.contains("한국 시간 기준");
            return own == korean ? QString("unclear") : own ? QString("own") : QString("korean");
        };
        QCOMPARE(told(exportDays(days, {}, false)), QString("own"));
        QCOMPARE(told(exportDays({days[1]}, {}, false)), QString("korean"));
        // The user may have a column of that name in the list of trades.
        Journal book;
        book.columns = {zoneColumn()};
        QCOMPARE(told(exportTrades({}, book, true, true)), QString("korean"));
        vault.lock();
    }
    void aStatementIsShownInItsOwnCurrency() {
        // The account trades in USDT, but its imported daily statement is in won.
        const QDate day(2026, 12, 26);
        Trade trade;
        trade.id = "trade/synthetic";
        trade.scope = "account/synthetic";
        trade.provider = "binance";
        trade.symbol = "FAKEUSDT";
        trade.side = "BUY";
        trade.currency = "USDT";
        trade.opened = midnight(day) + 3600000;
        trade.closed = trade.opened + 3600000;
        trade.pnl = "5";
        Day statement;
        statement.date = day;
        statement.scope = trade.scope;
        statement.currency = "KRW";
        statement.reportedPnl = "12000";
        Journal book;
        book.statements.insert(reviewKey(day, trade.scope), statement);
        StatsView view;
        view.display(book, {trade}, trade.scope, day);
        auto* currency = ui<QComboBox>(view, "reportCurrency");
        QCOMPARE(currency->currentText(), QString("USDT"));
        QCOMPARE(view.summary().completed.total, QString("5"));
        QVERIFY(currency->findText("KRW") >= 0);
        currency->setCurrentIndex(currency->findText("KRW"));
        ui<QComboBox>(view, "reportCalendarBasis")->setCurrentIndex(2);
        auto* calendar = ui<QTableWidget>(view, "reportPnlCalendar");
        QCOMPARE(calendar->currentItem()->data(Qt::UserRole).toDate(), day);
        QVERIFY2(calendar->currentItem()->text().endsWith("+12,000"), qPrintable(calendar->currentItem()->text()));
    }
    void previewConfirmationAndShareExclusions() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1100, 720);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();
        Sheet s;
        s.name = "합성 일지";
        s.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "메모"};
        for (int i = 0; i < 8; ++i) // Each day opens with what the day before closed with.
            s.rows.append({dateKey(QDate(2026, 12, 1).addDays(i)), QString::number(10000000 + 350000 * i),
                           QString::number(10350000 + 350000 * i), "300000", "FAKE_MEMO"});
        Workbook file;
        file.sheets.append(s);
        auto callback = [&](QDate date, const QString& destination) {
            QCOMPARE(destination, PersonalScope);
            ui<QCalendarWidget>(page, "reportCalendar")->setSelectedDate(date);
        };
        openImport(&page, page.store(), file, {}, callback);
        auto* dialog = ui<QDialog>(page, "journalImport");
        QCOMPARE(ui<QTableWidget>(*dialog, "journalPreview")->columnCount(), 7);
        QCOMPARE(ui<QTableWidget>(*dialog, "journalPreview")->rowCount(), 5);
        QVERIFY(page.store().journal().days.isEmpty());
        capture(*dialog, "report-import");
        dialog->reject();
        flush();
        QVERIFY(!QFileInfo::exists(page.store().path()));
        openImport(&page, page.store(), file, {}, callback);
        dialog = ui<QDialog>(page, "journalImport");
        click(*dialog, "confirmJournalImport");
        flush();
        QCOMPARE(page.store().journal().days.size(), 8);
        QCOMPARE(ui<QLabel>(page, "reportProfit")->text(), QStringLiteral("50,000원"));
        QCOMPARE(ui<QLabel>(page, "reportDeposit")->text(), QStringLiteral("300,000원"));
        QCOMPARE(ui<QLabel>(page, "reportChange")->text(), QStringLiteral("350,000원"));
        openImport(&page, page.store(), file, {}, callback);
        dialog = ui<QDialog>(page, "journalImport");
        QVERIFY(!ui<QPushButton>(*dialog, "confirmJournalImport")->isEnabled());
        QVERIFY(ui<QLabel>(*dialog, "journalImportSummary")->text().contains("중복 8"));
        dialog->reject();
        flush();
        const auto html = shareHtml(exportDays(page.store().journal().days.values(), page.store().journal(), false),
                                    "<script>TEST</script>");
        QVERIFY(!html.contains("<script>") && html.contains("&lt;script&gt;"));
        QVERIFY(!html.contains("FAKE_MEMO"));
        Trade t;
        t.id = "trade/fake";
        t.alias = "FAKE_ALIAS";
        t.symbol = "FAKE_SYMBOL";
        Journal book;
        book.reviews[t.id].memo = "SENSITIVE_NOTE";
        const auto safe = shareHtml(exportTrades({t}, book, false, false), "Test");
        QVERIFY(!safe.contains("FAKE_ALIAS") && !safe.contains("SENSITIVE_NOTE"));
        const auto explicitCopy = shareHtml(exportTrades({t}, book, true, true), "Test");
        QVERIFY(explicitCopy.contains("FAKE_ALIAS") && explicitCopy.contains("SENSITIVE_NOTE"));
        click(page, "journalExportOpen");
        dialog = ui<QDialog>(page, "journalExport");
        QVERIFY(!ui<QCheckBox>(*dialog, "journalExportAlias")->isChecked());
        QVERIFY(!ui<QCheckBox>(*dialog, "journalExportMemo")->isChecked());
        dialog->reject();
        flush();
        for (const auto& type : QStringList{"HTML", "PDF", "XLSX", "CSV"}) {
            click(page, "journalExportOpen");
            dialog = ui<QDialog>(page, "journalExport");
            ui<QComboBox>(*dialog, "journalFileFormat")->setCurrentText(type);
            click(*dialog, "confirmJournalExport");
            auto* chooser = ui<QFileDialog>(*dialog, "journalFileChooser");
            const auto file = QStringLiteral("synthetic-report.") + type.toLower();
            chooser->setDirectory(dir.path());
            chooser->selectFile(file);
            if (auto* editor = chooser->findChild<QLineEdit*>("fileNameEdit"))
                editor->setText(file);
            QMetaObject::invokeMethod(chooser, "accept");
            flush();
            QFile output(dir.filePath(file));
            QVERIFY2(output.open(QIODevice::ReadOnly), qPrintable(output.errorString()));
            const auto data = output.readAll();
            QVERIFY(data.size() > 100);
            QVERIFY(!data.contains("FAKE_MEMO"));
            if (type == "PDF")
                QVERIFY(data.startsWith("%PDF-"));
            if (type == "HTML")
                QVERIFY(data.contains("50000"));
            if (auto target = qEnvironmentVariable("KEEFI_REPORT_FIXTURES"); !target.isEmpty()) {
                QFile copy(QDir(target).filePath(file));
                QVERIFY(copy.open(QIODevice::WriteOnly));
                QCOMPARE(copy.write(data), data.size());
            }
        }
        click(page, "journalExportOpen");
        dialog = ui<QDialog>(page, "journalExport");
        click(*dialog, "confirmJournalExport");
        auto* chooser = ui<QFileDialog>(*dialog, "journalFileChooser");
        vault.lock();
        QVERIFY(!dialog->isVisible() && !chooser->isVisible());
        flush();
    }

    void aResultCorrectedByHandIsExportedAsWritten() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.show();
        flush();
        auto& store = page.store();
        const QDate day(2026, 12, 26);
        const auto key = reviewKey(day, PersonalScope);
        Sheet source;
        source.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "손익"};
        source.rows = {{dateKey(day), "100", "125", "5", "20"}};
        const auto preview = previewImport(source, suggestMapping(source, {}), {});
        QCOMPARE(preview.ready, 1);
        QVERIFY(store.commit(preview.candidate, store.generation()));
        editDailyReview(&page, store, day, PersonalScope);
        auto* editor = ui<QDialog>(page, "journalEditor");
        set(*editor, "journal_dayReported", "19");
        click(*editor, "saveJournal");
        flush();
        QCOMPARE(store.journal().days.value(key).reportedPnl, QString("19"));
        openExchange(&page, store, {}, store.journal().days.values(), day);
        auto* dialog = ui<QDialog>(page, "journalExport");
        QVERIFY(
            ui<QLabel>(*dialog, "journalExportSummary")->text().contains(QStringLiteral("손익, 통화, 원본 일지 손익")));
        ui<QComboBox>(*dialog, "journalFileFormat")->setCurrentText("XLSX");
        click(*dialog, "confirmJournalExport");
        auto* chooser = ui<QFileDialog>(*dialog, "journalFileChooser");
        chooser->setDirectory(dir.path());
        chooser->selectFile("corrected.xlsx");
        if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
            edit->setText("corrected.xlsx");
        QMetaObject::invokeMethod(chooser, "accept");
        flush();
        Workbook file;
        QString error;
        QVERIFY2(openWorkbook(dir.filePath("corrected.xlsx"), &file, &error), qPrintable(error));
        const auto& sheet = file.sheets.first();
        const auto restored = previewImport(sheet, suggestMapping(sheet, {}), {}).candidate.days.value(key);
        QCOMPARE(restored.reportedPnl, QString("19"));
        QCOMPARE(summarize(restored).profit, QString("20"));
    }

    void exchangeWritesOnlyTheOptionsConfirmedForThatChooser() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/fake-export-options"));
        QVERIFY(vault.create(password));
        Store store(vault);
        QVERIFY(store.load());
        Sheet source;
        source.name = QStringLiteral("합성");
        source.headers = {"날짜", "손익", "메모"};
        source.rows = {{"2026-12-26", "100", "DO_NOT_INCLUDE_WITHOUT_RECONFIRMATION"}};
        auto preview = previewImport(source, suggestMapping(source, {}), {});
        QCOMPARE(preview.ready, 1);
        QVERIFY(store.commit(preview.candidate, store.generation()));
        QWidget host;
        host.show();
        const auto startExport = [&] {
            openExchange(&host, store, {}, store.journal().days.values(), QDate(2026, 12, 26));
            auto* owner = ui<QDialog>(host, "journalExport");
            ui<QComboBox>(*owner, "journalFileFormat")->setCurrentText("CSV");
            return owner;
        };
        const auto pick = [&](QDialog* owner, const QString& file) {
            click(*owner, "confirmJournalExport");
            auto* chooser = ui<QFileDialog>(*owner, "journalFileChooser");
            chooser->setDirectory(dir.path());
            chooser->selectFile(file);
            if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
                edit->setText(file);
            return chooser;
        };
        auto* owner = startExport();
        auto* notes = ui<QCheckBox>(*owner, "journalExportMemo");
        QVERIFY(!notes->isChecked());
        auto* first = pick(owner, "outdated.csv");
        // A queued change in disclosure settings must not add personal notes
        // to an export for which the user already chose an anonymous sheet.
        notes->setChecked(true);
        QVERIFY(QMetaObject::invokeMethod(first, "accept"));
        QVERIFY(!QFileInfo::exists(dir.filePath("outdated.csv")));
        QVERIFY(owner->isVisible());
        QVERIFY(!ui<QLabel>(*owner, "journalExportStatus")->text().isEmpty());
        flush();
        auto* fresh = pick(owner, "approved.csv");
        click(*owner, "confirmJournalExport");
        QCOMPARE(owner->findChildren<QFileDialog*>("journalFileChooser").size(), 1);
        QVERIFY(QMetaObject::invokeMethod(fresh, "accept"));
        flush();
        QFile accepted(dir.filePath("approved.csv"));
        QVERIFY(accepted.open(QIODevice::ReadOnly));
        QVERIFY(accepted.readAll().contains("DO_NOT_INCLUDE_WITHOUT_RECONFIRMATION"));

        owner = startExport();
        auto* canceled = pick(owner, "canceled.csv");
        canceled->reject();
        emit canceled->fileSelected(dir.filePath("canceled.csv"));
        QVERIFY(!QFileInfo::exists(dir.filePath("canceled.csv")));
        flush();
        auto* late = pick(owner, "late.csv");
        owner->reject();
        emit late->fileSelected(dir.filePath("late.csv"));
        QVERIFY(!QFileInfo::exists(dir.filePath("late.csv")));
        flush();
        owner = startExport();
        auto* stale = pick(owner, "after-refresh.csv");
        auto changed = store.journal();
        changed.reviews.first().memo = "NEW_RECORD";
        QVERIFY(store.commit(changed, store.generation()));
        QVERIFY(QMetaObject::invokeMethod(stale, "accept"));
        QVERIFY(!QFileInfo::exists(dir.filePath("after-refresh.csv")));
        vault.lock();
        QVERIFY(!owner->isVisible());
        flush();
    }

    void chartCaptureStripsMetadataEncryptsAndClearsOnRemoveOrLock() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto readBytes = [](const QString& path) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly))
                return QByteArray{};
            return file.readAll();
        };
        auto writeBytes = [](const QString& path, const QByteArray& bytes) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };

        // 1. Synthetic PNG with alpha + text metadata chunks.
        const auto pngPath = dir.filePath("chart-meta.png");
        {
            QImage png(640, 360, QImage::Format_ARGB32);
            png.fill(QColor(18, 24, 38, 220));
            QPainter p(&png);
            p.fillRect(200, 100, 240, 160, QColor(20, 210, 110));
            p.end();
            png.setText("Author", "SYNTHETIC_SECRET_AUTHOR");
            png.setText("Comment", "SYNTHETIC_PNG_META_TOKEN_123");
            png.setText("Description", "SYNTHETIC_PRIVATE_HINT_XYZ");
            QVERIFY(png.save(pngPath, "PNG"));
            QImageReader check(pngPath);
            QCOMPARE(check.format().toLower(), QByteArray("png"));
            QCOMPARE(check.text("Comment"), QStringLiteral("SYNTHETIC_PNG_META_TOKEN_123"));
            const auto rawPng = readBytes(pngPath);
            QVERIFY(rawPng.contains("SYNTHETIC_PNG_META_TOKEN_123"));
            QVERIFY(rawPng.contains("SYNTHETIC_SECRET_AUTHOR"));
        }

        // 2. Synthetic JPEG (>1920x1440) with EXIF Rotate90 + ImageDescription + COM metadata.
        const auto jpgPath = dir.filePath("chart-rotated.jpg");
        {
            QImage src(2000, 1500, QImage::Format_RGB32);
            src.fill(QColor(20, 40, 180));
            QPainter p(&src);
            p.fillRect(0, 0, 500, 500, QColor(230, 30, 30));
            p.end();
            QByteArray baseJpg;
            QBuffer out(&baseJpg);
            QVERIFY(out.open(QIODevice::WriteOnly) && src.save(&out, "JPEG", 90));
            QVERIFY(baseJpg.startsWith("\xff\xd8"));

            const QByteArray comment("SYNTHETIC_JPEG_COMMENT_SECRET");
            QByteArray comSeg;
            comSeg.append('\xff').append('\xfe');
            const quint16 comLen = quint16(comment.size() + 2);
            comSeg.append(char(comLen >> 8)).append(char(comLen & 0xff));
            comSeg.append(comment);

            const QByteArray desc("SYNTHETIC_EXIF_DESC_SECRET\0", 27);
            QByteArray tiff;
            tiff.append("II", 2);
            tiff.append("\x2a\x00\x08\x00\x00\x00", 6);
            tiff.append("\x02\x00", 2);                                          // 2 IFD entries
            tiff.append("\x0e\x01\x02\x00\x1b\x00\x00\x00\x26\x00\x00\x00", 12); // ImageDescription @38
            tiff.append("\x12\x01\x03\x00\x01\x00\x00\x00\x06\x00\x00\x00", 12); // Orientation = 6 (Rotate90)
            tiff.append("\x00\x00\x00\x00", 4);
            tiff.append(desc);
            QByteArray exifPayload("Exif\0\0", 6);
            exifPayload.append(tiff);
            QByteArray app1Seg;
            app1Seg.append('\xff').append('\xe1');
            const quint16 app1Len = quint16(exifPayload.size() + 2);
            app1Seg.append(char(app1Len >> 8)).append(char(app1Len & 0xff));
            app1Seg.append(exifPayload);

            QByteArray withMeta;
            withMeta.append(baseJpg.left(2));
            withMeta.append(app1Seg);
            withMeta.append(comSeg);
            withMeta.append(baseJpg.mid(2));
            QVERIFY(writeBytes(jpgPath, withMeta));

            QImageReader check(jpgPath);
            QCOMPARE(check.format().toLower(), QByteArray("jpeg"));
            QCOMPARE(check.size(), QSize(2000, 1500));
            QCOMPARE(check.transformation(), QImageIOHandler::TransformationRotate90);
            const auto rawJpg = readBytes(jpgPath);
            QVERIFY(rawJpg.contains("SYNTHETIC_JPEG_COMMENT_SECRET"));
            QVERIFY(rawJpg.contains("SYNTHETIC_EXIF_DESC_SECRET"));
        }

        // 3. Extreme aspect ratio PNG (4000x1 -> must clamp to 1920x1 rather than 1920x0).
        const auto stripPath = dir.filePath("extreme-strip.png");
        {
            QImage strip(4000, 1, QImage::Format_RGB32);
            strip.fill(QColor(40, 180, 90));
            QVERIFY(strip.save(stripPath, "PNG"));
        }

        // 4. Invalid files & file/pixel upper-bound fixtures.
        QVERIFY(writeBytes(dir.filePath("invalid-text.png"), "NOT_A_REAL_PNG_FILE"));
        QVERIFY(writeBytes(dir.filePath("empty.png"), {}));
        {
            QImage bmp(32, 32, QImage::Format_RGB32);
            bmp.fill(Qt::red);
            QVERIFY(bmp.save(dir.filePath("disguised-bmp.png"), "BMP"));
        }
        QVERIFY(writeBytes(dir.filePath("truncated.png"), readBytes(pngPath).left(48)));
        const auto exactBytesPath = dir.filePath("exact-12mib.png");
        {
            QVERIFY(writeBytes(exactBytesPath, readBytes(pngPath)));
            QFile exact(exactBytesPath);
            QVERIFY(exact.open(QIODevice::ReadWrite));
            QVERIFY(exact.resize(12 * 1024 * 1024));
            exact.close();
            QCOMPARE(QFileInfo(exactBytesPath).size(), qint64(12 * 1024 * 1024));
        }
        const auto overBytesPath = dir.filePath("oversized-bytes.png");
        {
            QVERIFY(writeBytes(overBytesPath, readBytes(pngPath)));
            QFile oversized(overBytesPath);
            QVERIFY(oversized.open(QIODevice::ReadWrite));
            QVERIFY(oversized.resize(12 * 1024 * 1024 + 1));
            oversized.close();
            QCOMPARE(QFileInfo(overBytesPath).size(), qint64(12 * 1024 * 1024 + 1));
        }
        const auto exactPixelsPath = dir.filePath("exact-24m-pixels.png");
        {
            QImage exact(4800, 5000, QImage::Format_Mono);
            exact.fill(0);
            QVERIFY(exact.save(exactPixelsPath, "PNG"));
            QVERIFY(QFileInfo(exactPixelsPath).size() < 12 * 1024 * 1024);
            QCOMPARE(QImageReader(exactPixelsPath).size(), QSize(4800, 5000));
        }
        const auto overPixelsPath = dir.filePath("oversized-pixels.png");
        {
            QImage huge(5000, 4801, QImage::Format_Mono);
            huge.fill(0);
            QVERIFY(huge.save(overPixelsPath, "PNG"));
            QVERIFY(QFileInfo(overPixelsPath).size() < 12 * 1024 * 1024);
            QCOMPARE(QImageReader(overPixelsPath).size(), QSize(5000, 4801));
        }

        auto pickPhoto = [&](QDialog& editor, const QString& fileName) {
            click(editor, "journalChoosePhoto");
            auto* chooser = ui<QFileDialog>(editor, "journalFileChooser");
            QVERIFY(chooser->isVisible());
            chooser->setDirectory(dir.path());
            chooser->selectFile(fileName);
            if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
                edit->setText(fileName);
            QMetaObject::invokeMethod(chooser, "accept");
            flush();
        };

        Vault vault(dir.filePath("profile/credentials.keefi-vault"));
        QVERIFY(vault.create(password));
        ReportPage page(vault, nullptr);
        page.setSecurityReady(true);
        page.resize(1120, 780);
        page.setStyleSheet(KeefiTheme::localStyleSheet());
        page.show();
        flush();

        const QDate day(2026, 12, 26);
        auto* calendar = ui<QCalendarWidget>(page, "reportCalendar");
        calendar->setSelectedDate(day);
        click(page, "newJournalTrade");
        auto* editor = ui<QDialog>(page, "journalEditor");
        QVERIFY(editor->isVisible());
        set(*editor, "journal_provider", "합성 거래소");
        set(*editor, "journal_market", "현물");
        set(*editor, "journal_symbol", "CAPTEST");
        set(*editor, "journal_opened", "2026-12-26 09:00");
        ui<QPlainTextEdit>(*editor, "journalMemo")->setPlainText("SYNTHETIC_PHOTO_MEMO");
        click(*editor, "journalOptional");

        auto* preview = ui<QLabel>(*editor, "journalPhotoPreview");
        auto* error = ui<QLabel>(*editor, "journalEditorError");
        QVERIFY(!preview->isVisible());
        QVERIFY(preview->pixmap().isNull());

        // Invalid formats and file/pixel limit rejections.
        for (const auto& bad : QStringList{"invalid-text.png", "empty.png", "disguised-bmp.png", "truncated.png",
                                           "oversized-bytes.png", "oversized-pixels.png"}) {
            pickPhoto(*editor, bad);
            QVERIFY2(error->isVisible() && error->text().contains("12MB"), qPrintable(bad));
            QVERIFY2(!preview->isVisible() && preview->pixmap().isNull(), qPrintable(bad));
        }

        // Attach valid PNG with metadata -> error clears, preview appears.
        pickPhoto(*editor, "chart-meta.png");
        QVERIFY(!error->isVisible() && error->text().isEmpty());
        QVERIFY(preview->isVisible() && !preview->pixmap().isNull());

        // Subsequent invalid selection must preserve the previously attached photo.
        pickPhoto(*editor, "oversized-pixels.png");
        QVERIFY(error->isVisible() && error->text().contains("2,400만"));
        QVERIFY(preview->isVisible() && !preview->pixmap().isNull());

        click(*editor, "saveJournal");
        QVERIFY(!editor->isVisible());
        flush();

        QCOMPARE(page.store().journal().trades.size(), 1);
        const auto id = page.store().journal().trades.firstKey();
        const auto savedPngPhoto = page.store().journal().reviews.value(id).photo;
        QVERIFY(!savedPngPhoto.isEmpty());
        QVERIFY(savedPngPhoto.startsWith("\xff\xd8\xff"));
        QVERIFY(savedPngPhoto.size() <= 4 * 1024 * 1024);
        QVERIFY(!savedPngPhoto.contains("SYNTHETIC_PNG_META_TOKEN_123"));
        QVERIFY(!savedPngPhoto.contains("SYNTHETIC_SECRET_AUTHOR"));
        QVERIFY(!savedPngPhoto.contains("SYNTHETIC_PRIVATE_HINT_XYZ"));
        {
            QBuffer buf;
            buf.setData(savedPngPhoto);
            QVERIFY(buf.open(QIODevice::ReadOnly));
            QImageReader r(&buf);
            QCOMPARE(r.format().toLower(), QByteArray("jpeg"));
            QVERIFY(r.textKeys().isEmpty());
            QCOMPARE(r.size(), QSize(640, 360));
            const QImage decoded = r.read();
            QVERIFY(!decoded.isNull());
            const QColor center = decoded.pixelColor(320, 180);
            QVERIFY(center.green() > 180 && center.red() < 60);
        }

        // Verify encrypted sidecar on disk hides both metadata and photo/memo plaintext.
        const auto cipher = readBytes(page.store().path());
        QVERIFY(cipher.startsWith("KEEFIRPT"));
        QVERIFY(cipher.size() > savedPngPhoto.size());
        QVERIFY(!cipher.contains("SYNTHETIC_PNG_META_TOKEN_123"));
        QVERIFY(!cipher.contains("SYNTHETIC_SECRET_AUTHOR"));
        QVERIFY(!cipher.contains("SYNTHETIC_PHOTO_MEMO"));
        QVERIFY(!cipher.contains(savedPngPhoto.left(32)));
        QVERIFY(!cipher.contains(savedPngPhoto.toBase64().left(32)));

        // Reopen, verify preview, open chooser, then lock: closes/clears editor + chooser and blocks locked actions.
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        preview = ui<QLabel>(*editor, "journalPhotoPreview");
        QVERIFY(preview->isVisible() && !preview->pixmap().isNull());
        click(*editor, "journalChoosePhoto");
        auto* chooser = ui<QFileDialog>(*editor, "journalFileChooser");
        QVERIFY(chooser->isVisible());
        chooser->setDirectory(dir.path());
        chooser->selectFile("chart-meta.png");
        if (auto* edit = chooser->findChild<QLineEdit*>("fileNameEdit"))
            edit->setText("chart-meta.png");

        vault.lock();
        QVERIFY(!editor->isVisible());
        QVERIFY(!chooser->isVisible());
        QVERIFY(preview->pixmap().isNull() && !preview->isVisible());
        QVERIFY(!page.store().isOpen() && page.store().journal().reviews.isEmpty());

        // Late chooser accept, locked chooseLocalFile, and stale editor actions must all be blocked.
        QMetaObject::invokeMethod(chooser, "accept");
        QVERIFY(preview->pixmap().isNull());
        const auto choosersBefore = page.findChildren<QFileDialog*>("journalFileChooser").size();
        bool lockedPickCalled = false;
        chooseLocalFile(&page, page.store(), "locked", "PNG (*.png)", {},
                        [&](const QString&) { lockedPickCalled = true; });
        QVERIFY(!lockedPickCalled);
        QCOMPARE(page.findChildren<QFileDialog*>("journalFileChooser").size(), choosersBefore);
        click(*editor, "journalChoosePhoto");
        QCOMPARE(page.findChildren<QFileDialog*>("journalFileChooser").size(), choosersBefore);
        QVERIFY(!chooser->isVisible());
        click(*editor, "saveJournal");
        QVERIFY(page.store().journal().reviews.isEmpty());

        // Even if unlocked before DeferredDelete runs, the stale editor/chooser from before lock remain blocked.
        QVERIFY(vault.unlock(password));
        QVERIFY(page.store().isOpen());
        const auto genAfterUnlock = page.store().generation();
        const auto choosersAfterUnlock = page.findChildren<QFileDialog*>("journalFileChooser").size();
        QMetaObject::invokeMethod(chooser, "accept");
        click(*editor, "journalChoosePhoto");
        QCOMPARE(page.findChildren<QFileDialog*>("journalFileChooser").size(), choosersAfterUnlock);
        click(*editor, "journalDropPhoto");
        click(*editor, "saveJournal");
        QCOMPARE(page.store().generation(), genAfterUnlock);
        QCOMPARE(page.store().journal().reviews.value(id).photo, savedPngPhoto);
        flush();

        // Reload after unlock: verify persisted photo preview, replace with rotated JPEG + EXIF/COM stripping.
        calendar->setSelectedDate(day);
        auto* trades = ui<QTableView>(page, "journalTrades");
        QTRY_COMPARE(trades->model()->rowCount(), 1);
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        preview = ui<QLabel>(*editor, "journalPhotoPreview");
        error = ui<QLabel>(*editor, "journalEditorError");
        QVERIFY(preview->isVisible() && !preview->pixmap().isNull());

        pickPhoto(*editor, "chart-rotated.jpg");
        QVERIFY(!error->isVisible() && preview->isVisible() && !preview->pixmap().isNull());
        click(*editor, "saveJournal");
        flush();

        const auto savedJpgPhoto = page.store().journal().reviews.value(id).photo;
        QVERIFY(!savedJpgPhoto.isEmpty() && savedJpgPhoto.startsWith("\xff\xd8\xff"));
        QVERIFY(!savedJpgPhoto.contains("SYNTHETIC_JPEG_COMMENT_SECRET"));
        QVERIFY(!savedJpgPhoto.contains("SYNTHETIC_EXIF_DESC_SECRET"));
        {
            QBuffer buf;
            buf.setData(savedJpgPhoto);
            QVERIFY(buf.open(QIODevice::ReadOnly));
            QImageReader r(&buf);
            QCOMPARE(r.format().toLower(), QByteArray("jpeg"));
            QCOMPARE(r.transformation(), QImageIOHandler::TransformationNone);
            QVERIFY(r.textKeys().isEmpty());
            QCOMPARE(r.size(), QSize(1080, 1440));
            const QImage decoded = r.read();
            QVERIFY(!decoded.isNull());
            const QColor topRight = decoded.pixelColor(1000, 80);
            const QColor topLeft = decoded.pixelColor(80, 80);
            QVERIFY(topRight.red() > 180 && topRight.blue() < 80);
            QVERIFY(topLeft.blue() > 130 && topLeft.red() < 80);
        }

        // Verify exact 12MiB file boundary, exact 24M-pixel boundary, and extreme aspect ratio scaling.
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        pickPhoto(*editor, "exact-12mib.png");
        QVERIFY(!ui<QLabel>(*editor, "journalEditorError")->isVisible());
        pickPhoto(*editor, "exact-24m-pixels.png");
        QVERIFY(!ui<QLabel>(*editor, "journalEditorError")->isVisible());
        click(*editor, "saveJournal");
        flush();
        {
            QBuffer buf;
            buf.setData(page.store().journal().reviews.value(id).photo);
            QVERIFY(buf.open(QIODevice::ReadOnly));
            const QSize scaled = QImageReader(&buf).size();
            QVERIFY(scaled.width() > 0 && scaled.width() <= 1920 && scaled.height() > 0 && scaled.height() <= 1440);
        }
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        pickPhoto(*editor, "extreme-strip.png");
        QVERIFY(!ui<QLabel>(*editor, "journalEditorError")->isVisible());
        click(*editor, "saveJournal");
        flush();
        {
            QBuffer buf;
            buf.setData(page.store().journal().reviews.value(id).photo);
            QVERIFY(buf.open(QIODevice::ReadOnly));
            QCOMPARE(QImageReader(&buf).size(), QSize(1920, 1));
        }

        // Remove photo via UI, save, lock/unlock, verify photo removed while memo preserved.
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        preview = ui<QLabel>(*editor, "journalPhotoPreview");
        QVERIFY(preview->isVisible() && !preview->pixmap().isNull());
        click(*editor, "journalDropPhoto");
        QVERIFY(!preview->isVisible() && preview->pixmap().isNull());
        click(*editor, "saveJournal");
        flush();
        QVERIFY(page.store().journal().reviews.value(id).photo.isEmpty());
        QCOMPARE(page.store().journal().reviews.value(id).memo, QStringLiteral("SYNTHETIC_PHOTO_MEMO"));

        vault.lock();
        flush();
        QVERIFY(vault.unlock(password));
        calendar->setSelectedDate(day);
        QTRY_COMPARE(trades->model()->rowCount(), 1);
        QVERIFY(page.store().journal().reviews.value(id).photo.isEmpty());
        click(page, "editJournalTrade");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        preview = ui<QLabel>(*editor, "journalPhotoPreview");
        QVERIFY(!preview->isVisible() && preview->pixmap().isNull());
        editor->reject();
        flush();

        // Daily review: photo-only attach, reopen verify, remove -> empty review deleted cleanly.
        const auto dayKey = reviewKey(day, PersonalScope);
        click(page, "editDailyReview");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        pickPhoto(*editor, "chart-meta.png");
        click(*editor, "saveJournal");
        flush();
        QVERIFY(page.store().journal().reviews.contains(dayKey));
        QVERIFY(!page.store().journal().reviews.value(dayKey).photo.isEmpty());
        click(page, "editDailyReview");
        editor = ui<QDialog>(page, "journalEditor");
        click(*editor, "journalOptional");
        preview = ui<QLabel>(*editor, "journalPhotoPreview");
        QVERIFY(preview->isVisible() && !preview->pixmap().isNull());
        click(*editor, "journalDropPhoto");
        click(*editor, "saveJournal");
        flush();
        QVERIFY(!page.store().journal().reviews.contains(dayKey));
        vault.lock();
        flush();
        chooseLocalFile(&page, page.store(), "locked-clean", "PNG (*.png)", {},
                        [&](const QString&) { lockedPickCalled = true; });
        QVERIFY(!lockedPickCalled);
        QVERIFY(page.findChildren<QFileDialog*>("journalFileChooser").isEmpty());
    }
};
QTEST_MAIN(ReportPageTest)
#include "tst_report_page.moc"
