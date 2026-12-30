#include "keefi/AccountDialog.h"
#include "keefi/ActionControls.h"
#include "keefi/PlainToolTip.h"
#include "keefi/KeefiTheme.h"
#include "keefi/KeefiFonts.h"
#include "keefi/LedgerTextLabel.h"
#include "keefi/ConnectionPresentation.h"
#include "keefi/CompactControls.h"
#include "keefi/AccountModel.h"
#include "keefi/LocalComboBox.h"
#include "keefi/SegmentedComboBox.h"
#include "keefi/PressRevealButton.h"
#include "keefi/SecretInput.h"
#include "keefi/SecureBuffer.h"
#include "keefi/PortfolioController.h"
#include "keefi/HyperliquidReadController.h"
#include "keefi/SolanaTransactionCodec.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFocusEvent>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStyle>
#include <QStylePainter>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <stdexcept>

namespace keefi {
namespace {
constexpr int CredentialByteLimit = 8192;
constexpr qint64 SlowReadThresholdMs = 10000;
// Regional endpoints and choices remain available for a future explicit rollout.
constexpr bool OkxRegionSelectionEnabled = false;

QString choiceLabel(const QString& value) {
    if (value == "live" || value == "real" || value == "production") return QObject::tr("실전");
    if (value == "paper" || value == "demo" || value == "mock") return QObject::tr("모의");
    if (value == "testnet") return QObject::tr("테스트넷");
    if (value == "mainnet") return QObject::tr("메인넷");
    if (value == "domestic_equity" || value == "domestic" || value == "domestic_stock" || value == "kr_stock" || value == "krx")
        return QObject::tr("국내주식");
    if (value == "spot") return QObject::tr("현물");
    if (value == "usdm_futures" || value == "usd_m_futures" || value == "usdm" || value == "usd-m") return QObject::tr("USDⓈ-M 선물");
    if (value == "okx_futures") return QObject::tr("SWAP·FUTURES");
    if (value == "hyperliquid_perps") return QObject::tr("무기한 선물(Hyperliquid)");
    if (value == "solana") return QObject::tr("Solana 지갑(현물)");
    if (value == "swap") return QObject::tr("Solana 지갑(현물)");
    return value;
}

// Identify only the address encoding supported by the two read-only wallet adapters.
QString phantomAddressMarket(const QString& address) {
    if (address.size() == 42 && HyperliquidReadController::validAddress(address))
        return QStringLiteral("hyperliquid_perps");
    if (address.size() >= 32 && address.size() <= 44 && SolanaTransactionCodec::publicKeyValid(address))
        return QStringLiteral("solana");
    return {};
}

bool containsControlCharacter(const QString& text) {
    for (const QChar ch : text) {
        const auto code = ch.unicode();
        if (code < 0x20 || code == 0x7f) return true;
    }
    return false;
}

void fillChoices(QComboBox* box, const QStringList& choices) {
    box->clear();
    for (const auto& choice : choices)
        box->addItem(choiceLabel(choice), choice);
}

void clearLayoutSynchronously(QLayout* layout) {
    if (!layout) return;
    while (auto* item = layout->takeAt(0)) {
        if (auto* widget = item->widget()) delete widget;
        else if (auto* child = item->layout()) clearLayoutSynchronously(child);
        delete item;
    }
}

void setErrorVisual(QWidget* widget, bool hasError) {
    if (!widget || widget->property("error").toBool() == hasError) return;
    widget->setProperty("error", hasError);
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

void setToneProperty(QWidget* widget, const QString& tone) {
    if (!widget || widget->property("tone").toString() == tone) return;
    widget->setProperty("tone", tone);
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

QLabel* makeTopFieldLabel(const QString& text, QWidget* buddy, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setFont(KeefiFonts::font(FontRole::SecondaryStrong14));
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    setThemeStyle(label, QStringLiteral("QLabel { color: ${text}; }"));
    if (buddy) label->setBuddy(buddy);
    return label;
}

QLabel* makeInlineErrorLabel(const QString& objectName, QWidget* parent) {
    auto* label = new QLabel(parent);
    label->setObjectName(objectName);
    label->setFont(KeefiFonts::font(FontRole::Caption12));
    label->setTextFormat(Qt::PlainText);
    label->setProperty("tone", "error");
    label->setWordWrap(true);
    label->hide();
    return label;
}

QWidget* makeSingleColumnFieldRow(QLabel* label, QWidget* control, QWidget* extra, QWidget* parent) {
    auto* container = new QWidget(parent);
    auto* layout = new QVBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    if (label) layout->addWidget(label);
    if (control) layout->addWidget(control);
    if (extra) layout->addWidget(extra);
    return container;
}

QString providerPermissionNotice(const QString& providerId, const QString& market) {
    if (providerId == "binance")
        return QObject::tr("조회 전용 권한만 필요해요. ‘읽기 활성화(Enable Reading)’만 켜고 거래·출금 권한은 끄세요.");
    if (providerId == "upbit")
        return QObject::tr("조회 전용 권한만 필요해요. ‘자산조회’만 선택하고 주문·출금 권한은 끄세요.");
    if (providerId == "bithumb")
        return QObject::tr("조회 전용 권한만 필요해요. 자산 조회 권한만 켜고 주문·출금 권한은 끄세요.");
    if (providerId == "okx")
        return QObject::tr("조회 전용(Read) 권한만 필요해요. 거래·출금 권한은 끄고, Passphrase의 앞뒤 공백은 그대로 유지하세요.");
    if (providerId == "toss")
        return QObject::tr("조회 전용으로만 사용해요. 주문·출금은 실행하지 않으며, 공식 IP 허용 설정을 확인하세요.");
    if (providerId == "kiwoom")
        return QObject::tr("조회 전용으로만 사용해요. 계좌 비밀번호는 받지 않으며, 공식 IP 허용 설정을 확인하세요.");
    if (providerId == "phantom")
        return market == "hyperliquid_perps"
            ? QObject::tr("조회 전용 공개 주소만 사용해요. 개인키·시드 문구·서명은 받지 않습니다.")
            : QObject::tr("조회 전용 공개 주소만 사용해요. 개인키·시드 문구는 받지 않습니다.");
    return QObject::tr("조회 전용 권한만 사용해요.");
}

QString providerIssuanceSteps(const QString& providerId, const QString& market) {
    if (providerId == "binance")
        return QObject::tr("1. 위 ‘공식 사이트에서 키 발급 ↗’에서 새 HMAC API 키를 생성하세요.\n"
                           "2. 권한에서 ‘읽기 활성화(Enable Reading)’만 켜고 현물·선물 거래와 출금 권한은 모두 끄세요.\n"
                           "3. 발급된 API Key와 Secret을 아래 입력란에 붙여넣고 저장하세요.");
    if (providerId == "upbit")
        return QObject::tr("1. 위 ‘공식 사이트에서 키 발급 ↗’에서 Open API 키를 발급하세요.\n"
                           "2. ‘자산조회’ 권한만 선택하고 주문·출금 권한은 선택하지 마세요. 필요하면 허용 IP를 등록하세요.\n"
                           "3. Access Key와 Secret을 아래 입력란에 붙여넣고 저장하세요.");
    if (providerId == "bithumb")
        return QObject::tr("1. 위 ‘공식 사이트에서 키 발급 ↗’에서 API 키를 발급하세요.\n"
                           "2. 자산 조회 권한만 활성화하고 주문·출금 권한은 끄세요.\n"
                           "3. 발급된 API Key와 Secret을 아래 입력란에 붙여넣고 저장하세요.");
    if (providerId == "okx")
        return QObject::tr("1. 위 ‘공식 사이트에서 키 발급 ↗’에서 API 키를 생성하세요. (신규 연결은 Global 계정 지원)\n"
                           "2. 권한은 ‘Read(조회)’만 켜고 Trade·Withdraw 권한은 끄세요.\n"
                           "3. API Key·Secret과 키 생성 시 입력한 Passphrase를 앞뒤 공백까지 그대로 입력해 저장하세요.");
    if (providerId == "toss")
        return QObject::tr("1. 위 ‘공식 사이트에서 키 발급 ↗’에서 Open API 인증정보(Client ID·Client Secret)를 발급하세요.\n"
                           "2. 공식 안내에 따라 허용 IP 설정을 확인하세요.\n"
                           "3. Client ID와 Client Secret을 아래 입력란에 붙여넣고 저장하세요.");
    if (providerId == "kiwoom")
        return QObject::tr("1. 위 ‘공식 사이트에서 키 발급 ↗’에서 REST API 키를 발급받고 공식 IP 허용 설정을 확인하세요.\n"
                           "2. 내려받은 계좌번호_appkey.txt와 계좌번호_appsecret.txt는 ‘키 파일 2개 불러오기’로 한 번에 입력할 수 있어요.\n"
                           "3. 일치 확인용 계좌번호가 필요하면 아래 ‘선택 사항’을 펼쳐 입력할 수 있어요. 계좌 비밀번호는 받지 않습니다.");
    if (providerId == "phantom") {
        if (market == "hyperliquid_perps")
            return QObject::tr("1. Phantom 지갑에서 Hyperliquid에 연결된 Ethereum 계정을 확인하세요.\n"
                               "2. 0x로 시작하는 40자리 hex 공개 주소 전체를 복사하세요.\n"
                               "3. 아래 입력란에 공개 주소만 붙여넣고 저장하세요. 개인키·시드 문구·서명은 입력하지 않습니다.");
        return QObject::tr("1. Phantom 지갑을 열고 Solana 네트워크를 선택하세요.\n"
                           "2. 상단 공개 주소(32~44자)를 복사하세요.\n"
                           "3. 아래 입력란에 공개 주소만 붙여넣고 저장하세요. 개인키·시드 문구는 입력하지 않습니다.");
    }
    return {};
}

QString credentialPlaceholder(const QString& providerId, const QString& key) {
    if (providerId == "kiwoom" && key == "account_number")
        return QObject::tr("숫자 10자리 · 하이픈 없이 · 앞자리 0 보존");
    if (key == "api_key") return QObject::tr("발급받은 API Key 붙여넣기");
    if (key == "access_key") return QObject::tr("발급받은 Access Key 붙여넣기");
    if (key == "client_id") return QObject::tr("발급받은 Client ID 붙여넣기");
    if (key == "app_key") return QObject::tr("발급받은 App Key 붙여넣기");
    if (key == "secret" || key == "client_secret" || key == "app_secret")
        return QObject::tr("발급받은 Secret 붙여넣기");
    if (key == "passphrase") return QObject::tr("API 키 생성 시 설정한 Passphrase (공백 그대로 유지)");
    return {};
}

bool stageIndicatesPermissionOrAuth(const QString& state, const QString& stage) {
    if (state == "authentication_required") return true;
    static const QStringList markers{
        QStringLiteral("권한"), QStringLiteral("인증"), QStringLiteral("허용"),
        QStringLiteral("IP"), QStringLiteral("서명"), QStringLiteral("Passphrase"),
        QStringLiteral("401"), QStringLiteral("403"), QStringLiteral("키")
    };
    for (const auto& marker : markers)
        if (stage.contains(marker, Qt::CaseInsensitive)) return true;
    return false;
}

bool stageIndicatesDelay(const QString& stage) {
    static const QStringList markers{
        QStringLiteral("지연"), QStringLiteral("제한"), QStringLiteral("대기"), QStringLiteral("시간 초과")
    };
    for (const auto& marker : markers)
        if (stage.contains(marker)) return true;
    return false;
}

// A completed connection should not inherit the hidden credential form's
// minimum height. The active page alone defines the wizard's layout hints.
class AccountStepStack final : public QStackedWidget {
  public:
    explicit AccountStepStack(QWidget* parent) : QStackedWidget(parent) {
        layout()->setSizeConstraint(QLayout::SetNoConstraint);
        connect(this, &QStackedWidget::currentChanged, this, [this] { updateGeometry(); });
    }
    QSize sizeHint() const override {
        return currentWidget() ? currentWidget()->sizeHint() : QSize{};
    }
    QSize minimumSizeHint() const override {
        return currentWidget() ? currentWidget()->minimumSizeHint() : QSize{};
    }
    bool hasHeightForWidth() const override {
        return currentWidget() && currentWidget()->hasHeightForWidth();
    }
    int heightForWidth(int width) const override {
        return currentWidget() ? currentWidget()->heightForWidth(width) : -1;
    }
};

// The chart chooser can contain a long existing alias. Keep both ends visible
// while leaving its full value available to assistive technology and hover.
class ExistingBrokerButton final : public QPushButton {
  public:
    ExistingBrokerButton(const QString& caption, QWidget* parent)
        : QPushButton(QString(caption).replace('&', "&&"), parent), caption_(caption) {
        setAutoDefault(false);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        setToolTip(plainToolTip(caption));
        applyCompactButton(this);
    }

  protected:
    void paintEvent(QPaintEvent*) override {
        QStyleOptionButton option;
        initStyleOption(&option);
        const auto content = style()->subElementRect(QStyle::SE_PushButtonContents, &option, this);
        option.text = fontMetrics().elidedText(caption_, Qt::ElideMiddle, qMax(0, content.width() - 4));
        option.text.replace('&', "&&");
        QStylePainter painter(this);
        painter.drawControl(QStyle::CE_PushButton, option);
    }
    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            event->accept();
            if (!event->isAutoRepeat()) click();
            return;
        }
        QPushButton::keyPressEvent(event);
    }

  private:
    QString caption_;
};

// One service per tile: its initial in a quiet disc, then its name. A click,
// Space or Return opens the service's fields at once.
class ServiceTile final : public QAbstractButton {
  public:
    static constexpr int Height = 48;
    ServiceTile(const QString& initial, const QString& label, QWidget* parent)
        : QAbstractButton(parent), initial_(initial) {
        setText(label);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setFixedHeight(Height);
        setFont(KeefiFonts::font(FontRole::BodyStrong15));
        bindThemePresentation(this, [this] { update(); });
    }
    QSize sizeHint() const override { return {180, Height}; }
    QSize minimumSizeHint() const override { return {120, Height}; }

