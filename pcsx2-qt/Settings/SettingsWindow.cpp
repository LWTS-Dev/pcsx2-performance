// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MainWindow.h"
#include "QtHost.h"
#include "QtUtils.h"
#include "Settings/AchievementSettingsWidget.h"
#include "Settings/AdvancedSettingsWidget.h"
#include "Settings/AudioSettingsWidget.h"
#include "Settings/BIOSSettingsWidget.h"
#include "Settings/DEV9SettingsWidget.h"
#include "Settings/EmulationSettingsWidget.h"
#include "Settings/FolderSettingsWidget.h"
#include "Settings/GameCheatSettingsWidget.h"
#include "Settings/GameFixSettingsWidget.h"
#include "Settings/GameListSettingsWidget.h"
#include "Settings/GamePatchSettingsWidget.h"
#include "Settings/GameSummaryWidget.h"
#include "Settings/GraphicsSettingsWidget.h"
#include "Settings/OSDSettingsWidget.h"
#include "Settings/InterfaceSettingsWidget.h"
#include "Settings/MemoryCardSettingsWidget.h"
#include "Settings/DebugSettingsWidget.h"
#include "SettingsWindow.h"

#include "pcsx2/Achievements.h"
#include "pcsx2/GameList.h"
#include "pcsx2/Host.h"
#include "pcsx2/INISettingsInterface.h"

#include "common/FileSystem.h"
#include "common/Path.h"

#include <algorithm>
#include <mutex>
#include <utility>

#include <QtGui/QWheelEvent>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QTextEdit>

static QList<SettingsWindow*> s_open_game_properties_dialogs;

SettingsWindow::SettingsWindow()
	: QWidget(nullptr)
	, m_disc_crc(0)
{
	setupUi(nullptr);
}

SettingsWindow::SettingsWindow(std::unique_ptr<INISettingsInterface> sif, const GameList::Entry* game,
	std::string serial, u32 disc_crc, QString filename)
	: QWidget(nullptr)
	, m_sif(std::move(sif))
	, m_filename(std::move(filename))
	, m_game_list_filename(game ? game->path : std::string())
	, m_serial(std::move(serial))
	, m_disc_crc(disc_crc)
{
	setupUi(game);

	s_open_game_properties_dialogs.push_back(this);
}

SettingsInterface* SettingsWindow::getSettingsInterface() const
{
	return m_sif.get();
}

