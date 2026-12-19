
#include "Precomp.h"
#include "BspClipper.h"
#include "Math/bbox.h"
#include <cstring>

#ifndef NOSSE
#include <immintrin.h>
#endif

BspClipper::BspClipper()
{
	Spans.resize((size_t)ViewportHeight * MaxRowSpans);
	RowCount.resize(ViewportHeight);
	RowFull.resize(ViewportHeight);
}

BspClipper::~BspClipper()
{
}

void BspClipper::Setup(const mat4& vertex_to_projection, const mat4& vertex_to_portal_plane, const Array<PortalSpan>& portalSpans, const vec4& portalPlane)
{
	VertexToProjection = vertex_to_projection;
	VertexToPortalPlane = vertex_to_portal_plane;
	FrustumClip = FrustumPlanes(VertexToProjection);
	PortalPlane = portalPlane;

	ClipSpan left = { (int16_t)-0x8000, 0 };
	ClipSpan right = { (int16_t)ViewportWidth, (int16_t)0x7fff };
	for (int y = 0; y < ViewportHeight; y++)
	{
		ClipSpan* line = &Spans[(size_t)y * MaxRowSpans];
		line[0] = left;
		line[1] = right;
		RowCount[y] = 2;
		RowFull[y] = 0;
	}
	
	if (!portalSpans.empty())
	{
		// Fill bsp clipper so only portal area is visible
		int width = ViewportWidth;
		int height = ViewportHeight;
		auto it = portalSpans.begin();
		for (int y = 0; y < height; y++)
		{
			int x = 0;
			while (it != portalSpans.end() && it->y == y)
			{
				DrawSpan(y, x, it->x0, true);
				x = it->x1;
				++it;
			}
			DrawSpan(y, x, width, true);
		}
	}
}

Array<PortalSpan> BspClipper::CheckPortal(const vec3* vertices, uint32_t count)
{
	VisibleSpans.clear();
	CollectSpans = true;
	CheckSurface(vertices, count, true);
	CollectSpans = false;
	return VisibleSpans;
}

bool BspClipper::CheckSurface(const vec3* vertices, uint32_t count, bool solid)
{
	if (count < 3)
		return false;

	numSurfs++;

	static const bool useTriangles = std::getenv("SE_CLIPPER_TRIANGLES") != nullptr; // debug: the old triangle fan path
	if (!useTriangles)
		return DrawPolygon(vertices, count, solid);

	ShadedVertex buffer[3];
	ShadedVertex* triverts[3] = { &buffer[0], &buffer[1], &buffer[2] };

	bool result = false;
	triverts[0]->position = VertexToProjection * vec4(vertices[0], 1.0f);
	triverts[0]->clipDistance = dot(PortalPlane, VertexToPortalPlane * vec4(vertices[0], 1.0f));
	triverts[1]->position = VertexToProjection * vec4(vertices[1], 1.0f);
	triverts[1]->clipDistance = dot(PortalPlane, VertexToPortalPlane * vec4(vertices[1], 1.0f));
	for (uint32_t i = 2; i < count; i++)
	{
		triverts[2]->position = VertexToProjection * vec4(vertices[i], 1.0f);
		triverts[2]->clipDistance = dot(PortalPlane, VertexToPortalPlane * vec4(vertices[i], 1.0f));
		result |= DrawTriangle(triverts, solid, false);
		std::swap(triverts[1], triverts[2]);
	}
	return result;
}

