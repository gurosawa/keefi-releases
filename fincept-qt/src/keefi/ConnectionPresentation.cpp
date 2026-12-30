#include "keefi/PlainToolTip.h"
#include "keefi/ConnectionPresentation.h"
#include "keefi/KeefiTheme.h"
#include "keefi/KeefiFonts.h"
#include "keefi/KeefiVisuals.h"
#include <QAbstractItemView>
#include <QDateTime>
#include <QPainter>

namespace keefi {

QString connectionMarketName(const QString& market) {
    if (market == "spot") return QObject::tr("현물");
    if (market == "usdm_futures") return QObject::tr("USDⓈ-M 선물");
    if (market == "okx_unified") return QObject::tr("OKX 통합계정");
    if (market == "okx_futures") return QObject::tr("선물 · SWAP/FUTURES");
    if (market == "hyperliquid_perps") return QObject::tr("무기한 선물(Hyperliquid)");
    if (market == "domestic_equity") return QObject::tr("국내주식");
    if (market == "solana") return QStringLiteral("Solana");
    return market;
}

QString connectionEnvironmentName(const QString& environment) {
    if (environment == "live") return QObject::tr("실전");
    if (environment == "demo" || environment == "paper") return QObject::tr("모의");
    if (environment == "testnet") return QObject::tr("테스트넷");
    if (environment == "mainnet") return QObject::tr("메인넷");
    return environment;
}

bool connectionNeedsAttention(const PortfolioConnection& c) {
    return c.state == "failed" || c.state == "stopped" ||
           c.state == "authentication_required" || c.state == "account_required";
}

QString connectionStateName(const PortfolioConnection& c) {
    if (AccountModel::isProviderSuspended(c.account.provider)) return QObject::tr("연결 비활성");
    if (c.state == "complete") return QObject::tr("조회 완료");
    if (c.state == "authentication_required") return QObject::tr("재인증 필요");
    if (c.state == "account_required") return QObject::tr("계좌 확인 필요");
    if (c.state == "failed") return QObject::tr("조회 실패");
    if (c.state == "stopped") return QObject::tr("조회 중단");
    if (c.state == "unsupported") return QObject::tr("조회 미지원");
    if (c.receivedAtMs > 0) return QObject::tr("조회 완료");
    if (c.active) return QObject::tr("첫 조회 중");
    if (c.state == "manual") return QObject::tr("조회 사용 중");
    return QObject::tr("조회 대기");
}

std::optional<WalletReadResult> phantomWalletReadResult(const PortfolioConnection& c, const PortfolioController& portfolio) {
    if (c.account.provider != "phantom" ||
        (c.account.market != "solana" && c.account.market != "hyperliquid_perps")) return {};
    const auto network = c.account.market == "solana" ? QStringLiteral("Solana") : QStringLiteral("Hyperliquid");
    if (c.active) return WalletReadResult{QObject::tr("%1 조회 중").arg(network), c.stage};
    if (c.state != "complete") {
        QString reason = c.stage;
        const auto prefix = QObject::tr("조회 실패 · ");
        if (reason.startsWith(prefix)) reason.remove(0, prefix.size());
        const auto status = connectionNeedsAttention(c) || c.state == "unsupported" ? connectionStateName(c)
            : c.state == "manual" ? QObject::tr("조회 사용 중") : QObject::tr("조회 대기");
        return WalletReadResult{QObject::tr("%1 %2").arg(network, status), reason};
    }
    const auto summary = portfolio.completedWalletRead(c.account.id);
    const auto partial = QObject::tr("%1 부분 조회").arg(network);
    if (!summary) return WalletReadResult{partial, QObject::tr("이 연결의 최신 잔고를 확인하지 못했어요.")};
    const auto complete = QObject::tr("%1 조회 완료").arg(network);
    if (c.account.market == "solana") {
        const auto held = summary->heldAssets;
        if (!summary->quantitiesConfirmed || !summary->balanceComplete)
            return WalletReadResult{partial, QObject::tr("보유 수량을 모두 확인하지 못했어요."), held > 0};
        const auto detail = held ? QObject::tr("보유 자산 %1종").arg(held)
                                 : QObject::tr("조회 범위에 보유 자산 없음");
        return WalletReadResult{complete, detail + QObject::tr("\n조회 범위 · SOL, SPL, Token-2022"), held > 0};
    }
    const auto& balance = summary->usdcBalance;
    const auto positions = summary->openPositions;
    if (!summary->quantitiesConfirmed)
        return WalletReadResult{partial, QObject::tr("USDC 잔고와 열린 포지션을 모두 확인하지 못했어요."), positions > 0};
    const bool hasBalance = decimal::positive(balance.startsWith('-') ? balance.mid(1) : balance);
    const auto positionCount = QObject::tr("열린 포지션 %1개").arg(positions);
    if (!summary->balanceComplete)
        return WalletReadResult{partial, QObject::tr("공유 잔고 %1 USDC · %2\n통합 계좌의 전체 순자산은 미확정이에요.").arg(balance, positionCount),
                               hasBalance || positions > 0};
    if (!hasBalance && !positions)
        return WalletReadResult{complete, QObject::tr("기본 USDC 선물 계좌에 잔고와 열린 포지션 없음")};
    return WalletReadResult{complete, QObject::tr("기본 선물 계좌가치 %1 USDC · %2").arg(balance, positionCount), true};
}

QString connectionLastSuccess(qint64 receivedAtMs) {
    if (receivedAtMs <= 0) return QObject::tr("아직 조회 내역 없음");
    const auto time = QDateTime::fromMSecsSinceEpoch(receivedAtMs);
    return QObject::tr("최근 성공 %1").arg(time.toString(
        time.date() == QDate::currentDate() ? "HH:mm:ss" : "MM-dd HH:mm"));
}

int ConnectionListModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : groups_.size();
}

