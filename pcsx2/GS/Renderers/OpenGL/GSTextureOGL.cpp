// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/OpenGL/GSDeviceOGL.h"
#include "GS/Renderers/OpenGL/GSTextureOGL.h"
#include "GS/Renderers/OpenGL/GLState.h"
#include "GS/GSExtra.h"
#include "GS/GSPerfMon.h"
#include "GS/GSGL.h"

#include "common/Console.h"
#include "common/BitUtils.h"
#include "common/AlignedMalloc.h" // IWYU pragma: keep
#include "common/StringUtil.h"
#include "common/ScopedGuard.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

// Looking across a range of GPUs, the optimal copy alignment for Vulkan drivers seems
// to be between 1 (AMD/NV) and 64 (Intel). So, we'll go with 64 here.
static constexpr u32 TEXTURE_UPLOAD_ALIGNMENT = 64;

// The pitch alignment must be less or equal to the upload alignment.
// We need 32 here for AVX2, so 64 is also fine.
static constexpr u32 TEXTURE_UPLOAD_PITCH_ALIGNMENT = 64;

namespace
{
	struct DownloadDimensions
	{
		const u32 width;
		const u32 height;
		const GSTexture::Format format;
	};

	struct DownloadLayout
	{
		u32 pitch;
		u32 size;
		u32 pixel_bytes;
	};

	static bool GetDownloadLayout(const DownloadDimensions& dimensions, DownloadLayout& layout)
	{
		if (dimensions.width == 0)
		{
			return false;
		}
		if (dimensions.height == 0)
		{
			return false;
		}
		if (!std::in_range<GLsizei>(dimensions.width))
		{
			Console.Error("OpenGL download width exceeds GLsizei.");
			return false;
		}
		if (!std::in_range<GLsizei>(dimensions.height))
		{
			Console.Error("OpenGL download height exceeds GLsizei.");
			return false;
		}
		switch (dimensions.format)
		{
			case GSTexture::Format::Color:
			case GSTexture::Format::ColorHQ:
			case GSTexture::Format::ColorHDR:
			case GSTexture::Format::ColorClip:
			case GSTexture::Format::DepthStencil:
			case GSTexture::Format::DepthColor:
			case GSTexture::Format::UNorm8:
			case GSTexture::Format::UInt16:
			case GSTexture::Format::UInt32:
			case GSTexture::Format::PrimID:
			{
				break;
			}
			default:
			{
				Console.Error("OpenGL pixel downloads require an uncompressed texture format.");
				return false;
			}
		}

		const u32 pixel_bytes = GSTexture::GetCompressedBytesPerBlock(dimensions.format);
		const u64 row_bytes = static_cast<u64>(dimensions.width) * pixel_bytes;
		if (row_bytes > std::numeric_limits<u32>::max() - (TEXTURE_UPLOAD_PITCH_ALIGNMENT - 1U))
		{
			Console.Error("OpenGL download pitch exceeds the supported range.");
			return false;
		}
		const u32 pitch = Common::AlignUpPow2(static_cast<u32>(row_bytes), TEXTURE_UPLOAD_PITCH_ALIGNMENT);
		const u64 size = static_cast<u64>(pitch) * dimensions.height;
		if (!std::in_range<u32>(size))
		{
			Console.Error("OpenGL download allocation exceeds the supported range.");
			return false;
		}
		if (!std::in_range<GLsizeiptr>(size))
		{
			Console.Error("OpenGL download allocation exceeds GLsizeiptr.");
			return false;
		}
		layout = DownloadLayout{.pitch = pitch, .size = static_cast<u32>(size), .pixel_bytes = pixel_bytes};
		return true;
	}

	static void* GetPixelBufferOffset(const u32 offset)
	{
		// A bound pixel buffer makes this value a byte offset, not a CPU address.
		// NOLINTNEXTLINE(performance-no-int-to-ptr)
		return reinterpret_cast<void*>(static_cast<uintptr_t>(offset));
	}
	static bool IsUploadMappingValid(const GLStreamBuffer& buffer, const GLStreamBuffer::MappingResult& map,
		const u32 requested_size)
	{
		if (!map.pointer)
		{
			Console.Error("OpenGL upload stream returned a null mapping.");
			return false;
		}
		if (map.buffer_offset > buffer.GetSize())
		{
			Console.Error("OpenGL upload stream offset exceeds its storage.");
			return false;
		}
		if (requested_size > buffer.GetSize() - map.buffer_offset)
		{
			Console.Error("OpenGL upload mapping exceeds its buffer capacity.");
			return false;
		}
		if ((map.buffer_offset % TEXTURE_UPLOAD_ALIGNMENT) != 0)
		{
			Console.Error("OpenGL upload mapping offset is not aligned.");
			return false;
		}
		if (map.space_aligned < requested_size / TEXTURE_UPLOAD_ALIGNMENT)
		{
			Console.Error("OpenGL upload mapping has insufficient reserved space.");
			return false;
		}
		return true;
	}

} // namespace