bool BspClipper::IsAABBVisible(const BBox& bbox)
{
	// Check if its on the wrong side of the portal plane
	if (FrustumPlanes::planeAABB(PortalPlane, bbox) == IntersectionTestResult::outside)
		return false;

	// First quickly check if we can rule it out using the frustum planes
	int bits = FrustumClip.testIntersecting(bbox);
	if (bits == -1) // outside
		return false;

	if (bits & (1 << 0)) // Near plane intersecting with bbox
		return true;

	// Perform visibility check of the bounding box itself using the spans:

	// Vertices of the AABB
	vec4 verts[8] =
	{
		VertexToProjection* vec4(bbox.min.x, bbox.min.y, bbox.min.z, 1.0f),
		VertexToProjection * vec4(bbox.max.x, bbox.min.y, bbox.min.z, 1.0f),
		VertexToProjection * vec4(bbox.min.x, bbox.max.y, bbox.min.z, 1.0f),
		VertexToProjection * vec4(bbox.max.x, bbox.max.y, bbox.min.z, 1.0f),
		VertexToProjection * vec4(bbox.min.x, bbox.min.y, bbox.max.z, 1.0f),
		VertexToProjection * vec4(bbox.max.x, bbox.min.y, bbox.max.z, 1.0f),
		VertexToProjection * vec4(bbox.min.x, bbox.max.y, bbox.max.z, 1.0f),
		VertexToProjection * vec4(bbox.max.x, bbox.max.y, bbox.max.z, 1.0f)
	};

	float viewport_x = 0.0f;
	float viewport_y = 0.0f;
	float viewport_width = (float)ViewportWidth;
	float viewport_height = (float)ViewportHeight;

	// Map to 2D viewport:
	for (int j = 0; j < 8; j++)
	{
		auto& v = verts[j];

		// Calculate normalized device coordinates:
		v.w = 1.0f / v.w;
		v.x *= v.w;
		v.y *= v.w;
		v.z *= v.w;

		// Apply viewport scale to get screen coordinates:
		v.x = viewport_x + viewport_width * (1.0f + v.x) * 0.5f;
		v.y = viewport_y + viewport_height * (1.0f - v.y) * 0.5f;
	}

	// Find the 2D bounding box

	vec2 min2d = verts[0].xy();
	vec2 max2d = verts[0].xy();
	for (int j = 1; j < 8; j++)
	{
		min2d.x = std::min(min2d.x, verts[j].x);
		min2d.y = std::min(min2d.y, verts[j].y);
		max2d.x = std::max(max2d.x, verts[j].x);
		max2d.y = std::max(max2d.y, verts[j].y);
	}

	// if we are intersecting with any of the sides then include the entire edge
	if (bits & (1 << 2)) min2d.x = 0;
	if (bits & (1 << 3)) max2d.x = (float)ViewportWidth;
	if (bits & (1 << 4)) min2d.y = 0;
	if (bits & (1 << 5)) max2d.y = (float)ViewportHeight;

	// Check if any of it can be seen:

	int topY = std::max((int)(min2d.y + 0.5f), 0);
	int bottomY = std::min((int)(max2d.y + 0.5f), ViewportHeight);
	if (topY >= bottomY)
		return false;
	int x0 = clamp((int)min2d.x, 0, ViewportWidth);
	int x1 = clamp((int)max2d.x, 0, ViewportWidth);
	if (x0 >= x1)
		return false;
	for (int y = topY; y < bottomY; y++)
	{
		if (IsVisible(y, x0, x1))
			return true;
	}
	return false;
}

