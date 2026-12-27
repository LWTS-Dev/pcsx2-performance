// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/DX12/D3D12ShaderCache.h"
#include "GS/GS.h"
#include "GS/GSShaderCompileIndicator.h"

#include "Config.h"
#include "ShaderCacheVersion.h"

#include "common/FileSystem.h"
#include "common/Console.h"
#include "common/MD5Digest.h"
#include "common/Path.h"
#include "common/Threading.h"

#include <condition_variable>
#include <deque>
#include <d3dcompiler.h>
#include <mutex>

#pragma pack(push, 1)
struct CacheIndexEntry
{
	u64 source_hash_low;
	u64 source_hash_high;
	u64 macro_hash_low;
	u64 macro_hash_high;
	u64 entry_point_low;
	u64 entry_point_high;
	u32 source_length;
	u32 shader_type;
	u32 file_offset;
	u32 blob_size;
};
#pragma pack(pop)

static bool AppendCacheBlob(std::FILE*& index_file, std::FILE* blob_file, CacheIndexEntry& entry, ID3DBlob* blob)
{
	if (FileSystem::FSeek64(blob_file, 0, SEEK_END) != 0)
		return false;

	const s64 offset = FileSystem::FTell64(blob_file);
	const size_t size = blob->GetBufferSize();
	if (offset < 0 || offset > UINT32_MAX || !size || size > UINT32_MAX - static_cast<u32>(offset))
		return false;

	entry.file_offset = static_cast<u32>(offset);
	entry.blob_size = static_cast<u32>(size);
	if (std::fwrite(blob->GetBufferPointer(), 1, size, blob_file) != size || std::fflush(blob_file) != 0 ||
		std::fwrite(&entry, sizeof(entry), 1, index_file) != 1 || std::fflush(index_file) != 0)
	{
		// Keep previous entries readable, but never append after a short write.
		Console.Error("Failed to write D3D12 cache entry, disabling further writes");
		std::fclose(index_file);
		index_file = nullptr;
		return false;
	}

	return true;
}

// Only the writer touches the append streams once it starts. Lookups use
// independent read cursors and can reuse queued blobs before publication.
class D3D12ShaderCache::CacheWriter
{
	struct Stream
	{
		CacheIndex& index;
		std::FILE*& index_file;
		std::FILE* blob_file;
		FileSystem::ManagedCFilePtr reader;
		bool writable = false;
	};

	struct Write
	{
		Stream* stream;
		CacheIndexKey key;
		ComPtr<ID3DBlob> blob;
	};

	Stream m_shaders;
	Stream m_pipelines;
	std::mutex m_mutex;
	std::condition_variable m_ready;
	std::deque<Write> m_pending;
	size_t m_pending_bytes = 0;
	bool m_stop = false;
	Threading::Thread m_thread;

	static void OpenReader(Stream& stream, const std::string& base)
	{
		if (!stream.blob_file || !stream.index_file)
			return;

		const std::string path = base + ".bin";
		stream.reader = FileSystem::OpenManagedSharedCFile({path.c_str(), "rb", FileSystem::FileShareMode::DenyNone});
		stream.writable = static_cast<bool>(stream.reader);
		if (!stream.writable)
			Console.Warning("Cannot open independent cache reader for '%s', using read-only cache", path.c_str());
	}

	void Run()
	{
		Threading::SetNameOfCurrentThread("D3D12 Cache");
		std::unique_lock lock(m_mutex);
		for (;;)
		{
			m_ready.wait(lock, [this] { return m_stop || !m_pending.empty(); });
			if (m_pending.empty())
				return;

			// A deque keeps the front reference stable across pushes. Leave the
			// in-flight job visible to lookups until both files have been flushed.
			const Write& job = m_pending.front();
			Stream& stream = *job.stream;
			if (stream.writable)
			{
				lock.unlock();
				const CacheIndexKey& key = job.key;
				CacheIndexEntry entry = {};
				entry.source_hash_low = key.source_hash_low;
				entry.source_hash_high = key.source_hash_high;
				entry.macro_hash_low = key.macro_hash_low;
				entry.macro_hash_high = key.macro_hash_high;
				entry.entry_point_low = key.entry_point_low;
				entry.entry_point_high = key.entry_point_high;
				entry.source_length = key.source_length;
				entry.shader_type = static_cast<u32>(key.type);
				const bool saved = AppendCacheBlob(stream.index_file, stream.blob_file, entry, job.blob.get());
				lock.lock();
				if (saved)
					stream.index.emplace(job.key, CacheIndexData{entry.file_offset, entry.blob_size});
				else
					stream.writable = false;
			}
			m_pending_bytes -= job.blob->GetBufferSize();
			m_pending.pop_front();
		}
	}