void SettingsWindow::setupUi(const GameList::Entry* game)
{
	const bool show_advanced_settings = QtHost::ShouldShowAdvancedSettings();

	m_ui.setupUi(this);
	Qt::WindowFlags flags = windowFlags();
	flags.setFlag(Qt::WindowContextHelpButtonHint, false);
	setWindowFlags(flags);

	if (isPerGameSettings())
	{
		QString summary = tr("<strong>Summary</strong><hr>This page shows details about the selected game. Changing the Input "
							 "Profile will set the controller binding scheme for this game to whichever profile is chosen, instead "
							 "of the default (Shared) configuration. The track list and dump verification can be used to determine "
							 "if your disc image matches a known good dump. If it does not match, the game may be broken.");
		if (game)
		{
			addWidget(WidgetMetadata{
						  .title = tr("Summary"),
						  .icon = QStringLiteral("file-list-line"),
						  .help_text = std::move(summary)},
				new GameSummaryWidget(*game, *this, m_ui.settingsContainer));
		}
		else
		{
			QLabel* placeholder_label =
				new QLabel(tr("Summary is unavailable for files not present in game list."), m_ui.settingsContainer);
			placeholder_label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
			addWidget(WidgetMetadata{
						  .title = tr("Summary"),
						  .icon = QStringLiteral("file-list-line"),
						  .help_text = std::move(summary)},
				placeholder_label);
		}

		m_ui.restoreDefaultsButton->setVisible(false);
		m_ui.footerLayout->removeWidget(m_ui.restoreDefaultsButton);
		m_ui.restoreDefaultsButton->deleteLater();
		m_ui.restoreDefaultsButton = nullptr;
	}
	else
	{
		m_ui.copyGlobalSettingsButton->setVisible(false);
		m_ui.footerLayout->removeWidget(m_ui.copyGlobalSettingsButton);
		m_ui.copyGlobalSettingsButton->deleteLater();
		m_ui.copyGlobalSettingsButton = nullptr;

		m_ui.clearGameSettingsButton->setVisible(false);
		m_ui.footerLayout->removeWidget(m_ui.clearGameSettingsButton);
		m_ui.clearGameSettingsButton->deleteLater();
		m_ui.clearGameSettingsButton = nullptr;
	}

	addWidget(WidgetMetadata{
				  .title = tr("Interface"),
				  .icon = QStringLiteral("interface-line"),
				  .help_text = tr("<strong>Interface Settings</strong><hr>These options control how the software looks and behaves.<br><br>Mouse over an option "
								  "for additional information, and Shift+Wheel to scroll this panel.")},
		m_interface_settings = new InterfaceSettingsWidget(this, m_ui.settingsContainer));

	// We don't include game list/bios settings in per-game settings.
	if (!isPerGameSettings())
	{
		addWidget(WidgetMetadata{
					  .title = tr("Game List"),
					  .icon = QStringLiteral("folder-open-line"),
					  .help_text = tr("<strong>Game List Settings</strong><hr>The list above shows the directories which will be searched by PCSX2 to populate "
									  "the game list. Search directories can be added, removed, and switched to recursive/non-recursive.")},
			m_game_list_settings = new GameListSettingsWidget(this, m_ui.settingsContainer));
		addWidget(WidgetMetadata{
					  .title = tr("BIOS"),
					  .icon = QStringLiteral("chip-line"),
					  .help_text = tr("<strong>BIOS Settings</strong><hr>Configure your BIOS here.<br><br>Mouse over an option for additional information, "
									  "and Shift+Wheel to scroll this panel.")},
			m_bios_settings = new BIOSSettingsWidget(this, m_ui.settingsContainer));
	}

	// Common to both per-game and global settings.
	addWidget(WidgetMetadata{
				  .title = tr("Emulation"),
				  .icon = QStringLiteral("emulation-line"),
				  .help_text = tr("<strong>Emulation Settings</strong><hr>These options determine the configuration of frame pacing and game "
								  "settings.<br><br>Mouse over an option for additional information, and Shift+Wheel to scroll this panel.")},
		m_emulation_settings = new EmulationSettingsWidget(this, m_ui.settingsContainer));

	if (isPerGameSettings())
	{
		addWidget(WidgetMetadata{
					  .title =
						  tr("Patches"),
					  .icon = QStringLiteral("band-aid-line"),
					  .help_text =
						  tr("<strong>Patches</strong><hr>This section allows you to select optional patches to apply to the game, "
							 "which may provide performance, visual, or gameplay improvements.")},
			m_game_patch_settings_widget = new GamePatchSettingsWidget(this, m_ui.settingsContainer));
		addWidget(WidgetMetadata{
					  .title =
						  tr("Cheats"),
					  .icon = QStringLiteral("cheats-line"),
					  .help_text =
						  tr("<strong>Cheats</strong><hr>This section allows you to select which cheats you wish to enable. You "
							 "cannot enable/disable cheats without labels for old-format pnach files, those will automatically "
							 "activate if the main cheat enable option is checked.")},
			m_game_cheat_settings_widget = new GameCheatSettingsWidget(this, m_ui.settingsContainer));
	}

	// Only show the game fixes for per-game settings, there's really no reason to be setting them globally.
	if (show_advanced_settings && isPerGameSettings())
	{
		addWidget(WidgetMetadata{
					  .title = tr("Game Fixes"),
					  .icon = QStringLiteral("tools-line"),
					  .help_text = tr("<strong>Game Fixes Settings</strong><hr>Game Fixes can work around incorrect emulation in some titles.<br>However, they can "
									  "also cause problems in games if used incorrectly.<br>It is best to leave them all disabled unless advised otherwise.")},
			m_game_fix_settings_widget = new GameFixSettingsWidget(this, m_ui.settingsContainer));
	}

	addWidget(WidgetMetadata{
				  .title = tr("Graphics"),
				  .icon = QStringLiteral("image-fill"),
				  .help_text = tr("<strong>Graphics Settings</strong><hr>These options determine the configuration of the graphical output.<br><br>Mouse over an "
								  "option for additional information, and Shift+Wheel to scroll this panel.")},
		m_graphics_settings = new GraphicsSettingsWidget(this, m_ui.settingsContainer));
	addWidget(WidgetMetadata{
				  .title = tr("On-Screen Display"),
				  .icon = QStringLiteral("heart-circle-line"),
				  .help_text = tr("<strong>On-Screen Display Settings</strong><hr>These options control the on-screen display (OSD) overlays shown during gameplay.<br><br>Mouse over an option for additional information, and Shift+Wheel to scroll this panel.")},
		m_osd_settings = new OSDSettingsWidget(this, m_ui.settingsContainer));
	addWidget(WidgetMetadata{
				  .title = tr("Audio"),
				  .icon = QStringLiteral("volume-up-line"),
				  .help_text = tr("<strong>Audio Settings</strong><hr>These options control the audio output of the console.<br><br>Mouse over an option for "
								  "additional information, and Shift+Wheel to scroll this panel.")},
		m_audio_settings = new AudioSettingsWidget(this, m_ui.settingsContainer));

	addWidget(WidgetMetadata{
				  .title = tr("Memory Cards"),
				  .icon = QStringLiteral("memcard-line"),
				  .help_text = tr("<strong>Memory Card Settings</strong><hr>Create and configure Memory Cards here.<br><br>Mouse over an option for "
								  "additional information, and Shift+Wheel to scroll this panel.")},
		m_memory_card_settings = new MemoryCardSettingsWidget(this, m_ui.settingsContainer));

	addWidget(WidgetMetadata{
				  .title = tr("Network & HDD"),
				  .icon = QStringLiteral("global-line"),
				  .help_text = tr("<strong>Network & HDD Settings</strong><hr>These options control the network connectivity and internal HDD storage of the "
								  "console.<br><br>Mouse over an option for additional information, and Shift+Wheel to scroll this panel.")},
		m_dev9_settings = new DEV9SettingsWidget(this, m_ui.settingsContainer));

	if (!isPerGameSettings())
	{
		addWidget(WidgetMetadata{
					  .title = tr("Folders"),
					  .icon = QStringLiteral("folder-settings-line"),
					  .help_text = tr("<strong>Folder Settings</strong><hr>These options control where PCSX2 will save runtime data files.")},
			m_folder_settings = new FolderSettingsWidget(this, m_ui.settingsContainer));
	}

	{
		const QString title = tr("Achievements");
		const QString icon_text(QStringLiteral("trophy-line"));
		QString help_text =
			tr("<strong>Achievements Settings</strong><hr>"
			   "These options control the RetroAchievements implementation in PCSX2, allowing you to earn achievements in your games.");
		if (Achievements::IsUsingRAIntegration())
		{
			QLabel* placeholder_label =
				new QLabel(tr("RAIntegration is being used, built-in RetroAchievements support is disabled."), m_ui.settingsContainer);
			placeholder_label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
			addWidget(WidgetMetadata{
						  .title = title,
						  .icon = icon_text,
						  .help_text = std::move(help_text)},
				placeholder_label);
		}
		else
		{
			addWidget(WidgetMetadata{
						  .title = title,
						  .icon = icon_text,
						  .help_text = std::move(help_text)},
				(m_achievement_settings = new AchievementSettingsWidget(this, m_ui.settingsContainer)));
		}
	}

	if (show_advanced_settings)
	{
		addWidget(WidgetMetadata{
					  .title = tr("Advanced"),
					  .icon = QStringLiteral("warning-line"),
					  .help_text = tr("<strong>Advanced Settings</strong><hr>These are advanced options to determine the configuration of the simulated "
									  "console.<br><br>Mouse over an option for additional information, and Shift+Wheel to scroll this panel.")},
			m_advanced_settings = new AdvancedSettingsWidget(this, m_ui.settingsContainer));
		addWidget(WidgetMetadata{
					  .title = tr("Debug"),
					  .icon = QStringLiteral("bug-line"),
					  .help_text = tr("<strong>Debug Settings</strong><hr>These are options which can be used to log internal information about the application. "
									  "<strong>Do not modify unless you know what you are doing</strong>, it will cause significant slowdown, and can waste large "
									  "amounts of disk space.")},
			m_debug_settings = new DebugSettingsWidget(this, m_ui.settingsContainer));
	}

	m_ui.settingsCategory->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Minimum);
	m_ui.settingsCategory->setCurrentRow(0);
	m_ui.settingsContainer->setCurrentIndex(0);
	m_ui.helpText->setText(m_category_help_text[0]);
	connect(m_ui.settingsCategory, &QListWidget::currentRowChanged, this, &SettingsWindow::onCategoryCurrentRowChanged);
	connect(m_ui.closeButton, &QPushButton::clicked, this, &SettingsWindow::close);
	if (m_ui.restoreDefaultsButton)
	{
		connect(m_ui.restoreDefaultsButton, &QPushButton::clicked, this, &SettingsWindow::onRestoreDefaultsClicked);
	}
	if (m_ui.copyGlobalSettingsButton)
	{
		connect(m_ui.copyGlobalSettingsButton, &QPushButton::clicked, this, &SettingsWindow::onCopyGlobalSettingsClicked);
	}
	if (m_ui.clearGameSettingsButton)
	{
		connect(m_ui.clearGameSettingsButton, &QPushButton::clicked, this, &SettingsWindow::onClearSettingsClicked);
	}
}

