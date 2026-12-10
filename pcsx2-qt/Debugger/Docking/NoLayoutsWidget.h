// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "ui_NoLayoutsWidget.h"

#include <QtWidgets/QPushButton>
#include <QtWidgets/QWidget>

class NoLayoutsWidget : public QWidget
{
	Q_OBJECT

public:
	NoLayoutsWidget(QWidget* parent = nullptr);

	/// Borrows the button owned by this widget's Qt child hierarchy.
	[[nodiscard]] QPushButton* createDefaultLayoutsButton();

private:
	Ui::NoLayoutsWidget m_ui;
};
