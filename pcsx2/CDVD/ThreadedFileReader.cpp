// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "ThreadedFileReader.h"
#include "Host.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/HostSys.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/SmallString.h"
#include "common/Threading.h"
#include "common/Timer.h"

#include <cstring>
#include <limits>
#include <new>

// Make sure buffer size is bigger than the cutoff where PCSX2 emulates a seek
// If buffers are smaller than that, we can't keep up with linear reads
static constexpr u32 MINIMUM_SIZE = 128 * 1024;

ThreadedFileReader::ThreadedFileReader()
{
	m_readThread = std::thread([](ThreadedFileReader* r) { r->Loop(); }, this);
}

ThreadedFileReader::~ThreadedFileReader()
{
	{
		std::lock_guard lock(m_mtx);
		m_quit = true;
	}
	m_condition.notify_one();
	m_readThread.join();
	for (auto& buffer : m_buffer)
		if (buffer.ptr)
			free(buffer.ptr);
}

size_t ThreadedFileReader::CopyBlocks(void* dst, const void* src, size_t size) const
{
	char* cdst = static_cast<char*>(dst);
	const char* csrc = static_cast<const char*>(src);
	const char* cend = csrc + size;
	if (m_internalBlockSize)
	{
		// CHD probes may request a wider sector than the stored unit.
		const u32 stride = InternalBlockSize();
		if (m_blocksize > stride || size % stride != 0)
		{
			return 0;
		}
		if (m_blocksize == stride)
		{
			std::memcpy(dst, src, size);
			return size;
		}
		for (; csrc < cend; csrc += m_internalBlockSize, cdst += m_blocksize)
		{
			memcpy(cdst, csrc, m_blocksize);
		}
		return cdst - static_cast<char*>(dst);
	}
	else
	{
		memcpy(dst, src, size);
		return size;
	}
}

void ThreadedFileReader::Loop()
{
	Threading::SetNameOfCurrentThread("ISO Decompress");

	std::unique_lock<std::mutex> lock(m_mtx);

	while (true)
	{
		while (!m_requestSize && !m_warming && !m_quit)
			m_condition.wait(lock);

		if (m_quit)
			return;

		if (!m_requestSize)
		{
			WarmOneChunk(lock);
			continue;
		}

		u64 requestOffset;
		u32 requestSize;

		bool ok = true;
		m_running = true;

		for (;;)
		{
			void* ptr = m_requestPtr.load(std::memory_order_acquire);
			requestOffset = m_requestOffset;
			requestSize = m_requestSize;
			lock.unlock();

			if (ptr)
				ok = Decompress(ptr, requestOffset, requestSize);

			// There's a potential for a race here when doing synchronous reads. Basically, another request can come in,
			// after we release the lock, but before we store null to indicate we're finished. So, we do a compare-exchange
			// instead, to detect when this happens, and if so, reload all the inputs and try again.
			if (!m_requestPtr.compare_exchange_strong(ptr, nullptr, std::memory_order_release))
			{
				lock.lock();
				continue;
			}

			if (ptr)
			{
				m_requestPtr.notify_all();
			}
			break;
		}

		if (ok && !m_requestCancelled.load(std::memory_order_acquire) && !m_requestPtr.load(std::memory_order_acquire))
		{
			// Readahead
			Chunk chunk = ChunkForOffset(requestOffset + requestSize);
			if (chunk.chunkID >= 0)
			{
				int buffersFilled = 0;
				Buffer* buf = GetBlockPtr(chunk);
				// Cancel readahead if a new request comes in
				while (buf && !m_requestPtr.load(std::memory_order_acquire))
				{
					u32 bufsize = buf->size.load(std::memory_order_relaxed);
					chunk = ChunkForOffset(buf->offset + bufsize);
					if (chunk.chunkID < 0)
						break;
					if (buf->offset + bufsize != chunk.offset || chunk.length + bufsize > buf->cap)
					{
						buffersFilled++;
						if (buffersFilled >= 2)
							break;
						buf = GetBlockPtr(chunk);
					}
					else
					{
						int amt = ReadChunk(static_cast<char*>(buf->ptr) + bufsize, chunk.chunkID);
						if (amt <= 0)
							break;
						buf->size.store(bufsize + amt, std::memory_order_release);
					}
				}
			}
		}

		lock.lock();
		if (requestSize == m_requestSize && requestOffset == m_requestOffset && !m_requestPtr)
		{
			// If no one's added more work, mark this one as done
			m_requestSize = 0;
		}

		m_running = false;
		m_condition.notify_one(); // For things waiting on m_running == false
	}
}

