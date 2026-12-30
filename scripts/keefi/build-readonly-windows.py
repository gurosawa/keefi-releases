"""Build, test and stage a portable x64 Windows KEEFI release with the Qt MinGW kit."""

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SUITES = ("kiwoom", "kiwoom_trading", "retired_connections", "connection_form", "local_window",
          "profile_upgrade", "release_update", "auto_chart_geometry", "chart_timeframe_pins",
          "chart_side_panel", "market_candles_view", "chart_market_context",
          "day_close", "report_journal", "report_history", "report_page", "report_ai")
FORM_CASES = ("kiwoomFilePairIsValidatedBeforeUpdatingEitherField",
              "suspendedBrokersRejectNewAndExistingCredentials", "stockChartChooserUsesLiveBrokersAndReturnsToChart")
WINDOW_CASES = ("brokerConnectionReturnsToOrigin", "suspendedBrokersKeepOnlyRemovalAction",
                "injectedTrayKeepsCloseRunningAndPreferenceOffQuits")


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def file_version(path):
    """Read VS_FIXEDFILEINFO, independent of the Windows UI language."""
    api = ctypes.windll.version
    path_string = ctypes.c_wchar_p(str(path))
    size = api.GetFileVersionInfoSizeW(path_string, None)
    require(size > 0, "KEEFI.exe is missing its Windows version resource")
    buffer = ctypes.create_string_buffer(size)
    require(api.GetFileVersionInfoW(path_string, 0, size, buffer), "Invalid Windows version resource")
    value = ctypes.c_void_p()
    length = ctypes.c_uint()
    require(api.VerQueryValueW(buffer, ctypes.c_wchar_p("\\"), ctypes.byref(value), ctypes.byref(length)),
            "Missing VS_FIXEDFILEINFO")
    require(length.value >= 24, "Truncated Windows version resource")
    signature, _, major_minor, patch_build, product_ms, product_ls = struct.unpack(
        "<6I", ctypes.string_at(value, 24))
    require(signature == 0xFEEF04BD and (major_minor, patch_build) == (product_ms, product_ls),
            "Windows file and product versions differ")
    return (f"{major_minor >> 16}.{major_minor & 0xffff}.{patch_build >> 16}", patch_build & 0xffff)


def deploy_dependencies(app, objdump, sdk_bins, env):
    """windeployqt handles Qt plugins. Resolve non-Qt imports such as zlib from the same SDKs."""
    system = Path(os.environ["SystemRoot"]) / "System32"
    root_dlls = {p.name.lower() for p in app.glob("*.dll")}
    binaries = [app / "KEEFI.exe", app / "KEEFIUpdate.exe", *app.rglob("*.dll")]
    while binaries:
        binary = binaries.pop()
        info = subprocess.check_output([objdump, "-p", binary], env=env).decode("utf-8", "replace")
        require("file format pei-x86-64" in info, f"Expected a Windows x64 binary: {binary.name}")
        for imported in re.findall(r"^\s*DLL Name:\s*(\S+)\s*$", info, flags=re.MULTILINE):
            dll = imported.lower()
            require(Path(dll).name == dll and "sodium" not in dll,
                    f"Unexpected dependency of {binary.name}: {imported} (libsodium must be static)")
            if dll in root_dlls or dll.startswith(("api-ms-win-", "ext-ms-win-")):
                continue
            # The MinGW runtimes must travel with the app even if the build host has an extra system copy.
            if not dll.startswith(("libgcc_", "libstdc++", "libwinpthread", "qt6", "zlib")) and (system / dll).is_file():
                continue
            source = next((d / imported for d in sdk_bins if (d / imported).is_file()), None)
            require(source is not None, f"Cannot deploy {imported} imported by {binary.name}")
            dest = app / imported
            shutil.copy2(source, dest)
            root_dlls.add(dll)
            binaries.append(dest)