GSTextureOGL::GSTextureOGL(Usage usage, int width, int height, int levels, Format format)
{
	// OpenGL didn't like dimensions of size 0
	m_size.x = std::max(1, width);
	m_size.y = std::max(1, height);
	m_usage = usage;
	m_format = format;
	m_texture_id = 0;
	m_mipmap_levels = 1;

	// Bunch of constant parameter
	switch (m_format)
	{
		// 1 channel integer
		case Format::PrimID:
		{
			m_gl_format = GL_R32F;
			m_int_format = GL_RED;
			m_int_type = GL_INT;
			m_int_shift = 2;
			break;
		}
		case Format::UInt32:
		{
			m_gl_format = GL_R32UI;
			m_int_format = GL_RED_INTEGER;
			m_int_type = GL_UNSIGNED_INT;
			m_int_shift = 2;
			break;
		}
		case Format::UInt16:
		{
			m_gl_format = GL_R16UI;
			m_int_format = GL_RED_INTEGER;
			m_int_type = GL_UNSIGNED_SHORT;
			m_int_shift = 1;
			break;

			// 1 channel normalized
		}
		case Format::UNorm8:
		{
			m_gl_format = GL_R8;
			m_int_format = GL_RED;
			m_int_type = GL_UNSIGNED_BYTE;
			m_int_shift = 0;
			break;

			// 1 channel float
		}
		case Format::DepthColor:
		{
			m_gl_format = GL_R32F;
			m_int_format = GL_RED;
			m_int_type = GL_FLOAT;
			m_int_shift = 2;
			break;

			// 4 channel normalized
		}
		case Format::Color:
		{
			m_gl_format = GL_RGBA8;
			m_int_format = GL_RGBA;
			m_int_type = GL_UNSIGNED_BYTE;
			m_int_shift = 2;
			break;

			// 4 channel normalized with 2 bits of alpha
		}
		case Format::ColorHQ:
		{
			m_gl_format = GL_RGB10_A2;
			m_int_format = GL_RGBA;
			m_int_type = GL_UNSIGNED_INT_2_10_10_10_REV;
			m_int_shift = 2;
			break;

			// 4 channel float
		}
		case Format::ColorHDR:
		{
			m_gl_format = GL_RGBA16F;
			m_int_format = GL_RGBA;
			m_int_type = GL_HALF_FLOAT;
			m_int_shift = 3;
			break;

			// 4 channel normalized
		}
		case Format::ColorClip:
		{
			m_gl_format = GL_RGBA16;
			m_int_format = GL_RGBA;
			m_int_type = GL_UNSIGNED_SHORT;
			m_int_shift = 3;
			break;

			// Depth buffer
		}
		case Format::DepthStencil:
		{
			{
				if (!g_gs_device->Features().framebuffer_fetch)
				{
					m_gl_format = GL_DEPTH32F_STENCIL8;
					m_int_format = GL_DEPTH_STENCIL;
					m_int_type = GL_FLOAT_32_UNSIGNED_INT_24_8_REV;
					m_int_shift = 3; // 4 bytes for depth + 4 bytes for stencil by texels
				}
				else
				{
					m_gl_format = GL_DEPTH_COMPONENT32F;
					m_int_format = GL_DEPTH_COMPONENT;
					m_int_type = GL_FLOAT;
					m_int_shift = 2;
				}
			}
			break;
		}
		case Format::BC1:
		{
			m_gl_format = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
			m_int_format = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
			m_int_type = GL_UNSIGNED_BYTE;
			m_int_shift = 1;
			break;
		}
		case Format::BC2:
		{
			m_gl_format = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
			m_int_format = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
			m_int_type = GL_UNSIGNED_BYTE;
			m_int_shift = 1;
			break;
		}
		case Format::BC3:
		{
			m_gl_format = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
			m_int_format = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
			m_int_type = GL_UNSIGNED_BYTE;
			m_int_shift = 1;
			break;
		}
		case Format::BC7:
		{
			m_gl_format = GL_COMPRESSED_RGBA_BPTC_UNORM_ARB;
			m_int_format = GL_COMPRESSED_RGBA_BPTC_UNORM_ARB;
			m_int_type = GL_UNSIGNED_BYTE;
			m_int_shift = 1;
			break;
		}
		case Format::Invalid:
		{
			m_int_format = 0;
			m_int_type = 0;
			m_int_shift = 0;
			pxAssert(0);
		}
	}

	// Only 32 bits input texture will be supported for mipmap
	if (IsTexture())
	{
		m_mipmap_levels = levels;
	}

	// Create a gl object (texture isn't allocated here)
	glCreateTextures(GL_TEXTURE_2D, 1, &m_texture_id);
	switch (m_format)
	{
		case Format::UNorm8:
		{
			// Match the palette alpha channel to the DX texture behavior.
			glTextureParameteri(m_texture_id, GL_TEXTURE_SWIZZLE_A, GL_RED);
			break;
		}
		default:
		{
			break;
		}
	}

	glTextureStorage2D(m_texture_id, m_mipmap_levels, m_gl_format, m_size.x, m_size.y);
}

