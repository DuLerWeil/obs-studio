#pragma once

#include "OBSQTDisplay.hpp"

#include <QElapsedTimer>
#include <QFontMetrics>
#include <QImage>
#include <QPoint>
#include <QPointer>
#include <QSize>
#include <QTimer>
#include <QWidget>

#include <cstdint>
#include <memory>
#include <mutex>

namespace Ui {
class OBSReplayPanel;
}

class OBSBasic;
class QAction;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QPainter;
class QTimer;
class QToolButton;

/* Minimal timeline widget used by the replay panel. It deliberately
 * keeps only the geometry/selection state; all proc calls live in the panel, so
 * the widget stays a pure view and can be reused. */
class OBSReplayTimeline : public QWidget {
	Q_OBJECT

public:
	explicit OBSReplayTimeline(QWidget *parent = nullptr);

	void SetRange(int64_t start_usec, int64_t end_usec);
	/* Configured replay length limit; the axis always spans it, so the
	 * scale does not grow while the buffer is still filling up. 0 falls back to
	 * the buffered span (unlimited buffer). */
	void SetMaxDuration(int64_t max_usec);

	void SetPosition(int64_t position_usec);
	void SetSelection(int64_t start_usec, int64_t end_usec);
	void ClearSelection();
	/* Move the clip endpoint nearest to time_usec onto that exact moment. With no
	 * clip yet this starts one at time_usec that runs to the live edge. */
	void MoveSelectionEndpoint(int64_t time_usec);
	/* Drop any wheel zoom and show the whole window again. */
	void ResetZoom();
	/* Pin the axis where it stands. While frozen the ruler slides to the right
	 * as time passes and the axis re-aligns once it has used up the margin. */
	void SetFrozen(bool frozen);

	inline int64_t SelectionStart() const { return selectionStart_; }
	inline int64_t SelectionEnd() const { return selectionEnd_; }
	inline bool HasSelection() const { return selectionEnd_ > selectionStart_; }

	int XForTime(int64_t time_usec) const;

	QSize sizeHint() const override;

signals:
	void PositionChanged(qint64 position_usec, bool finished);
	void SelectionChanged(qint64 start_usec, qint64 end_usec);
	/* Asked for by a double click in the part of the axis reserved past the
	 * live edge, where there is no buffered frame to select. */
	void GoLiveRequested();
	/* Asked for by a double click on the playhead triangle itself. */
	void MarkerDoubleClicked();

protected:
	void paintEvent(QPaintEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseMoveEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void mouseDoubleClickEvent(QMouseEvent *event) override;
	void wheelEvent(QWheelEvent *event) override;
	void leaveEvent(QEvent *event) override;
	void changeEvent(QEvent *event) override;

private:
	int64_t RawTimeAt(int x) const;
	int64_t TimeAt(int x) const;
	/* True inside the playhead triangle plus a few pixels of slop, so a double
	 * click on the marker is not confused with one on the axis. */
	bool PlayheadHit(const QPoint &pos) const;
	int TrackLeft() const;
	int TrackWidth() const;
	int64_t AxisStart() const;
	int64_t AxisEnd() const;
	int64_t AxisSpan() const;
	int64_t FullAxisSpan() const;
	/* Part of the axis reserved past "now", and the axis end while live. */
	int64_t AxisLead() const;
	int64_t LiveAxisEnd() const;
	int AxisLeft() const;
	int AxisWidth() const;
	double RatioForTime(int64_t time_usec) const;
	void DrawRuler(QPainter &painter, int left, int width, int axisY) const;
	/* Vertical layout, measured from the label font so nothing clips. */
	QFontMetrics ScaleMetrics() const;
	int AxisY() const;
	int PreferredHeight() const;

	int64_t rangeStart_ = 0;
	int64_t rangeEnd_ = 0;
	/* Playhead position before the click that may turn out to be the first half
	 * of a double click, so the pair can be undone. */
	int64_t positionBeforePress_ = 0;
	bool positionPressMoved_ = false;
	/* The press that the double click follows landed on the marker. Kept from the
	 * press, because the marker may have snapped elsewhere before the second
	 * click arrived. */
	bool pressHitMarker_ = false;
	int64_t maxDuration_ = 0;
	/* Wheel zoom: 0 means "fit the whole window". */
	int64_t zoomSpan_ = 0;
	int64_t axisEnd_ = 0;
	int64_t frozenEnd_ = 0;
	int64_t frozenSpan_ = 0;
	bool frozen_ = false;
	int64_t position_ = 0;
	int64_t selectionStart_ = 0;
	int64_t selectionEnd_ = 0;
	/* The end is not a fixed moment: the clip runs from the start to the live
	 * edge and has to keep tracking the buffer end as it rolls. */
	bool selectionFollowsLive_ = false;
	int64_t dragAnchor_ = 0;
	bool draggingPosition_ = false;
	bool draggingSelection_ = false;
	bool hovering_ = false;
};

/* Replay timeline docked in the preview column, in its own row of the preview
 * grid directly under the preview's control row and sharing its width. The row is
 * declared in OBSReplayPanel.ui and embedded by OBSBasic.ui, so the layout is
 * complete before the window is shown. The panel keeps its row for the whole
 * session and folds to zero height instead of being hidden, and it never covers
 * the program output. */
class OBSReplayPanel : public QWidget {
	Q_OBJECT

public:
	explicit OBSReplayPanel(QWidget *parent = nullptr);
	~OBSReplayPanel() override;

