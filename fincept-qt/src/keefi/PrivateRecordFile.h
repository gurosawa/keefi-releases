#pragma once
#include <QByteArray>
#include <QString>

#include <functional>

namespace keefi::storage_detail {
// Share the record transfer store's owner-only checks, no-follow reads,
// atomic publication and post-write verification. Ciphertext only.
bool readPrivateRecord(const QString& path, QByteArray* bytes, QString* error);
bool writePrivateRecord(const QString& path, const QByteArray& bytes, const QByteArray& previousDigest,
                        const std::function<bool()>& stillOpen, QString* error);
} // namespace keefi::storage_detail
