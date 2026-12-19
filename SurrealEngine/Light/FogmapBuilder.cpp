
#include "Precomp.h"
#include "FogmapBuilder.h"
#include "Packages/Engine/Resources/Level/UModel.h"
#include "Packages/Engine/Actors/UActor.h"
#include "RenderDevice/RenderDevice.h"
#include "Math/hsb.h"

#ifndef NOSSE
#include <immintrin.h>
#endif

void FogmapBuilder::Setup(UModel* model, const Coords& MapCoords, int lightMap, UZoneInfo* zoneActor)
{
	const LightMapIndex& lmindex = model->LightMap[lightMap];

	width = lmindex.UClamp;
	height = lmindex.VClamp;

	float UDot = dot(MapCoords.XAxis, MapCoords.Origin);
	float VDot = dot(MapCoords.YAxis, MapCoords.Origin);
	float LMUPan = UDot + lmindex.PanX - 0.5f * lmindex.UScale;
	float LMVPan = VDot + lmindex.PanY - 0.5f * lmindex.VScale;
	float LMUMult = 1.0f / lmindex.UScale;
	float LMVMult = 1.0f / lmindex.VScale;

	p[0] = MapCoords.Origin;
	p[1] = MapCoords.Origin + MapCoords.XAxis;
	p[2] = MapCoords.Origin + MapCoords.YAxis;
	for (int j = 0; j < 3; j++)
	{
		uv[j] =
		{
			(dot(MapCoords.XAxis, p[j]) - LMUPan) * LMUMult,
			(dot(MapCoords.YAxis, p[j]) - LMVPan) * LMVMult
		};
	}

	float leftDX = uv[2].x - uv[0].x;
	leftDY = uv[2].y - uv[0].y;
	leftStep = leftDX / leftDY;
	float rightDX = uv[2].x - uv[1].x;
	rightDY = uv[2].y - uv[1].y;
	rightStep = rightDX / rightDY;

	// The texel to world mapping is affine, so the corner texels bound all of them.
	// Used to skip lights that cannot reach this surface without computing every texel location.
	vec3 corners[4] = { TexelLocation(0, 0), TexelLocation(width - 1, 0), TexelLocation(0, height - 1), TexelLocation(width - 1, height - 1) };
	vec3 bmin = corners[0], bmax = corners[0];
	for (int i = 1; i < 4; i++)
	{
		bmin = vec3(std::min(bmin.x, corners[i].x), std::min(bmin.y, corners[i].y), std::min(bmin.z, corners[i].z));
		bmax = vec3(std::max(bmax.x, corners[i].x), std::max(bmax.y, corners[i].y), std::max(bmax.z, corners[i].z));
	}
	boundsCenter = (bmin + bmax) * 0.5f;
	boundsRadius = length(bmax - bmin) * 0.5f + 1.0f;

	texelsReady = false;
}

void FogmapBuilder::PrepareTexels()
{
	if (texelsReady)
		return;
	texelsReady = true;

	// Stop allocations over time by building up a reserve
	size_t size = (size_t)width * height;
	if (points.size() < size)
		points.resize(size);
	if (fogcolors.size() < size)
		fogcolors.resize(size);

	CalcWorldLocations();

	// Initialize fogmap with full transparency
	vec4 zero(0.0f);
	vec4* colors = fogcolors.data();
	for (size_t i = 0; i < size; i++)
		colors[i] = zero;
}

bool FogmapBuilder::AddLight(UActor* light, vec3 view)
{
	if (light->FogInfo.brightness < 0.0f)
	{
		light->FogInfo.fogcolor = hsbtorgb(light->LightHue(), light->LightSaturation(), 128);
		light->FogInfo.brightness = light->LightBrightness() * (1.0f / 255.0f) * light->VolumeBrightness() * (1.0f / 64.0f);
		light->FogInfo.fog = light->VolumeFog() * (1.0f / 255.0f);
		light->FogInfo.radius = light->WorldVolumetricRadius();
		light->FogInfo.location = light->Location();
	}

	vec3 fogcolor = light->FogInfo.fogcolor;
	float brightness = light->FogInfo.brightness;

	float fog = light->FogInfo.fog;
	float radius = light->FogInfo.radius;
	vec3 lightpos = light->FogInfo.location;

	if (radius <= 0.0f || brightness <= 0.0f)
		return false;

	// Every ray from the view to a texel stays within boundsRadius of the ray from the view to boundsCenter.
	// If that ray passes the fog sphere at more than radius + boundsRadius, no texel gets any fog.
	{
		vec3 seg = boundsCenter - view;
		float segLen2 = dot(seg, seg);
		float t = segLen2 > 0.0f ? std::clamp(dot(lightpos - view, seg) / segLen2, 0.0f, 1.0f) : 0.0f;
		vec3 closest = view + seg * t;
		vec3 delta = lightpos - closest;
		float reach = radius + boundsRadius;
		if (dot(delta, delta) > reach * reach)
			return false;
	}

	// Same math as SphereDensity, but with the loop invariants hoisted and an early reject
	// that needs neither the square root nor the division of the ray normalization.
	PrepareTexels();

	float rcp_radius = 1.0f / radius;
	vec3 rc = (view - lightpos) * rcp_radius;
	float c = dot(rc, rc) - 1.0f;
	float strength = 4.0f * brightness;

	bool hit = false;
	size_t size = (size_t)width * height;
	const vec3* locations = WorldLocations();
	vec4* dest = fogcolors.data();
	for (size_t i = 0; i < size; i++)
	{
		vec3 rayDirection = locations[i] - view;
		float dd = dot(rayDirection, rayDirection);
		float drc = dot(rayDirection, rc);

		// h = b * b - c, with b = drc / depth. Not intersecting when h < 0.
		if (drc * drc < c * dd || dd <= 0.0f)
			continue;

#ifndef NOSSE
		float depth = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(dd)));
