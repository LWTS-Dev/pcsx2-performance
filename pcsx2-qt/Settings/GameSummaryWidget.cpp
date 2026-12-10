// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GameSummaryWidget.h"
#include "SettingsWindow.h"
#include "MainWindow.h"
#include "QtHost.h"
#include "QtProgressCallback.h"
#include "QtUtils.h"

#include "pcsx2/CDVD/IsoHasher.h"
#include "pcsx2/GameDatabase.h"
#include "pcsx2/GameList.h"
#include "pcsx2/SIO/Pad/Pad.h"

#include "common/Error.h"

#include "fmt/format.h"

#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QSignalBlocker>
#include <QtGui/QBrush>
#include <QtGui/QColor>
#include <QtGui/QIcon>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpacerItem>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QTableWidgetItem>
#include <QtWidgets/QVBoxLayout>

namespace
{
	constexpr char SETTINGS_SECTION[] = "EmuCore";
	constexpr char INPUT_PROFILE_KEY[] = "InputProfileName";
	constexpr char DISC_PATH_KEY[] = "DiscPath";
	constexpr char RESTORE_TITLE_VALUE[] = "";
	constexpr int DEFAULT_INPUT_PROFILE_INDEX = 0;
	constexpr int RESTORE_REGION_VALUE = -1;
	constexpr char REGION_ICON_FORMAT[] = "%1/icons/flags/%2.svg";
	constexpr char CRC_FORMAT[] = "{:08X}";
	constexpr char REDUMP_SEARCH_URL_FORMAT[] = "https://redump.info/discs?q={}";
	constexpr char WIKI_URL_FORMAT[] = "https://wiki.pcsx2.net/{}";
	constexpr char TRACK_VALUE_FORMAT[] = QT_TRANSLATE_NOOP("GameSummaryWidget", "%1");
	//: First arg is a GameList compat; second is a string with space followed by star rating OR empty if Unknown compat
	constexpr char COMPATIBILITY_LABEL_FORMAT[] = QT_TRANSLATE_NOOP("GameSummaryWidget", "%0%1");
	//: First arg is filled-in stars for game compatibility; second is empty stars; should be swapped for RTL languages
	constexpr char COMPATIBILITY_STARS_FORMAT[] = QT_TRANSLATE_NOOP("GameSummaryWidget", " %0%1");
	constexpr qsizetype FIRST_COMPATIBILITY_VALUE = static_cast<qsizetype>(GameList::CompatibilityRating::Nothing);
	constexpr qsizetype LAST_COMPATIBILITY_VALUE = static_cast<qsizetype>(GameList::CompatibilityRating::Perfect);
	const QString FILLED_COMPATIBILITY_STAR = QStringLiteral("★");
	const QString EMPTY_COMPATIBILITY_STAR = QStringLiteral("☆");
	const QString VERIFIED_TRACK_MARK = QStringLiteral("\u2713");
	const QString UNVERIFIED_TRACK_MARK = QStringLiteral("\u2715");
	const QColor VERIFIED_TRACK_COLOR(0, 200, 0);
	const QColor UNVERIFIED_TRACK_COLOR(200, 0, 0);

	struct TrackTableColumn
	{
		const int index;
		const int width;
	};

	struct TrackTableLayout
	{
		const TrackTableColumn number;
		const std::optional<TrackTableColumn> mode;
		const TrackTableColumn start;
		const TrackTableColumn sectors;
		const TrackTableColumn size;
		const TrackTableColumn hash;
		const TrackTableColumn status;
		const int column_count;
	};

	constexpr TrackTableLayout CD_TRACK_TABLE_LAYOUT{
		{0, 20}, TrackTableColumn{1, 60}, {2, 70}, {3, 70}, {4, 100}, {5, 220}, {6, 40}, 7};
	constexpr TrackTableLayout DVD_TRACK_TABLE_LAYOUT{
		{0, 20}, std::nullopt, {1, 100}, {2, 100}, {3, 100}, {4, 220}, {5, 40}, 6};
} // namespace

