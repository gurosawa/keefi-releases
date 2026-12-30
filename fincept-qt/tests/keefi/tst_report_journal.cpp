#include "fixtures/JournalWorkbook.h"
#include "keefi/AssetValuation.h"
#include "keefi/JournalImport.h"
#include "keefi/JournalMatch.h"
#include "keefi/ReportAnalytics.h"
#include "keefi/ReportProjection.h"
#include "keefi/ReportStore.h"
#include "keefi/Vault.h"
#ifdef Q_OS_WIN
#    include "keefi/WindowsPrivateStorage.h"
#endif

#include <QFile>
#include <QJsonArray>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <array>
#include <numeric>
#ifdef Q_OS_UNIX
#    include <sys/resource.h>
#endif

using namespace keefi;
using namespace keefi::report;
namespace {
const auto password = QStringLiteral("Temporary Report Password! 2026");
Day evidence() {
    Day d;
    d.date = QDate(2026, 12, 26);
    d.scope = "fake-same-scope";
    d.currency = "KRW";
    d.flowStart = midnight(d.date);
    d.flowEnd = midnight(d.date.addDays(1));
    d.opening = {"10000000", d.scope, "KRW", d.flowStart, true};
    d.closing = {"10350000", d.scope, "KRW", d.flowEnd, true};
    d.flowCurrency = d.currency;
    d.flowScope = d.scope;
    d.netDeposit = "300000";
    d.flowsComplete = true;
    return d;
}
QByteArray read(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.readAll();
}
Sheet synthetic() {
    Sheet s;
    s.name = "합성 거래";
    s.headers = {"거래소", "시장", "종목", "방향",      "진입 시각", "종료 시각", "수량",   "진입가",
                 "종료가", "비용", "손익", "계획 준수", "메모",      "내 열",     "원본 ID"};
    s.rows.append(QStringList{"가상 거래소", "현물", "ABC", "매수", "2026-12-26 00:35:00", "2026-12-26 01:15:00",
                              "0.25", "320", "300", "1", "-5", "계획대로", "확인, \"매수\"\n둘째 줄", "F-001",
                              "fake-1"});
    return s;
}
} // namespace
class ReportJournalTest : public QObject {
    Q_OBJECT
  private slots:
    void investmentSeparatesChangesAndRejectsWeakEvidence() {
        auto d = evidence();
        const auto original = summarize(d);
        QCOMPARE(original.change, "350000");
        QCOMPARE(original.deposit, "300000");
        QCOMPARE(original.profit, "50000");
        QCOMPARE(original.state, DailySummary::State::Provisional);
        d.closing.value = "10348000";
        d.finalRead = true;
        QCOMPARE(summarize(d).profit, "48000");
        QCOMPARE(summarize(d).state, DailySummary::State::Corrected);
        for (int fault = 0; fault < 9; ++fault) {
            auto invalid = d;
            switch (fault) {
                case 0:
                    invalid.opening.scope = "partial";
                    break;
                case 1:
                    invalid.closing.time++;
                    break;
                case 2:
                    invalid.flowStart--;
                    break;
                case 3:
                    invalid.flowScope.clear();
                    break;
                case 4:
                    invalid.opening.complete = false;
                    break;
                case 5:
                    invalid.flowsComplete = false;
                    break;
                case 6:
                    invalid.closing.currency = "USDT";
                    break;
                case 7:
                    invalid.flowCurrency = "USDC";
                    break;
                case 8:
                    invalid.netDeposit.clear();
                    break;
            }
            const auto result = summarize(invalid);
            QCOMPARE(result.state, DailySummary::State::Insufficient);
            QVERIFY(result.profit.isEmpty());
            QVERIFY(!result.reason.isEmpty());
        }
        QCOMPARE(difference("10000000000000000.002", "10000000000000000.001"), "0.001");
        QCOMPARE(difference("0", "0"), "0");
        QVERIFY(difference("", "0").isEmpty());
    }
    void encryptedRoundTripAndNoOverwrite() {
        QTemporaryDir dir;
        Vault v(dir.filePath("profile/credentials.keefi-vault"));
        QVERIFY(v.create(password));
        Store store(v);
        QString error;
        QVERIFY2(store.load(&error), qPrintable(error));
        QVERIFY(!QFile::exists(store.path()));
        QVERIFY(!v.hasAssetsLedgerKey());
        auto first = evidence();
        auto book = store.journal();
        const auto day = reviewKey(first.date, first.scope);
        book.days[day] = first;
        book.reviews[day].memo = "FAKE_PRIVATE_MEMO_20";
        book.reviews[day].photo = "SYNTHETIC_ATTACHMENT";
        book.reviews[day].tags = {"합성"};
        book.columns = {"나의 열"};
        book.templates["weekly"] = "FAKE_TEMPLATE";
        const auto stale = store.generation();
        QVERIFY2(store.commit(book, stale, &error), qPrintable(error));
        const auto cipher = read(store.path());
        QVERIFY(cipher.startsWith("KEEFIRPT"));
        QVERIFY(!cipher.contains("FAKE_PRIVATE") && !cipher.contains("SYNTHETIC_ATTACHMENT") &&
                !cipher.contains("FAKE_TEMPLATE"));
        QVERIFY(!store.commit({}, stale, &error));
        QCOMPARE(read(store.path()), cipher);
        auto changed = store.journal();
        changed.days[day].closing.value = "10348000";
        changed.days[day].finalRead = true;
        QVERIFY(store.commit(changed, store.generation(), &error));
        const auto second = read(store.path());
        QVERIFY(store.commit(changed, store.generation(), &error));
        QCOMPARE(read(store.path()), second);
        QCOMPARE(summarize(store.journal().days[day]).profit, "48000");
        QCOMPARE(store.journal().reviews[day].memo, "FAKE_PRIVATE_MEMO_20");
        v.lock();
        QVERIFY(store.journal().reviews.isEmpty() && store.journal().days.isEmpty() &&
                store.journal().templates.isEmpty());
        QVERIFY(!store.commit(book, store.generation(), &error));
        QVERIFY(v.unlock(password));
        QVERIFY2(store.load(&error), qPrintable(error));
        QVERIFY(store.journal() == changed);
        auto bad = second;
        bad[bad.size() - 1] ^= 1;
        QFile file(store.path());
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(bad), bad.size());
        file.close();
        QVERIFY(!store.commit(book, store.generation(), &error));
        QCOMPARE(read(store.path()), bad);
        store.clear();
        QVERIFY(!store.load(&error));
        QVERIFY(!error.isEmpty());
        QVERIFY(Vault::erasedFileNames(v.filePath()).contains("reports.keefi"));
        QVERIFY(v.erase(&error));
        QVERIFY(!QFile::exists(store.path()));
    }
    void vaultBackupAndSameProfileJournalReopenTogether() {
        QTemporaryDir original, restored;
        QVERIFY(original.isValid() && restored.isValid());
        Vault source(original.filePath("profile/credentials.keefi-vault"));
        QVERIFY(source.create(password));
        Store journal(source);
        QVERIFY(journal.load());
        auto data = journal.journal();
        const auto day = evidence();
        const auto key = reviewKey(day.date, day.scope);
        data.days[key] = day;
        data.reviews[key].memo = "SYNTHETIC_DAILY_REVIEW";
        data.reviews[key].photo = "SYNTHETIC_CAPTURE";
        QVERIFY(journal.commit(data, journal.generation()));
        source.lock();
        const auto vaultBytes = read(source.filePath());
        const auto reportBytes = read(journal.path());
        QVERIFY(!vaultBytes.isEmpty() && reportBytes.startsWith("KEEFIRPT"));

        Vault destination(restored.filePath("profile/credentials.keefi-vault"));
        QString reason;
        QVERIFY2(destination.restoreBackup(source.filePath(), password, &reason), qPrintable(reason));
        Store copy(destination);
        QVERIFY(copy.load());
        QVERIFY(copy.journal().days.isEmpty() && !QFile::exists(copy.path()));
        destination.lock();
        // A vault-only backup carries the ledger key. The report itself is
        // restored separately from the same closed profile.
        QVERIFY(QFile::copy(journal.path(), copy.path()));
#ifdef Q_OS_WIN
        // This newly restored test file must have the same owner as a production save.
        QVERIFY2(privateWindowsPath(copy.path(), true, &reason), qPrintable(reason));
#endif
        QVERIFY(destination.unlock(password));
        QVERIFY2(copy.load(&reason), qPrintable(reason));
        QVERIFY(copy.journal() == data);
        QCOMPARE(summarize(copy.journal().days.value(key)).profit, QString("50000"));
        QCOMPARE(read(copy.path()), reportBytes);
        QCOMPARE(read(source.filePath()), vaultBytes);
        QCOMPARE(read(journal.path()), reportBytes);
    }

    void passwordChangesKeepTheReportAndAnotherVaultCannotReadIt() {
        QTemporaryDir first, second;
        Vault owner(first.filePath("profile/credentials.keefi-vault"));
        Vault other(second.filePath("profile/credentials.keefi-vault"));
        QVERIFY(owner.create(password));
        QVERIFY(other.create(password));
        Store source(owner), destination(other);
        QVERIFY(source.load());
        QVERIFY(destination.load());
        auto journal = source.journal();
        const auto key = reviewKey(QDate(2026, 12, 26), PersonalScope);
        journal.reviews[key].memo = "PRIVATE_RECORD";
        journal.reviews[key].photo = "SYNTHETIC_PHOTO";
        QVERIFY(source.commit(journal, source.generation()));
        auto unrelated = destination.journal();
        unrelated.reviews[key].memo = "UNRELATED";
        QVERIFY(destination.commit(unrelated, destination.generation()));
        const auto bytes = read(source.path());
        const auto replacement = QStringLiteral("Changed entry synthetic! 2026");
        QVERIFY(owner.changePassword(password, replacement));
        owner.lock();
        QVERIFY(!owner.unlock(password));
        QVERIFY(owner.unlock(replacement));
        QVERIFY(source.load());
        QCOMPARE(source.journal().reviews[key].memo, QString("PRIVATE_RECORD"));
        QCOMPARE(source.journal().reviews[key].photo, QByteArray("SYNTHETIC_PHOTO"));
        QCOMPARE(read(source.path()), bytes);
        destination.clear();
        QFile foreign(destination.path());
        QVERIFY(foreign.open(QIODevice::WriteOnly));
        QCOMPARE(foreign.write(bytes), bytes.size());
        foreign.close();
        QString failure;
        QVERIFY(!destination.load(&failure));
        QVERIFY(!failure.isEmpty() && !destination.isOpen());
        QVERIFY(destination.journal().reviews.isEmpty());
        QVERIFY(!destination.commit(unrelated, destination.generation(), &failure));
        QCOMPARE(read(destination.path()), bytes);
    }
    void largeJournalsNeedOnlyTheirKeyInLockedMemory() {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/credentials.keefi-vault"));
        QVERIFY(vault.create(password));
        Store store(vault);
        QVERIFY(store.load());
        auto book = store.journal();
        const auto key = reviewKey(QDate(2026, 12, 26), PersonalScope);
        book.reviews[key].memo = "SYNTHETIC_LARGE_REVIEW";
        book.reviews[key].photo = QByteArray(4 * 1024 * 1024, 'x');
        // A process may lock far less memory than a journal with photos needs.
        rlimit usual{};
        QCOMPARE(::getrlimit(RLIMIT_MEMLOCK, &usual), 0);
        auto small = usual;
        small.rlim_cur = 512 * 1024;
        QCOMPARE(::setrlimit(RLIMIT_MEMLOCK, &small), 0);
        const auto restore = qScopeGuard([&] { ::setrlimit(RLIMIT_MEMLOCK, &usual); });
        bool limited = false;
        try {
            SecureBuffer large(2 * 1024 * 1024);
        } catch (const std::exception&) {
            limited = true;
        }
        if (!limited)
            QSKIP("This account may lock any amount of memory.");
        QString error;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        QVERIFY(vault.isUnlocked());
        store.clear();
        QVERIFY2(store.load(&error), qPrintable(error));
        QVERIFY(vault.isUnlocked());
        QVERIFY(store.journal() == book);
        QVERIFY(!read(store.path()).contains("SYNTHETIC_LARGE_REVIEW"));
#else
        QSKIP("RLIMIT_MEMLOCK is Unix-specific.");
#endif
    }
    void aFailedSaveKeepsTheRecordAndAForeignChangeIsReadAgain() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("profile/credentials.keefi-vault"));
        QVERIFY(vault.create(password));
        Store store(vault);
        QVERIFY(store.load());
        const auto key = reviewKey(QDate(2026, 12, 26), PersonalScope);
        const auto memo = [&] { return store.journal().reviews.value(key).memo; };
        auto book = store.journal();
        book.reviews[key].memo = "first";
        QString error;
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        const auto kept = read(store.path());
        book.reviews[key].memo = "second";
