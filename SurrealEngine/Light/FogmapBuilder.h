#pragma once

#include "Math/vec.h"

class Coords;
class BspSurface;
class LightMapIndex;
class UModel;
class UZoneInfo;
class UActor;

class FogmapBuilder
{
public:
	void Setup(UModel* model, const Coords& mapCoords, int lightMap, UZoneInfo* zoneActor);
	// Returns false when the light added no fog to any texel
	bool AddLight(UActor* light, vec3 view);

	int Width() const { return width; }
	int Height() const { return height; }
	const vec4* Pixels() const { return fogcolors.data(); }

	static float SphereDensity(const vec3& rayOrigin, const vec3& rayDirection, const vec3& sphereCenter, float sphereRadius, float dbuffer);

private:
	const vec3* WorldLocations() const { return points.data(); }

	void CalcWorldLocations();
	void CalcRow(int y, float& x0, float& x1, vec3& p0, vec3& p1) const;
	vec3 TexelLocation(int x, int y) const;
	void PrepareTexels();

	// Mapping from lightmap texel to world location, set up in Setup
	vec3 p[3];
	vec2 uv[3];
	float leftStep = 0.0f, leftDY = 0.0f, rightStep = 0.0f, rightDY = 0.0f;
	bool texelsReady = false;

	int width = 0;
	int height = 0;
	vec3 boundsCenter = vec3(0.0f);
	float boundsRadius = 0.0f;
	Array<vec4> fogcolors;
	Array<vec3> points;
};