GameSummaryWidget::GameSummaryWidget(const GameList::Entry& entry, SettingsWindow& settings_dialog, QWidget* parent)
	: QWidget(parent)
	, m_dialog(settings_dialog)
	, m_page_layout(*this)
	, m_entry_path(entry.path)
{
	m_page_layout.setupTab(m_ui);

	const QString base_path(QtHost::GetResourcesBasePath());
	for (int region_index = 0; region_index < m_ui.region->count(); region_index++)
	{
		m_ui.region->setItemIcon(region_index,
			QIcon(QString::fromLatin1(REGION_ICON_FORMAT).arg(base_path).arg(GameList::RegionToFlagFilename(static_cast<GameList::Region>(region_index)))));
	}

	populateInputProfiles();
	populateDetails(entry);
	connect(m_ui.title, &QLineEdit::editingFinished, this, [this]() {
		if (!m_ui.title->isModified())
		{
			return;
		}

		setCustomTitle(m_ui.title->text().toStdString());
		m_ui.title->setModified(false);
	});
	connect(m_ui.restoreTitle, &QAbstractButton::clicked, this, [this]() {
		setCustomTitle(RESTORE_TITLE_VALUE);
	});
	connect(m_ui.region, &QComboBox::currentIndexChanged, this, [this](int index) {
		setCustomRegion(index);
	});
	connect(m_ui.restoreRegion, &QAbstractButton::clicked, this, [this]() {
		setCustomRegion(RESTORE_REGION_VALUE);
	});
	populateDiscPath(entry);
	populateTrackList(entry);

	connect(m_ui.inputProfile, &QComboBox::currentIndexChanged, this, &GameSummaryWidget::onInputProfileChanged);
	connect(m_ui.verify, &QAbstractButton::clicked, this, &GameSummaryWidget::onVerifyClicked);
	connect(m_ui.searchHash, &QAbstractButton::clicked, this, &GameSummaryWidget::onSearchHashClicked);
	connect(m_ui.checkWiki, &QAbstractButton::clicked, this,
		[this, serial = entry.serial]() { onCheckWikiClicked(serial); });

	GameList::CustomAttributes attributes;
	GameList::CheckCustomAttributesForPath(m_entry_path, attributes);
	m_ui.restoreTitle->setEnabled(attributes.has_custom_title);
	m_ui.restoreRegion->setEnabled(attributes.has_custom_region);
	m_ui.checkWiki->setEnabled(!entry.serial.empty());

	m_dialog.registerWidgetHelp(m_ui.inputProfile, tr("Input Profile"), tr("Shared (Default)"),
		tr("Selects the controller input profile to use for this game. Choosing a specific profile allows custom controller bindings without changing global settings."));
}

GameSummaryWidget::~GameSummaryWidget() = default;

void GameSummaryWidget::populateInputProfiles()
{
	for (const std::string& name : Pad::GetInputProfileNames())
	{
		m_ui.inputProfile->addItem(QString::fromStdString(name));
	}
}

void GameSummaryWidget::populateDetails(const GameList::Entry& entry)
{
	const QSignalBlocker region_signal_blocker(m_ui.region);
	const QSignalBlocker input_profile_signal_blocker(m_ui.inputProfile);

	m_ui.title->setText(QString::fromStdString(entry.title));
	m_ui.titleSort->setText(QString::fromStdString(entry.title_sort));
	m_ui.titleEN->setText(QString::fromStdString(entry.title_en));
	m_ui.path->setText(QString::fromStdString(entry.path));
	m_ui.serial->setText(QString::fromStdString(entry.serial));
	m_ui.crc->setText(QString::fromStdString(fmt::format(CRC_FORMAT, entry.crc)));
	m_ui.type->setCurrentIndex(static_cast<int>(entry.type));
	m_ui.region->setCurrentIndex(static_cast<int>(entry.region));
	m_ui.compatibility->setText(
		tr(COMPATIBILITY_LABEL_FORMAT)
			.arg(GameList::EntryCompatibilityRatingToString(entry.compatibility_rating, true))
			.arg([&entry]() {
				switch (entry.compatibility_rating)
				{
					case GameList::CompatibilityRating::Unknown:
					{
						return QString();
					}
					default:
					{
						const qsizetype compatibility_value = static_cast<qsizetype>(entry.compatibility_rating);
						return tr(COMPATIBILITY_STARS_FORMAT).arg(FILLED_COMPATIBILITY_STAR.repeated(compatibility_value - FIRST_COMPATIBILITY_VALUE)).arg(EMPTY_COMPATIBILITY_STAR.repeated(LAST_COMPATIBILITY_VALUE - compatibility_value));
					}
				}
			}()));

	int row = 0;
	m_ui.detailsFormLayout->getWidgetPosition(m_ui.titleSort, &row, nullptr);
	m_ui.detailsFormLayout->setRowVisible(row, !entry.title_sort.empty());
	m_ui.detailsFormLayout->getWidgetPosition(m_ui.titleEN, &row, nullptr);
	m_ui.detailsFormLayout->setRowVisible(row, !entry.title_en.empty());

	const std::optional<std::string> profile(m_dialog.getStringValue(SETTINGS_SECTION, INPUT_PROFILE_KEY, std::nullopt));
	if (profile.has_value())
	{
		m_ui.inputProfile->setCurrentIndex(m_ui.inputProfile->findText(QString::fromStdString(profile.value())));
	}
	else
	{
		m_ui.inputProfile->setCurrentIndex(DEFAULT_INPUT_PROFILE_INDEX);
	}
}