	Stream& Select(const CacheIndexKey& key)
	{
		return (key.type == EntryType::GraphicsPipeline || key.type == EntryType::ComputePipeline) ?
			m_pipelines : m_shaders;
	}

public:
	explicit CacheWriter(D3D12ShaderCache& cache)
		: m_shaders{cache.m_shader_index, cache.m_shader_index_file, cache.m_shader_blob_file, {}}
		, m_pipelines{cache.m_pipeline_index, cache.m_pipeline_index_file, cache.m_pipeline_blob_file, {}}
	{
		OpenReader(m_shaders, GetCacheBaseFileName("shaders", cache.m_shader_model, cache.m_debug));
		OpenReader(m_pipelines, GetCacheBaseFileName("pipelines", cache.m_shader_model, cache.m_debug));
	}

	~CacheWriter()
	{
		if (m_thread.Joinable())
		{
			{
				std::lock_guard lock(m_mutex);
				m_stop = true;
			}
			m_ready.notify_one();
			m_thread.Join();
		}
	}

	ComPtr<ID3DBlob> Lookup(const CacheIndexKey& key)
	{
		Stream& stream = Select(key);
		CacheIndexData data;
		{
			// Only the GS thread starts or joins the worker. A warm cache may
			// stay single-threaded for its entire lifetime.
			std::unique_lock lock(m_mutex, std::defer_lock);
			if (m_thread.Joinable())
				lock.lock();
			const auto it = stream.index.find(key);
			if (it == stream.index.end())
			{
				for (const Write& job : m_pending)
				{
					if (job.key == key)
						return job.blob;
				}
				return {};
			}
			data = it->second;
		}

		std::FILE* file = stream.reader ? stream.reader.get() : stream.blob_file;
		ComPtr<ID3DBlob> blob;
		if (FAILED(D3DCreateBlob(data.blob_size, blob.put())) ||
			FileSystem::FSeek64(file, data.file_offset, SEEK_SET) != 0 ||
			std::fread(blob->GetBufferPointer(), 1, data.blob_size, file) != data.blob_size)
		{
			Console.Warning("D3D12 cache read failed, compiling from source");
			return {};
		}
		return blob;
	}

	bool CanStorePipeline()
	{
		std::lock_guard lock(m_mutex);
		return m_pipelines.writable;
	}

	void Queue(const CacheIndexKey& key, const ComPtr<ID3DBlob>& blob)
	{
		// A slow disk must not block a draw or grow an unbounded backlog.
		static constexpr size_t MAX_BYTES = 8 * 1024 * 1024;
		Stream& stream = Select(key);
		const size_t size = blob->GetBufferSize();
		if (size > MAX_BYTES)
			return;

		if (!m_thread.Joinable())
		{
			if (!stream.writable)
				return;
			if (!m_thread.Start([this] { Run(); }))
			{
				Console.Warning("Cannot start D3D12 cache writer, using read-only cache");
				m_shaders.writable = m_pipelines.writable = false;
				return;
			}
		}
		{
			std::lock_guard lock(m_mutex);
			if (!stream.writable || m_pending.size() >= 256 || size > MAX_BYTES - m_pending_bytes ||
				stream.index.find(key) != stream.index.end())
			{
				return;
			}

			m_pending.push_back({&stream, key, blob});
			m_pending_bytes += size;
		}
		m_ready.notify_one();
	}
};

D3D12ShaderCache::D3D12ShaderCache() = default;

D3D12ShaderCache::~D3D12ShaderCache()
{
	Close();
}