  protected:
    void focusInEvent(QFocusEvent* event) override {
        // The ring marks keyboard focus only. Opening the window must not
        // look as if the first service were already chosen.
        const auto reason = event->reason();
        keyboardFocus_ = reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason || reason == Qt::ShortcutFocusReason;
        QAbstractButton::focusInEvent(event);
    }
    void focusOutEvent(QFocusEvent* event) override {
        keyboardFocus_ = false;
        QAbstractButton::focusOutEvent(event);
    }
    void keyPressEvent(QKeyEvent* event) override {
        if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) && !event->isAutoRepeat()) {
            click();
            event->accept();
            return;
        }
        QAbstractButton::keyPressEvent(event);
    }
    void paintEvent(QPaintEvent*) override {
        const auto& c = themeColors();
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool ring = hasFocus() && keyboardFocus_;
        const bool lifted = isDown() || (underMouse() && isEnabled());
        const qreal border = ring ? 2.0 : 1.0;
        painter.setPen(QPen(ring ? c.accent : c.rule, border));
        painter.setBrush(isDown() ? c.rule : lifted ? c.surface : c.bg);
        painter.drawRoundedRect(QRectF(rect()).adjusted(border / 2, border / 2, -border / 2, -border / 2), 8, 8);
        const QRectF disc(12, (height() - 26) / 2.0, 26, 26);
        painter.setPen(Qt::NoPen);
        painter.setBrush(lifted ? c.bg : c.surface);
        painter.drawEllipse(disc);
        painter.setFont(KeefiFonts::font(FontRole::CaptionStrong12));
        painter.setPen(c.text2);
        painter.drawText(disc, Qt::AlignCenter, initial_);
        const QFont labelFont = KeefiFonts::font(FontRole::BodyStrong15);
        const int left = int(disc.right()) + 10;
        const QRect labelRect(left, 0, qMax(0, width() - left - 12), height());
        painter.setFont(labelFont);
        painter.setPen(isEnabled() ? c.text : c.text3);
        if (!isEnabled()) {
            painter.setFont(KeefiFonts::font(FontRole::Secondary14));
            painter.drawText(labelRect.adjusted(0, 3, 0, 0), Qt::AlignTop | Qt::AlignLeft, text().section(" · ", 0, 0));
            painter.setFont(KeefiFonts::font(FontRole::Caption12));
            painter.drawText(labelRect.adjusted(0, 0, 0, -3), Qt::AlignBottom | Qt::AlignLeft, tr("연결 비활성"));
        } else {
            painter.drawText(labelRect, Qt::AlignVCenter | Qt::AlignLeft,
                             QFontMetrics(labelFont).elidedText(text(), Qt::ElideRight, labelRect.width()));
        }
    }

  private:
    QString initial_;
    bool keyboardFocus_ = false;
};
} // namespace

AccountDialog::AccountDialog(bool persistentAvailable, QWidget* parent)
    : AccountDialog(persistentAvailable, parent, false) {}

