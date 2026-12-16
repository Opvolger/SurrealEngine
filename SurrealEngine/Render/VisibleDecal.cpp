
#include "Precomp.h"
#include "VisibleDecal.h"
#include "VisibleFrame.h"
#include "RenderSubsystem.h"
#include "RenderDevice/RenderDevice.h"
#include "Packages/Engine/Resources/Level/UModel.h"
#include "Packages/Engine/Resources/UPalette.h"
#include "Packages/Engine/Actors/UDecal.h"
#include "Packages/Engine/Actors/Info/ULevelInfo.h"
#include "Engine.h"

void VisibleDecal::DrawDecals(VisibleFrame* frame, BspNode* node)
{
	for (auto& leveldecal : node->Decals)
	{
		// Scripts read this to decide whether a decal may go: UT's Scorch (bullet holes, blood, blast marks) lives
		// about 20 seconds and then only stays while it was drawn in the last second. Without it, every decal
		// disappeared after those 20 seconds, even while the player was looking at it.
		if (PropOffsets_Decal.LastRenderedTime.DataOffset != ~(size_t)0 && engine->LevelInfo)
			leveldecal.Decal->LastRenderedTime() = engine->LevelInfo->TimeSeconds();

		if (leveldecal.Decal->Texture())
		{
			engine->render->UpdateTexture(leveldecal.Decal->Texture());

			UTexture* texture = leveldecal.Decal->Texture()->GetAnimTexture();
			engine->render->UpdateTexture(texture);

			TextureInfo texinfo;
			texinfo.CacheID = (uint64_t)(ptrdiff_t)texture;
			texinfo.Texture = texture;
			texinfo.Format = texinfo.Texture->UsedFormat;
			texinfo.Mips = texinfo.Texture->UsedMipmaps.data();
			texinfo.NumMips = (int)texinfo.Texture->UsedMipmaps.size();
			texinfo.USize = texinfo.Texture->USize();
			texinfo.VSize = texinfo.Texture->VSize();
			if (texinfo.Texture->Palette())
				texinfo.Palette = (TextureColor*)texinfo.Texture->Palette()->Colors.data();

			vec3 depthOffset = -frame->ViewRotation.XAxis;

			int count = (int)leveldecal.Positions.size();
			GouraudVertex* points = engine->render->GetTempGouraudVertexBuffer(count);
			for (int i = 0; i < count; i++)
			{
				points[i].Light = vec3(1.0f);
				points[i].Point = leveldecal.Positions[i] + depthOffset;
				points[i].UV = leveldecal.UVs[i];
			}

			frame->Device->DrawGouraudPolygon(texinfo, points, count, PF_Modulated);
		}
	}
}