// Index of the first gap (between line[pos] and line[pos + 1]) that ends after x0.
// The spans are sorted and disjoint, so all gaps before it end at or before x0.
static inline int FindFirstGap(const ClipSpan* line, int count, int16_t x0)
{
	int lo = 0, hi = count - 1;
	while (lo < hi)
	{
		int mid = (lo + hi) >> 1;
		if (line[mid + 1].x0 > x0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

#if defined(__GNUC__)
__attribute__((always_inline))
#endif
inline bool BspClipper::IsVisible(int16_t y, int16_t x0, int16_t x1)
{
	if (RowFull[y])
		return false;
	const ClipSpan* line = &Spans[(size_t)y * MaxRowSpans];
	int count = RowCount[y];
	for (int pos = FindFirstGap(line, count, x0); pos + 1 < count; pos++)
	{
		int16_t left = line[pos].x1;
		if (left >= x1)
			break;
		int16_t right = line[pos + 1].x0;

		left = std::max(left, x0);
		right = std::min(right, x1);
		if (left < right)
		{
			return true;
		}
	}
	return false;
}

#if defined(__GNUC__)
__attribute__((always_inline))
#endif
inline bool BspClipper::DrawSpan(int16_t y, int16_t x0, int16_t x1, bool solid)
{
	if (x1 <= x0)
		return false;

	if (!solid)
		return IsVisible(y, x0, x1);

	if (RowFull[y])
		return false;

	numDrawSpans++;

	ClipSpan* line = &Spans[(size_t)y * MaxRowSpans];
	int count = RowCount[y];

	bool collect = CollectSpans;
	bool visible = false;
	int pos = FindFirstGap(line, count, x0);
	while (pos + 1 < count)
	{
		ClipSpan& span = line[pos];
		ClipSpan& nextspan = line[pos + 1];

		int16_t left = span.x1;
		if (left >= x1)
			break;
		int16_t right = nextspan.x0;

		left = std::max(left, x0);
		right = std::min(right, x1);
		if (left < right)
		{
			visible = true;

			if (collect)
			{
				PortalSpan portalSpan;
				portalSpan.x0 = left;
				portalSpan.x1 = right;
				portalSpan.y = y;
				VisibleSpans.push_back(portalSpan);
			}

			if (left == span.x1)
			{
				span.x1 = right;
				if (span.x1 != nextspan.x0)
					break;

				span.x1 = nextspan.x1;
				memmove(&line[pos + 1], &line[pos + 2], (count - pos - 2) * sizeof(ClipSpan));
				count--;
			}
			else if (right == nextspan.x0)
			{
				nextspan.x0 = left;
				pos++;
			}
			else
			{
				// A full row list only costs occlusion precision: the span then just isn't marked as covered
				if (count < MaxRowSpans)
				{
					memmove(&line[pos + 2], &line[pos + 1], (count - pos - 1) * sizeof(ClipSpan));
					line[pos + 1].x0 = left;
					line[pos + 1].x1 = right;
					count++;
				}
				else
				{
					numRowOverflows++;
				}
				break;
			}
		}
		else
		{
			pos++;
		}
	}
	RowCount[y] = (uint16_t)count;
	if (visible && count == 1)
		RowFull[y] = 1;
	return visible;
}

bool BspClipper::DrawTriangle(const ShadedVertex* const* vert, bool solid, bool ccw)
{
	// Reject triangle if degenerate
	//if (IsDegenerate(vert))
	//	return false;

	numTris++;

	// Cull, clip and generate additional vertices as needed
	vec4 clippedvert[max_additional_vertices];
	int numclipvert = ClipEdge(vert);

	// Convert barycentric weights to actual vertices
	for (int i = 0; i < numclipvert; i++)
	{
		auto& v = clippedvert[i];
		v = vec4(0.0f);
		for (int w = 0; w < 3; w++)
		{
			float weight = weights[i * 3 + w];
			v.x += vert[w]->position.x * weight;
			v.y += vert[w]->position.y * weight;
			v.z += vert[w]->position.z * weight;
			v.w += vert[w]->position.w * weight;
		}
	}

	// Make viewport cover our spans
	float viewport_x = 0.0f;
	float viewport_y = 0.0f;
	float viewport_width = (float)ViewportWidth;
	float viewport_height = (float)ViewportHeight;

#ifdef NOSSE
	// Map to 2D viewport:
	for (int j = 0; j < numclipvert; j++)
	{
		auto& v = clippedvert[j];

		// Calculate normalized device coordinates:
		v.w = 1.0f / v.w;
		v.x *= v.w;
		v.y *= v.w;
		v.z *= v.w;

		// Apply viewport scale to get screen coordinates:
		v.x = viewport_x + viewport_width * (1.0f + v.x) * 0.5f;
		v.y = viewport_y + viewport_height * (1.0f - v.y) * 0.5f;
	}
#else
	// Map to 2D viewport:
	__m128 mviewport_x = _mm_set1_ps((float)viewport_x);
	__m128 mviewport_y = _mm_set1_ps((float)viewport_y);
	__m128 mviewport_halfwidth = _mm_set1_ps(viewport_width * 0.5f);
	__m128 mviewport_halfheight = _mm_set1_ps(viewport_height * 0.5f);
	__m128 mone = _mm_set1_ps(1.0f);
	int sse_length = (numclipvert + 3) / 4 * 4;
	for (int j = 0; j < sse_length; j += 4)
	{
		__m128 vx = _mm_loadu_ps(&clippedvert[j].x);
		__m128 vy = _mm_loadu_ps(&clippedvert[j + 1].x);
		__m128 vz = _mm_loadu_ps(&clippedvert[j + 2].x);
		__m128 vw = _mm_loadu_ps(&clippedvert[j + 3].x);
		_MM_TRANSPOSE4_PS(vx, vy, vz, vw);

		// Calculate normalized device coordinates:
		vw = _mm_div_ps(mone, vw);
		vx = _mm_mul_ps(vx, vw);
		vy = _mm_mul_ps(vy, vw);
		vz = _mm_mul_ps(vz, vw);

		// Apply viewport scale to get screen coordinates:
		vx = _mm_add_ps(mviewport_x, _mm_mul_ps(mviewport_halfwidth, _mm_add_ps(mone, vx)));
		vy = _mm_add_ps(mviewport_y, _mm_mul_ps(mviewport_halfheight, _mm_sub_ps(mone, vy)));

		_MM_TRANSPOSE4_PS(vx, vy, vz, vw);
		_mm_storeu_ps(&clippedvert[j].x, vx);
		_mm_storeu_ps(&clippedvert[j + 1].x, vy);
		_mm_storeu_ps(&clippedvert[j + 2].x, vz);
		_mm_storeu_ps(&clippedvert[j + 3].x, vw);
	}
#endif

	/*if (twosided && numclipvert > 2)
	{
		ccw = !IsFrontfacing(clippedvert);
	}*/

	// Draw screen triangles
	bool result = false;
	if (ccw)
	{
		for (int i = numclipvert - 1; i > 1; i--)
		{
			vec4* args[3];
			args[0] = &clippedvert[numclipvert - 1];
			args[1] = &clippedvert[i - 1];
			args[2] = &clippedvert[i - 2];
			//if (IsFrontfacing(args))
			{
				result |= DrawClippedTriangle(args, solid);
			}
		}
	}
	else
	{
		for (int i = 2; i < numclipvert; i++)
		{
			vec4* args[3];
			args[0] = &clippedvert[0];
			args[1] = &clippedvert[i - 1];
			args[2] = &clippedvert[i];
			//if (IsFrontfacing(args))
			{
				result |= DrawClippedTriangle(args, solid);
			}
		}
	}
	return result;
}

int BspClipper::ClipEdge(const ShadedVertex* const* verts)
{
	bool DepthClamp = false;

	// use barycentric weights for clipped vertices
	weights = weightsbuffer;
	for (int i = 0; i < 3; i++)
	{
		weights[i * 3 + 0] = 0.0f;
		weights[i * 3 + 1] = 0.0f;
		weights[i * 3 + 2] = 0.0f;
		weights[i * 3 + i] = 1.0f;
	}

	// Clip and cull so that the following is true for all vertices:
	// -v.w <= v.x <= v.w
	// -v.w <= v.y <= v.w
	// -v.w <= v.z <= v.w

	// halfspace clip distances
	static const int numclipdistances = 6; // 9;
#ifdef NOSSE
	float clipdistance[numclipdistances * 3];
	bool needsclipping = false;
	float* clipd = clipdistance;
	for (int i = 0; i < 3; i++)
	{
		const auto& v = verts[i]->position;
		clipd[0] = v.x + v.w;
		clipd[1] = v.w - v.x;
		clipd[2] = v.y + v.w;
		clipd[3] = v.w - v.y;
		if (DepthClamp)
		{
			clipd[4] = 1.0f;
			//clipd[5] = 1.0f;
		}
		else
		{
			clipd[4] = v.z + v.w;
			//clipd[5] = v.w - v.z;
		}
		clipd[5] = verts[i]->clipDistance;
		//clipd[6] = v.gl_ClipDistance[0];
		//clipd[7] = v.gl_ClipDistance[1];
		//clipd[8] = v.gl_ClipDistance[2];
		for (int j = 0; j < numclipdistances; j++)
			needsclipping = needsclipping || clipd[j] < 0.0f;
		clipd += numclipdistances;
	}

	// If all halfspace clip distances are positive then the entire triangle is visible. Skip the expensive clipping step.
	if (!needsclipping)
	{
		return 3;
	}
#else
	__m128 mx = _mm_loadu_ps(&verts[0]->position.x);
	__m128 my = _mm_loadu_ps(&verts[1]->position.x);
	__m128 mz = _mm_loadu_ps(&verts[2]->position.x);
	__m128 mw = _mm_setzero_ps();
	_MM_TRANSPOSE4_PS(mx, my, mz, mw);
	__m128 clipd0 = _mm_add_ps(mx, mw);
	__m128 clipd1 = _mm_sub_ps(mw, mx);
	__m128 clipd2 = _mm_add_ps(my, mw);
	__m128 clipd3 = _mm_sub_ps(mw, my);
	__m128 clipd4 = DepthClamp ? _mm_set1_ps(1.0f) : _mm_add_ps(mz, mw);
	//__m128 clipd5 = DepthClamp ? _mm_set1_ps(1.0f) : _mm_sub_ps(mw, mz);
	__m128 clipd5 = _mm_setr_ps(verts[0]->clipDistance, verts[1]->clipDistance, verts[2]->clipDistance, 0.0f);
	//__m128 clipd6 = _mm_setr_ps(verts[0]->gl_ClipDistance[0], verts[1]->gl_ClipDistance[0], verts[2]->gl_ClipDistance[0], 0.0f);
	//__m128 clipd7 = _mm_setr_ps(verts[0]->gl_ClipDistance[1], verts[1]->gl_ClipDistance[1], verts[2]->gl_ClipDistance[1], 0.0f);
	//__m128 clipd8 = _mm_setr_ps(verts[0]->gl_ClipDistance[2], verts[1]->gl_ClipDistance[2], verts[2]->gl_ClipDistance[2], 0.0f);
	__m128 mneedsclipping = _mm_cmplt_ps(clipd0, _mm_setzero_ps());
	mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd1, _mm_setzero_ps()));
	mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd2, _mm_setzero_ps()));
	mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd3, _mm_setzero_ps()));
	mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd4, _mm_setzero_ps()));
	mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd5, _mm_setzero_ps()));
	//mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd6, _mm_setzero_ps()));
	//mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd7, _mm_setzero_ps()));
	//mneedsclipping = _mm_or_ps(mneedsclipping, _mm_cmplt_ps(clipd8, _mm_setzero_ps()));
	if (_mm_movemask_ps(mneedsclipping) == 0)
	{
		return 3;
	}
	float clipdistance[numclipdistances * 4];
	_mm_storeu_ps(clipdistance, clipd0);
	_mm_storeu_ps(clipdistance + 4, clipd1);
	_mm_storeu_ps(clipdistance + 8, clipd2);
	_mm_storeu_ps(clipdistance + 12, clipd3);
	_mm_storeu_ps(clipdistance + 16, clipd4);
	_mm_storeu_ps(clipdistance + 20, clipd5);
	//_mm_storeu_ps(clipdistance + 24, clipd6);
	//_mm_storeu_ps(clipdistance + 28, clipd7);
	//_mm_storeu_ps(clipdistance + 32, clipd8);