GSTextureOGL::~GSTextureOGL()
{
	if (m_upload_mapping.has_value())
	{
		Console.Error("OpenGL texture destroyed with an active upload mapping.");
		m_upload_mapping.reset();
		GL_POP();
	}
	// Textures aren't cleared from attachments on deletion.
	GSDeviceOGL::GetInstance()->OMUnbindTexture(this);

	// But they are unbound.
	for (GLuint& tex : GLState::tex_unit)
	{
		if (m_texture_id == tex)
		{
			tex = 0;
		}
	}

	glDeleteTextures(1, &m_texture_id);
}

void* GSTextureOGL::GetNativeHandle() const
{
	// The ImGui renderer consumes this opaque value as the OpenGL texture name.
	// NOLINTNEXTLINE(performance-no-int-to-ptr)
	return reinterpret_cast<void*>(static_cast<uintptr_t>(m_texture_id));
}

bool GSTextureOGL::GetUploadLayout(const GSVector4i* const rect, const int layer, UploadLayout& layout) const
{
	if (layer < 0)
	{
		Console.Error("OpenGL upload layer is negative.");
		return false;
	}
	if (layer >= m_mipmap_levels)
	{
		return false;
	}
	if (static_cast<u32>(layer) >= std::numeric_limits<u32>::digits)
	{
		Console.Error("OpenGL upload layer exceeds supported texture dimensions.");
		return false;
	}
	if (m_size.x <= 0 || m_size.y <= 0)
	{
		Console.Error("OpenGL upload texture dimensions are invalid.");
		return false;
	}
	const u32 mip_width = std::max(1U, static_cast<u32>(m_size.x) >> static_cast<u32>(layer));
	const u32 mip_height = std::max(1U, static_cast<u32>(m_size.y) >> static_cast<u32>(layer));
	const GSVector4i area = rect ? *rect : GSVector4i(0, 0, static_cast<int>(mip_width), static_cast<int>(mip_height));
	if (area.left < 0 || area.top < 0 || area.right < area.left || area.bottom < area.top)
	{
		Console.Error("OpenGL upload rectangle is invalid.");
		return false;
	}
	if (area.right == area.left || area.bottom == area.top)
	{
		return false;
	}
	if (static_cast<u32>(area.right) > mip_width || static_cast<u32>(area.bottom) > mip_height)
	{
		Console.Error("OpenGL upload rectangle exceeds the selected mip level.");
		return false;
	}
	switch (m_format)
	{
		case Format::Color:
		case Format::ColorHQ:
		case Format::ColorHDR:
		case Format::ColorClip:
		case Format::DepthStencil:
		case Format::DepthColor:
		case Format::UNorm8:
		case Format::UInt16:
		case Format::UInt32:
		case Format::PrimID:
		case Format::BC1:
		case Format::BC2:
		case Format::BC3:
		case Format::BC7:
		{
			break;
		}
		default:
		{
			Console.Error("OpenGL upload format is invalid.");
			return false;
		}
	}
	const u32 block_size = GetCompressedBlockSize();
	if (block_size == 0)
	{
		Console.Error("OpenGL upload block size is zero.");
		return false;
	}
	const u32 width = static_cast<u32>(area.width());
	const u32 height = static_cast<u32>(area.height());
	if ((static_cast<u32>(area.left) % block_size) != 0 || (static_cast<u32>(area.top) % block_size) != 0)
	{
		Console.Error("OpenGL compressed upload origin is not block aligned.");
		return false;
	}
	if (((width % block_size) != 0 && static_cast<u32>(area.right) != mip_width) ||
		((height % block_size) != 0 && static_cast<u32>(area.bottom) != mip_height))
	{
		Console.Error("OpenGL compressed upload extent is not block aligned or at the mip edge.");
		return false;
	}
	if (m_int_shift >= std::numeric_limits<u32>::digits)
	{
		Console.Error("OpenGL upload pixel shift is invalid.");
		return false;
	}
	const u32 unit_bytes = IsCompressedFormat() ? GetCompressedBytesPerBlock() : (u32{1} << m_int_shift);
	const u32 columns = width / block_size + (((width % block_size) != 0) ? 1U : 0U);
	const u32 rows = height / block_size + (((height % block_size) != 0) ? 1U : 0U);
	const u64 row_bytes = static_cast<u64>(columns) * unit_bytes;
	if (row_bytes > std::numeric_limits<u32>::max() - (TEXTURE_UPLOAD_PITCH_ALIGNMENT - 1U))
	{
		Console.Error("OpenGL upload row pitch exceeds the supported range.");
		return false;
	}
	const u32 pitch = Common::AlignUpPow2(static_cast<u32>(row_bytes), TEXTURE_UPLOAD_PITCH_ALIGNMENT);
	const u64 size = static_cast<u64>(pitch) * rows;
	if (!std::in_range<GLint>(pitch / unit_bytes))
	{
		Console.Error("OpenGL upload row length exceeds GLint.");
		return false;
	}
	if (!std::in_range<u32>(size))
	{
		Console.Error("OpenGL upload allocation exceeds the supported range.");
		return false;
	}
	layout = UploadLayout{.rect = area, .pitch = pitch, .size = static_cast<u32>(size), .row_bytes = static_cast<u32>(row_bytes), .rows = rows, .block_size = block_size, .unit_bytes = unit_bytes};
	return true;
}