def test_count(suite, output, code):
    totals = re.findall(r"Totals:\s*(\d+) passed,\s*(\d+) failed,\s*(\d+) skipped,\s*(\d+) blacklisted", output)
    if code != 0 or len(totals) != 1:
        return None
    passed, failed, skipped, blacklisted = map(int, totals[0])
    if passed <= 2 or failed or blacklisted:
        return None
    if skipped:
        # Qt reports the Unix-only memory-lock fixture as skipped on Windows.
        # Reject any other skip, including a different test in the same suite.
        if suite != "report_journal" or skipped != 1 or not re.search(
            r"^SKIP\s*:\s*ReportJournalTest::largeJournalsNeedOnlyTheirKeyInLockedMemory\(\)\s+"
            r"RLIMIT_MEMLOCK is Unix-specific\.\s*$", output, re.MULTILINE
        ):
            return None
    return passed


def run_tests(build, env):
    # The remaining market-view/context cases include opt-in live network probes. Gate the
    # packaged chart on offline, real-widget cases for the controls delivered in this build.
    selected = {"connection_form": FORM_CASES, "local_window": WINDOW_CASES,
                "chart_market_context": ("chartHeaderShowsContextOnlyForItsChart",
                                         "populatedEtherHeaderFitsTheSingleRowAt1440"),
                "market_candles_view": (
                    "autoDrawingButtonRequiresContextClosedUnlockedVisibleAndVerifiedStock",
                    "autoDrawingButtonStartsPreviewWithoutChangingPublicState",
                    "escapeDuringAutoPreviewFinishesAtOneThenCancelsOnSecondEscape",
                    "autoPreviewApplyBatchesSingleUndoReplacesAndRespectsCheckboxes",
                    "timeframeSwitchClearsAutoPreviewAndPreviewRowsImmediately",
                    "closedCandleCorrectionClearsAutoPreviewWithoutNewBar",
                    "objectsPanelEyeLockDeleteInPlaceUpdateAndFocusPreservation",
                    "fibLabelsRespect18PxMinimumSpacingAndOffscreenAxisTags",
                    "fibLabelsUsePriceAxisAndKeepPriceGrid",
                    "appliedDrawingsDoNotAlterAutoPriceScaleBounds",
                    "lockedShapeHoverShowsArrowCursorInsteadOfOpenHand",
                    "autoDrawingFailureShowsVisibleTransientFeedbackAndClearsOnSwitch",
                    "lowTrendlineSweepMarkerDrawsBelowLowEvenWithLongerUpperWick",
                    "gappedAutoTrendUsesTheSameObservedPathForPreviewApplyAndHit",
                    "similarityComparisonTablePaintsDirectlyHighlightsNavigatesAndCollapses",
                    "controlModifierStrongMagnetSnapsWithin24PxWithoutFocusSteal",
                    "strongMagnetUsesCurrentFrameAndCircularPixelRadius"),
                "profile_upgrade": ("emptyStateCreatesOnlyTheNewIdentity",)}
    results = {}
    failures = []
    # The hosted Hyper-V desktop caps top-level HWNDs at about 1028x749. Keep
    # the 1440px assertions on a full-size Qt test screen, plus real HWND
    # interactions that fit the runner. The packaged executable and updater
    # smoke tests always run with the Windows platform plugin.
    # The report UI tests must not touch the desktop user's clipboard.
    wide_suites = {"chart_side_panel", "market_candles_view", "chart_market_context",
                   "report_ai", "report_page", "day_close"}
    screen = build / "packaging-qt-screen.json"
    screen.write_text(json.dumps({"screens": [{"name": "Release QA", "x": 0, "y": 0,
                                               "width": 1920, "height": 1080, "logicalDpi": 96,
                                               "dpr": 1.0}]}), encoding="utf-8")
    offscreen = "offscreen:configfile=" + screen.name
    runs = [(suite, selected.get(suite, ()), offscreen if suite in wide_suites else "windows")
            for suite in SUITES]
    runs.extend([
        ("chart_side_panel", ("panelKeepsBothFloorsAtCommonWidths:960",), "windows"),
        ("market_candles_view", ("gappedAutoTrendUsesTheSameObservedPathForPreviewApplyAndHit",
                                 "controlModifierStrongMagnetSnapsWithin24PxWithoutFocusSteal",
                                 "autoPreviewApplyBatchesSingleUndoReplacesAndRespectsCheckboxes",
                                 "objectsPanelEyeLockDeleteInPlaceUpdateAndFocusPreservation"), "windows"),
    ])
    for suite, cases, platform in runs:
        label = f"{suite}_{platform.split(':')[0]}" if suite in wide_suites else suite
        exe = build / "tests" / "keefi" / f"tst_keefi_{suite}.exe"
        log = build / f"packaging-{label}.txt"
        log.unlink(missing_ok=True)
        try:
            # A relative configfile avoids interpreting the colon in a Windows drive letter as a QPA option.
            test_env = {**env, "QT_QPA_PLATFORM": platform}
            if label == "market_candles_view_offscreen":
                test_env["KEEFI_FIB_AXIS_CAPTURE_DIR"] = str(build / "packaging-fib-captures")
            code = subprocess.run([exe, *cases, "-o", f"{log},txt"], cwd=build,
                                  env=test_env, timeout=480).returncode
        except (OSError, subprocess.TimeoutExpired) as error:
            code = None
            print(f"{label}: {error}", flush=True)
        output = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
        passed = test_count(suite, output, code)
        if passed is None:
            for line in output.splitlines():
                if line.lstrip().startswith(("FAIL!", "QFATAL", "SKIP", "XPASS", "Loc:", "Totals:")):
                    print(line, flush=True)
            failures.append(label)
            print(f"Windows {label} tests failed (exit {code}); see {log}", flush=True)
            continue
        print(f"{label}: {next(line for line in output.splitlines() if 'Totals:' in line)}", flush=True)
        results[label] = passed
    return results, failures