#endif

	// Clip against each halfspace
	float* input = weights;
	float* output = weights + max_additional_vertices * 3;
	int inputverts = 3;
	for (int p = 0; p < numclipdistances; p++)
	{
		// Clip each edge
		int outputverts = 0;
		for (int i = 0; i < inputverts; i++)
		{
			int j = (i + 1) % inputverts;
#ifdef NOSSE
			float clipdistance1 =
				clipdistance[0 * numclipdistances + p] * input[i * 3 + 0] +
				clipdistance[1 * numclipdistances + p] * input[i * 3 + 1] +
				clipdistance[2 * numclipdistances + p] * input[i * 3 + 2];

			float clipdistance2 =
				clipdistance[0 * numclipdistances + p] * input[j * 3 + 0] +
				clipdistance[1 * numclipdistances + p] * input[j * 3 + 1] +
				clipdistance[2 * numclipdistances + p] * input[j * 3 + 2];
#else
			float clipdistance1 =
				clipdistance[0 + p * 4] * input[i * 3 + 0] +
				clipdistance[1 + p * 4] * input[i * 3 + 1] +
				clipdistance[2 + p * 4] * input[i * 3 + 2];

			float clipdistance2 =
				clipdistance[0 + p * 4] * input[j * 3 + 0] +
				clipdistance[1 + p * 4] * input[j * 3 + 1] +
				clipdistance[2 + p * 4] * input[j * 3 + 2];
#endif

			// Clip halfspace
			if ((clipdistance1 >= 0.0f || clipdistance2 >= 0.0f) && outputverts + 1 < max_additional_vertices)
			{
				float t1 = (clipdistance1 < 0.0f) ? std::max(-clipdistance1 / (clipdistance2 - clipdistance1), 0.0f) : 0.0f;
				float t2 = (clipdistance2 < 0.0f) ? std::min(1.0f + clipdistance2 / (clipdistance1 - clipdistance2), 1.0f) : 1.0f;

				// add t1 vertex
				for (int k = 0; k < 3; k++)
					output[outputverts * 3 + k] = input[i * 3 + k] * (1.0f - t1) + input[j * 3 + k] * t1;
				outputverts++;

				if (t2 != 1.0f && t2 > t1)
				{
					// add t2 vertex
					for (int k = 0; k < 3; k++)
						output[outputverts * 3 + k] = input[i * 3 + k] * (1.0f - t2) + input[j * 3 + k] * t2;
					outputverts++;
				}
			}
		}
		std::swap(input, output);
		inputverts = outputverts;
		if (inputverts == 0)
			break;
	}

	weights = input;
	return inputverts;
}