ThreadedFileReader::Buffer* ThreadedFileReader::GetBlockPtr(const Chunk& block)
{
	for (int i = 0; i < static_cast<int>(std::size(m_buffer)); i++)
	{
		u32 size = m_buffer[i].size.load(std::memory_order_relaxed);
		u64 offset = m_buffer[i].offset;
		if (size && offset <= block.offset && offset + size >= block.offset + block.length)
		{
			m_nextBuffer = (i + 1) % std::size(m_buffer);
			return m_buffer + i;
		}
	}

	Buffer& buf = m_buffer[m_nextBuffer];
	{
		// This can be called from both the read thread threads in ReadSync
		// Calls from ReadSync are done with the lock already held to keep the read thread out
		// Therefore we should only lock on the read thread
		std::unique_lock<std::mutex> lock(m_mtx, std::defer_lock);
		if (std::this_thread::get_id() == m_readThread.get_id())
			lock.lock();
		u32 size = std::max(block.length, MINIMUM_SIZE);
		if (buf.cap < size)
		{
			void* const resized = std::realloc(buf.ptr, size);
			if (!resized)
			{
				return nullptr;
			}
			buf.ptr = resized;
			buf.cap = size;
		}
		buf.size.store(0, std::memory_order_relaxed);
	}
	int size = ReadChunk(buf.ptr, block.chunkID);
	if (size > 0)
	{
		buf.offset = block.offset;
		buf.size.store(size, std::memory_order_release);
		m_nextBuffer = (m_nextBuffer + 1) % std::size(m_buffer);
		return &buf;
	}
	return nullptr;
}

bool ThreadedFileReader::Decompress(void* target, u64 begin, u32 size)
{
	char* write = static_cast<char*>(target);
	u32 remaining = size;
	u64 off = begin;
	while (remaining)
	{
		if (m_requestCancelled.load(std::memory_order_relaxed))
			return false;

		Chunk chunk = ChunkForOffset(off);
		if (chunk.chunkID < 0 || chunk.length == 0)
		{
			return false;
		}
		if (m_internalBlockSize || chunk.offset != off || chunk.length > remaining)
		{
			Buffer* buf = GetBlockPtr(chunk);
			if (!buf)
				return false;
			u32 bufoff = off - buf->offset;
			u32 bufsize = buf->size.load(std::memory_order_relaxed);
			if (bufsize <= bufoff)
				return false;
			u32 len = std::min(bufsize - bufoff, remaining);
			const size_t copied = CopyBlocks(write, static_cast<char*>(buf->ptr) + bufoff, len);
			if (!copied)
			{
				return false;
			}
			write += copied;
			remaining -= len;
			off += len;
		}
		else
		{
			int amt = ReadChunk(write, chunk.chunkID);
			if (amt < static_cast<int>(chunk.length))
				return false;
			write += chunk.length;
			remaining -= chunk.length;
			off += chunk.length;
		}
	}
	m_amtRead += write - static_cast<char*>(target);
	return true;
}

bool ThreadedFileReader::TryCachedRead(void*& buffer, u64& offset, u32& size, const std::lock_guard<std::mutex>&)
{
	// Run through twice so that if m_buffer[1] contains the first half and m_buffer[0] contains the second half it still works
	m_amtRead = 0;
	if (size && offset <= m_warmedBytes && size <= m_warmedBytes - offset)
	{
		m_amtRead = static_cast<int>(CopyBlocks(buffer, m_imageCache.get() + offset, size));
		m_cacheHitBytes += m_amtRead;
		size = 0;
		return true;
	}

	// Fully precached flat images already contain decoded bytes. Copy the
	// requested sectors directly without waking the chunk reader.
	const std::span<const u8> decoded = GetDecodedPrecache();
	if (size && offset < decoded.size() && size <= decoded.size() - offset)
	{
		m_amtRead = static_cast<int>(CopyBlocks(buffer, decoded.data() + offset, size));
		size = 0;
		return true;
	}

	u64 end = 0;

	for (int i = 0; i < static_cast<int>(std::size(m_buffer) * 2); i++)
	{
		Buffer& buf = m_buffer[i % std::size(m_buffer)];
		u32 bufsize = buf.size.load(std::memory_order_acquire);
		if (!bufsize)
			continue;
		if (end)
		{
			if (buf.offset == end)
			{
				return true;
			}
			continue;
		}
		if (buf.offset <= offset && buf.offset + bufsize > offset)
		{
			u32 off = offset - buf.offset;
			u32 cpysize = std::min(size, bufsize - off);
			size_t read = CopyBlocks(buffer, static_cast<char*>(buf.ptr) + off, cpysize);
			if (!read)
			{
				return false;
			}
			m_amtRead += read;
			size -= cpysize;
			offset += cpysize;
			buffer = static_cast<char*>(buffer) + read;
			if (size == 0)
				end = buf.offset + bufsize;
		}
	}
	return false;
}

