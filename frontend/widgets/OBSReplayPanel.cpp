#include "OBSReplayPanel.hpp"

#include "OBSBasic.hpp"
#include "ui_OBSReplayPanel.h"

#include <obs-frontend-api.h>
#include <obs-replay-interface.h>
#include <obs.hpp>
#include <qt-wrappers.hpp>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLayout>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPointF>
#include <QPolygonF>
#include <QSize>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <utility>

#include "moc_OBSReplayPanel.cpp"

namespace {

constexpr int kPanelSpacing = 4;
/* Ruler labels sit above the axis; the two markers and their time readouts hang
 * below it. The vertical layout is derived from the label font, so the text is
 * never clipped when the UI is scaled up. */
constexpr int kEdgeMargin = 2;
constexpr int kLabelGap = 2;
/* A clip has to be a real span: shorter than this is treated as a mis-click. */
constexpr int64_t kMinSelectionUsec = 200000;
/* Vertical breathing room above and below the two rows. Folded away with them,
 * so a collapsed panel takes no space at all. */
constexpr int kPanelTopMargin = 4;
constexpr int kPanelBottomMargin = 6;

constexpr int kTrackInset = 2;
constexpr int kGrooveHeight = 4;
constexpr int kMarkerHeight = 7;
constexpr int kMarkHalfWidth = 4;
/* Slop around the playhead triangle, so a double click on a 8 px wide marker is
 * still recognised after a little mouse movement. */
constexpr int kMarkerHitPadding = 8;
constexpr int kTickHeight = 12;
constexpr int kRulerMinSpacing = 80;
/* Floor for the wheel zoom, so a notch cannot collapse the scale to nothing. */
constexpr int64_t kMinZoomSpan = 2000000;
/* An export is a remux of already encoded packets, so anything this long means
 * the helper is stuck. The timer only frees the UI; it never kills the mux. */
constexpr int kExportTimeoutMs = 30000;

/* How far the wall clock may run ahead of the frame on screen. When the decoder
 * cannot sustain the selected rate, playback slows down instead of letting the
 * gap grow until the plugin cuts to a keyframe seconds later. */
constexpr int64_t kPlaybackLeadUsec = 500000;

/* Same tick colour the mixer's volume scale uses (VolumeSlider::paintEvent),
 * so the two scales read as the same control. */
constexpr int kRulerTickRed = 91;
constexpr int kRulerTickGreen = 98;
constexpr int kRulerTickBlue = 115;

QString FormatTime(int64_t usec)
{
	const int64_t total = qMax<int64_t>(int64_t(0), usec) / 1000000;
	const int64_t hours = total / 3600;
	const int64_t minutes = (total / 60) % 60;
	const int64_t seconds = total % 60;

	if (hours > 0) {
		return QStringLiteral("%1:%2:%3")
			.arg(hours)
			.arg(minutes, 2, 10, QChar('0'))
			.arg(seconds, 2, 10, QChar('0'));
	}

	return QStringLiteral("%1:%2").arg(minutes, 2, 10, QChar('0')).arg(seconds, 2, 10, QChar('0'));
}

/* Offset from the live edge in the scale's notation: "00:00" for now, "-mm:ss"
 * for anything older and "+mm:ss" for the reserved part past it. Shared by the
 * ruler and the two marker readouts. */
QString FormatOffset(int64_t usec)
{
	if (usec < 0) {
		return QStringLiteral("+%1").arg(FormatTime(-usec));
	}

	return usec == 0 ? FormatTime(0) : QStringLiteral("-%1").arg(FormatTime(usec));
}

/* Icon from the active theme, falling back to the built-in resources when the
 * theme does not ship that file. */
QIcon ThemeIcon(const char *name)
{
	const QString file = QLatin1String(name);
	const QString dir = obs_frontend_is_theme_dark() ? QStringLiteral("Dark/") : QStringLiteral("Light/");

	QIcon icon(QStringLiteral("theme:") + dir + file);
	if (icon.isNull()) {
		icon = QIcon(QStringLiteral(":/res/images/") + file);
	}
	/* A third-party theme may ship neither, and an icon button without an icon
	 * would collapse to nothing. */
	if (icon.isNull()) {
		icon = QApplication::style()->standardIcon(QStyle::SP_FileIcon);
	}
	return icon;
}

/* Type of the scale: the ruler labels and the marker readouts share it, so the
 * axis reads as one control. */
QFont ScaleFont(const QFont &base)
{
	QFont font = base;
	if (font.pointSizeF() > 0.0) {
		font.setPointSizeF(8.0);
	} else {
		font.setPixelSize(11);
	}

	font.setBold(true);
	return font;
}

/* Keyframe at or before time_usec, reported as its dts; -1 when the window no
 * longer holds one that early. Two lookups at most, and only when an anchor has
 * to be established. */
int64_t KeyframeAnchorAt(proc_handler_t *ph, int64_t time_usec)
{
	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", time_usec);
	proc_handler_call(ph, REPLAY_PROC_FIND_KEYFRAME, &cd);
	int ordinal = (int)calldata_int(&cd, "ordinal");
	int64_t dts = calldata_int(&cd, "dts_usec");
	calldata_free(&cd);

	/* The lookup returns the nearest keyframe, which may sit just after the
	 * requested time; the one a clip actually starts on is the earlier one. */
	if (ordinal >= 0 && dts <= time_usec) {
		return dts;
	}

	calldata_t prev = {0};
	calldata_set_int(&prev, "time_usec", time_usec);
	proc_handler_call(ph, REPLAY_PROC_FIND_PREV_KEYFRAME, &prev);
	ordinal = (int)calldata_int(&prev, "ordinal");
	dts = calldata_int(&prev, "dts_usec");
	calldata_free(&prev);

	return ordinal >= 0 ? dts : -1;
}

/* True when the keyframe remembered as an anchor is no longer buffered. The
 * anchor is kept as a dts rather than an ordinal, because ordinals are relative
 * to the oldest GOP and shift whenever history is dropped. A live anchor answers
 * with its own dts; an evicted one answers with the next keyframe, or nothing at
 * all once the cache is empty. */
bool KeyframeAnchorEvicted(proc_handler_t *ph, int64_t anchor_usec)
{
	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", anchor_usec);
	proc_handler_call(ph, REPLAY_PROC_FIND_KEYFRAME, &cd);
	const int ordinal = (int)calldata_int(&cd, "ordinal");
	const int64_t dts = calldata_int(&cd, "dts_usec");
	calldata_free(&cd);

	return ordinal < 0 || dts != anchor_usec;
}

} // namespace

/* ------------------------------------------------------------------------- */
/* Timeline                                                                  */
/* ------------------------------------------------------------------------- */

OBSReplayTimeline::OBSReplayTimeline(QWidget *parent) : QWidget(parent)
{
	setMouseTracking(true);
	setCursor(Qt::PointingHandCursor);
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	setMinimumHeight(PreferredHeight());
}

void OBSReplayTimeline::changeEvent(QEvent *event)
{
	QWidget::changeEvent(event);

	/* The height follows the label font, so a style or font change has to
	 * re-measure it instead of keeping the old size hint. */
	if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
		setMinimumHeight(PreferredHeight());
		updateGeometry();
	}
}

QSize OBSReplayTimeline::sizeHint() const
{
	return QSize(400, PreferredHeight());
}

QFontMetrics OBSReplayTimeline::ScaleMetrics() const
{
	return QFontMetrics(ScaleFont(font()));
}

int OBSReplayTimeline::AxisY() const
{
	/* One label row above the ticks, which is where the ruler baseline lives. */
	return kEdgeMargin + ScaleMetrics().height() + kLabelGap + kTickHeight / 2;
}

int OBSReplayTimeline::PreferredHeight() const
{
	/* Marker triangles, then their time readout, then the bottom margin. */
	const int markBottom = AxisY() + kGrooveHeight / 2 + kMarkerHeight;
	return markBottom + kLabelGap + ScaleMetrics().height() + kEdgeMargin;
}

int OBSReplayTimeline::TrackLeft() const
{
	return kTrackInset;
}

int OBSReplayTimeline::TrackWidth() const
{
	return qMax(1, width() - kTrackInset * 2);
}

void OBSReplayTimeline::DrawRuler(QPainter &painter, int left, int width, int axisY) const
{
	/* The step is derived from the fixed axis, so the ticks keep their
	 * positions while the buffer is still filling up. */
	const int64_t duration = AxisSpan();
	if (duration <= 0 || width <= 0) {
		return;
	}

	/* Ticks are anchored on the live edge and step backwards, because the
	 * useful reading is "how long ago was this moment", not an absolute time. */
	static const int kSteps[] = {1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600};

	const double seconds = (double)duration / 1000000.0;
	const double pixelsPerSecond = (double)width / seconds;

	int step = kSteps[(int)(sizeof(kSteps) / sizeof(kSteps[0])) - 1];
	for (int candidate : kSteps) {
		if ((double)candidate * pixelsPerSecond >= (double)kRulerMinSpacing) {
			step = candidate;
			break;
		}
	}

	const QFont rulerFont = ScaleFont(font());
	painter.setFont(rulerFont);

	const QFontMetrics metrics(rulerFont);
	/* Sit the label just above the tick band, leaving the widget margin free. */
	const int baseline = axisY - kTickHeight / 2 - kLabelGap - metrics.descent();

	const QColor tickColor(kRulerTickRed, kRulerTickGreen, kRulerTickBlue);
	const QColor textColor = palette().color(QPalette::Disabled, QPalette::WindowText);

	painter.save();

	/* The axis reserves part of its width past "now", so start on the step grid
	 * there and let the reserved part carry its own +mm:ss labels. */
	const int64_t step_usec = (int64_t)step * 1000000;
	const int64_t lead_usec = qMax<int64_t>(int64_t(0), AxisEnd() - rangeEnd_);
	const int64_t first_offset = -(lead_usec / step_usec) * step_usec;

	/* Ticks are computed from the live edge, so a label always means the same
	 * offset and both markers stay aligned with it as the buffer rolls. */
	for (int64_t offset = first_offset;; offset += step_usec) {
		const int64_t tickTime = rangeEnd_ - offset;
		if (tickTime < AxisStart()) {
			break;
		}

		/* Ahead of the zoom window (the window ends at axisEnd_, which sits
		 * behind "now" when zoomed). */
		if (tickTime > AxisEnd()) {
			continue;
		}

		const int x = XForTime(tickTime);
		if (x < left || x > left + width) {
			continue;
		}

		painter.fillRect(x, axisY - kTickHeight / 2, 1, kTickHeight, tickColor);

		const QString label = FormatOffset(offset);
		const int textWidth = metrics.horizontalAdvance(label);
		const int maxX = this->width() - textWidth - 2;
		const int textX = maxX > 2 ? qBound(2, x - textWidth / 2, maxX) : 2;

		painter.setPen(textColor);
		painter.drawText(textX, baseline, label);
	}

	painter.restore();
}

int64_t OBSReplayTimeline::FullAxisSpan() const
{
	const int64_t buffered = rangeEnd_ - rangeStart_;
	if (maxDuration_ > 0 && maxDuration_ > buffered) {
		return maxDuration_;
	}
	return buffered;
}

int64_t OBSReplayTimeline::AxisLead() const
{
	/* Reserve a sixth of the configured window past "now", so the axis never
	 * ends right under the newest frame: a 30 minute limit spans -35 to +5. */
	return FullAxisSpan() / 6;
}