void GameSummaryWidget::populateDiscPath(const GameList::Entry& entry)
{
	switch (entry.type)
	{
		case GameList::EntryType::ELF:
		{
			const std::optional<std::string> iso_path(m_dialog.getStringValue(SETTINGS_SECTION, DISC_PATH_KEY, std::nullopt));
			if (iso_path.has_value() && !iso_path->empty())
			{
				m_ui.discPath->setText(QString::fromStdString(iso_path.value()));
			}

			connect(m_ui.discPath, &QLineEdit::textChanged, this, &GameSummaryWidget::onDiscPathChanged);
			connect(m_ui.discPathBrowse, &QPushButton::clicked, this, &GameSummaryWidget::onDiscPathBrowseClicked);
			connect(m_ui.discPathClear, &QPushButton::clicked, m_ui.discPath, &QLineEdit::clear);
			break;
		}
		default:
		{
			// Makes no sense to have disc override for a disc.
			int row = 0;
			m_ui.detailsFormLayout->getWidgetPosition(m_ui.label_discPath, &row, nullptr);
			m_ui.detailsFormLayout->removeRow(row);
			m_ui.discPath = nullptr;
			m_ui.discPathBrowse = nullptr;
			m_ui.discPathClear = nullptr;
			break;
		}
	}
}

void GameSummaryWidget::onInputProfileChanged(int index)
{
	if (index == DEFAULT_INPUT_PROFILE_INDEX)
	{
		m_dialog.setStringSettingValue(SETTINGS_SECTION, INPUT_PROFILE_KEY, std::nullopt);
	}
	else
	{
		m_dialog.setStringSettingValue(SETTINGS_SECTION, INPUT_PROFILE_KEY, m_ui.inputProfile->itemText(index).toUtf8());
	}
}

void GameSummaryWidget::onDiscPathChanged(const QString& value)
{
	if (value.isEmpty())
	{
		m_dialog.removeSettingValue(SETTINGS_SECTION, DISC_PATH_KEY);
	}
	else
	{
		m_dialog.setStringSettingValue(SETTINGS_SECTION, DISC_PATH_KEY, value.toStdString().c_str());
	}

	// force rescan of elf to update the serial
	g_main_window->rescanFile(m_entry_path);

	const std::unique_lock<std::recursive_mutex> lock = GameList::GetLock();
	const GameList::Entry* const entry = GameList::GetEntryForPath(m_entry_path.c_str());
	if (entry)
	{
		populateDetails(*entry);
		m_dialog.setSerial(entry->serial);
		m_ui.checkWiki->setEnabled(!entry->serial.empty());
	}
}

void GameSummaryWidget::onDiscPathBrowseClicked()
{
	const QString filename(QFileDialog::getOpenFileName(
		QtUtils::GetRootWidget(this), tr("Select Disc Path"), QString(), qApp->translate("MainWindow", MainWindow::DISC_IMAGE_FILTER)));
	if (filename.isEmpty())
	{
		return;
	}

	// let the signal take care of it
	m_ui.discPath->setText(QDir::toNativeSeparators(filename));
}

