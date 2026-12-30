#pragma once

#include <QScreen>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QWidget>

namespace keefi {

// Use logical pixels on the owner's display. Leave space for window
// decorations without restricting a later user resize or a larger screen.
inline QSize dialogSizeForScreen(const QWidget* owner, QSize preferred) {
    const auto* screen = owner ? owner->screen() : nullptr;
    if (!screen)
        return preferred;
    const auto room = screen->availableSize() - QSize(36, 80);
    return room.isEmpty() ? preferred : preferred.boundedTo(room);
}

// Keep the action row outside this viewport so it remains reachable
// while keyboard focus follows a field further down the form.
inline QWidget* addScrollableDialogContent(QVBoxLayout* layout, const QString& name, const QString& description) {
    auto* scroll = new QScrollArea(layout->parentWidget());
    scroll->setObjectName(name);
    scroll->setAccessibleName(description);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    auto* content = new QWidget;
    scroll->setWidget(content);
    layout->addWidget(scroll, 1);
    return content;
}

} // namespace keefi