bool GSTextureOGL::Update(const GSVector4i& r, const void* data, int pitch, int layer)
{
	if (layer >= m_mipmap_levels)
	{
		return true;
	}
	if (r.right == r.left || r.bottom == r.top)
	{
		return true;
	}
	if (m_upload_mapping.has_value())
	{
		Console.Error("Cannot update an OpenGL texture while its upload mapping is active.");
		return false;
	}
	if (IsDepthStencil())
	{
		Console.Error("OpenGL depth-stencil textures do not support this CPU upload path.");
		return false;
	}
	UploadLayout layout{};
	if (!GetUploadLayout(&r, layer, layout))
	{
		return false;
	}
	if (!data)
	{
		Console.Error("OpenGL upload source is null.");
		return false;
	}
	if (pitch <= 0)
	{
		Console.Error("OpenGL upload source pitch is not positive.");
		return false;
	}
	const u32 source_pitch = static_cast<u32>(pitch);
	if (source_pitch < layout.row_bytes)
	{
		Console.Error("OpenGL upload source pitch is smaller than a row.");
		return false;
	}
	const u64 source_extent = static_cast<u64>(layout.rows - 1U) * source_pitch + layout.row_bytes;
	if (!std::in_range<size_t>(source_extent))
	{
		Console.Error("OpenGL upload source extent exceeds size_t.");
		return false;
	}

	GSDeviceOGL::GetInstance()->CommitClear(this, true);
	GL_PUSH("Upload Texture %d", m_texture_id);
	g_perfmon.Put(GSPerfMon::TextureUploads, 1);
	GLStreamBuffer* const sb = GSDeviceOGL::GetInstance()->GetTextureUploadBuffer();
	if (IsCompressedFormat())
	{
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		const u64 tight_size = static_cast<u64>(layout.row_bytes) * layout.rows;
		if (source_pitch == layout.row_bytes && std::in_range<GLsizei>(tight_size))
		{
			glCompressedTextureSubImage2D(m_texture_id, layer, r.x, r.y, r.width(), r.height(), m_int_format,
				static_cast<GLsizei>(tight_size), data);
		}
		else
		{
			if (!std::in_range<GLsizei>(layout.row_bytes))
			{
				Console.Error("OpenGL compressed upload row exceeds GLsizei.");
				return false;
			}
			const u8* const bytes = static_cast<const u8*>(data);
			for (u32 row = 0; row < layout.rows; row++)
			{
				const u32 y = row * layout.block_size;
				const u32 row_height = std::min(layout.block_size, static_cast<u32>(r.height()) - y);
				glCompressedTextureSubImage2D(m_texture_id, layer, r.x, r.y + static_cast<int>(y), r.width(),
					static_cast<GLsizei>(row_height), m_int_format, static_cast<GLsizei>(layout.row_bytes),
					bytes + static_cast<size_t>(row) * source_pitch);
			}
		}
	}
	else if (!sb || layout.size > sb->GetChunkSize())
	{
		GLint previous_alignment = 0;
		glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_alignment);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		auto restore_unpack_state = [previous_alignment]() noexcept {
			glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
			glPixelStorei(GL_UNPACK_ALIGNMENT, previous_alignment);
		};
		const ScopedGuard<decltype(restore_unpack_state)> unpack_guard(std::move(restore_unpack_state));
		if ((source_pitch % layout.unit_bytes) == 0)
		{
			glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(source_pitch / layout.unit_bytes));
			glTextureSubImage2D(m_texture_id, layer, r.x, r.y, r.width(), r.height(), m_int_format, m_int_type, data);
		}
		else
		{
			glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
			const u8* const bytes = static_cast<const u8*>(data);
			for (u32 row = 0; row < layout.rows; row++)
			{
				glTextureSubImage2D(m_texture_id, layer, r.x, r.y + static_cast<int>(row), r.width(), 1, m_int_format,
					m_int_type, bytes + static_cast<size_t>(row) * source_pitch);
			}
		}
	}
	else
	{
		const GLStreamBuffer::MappingResult map = sb->Map(TEXTURE_UPLOAD_ALIGNMENT, layout.size);
		if (!IsUploadMappingValid(*sb, map, layout.size))
		{
			return false;
		}
		if (!StringUtil::StrideMemCpy(map.pointer, layout.pitch, data, source_pitch,
				StringUtil::StridedMemoryExtent{.row_bytes = layout.row_bytes, .row_count = layout.rows}))
		{
			return false;
		}
		sb->Unmap(layout.size);
		sb->Bind();
		auto restore_unpack_state = [sb]() noexcept {
			glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
			sb->Unbind();
		};
		const ScopedGuard<decltype(restore_unpack_state)> unpack_guard(std::move(restore_unpack_state));
		glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(layout.pitch / layout.unit_bytes));
		glTextureSubImage2D(m_texture_id, layer, r.x, r.y, r.width(), r.height(), m_int_format, m_int_type,
			GetPixelBufferOffset(map.buffer_offset));
	}
	const GLenum upload_error = glGetError();
	if (upload_error != GL_NO_ERROR)
	{
		Console.Error("OpenGL upload failed or inherited a pending error (status %u).", upload_error);
		return false;
	}
	m_needs_mipmaps_generated = true;
	return true;
}

