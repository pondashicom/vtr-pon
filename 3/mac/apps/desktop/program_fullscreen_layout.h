#pragma once

#include "video_output_settings.h"

#include <QLayout>
#include <QList>
#include <QPointer>
#include <QRect>
#include <QSize>
#include <QWidget>

#include <algorithm>
#include <cmath>

namespace vtrpon {

// Places the ON AIR content widget inside the fullscreen program window.
// Stretch: the content fills the window, so a 16:9 swap chain is scaled
// non-uniformly on 16:10, 4:3 or ultrawide displays (previous behavior).
// Fit: the content keeps the canvas aspect ratio and is centered; the
// backdrop widget fills the remaining area (letterbox / pillarbox).
//
// The Metal output presenter fills the content widget. Resizing this widget
// changes only the fullscreen presentation; all outputs share the same frame.
class ProgramFullscreenLayout final : public QLayout {
public:
  ProgramFullscreenLayout(QWidget *parent, QSize canvas, QWidget *backdrop,
                          QWidget *content)
      : QLayout(parent),
        canvas_(canvas.isValid() && !canvas.isEmpty() ? canvas : QSize(1920, 1080)),
        backdrop_(backdrop), content_(content),
        scaling_(currentProgramFullscreenScaling()) {
    setContentsMargins(0, 0, 0, 0);
    addChildWidget(backdrop);
    addChildWidget(content);
    items_ << new QWidgetItem(backdrop) << new QWidgetItem(content);
    listenerId_ = addProgramFullscreenScalingListener(
        [this](ProgramFullscreenScaling scaling) { setScaling(scaling); });
  }

  ~ProgramFullscreenLayout() override {
    removeProgramFullscreenScalingListener(listenerId_);
    qDeleteAll(items_);
  }

  ProgramFullscreenScaling scaling() const { return scaling_; }

  void setScaling(ProgramFullscreenScaling scaling) {
    if (scaling_ == scaling) return;
    scaling_ = scaling;
    invalidate();
    if (QWidget *owner = parentWidget()) setGeometry(owner->rect());
  }

  // Exposed for tests: the content rectangle for a window rectangle.
  static QRect contentRect(const QRect &area, QSize canvas,
                           ProgramFullscreenScaling scaling) {
    if (scaling == ProgramFullscreenScaling::Stretch || area.isEmpty()
        || canvas.isEmpty()) {
      return area;
    }
    const double canvasAspect = double(canvas.width()) / double(canvas.height());
    const double areaAspect = double(area.width()) / double(area.height());
    QSize size = area.size();
    if (areaAspect > canvasAspect) {
      // Wider than 16:9 → pillarbox (bars left and right).
      size.setWidth((std::max)(1, int(std::lround(area.height() * canvasAspect))));
    } else if (areaAspect < canvasAspect) {
      // Taller than 16:9 → letterbox (bars top and bottom).
      size.setHeight((std::max)(1, int(std::lround(area.width() / canvasAspect))));
    }
    // Center explicitly so the bars stay symmetric within one pixel.
    return QRect(QPoint(area.left() + (area.width() - size.width()) / 2,
                        area.top() + (area.height() - size.height()) / 2),
                 size);
  }

  void addItem(QLayoutItem *item) override {
    // Only the two widgets given to the constructor are managed.
    delete item;
  }
  int count() const override { return int(items_.size()); }
  QLayoutItem *itemAt(int index) const override { return items_.value(index); }
  QLayoutItem *takeAt(int index) override {
    return index >= 0 && index < items_.size() ? items_.takeAt(index) : nullptr;
  }
  QSize sizeHint() const override { return canvas_; }
  QSize minimumSize() const override { return QSize(1, 1); }
  Qt::Orientations expandingDirections() const override {
    return Qt::Horizontal | Qt::Vertical;
  }

  void setGeometry(const QRect &rect) override {
    QLayout::setGeometry(rect);
    if (backdrop_) backdrop_->setGeometry(rect);
    if (content_) {
      content_->setGeometry(contentRect(rect, canvas_, scaling_));
      content_->raise();
    }
  }

private:
  QSize canvas_;
  QPointer<QWidget> backdrop_;
  QPointer<QWidget> content_;
  QList<QLayoutItem *> items_;
  ProgramFullscreenScaling scaling_ = ProgramFullscreenScaling::Stretch;
  int listenerId_ = 0;
};

} // namespace vtrpon