int64_t OBSReplayTimeline::LiveAxisEnd() const
{
	return rangeEnd_ + AxisLead();
}

int64_t OBSReplayTimeline::AxisSpan() const
{
	if (frozen_) {
		return frozenSpan_;
	}

	const int64_t full = FullAxisSpan() + AxisLead() * 2;
	if (zoomSpan_ > 0 && zoomSpan_ < full) {
		return zoomSpan_;
	}
	return full;
}

int64_t OBSReplayTimeline::AxisEnd() const
{
	if (frozen_) {
		return frozenEnd_;
	}

	return zoomSpan_ > 0 ? axisEnd_ : LiveAxisEnd();
}

int64_t OBSReplayTimeline::AxisStart() const
{
	return AxisEnd() - AxisSpan();
}

int OBSReplayTimeline::AxisLeft() const
{
	/* The widget shares its row with the step buttons, so the scale fills the
	 * whole track instead of keeping a margin on each side. The frozen axis has
	 * the reserved part past "now" to slide into, which is where the ruler
	 * drifts once a historical moment is parked. */
	return TrackLeft();
}

int OBSReplayTimeline::AxisWidth() const
{
	return TrackWidth();
}

double OBSReplayTimeline::RatioForTime(int64_t time_usec) const
{
	const int64_t span = AxisSpan();
	if (span <= 0) {
		return 0.0;
	}

	return (double)(time_usec - AxisStart()) / (double)span;
}

int OBSReplayTimeline::XForTime(int64_t time_usec) const
{
	const double ratio = qBound(0.0, RatioForTime(time_usec), 1.0);
	return AxisLeft() + (int)(ratio * (double)AxisWidth());
}

int64_t OBSReplayTimeline::RawTimeAt(int x) const
{
	const int64_t span = AxisSpan();
	if (span <= 0) {
		return rangeStart_;
	}

	const int left = AxisLeft();
	const int width = AxisWidth();
	const int clamped = qBound(left, x, left + width);
	const double ratio = (double)(clamped - left) / (double)width;
	return AxisStart() + (int64_t)(ratio * (double)span);
}

int64_t OBSReplayTimeline::TimeAt(int x) const
{
	/* The left part of a fixed axis may still be unbuffered and the right part
	 * is reserved past "now"; a click there must land on a frame that exists. */
	return qBound(rangeStart_, RawTimeAt(x), rangeEnd_);
}

bool OBSReplayTimeline::PlayheadHit(const QPoint &pos) const
{
	if (rangeEnd_ <= rangeStart_) {
		return false;
	}

	const int markTop = AxisY() + kGrooveHeight / 2;
	const int markBottom = markTop + kMarkerHeight;
	const int x = XForTime(position_);

	/* The triangle plus a symmetric slop on both axes; outside this box a double
	 * click belongs to the clip endpoint gestures. */
	return qAbs(pos.x() - x) <= kMarkHalfWidth + kMarkerHitPadding && pos.y() >= markTop - kMarkerHitPadding &&
	       pos.y() <= markBottom + kMarkerHitPadding;
}

void OBSReplayTimeline::SetFrozen(bool frozen)
{
	if (frozen_ == frozen) {
		return;
	}

	if (frozen) {
		/* Pin whatever is on screen: entering review must not throw the view
		 * back to the whole buffer. */
		frozenEnd_ = AxisEnd();
		frozenSpan_ = AxisSpan();
	} else {
		/* Carry the window that was shown while parked back to the live view.
		 * Zooming or panning is a timeline operation, so only "go live" - which
		 * calls ResetZoom() first - drops it. */
		const int64_t full = FullAxisSpan() + AxisLead() * 2;
		zoomSpan_ = frozenSpan_ > 0 && frozenSpan_ < full ? frozenSpan_ : 0;
		axisEnd_ = zoomSpan_ > 0 ? qBound(rangeStart_, frozenEnd_, LiveAxisEnd()) : LiveAxisEnd();
	}

	frozen_ = frozen;
	update();
}

void OBSReplayTimeline::SetRange(int64_t start_usec, int64_t end_usec)
{
	if (end_usec < start_usec) {
		end_usec = start_usec;
	}

	rangeStart_ = start_usec;
	rangeEnd_ = end_usec;
	position_ = qBound(rangeStart_, position_, rangeEnd_);

	if (frozen_) {
		/* Re-align once the ruler has slid through the whole margin, and let go
		 * when the parked moment has been rolled out of the buffer. */
		if (frozenEnd_ <= start_usec) {
			const int64_t full = FullAxisSpan() + AxisLead() * 2;
			zoomSpan_ = frozenSpan_ > 0 && frozenSpan_ < full ? frozenSpan_ : 0;
			axisEnd_ = zoomSpan_ > 0 ? qBound(start_usec, frozenEnd_, LiveAxisEnd()) : LiveAxisEnd();
			frozen_ = false;
		} else if (end_usec - frozenEnd_ >= qMax<int64_t>(FullAxisSpan() / 10, 1000000)) {
			/* Slide the window along, keeping the zoom it was shown with. The
			 * step follows the whole buffer, not the zoomed slice, so a zoomed
			 * parked view does not shuffle every fraction of a second. */
			frozenEnd_ = end_usec + AxisLead();
		}
	}

	/* A zoomed window may fall behind the rolling buffer; drop the zoom instead
	 * of showing a window that has no data left in it. */
	if (!frozen_ && zoomSpan_ > 0) {
		if (zoomSpan_ >= FullAxisSpan() + AxisLead() * 2) {
			zoomSpan_ = 0;
		} else {
			axisEnd_ = qBound(rangeStart_, axisEnd_, LiveAxisEnd());
		}
	}

	if (selectionFollowsLive_) {
		/* The clip ends at "now". Refresh the end from the buffer end every time
		 * the window moves, otherwise the right side would stay at the moment
		 * the clip was created and slide left as the buffer rolls. */
		selectionEnd_ = rangeEnd_;
		selectionStart_ = qBound(rangeStart_, selectionStart_, rangeEnd_);
		if (selectionEnd_ <= selectionStart_) {
			selectionStart_ = 0;
			selectionEnd_ = 0;
			selectionFollowsLive_ = false;
		}
	} else if (selectionEnd_ > selectionStart_) {
		selectionStart_ = qBound(rangeStart_, selectionStart_, rangeEnd_);
		selectionEnd_ = qBound(rangeStart_, selectionEnd_, rangeEnd_);
		if (selectionEnd_ <= selectionStart_) {
			selectionStart_ = 0;
			selectionEnd_ = 0;
		}
	}

	update();
}

void OBSReplayTimeline::SetMaxDuration(int64_t max_usec)
{
	if (maxDuration_ == max_usec) {
		return;
	}

	maxDuration_ = max_usec;
	update();
}

void OBSReplayTimeline::SetPosition(int64_t position_usec)
{
	position_ = qBound(rangeStart_, position_usec, rangeEnd_);
	update();
}

void OBSReplayTimeline::SetSelection(int64_t start_usec, int64_t end_usec)
{
	/* An explicit range, so it stops tracking the live edge. */
	selectionFollowsLive_ = false;
	selectionStart_ = qBound(rangeStart_, start_usec, rangeEnd_);
	selectionEnd_ = qBound(rangeStart_, end_usec, rangeEnd_);
	if (selectionEnd_ < selectionStart_) {
		std::swap(selectionStart_, selectionEnd_);
	}
	if (selectionEnd_ <= selectionStart_) {
		selectionStart_ = 0;
		selectionEnd_ = 0;
	}
	update();
}

void OBSReplayTimeline::ClearSelection()
{
	selectionFollowsLive_ = false;
	selectionStart_ = 0;
	selectionEnd_ = 0;
	update();
}

void OBSReplayTimeline::MoveSelectionEndpoint(int64_t time_usec)
{
	const int64_t time = qBound(rangeStart_, time_usec, rangeEnd_);

	if (!HasSelection()) {
		/* No clip yet: the marker is the start, and the end stays live so the
		 * clip keeps growing instead of ending where it was created. */
		if (rangeEnd_ - time < kMinSelectionUsec) {
			return;
		}

		selectionStart_ = time;
		selectionEnd_ = rangeEnd_;
		selectionFollowsLive_ = true;
	} else {
		/* Grab whichever end the playhead is closer to; a tie goes to the start,
		 * which is the end most edits touch. */
		const int64_t toStart = qAbs(time - selectionStart_);
		const int64_t toEnd = qAbs(time - selectionEnd_);

		if (toStart <= toEnd) {
			const int64_t end = selectionFollowsLive_ ? rangeEnd_ : selectionEnd_;
			if (end - time < kMinSelectionUsec) {
				return;
			}

			/* Moving the start keeps a live clip live. */
			selectionStart_ = time;
			selectionEnd_ = end;
		} else {
			if (time - selectionStart_ < kMinSelectionUsec) {
				return;
			}

			/* An explicitly placed end stops following the buffer, otherwise
			 * SetRange would pull it back to the live edge on the next tick. */
			selectionEnd_ = time;
			selectionFollowsLive_ = false;
		}
	}

	update();
	emit SelectionChanged(selectionStart_, selectionEnd_);
}