bool GSTextureOGL::Map(GSMap& m, const GSVector4i* rect, int layer)
{
	m.bits = nullptr;
	m.pitch = 0;
	if (m_upload_mapping.has_value())
	{
		Console.Error("OpenGL texture already has an active upload mapping.");
		return false;
	}
	if (layer >= m_mipmap_levels || IsCompressedFormat())
	{
		return false;
	}
	if (!IsTexture() && !IsRenderTarget())
	{
		return false;
	}
	UploadLayout layout{};
	if (!GetUploadLayout(rect, layer, layout))
	{
		return false;
	}
	if (!std::in_range<int>(layout.pitch))
	{
		Console.Error("OpenGL mapped upload pitch exceeds the GSMap interface.");
		return false;
	}
	GLStreamBuffer* const sb = GSDeviceOGL::GetInstance()->GetTextureUploadBuffer();
	if (!sb || layout.size > sb->GetChunkSize())
	{
		return false;
	}
	GSDeviceOGL::GetInstance()->CommitClear(this, true);
	const GLStreamBuffer::MappingResult map = sb->Map(TEXTURE_UPLOAD_ALIGNMENT, layout.size);
	if (!IsUploadMappingValid(*sb, map, layout.size))
	{
		return false;
	}
	m_upload_mapping.emplace(UploadMapping{.layout = layout, .buffer = sb, .offset = map.buffer_offset, .layer = layer});
	GL_PUSH_("Upload Texture %d", m_texture_id);
	g_perfmon.Put(GSPerfMon::TextureUploads, 1);
	m.bits = static_cast<u8*>(map.pointer);
	m.pitch = static_cast<int>(layout.pitch);
	return true;
}

void GSTextureOGL::Unmap()
{
	if (!m_upload_mapping.has_value())
	{
		Console.Error("OpenGL texture has no active upload mapping to commit.");
		return;
	}
	const UploadMapping mapping = *m_upload_mapping;
	m_upload_mapping.reset();
	auto finish_debug_scope = []() noexcept { GL_POP(); };
	const ScopedGuard<decltype(finish_debug_scope)> debug_guard(std::move(finish_debug_scope));
	GLStreamBuffer* const sb = GSDeviceOGL::GetInstance()->GetTextureUploadBuffer();
	if (!sb || sb != mapping.buffer)
	{
		Console.Error("OpenGL upload stream changed while a texture mapping was active.");
		return;
	}
	GSDeviceOGL::GetInstance()->CommitClear(this, true);
	sb->Unmap(mapping.layout.size);
	sb->Bind();
	auto restore_unpack_state = [sb]() noexcept {
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		sb->Unbind();
	};
	const ScopedGuard<decltype(restore_unpack_state)> unpack_guard(std::move(restore_unpack_state));
	glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(mapping.layout.pitch / mapping.layout.unit_bytes));
	glTextureSubImage2D(m_texture_id, mapping.layer, mapping.layout.rect.x, mapping.layout.rect.y,
		mapping.layout.rect.width(), mapping.layout.rect.height(), m_int_format, m_int_type, GetPixelBufferOffset(mapping.offset));
	const GLenum upload_error = glGetError();
	if (upload_error != GL_NO_ERROR)
	{
		Console.Error("OpenGL mapped upload failed or inherited a pending error (status %u).", upload_error);
		return;
	}
	m_needs_mipmaps_generated = true;
}

