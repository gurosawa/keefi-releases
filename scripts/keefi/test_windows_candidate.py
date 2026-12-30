"""Exercise the Windows candidate gates without needing a Windows desktop."""
from pathlib import Path
import runpy
import unittest

build = runpy.run_path(str(Path(__file__).with_name("build-readonly-windows.py")))


class CandidateTests(unittest.TestCase):
    def test_account_report_and_update_suites_are_required(self):
        self.assertLessEqual({"connection_form", "release_update", "day_close", "report_journal",
                              "report_history", "report_ai", "report_page"}, set(build["SUITES"]))

    def test_only_the_named_unix_fixture_can_be_skipped(self):
        count = build["test_count"]
        totals = "Totals: 52 passed, 0 failed, 1 skipped, 0 blacklisted, 1204ms\n"
        expected = ("SKIP   : ReportJournalTest::largeJournalsNeedOnlyTheirKeyInLockedMemory() "
                    "RLIMIT_MEMLOCK is Unix-specific.\n")
        self.assertEqual(count("report_journal", expected + totals, 0), 52)
        self.assertEqual(count("report_page", totals.replace("1 skipped", "0 skipped"), 0), 52)
        self.assertIsNone(count("report_page", expected + totals, 0))
        self.assertIsNone(count("report_journal", expected + totals, 1))
        for log in (totals, expected.replace("Unix-specific", "unavailable") + totals,
                    expected + totals.replace("1 skipped", "2 skipped"), expected + totals * 2,
                    expected + totals.replace("0 failed", "1 failed"),
                    expected + totals.replace("0 blacklisted", "1 blacklisted")):
            with self.subTest(log=log):
                self.assertIsNone(count("report_journal", log, 0))