bool ThreadedFileReader::IsSectorCached(u32 sector)
{
	const u32 size = InternalBlockSize();
	const u64 offset = static_cast<u64>(sector) * size + m_dataoffset;
	std::lock_guard<std::mutex> lock(m_mtx);
	const u64 resident = std::max<u64>(m_warmedBytes, GetDecodedPrecache().size());
	return size && offset <= resident && size <= resident - offset;
}

void ThreadedFileReader::StartBackgroundPrecache()
{
	std::lock_guard lock(m_mtx);
	const u64 size = GetImageSize();
	if (!size || m_imageCache)
		return;

	// Some codecs always write a full final hunk, including its padding.
	const Chunk last = ChunkForOffset(size - 1);
	if (last.chunkID < 0 || last.offset >= size || last.length > std::numeric_limits<u64>::max() - last.offset)
		return;
	const u64 capacity = std::max(size, last.offset + last.length);
	Error error;
	if (capacity > std::numeric_limits<size_t>::max())
		return;
	if (!CheckAvailableMemoryForPrecaching(capacity, &error))
	{
		Console.Warning("Background disc cache skipped: %s", error.GetDescription().c_str());
		return;
	}

	m_imageCapacity = static_cast<size_t>(capacity);
	m_imageCache.reset(new (std::nothrow) u8[m_imageCapacity]);
	if (!m_imageCache)
	{
		Console.Warning("Background disc cache allocation failed.");
		return;
	}
	m_imageSize = size;
	m_warming = true;
	m_condition.notify_one();
}

void ThreadedFileReader::WarmOneChunk(std::unique_lock<std::mutex>& lock)
{
	// Foreground reads and this worker share the codec. Yield after every chunk.
	const u64 offset = m_warmedBytes;
	const Chunk chunk = ChunkForOffset(offset);
	int count = 0;
	if (chunk.chunkID >= 0 && chunk.offset == offset && chunk.length && chunk.length <= m_imageCapacity - offset)
	{
		m_running = true;
		lock.unlock();
		const auto start = Common::Timer::GetCurrentValue();
		count = ReadChunk(m_imageCache.get() + offset, chunk.chunkID);
		const auto elapsed = Common::Timer::GetCurrentValue() - start;
		lock.lock();
		m_warmReadTicks += elapsed;
		m_running = false;
		m_condition.notify_all();
	}

	const u64 needed = std::min<u64>(chunk.length, m_imageSize - offset);
	if (count <= 0 || static_cast<u64>(count) < needed)
	{
		Console.Warning("Background disc read stopped at byte %llu.", static_cast<unsigned long long>(offset));
		m_warming = false;
	}
	else
	{
		m_warmedBytes += needed;
		if (m_warmedBytes == m_imageSize)
		{
			m_warming = false;
			Console.WriteLn("Background disc cache ready (%.1f MiB, %.1f ms reading and decoding).",
				static_cast<double>(m_imageSize) / Size1MiB, Common::Timer::ConvertValueToMilliseconds(m_warmReadTicks));
		}
	}
}

bool ThreadedFileReader::Precache(ProgressCallback* progress, Error* error)
{
	CancelAndWaitUntilStopped();
	progress->SetStatusText(SmallString::from_format(TRANSLATE_FS("CDVD", "Precaching {}..."), Path::GetFileName(m_filename)).c_str());
	return Precache2(progress, error);
}

bool ThreadedFileReader::Precache2(ProgressCallback* progress, Error* error)
{
	Error::SetStringView(error, TRANSLATE_SV("CDVD", "Precaching is not supported for this file format."));
	return false;
}

bool ThreadedFileReader::CheckAvailableMemoryForPrecaching(u64 required_size, Error* error)
{
	// We want to check available physical memory instead of total.
	const u64 memory_available = GetAvailablePhysicalMemory();
	// Reserve 2GB of available memory for headroom.
	constexpr u64 memory_reserve = 2147483648;
	const u64 max_precache_size = std::max(s64{0}, static_cast<s64>(memory_available - memory_reserve));

	if (required_size > max_precache_size)
	{
		Error::SetStringFmt(error,
			TRANSLATE_FS("CDVD", "Not enough memory available for precaching ({:.2f} GB required)."),
			static_cast<double>(required_size + memory_reserve) / static_cast<double>(Size1GiB));
		return false;
	}

	return true;
}

bool ThreadedFileReader::Open(std::string filename, Error* error)
{
	CancelAndWaitUntilStopped();
	return Open2(std::move(filename), error);
}