void GSTextureOGL::GenerateMipmap()
{
	pxAssert(m_mipmap_levels > 1);
	GSDeviceOGL::GetInstance()->CommitClear(this, true);
	glGenerateTextureMipmap(m_texture_id);
}

#ifdef PCSX2_DEVBUILD

void GSTextureOGL::SetDebugName(std::string_view name)
{
	if (name.empty())
	{
		return;
	}

	if (glObjectLabel)
	{
		glObjectLabel(GL_TEXTURE, m_texture_id, static_cast<GLsizei>(name.length()), static_cast<const GLchar*>(name.data()));
	}

	m_debug_name = name;
}

#endif

GSDownloadTextureOGL::GSDownloadTextureOGL(u32 width, u32 height, GSTexture::Format format)
	: GSDownloadTexture(width, height, format)
{
}

GSDownloadTextureOGL::~GSDownloadTextureOGL()
{
	if (m_buffer_id != 0)
	{
		if (m_sync)
		{
			glDeleteSync(m_sync);
		}

		if (m_map_pointer)
		{
			glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer_id);
			glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
			glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		}

		glDeleteBuffers(1, &m_buffer_id);
	}
	else if (m_cpu_buffer)
	{
		_aligned_free(m_cpu_buffer);
	}
}

std::unique_ptr<GSDownloadTextureOGL> GSDownloadTextureOGL::Create(u32 width, u32 height, GSTexture::Format format)
{
	DownloadLayout layout{};
	if (!GetDownloadLayout(DownloadDimensions{width, height, format}, layout))
	{
		return {};
	}
	const u32 buffer_size = layout.size;
	const bool use_buffer_storage = (GLAD_GL_VERSION_4_4 || GLAD_GL_ARB_buffer_storage || GLAD_GL_EXT_buffer_storage) &&
	                                !GSDeviceOGL::GetInstance()->IsDownloadPBODisabled();
	if (use_buffer_storage)
	{
		GLuint buffer_id = 0;
		glGenBuffers(1, &buffer_id);
		if (buffer_id == 0)
		{
			Console.Error("Failed to create persistent OpenGL download buffer.");
			return {};
		}
		auto delete_buffer = [&buffer_id]() noexcept { glDeleteBuffers(1, &buffer_id); };
		ScopedGuard<decltype(delete_buffer)> buffer_guard(std::move(delete_buffer));
		glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer_id);
		const GLbitfield flags = GLbitfield{GL_MAP_READ_BIT} | GLbitfield{GL_MAP_PERSISTENT_BIT} | GLbitfield{GL_MAP_COHERENT_BIT};
		const GLbitfield map_flags = GLbitfield{GL_MAP_READ_BIT} | GLbitfield{GL_MAP_PERSISTENT_BIT};
		if (GLAD_GL_VERSION_4_4 || GLAD_GL_ARB_buffer_storage)
		{
			glBufferStorage(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(buffer_size), nullptr, flags);
		}
		else
		{
			glBufferStorageEXT(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(buffer_size), nullptr, flags);
		}
		const u8* const buffer_map = static_cast<const u8*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(buffer_size), map_flags));
		glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		if (!buffer_map)
		{
			Console.Error("Failed to map persistent download buffer.");
			return {};
		}
		std::unique_ptr<GSDownloadTextureOGL> ret(new GSDownloadTextureOGL(width, height, format));
		ret->m_buffer_id = buffer_id;
		ret->m_buffer_size = buffer_size;
		ret->m_current_pitch = layout.pitch;
		ret->m_map_pointer = buffer_map;
		buffer_guard.Cancel();
		return ret;
	}

	using AlignedBuffer = std::unique_ptr<void, decltype(&_aligned_free)>;
	AlignedBuffer cpu_buffer(_aligned_malloc(buffer_size, VECTOR_ALIGNMENT), &_aligned_free);
	if (!cpu_buffer)
	{
		Console.Error("Failed to allocate CPU OpenGL download buffer.");
		return {};
	}
	std::unique_ptr<GSDownloadTextureOGL> ret(new GSDownloadTextureOGL(width, height, format));
	ret->m_cpu_buffer = static_cast<u8*>(cpu_buffer.release());
	ret->m_map_pointer = ret->m_cpu_buffer;
	ret->m_buffer_size = buffer_size;
	ret->m_current_pitch = layout.pitch;
	return ret;
}