bool D3D12ShaderCache::CacheIndexKey::operator==(const CacheIndexKey& key) const
{
	return (source_hash_low == key.source_hash_low && source_hash_high == key.source_hash_high &&
			macro_hash_low == key.macro_hash_low && macro_hash_high == key.macro_hash_high &&
			entry_point_low == key.entry_point_low && entry_point_high == key.entry_point_high && type == key.type &&
			source_length == key.source_length);
}

bool D3D12ShaderCache::CacheIndexKey::operator!=(const CacheIndexKey& key) const
{
	return (source_hash_low != key.source_hash_low || source_hash_high != key.source_hash_high ||
			macro_hash_low != key.macro_hash_low || macro_hash_high != key.macro_hash_high ||
			entry_point_low != key.entry_point_low || entry_point_high != key.entry_point_high || type != key.type ||
			source_length != key.source_length);
}

bool D3D12ShaderCache::Open(D3D::ShaderModel shader_model, bool debug)
{
	pxAssert(shader_model >= D3D::ShaderModel::SM51);
	Close();
	m_shader_model = shader_model;
	m_debug = debug;

	bool result = true;

	if (!GSConfig.DisableShaderCache)
	{
		const std::string base_shader_filename = GetCacheBaseFileName("shaders", m_shader_model, debug);
		const std::string shader_index_filename = base_shader_filename + ".idx";
		const std::string shader_blob_filename = base_shader_filename + ".bin";

		if (!ReadExisting(
				shader_index_filename, shader_blob_filename, m_shader_index_file, m_shader_blob_file, m_shader_index))
		{
			result = CreateNew(shader_index_filename, shader_blob_filename, m_shader_index_file, m_shader_blob_file);
		}

		if (result)
		{
			const std::string base_pipelines_filename = GetCacheBaseFileName("pipelines", m_shader_model, debug);
			const std::string pipelines_index_filename = base_pipelines_filename + ".idx";
			const std::string pipelines_blob_filename = base_pipelines_filename + ".bin";

			if (!ReadExisting(pipelines_index_filename, pipelines_blob_filename, m_pipeline_index_file,
					m_pipeline_blob_file, m_pipeline_index))
			{
				result = CreateNew(
					pipelines_index_filename, pipelines_blob_filename, m_pipeline_index_file, m_pipeline_blob_file);
			}
		}
	}

	if (m_shader_blob_file || m_pipeline_blob_file)
		m_writer = std::make_unique<CacheWriter>(*this);
	return result;
}

void D3D12ShaderCache::Close()
{
	m_writer.reset();
	m_pipeline_index.clear();
	m_shader_index.clear();
	if (m_pipeline_index_file)
	{
		std::fclose(m_pipeline_index_file);
		m_pipeline_index_file = nullptr;
	}
	if (m_pipeline_blob_file)
	{
		std::fclose(m_pipeline_blob_file);
		m_pipeline_blob_file = nullptr;
	}
	if (m_shader_index_file)
	{
		std::fclose(m_shader_index_file);
		m_shader_index_file = nullptr;
	}
	if (m_shader_blob_file)
	{
		std::fclose(m_shader_blob_file);
		m_shader_blob_file = nullptr;
	}
}

void D3D12ShaderCache::InvalidatePipelineCache()
{
	m_writer.reset();
	m_pipeline_index.clear();
	if (m_pipeline_blob_file)
	{
		std::fclose(m_pipeline_blob_file);
		m_pipeline_blob_file = nullptr;
	}

	if (m_pipeline_index_file)
	{
		std::fclose(m_pipeline_index_file);
		m_pipeline_index_file = nullptr;
	}

	if (GSConfig.DisableShaderCache)
		return;

	const std::string base_pipelines_filename = GetCacheBaseFileName("pipelines", m_shader_model, m_debug);
	const std::string pipelines_index_filename = base_pipelines_filename + ".idx";
	const std::string pipelines_blob_filename = base_pipelines_filename + ".bin";
	CreateNew(pipelines_index_filename, pipelines_blob_filename, m_pipeline_index_file, m_pipeline_blob_file);
	m_writer = std::make_unique<CacheWriter>(*this);
}