	/* main is the window whose replay output the panel drives; preview is the
	 * program output widget whose OBS display shows the reviewed frame. Called
	 * once, right after setupUi(). */
	void SetContext(OBSBasic *main, OBSQTDisplay *preview);
	/* Hands over the widgets that live in the preview's control row: the fold
	 * button, the control strip it is part of (its row height), the rate picker,
	 * and the export-selection, export-all and go-live buttons placed beside it.
	 * They belong to OBSReplayControls.ui and are only driven from here. */
	void SetPreviewRowControls(QToolButton *collapseButton, QWidget *reference, QComboBox *speedCombo,
				   QToolButton *saveAllButton, QToolButton *goLiveButton,
				   QToolButton *exportButton);

	/* Rebuild the fold chevron at the size the control row can hold. */
	void UpdateCollapseButtonSize();

public slots:
	void Start();
	void Stop();

protected:
	void resizeEvent(QResizeEvent *event) override;
	void changeEvent(QEvent *event) override;

private slots:
	void RefreshInfo();
	void PositionChanged(qint64 position_usec, bool finished);
	void SelectionChanged(qint64 start_usec, qint64 end_usec);
	void MarkerDoubleClicked();
	void PollFullFrame();
	void ToggleLivePause();
	void TogglePlayback();
	void PlaybackTick();
	void PlaybackSpeedChanged(int index);
	void GoLive();
	void PreviousKeyframe();
	void NextKeyframe();
	void SaveReplay();
	void ExportSelection();
	void PollExport();
	void ToggleCollapsed();

private:
	bool Active() const;
	bool Reviewing() const;
	/* Rebuild the fold chevron at the size the control row can hold. */
	void ApplyCollapseIcon();
	void HidePanel();
	void UpdatePanelHeight();
	void UpdateCompactness();
	void UpdateCollapsedState();
	void UpdateSecondaryTextColors();
	void UpdateLabels();
	void UpdateControls();
	void UpdateGoLiveState();
	void UpdateReviewState();
	void AttachReviewDisplay(OBSQTDisplay *display);
	void SetReviewActive(bool active);
	void SetReviewFrame(const QImage &image);
	void SetReviewStale(bool stale);
	void ClearReviewFrame();
	void RenderReviewFrame(uint32_t cx, uint32_t cy);
	static void DrawReviewFrame(void *param, uint32_t cx, uint32_t cy);
	void JumpTo(int64_t position_usec);
	/* Sequential playback of the cached frames; muted, stopped at the newest
	 * buffered frame, resumed from the playhead. */
	void StartPlayback();
	void PausePlayback();
	void StopPlaybackSession();
	void FinishPlayback();
	void UpdatePlayButton();
	/* Resolve the keyframe at the current position and ask the plugin for its
	 * full frame; this is what feeds the canvas. */
	void RequestFrame(bool snap = true);
	void RequestFullFrame(int64_t time_usec);
	void CancelFullFrame();