ConnectionGroup ConnectionListModel::groupAt(int row) const {
    return row >= 0 && row < groups_.size() ? groups_[row] : ConnectionGroup{};
}

int ConnectionListModel::rowForAccount(const QString& id) const {
    for (int row = 0; row < groups_.size(); ++row)
        for (const auto& account : groups_[row].accounts)
            if (account.id == id) return row;
    return -1;
}

bool ConnectionListModel::preferMarket(const QString& id) {
    if (id == preferredMarketId_) return false;
    const int before = rowForAccount(preferredMarketId_);
    preferredMarketId_ = id;
    const int after = rowForAccount(id);
    if (before >= 0 && before != after) emit dataChanged(index(before), index(before));
    if (after >= 0) emit dataChanged(index(after), index(after));
    return true;
}

QVariant ConnectionListModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= groups_.size()) return {};
    const auto& group = groups_[index.row()];
    const auto& first = group.accounts.first();
    const auto* provider = AccountModel::provider(first.provider);
    // A failing market takes priority over a healthy sibling. Its status,
    // timestamp and recovery action must all refer to the same connection.
    auto target = states_.value(first.id);
    target.account = first;
    QStringList aliases;
    for (const auto& account : group.accounts) {
        if (!aliases.contains(account.alias)) aliases.append(account.alias);
        auto candidate = states_.value(account.id);
        candidate.account = account;
        const bool problem = connectionNeedsAttention(candidate);
        const bool currentProblem = connectionNeedsAttention(target);
        if ((problem && !currentProblem) || (problem == currentProblem && account.id == preferredMarketId_))
            target = candidate;
    }
    QString context = provider ? provider->label : first.provider;
    if (first.environment != "live" && first.environment != "mainnet")
        context += " · " + connectionEnvironmentName(first.environment);
    auto status = connectionStateName(target);
    if (group.accounts.size() > 1) status = connectionMarketName(target.account.market) + " · " + status;
    if (role == Qt::DisplayRole) return aliases.join(" / ");
    if (role == ProviderRole) return first.provider;
    if (role == ContextRole) return context;
    if (role == ReadStateRole) return status;
    if (role == LastReadRole) return connectionLastSuccess(target.receivedAtMs);
    if (role == ActionTargetRole) return target.account.id;
    QStringList lines;
    QList<bool> problems;
    for (const auto& account : group.accounts) {
        auto c = states_.value(account.id);
        c.account = account;
        lines.append(connectionMarketName(account.market) + " · " + connectionStateName(c));
        lines.append(connectionLastSuccess(c.receivedAtMs));
        problems.append(connectionNeedsAttention(c));
        problems.append(false);
    }
    if (role == StatusLinesRole) return lines;
    if (role == ProblemLinesRole) return QVariant::fromValue(problems);
    if (role == Qt::ToolTipRole)
        return plainToolTip(aliases.join(" / ") + "\n" + context + "\n" + lines.join('\n'));
    if (role == Qt::AccessibleTextRole)
        return aliases.join(" / ") + "\n" + context + "\n" + lines.join('\n');
    return {};
}