#ifdef Q_OS_UNIX
        QVERIFY(QFile::setPermissions(dir.filePath("profile"), QFile::ReadOwner | QFile::ExeOwner));
        const bool saved = store.commit(book, store.generation(), &error);
        QVERIFY(QFile::setPermissions(dir.filePath("profile"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(!saved);
        QVERIFY(!error.isEmpty());
        QVERIFY(vault.isUnlocked() && store.isOpen());
        QCOMPARE(read(store.path()), kept);
        QCOMPARE(memo(), QString("first"));
#endif
        QVERIFY2(store.commit(book, store.generation(), &error),
                 qPrintable(error)); // The same edit can be saved again.
        QCOMPARE(memo(), QString("second"));

        // Another copy of the profile puts an older revision back.
        QFile file(store.path());
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(kept), kept.size());
        file.close();
        book.reviews[key].memo = "third";
        QVERIFY(!store.commit(book, store.generation(), &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(read(store.path()), kept);
        QVERIFY(vault.isUnlocked());
        QSignalSpy changed(&store, &Store::changed);
        QVERIFY2(store.load(&error), qPrintable(error));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(memo(), QString("first"));
        QVERIFY2(store.commit(book, store.generation(), &error), qPrintable(error));
        QCOMPARE(memo(), QString("third"));
    }
    void spreadsheetsRoundTrip() {
        const auto source = synthetic();
        for (bool excel : {false, true}) {
            auto second = source;
            second.name = "2번 시트";
            const auto bytes = excel ? xlsxBytes({source, second}) : csvBytes(source);
            QVERIFY(!bytes.isEmpty());
            Workbook book;
            QString error;
            QVERIFY2(readWorkbook(bytes, excel, &book, &error), qPrintable(error));
            QCOMPARE(book.sheets.size(), excel ? 2 : 1);
            QCOMPARE(book.sheets.first().headers, source.headers);
            QCOMPARE(book.sheets.first().rows, source.rows);
            auto map = suggestMapping(book.sheets.first(), {});
            map.includesCosts = false;
            const auto first = previewImport(book.sheets.first(), map, {});
            QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
            QCOMPARE(first.ready, 1);
            QCOMPARE(first.candidate.trades.first().pnl, "-6");
            QCOMPARE(first.candidate.trades.first().columns["내 열"], "F-001");
            QCOMPARE(first.candidate.reviews.first().plan, "계획대로");
            auto edited = first.candidate;
            edited.reviews.first().memo = "직접 고친 복기";
            auto more = book.sheets.first();
            more.rows.append(more.rows.first());
            more.rows.last()[10] = "123";
            more.rows.append(more.rows.first());
            more.rows.last()[4] = "not a date";
            const auto again = previewImport(more, suggestMapping(more, edited), edited);
            QCOMPARE(again.ready, 0);
            QCOMPARE(again.duplicates, 1);
            QCOMPARE(again.conflicts, 1);
            QCOMPARE(again.unknown, 1);
            QVERIFY(again.candidate == edited);
            QCOMPARE(again.candidate.reviews.first().memo, "직접 고친 복기");
            auto ledger = previewImport(source, map, {}, {{"fake-1", {}, {}}});
            QCOMPARE(ledger.conflicts, 1);
            QCOMPARE(ledger.ready, 0);
            const auto exportSheet = exportTrades(edited.trades.values(), edited, false, true);
            QVERIFY(exportSheet.headers.contains("내 열"));
            QVERIFY(exportSheet.rows.first().contains("직접 고친 복기"));
            if (const auto dir = qEnvironmentVariable("KEEFI_REPORT_FIXTURES"); !dir.isEmpty())
                QVERIFY(saveWorkbook(QDir(dir).filePath(excel ? "example.xlsx" : "example.csv"), exportSheet, &error));
        }
    }
    void dailyOnlyAndNoConversion() {
        Sheet s;
        s.name = "합성 일간";
        s.headers = {"날짜", "일간손익", "메모", "컨디션"};
        s.rows = {{"2026-12-26", "12345", "일간 복기", "보통"}};
        auto first = previewImport(s, suggestMapping(s, {}), {});
        QCOMPARE(first.ready, 1);
        QVERIFY(first.candidate.trades.isEmpty());
        QCOMPARE(first.candidate.days.first().reportedPnl, "12345");
        QCOMPARE(first.candidate.reviews.first().memo, "일간 복기");
        QVERIFY(summarize(first.candidate.days.first()).profit.isEmpty());
        s.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금"};
        s.rows = {{"2026-12-26", "10000000", "10350000", "300000"}};
        auto mapping = suggestMapping(s, {});
        const auto complete = previewImport(s, mapping, {});
        QCOMPARE(summarize(complete.candidate.days.first()).profit, "50000");
        mapping.zone = "UTC";
        const auto different = previewImport(s, mapping, {});
        QVERIFY(summarize(different.candidate.days.first()).profit.isEmpty());
        QCOMPARE(parseTime("2026-12-25T15:00:00Z", seoul()), midnight(QDate(2026, 12, 26)));
        QCOMPARE(parseTime("2026-12-26 00:00", seoul()), midnight(QDate(2026, 12, 26)));
        QCOMPARE(parseTime("2026-02-30", seoul()), 0);
        QCOMPARE(parseTime("46023.5", seoul()), midnight(QDate(2026, 1, 1)) + 43200000);
    }
    void progressiveChecksRejectPartialResultsAndKeepDuplicatesAcrossChunks() {
        auto file = synthetic();
        for (int n = 1; n < 140; ++n) {
            auto row = file.rows.first();
            row.last() = "fake-serial-" + QString::number(n);
            file.rows.append(row);
        }
        file.rows.append(file.rows.first());
        auto changed = file.rows.first();
        changed[10] = "123";
        file.rows.append(changed);
        auto mapping = suggestMapping(file, {});
        ImportScan scan(file, mapping, {});
        QCOMPARE(scan.total(), 142);
        QCOMPARE(scan.processed(), 0);
        QVERIFY(!scan.advance(7));
        QVERIFY(scan.processed() > 0 && scan.processed() <= 7);
        const auto unfinished = scan.takeResult();
        QVERIFY(!unfinished.error.isEmpty());
        QVERIFY(unfinished.candidate.trades.isEmpty());
        while (!scan.advance(7))
            QVERIFY(scan.processed() < scan.total());
        QCOMPARE(scan.processed(), scan.total());
        const auto checked = scan.takeResult();
        QCOMPARE(checked.ready, 140);
        QCOMPARE(checked.duplicates, 1);
        QCOMPARE(checked.conflicts, 1);
        QCOMPARE(checked.candidate.trades.size(), 140);
        const auto all = previewImport(file, mapping, {});
        QVERIFY(all.candidate == checked.candidate);
        auto hidden = exportTrades(checked.candidate.trades.values(), checked.candidate, false, false);
        hidden.rows = hidden.rows.first(1);
        const auto ambiguous = previewImport(hidden, suggestMapping(hidden, {}), checked.candidate);
        QCOMPARE(ambiguous.conflicts, 1);
        QCOMPARE(ambiguous.ready, 0);
    }
    void sharedFilesWithoutIdsNeverDuplicateManualOrImportedTrades() {
        const auto source = synthetic();
        const auto first = previewImport(source, suggestMapping(source, {}), {});
        QCOMPARE(first.ready, 1);
        for (const bool spreadsheet : {false, true}) {
            auto existing = first.candidate;
            if (!spreadsheet) {
                auto manual = existing.trades.take(existing.trades.firstKey());
                manual.id = newId();
                manual.sourceId.clear();
                manual.alias = QStringLiteral("비공개 별칭");
                existing.reviews.clear();
                existing.reviews[manual.id].memo = QStringLiteral("내가 남긴 메모");
                existing.trades.insert(manual.id, manual);
            }
            const auto exported = exportTrades(existing.trades.values(), existing, false, false);
            QVERIFY(!exported.headers.contains("원본 ID"));
            const auto bytes = spreadsheet ? xlsxBytes({exported}) : csvBytes(exported);
            Workbook reopened;
            QString error;
            QVERIFY2(readWorkbook(bytes, spreadsheet, &reopened, &error), qPrintable(error));
            auto file = reopened.sheets.first();
            const auto mapping = suggestMapping(file, existing);
            auto result = previewImport(file, mapping, existing);
            QCOMPARE(result.ready, 0);
            QCOMPARE(result.duplicates, 1);
            QVERIFY(result.candidate == existing);
            file.rows.first()[file.headers.indexOf("손익")] = "-100";
            result = previewImport(file, mapping, existing);
            QCOMPARE(result.conflicts, 1);
            QCOMPARE(result.ready, 0);
            QVERIFY(result.candidate == existing);
        }
        auto other = source;
        other.rows.first().last() = "fake-2";
        QCOMPARE(previewImport(other, suggestMapping(other, first.candidate), first.candidate).ready, 1);
    }
    void splitExcelDateTimeSmallAmountsAndForeignCosts() {
        Sheet file;
        file.headers = {"거래소", "시장",   "종목", "방향", "날짜",        "진입 시각", "종료 시각", "수량",
                        "진입가", "종료가", "비용", "손익", "수수료 통화", "통화",      "원본 ID"};
        file.rows = {{"가상 거래소", "현물", "ABC", "매수", "46023", "0", "0.5", "1E-8", "1.234567890123456e+4", "2e4",
                      "0.5", "-4", "KRW", "KRW", "fake-num"}};
        const auto mapping = suggestMapping(file, {});
        QCOMPARE(mapping.fields[12], QString("costCurrency"));
        const auto preview = previewImport(file, mapping, {});
        QCOMPARE(preview.ready, 1);
        const auto trade = preview.candidate.trades.first();
        QCOMPARE(trade.opened, midnight(QDate(2026, 1, 1)));
        QCOMPARE(trade.closed - trade.opened, 43200000);
        QCOMPARE(trade.entryPrice, QString("12345.67890123456"));
        QCOMPARE(trade.exitPrice, QString("20000"));
        QCOMPARE(trade.quantity, QString("0.00000001"));
        file.rows[0][12] = "USDT";
        const auto foreign = previewImport(file, mapping, {});
        QCOMPARE(foreign.unknown, 1);
        QCOMPARE(foreign.ready, 0);
        QVERIFY(foreign.rows.first().reason.contains("비용 통화"));
        file.rows[0][12] = "KRW";
        file.rows[0][7] = "1E-99999";
        QCOMPARE(previewImport(file, mapping, {}).unknown, 1);
        const QTimeZone ny("America/New_York");
        if (ny.isValid()) {
            QCOMPARE(parseTime("2026-03-08 02:15", ny), 0);
            QCOMPARE(parseTime("2026-11-01 01:30", ny), 0);
            QVERIFY(parseTime("2026-11-01T01:30:00-04:00", ny) > 0);
        }
    }
    void numbersAndTimesAreReadExactlyOrRefused() {
        const auto lastMoment = midnight(QDate(2026, 12, 27)) - 1;
        QCOMPARE(parseTime("20261226", seoul()), midnight(QDate(2026, 12, 26)));
        QCOMPARE(parseTime("2026-1-5 9:05", seoul()), midnight(QDate(2026, 1, 5)) + 545 * 60000LL);
        // Rounding microseconds up would move the row into the next day.
        for (const auto& text : {"2026-12-26 23:59:59.999999", "2026-12-26T14:59:59.999999Z",
                                 "2026-12-26T23:59:59.9999+09:00", "2026.12.26 23:59:59.999"})
            QCOMPARE(parseTime(text, seoul()), lastMoment);
        const auto afternoon = midnight(QDate(2026, 12, 26)) + (15 * 60 + 5) * 60000LL;
        for (const auto& text : {"2026. 12. 26 오후 3:05", "2026. 12. 26. 오후 3:05:00", "2026년 12월 26일 15:05",
                                 "2026-12-26 오후 03:05", "2026.12.26  15:05"})
            QCOMPARE(parseTime(text, seoul()), afternoon);
        QCOMPARE(parseTime("2026. 12. 26.", seoul()), midnight(QDate(2026, 12, 26)));
        QCOMPARE(parseTime("2026-12-26 오전 12:00", seoul()), midnight(QDate(2026, 12, 26)));
        QCOMPARE(parseTime("2026-12-26 오후 12:30", seoul()), midnight(QDate(2026, 12, 26)) + 750 * 60000LL);
        for (const auto& text : {"2026-12-26 오후 13:05", "2026-12-26 오전 0:05", "2026. 12-26", "2026년 26일"})
            QCOMPARE(parseTime(text, seoul()), 0);
        for (const auto& text : {"2026125", "2026-12/26", "2026-12-26 24:00", "2026-12-26 9", "12/26/2026", "-1"})
            QCOMPARE(parseTime(text, seoul()), 0);
        // Nor may the last fraction of a day that a spreadsheet stores.
        bool dayOnly = true;
        QCOMPARE(parseTime("46382.999999999", seoul(), false, &dayOnly), lastMoment);
        QVERIFY(!dayOnly);
        QCOMPARE(parseTime("46383", seoul(), false, &dayOnly), lastMoment + 1);
        QVERIFY(dayOnly);
        Sheet late;
        late.headers = {"날짜", "진입 시각", "종목", "방향"};
        late.rows = {{"46382", "0.999999999", "ABC", "매수"}, {"46382", "46382.999999999", "DEF", "매수"}};
        const auto night = previewImport(late, suggestMapping(late, {}), {});
        QCOMPARE(night.ready, 2);
        QCOMPARE(night.dateOnly, 0);
        for (const auto& trade : night.candidate.trades)
            QCOMPARE(trade.opened, lastMoment);

        Sheet file;
        file.headers = {"날짜", "일간손익"};
        const QList<std::pair<QString, QString>> amounts{{"(1,000)", "-1000"},
                                                         {"(1,000원)", "-1000"},
                                                         {"(1,000) 원", "-1000"},
                                                         {"-1,234.50", "-1234.5"},
                                                         {"12,345원", "12345"},
                                                         {"+7", "7"},
                                                         {"(-5)", {}},
                                                         {"1,00", {}},
                                                         {"12,34,567", {}},
                                                         {"5%", {}},
                                                         {"원", {}},
                                                         {"1 000", {}},
                                                         {"₩1,000", "1000"},
                                                         {"-₩1,000", "-1000"},
                                                         {"₩-1,000", "-1000"},
                                                         {"(₩1,000)", "-1000"},
                                                         {"−1,000", "-1000"},
                                                         {"-₩-1,000", {}},
                                                         {"$1,000", {}}};
        for (const auto& [source, value] : amounts) {
            file.rows = {{"2026-12-26", source}};
            const auto result = previewImport(file, suggestMapping(file, {}), {});
            QCOMPARE(result.ready, value.isEmpty() ? 0 : 1);
            QCOMPARE(result.unknown, value.isEmpty() ? 1 : 0);
            if (!value.isEmpty())
                QCOMPARE(result.candidate.days.first().reportedPnl, value);
        }
        for (const auto* code : {"W", "1INCH", "USDT", "KRW"})
            QVERIFY2(validCurrency(code), code);
        for (const auto* code : {"", "usdt", "BTC\n", "A B", "ABCDEFGHIJKLMNOPQ"})
            QVERIFY2(!validCurrency(code), code);
    }
    void anAmountMarkedInWonIsNoOtherCurrency() {
        Sheet file;
        file.headers = {"날짜", "종목", "방향", "수량", "비용", "비용 통화", "손익", "통화"};
        const auto refusal = [&](const QString& quantity, const QString& cost, const QString& unit,
                                 const QString& profit, const QString& currency) {
            file.rows = {{"2026-12-26", "ABC", "매수", quantity, cost, unit, profit, currency}};
            const auto result = previewImport(file, suggestMapping(file, {}), {});
            return result.ready ? QString() : result.rows.value(0).reason;
        };
        QCOMPARE(refusal("1", "₩1,000", "", "5,000원", "KRW"), QString());
        QCOMPARE(refusal("1", "1,000원", "KRW", "(5,000원)", ""), QString());
        QCOMPARE(refusal("1", "0원", "", "5", "USDT"), QString()); // Nothing was paid, in whatever currency.
        QVERIFY(refusal("1", "1", "", "5,000원", "USDT").contains("손익에 원화 표시가 있는데 통화(USDT)"));
        QVERIFY(refusal("1", "1", "", "(₩5,000)", "USDT").contains("손익에 원화 표시"));
        QVERIFY(refusal("1", "₩1,000", "", "5", "USDT").contains("비용 통화가 달라요"));
        QVERIFY(refusal("1", "₩1,000", "USDT", "5", "USDT").contains("비용에 원화 표시"));
        QVERIFY(refusal("1", "₩1,000", "BNB", "5", "KRW").contains("비용에 원화 표시"));
        QVERIFY(refusal("1,000원", "1", "", "5", "KRW").contains("수량에 숫자만"));

        // The currency of the whole file counts where a row names none.
        Sheet days;
        days.headers = {"날짜", "손익"};
        days.rows = {{"2026-12-26", "5,000원"}};
        auto mapping = suggestMapping(days, {});
        QCOMPARE(previewImport(days, mapping, {}).ready, 1);
        mapping.currency = "USDT";
        QCOMPARE(previewImport(days, mapping, {}).unknown, 1);

        // An execution has a place for the currency of its fee.
        Sheet fills;
        fills.headers = {"거래소", "종목", "방향", "체결 시각", "체결가", "수량", "수수료", "통화", "체결 ID"};
        fills.rows = {{"가상", "ABCUSDT", "매수", "2026-12-26 10:00", "100", "1", "150원", "USDT", "1"}};
        const auto bought = previewImport(fills, suggestMapping(fills, {}), {});
        QCOMPARE(bought.ready, 1);
        QCOMPARE(bought.candidate.events.first().cost, QString("150"));
        QCOMPARE(bought.candidate.events.first().costCurrency, QString("KRW"));
        fills.rows[0][4] = "100원";
        QCOMPARE(previewImport(fills, suggestMapping(fills, {}), {}).unknown, 1);
    }
    static Sheet datedDiary() {
        Sheet s;
        s.name = "합성 일지";
        s.headers = {"날짜", "종목", "방향", "수량", "진입가", "종료가", "손익", "메모"};
        s.rows = {QStringList{"2026-12-26", "BTC", "매수", "1", "100", "110", "10", "첫 매매"},
                  QStringList{"2026-12-26", "BTC", "매수", "1", "100", "90", "-10", "둘째 매매"},
                  QStringList{"2026-12-26", "BTC", "매수", "1", "100", "90", "-10", "금액이 같은 매매"},
                  QStringList{"2026-12-27", "ETH", "숏", "", "", "", "4", ""}};
        return s;
    }
    void aDateWithoutAClockIsNeverReadAsAnHour() {
        const auto diary = datedDiary();
        const auto mapping = suggestMapping(diary, {});
        const auto preview = previewImport(diary, mapping, {});
        QVERIFY2(preview.error.isEmpty(), qPrintable(preview.error));
        QCOMPARE(preview.ready, 4);
        QCOMPARE(preview.dateOnly, 4);
        const auto& book = preview.candidate;
        QCOMPARE(book.trades.size(), 4);
        QCOMPARE(book.reviews.size(), 3);
        const auto day = midnight(QDate(2026, 12, 26));
        const auto first = book.trades.value(preview.rows.first().key);
        QVERIFY(first.openedDay && first.closedDay);
        QCOMPARE(first.opened, day);
        QCOMPARE(first.closed, day);
        QVERIFY(tradeDescription(first).contains("보유 시각 미기재"));
        QVERIFY(!tradeDescription(first).contains("00:00"));

        const auto trades = projectTrades(book);
        const auto all = statistics(trades, book, PersonalScope, "KRW", day, day + 2 * 86400000LL);
        QCOMPARE(all.completed.count, 4);
        QCOMPARE(all.completed.total, QString("-6"));
        QCOMPARE(all.dailyRealized.value(QDate(2026, 12, 26)), QString("-10"));
        QCOMPARE(all.dailyRealized.value(QDate(2026, 12, 27)), QString("4"));
        for (const auto& group : {"entryHour", "realizationHour"})
            QCOMPARE(all.groups.value(group).keys(), QStringList{"시각 미기재"});
        QVERIFY(all.exclusions.isEmpty());
        // The night of that date has no claim on trades that name no hour.
        for (const auto from : {day, day + 20 * 3600000LL}) {
            const auto band = statistics(trades, book, PersonalScope, "KRW", from, from + 3 * 3600000LL);
            QCOMPARE(band.entered.count + band.exited.count + band.completed.count, 0);
            QCOMPARE(band.exclusions.value("시각 미기재"), 3);
        }

        QString error;
        Journal restored;
        const auto stored = encodeJournal(book);
        QVERIFY2(decodeJournal(stored, &restored, &error), qPrintable(error));
        QVERIFY(restored == book);
        // A journal written before the marks existed keeps its exact times.
        auto older = stored;
        auto rows = older["trades"].toObject();
        for (auto it = rows.begin(); it != rows.end(); ++it) {
            auto row = it.value().toObject();
            row.remove("openedDay");
            row.remove("closedDay");
            it.value() = row;
        }
        older["trades"] = rows;
        QVERIFY2(decodeJournal(older, &restored, &error), qPrintable(error));
        QVERIFY(!restored.trades.first().openedDay && !restored.trades.first().closedDay);
        auto wrong = first;
        wrong.opened += 3600000;
        QVERIFY(!validTrade(wrong));
        wrong.openedDay = false; // Entered at 01:00, closed at some time of the same date.
        QVERIFY(validTrade(wrong));
        wrong.opened += 86400000;
        QVERIFY(!validTrade(wrong));
    }
    void theLastStepOfACheckIsDividedToo() {
        // Every amount of a diary without times was corrected, so no row has an answer before the last one is read.
        constexpr int Rows = 3000, Step = 32;
        Sheet diary;
        diary.headers = {"날짜", "종목", "방향", "손익"};
        for (int i = 0; i < Rows; ++i)
            diary.rows.append(QStringList{"2026-12-26", "TEST", "매수", QString::number(10 + i)});
        const auto mapping = suggestMapping(diary, {});
        const auto book = previewImport(diary, mapping, {}).candidate;
        QCOMPARE(book.trades.size(), Rows);
        for (int i = 0; i < Rows; ++i)
            diary.rows[i][3] = QString::number(100000 + i);
        QElapsedTimer timer;
        timer.start();
        ImportScan scan(diary, mapping, book);
        int calls = 1;
        for (int before = 0; !scan.advance(Step); before = scan.processed(), ++calls) {
            QVERIFY(scan.processed() - before <= Step);
            QVERIFY(scan.processed() < scan.total());
        }
        QVERIFY(calls >= 2 * Rows / Step); // Once to read a row, once to answer it.
        QVERIFY2(timer.elapsed() < 20000, qPrintable(QString::number(timer.elapsed())));
        const auto result = scan.takeResult();
        QCOMPARE(result.conflicts, Rows);
        QVERIFY(result.candidate.trades == book.trades);

        // Executions are grouped one instrument at a time beside the trades that are recorded as a whole.
        constexpr int Instruments = 40;
        Sheet whole, fills;
        whole.headers = {"거래소", "종목",   "방향",   "진입 시각", "종료 시각",
                         "수량",   "진입가", "종료가", "비용",      "손익"};
        fills.headers = {"거래소", "종목", "방향", "체결 시각", "체결가", "수량", "수수료", "실현손익", "체결 ID"};
        const QString from("2026-12-26 10:00:00"), until("2026-12-26 11:00:00");
        for (int i = 0; i < Instruments; ++i) {
            const auto name = QString("TEST%1").arg(i);
            whole.rows.append(QStringList{"가상", name, "매수", from, until, "1", "100", "110", "0", "10"});
            fills.rows.append(QStringList{"가상", name, "매수", from, "100", "1", "0", "0", "a" + name});
            fills.rows.append(QStringList{"가상", name, "매도", until, "110", "1", "0", "10", "b" + name});
        }
        const auto recorded = previewImport(whole, suggestMapping(whole, {}), {}).candidate;
        QCOMPARE(recorded.trades.size(), Instruments);
        ImportScan check(fills, suggestMapping(fills, {}), recorded);
        for (calls = 1; !check.advance(1); ++calls) {
        }
        QCOMPARE(calls, 3 * Instruments); // Two executions to read and one instrument to group.
        QCOMPARE(check.takeResult().duplicates, 2 * Instruments);

        // Neither does a long journal hold up a short file before its first row is read.
        constexpr int Recorded = 30000;
        QList<Trade> held;
        auto trade = recorded.trades.first();
        for (int i = 0; i < Recorded; ++i) {
            trade.id = idFor("trade", {QString::number(i)});
            trade.symbol = QString("OLD%1").arg(i % 200);
            trade.opened += 60000;
            trade.closed += 60000;
            held.append(trade);
        }
        Sheet one;
        one.headers = whole.headers;
        one.rows = {whole.rows.first()};
        ImportScan small(one, suggestMapping(one, {}), {}, {}, &held);
        for (calls = 0; !small.advance(Step); ++calls)
            QCOMPARE(small.processed(), 0);
        QVERIFY(calls > 1);
        QCOMPARE(small.takeResult().ready, 1);
    }
    void aDiaryWithoutTimesCanGrowAndBeCorrectedSafely() {
        const auto diary = datedDiary();
        const auto mapping = suggestMapping(diary, {});
        const auto first = previewImport(diary, mapping, {});
        const auto& book = first.candidate;
        const auto counts = [](const ImportPreview& p) {
            return QList<int>{p.ready, p.duplicates, p.conflicts, p.unknown};
        };
        QCOMPARE(counts(previewImport(diary, mapping, book)), QList<int>({0, 4, 0, 0}));

        // The newest trade is often written on top.
        auto grown = diary;
        grown.rows.prepend(QStringList{"2026-12-26", "BTC", "매수", "2", "100", "105", "10", "새 매매"});
        auto next = previewImport(grown, mapping, book);
        QCOMPARE(counts(next), QList<int>({1, 4, 0, 0}));
        QCOMPARE(next.rows.first().status, ImportRow::Status::Ready);
        QCOMPARE(next.candidate.reviews.value(next.rows.first().key).memo, QString("새 매매"));
        QCOMPARE(next.dateOnly, 1);

        // A corrected amount must not be added beside the earlier one.
        auto corrected = diary;
        corrected.rows[0][6] = "12";
        next = previewImport(corrected, mapping, book);
        QCOMPARE(counts(next), QList<int>({0, 3, 1, 0}));
        QVERIFY(next.rows.first().reason.contains("진입 시각이나 서로 다른 계좌 별칭"));
        QVERIFY(next.candidate.trades == book.trades);

        // An account name or a source number settles what the date cannot.
        auto named = corrected;
        named.headers.append("원본 ID");
        for (int i = 0; i < named.rows.size(); ++i)
            named.rows[i].append(QString("row-%1").arg(i));
        next = previewImport(named, suggestMapping(named, {}), {});
        QCOMPARE(counts(next), QList<int>({4, 0, 0, 0}));
        QCOMPARE(counts(previewImport(named, suggestMapping(named, {}), next.candidate)), QList<int>({0, 4, 0, 0}));
        // One source number twice in the file is still one trade.
        for (const auto& amount : {"10", "11"}) {
            auto twice = named;
            twice.rows.prepend(QStringList{"2026-12-26", "BTC", "매수", "2", "100", "105", "10", "", "row-9"});
            twice.rows.prepend(twice.rows.first());
            twice.rows[1][6] = amount;
            twice.rows[2][6] = "10"; // As it stands in the journal.
            next = previewImport(twice, suggestMapping(twice, {}), book);
            const bool repeated = twice.rows.at(0) == twice.rows.at(1);
            QCOMPARE(counts(next), repeated ? QList<int>({1, 5, 0, 0}) : QList<int>({1, 4, 1, 0}));
            QCOMPARE(next.candidate.trades.value(next.rows.first().key).pnl, QString("10"));
            QCOMPARE(next.candidate.trades.size(), 5);
        }
        auto accounts = diary;
        accounts.headers.append("계좌 별칭");
        for (auto& row : accounts.rows)
            row.append("FAKE_A");
        const auto accountA = previewImport(accounts, suggestMapping(accounts, {}), {});
        for (auto& row : accounts.rows)
            row[8] = "FAKE_B", row[6] = "1";
        QCOMPARE(counts(previewImport(accounts, suggestMapping(accounts, {}), accountA.candidate)),
                 QList<int>({4, 0, 0, 0}));

        // The hour may be added by hand later. The diary still names that trade.
        auto edited = book;
        auto& trade = edited.trades[first.rows.first().key];
        trade.opened += 14 * 3600000LL;
        trade.closed = trade.opened + 60000;
        trade.openedDay = trade.closedDay = false;
        QCOMPARE(counts(previewImport(diary, mapping, edited)), QList<int>({0, 4, 0, 0}));
        trade.pnl = "11";
        next = previewImport(diary, mapping, edited);
        QCOMPARE(counts(next), QList<int>({0, 3, 1, 0}));
        QVERIFY(next.candidate.trades == edited.trades);

        const auto shared = exportTrades(projectTrades(book), book, false, true);
        QCOMPARE(shared.rows.first().at(5), QString("2026-12-27"));
        QCOMPARE(shared.rows.first().at(6), QString("2026-12-27"));
        const auto exported = suggestMapping(shared, {});
        QCOMPARE(counts(previewImport(shared, exported, book)), QList<int>({0, 4, 0, 0}));
        next = previewImport(shared, exported, {});
        QCOMPARE(counts(next), QList<int>({4, 0, 0, 0}));
        QCOMPARE(next.dateOnly, 4);

        Sheet exact;
        exact.headers = {"진입 시각", "종료 시각", "종목", "방향", "손익"};
        exact.rows = {QStringList{"2026-12-27 09:00", "2026-12-27 10:00", "ETH", "숏", "4"},
                      QStringList{"2026-12-27 11:00", "2026-12-27 12:00", "ETH", "숏", "5"}};
        next = previewImport(exact, suggestMapping(exact, {}), book);
        QCOMPARE(counts(next), QList<int>({1, 0, 1, 0}));
        QVERIFY(next.rows.first().reason.contains("시각 없이"));
        std::reverse(exact.rows.begin(), exact.rows.end());
        next = previewImport(exact, suggestMapping(exact, {}), book);
        QCOMPARE(counts(next), QList<int>({1, 0, 1, 0}));
        QCOMPARE(next.rows.first().status, ImportRow::Status::Ready);

        // The clock and the amount are corrected together. Nothing names the
        // earlier record then, so the row is not added beside it.
        exact.rows = {QStringList{"2026-12-27 09:00", "2026-12-27 10:00", "ETH", "숏", "6"}};
        next = previewImport(exact, suggestMapping(exact, {}), book);
        QCOMPARE(counts(next), QList<int>({0, 0, 1, 0}));
        QVERIFY2(next.rows.first().reason.contains("시각을 적거나 지운 뒤"), qPrintable(next.rows.first().reason));
        QVERIFY(next.candidate.trades == book.trades);
        // A trade that the journal knows with its clock stays the same trade.
        auto both = book;
        auto known = previewImport(exact, suggestMapping(exact, {}), {}).candidate.trades.first();
        known.id = newId();
        both.trades.insert(known.id, known);
        QCOMPARE(counts(previewImport(exact, suggestMapping(exact, {}), both)), QList<int>({0, 1, 0, 0}));
    }
    void equalRowsWithoutAClockAreMatchedOneToOne() {
        Sheet diary;
        diary.headers = {"날짜", "종목", "방향", "수량", "진입가", "종료가", "손익"};
        const QStringList row{"2026-12-26", "BTC", "매수", "1", "100", "110", "10"};
        diary.rows = {row, row};
        const auto mapping = suggestMapping(diary, {});
        const auto counts = [](const ImportPreview& p) {
            return QList<int>{p.ready, p.duplicates, p.conflicts, p.unknown};
        };
        const auto both = previewImport(diary, mapping, {});
        QCOMPARE(counts(both), QList<int>({2, 0, 0, 0}));
        for (const auto& deleted : both.rows) {
            auto book = both.candidate;
            QVERIFY(removeTrade(book, book.trades.value(deleted.key)));
            // One of the two rows is that trade. The other one is new again.
            auto next = previewImport(diary, mapping, book);
            QCOMPARE(counts(next), QList<int>({1, 1, 0, 0}));
            QCOMPARE(next.candidate.trades.size(), 2);
            QCOMPARE(counts(previewImport(diary, mapping, next.candidate)), QList<int>({0, 2, 0, 0}));
            auto grown = diary;
            grown.rows = {row, row, row};
            grown.rows.last().last() = "20";
            next = previewImport(grown, mapping, next.candidate);
            QCOMPARE(counts(next), QList<int>({1, 2, 0, 0}));
        }
    }
    void aZeroResultWithoutAnExitIsNoClosedTrade() {
        Sheet diary;
        diary.headers = {"날짜", "종목", "방향", "진입가", "종료가", "손익"};
        diary.rows = {QStringList{"2026-12-26", "BTC", "매수", "100", "", "0"},
                      QStringList{"2026-12-26", "BTC", "매수", "100", "100", "0"},
                      QStringList{"2026-12-26", "BTC", "매수", "100", "", ""}};
        const auto result = previewImport(diary, suggestMapping(diary, {}), {});
        QCOMPARE(result.rows.first().status, ImportRow::Status::Unknown);
        QVERIFY2(result.rows.first().reason.contains("보유 중"), qPrintable(result.rows.first().reason));
        QCOMPARE(result.ready, 2);
        QCOMPARE(result.candidate.trades.value(result.rows.at(1).key).closed, midnight(QDate(2026, 12, 26)));
        QCOMPARE(result.candidate.trades.value(result.rows.at(2).key).closed, 0);
    }
    void aMissingClockIsFilledOnlyWhereTheDateIsWritten() {
        const auto day = midnight(QDate(2026, 12, 26));
        Sheet half;
        half.headers = {"날짜", "진입 시각", "종목", "방향", "손익"};
        half.rows = {QStringList{"2026-12-26", "09:30", "BTC", "매수", "5"},
                     QStringList{"2026-12-26", "10:30", "BTC", "매수", ""}};
        auto result = previewImport(half, suggestMapping(half, {}), {});
        QCOMPARE(result.ready, 2);
        QCOMPARE(result.dateOnly, 1);
        const auto trade = result.candidate.trades.value(result.rows.first().key);
        QCOMPARE(trade.opened, day + 570 * 60000LL);
        QVERIFY(!trade.openedDay && trade.closedDay);
        QCOMPARE(trade.closed, day);
        QCOMPARE(result.candidate.trades.value(result.rows.last().key).closed, 0);
        const auto band = statistics(projectTrades(result.candidate), result.candidate, PersonalScope, "KRW",
                                     day + 9 * 3600000LL, day + 10 * 3600000LL);
        QCOMPARE(band.entered.total, QString("5"));
        QCOMPARE(band.exited.count, 0);
        QCOMPARE(band.exclusions.value("시각 미기재"), 1);

        // An empty closing cell may mean that the trade is still open.
        Sheet open;
        open.headers = {"날짜", "종료 시각", "종목", "방향", "손익"};
        open.rows = {QStringList{"2026-12-26", "", "BTC", "매수", "5"},
                     QStringList{"2026-12-26", "2026-12-25", "BTC", "매수", "5"},
                     QStringList{"2026-12-26", "2026-12-28", "BTC", "매수", "5"}};
        result = previewImport(open, suggestMapping(open, {}), {});
        QCOMPARE(result.unknown, 2);
        QCOMPARE(result.ready, 1);
        QCOMPARE(result.candidate.trades.first().closed, midnight(QDate(2026, 12, 28)));

        // One price per row can also be a list of buys and sells.
        Sheet list;
        list.headers = {"날짜", "종목", "구분", "단가", "수량", "손익"};
        list.rows = {QStringList{"2026-12-26", "BTC", "매도", "110", "1", "10"}};
        auto mapping = suggestMapping(list, {});
        for (const auto& profit : {"10", ""}) { // A sale without a result is no open short either.
            list.rows.first().last() = profit;
            result = previewImport(list, mapping, {});
            QVERIFY(result.rows.isEmpty());
            QVERIFY(result.error.contains("체결 시각") && result.error.contains("종료가"));
        }
        list.rows.first().last() = "10";
        mapping.fields[3] = "exit";
        QCOMPARE(previewImport(list, mapping, {}).ready, 1);
        mapping = suggestMapping(list, {});
        mapping.fields[0] = "filled"; // Every absent column is named at once.
        QVERIFY(previewImport(list, mapping, {}).error.contains("거래소’, ‘원본 ID"));
        Sheet fills;
        fills.headers = {"체결일시", "거래소", "종목", "방향", "체결가", "수량", "원본 ID"};
        fills.rows = {QStringList{"2026-12-26", "가상", "BTC", "매수", "100", "1", "1"}};
        result = previewImport(fills, suggestMapping(fills, {}), {});
        QCOMPARE(result.unknown, 1);
        QVERIFY(result.rows.first().reason.contains("날짜와 시각"));

        // The date stays as written, whatever zone the clock times are in.
        auto diary = datedDiary();
        mapping = suggestMapping(diary, {});
        mapping.zone = "America/New_York";
        result = previewImport(diary, mapping, {});
        QCOMPARE(result.ready, 4);
        QCOMPARE(result.candidate.trades.value(result.rows.first().key).opened, day);
        bool dayOnly = false;
        for (const auto& text : {"2026-12-26", "2026. 12. 26.", "20261226", "46382"}) {
            QCOMPARE(parseTime(text, seoul(), false, &dayOnly), day);
            QVERIFY2(dayOnly, text);
        }
        for (const auto& text : {"2026-12-26 00:00", "46382.5", "2026-12-26T00:00:00+09:00", "1798210800"}) {
            QVERIFY(parseTime(text, seoul(), false, &dayOnly) >= day);
            QVERIFY2(!dayOnly, text);
        }
    }
    void columnTitlesOfAStockDiaryNameTheDirection() {
        Sheet diary;
        diary.headers = {"매수일", "종목명",   "매수가", "수량", "매도일",
                         "매도가", "실현손익", "수익률", "비고", "복기"};
        diary.rows = {
            QStringList{"2026-12-21", "가상전자", "70,000", "10", "2026-12-26", "72,000", "20,000", "2.9%", "분할 매도",
                        "기다렸다"},
            QStringList{"2026-12-26", "가상화학", "50,000", "2", "", "", "", "", "", ""},
            QStringList{"2026-12-26", "가상화학", "50,000", "2", "2026-12-24", "51,000", "2,000", "", "", ""}};
        auto mapping = suggestMapping(diary, {});
        QCOMPARE(mapping.fields, QStringList({"opened", "symbol", "entry", "quantity", "closed", "exit", "pnl", "extra",
                                              "memo", "extra"}));
        auto result = previewImport(diary, mapping, {});
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QCOMPARE(result.side, QString("BUY"));
        QCOMPARE(result.ready, 2);
        QCOMPARE(result.unknown, 1); // Sold before it was bought.
        const auto& book = result.candidate;
        const auto sold = book.trades.value(result.rows.first().key);
        QCOMPARE(sold.side, QString("BUY"));
        QCOMPARE(sold.opened, midnight(QDate(2026, 12, 21)));
        QCOMPARE(sold.closed, midnight(QDate(2026, 12, 26)));
        QCOMPARE(sold.pnl, QString("20000"));
        QCOMPARE(sold.columns.value("복기"), QString("기다렸다"));
        QCOMPARE(linkedReview(book, sold).memo, QString("분할 매도"));
        QCOMPARE(book.trades.value(result.rows.at(1).key).closed, 0);
        QCOMPARE(previewImport(diary, mapping, book).duplicates, 2);
        const auto shared = exportTrades(projectTrades(book), book, false, false);
        QCOMPARE(previewImport(shared, suggestMapping(shared, {}), book).duplicates, 2);

        // Selling first is a short trade. Neutral or mixed titles say nothing.
        mapping.fields = {"closed", "symbol", "exit", "quantity", "opened", "entry", "pnl", "extra", "memo", "extra"};
        diary.rows = {QStringList{"2026-12-26", "가상전자", "70", "1", "2026-12-21", "72", "2", "", "", ""}};
        result = previewImport(diary, mapping, {});
        QCOMPARE(result.ready, 1);
        QCOMPARE(result.candidate.trades.first().side, QString("SELL"));
        for (const auto& titles :
             {QStringList{"진입일", "종목", "진입가", "수량", "청산일", "청산가", "손익"},
              QStringList{"매수·매도일", "종목", "진입가", "수량", "청산일", "청산가", "손익"},
              QStringList{"매수일", "종목", "매도가", "수량", "청산일", "청산가", "손익"},
              QStringList{"진입일", "종목", "진입가", "수량", "공매도 청산일", "공매도 청산가", "손익"},
              QStringList{"진입일", "종목", "진입가", "수량", "매수 청산일", "매수 청산가", "손익"},
              QStringList{"진입일", "종목", "진입가", "수량", "매도일", "매도가", "손익"},
              QStringList{"Date", "Symbol", "Oversold Entry", "Size", "Exit Date", "Exit Price", "PnL"}}) {
            Sheet neutral;
            neutral.headers = titles;
            neutral.rows = {QStringList{"2026-12-26", "가상전자", "70", "1", "2026-12-26", "72", "2"}};
            ImportMapping fields;
            fields.fields = {"opened", "symbol", "entry", "quantity", "closed", "exit", "pnl"};
            result = previewImport(neutral, fields, {});
            QVERIFY2(result.error.contains("‘방향’"), qPrintable(result.error));
            QVERIFY(result.side.isEmpty());
        }
        // A direction column always decides, also when one of its cells is empty.
        diary.headers[7] = "포지션";
        diary.rows = {QStringList{"2026-12-21", "가상전자", "70", "1", "2026-12-26", "72", "2", "롱", "", ""},
                      QStringList{"2026-12-21", "가상전자", "70", "1", "2026-12-26", "72", "2", "", "", ""}};
        result = previewImport(diary, suggestMapping(diary, {}), {});
        QCOMPARE(result.ready, 1);
        QCOMPARE(result.unknown, 1);
        QVERIFY(result.side.isEmpty());
    }
    void theDelimiterIsTheOneOfTheTable() {
        Workbook book;
        QString error;
        QVERIFY2(readWorkbook("날짜\t일간손익\t메모\r2026-12-26\t5\t가, 나\r", false, &book, &error),
                 qPrintable(error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "일간손익", "메모"}));
        QCOMPARE(book.sheets.first().rows, QList<QStringList>({{"2026-12-26", "5", "가, 나"}}));
        QVERIFY2(readWorkbook("날짜\t\"손익, 원\"\n2026-12-26\t5\n", false, &book, &error), qPrintable(error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "손익, 원"}));
        QVERIFY2(readWorkbook("날짜,메모\n2026-12-26,\"탭\t포함\"\n", false, &book, &error), qPrintable(error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "메모"}));
        QCOMPARE(book.sheets.first().rows.first().last(), QString("탭\t포함"));
        // Neither a title line nor the amounts of a table pasted from a spreadsheet decide.
        QVERIFY2(readWorkbook("2026년 매매일지 (BTC, ETH)\n날짜\t종목\t방향\t손익\n2026-12-26\tBTC\t매수\t10,000\n",
                              false, &book, &error),
                 qPrintable(error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "종목", "방향", "손익"}));
        QCOMPARE(book.sheets.first().rows, QList<QStringList>({{"2026-12-26", "BTC", "매수", "10,000"}}));
        QCOMPARE(book.sheets.first().leadingRows, 1);
        const QByteArray rows = "2026-12-26\tBTC\t매수\t10,000\n2026-12-27\tETH\t매도\t20,000\n";
        for (const auto& [above, titles] : QList<std::pair<QByteArray, QString>>{
                 {"2026년 매매일지 (BTC, ETH)\n총 손익: 30,000원\n", "날짜\t종목\t방향\t손익"},
                 {"2026년 매매일지 (BTC, ETH)\n", "날짜\t종목\t방향\t손익, 원"},
                 {"", "가\t나\t다\t라, 마"}}) {
            QVERIFY2(readWorkbook(above + titles.toUtf8() + "\n" + rows, false, &book, &error), qPrintable(error));
            QCOMPARE(book.sheets.first().headers, titles.split('\t'));
            QCOMPARE(book.sheets.first().rows.size(), 2);
            QCOMPARE(book.sheets.first().rows.last().last(), QString("20,000"));
        }
        QVERIFY(readWorkbook("일지, 12월\n원, 달러\n날짜\t손익\n26일\t1,000\n27일\t2,000\n", false, &book, &error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "손익"}));
        // A note may hold a tab in as many rows.
        QVERIFY(readWorkbook("날짜,손익,메모\n2026-12-26,1,가\t나\n2026-12-27,2,다\t라\n", false, &book, &error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "손익", "메모"}));
        QCOMPARE(book.sheets.first().rows.last(), QStringList({"2026-12-27", "2", "다\t라"}));
        // More titles in a summary with commas do not outweigh the records below it.
        const QByteArray records = "날짜\t손익\n2026-12-25\t3000\n2026-12-26\t7000\n";
        for (const auto& above :
             {"총 손익,수수료,순입금\n10000,200,0\n", "날짜,총 손익,수수료,순입금\n기간 전체,10000,200,0\n"})
            for (const auto& amount : {"3000", "3,000"}) {
                QVERIFY2(readWorkbook(above + QByteArray(records).replace("3000", amount), false, &book, &error),
                         qPrintable(error));
                QCOMPARE(book.sheets.size(), 1);
                QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "손익"}));
                QCOMPARE(book.sheets.first().leadingRows, 2);
                QCOMPARE(book.sheets.first().rows,
                         QList<QStringList>({{"2026-12-25", amount}, {"2026-12-26", "7000"}}));
            }
    }
    void everyTableOfASheetIsReadOnItsOwn() {
        const auto open = [](const QList<QStringList>& rows, bool spreadsheet) {
            QByteArray lines;
            for (const auto& row : rows)
                lines += row.join(',').toUtf8() + '\n';
            Workbook book;
            QString error;
            if (!readWorkbook(spreadsheet ? test::workbookWith({{"기록", rows}}) : lines, spreadsheet, &book, &error))
                qWarning("%s", qPrintable(error));
            return book.sheets;
        };
        const auto imported = [](const Sheet& sheet) { return previewImport(sheet, suggestMapping(sheet, {}), {}); };
        // Daily totals above the trades. A quantity must never become the profit of a day.
        const QStringList daily{"날짜", "손익"}, trades{"날짜", "수량", "종목", "방향", "손익", "합계", "12000"};
        const QList<QStringList> rows{daily,
                                      {"2026-12-20", "5000"},
                                      trades,
                                      {"2026-12-25", "3", "AAA", "매수", "7000"},
                                      {"2026-12-26", "4", "BBB", "매수", "5000"}};
        for (const bool spreadsheet : {true, false}) {
            const auto sheets = open(rows, spreadsheet);
            QCOMPARE(sheets.size(), 2);
            // The fullest table stands first, whatever its place on the sheet.
            const auto &full = sheets.first(), &small = sheets.last();
            QCOMPARE(full.headers, trades);
            QCOMPARE(small.headers, daily);
            QVERIFY(full.name.endsWith(" · 3행부터") && small.name.endsWith(" · 1행부터"));
            QCOMPARE(QList<int>({full.table, full.tables, small.table, small.tables}), QList<int>({0, 2, 1, 2}));
            QCOMPARE(QList<int>({full.leadingRows, small.leadingRows}), QList<int>({0, 0}));
            const auto result = imported(full);
            QCOMPARE(result.ready, 2);
            QCOMPARE(result.unknown, 0);
            QMap<QString, QString> profits;
            for (const auto& trade : result.candidate.trades)
                profits[trade.symbol] = trade.pnl;
            QCOMPARE(profits, (QMap<QString, QString>{{"AAA", "7000"}, {"BBB", "5000"}}));
            QCOMPARE(imported(small).candidate.days.first().reportedPnl, QString("5000"));
        }
        // The rest of the sheet still counts: titles above the first table, merged cells of the second.
        auto merged = rows;
        merged.prepend(QStringList{"2026년 매매일지"});
        merged[5][0].clear();
        merged.append(QStringList{"<mergeCells><mergeCell ref=\"A5:A6\"/></mergeCells>"});
        merged[4][0] = "2026-12-26";
        const auto sheets = open(merged, true);
        QCOMPARE(sheets.size(), 2);
        QCOMPARE(sheets.last().leadingRows, 1);
        QCOMPARE(imported(sheets.first()).ready, 2);
        QCOMPARE(imported(sheets.first()).candidate.trades.last().opened, midnight(QDate(2026, 12, 26)));

        // The same titles again, as above every month, go on with the table.
        const QStringList again{"거래일", "종목", "방향", "손익", "메모"};
        auto months = QList<QStringList>{{"날짜", "종목", "방향", "손익", "메모"},
                                         {"2026-11-26", "BTC", "매수", "1", "진입 시각"},
                                         again,
                                         {"2026-12-26", "BTC", "매수", "2", ""}};
        QCOMPARE(open(months, true).size(), 1);
        QCOMPARE(imported(open(months, true).first()).ready, 2);
        QCOMPARE(imported(open(months, true).first()).unknown, 1);
        // Neither notes in the words of titles nor titles without a record begin one.
        months[2] = {"", "진입 시각", "종료 시각", "", "손절가"};
        QCOMPARE(open(months, true).size(), 1);
        months[2] = {"2026-12-25", "진입 시각", "종료 시각", "0", "손절가"};
        QCOMPARE(open(months, true).size(), 1);
        months.append(QStringList{"진입 시각", "종료 시각", "종목", "방향", "손익"});
        QCOMPARE(open(months, true).size(), 1);
        // Such notes may also stand before the date of their record.
        const auto noted = open({{"종목", "이유", "메모", "진입 시각", "방향"},
                                 {"AAA", "종료 시각", "손절가", "2026-12-26", "매수"},
                                 {"BBB", "1차 지지", "", "2026-12-27", "매수"}},
                                true);
        QCOMPARE(noted.size(), 1);
        QCOMPARE(imported(noted.first()).ready, 2);
    }
    void aLongSheetIsReadToItsEndOrRefused() {
        // Tables of trades, each under titles of its own.
        const auto lines = [](const QList<int>& sizes) {
            QList<QStringList> rows;
            int number = 0;
            for (int i = 0; i < sizes.size(); ++i) {
                const auto day = dateKey(QDate(2024, 12, 1).addMonths(i));
                rows.append({"날짜", "종목", "방향", "손익", "원본 ID", i % 2 ? "메모" : "전략"});
                for (int row = 0; row < sizes.at(i); ++row)
                    rows.append({day, "AAA", "매수", "5", QString::number(++number), "분할"});
            }
            return rows;
        };
        struct Case {
            QList<int> sizes;
            bool fits, both = false; // As XLSX too, which takes much longer to read.
        };
        for (const auto& [sizes, fits, both] :
             {Case{QList<int>(25, 2000), true, true}, Case{{1, MaxRows, 30}, true}, Case{{MaxRows + 1}, false},
              Case{{MaxRows * 3 / 5, MaxRows * 3 / 5}, false, true}, Case{{5, MaxRows + 1500}, false}}) {
            const auto rows = lines(sizes);
            for (const bool spreadsheet : both ? QList<bool>{false, true} : QList<bool>{false}) {
                QByteArray bytes;
                if (spreadsheet)
                    bytes = test::workbookWith({{"긴 시트", rows}, {"요약", {{"날짜", "손익"}, {"2026-12-26", "7"}}}});
                else
                    for (const auto& row : rows)
                        bytes += row.join(',').toUtf8() + '\n';
                Workbook book;
                QString error;
                const bool read = readWorkbook(bytes, spreadsheet, &book, &error);
                if (!fits) {
                    // Nobody has to find out later that the last rows are missing.
                    QCOMPARE(read, spreadsheet);
                    QVERIFY2(spreadsheet ? book.sheets.size() == 1 && book.warning.contains("긴 시트")
                                         : error.contains("50,000행"),
                             qPrintable(error + book.warning));
                    continue;
                }
                QVERIFY2(read, qPrintable(error));
                QVERIFY(book.warning.isEmpty());
                if (spreadsheet)
                    book.sheets.removeLast();
                QList<int> found;
                int last = 0;
                for (const auto& sheet : std::as_const(book.sheets)) {
                    found << int(sheet.rows.size());
                    last = qMax(last, sheet.rows.last().at(4).toInt());
                }
                auto expected = sizes;
                std::sort(found.begin(), found.end());
                std::sort(expected.begin(), expected.end());
                QCOMPARE(found, expected);
                QCOMPARE(last, std::accumulate(sizes.cbegin(), sizes.cend(), 0));
            }
        }
        // Where the date is written only once, no row looks for the next one to the end of the file.
        QByteArray once("날짜,종목,방향,메모\n2026-12-01,AAA,매수,시작\n");
        for (int i = 1; i < MaxRows; ++i)
            once += ",AAA,매수,분할\n";
        Workbook book;
        QString error;
        QElapsedTimer timer;
        timer.start();
        QVERIFY2(readWorkbook(once, false, &book, &error), qPrintable(error));
        QCOMPARE(book.sheets.first().rows.size(), MaxRows);
        QVERIFY2(timer.elapsed() < 8000, qPrintable(QString::number(timer.elapsed())));
    }
    void aTableWithUnknownTitlesIsNotReadUnderTheOneAbove() {
        const auto open = [](const QList<QStringList>& rows, bool spreadsheet) {
            QByteArray lines;
            for (const auto& row : rows)
                lines += row.join(',').toUtf8() + '\n';
            Workbook book;
            QString error;
            if (!readWorkbook(spreadsheet ? test::workbookWith({{"기록", rows}}) : lines, spreadsheet, &book, &error))
                qWarning("%s", qPrintable(error));
            return book.sheets;
        };
        const auto imported = [](const Sheet& sheet) { return previewImport(sheet, suggestMapping(sheet, {}), {}); };
        const QStringList daily{"날짜", "손익", "메모"}, day{"2026-12-21", "8000", "무난함"};
        // Quantities, scores and the codes of stocks are no profit of a day, whatever their columns are called.
        const QList<QList<QStringList>> below{
            {{"매매일(한국시간)", "수량", "종목", "방향", "손익"}, {"2026-12-25", "2", "AAA", "매수", "3500"}},
            {{"언제", "수량", "종목", "방향", "손익"}, {"2026-12-25", "2", "AAA", "매수", "3500"}},
            {{"날짜", "기분", "체크리스트"}, {"2026-12-25", "3", "지킴"}},
            {{"종목코드", "수량", "평단"}, {"035720", "10", "45000"}},
            {{"언제", "점수", "느낌", "다짐"}, {"2026-12-25", "3", "좋음", "쉬자"}},
            {{"언제", "점수", "반성"}, {"2026-12-25", "3", "4"}},
            {{"언제", "종목", "매매 이유"}, {"2026-12-25", "AAA", "돌파"}},
            {{"언제", "수량", "종목", "방향", "종료 시각"}, {"2026-12-25", "2", "AAA", "매수", ""}},
            {{}, {"언제", "점수", "느낌"}, {"2026-12-25", "3", "좋음"}},
            // Fees, quantities and the value of the trades, also if only two titles head them.
            {{}, {"정산일", "수수료"}, {"2026-12-25", "850"}},
            {{"정산일", "수수료"}, {"2026-12-25", "850"}},
            {{}, {"체결일", "거래수량"}, {"2026-12-25", "2"}},
            {{"정산일", "평가 금액"}, {"2026-12-25", "900000"}},
            {{"체결일", "거래대금", "메모"}, {"2026-12-25", "810000", "원본"}},
            // The first days may have none.
            {{}, {"정산일", "수수료"}, {"2026-12-25", ""}, {"2026-12-26", "2100"}},
            {{"정산일", "수수료"}, {"2026-12-25", "-"}, {"2026-12-26", "없음"}, {"2026-12-27", "2100"}},
            {{}, {"체결일", "거래대금"}, {"2026-12-25", ""}, {"2026-12-26", "810000"}},
            // Units, also of another kind than above.
            {{"체결일", "거래대금(원)"}, {"2026-12-25", "810000"}},
            {{"체결일", "거래대금 [KRW]", "메모"}, {"2026-12-25", "810000", "원본"}},
            {{"정산일", "수수료 (단위: 천원)"}, {"2026-12-25", "850"}},
            {{"정산일", "수수료"}, {"", "(원)"}, {"2026-12-25", "850"}},
            {{"정산일", "손익(USDT)"}, {"2026-12-25", "52"}},
            {{"정산일", "손익(%)"}, {"2026-12-25", "3.5"}},
            // Something may be noted beside them.
            {{"정산일", "수수료"}, {"2026-12-25", "850", "삼성전자"}}};
        for (const auto& next : below)
            for (const bool spreadsheet : {true, false}) {
                auto rows = QList<QStringList>{daily, day} + next;
                for (auto& row : rows)
                    if (!spreadsheet && !row.isEmpty())
                        row.resize(5); // As a spreadsheet writes it.
                const auto sheets = open(rows, spreadsheet);
                const auto what = qPrintable(next.first().join('|') + next.last().join('|'));
                QVERIFY2(sheets.size() == 2, what);
                for (const auto& sheet : sheets) {
                    const auto result = imported(sheet);
                    for (const auto& kept : result.candidate.days)
                        QVERIFY2(kept.date == QDate(2026, 12, 21) && kept.reportedPnl == "8000", what);
                    QVERIFY2(result.unknown == 0, what);
                }
            }
        // A share of the amount is no amount either, and it stays beside the one that is.
        Sheet share;
        share.headers = {"날짜", "손익(%)", "손익", "수수료 (％)"};
        share.rows = {{"2026-12-25", "3.5", "52000", "0.1"}};
        QCOMPARE(suggestMapping(share, {}).fields, QStringList({"date", "extra", "pnl", "extra"}));
        QCOMPARE(imported(share).candidate.days.first().reportedPnl, QString("52000"));
        share.headers = {"날짜", "손익(%)"};
        share.rows = {{"2026-12-25", "3.5"}};
        QVERIFY(!imported(share).error.isEmpty());
        // The first table need not name its date in a known way either.
        QList<QStringList> unnamed{{"언제", "손익"}};
        for (int i = 1; i <= 25; ++i)
            unnamed.append(QStringList{QStringLiteral("2026-11-%1").arg(i, 2, 10, QChar('0')), QString::number(i)});
        unnamed.append(QStringList{"언제", "수량", "종목", "방향", "손익"});
        unnamed.append(QStringList{"2026-12-25", "2", "AAA", "매수", "3500"});
        const auto apart = open(unnamed, true);
        QCOMPARE(apart.size(), 2);
        QCOMPARE(QList<qsizetype>({apart.first().rows.size(), apart.last().rows.size()}), QList<qsizetype>({1, 25}));
        QCOMPARE(apart.last().headers, unnamed.first());
        // Lines of text inside a table do not end it.
        const QList<QList<QStringList>> notes{{{"12월 4주차"}},
                                              {{"주말", "휴장", "푹 쉼"}},
                                              {{}, {"주간 정리", "이번 주는 힘들었다"}},
                                              {{"휴장", "", "크리스마스"}},
                                              {{"종목", "메모"}, {"AAA", "더 볼 것"}},
                                              {{"", "BTC", "매수"}},
                                              {{"날짜"}},
                                              {{"정산일", "손익"}},
                                              {{"쉬는 날", "없음"}},
                                              {{"주말", "휴장", "전략"}},
                                              {{}, {"다음 일정", "날짜"}},
                                              // Also right above a day without a note.
                                              {{"정산일", "손익"}, {"2026-12-27", "1000"}},
                                              {{"정산일", "손익(원)"}, {"2026-12-27", "1000"}},
                                              {{"쉬는 날", "메모"}, {"2026-12-27", "1000"}},
                                              {{"다음 일정", "날짜"}, {"2026-12-27", "1000"}},
                                              {{"챙길 것", "", "수수료"}, {"2026-12-27", "1000", "2"}},
                                              {{}, {"주간 정리", "이번 주는 힘들었다"}, {"2026-12-27", "1000"}}};
        for (const auto& between : notes)
            for (const bool spreadsheet : {true, false}) {
                const auto rows = QList<QStringList>{daily, day} + between +
                                  QList<QStringList>{{"2026-12-28", "3000", "다시 시작"}, {"2026-12-29", "", "쉼"}};
                const auto sheets = open(rows, spreadsheet);
                QVERIFY2(sheets.size() == 1, qPrintable(between.last().join('|')));
                QCOMPARE(imported(sheets.first()).ready, between.last().first().startsWith("2026") ? 3 : 2);
            }
        for (const bool spreadsheet : {true, false}) {
            const auto sheets =
                open({daily, {"2026-12-21", "", "쉼"}, {"쉬는 날", "없음"}, {"2026-12-28", "3000"}}, spreadsheet);
            QCOMPARE(sheets.size(), 1);
            QCOMPARE(imported(sheets.first()).ready, 1);
        }
        // Nor does a title that has no amount below it. The next one with an amount does, whatever its first date is.
        for (const bool spreadsheet : {true, false}) {
            const QList<QStringList> note{daily, day, {"챙길 것", "수수료"}, {"2026-12-28", "", "쉼"}};
            const auto single = open(note, spreadsheet);
            QCOMPARE(single.size(), 1);
            QCOMPARE(single.first().rows.size(), 3);
            const auto two =
                open(note + QList<QStringList>{{"정산일", "수수료"}, {"29일(화)", "850"}, {"2026-12-30", "900"}},
                     spreadsheet);
            QCOMPARE(two.size(), 2);
            const QList<QStringList> kept{
                day, {"챙길 것", "수수료", ""}, {"2026-12-28", "", "쉼"}, {"29일(화)", "850"}, {"2026-12-30", "900"}};
            QCOMPARE(two.first().rows + two.last().rows, kept);
        }
        // Neither do words that leave a value below them without a title, or stand under the same amounts.
        const QList<QList<QStringList>> wide{{{"2026-12-21", "AAA", "8000", "10", "무난함"},
                                              {},
                                              {"주간 정리", "쉬는 주", "", "", "다음 주 계획"},
                                              {"2026-12-28", "AAA", "3000", "5", "다시 시작"}},
                                             {{"2026-12-21", "AAA", "8000", "10", "무난함"},
                                              {"2026-12-22", "BBB", "3000", "", "수수료 없음"},
                                              {"주말", "휴장", "쉼", "쉼", "푹 쉼"},
                                              {"2026-12-28", "AAA", "3000", "5", "다시 시작"}}};
        for (const auto& records : wide)
            for (const bool spreadsheet : {true, false}) {
                const auto sheets =
                    open(QList<QStringList>{{"날짜", "종목", "손익", "수수료", "메모"}} + records, spreadsheet);
                QCOMPARE(sheets.size(), 1);
                QCOMPARE(sheets.first().rows.size(), records.size() - records.count(QStringList{}));
            }
    }
    void theHeaderIsNeitherASummaryNorATrade() {
        const auto header = [](const QList<QStringList>& rows, int above) {
            Workbook book;
            QString error;
            if (!readWorkbook(test::workbookWith({{"기록", rows}}), true, &book, &error))
                return QStringList{error};
            if (book.sheets.first().leadingRows != above)
                return QStringList{"leading", QString::number(book.sheets.first().leadingRows)};
            return book.sheets.first().headers;
        };
        const QStringList columns{"날짜", "손익", "메모"};
        for (const auto& totals : {QStringList{"총 손익", "12,000", "수수료", "500원", "순입금", "100,000"},
                                   QStringList{"총 손익", "<><v>12000</v>", "수수료", "5%", "기초", "1", "기말", "2"},
                                   QStringList{"기준일", "2026. 12. 31.", "총 손익", "12,000"},
                                   QStringList{"기준일", "2026-12-31", "총 손익", "12,000", "수수료", "500", "순입금",
                                               "100,000", "기초", "1", "기말", "2"}})
            QCOMPARE(header({totals, columns, {"2026-12-26", "5000", "기록"}}, 1), columns);
        // Totals may also stand beside the titles.
        const QStringList beside{"날짜", "종목", "손익", "합계", "12,000"};
        QCOMPARE(header({{"2026년 매매일지"}, beside, {"2026-12-26", "BTC", "5000"}}, 1), beside);
        // Notes of the first trade use the words of a title. They must not cost that trade.
        const QStringList own{"거래한 날", "자산", "결과", "코멘트", "분류1", "분류2"};
        QCOMPARE(header({own,
                         {"2026-12-26", "BTC", "10000", "복기", "손절", "목표"},
                         {"2026-12-27", "ETH", "-5000", "정상 진입", "추세", "계획"}},
                        0),
                 own);
        const auto narrow = header({{"가", "나", "다"}, {"2026-12-26", "1", "2", "3", "4", "5", "6"}}, 0);
        QCOMPARE(narrow.mid(0, 4), QStringList({"가", "나", "다", "D열"}));
        QCOMPARE(header({{"매매일지", "2026-12-26"}, own, {"2026-12-26", "BTC", "1", "a", "b", "c"}}, 1), own);
    }
    void executionsKeepTheirOwnFeeAndNotes() {
        Sheet file;
        file.headers = {"거래소",      "시장",     "종목", "방향",    "체결 시각", "체결가",    "수량", "수수료",
                        "수수료 통화", "실현손익", "통화", "체결 ID", "주문 ID",   "계획 준수", "메모"};
        file.rows = {{"가상 거래소", "선물", "ABCUSDT", "매수", "2026-12-26 10:00:00", "1000", "1", "10", "USDT", "0",
                      "USDT", "1001", "9001", "", ""},
                     {"가상 거래소", "선물", "ABCUSDT", "매도", "2026-12-26 11:00:00", "2000", "1", "10", "USDT", "990",
                      "USDT", "1002", "9002", "", "청산 메모"}};
        auto mapping = suggestMapping(file, {});
        // An exchange lists the fee of an execution beside the amount before fees.
        QVERIFY(!mapping.includesCosts);
        for (const bool included : {false, true}) {
            mapping.includesCosts = included;
            const auto result = previewImport(file, mapping, {});
            QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
            QCOMPARE(result.ready, 2);
            const auto trades = projectTrades(result.candidate);
            QCOMPARE(trades.size(), 1);
            QCOMPARE(trades.first().exclusion, QString());
            QCOMPARE(trades.first().cost, QString("20"));
            // The opening row realizes nothing, so its own fee is never taken out of a zero.
            QCOMPARE(trades.first().pnl, QString(included ? "980" : "970"));
            // A note on the closing execution belongs to the trade that holds it.
            QCOMPARE(result.candidate.reviews.size(), 1);
            QCOMPARE(linkedReview(result.candidate, trades.first()).memo, QString("청산 메모"));
            QVERIFY(unlinkedReviews(result.candidate, trades).isEmpty());
            QCOMPARE(previewImport(file, mapping, result.candidate).duplicates, 2);
        }
        // A close that earned just its own fee shows nothing. Whether that is so
        // is the choice made for the file, whatever the fee, its sign or the contract.
        // Before fees a zero closes nothing, unless whole dollars cannot show the move.
        for (const auto& [entry, exit, quantity, fee, net, gross] :
             QList<std::array<QString, 6>>{{"100.00", "100.10", "1", "0.10", "-0.1", "-0.2"},
                                           {"100", "101", "1", "1", "-1", "-2"},
                                           {"100", "95", "1", "-5", "5", {}},
                                           {"60000", "60006", "1", "6", "-6", {}}}) {
            auto even = file;
            for (int row = 0; row < 2; ++row) {
                even.rows[row][5] = row ? exit : entry;
                even.rows[row][6] = quantity;
                even.rows[row][7] = fee;
                even.rows[row][9] = "0";
            }
            mapping.includesCosts = true;
            auto result = previewImport(even, mapping, {});
            QCOMPARE(result.ready, 2);
            for (const auto& e : result.candidate.events)
                QCOMPARE(e.amount + e.sourceType, "0" + NetOfFee);
            auto trades = projectTrades(result.candidate);
            QCOMPARE(trades.size(), 1);
            QCOMPARE(trades.first().pnl, net);
            QCOMPARE(previewImport(even, mapping, result.candidate).duplicates, 2);
            mapping.includesCosts = false;
            QCOMPARE(previewImport(even, mapping, result.candidate).conflicts, 2);
            result = previewImport(even, mapping, {});
            trades = projectTrades(result.candidate);
            QCOMPARE(trades.size(), gross.isEmpty() ? 2 : 1); // The second fill opened the other side.
            for (const auto& t : trades) {
                QCOMPARE(t.pnl, gross);
                QCOMPARE(t.realizations.isEmpty(), gross.isEmpty());
            }
        }
        mapping.includesCosts = true;
        file.rows[0][14] = "진입 메모";
        file.rows[0][13] = file.rows[1][13] = "계획대로";
        const auto both = previewImport(file, mapping, {}).candidate;
        QCOMPARE(both.reviews.size(), 1);
        QCOMPARE(both.reviews.first().memo, QString("진입 메모\n청산 메모"));
        QCOMPARE(both.reviews.first().plan, QString("계획대로"));
        // Only one plan fits a trade. A note that disagrees stays apart instead of being dropped.
        file.rows[1][13] = "충동 매매";
        const auto apart = previewImport(file, mapping, {}).candidate;
        QCOMPARE(apart.reviews.size(), 2);
        const auto trades = projectTrades(apart);
        QCOMPARE(linkedReview(apart, trades.first()).memo, QString("진입 메모"));
        const auto left = unlinkedReviews(apart, trades);
        QCOMPARE(left.size(), 1);
        QCOMPARE(apart.reviews.value(left.first()).memo, QString("청산 메모"));
        QCOMPARE(apart.reviews.value(left.first()).plan, QString("충동 매매"));

        // The closing often arrives with the file of the next day. Its own columns
        // join the trade. What was written about the trade before stays as it is.
        auto opening = file, closing = file;
        for (auto* day : {&opening, &closing}) {
            day->headers[14] = "Amount";
            day->rows[0][13] = day->rows[1][13] = {};
            day->rows[0][14] = "1000";
            day->rows[1][14] = "2000";
        }
        opening.rows.removeLast();
        closing.rows.removeFirst();
        mapping = suggestMapping(opening, {});
        auto book = previewImport(opening, mapping, {}).candidate;
        book.reviews.first().memo = "직접 쓴 메모";
        const auto later = previewImport(closing, mapping, book).candidate;
        QVERIFY(unlinkedReviews(later, projectTrades(later)).isEmpty());
        const auto joined = linkedReview(later, projectTrades(later).first());
        QCOMPARE(joined.memo, QString("직접 쓴 메모"));
        QCOMPARE(joined.columns.value("Amount"), QString("1000 / 2000"));
        QVERIFY(previewImport(closing, mapping, later).candidate == later);
        closing.headers[13] = "메모";
        closing.rows[0][13] = "다음 날 메모";
        const auto written = previewImport(closing, suggestMapping(closing, {}), book).candidate;
        QCOMPARE(unlinkedReviews(written, projectTrades(written)).size(), 1);
        QCOMPARE(linkedReview(written, projectTrades(written).first()), book.reviews.first());
    }
    // A long trade of 9 USDT after its fees, another in the opposite direction and
    // one of the next day. The second fill turns the first position into the next.
    static Sheet executionList() {
        Sheet s;
        s.name = "합성 체결";
        s.headers = {"거래소", "시장",   "종목",     "방향", "체결 시각", "체결가",
                     "수량",   "수수료", "실현손익", "통화", "체결 ID",   "메모"};
        const auto fill = [](const QString& side, const QString& time, const QString& price, const QString& size,
                             const QString& profit, const QString& id, const QString& note) {
            return QStringList{"가상", "선물", "AAA", side, time, price, size, "1", profit, "USDT", id, note};
        };
        s.rows = {fill("매수", "2026-12-26 10:00:23", "100", "1", "0", "1", "첫 진입"),
                  fill("매도", "2026-12-26 11:00:41", "111", "1", "11", "2", ""),
                  fill("매도", "2026-12-27 10:00:00", "120", "1", "0", "3", "다음 날"),
                  fill("매수", "2026-12-27 11:00:00", "110", "1", "10", "4", "")};
        return s;
    }
    void executionsOfARecordedTradeAreNotCountedTwice() {
        const auto file = executionList();
        auto mapping = suggestMapping(file, {});
        const auto counts = [](const ImportPreview& p) {
            return QList<int>{p.ready, p.duplicates, p.conflicts, p.unknown};
        };
        const auto total = [](const Journal& book) {
            const auto from = midnight(QDate(2026, 12, 26));
            const auto stats =
                statistics(projectTrades(book), book, PersonalScope, "USDT", from, from + 2 * 86400000LL);
            return QString::number(stats.completed.count) + ":" + stats.completed.total;
        };
        const auto fills = previewImport(file, mapping, {});
        QCOMPARE(counts(fills), QList<int>({4, 0, 0, 0}));
        QCOMPARE(total(fills.candidate), QString("2:17"));
        const auto trades = projectTrades(fills.candidate);
        QCOMPARE(trades.size(), 2);

        // The same trades as a file for sharing holds them, without a number.
        for (const bool spreadsheet : {true, false}) {
            const auto exported = exportTrades(trades, fills.candidate, false, true);
            Workbook reopened;
            QString error;
            QVERIFY(
                readWorkbook(spreadsheet ? xlsxBytes({exported}) : csvBytes(exported), spreadsheet, &reopened, &error));
            const auto& shared = reopened.sheets.first();
            const auto whole = previewImport(shared, suggestMapping(shared, {}), {});
            QCOMPARE(whole.ready, 2);
            const auto after = previewImport(file, mapping, whole.candidate);
            QCOMPARE(counts(after), QList<int>({0, 4, 0, 0}));
            QVERIFY(after.rows.first().reason.contains("이미 기록한 매매의 체결"));
            QVERIFY(after.candidate == whole.candidate); // Neither the fills nor their notes are left behind.
            QCOMPARE(counts(previewImport(shared, suggestMapping(shared, {}), fills.candidate)),
                     QList<int>({0, 2, 0, 0}));
            // One of the two is recorded. The other one is new, with the notes on both of its executions.
            auto noted = file;
            noted.rows[3].last() = "청산 메모";
            auto half = whole.candidate;
            const auto day = std::find_if(half.trades.cbegin(), half.trades.cend(),
                                          [](const Trade& t) { return dayOf(t.opened) == QDate(2026, 12, 27); });
            QVERIFY(day != half.trades.cend() && removeTrade(half, Trade(*day)));
            for (const int step : {1, 512}) {
                ImportScan scan(noted, mapping, half);
                while (!scan.advance(step)) {
                }
                const auto next = scan.takeResult();
                QCOMPARE(counts(next), QList<int>({2, 2, 0, 0}));
                QCOMPARE(total(next.candidate), QString("2:17"));
                QCOMPARE(next.candidate.events.size(), 2);
                const auto rows = projectTrades(next.candidate);
                QVERIFY(unlinkedReviews(next.candidate, rows).isEmpty());
                QCOMPARE(next.candidate.reviews.size(), 2);
                QCOMPARE(linkedReview(next.candidate, rows.first()).memo, QString("다음 날\n청산 메모"));
            }
        }

        // A diary writes the same trade in its own way: by the minute, by the date or with other figures.
        const auto diary = [&](const QStringList& cells) {
            Sheet own;
            own.headers = {"거래소", "시장", "종목", "방향", "진입 시각", "종료 시각", "진입가",
                           "종료가", "수량", "비용", "손익", "통화",      "원본 ID"};
            own.rows = {QStringList{"가상", "선물", "AAA", "매수"} + cells};
            const auto result = previewImport(own, suggestMapping(own, {}), {});
            return result.candidate;
        };
        struct Case {
            QStringList cells;
            int duplicates, conflicts;
        };
        const QList<Case> cases{
            {{"2026-12-26 10:00:23", "2026-12-26 11:00:41", "100", "111", "1", "2", "9", "USDT", ""}, 2, 0},
            {{"2026-12-26 10:00", "2026-12-26 11:00", "100", "111", "1", "2", "9", "USDT", ""}, 0, 2},
            {{"2026-12-26 10:00", "", "100", "", "1", "", "", "USDT", ""}, 0, 2},
            {{"2026-12-26 09:59:59", "2026-12-26 11:00:41", "100", "111", "1", "2", "9", "USDT", ""}, 0, 2},
            {{"2026-12-26", "2026-12-26", "100", "111", "1", "2", "9", "USDT", ""}, 2, 0},
            {{"2026-12-26", "2026-12-26", "100", "111", "1", "2", "8", "USDT", ""}, 0, 2},
            {{"2026-12-26 10:00:23", "2026-12-26 11:00:41", "100", "111", "1", "2", "9", "USDT", "1"}, 2, 0},
            {{"2026-12-25 10:00:23", "2026-12-25 11:00:41", "100", "111", "1", "2", "9", "USDT", "2"}, 0, 2},
            // Another trade of that day.
            {{"2026-12-26 12:00", "2026-12-26 13:00", "100", "111", "1", "2", "9", "USDT", ""}, 0, 0}};
        for (const auto& row : cases) {
            const auto book = diary(row.cells);
            QCOMPARE(book.trades.size(), 1);
            const auto next = previewImport(file, mapping, book);
            const auto label = row.cells.join(',');
            QVERIFY2(next.duplicates == row.duplicates && next.conflicts == row.conflicts &&
                         next.ready == 4 - row.duplicates - row.conflicts,
                     qPrintable(QString("%1: %2").arg(label, next.rows.first().reason)));
            QCOMPARE(next.candidate.events.size(), next.ready);
            // The other direction finds the same overlap.
            Sheet own = exportTrades(book.trades.values(), book, false, false);
            const auto back = previewImport(own, suggestMapping(own, {}), fills.candidate);
            const bool numbered = !row.cells.last().isEmpty();
            if (!numbered)
                QVERIFY2(back.ready == (row.duplicates + row.conflicts ? 0 : 1) &&
                             back.duplicates == (row.duplicates ? 1 : 0),
                         qPrintable(QString("%1: %2").arg(label, back.rows.first().reason)));
        }

        // Executions that begin after the entry close a trade that the journal holds.
        auto rest = file;
        rest.rows = {file.rows.at(1)};
        const auto closing = previewImport(
            rest, mapping, diary({"2026-12-26 10:00", "2026-12-26 11:30", "100", "111", "2", "2", "9", "USDT", ""}));
        QCOMPARE(counts(closing), QList<int>({0, 0, 1, 0}));
        QVERIFY(closing.rows.first().reason.contains("그 매매를 지운 뒤"));

        // The sale of two closes the recorded trade and opens the next one. Both hang together.
        auto turned = file;
        turned.rows = {file.rows.at(0), file.rows.at(1), file.rows.at(3)};
        turned.rows[1][6] = "2";
        const auto both = previewImport(turned, mapping, {});
        QCOMPARE(projectTrades(both.candidate).size(), 2);
        const auto tied = previewImport(
            turned, mapping,
            diary({"2026-12-26 10:00:23", "2026-12-26 11:00:41", "100", "111", "1", "1.5", "9.5", "USDT", ""}));
        QCOMPARE(tied.ready, 0);
        QCOMPARE(tied.duplicates + tied.conflicts, 3);
        QVERIFY2(tied.rows.last().reason.contains("이어진 체결"), qPrintable(tied.rows.last().reason));
        QVERIFY(tied.candidate.events.isEmpty() && tied.candidate.reviews.isEmpty());

        // Notes that were passed over for one trade do not count for another that was withdrawn.
        QCOMPARE(previewImport(file, mapping, fills.candidate).keptNotes, 0);
    }
    void anInstrumentHasManyNames() {
        struct Name {
            QString provider, market, symbol;
        };
        const auto same = [](const Name& a, const Name& b) {
            return sameListing(listingOf(a.provider, a.market, a.symbol), listingOf(b.provider, b.market, b.symbol));
        };
        // Every line names one instrument, and no two lines name the same.
        const QList<QList<Name>> lines{
            {{"Binance", "선물", "BTCUSDT"},
             {"바이낸스", "usdm_futures", "BTC/USDT"},
             {"binance futures", "", "btc-usdt"},
             {"Binance USDⓈ-M", "", "BTCUSDT"},
             {"Binance(바이낸스)", "선물", "BTCUSDT"},
             {"바이낸스 선물", "", "비트코인/USDT"},
             {"바낸 선물", "", "BTC/USDT"},
             {"Binance", "", "BINANCE:BTCUSDT.P"},
             {"Binance", "", "BTCUSDTPERP"},
             {"바이낸스", "선물", "BTC/USDT:USDT"},
             {"Binance", "Perpetual", "BTC(비트코인)/USDT"},
             {"Binance", "선물", "비트코인(USDT)"},
             {"Binance", "선물", "BTC(USDT)"},
             {"Binance", "", "비트코인 선물(BTC/USDT)"}},
            {{"Binance", "현물", "BTCUSDT"}, {"바이낸스", "Spot", "BTC_USDT"}, {"binance", "", "BTCUSDT 현물"}},
            {{"Binance", "선물", "BTCUSDT_260327"}, {"바이낸스", "futures", "BTC-USDT-260327"}},
            {{"Binance", "선물", "BTCUSDC"}, {"바이낸스", "선물", "BTC/USDC"}},
            {{"Binance", "현물", "BTCFDUSD"}, {"바이낸스", "현물", "BTC-FDUSD"}},
            {{"Binance", "현물", "WBTCUSDT"}, {"바이낸스", "현물", "WBTC"}},
            {{"OKX", "SWAP", "BTC-USDT-SWAP"}, {"오케이엑스", "선물", "BTCUSDT"}, {"OKEx", "", "OKEX:BTCUSDT.P"}},
            {{"OKX", "FUTURES", "BTC-USD-260327"}, {"okx", "선물", "BTCUSD 260327"}},
            {{"업비트", "", "KRW-BTC"},
             {"업비트(Upbit)", "", "KRW-BTC"},
             {"Upbit", "현물", "BTC/KRW"},
             {"업비트", "원화", "비트코인"},
             {"업비트", "", "비트(BTC)"}},
            {{"업비트", "", "BTC-ETH"}, {"upbit", "", "ETH/BTC"}, {"upbit", "", "ETHBTC"}},
            {{"업비트", "", "KRW-USDT"}, {"업비트", "", "테더"}},
            {{"빗썸", "", "KRW-USDT"}, {"bithumb", "", "USDT/KRW"}, {"빗썸", "", "테더(KRW)"}},
            // Of two currencies the last one is the quote.
            {{"Coinbase", "", "USDTUSD"},
             {"코인베이스", "", "USDT/USD"},
             {"coinbase", "현물", "USDT-USD"},
             {"Coinbase", "", "테더/USD"},
             {"", "", "COINBASE:USDTUSD"}},
            {{"Coinbase", "", "USDCUSD"}, {"coinbase", "", "USDC/USD"}},
            {{"Binance", "현물", "USDCUSDT"}, {"바이낸스", "현물", "USDC/USDT"}},
            {{"Binance", "현물", "TUSDUSDT"}, {"바이낸스", "현물", "TUSD/USDT"}, {"바이낸스", "현물", "TUSD"}},
            {{"업비트", "", "KRW-BCH"}, {"업비트", "", "비트코인 캐시"}},
            {{"키움증권", "", "삼성전자"},
             {"kiwoom", "KOSPI", "삼성전자(005930)"},
             {"영웅문", "", "삼성전자"},
             {"키움증권", "", "삼성전자(A005930)"},
             {"키움증권", "", "삼성전자(005930.KS)"},
             {"키움증권", "", "삼성전자(KRX)"}},
            // In an ISA or an IRP the same stock is another position, wherever the file writes that.
            {{"키움증권", "", "005930(ISA)"},
             {"키움", "", "A005930 (ISA)"},
             {"키움증권", "", "[ISA] KRX:005930"},
             {"키움증권", "", "ISA 005930.KS"},
             {"키움증권", "", "5930(ISA)"}},
            {{"키움증권", "", "005930(IRP)"}, {"키움", "", "IRP A005930"}},
            {{"키움증권", "", "SK하이닉스(ISA)"},
             {"키움", "", "ISA SK하이닉스"},
             {"키움증권", "", "SK하이닉스(000660)(ISA)"},
             {"키움증권", "", "[ISA] SK하이닉스(000660.KS)"}},
            {{"토스증권", "", "AAPL(ISA)"}, {"토스증권", "", "[ISA] 애플(AAPL)"}, {"toss", "", "AAPL(애플) ISA"}},
            {{"키움증권", "", "삼성전자우"}, {"키움", "", "삼성전자 우"}},
            {{"키움증권", "", "SK"}, {"키움", "", "SK(SK)"}},
            {{"키움증권", "", "035720"},
             {"키움", "", "035720.KS"},
             {"키움증권", "KRX", "A035720"},
             {"kiwoom", "", "KRX:035720"},
             {"키움증권", "코스피", "KOSPI:A035720"},
             {"키움증권", "", "035720.KS KOSPI"},
             {"키움증권", "", "35720"}},
            {{"키움증권", "", "270810"}, {"키움", "", "270810.KQ"}, {"키움", "", "KRX:A270810"}},
            {{"키움증권", "", "000660"}, {"키움", "", "660"}},
            {{"키움증권", "", "NAVER"},
             {"키움", "", "NAVER(035420)"},
             {"키움증권", "", "035420 NAVER"},
             {"kiwoom", "", "NAVER(KRX:035420)"},
             {"kiwoom", "", "코스피 NAVER 035420"},
             {"kiwoom", "", "NAVER 035420 KOSPI"}},
            {{"키움증권", "", "KODEX 200"}, {"키움", "", "KODEX 200(069500)"}, {"키움", "", "[069500] KODEX200"}},
            {{"키움증권", "", "원익IPS"}, {"키움", "", "원익IPS(240810)"}},
            {{"키움증권", "", "F&F"}, {"키움", "", "F&F(383220)"}},
            {{"키움증권", "", "F"}},
            {{"키움증권", "", "신세계I&C"}, {"키움", "", "신세계I&C 035510"}},
            {{"키움증권", "", "SOL 국제금"}, {"키움", "", "SOL 국제금(0066W0)"}},
            {{"키움증권", "", "KODEX 코스피"}, {"키움", "", "KODEX 코스피(226490)"}},
            {{"키움증권", "", "삼성 코스피 200 TR ETN"}, {"키움", "", "삼성 코스피 200 TR ETN (Q530128)"}},
            {{"키움증권", "", "삼성 KRX 금현물 ETN"}, {"키움", "", "530131 삼성 KRX 금현물 ETN"}},
            {{"키움증권", "", "삼성 레버리지 항셍테크 ETN(H) C"},
             {"키움", "", "삼성 레버리지 항셍테크 ETN(H) C (Q530157)"}},
            {{"키움증권", "", "KIWOOM 특수채(AAA)액티브"},
             {"키움", "", "KIWOOM 특수채(AAA)액티브(0191M0)"},
             {"키움증권", "", "KIWOOM 특수채(AAA)액티브(KRX:0191M0)"}},
            {{"키움증권", "", "KB 레버리지 미국채 10년 ETN"}},
            {{"키움증권", "", "KB 레버리지 미국채 10년 선물 ETN"}, {"키움", "", "KB레버리지미국채10년선물ETN"}},
            {{"키움증권", "", "미래에셋 2X 천연가스 선물 ETN"}},
            {{"키움증권", "", "미래에셋 -2X 천연가스 선물 ETN"}},
            {{"키움증권", "", "미래에셋 1.5X 천연가스 선물 ETN"}},
            {{"키움증권", "", "미래에셋 -1.5X 천연가스 선물 ETN"}},
            // An expiry or a strike only looks like a stock code.
            {{"키움증권", "", "미니F 202701"}, {"키움", "", "미니F(202701)"}},
            {{"키움증권", "", "미니F 202702"}},
            {{"키움증권", "", "F 202703"}},
            {{"키움증권", "", "F 202706"}},
            {{"키움증권", "", "코스피200 선물 270311"},
             {"키움", "", "코스피200(270311) 선물"},
             {"키움", "", "코스피200선물 270311"},
             {"키움", "선물", "코스피200 270311"},
             {"키움", "선물옵션", "코스피200 270311"},
             {"키움", "파생상품", "코스피200 270311"},
             {"키움", "", "코스피200 270311"}},
            {{"키움증권", "", "코스피200 선물 270610"}, {"키움", "선물", "코스피200 270610"}},
            {{"키움증권", "선물", "미니F 270311"}, {"키움", "", "미니F(270311)"}},
            {{"키움증권", "선물", "미니F 270610"}, {"키움", "", "미니F 270610"}},
            {{"키움증권", "해외선물", "NQ"}, {"키움", "해외선물", "나스닥 202612(NQ)"}},
            {{"키움증권", "해외선물", "6E"}, {"키움", "해외선물", "유로 261218(6E)"}},
            {{"키움증권", "", "달러선물 270215"}},
            {{"키움증권", "", "달러선물 270315"}},
            {{"키움증권", "", "KODEX WTI원유선물(H)"}, {"키움", "", "KODEX WTI원유선물(H) 261220"}},
            {{"키움증권", "", "KODEX WTI원유선물"},
             {"키움", "", "KODEX WTI 원유선물(261221)"},
             {"키움", "", "KODEX WTI원유선물 261221"}},
            // A fund that holds a contract or an option is neither of them.
            {{"키움증권", "", "비트코인선물 ETF"}},
            {{"키움증권", "", "비트코인 ETF"}},
            // Only the market column may tell that a number is no code.
            {{"키움증권", "옵션", "주식콜 100000"}},
            {{"키움증권", "옵션", "주식콜 110000"}},
            {{"키움증권", "주식옵션", "삼성전자 270311 70000"}},
            {{"키움증권", "주식옵션", "삼성전자 270311 80000"}},
            {{"키움증권", "", "위클리C 2701W1 330.0"}},
            {{"키움증권", "", "위클리C 2701W2 330.0"}},
            {{"키움증권", "", "위클리 콜 270107 330.0"}},
            {{"키움증권", "", "위클리 콜 270114 330.0"}},
            {{"OKX", "", "BTC-USD-270129-100000-C"}},
            {{"OKX", "", "BTC-USD-270129-110000-C"}},
            {{"OKX", "", "비트코인 풋 100000"}},
            {{"OKX", "", "비트코인 풋 110000"}},
            {{"OKX", "", "BTC CALL 100000"}},
            {{"OKX", "", "BTC CALL 110000"}},
            {{"토스증권", "", "BRK.B"}, {"toss", "", "BRK/B"}},
            {{"토스증권", "", "BRK.A"}},
            {{"토스증권", "", "AAPL"},
             {"토스증권", "", "Apple Inc. (AAPL)"},
             {"토스증권", "", "APPLE INC. (AAPL)"},
             {"토스증권", "", "AAPL(Apple Inc.)"},
             {"토스증권", "", "AAPL (NASDAQ)"},
             {"토스증권", "", "[AAPL]"},
             {"toss", "나스닥", "NASDAQ:AAPL"},
             {"", "", "NASDAQ:AAPL"},
             {"토스증권", "", "애플(AAPL)"},
             {"토스증권", "", "AAPL (애플)"}},
            {{"키움증권", "", "530031"}, {"키움", "", "Q530031"}},
            {{"키움증권", "", "600519.SS"}, {"키움", "", "귀주모태(600519.SS)"}, {"키움", "", "귀주모태(600519)"}},
            {{"키움증권", "", "ISA"}},
            {{"Binance", "선물", "PERPUSDT"}, {"바이낸스", "선물", "PERP/USDT"}, {"Binance", "", "PERPUSDT.P"}},
            {{"업비트", "", "KRW-PERP"}, {"upbit", "", "PERP/KRW"}, {"업비트", "원화", "PERP"}},
            {{"Binance", "현물", "PERP/BTC"}, {"바이낸스", "현물", "PERPBTC"}},
            {{"키움증권", "", "0001A0"}, {"키움", "", "A0001A0"}},
            {{"Coinbase", "", "BTC/USD"}, {"", "", "COINBASE:BTCUSD"}},
            {{"WhiteBIT", "", "WHITEBIT:BTCUSDT"}, {"whitebit", "", "BTC-USDT"}},
            // Beside its ticker a coin or a stock may have any name.
            {{"업비트", "", "KRW-ARB"},
             {"업비트", "", "아비트럼(ARB)"},
             {"Upbit", "원화", "ARB (아비트럼)"},
             {"업비트", "", "아비트럼(ARB/KRW)"},
             {"업비트", "", "아비트럼"}},
            {{"빗썸", "", "KRW-MAGMA"}, {"bithumb", "", "마그마(MAGMA)"}, {"빗썸", "", "MAGMA(마그마파이낸스)/KRW"}},
            {{"업비트", "", "KRW-USDC"}, {"업비트", "", "유에스디코인(USDC)"}},
            {{"토스증권", "", "TSLA"}, {"토스증권", "", "테슬라(TSLA)"}, {"토스증권", "", "Tesla(TSLA)"}},
            {{"토스증권", "", "Tesla Jan 400 Call (TSLA)"}},
            {{"토스증권", "", "TESLA INC JAN 400 CALL (TSLA)"}},
            {{"토스증권", "", "QYLD"}, {"토스증권", "", "Global X NASDAQ 100 Covered Call ETF (QYLD)"}},
            {{"토스증권", "", "TQQQ"}, {"토스증권", "", "PROSHARES ULTRAPRO QQQ(TQQQ)"}},
            // In capitals without such a word nobody can tell a name from a remark.
            {{"Binance", "", "BTC USDT (LONG)"}},
            {{"Binance", "", "WBTC USDT (LONG)"}},
            {{"한국투자증권", "", "005930"}, {"한투", "", "A005930"}, {"KIS", "", "KRX:005930"}},
            {{"신한투자증권", "", "005930"}, {"신한증권", "", "A005930"}, {"신한투자", "", "005930"}},
            {{"LS증권", "", "005930"}, {"이베스트투자증권", "", "005930"}},
            {{"미래에셋증권", "", "005930"}, {"미래에셋대우", "", "005930"}},
            {{"iM증권", "", "005930"}, {"하이투자증권", "", "005930"}},
            {{"다올투자증권", "", "005930"}, {"KTB투자증권", "", "005930"}},
            {{"삼성증권", "", "005930"}, {"삼성", "", "005930"}},
            {{"삼성선물", "", "005930"}},
            {{"SK증권", "", "005930"}, {"SK", "", "005930"}},
            {{"MetaMask", "", "005930"}, {"메타마스크", "", "005930"}},
            {{"플립스터", "", "BTCUSDT"}, {"Flipster", "", "BTC/USDT"}},
            {{"Korbit", "", "BTC/KRW"}, {"코빗", "", "비트코인(KRW)"}, {"", "", "KORBIT:BTCKRW"}},
            {{"Gate.io", "", "BTC/USDT"}, {"게이트", "", "비트코인(USDT)"}, {"", "", "GATEIO:BTCUSDT"}},
            {{"HTX", "", "HTX:BTCUSDT"},
             {"htx", "", "BTC-USDT"},
             {"후오비", "", "비트코인(USDT)"},
             {"", "", "HUOBI:BTCUSDT"}},
            // These name an account, a hedge or a class of shares there.
            {{"키움증권", "", "삼성전자(ISA)"}, {"키움", "", "삼성전자 (ISA)"}},
            {{"키움증권", "", "삼성전자우(ISA)"}},
            {{"키움증권", "", "S-Oil(ISA)"}, {"키움", "", "S-OIL (ISA)"}},
            {{"키움증권", "", "KODEX 200(IRP)"}, {"키움", "", "Kodex 200 (IRP)"}},
            {{"키움증권", "", "TIGER 미국S&P500"}},
            {{"키움증권", "", "TIGER 미국S&P500(H)"}, {"키움", "", "TIGER 미국S&P500 (H)"}},
            {{"키움증권", "", "TIGER 미국S&P500TR(H)"}},
            {{"키움증권", "", "S-OIL"}},
            {{"키움증권", "", "S-OIL(우)"}, {"키움", "", "S-OIL우"}},
            // Some contracts count a thousand coins or more as one.
            {{"Binance", "선물", "1000PEPEUSDT"}, {"바이낸스", "선물", "PEPE/USDT"}, {"바이낸스", "선물", "페페"}},
            {{"Bybit", "선물", "1MBABYDOGEUSDT"}, {"바이비트", "선물", "BABYDOGE"}},
            // Nor is BNBUSD a coin called BN in BUSD.
            {{"Binance", "선물", "BNBUSD"},
             {"바이낸스", "선물", "BNB/USD"},
             {"바이낸스", "선물", "비앤비(BNB)"},
             {"바이낸스", "선물", "바이낸스코인(BNB)"}},
            {{"Binance", "현물", "BNBBUSD"}, {"바이낸스", "현물", "BNB/BUSD"}},
            {{"Binance", "현물", "OPBUSD"}, {"바이낸스", "현물", "옵티미즘/BUSD"}},
            {{"Coinbase", "", "SHIBUSD"}, {"", "", "COINBASE:SHIB/USD"}, {"코인베이스", "", "시바이누/USD"}},
            {{"Coinbase", "", "FETUSD"}, {"coinbase", "", "FET/USD"}},
            {{"Binance", "현물", "SOLUSD1"}, {"바이낸스", "현물", "SOL/USD1"}}};
        for (int i = 0; i < lines.size(); ++i)
            for (int j = 0; j < lines.size(); ++j)
                for (const auto& a : lines.at(i))
                    for (const auto& b : lines.at(j))
                        QVERIFY2(same(a, b) == (i == j),
                                 qPrintable(a.provider + ' ' + a.symbol + " · " + b.provider + ' ' + b.symbol));
        // What a name leaves open may be anything.
        const Name open{"가져온 기록", "", "BTC"};
        QVERIFY(same(open, lines.at(0).first()) && same(open, lines.at(1).first()) && same(open, lines.at(8).first()));
        QVERIFY(!same(open, lines.at(2).first()) && !same(open, lines.at(9).first()));
        // Such as which dollar coin a contract is settled in.
        for (const auto& name :
             {Name{"Binance", "Perpetual", "BTC(비트코인)"}, Name{"Binance", "USDⓈ-M", "BTCUSD"},
              Name{"Binance", "", "BTCPERP"}, Name{"Binance", "", "BTC-PERP"}, Name{"Binance", "", "선물 BTC"},
              Name{"Binance", "", "비트코인 선물(BTC)"}, Name{"Binance", "", "비트코인(PERP)"},
              Name{"Binance", "", "BTC선물"}, Name{"Binance", "", "비트코인선물"}})
            for (int i = 0; i < 5; ++i)
                QVERIFY2(same(name, lines.at(i).first()) == (i == 0 || i == 3), qPrintable(name.symbol));
        QVERIFY(same({"Binance", "현물", "솔라나"}, {"Binance", "현물", "SOLUSD1"}));
        // On Upbit the first currency is the quote, unless a stroke tells otherwise.
        QVERIFY(same({"업비트", "", "USDT-USDC"}, {"upbit", "", "USDC/USDT"}));
        QVERIFY(!same({"업비트", "", "USDT-USDC"}, {"업비트", "", "KRW-USDC"}));
        // The place where a stock is listed is not the broker who holds it.
        for (const auto& name :
             {Name{"KRX", "", "005930"}, Name{"한국거래소", "KOSPI", "A005930"}, Name{"", "", "KRX:005930"}})
            for (const auto* broker : {"키움증권", "토스증권"})
                QVERIFY2(same(name, {broker, "", "005930"}), qPrintable(name.provider + name.symbol));
        QVERIFY(!same({"키움증권", "", "005930"}, {"토스증권", "", "005930"}));
        QVERIFY(!same({"키움증권", "", "코스피 005930 A005930"}, {"키움증권", "", "코스피"}));
        // A stock beside its code goes by either of them. Where one file has the name and the other one the code,
        // nobody can tell.
        const Name stock{"키움증권", "", "삼성전자(005930)"};
        for (const auto* symbol : {"삼성전자", "005930", "A005930", "KRX:005930", "5930", "삼성전자보통주(005930)"})
            QVERIFY2(same(stock, {"키움", "", symbol}), symbol);
        for (const auto* symbol : {"005935", "삼성전자우", "삼성전자우(005935)", "NAVER(035420)"})
            QVERIFY2(!same(stock, {"키움", "", symbol}), symbol);
        QVERIFY(!same(stock, {"토스증권", "", "005930"}));
        QVERIFY(!same({"키움증권", "", "삼성전자"}, {"키움증권", "", "005930"}));
        // Beside two codes stands no name, but beside a name they may be dates.
        for (const auto& [a, b] :
             {std::pair{"005930(KB)", "000660(KB)"}, std::pair{"005930(연금)", "240810(연금)"},
              std::pair{"240810(연금)", "005930(연금)"}, std::pair{"005930(KB)", "SK하이닉스(KB)"},
              std::pair{"SK하이닉스(KB)", "[KB] 005930"}, std::pair{"삼성전자(261221)", "현대차(261221)"}})
            QVERIFY2(!same({"키움증권", "", a}, {"키움증권", "", b}), b);
        QVERIFY(same({"키움증권", "", "카카오(270107)"}, {"키움증권", "", "카카오(270114)"}));
        QVERIFY(same({"키움증권", "", "원익IPS(240810)"}, {"키움증권", "", "240810"}));
        // Most exchanges go by a Korean name as well, and a futures firm is not the securities firm of its group.
        const auto exchanges =
            QStringLiteral("비트마트 BitMart, 비트플라이어 bitFlyer, 비트루 Bitrue, 비트뱅크 bitbank, 코인엑스 CoinEx, "
                           "코인체크 Coincheck, 크립토닷컴 Crypto.com, 디와이디엑스 dYdX, 지엠엑스 GMX, 아스터 Aster, "
                           "라이터 Lighter, 페멕스 Phemex, 엘뱅크 LBank, 위엑스 WEEX");
        for (const auto& pair : exchanges.split(QStringLiteral(", "))) {
            const Name korean{pair.section(' ', 0, 0), "", "BTCUSDT"}, latin{pair.section(' ', 1), "", "BTCUSDT"};
            QVERIFY2(same(korean, latin) && !same(korean, lines.at(0).first()), qPrintable(pair));
        }
        const auto groups =
            QStringLiteral("삼성증권 삼성선물, NH투자증권 NH선물, 하나증권 하나선물, 유진투자증권 유진투자선물");
        for (const auto& pair : groups.split(QStringLiteral(", ")))
            QVERIFY2(!same({pair.section(' ', 0, 0), "", "005930"}, {pair.section(' ', 1), "", "005930"}),
                     qPrintable(pair));
        // A chart names the exchange only if no column does.
        const Name chart{"", "", "BINANCE:BTCUSDT"};
        QVERIFY(same(chart, {"바이낸스", "", "BTCUSDT"}) && !same(chart, {"OKX", "", "BTCUSDT"}));
        QVERIFY(same({"OKX", "", "BINANCE:BTCUSDT"}, {"OKX", "", "BTCUSDT"}));
    }
    static QList<int> counted(const ImportPreview& p) { return {p.ready, p.duplicates, p.conflicts, p.unknown}; }
    static ImportPreview imported(const Sheet& file, const Journal& book = {}) {
        return previewImport(file, suggestMapping(file, {}), book);
    }
    // How many trades of the last ten days of the year were completed, and what they realized.
    static QString completed(const Journal& book, const QString& currency = "USDT") {
        const auto from = midnight(QDate(2026, 12, 20));
        const auto stats = statistics(projectTrades(book), book, PersonalScope, currency, from, from + 12 * 86400000LL);
        return QString::number(stats.completed.count) + ":" + stats.completed.total;
    }
    void aStockCodeIsFoundAsEveryBrokerWritesIt() {
        Sheet diary;
        diary.headers = {"증권사", "시장",   "종목코드", "방향", "진입 시각", "종료 시각",
                         "수량",   "진입가", "종료가",   "비용", "손익"};
        diary.rows = {{"키움증권", "현물", "005930", "매수", "2026-12-22 10:13:09", "2026-12-23 14:37:08", "2", "70100",
                       "70500", "11", "789"}};
        const auto written = imported(diary).candidate;
        QCOMPARE(completed(written, "KRW"), QString("1:789"));
        for (const auto* symbol : {"005930", "A005930", "005930.KS", "KRX:005930", "KOSPI:A005930", "5930"}) {
            auto fills = executionList();
            fills.rows = {
                {"키움증권", "현물", symbol, "매수", "2026-12-22 10:13:09", "70100", "2", "5", "0", "KRW", "47001", ""},
                {"키움증권", "현물", symbol, "매도", "2026-12-23 14:37:08", "70500", "2", "6", "800", "KRW", "47002",
                 ""}};
            const auto next = imported(fills, written);
            QVERIFY2(counted(next) == QList<int>({0, 2, 0, 0}), symbol);
            QVERIFY(next.candidate == written);
            const auto raw = imported(fills).candidate;
            QCOMPARE(completed(raw, "KRW"), QString("1:789"));
            QVERIFY2(counted(imported(diary, raw)) == QList<int>({0, 1, 0, 0}), symbol);
        }
    }
    void aTradeIsFoundWhateverItsClockLeavesOut() {
        using Times = QPair<QString, QString>;
        const auto diary = [&](const QList<Times>& rows, const Journal& book = {}) {
            Sheet file;
            file.headers = {"거래소", "시장",   "종목",   "방향", "진입 시각", "종료 시각",
                            "수량",   "진입가", "종료가", "비용", "손익",      "통화"};
            for (const auto& row : rows)
                file.rows.append(QStringList{"바이낸스", "선물", "AAAUSDT", "매수", "2026-12-" + row.first,
                                             "2026-12-" + row.second, "1", "100", "110", "0", "10", "USDT"});
            return imported(file, book);
        };
        const auto fills = [&](const Times& row, const Journal& book = {}) {
            auto file = executionList();
            file.rows = {
                {"바이낸스", "선물", "AAAUSDT", "매수", "2026-12-" + row.first, "100", "1", "0", "0", "USDT", "1", ""},
                {"바이낸스", "선물", "AAAUSDT", "매도", "2026-12-" + row.second, "110", "1", "0", "10", "USDT", "2",
                 ""}};
            return imported(file, book);
        };
        // Written by the minute beside a closing with its seconds, without the milliseconds, or with an entry that was
        // corrected later.
        const QList<QPair<Times, Times>> same{
            {{"22 22:30", "23 00:54:31"}, {"22 22:30:27", "23 00:54:31"}},
            {{"22 22:30", "23 00:54"}, {"22 22:30:27", "23 00:54:31"}},
            {{"22 22:30:27", "23 00:54:31"}, {"22 22:30:27.420", "23 00:54:31.870"}},
            {{"22 22:30:27", "22 22:30:27"}, {"22 22:30:27.010", "22 22:30:27.975"}},
            // One or two digits of the milliseconds, or a closing within the minute.
            {{"22 22:30:27.12", "23 00:54:31.76"}, {"22 22:30:27.124", "23 00:54:31.764"}},
            {{"22 22:30:27.1", "23 00:54:31.7"}, {"22 22:30:27.124", "23 00:54:31.764"}},
            {{"22 22:30", "22 22:30:27"}, {"22 22:30:27.124", "22 22:30:27.764"}},
            // Rounded instead of cut off.
            {{"22 22:30:27", "23 00:54:32"}, {"22 22:30:27.124", "23 00:54:31.764"}},
            {{"22 22:31", "23 00:55"}, {"22 22:30:40", "23 00:54:44"}},
            {{"22 21:10:05", "23 00:55"}, {"22 22:30:40", "23 00:54:44"}},
            // Closed within the second of its entry, or a little later than somebody wrote.
            {{"22 22:30", "22 22:30:27"}, {"22 22:30:27.124", "22 22:30:29.764"}},
            {{"22 21:10:05", "23 00:54:31"}, {"22 22:30:27", "23 00:54:31"}},
            {{"22 21:10", "23 00:54"}, {"22 22:30:27.420", "23 00:54:31.870"}},
            {{"22 21:10:05", "23"}, {"22 22:30:27", "23 00:54:31"}},
            {{"21", "23"}, {"22 22:30:27", "23 00:54:31"}},
            {{"21", "23"}, {"22", "23"}}};
        for (const auto& pair : same)
            for (const auto& [first, second] : {pair, QPair<Times, Times>{pair.second, pair.first}}) {
                const auto label = first.first + '/' + first.second + " · " + second.first + '/' + second.second;
                const auto book = diary({first}).candidate;
                QCOMPARE(completed(book), QString("1:10"));
                const auto next = diary({second}, book);
                QVERIFY2(counted(next) == QList<int>({0, 0, 1, 0}), qPrintable(label));
                QVERIFY(next.candidate == book);
                if (second.first.size() < 4 || second.second.size() < 4)
                    continue; // An execution has a clock.
                const auto part = fills(second, book);
                QVERIFY2(counted(part) == QList<int>({0, 0, 2, 0}), qPrintable(label));
                QVERIFY(part.candidate == book);
                const auto back = diary({first}, fills(second).candidate);
                QVERIFY2(counted(back) == QList<int>({0, 0, 1, 0}), qPrintable(label));
                QCOMPARE(completed(back.candidate), QString("1:10"));
            }
        // A diary may name the time of the order, a minute before it was executed.
        const Times ordered{"22 14:36", "22 14:37"}, executed{"22 14:37:05", "22 14:37:50"};
        QCOMPARE(counted(fills(executed, diary({ordered}).candidate)), QList<int>({0, 0, 2, 0}));
        QCOMPARE(counted(diary({ordered}, fills(executed).candidate)), QList<int>({0, 0, 1, 0}));
        // Of a closing alone nobody knows the entry, so it is no other trade within the minute that the row names.
        auto closing = executionList();
        closing.rows = {
            {"바이낸스", "선물", "AAAUSDT", "매도", "2026-12-22 14:37:08", "110", "1", "0", "10", "USDT", "2", ""}};
        QCOMPARE(counted(imported(closing, diary({{"22 10:13:09", "22 14:37"}}).candidate)), QList<int>({0, 0, 1, 0}));
        // Executions need no correction. Without a clock the row could be any trade of that day.
        const auto dated = diary({{"22 21:10:05", "23"}}, fills({"23 00:10:27", "23 00:54:31"}).candidate);
        QCOMPARE(counted(dated), QList<int>({0, 0, 1, 0}));
        QVERIFY2(dated.rows.first().reason.contains("이미 기록한 체결과 같은지"),
                 qPrintable(dated.rows.first().reason));
        // Two accounts can hold the same amount at once. Their closings are as exact as they are written.
        const Times one{"22 10:00:01", "22 10:30:05"}, two{"22 10:10:00", "22 10:30:40"},
            three{"22 10:20:00", "22 10:31"};
        for (const auto& [first, second] : {QPair<Times, Times>{one, two}, QPair<Times, Times>{two, one},
                                            QPair<Times, Times>{one, three}, QPair<Times, Times>{three, one}})
            QCOMPARE(counted(diary({second}, diary({first}).candidate)), QList<int>({1, 0, 0, 0}));
        // The reason names what differs. A file that also holds the recorded trade has both.
        const Times wrong{"22 21:10:05", "23 00:54:31"}, right{"22 22:30:27", "23 00:54:31"};
        const auto book = diary({wrong}).candidate;
        QVERIFY(diary({right}, book).rows.first().reason.contains("진입 시각을 바로잡은"));
        for (const auto& rows : {QList<Times>{right, wrong}, QList<Times>{wrong, right}})
            QCOMPARE(counted(diary(rows, book)), QList<int>({1, 1, 0, 0}));
        // Quick trades with the same result are others, also within one minute or second.
        const QList<QPair<Times, Times>> others{
            {{"22 10:00:01", "22 10:00:05"}, {"22 10:00:20", "22 10:00:40"}},
            {{"22 10:00:23", "22 10:01:00"}, {"22 10:01:10", "22 10:01:40"}},
            {{"22 10:00:01.100", "22 10:00:01.300"}, {"22 10:00:01.400", "22 10:00:01.900"}},
            {{"22 10:00", "22 10:04"}, {"22 10:04:31", "22 10:05:00"}}};
        for (const auto& pair : others)
            for (const auto& [first, second] : {pair, QPair<Times, Times>{pair.second, pair.first}}) {
                const auto label = first.first + " · " + second.first;
                const auto kept = diary({first}).candidate;
                QVERIFY2(counted(diary({second}, kept)) == QList<int>({1, 0, 0, 0}), qPrintable(label));
                const auto next = fills(second, kept);
                QVERIFY2(counted(next) == QList<int>({2, 0, 0, 0}), qPrintable(label));
                QCOMPARE(completed(next.candidate), QString("2:20"));
                QVERIFY2(counted(diary({first}, fills(second).candidate)) == QList<int>({1, 0, 0, 0}),
                         qPrintable(label));
            }
        // Neither is one that ends together with another result.
        auto file = exportTrades(projectTrades(book), book, false, false);
        file.rows.first()[5] = "2026-12-22 22:30:27";
        QCOMPARE(counted(imported(file, book)), QList<int>({0, 0, 1, 0}));
        file.rows.first()[10] = "9";
        QCOMPARE(counted(imported(file, book)), QList<int>({1, 0, 0, 0}));
    }
    void filesMayNameOneInstrumentDifferently() {
        const auto list = executionList();
        struct Name {
            QString provider, market, symbol;
        };
        const Name first{"Binance", "선물", "AAAUSDT"};
        const auto part = [&list](const Name& name, int from, int count) {
            auto file = list;
            file.rows = list.rows.mid(from, count);
            for (auto& row : file.rows) {
                row[0] = name.provider;
                row[1] = name.market;
                row[2] = name.symbol;
            }
            return file;
        };
        QCOMPARE(completed(imported(part(first, 0, 4)).candidate), QString("2:17"));
        for (const auto& name : {Name{"바이낸스", "USDⓈ-M 선물", "AAA/USDT"}, Name{"Binance Futures", "", "aaausdt"},
                                 Name{"Binance", "", "AAAUSDT.P"}}) {
            // The position of one month is closed in the file of the next.
            const auto early = imported(part(first, 0, 1)).candidate;
            const auto next = imported(part(name, 1, 3), early);
            QVERIFY2(counted(next) == QList<int>({3, 0, 0, 0}), qPrintable(name.symbol));
            QCOMPARE(completed(next.candidate), QString("2:17"));
            // A file of the whole time holds nothing new, however it writes the names.
            for (const auto& whole : {first, name}) {
                const auto again = imported(part(whole, 0, 4), next.candidate);
                QVERIFY2(counted(again) == QList<int>({0, 4, 0, 0}), qPrintable(name.symbol));
                QVERIFY(again.candidate == next.candidate);
            }
            // One file may write both, and only the same amounts are the same execution.
            auto both = part(first, 0, 4);
            both.rows.append(part(name, 1, 1).rows);
            const auto result = imported(both);
            QCOMPARE(counted(result), QList<int>({4, 1, 0, 0}));
            QVERIFY(result.rows.last().reason.contains("다르게 적은 같은 체결"));
            both.rows.last()[5] = "112";
            QCOMPARE(counted(imported(both)), QList<int>({4, 0, 1, 0}));
            // A note beside the closing belongs to the position that the other file began.
            auto opening = part(first, 0, 1), closing = part(name, 1, 1);
            opening.rows.first().last().clear();
            closing.rows.first().last() = "익절";
            const auto noted = imported(closing, imported(opening).candidate).candidate;
            const auto trades = projectTrades(noted);
            QCOMPARE(trades.size(), 1);
            QCOMPARE(linkedReview(noted, trades.first()).memo, QString("익절"));
        }
        // Spot counts its executions on its own, whatever the files call it.
        const auto spot = [&part](const QString& provider, const QString& market, const QString& symbol) {
            auto file = part({provider, market, symbol}, 0, 2);
            for (auto& row : file.rows)
                row[6] = "3";
            return file;
        };
        const auto markets = imported(spot("Binance", "현물", "AAAUSDT"), imported(part(first, 0, 2)).candidate);
        QCOMPARE(counted(markets), QList<int>({2, 0, 0, 0}));
        for (const auto& again :
             {spot("바이낸스", "Spot", "AAA/USDT"), part({"바이낸스", "Futures", "AAA/USDT"}, 0, 2)})
            QCOMPARE(counted(imported(again, markets.candidate)), QList<int>({0, 2, 0, 0}));
        // The same file again is no conflict, even if the account was connected meanwhile and lists its own.
        auto connected = imported(part(first, 0, 4)).candidate;
        for (auto e : connected.events.values()) {
            e.scope = "fake-account";
            e.id.prepend('0');
            connected.events.insert(e.id, e);
        }
        QCOMPARE(counted(imported(part({"바이낸스", "Futures", "AAA/USDT"}, 0, 4), connected)),
                 QList<int>({0, 4, 0, 0}));
        // What a name leaves open could be another instrument, and an account always names it alike.
        const auto positions = [](const QList<Name>& names, const QString& scope = PersonalScope,
                                  QStringList* unclear = nullptr, const QString& currency = "USDT") {
            Listings listings;
            QList<Event> events;
            for (const auto& name : names) {
                Event e;
                e.scope = scope;
                e.provider = name.provider;
                e.market = name.market;
                e.symbol = name.symbol;
                e.currency = currency;
                listings.learn(e);
                events.append(e);
            }
            QSet<QString> keys;
            for (const auto& e : events)
                keys.insert(listings.instrument(e));
            if (unclear)
                *unclear = listings.unclear(0);
            return int(keys.size());
        };
        QCOMPARE(positions({first, {"바이낸스", "무기한", "AAA"}}), 1); // The settlement currency fills in the quote.
        for (const auto& name :
             {Name{"Binance", "현물", "AAAUSDT"}, Name{"Binance", "", "AAAUSDT"}, Name{"OKX", "선물", "AAAUSDT"},
              Name{"Binance", "선물", "AAAUSDC"}, Name{"Binance", "선물", "BBBUSDT"},
              Name{"Binance", "선물", "1000AAAUSDT"}, Name{"가져온 기록", "선물", "AAAUSDT"}})
            QVERIFY2(positions({first, name}) == 2, qPrintable(name.provider + name.market + name.symbol));
        QCOMPARE(positions({{"가져온 기록", "선물", "AAAUSDT"}, {"가져온 기록", "선물", "AAA/USDT"}}), 2);
        QCOMPARE(positions({{"Binance", "마진", "AAAUSDT"}, {"Binance", "", "AAAUSDT"}}), 2);
        QCOMPARE(positions({{"업비트", "", "아비트럼(ARB/KRW)"}, {"Upbit", "", "KRW-ARB"}}), 1);
        QCOMPARE(positions({first}, "fake-account"), 1);
        QCOMPARE(positions({first, {"Binance", "선물", "AAA/USDT"}}, "fake-account"), 2);
        // Two names beside one ticker may be two stocks in one account, unless the ticker is also written alone.
        const Name one{"업비트", "", "에이(AAA/KRW)"}, two{"업비트", "", "비이(AAA/KRW)"},
            alone{"업비트", "", "KRW-AAA"};
        QCOMPARE(positions({one, two}), 2);
        // At a broker no stock in won has a ticker.
        QCOMPARE(positions({{"키움증권", "", one.symbol}, {"키움증권", "", two.symbol}, {"키움증권", "", "AAA/KRW"}}),
                 3);
        auto mixed = part(one, 0, 1);
        mixed.rows += part(two, 1, 1).rows;
        QCOMPARE(projectTrades(imported(mixed).candidate).size(), 2);
        QCOMPARE(positions({one, two, alone}), 1);
        QCOMPARE(positions({one, alone, two}), 1);
        QCOMPARE(positions({one, {"업비트", "", "AAA(에이코인)/KRW"}, {"업비트", "", "Aaa Coin (AAA/KRW)"}}), 1);
        // Words that may tell another contract or position always keep them apart, and somebody has to be told.
        const Name plain{"키움증권", "해외선물", "NQ"};
        for (const auto* symbol :
             {"NQ(마이크로)", "NQ (미니)", "NQ(3월물)", "NQ(근월물)", "NQ(분기)", "NQ(롱)", "NQ(숏)", "NQ(10배)"}) {
            QStringList unclear;
            const Name other{"키움증권", "해외선물", symbol};
            QCOMPARE(positions({plain, other, plain, {"키움", "해외선물", "NQ"}, other}, PersonalScope, &unclear), 2);
            QCOMPARE(unclear, QStringList({QString("키움증권 해외선물 NQ · 키움증권 해외선물 %1").arg(symbol)}));
        }
        QStringList unclear;
        QCOMPARE(positions({first, {"Binance", "", "AAAUSDT"}, {"", "선물", "AAAUSDT"}}, PersonalScope, &unclear), 3);
        QCOMPARE(unclear, QStringList({"Binance 선물 AAAUSDT · Binance AAAUSDT", "Binance 선물 AAAUSDT · 선물 AAAUSDT",
                                       "Binance AAAUSDT · 선물 AAAUSDT"}));
        const Name okx{"OKX", "선물", "AAAUSDT"}, cash{"Binance", "현물", "AAAUSDT"},
            lots{"Binance", "선물", "1000AAAUSDT"};
        QCOMPARE(positions({first, okx, cash, lots}, PersonalScope, &unclear), 4);
        QVERIFY2(unclear.isEmpty(), qPrintable(unclear.join(", ")));
        // Korean brokers send the orders for one stock to either exchange, and a column says to which.
        QList<Name> routes, venues, twice;
        for (const auto* venue : {"KRX", "NXT", "SOR", "통합", "한국거래소", "넥스트레이드"}) {
            routes.append({venue, "", "삼성전자"});
            venues.append({"키움증권", venue, "삼성전자"});
            twice.append({venue, venue, "삼성전자"});
        }
        for (const auto& same : {routes, venues, twice}) {
            QCOMPARE(positions(same, PersonalScope, &unclear), 1);
            QVERIFY2(unclear.isEmpty(), qPrintable(unclear.join(", ")));
        }
        QCOMPARE(positions({routes.first(), venues.first()}), 2); // Only one of them names the broker.
        // A code joins the names in front of it if it also stands alone. Otherwise it could be a date, and somebody is
        // told.
        const auto stocks = [&](const QStringList& symbols) {
            QList<Name> names;
            for (const auto& symbol : symbols)
                names.append({"키움증권", "현물", symbol});
            const int count = positions(names, PersonalScope, &unclear, "KRW");
            std::reverse(names.begin(), names.end());
            return positions(names, PersonalScope, nullptr, "KRW") == count ? count : -1;
        };
        QCOMPARE(stocks({"삼성전자(005930)", "005930", "삼성전자", "KRX:A005930", "[코스피] 삼성전자(005930)"}), 1);
        QVERIFY2(unclear.isEmpty(), qPrintable(unclear.join(", ")));
        QCOMPARE(stocks({"현대차(005380)", "현대자동차 (A005380)", "005380"}), 1);
        QCOMPARE(stocks({"현대차(005380)", "현대자동차(005380)", "현대차"}), 2);
        QCOMPARE(unclear, QStringList({"키움증권 현물 현대차(005380) · 키움증권 현물 현대자동차(005380)"}));
        QCOMPARE(stocks({"삼성전자", "005930"}), 2);
        QCOMPARE(stocks({"SK(034730)", "034730", "삼성전자(SK)"}), 2);
        QCOMPARE(stocks({"원익IPS(240810)", "240810", "원익IPS"}), 1);
        QCOMPARE(stocks({"카카오(261220)", "카카오(261221)", "카카오"}), 1);
        // The place where the stock is listed is no mark, and neither is the kind of the account.
        for (const auto* place : {"[KOSPI] ", "[ISA] ", "(ISA) "}) {
            const QString account = QString(place).contains("ISA") ? place : "";
            for (const auto* name : {"삼성전자 005930", "삼성전자(005930)"})
                QCOMPARE(stocks({place + QString(name), account + "005930", account + "삼성전자"}), 1);
        }
        // What follows a code may be a mark, and several codes stand beside nothing else.
        for (const auto* symbol :
             {"005930(KB)", "005930 연금", "삼성전자(005930)(KB)", "005930(삼성전자)", "[KB] 005930", "(연금)005930",
              "005930.KS(연금)", "삼성전자 005930(KB)", "[005930] 삼성전자(KB)"}) {
            QCOMPARE(stocks({symbol, "005930"}), 2);
            QCOMPARE(unclear, QStringList({QString("키움증권 현물 %1 · 키움증권 현물 005930").arg(symbol)}));
        }
        QCOMPARE(stocks({"005930(삼성전자)", "삼성전자", "삼성전자(005930)", "005930"}), 1);
        QCOMPARE(stocks({"005930 KB", "000660 KB", "005930"}), 3);
        QCOMPARE(unclear.size(), 1);
        QCOMPARE(stocks({"삼성전자(005930)", "삼성전자(005935)", "005930", "005935"}), 4);
        QCOMPARE(unclear.size(), 2);
        QCOMPARE(stocks({"삼성전자(005930)", "삼성전자(005935)", "삼성전자"}), 3);
        QCOMPARE(unclear.size(), 2);
        QCOMPARE(stocks({"삼성전자(005930)(ISA)", "삼성전자(ISA)", "A005930(ISA)", "[ISA] 005930"}), 1);
        QCOMPARE(stocks({"삼성전자 005930(KB)", "[005930] 삼성전자(KB)", "삼성전자(005930)(KB)"}), 1);
        for (const auto& others :
             {QStringList{"005930(KB)", "000660(KB)"}, QStringList{"005930(ISA)", "000660(ISA)"},
              QStringList{"[ISA] 005930", "[ISA] 000660"}, QStringList{"005930 KB ISA", "000660 KB ISA"},
              QStringList{"005930(ISA)", "005930"}, QStringList{"삼성전자(005930)(ISA)", "005930"},
              QStringList{"005930(KB)", "SK하이닉스(KB)"}, QStringList{"A240810(KB)", "[KB] 261220"},
              QStringList{"KRX:240810 연금", "261220.KS(연금)"}, QStringList{"[연금] 240810", "연금 261220"},
              QStringList{"연금 005930", "연금 240810"}, QStringList{"연금 240810", "연금 005930"},
              QStringList{"[261221] 삼성전자", "[261221] 현대차"}}) {
            QCOMPARE(stocks(others), 2);
            QVERIFY2(unclear.isEmpty(), qPrintable(unclear.join(", ")));
        }
        // A name that hides behind a mark is told as well.
        QCOMPARE(stocks({"KB 005930", "SK하이닉스(KB)"}), 2);
        QCOMPARE(unclear.size(), 1);
        // A stock in dollars may well have several names beside its ticker.
        QCOMPARE(positions({{"토스증권", "", "애플(AAPL)"}, {"토스증권", "", "애플컴퓨터(AAPL)"}}), 1);
        QCOMPARE(positions({{"키움증권", "현금", "삼성전자"}, {"키움증권", "신용", "삼성전자"}}), 2);
        // Nor does a file hold up the window by naming one coin in thousands of ways.
        QList<Name> many;
        for (int i = 0; i < 4000; ++i)
            many.append({"거래소" + QString::number(i), "선물", "AAAUSDT"});
        QElapsedTimer timer;
        timer.start();
        QCOMPARE(positions(many, PersonalScope, &unclear), 4000);
        QVERIFY2(timer.elapsed() < 4000, qPrintable(QString::number(timer.elapsed())));
    }
    void aPositionGoesOnUnderTheNamesOfTheNextFile() {
        struct Name {
            QString provider, market, symbol, currency;
        };
        const auto part = [](const Name& name, bool opening) {
            auto file = executionList();
            file.rows = {opening ? QStringList{name.provider, name.market, name.symbol, "매수", "2026-12-22 22:30:27",
                                               "125", "2", "0.4", "0", name.currency, "710", "진입"}
                                 : QStringList{name.provider, name.market, name.symbol, "매도", "2026-12-23 00:54:31",
                                               "132", "2", "0.6", "14", name.currency, "711", "정리"}};
            return file;
        };
        for (const auto& [a, b] : QList<QPair<Name, Name>>{
                 {{"토스증권", "현물", "애플(AAPL)", "USD"}, {"토스증권", "현물", "AAPL", "USD"}},
                 {{"토스증권", "현물", "애플(AAPL)", "USD"}, {"토스증권", "현물", "Apple Inc. (AAPL)", "USD"}},
                 {{"토스증권", "현물", "애플(AAPL)", "KRW"}, {"토스증권", "현물", "AAPL", "KRW"}},
                 {{"토스증권", "현물", "APPLE INC. (AAPL)", "USD"}, {"토스증권", "현물", "AAPL", "USD"}},
                 {{"토스증권", "현물", "엔비디아(NVDA)", "USD"}, {"토스증권", "현물", "NVIDIA CORP(NVDA)", "USD"}},
                 {{"토스증권", "현물", "TSLA", "USD"}, {"toss", "Spot", "테슬라(TSLA)", "USD"}},
                 {{"신한증권", "현물", "NVDA", "USD"}, {"신한투자증권", "현물", "NVDA", "USD"}},
                 {{"LS증권", "현물", "005930", "KRW"}, {"이베스트투자증권", "현물", "005930", "KRW"}},
                 {{"미래에셋증권", "현물", "005930", "KRW"}, {"미래에셋대우", "현물", "005930", "KRW"}},
                 {{"토스증권", "현물", "SPY", "USD"}, {"토스증권", "현물", "SPDR S&P500 신탁(SPY)", "USD"}},
                 {{"토스증권", "현물", "SPY", "USD"}, {"토스증권", "현물", "SPY(SPDR S&P 500 ETF TRUST)", "USD"}},
                 {{"키움증권", "현물", "삼성전자(KRX)", "KRW"}, {"영웅문", "현물", "삼성전자(005930)", "KRW"}},
                 {{"키움증권", "현물", "005930", "KRW"}, {"키움증권", "현물", "삼성전자(005930)", "KRW"}},
                 {{"키움증권", "현물", "005930", "KRW"}, {"키움증권", "현물", "삼성전자(005930.KS)", "KRW"}},
                 {{"키움증권", "현물", "005930(ISA)", "KRW"}, {"키움증권", "현물", "A005930(ISA)", "KRW"}},
                 {{"키움증권", "현물", "[IRP] 069500", "KRW"}, {"키움증권", "현물", "KODEX 200(069500)(IRP)", "KRW"}},
                 {{"KRX", "", "삼성전자", "KRW"}, {"NXT", "", "삼성전자", "KRW"}},
                 {{"키움증권", "코스피", "005930", "KRW"}, {"키움증권", "NXT", "A005930", "KRW"}},
                 {{"빗썸", "현물", "마그마(MAGMA)", "KRW"}, {"Bithumb", "현물", "KRW-MAGMA", "KRW"}},
                 {{"업비트(Upbit)", "", "KRW-BTC", "KRW"}, {"업비트", "", "비트코인", "KRW"}},
                 {{"Coinbase", "현물", "USDTUSD", "USD"}, {"코인베이스", "현물", "USDT/USD", "USD"}},
                 {{"Binance USDⓈ-M", "", "BTCUSDT", "USDT"}, {"바이낸스", "선물", "BTC/USDT", "USDT"}},
                 {{"Binance", "", "BTC선물", "USDT"}, {"바이낸스 선물", "", "비트코인", "USDT"}}})
            for (const auto& [first, second] : {QPair<Name, Name>{a, b}, QPair<Name, Name>{b, a}}) {
                const auto label = first.provider + ' ' + first.symbol + " · " + second.provider + ' ' + second.symbol;
                const auto next = imported(part(second, false), imported(part(first, true)).candidate);
                QCOMPARE(counted(next), QList<int>({1, 0, 0, 0}));
                QVERIFY2(completed(next.candidate, first.currency) == "1:13", qPrintable(label));
                QVERIFY2(next.apart.isEmpty(), qPrintable(next.apart.join(", ")));
                // The file of the quarter holds nothing new.
                for (const auto& name : {first, second}) {
                    auto whole = part(name, true);
                    whole.rows += part(name, false).rows;
                    const auto again = imported(whole, next.candidate);
                    QVERIFY2(counted(again) == QList<int>({0, 2, 0, 0}), qPrintable(label));
                    QVERIFY(again.candidate == next.candidate && again.apart.isEmpty());
                }
            }
        // A market that one of them leaves out could be another one. The preview says so once.
        const Name named{"토스증권", "현물", "AAPL", "USD"}, open{"토스증권", "", "애플(AAPL)", "USD"};
        const auto apart = imported(part(open, false), imported(part(named, true)).candidate);
        QCOMPARE(counted(apart), QList<int>({1, 0, 0, 0}));
        QVERIFY(!completed(apart.candidate, "USD").startsWith("1:"));
        QCOMPARE(apart.apart, QStringList({"토스증권 현물 AAPL · 토스증권 애플(AAPL)"}));
        QVERIFY(imported(part({"토스증권", "현물", "TSLA", "USD"}, true), apart.candidate).apart.isEmpty());
        // Nobody has to be told that the same coin for won is another one.
        const auto dollars = imported(part({"바이낸스", "현물", "AAA", "USDT"}, true)).candidate;
        const auto won = imported(part({"바이낸스", "현물", "AAA", "KRW"}, false), dollars);
        QCOMPARE(counted(won), QList<int>({1, 0, 0, 0}));
        QCOMPARE(projectTrades(won.candidate).size(), 2);
        QVERIFY2(won.apart.isEmpty(), qPrintable(won.apart.join(", ")));
    }
    void aMarkBesideAStockIsNoTicker() {
        // Two stocks were bought and one of them was sold. Written beside both, an account or a broker joins nothing.
        const auto trade = [](const QStringList& names) {
            Sheet file;
            file.headers = {"거래소", "시장", "종목",   "방향", "체결 시각",
                            "체결가", "수량", "수수료", "통화", "원본 ID"};
            const auto fill = [&](const QString& name, const QString& side, const QString& day, const QString& price) {
                file.rows.append(QStringList{"키움증권", "현물", name, side, "2026-12-" + day + " 10:13:21", price, "1",
                                             "0", "KRW", QString::number(file.rows.size() + 11)});
            };
            fill(names.first(), "매수", "21", "70000");
            for (const auto& name : names.sliced(1))
                fill(name, "매수", "22", "50000");
            fill(names.first(), "매도", "23", "72000");
            return file;
        };
        const QList<QStringList> stocks{
            {"삼성전자", "삼성전자우"},     {"삼성전자우", "삼성전자"},
            {"현대차", "현대차2우B"},       {"카카오", "카카오뱅크", "카카오페이"},
            {"삼성전자", "S-Oil"},          {"TIGER 미국S&P500", "TIGER 미국S&P500배당귀족"},
            {"KODEX 200", "삼성전자"},      {"NAVER", "네이버웹툰"},
            {"삼성전자(005930)", "카카오"}, {"KODEX 200 ETF", "삼성전자"},
            {"005930", "000660", "A035720"}};
        for (const auto& names : stocks)
            for (const auto* mark : {"", "(ISA)", " (IRP)", "(KB)", "(X)", "(연금)", " 2", "(261226)"}) {
                auto marked = names;
                for (auto& name : marked)
                    name += mark;
                const auto book = imported(trade(marked)).candidate;
                QVERIFY2(projectTrades(book).size() == names.size(), qPrintable(marked.join(", ")));
                QVERIFY2(completed(book, "KRW") == "1:2000", qPrintable(marked.join(", ")));
            }
        // Nor does a stock that is called like the mark.
        for (const auto& names :
             {QStringList{"SK", "삼성전자(SK)", "카카오(SK)"}, QStringList{"삼성전자(SK)", "SK(SK)"},
              QStringList{"SK(SK)", "005930(SK)"}, QStringList{"삼성전자(SK)", "SK(SK)", "SK하이닉스(SK)"}}) {
            const auto book = imported(trade(names)).candidate;
            QCOMPARE(projectTrades(book).size(), names.size());
            QCOMPARE(completed(book, "KRW"), QString("1:2000"));
        }
        // A diary that knows only the date takes none of them for another one.
        QString broker;
        const auto dated = [&broker](const QString& name, const QString& pnl, const Journal& book = {}) {
            Sheet file;
            file.headers = {"증권사", "종목", "매수일", "매도일", "수량", "손익"};
            file.rows = {{broker, name, "2026-12-21", "2026-12-22", "1", pnl}};
            return imported(file, book);
        };
        for (const auto* firm : {"키움증권", ""}) {
            broker = firm;
            for (const auto& [name, other] : {std::pair{"삼성전자", "삼성전자우"}, std::pair{"005930", "005935"}})
                for (const auto* mark : {"", "(ISA)", "(KB)", "(연금)"}) {
                    const auto common = dated(QString(name) + mark, "2000").candidate;
                    const auto both = dated(QString(other) + mark, "-500", common);
                    QCOMPARE(counted(both), QList<int>({1, 0, 0, 0}));
                    QCOMPARE(completed(both.candidate, "KRW"), QString("2:1500"));
                    QCOMPARE(counted(dated(QString(name) + mark, "1999", common)), QList<int>({0, 0, 1, 0}));
                }
            // The letters alone may stand for either.
            for (const auto& [first, second] : {std::pair{"KB", "삼성전자(KB)"}, std::pair{"삼성전자(KB)", "KB"}})
                QCOMPARE(counted(dated(second, "2000", dated(first, "2000").candidate)), QList<int>({0, 1, 0, 0}));
            // Two stocks of one day may even have the same result.
            for (const auto& [first, second] :
                 {std::pair{"삼성전자(261221)", "현대차(261221)"}, std::pair{"005930(KB)", "SK하이닉스(KB)"},
                  std::pair{"240810(KB)", "261220(KB)"}, std::pair{"[ISA] 005930", "[ISA] 000660"},
                  std::pair{"005930(ISA)", "005930"}})
                for (const auto& [a, b] : {std::pair{first, second}, std::pair{second, first}})
                    QCOMPARE(counted(dated(b, "2000", dated(a, "2000").candidate)), QList<int>({1, 0, 0, 0}));
            for (const auto& [first, second] :
                 {std::pair{"005930(ISA)", "A005930(ISA)"}, std::pair{"069500(IRP)", "[IRP] A069500"},
                  std::pair{"원익IPS(240810)", "240810"}, std::pair{"원익IPS(240810)", "원익IPS(240811)"}})
                for (const auto& [a, b] : {std::pair{first, second}, std::pair{second, first}}) {
                    const auto book = dated(a, "2000").candidate;
                    QCOMPARE(counted(dated(b, "2000", book)), QList<int>({0, 1, 0, 0}));
                    QCOMPARE(counted(dated(b, "-500", book)), QList<int>({0, 0, 1, 0}));
                }
        }
    }
    void noSpellingJoinsTwoStocksOrAccounts() {
        // However a file writes a stock and the mark of an account, two stocks are never one position, and neither is
        // the same stock in an ISA and outside of it. What stays apart although it could be one is told.
        struct Name {
            int stock;
            bool code, named; // What the spelling tells.
            QString mark, text;
        };
        const QList<std::pair<QString, QString>> stocks{{"005930", "삼성전자"}, {"000660", "SK하이닉스"}};
        QList<Name> names;
        for (int stock = 0; stock < stocks.size(); ++stock)
            for (const QString spelling : {"%1", "A%1", "KRX:%1", "%2", "%2(%1)", "%2(%1.KS)", "[%1] %2", "%2 %1"})
                for (const QString mark : {"", "ISA", "KB", "연금"})
                    for (const QString place : {"%1(%2)", "%1 %2", "[%2] %1", "(%2)%1", "%2 %1"}) {
                        const auto& [code, name] = stocks.at(stock);
                        const auto text = QString(spelling).replace("%1", code).replace("%2", name);
                        const auto written = mark.isEmpty() ? text : place.arg(text, mark);
                        if (names.isEmpty() || names.last().text != written)
                            names.append({stock, spelling.contains("%1"), spelling.contains("%2"), mark, written});
                    }
        const auto fill = [](const QString& symbol) {
            Event e;
            e.scope = PersonalScope;
            e.provider = "키움증권";
            e.market = "현물";
            e.symbol = symbol;
            e.currency = "KRW";
            return e;
        };
        for (qsizetype i = 0; i < names.size(); ++i)
            for (qsizetype k = 0; k < i; ++k) {
                const auto &a = names.at(k), &b = names.at(i);
                const bool stock = a.stock == b.stock, mark = a.mark == b.mark,
                           account = a.mark == "ISA" || b.mark == "ISA";
                if (!stock && !mark)
                    continue;
                Listings listings;
                const auto first = fill(a.text), second = fill(b.text);
                listings.learn(first);
                listings.learn(second);
                const bool one = listings.instrument(first) == listings.instrument(second);
                const auto label = a.text + " · " + b.text;
                if (!stock || (!mark && account))
                    QVERIFY2(!one, qPrintable(label));
                else if (mark && ((a.code && b.code) || (a.named && b.named && (account || a.mark.isEmpty()))))
                    QVERIFY2(one || listings.unclear(0).size() == 1, qPrintable(label));
            }
    }
    void aStockIsFoundByItsNameAndByItsCode() {
        // One trade was recorded with the name of the stock and one with its code. Another file writes both, or the
        // other way round.
        Sheet recorded;
        recorded.headers = {"거래소", "종목", "방향", "진입 시각", "종료 시각", "수량", "진입가", "종료가", "손익"};
        recorded.rows = {
            {"키움증권", "", "매수", "2026-12-21 10:13:09", "2026-12-21 11:20:31", "2", "70100", "70500", "789"},
            {"키움증권", "", "매수", "2026-12-22 13:05:44", "2026-12-22 14:37:08", "3", "70600", "70200", "-1234"}};
        auto dated = recorded, corrected = recorded, changed = recorded;
        dated.headers[3] = "매수일";
        dated.headers[4] = "매도일";
        for (auto& row : dated.rows)
            row[3] = row[4] = row.at(3).left(10);
        corrected.rows[0][3] = "2026-12-21 09:41:12";
        corrected.rows[1][3] = "2026-12-22 12:22:50";
        changed.rows[0].last() = "780";
        changed.rows[1].last() = "-1300";
        auto rounded = changed;
        for (auto& row : rounded.rows)
            row[3].chop(3);
        Sheet executions;
        executions.headers = {"거래소", "종목", "방향", "체결 시각", "체결가", "수량", "수수료", "원본 ID"};
        executions.rows = {{"키움증권", "", "매수", "2026-12-21 10:30:09", "70100", "2", "5", "11"},
                           {"키움증권", "", "매수", "2026-12-22 13:30:44", "70600", "3", "5", "12"},
                           {"키움증권", "", "매도", "2026-12-21 11:10:31", "70500", "2", "6", "13"},
                           {"키움증권", "", "매도", "2026-12-22 14:10:08", "70200", "3", "6", "14"}};
        const auto named = [](Sheet sheet, const QStringList& names) {
            for (qsizetype i = 0; i < sheet.rows.size(); ++i)
                sheet.rows[i][1] = names.at(i % 2);
            return sheet;
        };
        const QStringList either{"삼성전자", "005930"}, both{"삼성전자(005930)", "삼성전자(005930)"},
            again{"삼성전자 005930", "[A005930] 삼성전자"};
        for (const auto& [before, after] : {std::pair{either, both}, std::pair{both, either}, std::pair{both, again}}) {
            const auto book = imported(named(recorded, before)).candidate;
            const auto days = imported(named(dated, before)).candidate;
            for (const auto& [sheet, kept, expected] : {std::tuple{recorded, book, QList<int>{0, 2, 0, 0}},
                                                        {dated, book, {0, 2, 0, 0}},
                                                        {corrected, book, {0, 0, 2, 0}},
                                                        {changed, book, {0, 0, 2, 0}},
                                                        {rounded, book, {0, 0, 2, 0}},
                                                        {executions, book, {0, 0, 4, 0}},
                                                        {recorded, days, {0, 0, 2, 0}},
                                                        {executions, days, {0, 0, 4, 0}}}) {
                const auto next = imported(named(sheet, after), kept);
                QCOMPARE(counted(next), expected);
                for (const auto& row : next.rows)
                    QVERIFY2(!row.reason.contains("다른 종목 이름"), qPrintable(row.reason));
            }
        }
    }
    void aStockFileTellsWhatItsResultsLeaveOut() {
        // The broker lists a tax beside its fee and no result. One order went to two exchanges.
        Sheet file;
        const auto fills = [&file](const QString& market, const QString& tax) {
            file.headers = {"거래소",   "종목명", "매매구분",   "체결시각", "체결가",
                            "체결수량", "수수료", "제세금(원)", "체결번호", "시장"};
            file.rows = {
                {"KRX", "삼성전자", "현금매수", "2026-12-21 10:13:09", "70100", "6", "60", "0", "1", market},
                {"NXT", "삼성전자", "현금매수", "2026-12-21 10:13:09", "70100", "4", "40", "-", "2", market},
                {"NXT", "삼성전자", "현금매도", "2026-12-21 17:20:31", "70900", "10", "110", tax, "3", market}};
            return file;
        };
        for (const auto* market : {"", "코스피", "KRX", "현물"}) {
            const auto listed = imported(fills(market, "1,063"));
            const bool spot = QString(market) == "현물";
            QCOMPARE(counted(listed), QList<int>({3, 0, 0, 0}));
            const auto trades = projectTrades(listed.candidate);
            QCOMPARE(trades.size(), 1);
            QCOMPARE(trades.first().quantity + ' ' + trades.first().pnl, QString(spot ? "10 7790" : "10 "));
            QCOMPARE(listed.unpriced, !spot);
            QCOMPARE(listed.taxes, QStringList({"제세금(원)"}));
        }
        QVERIFY(imported(fills("현물", "0")).taxes.isEmpty());
        // A rate is no amount.
        auto rated = fills("현물", "0.18");
        rated.headers[7] = "거래세(%)";
        QVERIFY(imported(rated).taxes.isEmpty());
        rated.headers[7] = "거래세(KRW)";
        QCOMPARE(imported(rated).taxes, QStringList({"거래세(KRW)"}));
        // Whether results include the costs says nothing about those that the prices give.
        auto mapping = suggestMapping(fills("현물", "1,063"), {});
        mapping.includesCosts = true;
        QCOMPARE(previewImport(file, mapping, {}).taxes, QStringList({"제세금(원)"}));
        // A file that names its results needs no spot market.
        fills("KRX", "1,063");
        file.headers.last() = "실현손익";
        mapping = suggestMapping(file, {});
        for (const bool included : {false, true}) {
            for (auto& row : file.rows)
                row.last() = row.at(2) == "현금매수" ? "0" : included ? "7890" : "8000";
            mapping.includesCosts = included;
            const auto stated = previewImport(file, mapping, {});
            QCOMPARE(completed(stated.candidate, "KRW"), QString("1:7790"));
            QVERIFY(!stated.unpriced);
            QCOMPARE(stated.taxes.isEmpty(), included);
        }
        file.rows.first()[2] = "정정";
        QVERIFY(previewImport(file, mapping, {}).rows.first().reason.contains("방향(매수나 매도)"));
        // Nor is the tax taken out of whole trades.
        Sheet diary;
        diary.headers = {"시장", "종목", "매수일", "매도일", "수량", "수수료", "세금", "손익"};
        diary.rows = {{"현물", "삼성전자", "2026-12-21", "2026-12-22", "10", "210", "1063", "8000"},
                      {"현물", "NAVER", "2026-12-21", "2026-12-22", "1", "60", "300", "-2000"}};
        mapping = suggestMapping(diary, {});
        for (const bool included : {false, true}) {
            mapping.includesCosts = included;
            const auto whole = previewImport(diary, mapping, {});
            QCOMPARE(completed(whole.candidate, "KRW"), QString(included ? "2:6000" : "2:5730"));
            QCOMPARE(whole.taxes, included ? QStringList{} : QStringList{"세금"});
            QVERIFY(!whole.unpriced);
        }
    }
    void contractsOfTwoMonthsAreTwoPositions() {
        const auto results = [](const Journal& book) {
            QStringList rows;
            for (const auto& t : projectTrades(book))
                rows << t.symbol + ' ' + t.side + ' ' + t.pnl;
            rows.sort();
            return rows;
        };
        // The number behind the name is an expiry or a strike, also if only the market tells that it is a contract.
        for (const auto& [market, first, second, again] : QList<std::tuple<QString, QString, QString, QString>>{
                 {"선물", "미니F 202701", "미니F 202702", "미니F(202701)"},
                 {"선물", "미니F 270114", "미니F 270218", "미니F(270114)"},
                 {"선물", "코스피200 270311", "코스피200 270610", "코스피200 선물 270311"},
                 {"선물옵션", "코스피200 270311", "코스피200 270610", "코스피200선물 270311"},
                 {"파생상품", "코스닥150 270311", "코스닥150 270610", "코스닥150(270311)"},
                 {"", "코스피200 270311", "코스피200 270610", "코스피200(270311)"},
                 {"", "코스피200선물 270311", "코스피200선물 270610", "코스피200 선물 270311"},
                 {"", "달러선물 270215", "달러선물 270315", "달러선물(270215)"},
                 {"", "미국 10년 국채선물 270320", "미국 10년 국채선물 270619", "미국 10년 국채선물(270320)"},
                 {"선물", "삼성전자 270311", "삼성전자 270610", "삼성전자(270311)"},
                 {"국내파생", "삼성전자 270311", "삼성전자 270610", "삼성전자(270311)"},
                 {"옵션", "주식콜 100000", "주식콜 110000", "주식콜(100000)"},
                 {"주식옵션", "삼성전자 270311 70000", "삼성전자 270311 80000", "삼성전자(270311) 70000"}}) {
            const auto label = market + ' ' + first;
            const auto fill = [&market](const QString& symbol, const QString& side, const QString& time,
                                        const QString& price, const QString& profit, const QString& id) {
                return QStringList{"키움증권", market, symbol, side, "2026-12-" + time, price, "1", "0",
                                   profit,     "KRW",  id,     ""};
            };
            auto file = executionList();
            file.rows = {fill(first, "매수", "22 10:00:01", "330", "0", "1"),
                         fill(second, "매도", "22 10:00:02", "332", "0", "2"),
                         fill(first, "매도", "23 10:00:01", "331", "1", "3"),
                         fill(second, "매수", "23 10:00:02", "334", "-2", "4")};
            const auto both = imported(file);
            QCOMPARE(counted(both), QList<int>({4, 0, 0, 0}));
            QVERIFY2(results(both.candidate) == QStringList({first + " BUY 1", second + " SELL -2"}),
                     qPrintable(label + ": " + results(both.candidate).join(", ")));
            QVERIFY2(both.apart.isEmpty(), qPrintable(both.apart.join(", ")));
            // The diary holds one of them.
            Sheet diary;
            diary.headers = {"증권사", "시장",   "종목",   "방향", "진입 시각", "종료 시각",
                             "수량",   "진입가", "종료가", "비용", "손익",      "통화"};
            diary.rows = {{"키움증권", market, again, "매수", "2026-12-22 10:00:01", "2026-12-23 10:00:01", "1", "330",
                           "331", "0", "1", "KRW"}};
            const auto next = imported(file, imported(diary).candidate);
            QVERIFY2(counted(next) == QList<int>({2, 2, 0, 0}), qPrintable(label));
            auto expected = QStringList{second + " SELL -2", again + " BUY 1"};
            expected.sort();
            QCOMPARE(results(next.candidate), expected);
        }
    }
    void everyAccountMayCountItsTradesFromOne() {
        Sheet file;
        file.headers = {"거래소", "시장", "종목", "방향", "진입일", "종료일", "수량", "손익", "계좌 별칭", "원본 ID"};
        const auto rows = [&file](const QStringList& aliases, const QString& day = "2026-12-22") {
            auto sheet = file;
            for (const auto& alias : aliases)
                sheet.rows.append(
                    QStringList{"키움증권", "현물", "005930", "매수", day, "2026-12-24", "2", "789", alias, "1"});
            return sheet;
        };
        const auto first = imported(rows({"모의A"})).candidate;
        // One file names both, in any order, also after one of them is recorded.
        for (const auto& aliases : {QStringList{"모의A", "모의B"}, QStringList{"모의B", "모의A"}}) {
            const auto both = imported(rows(aliases));
            QCOMPARE(counted(both), QList<int>({2, 0, 0, 0}));
            QCOMPARE(completed(both.candidate, "KRW"), QString("2:1578"));
            QCOMPARE(counted(imported(rows(aliases), both.candidate)), QList<int>({0, 2, 0, 0}));
            const auto added = imported(rows(aliases), first);
            QCOMPARE(counted(added), QList<int>({1, 1, 0, 0}));
            QCOMPARE(completed(added.candidate, "KRW"), QString("2:1578"));
        }
        // A file with the other account alone could also be one whose account was renamed.
        const auto second = rows({"모의B"});
        const auto held = imported(second, first);
        QCOMPARE(counted(held), QList<int>({0, 0, 1, 0}));
        QVERIFY2(held.rows.first().reason.contains("모의A"), qPrintable(held.rows.first().reason));
        auto renamed = first;
        renamed.trades.first().alias = "새 이름";
        QCOMPARE(counted(imported(rows({"모의A"}), renamed)), QList<int>({0, 0, 1, 0}));
        // The next file may also write the broker, the market or the stock differently.
        const auto spelled = [](Sheet sheet, const QStringList& names) {
            for (auto& row : sheet.rows)
                for (int i = 0; i < names.size(); ++i)
                    row[i] = names.at(i);
            return sheet;
        };
        const auto grown = imported(rows({"모의A", "모의B"})).candidate;
        for (const auto& names : {QStringList{"키움", "현물", "005930"}, QStringList{"키움증권", "", "005930"},
                                  QStringList{"키움증권", "현물", "A005930"}, QStringList{"KIWOOM", "SPOT", "5930"},
                                  QStringList{"키움증권", "현물", "삼성전자(005930)"}}) {
            auto other = imported(spelled(rows({"모의A"}), names)).candidate;
            other.trades.first().alias = "새 이름";
            QCOMPARE(counted(imported(rows({"모의A"}), other)), QList<int>({0, 0, 1, 0}));
            const auto again = imported(spelled(rows({"모의A"}), names), renamed);
            QCOMPARE(counted(again), QList<int>({0, 0, 1, 0}));
            QVERIFY2(again.rows.first().reason.contains("새 이름"), qPrintable(again.rows.first().reason));
            QCOMPARE(completed(again.candidate, "KRW"), QString("1:789"));
            // The trade of the same account goes before that of another one, and a file may still name both.
            QCOMPARE(counted(imported(spelled(rows({"모의B"}), names), grown)), QList<int>({0, 1, 0, 0}));
            QCOMPARE(counted(imported(spelled(rows({"모의B", "모의A"}), names), grown)), QList<int>({0, 2, 0, 0}));
            QCOMPARE(counted(imported(spelled(rows({"모의B", "모의A"}), names), first)), QList<int>({1, 1, 0, 0}));
        }
        auto wide = first;
        for (const auto* code : {"000660", "035420", "035720"})
            wide = imported(spelled(rows({"모의A"}), {"키움증권", "현물", code}), wide).candidate;
        QCOMPARE(wide.trades.size(), 4);
        auto& last = wide.trades.last();
        last.alias = "새 이름";
        const auto renamedLast = spelled(rows({"모의A"}), {"키움증권", "현물", last.symbol});
        QCOMPARE(counted(imported(renamedLast, wide)), QList<int>({0, 0, 1, 0}));
        QCOMPARE(counted(imported(spelled(rows({"모의A"}), {"토스증권"}), renamed)), QList<int>({1, 0, 0, 0}));
        QCOMPARE(counted(imported(spelled(rows({"모의A"}), {"키움", "현물", "000660"}), renamed)),
                 QList<int>({1, 0, 0, 0}));
        // Whatever it is called, the same number with the same times, amount and prices is the same trade.
        const auto priced = [](const QString& symbol, const QString& alias, int column = 0, const QString& value = {}) {
            Sheet diary;
            diary.headers = {"거래소", "종목",   "방향", "진입 시각", "종료 시각", "수량",
                             "진입가", "종료가", "손익", "계좌 별칭", "원본 ID"};
            diary.rows = {{"키움증권", symbol, "매수", "2026-12-22 10:13:09", "2026-12-23 14:37:08", "2", "70100",
                           "70500", "789", alias, "1"}};
            if (!value.isEmpty())
                diary.rows.first()[column] = value;
            return diary;
        };
        const auto coded = imported(priced("005930", "새 이름")).candidate;
        const auto called = imported(priced("삼성전자", "모의A"), coded);
        QCOMPARE(counted(called), QList<int>({0, 0, 1, 0}));
        QVERIFY2(called.rows.first().reason.contains("새 이름"), qPrintable(called.rows.first().reason));
        for (const auto& [column, value] :
             {std::pair{3, "2026-12-22 10:13"}, std::pair{3, "2026-12-22"}, std::pair{4, "2026-12-23"}})
            QCOMPARE(counted(imported(priced("삼성전자", "모의A", column, value), coded)), QList<int>({0, 0, 1, 0}));
        for (const auto& [column, value] :
             {std::pair{0, "토스증권"}, std::pair{2, "매도"}, std::pair{3, "2026-12-22 10:13:12"},
              std::pair{4, "2026-12-23 14:37:18"}, std::pair{5, "3"}, std::pair{6, "70200"}, std::pair{7, "70600"}}) {
            const auto other = imported(priced("삼성전자", "모의A", column, value), coded);
            QVERIFY2(counted(other) == QList<int>({1, 0, 0, 0}), value);
        }
        // Any account that the file leaves out may be the renamed one.
        const auto third = imported(rows({"모의A", "모의C"}), grown);
        QCOMPARE(counted(third), QList<int>({0, 1, 1, 0}));
        QVERIFY2(third.rows.last().reason.contains("모의B"), qPrintable(third.rows.last().reason));
        // The reason says how to add it, and then it stays one trade.
        QVERIFY(held.rows.first().reason.contains("원본 ID 열을 ‘제외’로"));
        auto mapping = suggestMapping(second, {});
        mapping.fields.last() = "ignore";
        const auto added = previewImport(second, mapping, first);
        QCOMPARE(counted(added), QList<int>({1, 0, 0, 0}));
        QCOMPARE(completed(added.candidate, "KRW"), QString("2:1578"));
        QCOMPARE(counted(previewImport(second, mapping, added.candidate)), QList<int>({0, 1, 0, 0}));
        // On another date the number is another trade, but without an account it may be the same.
        QCOMPARE(counted(imported(rows({"모의B"}, "2026-12-23"), first)), QList<int>({1, 0, 0, 0}));
        QCOMPARE(counted(imported(rows({""}, "2026-12-23"), first)), QList<int>({0, 0, 1, 0}));
        // The number of a trade also names it for executions of the same account.
        RecordedIds ids;
        const auto listing = listingOf("키움증권", "현물", "005930");
        ids.insert("1", listing, "모의A");
        QVERIFY(ids.contains("1", listing, "모의A") && ids.contains("1", listing) &&
                !ids.contains("1", listing, "모의B"));
        QVERIFY(!ids.contains("1", listingOf("토스증권", "현물", "005930")) && !ids.contains("2", listing));
        ids.insert("1", listing, "모의B");
        QVERIFY(ids.contains("1", listing, "모의B") && !ids.contains("1", listing, "모의C"));
        // Only a trade of another account is found as one.
        RecordedTrades trades;
        RecordedTrade own{first.trades.first(), listing};
        trades.insert(own);
        for (const auto& [name, another] :
             {std::pair{"모의A", false}, std::pair{"", false}, std::pair{"모의B", true}}) {
            own.trade.alias = name;
            QCOMPARE(trades.inAnotherAccount(own, {}) != nullptr, another);
        }
        QVERIFY(!trades.inAnotherAccount(own, {first.trades.firstKey()}));
    }
    void theAdviceForASeparateTradeHelps() {
        const auto diary = [&](const QStringList& extra, const QStringList& cells, const QString& pnl,
                               const Journal& book = {}, const QString& entry = "2026-12-22",
                               const QString& closing = "2026-12-23") {
            Sheet file;
            file.headers =
                QStringList{"거래소", "시장", "종목", "방향", "진입 시각", "종료 시각", "수량", "손익", "통화"} + extra;
            file.rows = {QStringList{"바이낸스", "선물", "AAAUSDT", "매수", entry, closing, "1", pnl, "USDT"} + cells};
            return imported(file, book);
        };
        const auto reason = [](const ImportPreview& p) { return p.rows.first().reason; };
        const QStringList id{"원본 ID"}, alias{"계좌 별칭"};
        const QList<int> held{0, 0, 1, 0}, fresh{1, 0, 0, 0};
        // A number in the file helps only if the recorded trade has one.
        const auto plain = diary({}, {}, "13").candidate;
        for (const auto& next :
             {diary({}, {}, "8", plain), diary(id, {"T-2"}, "8", plain), diary(alias, {"B"}, "8", plain)}) {
            QCOMPARE(counted(next), held);
            QVERIFY2(reason(next).contains("기존 기록과 파일 모두에 진입 시각이나 서로 다른 계좌 별칭"),
                     qPrintable(reason(next)));
        }
        auto named = plain;
        named.trades.first().alias = "A";
        QCOMPARE(counted(diary(alias, {"B"}, "8", named)), fresh);
        auto timed = plain;
        timed.trades.first().opened += 10 * 3600000LL;
        timed.trades.first().openedDay = false;
        const auto dated = diary({}, {}, "8", timed);
        QCOMPARE(counted(dated), held);
        QVERIFY2(reason(dated).contains("별도 매매라면 파일에 진입 시각"), qPrintable(reason(dated)));
        QCOMPARE(counted(diary({}, {}, "8", timed, "2026-12-22 15:00")), fresh);
        const auto numbered = diary(id, {"T-1"}, "13").candidate;
        QVERIFY(reason(diary({}, {}, "8", numbered)).contains("파일에 원본 ID 열을 추가"));
        QCOMPARE(counted(diary(id, {"T-2"}, "8", numbered)), fresh);
        QVERIFY(reason(diary({}, {}, "8", named)).contains("파일에 계좌 별칭 열을 추가"));
        // With their clocks only another account can hold two trades at once.
        const QString from("2026-12-22 10:00:05"), until("2026-12-22 11:00:09"), minute("2026-12-22 10:00");
        const auto exact = diary({}, {}, "13", {}, from, until).candidate;
        const auto beside = diary({}, {}, "8", exact, minute, until);
        QCOMPARE(counted(beside), held);
        QVERIFY2(reason(beside).contains("다른 계좌의 매매라면 기존 기록과 파일 모두에"), qPrintable(reason(beside)));
        // Which side has to name the exchange.
        const auto nowhere = [&](const Journal& book, const QString& provider) {
            Sheet file;
            file.headers = {"거래소", "종목", "방향", "진입 시각", "종료 시각", "수량", "손익", "통화"};
            file.rows = {{provider, "AAAUSDT", "매수", minute, until, "1", "8", "USDT"}};
            return imported(file, book);
        };
        const auto unknown = nowhere({}, "").candidate;
        QVERIFY(reason(nowhere(exact, "")).contains("다른 거래소의 매매라면 거래소 열을 추가"));
        QVERIFY(reason(diary({}, {}, "13", unknown, from, until)).contains("기존 기록에 거래소를 적어"));
        Sheet neither;
        neither.headers = {"종목", "방향", "진입 시각", "종료 시각", "수량", "손익", "통화"};
        neither.rows = {{"AAAUSDT", "매수", from, until, "1", "13", "USDT"}};
        QVERIFY(reason(imported(neither, unknown)).contains("기존 기록과 파일 모두에 거래소를 적어"));
        QCOMPARE(counted(nowhere(exact, "OKX")), fresh);
        // Executions are compared, not renamed.
        auto fills = executionList();
        for (auto& row : fills.rows)
            row[0] = "바이낸스", row[2] = "AAAUSDT";
        const auto raw = imported(fills).candidate;
        const auto partly = diary({}, {}, "8", raw, "2026-12-26 10:00", "2026-12-26 11:00");
        QCOMPARE(counted(partly), held);
        QVERIFY2(reason(partly).contains("이미 가져온 체결과 대조"), qPrintable(reason(partly)));
    }
    void aRecordedTradeIsFoundUnderAnotherNameOrInPart() {
        const auto counts = [](const ImportPreview& p) {
            return QList<int>{p.ready, p.duplicates, p.conflicts, p.unknown};
        };
        const auto realized = [](const Journal& book) {
            const auto from = midnight(QDate(2026, 12, 20));
            const auto stats =
                statistics(projectTrades(book), book, PersonalScope, "USDT", from, from + 10 * 86400000LL);
            return sumAssetAmounts(stats.dailyRealized.values());
        };
        const auto fills = [&](const QList<QStringList>& rows, const Journal& book = {}) {
            auto file = executionList();
            file.rows.clear();
            for (const auto& row : rows) // Time, side, price, quantity, realized with its fee, number.
                file.rows.append(QStringList{"Binance", "선물", "AAAUSDT", row[1], row[0], row[2], row[3], "0", row[4],
                                             "USDT", row[5], ""});
            return previewImport(file, suggestMapping(file, {}), book);
        };
        const auto diary = [&](const QList<QStringList>& rows, const Journal& book = {}) {
            Sheet file;
            file.headers = {"거래소", "시장",   "종목", "방향", "진입 시각", "종료 시각",
                            "진입가", "종료가", "수량", "비용", "손익",      "통화"};
            for (const auto& row : rows)
                file.rows.append(QStringList{row[0], row[1], row[2], "매수", row[3], row[4], "100", "110", "1", "0",
                                             row[5], "USDT"});
            return previewImport(file, suggestMapping(file, {}), book);
        };
        // Bought in two parts and sold in two parts.
        const QList<QStringList> all{{"2026-12-26 09:58:20", "매수", "100", "0.4", "0", "1"},
                                     {"2026-12-26 10:00:06", "매수", "100", "0.6", "0", "2"},
                                     {"2026-12-26 10:00:09", "매도", "110", "0.4", "4", "3"},
                                     {"2026-12-26 10:01:09", "매도", "110", "0.6", "6", "4"}};
        const QStringList exact{"Binance", "선물", "AAAUSDT", "2026-12-26 09:58:20", "2026-12-26 10:01:09", "10"};
        QCOMPARE(realized(fills(all).candidate), QString("10"));
        QCOMPARE(counts(diary({exact}, fills(all).candidate)), QList<int>({0, 1, 0, 0}));
        // Another spelling is the same trade. One of another exchange or market is not.
        for (const auto& [provider, market, symbol, found] :
             QList<std::tuple<QString, QString, QString, bool>>{{"바이낸스", "선물", "AAAUSDT", true},
                                                                {"Binance", "USDM", "AAA/USDT", true},
                                                                {"", "", "aaa", true},
                                                                {"Binance", "선물", "에이(AAA)", true},
                                                                {"업비트", "선물", "AAAUSDT", false},
                                                                {"Binance", "현물", "AAAUSDT", false}}) {
            auto row = exact;
            row[0] = provider;
            row[1] = market;
            row[2] = symbol;
            const auto first = diary({row});
            QCOMPARE(first.ready, 1);
            const auto next = fills(all, first.candidate);
            QVERIFY2(counts(next) == (found ? QList<int>({0, 4, 0, 0}) : QList<int>({4, 0, 0, 0})), qPrintable(symbol));
            QCOMPARE(realized(next.candidate), found ? QString("10") : QString("20"));
            const auto back = diary({row}, fills(all).candidate);
            QVERIFY2(counts(back) == (found ? QList<int>({0, 1, 0, 0}) : QList<int>({1, 0, 0, 0})), qPrintable(symbol));
        }
        // Executions of a shorter period are a part of the trade, whatever they leave out.
        const QList<QStringList> written{exact,
                                         {"Binance", "선물", "AAAUSDT", "2026-12-26 09:58", "2026-12-26 10:01", "10"},
                                         {"", "", "AAA", "2026-12-26 09:58", "2026-12-26", "10"},
                                         {"", "", "AAA", "2026-12-26", "2026-12-26", "10"},
                                         {"", "", "AAA", "2026-12-25", "2026-12-27", "10"},
                                         {"", "", "AAA", "2026-12-25", "2026-12-26", "10"}};
        for (const auto& row : written)
            for (const auto& [from, count] : QList<std::pair<int, int>>{{1, 2}, {0, 3}, {1, 1}, {1, 3}, {2, 1}}) {
                const auto part = all.mid(from, count);
                const auto label = row.join(' ') + QString(" · %1+%2").arg(from).arg(count);
                const auto whole = diary({row});
                QCOMPARE(whole.ready, 1);
                const auto next = fills(part, whole.candidate);
                QVERIFY2(counts(next) == QList<int>({0, 0, count, 0}), qPrintable(label));
                QVERIFY(next.candidate == whole.candidate);
                // In the other order the row of the diary is held back until the executions are complete.
                const auto early = fills(part);
                QVERIFY2(counts(diary({row}, early.candidate)) == QList<int>({0, 0, 1, 0}), qPrintable(label));
                QCOMPARE(realized(fills(all, early.candidate).candidate), QString("10"));
            }
        // Trades before and after it are others, also within the same minute and at the very moment of its end.
        const QList<QStringList> later{{"2026-12-26 10:01:09", "매수", "100", "1", "0", "5"},
                                       {"2026-12-26 10:01:40", "매도", "110", "1", "10", "6"}},
            sooner{{"2026-12-26 09:57:10", "매수", "100", "1", "0", "7"},
                   {"2026-12-26 09:58:20", "매도", "110", "1", "10", "8"}};
        for (const auto& [other, row] : QList<std::pair<QList<QStringList>, QStringList>>{
                 {later, exact}, {sooner, exact}, {sooner, written.at(1)}}) {
            QCOMPARE(counts(fills(other, diary({row}).candidate)), QList<int>({2, 0, 0, 0}));
            QCOMPARE(counts(diary({row}, fills(other).candidate)), QList<int>({1, 0, 0, 0}));
        }
        // A second trade that begins at a full minute still has its seconds.
        const QStringList early{"Binance", "선물", "AAAUSDT", "2026-12-26 10:00:00", "2026-12-26 10:00:14", "10"},
            late{"Binance", "선물", "AAAUSDT", "2026-12-26 10:00:32", "2026-12-26 10:00:47", "10"};
        QCOMPARE(counts(diary({late}, diary({early}).candidate)), QList<int>({1, 0, 0, 0}));
        QCOMPARE(counts(diary({early}, diary({late}).candidate)), QList<int>({1, 0, 0, 0}));
        // A row without the time of its closing gives way to the row that names the executions.
        const QList<QStringList> openEnd{{"", "", "AAA", "2026-12-26 09:58", "2026-12-26", "10"},
                                         {"", "", "AAA", "2026-12-26 15:00", "2026-12-26", "12"}};
        const QList<QStringList> second{{"2026-12-26 15:00:07", "매수", "100", "1", "0", "15"},
                                        {"2026-12-26 15:20:00", "매도", "112", "1", "12", "16"}},
            third{{"2026-12-26 12:00:10", "매수", "100", "1", "0", "12"},
                  {"2026-12-26 12:10:00", "매도", "103", "1", "3", "13"}};
        const auto beside = diary(openEnd, fills(second).candidate);
        QCOMPARE(counts(beside), QList<int>({1, 0, 1, 0}));
        QCOMPARE(beside.rows.last().status, ImportRow::Status::Conflict);
        const auto three = fills(all + third + second, diary(openEnd).candidate);
        QCOMPARE(counts(three), QList<int>({2, 0, 6, 0}));
        QCOMPARE(three.candidate.events.first().quantity, QString("1"));
        // The reason says how trades of another exchange can be told apart.
        const QStringList anywhere{"", "", "AAA", "2026-12-26 09:58", "2026-12-26 10:01", "10"};
        QVERIFY(diary({anywhere}, fills(all).candidate).rows.first().reason.contains("거래소 열"));
        QVERIFY(fills(all.mid(1), diary({anywhere}).candidate).rows.first().reason.contains("거래소를 적은 뒤"));
        QVERIFY(!fills(all.mid(1), diary({exact}).candidate).rows.first().reason.contains("거래소"));
    }
    // No list knows every name of a coin or a stock.
    void aTradeUnderAnUnknownNameIsShownBeforeItCountsTwice() {
        const QStringList titles{"거래소", "시장",   "계좌 별칭", "종목", "방향", "진입 시각", "종료 시각",
                                 "수량",   "진입가", "종료가",    "비용", "손익", "통화"};
        const auto diary = [&](const QList<QStringList>& rows, const Journal& book = {}) {
            Sheet file;
            file.headers = titles;
            file.rows = rows;
            return imported(file, book);
        };
        auto executions = executionList();
        executions.rows = {
            {"바이낸스", "선물", "AAAUSDT", "매수", "2026-12-22 10:13:09", "100", "2", "0", "0", "USDT", "1", ""},
            {"바이낸스", "선물", "AAAUSDT", "매도", "2026-12-23 14:37:08", "110", "2", "1", "20", "USDT", "2", ""}};
        const auto raw = imported(executions).candidate;
        QCOMPARE(completed(raw), QString("1:19"));
        const auto written = [](const QString& symbol, const QString& opened, const QString& closed) {
            return QStringList{"바이낸스", "선물", "",    symbol, "매수", opened, closed,
                               "2",        "100",  "110", "",     "20",   "USDT"};
        };
        // The fee is missing from the diary, and its clock may be.
        const auto exact = written("에이코인", "2026-12-22 10:13:09", "2026-12-23 14:37:08");
        for (const auto& row :
             {exact, written("에이코인", "2026-12-22 10:13", "2026-12-23 14:37"),
              written("에이코인", "2026-12-22", "2026-12-23"), written("에이코인", "2026-12-22 10:13", "2026-12-23"),
              // Each of the two may be cut off or rounded on its own.
              written("에이코인", "2026-12-22 10:13:09", "2026-12-23 14:37"),
              written("에이코인", "2026-12-22 10:13", "2026-12-23 14:37:08"),
              written("에이코인", "2026-12-22 10:13:08.7", "2026-12-23 14:37:08.420")}) {
            const auto label = row.at(5) + " · " + row.at(6);
            const auto first = diary({row}).candidate;
            QCOMPARE(completed(first), QString("1:20"));
            const auto next = imported(executions, first);
            QVERIFY2(counted(next) == QList<int>({0, 0, 2, 0}), qPrintable(label));
            QVERIFY2(next.rows.first().reason.contains("다른 종목 이름(에이코인)"),
                     qPrintable(next.rows.first().reason));
            QVERIFY(next.candidate == first);
            const auto back = diary({row}, raw);
            QVERIFY2(counted(back) == QList<int>({0, 0, 1, 0}), qPrintable(label));
            QVERIFY2(back.rows.first().reason.contains("다른 종목 이름(AAAUSDT)"),
                     qPrintable(back.rows.first().reason));
            QVERIFY(back.candidate == raw);
            // The same holds for two diaries.
            auto other = row;
            other[3] = "가나다";
            QVERIFY2(counted(diary({other}, first)) == QList<int>({0, 0, 1, 0}), qPrintable(label));
            // Once the name is the same, so is the trade.
            other[3] = "에이(AAA)";
            const auto named = diary({other}, raw);
            QCOMPARE(named.ready, 0);
            QVERIFY2(!named.rows.first().reason.contains("다른 종목 이름"), qPrintable(named.rows.first().reason));
        }
        // Whatever else differs makes it another trade.
        for (const auto& [column, value] : QList<QPair<int, QString>>{{0, "OKX"},
                                                                      {1, "현물"},
                                                                      {4, "매도"},
                                                                      {5, "2026-12-22 10:14:10"},
                                                                      {5, "2026-12-21"},
                                                                      {6, "2026-12-23 14:35:08"},
                                                                      {6, "2026-12-24"},
                                                                      {7, "3"},
                                                                      {8, "101"},
                                                                      {9, "111"},
                                                                      {9, ""}}) {
            auto row = exact;
            row[column] = value;
            QVERIFY2(counted(diary({row}, raw)) == QList<int>({1, 0, 0, 0}), qPrintable(value));
            QVERIFY2(counted(imported(executions, diary({row}).candidate)) == QList<int>({2, 0, 0, 0}),
                     qPrintable(value));
        }
        // The date and a price alone may be equal by chance.
        for (const int column : {7, 8, 9}) {
            auto row = written("에이코인", "2026-12-22", "2026-12-23");
            row[column].clear();
            const auto first = diary({row}).candidate;
            row[3] = "가나다";
            QCOMPARE(counted(diary({row}, first)), QList<int>({1, 0, 0, 0}));
        }
        auto mine = exact, yours = exact;
        mine[2] = "계좌 1";
        yours[2] = "계좌 2";
        yours[3] = "가나다";
        QCOMPARE(counted(diary({yours}, diary({mine}).candidate)), QList<int>({1, 0, 0, 0}));
        // A file that also names the recorded trade has both, and nobody writes one trade twice in one file.
        auto other = exact;
        other[3] = "가나다";
        QCOMPARE(counted(diary({other, exact})), QList<int>({2, 0, 0, 0}));
        for (const auto& rows : {QList<QStringList>{other, exact}, QList<QStringList>{exact, other}})
            QCOMPARE(counted(diary(rows, diary({exact}).candidate)), QList<int>({1, 1, 0, 0}));
    }
    void anExecutionUnderAnUnknownNameIsShownBeforeItCountsTwice() {
        const auto file = executionList();
        const auto first = imported(file).candidate;
        QCOMPARE(completed(first), QString("2:17"));
        const auto renamed = [&file](const QString& symbol) {
            auto other = file;
            for (auto& row : other.rows)
                row[2] = symbol;
            return other;
        };
        const auto check = [&](const Sheet& sheet, const Journal& book, const QString& name) {
            const auto next = imported(sheet, book);
            QCOMPARE(counted(next), QList<int>({0, 0, 4, 0}));
            for (const auto& row : next.rows)
                QVERIFY2(row.reason.contains("다른 종목 이름(" + name + ")"), qPrintable(row.reason));
            QVERIFY(next.candidate == book);
        };
        check(renamed("에이코인"), first, "AAA");
        check(file, imported(renamed("에이코인")).candidate, "에이코인");
        // One file may round the times that the other one has in full.
        auto rounded = renamed("에이코인");
        for (auto& row : rounded.rows)
            row[4] = row[4].first(16);
        check(rounded, first, "AAA");
        // An account that was connected reported them.
        Journal account = first;
        for (auto& e : account.events)
            e.scope = "fake-account";
        check(renamed("에이코인"), account, "AAA");
        // Whatever else differs makes it another execution.
        auto one = renamed("에이코인");
        one.rows = {one.rows.first()};
        QCOMPARE(counted(imported(one, first)), QList<int>({0, 0, 1, 0}));
        for (const auto& [column, value] : QList<QPair<int, QString>>{
                 {0, "OKX"}, {1, "현물"}, {3, "매도"}, {4, "2026-12-26 10:00:25"}, {5, "101"}, {6, "2"}, {10, "9"}}) {
            auto other = one;
            other.rows.first()[column] = value;
            QVERIFY2(counted(imported(other, first)) == QList<int>({1, 0, 0, 0}), qPrintable(value));
        }
    }
    void executionsWithAGapMayBelongToSeveralTrades() {
        const auto counts = [](const ImportPreview& p) {
            return QList<int>{p.ready, p.duplicates, p.conflicts, p.unknown};
        };
        using Rows = QList<QStringList>;
        const auto fills = [&](const Rows& rows, const Journal& book = {}) {
            auto file = executionList();
            file.rows.clear();
            for (const auto& row : rows) // Time, side, quantity, price and result.
                file.rows.append(QStringList{"바이낸스", "선물", "AAAUSDT", row[1], "2026-12-" + row[0], row[3], row[2],
                                             "0", row[4], "USDT", row[0], ""});
            return previewImport(file, suggestMapping(file, {}), book);
        };
        const auto diary = [&](const Rows& rows, const Journal& book = {}) {
            Sheet file;
            file.headers = {"거래소", "시장",   "종목",   "방향", "진입 시각", "종료 시각",
                            "수량",   "진입가", "종료가", "비용", "손익",      "통화"};
            for (const auto& row : rows)
                file.rows.append(QStringList{"바이낸스", "선물", "AAAUSDT", row[0], "2026-12-" + row[1],
                                             "2026-12-" + row[2], row[3], row[4], row[5], "0", row[6], "USDT"});
            return previewImport(file, suggestMapping(file, {}), book);
        };
        const auto closedSales = [](const Journal& book) {
            const auto trades = projectTrades(book);
            return std::count_if(trades.cbegin(), trades.cend(),
                                 [](const Trade& t) { return t.side == "SELL" && t.opened && t.closed; });
        };
        // The first purchase looks like the end of a sale. It does not take the place of the real one of that day.
        const Rows days{{"매수", "20", "21", "2", "109", "100", "-18"},
                        {"매도", "20", "20", "1", "113", "109", "4"},
                        {"매수", "20", "20", "1", "103", "119", "16"}};
        const Rows gap{{"20 04:32:52", "매수", "1", "103", "0"},
                       {"20 22:38:05", "매도", "1", "113", "0"},
                       {"20 23:50:46", "매수", "3", "109", "4"},
                       {"21 03:02:45", "매도", "3", "116", "0"},
                       {"21 14:52:45", "매도", "1", "103", "0"}};
        const auto beside = fills(gap, diary(days).candidate);
        QCOMPARE(counts(beside), QList<int>({2, 0, 3, 0}));
        QCOMPARE(closedSales(beside.candidate), 1);
        // One execution lies between the days of the sale, two more on its last day.
        const Rows sale{{"매도", "20", "22", "4", "105", "113.25", "-33"}};
        QCOMPARE(counts(fills({{"21 05:19:32", "매수", "1", "109", "-8"},
                               {"22 00:08:27", "매도", "1", "117", "0"},
                               {"22 03:40:27", "매수", "1", "106", "0.33333333"}},
                              diary(sale).candidate)),
                 QList<int>({0, 0, 3, 0}));
        // In the other order the executions seem to be one position that was never closed.
        const auto joined = fills({{"20 09:55:39", "매수", "1", "102", "0"},
                                   {"21 04:43:40", "매수", "3", "113", "0"},
                                   {"21 09:24:40", "매수", "3", "104", "0"},
                                   {"21 12:25:57", "매도", "6", "119", "63"}})
                                .candidate;
        QCOMPARE(projectTrades(joined).size(), 1);
        const auto joinedSale = fills({{"20 05:58:00", "매도", "1", "100", "0"},
                                       {"20 15:35:11", "매도", "2", "112", "0"},
                                       {"20 16:01:45", "매수", "2", "109", "6"}})
                                    .candidate;
        QCOMPARE(projectTrades(joinedSale).size(), 1);
        // A closing alone may be of any trade of its day, also of one that is still open.
        const Rows closing{{"20 15:00:00", "매도", "1", "110", "10"}};
        const auto closed = fills(closing).candidate;
        for (const auto& [until, price, result] :
             QList<std::tuple<QString, QString, QString>>{{"20", "110", "20"}, {"", "", ""}}) {
            Sheet file;
            file.headers = {"종목", "방향", "진입일", "종료일", "수량", "진입가", "종료가", "손익", "통화"};
            file.rows = {{"AAAUSDT", "매수", "2026-12-20", until.isEmpty() ? until : "2026-12-" + until, "2", "100",
                          price, result, "USDT"}};
            const auto held = previewImport(file, suggestMapping(file, {}), {});
            QCOMPARE(held.ready, 1);
            QCOMPARE(counts(fills(closing, held.candidate)), QList<int>({0, 0, 1, 0}));
            QCOMPARE(counts(previewImport(file, suggestMapping(file, {}), closed)), QList<int>({0, 0, 1, 0}));
        }
        // A trade belongs to the row that covers it, also if the fee differs or the executions are only a part.
        // Another one of that day is new.
        const auto complete =
            fills({{"20 10:00:05", "매수", "1", "100", "0"}, {"20 11:00:07", "매도", "1", "110", "10"}}).candidate;
        const auto covered = fills({{"20 10:30:00", "매도", "1", "110", "10"}}).candidate;
        const auto ended = fills({{"20 11:00:07", "매도", "1", "110", "10"}}).candidate;
        for (bool reversed : {false, true}) {
            const auto ordered = [reversed](Rows rows) {
                if (reversed)
                    std::reverse(rows.begin(), rows.end());
                return rows;
            };
            QCOMPARE(counts(diary(ordered({{"매수", "20", "21", "6", "105", "100", "-30"},
                                           {"매수", "21", "21", "6", "108.5", "119", "63"}}),
                                  joined)),
                     QList<int>({0, 0, 2, 0}));
            QCOMPARE(counts(diary(ordered({{"매도", "20 05:58:00", "20 09:57:22", "1", "100", "110", "-10"},
                                           {"매도", "20", "20", "2", "112", "109", "6"}}),
                                  joinedSale)),
                     QList<int>({0, 0, 2, 0}));
            for (const QString clock : {"20 10:00:05/20 11:00:07", "20 10:00/20 11:00"}) {
                const auto times = clock.split('/');
                for (const auto& book : {complete, covered, ended}) {
                    const auto result = diary(ordered({{"매수", times[0], times[1], "1", "100", "110", "9"},
                                                       {"매수", "20", "20", "1", "100", "108", "8"}}),
                                              book);
                    QCOMPARE(counts(result), QList<int>({1, 0, 1, 0}));
                    QCOMPARE(result.rows.at(reversed ? 1 : 0).status, ImportRow::Status::Conflict);
                }
            }
        }
    }
    void aNumberCountsOnlyWithinItsMarket() {
        // Spot and futures count their executions on their own.
        auto futures = executionList();
        futures.rows = futures.rows.first(2);
        auto spot = futures;
        for (auto& row : spot.rows) {
            row[1] = "현물";
            row[4].replace(" 1", " 2"); // Ten hours later.
        }
        const auto trades = [](const Sheet& file) {
            const auto book = previewImport(file, suggestMapping(file, {}), {}).candidate;
            auto sheet = exportTrades(projectTrades(book), book, false, false);
            sheet.headers << "원본 ID";
            sheet.rows.first() << file.rows.first().at(10);
            return sheet;
        };
        for (const auto& [first, second] : {std::pair{futures, spot}, std::pair{spot, futures}}) {
            const auto whole = trades(first);
            const auto book = previewImport(whole, suggestMapping(whole, {}), {}).candidate;
            QCOMPARE(book.trades.size(), 1);
            QCOMPARE(previewImport(second, suggestMapping(second, {}), book).ready, 2);
            QCOMPARE(previewImport(first, suggestMapping(first, {}), book).duplicates, 2);
            const auto events = previewImport(second, suggestMapping(second, {}), {}).candidate;
            QCOMPARE(previewImport(whole, suggestMapping(whole, {}), events).ready, 1);
        }
    }
    void anExecutionAtMidnightIsToldFromADate() {
        Sheet fills;
        fills.headers = {"체결일시", "거래소", "종목", "방향", "체결가", "수량", "원본 ID"};
        // 2026-12-26 00:00:00 and 00:00:01 as a spreadsheet stores them.
        fills.rows = {QStringList{"46382", "가상", "BTC", "매수", "100", "1", "1"},
                      QStringList{"46382.000011574077", "가상", "BTC", "매도", "110", "1", "2"}};
        const auto mapping = suggestMapping(fills, {});
        auto result = previewImport(fills, mapping, {});
        QCOMPARE(result.ready, 2);
        QCOMPARE(result.candidate.events.value(result.rows.first().key).time, midnight(QDate(2026, 12, 26)));
        fills.rows.removeLast();
        result = previewImport(fills, mapping, {});
        QCOMPARE(result.unknown, 1);
        QVERIFY(result.rows.first().reason.contains("날짜와 시각"));

        // The first seconds of a day are stored with an exponent beside the date.
        const QList<QStringList> rows{{"날짜", "체결일시", "거래소", "종목", "방향", "체결가", "수량", "원본 ID"},
                                      {"<><v>46382</v>", "<><v>1.1574074074074073E-5</v>", "가상", "BTC", "매수",
                                       "<><v>100</v>", "<><v>1</v>", "1"},
                                      {"<><v>46382</v>", "<><v>1.1574074074074074E-8</v>", "가상", "BTC", "매수",
                                       "<><v>100</v>", "<><v>1</v>", "2"}};
        Workbook book;
        QString error;
        QVERIFY2(readWorkbook(test::workbookWith({{"체결", rows}}), true, &book, &error), qPrintable(error));
        const auto& sheet = book.sheets.first();
        result = previewImport(sheet, suggestMapping(sheet, {}), {});
        QCOMPARE(result.ready, 2);
        for (const auto& [row, after] : {std::pair{0, 1000}, std::pair{1, 1}})
            QCOMPARE(result.candidate.events.value(result.rows.at(row).key).time,
                     midnight(QDate(2026, 12, 26)) + after);
    }
    void personalColumnsAndNotesDoNotTurnARepeatIntoAConflict() {
        const auto file = synthetic();
        const auto first = previewImport(file, suggestMapping(file, {}), {}).candidate;
        auto again = file;
        again.headers[13] = "새 열";
        again.rows[0][13] = "다른 값";
        again.rows[0][12] = "다른 메모";
        auto result = previewImport(again, suggestMapping(again, first), first);
        QCOMPARE(result.duplicates, 1);
        QVERIFY(result.candidate == first);
        again.rows[0][10] = "-6";
        QCOMPARE(previewImport(again, suggestMapping(again, first), first).conflicts, 1);

        Sheet daily;
        daily.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "일간손익", "메모", "내 열"};
        daily.rows = {{"2026-12-26", "10000000", "10350000", "300000", "50000", "처음", "가"}};
        const auto stored = previewImport(daily, suggestMapping(daily, {}), {}).candidate;
        QCOMPARE(summarize(stored.days.first()).profit, QString("50000"));
        auto repeat = daily;
        repeat.headers[6] = "다른 열";
        repeat.rows[0][5] = "나중";
        repeat.rows[0][6] = "나";
        result = previewImport(repeat, suggestMapping(repeat, stored), stored);
        QCOMPARE(result.duplicates, 1);
        QVERIFY(result.candidate == stored);
        repeat.rows[0][1].clear(); // A shared file may leave a figure out.
        repeat.rows[0][3].clear();
        QCOMPARE(previewImport(repeat, suggestMapping(repeat, stored), stored).duplicates, 1);
        repeat.rows[0][2] = "10348000";
        QCOMPARE(previewImport(repeat, suggestMapping(repeat, stored), stored).conflicts, 1);

        Sheet reported;
        reported.headers = {"날짜", "일간손익"};
        reported.rows = {{"2026-12-26", "50000"}};
        const auto thin = previewImport(reported, suggestMapping(reported, {}), {}).candidate;
        // The full statement has figures the journal does not. It must not pass as already imported.
        QCOMPARE(previewImport(daily, suggestMapping(daily, thin), thin).conflicts, 1);
    }
    void columnsOutsideTheRowTypeAreKeptOrNamed() {
        Sheet diary;
        diary.name = "합성 일간";
        diary.headers = {"날짜", "거래소", "종목", "수량", "비용", "손익", "계좌 별칭", "메모"};
        diary.rows = {
            {"2026-12-26", "가상 거래소", "ABC 외 2종목", "3건", "1,500원", "12345", "합성 별칭", "일간 복기"}};
        auto mapping = suggestMapping(diary, {});
        mapping.kind = ImportMapping::Kind::Daily;
        const QMap<QString, QString> kept{
            {"거래소", "가상 거래소"}, {"종목", "ABC 외 2종목"}, {"수량", "3건"}, {"비용", "1,500원"}};
        for (const bool included : {true, false}) {
            mapping.includesCosts = included;
            const auto result = previewImport(diary, mapping, {});
            QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
            QVERIFY2(result.ready == 1, qPrintable(result.rows.first().reason));
            const auto day = result.candidate.days.first();
            QCOMPARE(day.reportedPnl, QString(included ? "12345" : "10845"));
            QCOMPARE(day.columns, kept);
            QCOMPARE(result.candidate.columns, QStringList({"거래소", "종목", "수량", "비용"}));
            // An alias never becomes a user column by itself, so it is named instead.
            QCOMPARE(result.omitted, QStringList{"계좌 별칭"});
            const auto shared = exportDays(result.candidate.days.values(), result.candidate, true);
            QVERIFY(shared.headers.contains("거래소 (사용자 열)") && !shared.rows.first().contains("합성 별칭"));
            // Although such columns name an instrument, the file still tells that its rows are days.
            const auto repeated = previewImport(shared, suggestMapping(shared, result.candidate), result.candidate);
            QCOMPARE(repeated.duplicates, 1);
            QVERIFY(repeated.candidate == result.candidate);
            const auto fresh = previewImport(shared, suggestMapping(shared, {}), {});
            QCOMPARE(fresh.ready, 1);
            QCOMPARE(fresh.candidate.days.first().columns, kept);
        }
        // The choice made on the screen is remembered, not the converted one.
        const auto saved = suggestMapping(diary, previewImport(diary, mapping, {}).candidate);
        QCOMPARE(saved.fields, mapping.fields);

        Sheet trades;
        trades.name = "합성 매매";
        trades.headers = {"거래소", "종목", "방향", "진입일", "체결가", "수량", "주문번호"};
        trades.rows = {{"가상 거래소", "ABC", "매수", "2026-12-26", "100", "2", "fake-order"}};
        const auto result = previewImport(trades, suggestMapping(trades, {}), {});
        QVERIFY2(result.ready == 1, qPrintable(result.error));
        QCOMPARE(result.candidate.trades.first().columns, (QMap<QString, QString>{{"체결가", "100"}}));
        QCOMPARE(result.omitted, QStringList{"주문번호"});
        // A fee of nothing in another currency stays as written.
        Sheet units;
        units.headers = {"거래소", "종목", "방향", "진입 시각", "종료 시각", "비용", "비용 통화", "손익", "통화"};
        units.rows = {{"가상", "BTC", "매수", "2026-12-26 09:00", "2026-12-26 10:00", "0", "BNB", "1000", "KRW"},
                      {"가상", "ETH", "매수", "2026-12-26 09:00", "2026-12-26 10:00", "5", "krw", "1000", "KRW"}};
        for (const auto& unit : {QStringLiteral("BNB"), QStringLiteral("KRW"), QString{}}) {
            units.rows[0][6] = unit;
            const auto fees = previewImport(units, suggestMapping(units, {}), {});
            QCOMPARE(fees.ready, 2);
            for (const auto& t : fees.candidate.trades)
                QCOMPARE(t.columns, unit == "BNB"
                                        ? (QMap<QString, QString>{{"비용 통화", t.symbol == "BTC" ? "BNB" : "krw"}})
                                        : (QMap<QString, QString>{}));
            QCOMPARE(previewImport(units, suggestMapping(units, fees.candidate), fees.candidate).duplicates, 2);
        }
        // A settlement date or a third time does not vanish beside the two times of a trade.
        Sheet settled;
        settled.headers = {"날짜", "체결 시각", "진입 시각", "종료 시각", "종목", "방향", "손익"};
        settled.rows = {
            {"2026-12-28", "2026-12-26 09:00:05", "2026-12-26 09:00", "2026-12-26 10:00", "ABC", "매수", "1"},
            {"2026-12-28", "", "2026-12-26 11:00", "", "ABC", "매수", ""}};
        const auto kinds = suggestMapping(settled, {});
        auto trade = kinds;
        trade.kind = ImportMapping::Kind::Trades;
        trade.includesCosts = true;
        auto stored = previewImport(settled, trade, {});
        QVERIFY2(stored.ready == 2, qPrintable(stored.error));
        const auto dated = stored.candidate.trades.value(stored.rows.first().key);
        QCOMPARE(dated.columns.value("날짜"), QString("2026-12-28"));
        QCOMPARE(dated.columns.value("체결 시각"), QString("2026-12-26 09:00:05"));
        QCOMPARE(dayOf(dated.closed), QDate(2026, 12, 26));
        // A date that completes 09:00 is part of that time and not repeated.
        settled.rows[1][2] = "11:00";
        settled.rows[1][0] = "2026-12-26";
        stored = previewImport(settled, trade, {});
        QCOMPARE(stored.ready, 2);
        QVERIFY(!stored.candidate.trades.value(stored.rows.first().key).columns.contains("날짜"));
        // Exchanges list the value of a trade as "Amount" beside its quantity.
        trades.headers = {"Symbol", "Side", "Price", "Quantity", "Amount", "Fee"};
        QCOMPARE(suggestMapping(trades, {}).fields,
                 QStringList({"symbol", "side", "price", "quantity", "extra", "cost"}));
    }
    void titlesWithLineBreaksAndDamagedCellsNeverBlockTheRest() {
        Sheet diary;
        diary.name = "합성 일간";
        diary.headers = {"날짜", "손익", "체크\n메모", " 전일\t대비 "};
        diary.rows = {{"2026-12-26", "7", "첫 줄\n둘째 줄", "+1"}, {"2026-12-27", "8", "제어\x0b문자", ""}};
        for (const bool spreadsheet : {false, true}) {
            // Only a delimited file can carry the damaged cell. XML refuses it.
            auto source = diary;
            if (spreadsheet)
                source.rows.removeLast();
            QByteArray bytes = spreadsheet ? xlsxBytes({source}) : QByteArray{};
            if (!spreadsheet)
                bytes = "날짜,손익,\"체크\n메모\",\" 전일\t대비 \"\r\n2026-12-26,7,\"첫 줄\n둘째 줄\",+1\r\n"
                        "2026-12-27,8,제어\x0b문자,\r\n";
            Workbook book;
            QString error;
            QVERIFY2(readWorkbook(bytes, spreadsheet, &book, &error), qPrintable(error));
            const auto& sheet = book.sheets.first();
            QCOMPARE(sheet.headers, QStringList({"날짜", "손익", "체크 메모", "전일 대비"}));
            const auto result = previewImport(sheet, suggestMapping(sheet, {}), {});
            QCOMPARE(result.ready, 1);
            QCOMPARE(result.unknown, spreadsheet ? 0 : 1);
            QCOMPARE(result.candidate.days.first().columns.value("체크 메모"), QString("첫 줄\n둘째 줄"));
            // Whatever the preview accepts can be saved.
            Journal restored;
            QVERIFY2(decodeJournal(encodeJournal(result.candidate), &restored, &error), qPrintable(error));
            QVERIFY(restored == result.candidate);
        }
    }
    void aZoneInTheTitleAppliesToTheTimes() {
        const auto zoneOf = [](const QStringList& titles) {
            Sheet sheet;
            sheet.headers = titles;
            return suggestMapping(sheet, {}).zone;
        };
        const QList<QPair<QString, QByteArray>> titles{
            {"Date(UTC)", "UTC"},          {"Date & Time (UTC+0)", "UTC"},  {"UTC_Time", "UTC"},
            {"Time(UTC+9)", "Asia/Seoul"}, {"체결시간(KST)", "Asia/Seoul"}, {"Time (GMT+05:30)", "UTC+05:30"},
            {"Time(UTC-5)", "UTC-05:00"},  {"Date(UTCnull)", "Asia/Seoul"}, {"Date", "Asia/Seoul"}};
        for (const auto& [title, zone] : titles)
            QCOMPARE(zoneOf({title, "Symbol"}), zone);
        QCOMPARE(zoneOf({"Time(UTC)", "Time(KST)"}), QByteArray("Asia/Seoul")); // The user decides.
        // In words, or with its full name. The title still names the same field.
        const QList<QPair<QString, QByteArray>> named{{"매매일(한국시간)", "Asia/Seoul"},
                                                      {"진입 시각 (한국 표준시 기준)", "Asia/Seoul"},
                                                      {"서울시간 체결시각", "Asia/Seoul"},
                                                      {"종료 시각(협정 세계시)", "UTC"},
                                                      {"체결 시각 [세계 표준시]", "UTC"},
                                                      {"Date (UTC 기준)", "UTC"},
                                                      {"Date (America/New_York)", "America/New_York"},
                                                      {"Open Time (Etc/GMT+5)", "Etc/GMT+5"}};
        for (const auto& [title, zone] : named) {
            Sheet sheet;
            sheet.headers = {title, "종목"};
            const auto fields = suggestMapping(sheet, {}).fields;
            QVERIFY2(QStringList({"date", "opened", "closed", "filled"}).contains(fields.first()), qPrintable(title));
            QCOMPARE(statedZones(sheet.headers, fields).value(fields.first()), zone);
        }
        for (const auto& title : {"세계시장 일자", "한국시장 일자", "서울역 일자", "Long/Short Date"}) {
            Sheet sheet;
            sheet.headers = {QString(title), "종목"};
            QCOMPARE(suggestMapping(sheet, {}).fields.first(), "extra");
        }

        Sheet trades;
        trades.headers = {"Date(UTC)", "Symbol", "Position Side", "Entry Price", "Avg. Close Price", "Closing PNL"};
        trades.rows = {{"2026-12-26 15:30:00", "BTCUSDT", "LONG", "100", "110", "10"}};
        const auto mapping = suggestMapping(trades, {});
        QCOMPARE(mapping.fields, QStringList({"date", "symbol", "side", "entry", "exit", "pnl"}));
        const auto result = previewImport(trades, mapping, {});
        QVERIFY2(result.ready == 1, qPrintable(result.error));
        const auto trade = result.candidate.trades.first();
        QCOMPARE(dayOf(trade.opened), QDate(2026, 12, 27)); // 00:30 in Seoul.
        QVERIFY(!trade.openedDay && trade.closedDay);

        Sheet fills;
        fills.headers = {"Date(UTC)", "Symbol",          "Side",   "Price",   "Quantity",
                         "Fee",       "Realized Profit", "거래소", "Trade ID"};
        fills.rows = {{"2026-12-26 15:30:00", "BTCUSDT", "BUY", "100", "1", "0.1", "0", "가상", "1"}};
        auto executions = suggestMapping(fills, {});
        QCOMPARE(executions.fields,
                 QStringList({"date", "symbol", "side", "price", "quantity", "cost", "pnl", "provider", "id"}));
        QVERIFY(previewImport(fills, executions, {}).error.contains("체결 시각"));
        executions.fields[0] = "filled";
        const auto event = previewImport(fills, executions, {}).candidate.events.first();
        QCOMPARE(event.time, QDateTime(QDate(2026, 12, 27), QTime(0, 30), seoul()).toMSecsSinceEpoch());

        // Two titles may name two zones. No single one could read both columns.
        const auto hour = [](int day, int hour) { return midnight(QDate(2026, 12, day)) + hour * 3600000LL; };
        Sheet mixed;
        mixed.headers = {"진입 시각(UTC)", "종료 시각(KST)", "종목", "방향", "손익"};
        mixed.rows = {{"2026-12-26 16:00", "2026-12-27 02:00", "A", "매수", "100"},
                      {"2026-12-26", "2026-12-27 02:00", "B", "매수", "100"}};
        auto both = suggestMapping(mixed, {});
        for (const auto& chosen : {"Asia/Seoul", "America/New_York"}) {
            both.zone = chosen;
            const auto read = previewImport(mixed, both, {});
            QCOMPARE(read.ready, 2);
            const auto exact = read.candidate.trades.value(read.rows.first().key);
            QCOMPARE(exact.opened, hour(27, 1));
            QCOMPARE(exact.closed, hour(27, 2));
            // A date without a clock stays as written.
            const auto dated = read.candidate.trades.value(read.rows.last().key);
            QVERIFY(dated.openedDay);
            QCOMPARE(dated.opened, hour(26, 0));
        }
        // A third time without a zone is read in the chosen one.
        mixed.headers = {"진입 시각(UTC)", "종료 시각(UTC-5)", "종목", "방향", "손익"};
        mixed.rows = {{"2026-12-26 16:00", "2026-12-26 12:00", "A", "매수", "100"}};
        QCOMPARE(previewImport(mixed, suggestMapping(mixed, {}), {}).candidate.trades.first().closed, hour(27, 2));
        // An hour in one zone cannot be put on a date of another.
        mixed.headers = {"날짜(KST)", "진입 시각(UTC)", "종목", "방향", "손익"};
        mixed.rows = {{"2026-12-27", "16:00", "A", "매수", "100"},
                      {"2026-12-27", "2026-12-26 16:00", "A", "매수", "1"}};
        const auto split = previewImport(mixed, suggestMapping(mixed, {}), {});
        QCOMPARE(split.ready, 1);
        QVERIFY2(split.rows.first().reason.contains("‘진입 시각(UTC)’ 열과 날짜 열의 시간대가"),
                 qPrintable(split.rows.first().reason));
        QCOMPARE(split.candidate.trades.first().opened, hour(27, 1));
        // The date of a diary beside the times of an exchange moves neither of them, whether it completes another
        // row or not. So the same file with one more row still holds the same trade.
        mixed.headers = {"거래일(KST)", "진입 시각(UTC)", "종료 시각(UTC)", "종목", "방향", "손익", "통화"};
        mixed.rows = {{"2026-12-27", "2026-12-26 16:00", "2026-12-26 17:00", "BTCUSDT", "매수", "10", "USDT"}};
        const auto beside = previewImport(mixed, suggestMapping(mixed, {}), {});
        QCOMPARE(beside.ready, 1);
        QCOMPARE(beside.candidate.trades.first().opened, hour(27, 1));
        QCOMPARE(beside.candidate.trades.first().closed, hour(27, 2));
        mixed.rows.append(QStringList{"2026-12-26", "", "2026-12-26 13:05", "AAA", "매수", "12", "USDT"});
        const auto grown = previewImport(mixed, suggestMapping(mixed, beside.candidate), beside.candidate);
        QCOMPARE(grown.duplicates, 1);
        QCOMPARE(grown.ready, 1);
        QCOMPARE(grown.candidate.trades.value(grown.rows.last().key).closed, hour(26, 22) + 300000);
        // So does a time that this kind of record has no place for.
        fills.headers = {"체결 시각(UTC)", "종목", "방향", "체결가", "수량", "거래소", "체결 ID", "진입 시각(KST)"};
        fills.rows = {{"2026-12-26 15:30", "BTCUSDT", "매수", "100", "1", "가상", "1", "2026-12-27 00:30"}};
        QCOMPARE(previewImport(fills, suggestMapping(fills, {}), {}).candidate.events.first().time, event.time);

        // The zone of a column that holds no time of the trade is not theirs.
        Sheet noted;
        noted.headers = {"진입 시각", "종료 시각", "종목", "방향", "손익", "분석 시각(UTC)"};
        noted.rows = {{"2026-12-26 16:00", "2026-12-26 17:00", "A", "매수", "100", "2026-12-26 09:00"}};
        auto analysis = suggestMapping(noted, {});
        QCOMPARE(analysis.zone, QByteArray("Asia/Seoul"));
        QCOMPARE(previewImport(noted, analysis, {}).candidate.trades.first().opened, hour(26, 16));
        analysis.fields = {"ignore", "extra", "symbol", "side", "extra", "opened"};
        QCOMPARE(suggestZone(noted.headers, analysis.fields), QByteArray("UTC"));
        QCOMPARE(statedZones(noted.headers, analysis.fields), (QMap<QString, QByteArray>{{"opened", "UTC"}}));
    }
    void sourceNumbersAreComparedWithinOneMarket() {
        Event fill;
        fill.sourceId = "7001";
        fill.orderId = "8001";
        fill.scope = "fake-report";
        fill.provider = "binance";
        fill.market = "usdm_futures";
        fill.symbol = "BTCUSDT";
        fill.side = "BUY";
        fill.quantity = "1";
        fill.price = "100";
        fill.amount = "0";
        fill.cost = "0";
        fill.currency = fill.costCurrency = "USDT";
        fill.time = midnight(QDate(2026, 12, 20));
        fill.id = idFor("event", {fill.scope, fill.provider, fill.market, fill.symbol, fill.sourceId});
        QVERIFY(validEvent(fill));
        Journal ledger;
        ledger.events.insert(fill.id, fill);
        struct Case {
            QString exchange, symbol;
            bool same;
        };
        const QList<Case> cases{{"바이낸스", "BTCUSDT", true},   {"Binance Futures", "BTC/USDT", true},
                                {"", "BTCUSDT", true},           {"binance", "ETHUSDT", false},
                                {"OKX", "BTC-USDT-SWAP", false}, {"업비트", "KRW-BTC", false}};
        for (const auto& row : cases) {
            Sheet trades;
            trades.headers = {"거래소", "시장", "종목", "방향", "진입 시각", "원본 ID"};
            trades.rows = {{row.exchange, "선물", row.symbol, "매수", "2026-12-26 10:00", "7001"}};
            const auto trade = previewImport(trades, suggestMapping(trades, {}), ledger);
            QCOMPARE(trade.conflicts, row.same ? 1 : 0);
            QCOMPARE(trade.ready, row.same ? 0 : 1);
            if (row.exchange.isEmpty())
                continue; // An execution without an exchange is refused before its number is compared.
            Sheet fills;
            fills.headers = {"거래소", "시장", "종목",   "방향",    "체결 시각",
                             "체결가", "수량", "수수료", "체결 ID", "주문 ID"};
            fills.rows = {
                {row.exchange, "선물", row.symbol, "매수", "2026-12-26 10:00", "100", "1", "0", "7001", "1"},
                {row.exchange, "선물", row.symbol, "매수", "2026-12-26 10:01", "100", "1", "0", "7002", "8001"}};
            const auto executions = previewImport(fills, suggestMapping(fills, {}), ledger);
            QCOMPARE(executions.conflicts, row.same ? 2 : 0);
            QCOMPARE(executions.ready, row.same ? 0 : 2);
        }
        // The asset ledger tells where it saw an order, but not of which coin. A movement tells nothing.
        const QList<QPair<AssetRecordId, bool>> seen{{{"8001", "binance", "usdm_futures"}, true},
                                                     {{"8001", "binance", ""}, true},
                                                     {{"8001", "", ""}, true},
                                                     {{"8001", "binance", "spot"}, false},
                                                     {{"8001", "okx", "okx_unified"}, false},
                                                     {{"8002", "binance", "usdm_futures"}, false}};
        for (const auto& [record, same] : seen) {
            const auto label = qPrintable(record.id + ' ' + record.provider + ' ' + record.market);
            Sheet fills;
            fills.headers = {"거래소", "시장", "종목",   "방향",    "체결 시각",
                             "체결가", "수량", "수수료", "체결 ID", "주문 ID"};
            fills.rows = {{"바이낸스", "선물", "ETHUSDT", "매수", "2026-12-26 10:00", "100", "1", "0", "7001", "1"},
                          {"바이낸스", "선물", "ETHUSDT", "매도", "2026-12-26 10:01", "100", "1", "0", "7002", "8001"}};
            const auto executions = previewImport(fills, suggestMapping(fills, {}), {}, {record});
            QVERIFY2(executions.conflicts == (same ? 1 : 0) && executions.ready == (same ? 1 : 2), label);
            Sheet trades;
            trades.headers = {"거래소", "시장", "종목", "방향", "진입 시각", "원본 ID"};
            trades.rows = {{"바이낸스", "선물", "ETHUSDT", "매수", "2026-12-26 10:00", "8001"}};
            QVERIFY2(previewImport(trades, suggestMapping(trades, {}), {}, {record}).conflicts == (same ? 1 : 0),
                     label);
        }
        // One place where the number belongs to the file is enough.
        Sheet order;
        order.headers = {"거래소", "시장", "종목", "방향", "진입 시각", "주문 ID"};
        order.rows = {{"바이낸스", "선물", "ETHUSDT", "매수", "2026-12-26 10:00", "8001"}};
        const QList<AssetRecordId> places{{"8001", "binance", "spot"}, {"8001", "binance", "usdm_futures"}};
        QCOMPARE(previewImport(order, suggestMapping(order, {}), {}, places).conflicts, 1);
        QCOMPARE(previewImport(order, suggestMapping(order, {}), {}, places.first(1)).ready, 1);
    }
    void accountStatementFillsGapsWithoutOverwritingSourceEvidence() {
        auto d = evidence();
        const auto key = reviewKey(d.date, d.scope);
        d.opening.complete = false;
        d.flowsComplete = false;
        d.netDeposit.clear();
        Journal ledger;
        ledger.days.insert(key, d);
        ledger.reviews[key].memo = "FAKE_EXISTING_NOTE";
        Sheet sheet;
        sheet.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "메모"};
        sheet.rows = {{"2026-12-26", "10000000", "10350000", "300000", "FAKE_SHEET_NOTE"}};
        auto mapping = suggestMapping(sheet, ledger);
        mapping.scope = d.scope;
        const auto imported = previewImport(sheet, mapping, ledger);
        QCOMPARE(imported.ready, 1);
        QCOMPARE(imported.candidate.reviews.value(key).memo, QString("FAKE_EXISTING_NOTE"));
        QVERIFY(imported.candidate.days == ledger.days);
        QCOMPARE(summarize(effectiveDay(imported.candidate, d.date, d.scope)).profit, "50000");
        QCOMPARE(previewImport(sheet, mapping, imported.candidate).duplicates, 1);
        auto amended = imported.candidate;
        amended.days[key].closing.value = "10348000";
        QVERIFY(summarize(effectiveDay(amended, d.date, d.scope)).profit.isEmpty());
        QCOMPARE(previewImport(sheet, mapping, amended).conflicts, 1);
        // The ledger has the opening and the transfers, the file the rest. Together
        // they make 50,000, so a file that says otherwise is not saved.
        auto partial = ledger;
        partial.days[key] = evidence();
        partial.days[key].closing.complete = false;
        Sheet rest;
        rest.headers = {"날짜", "기말 평가액", "손익"};
        rest.rows = {{"2026-12-26", "10350000", "999999"}};
        auto fields = suggestMapping(rest, partial);
        fields.scope = d.scope;
        auto merged = previewImport(rest, fields, partial);
        QCOMPARE(merged.conflicts, 1);
        QVERIFY2(merged.rows.first().reason.contains("손익이 명세서와"), qPrintable(merged.rows.first().reason));
        QVERIFY(merged.candidate.statements.isEmpty());
        rest.rows[0][2] = "50000";
        merged = previewImport(rest, fields, partial);
        QCOMPARE(merged.ready, 1);
        QCOMPARE(summarize(effectiveDay(merged.candidate, d.date, d.scope)).profit, QString("50000"));
        Journal restored;
        QString why;
        QVERIFY2(decodeJournal(encodeJournal(amended), &restored, &why), qPrintable(why));
        QVERIFY(restored == amended);
    }
    void aNewStatementReplacesOneThatIsOutOfDate() {
        auto d = evidence();
        const auto key = reviewKey(d.date, d.scope);
        d.opening.complete = d.flowsComplete = false;
        d.netDeposit.clear();
        Journal ledger;
        ledger.days.insert(key, d);
        const auto statement = [&d](const QStringList& headers, const QStringList& row, const Journal& book) {
            Sheet file;
            file.headers = headers;
            file.rows = {row};
            auto mapping = suggestMapping(file, book);
            mapping.scope = d.scope;
            return previewImport(file, mapping, book);
        };
        auto book = statement({"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "지점"},
                              {"2026-12-26", "10000000", "10350000", "300000", "본점"}, ledger)
                        .candidate;
        QCOMPARE(summarize(effectiveDay(book, d.date, d.scope)).profit, QString("50000"));
        const QStringList deposit{"날짜", "외부 순입금", "담당"}, newer{"2026-12-26", "250000", "김"};
        // As long as nothing changed, another deposit is a contradiction.
        QCOMPARE(counted(statement(deposit, newer, book)), QList<int>({0, 0, 1, 0}));
        book.statements[key].outdated = true;
        QVERIFY(summarize(effectiveDay(book, d.date, d.scope)).profit.isEmpty());
        // A statement that does not name the deposit cannot settle it.
        const auto silent = statement({"날짜", "기말 평가액"}, {"2026-12-26", "10350000"}, book);
        QCOMPARE(silent.ready, 0);
        QVERIFY(silent.candidate == book);
        const auto renewed = statement(deposit, newer, book);
        QCOMPARE(counted(renewed), QList<int>({1, 0, 0, 0}));
        QVERIFY2(renewed.rows.first().reason.contains("기존 명세서를 대신"), qPrintable(renewed.rows.first().reason));
        const auto& kept = renewed.candidate.statements.value(key);
        QVERIFY(!kept.outdated);
        QCOMPARE(kept.netDeposit, QString("250000"));
        QCOMPARE(kept.opening.value, QString("10000000"));
        QCOMPARE(kept.closing.value, QString("10350000"));
        QCOMPARE(kept.columns, (QMap<QString, QString>{{"지점", "본점"}, {"담당", "김"}}));
        QCOMPARE(summarize(effectiveDay(renewed.candidate, d.date, d.scope)).profit, QString("100000"));
        QCOMPARE(counted(statement(deposit, newer, renewed.candidate)), QList<int>({0, 1, 0, 0}));
        // What it names itself counts. An empty cell names nothing.
        for (const auto& [branch, kept] : {std::pair{"강남", "강남"}, std::pair{"", "본점"}}) {
            const auto complete = statement({"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "지점"},
                                            {"2026-12-26", "10010000", "10350000", "250000", branch}, book);
            QCOMPARE(counted(complete), QList<int>({1, 0, 0, 0}));
            QCOMPARE(complete.candidate.statements.value(key).opening.value, QString("10010000"));
            QCOMPARE(complete.candidate.statements.value(key).columns.value("지점"), QString(kept));
        }
    }
    void anOutdatedDepositIsNoEvidence() {
        // The transfers of the day changed after its statement was given. Until another deposit is confirmed, neither
        // the former one nor the result that it led to counts, in whatever order the rest arrives.
        auto d = evidence();
        const auto key = reviewKey(d.date, d.scope);
        d.opening.complete = d.closing.complete = d.flowsComplete = false;
        d.netDeposit.clear();
        const auto statement = [&d](const QStringList& headers, const QStringList& row, const Journal& book) {
            Sheet file;
            file.headers = headers;
            file.rows = {row};
            auto mapping = suggestMapping(file, book);
            mapping.scope = d.scope;
            return previewImport(file, mapping, book);
        };
        const auto shown = [&d](const Journal& book) { return summarize(effectiveDay(book, d.date, d.scope)); };
        const QStringList deposit{"날짜", "외부 순입금"}, paid{"2026-12-26", "300000"},
            worth{"날짜", "기초 평가액", "기말 평가액", "손익"};
        const auto balances = [](const QString& result) {
            return QStringList{"2026-12-26", "10000000", "10350000", result};
        };
        for (const bool known : {false, true}) // Whether the app reads the new deposit itself.
            for (const auto* former : {"", "350000"}) {
                Journal ledger;
                ledger.days.insert(key, d);
                auto book = statement({"날짜", "외부 순입금", "손익"}, {"2026-12-26", "0", former}, ledger).candidate;
                QCOMPARE(book.statements.size(), 1);
                book.statements[key].outdated = true;
                if (known) {
                    book.days[key].netDeposit = "300000";
                    book.days[key].flowsComplete = true;
                }
                for (const auto* result : {"", "50000", "60000", "350000"}) {
                    const auto rest = statement(worth, balances(result), book);
                    if (known && *result && QString(result) != "50000") { // The app has read the new deposit itself.
                        QCOMPARE(counted(rest), QList<int>({0, 0, 1, 0}));
                        continue;
                    }
                    QCOMPARE(counted(rest), QList<int>({1, 0, 0, 0}));
                    const auto& kept = rest.candidate.statements.value(key);
                    // Another result than the former one is news, and has nothing to do with the former deposit.
                    const bool news = *result && QString(result) != former;
                    QCOMPARE(kept.outdated, !news);
                    QCOMPARE(kept.netDeposit, QString(news ? "" : "0"));
                    QVERIFY(kept.flowsComplete != news);
                    QCOMPARE(kept.reportedPnl, QString(*result ? result : former));
                    QCOMPARE(shown(rest.candidate).profit, QString(known && news ? "50000" : ""));
                    QCOMPARE(shown(rest.candidate).deposit, QString(known && news ? "300000" : ""));
                    // The deposit has to agree with it, as if it had been given first.
                    const auto settled = statement(deposit, paid, rest.candidate);
                    if (news && QString(result) != "50000") {
                        QCOMPARE(counted(settled), QList<int>({0, 0, 1, 0}));
                        QCOMPARE(settled.candidate.statements.value(key).reportedPnl, QString(result));
                        continue;
                    }
                    QCOMPARE(counted(settled), QList<int>({1, 0, 0, 0}));
                    QCOMPARE(shown(settled.candidate).profit, QString("50000"));
                    QVERIFY(!settled.candidate.statements.value(key).outdated);
                    QCOMPARE(settled.candidate.statements.value(key).reportedPnl, QString(news ? result : ""));
                }
                const auto first = statement(deposit, paid, book);
                QCOMPARE(counted(first), QList<int>({1, 0, 0, 0}));
                const auto second = statement(worth, balances("50000"), first.candidate);
                QCOMPARE(counted(second), QList<int>({1, 0, 0, 0}));
                QCOMPARE(shown(second.candidate).profit, QString("50000"));
                // What contradicts the deposit that the app has read is still refused.
                QCOMPARE(counted(statement(worth, balances("60000"), book)),
                         known ? QList<int>({0, 0, 1, 0}) : QList<int>({1, 0, 0, 0}));
                QCOMPARE(counted(statement(worth, balances("60000"), first.candidate)), QList<int>({0, 0, 1, 0}));
            }

        // An export must not pass off the former result as that of the day.
        Journal ledger;
        ledger.days.insert(key, d);
        auto book = statement({"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "손익"},
                              {"2026-12-26", "10000000", "10350000", "0", "350000"}, ledger)
                        .candidate;
        const auto cells = [&](bool disputed = false) {
            auto day = effectiveDay(book, d.date, d.scope);
            day.disputed = disputed;
            const auto out = exportDays({day}, book, false);
            QStringList found;
            for (const auto* title : {"외부 순입금", "손익", "원본 일지 손익"})
                found << out.rows.first().value(out.headers.indexOf(title), "없음");
            return found;
        };
        QCOMPARE(cells(), QStringList({"0", "350000", "없음"}));
        QCOMPARE(cells(true), QStringList({"0", "", "350000"})); // The report withholds it as well.
        book.statements[key].outdated = true;
        QCOMPARE(shown(book).profit, QString{});
        QCOMPARE(cells(), QStringList({"", "", "350000"}));
        book = statement(deposit, paid, book).candidate;
        QCOMPARE(cells(), QStringList({"300000", "50000", "없음"}));
        // A diary that only notes its result still gives it back as such.
        Sheet diary;
        diary.headers = {"날짜", "손익"};
        diary.rows = {{"2026-12-26", "350000"}};
        const auto own = imported(diary).candidate;
        const auto again = exportDays(own.days.values(), own, false);
        QCOMPARE(again.rows.first().value(again.headers.indexOf("손익")), QString("350000"));
        QVERIFY(!again.headers.contains("원본 일지 손익"));
    }
    void aSecondStatementAddsWhatTheFirstLeftOpen() {
        auto d = evidence();
        const auto key = reviewKey(d.date, d.scope);
        d.opening.complete = d.closing.complete = d.flowsComplete = false;
        d.netDeposit.clear();
        Journal ledger;
        ledger.days.insert(key, d);
        const auto statement = [&d](const QStringList& headers, const QStringList& row, const Journal& book) {
            Sheet file;
            file.headers = headers;
            file.rows = {row};
            auto mapping = suggestMapping(file, book);
            mapping.scope = d.scope;
            return previewImport(file, mapping, book);
        };
        const auto shown = [&d](const Journal& book) { return summarize(effectiveDay(book, d.date, d.scope)); };
        const QStringList balances{"날짜", "기초 평가액", "기말 평가액", "지점"},
            worth{"2026-12-26", "10000000", "10350000", "본점"}, deposit{"날짜", "외부 순입금", "담당"},
            paid{"2026-12-26", "300000", "김"};
        for (const bool depositFirst : {false, true}) {
            const auto first = depositFirst ? statement(deposit, paid, ledger) : statement(balances, worth, ledger);
            QCOMPARE(counted(first), QList<int>({1, 0, 0, 0}));
            QVERIFY(shown(first.candidate).profit.isEmpty());
            const auto second =
                depositFirst ? statement(balances, worth, first.candidate) : statement(deposit, paid, first.candidate);
            QCOMPARE(counted(second), QList<int>({1, 0, 0, 0}));
            QVERIFY(second.rows.first().reason != first.rows.first().reason);
            const auto& book = second.candidate;
            QCOMPARE(shown(book).profit, QString("50000"));
            QCOMPARE(book.statements.value(key).columns, (QMap<QString, QString>{{"지점", "본점"}, {"담당", "김"}}));
            QVERIFY(book.days == ledger.days);
            QCOMPARE(counted(statement(balances, worth, book)), QList<int>({0, 1, 0, 0}));
            QCOMPARE(counted(statement(deposit, paid, book)), QList<int>({0, 1, 0, 0}));
            // The result that follows from both adds nothing.
            QCOMPARE(counted(statement({"날짜", "손익"}, {"2026-12-26", "50000"}, book)), QList<int>({0, 1, 0, 0}));
            QCOMPARE(counted(statement({"날짜", "손익"}, {"2026-12-26", "60000"}, book)), QList<int>({0, 0, 1, 0}));
        }
        const auto book = statement(balances, worth, ledger).candidate;
        // The columns of the user stay as they were. Only an empty one is filled, and the preview tells about others.
        struct Branch {
            QString before, after, kept;
            bool told;
        };
        for (const auto& [before, after, kept, told] :
             {Branch{"본점", "", "본점", false}, Branch{"본점", "본점", "본점", false},
              Branch{"본점", "강남", "본점", true}, Branch{"", "강남", "강남", false}}) {
            const auto first = statement(balances, {"2026-12-26", "10000000", "10350000", before}, ledger);
            const auto more =
                statement({"날짜", "외부 순입금", "지점"}, {"2026-12-26", "300000", after}, first.candidate);
            QCOMPARE(counted(more), QList<int>({1, 0, 0, 0}));
            QCOMPARE(shown(more.candidate).profit, QString("50000"));
            QCOMPARE(more.candidate.statements.value(key).columns.value("지점"), kept);
            QCOMPARE(more.rows.first().reason.contains("이미 적힌 사용자 열은 그대로"), told);
        }
        // Another amount than the first one named is a contradiction, whatever else is added.
        const auto other =
            statement({"날짜", "기말 평가액", "외부 순입금"}, {"2026-12-26", "10360000", "300000"}, book);
        QCOMPARE(counted(other), QList<int>({0, 0, 1, 0}));
        QVERIFY2(other.rows.first().reason.contains("기존 기록을 지운 뒤"), qPrintable(other.rows.first().reason));
        // So is a result that does not follow from both of them, also on a day that the app itself never closed.
        for (const auto& base : {book, statement(balances, worth, {}).candidate})
            QCOMPARE(counted(statement({"날짜", "외부 순입금", "손익"}, {"2026-12-26", "300000", "60000"}, base)),
                     QList<int>({0, 0, 1, 0}));
        const auto stated = statement({"날짜", "외부 순입금", "손익"}, {"2026-12-26", "300000", "50000"}, book);
        QCOMPARE(counted(stated), QList<int>({1, 0, 0, 0}));
        QCOMPARE(shown(stated.candidate).profit, QString("50000"));
        const auto result = statement({"날짜", "손익"}, {"2026-12-26", "50000"}, ledger).candidate;
        const QStringList all{"날짜", "기초 평가액", "기말 평가액", "외부 순입금"};
        QCOMPARE(counted(statement(all, {"2026-12-26", "10000000", "10350000", "290000"}, result)),
                 QList<int>({0, 0, 1, 0}));
        const auto explained = statement(all, {"2026-12-26", "10000000", "10350000", "300000"}, result);
        QCOMPARE(counted(explained), QList<int>({1, 0, 0, 0}));
        QCOMPARE(explained.candidate.statements.value(key).reportedPnl, QString("50000"));
        // Balances do not settle a deposit that is out of date.
        auto doubtful = statement(deposit, paid, ledger).candidate;
        doubtful.statements[key].outdated = true;
        const auto completed = statement(balances, worth, doubtful);
        QCOMPARE(counted(completed), QList<int>({1, 0, 0, 0}));
        QVERIFY(completed.candidate.statements.value(key).outdated);
        QCOMPARE(completed.candidate.statements.value(key).netDeposit, QString("300000"));
        QCOMPARE(shown(completed.candidate).closing, QString("10350000"));
        QVERIFY(shown(completed.candidate).profit.isEmpty());
        // The user may have emptied an amount of the diary on purpose.
        Sheet diary;
        diary.headers = {"날짜", "손익"};
        diary.rows = {{"2026-12-26", "50000"}};
        const auto own = imported(diary);
        QCOMPARE(own.ready, 1);
        diary.headers[1] = "기말 평가액";
        const auto more = imported(diary, own.candidate);
        QCOMPARE(counted(more), QList<int>({0, 0, 1, 0}));
        QVERIFY2(more.rows.first().reason.contains("고치거나 지운 뒤"), qPrintable(more.rows.first().reason));
    }
    void costsAreTakenOffWhicheverColumnHoldsTheResult() {
        const auto day = [](const QStringList& headers, const QStringList& row, bool included) {
            Sheet file;
            file.headers = headers;
            file.rows = {row};
            auto mapping = suggestMapping(file, {});
            mapping.includesCosts = included;
            const auto result = previewImport(file, mapping, {});
            return result.ready ? result.candidate.days.first().reportedPnl : result.rows.first().reason;
        };
        for (const auto* title : {"손익", "원본 일지 손익"}) {
            QCOMPARE(day({"날짜", title, "수수료"}, {"2026-12-22", "10000", "1500"}, false), QString("8500"));
            QCOMPARE(day({"날짜", title, "수수료"}, {"2026-12-22", "10000", "1500"}, true), QString("10000"));
            QVERIFY(day({"날짜", title, "수수료"}, {"2026-12-22", "10000", ""}, false).contains("0을 명시"));
        }
        QCOMPARE(day({"날짜", "손익", "원본 일지 손익", "수수료"}, {"2026-12-22", "10000", "12000", "1500"}, false),
                 QString("8500"));
        // Beside balances, which know their costs, what the diary says is only noted.
        QCOMPARE(day({"날짜", "기초", "기말", "순입금", "원본 일지 손익", "수수료"},
                     {"2026-12-22", "100", "125", "5", "23", "2"}, false),
                 QString("21"));
    }
    void twoResultsOfADayAreBothKept() {
        const auto column = QStringLiteral("원본 일지 손익");
        Sheet file;
        file.headers = {"날짜", "손익", column, "메모"};
        file.rows = {{"2026-12-22", "3900", "4500", "수수료 반영 전후"},
                     {"2026-12-23", "100", "100", ""},
                     {"2026-12-24", "", "700", ""},
                     {"2026-12-25", "80", "", ""}};
        const auto first = imported(file);
        QCOMPARE(counted(first), QList<int>({4, 0, 0, 0}));
        const auto& book = first.candidate;
        QStringList results, others;
        for (const auto& day : book.days) {
            results << day.reportedPnl;
            others << day.columns.value(column);
        }
        QCOMPARE(results, QStringList({"3900", "100", "700", "80"}));
        QCOMPARE(others, QStringList({"4500", "", "", ""}));
        QVERIFY(book.columns.contains(column));
        for (const bool spreadsheet : {true, false}) {
            const auto exported = exportDays(book.days.values(), book, true);
            Workbook reopened;
            QString error;
            QVERIFY(
                readWorkbook(spreadsheet ? xlsxBytes({exported}) : csvBytes(exported), spreadsheet, &reopened, &error));
            const auto fresh = imported(reopened.sheets.first());
            QCOMPARE(fresh.ready, 4);
            for (auto day = book.days.cbegin(); day != book.days.cend(); ++day) {
                QCOMPARE(fresh.candidate.days.value(day.key()).reportedPnl, day->reportedPnl);
                QCOMPARE(fresh.candidate.days.value(day.key()).columns.value(column), day->columns.value(column));
            }
            QCOMPARE(counted(imported(reopened.sheets.first(), book)), QList<int>({0, 4, 0, 0}));
        }
        // Where a user column has that name already, the second result has no place.
        file.headers.last() = column + " (사용자 열)";
        const auto taken = imported(file);
        QCOMPARE(counted(taken), QList<int>({3, 0, 0, 1}));
        QVERIFY2(taken.rows.first().reason.contains("서로 다른 손익"), qPrintable(taken.rows.first().reason));
    }
    void whatTheDiarySaysIsNeitherFilledInNorPassedOver() {
        Sheet file;
        file.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "손익"};
        file.rows = {{"2026-12-22", "100", "125", "5", "20"}, {"2026-12-23", "125", "150", "15", ""}};
        auto book = imported(file).candidate;
        QCOMPARE(book.days.size(), 2);
        book.days.first().reportedPnl = "19"; // Corrected in the window of that day.
        for (const bool spreadsheet : {true, false}) {
            const auto exported = exportDays(book.days.values(), book, true);
            Workbook reopened;
            QString error;
            QVERIFY(
                readWorkbook(spreadsheet ? xlsxBytes({exported}) : csvBytes(exported), spreadsheet, &reopened, &error));
            auto shared = reopened.sheets.first();
            const auto place = shared.headers.indexOf("원본 일지 손익");
            QVERIFY(place > 0);
            const auto fresh = imported(shared).candidate;
            QCOMPARE(fresh.days.first().reportedPnl, QString("19"));
            QCOMPARE(fresh.days.last().reportedPnl, QString{});
            QCOMPARE(summarize(fresh.days.last()).profit, QString("10"));
            QCOMPARE(counted(imported(shared, book)), QList<int>({0, 2, 0, 0}));
            // Another figure is a contradiction, also if it is the calculated one.
            for (const auto* figure : {"20", "21"}) {
                shared.rows[0][place] = figure;
                QCOMPARE(counted(imported(shared, book)), QList<int>({0, 1, 1, 0}));
            }
            shared.rows[0][place].clear();
            QCOMPARE(counted(imported(shared, book)), QList<int>({0, 2, 0, 0}));
        }
    }
    void deflatedWorkbookUsesTheOriginalEpochAndRejectsActiveContent() {
        Workbook result;
        QString error;
        const auto source = test::sampleWorkbook();
        QVERIFY2(readWorkbook(source, true, &result, &error), qPrintable(error));
        QCOMPARE(result.sheets.size(), 2);
        QCOMPARE(result.sheets[0].name, QString("12월"));
        QCOMPARE(result.sheets[1].name, QString("1월"));
        QVERIFY(result.sheets[0].date1904);
        QCOMPARE(result.sheets[0].rows[0][2], QString("합성 복기"));
        // The file says that 1+1 was 999999 when it was saved. Nothing is calculated here.
        QVERIFY(result.sheets[0].calculated && !result.sheets[1].calculated);
        QCOMPARE(result.sheets[0].rows[1][1], QString("999999"));
        QVERIFY(result.warning.isEmpty());
        const auto first = previewImport(result.sheets[0], suggestMapping(result.sheets[0], {}), {});
        QCOMPARE(first.ready, 2);
        QCOMPARE(first.unknown, 1);
        QVERIFY(first.rows.last().reason.contains("‘손익’"));
        QCOMPARE(first.candidate.days.first().date, QDate(1904, 1, 1).addDays(44919));
        QCOMPARE(first.candidate.days.first().reportedPnl, QString("42000"));
        QCOMPARE(first.candidate.reviews.first().memo, QString("합성 복기"));
        const auto second = previewImport(result.sheets[1], suggestMapping(result.sheets[1], {}), {});
        QCOMPARE(second.ready, 1);
        QCOMPARE(second.candidate.days.first().reportedPnl, QString("-0.003"));
        for (const auto& invalid : {test::sampleWorkbook(true, false), test::sampleWorkbook(false, true)}) {
            QVERIFY(!readWorkbook(invalid, true, &result, &error));
            QVERIFY(!error.isEmpty());
            QVERIFY(result.sheets.isEmpty());
        }
    }
    void handMadeWorkbooksNeedNoRebuilding() {
        // A title, totals and an empty first column, a value outside the table
        // and the page setup that Excel stores with every printed sheet.
        const QList<QStringList> table{
            {"", "2026년 매매일지"},
            {},
            {"", "총 손익", "12,000", "승률", "50%", "=SUM(I5:I6)"},
            {"", "진입일시", "청산일시", "종목", "방향", "진입가", "종료가", "", "손익"},
            {"", "2026-12-26 10:00", "2026-12-26 11:00", "ABCUSDT", "매수", "100", "110", "", "10"},
            {"", "2026-12-27 10:00", "2026-12-27 11:00", "ABCUSDT", "매도", "110", "120", "지지선 확인", "-10", "",
             "옆에 적은 말"}};
        const test::Parts printed{{"xl/printerSettings/printerSettings1.bin", QByteArray("\0\1binary", 8)}};
        QStringList wide(200, "x");
        const QList<std::pair<QByteArray, QList<QStringList>>> sheets{
            {"대시보드", {{"=TODAY()", "=1+1"}, {"=2+2", "합계"}}},
            {"차트", {}},
            {"달력", {wide}},
            {"안내", {{QString("설명 ").repeated(200)}}},
            {"매매", table}};
        Workbook book;
        QString error;
        QVERIFY2(readWorkbook(test::workbookWith(sheets, printed), true, &book, &error), qPrintable(error));
        QStringList names;
        for (const auto& sheet : std::as_const(book.sheets))
            names << sheet.name;
        QCOMPARE(names, QStringList({"대시보드", "안내", "매매"}));
        QVERIFY2(book.warning.contains("제외했어요 · 달력"), qPrintable(book.warning));
        const auto& sheet = book.sheets.last();
        QCOMPARE(sheet.leadingRows, 2);
        QCOMPARE(sheet.headers,
                 QStringList({"진입일시", "청산일시", "종목", "방향", "진입가", "종료가", "H열", "손익", "K열"}));
        QVERIFY(!sheet.calculated); // The only formula stands above the table.
        const auto mapping = suggestMapping(sheet, {});
        QCOMPARE(mapping.fields,
                 QStringList({"opened", "closed", "symbol", "side", "entry", "exit", "extra", "pnl", "extra"}));
        const auto result = previewImport(sheet, mapping, {});
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QCOMPARE(result.ready, 2);
        QCOMPARE(result.candidate.columns, QStringList({"H열", "K열"}));
        const auto trades = projectTrades(result.candidate);
        QCOMPARE(trades.size(), 2);
        QCOMPARE(trades.first().pnl, QString("-10"));
        QCOMPARE(trades.last().pnl, QString("10"));

        // Without known names the header is the first row as wide as the data.
        const auto plain = test::workbookWith({{"기록", {{"제목"}, {"가", "나", "다"}, {"1", "2", "3"}}}});
        QVERIFY2(readWorkbook(plain, true, &book, &error), qPrintable(error));
        QCOMPARE(book.sheets.first().headers, QStringList({"가", "나", "다"}));
        QCOMPARE(book.sheets.first().leadingRows, 1);
        // Only the printed page setup is a harmless binary part.
        QVERIFY(!readWorkbook(test::workbookWith(sheets, {{"xl/ctrlProps/control1.bin", "x"}}), true, &book, &error));
        QVERIFY2(error.contains("매크로나 웹 링크"), qPrintable(error));
        QVERIFY(!readWorkbook(test::workbookWith({{"달력", {wide}}}), true, &book, &error));
        QVERIFY2(error.contains("128열"), qPrintable(error));
    }
    void storedFormulaResultsAreReadAndNothingIsExecuted() {
        const auto trade = [](const QString& result, const QString& rate, const QString& note) {
            return QStringList{"2026-12-21",
                               "가상전자",
                               "<><v>70000.1</v>",
                               "<><v>3</v>",
                               "<><f>TODAY()</f><v>46382</v>",
                               "<><v>70100.2</v>",
                               result,
                               rate,
                               note};
        };
        const QList<QStringList> rows{
            {"매수일", "종목", "매수가", "수량", "매도일", "매도가", "손익", "수익률", "메모"},
            trade("<><f>(F2-C2)*D2</f><v>300.2999999999738</v>", "< t=\"e\"><f>G2/0</f><v>#DIV/0!</v>",
                  "< t=\"str\"><f>\"\"</f><v></v>"),
            trade("<><f>(F3-C3)*D3</f><v></v>", "", ""),
            trade("<><f>(F4-C4)*D4</f>", "", ""),
            trade("< t=\"e\"><f>UNKNOWN()</f><v>#NAME?</v>", "", "")};
        Workbook book;
        QString error;
        QVERIFY2(readWorkbook(test::workbookWith({{"기록", rows}}), true, &book, &error), qPrintable(error));
        const auto& sheet = book.sheets.first();
        QVERIFY(sheet.calculated);
        auto result = previewImport(sheet, suggestMapping(sheet, {}), {});
        QCOMPARE(result.ready, 1);
        QCOMPARE(result.unknown, 3);
        const auto stored = result.candidate.trades.first();
        QCOMPARE(stored.closed, midnight(QDate(2026, 12, 26)));
        QCOMPARE(stored.pnl, QString("300.3")); // As the program shows it, without binary noise.
        // An error in a personal column stays as written and does not cost the trade.
        QCOMPARE(stored.columns.value("수익률"), QString("#DIV/0!"));
        QVERIFY(result.candidate.reviews.isEmpty());
        for (int row = 1; row < 4; ++row)
            QVERIFY2(result.rows.at(row).reason.contains("‘손익’"), qPrintable(result.rows.at(row).reason));

        // A library that cannot calculate writes zeros and asks the next program to do it.
        const QByteArray outdated = "<calcPr calcId=\"1\" fullCalcOnLoad=\"1\"/>";
        QVERIFY(readWorkbook(test::workbookWith({{"기록", rows}}, {}, outdated), true, &book, &error));
        result = previewImport(book.sheets.first(), suggestMapping(book.sheets.first(), {}), {});
        QCOMPARE(result.unknown, 4);
        QVERIFY(result.rows.first().reason.contains("‘매도일’"));

        const QList<QStringList> numbers{
            {"가", "나", "다"},
            {"<><v>0.30000000000000004</v>", "<><v>1234567890123456789</v>", "<><v>1.2300000000000001E-5</v>"},
            {"<><v>46382.604166666664</v>", "<><v>300.2999999999738</v>", "0.30000000000000004"},
            {"<><f>A</f><v>1.9999999999999996E4</v>", "<><f>A</f><v>5.5511151231257827E-17</v>",
             "<><f>A</f><v>1.23456789012345E-5</v>"}};
        QVERIFY(readWorkbook(test::workbookWith({{"수", numbers}}), true, &book, &error));
        QCOMPARE(book.sheets.first().rows,
                 QList<QStringList>({{"0.3", "1234567890123456789", "0.0000123"},
                                     {"46382.604166666664", "300.2999999999738", "0.30000000000000004"},
                                     {"20000", "5.55111512312578E-17", "0.0000123456789012345"}}));
        QCOMPARE(parseTime("46382.604166666664", seoul()), parseTime("2026-12-26 14:30:00", seoul()));

        // Written, stored, and read again. Only what binary arithmetic added is taken away.
        const auto cell = [&](const QString& xml) {
            const auto file = test::workbookWith({{"수", {{"가", "나"}, {"x", xml}}}});
            return readWorkbook(file, true, &book, &error) ? book.sheets.first().rows.first().value(1) : error;
        };
        const QList<std::array<QString, 3>> cases{
            {"5E-12", "0.000000000005", "0.000000000005"},
            {"8.5E-12", "0.0000000000085", "0.0000000000085"},
            {"5.6843418860808015E-14", "0.00000000000005684341886080802", "5.68434188608080E-14"},
            {"8.33333333333333E-14", "0.0000000000000833333333333333", "8.33333333333333E-14"},
            {"1.00004300184908E-6", "0.00000100004300184908", "0.00000100004300184908"},
            {"1.0000000000287557E-6", "0.0000010000000000287557", "0.000001"},
            {"3.3333333333333335E-11", "0.000000000033333333333333335", "0.0000000000333333333333333"},
            {"1.23456789012345E-12", "0.00000000000123456789012345", "0.00000000000123456789012345"},
            {"0.123456789012345678", "0.123456789012345678", "0.123456789012345678"},
            {"0.01234567891234", "0.01234567891234", "0.01234567891234"},
            {"1234567890123.456", "1234567890123.456", "1234567890123.46"},
            {"1234567890123456.0", "1234567890123456", "1234567890123456"},
            {"1234567890123457.0", "1234567890123457", "1234567890123457"},
            {"1.1000000000000001", "1.1", "1.1"},
            {"210300.59999999998", "210300.6", "210300.6"},
            {"33.333333333333336", "33.333333333333336", "33.3333333333333"},
            {"-300.29999999997381", "-300.2999999999738", "-300.3"},
            {"-1.4210854715202004E-14", "-0.000000000000014210854715202004", "-1.42108547152020E-14"},
            {"0.0", "0", "0"},
            {"3", "3", "3"}};
        for (const auto& [stored, typed, calculated] : cases) {
            QCOMPARE(cell("<><v>" + stored + "</v>"), typed);
            QCOMPARE(cell("<><f>A1</f><v>" + stored + "</v>"), calculated);
        }
        // TRUE is no amount of 1, and an error is one whatever it is called.
        QCOMPARE(cell("< t=\"b\"><f>B2&gt;0</f><v>1</v>"), QString("TRUE"));
        QCOMPARE(cell("< t=\"b\"><v>0</v>"), QString("FALSE"));
        for (const auto& xml :
             {"< t=\"e\"><v>#FIELD!</v>", "< t=\"e\"><v>#NEW_IN_2030!</v>", "< t=\"e\">", "< t=\"b\"><f>A1</f>"})
            QVERIFY2(unreadableCell(cell(xml)), xml);
        // An empty text is a result. No result at all means that nothing was calculated.
        QCOMPARE(cell("< t=\"str\"><f>A1</f><v></v>"), QString());
        QVERIFY(uncalculatedCell(cell("< t=\"str\"><f>IF(A2,\"매수\",\"매도\")</f>")));

        const QStringList titles{"날짜", "손익", "수익률"};
        const auto day = [&](const QString& amount, const QString& rate, const QByteArray& settings = {}) {
            const QList<QStringList> table{titles, {"2026-12-26", amount, rate}};
            if (!readWorkbook(test::workbookWith({{"수", table}}, {}, settings), true, &book, &error))
                return ImportPreview{};
            return previewImport(book.sheets.first(), suggestMapping(book.sheets.first(), {}), {});
        };
        const QString sum = "<><f>1+1</f><v>2</v>";
        QCOMPARE(day(sum, "").ready, 1);
        // An amount this small is a rounding error or real. Only the user can tell, except beside a date.
        const QString rest = "<><f>0.1+0.2-0.3</f><v>5.5511151231257827E-17</v>";
        const auto held = day(rest, "");
        QCOMPARE(held.unknown, 1);
        QVERIFY2(held.rows.first().reason.contains("5.55111512312578E-17"), qPrintable(held.rows.first().reason));
        const auto noted = day("5", rest); // A column of the user's own is kept as it stands.
        QCOMPARE(noted.ready, 1);
        QCOMPARE(noted.candidate.days.first().columns.value("수익률"), QString("5.55111512312578E-17"));
        QCOMPARE(day("<><v>5.5511151231257827E-17</v>", "").ready, 1); // Typed, not calculated.
        const QList<QStringList> clocks{
            {"날짜", "진입 시각", "종목", "방향"},
            {"2026-12-26", "<><f>MOD(B9,1)</f><v>-1.4210854715202004E-14</v>", "BTC", "매수"}};
        QVERIFY(readWorkbook(test::workbookWith({{"수", clocks}}), true, &book, &error));
        const auto midnightTrade = previewImport(book.sheets.first(), suggestMapping(book.sheets.first(), {}), {});
        QCOMPARE(midnightTrade.ready, 1);
        QCOMPARE(midnightTrade.candidate.trades.first().opened, midnight(QDate(2026, 12, 26)));
        QVERIFY(!midnightTrade.candidate.trades.first().openedDay);
        QCOMPARE(day("< t=\"b\"><v>1</v>", "").unknown, 1);
        QCOMPARE(day("5", "<><f>B2/0</f>").unknown, 1); // Otherwise a mark of this program would be stored.
        for (const auto& settings : {"<calcPr calcCompleted=\"0\"/>", "<calcPr calcMode=\"manual\" calcOnSave=\"0\"/>"})
            QCOMPARE(day(sum, "", settings).unknown, 1);
        for (const auto& settings :
             {"<calcPr calcMode=\"manual\"/>", "<calcPr calcId=\"191029\" forceFullCalc=\"1\"/>"})
            QCOMPARE(day(sum, "", settings).ready, 1); // Saving recalculated these.
    }
    void theLastMomentOfADayIsNoRoundNumber() {
        // As an amount these digits are 46,383. Programs also write the last microsecond of a day like that.
        const QString last = "<><v>46382.99999999999</v>", noon = "<><v>46382.5</v>";
        const QList<QStringList> rows{{"진입 시각", "종료 시각", "종목", "방향", "수량", "진입가", "내 열"},
                                      {last, "", "AAA", "매수", last, last, last},
                                      {"", "", "BBB", "매수", "1", "", ""},
                                      {noon, last, "CCC", "매수", "1", "5", ""},
                                      {"<><f>A1+B1</f><v>46382.99999999999</v>", "", "DDD", "매수", "1", "", ""},
                                      {"<mergeCells><mergeCell ref=\"A2:A3\"/></mergeCells>"}};
        Workbook book;
        QString error;
        QVERIFY2(readWorkbook(test::workbookWith({{"수", rows}}), true, &book, &error), qPrintable(error));
        const auto& sheet = book.sheets.first();
        const auto result = previewImport(sheet, suggestMapping(sheet, {}), {});
        QCOMPARE(result.ready, 4);
        QMap<QString, Trade> trades;
        for (const auto& t : result.candidate.trades)
            trades.insert(t.symbol, t);
        const auto next = midnight(QDate(2026, 12, 27));
        for (const auto& [symbol, time, dayOnly] :
             QList<std::tuple<QString, qint64, bool>>{{"AAA", next - 1, false},
                                                      {"BBB", next - 1, false},
                                                      {"CCC", next - 12 * 3600000LL, false},
                                                      {"DDD", next, true}}) { // Calculated, so it is midnight.
            QCOMPARE(trades.value(symbol).opened, time);
            QCOMPARE(trades.value(symbol).openedDay, dayOnly);
        }
        QCOMPARE(trades.value("CCC").closed, next - 1);
        const auto first = trades.value("AAA");
        for (const auto& amount : {first.quantity, first.entryPrice, first.columns.value("내 열")})
            QCOMPARE(amount, QString("46383"));
        // With more digits than a binary number holds it still is that day, whichever way the file is written.
        bool dayOnly = true;
        for (const auto* text : {"46382.999999999999", "46382.99999999999999999999", "46382.9999999999"}) {
            QCOMPARE(parseTime(text, seoul(), false, &dayOnly), next - 1);
            QVERIFY(!dayOnly);
            Sheet long_;
            long_.headers = {"종목", "방향", "진입 시각", "종료 시각", "손익"};
            long_.rows = {{"AAA", "매수", noon, QString("<><v>%1</v>").arg(text), "400"}};
            QVERIFY2(
                readWorkbook(test::workbookWith({{"수", {long_.headers, long_.rows.first()}}}), true, &book, &error),
                qPrintable(error));
            const auto trade = imported(book.sheets.first()).candidate.trades.first();
            QCOMPARE(trade.closed, next - 1);
            QVERIFY(!trade.closedDay);
        }
        for (const auto* text : {"46383", "46383.0", "46383.000000000000001"}) {
            QCOMPARE(parseTime(text, seoul(), false, &dayOnly), next);
            QVERIFY2(dayOnly, text);
        }
        // An exponent never makes a long text of it.
        for (const auto* text : {"0E999999999", "1E999999999", "9.99E-999999999", "4.6383E4"}) {
            QVERIFY2(
                readWorkbook(test::workbookWith({{"수", {{"날짜", "손익"}, {QString("<><v>%1</v>").arg(text), "5"}}}}),
                             true, &book, &error),
                text);
            QCOMPARE(imported(book.sheets.first()).ready, text == QByteArray("4.6383E4") ? 1 : 0);
        }
    }
    void aMergedDateCoversItsRowsButAMergedAmountDoesNot() {
        const QList<QStringList> rows{
            {"12월 매매"},
            {"날짜", "종목", "방향", "손익", "메모"},
            {"2026-12-26", "BTC", "매수", "5", "같은 날"},
            {"", "ETH", "매도", "-2", ""},
            {},
            {"", "SOL", "매수", "1", ""},
            {"2026-12-27", "BTC", "매수", "9", ""},
            {"2026-12-27", "BTC", "매수", "", ""},
            {"<mergeCells><mergeCell ref=\"A1:E1\"/><mergeCell ref=\"A3:A6\"/><mergeCell ref=\"E3:E4\"/>"
             "<mergeCell ref=\"D7:D8\"/><mergeCell ref=\"A9:A12\"/></mergeCells>"}};
        Workbook book;
        QString error;
        QVERIFY2(readWorkbook(test::workbookWith({{"기록", rows}}), true, &book, &error), qPrintable(error));
        const auto& sheet = book.sheets.first();
        QCOMPARE(sheet.leadingRows, 1);
        QCOMPARE(sheet.rows.size(), 5);
        QCOMPARE(sheet.merges.size(), 3);
        QCOMPARE(cellText(sheet, 2, 0), QString("2026-12-26"));
        QCOMPARE(cellText(sheet, 3, 0), QString("2026-12-27"));
        auto mapping = suggestMapping(sheet, {});
        auto result = previewImport(sheet, mapping, {});
        QCOMPARE(result.ready, 3);
        QCOMPARE(result.unknown, 2);
        for (int row = 0; row < 3; ++row)
            QCOMPARE(result.candidate.trades.value(result.rows.at(row).key).opened, midnight(QDate(2026, 12, 26)));
        QCOMPARE(result.candidate.reviews.size(), 2); // The note was written beside both rows.
        for (int row = 3; row < 5; ++row)
            QVERIFY2(result.rows.at(row).reason.contains("‘손익’ 칸이 다른 칸과 병합"),
                     qPrintable(result.rows.at(row).reason));
        mapping.fields[3] = "ignore";
        QCOMPARE(previewImport(sheet, mapping, {}).ready, 5);
    }
    void aMergedNoteIsReadAsItIsShown() {
        const auto imported = [](const QStringList& headers, const QList<QStringList>& rows, const QString& merged,
                                 Sheet* seen = nullptr) {
            QList<QStringList> table{headers};
            table.append(rows);
            table.append(QStringList{"<mergeCells><mergeCell ref=\"" + merged + "\"/></mergeCells>"});
            Workbook book;
            QString error;
            if (!readWorkbook(test::workbookWith({{"기록", table}}), true, &book, &error))
                return ImportPreview{};
            if (seen)
                *seen = book.sheets.first();
            return previewImport(book.sheets.first(), suggestMapping(book.sheets.first(), {}), {});
        };
        // A note, a price level and a column of the user's own hold for every row they cover.
        const QStringList headers{"날짜", "종목", "방향", "손익", "", "전략", "손절가", "위험액", "내 열"};
        const QList<QStringList> rows{{"2026-12-26", "BTC", "매수", "5", "", "돌파", "95", "10", "가"},
                                      {"2026-12-26", "ETH", "매수", "6", "", "", "", "", "숨은 값"}};
        for (const auto& [merged, column] : {std::pair{"F2:F3", 4}, std::pair{"G2:G3", 5}, std::pair{"I2:I3", 7}}) {
            Sheet sheet;
            const auto result = imported(headers, rows, merged, &sheet);
            QCOMPARE(result.ready, 2);
            const auto shown = cellText(sheet, 1, column);
            QCOMPARE(shown, cellText(sheet, 0, column));
            QVERIFY(!shown.isEmpty());
            const auto trade = result.candidate.trades.value(result.rows.last().key);
            const auto review = result.candidate.reviews.value(trade.id);
            QVERIFY(QStringList({review.strategy, review.stop, trade.columns.value("내 열")}).contains(shown));
        }
        QCOMPARE(imported(headers, rows, "H2:H3").unknown, 2); // An amount may be the total of both.
        // The text of a cell over two columns says nothing about the second one.
        auto wide = rows;
        wide[0][3].clear();
        auto result = imported(headers, wide, "C2:D2");
        QCOMPARE(result.rows.first().status, ImportRow::Status::Unknown);
        QVERIFY(result.rows.first().reason.contains("‘손익’"));
        QCOMPARE(result.rows.last().status, ImportRow::Status::Ready);
        result = imported(headers, wide, "B2:D3");
        QCOMPARE(result.unknown, 2);
        // A note may reach over an unused column or a column of the user's own.
        QCOMPARE(imported(headers, rows, "D2:E2").ready, 2);
        QCOMPARE(imported(headers, {rows.first().mid(0, 6), rows.last().mid(0, 5)}, "F2:I2").ready, 2);
        // The currency of two fees of nothing differs from the second trade only once it is spread over both.
        result = imported(
            {"날짜", "종목", "방향", "비용", "비용 통화", "손익", "통화"},
            {{"2026-12-25", "A", "매수", "0", "USDT", "1", "USDT"}, {"2026-12-26", "B", "매수", "0", "", "400", "KRW"}},
            "E2:E3");
        QCOMPARE(result.ready, 2);
        for (const auto& trade : result.candidate.trades)
            QCOMPARE(trade.columns, (QMap<QString, QString>{{"비용 통화", "USDT"}}));
    }
    void impossibleRowNumbersNeverMoveARow() {
        // No sheet has more than 1,048,576 rows. A damaged file may claim any number.
        const auto open = [](const QString& amount, const QString& merged, Workbook* book) {
            const QList<QStringList> table{{"날짜", "손익"},
                                           {"2026-12-26", amount},
                                           {"2026-12-27", "6"},
                                           {"<mergeCells><mergeCell ref=\"" + merged + "\"/></mergeCells>"}};
            QString error;
            return readWorkbook(test::workbookWith({{"기록", table}}), true, book, &error);
        };
        for (const QString last : {"1048577", "2147483647", "2147483648", "99999999999999999999"}) {
            Workbook book;
            QVERIFY(open("5", "A2:A" + last, &book));
            QVERIFY(book.sheets.first().merges.isEmpty());
            QCOMPARE(book.sheets.first().rows, QList<QStringList>({{"2026-12-26", "5"}, {"2026-12-27", "6"}}));
        }
        Workbook book;
        for (const QString row : {"1048577", "2147483647"})
            QVERIFY(!open("<><v>5</v></c></row><row r=\"" + row + "\"><c><v>7</v>", "A9:A9", &book));
        QVERIFY(open("<><v>5</v></c></row><row r=\"1048575\"><c><v>7</v>", "A9:A9", &book));
    }
    void titleLinesOfACsvAreSkippedButShiftedRowsAreRefused() {
        Workbook book;
        QString error;
        const QByteArray lines = "내 매매일지\n\n날짜,일간손익,,메모\n2026-12-26,5,,\n2026-12-27,6,,\"가, 나\"\n";
        QVERIFY2(readWorkbook(lines, false, &book, &error), qPrintable(error));
        QCOMPARE(book.sheets.first().leadingRows, 1);
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "일간손익", "메모"}));
        QCOMPARE(book.sheets.first().rows,
                 QList<QStringList>({{"2026-12-26", "5", ""}, {"2026-12-27", "6", "가, 나"}}));
        QVERIFY2(readWorkbook("내 매매일지\n날짜\t일간손익\n2026-12-26\t5\n", false, &book, &error), qPrintable(error));
        QCOMPARE(book.sheets.first().headers, QStringList({"날짜", "일간손익"}));
        // An unquoted thousands separator moves every later value by one column.
        QVERIFY(!readWorkbook("날짜,일간손익\n2026-12-26,1,234\n", false, &book, &error));
        QVERIFY2(error.contains("열 수"), qPrintable(error));
        // Excel in Korean saves plain CSV in a legacy encoding.
        QVERIFY(!readWorkbook("\xb3\xaf\xc2\xa5,1\n", false, &book, &error));
        QVERIFY2(error.contains("CSV UTF-8"), qPrintable(error));
    }
    void unsafeWorkbookAndFormulaText() {
        auto sheet = synthetic();
        sheet.rows[0][13] = "  =HYPERLINK(\"https://example.invalid\")";
        sheet.rows[0][12] = "@formula";
        auto csv = csvBytes(sheet);
        QVERIFY(csv.contains("'  =HYPERLINK") && csv.contains("'@formula"));
        const auto xlsx = xlsxBytes({sheet});
        QVERIFY(xlsx.contains("inlineStr") && !xlsx.contains("<f>") && !xlsx.contains("<hyperlink"));
        Workbook result;
        QString error;
        auto damaged = xlsx;
        damaged[40] ^= 1;
        QVERIFY(!readWorkbook(damaged, true, &result, &error));
        QVERIFY(result.sheets.isEmpty());
        QVERIFY(!readWorkbook("a,b\n\"bad", false, &result, &error));
        QVERIFY(!readWorkbook(xlsx.left(xlsx.size() - 1), true, &result, &error));
        auto broken = sheet;
        broken.rows[0][10] = "#DIV/0!";
        const auto excluded = previewImport(broken, suggestMapping(broken, {}), {});
        QCOMPARE(excluded.ready, 0);
        QCOMPARE(excluded.unknown, 1);
        QVERIFY(excluded.rows.first().reason.contains("‘손익’"));
        sheet.headers[13] = "API Key";
        QCOMPARE(suggestMapping(sheet, {}).fields[13], "ignore");
        // A choice saved before this title counted as a credential does not lock the file out.
        Journal earlier;
        auto fields = suggestMapping(sheet, {}).fields;
        fields[13] = "extra";
        earlier.mappings.insert(idFor("columns", sheet.headers),
                                QJsonObject{{"fields", QJsonArray::fromStringList(fields)}});
        QCOMPARE(suggestMapping(sheet, earlier).fields[13], "ignore");
        QCOMPARE(suggestMapping(sheet, earlier).fields[12], "memo");
        QCOMPARE(previewImport(sheet, suggestMapping(sheet, earlier), earlier).ready, 1);
        for (const auto& title :
             QStringList{"API 키", "ＡＰＩ－ＫＥＹ", "시드", "client_id", "access.token", "비밀\u200b키"})
            QVERIFY2(sensitiveColumn(title), qPrintable(title));
        Sheet tricky;
        tricky.name = "합성";
        tricky.headers = {"=1+1", "메모", "수치"};
        tricky.rows = {{QStringLiteral("\ufeff=Fake()"), QStringLiteral("\u200b  ＠Fake()"), "-1.23"}};
        QCOMPARE(tricky.rows.first().first().front(), QChar(0xfeff));
        const auto safe = csvBytes(tricky);
        QVERIFY(safe.contains("\"'=1+1\""));
        QVERIFY(safe.contains(QStringLiteral("'\ufeff=Fake()").toUtf8()));
        QVERIFY(safe.contains(QStringLiteral("'\u200b  ＠Fake()").toUtf8()));
        QVERIFY(safe.contains("\"-1.23\""));
    }
    void onlyOwnRecordsCanBeDeleted() {
        auto book = previewImport(synthetic(), suggestMapping(synthetic(), {}), {}).candidate;
        const auto trade = book.trades.first();
        QVERIFY(removableTrade(book, trade) && !book.reviews.isEmpty());
        QVERIFY(removeTrade(book, trade));
        QVERIFY(book.trades.isEmpty() && book.reviews.isEmpty());
        QVERIFY(!removeTrade(book, trade));

        Sheet fills;
        fills.headers = {"거래소", "종목", "방향", "체결 시각", "체결가", "수량", "체결 ID", "계획 준수", "메모"};
        fills.rows = {{"가상", "ABC", "매수", "2026-12-26 10:00:00", "100", "1", "1", "계획대로", "진입"},
                      {"가상", "ABC", "매도", "2026-12-26 11:00:00", "110", "1", "2", "충동 매매", "따로 남은 메모"},
                      {"가상", "ABC", "매수", "2026-12-26 12:00:00", "110", "1", "3", "", "다음 매매"}};
        book = previewImport(fills, suggestMapping(fills, {}), {}).candidate;
        auto trades = projectTrades(book);
        const auto closed = *std::find_if(trades.cbegin(), trades.cend(), [](const auto& t) { return t.closed; });
        QCOMPARE(book.reviews.size(), 3);
        auto observed = book;
        for (auto& event : observed.events)
            event.scope = "fake-account"; // Read from an exchange.
        QVERIFY(!removableTrade(observed, closed) && !removeTrade(observed, closed));
        QCOMPARE(observed.events.size(), 3);
        QVERIFY(removeTrade(book, closed));
        QCOMPARE(book.events.size(), 1);
        // A note that waited to be linked again was not written here. It waits on.
        QStringList left;
        for (const auto& review : book.reviews)
            left.append(review.memo);
        left.sort();
        QCOMPARE(left, QStringList({"다음 매매", "따로 남은 메모"}));
        QCOMPARE(unlinkedReviews(book, projectTrades(book)).size(), 1);
        QCOMPARE(previewImport(fills, suggestMapping(fills, {}), book).ready, 2);
    }
    void theFillThatTurnedAPositionKeepsTheNoteOfTheNextTrade() {
        Sheet fills;
        fills.headers = {"거래소", "시장",   "종목",     "방향", "체결 시각", "체결가",
                         "수량",   "수수료", "실현손익", "통화", "체결 ID",   "메모"};
        fills.rows = {
            {"가상", "선물", "BTCUSDT", "매수", "2026-12-26 10:00:00", "100", "1", "0", "0", "USDT", "1", "롱 진입"},
            {"가상", "선물", "BTCUSDT", "매도", "2026-12-26 11:00:00", "110", "2", "0", "10", "USDT", "2", "숏 반전"},
            {"가상", "선물", "BTCUSDT", "매수", "2026-12-26 12:00:00", "90", "1", "0", "20", "USDT", "3", ""}};
        const auto mapping = suggestMapping(fills, {});
        for (const bool rewritten : {false, true}) {
            auto book = previewImport(fills, mapping, {}).candidate;
            const auto trades = projectTrades(book);
            QCOMPARE(trades.size(), 2);
            const auto next = trades.first(), first = trades.last();
            QCOMPARE(first.side + next.side, QString("BUYSELL"));
            QCOMPARE(linkedReview(book, next).memo, QString("숏 반전"));
            if (rewritten) {
                book.reviews[next.id].memo = "나중에 고친 복기";
                book.reviews[next.id].anchors = next.fills;
            }
            const auto note = book.reviews.value(next.id);
            QVERIFY(removeTrade(book, first));
            QCOMPARE(book.events.size(), 1);
            QCOMPARE(book.reviews.keys(), QStringList{next.id});
            QVERIFY(book.reviews.value(next.id) == note);
            // Its entry is gone. The same file brings both trades back, and the note that was kept counts.
            const auto again = previewImport(fills, mapping, book);
            QCOMPARE(again.ready, 2);
            QCOMPARE(again.duplicates, 1);
            QCOMPARE(again.keptNotes, rewritten ? 1 : 0);
            const auto restored = projectTrades(again.candidate);
            QVERIFY(restored == trades);
            QVERIFY(linkedReview(again.candidate, next) == note);
            QCOMPARE(linkedReview(again.candidate, first).memo, QString("롱 진입"));
        }
        // The last of the two takes the closing of the first with it.
        auto book = previewImport(fills, mapping, {}).candidate;
        const auto trades = projectTrades(book);
        QVERIFY(removeTrade(book, trades.first()));
        QCOMPARE(projectTrades(book).size(), 1);
        QCOMPARE(projectTrades(book).first().exclusion, QString());
        QCOMPARE(projectTrades(book).first().closed, qint64(0));
        QCOMPARE(linkedReview(book, trades.last()).memo, QString("롱 진입"));
    }
    void linkRequiresAnExplicitChoice() {
        Journal book;
        Review r;
        r.memo = "원래 복기";
        r.anchors = {"event/original"};
        book.reviews["trade/a"] = r;
        Trade t;
        t.id = "trade/b";
        t.fills = {"event/original", "event/more"};
        QCOMPARE(unlinkedReviews(book, {t}), QStringList{"trade/a"});
        book.reviews[t.id].memo = "다른 복기";
        QVERIFY(!relinkReview(book, "trade/a", t));
        book.reviews.remove(t.id);
        QVERIFY(relinkReview(book, "trade/a", t));
        QVERIFY(unlinkedReviews(book, {t}).isEmpty());
        QCOMPARE(book.reviews[t.id].memo, "원래 복기");
        t.fills.removeLast();
        QCOMPARE(unlinkedReviews(book, {t}), QStringList{"trade/b"});
        book.reviews[t.id].columns["이전 전략"] = "확인 전 비공개";
        const auto detached = exportTrades({t}, book, true, true);
        QVERIFY(!detached.rows.first().contains("원래 복기"));
        QVERIFY(!detached.headers.contains("이전 전략"));
        QVERIFY(!detached.rows.first().contains("확인 전 비공개"));
        QVERIFY(relinkReview(book, t.id, t));
        const auto confirmed = exportTrades({t}, book, true, true);
        QVERIFY(confirmed.rows.first().contains("원래 복기"));
        QVERIFY(confirmed.rows.first().contains("확인 전 비공개"));
    }
    void daysOfAnotherZoneAndTheirNotesSurviveTheExport() {
        Sheet file;
        file.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "메모",
                        "태그", "전략",        "계획 준수",   "내 열"};
        file.rows = {{"2026-12-26", "100", "125", "5", "내 일지", "연습, 분할", "눌림", "계획대로", "가"}};
        const auto key = reviewKey(QDate(2026, 12, 26), PersonalScope);
        const QStringList figures{"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "손익", "통화"};
        const QStringList notes{"계획 준수", "메모", "태그", "전략", "내 열"};
        for (const QByteArray zone : {"Asia/Seoul", "UTC", "America/New_York", "UTC-05:00", "Etc/UTC", "Etc/GMT+5"}) {
            auto mapping = suggestMapping(file, {});
            mapping.zone = zone;
            const auto book = previewImport(file, mapping, {}).candidate;
            QCOMPARE(book.days.size(), 1);
            const auto day = book.days.value(key);
            const bool korean = zone == "Asia/Seoul";
            QCOMPARE(summarize(day).profit, korean ? QString("20") : QString());
            QVERIFY(!withheld(day));
            // The result comes from the balances alone. The diary said nothing about it.
            const auto exported = exportDays(book.days.values(), book, true);
            QCOMPARE(exported.headers, figures + QStringList{korean ? "원본 일지 손익" : "기준 시간대"} + notes);
            QCOMPARE(exported.rows.first().mid(1, 4), QStringList({"100", "125", "5", korean ? "20" : ""}));
            QCOMPARE(exported.rows.first().mid(6, 2), QStringList({korean ? "" : zone, "계획대로"}));
            // Without its notes a file does not tell that there are any.
            QCOMPARE(exportDays(book.days.values(), book, false).headers.size(), 7);
            // An account has no diary that could have said something else.
            auto account = day;
            account.scope = "fake-account";
            QCOMPARE(exportDays({account}, book, false).headers.size(), korean ? 6 : 7);
            for (const bool spreadsheet : {true, false}) {
                Workbook reopened;
                QString error;
                QVERIFY(readWorkbook(spreadsheet ? xlsxBytes({exported}) : csvBytes(exported), spreadsheet, &reopened,
                                     &error));
                const auto& shared = reopened.sheets.first();
                // Whatever zone is chosen for the file, the row names its own.
                auto fields = suggestMapping(shared, {});
                if (!korean)
                    fields.zone = "Asia/Tokyo";
                const auto fresh = previewImport(shared, fields, {});
                QVERIFY2(fresh.ready == 1, qPrintable(fresh.rows.value(0).reason));
                auto restored = fresh.candidate.days.value(key);
                QCOMPARE(restored.reportedPnl, QString());
                restored.updated = day.updated;
                QVERIFY(restored == day);
                QVERIFY(fresh.candidate.reviews == book.reviews);
                QCOMPARE(previewImport(shared, fields, book).duplicates, 1);
            }
        }
        // A Korean day beside it says so. What nobody confirmed stays empty, and the export can tell.
        auto mapping = suggestMapping(file, {});
        mapping.zone = "UTC";
        auto book = previewImport(file, mapping, {}).candidate;
        auto own = evidence();
        own.scope = own.flowScope = own.opening.scope = own.closing.scope = PersonalScope;
        QVERIFY(!withheld(own));
        own.closing.complete = false;
        QVERIFY(withheld(own));
        own.date = own.date.addDays(1);
        own.flowStart = own.opening.time = midnight(own.date);
        own.flowEnd = own.closing.time = midnight(own.date.addDays(1));
        book.days.insert(reviewKey(own.date, own.scope), own);
        const auto mixed = exportDays(book.days.values(), book, false);
        QCOMPARE(mixed.rows.last(), QStringList({"2026-12-27", "10000000", "", "300000", "", "KRW", "Asia/Seoul"}));
        QCOMPARE(mixed.rows.first().last(), QString("UTC"));
        const auto again = previewImport(mixed, suggestMapping(mixed, {}), {});
        QCOMPARE(again.ready, 2);
        QCOMPARE(again.candidate.days.value(key).flowStart, book.days.value(key).flowStart);
        // A zone that nobody knows is no Korean day.
        auto unclear = mixed;
        unclear.rows[0].last() = "서울 근처";
        const auto refused = previewImport(unclear, suggestMapping(unclear, {}), {});
        QCOMPARE(refused.unknown, 1);
        QVERIFY(refused.rows.first().reason.contains("기준 시간대"));
        // Nothing chosen is not the zone of this computer.
        auto open = suggestMapping(file, {});
        open.zone.clear();
        QVERIFY(previewImport(file, open, {}).error.contains("기준 시간대"));
        for (const auto& written : {"KST", "UTC+9", "GMT+09:00", "한국 시간", ""}) {
            unclear.rows[0].last() = written;
            const auto read = previewImport(unclear, suggestMapping(unclear, {}), {});
            QVERIFY2(read.ready == 2 && read.candidate.days.value(key).flowStart == midnight(QDate(2026, 12, 26)),
                     written);
        }
    }
    void aCorrectedResultIsExportedBesideTheCalculation() {
        Sheet file;
        file.headers = {"날짜", "기초 평가액", "기말 평가액", "외부 순입금", "손익", "메모"};
        file.rows = {{"2026-12-24", "80", "90", "", "", ""},
                     {"2026-12-26", "100", "125", "5", "20", "기록"},
                     {"2026-12-28", "", "", "", "7", ""}};
        const auto original = previewImport(file, suggestMapping(file, {}), {}).candidate;
        QCOMPARE(original.days.size(), 3);
        const auto column = QStringLiteral("원본 일지 손익");
        const auto key = reviewKey(QDate(2026, 12, 26), PersonalScope);
        // Nothing is said twice.
        QVERIFY(!exportDays(original.days.values(), original, true).headers.contains(column));
        // The owner of the diary corrected its result, but not the balances.
        auto book = original;
        book.days[key].reportedPnl = "19";
        for (const QByteArray zone : {"", "UTC"}) {
            if (!zone.isEmpty()) { // Beside a day of another zone, which has a column of its own.
                auto mapping = suggestMapping(file, {});
                mapping.zone = zone;
                auto other = file;
                other.rows = {{"2026-12-30", "10", "20", "0", "9", ""}};
                book = previewImport(other, mapping, book).candidate;
                QCOMPARE(book.days.size(), 4);
            }
            for (const bool notes : {true, false}) {
                const auto exported = exportDays(book.days.values(), book, notes);
                const auto place = exported.headers.indexOf(column), result = exported.headers.indexOf("손익");
                QCOMPARE(place, zone.isEmpty() ? 6 : 7);
                QStringList results, stated;
                for (const auto& row : exported.rows) {
                    results << row.at(result);
                    stated << row.at(place);
                }
                QCOMPARE(results.mid(0, 3), QStringList({"", "20", "7"}));
                QCOMPARE(stated.mid(0, 3), QStringList({"", "19", "7"}));
                for (const bool spreadsheet : {true, false}) {
                    Workbook reopened;
                    QString error;
                    QVERIFY(readWorkbook(spreadsheet ? xlsxBytes({exported}) : csvBytes(exported), spreadsheet,
                                         &reopened, &error));
                    const auto& shared = reopened.sheets.first();
                    const auto mapping = suggestMapping(shared, {});
                    const auto fresh = previewImport(shared, mapping, {});
                    QCOMPARE(fresh.ready, book.days.size());
                    QCOMPARE(fresh.candidate.days.value(key).reportedPnl, QString("19"));
                    QCOMPARE(summarize(fresh.candidate.days.value(key)).profit, QString("20"));
                    const auto again = previewImport(shared, mapping, book);
                    QCOMPARE(again.duplicates, book.days.size());
                    QVERIFY(again.candidate == book);
                    // Where the diary was not corrected yet, one of them must be wrong.
                    QCOMPARE(previewImport(shared, mapping, original).conflicts, 1);
                    // The result itself has to agree with the balances as before.
                    auto wrong = shared;
                    wrong.rows[1][result] = "19";
                    QCOMPARE(previewImport(wrong, mapping, {}).conflicts, 1);
                }
            }
        }
        // While the day beside it disagrees there is no result, but the diary still says 19.
        auto next = book.days.value(key);
        next.date = next.date.addDays(1);
        next.opening = {"130", next.scope, next.currency, midnight(next.date), true};
        next.closing = {"130", next.scope, next.currency, midnight(next.date.addDays(1)), true};
        next.flowStart = next.opening.time;
        next.flowEnd = next.closing.time;
        next.reportedPnl.clear();
        book.days.insert(reviewKey(next.date, next.scope), next);
        const auto disputed = exportDays({effectiveDay(book, QDate(2026, 12, 26), PersonalScope)}, book, false);
        QCOMPARE(disputed.rows.first(), QStringList({"2026-12-26", "100", "125", "5", "", "KRW", "19"}));
        const auto restored = previewImport(disputed, suggestMapping(disputed, {}), {});
        QCOMPARE(restored.ready, 1);
        QCOMPARE(restored.candidate.days.value(key).reportedPnl, QString("19"));
    }
    void aUserColumnWithTheNameOfAFieldComesBack() {
        // The fees of a day are a user column. A trade has a field for them.
        Sheet daily, diary;
        daily.headers = {"날짜", "손익", "비용", "체크리스트"};
        daily.rows = {{"2026-12-25", "10000", "500", "예정대로"}};
        diary.headers = {"거래소", "날짜", "종목", "방향", "수량", "비용", "손익", "메모", "내 열", "빈 열"};
        diary.rows = {{"가상", "2026-12-26", "ABC", "매수", "1", "70", "15000", "지지", "가", ""}};
        auto book = previewImport(daily, suggestMapping(daily, {}), {}).candidate;
        book = previewImport(diary, suggestMapping(diary, book), book).candidate;
        QCOMPARE(book.columns, QStringList({"비용", "체크리스트", "내 열", "빈 열"}));
        const auto reopened = [](const Sheet& sheet, bool spreadsheet) {
            Workbook book;
            QString error;
            return readWorkbook(spreadsheet ? xlsxBytes({sheet}) : csvBytes(sheet), spreadsheet, &book, &error)
                       ? book.sheets.first()
                       : Sheet{};
        };
        const auto trades = projectTrades(book);
        QCOMPARE(trades.size(), 1);
        // Only the columns that these trades have, also if they are empty there.
        const auto shared = exportTrades(trades, book, false, true);
        QCOMPARE(shared.headers.count("비용"), 1);
        QCOMPARE(shared.headers.mid(shared.headers.size() - 2), QStringList({"내 열", "빈 열"}));
        // Names of the user's own choice may be those of any field, or look like the mark of the export.
        auto named = book;
        auto& trade = named.trades[trades.first().id];
        trade.columns = {{"비용", "환전 포함"}, {"종목", "비고란"},           {"메모", "둘째 메모"},
                         {"제외", "아니오"},    {"비용 (사용자 열)", "셋째"}, {"진입 시각(UTC)", "00:00"}};
        named.reviews[trade.id].columns = {{"주문 ID", "직접 적은 이름"}, {"새 열", "나"}};
        auto day = named.days.first();
        day.columns = {{"비용", "약 500원"}, {"종목", "ABC 외 2종목"}, {"새 열", "다"}};
        named.days.insert(named.days.firstKey(), day);
        const auto columnsOf = [&](const Trade& t) {
            auto columns = t.columns;
            columns.insert(named.reviews.value(t.id).columns);
            return columns;
        };
        for (const bool spreadsheet : {true, false}) {
            const auto file = reopened(exportTrades(projectTrades(named), named, false, true), spreadsheet);
            const auto fresh = previewImport(file, suggestMapping(file, {}), {});
            QVERIFY2(fresh.ready == 1, qPrintable(fresh.error + fresh.rows.value(0).reason));
            const auto restored = fresh.candidate.trades.first();
            QCOMPARE(restored.columns, columnsOf(trade));
            QCOMPARE(restored.cost, QString("70"));
            QCOMPARE(fresh.candidate.reviews.first().memo, QString("지지"));
            QCOMPARE(previewImport(file, suggestMapping(file, named), named).duplicates, 1);
            // A day with the name of an instrument in a column of its own is still a day.
            const auto days = reopened(exportDays(named.days.values(), named, true), spreadsheet);
            const auto total = previewImport(days, suggestMapping(days, {}), {});
            QVERIFY2(total.ready == 1, qPrintable(total.error + total.rows.value(0).reason));
            QCOMPARE(total.candidate.days.first().columns, day.columns);
            QCOMPARE(total.candidate.days.first().reportedPnl, QString("10000"));
            QCOMPARE(previewImport(days, suggestMapping(days, named), named).duplicates, 1);
        }
    }
    void csvEditExportReimportPreservesColumnsNotesPeriodAndTotals() {
        const QByteArray rawTrades =
            "거래소,시장,종목,방향,진입 시각,종료 시각,수량,진입가,종료가,비용,손익,통화,계획 준수,메모,체크 메모,"
            "원본 ID\n"
            "가상 거래소,현물,ABC,매수,2026-12-26 00:35:00,2026-12-26 01:15:00,1,100000,60000,1000,-40000,KRW,"
            "계획대로,\"손절, \"\"원칙\"\"\n둘째 줄\",=SUM(A1:A2),fake-csv-1\n"
            "가상 거래소,현물,ABC,매수,2026-12-26 23:50:00,2026-12-27 00:15:00,1,100000,172000,2000,72000,KRW,"
            "일부 변경,\"자정 통과\n=1+1 점검\",+목표가 도달,fake-csv-2\n";
        Workbook sourceBook;
        QString error;
        QVERIFY2(readWorkbook(rawTrades, false, &sourceBook, &error), qPrintable(error));
        QCOMPARE(sourceBook.sheets.size(), 1);
        const auto& tradeSheet = sourceBook.sheets.first();
        QCOMPARE(tradeSheet.rows.size(), 2);
        auto map = suggestMapping(tradeSheet, {});
        QCOMPARE(map.fields.at(14), QString("extra"));
        map.includesCosts = false;

        // Cost-excluded PnL must reject rows that omit the fee instead of assuming zero.
        auto missingCost = tradeSheet;
        missingCost.rows[0][9].clear();
        const auto incompleteCost = previewImport(missingCost, map, {});
        QCOMPARE(incompleteCost.ready, 1);
        QCOMPARE(incompleteCost.unknown, 1);
        QVERIFY(incompleteCost.rows.first().reason.contains("비용"));

        const auto imported = previewImport(tradeSheet, map, {});
        QVERIFY2(imported.error.isEmpty(), qPrintable(imported.error));
        QCOMPARE(imported.ready, 2);
        QCOMPARE(imported.duplicates, 0);
        QCOMPARE(imported.conflicts, 0);
        QCOMPARE(imported.unknown, 0);
        QVERIFY(imported.candidate.columns.contains("체크 메모"));

        const QDate dec26(2026, 12, 26), dec27(2026, 12, 27);
        const qint64 firstOpen = midnight(dec26) + 35 * 60000LL;
        const qint64 firstClose = midnight(dec26) + 75 * 60000LL;
        const qint64 secondOpen = midnight(dec26) + (23 * 60 + 50) * 60000LL;
        const qint64 secondClose = midnight(dec27) + 15 * 60000LL;
        auto findByOpened = [](const Journal& book, qint64 opened) -> Trade {
            for (const auto& trade : book.trades)
                if (trade.opened == opened)
                    return trade;
            return {};
        };
        const auto firstTrade = findByOpened(imported.candidate, firstOpen);
        const auto secondTrade = findByOpened(imported.candidate, secondOpen);
        QCOMPARE(firstTrade.closed, firstClose);
        QCOMPARE(firstTrade.cost, QString("1000"));
        QCOMPARE(firstTrade.pnl, QString("-41000"));
        QCOMPARE(firstTrade.columns.value("체크 메모"), QString("=SUM(A1:A2)"));
        QCOMPARE(imported.candidate.reviews.value(firstTrade.id).memo, QString("손절, \"원칙\"\n둘째 줄"));
        QCOMPARE(secondTrade.closed, secondClose);
        QCOMPARE(secondTrade.cost, QString("2000"));
        QCOMPARE(secondTrade.pnl, QString("70000"));
        QCOMPARE(secondTrade.columns.value("체크 메모"), QString("+목표가 도달"));
        QCOMPARE(imported.candidate.reviews.value(secondTrade.id).memo, QString("자정 통과\n=1+1 점검"));

        auto edited = imported.candidate;
        const QString editedMemo1 = QStringLiteral("직접 작성, \"복기\"\n=HYPERLINK(\"https://example.invalid\")");
        const QString editedCol1 = QStringLiteral("@복기열, \"유지\"\n다음 줄");
        const QString editedMemo2 = QStringLiteral("자정 매매 직접 메모");
        edited.reviews[firstTrade.id].memo = editedMemo1;
        edited.reviews[firstTrade.id].columns["체크 메모"] = editedCol1;
        edited.reviews[secondTrade.id].memo = editedMemo2;

        const auto exportedSheet = exportTrades(edited.trades.values(), edited, false, true);
        QVERIFY(exportedSheet.headers.contains("체크 메모"));
        QVERIFY(!exportedSheet.headers.contains("원본 ID"));
        const auto exportedCsv = csvBytes(exportedSheet);
        QVERIFY(exportedCsv.startsWith("\xef\xbb\xbf"));
        QVERIFY(exportedCsv.contains("\"-41000\""));
        QVERIFY(!exportedCsv.contains("\"'-41000\""));
        QVERIFY(exportedCsv.contains("\"'@복기열, \"\"유지\"\"\n다음 줄\""));
        QVERIFY(exportedCsv.contains("\"'+목표가 도달\""));
        QVERIFY(exportedCsv.contains("\"직접 작성, \"\"복기\"\"\n=HYPERLINK(\"\"https://example.invalid\"\")\""));

        Workbook reopened;
        QVERIFY2(readWorkbook(exportedCsv, false, &reopened, &error), qPrintable(error));
        QCOMPARE(reopened.sheets.size(), 1);
        const auto& exportedRows = reopened.sheets.first();
        QCOMPARE(exportedRows.rows.size(), 2);

        // Re-importing the exported CSV into the same journal must not subtract fees again or overwrite edits.
        const auto sameMap = suggestMapping(exportedRows, edited);
        QVERIFY(sameMap.includesCosts);
        const auto reimported = previewImport(exportedRows, sameMap, edited);
        QVERIFY2(reimported.error.isEmpty(), qPrintable(reimported.error));
        QCOMPARE(reimported.ready, 0);
        QCOMPARE(reimported.duplicates, 2);
        QCOMPARE(reimported.conflicts, 0);
        QCOMPARE(reimported.unknown, 0);
        QVERIFY(reimported.candidate == edited);
        QCOMPARE(reimported.candidate.trades.value(firstTrade.id).columns.value("체크 메모"), QString("=SUM(A1:A2)"));
        QCOMPARE(reimported.candidate.reviews.value(firstTrade.id).columns.value("체크 메모"), editedCol1);
        QCOMPARE(reimported.candidate.reviews.value(firstTrade.id).memo, editedMemo1);
        QCOMPARE(reimported.candidate.reviews.value(secondTrade.id).memo, editedMemo2);

        // Importing the exported CSV into a fresh journal preserves period, net PnL, edited notes and inert text.
        const auto freshMap = suggestMapping(exportedRows, {});
        QVERIFY(freshMap.includesCosts);
        const auto fresh = previewImport(exportedRows, freshMap, {});
        QVERIFY2(fresh.error.isEmpty(), qPrintable(fresh.error));
        QCOMPARE(fresh.ready, 2);
        QCOMPARE(fresh.duplicates, 0);
        QCOMPARE(fresh.conflicts, 0);
        QCOMPARE(fresh.unknown, 0);
        const auto freshFirst = findByOpened(fresh.candidate, firstOpen);
        const auto freshSecond = findByOpened(fresh.candidate, secondOpen);
        QCOMPARE(freshFirst.closed, firstClose);
        QCOMPARE(freshFirst.cost, QString("1000"));
        QCOMPARE(freshFirst.pnl, QString("-41000"));
        QCOMPARE(fresh.candidate.reviews.value(freshFirst.id).memo, editedMemo1);
        QCOMPARE(freshFirst.columns.value("체크 메모"), QString("'") + editedCol1);
        QCOMPARE(freshSecond.closed, secondClose);
        QCOMPARE(freshSecond.cost, QString("2000"));
        QCOMPARE(freshSecond.pnl, QString("70000"));
        QCOMPARE(fresh.candidate.reviews.value(freshSecond.id).memo, editedMemo2);
        QCOMPARE(freshSecond.columns.value("체크 메모"), QString("'+목표가 도달"));

        for (const Journal* journal : {static_cast<const Journal*>(&edited), &fresh.candidate}) {
            const auto span = statistics(journal->trades.values(), *journal, PersonalScope, "KRW", midnight(dec26),
                                         midnight(dec27.addDays(1)));
            QCOMPARE(span.completed.count, 2);
            QCOMPARE(span.completed.total, QString("29000"));
            const auto day1 =
                statistics(journal->trades.values(), *journal, PersonalScope, "KRW", midnight(dec26), midnight(dec27));
            QCOMPARE(day1.entered.count, 2);
            QCOMPARE(day1.entered.total, QString("29000"));
            QCOMPARE(day1.exited.count, 1);
            QCOMPARE(day1.exited.total, QString("-41000"));
            const auto day2 = statistics(journal->trades.values(), *journal, PersonalScope, "KRW", midnight(dec27),
                                         midnight(dec27.addDays(1)));
            QCOMPARE(day2.entered.count, 0);
            QCOMPARE(day2.exited.count, 1);
            QCOMPARE(day2.exited.total, QString("70000"));
        }

        // Daily statement CSV: reject contradictory totals and preserve edited notes and custom columns on re-import.
        const QByteArray rawDaily = "날짜,기초 평가액,기말 평가액,외부 순입금,손익,통화,메모,구분 열\n"
                                    "2026-12-26,10000000,10350000,300000,50000,KRW,\"마감 확인, \"\"잠정\"\"\n둘째 "
                                    "줄\",기준 확인\n";
        Workbook dailyBook;
        QVERIFY2(readWorkbook(rawDaily, false, &dailyBook, &error), qPrintable(error));
        const auto& dailySheet = dailyBook.sheets.first();
        auto dailyMap = suggestMapping(dailySheet, {});
        QCOMPARE(dailyMap.fields.at(7), QString("extra"));

        auto mismatch = dailySheet;
        mismatch.rows[0][4] = "60000";
        const auto rejected = previewImport(mismatch, dailyMap, {});
        QCOMPARE(rejected.ready, 0);
        QCOMPARE(rejected.conflicts, 1);

        const auto dailyImported = previewImport(dailySheet, dailyMap, {});
        QVERIFY2(dailyImported.error.isEmpty(), qPrintable(dailyImported.error));
        QCOMPARE(dailyImported.ready, 1);
        const auto dayKey = reviewKey(dec26, PersonalScope);
        auto dailyEdited = dailyImported.candidate;
        QCOMPARE(summarize(dailyEdited.days.value(dayKey)).profit, QString("50000"));
        QCOMPARE(dailyEdited.days.value(dayKey).reportedPnl, QString("50000"));
        QCOMPARE(dailyEdited.days.value(dayKey).columns.value("구분 열"), QString("기준 확인"));
        QCOMPARE(dailyEdited.reviews.value(dayKey).memo, QString("마감 확인, \"잠정\"\n둘째 줄"));
        const auto dailyStats = statistics({}, dailyEdited, PersonalScope, "KRW", midnight(dec26), midnight(dec27));
        QCOMPARE(dailyStats.dailyProfit.value(dec26), QString("50000"));
        QVERIFY(dailyStats.reportedOnly.isEmpty());

        const QString editedDayMemo = QStringLiteral("직접 작성 일간 복기, \"보존\"\n다음 줄");
        dailyEdited.reviews[dayKey].memo = editedDayMemo;
        const auto exportedDailyCsv = csvBytes(exportDays(dailyEdited.days.values(), dailyEdited, true));
        Workbook reopenedDaily;
        QVERIFY2(readWorkbook(exportedDailyCsv, false, &reopenedDaily, &error), qPrintable(error));
        const auto& dailyExportRows = reopenedDaily.sheets.first();
        const auto dailyAgain =
            previewImport(dailyExportRows, suggestMapping(dailyExportRows, dailyEdited), dailyEdited);
        QCOMPARE(dailyAgain.ready, 0);
        QCOMPARE(dailyAgain.duplicates, 1);
        QCOMPARE(dailyAgain.conflicts, 0);
        QVERIFY(dailyAgain.candidate == dailyEdited);
        QCOMPARE(dailyAgain.candidate.reviews.value(dayKey).memo, editedDayMemo);

        const auto dailyFresh = previewImport(dailyExportRows, suggestMapping(dailyExportRows, {}), {});
        QCOMPARE(dailyFresh.ready, 1);
        QCOMPARE(summarize(dailyFresh.candidate.days.value(dayKey)).profit, QString("50000"));
        QCOMPARE(dailyFresh.candidate.days.value(dayKey).reportedPnl, QString("50000"));
        QCOMPARE(dailyFresh.candidate.days.value(dayKey).columns.value("구분 열"), QString("기준 확인"));
        QCOMPARE(dailyFresh.candidate.reviews.value(dayKey).memo, editedDayMemo);
    }
};
QTEST_APPLESS_MAIN(ReportJournalTest)
#include "tst_report_journal.moc"