int ThreadedFileReader::ReadSync(void* pBuffer, u32 sector, u32 count)
{
	// A synchronous probe must not reuse the worker's result counter
	// while a foreground sector is still being decoded.
	FinishRead();
	const u32 blocksize = InternalBlockSize();
	const u64 bytes = static_cast<u64>(count) * blocksize;
	if (bytes == 0 || bytes > INT32_MAX)
	{
		return bytes == 0 ? 0 : -1;
	}
	u64 offset = static_cast<u64>(sector) * blocksize + m_dataoffset;
	u32 size = static_cast<u32>(bytes);
	{
		std::lock_guard<std::mutex> l(m_mtx);
		if (TryCachedRead(pBuffer, offset, size, l))
			return m_amtRead;

		if (size > 0 && !m_running)
		{
			m_requestCancelled.store(false, std::memory_order_relaxed);
			// Don't wait for read thread to start back up
			if (Decompress(pBuffer, offset, size))
			{
				offset += size;
				size = 0;
			}
		}

		if (size == 0)
		{
			// For readahead
			m_requestOffset = offset - 1;
			m_requestSize = 1;
			m_requestPtr.store(nullptr, std::memory_order_relaxed);
		}
		else
		{
			m_requestOffset = offset;
			m_requestSize = size;
			m_requestPtr.store(pBuffer, std::memory_order_release);
		}
		m_requestCancelled.store(false, std::memory_order_relaxed);
	}
	m_condition.notify_one();
	if (size == 0)
		return m_amtRead;
	return FinishRead();
}

void ThreadedFileReader::CancelAndWaitUntilStopped(void)
{
	m_requestCancelled.store(true, std::memory_order_relaxed);
	std::unique_lock<std::mutex> lock(m_mtx);

	// Prevent the last request being picked up, if there was one.
	// m_requestCancelled just stops the current decompress.
	m_requestSize = 0;
	m_warming = false;

	while (m_running)
		m_condition.wait(lock);
	// A request queued while the worker was warming may never have started.
	if (m_requestPtr.load(std::memory_order_relaxed))
	{
		m_amtRead = 0;
		m_requestPtr.store(nullptr, std::memory_order_release);
		m_requestPtr.notify_all();
	}
}

void ThreadedFileReader::BeginRead(void* pBuffer, u32 sector, u32 count)
{
	// The next request may reuse exactly the same destination pointer.
	CancelRead();
	const u32 blocksize = InternalBlockSize();
	const u64 bytes = static_cast<u64>(count) * blocksize;
	if (bytes == 0 || bytes > INT32_MAX)
	{
		m_amtRead = bytes == 0 ? 0 : -1;
		return;
	}
	u64 offset = static_cast<u64>(sector) * blocksize + m_dataoffset;
	u32 size = static_cast<u32>(bytes);
	{
		std::lock_guard<std::mutex> l(m_mtx);
		if (TryCachedRead(pBuffer, offset, size, l))
			return;
		if (size == 0)
		{
			// For readahead
			m_requestOffset = offset - 1;
			m_requestSize = 1;
			m_requestPtr.store(nullptr, std::memory_order_relaxed);
		}
		else
		{
			m_requestOffset = offset;
			m_requestSize = size;
			m_requestPtr.store(pBuffer, std::memory_order_release);
		}
		m_requestCancelled.store(false, std::memory_order_relaxed);
	}
	m_condition.notify_one();
}

int ThreadedFileReader::FinishRead(void)
{
	// Wait on the completion value itself. The worker publishes the data
	// before readahead and does not hold the queue mutex when notifying.
	while (void* pending = m_requestPtr.load(std::memory_order_acquire))
	{
		m_requestPtr.wait(pending, std::memory_order_acquire);
	}
	return m_amtRead;
}

void ThreadedFileReader::CancelRead(void)
{
	if (m_requestPtr.load(std::memory_order_acquire) == nullptr)
	{
		return;
	}
	m_requestCancelled.store(true, std::memory_order_release);
	FinishRead();
}

void ThreadedFileReader::Close(void)
{
	CancelAndWaitUntilStopped();
	for (auto& buf : m_buffer)
		buf.size.store(0, std::memory_order_relaxed);
	if (m_imageCache)
	{
		Console.WriteLn("Background disc cache closed (%.1f MiB warmed, %.1f MiB served).",
			static_cast<double>(m_warmedBytes) / Size1MiB, static_cast<double>(m_cacheHitBytes) / Size1MiB);
		m_imageCache.reset();
		m_warmedBytes = 0;
		m_cacheHitBytes = 0;
		m_warmReadTicks = 0;
	}
	Close2();
}

void ThreadedFileReader::SetBlockSize(u32 bytes)
{
	m_blocksize = bytes;
}

void ThreadedFileReader::SetDataOffset(u32 bytes)
{
	m_dataoffset = bytes;
}
