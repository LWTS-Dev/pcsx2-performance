// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GameListRefreshThread.h"

#include "pcsx2/GameList.h"
#include "pcsx2/Host.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/ProgressCallback.h"

#include <utility>

AsyncRefreshProgressCallback::AsyncRefreshProgressCallback(const bool popup_on_error, GameListRefreshThread& parent)
	: m_parent(parent)
	, m_popup_on_error(popup_on_error)
{
}

void AsyncRefreshProgressCallback::Cancel()
{
	m_cancel_requested.store(true);
}

bool AsyncRefreshProgressCallback::IsCancelled() const
{
	return m_cancel_requested.load();
}

void AsyncRefreshProgressCallback::SetStatusText(const char* const text)
{
	QString new_text(QString::fromUtf8(text));
	if (new_text == m_status_text)
	{
		return;
	}

	m_status_text = std::move(new_text);
	fireUpdate();
}

void AsyncRefreshProgressCallback::SetProgressRange(const u32 range)
{
	BaseProgressCallback::SetProgressRange(range);
	if (static_cast<int>(m_progress_range) == m_last_range)
	{
		return;
	}

	m_last_range = static_cast<int>(m_progress_range);
	fireUpdate();
}

void AsyncRefreshProgressCallback::SetProgressValue(const u32 value)
{
	BaseProgressCallback::SetProgressValue(value);
	if (static_cast<int>(m_progress_value) == m_last_value)
	{
		return;
	}

	m_last_value = static_cast<int>(m_progress_value);
	fireUpdate();
}

void AsyncRefreshProgressCallback::SetTitle(const char* const title)
{
}

void AsyncRefreshProgressCallback::DisplayError(const char* const message)
{
	if (m_popup_on_error)
	{
		Host::ReportErrorAsync(TRANSLATE_SV("GameListRefreshThread", "Error"), message);
	}
	else
	{
		ERROR_LOG("{}", message);
	}
}

void AsyncRefreshProgressCallback::DisplayWarning(const char* const message)
{
	pxFailRel("Not implemented.");
}

void AsyncRefreshProgressCallback::DisplayInformation(const char* const message)
{
	pxFailRel("Not implemented.");
}

void AsyncRefreshProgressCallback::DisplayDebugMessage(const char* const message)
{
	qDebug() << message;
}

void AsyncRefreshProgressCallback::ModalError(const char* const message)
{
	pxFailRel("Not implemented.");
}

bool AsyncRefreshProgressCallback::ModalConfirmation(const char* const message)
{
	pxFailRel("Not implemented.");
	return false;
}

void AsyncRefreshProgressCallback::ModalInformation(const char* const message)
{
	pxFailRel("Not implemented.");
}

void AsyncRefreshProgressCallback::fireUpdate()
{
	m_parent.refreshProgress(m_status_text, m_last_value, m_last_range);
}

GameListRefreshThread::GameListRefreshThread(const bool invalidate_cache, const bool popup_on_error)
	: QThread()
	, m_progress(popup_on_error, *this)
	, m_invalidate_cache(invalidate_cache)
{
}

GameListRefreshThread::~GameListRefreshThread() = default;

void GameListRefreshThread::cancel()
{
	m_progress.Cancel();
}

void GameListRefreshThread::run()
{
	GameList::Refresh(m_invalidate_cache, false, &m_progress);
	emit refreshComplete();
}

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "moc_GameListRefreshThread.cpp"
