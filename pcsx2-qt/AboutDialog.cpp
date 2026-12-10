// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "pcsx2/SupportURLs.h"

#include "AboutDialog.h"
#include "QtHost.h"
#include "QtUtils.h"

#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/SmallString.h"

#include <QtCore/QFileInfo>
#include <QtCore/QString>
#include <QtCore/QUrl>
#include <QtGui/QDesktopServices>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QTextBrowser>
#include <QtWidgets/QVBoxLayout>

static QString GetDocFileUrl(std::string_view name)
{
#ifdef _WIN32
	// Windows uses the docs directory in bin.
	const std::string path = Path::Combine(EmuFolders::AppRoot,
		TinyString::from_format("docs" FS_OSPATH_SEPARATOR_STR "{}", name));
#else
	// Linux/Mac has this in the Resources directory.
	const std::string path = Path::Combine(EmuFolders::Resources,
		TinyString::from_format("docs" FS_OSPATH_SEPARATOR_STR "{}", name));
#endif
	return QUrl::fromLocalFile(QString::fromStdString(path)).toString();
}

AboutDialog::AboutDialog(QWidget* parent)
	: QDialog(parent)
{
	m_ui.setupUi(this);

	const Qt::WindowFlags context_help_hint(Qt::WindowContextHelpButtonHint);
	setWindowFlags(windowFlags() & ~context_help_hint);
	setFixedSize(geometry().width(), geometry().height());

	m_ui.scmversion->setTextInteractionFlags(Qt::TextSelectableByMouse);
	m_ui.scmversion->setText(QtHost::GetAppNameAndVersion());

	m_ui.links->setTextInteractionFlags(Qt::TextBrowserInteraction);
	m_ui.links->setText(QStringLiteral(
		R"(<a href="%1">%2</a> | <a href="%3">%4</a> | <a href="%5">%6</a> | <a href="%7">%8</a> | <a href="%9">%10</a>)")
			.arg(getWebsiteUrl())
			.arg(tr("Website"))
			.arg(getSupportForumsUrl())
			.arg(tr("Support Forums"))
			.arg(getGitHubRepositoryUrl())
			.arg(tr("GitHub Repository"))
			.arg(getLicenseUrl())
			.arg(tr("License"))
			.arg(getThirdPartyLicensesUrl())
			.arg(tr("Third-Party Licenses")));

	connect(m_ui.links, &QLabel::linkActivated, this, &AboutDialog::linksLinkActivated);
	connect(m_ui.buttonBox, &QDialogButtonBox::rejected, this, &QDialog::close);
}

AboutDialog::~AboutDialog() = default;

QString AboutDialog::getWebsiteUrl()
{
	return QString::fromUtf8(PCSX2_WEBSITE_URL);
}

QString AboutDialog::getSupportForumsUrl()
{
	return QString::fromUtf8(PCSX2_FORUMS_URL);
}

QString AboutDialog::getGitHubRepositoryUrl()
{
	return QString::fromUtf8(PCSX2_GITHUB_URL);
}

QString AboutDialog::getLicenseUrl()
{
	return GetDocFileUrl("GPL.html");
}

QString AboutDialog::getThirdPartyLicensesUrl()
{
	return GetDocFileUrl("ThirdPartyLicenses.html");
}

QString AboutDialog::getWikiUrl()
{
	return QString::fromUtf8(PCSX2_WIKI_URL);
}

QString AboutDialog::getDocumentationUrl()
{
	return QString::fromUtf8(PCSX2_DOCUMENTATION_URL);
}

QString AboutDialog::getDiscordServerUrl()
{
	return QString::fromUtf8(PCSX2_DISCORD_URL);
}

namespace
{
	struct HTMLDialogOptions
	{
		const QString title;
		const QString path;
	};
} // namespace

static void showHTMLDialog(QWidget* parent, const HTMLDialogOptions& options)
{
	QDialog dialog(parent);
	dialog.setMinimumSize(700, 400);
	dialog.setWindowTitle(options.title);
	dialog.setWindowIcon(QtHost::GetAppIcon());

	QVBoxLayout* const layout = new QVBoxLayout(&dialog);

	QTextBrowser* const tb = new QTextBrowser(&dialog);
	tb->setAcceptRichText(true);
	tb->setReadOnly(true);
	tb->setOpenExternalLinks(true);

	const QFileInfo fi(options.path);
	if (!fi.exists() || !fi.isReadable())
	{
		tb->setText(AboutDialog::tr("File not found: %1").arg(options.path));
	}
	else
	{
		tb->setSource(QUrl::fromLocalFile(options.path));
	}

	layout->addWidget(tb, 1);

	QDialogButtonBox* const bb = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
	QObject::connect(bb->button(QDialogButtonBox::Close), &QPushButton::clicked, &dialog, &QDialog::done);
	layout->addWidget(bb, 0);

	dialog.exec();
}

void AboutDialog::linksLinkActivated(const QString& link)
{
	const QUrl url(link);
	if (!url.isValid())
		return;

	if (!url.isLocalFile())
	{
		QDesktopServices::openUrl(url);
		return;
	}

	const HTMLDialogOptions options{
		.title = tr("View Document"),
		.path = url.toLocalFile(),
	};
	showHTMLDialog(this, options);
}

#include "moc_AboutDialog.cpp" // NOLINT(bugprone-suspicious-include): Qt requires the generated meta-object definitions.
