// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SettingsWidget.h"

#include "common/Console.h"

#include <QtWidgets/QGridLayout>
#include <QtWidgets/QLayoutItem>

#include <cstddef>
#include <vector>

SettingsWidget::SettingsWidget(SettingsWindow* const settings_dialog, QWidget* const parent)
	: QWidget(parent)
	, m_dialog(settings_dialog)
	, m_page_layout(*this)
{
}

void SettingsWidget::addPageHeader(QWidget* const header, const bool custom_margins)
{
	if (!header)
	{
		Console.Error("Settings page header is missing. Header insertion skipped.");
		return;
	}

	m_page_layout.addPageHeader(*header, custom_margins);
}

QWidget* SettingsWidget::addTab(const QString& name, QWidget* const contents, const bool custom_margins)
{
	if (!contents)
	{
		Console.Error("Settings tab contents are missing. Tab insertion skipped.");
		return nullptr;
	}

	return m_page_layout.addTab(name, *contents, custom_margins);
}

void SettingsWidget::setTabVisible(QWidget* const tab, const bool is_visible, QWidget* const switch_to)
{
	if (!tab)
	{
		return;
	}

	m_page_layout.setTabVisible(*tab, is_visible, switch_to);
}

void SettingsWidget::reflowCheckBoxes(QGridLayout* const layout)
{
	if (!layout)
	{
		Console.Error("Settings checkbox layout is missing. Checkbox reflow skipped.");
		return;
	}

	std::vector<QWidget*> widgets;
	widgets.reserve(static_cast<std::size_t>(layout->count()));

	for (int row = 0; row < layout->rowCount(); row++)
	{
		for (int column = 0; column < layout->columnCount(); column++)
		{
			const QLayoutItem* const item = layout->itemAtPosition(row, column);
			if (!item)
			{
				continue;
			}

			QWidget* const widget = item->widget();
			if (!widget)
			{
				continue;
			}

			widgets.push_back(widget);
			layout->removeWidget(widget);
		}
	}

	for (std::size_t index = 0; index < widgets.size(); index++)
	{
		const int row = static_cast<int>(index / 2);
		const int column = static_cast<int>(index % 2);
		layout->addWidget(widgets[index], row, column);
	}
}

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "moc_SettingsWidget.cpp"