AccountDialog::AccountDialog(bool persistentAvailable, QWidget* parent, bool stockChartOrigin)
    : QDialog(parent), persistentAvailable_(persistentAvailable), stockChartOrigin_(stockChartOrigin) {
    setObjectName("accountDialog");
    setWindowTitle(stockChartOrigin_ ? tr("증권 연결하기") : tr("계좌 연결"));
    setModal(true);
    setMinimumWidth(540);
    setMinimumHeight(420);
    const auto* screen = QGuiApplication::primaryScreen();
    const int desiredHeight = stockChartOrigin_ ? 460 : persistentAvailable ? 555 : 640;
    resize(600, screen ? qMax(420, qMin(desiredHeight, screen->availableGeometry().height() - 80)) : desiredHeight);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(20, 18, 20, 18);
    outer->setSpacing(14);

    auto* stepStrip = new QFrame(this);
    stepStrip->setObjectName("accountConnectionStepStrip");
    auto* stepLayout = new QHBoxLayout(stepStrip);
    stepLayout->setContentsMargins(0, 0, 0, 0);
    stepLayout->setSpacing(16);
    const QStringList stepNames{tr("서비스 선택"), tr("연결 정보"), tr("연결 확인")};
    for (int index = 0; index < int(stepLabels_.size()); ++index) {
        auto* label = new QLabel(stepNames[index], stepStrip);
        label->setFont(KeefiFonts::font(FontRole::Secondary14));
        label->setFixedHeight(22);
        label->setAccessibleName(tr("%1 / 3 · %2").arg(index + 1).arg(label->text()));
        stepLabels_[index] = label;
        stepLayout->addWidget(label);
    }
    stepLabels_[0]->setObjectName("accountConnectionStep");
    stepLayout->addStretch();
    setThemeStyle(stepStrip, QStringLiteral(R"(
        QFrame#accountConnectionStepStrip { border-bottom: 1px solid ${rule}; }
        QLabel { color: ${text3}; border-bottom: 2px solid transparent; }
        QLabel[accountCompletedStep="true"] { color: ${text2}; }
        QLabel[accountCurrentStep="true"] { color: ${text}; border-bottom-color: ${accent}; font-weight: 600; }
    )"));
    outer->addWidget(stepStrip);

    steps_ = new AccountStepStack(this);
    steps_->setObjectName("accountConnectionSteps");
    outer->addWidget(steps_, 1);

    // Step 0: Service selection tiles — one click / Space / Return enters the form directly.
    auto* serviceScroll = new QScrollArea(steps_);
    serviceScroll->setObjectName("accountServiceScroll");
    serviceScroll->setFrameShape(QFrame::NoFrame);
    serviceScroll->setWidgetResizable(true);
    serviceScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* servicePage = new QWidget(serviceScroll);
    servicePage->setObjectName("accountServiceList");
    servicePage->setAccessibleName(tr("연결할 서비스"));
    auto* serviceLayout = new QVBoxLayout(servicePage);
    serviceLayout->setContentsMargins(0, 0, 0, 0);
    serviceLayout->setSpacing(16);
    auto* serviceHeading = new QLabel(windowTitle(), servicePage);
    serviceHeading->setObjectName("accountServiceHeading");
    serviceHeading->setProperty("type", "section");
    serviceLayout->addWidget(serviceHeading);

    serviceVaultNotice_ = new LedgerTextLabel(FontRole::Secondary14, servicePage);
    serviceVaultNotice_->setObjectName("accountServiceVaultNotice");
    serviceVaultNotice_->setWordWrap(true);
    setThemeStyle(serviceVaultNotice_, QStringLiteral(
        "QLabel#accountServiceVaultNotice { background: ${surface}; color: ${text2}; border: 1px solid ${rule}; border-radius: 8px; padding: 8px 10px; }"));
    serviceLayout->addWidget(serviceVaultNotice_);

    using ServiceGroups = QList<QPair<QString, QStringList>>;
    const ServiceGroups categories = stockChartOrigin_
        ? ServiceGroups{{tr("새 증권 연결"), {"toss", "kiwoom"}}}
        : ServiceGroups{{tr("거래소"), {"binance", "upbit", "okx", "bithumb"}},
                        {tr("증권"), {"toss", "kiwoom", "kis", "ls"}}, {tr("지갑"), {"phantom"}}};
    if (stockChartOrigin_) {
        existingChartAccounts_ = new QVBoxLayout;
        existingChartAccounts_->setSpacing(6);
        serviceLayout->addLayout(existingChartAccounts_);
    }
    const QHash<QString, QString> initials{{"binance", "B"}, {"upbit", "U"}, {"okx", "O"}, {"bithumb", tr("빗")},
        {"toss", tr("토")}, {"kis", tr("한")}, {"kiwoom", tr("키")}, {"ls", "LS"}, {"phantom", "P"}};
    // One grid for every group keeps the three columns the same width, also
    // in a group with a single tile.
    auto* grid = new QGridLayout;
    grid->setSpacing(8);
    const int columns = stockChartOrigin_ ? 2 : 3;
    for (int column = 0; column < columns; ++column)
        grid->setColumnStretch(column, 1);
    int row = 0;
    for (const auto& [category, ids] : categories) {
        auto* groupLabel = new QLabel(category, servicePage);
        groupLabel->setFont(KeefiFonts::font(FontRole::Caption12));
        groupLabel->setProperty("serviceGroup", true);
        if (row > 0) groupLabel->setContentsMargins(0, 12, 0, 0);
        grid->addWidget(groupLabel, row++, 0, 1, columns);
        int placed = 0;
        for (const auto& id : ids) {
            const auto* spec = AccountModel::provider(id);
            if (!spec) continue;
            auto* tile = new ServiceTile(initials.value(id, spec->label.left(1)), spec->label, servicePage);
            tile->setObjectName("accountService_" + id);
            const bool available = AccountModel::allowsNewConnection(id);
            tile->setEnabled(available);
            tile->setAccessibleName(available ? tr("%1 연결").arg(spec->label) : tr("%1 · 연결 비활성").arg(spec->label));
            if (!available) {
                tile->setText(tr("%1 · 비활성").arg(spec->label));
                tile->setToolTip(tr("이 증권사의 계좌 연결과 조회는 중단되었습니다."));
            }
            tile->setAccessibleDescription(category);
            connect(tile, &QAbstractButton::clicked, this, [this, id] { chooseService(id); });
            grid->addWidget(tile, row + placed / columns, placed % columns);
            ++placed;
        }
        row += (placed + columns - 1) / columns;
    }
    serviceLayout->addLayout(grid);
    if (stockChartOrigin_) {
        auto* coverage = new QLabel(tr("토스증권은 국내·미국 주식 차트를, 키움증권은 국내 주식 일봉을 제공합니다."), servicePage);
        coverage->setWordWrap(true);
        serviceLayout->addWidget(coverage);
    }
    serviceLayout->addStretch();
    setThemeStyle(servicePage, QStringLiteral("QLabel[serviceGroup=\"true\"] { color: ${text3}; }"));
    serviceScroll->setWidget(servicePage);
    steps_->addWidget(serviceScroll);

    // Step 1: Single-column top-labeled connection form.
    formScroll_ = new QScrollArea(this);
    formScroll_->setObjectName("accountFormScroll");
    formScroll_->setFrameShape(QFrame::NoFrame);
    formScroll_->setWidgetResizable(true);
    formScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* contents = new QWidget(formScroll_);
    auto* layout = new QVBoxLayout(contents);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);
    layout->setAlignment(Qt::AlignTop);
    formScroll_->setWidget(contents);
    steps_->addWidget(formScroll_);

    selectedService_ = new QLabel(contents);
    selectedService_->setObjectName("accountSelectedService");
    selectedService_->setTextFormat(Qt::PlainText);
    selectedService_->setProperty("type", "section");
    selectedService_->setWordWrap(true);
    layout->addWidget(selectedService_);

    // Selected service's single official guide, issuance link, read-only permission note,
    // and collapsible step-by-step issuance/copy instructions.
    auto* guideActions = new QHBoxLayout;
    guideActions->setContentsMargins(0, 0, 0, 0);
    guideActions->setSpacing(8);
    guide_ = new QLabel(contents);
    guide_->setObjectName("providerGuide");
    guide_->setTextFormat(Qt::RichText);
    guide_->setFont(KeefiFonts::font(FontRole::Secondary14));
    guide_->setOpenExternalLinks(true);
    guide_->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
    guide_->setWordWrap(false);
    issueKey_ = new QPushButton(tr("공식 사이트에서 키 발급 ↗"), contents);
    issueKey_->setObjectName("providerIssueKey");
    issueKey_->setAutoDefault(false);
    connect(issueKey_, &QPushButton::clicked, this, [this] {
        const auto* spec = AccountModel::provider(provider_->currentData().toString());
        if (spec && !spec->issuanceUrl.isEmpty() && !QDesktopServices::openUrl(QUrl(spec->issuanceUrl))) {
            error_->setText(tr("기본 브라우저에서 키 발급 페이지를 열 수 없습니다."));
            error_->show();
        }
    });
    issuanceToggle_ = new QPushButton(tr("발급 방법 ▾"), contents);
    issuanceToggle_->setObjectName("accountIssuanceToggle");
    issuanceToggle_->setCheckable(true);
    issuanceToggle_->setAutoDefault(false);
    guideActions->addWidget(guide_);
    guideActions->addWidget(issuanceToggle_);
    guideActions->addStretch();
    layout->addLayout(guideActions);

    permissionNotice_ = new LedgerTextLabel(FontRole::Secondary14, contents);
    permissionNotice_->setObjectName("accountPermissionNotice");
    permissionNotice_->setWordWrap(true);
    setThemeStyle(permissionNotice_, QStringLiteral("QLabel#accountPermissionNotice { color: ${text2}; }"));
    layout->addWidget(permissionNotice_);
    layout->addWidget(issueKey_, 0, Qt::AlignLeft);

    issuanceDetails_ = new LedgerTextLabel(FontRole::Secondary14, contents);
    issuanceDetails_->setObjectName("accountIssuanceDetails");
    issuanceDetails_->setWordWrap(true);
    setThemeStyle(issuanceDetails_, QStringLiteral(
        "QLabel#accountIssuanceDetails { background: ${surface}; color: ${text2}; border: 1px solid ${rule}; border-radius: 8px; padding: 8px 10px; }"));
    issuanceDetails_->hide();
    layout->addWidget(issuanceDetails_);
    connect(issuanceToggle_, &QPushButton::toggled, this, [this](bool open) {
        refreshGuide();
        issuanceDetails_->setVisible(open && !issuanceDetails_->text().isEmpty());
        updatePermissionAndIssuance();
    });

    // Hidden canonical provider selector controlled by service tiles and API callers.
    auto* providerSelector = new LocalComboBox(contents);
    providerSelector->setCompact();
    provider_ = providerSelector;
    provider_->setObjectName("providerSelector");
    for (const auto& provider : AccountModel::providers())
        if (!AccountModel::isProviderSuspended(provider.id)) provider_->addItem(provider.label, provider.id);
    provider_->hide();

    // New connections are live only. Keep the original environment when replacing a key.
    environment_ = new SegmentedComboBox(contents);
    environment_->setObjectName("environmentSelector");
    environmentRow_ = makeSingleColumnFieldRow(makeTopFieldLabel(tr("환경"), environment_, contents), environment_, nullptr, contents);
    environmentRow_->hide();
    layout->addWidget(environmentRow_);

    // OKX registration region row (shown only when OkxRegionSelectionEnabled is true).
    region_ = new SegmentedComboBox(contents);
    region_->setObjectName("okxRegionSelector");
    region_->addItem(tr("지역을 선택하세요"), QString{});
    region_->addItem(tr("Global"), "global");
    region_->addItem(tr("미국·호주 등록 계정"), "us");
    region_->addItem(tr("EEA 등록 계정"), "eea");
    region_->installEventFilter(this);
    regionLabel_ = makeTopFieldLabel(tr("OKX 계정 등록 지역"), region_, contents);
    regionError_ = makeInlineErrorLabel(QStringLiteral("fieldError_okx_region"), contents);
    regionRow_ = makeSingleColumnFieldRow(regionLabel_, region_, regionError_, contents);
    layout->addWidget(regionRow_);

    // Market choice row (visible only when a provider offers more than one market).
    market_ = new SegmentedComboBox(contents);
    market_->setObjectName("marketSelector");
    marketRow_ = makeSingleColumnFieldRow(makeTopFieldLabel(tr("시장"), market_, contents), market_, nullptr, contents);
    layout->addWidget(marketRow_);

    // The stored currency belongs to the selected market.
    currency_ = new SegmentedComboBox(contents);
    currency_->setObjectName("currencySelector");
    currencyRow_ = makeSingleColumnFieldRow(makeTopFieldLabel(tr("기준 통화"), currency_, contents), currency_, nullptr, contents);
    currencyRow_->hide();
    layout->addWidget(currencyRow_);

    // Existing credential reuse selector (Binance live cross-market reuse).
    auto* credentialSource = new LocalComboBox(contents);
    credentialSource->setCompact();
    credentialSource->setMaximumWidth(QWIDGETSIZE_MAX);
    credentialSource->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    credentialSource_ = credentialSource;
    credentialSource_->setObjectName("credentialSourceSelector");
    credentialSourceLabel_ = makeTopFieldLabel(tr("Binance 인증정보"), credentialSource_, contents);
    credentialSourceRow_ = makeSingleColumnFieldRow(credentialSourceLabel_, credentialSource_, nullptr, contents);
    layout->addWidget(credentialSourceRow_);

    sharedCredentialHint_ = new LedgerTextLabel(FontRole::Secondary14, contents);
    sharedCredentialHint_->setObjectName("sharedCredentialHint");
    sharedCredentialHint_->setTextFormat(Qt::PlainText);
    sharedCredentialHint_->setWordWrap(true);
    sharedCredentialHint_->hide();
    layout->addWidget(sharedCredentialHint_);

    // Required credential inputs in a single column with top labels and per-field inline errors.
    credentialsWidget_ = new QWidget(contents);
    credentialsLayout_ = new QVBoxLayout(credentialsWidget_);
    credentialsLayout_->setContentsMargins(0, 0, 0, 0);
    credentialsLayout_->setSpacing(10);
    layout->addWidget(credentialsWidget_);

    addressFeedback_ = new QLabel(contents);
    addressFeedback_->setObjectName("phantomAddressFeedback");
    addressFeedback_->setFont(KeefiFonts::font(FontRole::Caption12));
    addressFeedback_->setTextFormat(Qt::PlainText);
    addressFeedback_->setWordWrap(true);
    addressFeedback_->hide();
    layout->addWidget(addressFeedback_);

    switchAddressMarket_ = new QPushButton(contents);
    switchAddressMarket_->setObjectName("switchPhantomAddressMarket");
    switchAddressMarket_->setAutoDefault(false);
    switchAddressMarket_->hide();
    layout->addWidget(switchAddressMarket_, 0, Qt::AlignLeft);
    connect(switchAddressMarket_, &QPushButton::clicked, this, [this] {
        const auto* address = inputs_.value("address");
        if (!address || replacing_) return;
        const int target = market_->findData(phantomAddressMarket(address->text()));
        if (target >= 0) market_->setCurrentIndex(target);
    });

    trimNotice_ = new LedgerTextLabel(FontRole::Secondary14, contents);
    trimNotice_->setObjectName("credentialTrimNotice");
    trimNotice_->setTextFormat(Qt::PlainText);
    trimNotice_->setWordWrap(false);
    // The hidden notice keeps its slot, so a paste or blur that trims spaces moves nothing below it.
    trimNotice_->setText(tr("앞뒤 공백을 제거했습니다."));
    auto trimPolicy = trimNotice_->sizePolicy();
    trimPolicy.setRetainSizeWhenHidden(true);
    trimNotice_->setSizePolicy(trimPolicy);
    trimNotice_->hide();
    layout->addWidget(trimNotice_);

    // Collapsible optional section: alias and provider-specific optional fields (e.g. Kiwoom account number).
    optionalToggle_ = new QPushButton(tr("선택 사항 (계좌 별칭) ▾"), contents);
    optionalToggle_->setObjectName("accountOptionalToggle");
    optionalToggle_->setCheckable(true);
    optionalToggle_->setAutoDefault(false);
    layout->addWidget(optionalToggle_, 0, Qt::AlignLeft);

    optionalSection_ = new QWidget(contents);
    optionalSection_->setObjectName("accountOptionalSection");
    auto* optionalLayout = new QVBoxLayout(optionalSection_);
    optionalLayout->setContentsMargins(0, 4, 0, 0);
    optionalLayout->setSpacing(10);
    alias_ = new QLineEdit(optionalSection_);
    alias_->setObjectName("accountAlias");
    alias_->setMaxLength(80);
    alias_->setPlaceholderText(tr("예: 내 국내주식 계좌"));
    alias_->setAccessibleName(tr("계좌 별칭 (선택)"));
    auto* aliasHint = new LedgerTextLabel(tr("비워 두면 서비스 이름으로 저장해요."), FontRole::Caption12, optionalSection_);
    aliasHint->setProperty("type", "muted");
    aliasHint->setWordWrap(true);
    optionalLayout->addWidget(makeSingleColumnFieldRow(
        makeTopFieldLabel(tr("계좌 별칭 (선택)"), alias_, optionalSection_), alias_, aliasHint, optionalSection_));

    optionalFieldsWidget_ = new QWidget(optionalSection_);
    optionalFieldsLayout_ = new QVBoxLayout(optionalFieldsWidget_);
    optionalFieldsLayout_->setContentsMargins(0, 0, 0, 0);
    optionalFieldsLayout_->setSpacing(10);
    optionalLayout->addWidget(optionalFieldsWidget_);
    optionalSection_->hide();
    layout->addWidget(optionalSection_);
    connect(optionalToggle_, &QPushButton::toggled, this, [this](bool open) {
        optionalSection_->setVisible(open);
        updateOptionalToggleText();
    });

    // Vault unlock banner: explains why unlocking is required and that the user returns right here.
    vaultBanner_ = new QFrame(contents);
    vaultBanner_->setObjectName("accountVaultBanner");
    setThemeStyle(vaultBanner_, QStringLiteral(
        "QFrame#accountVaultBanner { background: ${surface}; border: 1px solid ${rule}; border-radius: 8px; }"));
    auto* vaultBannerLayout = new QVBoxLayout(vaultBanner_);
    vaultBannerLayout->setContentsMargins(12, 10, 12, 10);
    vaultBannerLayout->setSpacing(8);
    storageHint_ = new LedgerTextLabel(FontRole::Secondary14, vaultBanner_);
    storageHint_->setObjectName("storageHint");
    storageHint_->setWordWrap(true);
    vaultBannerLayout->addWidget(storageHint_);
    openVault_ = new QPushButton(tr("금고 열기"), vaultBanner_);
    openVault_->setObjectName("openVaultForAccount");
    openVault_->setAutoDefault(false);
    openVault_->setAccessibleName(tr("금고를 열고 이 연결 화면으로 돌아오기"));
    vaultBannerLayout->addWidget(openVault_, 0, Qt::AlignLeft);
    connect(openVault_, &QPushButton::clicked, this, &AccountDialog::vaultRequested);
    layout->addWidget(vaultBanner_);

    status_ = new LedgerTextLabel(FontRole::Body15, contents);
    status_->setObjectName("accountStageStatus");
    status_->setWordWrap(true);
    layout->addWidget(status_);

    error_ = new QLabel(contents);
    error_->setObjectName("accountError");
    error_->setTextFormat(Qt::PlainText);
    error_->setProperty("tone", "error");
    error_->setWordWrap(true);
    error_->hide();
    layout->insertWidget(layout->indexOf(credentialsWidget_), error_);

    // Dialog action buttons.
    auto* buttons = new QDialogButtonBox(this);
    back_ = buttons->addButton(tr("‹ 서비스 선택"), QDialogButtonBox::ActionRole);
    back_->setObjectName("accountServiceBack");
    submit_ = buttons->addButton(tr("저장하고 연결"), QDialogButtonBox::AcceptRole);
    submit_->setObjectName("saveAccount");
    submit_->installEventFilter(this);
    submit_->setProperty("primary", true);
    cancel_ = buttons->addButton(tr("취소"), QDialogButtonBox::RejectRole);
    cancel_->setObjectName("cancelAccount");
    finish_ = buttons->addButton(tr("연결 상태 보기"), QDialogButtonBox::ActionRole);
    finish_->setObjectName("accountConnectionFinish");
    finish_->setProperty("primary", true);
    for (auto* b : {back_, submit_, cancel_, finish_}) b->setAutoDefault(false);
    outer->addWidget(buttons);

    // Step 2: Connection confirmation — separates vault save from balance read,
    // shows next actions for delays/permission failures, and collapses diagnostics.
    resultScroll_ = new QScrollArea(steps_);
    resultScroll_->setObjectName("accountResultScroll");
    resultScroll_->setFrameShape(QFrame::NoFrame);
    resultScroll_->setWidgetResizable(true);
    resultScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* resultPage = new QWidget(resultScroll_);
    auto* resultLayout = new QVBoxLayout(resultPage);
    resultLayout->setContentsMargins(0, 6, 0, 6);
    resultLayout->setSpacing(10);
    resultLayout->setSizeConstraint(QLayout::SetMinAndMaxSize);

    resultSummary_ = new QWidget(resultPage);
    resultSummary_->setObjectName("accountResultSummary");
    auto* summaryLayout = new QHBoxLayout(resultSummary_);
    summaryLayout->setContentsMargins(0, 0, 0, 0);
    summaryLayout->setSpacing(8);
    resultSavedBadge_ = new QLabel(tr("금고에 저장됨"), resultSummary_);
    resultSavedBadge_->setObjectName("accountResultSavedBadge");
    resultSavedBadge_->setFont(KeefiFonts::font(FontRole::CaptionStrong12));
    resultSavedBadge_->setTextFormat(Qt::PlainText);
    resultReadBadge_ = new QLabel(tr("잔고 조회 대기"), resultSummary_);
    resultReadBadge_->setObjectName("accountResultReadBadge");
    resultReadBadge_->setFont(KeefiFonts::font(FontRole::CaptionStrong12));
    resultReadBadge_->setTextFormat(Qt::PlainText);
    setThemeStyle(resultSummary_, QStringLiteral(R"(
        QLabel { background: ${surface}; color: ${text2}; border: 1px solid ${rule}; border-radius: 6px; padding: 2px 8px; }
        QLabel[tone="ok"] { color: ${upText}; border-color: ${rule}; }
        QLabel[tone="warning"] { color: ${accentText}; border-color: ${rule}; }
        QLabel[tone="error"] { color: ${danger}; border-color: ${danger}; }
    )"));
    summaryLayout->addWidget(resultSavedBadge_);
    summaryLayout->addWidget(resultReadBadge_);
    summaryLayout->addStretch();
    resultLayout->addWidget(resultSummary_);

    result_ = new QLabel(resultPage);
    result_->setObjectName("accountConnectionResult");
    result_->setTextFormat(Qt::AutoText);
    result_->setWordWrap(true);
    result_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    result_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    result_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    resultLayout->addWidget(result_);

    resultNextAction_ = new LedgerTextLabel(FontRole::Secondary14, resultPage);
    resultNextAction_->setObjectName("accountResultNextAction");
    resultNextAction_->setWordWrap(true);
    setThemeStyle(resultNextAction_, QStringLiteral(
        "QLabel#accountResultNextAction { background: ${surface}; color: ${text2}; border: 1px solid ${rule}; border-radius: 8px; padding: 8px 10px; }"));
    resultNextAction_->hide();
    resultLayout->addWidget(resultNextAction_);

    retry_ = new QPushButton(tr("다시 조회"), resultPage);
    retry_->setObjectName("accountConnectionRetry");
    retry_->setAutoDefault(false);
    auto* resultActions = new QHBoxLayout;
    resultActions->addWidget(retry_);

    resultDiagnosticToggle_ = new QPushButton(tr("상세 진단 보기 ▾"), resultPage);
    resultDiagnosticToggle_->setObjectName("accountResultDiagnosticToggle");
    resultDiagnosticToggle_->setCheckable(true);
    resultDiagnosticToggle_->setAutoDefault(false);
    resultDiagnosticToggle_->hide();
    resultActions->addWidget(resultDiagnosticToggle_);
    resultActions->addStretch();
    resultLayout->addLayout(resultActions);

    resultDiagnosticDetail_ = new QLabel(resultPage);
    resultDiagnosticDetail_->setObjectName("accountResultDiagnosticDetail");
    resultDiagnosticDetail_->setFont(KeefiFonts::font(FontRole::Caption12));
    resultDiagnosticDetail_->setTextFormat(Qt::PlainText);
    resultDiagnosticDetail_->setWordWrap(true);
    resultDiagnosticDetail_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    setThemeStyle(resultDiagnosticDetail_, QStringLiteral(
        "QLabel#accountResultDiagnosticDetail { background: ${surface}; color: ${text2}; border: 1px solid ${rule}; border-radius: 8px; padding: 8px 10px; }"));
    resultDiagnosticDetail_->hide();
    resultLayout->addWidget(resultDiagnosticDetail_);

    connect(resultDiagnosticToggle_, &QPushButton::toggled, this, [this](bool open) {
        resultDiagnosticDetail_->setVisible(open && !resultDiagnosticDetail_->text().isEmpty());
        resultDiagnosticToggle_->setText(open ? tr("상세 진단 접기 ▴") : tr("상세 진단 보기 ▾"));
        fitConnectionResult();
    });

    resultLayout->addStretch();
    resultScroll_->setWidget(resultPage);
    steps_->addWidget(resultScroll_);

    connect(back_, &QPushButton::clicked, this, [this] {
        submitting_ = false;
        clearSensitiveInputs();
        clearFieldErrors();
        alias_->setText({});
        error_->clear();
        error_->hide();
        showStep(0);
        // Return focus to the tile of the service just left.
        if (auto* tile = findChild<QAbstractButton*>("accountService_" + provider_->currentData().toString()))
            tile->setFocus();
    });
    connect(finish_, &QPushButton::clicked, this, [this] {
        if (resultConnectionId_.isEmpty()) return;
        if (stockChartOrigin_) {
            returnToChart();
            return;
        }
        if (resultHasAssets_) emit assetsRequested(resultConnectionId_);
        else emit connectionRequested(resultConnectionId_);
        accept();
    });
    connect(retry_, &QPushButton::clicked, this, [this] {
        if (!resultPortfolio_ || resultConnectionId_.isEmpty()) return;
        if (resultPortfolio_->canReconnectConnection(resultConnectionId_))
            resultPortfolio_->reconnectConnection(resultConnectionId_);
        else
            resultPortfolio_->refreshConnection(resultConnectionId_);
        refreshConnectionResult();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, this, &AccountDialog::handleSubmit);

    connect(provider_, &QComboBox::currentIndexChanged, this, &AccountDialog::rebuildProvider);
    connect(provider_, &QComboBox::currentIndexChanged, this, [this] { showStep(1); });
    connect(alias_, &QLineEdit::textChanged, this, &AccountDialog::updateSubmitState);
    connect(region_, &QComboBox::currentIndexChanged, this, [this] {
        if (!okxRegionForSubmission().isEmpty()) {
            setErrorVisual(region_, false);
            regionError_->clear();
            regionError_->hide();
        }
        updateSubmitState();
    });
    connect(market_, &QComboBox::currentIndexChanged, this, [this] {
        // Rebuilding/clearing normally resets inputs. Retain a public address
        // only when the newly selected wallet market accepts its exact encoding.
        QString retained;
        if (provider_->currentData() == "phantom") {
            if (const auto* field = inputs_.value("address"); field && phantomAddressMarket(field->text()) == market_->currentData().toString())
                retained = field->text();
        }
        updateEnvironments();
        if (!retained.isEmpty()) {
            if (auto* address = inputs_.value("address")) {
                address->setText(retained);
                validateField(QStringLiteral("address"), false);
            }
        }
    });
    connect(environment_, &QComboBox::currentIndexChanged, this, [this] { updateCredentialSources(); });
    connect(credentialSource_, &QComboBox::currentIndexChanged, this, &AccountDialog::updateCredentialSourceSelection);

    rebuildProvider();
    for (auto* control : findChildren<SegmentedComboBox*>()) control->setCompact();
    for (auto* control : findChildren<QPushButton*>()) applyCompactButton(control);
    applyCompactInput(alias_);
    bindThemePresentation(this, [this] { refreshGuide(); });
    updateVaultNotice();
    showStep(0);
}

AccountDialog::~AccountDialog() {
    // QDialog hides the focused edit after our members have been destroyed.
    // Its editingFinished signal must no longer try to normalize that field.
    for (auto* edit : std::as_const(inputs_)) {
        edit->removeEventFilter(this);
        disconnect(edit, nullptr, this, nullptr);
    }
    clearSensitiveInputs();
}

void AccountDialog::setPersistentAvailable(bool available) {
    persistentAvailable_ = available;
    // Do not rebuild the credential-source selector here: it clears draft inputs.
    updateVaultNotice();
    updateSubmitState();
}

void AccountDialog::updateVaultNotice() {
    const bool needsVault = !persistentAvailable_ && !replacing_;
    const bool reusingCredentials = credentialSource_ && !credentialSource_->currentData().toString().isEmpty();
    if (serviceVaultNotice_) {
        serviceVaultNotice_->setText(stockChartOrigin_
            ? tr("연결 정보는 이 PC의 암호화 금고에만 저장합니다. 증권을 고른 뒤 금고를 열면 이 화면으로 돌아와 연결을 마치고 보던 차트로 복귀할 수 있어요.")
            : tr("연결 정보는 이 PC의 암호화 금고에만 저장합니다. 서비스를 고른 뒤 금고를 열면 입력한 내용을 유지한 채 바로 돌아와 연결할 수 있어요."));
        serviceVaultNotice_->setVisible(needsVault);
    }
    if (storageHint_) {
        storageHint_->setText(persistentAvailable_
            ? tr("이 PC의 암호화 금고에 저장합니다.")
            : stockChartOrigin_
                ? tr("연결 정보는 이 PC의 암호화 금고에만 안전하게 저장합니다. 금고를 열면 입력한 내용을 유지한 채 이 화면으로 돌아와 저장 후 보던 차트로 복귀할 수 있어요.")
                : tr("연결 정보는 이 PC의 암호화 금고에만 안전하게 저장합니다. 금고를 열면 입력한 내용을 유지한 채 이 화면으로 돌아와 바로 저장할 수 있어요."));
    }
    if (vaultBanner_) vaultBanner_->setVisible(needsVault);
    if (storageHint_) storageHint_->setVisible(needsVault);
    if (openVault_) openVault_->setVisible(needsVault && !reusingCredentials);
}

void AccountDialog::setReplacement(const AccountDraft& account) {
    if (AccountModel::isProviderSuspended(account.provider)) {
        provider_->setCurrentIndex(-1);
        reject();
        return;
    }
    submitting_ = false;
    replacing_ = true;
    replacementRegion_ = account.region;
    provider_->setCurrentIndex(provider_->findData(account.provider));
    alias_->setText(account.alias);
    market_->setCurrentIndex(market_->findData(account.market));
    updateEnvironments();
    if (environment_->findData(account.environment) < 0)
        environment_->addItem(tr("기존 환경 %1 · 신규 등록 불가").arg(choiceLabel(account.environment)), account.environment);
    environment_->setCurrentIndex(environment_->findData(account.environment));
    currency_->setCurrentIndex(currency_->findData(account.currency));
    region_->setCurrentIndex(qMax(0, region_->findData(account.region)));
    for (auto* box : {provider_, environment_, market_, currency_})
        box->setEnabled(false);
    alias_->setReadOnly(true);
    alias_->parentWidget()->hide();
    setWindowTitle(account.provider == "phantom" ? tr("지갑 주소 변경") : tr("API 키 변경"));
    submit_->setText(tr("변경 저장"));
    clearSensitiveInputs();
    clearFieldErrors();
    error_->clear();
    error_->hide();
    updateCredentialSources();
    updateVaultNotice();
    updateOptionalToggleText();
    updatePermissionAndIssuance();
    status_->setText(tr("새 인증정보를 입력하세요. 저장 후 다시 조회합니다."));
    if (account.provider == "okx") {
        region_->setEnabled(OkxRegionSelectionEnabled);
        if (OkxRegionSelectionEnabled) {
            setWindowTitle(tr("지역·API 키 변경"));
            status_->setText(tr("등록 지역과 새 API 키를 확인하세요. Passphrase의 앞뒤 공백은 그대로 사용합니다."));
        } else {
            const int registered = region_->findData(account.region);
            status_->setText(registered > 0
                ? tr("기존 등록 지역: %1 · 지역은 변경하지 않습니다.\n새 API 키를 입력하세요. Passphrase의 앞뒤 공백은 그대로 사용합니다.").arg(region_->itemText(registered))
                : tr("기존 등록 지역 미확인 · 이 연결의 API 키를 변경할 수 없습니다. 기존 연결 정보는 유지됩니다."));
        }
    }
    updateMarketForm();
    updateSubmitState();
    showStep(1);
    focusFirstStepOneField();
}

void AccountDialog::showStep(int step) {
    steps_->setCurrentIndex(step);
    const QStringList stepNames{tr("서비스 선택"), tr("연결 정보"), tr("연결 확인")};
    for (int index = 0; index < int(stepLabels_.size()); ++index) {
        auto* label = stepLabels_[index];
        const bool current = index == (replacing_ ? 0 : step);
        const bool completed = !replacing_ && index < step;
        label->setVisible(!replacing_ || index == 0);
        if (!replacing_) {
            label->setText((completed ? QStringLiteral("✓ ") : QString::number(index + 1) + "  ") + stepNames[index]);
            const QString stateSuffix = current ? tr(" · 현재 단계") : completed ? tr(" · 완료") : QString{};
            label->setAccessibleName(tr("%1 / 3 · %2%3").arg(index + 1).arg(stepNames[index], stateSuffix));
        }
        label->setProperty("accountCurrentStep", current);
        label->setProperty("accountCompletedStep", completed);
        label->style()->unpolish(label);
        label->style()->polish(label);
    }
    if (replacing_) {
        stepLabels_[0]->setText(windowTitle());
        stepLabels_[0]->setAccessibleName(windowTitle());
    }
    stepLabels_[0]->parentWidget()->setVisible(true);
    const QString providerName = provider_->currentText();
    const QString trimmedAlias = alias_ ? alias_->text().trimmed() : QString{};
    selectedService_->setText(replacing_ && !trimmedAlias.isEmpty() && trimmedAlias != providerName
        ? tr("%1 · %2").arg(providerName, trimmedAlias)
        : providerName);
    back_->setVisible(step == 1 && !replacing_);
    back_->setEnabled(!submitting_);
    submit_->setVisible(step == 1);
    finish_->setVisible(step == 2);
    if (cancel_) cancel_->setVisible(step != 2);
    if (step == 2) {
        submit_->setEnabled(false);
        fitConnectionResult();
    } else if (step == 1) {
        updateSubmitState();
    }
    submit_->setDefault(step == 1);
    finish_->setDefault(step == 2);
}

void AccountDialog::chooseService(const QString& id) {
    if (!AccountModel::allowsNewConnection(id) || (stockChartOrigin_ && id != "toss" && id != "kiwoom")) return;
    const int index = provider_->findData(id);
    if (index < 0) return;
    // Re-selecting the same tile must also reset the previous market,
    // credential choice and disclosures, even though the index did not change.
    if (provider_->currentIndex() == index) {
        rebuildProvider();
    } else {
        provider_->setCurrentIndex(index);
    }
    showStep(1);
    focusFirstStepOneField();
}

void AccountDialog::focusFirstStepOneField() {
    if (steps_->currentIndex() != 1) return;
    if (credentialSourceRow_ && credentialSourceRow_->isVisible() && credentialSource_->isEnabled()) {
        credentialSource_->setFocus();
        return;
    }
    if (credentialsWidget_ && credentialsWidget_->isVisible()) {
        for (const auto& key : fieldOrder_) {
            auto* edit = inputs_.value(key);
            if (edit && edit->isEnabled() && edit->parentWidget() && edit->parentWidget()->isVisibleTo(credentialsWidget_)) {
                edit->setFocus();
                return;
            }
        }
    }
    if (marketRow_ && marketRow_->isVisible() && market_->isEnabled()) {
        market_->setFocus();
        return;
    }
    if (submit_ && submit_->isEnabled()) submit_->setFocus();
}

void AccountDialog::showConnectionResult(const QString& connectionId, PortfolioController* portfolio) {
    submitting_ = false;
    clearSensitiveInputs();
    clearFieldErrors();
    if (resultPortfolio_ && resultPortfolio_ != portfolio)
        disconnect(resultPortfolio_, nullptr, this, nullptr);
    resultConnectionId_ = connectionId;
    resultPortfolio_ = portfolio;
    if (resultDiagnosticToggle_) {
        const QSignalBlocker block(resultDiagnosticToggle_);
        resultDiagnosticToggle_->setChecked(false);
        resultDiagnosticToggle_->setText(tr("상세 진단 보기 ▾"));
        resultDiagnosticToggle_->hide();
    }
    if (resultDiagnosticDetail_) {
        resultDiagnosticDetail_->clear();
        resultDiagnosticDetail_->hide();
    }
    if (resultNextAction_) {
        resultNextAction_->clear();
        resultNextAction_->hide();
    }
    showStep(2);
    if (portfolio) {
        connect(portfolio, &PortfolioController::changed, this, &AccountDialog::refreshConnectionResult, Qt::UniqueConnection);
        connect(portfolio, &PortfolioController::aboutToReset, this, &AccountDialog::clearConnectionResult, Qt::UniqueConnection);
    }
    refreshConnectionResult();
}

void AccountDialog::clearConnectionResult() {
    if (result_) result_->clear();
    if (retry_) retry_->hide();
    if (resultReadBadge_) {
        resultReadBadge_->setText(tr("잔고 조회 대기"));
        setToneProperty(resultReadBadge_, QString{});
    }
    if (resultNextAction_) {
        resultNextAction_->clear();
        resultNextAction_->hide();
    }
    if (resultDiagnosticToggle_) {
        const QSignalBlocker block(resultDiagnosticToggle_);
        resultDiagnosticToggle_->setChecked(false);
        resultDiagnosticToggle_->setText(tr("상세 진단 보기 ▾"));
        resultDiagnosticToggle_->hide();
    }
    if (resultDiagnosticDetail_) {
        resultDiagnosticDetail_->clear();
        resultDiagnosticDetail_->hide();
    }
}

void AccountDialog::refreshConnectionResult() {
    if (steps_->currentIndex() != 2 || resultConnectionId_.isEmpty()) return;
    QString state = tr("조회 대기"), detail = tr("잔고 조회를 기다리고 있습니다.");
    QString readBadgeText = tr("잔고 조회 대기"), readBadgeTone;
    QString nextAction;
    QString diagnostic;
    bool retry = false;
    bool hasDiagnostic = false;
    resultHasAssets_ = false;

    if (resultPortfolio_) for (const auto& c : resultPortfolio_->connections()) if (c.account.id == resultConnectionId_) {
        const bool delayed = c.active && (c.elapsedMs >= SlowReadThresholdMs || stageIndicatesDelay(c.stage));
        const bool permissionIssue = stageIndicatesPermissionOrAuth(c.state, c.stage);

        if (const auto wallet = phantomWalletReadResult(c, *resultPortfolio_)) {
            state = wallet->state;
            detail = wallet->detail;
            resultHasAssets_ = wallet->hasAssets;
            retry = !c.active && (c.state == "stopped" ||
                (c.state == "failed" && (c.account.market == "solana" || resultPortfolio_->canReconnectConnection(c.account.id))));
            retry_->setText(tr("다시 조회"));
            retry_->setToolTip({});
            if (c.active) {
                readBadgeText = delayed ? tr("잔고 조회 지연 중") : tr("잔고 조회 중");
                readBadgeTone = delayed ? QStringLiteral("warning") : QString{};
            } else if (c.state == "complete") {
                const bool partial = state.contains(tr("부분 조회"));
                readBadgeText = partial ? tr("잔고 부분 조회") : tr("잔고 조회 성공");
                readBadgeTone = partial ? QStringLiteral("warning") : QStringLiteral("ok");
                hasDiagnostic = partial;
            } else {
                readBadgeText = connectionStateName(c);
                readBadgeTone = QStringLiteral("error");
                hasDiagnostic = true;
            }
            if (delayed) {
                nextAction = tr("지갑 네트워크 응답이 평소보다 오래 걸리고 있어요. 잠시 더 기다리거나 ‘연결 상태 보기’로 나가도 조회는 계속 진행돼요. 주소는 이미 금고에 저장되었어요.");
                hasDiagnostic = true;
            } else if (!c.active && c.state != "complete") {
                nextAction = retry
                    ? tr("네트워크 지연이나 지갑 주소 불일치일 수 있어요. ‘다시 조회’를 누르거나 ‘내 계좌’에서 주소를 확인해 주세요.")
                    : tr("‘내 계좌’에서 지갑 주소와 네트워크를 확인한 뒤 다시 조회해 주세요.");
            }
        } else if (c.active) {
            state = tr("잔고 조회 중");
            detail = tr("완료되면 이 화면에 표시됩니다.");
            readBadgeText = delayed ? tr("잔고 조회 지연 중") : tr("잔고 조회 중");
            readBadgeTone = delayed ? QStringLiteral("warning") : QString{};
            if (delayed) {
                nextAction = stockChartOrigin_
                    ? tr("응답이 평소보다 오래 걸리고 있어요. 잠시 더 기다리거나 ‘보던 차트로 돌아가기’를 눌러 나중에 다시 확인할 수 있어요. 연결 정보는 이미 금고에 저장되었어요.")
                    : tr("응답이 평소보다 오래 걸리고 있어요. 잠시 더 기다리거나 ‘연결 상태 보기’로 나가도 조회는 계속 진행돼요. 연결 정보는 이미 금고에 저장되었어요.");
                hasDiagnostic = true;
            }
        } else if (c.state == "complete") {
            const auto* spec = AccountModel::provider(c.account.provider);
            state = tr("%1 · %2 잔고 조회 완료")
                .arg(spec ? spec->label : c.account.provider, connectionMarketName(c.account.market));
            resultHasAssets_ = c.account.environment == "live" || c.account.environment == "mainnet";
            detail = resultHasAssets_ ? QString{} : tr("모의·테스트넷 조회 결과입니다.");
            readBadgeText = tr("잔고 조회 성공");
            readBadgeTone = QStringLiteral("ok");
            if (stockChartOrigin_ && !chartReturnQueued_ && !chartReturnSent_) {
                chartReturnQueued_ = true;
                // Let the save/read handler and any pending modal setup finish first.
                QTimer::singleShot(0, this, [this] {
                    chartReturnQueued_ = false;
                    if (isVisible() && steps_->currentIndex() == 2 && resultPortfolio_) {
                        for (const auto& connection : resultPortfolio_->connections())
                            if (connection.account.id == resultConnectionId_ && !connection.active && connection.state == "complete") {
                                returnToChart();
                                break;
                            }
                    }
                });
            }
        } else if (connectionNeedsAttention(c)) {
            const bool reconnect = resultPortfolio_->canReconnectConnection(resultConnectionId_);
            state = connectionStateName(c);
            detail = c.stage;
            retry = c.state == "stopped" || reconnect;
            const QString retryLabel = reconnect && c.account.market == "domestic_equity" ? tr("다시 인증") : tr("다시 조회");
            retry_->setText(retryLabel);
            retry_->setToolTip(c.account.market == "domestic_equity"
                ? tr("같은 인증정보를 쓰는 다른 앱의 세션에 영향을 줄 수 있습니다.") : QString{});
            readBadgeText = state;
            readBadgeTone = QStringLiteral("error");
            hasDiagnostic = true;
            if (permissionIssue) {
                nextAction = retry
                    ? tr("조회 전용 권한·허용 IP 또는 인증정보가 부족할 수 있어요. 거래소·증권사 설정에서 조회 권한을 확인한 뒤 ‘%1’을 누르거나 ‘연결 상태 보기’에서 키를 교체해 주세요.").arg(retryLabel)
                    : tr("조회 전용 권한·허용 IP 또는 인증정보가 부족할 수 있어요. 거래소·증권사 설정에서 조회 권한을 확인한 뒤 ‘연결 상태 보기’에서 키를 교체해 주세요.");
            } else if (c.state == "account_required") {
                nextAction = tr("조회할 계좌를 확인하지 못했어요. ‘연결 상태 보기’에서 계좌 상태와 인증정보를 확인해 주세요.");
            } else {
                nextAction = retry
                    ? tr("일시적인 네트워크 지연이나 서비스 응답 오류일 수 있어요. 잠시 후 ‘%1’을 누르거나 ‘연결 상태 보기’에서 상태를 확인해 주세요.").arg(retryLabel)
                    : tr("일시적인 네트워크 지연이나 서비스 응답 오류일 수 있어요. ‘연결 상태 보기’에서 연결 진단과 재시도를 진행해 주세요.");
            }
        } else if (c.state == "unsupported") {
            state = connectionStateName(c);
            detail = c.stage;
            readBadgeText = state;
            readBadgeTone = QStringLiteral("warning");
            hasDiagnostic = true;
            nextAction = tr("현재 버전에서 자산 조회를 지원하지 않는 연결이에요. ‘연결 상태 보기’에서 연결을 관리하거나 삭제할 수 있어요.");
        } else if (!c.stage.isEmpty()) {
            detail = c.stage;
        }

        if (stockChartOrigin_) nextAction.replace(tr("‘연결 상태 보기’에서"), tr("‘내 계좌’에서"));
        if (hasDiagnostic) {
            QStringList lines;
            lines.append(tr("조회 상태 · %1").arg(state));
            if (c.elapsedMs > 0)
                lines.append(tr("경과 시간: %1초").arg(qMax<qint64>(1, c.elapsedMs / 1000)));
            if (!c.stage.isEmpty())
                lines.append(tr("세부 단계: %1").arg(c.stage));
            diagnostic = lines.join(QLatin1Char('\n'));
        }
        break;
    }

    const auto text = state + (detail.isEmpty() || detail == state ? QString{} : "\n" + detail);
    // Native rich-text layout owns both glyph positions and selection hit
    // testing. Escape every original character before adding font-only spans.
    const auto renderedText = KeefiFonts::mixedTextHtml(text, FontRole::Body15);
    const bool geometryChanged = result_->text() != renderedText
        || retry_->isHidden() == retry
        || resultNextAction_->text() != nextAction
        || resultNextAction_->isHidden() != nextAction.isEmpty()
        || resultDiagnosticToggle_->isHidden() != diagnostic.isEmpty();

    resultSavedBadge_->setText(tr("금고에 저장됨"));
    resultReadBadge_->setText(readBadgeText);
    setToneProperty(resultReadBadge_, readBadgeTone);
    result_->setText(renderedText);
    resultNextAction_->setText(nextAction);
    resultNextAction_->setVisible(!nextAction.isEmpty());
    retry_->setVisible(retry);
    retry_->setEnabled(retry);
    resultDiagnosticDetail_->setText(diagnostic);
    if (diagnostic.isEmpty()) {
        const QSignalBlocker block(resultDiagnosticToggle_);
        resultDiagnosticToggle_->setChecked(false);
        resultDiagnosticToggle_->setText(tr("상세 진단 보기 ▾"));
        resultDiagnosticToggle_->hide();
        resultDiagnosticDetail_->hide();
    } else {
        resultDiagnosticToggle_->show();
        resultDiagnosticDetail_->setVisible(resultDiagnosticToggle_->isChecked());
    }
    finish_->setText(stockChartOrigin_ ? tr("보던 차트로 돌아가기")
        : resultHasAssets_ ? tr("보유 자산 보기") : tr("연결 상태 보기"));
    if (geometryChanged) fitConnectionResult();
}

void AccountDialog::returnToChart() {
    if (chartReturnSent_ || resultConnectionId_.isEmpty()) return;
    chartReturnSent_ = true;
    emit chartReturnRequested(resultConnectionId_);
    accept();
}

void AccountDialog::fitConnectionResult() {
    if (steps_->currentIndex() != 2) return;
    ensurePolished();
    const auto* activeScreen = screen();
    const auto available = activeScreen ? activeScreen->availableGeometry().size() : QSize(1024, 768);
    const int availableWidth = qMax(240, available.width() - 40);
    const int availableHeight = qMax(160, available.height() - 80);
    const int targetWidth = qMin(600, availableWidth);
    setMinimumWidth(qMin(540, availableWidth));
    setMinimumHeight(qMin(200, availableHeight));
    const auto margins = layout()->contentsMargins();
    const int contentWidth = targetWidth - margins.left() - margins.right() - 16;
    const int summaryHeight = resultSummary_->isHidden() ? 0 : resultSummary_->sizeHint().height() + 10;
    const int resultHeight = qMax(result_->fontMetrics().height(), result_->heightForWidth(contentWidth));
    const int nextActionHeight = resultNextAction_->isHidden() ? 0
        : qMax(resultNextAction_->fontMetrics().height(), resultNextAction_->heightForWidth(contentWidth)) + 10;
    const int retryHeight = retry_->isHidden() ? 0 : retry_->sizeHint().height() + 10;
    const int diagToggleHeight = resultDiagnosticToggle_->isHidden() ? 0 : resultDiagnosticToggle_->sizeHint().height() + 10;
    const int diagDetailHeight = resultDiagnosticDetail_->isHidden() ? 0
        : qMax(resultDiagnosticDetail_->fontMetrics().height(), resultDiagnosticDetail_->heightForWidth(contentWidth)) + 10;
    const int contentHeight = summaryHeight + resultHeight + nextActionHeight + qMax(retryHeight, diagToggleHeight) + diagDetailHeight + 24;
    const auto* strip = stepLabels_[0]->parentWidget();
    const int chromeHeight = margins.top() + margins.bottom() + (strip->isHidden() ? 0 : strip->sizeHint().height())
        + finish_->sizeHint().height() + 2 * layout()->spacing();
    const int targetHeight = qBound(qMin(200, availableHeight), contentHeight + chromeHeight, qMin(420, availableHeight));
    steps_->updateGeometry();
    layout()->invalidate();
    layout()->activate();
    resize(targetWidth, targetHeight);
}

void AccountDialog::setCredentialSources(const QList<AccountRecord>& accounts) {
    credentialSources_ = accounts;
    updateCredentialSources(true);
    if (!existingChartAccounts_) return;
    clearLayoutSynchronously(existingChartAccounts_);
    for (const auto& account : accounts) {
        if ((account.provider != "toss" && account.provider != "kiwoom") || account.environment != "live"
            || account.market != "domestic_equity" || account.id.isEmpty()) continue;
        if (existingChartAccounts_->count() == 0)
            existingChartAccounts_->addWidget(new QLabel(tr("이미 연결한 증권 계좌"), this));
        const auto label = AccountModel::provider(account.provider)->label;
        const auto alias = account.alias.isEmpty() || account.alias == label
            ? label : tr("%1 · %2").arg(label, account.alias);
        auto* button = new ExistingBrokerButton(alias, this);
        button->setAccessibleName(tr("%1 계좌로 차트 보기").arg(alias));
        button->setObjectName("existingChartConnection_" + account.id);
        connect(button, &QPushButton::clicked, this, [this, id = account.id] { emit existingChartConnectionRequested(id); });
        existingChartAccounts_->addWidget(button);
    }
}

void AccountDialog::setSharedCredentialUsers(const QList<AccountRecord>& accounts) {
    if (accounts.size() <= 1) return;
    QStringList affected;
    for (const auto& account : accounts) affected.append(tr("%1 · %2").arg(account.alias, choiceLabel(account.market)));
    sharedCredentialHint_->setText(tr("API 키 변경은 다음 연결 모두에 적용됩니다.\n%1").arg(affected.join('\n')));
    sharedCredentialHint_->show();
}

void AccountDialog::updateEnvironments() {
    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    if (!provider) return;
    const auto previous = environment_->currentData().toString();
    {
        const QSignalBlocker block(environment_);
        fillChoices(environment_, provider->environments); // Live (Solana mainnet) only since 2026-10-21.
        environment_->setCurrentIndex(qMax(0, environment_->findData(previous)));
    }
    updateCredentialSources();
    updateMarketForm();
}

void AccountDialog::updateMarketForm() {
    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    if (!provider) return;
    const bool phantom = provider->id == "phantom";
    const bool perps = phantom && market_->currentData() == "hyperliquid_perps";
    currency_->setEnabled(!replacing_ && !perps);
    updatePermissionAndIssuance();
    if (!phantom) return;
    const auto previous = currency_->currentData().toString();
    {
        const QSignalBlocker block(currency_);
        fillChoices(currency_, perps ? QStringList{"USDC"} : provider->currencies);
        currency_->setCurrentIndex(qMax(0, currency_->findData(previous)));
    }
    if (auto* address = inputs_.value("address")) {
        const QString labelText = perps ? tr("조회용 Ethereum 주소") : tr("조회용 Solana 주소");
        if (auto* label = fieldLabels_.value("address")) label->setText(labelText);
        address->setAccessibleName(labelText);
        address->setPlaceholderText(perps ? tr("0x로 시작하는 40자리 hex 주소") : tr("조회할 Solana 지갑 주소"));
    }
    status_->setText(perps
        ? tr("Hyperliquid 무기한 선물 잔고·포지션을 조회할 Ethereum 주소를 입력하세요. 0x와 40자리 hex 주소가 필요합니다. 개인키·시드 문구·서명은 받지 않습니다.")
        : tr("조회할 Solana 지갑 주소를 입력하세요. 개인키·시드 문구는 입력하지 않습니다."));
    updateSubmitState();
}

QString AccountDialog::okxRegionForSubmission() const {
    if (OkxRegionSelectionEnabled) return region_->currentData().toString();
    return replacing_ ? replacementRegion_ : QStringLiteral("global");
}

void AccountDialog::updateCredentialSources(bool preserveDraft) {
    if (!credentialSource_ || !trimNotice_ || !submit_) return;
    const auto previous = credentialSource_->currentData().toString();
    const bool allowed = !replacing_ && provider_->currentData() == "binance" && environment_->currentData() == "live";
    {
        const QSignalBlocker block(credentialSource_);
        credentialSource_->clear();
        credentialSource_->addItem(tr("새 API Key·Secret 입력"), QString{});
        if (allowed && persistentAvailable_) {
            // One shared key can back at most one registration per market.
            // Do not offer a choice that the vault would reject as a duplicate.
            QSet<QString> linked;
            const auto market = market_->currentData().toString();
            for (const auto& account : credentialSources_) {
                if (account.provider == "binance" && account.environment == "live" &&
                    account.market == market && !account.credentialRef.isEmpty())
                    linked.insert(account.credentialRef);
            }
            for (const auto& source : credentialSources_) {
                if (source.provider != "binance" || source.environment != "live" || source.market == market ||
                    (source.market != "spot" && source.market != "usdm_futures") || source.id.isEmpty() ||
                    linked.contains(source.credentialRef))
                    continue;
                credentialSource_->addItem(tr("저장된 키 사용 · %1 · %2").arg(source.alias, choiceLabel(source.market)),
                                           source.id);
            }
        }
        credentialSource_->setCurrentIndex(qMax(0, credentialSource_->findData(previous)));
    }
    const bool showSources = allowed && credentialSource_->count() > 1;
    credentialSourceRow_->setVisible(showSources);
    // An inline unlock only adds choices. Never replace the user's pending
    // key unless they actually switch credential source, market or service.
    if (!preserveDraft || !previous.isEmpty() || !credentialSource_->currentData().toString().isEmpty())
        updateCredentialSourceSelection();
}

void AccountDialog::updateCredentialSourceSelection() {
    if (!credentialsWidget_ || !trimNotice_) return;
    const auto sourceId = credentialSource_->currentData().toString();
    const bool shared = !sourceId.isEmpty();
    clearSensitiveInputs();
    clearFieldErrors();
    credentialsWidget_->setVisible(!shared);
    if (shared) {
        sharedCredentialHint_->setText(tr("같은 계좌 아래 시장을 추가합니다. 잔고는 시장별로 조회합니다."));
    } else if (!replacing_) {
        sharedCredentialHint_->clear();
    }
    sharedCredentialHint_->setVisible(!sharedCredentialHint_->text().isEmpty());
    updateVaultNotice();
    updateSubmitState();
}

void AccountDialog::setError(const QString& message) {
    submitting_ = false;
    bool clearedSensitive = false;
    {
        const QScopedValueRollback clearing(clearingInputs_, true);
        for (auto* reveal : std::as_const(reveals_)) reveal->conceal();
        // Public addresses may be retried. Cancellation, lock and service changes
        // still clear every field, including the address and its undo history.
        if (const auto* spec = AccountModel::provider(provider_->currentData().toString())) {
            for (const auto& field : spec->fields) {
                auto* input = inputs_.value(field.key);
                if (!field.secret || !input) continue;
                clearedSensitive |= !input->text().isEmpty();
                input->setText({});
            }
        }
        trimNotice_->hide();
    }
    clearFieldErrors();
    error_->setText(!message.isEmpty() && clearedSensitive
        ? message + tr("\n보안을 위해 인증정보 입력란을 비웠어요. 키를 다시 입력해 주세요.") : message);
    error_->setProperty("sizeError", false);
    error_->setVisible(!error_->text().isEmpty());
    if (back_) back_->setEnabled(true);
    updateSubmitState();
    if (steps_->currentIndex() == 1 && !message.isEmpty()) {
        if (formScroll_ && error_->isVisible()) formScroll_->ensureWidgetVisible(error_, 0, 24);
        focusFirstStepOneField();
    }
}

void AccountDialog::clearSensitiveInputs() {
    const QScopedValueRollback clearing(clearingInputs_, true);
    ++credentialGeneration_;
    keyPicker_.cancel();
    for (auto* reveal : std::as_const(reveals_))
        reveal->conceal();
    if (trimNotice_)
        trimNotice_->hide();
    for (auto* input : std::as_const(inputs_)) {
        input->setEchoMode(QLineEdit::Password);
        input->setText(QString()); // setText also discards QLineEdit undo/redo history.
    }
}

void AccountDialog::done(int result) {
    submitting_ = false;
    if (resultPortfolio_)
        disconnect(resultPortfolio_, nullptr, this, nullptr);
    resultPortfolio_.clear();
    resultConnectionId_.clear();
    resultHasAssets_ = false;
    clearConnectionResult();
    clearLayoutSynchronously(existingChartAccounts_);
    clearSensitiveInputs();
    clearFieldErrors();
    error_->clear();
    alias_->setText({});
    selectedService_->clear();
    credentialSources_.clear();
    { const QSignalBlocker block(credentialSource_); credentialSource_->clear(); }
    sharedCredentialHint_->clear();
    QDialog::done(result);
}

void AccountDialog::refreshGuide() {
    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    if (!provider) return;
    const QString guideText = !provider->issuanceUrl.isEmpty() ? tr("%1 연결 가이드 ↗").arg(provider->label)
                             : provider->keyless ? tr("%1 주소 복사 가이드 ↗").arg(provider->label) : tr("키 만드는 법 ↗");
    issueKey_->setVisible(issuanceToggle_->isChecked() && !provider->issuanceUrl.isEmpty());
    issueKey_->setAccessibleName(tr("%1 공식 사이트에서 키 발급").arg(provider->label));
    guide_->setText(themeStyle(QStringLiteral("<a href=\"%1\" style=\"color:${accentText}\">%2</a>"))
        .arg(provider->guideUrl.toHtmlEscaped(), guideText.toHtmlEscaped()));
}

void AccountDialog::updatePermissionAndIssuance() {
    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    if (!provider) return;
    const QString market = market_ ? market_->currentData().toString() : QString{};
    if (permissionNotice_)
        permissionNotice_->setText(providerPermissionNotice(provider->id, market));
    const QString stepsText = providerIssuanceSteps(provider->id, market);
    if (issuanceDetails_) {
        issuanceDetails_->setText(stepsText);
        issuanceDetails_->setVisible(issuanceToggle_ && issuanceToggle_->isChecked() && !stepsText.isEmpty());
    }
    if (issuanceToggle_) {
        issuanceToggle_->setVisible(!stepsText.isEmpty());
        const bool open = issuanceToggle_->isChecked();
        if (provider->keyless) {
            issuanceToggle_->setText(open ? tr("주소 복사 방법 접기 ▴") : tr("주소 복사 방법 ▾"));
            issuanceToggle_->setAccessibleName(open ? tr("주소 복사 방법 접기") : tr("주소 복사 방법 펼치기"));
        } else {
            issuanceToggle_->setText(open ? tr("발급 방법 접기 ▴") : tr("발급 방법 ▾"));
            issuanceToggle_->setAccessibleName(open ? tr("키 발급 방법 접기") : tr("키 발급 방법 펼치기"));
        }
    }
}

void AccountDialog::updateOptionalToggleText() {
    if (!optionalToggle_ || !optionalSection_) return;
    const bool hasOptionalCredential = optionalFieldsLayout_ && optionalFieldsLayout_->count() > 0;
    const bool hasAnyOptional = !replacing_ || hasOptionalCredential;
    optionalToggle_->setVisible(hasAnyOptional);
    if (!hasAnyOptional) {
        const QSignalBlocker block(optionalToggle_);
        optionalToggle_->setChecked(false);
        optionalSection_->hide();
        return;
    }
    const bool open = optionalToggle_->isChecked();
    if (hasOptionalCredential) {
        optionalToggle_->setText(open
            ? tr("선택 사항 접기 ▴")
            : (replacing_ ? tr("선택 사항 (일치 확인용 계좌번호) ▾")
                          : tr("선택 사항 (계좌 별칭·일치 확인용 계좌번호) ▾")));
    } else {
        optionalToggle_->setText(open ? tr("선택 사항 접기 ▴") : tr("선택 사항 (계좌 별칭) ▾"));
    }
    optionalToggle_->setAccessibleName(open ? tr("선택 사항 접기") : tr("선택 사항 펼치기"));
}

bool AccountDialog::importKiwoomKeyFiles(const QStringList& paths) {
    if (clearingInputs_ || submitting_ || provider_->currentData() != "kiwoom" || !inputs_.contains("app_key") ||
        !inputs_.contains("app_secret"))
        return false;
    const auto rejectImport = [this](const QString& message) {
        error_->setText(message);
        error_->show();
        return false;
    };
    if (paths.size() != 2)
        return rejectImport(tr("App Key 파일과 App Secret 파일을 하나씩 함께 선택하세요."));

    // Kiwoom downloads <account>_appkey.txt and <account>_appsecret.txt.
    // Browsers can append a copy number before the extension.
    static const QRegularExpression namePattern(QStringLiteral(R"(^(.+)_(appkey|appsecret)(?:\s*\(\d+\))?\.txt$)"),
                                                QRegularExpression::CaseInsensitiveOption);
    QString account;
    CredentialSet values;
    for (const auto& path : paths) {
        const QFileInfo info(path);
        const auto match = namePattern.match(info.fileName());
        if (!match.hasMatch())
            return rejectImport(tr("키움에서 받은 계좌번호_appkey.txt와 계좌번호_appsecret.txt를 선택하세요."));
        if (!account.isEmpty() && account != match.captured(1))
            return rejectImport(tr("두 파일의 계좌가 다릅니다. 같은 계좌에서 발급한 두 파일을 선택하세요."));
        account = match.captured(1);
        const QString field = match.captured(2).compare("appkey", Qt::CaseInsensitive) == 0 ? "app_key" : "app_secret";
        if (values.contains(field))
            return rejectImport(tr("같은 종류의 파일이 두 개입니다. App Key와 App Secret을 하나씩 선택하세요."));
        QFile file(path);
        if (!info.isFile() || !file.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
            return rejectImport(tr("선택한 파일을 읽을 수 없습니다. 파일의 위치와 읽기 권한을 확인하세요."));
        const auto size = file.size();
        if (size <= 0 || size > CredentialByteLimit + 32)
            return rejectImport(tr("키 파일을 읽을 수 없거나 허용 크기를 초과했습니다."));
        try {
            SecureBuffer raw(static_cast<std::size_t>(size));
            auto* data = reinterpret_cast<char*>(raw.data());
            if (file.read(data, size) != size || !file.atEnd() || file.error() != QFile::NoError)
                return rejectImport(tr("키 파일을 끝까지 읽을 수 없습니다."));
            QByteArrayView value(data, size);
            if (value.startsWith("\xef\xbb\xbf")) value = value.sliced(3);
            value = value.trimmed();
            if (value.isEmpty() || value.size() > CredentialByteLimit ||
                std::any_of(value.begin(), value.end(), [](unsigned char ch) { return ch < 0x21 || ch > 0x7e; }))
                return rejectImport(tr("키 파일에 한 줄의 키 값이 필요합니다. 키움에서 받은 원본 파일을 확인하세요."));
            values.emplace(field, SecureBuffer(value.data(), static_cast<std::size_t>(value.size())));
        } catch (const std::exception&) {
            return rejectImport(tr("키 파일을 읽을 보호 메모리를 확보할 수 없습니다."));
        }
    }
    // Notifying the first field's observers may itself close or lock the form.
    const QPointer<AccountDialog> owner(this);
    const auto generation = credentialGeneration_;
    // Leave both existing fields intact until both files have passed validation.
    for (auto* reveal : std::as_const(reveals_)) reveal->conceal();
    for (const auto& [field, value] : values) {
        auto* edit = inputs_.value(field);
        edit->setText(QString::fromLatin1(reinterpret_cast<const char*>(value.data()), value.size()));
        if (!owner || generation != credentialGeneration_)
            return false;
        validateField(field, false);
        if (!owner || generation != credentialGeneration_)
            return false;
    }
    error_->clear();
    error_->hide();
    status_->setText(tr("키 파일 2개를 불러왔습니다. 저장을 누르면 금고에 보관하고 연결을 확인합니다."));
    return true;
}

void AccountDialog::rebuildProvider() {
    const QScopedValueRollback resetting(resettingForm_, true);
    submitting_ = false;
    submitAttempted_ = false;
    clearSensitiveInputs();
    inputs_.clear();
    fieldLabels_.clear();
    fieldErrors_.clear();
    fieldOrder_.clear();
    required_.clear();
    touchedFields_.clear();
    reveals_.clear();
    importKiwoomButton_ = nullptr;
    clearLayoutSynchronously(credentialsLayout_);
    clearLayoutSynchronously(optionalFieldsLayout_);
    {
        const QSignalBlocker block(credentialSource_);
        credentialSource_->setCurrentIndex(0);
    }

    if (issuanceToggle_) {
        const QSignalBlocker block(issuanceToggle_);
        issuanceToggle_->setChecked(false);
    }
    if (issuanceDetails_) issuanceDetails_->hide();
    if (optionalToggle_) {
        const QSignalBlocker block(optionalToggle_);
        optionalToggle_->setChecked(false);
    }
    if (optionalSection_) optionalSection_->hide();
    if (addressFeedback_) {
        addressFeedback_->clear();
        addressFeedback_->hide();
    }
    if (switchAddressMarket_) switchAddressMarket_->hide();
    if (regionError_) {
        regionError_->clear();
        regionError_->hide();
    }
    setErrorVisual(region_, false);

    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    if (!provider) {
        updateSubmitState();
        return;
    }
    {
        const QSignalBlocker block(market_);
        fillChoices(market_, provider->markets);
    }
    if (marketRow_) marketRow_->setVisible(provider->markets.size() > 1);
    updateEnvironments();
    fillChoices(currency_, provider->currencies);
    region_->setCurrentIndex(OkxRegionSelectionEnabled ? 0 : region_->findData("global"));
    const bool showRegion = provider->id == "okx" && OkxRegionSelectionEnabled;
    if (regionRow_) regionRow_->setVisible(showRegion);
    region_->setVisible(showRegion);
    refreshGuide();
    updatePermissionAndIssuance();
    if (!replacing_) alias_->setPlaceholderText(provider->label);

    if (provider->id == "kiwoom") {
        auto* import = new QPushButton(tr("키 파일 2개 불러오기"), credentialsWidget_);
        import->setObjectName("importKiwoomKeyFiles");
        import->setAutoDefault(false);
        applyCompactButton(import);
        importKiwoomButton_ = import;
        credentialsLayout_->addWidget(import, 0, Qt::AlignLeft);
        connect(import, &QPushButton::clicked, this, [this] {
            if (clearingInputs_ || submitting_ || !isVisible()) return;
            keyPicker_.open(this, tr("키움 App Key와 App Secret 파일 선택"), tr("키움 키 파일 (*.txt);;모든 파일 (*)"),
                            QFileDialog::ExistingFiles, [this](const QStringList& paths) { importKiwoomKeyFiles(paths); },
                            QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
        });
    }

    for (const auto& field : provider->fields) {
        const bool isPhantomAddress = provider->id == "phantom" && field.key == "address";
        const bool isRequiredInput = field.required || isPhantomAddress;
        QWidget* hostWidget = isRequiredInput ? credentialsWidget_ : optionalFieldsWidget_;
        QVBoxLayout* hostLayout = isRequiredInput ? credentialsLayout_ : optionalFieldsLayout_;

        auto* fieldBlock = new QWidget(hostWidget);
        auto* blockLayout = new QVBoxLayout(fieldBlock);
        blockLayout->setContentsMargins(0, 0, 0, 0);
        blockLayout->setSpacing(4);

        auto* row = new QWidget(fieldBlock);
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        auto* edit = new QLineEdit(row);
        edit->setObjectName("credential_" + field.key);
        applyCompactInput(edit);
        edit->setEchoMode(QLineEdit::Password);
        edit->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhNoPredictiveText | Qt::ImhNoAutoUppercase);
        // Keep an over-limit sentinel; never silently save a truncated valid prefix.
        edit->setMaxLength(CredentialByteLimit + 1);
        const QString placeholder = credentialPlaceholder(provider->id, field.key);
        if (!placeholder.isEmpty()) edit->setPlaceholderText(placeholder);

        QString fieldLabelText = field.label;
        if (provider->id == "kiwoom" && field.key == "account_number")
            fieldLabelText = tr("일치 확인용 계좌번호");
        const QString visibleLabel = isRequiredInput ? fieldLabelText : fieldLabelText + tr(" (선택)");
        auto* topLabel = makeTopFieldLabel(visibleLabel, edit, fieldBlock);
        edit->setAccessibleName(visibleLabel);

        // Install eventFilter on every credential field for blur validation;
        // paste-trimming applies only when keefiTrimWhiteSpace is true.
        edit->installEventFilter(this);
        if (trimsCredentialField(field.key)) {
            edit->setProperty("keefiTrimWhiteSpace", true);
            connect(edit, &QLineEdit::editingFinished, this, [this, edit] { normalizeCredential(edit); });
        }

        rowLayout->addWidget(edit, 1);
        auto* reveal = new PressRevealButton(edit, row);
        reveal->setObjectName("reveal_" + field.key);
        reveal->setProperty("secretReveal", true);
        reveal->setToolTip(tr("누르는 동안 입력값 표시"));
        reveal->setInlineEye();
        reveals_.append(reveal);

        auto* inlineError = makeInlineErrorLabel(QStringLiteral("fieldError_") + field.key, fieldBlock);
        blockLayout->addWidget(topLabel);
        blockLayout->addWidget(row);
        blockLayout->addWidget(inlineError);
        hostLayout->addWidget(fieldBlock);

        inputs_.insert(field.key, edit);
        fieldLabels_.insert(field.key, topLabel);
        fieldErrors_.insert(field.key, inlineError);
        if (field.required) required_.append(field.key);

        const QString key = field.key;
        connect(edit, &QLineEdit::textChanged, this, [this, key] {
            if (clearingInputs_ || resettingForm_) return;
            const auto* fieldEdit = inputs_.value(key);
            if (!fieldEdit) return;
            const bool overLimit = exceedsSecretByteLimit(fieldEdit->text(), CredentialByteLimit);
            const auto* errLabel = fieldErrors_.value(key);
            const bool alreadyShown = (errLabel && errLabel->isVisible())
                || (key == "address" && addressFeedback_ && addressFeedback_->property("tone").toString() == "error");
            if (overLimit) {
                validateField(key, true);
            } else if (alreadyShown || touchedFields_.contains(key)) {
                // Clear immediately as soon as the user corrects the value.
                if (fieldValidationError(key).isEmpty()) validateField(key, false);
                else if (alreadyShown) validateField(key, true);
            }
            updateSubmitState();
        });
    }

    // Preserve exact visual top-to-bottom order (required fields first, then optional).
    for (const auto& field : provider->fields)
        if (field.required || (provider->id == "phantom" && field.key == "address"))
            fieldOrder_.append(field.key);
    for (const auto& field : provider->fields)
        if (!field.required && !(provider->id == "phantom" && field.key == "address"))
            fieldOrder_.append(field.key);

    if (optionalFieldsWidget_)
        optionalFieldsWidget_->setVisible(optionalFieldsLayout_->count() > 0);
    updateOptionalToggleText();

    static const QHash<QString, QString> hints{
        {"binance", tr("HMAC API Key·Secret을 입력하세요.")},
        {"upbit", tr("자산 조회 권한이 있는 API 키를 입력하세요.")},
        {"bithumb", tr("자산 조회 권한이 있는 API 키를 입력하세요.")},
        {"okx", OkxRegionSelectionEnabled
            ? tr("계정 등록 지역을 선택하세요. Passphrase의 앞뒤 공백은 그대로 사용합니다.")
            : tr("현재 OKX 신규 연결은 Global 등록 계정만 지원합니다. Passphrase의 앞뒤 공백은 그대로 사용합니다.")},
        {"toss", tr("공식 IP 허용 설정을 확인하세요.")},
        {"kiwoom", tr("공식 IP 허용 설정을 확인하세요. 선택 계좌번호는 일치 확인용이며 다른 계좌를 지정하지 않습니다. 계좌 비밀번호는 받지 않습니다.")},
        {"phantom", tr("조회할 Solana 지갑 주소를 입력하세요. 개인키·시드 문구는 입력하지 않습니다.")},
        {"jupiter", tr("현재 버전에서는 이 연결의 자산 조회를 지원하지 않습니다.")}
    };
    status_->setText(hints.value(provider->id));

    error_->clear();
    error_->hide();
    updateCredentialSources();
    updateMarketForm();
    updateVaultNotice();
    updateSubmitState();
}

QString AccountDialog::fieldValidationError(const QString& key) const {
    if (credentialSource_ && !credentialSource_->currentData().toString().isEmpty())
        return {};
    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    auto* edit = inputs_.value(key);
    if (!provider || !edit) return {};

    const QString text = edit->text();
    if (exceedsSecretByteLimit(text, CredentialByteLimit))
        return tr("UTF-8 8192바이트 이하로 입력해 주세요. 너무 긴 값은 저장할 수 없어요.");

    const bool trimmed = edit->property("keefiTrimWhiteSpace").toBool();
    const QString effective = trimmed ? trimUnicodeWhiteSpace(text) : text;
    if (containsControlCharacter(effective))
        return tr("줄바꿈이나 제어 문자는 넣을 수 없어요. 키 값을 다시 복사해 붙여넣어 주세요.");

    if (provider->id == "kiwoom" && key == "account_number" && !text.isEmpty()
        && (text.size() != 10 || !std::all_of(text.cbegin(), text.cend(), [](QChar c) { return c >= '0' && c <= '9'; })))
        return tr("하이픈 없이 10자리 숫자를 입력해 주세요. 앞자리 0은 그대로 둡니다.");
    if (provider->id == "phantom" && key == "address") {
        const bool solana = market_->currentData() == "solana";
        if (text.isEmpty())
            return solana
                ? tr("조회할 Solana 공개 주소를 입력해 주세요. 팬텀의 Solana 항목에서 주소를 복사하세요.")
                : tr("조회할 Ethereum 주소를 입력해 주세요. 팬텀의 Ethereum 항목에서 0x로 시작하는 주소를 복사하세요.");
        const auto detected = phantomAddressMarket(text);
        if (detected.isEmpty())
            return solana
                ? tr("Solana 공개 주소를 확인해 주세요. 팬텀의 Solana 항목에서 주소 전체를 복사하세요.")
                : tr("Ethereum 주소를 확인해 주세요. 팬텀의 Ethereum 항목에서 0x로 시작하는 주소 전체를 복사하세요.");
        if (detected != market_->currentData().toString())
            return solana
                ? tr("Ethereum 주소 형식이에요. Solana 현물은 팬텀의 Solana 주소로 조회해요.")
                : tr("Solana 주소 형식이에요. Hyperliquid 선물은 팬텀의 Ethereum 주소로 조회해요.");
        return {};
    }

    if (required_.contains(key) && effective.isEmpty()) {
        const QString label = fieldLabels_.contains(key) ? fieldLabels_.value(key)->text() : key;
        if (provider->id == "kiwoom" && (key == "app_key" || key == "app_secret"))
            return tr("%1를 입력해 주세요. 위 ‘키 파일 2개 불러오기’로 두 파일을 한 번에 채울 수도 있어요.").arg(label);
        if (provider->id == "okx" && key == "passphrase")
            return tr("Passphrase를 입력해 주세요. OKX에서 키를 만들 때 설정한 값을 앞뒤 공백까지 그대로 입력하세요.");
        return tr("%1를 입력해 주세요. 공식 사이트에서 발급한 값을 붙여넣으세요.").arg(label);
    }

    return {};
}

bool AccountDialog::validateField(const QString& key, bool showError) {
    auto* edit = inputs_.value(key);
    auto* errLabel = fieldErrors_.value(key);
    if (!edit || !errLabel) return true;

    const QString message = fieldValidationError(key);
    const bool valid = message.isEmpty();
    const bool phantomAddress = provider_->currentData() == "phantom" && key == "address";

    if (valid) {
        errLabel->clear();
        errLabel->hide();
        setErrorVisual(edit, false);
        if (!phantomAddress) edit->setAccessibleDescription(QString{});
        return true;
    }

    if (!showError) return false;

    setErrorVisual(edit, true);
    // For Phantom non-empty format/wrong-market errors, phantomAddressFeedback shows the
    // message right beneath the field to avoid duplicating two identical error lines.
    const bool delegatedToAddressFeedback = phantomAddress && !edit->text().isEmpty()
        && !exceedsSecretByteLimit(edit->text(), CredentialByteLimit)
        && !containsControlCharacter(edit->text());
    if (delegatedToAddressFeedback) {
        errLabel->clear();
        errLabel->hide();
    } else {
        errLabel->setText(message);
        errLabel->show();
    }
    edit->setAccessibleDescription(message);
    return false;
}

void AccountDialog::clearFieldErrors() {
    touchedFields_.clear();
    submitAttempted_ = false;
    for (auto it = inputs_.cbegin(); it != inputs_.cend(); ++it) {
        setErrorVisual(it.value(), false);
        if (it.key() != "address") it.value()->setAccessibleDescription(QString{});
    }
    for (auto* errLabel : std::as_const(fieldErrors_)) {
        errLabel->clear();
        errLabel->hide();
    }
    if (region_) setErrorVisual(region_, false);
    if (regionError_) {
        regionError_->clear();
        regionError_->hide();
    }
    if (addressFeedback_) {
        setToneProperty(addressFeedback_, QString{});
        if (provider_->currentData() != "phantom" || !inputs_.contains("address") || inputs_.value("address")->text().isEmpty()) {
            addressFeedback_->clear();
            addressFeedback_->hide();
        }
    }
}

bool AccountDialog::updatePhantomAddressFeedback() {
    const bool phantom = provider_->currentData() == "phantom";
    auto* field = phantom ? inputs_.value("address") : nullptr;
    const QString address = field ? field->text() : QString{};
    const auto detected = phantomAddressMarket(address);
    const bool matches = !detected.isEmpty() && detected == market_->currentData().toString();
    const bool canSwitch = !detected.isEmpty() && !matches && !replacing_;
    const bool showInvalidWarning = touchedFields_.contains(QStringLiteral("address")) || submitAttempted_;

    QString message;
    QString tone;
    if (!address.isEmpty()) {
        const bool solana = market_->currentData() == "solana";
        if (matches) {
            message = solana
                ? tr("Solana 공개 주소 형식이 맞아요.")
                : tr("Ethereum 주소 형식이 맞아요. Hyperliquid 조회에 사용할 수 있어요.");
            setErrorVisual(field, false);
        } else if (!detected.isEmpty()) {
            // Recognize a complete valid address of the other network immediately so
            // the user can switch markets in one click without premature typing noise.
            message = solana
                ? tr("Ethereum 주소 형식이에요. Solana 현물은 팬텀의 Solana 주소로 조회해요.")
                : tr("Solana 주소 형식이에요. Hyperliquid 선물은 팬텀의 Ethereum 주소로 조회해요.");
            if (showInvalidWarning) {
                tone = QStringLiteral("error");
                setErrorVisual(field, true);
            }
        } else if (showInvalidWarning) {
            // Never warn from the first character; wait until blur or submit.
            message = solana
                ? tr("Solana 공개 주소를 확인해 주세요. 팬텀의 Solana 항목에서 주소 전체를 복사하세요.")
                : tr("Ethereum 주소를 확인해 주세요. 팬텀의 Ethereum 항목에서 0x로 시작하는 주소 전체를 복사하세요.");
            tone = QStringLiteral("error");
            setErrorVisual(field, true);
        }
    }
    setToneProperty(addressFeedback_, tone);
    addressFeedback_->setText(message);
    addressFeedback_->setVisible(!message.isEmpty());
    if (field && !message.isEmpty()) field->setAccessibleDescription(message);
    else if (field && !fieldErrors_.value("address")->isVisible()) field->setAccessibleDescription(QString{});
    if (canSwitch)
        switchAddressMarket_->setText(detected == "solana" ? tr("Solana 현물로 전환") : tr("Hyperliquid 선물로 전환"));
    switchAddressMarket_->setVisible(canSwitch);
    return !phantom || matches;
}

bool AccountDialog::canAttemptSubmit(bool* oversizedOut) const {
    const auto* provider = AccountModel::provider(provider_->currentData().toString());
    bool allowed = provider && AccountModel::allowsNewConnection(provider->id)
        && (!stockChartOrigin_ || provider->id == "toss" || provider->id == "kiwoom")
        && (!provider->keyless || !provider->fields.isEmpty());
    if (provider && provider->id == "phantom")
        allowed = allowed && inputs_.contains("address") && fieldValidationError("address").isEmpty();
    if (provider && provider->id == "okx" && replacing_) {
        const auto region = okxRegionForSubmission();
        allowed = allowed && (region == "global" || region == "us" || region == "eea");
    }
    bool oversized = false;
    if (credentialSource_->currentData().toString().isEmpty()) {
        for (auto* input : std::as_const(inputs_)) {
            oversized = oversized || exceedsSecretByteLimit(input->text(), CredentialByteLimit);
            if (input->property("keefiTrimWhiteSpace").toBool() && !input->text().isEmpty()
                && trimUnicodeWhiteSpace(input->text()).isEmpty()) allowed = false;
        }
    }
    if (oversizedOut) *oversizedOut = oversized;
    return !submitting_ && allowed && persistentAvailable_ && !oversized;
}

void AccountDialog::updateSubmitState() {
    if (!submit_) return;
    updatePhantomAddressFeedback();
    bool oversized = false;
    const bool enabled = canAttemptSubmit(&oversized);
    if (oversized) {
        error_->setText(tr("인증정보는 항목마다 UTF-8 8192바이트 이하여야 합니다. 너무 긴 입력은 저장하지 않습니다."));
        error_->setProperty("sizeError", true);
        error_->show();
    } else if (error_->property("sizeError").toBool()) {
        error_->clear();
        error_->setProperty("sizeError", false);
        error_->hide();
    }
    setActionProgress(submit_, submitting_, replacing_ ? tr("변경 저장") : tr("저장하고 연결"), tr("저장 중…"));
    updateVaultNotice();
    submit_->setEnabled(enabled && steps_->currentIndex() == 1);
}

bool AccountDialog::validateDraft() {

    const QString sourceAccountId = credentialSource_->currentData().toString();
    if (sourceAccountId.isEmpty()) {
        // Normalize trimmed fields before validation so screen and saved values always match.
        for (auto* input : std::as_const(inputs_))
            normalizeCredential(input);
    }

    submitAttempted_ = true;
    QWidget* firstErrorWidget = nullptr;

    if (provider_->currentData() == "okx" && OkxRegionSelectionEnabled && okxRegionForSubmission().isEmpty()) {
        setErrorVisual(region_, true);
        regionError_->setText(tr("OKX 계정 등록 지역을 선택해 주세요."));
        regionError_->show();
        firstErrorWidget = region_;
    }

    if (sourceAccountId.isEmpty()) {
        for (const auto& key : std::as_const(fieldOrder_)) {
            touchedFields_.insert(key);
            const bool ok = validateField(key, true);
            if (!ok && !firstErrorWidget)
                firstErrorWidget = inputs_.value(key);
        }
        updatePhantomAddressFeedback();
    }

    if (firstErrorWidget) {
        if (optionalSection_ && optionalSection_->isAncestorOf(firstErrorWidget) && optionalToggle_ && !optionalToggle_->isChecked())
            optionalToggle_->setChecked(true);
        if (formScroll_) formScroll_->ensureWidgetVisible(firstErrorWidget, 0, 48);
        firstErrorWidget->setFocus(Qt::OtherFocusReason);
        updateSubmitState();
        return false;
    }
    return true;
}

void AccountDialog::handleSubmit() {
    if (submitting_ || steps_->currentIndex() != 1 || !canAttemptSubmit() || !validateDraft())
        return;
    const QString sourceAccountId = credentialSource_->currentData().toString();
    error_->clear();
    error_->hide();
    error_->setProperty("sizeError", false);

    AccountDraft draft;
    draft.provider = provider_->currentData().toString();
    // An empty alias takes the service's name.
    draft.alias = alias_->text().trimmed().isEmpty() ? provider_->currentText() : alias_->text().trimmed();
    draft.environment = environment_->currentData().toString();
    draft.market = market_->currentData().toString();
    draft.currency = draft.provider == "phantom" && draft.market == "hyperliquid_perps"
        ? QStringLiteral("USDC") : currency_->currentData().toString();
    draft.region = draft.provider == "okx" ? okxRegionForSubmission() : QString{};
    draft.sourceAccountId = sourceAccountId;
    if (draft.sourceAccountId.isEmpty()) {
        for (auto it = inputs_.cbegin(); it != inputs_.cend(); ++it)
            draft.credentials.insert(it.key(), it.value()->text());
    }

    submitting_ = true;
    if (back_) back_->setEnabled(false);
    setActionProgress(submit_, true, {}, tr("저장 중…"));

    emit submitted(draft);
    draft.credentials.clear();
}

void AccountDialog::normalizeCredential(QLineEdit* edit) {
    if (!edit || !edit->property("keefiTrimWhiteSpace").toBool())
        return;
    const QString trimmed = trimUnicodeWhiteSpace(edit->text());
    if (trimmed.size() == edit->text().size())
        return;
    edit->setText(trimmed);
    trimNotice_->setText(tr("앞뒤 공백을 제거했습니다."));
    trimNotice_->show();
}

// Trims the whole candidate (current text with the selection replaced by the
// clipboard), never only the pasted fragment, so interior characters stay exact.
bool AccountDialog::pasteTrimmed(QLineEdit* edit) {
    if (edit->isReadOnly())
        return false;
    const QString text = edit->text();
    const int start = edit->hasSelectedText() ? edit->selectionStart() : edit->cursorPosition();
    const int length = edit->hasSelectedText() ? edit->selectionLength() : 0;
    const QString inserted = QGuiApplication::clipboard()->text();
    const QString candidate = text.left(start) + inserted + text.mid(start + length);
    const QString trimmed = trimUnicodeWhiteSpace(candidate);
    edit->setText(trimmed);
    const qsizetype leading = candidate.indexOf(trimmed.isEmpty() ? candidate : trimmed);
    edit->setCursorPosition(int(qBound<qsizetype>(0, start + inserted.size() - qMax<qsizetype>(leading, 0), trimmed.size())));
    if (trimmed.size() != candidate.size()) {
        trimNotice_->setText(tr("앞뒤 공백을 제거했습니다."));
        trimNotice_->show();
    }
    return true;
}

bool AccountDialog::eventFilter(QObject* watched, QEvent* event) {
    // Keep hard input limits and invalid wallet addresses non-submittable.
    // A click on that disabled action still explains the first invalid field.
    if (watched == submit_ && event->type() == QEvent::MouseButtonPress &&
        static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton && !submit_->isEnabled() &&
        persistentAvailable_ && !submitting_ && steps_->currentIndex() == 1) {
        validateDraft();
        return true;
    }
    if (watched == region_ && event->type() == QEvent::FocusOut) {
        const auto reason = static_cast<QFocusEvent*>(event)->reason();
        if (OkxRegionSelectionEnabled && provider_->currentData() == "okx" && steps_->currentIndex() == 1
            && reason != Qt::ActiveWindowFocusReason && reason != Qt::PopupFocusReason
            && okxRegionForSubmission().isEmpty()) {
            setErrorVisual(region_, true);
            regionError_->setText(tr("OKX 계정 등록 지역을 선택해 주세요."));
            regionError_->show();
        }
        return QDialog::eventFilter(watched, event);
    }

    auto* edit = qobject_cast<QLineEdit*>(watched);
    if (!edit) return QDialog::eventFilter(watched, event);

    if (event->type() == QEvent::KeyPress && steps_->currentIndex() == 1 &&
        (static_cast<QKeyEvent*>(event)->key() == Qt::Key_Return || static_cast<QKeyEvent*>(event)->key() == Qt::Key_Enter)
        && !submit_->isEnabled()) {
        if (persistentAvailable_ && !submitting_)
            validateDraft();
        return true;
    }
    if (event->type() == QEvent::KeyPress && edit->property("keefiTrimWhiteSpace").toBool()
        && static_cast<QKeyEvent*>(event)->matches(QKeySequence::Paste) && pasteTrimmed(edit))
        return true;

    if (event->type() == QEvent::FocusOut && !clearingInputs_ && !resettingForm_ && !submitting_
        && steps_->currentIndex() == 1 && isVisible()) {
        const auto reason = static_cast<QFocusEvent*>(event)->reason();
        if (reason != Qt::ActiveWindowFocusReason && reason != Qt::PopupFocusReason) {
            QWidget* next = QApplication::focusWidget();
            const bool helperOrNav = next && (next == back_ || next == cancel_ || next == openVault_
                || next == issueKey_ || next == guide_ || next == issuanceToggle_
                || next == importKiwoomButton_ || next == switchAddressMarket_
                || next == market_ || next == credentialSource_
                || reveals_.contains(qobject_cast<PressRevealButton*>(next)));
            if (!helperOrNav) {
                if (edit->property("keefiTrimWhiteSpace").toBool())
                    normalizeCredential(edit);
                for (auto it = inputs_.cbegin(); it != inputs_.cend(); ++it) {
                    if (it.value() == edit) {
                        touchedFields_.insert(it.key());
                        validateField(it.key(), true);
                        if (it.key() == "address") updatePhantomAddressFeedback();
                        break;
                    }
                }
            }
        }
    }

    return QDialog::eventFilter(watched, event);
}

} // namespace keefi