SettingsWindow::~SettingsWindow()
{
	if (isPerGameSettings())
	{
		s_open_game_properties_dialogs.removeOne(this);
	}
}

void SettingsWindow::closeEvent(QCloseEvent*)
{
	// we need to clean up ourselves, since we're not modal
	if (isPerGameSettings())
	{
		deleteLater();
	}
}

QString SettingsWindow::getCategory() const
{
	return m_ui.settingsCategory->item(m_ui.settingsCategory->currentRow())->text();
}

void SettingsWindow::setCategory(const char* category)
{
	// the titles in the category list will be translated.
	const QString translated_category(tr(category));

	for (int i = 0; i < m_ui.settingsCategory->count(); i++)
	{
		if (translated_category == m_ui.settingsCategory->item(i)->text())
		{
			// will also update the visible widget
			m_ui.settingsCategory->setCurrentRow(i);
			break;
		}
	}
}

void SettingsWindow::onCategoryCurrentRowChanged(int row)
{
	m_ui.settingsContainer->setCurrentIndex(row);
	m_ui.helpText->setText(m_category_help_text[row]);
}

void SettingsWindow::onRestoreDefaultsClicked()
{
	QMessageBox msgbox(this);
	msgbox.setWindowIcon(QtHost::GetAppIcon());
	msgbox.setIcon(QMessageBox::Question);
	msgbox.setWindowTitle(tr("Confirm Restore Defaults"));
	msgbox.setText(tr("Are you sure you want to restore the default settings? Any existing preferences will be lost."));

	QCheckBox* ui_cb = new QCheckBox(tr("Reset UI Settings"), &msgbox);
	msgbox.setCheckBox(ui_cb);
	msgbox.addButton(QMessageBox::Yes);
	msgbox.addButton(QMessageBox::No);
	msgbox.setDefaultButton(QMessageBox::Yes);
	if (msgbox.exec() != QMessageBox::Yes)
	{
		return;
	}

	g_main_window->resetSettings(ui_cb->isChecked());
}