def isolated_tests(build, env, plugins):
    # The vault checks file ACLs. Give synthetic QTemporaryDir children a real
    # private owner-only directory without changing the tester's profile or TEMP.
    sid_output = subprocess.check_output(["whoami.exe", "/user", "/fo", "csv", "/nh"])
    sid = re.search(rb"\bS-1-\d+(?:-\d+)+\b", sid_output)
    require(sid, "Cannot identify the current Windows user for test directory permissions")
    with tempfile.TemporaryDirectory(prefix="keefi-test-") as temp:
        subprocess.run(["icacls.exe", temp, "/grant:r", f"*{sid[0].decode('ascii')}:(OI)(CI)F",
                        "/inheritance:r"], check=True)
        return run_tests(build, {**env, "QT_QPA_PLATFORM": "windows", "QT_PLUGIN_PATH": str(plugins),
                                 "TEMP": temp, "TMP": temp})


def bundle_notices(app, qt, compiler_bin, zlib):
    for name in ("LICENSE", "NOTICE"):
        shutil.copy2(ROOT / name, app)
    notices = app / "licenses"
    shutil.copytree(ROOT / "docs/keefi/licenses", notices)
    shutil.copy2(ROOT / "docs/keefi/THIRD-PARTY-NOTICES.md", app)
    # These notices come from the same Windows kits as the deployed runtime.
    for component in ("gcc", "mingw-w64", "winpthreads"):
        shutil.copytree(compiler_bin.parent / "licenses" / component, notices / component)
    for module in ("qtbase", "qtwebsockets"):
        for suffix in (".spdx", ".source.spdx"):
            shutil.copy2(qt / "sbom" / (module + "-6.8.3" + suffix), notices)
    shutil.copy2(zlib / "include/zlib.h", notices / "zlib.h")


