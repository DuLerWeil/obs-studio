#pragma once

#include <QWidget>

#include <memory>

namespace Ui {
class OBSReplayControls;
}

class QComboBox;
class QToolButton;

/* Replay controls that sit in the preview's control row, to the right of the
 * horizontal scroll bar. The form is declared in OBSReplayControls.ui and the
 * widget is embedded by OBSBasic.ui; OBSReplayPanel only drives it, it never
 * inserts anything into the preview layout. */
class OBSReplayControls : public QWidget {
	Q_OBJECT

public:
	explicit OBSReplayControls(QWidget *parent = nullptr);
	~OBSReplayControls() override;

	QComboBox *SpeedCombo() const;
	QToolButton *GoLiveButton() const;
	QToolButton *SaveAllButton() const;
	QToolButton *ExportButton() const;
	QToolButton *CollapseButton() const;

	/* Keep the strip inside the preview's control row: the widget and its icon
	 * buttons follow the row height, so they never make the row taller than the
	 * horizontal scroll bar they sit beside. */
	void SetRowHeight(int height);

private:
	std::unique_ptr<Ui::OBSReplayControls> ui;
};