void SettingsWindow::onCopyGlobalSettingsClicked()
{
	if (!isPerGameSettings())
	{
		return;
	}

	if (QMessageBox::question(this, tr("PCSX2 Settings"),
			tr("The configuration for this game will be replaced by the current global settings.\n\nAny current setting values will be "
			   "overwritten.\n\nDo you want to continue?"),
			QMessageBox::Yes, QMessageBox::No) != QMessageBox::Yes)
	{
		return;
	}

	{
		const std::unique_lock<std::mutex> lock = Host::GetSettingsLock();
		Pcsx2Config::CopyConfiguration(m_sif.get(), *Host::Internal::GetBaseSettingsLayer());
		Pcsx2Config::ClearInvalidPerGameConfiguration(m_sif.get());
	}
	saveAndReloadGameSettings();


	reopen(tr("Per-game configuration copied from global settings."));
}

void SettingsWindow::onClearSettingsClicked()
{
	if (!isPerGameSettings())
	{
		return;
	}

	if (QMessageBox::question(this, tr("PCSX2 Settings"),
			tr("The configuration for this game will be cleared.\n\nAny current setting values will be lost.\n\nDo you want to continue?"),
			QMessageBox::Yes, QMessageBox::No) != QMessageBox::Yes)
	{
		return;
	}

	m_game_cheat_settings_widget->disableAllCheats();
	m_game_patch_settings_widget->disableAllPatches();

	Pcsx2Config::ClearConfiguration(m_sif.get());
	saveAndReloadGameSettings();

	reopen(tr("Per-game configuration cleared."));
}