def smoke_extracted(app, work, version):
    # Keep the desktop user's environment and profiles untouched. SDK paths must not rescue missing DLLs.
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith(("QT_", "QML", "KEEFI_", "FINIX_"))}
    system = Path(os.environ["SystemRoot"])
    env.update(PATH=os.pathsep.join(map(str, (system / "System32", system))), QT_QPA_PLATFORM="windows")
    reports = []
    failures = []
    for attempt in ("first", "reopen"):
        report = work / f"{attempt}.json"
        try:
            code = subprocess.run([app / "KEEFI.exe", "--profile-dir", work / "profile", "--smoke-report", report],
                                  cwd=app, env=env, timeout=90).returncode
        except (OSError, subprocess.TimeoutExpired) as error:
            code = None
            print(f"Packaged {attempt} startup: {error}", flush=True)
        data = json.loads(report.read_text(encoding="utf-8")) if report.is_file() else {}
        expected = {"application": "KEEFI", "application_version": version, "build_channel": "production",
                    "read_only_build": True, "process_hardened": True, "security_ready": True, "visible": True, "startup_vault_gate_visible": True,
                    "vault_unlocked": False, "vault_exists": False, "account_count": 0, "windows_schannel_ready": True}
        fields = ("startup_phase", "security_status", "process_hardened", "security_ready", "windows_schannel_ready")
        summary = {k: data[k] for k in fields if k in data}
        print(f"Packaged {attempt} startup (exit {code}): {json.dumps(summary)}", flush=True)
        if code == 0 and all(data.get(k) == v for k, v in expected.items()):
            reports.append(data)
        else:
            failures.append(f"packaged {attempt} startup")
    return reports, failures


