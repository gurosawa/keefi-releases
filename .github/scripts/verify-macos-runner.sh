#!/usr/bin/env bash
# Candidate verification on a disposable GitHub-hosted Intel Mac.
# This job has no release signing key and never writes to /Applications.
set -euo pipefail
test "${GITHUB_ACTIONS:-}" = true && test "${RUNNER_ENVIRONMENT:-}" = github-hosted || exit 2
test "$(uname -s)" = Darwin && test "$(uname -m)" = x86_64 || exit 2
root="$PWD"
work="$RUNNER_TEMP/keefi"
mkdir "$work"
mkdir "$work/downloads" "$work/dist" "$work/previous" "$work/patched"
python3 -m venv "$work/venv"
export PATH="$work/venv/bin:$PATH"
python -m pip install --disable-pip-version-check aqtinstall==3.3.0 cmake==3.31.6 ninja==1.11.1.4
python -m aqt install-qt mac desktop 6.8.3 clang_64 --archives qtbase qttools --modules qtwebsockets \
    --outputdir "$work/qt" --keep --archive-dest "$work/downloads"
fetch() {
    curl --fail --silent --show-error --retry 3 --location --proto '=https' --proto-redir '=https' -o "$1" "$2"
}
fetch "$work/downloads/libsodium-1.0.22.tar.gz" \
    https://github.com/jedisct1/libsodium/releases/download/1.0.22-RELEASE/libsodium-1.0.22.tar.gz
(cd "$work/downloads" && shasum -a 256 -c "$root/scripts/keefi/sdk-archives.sha256")
tar -xzf "$work/downloads/libsodium-1.0.22.tar.gz" -C "$work"
(
    cd "$work/libsodium-1.0.22"
    ./configure --prefix="$work/sodium" --disable-shared --enable-static
    make -j 4
    make check
    make install
)

# Reuse only the two patched Qt 6.8.3 runtime components from the previous
# release. Its fixed digest comes from the verified 112 update manifest.
fetch "$work/previous.zip" \
    https://github.com/gurosawa/keefi-releases/releases/download/v0.18.1-rc.112/KEEFI-0.18.1-112-macos-x86_64.zip
(cd "$work" && echo 'f883366f7bc47495a5e91111ad87de842eee52497de44cdafb9ba117d7cbc0a8  previous.zip' | shasum -a 256 -c -)
ditto -x -k "$work/previous.zip" "$work/previous"
old="$work/previous/KEEFI.app"
codesign --verify --deep --strict "$old"
cmp docs/keefi/patches/qtbase-6.8.3-macos-accessibility.patch "$old/Contents/Resources/qtbase-6.8.3-macos-accessibility.patch"
ln -s "$old/Contents/Frameworks" "$work/patched/lib"
ln -s "$old/Contents/PlugIns" "$work/patched/plugins"

qt="$work/qt/6.8.3/macos"
build="$work/build"
export SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)"
export QT_RCC_SOURCE_DATE_OVERRIDE="$SOURCE_DATE_EPOCH"
cmake -S fincept-qt -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$qt" -DKEEFI_SODIUM_ROOT="$work/sodium" \
    -DKEEFI_READ_ONLY_BETA=ON -DKEEFI_BUILD_TESTS=ON -DKEEFI_G1_MODE=ON
suites=(read_only release_update connection_form account_result_layout info_button d5_dialogs \
    theme integration day_close report_journal report_page report_history report_ai)
targets=(KEEFI keefi_update_profile_probe)
for suite in "${suites[@]}"; do targets+=("tst_keefi_$suite"); done
cmake --build "$build" --parallel 3 --target "${targets[@]}"
python fincept-qt/tests/keefi/verify_read_only_binary.py "$build/.app-staging.noindex/KEEFI.app/Contents/MacOS/KEEFI"
filter=$(IFS='|'; echo "${suites[*]}")
ctest --test-dir "$build" -N -R "^keefi_($filter)$"
QT_QPA_PLATFORM=offscreen ctest --test-dir "$build" --no-tests=error --output-on-failure -R "^keefi_($filter)$"
python scripts/keefi/package-readonly-macos.py --raw-bundle "$build/.app-staging.noindex/KEEFI.app" \
    --qt-prefix "$qt" --patched-qt-build "$work/patched" --output-dir "$work/dist"
archives=("$work"/dist/KEEFI-*-macos-x86_64.zip)
test "${#archives[@]}" = 1 && test -f "${archives[0]}" || exit 1
python scripts/keefi/verify-macos-update.py --old-bundle "$old" --zip "${archives[0]}" \
    --profile-probe "$build/tests/keefi/keefi_update_profile_probe" >"${archives[0]%.zip}-verification.json"
cat "${archives[0]%.zip}-verification.json"
