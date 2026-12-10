// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SettingsPageLayout.h"

#include "common/Console.h"

#include <QtWidgets/QFrame>
#include <QtWidgets/QLayout>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QTabBar>
#include <QtWidgets/QTabWidget>
#include <QtWidgets/QVBoxLayout>

#include <memory>

namespace
{
	constexpr int SINGLE_TAB_COUNT = 1;
	constexpr int SECOND_TAB_COUNT = 2;
	constexpr int DEFAULT_LAYOUT_MARGIN = -1;

	QVBoxLayout& CreatePageLayout(QWidget& host)
	{
		std::unique_ptr<QVBoxLayout> layout = std::make_unique<QVBoxLayout>(&host);
		layout->setContentsMargins(0, 0, 0, 0);
		return *layout.release();
	}

	QTabWidget& CreatePageTabs(QWidget& host, QVBoxLayout& layout)
	{
		std::unique_ptr<QTabWidget> tabs = std::make_unique<QTabWidget>(&host);
		tabs->setDocumentMode(true);
		layout.addWidget(tabs.get());
		return *tabs.release();
	}
} // namespace

SettingsPageLayout::SettingsPageLayout(QWidget& host)
	: m_host(host)
	, m_page_layout(CreatePageLayout(host))
	, m_tab_widget(CreatePageTabs(host, m_page_layout))
{
}

void SettingsPageLayout::addPageHeader(QWidget& header, const bool custom_margins)
{
	m_page_layout.insertWidget(m_page_layout.count() - 1, &header);

	if (custom_margins)
	{
		return;
	}

	QLayout* const header_layout = header.layout();
	if (!header_layout)
	{
		return;
	}

	header_layout->setContentsMargins(0, 0, 0, 0);
}

QWidget* SettingsPageLayout::addTab(const QString& name, QWidget& contents, const bool custom_margins)
{
	std::unique_ptr<QScrollArea> scroll_area_owner = std::make_unique<QScrollArea>(&m_host);
	QScrollArea& scroll_area = *scroll_area_owner;
	scroll_area.setWidget(&contents);
	scroll_area.setWidgetResizable(true);
	scroll_area.setFrameStyle(QFrame::NoFrame);

	const int index = m_tab_widget.addTab(&scroll_area, name);
	if (index < 0)
	{
		Console.Error("Settings tab could not be inserted. Tab layout setup skipped.");
		return nullptr;
	}

	// Only show the tab bar if there's more than one tab to choose from.
	if (m_tab_widget.count() == SINGLE_TAB_COUNT)
	{
		m_tab_widget.tabBar()->setVisible(false);
	}
	else if (m_tab_widget.count() == SECOND_TAB_COUNT)
	{
		m_tab_widget.tabBar()->setVisible(true);
	}

	// The second tab restores the preceding tab's default margins.
	if (m_tab_widget.count() == SECOND_TAB_COUNT && m_last_scroll_area)
	{
		updateTabMargins(*m_last_scroll_area);
	}

	if (custom_margins)
	{
		return scroll_area_owner.release();
	}

	updateTabMargins(scroll_area);
	m_last_scroll_area = &scroll_area;

	QObject::connect(scroll_area.verticalScrollBar(), &QScrollBar::rangeChanged, &m_callback_context, [this, &scroll_area]() {
		updateTabMargins(scroll_area);
	});
	QObject::connect(scroll_area.horizontalScrollBar(), &QScrollBar::rangeChanged, &m_callback_context, [this, &scroll_area]() {
		updateTabMargins(scroll_area);
	});

	return scroll_area_owner.release();
}

void SettingsPageLayout::setTabVisible(QWidget& tab, const bool is_visible, QWidget* const switch_to)
{
	const int index = m_tab_widget.indexOf(&tab);
	if (index < 0)
	{
		return;
	}

	if (!is_visible && index == m_tab_widget.currentIndex() && switch_to)
	{
		m_tab_widget.setCurrentWidget(switch_to);
	}

	m_tab_widget.setTabEnabled(index, is_visible);
	m_tab_widget.setTabVisible(index, is_visible);
}

void SettingsPageLayout::updateTabMargins(QScrollArea& scroll_area)
{
	QLayout* const contents_layout = scroll_area.widget()->layout();
	if (!contents_layout)
	{
		return;
	}

	if (m_tab_widget.count() != SINGLE_TAB_COUNT)
	{
		contents_layout->setContentsMargins(DEFAULT_LAYOUT_MARGIN, DEFAULT_LAYOUT_MARGIN, DEFAULT_LAYOUT_MARGIN, DEFAULT_LAYOUT_MARGIN);
		return;
	}

	const QScrollBar* const vertical_scroll_bar = scroll_area.verticalScrollBar();
	const int horizontal_margin = vertical_scroll_bar->minimum() < vertical_scroll_bar->maximum() ? DEFAULT_LAYOUT_MARGIN : 0;
	const QScrollBar* const horizontal_scroll_bar = scroll_area.horizontalScrollBar();
	const int vertical_margin = horizontal_scroll_bar->minimum() < horizontal_scroll_bar->maximum() ? DEFAULT_LAYOUT_MARGIN : 0;

	switch (m_host.layoutDirection())
	{
		case Qt::RightToLeft:
		{
			contents_layout->setContentsMargins(horizontal_margin, 0, 0, vertical_margin);
			break;
		}
		default:
		{
			contents_layout->setContentsMargins(0, 0, horizontal_margin, vertical_margin);
			break;
		}
	}
}