def build_package(args):
    require(os.name == "nt", "Run on x64 Windows with the Qt 6.8.3 MinGW kit")
    build, output = args.build_dir.resolve(), args.output_dir.resolve()
    qt = args.qt_prefix.resolve()
    compiler = args.compiler_bin.resolve()
    bins = [qt / "bin", compiler, args.zlib_root.resolve() / "bin"]
    env = os.environ.copy()
    env["PATH"] = os.pathsep.join([*map(str, bins), env["PATH"]])
    for name in ("g++.exe", "gcc.exe", "objdump.exe"):
        require((compiler / name).is_file(), f"Missing MinGW tool {compiler / name}")
    env.update(CC=str(compiler / "gcc.exe"), CXX=str(compiler / "g++.exe"))
    cmake = shutil.which(args.cmake, path=env["PATH"])
    ninja = shutil.which(args.ninja, path=env["PATH"])
    require(cmake and ninja, "CMake 3.27+ and Ninja must be available")
    config = [cmake, "-S", ROOT / "fincept-qt", "-B", build, "-G", "Ninja",
              "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DPython3_EXECUTABLE={sys.executable}",
              f"-DCMAKE_PREFIX_PATH={qt}", f"-DKEEFI_SODIUM_ROOT={args.sodium_root.resolve()}",
              f"-DZLIB_ROOT={args.zlib_root.resolve()}", "-DZLIB_USE_STATIC_LIBS=ON",
              "-DKEEFI_G1_MODE=ON", "-DKEEFI_BUILD_TESTS=ON", "-DKEEFI_READ_ONLY_BETA=ON"]
    if args.sodium_library:
        config.append(f"-DKEEFI_SODIUM_LIBRARY={args.sodium_library.resolve(strict=True)}")
    if args.zlib_library:
        config.append(f"-DZLIB_LIBRARY_RELEASE={args.zlib_library.resolve(strict=True)}")
    subprocess.run(config, env=env, check=True)
    targets = ["KEEFI", "KEEFIUpdate"]
    if not args.stage_only:
        targets.extend(f"tst_keefi_{suite}" for suite in SUITES)
        targets.extend(("keefi_update_profile_probe", "keefi_update_probe", "keefi_update_handoff_probe"))
    subprocess.run([cmake, "--build", build, "--parallel", str(args.jobs), "--target", *targets], env=env, check=True)
    tests, failures = ({}, []) if args.stage_only else isolated_tests(build, env, qt / "plugins")
    binary = build / "KEEFI.exe"
    version, revision = file_version(binary)
    stem = f"KEEFI-{version}-{revision}-windows-x64"
    if args.stage_only:
        stem += "-unverified"
        output /= "unverified"
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="keefi-package-", dir=output) as tmp:
        work = Path(tmp)
        app = work / "KEEFI"
        app.mkdir()
        shutil.copy2(binary, app)
        shutil.copy2(build / "KEEFIUpdate.exe", app)
        # The QWidget chart uses the raster paint engine. Optional shader compiler
        # and software OpenGL packages are unrelated to this build's runtime.
        subprocess.run([qt / "bin/windeployqt.exe", "--release", "--no-translations", "--compiler-runtime",
                        "--no-system-d3d-compiler", "--no-system-dxc-compiler", "--no-opengl-sw",
                        app / binary.name], env=env, check=True)
        # Keep all plugins beside the portable binary, including the built-in Windows TLS backend.
        (app / "qt.conf").write_text("[Paths]\nPrefix=.\nPlugins=.\n", encoding="ascii")
        required = ("platforms/qwindows.dll", "tls/qschannelbackend.dll", "imageformats/qjpeg.dll", "Qt6Network.dll",
                    "Qt6WebSockets.dll", "Qt6Core.dll", "Qt6Widgets.dll", "Qt6Gui.dll")
        for relative in required:
            require((app / relative).is_file(), f"Missing deployed runtime {relative}")
        deploy_dependencies(app, compiler / "objdump.exe", bins, env)
        bundle_notices(app, qt, compiler, args.zlib_root)
        inventory = app / "keefi-package-files.txt"
        owned = sorted([path.relative_to(app).as_posix() for path in app.rglob("*") if path.is_file()] + [inventory.name])
        inventory.write_text("\n".join(owned) + "\n", encoding="ascii")
        archive = work / f"{stem}.zip"
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as z:
            for path in sorted(app.rglob("*")):
                if path.is_file():
                    z.write(path, path.relative_to(work))
        reports = []
        if not args.stage_only:
            with zipfile.ZipFile(archive) as z:
                z.extractall(work / "unpacked")
            reports, smoke_failures = smoke_extracted(work / "unpacked/KEEFI", work, version)
            failures.extend(smoke_failures)
            if failures and os.environ.get("GITHUB_ACTIONS") == "true" and os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted":
                # Preserve this exact package only inside the disposable runner so independent
                # update/rollback checks can still report alongside a chart assertion failure.
                diagnostic = output / "unverified"
                diagnostic.mkdir(exist_ok=True)
                scratch = diagnostic / f"{stem}-unverified.zip"
                os.replace(archive, scratch)
                (diagnostic / "candidate.json").write_text(json.dumps({
                    "verified": False, "archive": scratch.name, "version": version, "build": revision,
                    "sha256": hashlib.sha256(scratch.read_bytes()).hexdigest(),
                }), encoding="utf-8")
            require(not failures, f"Windows candidate verification failed: {', '.join(failures)}")
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        checksum = work / (archive.name + ".sha256")
        checksum.write_text(f"{digest}  {archive.name}\n", encoding="ascii")
        receipt = work / f"{stem}-verification.json"
        receipt.write_text(json.dumps({"verified": not args.stage_only, "version": version,
                                       "build": revision, "architecture": "x64",
                                       "archive": archive.name, "sha256": digest, "synthetic_tests": tests,
                                       "packaged_startups": reports}, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        for deliverable in (archive, checksum, receipt):
            os.replace(deliverable, output / deliverable.name)
    print(output / archive.name)
    print(f"SHA-256 {digest}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("qt-prefix", "compiler-bin", "sodium-root", "zlib-root", "build-dir", "output-dir"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--sodium-library", type=Path, help="Explicit static libsodium archive")
    parser.add_argument("--zlib-library", type=Path, help="Explicit zlib release archive")
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--ninja", default="ninja")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--stage-only", action="store_true",
                        help="Create an explicitly unverified diagnostic archive without running tests or the app")
    build_package(parser.parse_args())