bool BspClipper::DrawClippedTriangle(const vec4* const* vertices, bool solid)
{
	// Sort vertices by Y position

	const vec4* sortedVertices[3];
	SortVertices(vertices, sortedVertices);

	int16_t clipleft = 0;
	int16_t clipright = ViewportWidth;
	int16_t cliptop = 0;
	int16_t clipbottom = ViewportHeight;

	int16_t topY = (int16_t)(sortedVertices[0]->y + 0.5f);
	int16_t midY = (int16_t)(sortedVertices[1]->y + 0.5f);
	int16_t bottomY = (int16_t)(sortedVertices[2]->y + 0.5f);

	topY = std::max(topY, cliptop);
	midY = std::min(midY, clipbottom);
	bottomY = std::min(bottomY, clipbottom);

	if (topY >= bottomY)
		return false;

	// Find start/end X positions for each line covered by the triangle:

	int16_t y = topY;

	float longDX = sortedVertices[2]->x - sortedVertices[0]->x;
	float longDY = sortedVertices[2]->y - sortedVertices[0]->y;
	float longStep = longDX / longDY;
	float longPos = sortedVertices[0]->x + longStep * (y + 0.5f - sortedVertices[0]->y) + 0.5f;

	bool result = false;

	if (y < midY)
	{
		float shortDX = sortedVertices[1]->x - sortedVertices[0]->x;
		float shortDY = sortedVertices[1]->y - sortedVertices[0]->y;
		float shortStep = shortDX / shortDY;
		float shortPos = sortedVertices[0]->x + shortStep * (y + 0.5f - sortedVertices[0]->y) + 0.5f;

		while (y < midY)
		{
			int16_t x0 = (int16_t)shortPos;
			int16_t x1 = (int16_t)longPos;
			if (x1 < x0) std::swap(x0, x1);
			x0 = clamp(x0, clipleft, clipright);
			x1 = clamp(x1, clipleft, clipright);

			result |= DrawSpan(y, x0, x1, solid);

			shortPos += shortStep;
			longPos += longStep;
			y++;
		}
	}

	if (y < bottomY)
	{
		float shortDX = sortedVertices[2]->x - sortedVertices[1]->x;
		float shortDY = sortedVertices[2]->y - sortedVertices[1]->y;
		float shortStep = shortDX / shortDY;
		float shortPos = sortedVertices[1]->x + shortStep * (y + 0.5f - sortedVertices[1]->y) + 0.5f;

		while (y < bottomY)
		{
			int16_t x0 = (int16_t)shortPos;
			int16_t x1 = (int16_t)longPos;
			if (x1 < x0) std::swap(x0, x1);
			x0 = clamp(x0, clipleft, clipright);
			x1 = clamp(x1, clipleft, clipright);

			result |= DrawSpan(y, x0, x1, solid);

			shortPos += shortStep;
			longPos += longStep;
			y++;
		}
	}

	return result;
}