void GSDownloadTextureOGL::CopyFromTexture(
	const GSVector4i& drc, GSTexture* stex, const GSVector4i& src, u32 src_level, bool use_transfer_pitch)
{
	m_readback_state = ReadbackState::Unavailable;
	m_needs_flush = false;
	if (!stex)
	{
		Console.Error("OpenGL download source texture is null.");
		return;
	}
	if (drc.left < 0 || drc.top < 0 || drc.right < drc.left || drc.bottom < drc.top)
	{
		Console.Error("OpenGL download destination rectangle is invalid.");
		return;
	}
	if (drc.right == drc.left || drc.bottom == drc.top)
	{
		return;
	}
	if (static_cast<u32>(drc.right) > m_width || static_cast<u32>(drc.bottom) > m_height)
	{
		Console.Error("OpenGL download destination rectangle exceeds its buffer dimensions.");
		return;
	}
	if (src.left < 0 || src.top < 0 || src.right < src.left || src.bottom < src.top)
	{
		Console.Error("OpenGL download source rectangle is invalid.");
		return;
	}
	if (src.right == src.left || src.bottom == src.top)
	{
		return;
	}
	GSTextureOGL* const glTex = static_cast<GSTextureOGL*>(stex);
	if (glTex->GetFormat() != m_format)
	{
		Console.Error("OpenGL download source and destination formats differ.");
		return;
	}
	if (drc.width() != src.width() || drc.height() != src.height())
	{
		Console.Error("OpenGL download source and destination extents differ.");
		return;
	}
	if (glTex->GetMipmapLevels() <= 0 || src_level >= static_cast<u32>(glTex->GetMipmapLevels()))
	{
		Console.Error("OpenGL download mip level is out of range.");
		return;
	}
	if (src_level >= std::numeric_limits<u32>::digits)
	{
		Console.Error("OpenGL download mip level exceeds supported texture dimensions.");
		return;
	}
	if (glTex->GetWidth() <= 0 || glTex->GetHeight() <= 0)
	{
		Console.Error("OpenGL download source texture has invalid dimensions.");
		return;
	}
	const u32 mip_width = std::max(1U, static_cast<u32>(glTex->GetWidth()) >> src_level);
	const u32 mip_height = std::max(1U, static_cast<u32>(glTex->GetHeight()) >> src_level);
	if (static_cast<u32>(src.right) > mip_width || static_cast<u32>(src.bottom) > mip_height)
	{
		Console.Error("OpenGL download source rectangle exceeds the selected mip level.");
		return;
	}
	if (use_transfer_pitch && (drc.left != 0 || drc.top != 0))
	{
		Console.Error("Packed OpenGL downloads require a zero destination origin.");
		return;
	}
	DownloadLayout layout{};
	if (!GetDownloadLayout(DownloadDimensions{use_transfer_pitch ? static_cast<u32>(drc.width()) : m_width,
							   static_cast<u32>(drc.height()), m_format},
			layout))
	{
		return;
	}
	if (glTex->GetIntShift() >= std::numeric_limits<u32>::digits)
	{
		Console.Error("OpenGL download pixel shift is invalid.");
		return;
	}
	const u32 pixel_bytes = u32{1} << glTex->GetIntShift();
	if (pixel_bytes != layout.pixel_bytes)
	{
		Console.Error("OpenGL download pixel representation differs from the shared buffer format.");
		return;
	}
	const u32 row_length = layout.pitch / pixel_bytes;
	if (!std::in_range<GLint>(row_length))
	{
		Console.Error("OpenGL download row length exceeds GLint.");
		return;
	}
	const u64 copy_offset = static_cast<u64>(drc.top) * layout.pitch + static_cast<u64>(drc.left) * pixel_bytes;
	const u64 copy_end = static_cast<u64>(drc.bottom - 1) * layout.pitch + static_cast<u64>(drc.right) * pixel_bytes;
	if (copy_end > m_buffer_size)
	{
		Console.Error("OpenGL download transfer exceeds the allocated buffer.");
		return;
	}
	if (!m_map_pointer)
	{
		Console.Error("OpenGL download buffer has no readable storage.");
		return;
	}
	if (!m_cpu_buffer && m_buffer_id == 0)
	{
		Console.Error("OpenGL download buffer has no backing storage.");
		return;
	}

	GSDeviceOGL::GetInstance()->CommitClear(glTex, true);
	m_current_pitch = layout.pitch;
	g_perfmon.Put(GSPerfMon::Readbacks, 1);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, GSDeviceOGL::GetInstance()->GetFBORead());
	auto restore_readback_state = []() noexcept {
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	};
	const ScopedGuard<decltype(restore_readback_state)> state_guard(std::move(restore_readback_state));
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
	GLenum attachment = GL_COLOR_ATTACHMENT0;
	GLenum read_buffer = GL_COLOR_ATTACHMENT0;
	switch (glTex->GetIntFormat())
	{
		case GL_DEPTH_COMPONENT:
		{
			attachment = GL_DEPTH_ATTACHMENT;
			read_buffer = GL_NONE;
			break;
		}
		case GL_DEPTH_STENCIL:
		{
			attachment = GL_DEPTH_STENCIL_ATTACHMENT;
			read_buffer = GL_NONE;
			break;
		}
		default:
		{
			break;
		}
	}
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, GL_TEXTURE_2D, glTex->GetID(), static_cast<GLint>(src_level));
	glReadBuffer(read_buffer);
	if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
	{
		Console.Error("OpenGL download framebuffer is incomplete.");
		return;
	}
	glPixelStorei(GL_PACK_ALIGNMENT, static_cast<GLint>(pixel_bytes));
	glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(row_length));
	void* destination = nullptr;
	if (!m_cpu_buffer)
	{
		glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer_id);
		destination = GetPixelBufferOffset(static_cast<u32>(copy_offset));
	}
	else
	{
		glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		destination = m_cpu_buffer + static_cast<size_t>(copy_offset);
	}
	glReadPixels(src.left, src.top, src.width(), src.height(), glTex->GetIntFormat(), glTex->GetIntType(), destination);
	const GLenum read_error = glGetError();
	if (read_error != GL_NO_ERROR)
	{
		Console.Error("OpenGL download submission failed or inherited a pending error (status %u).", read_error);
		return;
	}
	if (m_cpu_buffer)
	{
		m_readback_state = ReadbackState::Ready;
		return;
	}
	if (m_sync)
	{
		glDeleteSync(m_sync);
	}
	m_sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (!m_sync)
	{
		Console.Error("Failed to create an OpenGL download completion fence.");
		return;
	}
	m_readback_state = ReadbackState::Pending;
	m_needs_flush = true;
}