#else
		float depth = std::sqrt(dd);
#endif
		float invdepth = 1.0f / depth;
		float b = drc * invdepth;
		float h = std::sqrt(std::max(b * b - c, 0.0f));
		float ndbuffer = depth * rcp_radius;

		float t1 = -b - h;
		float t2 = -b + h;
		if (t2 < 0.0f || t1 > ndbuffer)
			continue;
		t1 = std::max(t1, 0.0f);
		t2 = std::min(t2, ndbuffer);

		float i1 = -(c * t1 + b * t1 * t1 + t1 * t1 * t1 * (1.0f / 3.0f));
		float i2 = -(c * t2 + b * t2 * t2 + t2 * t2 * t2 * (1.0f / 3.0f));
		float density = (i2 - i1) * (3.0f / 4.0f);

		float fogamount = std::min(density * strength, 1.0f);
		if (fogamount <= 0.0f)
			continue;
		float alpha = std::min(fogamount * fog * 2.0f, 1.0f);
		float invalpha = 1.0f - alpha;
		dest[i].r = std::min(fogcolor.r * fogamount + dest[i].r * invalpha, 1.0f);
		dest[i].g = std::min(fogcolor.g * fogamount + dest[i].g * invalpha, 1.0f);
		dest[i].b = std::min(fogcolor.b * fogamount + dest[i].b * invalpha, 1.0f);
		dest[i].a = std::min(dest[i].a + alpha, 1.0f);
		hit = true;
	}
	return hit;
}

// The MIT License
// https://www.youtube.com/c/InigoQuilez
// https://iquilezles.org/
// Copyright (c) 2015 Inigo Quilez
//
// Analytically integrating quadratically decaying participating media within a sphere.
// Related info: https://iquilezles.org/articles/spherefunctions
//
float FogmapBuilder::SphereDensity(const vec3& rayOrigin, const vec3& rayDirection, const vec3& sphereCenter, float sphereRadius, float dbuffer)
{
	// normalize the problem to the canonical sphere
	float rcp_radius = 1.0f / sphereRadius;
	float ndbuffer = dbuffer * rcp_radius;
	//vec3 rc = (rayOrigin - sphereCenter) * rcp_radius;
	float rc_x = (rayOrigin.x - sphereCenter.x) * rcp_radius;
	float rc_y = (rayOrigin.y - sphereCenter.y) * rcp_radius;
	float rc_z = (rayOrigin.z - sphereCenter.z) * rcp_radius;

	// find intersection with sphere
	float b = rayDirection.x * rc_x + rayDirection.y * rc_y + rayDirection.z * rc_z; // dot(rayDirection, rc)
	float c = rc_x * rc_x + rc_y * rc_y + rc_z * rc_z - 1.0f; // dot(rc, rc) - 1.0f
	float h = b * b - c;

	// not intersecting
	if (h < 0.0f) return 0.0f;

#ifndef NOSSE
	h = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(h)));
#else
	h = std::sqrt(h);
#endif

	//return h*h*h;

	float t1 = -b - h;
	float t2 = -b + h;

	// not visible (behind camera or behind ndbuffer)
	if (t2 < 0.0f || t1 > ndbuffer) return 0.0f;

	// clip integration segment from camera to ndbuffer
	t1 = std::max(t1, 0.0f);
	t2 = std::min(t2, ndbuffer);

	// analytical integration of an inverse squared density
	float i1 = -(c * t1 + b * t1 * t1 + t1 * t1 * t1 * (1.0f / 3.0f));
	float i2 = -(c * t2 + b * t2 * t2 + t2 * t2 * t2 * (1.0f / 3.0f));
	return (i2 - i1) * (3.0f / 4.0f);
}

void FogmapBuilder::CalcRow(int y, float& x0, float& x1, vec3& p0, vec3& p1) const
{
	x0 = uv[0].x + leftStep * (y + 0.5f - uv[0].y) + 0.5f;
	x1 = uv[1].x + rightStep * (y + 0.5f - uv[1].y) + 0.5f;
	float t0 = (y + 0.5f - uv[0].y) / leftDY;
	float t1 = (y + 0.5f - uv[1].y) / rightDY;
	p0 = mix(p[0], p[2], t0);
	p1 = mix(p[1], p[2], t1);
	if (x1 < x0)
	{
		std::swap(x0, x1);
		std::swap(p0, p1);
	}
}

vec3 FogmapBuilder::TexelLocation(int x, int y) const
{
	float x0, x1;
	vec3 p0, p1;
	CalcRow(y, x0, x1, p0, p1);
	return mix(p0, p1, (x + 0.5f - x0) / (x1 - x0));
}

void FogmapBuilder::CalcWorldLocations()
{
	int width = this->width;
	int height = this->height;
	for (int y = 0; y < height; y++)
	{
		float x0, x1;
		vec3 p0, p1;
		CalcRow(y, x0, x1, p0, p1);

		vec3* dest = &points[y * width];
		float rcpdx = 1.0f / (x1 - x0);
		for (int i = 0; i < width; i++)
		{
			float t = (i + 0.5f - x0) * rcpdx;
			dest[i] = mix(p0, p1, t);
		}
	}
}