void BspClipper::SortVertices(const vec4* const* vertices, const vec4** sortedVertices)
{
	sortedVertices[0] = vertices[0];
	sortedVertices[1] = vertices[1];
	sortedVertices[2] = vertices[2];

	if (sortedVertices[1]->y < sortedVertices[0]->y)
		std::swap(sortedVertices[0], sortedVertices[1]);
	if (sortedVertices[2]->y < sortedVertices[0]->y)
		std::swap(sortedVertices[0], sortedVertices[2]);
	if (sortedVertices[2]->y < sortedVertices[1]->y)
		std::swap(sortedVertices[1], sortedVertices[2]);
}

bool BspClipper::IsDegenerate(const vec4* const* vert)
{
	// A degenerate triangle has a zero cross product for two of its sides.
	float ax = vert[1]->x - vert[0]->x;
	float ay = vert[1]->y - vert[0]->y;
	float az = vert[1]->w - vert[0]->w;
	float bx = vert[2]->x - vert[0]->x;
	float by = vert[2]->y - vert[0]->y;
	float bz = vert[2]->w - vert[0]->w;
	float crossx = ay * bz - az * by;
	float crossy = az * bx - ax * bz;
	float crossz = ax * by - ay * bx;
	float crosslengthsqr = crossx * crossx + crossy * crossy + crossz * crossz;
	return crosslengthsqr <= 1.e-8f;
}