void SettingsWindow::reopen(const QString& message)
{
	// This doesn't work for global settings, because MainWindow maintains a pointer.
	if (!m_sif)
	{
		return;
	}

	// After closing, this pointer is freed. So we need to grab everything early.
	std::unique_ptr<INISettingsInterface> new_sif = std::make_unique<INISettingsInterface>(m_sif->GetFileName());
	if (FileSystem::FileExists(new_sif->GetFileName().c_str()))
	{
		new_sif->Load();
	}

	const std::unique_lock<std::recursive_mutex> lock = GameList::GetLock();
	const GameList::Entry* game = m_game_list_filename.empty() ? nullptr : GameList::GetEntryForPath(m_game_list_filename.c_str());

	SettingsWindow* dlg = new SettingsWindow(std::move(new_sif), game, m_serial, m_disc_crc, m_filename);
	dlg->QWidget::setWindowTitle(windowTitle());

	// See note above.
	QtHost::RunOnUIThread([this, dlg, message]() {
		close();
		dlg->show();
		if (!message.isEmpty())
		{
			QMessageBox::information(dlg, tr("PCSX2 Settings"), message);
		}
	});
}

void SettingsWindow::addWidget(WidgetMetadata metadata, QWidget* widget)
{
	const int index = m_ui.settingsCategory->count();

	QListWidgetItem* item = new QListWidgetItem(m_ui.settingsCategory);
	item->setText(metadata.title);
	if (!metadata.icon.isEmpty())
	{
		item->setIcon(QIcon::fromTheme(metadata.icon));
	}

	m_ui.settingsContainer->addWidget(widget);

	m_category_help_text[index] = std::move(metadata.help_text);
}

void SettingsWindow::registerWidgetHelp(QObject* object, const QString& title, const QString& recommended_value, const QString& text)
{
	if (!object)
	{
		return;
	}

	// construct rich text with formatted description
	QString full_text;
	full_text += "<table width='100%' cellpadding='0' cellspacing='0'><tr><td><strong>";
	full_text += title;
	full_text += "</strong></td><td align='right'><strong>";
	full_text += tr("Recommended Value");
	full_text += ": </strong>";
	full_text += recommended_value;
	full_text += "</td></table><hr>";
	full_text += text;

	m_widget_help_text_map[object] = std::move(full_text);
	object->installEventFilter(this);
}

bool SettingsWindow::eventFilter(QObject* object, QEvent* event)
{
	switch (event->type())
	{
		case QEvent::Enter:
		{
			const QMap<QObject*, QString>::const_iterator iter = m_widget_help_text_map.constFind(object);
			if (iter != m_widget_help_text_map.end())
			{
				m_current_help_widget = object;
				m_ui.helpText->setText(iter.value());
			}
			break;
		}
		case QEvent::Leave:
		{
			if (m_current_help_widget)
			{
				m_current_help_widget = nullptr;
				m_ui.helpText->setText(m_category_help_text[m_ui.settingsCategory->currentRow()]);
			}
			break;
		}
		case QEvent::Wheel:
		{
			if (handleWheelEvent(static_cast<QWheelEvent*>(event)))
			{
				return true;
			}
			break;
		}
		default:
		{
			break;
		}
	}

	return QWidget::eventFilter(object, event);
}

bool SettingsWindow::handleWheelEvent(QWheelEvent* event)
{
	if (!(event->modifiers() & Qt::ShiftModifier))
	{
		return false;
	}

	const int amount = event->hasPixelDelta() ? event->pixelDelta().y() : (event->angleDelta().y() / 20);

	QScrollBar* sb = m_ui.helpText->verticalScrollBar();
	if (!sb)
	{
		return false;
	}

	sb->setSliderPosition(std::max(sb->sliderPosition() - amount, 0));
	return true;
}

