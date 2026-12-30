#pragma once
#include "keefi/KeefiFonts.h"
#include "keefi/KeefiTheme.h"
#include "keefi/KeefiVisuals.h"

#include <QMenu>
#include <QPainter>

namespace keefi {
// Keep native QMenu navigation and accessibility. Qt provides no independent
// foreground for an individual QAction, so paint only the marked destructive row.
class ActionMenu final : public QMenu {
  public:
    using QMenu::QMenu;

  protected:
    void paintEvent(QPaintEvent* event) override {
        QMenu::paintEvent(event);
        for (auto* action : actions()) {
            if (!action->isVisible() || action->property("tone") != "error")
                continue;
            const auto area = actionGeometry(action);
            if (area.isEmpty())
                continue;
            const auto& c = themeColors();
            QPainter painter(this);
            painter.setClipRect(area);
            painter.fillRect(area, activeAction() == action ? c.surface : c.input);
            const auto ink = action->isEnabled() ? c.danger : c.text3;
            // A minus sign also distinguishes removal without relying on hue.
            painter.setPen(QPen(ink, 2, Qt::SolidLine, Qt::RoundCap));
            painter.drawLine(area.left() + 5, area.center().y(), area.left() + 13, area.center().y());
            painter.setPen(ink);
            drawLedgerText(painter, QRectF(area).adjusted(19, 0, -4, 0), action->text(),
                           font().pixelSize() <= 12 ? FontRole::CaptionStrong12 : FontRole::SecondaryStrong14);
        }
    }
};
} // namespace keefi
