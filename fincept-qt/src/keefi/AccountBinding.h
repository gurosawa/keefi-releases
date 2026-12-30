#pragma once
#include "keefi/AccountModel.h"
#include "keefi/IdentityCompatibility.h"
#include "keefi/SecureBuffer.h"

#include <QCryptographicHash>

namespace keefi {
// The same binding used by current asset snapshots. Only compare inside the
// synchronous credential visitor. Never display or export this value.
inline QString assetsCredentialBinding(const AccountRecord& account, const CredentialSet& credentials) {
    QCryptographicHash digest(QCryptographicHash::Sha256);
    digest.addData(identityDomain(IdentityDomain::CurrentAssetsCredentialBinding));
    for (const auto& part : {account.provider, account.environment, account.market, account.region}) {
        const auto value = part.toUtf8();
        digest.addData(QByteArray::number(value.size()));
        digest.addData(":");
        digest.addData(value);
    }
    for (const auto& [name, value] : credentials) {
        digest.addData(name.toUtf8());
        digest.addData(":");
        digest.addData(QByteArray::number(value.size()));
        digest.addData(":");
        digest.addData(QByteArrayView(reinterpret_cast<const char*>(value.data()), qsizetype(value.size())));
    }
    return QString::fromLatin1(digest.result().toHex());
}
} // namespace keefi