void ConnectionListModel::refresh(const QList<AccountRecord>& accounts, const QList<PortfolioConnection>& states) {
    QList<ConnectionGroup> next;
    QHash<QString, int> rows;
    for (const auto& account : accounts) {
        const bool sharedMarket = account.provider == "binance" && account.environment == "live" &&
            !account.credentialRef.isEmpty() && (account.market == "spot" || account.market == "usdm_futures");
        const auto key = sharedMarket ? "binance/live/" + account.credentialRef : "account/" + account.id;
        if (!rows.contains(key)) { rows.insert(key, next.size()); next.append({key, {}}); }
        next[rows.value(key)].accounts.append(account);
    }
    QStringList oldIds, newIds;
    for (const auto& group : groups_) for (const auto& a : group.accounts) oldIds.append(group.id + "/" + a.id);
    for (const auto& group : next) for (const auto& a : group.accounts) newIds.append(group.id + "/" + a.id);
    const bool reset = oldIds != newIds;
    if (reset) beginResetModel();
    groups_ = next;
    if (rowForAccount(preferredMarketId_) < 0) preferredMarketId_.clear();
    states_.clear();
    for (const auto& state : states) states_.insert(state.account.id, state);
    if (reset) endResetModel();
    else if (!groups_.isEmpty()) emit dataChanged(index(0), index(groups_.size() - 1));
}

QSize ConnectionRowDelegate::sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const {
    return {240, 82};
}

QRect ConnectionRowDelegate::actionRect(const QRect& row, const QWidget& controls) {
    const int width = qBound(0, controls.sizeHint().width(), qMax(0, row.width()));
    return {row.right() + 1 - width, row.top(), width, row.height()};
}

void ConnectionRowDelegate::updateEditorGeometry(QWidget* editor, const QStyleOptionViewItem& option,
                                                 const QModelIndex&) const {
    // Leave the text region to QListView for hover, tooltips and selection.
    editor->setGeometry(actionRect(option.rect, *editor));
}

void ConnectionRowDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const {
    painter->save();
    const bool selected = option.state & QStyle::State_Selected;
    if (selected || (option.state & QStyle::State_MouseOver))
        painter->fillRect(option.rect, themeColors().surface);
    if (option.state & QStyle::State_HasFocus) {
        painter->setPen(themeColors().accent);
        painter->drawRect(option.rect.adjusted(1, 1, -2, -2));
    }
    const auto* view = qobject_cast<const QAbstractItemView*>(parent());
    const auto* controls = view ? view->indexWidget(index) : nullptr;
    const int reserved = controls ? actionRect(option.rect, *controls).width() : 0;
    const auto rect = option.rect.adjusted(12, 9, -reserved - 8, -9);
    auto draw = [&](const QString& text, int y, QColor color, bool strong) {
        painter->setPen(color);
        const QRect line(rect.left(), y, rect.width(), 21);
        const auto role = strong ? FontRole::SecondaryStrong14 : FontRole::Caption12;
        const QFontMetrics metrics(KeefiFonts::font(role));
        drawLedgerText(*painter, line, metrics.elidedText(text, Qt::ElideRight, line.width()), role);
    };
    draw(index.data(ConnectionListModel::ContextRole).toString() + " · " + index.data().toString(),
         rect.top(), themeColors().text, true);
    const auto problems = index.data(ConnectionListModel::ProblemLinesRole).value<QList<bool>>();
    draw(index.data(ConnectionListModel::ReadStateRole).toString(), rect.top() + 21,
         problems.contains(true) ? themeColors().accentText : themeColors().text2, false);
    draw(index.data(ConnectionListModel::LastReadRole).toString(), rect.top() + 42, themeColors().text3, false);
    painter->restore();
}

} // namespace keefi