void GameSummaryWidget::populateTrackList(const GameList::Entry& entry)
{
	switch (entry.type)
	{
		case GameList::EntryType::PS1Disc:
		case GameList::EntryType::PS2Disc:
		{
			break;
		}
		default:
		{
			m_ui.verify->setEnabled(false);
			showVerifyStatus(tr("Game is not a CD/DVD."));
			return;
		}
	}

	if (QtHost::IsVMValid())
	{
		m_ui.verify->setEnabled(false);
		showVerifyStatus(tr("Track list unavailable while virtual machine is running."));
		return;
	}

	IsoHasher hasher;
	Error error;
	if (!hasher.Open(m_entry_path, &error))
	{
		m_ui.verify->setEnabled(false);
		showVerifyStatus(QString::fromStdString(error.GetDescription()));
		return;
	}

	const TrackTableLayout& layout = hasher.IsCD() ? CD_TRACK_TABLE_LAYOUT : DVD_TRACK_TABLE_LAYOUT;
	const auto AddColumn = [this](const TrackTableColumn& column, const QString& text) {
		std::unique_ptr<QTableWidgetItem> item = std::make_unique<QTableWidgetItem>(text);
		m_ui.tracks->insertColumn(column.index);
		m_ui.tracks->setHorizontalHeaderItem(column.index, item.release());
	};
	const auto SetColumn = [this](int row, const TrackTableColumn& column, const QString& text) {
		std::unique_ptr<QTableWidgetItem> item = std::make_unique<QTableWidgetItem>(text);
		m_ui.tracks->setItem(row, column.index, item.release());
	};

	// columns depend on CD vs DVD.
	AddColumn(layout.number, tr("#"));
	if (layout.mode.has_value())
	{
		AddColumn(layout.mode.value(), tr("Mode"));
	}
	AddColumn(layout.start, tr("Start"));
	AddColumn(layout.sectors, tr("Sectors"));
	AddColumn(layout.size, tr("Size"));
	AddColumn(layout.hash, tr("MD5"));
	AddColumn(layout.status, tr("Status"));

	for (const IsoHasher::Track& track : hasher.GetTracks())
	{
		const int row = m_ui.tracks->rowCount();
		m_ui.tracks->insertRow(row);

		SetColumn(row, layout.number, tr(TRACK_VALUE_FORMAT).arg(track.number));

		if (layout.mode.has_value())
		{
			SetColumn(row, layout.mode.value(), QtUtils::StringViewToQString(IsoHasher::GetTrackTypeString(track.type)));
		}
		SetColumn(row, layout.start, tr(TRACK_VALUE_FORMAT).arg(track.start_lsn));
		SetColumn(row, layout.sectors, tr(TRACK_VALUE_FORMAT).arg(track.sectors));
		SetColumn(row, layout.size, tr(TRACK_VALUE_FORMAT).arg(track.size));
		SetColumn(row, layout.hash, tr("<not computed>"));
		SetColumn(row, layout.status, QString());
	}

	if (layout.mode.has_value())
	{
		QtUtils::ResizeColumnsForTableView(m_ui.tracks,
			{layout.number.width, layout.mode->width, layout.start.width, layout.sectors.width, layout.size.width, layout.hash.width, layout.status.width});
	}
	else
	{
		QtUtils::ResizeColumnsForTableView(m_ui.tracks,
			{layout.number.width, layout.start.width, layout.sectors.width, layout.size.width, layout.hash.width, layout.status.width});
	}
}

void GameSummaryWidget::onVerifyClicked()
{
	// Can't do this while a VM is running because of stupid CDVD.
	if (QtHost::IsVMValid())
	{
		QMessageBox::critical(QtUtils::GetRootWidget(this), tr("Error"), tr("Cannot verify image while a game is running."));
		return;
	}

	IsoHasher hasher;
	Error error;
	if (!hasher.Open(m_entry_path, &error))
	{
		const QString message(QString::fromStdString(error.GetDescription()));
		QMessageBox::critical(QtUtils::GetRootWidget(this), tr("Error"), message);
		return;
	}

	const TrackTableLayout& layout = hasher.IsCD() ? CD_TRACK_TABLE_LAYOUT : DVD_TRACK_TABLE_LAYOUT;
	if (!std::cmp_equal(m_ui.tracks->rowCount(), hasher.GetTrackCount()))
	{
		showVerifyStatus(tr("Track count changed. Verification skipped; close and reopen game properties to reload the track list."));
		return;
	}
	if (m_ui.tracks->columnCount() != layout.column_count)
	{
		showVerifyStatus(tr("Track layout changed. Verification skipped; close and reopen game properties to reload the track list."));
		return;
	}

	QtModalProgressCallback callback(this);
	hasher.ComputeHashes(&callback);
	if (callback.IsCancelled())
	{
		return;
	}

	int row = 0;

	// convert to database format
	std::vector<GameDatabase::TrackHash> track_hashes;
	track_hashes.reserve(hasher.GetTrackCount());
	for (const IsoHasher::Track& track : hasher.GetTracks())
	{
		GameDatabase::TrackHash track_hash;
		track_hash.size = track.size;
		if (track.hash.empty() || !track_hash.parseHash(track.hash))
		{
			m_ui.verify->setEnabled(false);
			showVerifyStatus(tr("One or more tracks is missing."));
			return;
		}

		// Use the first track's hash as the redump search term.
		if (m_redump_search_keyword.empty())
		{
			m_redump_search_keyword = track_hash.toString();
		}

		track_hashes.push_back(track_hash);
	}

	// match the hashes. can't use vector<bool> here because it's not an actual array
	const std::unique_ptr<bool[]> validation_results = std::make_unique<bool[]>(hasher.GetTrackCount());
	std::string match_error;
	const GameDatabase::HashDatabaseEntry* const hash_entry =
		GameDatabase::lookupHash(track_hashes.data(), track_hashes.size(), validation_results.get(), &match_error);

	// fill the UI with both the hashes and validation results
	for (u32 track_index = 0; track_index < hasher.GetTrackCount(); track_index++)
	{
		QTableWidgetItem* const hash_item = m_ui.tracks->item(row, layout.hash.index);
		if (!hash_item)
		{
			showVerifyStatus(tr("Track hash cell is missing. Results cannot be shown; close and reopen game properties to reload the track list."));
			return;
		}
		QTableWidgetItem* const status_item = m_ui.tracks->item(row, layout.status.index);
		if (!status_item)
		{
			showVerifyStatus(tr("Track status cell is missing. Results cannot be shown; close and reopen game properties to reload the track list."));
			return;
		}

		const bool result = validation_results[track_index];
		const QBrush brush(result ? VERIFIED_TRACK_COLOR : UNVERIFIED_TRACK_COLOR);

		hash_item->setText(QString::fromStdString(hasher.GetTrack(track_index).hash));
		hash_item->setForeground(brush);
		status_item->setText(result ? VERIFIED_TRACK_MARK : UNVERIFIED_TRACK_MARK);
		status_item->setForeground(brush);
		row++;
	}

	if (hash_entry)
	{
		if (!hash_entry->version.empty())
		{
			setVerifyResult(tr("Verified as %1 [%2] (Version %3).")
					.arg(QString::fromStdString(hash_entry->name))
					.arg(QString::fromStdString(hash_entry->serial))
					.arg(QString::fromStdString(hash_entry->version)));
		}
		else
		{
			setVerifyResult(tr("Verified as %1 [%2].")
					.arg(QString::fromStdString(hash_entry->name))
					.arg(QString::fromStdString(hash_entry->serial)));
		}
	}
	else
	{
		setVerifyResult(QString::fromStdString(match_error));
	}
}