bool D3D12ShaderCache::CreateNew(
	const std::string& index_filename, const std::string& blob_filename, std::FILE*& index_file, std::FILE*& blob_file)
{
	if (FileSystem::FileExists(index_filename.c_str()))
	{
		Console.Warning("Removing existing index file '%s'", index_filename.c_str());
		FileSystem::DeleteFilePath(index_filename.c_str());
	}
	if (FileSystem::FileExists(blob_filename.c_str()))
	{
		Console.Warning("Removing existing blob file '%s'", blob_filename.c_str());
		FileSystem::DeleteFilePath(blob_filename.c_str());
	}

	index_file = FileSystem::OpenCFile(index_filename.c_str(), "wb");
	if (!index_file)
	{
		Console.Error("Failed to open index file '%s' for writing", index_filename.c_str());
		return false;
	}

	const u32 file_version = SHADER_CACHE_VERSION;
	if (std::fwrite(&file_version, sizeof(file_version), 1, index_file) != 1)
	{
		Console.Error("Failed to write version to index file '%s'", index_filename.c_str());
		std::fclose(index_file);
		index_file = nullptr;
		FileSystem::DeleteFilePath(index_filename.c_str());
		return false;
	}

	blob_file = FileSystem::OpenSharedCFile({blob_filename.c_str(), "w+b", FileSystem::FileShareMode::DenyWrite});
	if (!blob_file)
	{
		Console.Error("Failed to open blob file '%s' for writing", blob_filename.c_str());
		std::fclose(index_file);
		index_file = nullptr;
		FileSystem::DeleteFilePath(index_filename.c_str());
		return false;
	}

	return true;
}

bool D3D12ShaderCache::ReadExisting(const std::string& index_filename, const std::string& blob_filename,
	std::FILE*& index_file, std::FILE*& blob_file, CacheIndex& index)
{
	index_file = FileSystem::OpenCFile(index_filename.c_str(), "r+b");
	if (!index_file)
	{
		// Never recreate a cache held by another instance.
		if (errno != ENOENT)
		{
			Console.Warning("Cannot open cache index '%s', skipping cache", index_filename.c_str());
			return true;
		}

		return false;
	}

	auto close_cache = [&](bool recreate) {
		if (!recreate)
			Console.Warning("Disabling cache after I/O error reading '%s'", index_filename.c_str());
		index.clear();
		if (blob_file)
		{
			std::fclose(blob_file);
			blob_file = nullptr;
		}
		std::fclose(index_file);
		index_file = nullptr;
		return !recreate;
	};

	u32 file_version;
	if (std::fread(&file_version, sizeof(file_version), 1, index_file) != 1 || file_version != SHADER_CACHE_VERSION)
	{
		if (std::ferror(index_file))
			return close_cache(false);
		Console.Error("Bad file version in '%s'", index_filename.c_str());
		return close_cache(true);
	}

	blob_file = FileSystem::OpenSharedCFile({blob_filename.c_str(), "r+b", FileSystem::FileShareMode::DenyWrite});
	if (!blob_file)
	{
		if (errno != ENOENT)
			return close_cache(false);
		Console.Error("Blob file '%s' is missing", blob_filename.c_str());
		return close_cache(true);
	}

	const s64 blob_file_size = FileSystem::FSize64(blob_file);
	if (blob_file_size < 0)
		return close_cache(false);

	CacheIndexEntry entries[64];
	for (;;)
	{
		const size_t bytes = std::fread(entries, 1, sizeof(entries), index_file);
		if (std::ferror(index_file))
			return close_cache(false);

		for (size_t i = 0; i < bytes / sizeof(CacheIndexEntry); i++)
		{
			const CacheIndexEntry& entry = entries[i];
			if (!entry.blob_size || static_cast<s64>(entry.file_offset) + entry.blob_size > blob_file_size)
			{
				Console.Error("Invalid cache entry in '%s', rebuilding cache", index_filename.c_str());
				return close_cache(true);
			}

			const CacheIndexKey key{entry.source_hash_low, entry.source_hash_high, entry.macro_hash_low,
				entry.macro_hash_high, entry.entry_point_low, entry.entry_point_high, entry.source_length,
				static_cast<EntryType>(entry.shader_type)};
			index.emplace(key, CacheIndexData{entry.file_offset, entry.blob_size});
		}

		if (bytes == sizeof(entries))
			continue;

		// Overwrite any interrupted final record on the next append.
		const s64 tail = bytes % sizeof(CacheIndexEntry);
		if (!std::feof(index_file) || FileSystem::FSeek64(index_file, -tail, SEEK_END) != 0)
			return close_cache(false);
		break;
	}

	DevCon.WriteLn("Read %zu entries from '%s'", index.size(), index_filename.c_str());
	return true;
}

