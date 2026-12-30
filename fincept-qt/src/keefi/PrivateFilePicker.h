#pragma once

#include "keefi/DialogSizing.h"

#include <QFileDialog>
#include <QPointer>

#include <functional>
#include <utility>

namespace keefi {

// A single local picker belongs to the current form. Revocation detaches
// its result before closing it, even if the same form is opened again.
class PrivateFilePicker final : public QObject {
  public:
    using Selection = std::function<void(const QStringList&)>;

    void cancel() {
        auto chooser = active_;
        active_.clear();
        if (chooser)
            chooser->reject();
    }

    void open(QDialog* owner, const QString& title, const QString& filter, QFileDialog::FileMode mode,
              Selection selected, const QString& directory = {}) {
        if (active_)
            return;
        auto* chooser = new QFileDialog(owner);
        active_ = chooser;
        // The vault must be able to dismiss this window during its own
        // event loop, including on platforms with blocking native pickers.
        chooser->setOption(QFileDialog::DontUseNativeDialog);
        chooser->setAttribute(Qt::WA_DeleteOnClose);
        chooser->setObjectName("privateFilePicker");
        chooser->setSupportedSchemes({"file"});
        chooser->setWindowTitle(title);
        chooser->setNameFilter(filter);
        chooser->setFileMode(mode);
        const bool save = mode == QFileDialog::AnyFile;
        chooser->setAcceptMode(save ? QFileDialog::AcceptSave : QFileDialog::AcceptOpen);
        chooser->setOption(QFileDialog::DontConfirmOverwrite, save);
        chooser->setLabelText(QFileDialog::Accept, tr("선택"));
        chooser->setLabelText(QFileDialog::Reject, tr("취소"));
        if (!directory.isEmpty())
            chooser->setDirectory(directory);
        chooser->resize(dialogSizeForScreen(owner, chooser->sizeHint()));
        connect(
            chooser, &QDialog::finished, this,
            [this, chooser, selected = std::move(selected)](int result) {
                if (active_ != chooser)
                    return;
                active_.clear();
                if (result != QDialog::Accepted)
                    return;
                const auto files = chooser->selectedFiles();
                if (!files.isEmpty())
                    selected(files);
            },
            Qt::SingleShotConnection);
        chooser->open();
    }

  private:
    QPointer<QFileDialog> active_;
};

} // namespace keefi