void GameSummaryWidget::onSearchHashClicked()
{
	if (m_redump_search_keyword.empty())
	{
		return;
	}

	QtUtils::OpenURL(this, fmt::format(REDUMP_SEARCH_URL_FORMAT, m_redump_search_keyword).c_str());
}

void GameSummaryWidget::onCheckWikiClicked(const std::string& serial)
{
	QtUtils::OpenURL(this, fmt::format(WIKI_URL_FORMAT, serial).c_str());
}

void GameSummaryWidget::showVerifyStatus(const QString& message)
{
	m_ui.verifyResult->setPlainText(message);
	m_ui.verifyResult->setVisible(true);
}

void GameSummaryWidget::setVerifyResult(const QString& error)
{
	m_ui.verify->setVisible(false);
	m_ui.verifyButtonLayout->removeWidget(m_ui.verify);
	m_ui.verify->deleteLater();
	m_ui.verify = nullptr;
	m_ui.verifyButtonLayout->removeItem(m_ui.verifyButtonSpacer);
	{
		const std::unique_ptr<QSpacerItem> spacer(m_ui.verifyButtonSpacer);
		m_ui.verifyButtonSpacer = nullptr;
	}
	m_ui.verifyLayout->removeItem(m_ui.verifyButtonLayout);
	m_ui.verifyButtonLayout->deleteLater();
	m_ui.verifyButtonLayout = nullptr;
	m_ui.verifyLayout->update();
	updateGeometry();

	showVerifyStatus(error);
	m_ui.searchHash->setVisible(true);
}

void GameSummaryWidget::repopulateCurrentDetails()
{
	const std::unique_lock<std::recursive_mutex> lock = GameList::GetLock();
	const GameList::Entry* const entry = GameList::GetEntryForPath(m_entry_path.c_str());
	if (entry)
	{
		populateDetails(*entry);
		m_dialog.setGameWindowTitle(QString::fromStdString(entry->title));
	}
}

void GameSummaryWidget::setCustomTitle(const std::string& text)
{
	m_ui.restoreTitle->setEnabled(!text.empty());

	GameList::SaveCustomTitleForPath(m_entry_path, text);
	repopulateCurrentDetails();
}

void GameSummaryWidget::setCustomRegion(int region)
{
	m_ui.restoreRegion->setEnabled(region > RESTORE_REGION_VALUE);

	GameList::SaveCustomRegionForPath(m_entry_path, region);
	repopulateCurrentDetails();
}

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "moc_GameSummaryWidget.cpp"