void OBSReplayTimeline::paintEvent(QPaintEvent *event)
{
	UNUSED_PARAMETER(event);

	QPainter painter(this);
	painter.setRenderHint(QPainter::Antialiasing);
	painter.setRenderHint(QPainter::TextAntialiasing);

	const int left = TrackLeft();
	const int width = TrackWidth();
	const int axisY = AxisY();

	/* Same roles the mixer's volume scale uses: the groove is the dark meter
	 * background and the filled stretch is the blue level colour. */
	const QColor axisColor = palette().color(QPalette::Dark);
	const QColor bufferedColor = palette().color(QPalette::Link);
	QColor markerColor = palette().color(QPalette::WindowText);
	if (hovering_) {
		markerColor = markerColor.lighter(115);
	}

	/* Selection band first, so the axis and markers stay on top of it. */
	if (HasSelection()) {
		const int selectionLeft = XForTime(selectionStart_);
		const int selectionRight = XForTime(selectionEnd_);
		QColor selectionColor = palette().color(QPalette::Highlight);
		selectionColor.setAlpha(hovering_ ? 110 : 80);
		painter.setPen(Qt::NoPen);
		painter.setBrush(selectionColor);
		painter.drawRect(QRectF(selectionLeft, axisY - 7, selectionRight - selectionLeft, 14));
	}

	/* Ticks first: the groove then covers their middle, leaving only the ends
	 * visible, exactly like the mixer's volume scale. */
	DrawRuler(painter, left, width, axisY);

	/* The axis borrows the mixer's volume scale: a black groove with the
	 * buffered stretch painted in the level colour, same roles as the slider. */
	painter.setPen(Qt::NoPen);
	painter.setBrush(axisColor);
	painter.drawRoundedRect(QRectF(AxisLeft(), axisY - kGrooveHeight / 2.0, AxisWidth(), kGrooveHeight),
				kGrooveHeight / 2.0, kGrooveHeight / 2.0);

	const int bufferedLeft = XForTime(rangeStart_);
	const int bufferedRight = XForTime(rangeEnd_);
	if (bufferedRight > bufferedLeft) {
		painter.setBrush(bufferedColor);
		painter.drawRoundedRect(QRectF(bufferedLeft, axisY - kGrooveHeight / 2.0, bufferedRight - bufferedLeft,
					       kGrooveHeight),
					kGrooveHeight / 2.0, kGrooveHeight / 2.0);
	}

	/* Both markers are upright triangles under the axis: the buffered start in
	 * the level colour and the playback point in the text colour. */
	const int bufferedX = XForTime(rangeStart_);
	const int positionX = XForTime(position_);
	const int markTop = axisY + kGrooveHeight / 2;
	const int markBottom = markTop + kMarkerHeight;

	auto drawMarker = [&](int x, const QColor &color) {
		QPolygonF triangle;
		triangle << QPointF(x, markTop) << QPointF(x - kMarkHalfWidth, markBottom)
			 << QPointF(x + kMarkHalfWidth, markBottom);
		painter.setPen(Qt::NoPen);
		painter.setBrush(color);
		painter.drawPolygon(triangle);
	};

	drawMarker(bufferedX, bufferedColor);
	drawMarker(positionX, markerColor);

	/* The time each marker sits at, printed right under it and moving with it. */
	const QFont labelFont = ScaleFont(font());
	const QFontMetrics labelMetrics(labelFont);
	/* Anchor the readout to the bottom edge so its descent always fits. */
	const int labelBaseline = height() - kEdgeMargin - labelMetrics.descent();
	const QColor labelColor = palette().color(QPalette::Disabled, QPalette::WindowText);

	painter.setFont(labelFont);

	const auto labelRect = [&](int x, const QString &text) {
		const int textWidth = labelMetrics.horizontalAdvance(text);
		const int maxX = this->width() - textWidth - 2;
		const int left = maxX > 2 ? qBound(2, x - textWidth / 2, maxX) : 2;
		return QRect(left, labelBaseline - labelMetrics.ascent(), textWidth, labelMetrics.height());
	};

	const QString bufferedText = FormatOffset(rangeEnd_ - rangeStart_);
	const QString positionText = FormatOffset(rangeEnd_ - position_);

	const QRect positionLabel = labelRect(positionX, positionText);
	QRect bufferedLabel = labelRect(bufferedX, bufferedText);

	/* Keep the two readouts apart when the markers are close together. */
	if (bufferedLabel.intersects(positionLabel)) {
		bufferedLabel.moveRight(positionLabel.left() - 4);
		if (bufferedLabel.left() < 2) {
			bufferedLabel.moveLeft(2);
		}
	}

	painter.setPen(labelColor);
	painter.drawText(bufferedLabel.left(), labelBaseline, bufferedText);
	painter.drawText(positionLabel.left(), labelBaseline, positionText);
}

void OBSReplayTimeline::mousePressEvent(QMouseEvent *event)
{
	/* Swallow the right press so the double click that follows is delivered to
	 * this widget instead of bubbling up to the parent. */
	if (event->button() == Qt::RightButton) {
		/* A right press never seeks, so a later double click must not undo a seek
		 * left over from an earlier left press. */
		positionPressMoved_ = false;
		pressHitMarker_ = false;
		event->accept();
		return;
	}

	if (event->button() != Qt::LeftButton) {
		QWidget::mousePressEvent(event);
		return;
	}

	if (rangeEnd_ <= rangeStart_) {
		/* The empty scale has no moment to seek to; keep the press away from
		 * the preview underneath. */
		event->accept();
		return;
	}

	const int64_t time = TimeAt(event->pos().x());

	if (event->modifiers() & Qt::ShiftModifier) {
		draggingSelection_ = true;
		dragAnchor_ = time;
		positionPressMoved_ = false;
		pressHitMarker_ = false;
		if (selectionFollowsLive_) {
			/* The clip already ends at the live edge, so this drag moves the start
			 * and the right side keeps tracking the buffer end. */
			selectionStart_ = qMin(time, rangeEnd_);
			selectionEnd_ = rangeEnd_;
			emit SelectionChanged(selectionStart_, selectionEnd_);
		} else {
			selectionStart_ = time;
			selectionEnd_ = time;
			emit SelectionChanged(0, 0);
		}
	} else {
		/* Remember where the playhead was: the first click of a double click has
		 * already seeked, and the pair must be undone if a double click follows. */
		positionBeforePress_ = position_;
		positionPressMoved_ = true;
		pressHitMarker_ = PlayheadHit(event->pos());

		if (pressHitMarker_) {
			/* Pressing the marker itself must not seek by the pixel or two the
			 * click missed it by; a drag still moves it from the next event. */
			positionPressMoved_ = false;
		} else {
			position_ = time;
			update();
			emit PositionChanged(position_, false);
		}

		draggingPosition_ = true;
	}
}

void OBSReplayTimeline::mouseMoveEvent(QMouseEvent *event)
{
	/* The release is lost when the buffer stops mid-drag and the panel is
	 * hidden, so trust the button state rather than the last press. Otherwise
	 * the playhead would follow the cursor without a button held. */
	if ((draggingPosition_ || draggingSelection_) && !(event->buttons() & Qt::LeftButton)) {
		draggingPosition_ = false;
		draggingSelection_ = false;
	}

	if (draggingPosition_) {
		position_ = TimeAt(event->pos().x());
		update();
		emit PositionChanged(position_, false);
	} else if (draggingSelection_) {
		const int64_t time = TimeAt(event->pos().x());
		if (selectionFollowsLive_) {
			/* Moving the start of a clip that ends at "now" must not turn it into
			 * a fixed range; the end follows the buffer here too, not later on the
			 * next info refresh. */
			selectionStart_ = qMin(time, rangeEnd_);
			selectionEnd_ = rangeEnd_;
		} else {
			selectionStart_ = std::min(dragAnchor_, time);
			selectionEnd_ = std::max(dragAnchor_, time);
		}
		update();
		emit SelectionChanged(selectionStart_, selectionEnd_);
	} else if (!hovering_) {
		hovering_ = true;
		update();
	}

	QWidget::mouseMoveEvent(event);
}

void OBSReplayTimeline::mouseReleaseEvent(QMouseEvent *event)
{
	if (event->button() != Qt::LeftButton) {
		QWidget::mouseReleaseEvent(event);
		return;
	}

	if (draggingPosition_) {
		draggingPosition_ = false;
		emit PositionChanged(position_, true);
	} else if (draggingSelection_) {
		draggingSelection_ = false;
		if (selectionEnd_ <= selectionStart_) {
			/* A click without a drag is not a clip. */
			ClearSelection();
			emit SelectionChanged(0, 0);
		} else {
			emit SelectionChanged(selectionStart_, selectionEnd_);
		}
	}
}

void OBSReplayTimeline::mouseDoubleClickEvent(QMouseEvent *event)
{
	if (rangeEnd_ <= rangeStart_) {
		/* Nothing is buffered yet (or the panel is showing its empty scale).
		 * Swallow the event instead of letting it bubble into the preview. */
		event->accept();
		return;
	}

	/* The first click of the pair has already seeked; a double click selects a
	 * clip end and must not drag the playhead along with it. */
	if (positionPressMoved_) {
		positionPressMoved_ = false;
		position_ = positionBeforePress_;
		update();
		emit PositionChanged(position_, true);
	}

	/* Only a left double click snaps the clip to the playhead. A right double
	 * click always sets the end under the cursor: after a left double click the
	 * playhead sits near the new start, so the marker hit test would otherwise
	 * steal the right click and move the start instead of the end. */
	if (event->button() == Qt::LeftButton && (pressHitMarker_ || PlayheadHit(event->pos()))) {
		/* Double clicking the marker aligns a clip end to the keyframe the
		 * playhead is on; the marker itself stays where it is. */
		pressHitMarker_ = false;
		emit MarkerDoubleClicked();
		event->accept();
		return;
	}

	/* The axis reserves room past "now" for the ruler to slide into; a click
	 * there is not on the buffer, so it drives the live edge instead of the
	 * clip selection. */
	if (RawTimeAt(event->pos().x()) > rangeEnd_) {
		if (event->button() == Qt::LeftButton) {
			emit GoLiveRequested();
		} else if (event->button() == Qt::RightButton) {
			ClearSelection();
			emit SelectionChanged(0, 0);
		} else {
			QWidget::mouseDoubleClickEvent(event);
			return;
		}

		event->accept();
		return;
	}

	const int64_t time = TimeAt(event->pos().x());

	/* Left double click: the clip starts here and runs to the current moment.
	 * Right double click: the clip ends here, keeping the start already set. A
	 * clip always runs forwards, so an end that is not to the right of the start
	 * is ignored instead of being swapped or invented. */
	if (event->button() == Qt::LeftButton) {
		if (rangeEnd_ - time < kMinSelectionUsec) {
			event->accept();
			return;
		}

		selectionStart_ = time;
		selectionEnd_ = rangeEnd_;
		/* Only the start was chosen: the clip runs to the live edge and keeps
		 * growing with the buffer instead of ending at this instant. */
		selectionFollowsLive_ = true;
	} else if (event->button() == Qt::RightButton) {
		/* Setting the end before the start is a normal way to work, so a clip
		 * that has no start yet begins at the oldest buffered moment. */
		int64_t start = selectionEnd_ > selectionStart_ ? selectionStart_ : rangeStart_;

		if (time - start < kMinSelectionUsec) {
			event->accept();
			return;
		}

		selectionStart_ = start;
		selectionEnd_ = time;
		/* An end was chosen explicitly, so the clip is fixed from now on. */
		selectionFollowsLive_ = false;
	} else {
		QWidget::mouseDoubleClickEvent(event);
		return;
	}

	update();
	emit SelectionChanged(selectionStart_, selectionEnd_);
	event->accept();
}

void OBSReplayTimeline::wheelEvent(QWheelEvent *event)
{
	const int delta = event->angleDelta().y();
	if (delta == 0 || rangeEnd_ <= rangeStart_) {
		event->ignore();
		return;
	}

	const int64_t full = FullAxisSpan() + AxisLead() * 2;
	if (full <= 0) {
		event->ignore();
		return;
	}

	const int left = AxisLeft();
	const int width = AxisWidth();
	if (width <= 0) {
		event->ignore();
		return;
	}

	/* Keep the moment under the cursor where it is, the way zooming a waveform
	 * works: the cursor is the pivot, not the edge. */
	const int x = qBound(left, (int)event->position().x(), left + width);
	const double ratio = (double)(x - left) / (double)width;

	const int64_t span = AxisSpan();
	const int64_t pivot = AxisStart() + (int64_t)(ratio * (double)span);
	const double factor = delta > 0 ? 0.75 : 1.35;
	/* A buffer shorter than the zoom floor must not make qBound's lower bound
	 * larger than its upper bound. */
	const int64_t lower = qMin(kMinZoomSpan, full);
	const int64_t next = qBound(lower, (int64_t)((double)span * factor), full);

	if (frozen_) {
		/* Zooming a pinned axis only changes how much of it is shown; the window
		 * still ends at the pinned end, so the markers stay put. */
		if (next == span) {
			event->ignore();
			return;
		}

		frozenSpan_ = next;
		frozenEnd_ = qMin(rangeEnd_, pivot + (int64_t)((1.0 - ratio) * (double)next));
		update();
		event->accept();
		return;
	}

	zoomSpan_ = next >= full ? 0 : next;
	if (zoomSpan_ == 0) {
		axisEnd_ = LiveAxisEnd();
	} else {
		int64_t end = pivot - (int64_t)(ratio * (double)next) + next;
		end = qBound(rangeStart_, end, LiveAxisEnd());
		axisEnd_ = end;
	}

	update();
	event->accept();
}

