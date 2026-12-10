// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "NoLayoutsWidget.h"

NoLayoutsWidget::NoLayoutsWidget(QWidget* const parent)
	: QWidget(parent)
{
	m_ui.setupUi(this);
}

QPushButton* NoLayoutsWidget::createDefaultLayoutsButton()
{
	return m_ui.createDefaultLayoutsButton;
}

// Qt generates this meta-object implementation for inclusion in its owning translation unit.
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "moc_NoLayoutsWidget.cpp"