void SettingsWindow::wheelEvent(QWheelEvent* event)
{
	if (handleWheelEvent(event))
	{
		return;
	}

	QWidget::wheelEvent(event);
}

void SettingsWindow::setGameWindowTitle(const QString& title)
{
	if (m_filename.isEmpty())
	{
		QWidget::setWindowTitle(title);
	}
	else
	{
		QWidget::setWindowTitle(QStringLiteral("%1 [%2]").arg(title, m_filename));
	}
}

void SettingsWindow::setSerial(std::string serial)
{
	m_serial = std::move(serial);
	emit discSerialChanged();
}

bool SettingsWindow::getEffectiveBoolValue(const char* section, const char* key, bool default_value) const
{
	bool value;
	if (m_sif && m_sif->GetBoolValue(section, key, &value))
	{
		return value;
	}
	else
	{
		return Host::GetBaseBoolSettingValue(section, key, default_value);
	}
}

int SettingsWindow::getEffectiveIntValue(const char* section, const char* key, int default_value) const
{
	int value;
	if (m_sif && m_sif->GetIntValue(section, key, &value))
	{
		return value;
	}
	else
	{
		return Host::GetBaseIntSettingValue(section, key, default_value);
	}
}

float SettingsWindow::getEffectiveFloatValue(const char* section, const char* key, float default_value) const
{
	float value;
	if (m_sif && m_sif->GetFloatValue(section, key, &value))
	{
		return value;
	}
	else
	{
		return Host::GetBaseFloatSettingValue(section, key, default_value);
	}
}

std::string SettingsWindow::getEffectiveStringValue(const char* section, const char* key, const char* default_value) const
{
	std::string value;
	if (!m_sif || !m_sif->GetStringValue(section, key, &value))
	{
		value = Host::GetBaseStringSettingValue(section, key, default_value);
	}
	return value;
}

std::optional<bool> SettingsWindow::getBoolValue(const char* section, const char* key, std::optional<bool> default_value) const
{
	std::optional<bool> value;
	if (m_sif)
	{
		bool bvalue;
		if (m_sif->GetBoolValue(section, key, &bvalue))
		{
			value = bvalue;
		}
		else
		{
			value = default_value;
		}
	}
	else
	{
		value = Host::GetBaseBoolSettingValue(section, key, default_value.value_or(false));
	}

	return value;
}

std::optional<int> SettingsWindow::getIntValue(const char* section, const char* key, std::optional<int> default_value) const
{
	std::optional<int> value;
	if (m_sif)
	{
		int ivalue;
		if (m_sif->GetIntValue(section, key, &ivalue))
		{
			value = ivalue;
		}
		else
		{
			value = default_value;
		}
	}
	else
	{
		value = Host::GetBaseIntSettingValue(section, key, default_value.value_or(0));
	}

	return value;
}

std::optional<float> SettingsWindow::getFloatValue(const char* section, const char* key, std::optional<float> default_value) const
{
	std::optional<float> value;
	if (m_sif)
	{
		float fvalue;
		if (m_sif->GetFloatValue(section, key, &fvalue))
		{
			value = fvalue;
		}
		else
		{
			value = default_value;
		}
	}
	else
	{
		value = Host::GetBaseFloatSettingValue(section, key, default_value.value_or(0.0f));
	}

	return value;
}

std::optional<std::string> SettingsWindow::getStringValue(
	const char* section, const char* key, std::optional<const char*> default_value) const
{
	std::optional<std::string> value;
	if (m_sif)
	{
		std::string svalue;
		if (m_sif->GetStringValue(section, key, &svalue))
		{
			value = std::move(svalue);
		}
		else if (default_value.has_value())
		{
			value = default_value.value();
		}
	}
	else
	{
		value = Host::GetBaseStringSettingValue(section, key, default_value.value_or(""));
	}

	return value;
}

void SettingsWindow::setBoolSettingValue(const char* section, const char* key, std::optional<bool> value)
{
	if (m_sif)
	{
		value.has_value() ? m_sif->SetBoolValue(section, key, value.value()) : m_sif->DeleteValue(section, key);
		saveAndReloadGameSettings();
	}
	else
	{
		value.has_value() ? Host::SetBaseBoolSettingValue(section, key, value.value()) : Host::RemoveBaseSettingValue(section, key);
		Host::CommitBaseSettingChanges();
		g_emu_thread->applySettings();
	}
}