void OBSReplayTimeline::ResetZoom()
{
	const bool changed = zoomSpan_ != 0;
	zoomSpan_ = 0;
	axisEnd_ = LiveAxisEnd();

	/* Also drop a zoom that was made while the axis was pinned, so the live view
	 * really is the whole buffer again. */
	frozenSpan_ = FullAxisSpan() + AxisLead() * 2;

	if (changed) {
		update();
	}
}

void OBSReplayTimeline::leaveEvent(QEvent *event)
{
	hovering_ = false;
	update();
	QWidget::leaveEvent(event);
}

/* ------------------------------------------------------------------------- */
/* Docked panel                                                              */
/* ------------------------------------------------------------------------- */

OBSReplayPanel::OBSReplayPanel(QWidget *parent) : QWidget(parent), ui(new Ui::OBSReplayPanel)
{
	/* The panel is a widget of OBSBasic.ui: it has its own row in the preview grid,
	 * directly under the preview's control row, so it never covers the program
	 * output and needs no native window of its own. It may be squeezed when the
	 * column is short, but never grows past the height of its own rows. Its control
	 * row is declared in OBSReplayPanel.ui. */
	ui->setupUi(this);

	setAutoFillBackground(false);
	setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);

	/* Alias the widgets the form just created; they stay owned by the panel. The
	 * rate picker, export-all, go-live and export-selection buttons sit in the
	 * preview's control row and arrive with SetPreviewRowControls() instead. */
	cacheLabel_ = ui->replayCacheLabel;
	timeline_ = ui->replayTimeline;
	prevButton_ = ui->replayPrevButton;
	nextButton_ = ui->replayNextButton;
	playButton_ = ui->replayPlayButton;

	const int iconSize = style()->pixelMetric(QStyle::PM_SmallIconSize);
	/* The row sits under the preview, so its icons stay one step smaller than the
	 * preview's own controls. */
	const int navIconSize = qMax(10, iconSize - 4);
	const QSize navIcon(navIconSize, navIconSize);

	/* One icon family for the whole strip: the theme's own media glyphs, so the
	 * steps, the saves and "go live" share stroke weight and corner rounding
	 * instead of mixing Qt's filled pixmaps with outline SVGs. */
	prevButton_->setIconSize(navIcon);
	prevButton_->setIcon(ThemeIcon("media/media_previous.svg"));
	nextButton_->setIconSize(navIcon);
	nextButton_->setIcon(ThemeIcon("media/media_next.svg"));
	playButton_->setIconSize(navIcon);
	playButton_->setIcon(ThemeIcon("media/media_play.svg"));

	cacheLabel_->hide();
	UpdateSecondaryTextColors();

	/* The timeline fills the left of the row while the buttons stay fixed-width. */
	ui->replayTimelineRow->setStretch(0, 1);

	connect(timeline_, &OBSReplayTimeline::PositionChanged, this, &OBSReplayPanel::PositionChanged);
	connect(timeline_, &OBSReplayTimeline::SelectionChanged, this, &OBSReplayPanel::SelectionChanged);
	connect(timeline_, &OBSReplayTimeline::GoLiveRequested, this, &OBSReplayPanel::GoLive);
	connect(timeline_, &OBSReplayTimeline::MarkerDoubleClicked, this, &OBSReplayPanel::MarkerDoubleClicked);
	connect(prevButton_, &QToolButton::clicked, this, &OBSReplayPanel::PreviousKeyframe);
	connect(nextButton_, &QToolButton::clicked, this, &OBSReplayPanel::NextKeyframe);
	connect(playButton_, &QToolButton::clicked, this, &OBSReplayPanel::TogglePlayback);

	infoTimer_.setInterval(1000);
	connect(&infoTimer_, &QTimer::timeout, this, &OBSReplayPanel::RefreshInfo);

	fullFrameTimer_.setInterval(50);
	connect(&fullFrameTimer_, &QTimer::timeout, this, &OBSReplayPanel::PollFullFrame);

	exportTimer_.setInterval(200);
	connect(&exportTimer_, &QTimer::timeout, this, &OBSReplayPanel::PollExport);

	/* 60 Hz is the usual output cadence; the target moment comes from the wall
	 * clock, so a missed tick only repeats the previous frame. A coarse timer is
	 * quantised by the platform timer resolution, which turns into visible
	 * repeats at this interval. */
	playbackTimer_.setTimerType(Qt::PreciseTimer);
	playbackTimer_.setInterval(16);
	connect(&playbackTimer_, &QTimer::timeout, this, &OBSReplayPanel::PlaybackTick);

	/* The panel keeps its row in the preview grid for the whole session; folding
	 * it is what gives the space back, so a collapsed panel is simply zero height
	 * instead of a hidden widget. The compactness rules need the final width,
	 * which the first layout pass provides, so re-run them once the event loop
	 * has sized the panel. */
	UpdateCollapsedState();
	QTimer::singleShot(0, this, [this]() { UpdateCompactness(); });
}

void OBSReplayPanel::SetContext(OBSBasic *main, OBSQTDisplay *preview)
{
	main_ = main;
	preview_ = preview;

	if (!preview_) {
		return;
	}

	/* A recreated display destroys its draw callbacks; drop the handle and put the
	 * reviewed frame back on the new one, so moving the window between monitors
	 * does not require another seek to see it again. */
	connect(preview_, &OBSQTDisplay::DisplayCreated, this, [this](OBSQTDisplay *) {
		reviewDisplay_ = nullptr;
		/* Re-attaches only while a historical moment is being reviewed. */
		UpdateReviewState();
	});
}

void OBSReplayPanel::SetPreviewRowControls(QToolButton *collapseButton, QComboBox *speedCombo,
					   QToolButton *saveAllButton, QToolButton *goLiveButton,
					   QToolButton *exportButton)
{
	collapseButton_ = collapseButton;
	speedCombo_ = speedCombo;
	saveAllButton_ = saveAllButton;
	goLiveButton_ = goLiveButton;
	exportButton_ = exportButton;

	const int iconSize = style()->pixelMetric(QStyle::PM_SmallIconSize);
	/* The row sits under the preview, so its icons stay one step smaller than the
	 * preview's own controls. */
	const int navIconSize = qMax(10, iconSize - 4);
	const QSize navIcon(navIconSize, navIconSize);

	if (saveAllButton_) {
		/* Saves the whole cached replay; the button lives in the preview's control
		 * row now, next to the selection export. */
		saveAllButton_->setIconSize(navIcon);
		saveAllButton_->setToolButtonStyle(Qt::ToolButtonIconOnly);
		saveAllButton_->setIcon(ThemeIcon("replay-save-all.svg"));
		connect(saveAllButton_, &QToolButton::clicked, this, &OBSReplayPanel::SaveReplay);
	}

	if (goLiveButton_) {
		goLiveButton_->setIconSize(navIcon);
		goLiveButton_->setIcon(ThemeIcon("media/media_pause.svg"));
		connect(goLiveButton_, &QToolButton::clicked, this, &OBSReplayPanel::ToggleLivePause);
	}

	if (exportButton_) {
		/* The button is driven by an action so UpdateControls() can enable it from
		 * the timeline selection. */
		exportAction_ = new QAction(QTStr("Basic.Main.Preview.Replay.ExportSelection"), this);
		exportAction_->setEnabled(false);
		exportAction_->setIcon(ThemeIcon("replay-save-selection.svg"));
		connect(exportAction_, &QAction::triggered, this, &OBSReplayPanel::ExportSelection);
		exportButton_->setIconSize(navIcon);
		exportButton_->setToolButtonStyle(Qt::ToolButtonIconOnly);
		exportButton_->setDefaultAction(exportAction_);
	}

	if (speedCombo_) {
		/* Playback speed; the player is muted, so this only scales the wall clock
		 * the frames are paced against. The items are declared in
		 * OBSReplayControls.ui. */
		speedCombo_->setCurrentIndex(1);
		speedCombo_->setFocusPolicy(Qt::NoFocus);
		speedCombo_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
		speedCombo_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
		connect(speedCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
			&OBSReplayPanel::PlaybackSpeedChanged);
	}

	if (!collapseButton_) {
		return;
	}

	connect(collapseButton_, &QToolButton::clicked, this, &OBSReplayPanel::ToggleCollapsed);
	/* The fold button is a themed tool button of the strip exactly like its
	 * neighbours, so the sheet owns its box; only the glyph is set here, at the
	 * same size the other strip icons use. Forcing a fixed size of our own fought
	 * the sheet's min/max-height and left the button clipped to a sliver. */
	collapseButton_->setToolButtonStyle(Qt::ToolButtonIconOnly);
	collapseIconSide_ = navIconSize;
	/* The fold button follows the session like the rest of the row: it only shows
	 * while the replay buffer runs, and then stays visible even when the timeline
	 * row it folds is collapsed. */
	collapseButton_->setVisible(visible_);
	ApplyCollapseIcon();
}

void OBSReplayPanel::ApplyCollapseIcon()
{
	if (!collapseButton_) {
		return;
	}

	const QIcon base = ThemeIcon(collapsed_ ? "up.svg" : "down.svg");
	const QSize side(collapseIconSide_, collapseIconSide_);
	collapseButton_->setIconSize(side);

	/* The glyph is rasterized so the theme's icon-size cannot blow it up again,
	 * but it has to keep the widget's device pixel ratio or it looks blurry on a
	 * scaled display. */
	const qreal dpr = devicePixelRatioF();
	QPixmap pixmap = base.pixmap(side, dpr);
	pixmap.setDevicePixelRatio(dpr);
	collapseButton_->setIcon(QIcon(pixmap));
}

OBSReplayPanel::~OBSReplayPanel()
{
	/* Stop drawing into the preview before this object goes away. The display
	 * may already be gone (OBSBasic::OBSClose destroys it first); in that case
	 * its callback list went away with it. */
	if (preview_) {
		obs_display_t *display = preview_->GetDisplay();
		if (display && display == reviewDisplay_) {
			obs_display_remove_draw_callback(display, DrawReviewFrame, this);
		}
	}
	reviewDisplay_ = nullptr;

	{
		std::lock_guard<std::mutex> lock(reviewMutex_);
		reviewActive_ = false;
		reviewPending_ = QImage();
	}

	if (reviewTexture_) {
		obs_enter_graphics();
		gs_texture_destroy(reviewTexture_);
		obs_leave_graphics();
		reviewTexture_ = nullptr;
	}

	/* The fold button belongs to the ui, next to the preview's control row, and
	 * goes away with the window; the weak pointer is only cleared here. */
	collapseButton_ = nullptr;
}

void OBSReplayPanel::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	UpdateCompactness();
}

void OBSReplayPanel::changeEvent(QEvent *event)
{
	QWidget::changeEvent(event);

	if (event->type() == QEvent::PaletteChange) {
		UpdateSecondaryTextColors();
		/* The chevron is a cached raster of a theme glyph, so it has to be
		 * rebuilt with the new theme's colors instead of keeping the old ones. */
		ApplyCollapseIcon();
	} else if (event->type() == QEvent::StyleChange) {
		/* A new sheet recolours the glyph; the box itself is the sheet's job. */
		ApplyCollapseIcon();
	}
}

