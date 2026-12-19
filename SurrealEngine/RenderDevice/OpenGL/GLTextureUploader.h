#pragma once

#include "GLHandles.h"

struct TextureInfo;
class UnrealMipmap;
struct TextureColor;
enum class TextureFormat : uint32_t;

class GLTextureUploader
{
public:
	GLTextureUploader(GLint internalformat, GLenum format, GLenum type) : Internalformat(internalformat), Format(format), Type(type) { }
	virtual ~GLTextureUploader() = default;

	virtual int GetUploadSize(int x, int y, int w, int h) = 0;
	virtual void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) = 0;

	GLint GetInternalformat() const { return Internalformat; }
	GLenum GetFormat() const { return Format; }
	GLenum GetType() const { return Type; }

	// halfFloat: keep RGBA32_F as half floats, also where lightmaps are stored as RGBA8 (see LightmapsAsRGBA8)
	static GLTextureUploader* GetUploader(TextureFormat format, bool halfFloat = false);

	// Lightmaps and fogmaps (RGBA32_F) are uploaded as RGBA8 instead of half floats
	static bool LightmapsAsRGBA8();

private:
	GLint Internalformat;
	GLenum Format;
	GLenum Type;
};

class GLTextureUploader_P8 : public GLTextureUploader
{
public:
	GLTextureUploader_P8() : GLTextureUploader(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_RGB8 : public GLTextureUploader
{
public:
	GLTextureUploader_RGB8() : GLTextureUploader(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_BGRA8_LM : public GLTextureUploader
{
public:
	GLTextureUploader_BGRA8_LM() : GLTextureUploader(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_RGB10A2 : public GLTextureUploader
{
public:
	GLTextureUploader_RGB10A2() : GLTextureUploader(GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_RGB10A2_UI : public GLTextureUploader
{
public:
	GLTextureUploader_RGB10A2_UI() : GLTextureUploader(GL_RGBA16UI, GL_RGBA, GL_UNSIGNED_SHORT) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_RGB10A2_LM : public GLTextureUploader
{
public:
	GLTextureUploader_RGB10A2_LM() : GLTextureUploader(GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_Simple : public GLTextureUploader
{
public:
	GLTextureUploader_Simple(GLint internalformat, GLenum format, GLenum type, int bytesPerPixel) : GLTextureUploader(internalformat, format, type), BytesPerPixel(bytesPerPixel) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;

private:
	int BytesPerPixel;
};

// Float lightmaps/fogmaps (0-1) converted to 8 bits per channel, like the original 8-bit lightmaps.
class GLTextureUploader_RGBA32F_To_RGBA8 : public GLTextureUploader
{
public:
	GLTextureUploader_RGBA32F_To_RGBA8() : GLTextureUploader(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;
};

class GLTextureUploader_4x4Block : public GLTextureUploader
{
public:
	GLTextureUploader_4x4Block(GLint internalformat, GLenum format, GLenum type, int bytesPerBlock) : GLTextureUploader(internalformat, format, type), BytesPerBlock(bytesPerBlock) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;

private:
	int BytesPerBlock;
};

class GLTextureUploader_2DBlock : public GLTextureUploader
{
public:
	GLTextureUploader_2DBlock(GLint internalformat, GLenum format, GLenum type, int blockX, int blockY, int bytesPerBlock) : GLTextureUploader(internalformat, format, type), BlockX(blockX), BlockY(blockY), BytesPerBlock(bytesPerBlock) { }

	int GetUploadSize(int x, int y, int w, int h) override;
	void UploadRect(void* dst, UnrealMipmap* mip, int x, int y, int w, int h, TextureColor* palette, bool masked) override;

private:
	int BlockX;
	int BlockY;
	int BytesPerBlock;
};