std::string D3D12ShaderCache::GetCacheBaseFileName(const std::string_view type, D3D::ShaderModel shader_model, bool debug)
{
	std::string base_filename = "d3d12_";
	base_filename += type;
	base_filename += "_";
	base_filename += D3D::ShaderModelToCacheString(shader_model);

	if (debug)
		base_filename += "_debug";

	return Path::Combine(EmuFolders::Cache, base_filename);
}

union MD5Hash
{
	struct
	{
		u64 low;
		u64 high;
	};
	u8 hash[16];
};

D3D12ShaderCache::CacheIndexKey D3D12ShaderCache::GetShaderCacheKey(
	EntryType type, const std::string_view shader_code, const D3D_SHADER_MACRO* macros, const char* entry_point)
{
	union
	{
		struct
		{
			u64 hash_low;
			u64 hash_high;
		};
		u8 hash[16];
	};

	CacheIndexKey key = {};
	key.type = type;

	MD5Digest digest;
	digest.Update(shader_code.data(), static_cast<u32>(shader_code.length()));
	digest.Final(hash);
	key.source_hash_low = hash_low;
	key.source_hash_high = hash_high;
	key.source_length = static_cast<u32>(shader_code.length());

	if (macros)
	{
		digest.Reset();
		for (const D3D_SHADER_MACRO* macro = macros; macro->Name != nullptr; macro++)
		{
			digest.Update(macro->Name, std::strlen(macro->Name));
			digest.Update(macro->Definition, std::strlen(macro->Definition));
		}
		digest.Final(hash);
		key.macro_hash_low = hash_low;
		key.macro_hash_high = hash_high;
	}

	digest.Reset();
	digest.Update(entry_point, static_cast<u32>(std::strlen(entry_point)));
	digest.Final(hash);
	key.entry_point_low = hash_low;
	key.entry_point_high = hash_high;

	return key;
}

