#pragma once

#include "keefi/KeefiTheme.h"

#include <QAbstractButton>
#include <QDialogButtonBox>
#include <QMessageBox>
#include <QPushButton>
#include <QStyle>

namespace keefi {
enum class ActionRole { Secondary, Primary, Destructive };

// A property selector is matched when a widget is polished; one that has not
// been shown yet will pick the new value up on its own.
inline void refreshActionStyle(QAbstractButton* button) {
    if (!button->testAttribute(Qt::WA_WState_Polished))
        return;
    button->style()->unpolish(button);
    button->style()->polish(button);
    button->updateGeometry();
    button->update();
}

// A role affects presentation only. Validation and security still own enablement,
// default buttons and whether a click can start an operation.
inline void setActionRole(QAbstractButton* button, ActionRole role) {
    const bool primary = role == ActionRole::Primary;
    const bool danger = role == ActionRole::Destructive;
    if (button->property("primary").toBool() == primary && button->property("danger").toBool() == danger)
        return;
    button->setProperty("primary", primary);
    button->setProperty("danger", danger);
    refreshActionStyle(button);
}

inline void setActionProgress(QAbstractButton* button, bool busy, const QString& idleText,
                              const QString& progressText) {
    const auto& text = busy ? progressText : idleText;
    if (button->text() != text)
        button->setText(text);
    if (button->property("busy").toBool() != busy) {
        button->setProperty("busy", busy);
        button->setCursor(busy ? Qt::BusyCursor : Qt::PointingHandCursor);
        refreshActionStyle(button);
    }
    if (busy)
        button->setEnabled(false);
}

inline void configureCloseButton(QDialogButtonBox* buttons) {
    if (auto* close = buttons->button(QDialogButtonBox::Close)) {
        close->setText(QObject::tr("닫기"));
        close->setAutoDefault(false);
        close->setFocusPolicy(Qt::StrongFocus);
        close->setCursor(Qt::PointingHandCursor);
    }
}

// Pin the cancel action for both Return and Escape. Callers recheck the
// selected ID and ownership after the user has made a choice.
inline QPushButton* configureDeletion(QMessageBox* box, const QString& label) {
    box->setTextFormat(Qt::PlainText);
    auto* remove = box->addButton(label, QMessageBox::DestructiveRole);
    setActionRole(remove, ActionRole::Destructive);
    remove->setAutoDefault(false);
    auto* cancel = box->addButton(QObject::tr("취소"), QMessageBox::RejectRole);
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    return remove;
}
} // namespace keefi
