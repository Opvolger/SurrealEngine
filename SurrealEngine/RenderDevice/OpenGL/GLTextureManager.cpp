
#include "Precomp.h"
#include "GLTextureManager.h"
#include "GLRenderDevice.h"
#include "GLCachedTexture.h"
#include "GLTextureUploader.h"
#include "Packages/Engine/Resources/Textures/UTexture.h"
#include <cstring>

GLTextureManager::GLTextureManager(GLRenderDevice* renderer) : renderer(renderer)
{
}

#ifdef __HAIKU__
// Average color of a P8 texture's source data (palette indices run through the palette),
// used to approximate its real appearance when sampling it directly renders black - see
// GLRenderDevice::DrawComplexSurfaceFaces().
static void ComputeAverageColor(const TextureInfo& info, GLCachedTexture* tex)
{
	if (info.Format != TextureFormat::P8 || !info.Palette || info.NumMips <= 0 || !info.Mips || info.Mips[0].Data.empty())
		return;

	const UnrealMipmap& mip = info.Mips[0];
	const TextureColor* palette = info.Palette;
	size_t texelN = (size_t)mip.Width * mip.Height;
	if (texelN == 0)
		return;

	uint64_t sumR = 0, sumG = 0, sumB = 0;
	for (size_t i = 0; i < texelN && i < mip.Data.size(); i++)
	{
		const TextureColor& c = palette[mip.Data[i]];
		sumR += c.R;
		sumG += c.G;
		sumB += c.B;
	}
	tex->AverageColorR = (float)sumR / texelN / 255.0f;
	tex->AverageColorG = (float)sumG / texelN / 255.0f;
	tex->AverageColorB = (float)sumB / texelN / 255.0f;
}
#endif

GLTextureManager::~GLTextureManager()
{
	ClearCache();
}

GLCachedTexture* GLTextureManager::GetFromCache(int masked, uint64_t cacheID)
{
	if (LastTextureResult[masked].first == cacheID && LastTextureResult[masked].second)
		return LastTextureResult[masked].second;

	LastTextureResult[masked].first = cacheID;
	LastTextureResult[masked].second = TextureCache[masked][cacheID].get();

	return LastTextureResult[masked].second;
}

void GLTextureManager::UpdateTextureRect(TextureInfo* info, int x, int y, int w, int h)
{
	bool updated = false;
	for (int index : { 0, 2 })
	{
		GLCachedTexture* tex = GetFromCache(index, info->CacheID);
		if (tex)
		{
			renderer->Uploads->UploadTextureRect(tex, *info, x, y, w, h);
			updated = true;
		}
	}
	if (updated)
		info->bRealtimeChanged = 0;
}

// Whether the driver can upload S3TC (BC1-BC3) textures: not every GPU can (PowerVR, most mobile GPUs)
static bool HasS3TC()
{
	static const bool hasS3TC = []() {
		GLint count = 0;
		glGetIntegerv(GL_NUM_EXTENSIONS, &count);
		for (GLint i = 0; i < count; i++)
		{
			const char* ext = (const char*)glGetStringi(GL_EXTENSIONS, i);
			if (ext && (strcmp(ext, "GL_EXT_texture_compression_s3tc") == 0 || strcmp(ext, "GL_ANGLE_texture_compression_dxt5") == 0))
			{
				fprintf(stderr, "[GL] S3TC compressed textures: yes\n");
				return true;
			}
		}
		fprintf(stderr, "[GL] S3TC compressed textures: no (textures with an uncompressed version use that)\n");
		return false;
	}();
	return hasS3TC;
}

GLCachedTexture* GLTextureManager::GetTexture(TextureInfo* info, bool masked, bool raw, bool halfFloat)
{
	if (!info)
		return GetNullTexture();

	// A UT 469 texture can hold a compressed version (bHasComp) next to its original P8 mipmaps, and the compressed
	// one is what gets used. When this renderer or the GPU can't upload that format (BC3 and up, or no S3TC at all),
	// use the original mipmaps instead of a white texture: the sniper rifle's scope was a green square.
	static const bool hasS3TC = HasS3TC();
	TextureInfo uncompressedInfo;
	if (info->Texture && info->Texture->UsedIsCompressed && !info->Texture->UncompressedMipmaps.empty() &&
		(!GLTextureUploader::GetUploader(info->Format) || !hasS3TC))
	{
		uncompressedInfo = *info;
		uncompressedInfo.Format = (TextureFormat)info->Texture->Format();
		uncompressedInfo.Mips = info->Texture->UncompressedMipmaps.data();
		uncompressedInfo.NumMips = (int)info->Texture->UncompressedMipmaps.size();
		if (GLTextureUploader::GetUploader(uncompressedInfo.Format))
			info = &uncompressedInfo;
	}

	if (info->Texture && (info->Texture->PolyFlags() & PF_Masked))
		masked = true;

	if (info->Format != TextureFormat::P8)
		masked = false;

	int index = (int)masked + (raw ? 2 : 0);
	GLCachedTexture* tex = GetFromCache(index, info->CacheID);
	if (!tex)
	{
		std::unique_ptr<GLCachedTexture>& tex2 = TextureCache[index][info->CacheID];
		tex2.reset(new GLCachedTexture());
		tex = tex2.get();
		tex->Raw = raw;
		tex->HalfFloat = halfFloat;

		renderer->Uploads->UploadTexture(tex, *info, masked);
#ifdef __HAIKU__
		ComputeAverageColor(*info, tex);
#endif
	}
	else
	{
		if (info->bRealtimeChanged)
			UploadTexture(info, masked, tex);
	}

	float uscale = info->UScale;
	float vscale = info->VScale;
	tex->UScale = uscale;
	tex->VScale = vscale;
	tex->PanX = info->Pan.x;
	tex->PanY = info->Pan.y;
	tex->UMult = 1.0f / (uscale * info->USize);
	tex->VMult = 1.0f / (vscale * info->VSize);

	return tex;
}

void GLTextureManager::UploadTexture(TextureInfo* info, bool masked, GLCachedTexture* tex)
{
	if (info->bRealtimeChanged)
	{
		info->bRealtimeChanged = 0;
		renderer->Uploads->UploadTexture(tex, *info, masked);
	}
}

void GLTextureManager::ClearCache()
{
	for (auto& cache : TextureCache)
	{
		cache.clear();
	}
	for (auto& texture : LastTextureResult)
		texture = {};
}

GLCachedTexture* GLTextureManager::CreateNullTexture()
{
	NullTexture.reset(new GLCachedTexture());
	NullTexture->DarkClamped = true; // white stays white
	uint32_t white = 0xffffffff;
	NullTexture->Texture = std::make_shared<GLTexture2D>();
	glBindTexture(GL_TEXTURE_2D, NullTexture->Texture->Handle);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, &white);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	return NullTexture.get();
}
