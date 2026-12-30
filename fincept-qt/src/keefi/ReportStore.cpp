#include "keefi/ReportStore.h"

#include "keefi/LegacyStorageCodecPrivate.h"
#include "keefi/PrivateRecordFile.h"
#include "keefi/ReportProjection.h"
#include "keefi/Vault.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QScopeGuard>
#include <QThread>

#include <sodium.h>

namespace keefi::report {
namespace {
using storage_detail::Kind;
bool fail(QString* error, const QString& text) {
    if (error)
        *error = text;
    return false;
}
QByteArray digest(const QByteArray& bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}
// Borrow the vault only to copy its 32-byte key. Whatever fails later with a
// journal of many megabytes concerns this file and must not lock the vault.
bool copyRoot(Vault& vault, bool create, SecureBuffer* root, QString* error) {
    return vault.withAssetsLedgerKey(
        create, [root](const SecureBuffer& key) { *root = SecureBuffer(key.data(), key.size()); }, error);
}
void wipe(QByteArray& bytes) {
    if (!bytes.isEmpty())
        sodium_memzero(bytes.data(), std::size_t(bytes.size()));
}
} // namespace

Store::Store(Vault& vault, QObject* parent) : QObject(parent), vault_(vault) {
    connect(&vault_, &Vault::aboutToLock, this, &Store::clear);
}
QString Store::path() const {
    return QFileInfo(vault_.filePath()).dir().filePath(storage_detail::currentFileName(Kind::Report));
}
bool Store::isOpen() const {
    return loaded_ && vault_.isUnlocked() && thread() == QThread::currentThread();
}
const QList<Trade>& Store::projectedTrades() const {
    static const QList<Trade> empty;
    if (!isOpen())
        return empty;
    if (!projected_)
        projected_ = projectTrades(journal_);
    return *projected_;
}
void Store::clear() {
    loaded_ = stale_ = false;
    ++generation_;
    projected_.reset();
    journal_ = {};
    digest_.clear();
    emit cleared();
}
bool Store::load(QString* error) {
    if (error)
        error->clear();
    if (isOpen() && !stale_)
        return true;
    if (!vault_.isUnlocked() || thread() != QThread::currentThread())
        return fail(error, tr("금고를 열면 리포트를 읽을 수 있어요."));
    const bool reopening = isOpen();
    Journal next;
    QByteArray revision;
    if (!read(&next, &revision, error)) {
        if (reopening)
            clear();
        return false;
    }
    projected_.reset();
    journal_ = std::move(next);
    digest_ = revision;
    loaded_ = true;
    stale_ = false;
    ++generation_;
    if (reopening)
        emit changed();
    return true;
}
bool Store::read(Journal* journal, QByteArray* revision, QString* error) {
    const auto file = path();
    const QFileInfo info(file);
    if (!storage_detail::privateStoragePath(info.absolutePath(), true, error) || info.isSymLink())
        return fail(error, tr("리포트 경로와 폴더 접근 권한을 확인해 주세요."));
    if (!info.exists())
        return true;
    QByteArray cipher, plain;
    const auto cleanup = qScopeGuard([&] { wipe(plain); });
    if (!storage_detail::readPrivateRecord(file, &cipher, error))
        return false;
    SecureBuffer root;
    if (!copyRoot(vault_, false, &root, error))
        return false;
    try {
        if (!storage_detail::decodeStore(cipher, Kind::Report, root, &plain, error))
            return false;
    } catch (const std::exception&) {
        return fail(error, tr("리포트를 열 보호 메모리가 부족해요. 다른 앱을 닫고 다시 시도해 주세요."));
    }
    if (!decodeJournal(QJsonDocument::fromJson(plain).object(), journal, error))
        return false;
    if (!vault_.isUnlocked())
        return fail(error, tr("금고가 잠겨 리포트 읽기를 중단했어요."));
    *revision = digest(cipher);
    return true;
}

bool Store::commit(Journal next, quint64 expected, QString* error) {
    if (error)
        error->clear();
    const auto ready = [this, expected] { return isOpen() && generation_ == expected; };
    if (!ready())
        return fail(error, tr("금고가 잠겼거나 새 기록이 들어왔어요. 현재 내용을 다시 확인해 주세요."));
    if (next == journal_)
        return true;
    const auto file = path();
    const QString writer = file + ".lock";
    if (!storage_detail::privateStoragePath(QFileInfo(file).absolutePath(), true, error) ||
        QFileInfo(file).isSymLink() || QFileInfo(writer).isSymLink())
        return fail(error, tr("리포트 파일의 경로와 접근 권한을 확인해 주세요."));
    QLockFile lock(writer);
    lock.setStaleLockTime(0);
    if (!lock.tryLock(0))
        return fail(error, tr("다른 작업이 리포트를 저장하고 있어요. 잠시 후 다시 시도해 주세요."));

    const auto doc = encodeJournal(next);
    Journal verified;
    if (!decodeJournal(doc, &verified, error) || verified != next)
        return fail(error, tr("기록 크기·시각·입력 형식을 확인해 주세요. 기존 기록은 유지됩니다."));
    auto raw = QJsonDocument(doc).toJson(QJsonDocument::Compact);
    const auto cleanup = qScopeGuard([&] { wipe(raw); });
    if (raw.size() > 64 * 1024 * 1024 - 56)
        return fail(error, tr("리포트 저장 한도 64MB를 넘었어요. 사진 크기나 가져올 행 수를 줄여 주세요."));
    QByteArray cipher;
    SecureBuffer root;
    if (!copyRoot(vault_, digest_.isEmpty(), &root, error))
        return false;
    try {
        cipher = storage_detail::encodeStore(raw, Kind::Report, root, error);
    } catch (const std::exception&) {
        return fail(error, tr("리포트를 저장할 보호 메모리가 부족해요. 기존 기록은 유지됩니다."));
    }
    if (cipher.isEmpty())
        return false;
    if (!ready())
        return fail(error, tr("금고가 잠겨 저장을 중단했어요. 기존 기록은 유지됩니다."));
    if (!storage_detail::writePrivateRecord(file, cipher, digest_, ready, error)) {
        if (!ready())
            return fail(error, tr("금고가 잠겨 저장을 중단했어요. 기존 기록은 유지됩니다."));
        // Find out which revision the disk holds. A flush can fail after the
        // file was replaced, and another program may have written it meanwhile.
        QByteArray kept;
        const bool present = QFileInfo::exists(file);
        const bool known = !present || storage_detail::readPrivateRecord(file, &kept, nullptr);
        if (known && (present ? digest(kept) : QByteArray{}) == digest_)
            return fail(error, tr("리포트를 저장하지 못했어요. 저장 공간과 폴더 권한을 확인해 주세요. "
                                  "기존 기록은 유지됩니다."));
        if (!known || kept != cipher) {
            stale_ = true;
            return fail(error, tr("리포트 파일이 다른 곳에서 바뀌었거나 저장 결과를 확인하지 못했어요. 작성한 내용을 "
                                  "복사한 뒤 리포트를 다시 열어 주세요."));
        }
    }
    digest_ = digest(cipher);
    bool recalculate = next.trades != journal_.trades || next.events != journal_.events;
    if (projected_ && !recalculate && next.sync != journal_.sync) {
        // Advancing a polling cursor or changing an alias cannot change a
        // trade. A missing or restored source row can, even if its old
        // evidence is intentionally preserved on disk.
        for (const auto& scope : next.sync.keys() + journal_.sync.keys()) {
            if (next.sync.value(scope).toObject().value("missingSourceRows") !=
                journal_.sync.value(scope).toObject().value("missingSourceRows")) {
                recalculate = true;
                break;
            }
        }
    }
    if (recalculate)
        projected_.reset();
    journal_ = std::move(next);
    ++generation_;
    lock.unlock();
    emit changed();
    return true;
}
} // namespace keefi::report
