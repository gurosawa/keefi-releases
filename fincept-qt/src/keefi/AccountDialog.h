#pragma once

#include <QDialog>
#include <QMap>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <array>
#include "keefi/AccountModel.h"
#include "keefi/PrivateFilePicker.h"

class QComboBox;
class QFrame;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QVBoxLayout;
class QWidget;

namespace keefi {

class PressRevealButton;
class PortfolioController;

struct AccountDraft {
    QString provider;
    QString alias;
    QString environment;
    QString market;
    QString currency;
    QString region;
    QString sourceAccountId;
    QMap<QString, QString> credentials;
};

class AccountDialog final : public QDialog {
    Q_OBJECT
  public:
    explicit AccountDialog(bool persistentAvailable, QWidget* parent = nullptr);
    AccountDialog(bool persistentAvailable, QWidget* parent, bool stockChartOrigin);
    ~AccountDialog() override;
    void setReplacement(const AccountDraft& account);
    void setCredentialSources(const QList<AccountRecord>& accounts);
    void setSharedCredentialUsers(const QList<AccountRecord>& accounts);
    void setError(const QString& message);
    void clearSensitiveInputs();
    void setPersistentAvailable(bool available);
    void showConnectionResult(const QString& connectionId, PortfolioController*);
    bool importKiwoomKeyFiles(const QStringList& paths);

  signals:
    void submitted(const keefi::AccountDraft& draft);
    void vaultRequested();
    void connectionRequested(const QString&);
    void assetsRequested(const QString&);
    void chartReturnRequested(const QString& connectionId);
    void existingChartConnectionRequested(const QString& connectionId);

  protected:
    void done(int result) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    void rebuildProvider();
    void refreshGuide();
    void updatePermissionAndIssuance();
    void updateOptionalToggleText();
    void updateVaultNotice();
    void updateSubmitState();
    void updateEnvironments();
    void updateMarketForm();
    bool updatePhantomAddressFeedback();
    QString okxRegionForSubmission() const;
    void updateCredentialSources(bool preserveDraft = false);
    void updateCredentialSourceSelection();
    void normalizeCredential(QLineEdit* edit);
    bool pasteTrimmed(QLineEdit* edit);
    bool canAttemptSubmit(bool* oversizedOut = nullptr) const;
    QString fieldValidationError(const QString& key) const;
    bool validateField(const QString& key, bool showError);
    void clearFieldErrors();
    void focusFirstStepOneField();
    bool validateDraft();
    void handleSubmit();
    void showStep(int step);
    void chooseService(const QString& id);
    void refreshConnectionResult();
    void clearConnectionResult();
    void fitConnectionResult();
    void returnToChart();

    QStackedWidget* steps_ = nullptr;
    QVBoxLayout* existingChartAccounts_ = nullptr;
    QLabel* serviceVaultNotice_ = nullptr;
    std::array<QLabel*, 3> stepLabels_{};
    QScrollArea* formScroll_ = nullptr;
    QLabel* selectedService_ = nullptr;
    QWidget* resultSummary_ = nullptr;
    QLabel* resultSavedBadge_ = nullptr;
    QLabel* resultReadBadge_ = nullptr;
    QLabel* result_ = nullptr;
    QLabel* resultNextAction_ = nullptr;
    QPushButton* resultDiagnosticToggle_ = nullptr;
    QLabel* resultDiagnosticDetail_ = nullptr;
    QScrollArea* resultScroll_ = nullptr;
    QPushButton* back_ = nullptr;
    QPushButton* submit_ = nullptr;
    QPushButton* cancel_ = nullptr;
    QPushButton* finish_ = nullptr;
    QPushButton* retry_ = nullptr;
    QPointer<PortfolioController> resultPortfolio_;
    QString resultConnectionId_;
    QComboBox* provider_ = nullptr;
    QLineEdit* alias_ = nullptr;
    QWidget* environmentRow_ = nullptr;
    QComboBox* environment_ = nullptr;
    QWidget* regionRow_ = nullptr;
    QComboBox* region_ = nullptr;
    QLabel* regionLabel_ = nullptr;
    QLabel* regionError_ = nullptr;
    QWidget* marketRow_ = nullptr;
    QComboBox* market_ = nullptr;
    QWidget* currencyRow_ = nullptr;
    QComboBox* currency_ = nullptr;
    QWidget* credentialSourceRow_ = nullptr;
    QComboBox* credentialSource_ = nullptr;
    QLabel* credentialSourceLabel_ = nullptr;
    QLabel* sharedCredentialHint_ = nullptr;
    QFrame* vaultBanner_ = nullptr;
    QLabel* storageHint_ = nullptr;
    QPushButton* openVault_ = nullptr;
    QList<AccountRecord> credentialSources_;
    QWidget* credentialsWidget_ = nullptr;
    QVBoxLayout* credentialsLayout_ = nullptr;
    QPushButton* importKiwoomButton_ = nullptr;
    PrivateFilePicker keyPicker_;
    quint64 credentialGeneration_ = 0;
    QPushButton* optionalToggle_ = nullptr;
    QWidget* optionalSection_ = nullptr;
    QWidget* optionalFieldsWidget_ = nullptr;
    QVBoxLayout* optionalFieldsLayout_ = nullptr;
    QLabel* addressFeedback_ = nullptr;
    QPushButton* switchAddressMarket_ = nullptr;
    QMap<QString, QLineEdit*> inputs_;
    QMap<QString, QLabel*> fieldLabels_;
    QMap<QString, QLabel*> fieldErrors_;
    QStringList fieldOrder_;
    QStringList required_;
    QSet<QString> touchedFields_;
    QList<PressRevealButton*> reveals_;
    QLabel* trimNotice_ = nullptr;
    QLabel* guide_ = nullptr;
    QPushButton* issueKey_ = nullptr;
    QPushButton* issuanceToggle_ = nullptr;
    QLabel* permissionNotice_ = nullptr;
    QLabel* issuanceDetails_ = nullptr;
    QLabel* status_ = nullptr;
    QLabel* error_ = nullptr;
    bool persistentAvailable_ = false;
    bool replacing_ = false;
    bool stockChartOrigin_ = false;
    bool chartReturnQueued_ = false;
    bool chartReturnSent_ = false;
    bool submitAttempted_ = false;
    bool submitting_ = false;
    bool clearingInputs_ = false;
    bool resettingForm_ = false;
    QString replacementRegion_;
    bool resultHasAssets_ = false;
};

} // namespace keefi

Q_DECLARE_METATYPE(keefi::AccountDraft)
