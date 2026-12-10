// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtWidgets/QWidget>

#include <memory>

class QScrollArea;
class QTabWidget;
class QVBoxLayout;

class SettingsPageLayout
{
public:
	explicit SettingsPageLayout(QWidget& host);

	template <typename HeaderUi>
	void setupHeader(HeaderUi& header_ui)
	{
		std::unique_ptr<QWidget> header = std::make_unique<QWidget>(&m_host);
		header_ui.setupUi(header.get());
		addPageHeader(*header.release());
	}

	// Create a settings tab with a scroll area.
	template <typename ContentsUi>
	QWidget* setupTab(ContentsUi& contents_ui, const QString& name = QString())
	{
		std::unique_ptr<QWidget> contents = std::make_unique<QWidget>(&m_host);
		contents_ui.setupUi(contents.get());
		return addTab(name, *contents.release());
	}

	void addPageHeader(QWidget& header, bool custom_margins = false);
	QWidget* addTab(const QString& name, QWidget& contents, bool custom_margins = false);
	void setTabVisible(QWidget& tab, bool is_visible, QWidget* switch_to = nullptr);

private:
	void updateTabMargins(QScrollArea& scroll_area);

	QWidget& m_host;
	QVBoxLayout& m_page_layout;
	QTabWidget& m_tab_widget;
	QScrollArea* m_last_scroll_area = nullptr;
	// Disconnect callbacks before their captured layout state is destroyed.
	QObject m_callback_context;
};