D3D12ShaderCache::CacheIndexKey D3D12ShaderCache::GetPipelineCacheKey(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& gpdesc)
{
	MD5Digest digest;
	u32 length = sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC);

	if (gpdesc.VS.BytecodeLength > 0)
	{
		digest.Update(gpdesc.VS.pShaderBytecode, static_cast<u32>(gpdesc.VS.BytecodeLength));
		length += static_cast<u32>(gpdesc.VS.BytecodeLength);
	}
	if (gpdesc.GS.BytecodeLength > 0)
	{
		digest.Update(gpdesc.GS.pShaderBytecode, static_cast<u32>(gpdesc.GS.BytecodeLength));
		length += static_cast<u32>(gpdesc.GS.BytecodeLength);
	}
	if (gpdesc.PS.BytecodeLength > 0)
	{
		digest.Update(gpdesc.PS.pShaderBytecode, static_cast<u32>(gpdesc.PS.BytecodeLength));
		length += static_cast<u32>(gpdesc.PS.BytecodeLength);
	}

	digest.Update(&gpdesc.BlendState, sizeof(gpdesc.BlendState));
	digest.Update(&gpdesc.SampleMask, sizeof(gpdesc.SampleMask));
	digest.Update(&gpdesc.RasterizerState, sizeof(gpdesc.RasterizerState));
	digest.Update(&gpdesc.DepthStencilState, sizeof(gpdesc.DepthStencilState));

	for (u32 i = 0; i < gpdesc.InputLayout.NumElements; i++)
	{
		const D3D12_INPUT_ELEMENT_DESC& ie = gpdesc.InputLayout.pInputElementDescs[i];
		digest.Update(ie.SemanticName, static_cast<u32>(std::strlen(ie.SemanticName)));
		digest.Update(&ie.SemanticIndex, sizeof(ie.SemanticIndex));
		digest.Update(&ie.Format, sizeof(ie.Format));
		digest.Update(&ie.InputSlot, sizeof(ie.InputSlot));
		digest.Update(&ie.AlignedByteOffset, sizeof(ie.AlignedByteOffset));
		digest.Update(&ie.InputSlotClass, sizeof(ie.InputSlotClass));
		digest.Update(&ie.InstanceDataStepRate, sizeof(ie.InstanceDataStepRate));
		length += sizeof(D3D12_INPUT_ELEMENT_DESC);
	}

	digest.Update(&gpdesc.IBStripCutValue, sizeof(gpdesc.IBStripCutValue));
	digest.Update(&gpdesc.PrimitiveTopologyType, sizeof(gpdesc.PrimitiveTopologyType));
	digest.Update(&gpdesc.NumRenderTargets, sizeof(gpdesc.NumRenderTargets));
	digest.Update(gpdesc.RTVFormats, sizeof(gpdesc.RTVFormats));
	digest.Update(&gpdesc.DSVFormat, sizeof(gpdesc.DSVFormat));
	digest.Update(&gpdesc.SampleDesc, sizeof(gpdesc.SampleDesc));
	digest.Update(&gpdesc.Flags, sizeof(gpdesc.Flags));

	MD5Hash h;
	digest.Final(h.hash);

	return CacheIndexKey{h.low, h.high, 0, 0, 0, 0, length, EntryType::GraphicsPipeline};
}

D3D12ShaderCache::CacheIndexKey D3D12ShaderCache::GetPipelineCacheKey(const D3D12_COMPUTE_PIPELINE_STATE_DESC& gpdesc)
{
	MD5Digest digest;
	u32 length = sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC);

	if (gpdesc.CS.BytecodeLength > 0)
	{
		digest.Update(gpdesc.CS.pShaderBytecode, static_cast<u32>(gpdesc.CS.BytecodeLength));
		length += static_cast<u32>(gpdesc.CS.BytecodeLength);
	}

	MD5Hash h;
	digest.Final(h.hash);

	return CacheIndexKey{h.low, h.high, 0, 0, 0, 0, length, EntryType::ComputePipeline};
}

D3D12ShaderCache::ComPtr<ID3DBlob> D3D12ShaderCache::GetShaderBlob(EntryType type, std::string_view shader_code,
	const D3D_SHADER_MACRO* macros /* = nullptr */, const char* entry_point /* = "main" */)
{
	const auto key = GetShaderCacheKey(type, shader_code, macros, entry_point);
	if (m_writer)
	{
		if (ComPtr<ID3DBlob> blob = m_writer->Lookup(key))
			return blob;
	}
	return CompileAndAddShaderBlob(key, shader_code, macros, entry_point);
}

