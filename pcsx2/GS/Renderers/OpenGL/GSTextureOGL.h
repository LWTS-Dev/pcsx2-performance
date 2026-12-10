// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "GS/Renderers/Common/GSTexture.h"

#include "glad/gl.h"
#include <optional>

class GLStreamBuffer;

class GSTextureOGL final : public GSTexture
{
private:
	GLuint m_texture_id = 0; // the texture id

	struct UploadLayout
	{
		GSVector4i rect;
		u32 pitch;
		u32 size;
		u32 row_bytes;
		u32 rows;
		u32 block_size;
		u32 unit_bytes;
	};
	struct UploadMapping
	{
		UploadLayout layout;
		GLStreamBuffer* buffer;
		u32 offset;
		int layer;
	};
	std::optional<UploadMapping> m_upload_mapping;
	bool GetUploadLayout(const GSVector4i* rect, int layer, UploadLayout& layout) const;

	// internal opengl format/type/alignment
	GLenum m_gl_format = 0;
	GLenum m_int_format = 0;
	GLenum m_int_type = 0;
	u32 m_int_shift = 0;

public:
	explicit GSTextureOGL(Usage usage, int width, int height, int levels, Format format);
	~GSTextureOGL() override;

	PCSX2_FORCE_INLINE GLenum GetIntFormat() const { return m_int_format; }
	PCSX2_FORCE_INLINE GLenum GetIntType() const { return m_int_type; }
	PCSX2_FORCE_INLINE u32 GetIntShift() const { return m_int_shift; }
	PCSX2_FORCE_INLINE u32 GetGLFormat() const { return m_gl_format; }

	void* GetNativeHandle() const override;

	bool Update(const GSVector4i& r, const void* data, int pitch, int layer = 0) override;
	bool Map(GSMap& m, const GSVector4i* r = NULL, int layer = 0) override;
	void Unmap() override;
	void GenerateMipmap() override;

#ifdef PCSX2_DEVBUILD
	void SetDebugName(std::string_view name) override;
#endif

	bool IsIntegerFormat() const
	{
		return (m_int_format == GL_RED_INTEGER || m_int_format == GL_RGBA_INTEGER);
	}
	bool IsUnsignedFormat() const
	{
		return (m_int_type == GL_UNSIGNED_BYTE || m_int_type == GL_UNSIGNED_SHORT || m_int_type == GL_UNSIGNED_INT);
	}

	PCSX2_FORCE_INLINE u32 GetID() { return m_texture_id; }
	PCSX2_FORCE_INLINE u32 GetGLFormat() { return m_gl_format; }
};

class GSDownloadTextureOGL final : public GSDownloadTexture
{
public:
	~GSDownloadTextureOGL() override;

	static std::unique_ptr<GSDownloadTextureOGL> Create(u32 width, u32 height, GSTexture::Format format);

	void CopyFromTexture(const GSVector4i& drc, GSTexture* stex, const GSVector4i& src, u32 src_level, bool use_transfer_pitch) override;

	bool Map(const GSVector4i& read_rc) override;
	void Unmap() override;

	void Flush() override;

#ifdef PCSX2_DEVBUILD
	void SetDebugName(std::string_view name) override;
#endif

private:
	GSDownloadTextureOGL(u32 width, u32 height, GSTexture::Format format);
	enum class ReadbackState : u8
	{
		Unavailable,
		Pending,
		Ready
	};
	ReadbackState m_readback_state = ReadbackState::Unavailable;

	GLuint m_buffer_id = 0;
	u32 m_buffer_size = 0;

	GLsync m_sync = {};

	// used when buffer storage is not available
	u8* m_cpu_buffer = nullptr;
};