bool BspClipper::IsFrontfacing(const vec4* const* vert)
{
	float a =
		vert[0]->x * vert[1]->y - vert[1]->x * vert[0]->y +
		vert[1]->x * vert[2]->y - vert[2]->x * vert[1]->y +
		vert[2]->x * vert[0]->y - vert[0]->x * vert[2]->y;
	return a <= 0.0f;
}

// floor/ceil to int. std::floor is a libc call on RISC-V (no Zfa).
static inline int FastFloor(float x)
{
	x = std::min(std::max(x, -1.0e6f), 1.0e6f); // vertices close to the near plane can project very far away
	int i = (int)x;
	return i - (x < (float)i ? 1 : 0);
}

static inline int FastCeil(float x)
{
	x = std::min(std::max(x, -1.0e6f), 1.0e6f);
	int i = (int)x;
	return i + (x > (float)i ? 1 : 0);
}

// BSP surfaces (and mover polygons) are convex. Clipping the whole polygon and drawing one span per row
// is much cheaper than splitting it into a triangle fan: every triangle was clipped on its own, and
// each row of the polygon got a DrawSpan call per triangle crossing it.
bool BspClipper::DrawPolygon(const vec3* vertices, uint32_t count, bool solid)
{
	enum { MaxVerts = 64 };
	if (count > MaxVerts / 2)
		return true; // can't happen for UE1 surfaces; be conservative

	struct ClipVert
	{
		vec4 pos;
		float portal;
	};

	ClipVert bufferA[MaxVerts], bufferB[MaxVerts];
	ClipVert* input = bufferA;
	ClipVert* output = bufferB;
	int numverts = (int)count;
	for (int i = 0; i < numverts; i++)
	{
		input[i].pos = VertexToProjection * vec4(vertices[i], 1.0f);
		input[i].portal = dot(PortalPlane, VertexToPortalPlane * vec4(vertices[i], 1.0f));
	}

	// Clip against -w <= x <= w, -w <= y <= w, 0 <= z (near plane) and the portal plane
	for (int plane = 0; plane < 6; plane++)
	{
		auto distance = [plane](const ClipVert& v) -> float
		{
			switch (plane)
			{
			default:
			case 0: return v.pos.x + v.pos.w;
			case 1: return v.pos.w - v.pos.x;
			case 2: return v.pos.y + v.pos.w;
			case 3: return v.pos.w - v.pos.y;
			case 4: return v.pos.z + v.pos.w;
			case 5: return v.portal;
			}
		};

		bool allInside = true;
		for (int i = 0; i < numverts; i++)
		{
			if (distance(input[i]) < 0.0f)
			{
				allInside = false;
				break;
			}
		}
		if (allInside)
			continue;

		int outcount = 0;
		for (int i = 0; i < numverts; i++)
		{
			const ClipVert& a = input[i];
			const ClipVert& b = input[(i + 1) % numverts];
			float da = distance(a);
			float db = distance(b);
			if (da >= 0.0f)
				output[outcount++] = a;
			if ((da >= 0.0f) != (db >= 0.0f) && outcount < MaxVerts)
			{
				float t = da / (da - db);
				ClipVert v;
				v.pos = a.pos + (b.pos - a.pos) * t;
				v.portal = a.portal + (b.portal - a.portal) * t;
				output[outcount++] = v;
			}
			if (outcount >= MaxVerts - 1)
				break;
		}
		std::swap(input, output);
		numverts = outcount;
		if (numverts < 3)
			return false;
	}

	// Map to the viewport
	const float halfwidth = ViewportWidth * 0.5f;
	const float halfheight = ViewportHeight * 0.5f;
	float miny = 1e30f, maxy = -1e30f;
	vec2 screen[MaxVerts];
	for (int i = 0; i < numverts; i++)
	{
		float rcpw = 1.0f / input[i].pos.w;
		screen[i].x = halfwidth * (1.0f + input[i].pos.x * rcpw);
		screen[i].y = halfheight * (1.0f - input[i].pos.y * rcpw);
		miny = std::min(miny, screen[i].y);
		maxy = std::max(maxy, screen[i].y);
	}

	// Rows whose centers (y + 0.5) are inside [miny, maxy)
	int topY = std::max(FastCeil(miny - 0.5f), 0);
	int bottomY = std::min(FastCeil(maxy - 0.5f), (int)ViewportHeight);
	if (topY >= bottomY)
		return false;

	// Nothing to see or occlude if every row it touches is already covered
	{
		int y = topY;
		while (y < bottomY && RowFull[y])
			y++;
		if (y == bottomY)
			return false;
	}

	numPolygonRows += bottomY - topY;

	// A convex polygon: walk the two edge chains down from the top vertex, one span per row
	int top = 0;
	for (int i = 1; i < numverts; i++)
	{
		if (screen[i].y < screen[top].y)
			top = i;
	}

	// The row loop runs on integers only (32.32 fixed point x, precomputed last row per edge): float
	// compares and conversions are slow on in-order cores such as the JH7110's U74.
	struct EdgeWalker
	{
		int v0, v1, dir;
		int endY; // first row whose center is at or below v1
		int64_t x, step;
	};

	auto setupEdge = [&](EdgeWalker& e, int y) -> bool
	{
		float yc = y + 0.5f;
		// Move along the chain until the edge v0 -> v1 crosses the row center
		for (int guard = 0; screen[e.v1].y <= yc; guard++)
		{
			if (guard >= numverts)
				return false;
			e.v0 = e.v1;
			e.v1 = (e.v1 + e.dir + numverts) % numverts;
		}
		float dy = screen[e.v1].y - screen[e.v0].y;
		float step = dy > 0.0f ? (screen[e.v1].x - screen[e.v0].x) / dy : 0.0f;
		float x = screen[e.v0].x + step * (yc - screen[e.v0].y);
		const float scale = 4294967296.0f;
		step = clamp(step, -65536.0f, 65536.0f);
		x = clamp(x, -65536.0f, 65536.0f);
		e.x = (int64_t)(x * scale);
		e.step = (int64_t)(step * scale);
		e.endY = FastCeil(screen[e.v1].y - 0.5f);
		return true;
	};

	EdgeWalker a = { top, (top + 1) % numverts, 1, 0, 0, 0 };
	EdgeWalker b = { top, (top + numverts - 1) % numverts, -1, 0, 0, 0 };
	if (!setupEdge(a, topY) || !setupEdge(b, topY))
		return false;

	const int64_t half = (int64_t)1 << 31;
	const int64_t maxX = (int64_t)ViewportWidth;
	bool result = false;
	for (int y = topY; y < bottomY; y++)
	{
		if (y >= a.endY && !setupEdge(a, y))
			break;
		if (y >= b.endY && !setupEdge(b, y))
			break;

		if (!RowFull[y])
		{
			int64_t left = std::min(a.x, b.x);
			int64_t right = std::max(a.x, b.x);
			int64_t x0 = std::clamp((left + half) >> 32, (int64_t)0, maxX);
			int64_t x1 = std::clamp((right + half) >> 32, (int64_t)0, maxX);
			result |= DrawSpan((int16_t)y, (int16_t)x0, (int16_t)x1, solid);
			if (result && !solid && !CollectSpans)
				return true; // a visibility test only needs one visible span
		}

		a.x += a.step;
		b.x += b.step;
	}
	return result;
}

void BspClipper::PrintStats()
{
	int full = 0;
	size_t spans = 0, maxspans = 0;
	for (int y = 0; y < ViewportHeight; y++)
	{
		full += RowFull[y];
		spans += RowCount[y];
		maxspans = std::max(maxspans, (size_t)RowCount[y]);
	}
	fprintf(stderr, "[Clipper] surfs %d, polygon rows %d, drawspans %d, full rows %d/%d, spans per row avg %.1f max %d, row overflows %d\n",
		numSurfs, numPolygonRows, numDrawSpans, full, (int)ViewportHeight, spans / (double)ViewportHeight, (int)maxspans, numRowOverflows);
}