bool GSDownloadTextureOGL::Map(const GSVector4i& read_rc)
{
	switch (m_readback_state)
	{
		case ReadbackState::Ready:
		{
			break;
		}
		default:
		{
			return false;
		}
	}
	if (read_rc.left < 0 || read_rc.top < 0 || read_rc.right < read_rc.left || read_rc.bottom < read_rc.top)
	{
		Console.Error("OpenGL download map rectangle is invalid.");
		return false;
	}
	if (read_rc.right == read_rc.left || read_rc.bottom == read_rc.top)
	{
		return false;
	}
	if (static_cast<u32>(read_rc.right) > m_width || static_cast<u32>(read_rc.bottom) > m_height)
	{
		Console.Error("OpenGL download map rectangle exceeds buffer dimensions.");
		return false;
	}
	const u32 pixel_bytes = GSTexture::GetCompressedBytesPerBlock(m_format);
	const u64 end = static_cast<u64>(read_rc.bottom - 1) * m_current_pitch + static_cast<u64>(read_rc.right) * pixel_bytes;
	if (end > m_buffer_size)
	{
		Console.Error("OpenGL download map rectangle exceeds allocated storage.");
		return false;
	}
	if (!m_map_pointer)
	{
		Console.Error("OpenGL download map has no readable storage.");
		return false;
	}
	return true;
}

void GSDownloadTextureOGL::Unmap()
{
	// Either always mapped, or CPU buffer.
}

void GSDownloadTextureOGL::Flush()
{
	switch (m_readback_state)
	{
		case ReadbackState::Pending:
		{
			break;
		}
		default:
		{
			return;
		}
	}
	if (!m_sync)
	{
		Console.Error("Pending OpenGL download has no completion fence.");
		m_readback_state = ReadbackState::Unavailable;
		m_needs_flush = false;
		return;
	}
	const GLenum result = glClientWaitSync(m_sync, GL_SYNC_FLUSH_COMMANDS_BIT, GL_TIMEOUT_IGNORED);
	switch (result)
	{
		case GL_TIMEOUT_EXPIRED:
		{
			return;
		}
		case GL_ALREADY_SIGNALED:
		case GL_CONDITION_SATISFIED:
		{
			m_readback_state = ReadbackState::Ready;
			break;
		}
		default:
		{
			Console.Error("OpenGL download completion wait failed (status %u).", result);
			m_readback_state = ReadbackState::Unavailable;
			break;
		}
	}
	glDeleteSync(m_sync);
	m_sync = nullptr;
	m_needs_flush = false;
}

#ifdef PCSX2_DEVBUILD

void GSDownloadTextureOGL::SetDebugName(std::string_view name)
{
	if (name.empty())
	{
		return;
	}

	if (glObjectLabel)
	{
		glObjectLabel(GL_BUFFER, m_buffer_id, name.length(), name.data());
	}
}

#endif
