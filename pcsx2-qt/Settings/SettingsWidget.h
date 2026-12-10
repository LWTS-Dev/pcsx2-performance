// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "SettingsPageLayout.h"

#include "common/Pcsx2Defs.h"

#include <QtCore/QString>
#include <QtWidgets/QWidget>

class QGridLayout;

class SettingsWindow;

class SettingsWidget : public QWidget
{
	Q_OBJECT

protected:
	SettingsWidget(SettingsWindow* settings_dialog, QWidget* parent = nullptr);

	PCSX2_FORCE_INLINE SettingsWindow* dialog() { return m_dialog; }
	PCSX2_FORCE_INLINE const SettingsWindow* dialog() const { return m_dialog; }

	template <typename HeaderUi>
	void setupHeader(HeaderUi& header_ui)
	{
		m_page_layout.setupHeader(header_ui);
	}

	// Create a settings tab with a scroll area.
	template <typename ContentsUi>
	QWidget* setupTab(ContentsUi& contents_ui, const QString& name = QString())
	{
		return m_page_layout.setupTab(contents_ui, name);
	}

	void addPageHeader(QWidget* header, bool custom_margins = false);
	QWidget* addTab(const QString& name, QWidget* contents, bool custom_margins = false);
	void setTabVisible(QWidget* tab, bool is_visible, QWidget* switch_to = nullptr);

	// Rearrange the checkboxes in a group so that there aren't any gaps. To be
	// used if checkboxes have been hidden programmatically.
	void reflowCheckBoxes(QGridLayout* layout);

private:
	SettingsWindow* const m_dialog;
	SettingsPageLayout m_page_layout;
};