void SettingsWindow::setIntSettingValue(const char* section, const char* key, std::optional<int> value)
{
	if (m_sif)
	{
		value.has_value() ? m_sif->SetIntValue(section, key, value.value()) : m_sif->DeleteValue(section, key);
		saveAndReloadGameSettings();
	}
	else
	{
		value.has_value() ? Host::SetBaseIntSettingValue(section, key, value.value()) : Host::RemoveBaseSettingValue(section, key);
		Host::CommitBaseSettingChanges();
		g_emu_thread->applySettings();
	}
}

void SettingsWindow::setFloatSettingValue(const char* section, const char* key, std::optional<float> value)
{
	if (m_sif)
	{
		value.has_value() ? m_sif->SetFloatValue(section, key, value.value()) : m_sif->DeleteValue(section, key);
		saveAndReloadGameSettings();
	}
	else
	{
		value.has_value() ? Host::SetBaseFloatSettingValue(section, key, value.value()) : Host::RemoveBaseSettingValue(section, key);
		Host::CommitBaseSettingChanges();
		g_emu_thread->applySettings();
	}
}

void SettingsWindow::setStringSettingValue(const char* section, const char* key, std::optional<const char*> value)
{
	if (m_sif)
	{
		value.has_value() ? m_sif->SetStringValue(section, key, value.value()) : m_sif->DeleteValue(section, key);
		saveAndReloadGameSettings();
	}
	else
	{
		value.has_value() ? Host::SetBaseStringSettingValue(section, key, value.value()) : Host::RemoveBaseSettingValue(section, key);
		Host::CommitBaseSettingChanges();
		g_emu_thread->applySettings();
	}
}

bool SettingsWindow::containsSettingValue(const char* section, const char* key) const
{
	if (m_sif)
	{
		return m_sif->ContainsValue(section, key);
	}
	else
	{
		return Host::ContainsBaseSettingValue(section, key);
	}
}

void SettingsWindow::removeSettingValue(const char* section, const char* key)
{
	if (m_sif)
	{
		m_sif->DeleteValue(section, key);
		saveAndReloadGameSettings();
	}
	else
	{
		Host::RemoveBaseSettingValue(section, key);
		Host::CommitBaseSettingChanges();
		g_emu_thread->applySettings();
	}
}

void SettingsWindow::saveAndReloadGameSettings()
{
	pxAssert(m_sif);
	QtHost::SaveGameSettings(m_sif.get(), true);
	g_emu_thread->reloadGameSettings();
}

void SettingsWindow::openGamePropertiesDialog(const GameList::Entry* game, const std::string_view title, std::string serial, u32 disc_crc, bool is_elf, const char* category)
{
	const std::string filename = VMManager::GetGameSettingsPath(!is_elf ? serial : std::string_view(), disc_crc);

	// check for an existing dialog with this filename
	for (SettingsWindow* dialog : s_open_game_properties_dialogs)
	{
		if (dialog->isPerGameSettings() && static_cast<INISettingsInterface*>(dialog->m_sif.get())->GetFileName() == filename)
		{
			if (category)
			{
				dialog->setCategory(category);
			}
			dialog->show();
			dialog->raise();
			dialog->activateWindow();
			dialog->setFocus();
			return;
		}
	}

	std::unique_ptr<INISettingsInterface> sif = std::make_unique<INISettingsInterface>(filename);
	if (FileSystem::FileExists(sif->GetFileName().c_str()))
	{
		sif->Load();
	}

	SettingsWindow* dialog = new SettingsWindow(std::move(sif), game, std::move(serial), disc_crc, QtUtils::StringViewToQString(Path::GetFileName(filename)));
	dialog->setGameWindowTitle(QtUtils::StringViewToQString(title));
	if (category)
	{
		dialog->setCategory(category);
	}
	dialog->show();
}

void SettingsWindow::closeGamePropertiesDialogs()
{
	for (SettingsWindow* dialog : s_open_game_properties_dialogs)
	{
		dialog->close();
		dialog->deleteLater();
	}
}

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "moc_SettingsWindow.cpp"
