#include "OBSReplayControls.hpp"

#include "ui_OBSReplayControls.h"

#include <QComboBox>
#include <QToolButton>

#include "moc_OBSReplayControls.cpp"

OBSReplayControls::OBSReplayControls(QWidget *parent) : QWidget(parent), ui(new Ui::OBSReplayControls)
{
	ui->setupUi(this);

	setAutoFillBackground(false);
	setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

OBSReplayControls::~OBSReplayControls() {}

QComboBox *OBSReplayControls::SpeedCombo() const
{
	return ui->replaySpeedCombo;
}

QToolButton *OBSReplayControls::GoLiveButton() const
{
	return ui->replayGoLiveButton;
}

QToolButton *OBSReplayControls::SaveAllButton() const
{
	return ui->replaySaveAllButton;
}

QToolButton *OBSReplayControls::ExportButton() const
{
	return ui->replayExportButton;
}

QToolButton *OBSReplayControls::CollapseButton() const
{
	return ui->replayCollapseButton;
}

void OBSReplayControls::SetRowHeight(int height)
{
	if (height <= 0) {
		return;
	}

	/* The icon buttons and the rate picker are capped by the style sheet, so
	 * pinning the strip is enough to keep the row at the bar's height. */
	setFixedHeight(height);
}
