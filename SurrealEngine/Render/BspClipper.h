#pragma once

#include "Math/vec.h"
#include "Math/FrustumPlanes.h"

class BBox;

class ClipSpan
{
public:
	int16_t x0;
	int16_t x1;
};

class PortalSpan
{
public:
	int64_t y;
	int16_t x0;
	int16_t x1;
};

class BspClipper
{
public:
	BspClipper();
	~BspClipper();

	void Setup(const mat4& vertex_to_projection, const mat4& vertex_to_portal_plane, const Array<PortalSpan>& portalSpans, const vec4& portalPlane);

	bool CheckSurface(const vec3* vertices, uint32_t count, bool solid);
	bool IsAABBVisible(const BBox& bbox);

	Array<PortalSpan> CheckPortal(const vec3* vertices, uint32_t count);

	int numDrawSpans = 0;
	int numSurfs = 0;
	int numTris = 0;
	int numPolygonRows = 0;
	int numRowOverflows = 0;

	void PrintStats();

	static constexpr int ViewportWidth = 2048;
	static constexpr int ViewportHeight = 1080;

private:
	bool IsVisible(int16_t y, int16_t x0, int16_t x1);

	struct ShadedVertex
	{
		vec4 position;
		float clipDistance;
	};

	bool DrawTriangle(const ShadedVertex* const* vert, bool solid, bool ccw);
	int ClipEdge(const ShadedVertex* const* verts);

	bool DrawClippedTriangle(const vec4* const* vertices, bool solid);
	bool DrawPolygon(const vec3* vertices, uint32_t count, bool solid);

	// 1 for rows that are completely covered: checked before touching the (cache unfriendly) span lists
	Array<uint8_t> RowFull;
	bool DrawSpan(int16_t y, int16_t x0, int16_t x1, bool solid);

	static bool IsDegenerate(const vec4* const* vert);
	static bool IsFrontfacing(const vec4* const* vert);
	static void SortVertices(const vec4* const* vertices, const vec4** sortedVertices);

	// The covered spans of each row, sorted, with a sentinel span at each end.
	// One flat buffer (MaxRowSpans per row): a heap allocation per row made every row a cache miss.
	enum { MaxRowSpans = 32 };
	Array<ClipSpan> Spans;
	Array<uint16_t> RowCount;
	FrustumPlanes FrustumClip;
	mat4 VertexToProjection;
	mat4 VertexToPortalPlane;
	vec4 PortalPlane = vec4(0.0f);

	Array<PortalSpan> VisibleSpans;
	bool CollectSpans = false;

	enum { max_additional_vertices = 16 };
	float weightsbuffer[max_additional_vertices * 3 * 2];
	float* weights = nullptr;
};