void OBSReplayPanel::Start()
{
	if (visible_) {
		return;
	}

	visible_ = true;
	/* A new replay session starts at the live edge even when the
	 * previous one was left parked in the middle of the buffer. */
	followLive_ = true;
	positionUsec_ = 0;
	timeline_->ResetZoom();

	/* Starting the replay buffer unfolds the timeline row and puts the control
	 * strip on screen; stopping it folds the timeline and hides the strip,
	 * including the fold button. */
	collapsed_ = false;
	UpdateCollapsedState();
	infoTimer_.start();
	RefreshInfo();
}

void OBSReplayPanel::Stop()
{
	visible_ = false;
	PausePlayback();
	/* Stopping the buffer folds the timeline row and hides the whole control
	 * strip, fold button included. */
	collapsed_ = true;
	HidePanel();
}

bool OBSReplayPanel::Active() const
{
	return main_ && main_->ReplayBufferActive();
}

bool OBSReplayPanel::Reviewing() const
{
	/* Same 200 ms window as followLive_: at the live edge the program preview
	 * already shows this moment, so the canvas does not need a frozen frame. */
	return visible_ && Active() && rangeEndUsec_ > rangeStartUsec_ && positionUsec_ < rangeEndUsec_ - 200000;
}

void OBSReplayPanel::UpdateReviewState()
{
	const bool reviewing = Reviewing();

	/* Attach lazily so this callback is registered after the one that draws
	 * the live preview, which makes the reviewed frame land on top of it. It is
	 * re-checked every time because the preview recreates its display when the
	 * window moves between monitors or the scaling mode changes, and the old
	 * callback list dies with it. */
	if (reviewing) {
		AttachReviewDisplay(preview_);
	} else {
		/* The live program is on the canvas again, so any stale-frame warning
		 * would describe a picture that is no longer shown. */
		SetReviewStale(false);
	}

	SetReviewActive(reviewing);

	/* Parked on a historical moment the axis is pinned, so the ruler slides and
	 * the playhead keeps its screen position; going live releases it again. */
	timeline_->SetFrozen(reviewing);

	/* The rate picker is only shown while reviewing, so entering or leaving that
	 * state has to re-run the compactness rules. */
	UpdateCompactness();
}

void OBSReplayPanel::AttachReviewDisplay(OBSQTDisplay *display)
{
	if (!display) {
		return;
	}

	obs_display_t *handle = display->GetDisplay();
	if (!handle || handle == reviewDisplay_) {
		return;
	}

	reviewDisplay_ = handle;
	obs_display_add_draw_callback(handle, DrawReviewFrame, this);
}

void OBSReplayPanel::SetReviewActive(bool active)
{
	std::lock_guard<std::mutex> lock(reviewMutex_);

	if (reviewActive_ == active) {
		return;
	}

	reviewActive_ = active;
	/* The texture itself is released by the draw callback on the graphics
	 * thread, where the graphics context is guaranteed to be current. */
	if (!active) {
		reviewPending_ = QImage();
	}
}

void OBSReplayPanel::SetReviewFrame(const QImage &image)
{
	if (image.isNull()) {
		return;
	}

	QImage frame = image;
	if (frame.format() != QImage::Format_RGBA8888) {
		frame = frame.convertToFormat(QImage::Format_RGBA8888);
	}

	std::lock_guard<std::mutex> lock(reviewMutex_);
	reviewActive_ = true;
	reviewClear_ = false;
	reviewPending_ = frame;
}

void OBSReplayPanel::ClearReviewFrame()
{
	std::lock_guard<std::mutex> lock(reviewMutex_);
	reviewPending_ = QImage();
	reviewClear_ = true;
}

void OBSReplayPanel::DrawReviewFrame(void *param, uint32_t cx, uint32_t cy)
{
	if (param) {
		static_cast<OBSReplayPanel *>(param)->RenderReviewFrame(cx, cy);
	}
}

/* Runs on the graphics thread with the graphics context current: the reviewed
 * frame is uploaded as a texture and drawn into the preview's own surface, so
 * no window is stacked on top of the canvas. */
void OBSReplayPanel::RenderReviewFrame(uint32_t cx, uint32_t cy)
{
	QImage pending;
	bool active;
	bool clear;

	{
		std::lock_guard<std::mutex> lock(reviewMutex_);
		active = reviewActive_;
		clear = reviewClear_;
		reviewClear_ = false;
		if (!reviewPending_.isNull()) {
			pending = reviewPending_;
			reviewPending_ = QImage();
		}
	}

	if (!active) {
		if (reviewTexture_) {
			gs_texture_destroy(reviewTexture_);
			reviewTexture_ = nullptr;
		}
		return;
	}

	/* A cleared moment drops the frame; if a new one arrived in the same tick
	 * the texture is rebuilt right below. */
	if (clear && reviewTexture_) {
		gs_texture_destroy(reviewTexture_);
		reviewTexture_ = nullptr;
	}

	if (!pending.isNull()) {
		/* Always rebuild the texture from the new frame. Reusing it with
		 * gs_texture_set_image only works for GS_DYNAMIC textures: the D3D11
		 * backend maps with D3D11_MAP_WRITE_DISCARD and silently gives up on
		 * a default-usage texture, which left the first reviewed frame on the
		 * canvas. A frame only arrives once per click, so the cost is noise. */
		if (reviewTexture_) {
			gs_texture_destroy(reviewTexture_);
			reviewTexture_ = nullptr;
		}

		const uint8_t *data = pending.constBits();
		reviewTexture_ =
			gs_texture_create((uint32_t)pending.width(), (uint32_t)pending.height(), GS_RGBA, 1, &data, 0);
	}

	if (!reviewTexture_ || !cx || !cy) {
		return;
	}

	if (!gs_texture_get_width(reviewTexture_) || !gs_texture_get_height(reviewTexture_)) {
		return;
	}

	obs_video_info ovi;
	if (!obs_get_video_info(&ovi) || !ovi.base_width || !ovi.base_height) {
		return;
	}

	/* Draw with the program's own geometry: the viewport and projection
	 * OBSBasic::RenderMain uses for the live picture. Scaling the frame to fit
	 * the whole display instead made the reviewed moment jump in size whenever
	 * the preview was zoomed or scrolled. */
	int x = 0;
	int y = 0;
	int width = 0;
	int height = 0;
	main_->GetDisplayRect(x, y, width, height);
	if (width <= 0 || height <= 0) {
		/* The main window has not laid the preview out yet. */
		x = 0;
		y = 0;
		width = (int)cx;
		height = (int)cy;
	}

	gs_viewport_push();
	gs_projection_push();
	gs_ortho(0.0f, (float)ovi.base_width, 0.0f, (float)ovi.base_height, -100.0f, 100.0f);
	gs_set_viewport(x, y, width, height);

	const bool linearSrgb = gs_get_linear_srgb();
	const bool previousSrgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(linearSrgb);

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");
	if (linearSrgb) {
		gs_effect_set_texture_srgb(image, reviewTexture_);
	} else {
		gs_effect_set_texture(image, reviewTexture_);
	}

	while (gs_effect_loop(effect, "Draw")) {
		gs_draw_sprite(reviewTexture_, 0, ovi.base_width, ovi.base_height);
	}

	gs_enable_framebuffer_srgb(previousSrgb);
	gs_projection_pop();
	gs_viewport_pop();
}

void OBSReplayPanel::HidePanel()
{
	infoTimer_.stop();
	fullFrameTimer_.stop();
	exportTimer_.stop();

	CancelFullFrame();
	SetReviewStale(false);
	timeline_->ClearSelection();
	exportRunning_ = false;
	followLive_ = true;
	positionUsec_ = 0;
	positionAnchorUsec_ = -1;
	selectionAnchorUsec_ = -1;
	selectionAnchorPending_ = false;
	timeline_->SetMaxDuration(0);
	if (exportAction_)
		exportAction_->setEnabled(false);

	/* Stop() must leave the canvas showing the live program again even when
	 * the panel is folded right after this. */
	SetReviewActive(false);

	UpdateCollapsedState();
}

void OBSReplayPanel::UpdatePanelHeight()
{
	/* Hiding rows changes the layout's size hint, but the preview column only
	 * re-reads a child's height once the layouts above it are invalidated
	 * explicitly, so every layout between the panel and the window is marked
	 * dirty. */
	if (QLayout *panelLayout = layout()) {
		panelLayout->invalidate();
	}

	for (QWidget *widget = parentWidget(); widget; widget = widget->parentWidget()) {
		if (QLayout *outerLayout = widget->layout()) {
			outerLayout->invalidate();
		}
	}

	updateGeometry();
}

void OBSReplayPanel::UpdateCompactness()
{
	/* Fold controls by priority instead of squeezing them when the preview
	 * column gets narrow. The thresholds follow the docked panel width, which
	 * is the preview width plus the zoom row underneath it. */
	const bool expanded = !collapsed_;
	const bool wideEnough = this->width() >= 520;
	prevButton_->setVisible(expanded && wideEnough);
	nextButton_->setVisible(expanded && wideEnough);
	/* The rate picker only matters while a past moment is being reviewed; at the
	 * live edge there is nothing to play at a different speed. It is the first
	 * thing to go when the row gets tight, while the play button stays, because it
	 * is the primary control. It sits in the preview's control row, so it also
	 * waits for a running session. */
	if (speedCombo_)
		speedCombo_->setVisible(Reviewing() && this->width() >= 440);
}

void OBSReplayPanel::UpdateCollapsedState()
{
	ApplyCollapseIcon();

	/* Only the timeline row folds. The buttons in the preview's control row follow
	 * the session instead: they all appear when the buffer starts and disappear
	 * when it stops, so folding the timeline leaves them on screen. */
	timeline_->setVisible(!collapsed_);
	prevButton_->setVisible(!collapsed_);
	nextButton_->setVisible(!collapsed_);
	playButton_->setVisible(!collapsed_);
	if (collapseButton_)
		collapseButton_->setVisible(visible_);
	if (saveAllButton_)
		saveAllButton_->setVisible(visible_);
	if (exportButton_)
		exportButton_->setVisible(visible_);
	if (goLiveButton_)
		goLiveButton_->setVisible(visible_);

	/* The transient export status lives in the timeline row, so it folds with it. */
	cacheLabel_->setVisible(!collapsed_ && exportRunning_);

	/* With the rows hidden the margins and the gap between them were the only
	 * thing left of the panel, so they go too and the strip collapses to nothing. */
	if (QLayout *panelLayout = layout()) {
		panelLayout->setContentsMargins(0, collapsed_ ? 0 : kPanelTopMargin, 0,
						collapsed_ ? 0 : kPanelBottomMargin);
		panelLayout->setSpacing(collapsed_ ? 0 : kPanelSpacing);
	}

	/* The panel height follows the rows that are still visible, so folding it
	 * gives the preview its space back instead of leaving an empty strip. */
	UpdateCompactness();
	UpdatePanelHeight();
}

void OBSReplayPanel::UpdateSecondaryTextColors()
{
	QPalette secondary = palette();
	secondary.setColor(QPalette::WindowText, palette().color(QPalette::Disabled, QPalette::WindowText));
	cacheLabel_->setPalette(secondary);
}

void OBSReplayPanel::ToggleCollapsed()
{
	/* Folds or unfolds the timeline row only; the buttons in the preview's
	 * control row and the running replay buffer are left alone. */
	collapsed_ = !collapsed_;
	UpdateCollapsedState();
}