	void ShowExportError(int error);

	/* Set by SetContext(); null until the panel is wired to the window. */
	OBSBasic *main_ = nullptr;

	/* The control row is declared in OBSReplayPanel.ui; this owns the generated
	 * form and the members below alias the widgets it creates. */
	std::unique_ptr<Ui::OBSReplayPanel> ui;

	QLabel *cacheLabel_;
	QToolButton *prevButton_;
	QToolButton *nextButton_;
	QToolButton *playButton_;
	/* Owned by OBSBasic.ui, not by the panel: the rate picker and the export/go-live
	 * controls live in the preview's control row, so they are tracked weakly and
	 * simply disappear with the window. */
	QPointer<QComboBox> speedCombo_;
	QPointer<QToolButton> saveAllButton_;
	QPointer<QToolButton> exportButton_;
	QPointer<QToolButton> goLiveButton_;
	QPointer<QToolButton> collapseButton_;
	QAction *exportAction_ = nullptr;
	/* Glyph size picked for the fold button when it joins the preview row. */
	int collapseIconSide_ = 12;
	QPointer<QWidget> foldReference_;
	OBSReplayTimeline *timeline_ = nullptr;

	/* The reviewed frame is uploaded as a texture on the graphics thread and
	 * drawn by a display draw callback, so the canvas itself shows it without
	 * any window stacked on top of the preview. */
	QPointer<OBSQTDisplay> preview_;
	obs_display_t *reviewDisplay_ = nullptr;
	gs_texture_t *reviewTexture_ = nullptr;
	QImage reviewPending_;
	std::mutex reviewMutex_;
	bool reviewActive_ = false;
	bool reviewClear_ = false;
	/* The last decode failed, so the canvas still shows an older frame. */
	bool reviewStale_ = false;

	QTimer infoTimer_;
	QTimer fullFrameTimer_;
	QTimer exportTimer_;
	QTimer playbackTimer_;
	QElapsedTimer fullFrameElapsed_;
	QElapsedTimer exportElapsed_;
	QElapsedTimer playbackElapsed_;

	int64_t rangeStartUsec_ = 0;
	int64_t rangeEndUsec_ = 0;
	int64_t positionUsec_ = 0;
	/* Playback state: the wall clock picks the target moment, the decoded frame
	 * queue is consumed up to it, and the playhead follows the frame actually
	 * shown. */
	int64_t playbackOriginUsec_ = 0;
	int64_t playbackTargetUsec_ = 0;
	/* Newest buffered moment when playback began. Playback stops here instead of
	 * chasing the live edge, which keeps growing while the buffer records. */
	int64_t playbackEndUsec_ = 0;
	int64_t playbackLastUsec_ = -1;
	double playbackRate_ = 1.0;
	bool playbackSession_ = false;
	bool playbackPlaying_ = false;
	/* Keyframe the playhead and the selection start are parked on, as dts;
	 * -1 means "no anchor" (following live, or nothing selected). A dropped
	 * history makes the saved keyframe disappear while the times can still look
	 * inside the window, so these are re-checked against the cache on refresh. */
	int64_t positionAnchorUsec_ = -1;
	int64_t selectionAnchorUsec_ = -1;
	/* Selection start captured from the timeline, resolved to an anchor on the
	 * next refresh instead of on every drag event. */
	int64_t pendingSelectionStart_ = 0;
	bool selectionAnchorPending_ = false;

	uint64_t fullFrameRequestId_ = 0;
	uint64_t pendingFullFrameId_ = 0;
	bool followLive_ = true;
	bool fullFramePending_ = false;
	bool exportRunning_ = false;
	/* The timeline row starts folded; the preview's control-row buttons follow
	 * visible_ instead. The fold button only toggles this row and never touches
	 * the buffer. */
	bool collapsed_ = true;
	bool visible_ = false;
};