D3D12ShaderCache::ComPtr<ID3D12PipelineState> D3D12ShaderCache::GetPipelineState(
	ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
{
	const auto key = GetPipelineCacheKey(desc);

	ComPtr<ID3DBlob> blob;
	if (!m_writer || !(blob = m_writer->Lookup(key)))
		return CompileAndAddPipeline(device, key, desc);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc_with_blob(desc);
	desc_with_blob.CachedPSO.pCachedBlob = blob->GetBufferPointer();
	desc_with_blob.CachedPSO.CachedBlobSizeInBytes = blob->GetBufferSize();

	ComPtr<ID3D12PipelineState> pso;
	const HRESULT hr = device->CreateGraphicsPipelineState(&desc_with_blob, IID_PPV_ARGS(pso.put()));
	if (FAILED(hr))
	{
		Console.Warning("Creating cached PSO failed: %08X. Invalidating cache.", hr);
		InvalidatePipelineCache();
		pso = CompileAndAddPipeline(device, key, desc);
	}

	return pso;
}

D3D12ShaderCache::ComPtr<ID3D12PipelineState> D3D12ShaderCache::GetPipelineState(
	ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc)
{
	const auto key = GetPipelineCacheKey(desc);

	ComPtr<ID3DBlob> blob;
	if (!m_writer || !(blob = m_writer->Lookup(key)))
		return CompileAndAddPipeline(device, key, desc);

	D3D12_COMPUTE_PIPELINE_STATE_DESC desc_with_blob(desc);
	desc_with_blob.CachedPSO.pCachedBlob = blob->GetBufferPointer();
	desc_with_blob.CachedPSO.CachedBlobSizeInBytes = blob->GetBufferSize();

	ComPtr<ID3D12PipelineState> pso;
	const HRESULT hr = device->CreateComputePipelineState(&desc_with_blob, IID_PPV_ARGS(pso.put()));
	if (FAILED(hr))
	{
		Console.Warning("Creating cached PSO failed: %08X. Invalidating cache.", hr);
		InvalidatePipelineCache();
		pso = CompileAndAddPipeline(device, key, desc);
	}

	return pso;
}

D3D12ShaderCache::ComPtr<ID3DBlob> D3D12ShaderCache::CompileAndAddShaderBlob(
	const CacheIndexKey& key, std::string_view shader_code, const D3D_SHADER_MACRO* macros, const char* entry_point)
{
	ComPtr<ID3DBlob> blob;

	switch (key.type)
	{
		case EntryType::VertexShader:
			blob =
				D3D::CompileShader(D3D::ShaderType::Vertex, m_shader_model, m_debug, shader_code, macros, entry_point);
			break;
		case EntryType::PixelShader:
			blob =
				D3D::CompileShader(D3D::ShaderType::Pixel, m_shader_model, m_debug, shader_code, macros, entry_point);
			break;
		case EntryType::ComputeShader:
			blob =
				D3D::CompileShader(D3D::ShaderType::Compute, m_shader_model, m_debug, shader_code, macros, entry_point);
			break;
		default:
			break;
	}

	if (!blob)
		return {};

	if (m_writer)
		m_writer->Queue(key, blob);
	return blob;
}

D3D12ShaderCache::ComPtr<ID3D12PipelineState> D3D12ShaderCache::CompileAndAddPipeline(
	ID3D12Device* device, const CacheIndexKey& key, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& gpdesc)
{
	const GSShaderCompileIndicator::CompileTimer compile_timer;

	ComPtr<ID3D12PipelineState> pso;
	HRESULT hr = device->CreateGraphicsPipelineState(&gpdesc, IID_PPV_ARGS(pso.put()));
	if (FAILED(hr))
	{
		Console.Error("Creating cached PSO failed: %08X", hr);
		return {};
	}

	AddPipelineToBlob(key, pso.get());
	return pso;
}

D3D12ShaderCache::ComPtr<ID3D12PipelineState> D3D12ShaderCache::CompileAndAddPipeline(
	ID3D12Device* device, const CacheIndexKey& key, const D3D12_COMPUTE_PIPELINE_STATE_DESC& gpdesc)
{
	const GSShaderCompileIndicator::CompileTimer compile_timer;

	ComPtr<ID3D12PipelineState> pso;
	HRESULT hr = device->CreateComputePipelineState(&gpdesc, IID_PPV_ARGS(pso.put()));
	if (FAILED(hr))
	{
		Console.Error("Creating cached compute PSO failed: %08X", hr);
		return {};
	}

	AddPipelineToBlob(key, pso.get());
	return pso;
}

bool D3D12ShaderCache::AddPipelineToBlob(const CacheIndexKey& key, ID3D12PipelineState* pso)
{
	if (!m_writer || !m_writer->CanStorePipeline())
		return false;

	ComPtr<ID3DBlob> blob;
	HRESULT hr = pso->GetCachedBlob(blob.put());
	if (FAILED(hr))
	{
		Console.Warning("Failed to get cached PSO data: %08X", hr);
		return false;
	}

	m_writer->Queue(key, blob);
	return true;
}