void OBSReplayPanel::RefreshInfo()
{
	if (!visible_) {
		return;
	}

	if (!Active()) {
		/* Whether the strip is on screen is decided by Start() and Stop() alone.
		 * A tick that lands before the output reports itself active only drops the
		 * reviewed frame; it never takes the strip off screen. */
		SetReviewActive(false);
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		SetReviewActive(false);
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	calldata_t cd = {0};
	proc_handler_call(ph, REPLAY_PROC_GET_INFO, &cd);

	const int64_t start = calldata_int(&cd, "start_time_usec");
	const int64_t end = calldata_int(&cd, "end_time_usec");
	const long long count = calldata_int(&cd, "keyframe_count");
	const int64_t maxTime = calldata_int(&cd, "max_time_usec");
	calldata_free(&cd);

	bool resetZoom = false;

	if (count <= 0 || end <= start) {
		/* The buffer is running but has nothing to show yet. Keep an empty scale
		 * on screen instead of hiding the strip and popping it in later. */
		PausePlayback();
		rangeStartUsec_ = 0;
		rangeEndUsec_ = 0;
		positionUsec_ = 0;
		positionAnchorUsec_ = -1;
		selectionAnchorUsec_ = -1;
		selectionAnchorPending_ = false;
		timeline_->SetMaxDuration(maxTime);
		timeline_->SetRange(0, 0);
		timeline_->SetPosition(0);
		UpdateControls();
		SetReviewActive(false);
		SetReviewStale(false);
		return;
	}

	/* The oldest audio packet can sit slightly before zero (priming), and a
	 * negative start would show up as "-0.033s" on the scale and in the logs. */
	rangeStartUsec_ = qMax<int64_t>(0, start);
	rangeEndUsec_ = qMax<int64_t>(rangeStartUsec_, end);

	if (playbackPlaying_) {
		/* Playback owns the playhead for as long as it runs: even if the exposed
		 * window has rolled past it, the pinned packets are still there and the
		 * next decoded frame moves the position forward. */
		positionAnchorUsec_ = -1;
	} else if (followLive_) {
		positionUsec_ = rangeEndUsec_;
		positionAnchorUsec_ = -1;
	} else if (positionUsec_ < rangeStartUsec_ || positionUsec_ > rangeEndUsec_) {
		/* The rolling window dropped the moment being reviewed. Follow live again
		 * and bring the axis back to the live window, instead of leaving a zoom
		 * parked somewhere in the past. */
		positionUsec_ = rangeEndUsec_;
		followLive_ = true;
		positionAnchorUsec_ = -1;
		resetZoom = true;
	} else if (positionAnchorUsec_ >= 0 && KeyframeAnchorEvicted(ph, positionAnchorUsec_)) {
		/* The moment can still look inside the window while the keyframe it was
		 * snapped to has already been dropped; the picture under the playhead is
		 * no longer that moment. Treat it exactly like the position rolling out. */
		positionUsec_ = rangeEndUsec_;
		followLive_ = true;
		positionAnchorUsec_ = -1;
		resetZoom = true;
	}

	if (timeline_->HasSelection()) {
		/* The start's keyframe is resolved here, once, instead of on every drag
		 * event. Turning a start into an anchor on the refresh that follows the
		 * change keeps the cost to a lookup per second at most. */
		if (selectionAnchorPending_) {
			selectionAnchorUsec_ = KeyframeAnchorAt(ph, pendingSelectionStart_);
			selectionAnchorPending_ = false;
		}

		/* While an export runs the cache pauses eviction, so there is nothing to
		 * follow and the clip has to stay exactly as it is. */
		if (!exportRunning_) {
			const int64_t endAnchor = KeyframeAnchorAt(ph, timeline_->SelectionEnd());
			const bool startLost = selectionAnchorUsec_ < 0 ||
					       KeyframeAnchorEvicted(ph, selectionAnchorUsec_);

			if (startLost) {
				/* The GOP the start sat on rolled out. Instead of dropping the
				 * clip, follow the keyframes that survive: the oldest buffered
				 * one is the next survivor, and it is also exactly what an
				 * export snaps a start to, so both stay on the same frame. */
				selectionAnchorUsec_ = KeyframeAnchorAt(ph, rangeStartUsec_);
			}

			if (startLost &&
			    (selectionAnchorUsec_ < 0 || endAnchor < 0 || selectionAnchorUsec_ == endAnchor)) {
				/* The start has caught up with the end: both now resolve to the
				 * same keyframe, so the clip has collapsed and is no longer
				 * exportable. Only then does the panel return to live. */
				timeline_->ClearSelection();
				selectionAnchorUsec_ = -1;
				selectionAnchorPending_ = false;
				positionUsec_ = rangeEndUsec_;
				followLive_ = true;
				positionAnchorUsec_ = -1;
				resetZoom = true;
			}
		}
	} else {
		selectionAnchorUsec_ = -1;
		selectionAnchorPending_ = false;
	}

	/* The axis is built from the configured limit, not from the length that
	 * happens to be buffered, so the scale does not grow while it fills up. */
	timeline_->SetMaxDuration(maxTime);
	timeline_->SetRange(rangeStartUsec_, rangeEndUsec_);
	if (resetZoom) {
		timeline_->ResetZoom();
	}
	timeline_->SetPosition(positionUsec_);
	/* The timeline keeps a clip that ends at the live edge pinned to it; nothing
	 * is mirrored here, and an explicit end stays where the user put it. */

	UpdateLabels();
	UpdateControls();

	/* The strip stays where Start() put it: a refresh only updates the content of
	 * the rows, never whether the strip is on screen. */

	/* The rolling window may have dropped the reviewed position and pulled the
	 * playhead back to the live edge; the canvas has to follow that. */
	UpdateReviewState();
}

void OBSReplayPanel::UpdateLabels()
{
	/* The axis and its markers carry the timing; the only text left is status,
	 * and it takes no room when idle. */
	QString text;
	if (exportRunning_) {
		text = QTStr("Basic.Main.Preview.Replay.Exporting");
	} else if (reviewStale_) {
		/* The canvas keeps the previous frame when decoding fails; say so instead
		 * of leaving the user with a picture that does not match the playhead. */
		text = QTStr("Basic.Main.Preview.Replay.StaleFrame");
	}

	cacheLabel_->setText(text);
	/* Same rule as UpdateCollapsedState: the status lives in a folded row. */
	cacheLabel_->setVisible(!collapsed_ && !text.isEmpty());
}

void OBSReplayPanel::SetReviewStale(bool stale)
{
	/* At the live edge the canvas shows the program, not a reviewed frame, so
	 * there is no stale picture to warn about. */
	if (stale && !Reviewing()) {
		stale = false;
	}

	if (reviewStale_ == stale) {
		return;
	}

	reviewStale_ = stale;
	UpdateLabels();
}

void OBSReplayPanel::UpdateControls()
{
	const bool usable = Active() && !exportRunning_;

	timeline_->setEnabled(usable);
	prevButton_->setEnabled(usable);
	nextButton_->setEnabled(usable);
	if (saveAllButton_)
		saveAllButton_->setEnabled(usable);
	const bool playable = usable && rangeEndUsec_ > rangeStartUsec_;
	playButton_->setEnabled(playable);
	if (speedCombo_)
		speedCombo_->setEnabled(playable);
	UpdatePlayButton();
	UpdateGoLiveState();
	if (exportAction_)
		exportAction_->setEnabled(usable && timeline_->HasSelection());
}

void OBSReplayPanel::UpdateGoLiveState()
{
	const bool usable = Active() && !exportRunning_;
	const bool parked = Reviewing();

	if (!goLiveButton_)
		return;
	goLiveButton_->setEnabled(usable);
	/* Parked in the past the button means "jump back to live", a skip to the end of
	 * the buffer; at the live edge it parks the view instead. The skip glyph is
	 * deliberately not the playback one, so the two actions never show the same
	 * triangle. */
	goLiveButton_->setIcon(ThemeIcon(parked ? "replay-go-live.svg" : "media/media_pause.svg"));
}

void OBSReplayPanel::ToggleLivePause()
{
	if (!Active() || exportRunning_) {
		return;
	}

	if (playbackPlaying_) {
		PausePlayback();
	}

	if (Reviewing()) {
		GoLive();
		return;
	}

	/* Park a moment behind the live edge so the frozen frame is actually shown:
	 * right at rangeEnd the program preview still owns the canvas. */
	followLive_ = false;
	positionUsec_ = qMax(rangeStartUsec_, rangeEndUsec_ - 500000);
	timeline_->SetPosition(positionUsec_);
	UpdateLabels();
	UpdateGoLiveState();
	UpdateReviewState();
	RequestFrame();
}

void OBSReplayPanel::PositionChanged(qint64 position_usec, bool finished)
{
	if (!visible_ || !Active()) {
		return;
	}

	/* Scrubbing takes the playhead away from playback; the session stops and the
	 * next play press seeks from wherever the user leaves it. */
	if (playbackPlaying_) {
		PausePlayback();
	}

	positionUsec_ = qBound(rangeStartUsec_, position_usec, rangeEndUsec_);
	if (!finished) {
		/* The playhead is under the cursor, not parked on a keyframe. */
		positionAnchorUsec_ = -1;
	}
	const bool wasFollowingLive = followLive_;
	followLive_ = positionUsec_ >= rangeEndUsec_ - 200000;
	if (!wasFollowingLive && followLive_) {
		/* Dragged back to the live edge: the axis has to show the live window
		 * again instead of staying zoomed where the review started. */
		timeline_->ResetZoom();
	}

	UpdateLabels();
	UpdateGoLiveState();
	/* Selecting a historical moment also puts that moment on the big canvas;
	 * back at the live edge the program preview takes over again. */
	UpdateReviewState();

	/* Refresh the picture while the playhead moves, not just on release. The
	 * plugin keeps only the newest request, so a short throttle is enough to
	 * keep the decoder from being flooded. */
	if (finished) {
		RequestFrame();
	} else if (!fullFramePending_) {
		/* Ask for the next frame as soon as the previous one arrived. The plugin
		 * keeps only the newest request, so asking again while one was still
		 * decoding threw that frame away - which is why the picture only caught
		 * up once the drag stopped. */
		RequestFrame(false);
	}
}

void OBSReplayPanel::SelectionChanged(qint64 start_usec, qint64 end_usec)
{
	Q_UNUSED(end_usec);

	/* Resolve the start's keyframe on the next info refresh, not on every drag
	 * event; a cleared clip drops the anchor immediately. */
	if (timeline_->HasSelection()) {
		pendingSelectionStart_ = start_usec;
		selectionAnchorPending_ = true;
	} else {
		selectionAnchorUsec_ = -1;
		selectionAnchorPending_ = false;
	}

	/* The timeline already holds the selection; only the button state depends on
	 * it, and the export resolves the range against the cache. */
	UpdateControls();
}

void OBSReplayPanel::RequestFrame(bool snap)
{
	if (!visible_ || !Active()) {
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	/* The cache answers with the frame under the playhead; this lookup only tells
	 * whether the moment is still inside a GOP at all. */
	calldata_t query = {0};
	calldata_set_int(&query, "time_usec", positionUsec_);
	proc_handler_call(ph, REPLAY_PROC_FIND_KEYFRAME, &query);

	const long long ordinal = calldata_int(&query, "ordinal");
	const int64_t dts = calldata_int(&query, "dts_usec");
	calldata_free(&query);

	if (ordinal < 0) {
		/* Nothing decodable at this position; drop the stale frame so the
		 * canvas falls back to the live picture, and cancel the request that is
		 * still in flight so it cannot paint the previous position later. */
		CancelFullFrame();
		ClearReviewFrame();
		SetReviewStale(false);
		positionAnchorUsec_ = -1;
		return;
	}

	/* Remember which keyframe the playhead is parked on. Mid-drag the playhead
	 * follows the cursor, so there is no anchor to keep until the click settles. */
	positionAnchorUsec_ = snap ? dts : -1;

	/* A released click lands on the keyframe whose picture is shown; mid-drag the
	 * playhead stays under the cursor. */
	if (snap) {
		const int64_t snapped = qBound(rangeStartUsec_, dts, rangeEndUsec_);
		if (snapped != positionUsec_) {
			positionUsec_ = snapped;
			followLive_ = snapped >= rangeEndUsec_ - 200000;
			timeline_->SetPosition(snapped);
			UpdateLabels();
			UpdateGoLiveState();
			UpdateReviewState();
		}
	}

	RequestFullFrame(dts);
}

void OBSReplayPanel::RequestFullFrame(int64_t time_usec)
{
	if (!visible_ || !Active()) {
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	const uint64_t requestId = ++fullFrameRequestId_;

	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", time_usec);
	calldata_set_int(&cd, "request_id", (long long)requestId);
	proc_handler_call(ph, REPLAY_PROC_REQUEST_FULL_FRAME, &cd);
	const long long accepted = calldata_int(&cd, "accepted");
	calldata_free(&cd);

	if (!accepted) {
		SetReviewStale(true);
		return;
	}

	fullFramePending_ = true;
	pendingFullFrameId_ = requestId;

	fullFrameElapsed_.restart();
	fullFrameTimer_.start();
}

void OBSReplayPanel::CancelFullFrame()
{
	fullFramePending_ = false;
	fullFrameTimer_.stop();
}

void OBSReplayPanel::PollFullFrame()
{
	if (!fullFramePending_) {
		fullFrameTimer_.stop();
		return;
	}

	if (!visible_ || !Active()) {
		CancelFullFrame();
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		CancelFullFrame();
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	calldata_t query = {0};
	calldata_set_int(&query, "request_id", (long long)pendingFullFrameId_);
	calldata_set_int(&query, "capacity", 0);
	calldata_set_ptr(&query, "dst", nullptr);
	proc_handler_call(ph, REPLAY_PROC_COPY_FULL_FRAME, &query);

	const int status = (int)calldata_int(&query, "status");
	const int width = (int)calldata_int(&query, "width");
	const int height = (int)calldata_int(&query, "height");
	const long long size = calldata_int(&query, "size");
	calldata_free(&query);

	if (status == REPLAY_FRAME_PENDING) {
		if (fullFrameElapsed_.elapsed() > 3000) {
			blog(LOG_INFO, "[replay] review: decode timed out");
			CancelFullFrame();
			SetReviewStale(true);
		}
		return;
	}

	fullFrameTimer_.stop();
	fullFramePending_ = false;

	if (status == REPLAY_FRAME_FAILED || size <= 0 || width <= 0 || height <= 0) {
		SetReviewStale(true);
		return;
	}

	QImage image(width, height, QImage::Format_RGBA8888);
	if (image.isNull()) {
		SetReviewStale(true);
		return;
	}

	calldata_t copy = {0};
	calldata_set_int(&copy, "request_id", (long long)pendingFullFrameId_);
	calldata_set_int(&copy, "capacity", (long long)image.sizeInBytes());
	calldata_set_ptr(&copy, "dst", image.bits());
	proc_handler_call(ph, REPLAY_PROC_COPY_FULL_FRAME, &copy);

	const int copyStatus = (int)calldata_int(&copy, "status");
	const long long copied = calldata_int(&copy, "size");
	calldata_free(&copy);

	if (copyStatus != REPLAY_FRAME_READY || copied <= 0) {
		SetReviewStale(true);
		return;
	}

	/* The canvas only shows this frame while the playhead is off the live
	 * edge; at the live edge the program preview is already correct. */
	if (Reviewing()) {
		SetReviewStale(false);
		SetReviewFrame(image);
	}
}

void OBSReplayPanel::TogglePlayback()
{
	if (playbackPlaying_) {
		PausePlayback();
	} else {
		StartPlayback();
	}
}

void OBSReplayPanel::StartPlayback()
{
	if (!visible_ || !Active() || exportRunning_ || rangeEndUsec_ <= rangeStartUsec_) {
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}
	proc_handler_t *ph = obs_output_get_proc_handler(output);

	/* At the newest frame there is nothing ahead to play, so the whole buffered
	 * span starts over; anywhere else playback resumes from the playhead. */
	int64_t start = qBound(rangeStartUsec_, positionUsec_, rangeEndUsec_);
	if (!Reviewing() || start >= rangeEndUsec_ - 200000) {
		start = rangeStartUsec_;
	}

	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", start);
	proc_handler_call(ph, REPLAY_PROC_PLAYER_START, &cd);
	const bool accepted = calldata_int(&cd, "accepted") != 0;
	calldata_free(&cd);
	if (!accepted) {
		return;
	}

	/* The end is the newest frame at the moment play was pressed. Holding it
	 * fixed keeps 1x playback able to catch up, which it never could against an
	 * edge that keeps moving while the buffer records. The cached range is only
	 * refreshed once a second, so ask for the current end instead of losing up
	 * to a second of the newest frames. */
	int64_t end = rangeEndUsec_;
	calldata_t info = {0};
	proc_handler_call(ph, REPLAY_PROC_GET_INFO, &info);
	const int64_t freshEnd = calldata_int(&info, "end_time_usec");
	calldata_free(&info);
	end = qMax(end, freshEnd);
	if (end > rangeEndUsec_) {
		rangeEndUsec_ = end;
		timeline_->SetRange(rangeStartUsec_, rangeEndUsec_);
	}

	playbackSession_ = true;
	playbackPlaying_ = true;
	playbackLastUsec_ = -1;
	playbackOriginUsec_ = start;
	playbackTargetUsec_ = start;
	playbackEndUsec_ = end;
	playbackElapsed_.restart();

	positionUsec_ = start;
	followLive_ = false;
	positionAnchorUsec_ = -1;
	timeline_->SetPosition(start);
	UpdateLabels();
	UpdateGoLiveState();
	UpdateReviewState();
	UpdatePlayButton();
	UpdateControls();

	playbackTimer_.start();
}

void OBSReplayPanel::PausePlayback()
{
	if (!playbackPlaying_ && !playbackSession_) {
		return;
	}

	playbackPlaying_ = false;
	playbackTimer_.stop();
	StopPlaybackSession();
	UpdatePlayButton();
	UpdateControls();
}

void OBSReplayPanel::StopPlaybackSession()
{
	if (!playbackSession_) {
		return;
	}

	playbackSession_ = false;
	if (!main_) {
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (output) {
		calldata_t cd = {0};
		proc_handler_call(obs_output_get_proc_handler(output), REPLAY_PROC_PLAYER_STOP, &cd);
		calldata_free(&cd);
	}
}

void OBSReplayPanel::FinishPlayback()
{
	playbackPlaying_ = false;
	playbackTimer_.stop();
	StopPlaybackSession();

	/* Park the playhead on the frame that is actually on screen. Back at the live
	 * edge Reviewing() hands the canvas to the program preview, which shows the
	 * same moment. */
	if (playbackLastUsec_ >= 0) {
		positionUsec_ = qBound(rangeStartUsec_, playbackLastUsec_, rangeEndUsec_);
		followLive_ = positionUsec_ >= rangeEndUsec_ - 200000;
		positionAnchorUsec_ = -1;
		timeline_->SetPosition(positionUsec_);
	}

	UpdateLabels();
	UpdateGoLiveState();
	UpdateReviewState();
	UpdatePlayButton();
	UpdateControls();
}

void OBSReplayPanel::PlaybackTick()
{
	if (!playbackPlaying_) {
		playbackTimer_.stop();
		return;
	}

	if (!visible_ || !Active()) {
		FinishPlayback();
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		FinishPlayback();
		return;
	}

	/* The wall clock sets which moment is due; the decoded queue is consumed up
	 * to it, and the playhead follows the frame that was shown last. The target
	 * stops at the fixed end captured when playback started. */
	const int64_t elapsed = playbackElapsed_.elapsed();
	int64_t target = playbackOriginUsec_ + (int64_t)((double)elapsed * 1000.0 * playbackRate_);
	/* The rate above is what the user asked for, not what the decoder can
	 * produce. Held back here, the effective rate drops and playback stays
	 * continuous; otherwise the target runs away and the plugin cuts to a
	 * keyframe once the gap is large enough. */
	if (playbackLastUsec_ >= 0 && target - playbackLastUsec_ > kPlaybackLeadUsec) {
		target = playbackLastUsec_ + kPlaybackLeadUsec;
	}
	if (target > playbackEndUsec_) {
		target = playbackEndUsec_;
	}
	playbackTargetUsec_ = target;

	/* Once the target has reached the captured end, a frame queued past it (the
	 * buffer kept recording) means there is nothing left to show. */
	const bool atEnd = target >= playbackEndUsec_;

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	bool reachedEnd = false;

	for (int guard = 0; guard < 16; guard++) {
		calldata_t query = {0};
		calldata_set_int(&query, "capacity", 0);
		calldata_set_ptr(&query, "dst", nullptr);
		calldata_set_int(&query, "target_usec", target);
		proc_handler_call(ph, REPLAY_PROC_PLAYER_NEXT_FRAME, &query);

		const int status = (int)calldata_int(&query, "status");
		const int width = (int)calldata_int(&query, "width");
		const int height = (int)calldata_int(&query, "height");
		const long long size = calldata_int(&query, "size");
		const int64_t dts = calldata_int(&query, "dts_usec");
		calldata_free(&query);

		if (status == REPLAY_PLAYBACK_PENDING) {
			/* The worker is still decoding; the next tick picks the frame up.
			 * Waiting here keeps the final frame from being dropped at the
			 * end, where the wall clock no longer advances. */
			break;
		}
		if (status == REPLAY_PLAYBACK_END) {
			/* The decoder reports END whenever it has run out of packets, which
			 * also happens when it briefly outruns the recorder. Only the fixed
			 * end captured at start is a real end; before it, wait for more. */
			reachedEnd = atEnd;
			break;
		}
		if (status != REPLAY_PLAYBACK_READY || size <= 0 || width <= 0 || height <= 0) {
			reachedEnd = true;
			break;
		}
		/* Past the captured end: playback is done, leave the frame queued. */
		if (atEnd && dts > playbackEndUsec_) {
			reachedEnd = true;
			break;
		}
		/* Not due yet: leave it queued for a later tick. */
		if (dts > target) {
			break;
		}

		QImage image(width, height, QImage::Format_RGBA8888);
		if (image.isNull()) {
			reachedEnd = true;
			break;
		}

		calldata_t copy = {0};
		calldata_set_int(&copy, "capacity", (long long)image.sizeInBytes());
		calldata_set_ptr(&copy, "dst", image.bits());
		calldata_set_int(&copy, "target_usec", target);
		proc_handler_call(ph, REPLAY_PROC_PLAYER_NEXT_FRAME, &copy);
		const int copyStatus = (int)calldata_int(&copy, "status");
		calldata_free(&copy);
		if (copyStatus != REPLAY_PLAYBACK_READY) {
			reachedEnd = true;
			break;
		}

		playbackLastUsec_ = dts;
		positionUsec_ = qBound(rangeStartUsec_, dts, rangeEndUsec_);
		followLive_ = positionUsec_ >= rangeEndUsec_ - 200000;
		positionAnchorUsec_ = -1;
		timeline_->SetPosition(positionUsec_);
		UpdateLabels();
		UpdateGoLiveState();
		UpdateReviewState();
		if (Reviewing()) {
			SetReviewStale(false);
			SetReviewFrame(image);
		}
	}

	if (!reachedEnd) {
		return;
	}

	/* Let the last frame finish its time on screen, so pressing play again
	 * resumes from the frame that is actually shown. */
	if (playbackLastUsec_ < 0 || target >= playbackLastUsec_) {
		FinishPlayback();
	}
}

void OBSReplayPanel::PlaybackSpeedChanged(int index)
{
	static const double rates[] = {0.5, 1.0, 2.0, 4.0, 8.0, 16.0};
	const int count = (int)(sizeof(rates) / sizeof(rates[0]));
	playbackRate_ = (index >= 0 && index < count) ? rates[index] : 1.0;

	if (playbackPlaying_) {
		/* Re-anchor the wall clock so the target moment does not jump. */
		playbackOriginUsec_ = playbackTargetUsec_;
		playbackElapsed_.restart();
	}
}

void OBSReplayPanel::UpdatePlayButton()
{
	if (playButton_) {
		playButton_->setIcon(ThemeIcon(playbackPlaying_ ? "media/media_pause.svg" : "media/media_play.svg"));
	}
}

void OBSReplayPanel::GoLive()
{
	if (!Active() || exportRunning_) {
		return;
	}

	if (playbackPlaying_) {
		PausePlayback();
	}

	positionUsec_ = rangeEndUsec_;
	followLive_ = true;
	positionAnchorUsec_ = -1;
	/* Going live restores the whole scale as well as the playhead. */
	timeline_->ResetZoom();
	timeline_->SetPosition(positionUsec_);
	UpdateLabels();
	UpdateGoLiveState();
	/* Dropping the frozen frame puts the live program back on the canvas. */
	UpdateReviewState();
}

void OBSReplayPanel::PreviousKeyframe()
{
	if (!visible_ || !Active() || exportRunning_) {
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", positionUsec_);
	proc_handler_call(ph, REPLAY_PROC_FIND_PREV_KEYFRAME, &cd);
	const int ordinal = (int)calldata_int(&cd, "ordinal");
	const int64_t dts = calldata_int(&cd, "dts_usec");
	calldata_free(&cd);

	if (ordinal < 0) {
		return;
	}

	JumpTo(dts);
}

void OBSReplayPanel::NextKeyframe()
{
	if (!visible_ || !Active() || exportRunning_) {
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", positionUsec_);
	proc_handler_call(ph, REPLAY_PROC_FIND_NEXT_KEYFRAME, &cd);
	const int ordinal = (int)calldata_int(&cd, "ordinal");
	const int64_t dts = calldata_int(&cd, "dts_usec");
	calldata_free(&cd);

	if (ordinal < 0) {
		return;
	}

	JumpTo(dts);
}

void OBSReplayPanel::MarkerDoubleClicked()
{
	if (!visible_ || !Active() || exportRunning_) {
		return;
	}

	if (playbackPlaying_) {
		PausePlayback();
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	/* Same keyframe the review frame would snap to, so the clip end lands on a
	 * decodable boundary rather than the exact pixel under the marker. */
	calldata_t cd = {0};
	calldata_set_int(&cd, "time_usec", positionUsec_);
	proc_handler_call(ph, REPLAY_PROC_FIND_KEYFRAME, &cd);
	const int ordinal = (int)calldata_int(&cd, "ordinal");
	const int64_t dts = calldata_int(&cd, "dts_usec");
	calldata_free(&cd);

	if (ordinal < 0) {
		/* The keyframe may have rolled out between the last refresh and this
		 * click; report it instead of silently doing nothing. */
		QMessageBox::warning(main_, QTStr("Basic.Main.Preview.Replay.Title"),
				     QTStr("Basic.Main.Preview.Replay.KeyframeUnavailable"));
		return;
	}

	timeline_->MoveSelectionEndpoint(dts);
}

void OBSReplayPanel::JumpTo(int64_t position_usec)
{
	if (playbackPlaying_) {
		PausePlayback();
	}

	positionUsec_ = qBound(rangeStartUsec_, position_usec, rangeEndUsec_);
	const bool wasFollowingLive = followLive_;
	followLive_ = positionUsec_ >= rangeEndUsec_ - 200000;
	if (!wasFollowingLive && followLive_) {
		/* Stepping onto the newest keyframe is another way back to live. */
		timeline_->ResetZoom();
	}

	timeline_->SetPosition(positionUsec_);
	UpdateLabels();
	UpdateGoLiveState();
	/* Previous/next keyframe also move the reviewed moment, so the canvas has
	 * to follow them exactly like a drag does. */
	UpdateReviewState();
	RequestFrame();
}

void OBSReplayPanel::SaveReplay()
{
	if (Active()) {
		main_->ReplayBufferSave();
	}
}

void OBSReplayPanel::ExportSelection()
{
	if (!visible_ || !Active() || exportRunning_) {
		return;
	}

	/* The export pins its own range; playback has to let go of the cache first. */
	if (playbackPlaying_) {
		PausePlayback();
	}

	/* The timeline is the source of truth: it is what the user sees. Clamp it to
	 * the window that is actually buffered and let the cache snap the start to a
	 * keyframe; the values it settles on come back below. */
	if (!timeline_->HasSelection()) {
		ShowExportError(REPLAY_EXPORT_ERR_INVALID);
		return;
	}

	const int64_t selectionStart = qBound(rangeStartUsec_, timeline_->SelectionStart(), rangeEndUsec_);
	const bool live_end = timeline_->SelectionEnd() >= rangeEndUsec_ - 1000000;
	const int64_t selectionEnd = live_end ? rangeEndUsec_
					      : qBound(rangeStartUsec_, timeline_->SelectionEnd(), rangeEndUsec_);

	blog(LOG_INFO, "[replay] export: %.3fs - %.3fs (live end %d, range %.3fs - %.3fs)",
	     (double)selectionStart / 1000000.0, (double)selectionEnd / 1000000.0, live_end,
	     (double)rangeStartUsec_ / 1000000.0, (double)rangeEndUsec_ / 1000000.0);

	if (selectionEnd <= selectionStart) {
		ShowExportError(REPLAY_EXPORT_ERR_INVALID);
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	calldata_t cd = {0};
	calldata_set_int(&cd, "start_usec", selectionStart);
	calldata_set_int(&cd, "end_usec", selectionEnd);
	proc_handler_call(ph, REPLAY_PROC_EXPORT_SELECTION, &cd);

	const int result = (int)calldata_int(&cd, "result");
	const int64_t actualStart = calldata_int(&cd, "actual_start_usec");
	const int64_t actualEnd = calldata_int(&cd, "actual_end_usec");
	calldata_free(&cd);

	blog(LOG_INFO, "[replay] export result %d (%.3fs - %.3fs)", result, (double)actualStart / 1000000.0,
	     (double)actualEnd / 1000000.0);

	if (result != REPLAY_EXPORT_ERR_NONE) {
		ShowExportError(result);
		return;
	}

	/* Show the range the cache actually snapped to. */
	timeline_->SetSelection(actualStart, actualEnd);
	/* The export start is a keyframe; remember it so a later eviction is noticed
	 * even though SetSelection does not emit SelectionChanged. */
	selectionAnchorUsec_ = actualStart;
	selectionAnchorPending_ = false;

	exportRunning_ = true;
	exportElapsed_.restart();
	exportTimer_.start();
	UpdateControls();
	UpdateLabels();
}

void OBSReplayPanel::PollExport()
{
	if (!exportRunning_) {
		exportTimer_.stop();
		return;
	}

	if (!Active()) {
		exportRunning_ = false;
		exportTimer_.stop();
		UpdateControls();
		UpdateLabels();
		return;
	}

	OBSOutputAutoRelease output = main_->GetReplayOutput();
	if (!output) {
		exportRunning_ = false;
		exportTimer_.stop();
		UpdateControls();
		UpdateLabels();
		return;
	}

	proc_handler_t *ph = obs_output_get_proc_handler(output);

	calldata_t cd = {0};
	proc_handler_call(ph, REPLAY_PROC_GET_EXPORT_STATUS, &cd);
	const int state = (int)calldata_int(&cd, "state");
	const int error = (int)calldata_int(&cd, "error");
	calldata_free(&cd);

	if (state == REPLAY_EXPORT_RUNNING) {
		if (exportElapsed_.elapsed() > kExportTimeoutMs) {
			/* Free the UI without touching the mux thread: the helper may still be
			 * writing, but the controls must not stay disabled forever. */
			exportRunning_ = false;
			exportTimer_.stop();
			UpdateControls();
			UpdateLabels();
			QMessageBox::warning(main_, QTStr("Basic.Main.Preview.Replay.Title"),
					     QTStr("Basic.Main.Preview.Replay.ExportTimeout"));
		}
		return;
	}

	exportRunning_ = false;
	exportTimer_.stop();
	UpdateControls();
	UpdateLabels();

	if (state != REPLAY_EXPORT_DONE) {
		ShowExportError(error);
		return;
	}

	calldata_t pathCd = {0};
	proc_handler_call(ph, REPLAY_PROC_GET_LAST_REPLAY, &pathCd);
	const char *lastPath = calldata_string(&pathCd, "path");
	const std::string path = lastPath ? lastPath : "";
	calldata_free(&pathCd);

	/* Reported in the status bar like a whole-buffer save, but without going
	 * through ReplayBufferSaved(): that slot also raises the frontend event and
	 * starts AutoRemux, and a trimmed export must not trigger either. */
	main_->ShowStatusBarMessage(QTStr("Basic.StatusBar.ReplaySelectionSavedTo").arg(QT_UTF8(path.c_str())));
}

void OBSReplayPanel::ShowExportError(int error)
{
	QString message;

	switch (error) {
	case REPLAY_EXPORT_ERR_INVALID:
		message = QTStr("Basic.Main.Preview.Replay.ExportInvalid");
		break;
	case REPLAY_EXPORT_ERR_BUSY:
		message = QTStr("Basic.Main.Preview.Replay.ExportBusy");
		break;
	case REPLAY_EXPORT_ERR_INACTIVE:
		message = QTStr("Basic.Main.Preview.Replay.NotRunning");
		break;
	case REPLAY_EXPORT_ERR_WRITE:
	default:
		message = QTStr("Basic.Main.Preview.Replay.ExportWriteFailed");
		break;
	}

	/* A failed selection export is reported in the status bar as well, so it
	 * never blocks the preview with a modal dialog. The reason stays the same
	 * wording the dialog used. */
	main_->ShowStatusBarMessage(QTStr("Basic.StatusBar.ReplaySelectionFailed").arg(message));
}
