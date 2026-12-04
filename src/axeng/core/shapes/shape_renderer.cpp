#include "axeng/debug/gpu_memory.h"
#include <tracy/Tracy.hpp>
#include "axeng/core/shapes/shape_renderer.h"

#include "spdlog/spdlog.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <type_traits>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace
{
	// #embed paths are resolved relative to this file. The data is not null terminated.
	constexpr unsigned char s_shape_shader[] = {
#embed "shapes.wgsl"
	};

	// The vertex's surface when it has none.
	constexpr std::uint32_t s_no_surface{ 0xFFFFFFFFu };
	// Set on an outline's surface index: it keeps its colour but stands up with the shape (shapes.wgsl).
	constexpr std::uint32_t s_outline_flag{ 0x40000000u };
	// Set on a painted fill's edge band (set_edge_smoothing): its paint fades out by the vertex alpha.
	constexpr std::uint32_t s_fringe_flag{ 0x20000000u };

	struct ShapeVertex
	{
		glm::vec2 pos;
		float z;
		std::uint32_t screenSpace;
		std::uint32_t colour; // RGBA8, unorm8x4
		glm::vec4 clipRect;
		glm::vec2 local; // in the shape's own coordinates, for its surface
		std::uint32_t surface; // index into the draw's surfaces, s_no_surface for none
	};
	static_assert(sizeof(ShapeVertex) == 48);

	// A ShapeSurface as shapes.wgsl reads it (struct Surface).
	struct SurfaceGpu
	{
		std::uint32_t paint, pattern, stopCount, geometryKind;
		glm::vec4 colours[4];
		glm::vec4 stops;
		glm::vec4 gradient;
		glm::vec4 patternSettings;
		glm::vec4 values;
		glm::vec4 relief;
		glm::vec4 relief2;
		glm::vec4 frame;
		glm::vec4 geometry;
		glm::vec4 extra;
	};
	static_assert(sizeof(SurfaceGpu) == 224);

	// What a draw makes of each shape: its colour, or its height (draw_height).
	enum class Output { Colour, Height };

	constexpr const char* s_default_pattern_source{
		"fn user_pattern(id: u32, p: vec2<f32>, values: vec4<f32>, seed: f32, aa: f32) -> f32 { return 0.0; }\n" };

	struct ElementRange
	{
		std::uint32_t firstVertex;
		std::uint32_t vertexCount;
		std::uint32_t firstIndex;
		std::uint32_t indexCount;
	};

	struct Mesh
	{
		std::vector<ShapeVertex> vertices;
		std::vector<std::uint32_t> indices;
		std::vector<ElementRange> elements;

		void clear()
		{
			vertices.clear();
			indices.clear();
			elements.clear();
		}
	};

	using Loop = std::vector<glm::vec2>;

	// A plain shape's tessellation in its own frame (about its pivot, unturned), kept between frames: the next time
	// the same shape is drawn anywhere, at any turn, its vertices are only moved into place.
	struct CachedShape
	{
		std::vector<std::uint32_t> key;
		Mesh opaque;
		Mesh translucent;
		std::uint64_t lastUsed{};
		// Draws from the cache since it went in: one that is never drawn from leaves soon.
		std::uint64_t hits{};
	};

	// The hashes of plain shapes seen lately, one per slot: a shape enters the cache only on its third sighting, so
	// shapes that change every frame cost no more than a lookup here.
	constexpr std::size_t s_seen_slots{ 1 << 16 };
	// A seen slot's low bits: how often its shape has been seen (once, twice), or that it is in the cache.
	constexpr std::uint64_t s_seen_mask{ 3 };
	constexpr std::uint64_t s_seen_once{ 1 };
	constexpr std::uint64_t s_seen_twice{ 2 };
	constexpr std::uint64_t s_cached_bit{ 3 };
	// At most this many shapes go into the cache a frame, so a scene that changes all the time copies few for nothing.
	constexpr std::uint32_t s_promotions_per_frame{ 64 };
	// Plain curves with fewer segments, and polygons with fewer points, are tessellated every time (see worth_caching).
	constexpr std::uint32_t s_cache_min_segments{ 48 };
	constexpr std::size_t s_cache_min_points{ 12 };

	constexpr std::uint64_t s_initial_arena_size{ 64 * 1024 };
	constexpr std::uint64_t s_max_chunk_size{ 16 * 1024 * 1024 };
	constexpr std::uint32_t s_min_circle_segments{ 12 };
	constexpr std::uint32_t s_max_circle_segments{ 256 };
	constexpr float s_tessellation_tolerance{ 0.2f }; // max deviation from the true curve, in pixels
	constexpr float s_pi{ std::numbers::pi_v<float> };

	struct State
	{
		wgpu::Device device;
		wgpu::Queue queue;
		ax::ShapeRendererConfig config;
		wgpu::RenderPipeline opaquePipeline;
		wgpu::RenderPipeline translucentPipeline;
		wgpu::RenderPipeline heightPipeline;
		// Building pipelines compiles the shader, which takes milliseconds: each config's set is kept, so switching
		// between render targets of different formats only swaps them.
		struct PipelineSet
		{
			ax::ShapeRendererConfig config;
			wgpu::RenderPipeline opaque;
			wgpu::RenderPipeline translucent;
			wgpu::RenderPipeline height;
		};
		std::vector<PipelineSet> pipelineSets;
		wgpu::ShaderModule shader;
		wgpu::PipelineLayout pipelineLayout;
		ax::gpu::TrackedBuffer viewBuffer;
		wgpu::BindGroup viewBindGroup;
		// Group 1: the draw's surfaces and the polygon points their edges are measured from.
		wgpu::BindGroupLayout surfaceLayout;
		wgpu::BindGroup emptySurfaceGroup;
		ax::gpu::TrackedBuffer emptySurfaceBuffer;
		wgpu::BindGroup surfaceGroup;
		std::vector<SurfaceGpu> surfaces;
		std::vector<glm::vec2> surfacePoints;
		// Off while tessellating a static mesh, which keeps no surfaces.
		bool keepSurfaces{ true };
		Output output{ Output::Colour };

		ax::gpu::TrackedBuffer arena;
		std::uint64_t arenaCapacity{ 0 };
		std::uint64_t arenaOffset{ 0 };
		std::uint64_t maxChunkSize{ s_max_chunk_size };

		ax::ShapeView view{};
		bool hasView{ false };

		// Reused between calls to avoid reallocating every frame.
		Mesh opaque;
		Mesh translucent;
		Mesh height;
		std::vector<std::size_t> order;
		// Each ordered shape's z with its index, sorted without visiting the shapes again.
		std::vector<std::pair<float, std::size_t>> depths;
		std::vector<std::uint32_t> rebased;
		Loop outer;
		Loop inner;
		// The region an outline leaves inside a convex shape when inset_loop cannot follow it (see clamp_inset).
		Loop innerFill;
		// The far side of an edge band (see emit_fringe).
		Loop fringe;
		std::vector<std::uint32_t> triangulation;
		// Unit circles by segment count, the points append_arc would compute for a full turn from angle 0.
		std::array<std::vector<glm::vec2>, s_max_circle_segments + 1> unitCircles;

		// Tessellations by their key's hash (see CachedShape), the frame count they are aged by, how many went in this
	// frame, and the key being built.
		std::unordered_map<std::uint64_t, CachedShape> cache;
		std::vector<std::uint64_t> seen = std::vector<std::uint64_t>(s_seen_slots);
		std::uint64_t frame{};
		std::uint32_t promotions{};
		std::vector<std::uint32_t> key;

		ax::ShapeDrawStats stats{};
	};

	// Shapes unused for this many frames leave the cache (those never drawn from it after the first few), and past
	// this many it stops taking new ones until they do.
	constexpr std::uint64_t s_cache_frames{ 240 };
	constexpr std::uint64_t s_unused_cache_frames{ 8 };
	constexpr std::size_t s_cache_limit{ 16384 };

	std::unique_ptr<State> s_state{};
	std::string s_pattern_source{ s_default_pattern_source };
	glm::vec4 s_relief_light{ 0.0f };
	bool s_edge_smoothing{ false };
	// The edge band (set_edge_smoothing): how far out it reaches in pixels, and the share of the edge's alpha it starts
	// at. Half a pixel from half the alpha is what a pixel-wide box filter gives outside a straight edge, and leaves an
	// edge on a pixel boundary as crisp as it was.
	constexpr float s_fringe_pixels{ 0.5f };
	constexpr float s_fringe_alpha{ 0.5f };
	// The zoom a band's width is worked out at goes in steps of an eighth of a doubling, so cached shapes keep matching
	// while it changes a little.
	constexpr float s_fringe_zoom_steps{ 8.0f };
	ax::UnlitShapeCapture* s_unlit_capture{};
	ax::UnlitShapeCapture* s_screen_capture{};

	std::uint32_t pack_colour(const glm::vec4& colour)
	{
		const auto channel = [](float v) -> std::uint32_t
		{
			if (!(v > 0.0f))
				return 0;
			return static_cast<std::uint32_t>(std::min(v, 1.0f) * 255.0f + 0.5f);
		};
		return channel(colour.r) | (channel(colour.g) << 8) | (channel(colour.b) << 16) | (channel(colour.a) << 24);
	}

	std::uint32_t alpha_of(std::uint32_t packed) { return packed >> 24; }

	float cross(const glm::vec2& a, const glm::vec2& b) { return a.x * b.y - a.y * b.x; }

	// Measured from the first point: far from the origin the products of the raw coordinates are so large that a
	// small shape's area is lost in their rounding, and its winding comes out wrong.
	float signed_area(const Loop& loop)
	{
		float area{ 0.0f };
		const auto origin{ loop.front() };
		for (std::size_t i = 0, j = loop.size() - 1; i < loop.size(); j = i++)
			area += cross(loop[j] - origin, loop[i] - origin);
		return area * 0.5f;
	}

	// Matches the sprite shader: positive rotation is clockwise on screen (y down).
	glm::vec2 rotate(const glm::vec2& v, float c, float s)
	{
		return { v.x * c - v.y * s, v.x * s + v.y * c };
	}

	void transform_loop(Loop& loop, const glm::vec2& pivot, float rotation)
	{
		if (rotation == 0.0f)
		{
			for (auto& p : loop)
				p += pivot;
			return;
		}
		const float c{ std::cos(rotation) };
		const float s{ std::sin(rotation) };
		for (auto& p : loop)
			p = pivot + rotate(p, c, s);
	}

	std::uint32_t full_circle_segments(float radiusPixels)
	{
		if (!(radiusPixels > s_tessellation_tolerance))
			return s_min_circle_segments;
		const float step{ 2.0f * std::acos(1.0f - s_tessellation_tolerance / radiusPixels) };
		const float segments{ std::ceil(2.0f * s_pi / step) };
		return std::clamp(static_cast<std::uint32_t>(std::min(segments, 4096.0f)), s_min_circle_segments, s_max_circle_segments);
	}

	std::uint32_t arc_segments(std::uint32_t requested, float radius, float pixelScale, float fraction)
	{
		if (requested > 0)
			return requested;
		const auto full{ full_circle_segments(radius * pixelScale) };
		return std::max(2u, static_cast<std::uint32_t>(std::ceil(static_cast<float>(full) * fraction)));
	}

	// Appends points on an arc, including both end points.
	void append_arc(Loop& loop, const glm::vec2& centre, glm::vec2 radii, float start, float sweep, std::uint32_t segments)
	{
		for (std::uint32_t i = 0; i <= segments; ++i)
		{
			const float a{ start + sweep * static_cast<float>(i) / static_cast<float>(segments) };
			loop.push_back(centre + glm::vec2{ std::cos(a), std::sin(a) } * radii);
		}
	}

	// Removes duplicate and collinear points and makes the winding positive (CCW in maths axes).
	bool normalise_loop(Loop& loop)
	{
		const auto nearly_equal = [](const glm::vec2& a, const glm::vec2& b)
		{
			const auto d{ a - b };
			return glm::dot(d, d) <= 1e-10f * std::max(1.0f, glm::dot(a, a));
		};

		bool changed{ true };
		while (changed && loop.size() >= 3)
		{
			changed = false;
			for (std::size_t i = 0; i < loop.size() && loop.size() >= 3;)
			{
				const auto& prev{ loop[(i + loop.size() - 1) % loop.size()] };
				const auto& cur{ loop[i] };
				const auto& next{ loop[(i + 1) % loop.size()] };
				const auto e0{ cur - prev };
				const auto e1{ next - cur };
				const float scale{ std::sqrt(glm::dot(e0, e0) * glm::dot(e1, e1)) };
				if (nearly_equal(prev, cur) || (std::abs(cross(e0, e1)) <= 1e-6f * scale && glm::dot(e0, e1) > 0.0f))
				{
					loop.erase(loop.begin() + static_cast<std::ptrdiff_t>(i));
					changed = true;
				}
				else
					++i;
			}
		}

		if (loop.size() < 3)
			return false;

		const float area{ signed_area(loop) };
		if (!std::isfinite(area) || std::abs(area) < 1e-6f)
			return false;
		if (area < 0.0f)
			std::reverse(loop.begin(), loop.end());
		return true;
	}

	bool is_convex(const Loop& loop)
	{
		for (std::size_t i = 0; i < loop.size(); ++i)
		{
			const auto& a{ loop[(i + loop.size() - 1) % loop.size()] };
			const auto& b{ loop[i] };
			const auto& c{ loop[(i + 1) % loop.size()] };
			if (cross(b - a, c - b) < 0.0f)
				return false;
		}
		return true;
	}

	// Offsets every edge inwards by thickness. Returns false if the outline swallows the shape.
	bool inset_loop(const Loop& loop, float thickness, Loop& out)
	{
		const auto count{ loop.size() };
		out.resize(count);
		for (std::size_t i = 0; i < count; ++i)
		{
			const auto& prev{ loop[(i + count - 1) % count] };
			const auto& cur{ loop[i] };
			const auto& next{ loop[(i + 1) % count] };
			const auto d0{ glm::normalize(cur - prev) };
			const auto d1{ glm::normalize(next - cur) };
			const glm::vec2 n0{ -d0.y, d0.x };
			const glm::vec2 n1{ -d1.y, d1.x };
			auto miter{ n0 + n1 };
			const float len{ glm::length(miter) };
			miter = len > 1e-4f ? miter / len : n0;
			const float denom{ std::max(glm::dot(miter, n0), 1e-4f) };
			out[i] = cur + miter * (thickness / denom);
		}

		for (std::size_t i = 0; i < count; ++i)
		{
			const auto j{ (i + 1) % count };
			if (glm::dot(out[j] - out[i], loop[j] - loop[i]) <= 0.0f)
				return false;
		}
		return signed_area(out) > 0.0f;
	}

	// For a convex loop whose outline is thicker than inset_loop can follow (a rounded rectangle whose outline is wider
	// than its corner radius: the corners' points would cross over): the region left inside is where every edge, moved
	// inwards by thickness, keeps it (fill, clipped edge by edge), and each outer point pairs with its inset point
	// pulled back onto that region (inner, as many points as loop, for the ring). False when the outline covers the
	// whole shape.
	bool clamp_inset(const Loop& loop, float thickness, Loop& inner, Loop& fill)
	{
		const auto count{ loop.size() };
		struct Edge { glm::vec2 point; glm::vec2 normal; };
		std::vector<Edge> edges{};
		edges.reserve(count);
		for (std::size_t i = 0; i < count; ++i)
		{
			const auto& a{ loop[i] };
			const auto& b{ loop[(i + 1) % count] };
			const auto d{ b - a };
			const float length{ glm::length(d) };
			if (length <= 1e-6f)
				continue;
			edges.push_back({ a, glm::vec2{ -d.y, d.x } / length });
		}

		fill = loop;
		Loop clipped{};
		for (const auto& edge : edges)
		{
			clipped.clear();
			const auto inside = [&edge, thickness](const glm::vec2& p) { return glm::dot(p - edge.point, edge.normal) - thickness; };
			for (std::size_t i = 0; i < fill.size(); ++i)
			{
				const auto& p{ fill[i] };
				const auto& q{ fill[(i + 1) % fill.size()] };
				const float dp{ inside(p) }, dq{ inside(q) };
				if (dp >= 0.0f)
					clipped.push_back(p);
				if ((dp >= 0.0f) != (dq >= 0.0f))
					clipped.push_back(p + (q - p) * (dp / (dp - dq)));
			}
			fill.swap(clipped);
			if (fill.size() < 3)
				return false;
		}
		if (!normalise_loop(fill))
			return false;

		inner.resize(count);
		for (std::size_t i = 0; i < count; ++i)
		{
			const auto& prev{ loop[(i + count - 1) % count] };
			const auto& cur{ loop[i] };
			const auto& next{ loop[(i + 1) % count] };
			const auto d0{ glm::normalize(cur - prev) };
			const auto d1{ glm::normalize(next - cur) };
			const glm::vec2 n0{ -d0.y, d0.x };
			const glm::vec2 n1{ -d1.y, d1.x };
			auto miter{ n0 + n1 };
			const float len{ glm::length(miter) };
			miter = len > 1e-4f ? miter / len : n0;
			const float denom{ std::max(glm::dot(miter, n0), 1e-4f) };
			const auto candidate{ cur + miter * (thickness / denom) };
			// Inside the region: keep it. Outside: the nearest point of the region's edge.
			bool within{ true };
			for (std::size_t k = 0; k < fill.size() && within; ++k)
				within = cross(fill[(k + 1) % fill.size()] - fill[k], candidate - fill[k]) >= 0.0f;
			if (within)
			{
				inner[i] = candidate;
				continue;
			}
			float best{ std::numeric_limits<float>::max() };
			for (std::size_t k = 0; k < fill.size(); ++k)
			{
				const auto& a{ fill[k] };
				const auto ab{ fill[(k + 1) % fill.size()] - a };
				const float t{ std::clamp(glm::dot(candidate - a, ab) / std::max(glm::dot(ab, ab), 1e-12f), 0.0f, 1.0f) };
				const auto point{ a + ab * t };
				const auto offset{ candidate - point };
				if (const float distance{ glm::dot(offset, offset) }; distance < best)
				{
					best = distance;
					inner[i] = point;
				}
			}
		}
		return true;
	}

	bool point_in_triangle(const glm::vec2& p, const glm::vec2& a, const glm::vec2& b, const glm::vec2& c)
	{
		return cross(b - a, p - a) >= 0.0f && cross(c - b, p - b) >= 0.0f && cross(a - c, p - c) >= 0.0f;
	}

	// Triangulates a positively wound simple polygon into local indices.
	void triangulate(const Loop& loop, bool convex, std::vector<std::uint32_t>& out)
	{
		out.clear();
		const auto count{ static_cast<std::uint32_t>(loop.size()) };
		if (convex)
		{
			for (std::uint32_t i = 1; i + 1 < count; ++i)
				out.insert(out.end(), { 0u, i, i + 1 });
			return;
		}

		// Ear clipping
		std::vector<std::uint32_t> remaining(count);
		std::iota(remaining.begin(), remaining.end(), 0u);
		while (remaining.size() > 3)
		{
			const auto n{ remaining.size() };
			std::size_t ear{ n };
			std::size_t fallback{ 0 };
			float fallbackCross{ -std::numeric_limits<float>::infinity() };
			for (std::size_t i = 0; i < n; ++i)
			{
				const auto ia{ remaining[(i + n - 1) % n] };
				const auto ib{ remaining[i] };
				const auto ic{ remaining[(i + 1) % n] };
				const auto& a{ loop[ia] };
				const auto& b{ loop[ib] };
				const auto& c{ loop[ic] };
				const float turn{ cross(b - a, c - b) };
				if (turn > fallbackCross)
				{
					fallbackCross = turn;
					fallback = i;
				}
				if (turn <= 0.0f)
					continue;

				bool contains{ false };
				for (const auto other : remaining)
				{
					if (other == ia || other == ib || other == ic)
						continue;
					const auto& p{ loop[other] };
					if (p == a || p == b || p == c)
						continue;
					if (point_in_triangle(p, a, b, c))
					{
						contains = true;
						break;
					}
				}
				if (!contains)
				{
					ear = i;
					break;
				}
			}

			// Only reachable for degenerate input; clipping the most convex vertex keeps progress.
			if (ear == n)
				ear = fallback;

			out.insert(out.end(), { remaining[(ear + n - 1) % n], remaining[ear], remaining[(ear + 1) % n] });
			remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(ear));
		}
		out.insert(out.end(), remaining.begin(), remaining.end());
	}

	struct ShapeParams
	{
		glm::vec4 fill;
		ax::ShapeOutline outline;
		float z;
		bool screenSpace;
		glm::vec4 clipRect;
	};

	// A full turn of `segments` from angle 0 at unit radius, computed as append_arc does, cached by segment count.
	const std::vector<glm::vec2>& unit_circle(State& state, std::uint32_t segments)
	{
		auto& points{ state.unitCircles[segments] };
		if (points.empty())
		{
			const float sweep{ 2.0f * s_pi };
			points.reserve(segments + 1);
			for (std::uint32_t i = 0; i <= segments; ++i)
			{
				const float a{ 0.0f + sweep * static_cast<float>(i) / static_cast<float>(segments) };
				points.push_back(glm::vec2{ std::cos(a), std::sin(a) });
			}
		}
		return points;
	}

	// A closed ellipse's boundary (no repeated end point), from the cached unit circle where the count allows.
	void append_ellipse(State& state, Loop& loop, glm::vec2 radii, std::uint32_t segments)
	{
		if (segments > s_max_circle_segments)
		{
			append_arc(loop, {}, radii, 0.0f, 2.0f * s_pi, segments);
			loop.pop_back();
			return;
		}
		const auto& circle{ unit_circle(state, segments) };
		for (std::uint32_t i = 0; i < segments; ++i)
			loop.push_back(glm::vec2{} + circle[i] * radii);
	}

	// A disk's inner and outer radius, whichever way round it was given.
	std::pair<float, float> disk_radii(const ax::Disk& disk)
	{
		const float a{ std::abs(disk.innerRadius) }, b{ std::abs(disk.outerRadius) };
		return { std::min(a, b), std::max(a, b) };
	}

	// A circle of `segments` points (no repeated end) at `radius` about the disk's centre, turned and placed with it.
	void disk_circle(Loop& loop, const ax::Disk& disk, float radius, std::uint32_t segments)
	{
		loop.clear();
		for (std::uint32_t i = 0; i < segments; ++i)
		{
			const float a{ 2.0f * s_pi * static_cast<float>(i) / static_cast<float>(segments) };
			loop.push_back(glm::vec2{ std::cos(a), std::sin(a) } * radius);
		}
		transform_loop(loop, disk.position, disk.rotation);
	}

	// Builds the boundary of a shape in final (rotated, positioned) pixel coordinates.
	struct LoopBuilder
	{
		float pixelScale;
		Loop& loop;
		State& state;

		void operator()(const ax::Circle& s) const
		{
			const auto segments{ s.segments > 0 ? std::max(3u, s.segments) : full_circle_segments(s.radius * pixelScale) };
			append_ellipse(state, loop, glm::vec2{ s.radius }, segments);
			transform_loop(loop, s.position, s.rotation);
		}

		void operator()(const ax::Ellipse& s) const
		{
			const float radius{ std::max(std::abs(s.radii.x), std::abs(s.radii.y)) };
			const auto segments{ s.segments > 0 ? std::max(3u, s.segments) : full_circle_segments(radius * pixelScale) };
			append_ellipse(state, loop, s.radii, segments);
			transform_loop(loop, s.position, s.rotation);
		}

		// A slice: along the outer edge, back along the inner one (or to the centre); a whole disk: its circle. A ring
		// (disk_is_ring) gives its outer circle here and is drawn by emit_disk_ring.
		void operator()(const ax::Disk& s) const
		{
			const auto [inner, outer] = disk_radii(s);
			const float sweep{ ax::disk_sweep(s) };
			const float start{ ax::disk_start(s) };
			const auto full{ s.segments > 0 ? std::max(3u, s.segments) : full_circle_segments(outer * pixelScale) };
			if (sweep >= 2.0f * s_pi)
			{
				append_ellipse(state, loop, glm::vec2{ outer }, full);
			}
			else
			{
				const auto segments{ std::max(1u, static_cast<std::uint32_t>(std::ceil(static_cast<float>(full) * sweep / (2.0f * s_pi)))) };
				append_arc(loop, {}, glm::vec2{ outer }, start, sweep, segments);
				if (inner > 0.0f)
					append_arc(loop, {}, glm::vec2{ inner }, start + sweep, -sweep, segments);
				else
					loop.push_back({});
			}
			transform_loop(loop, s.position, s.rotation);
		}

		void operator()(const ax::Rectangle& s) const
		{
			const glm::vec2 half{ glm::abs(s.size) * 0.5f };
			const float r{ std::clamp(s.cornerRadius, 0.0f, std::min(half.x, half.y)) };
			if (r <= 0.0f)
			{
				loop.insert(loop.end(), { { half.x, half.y }, { -half.x, half.y }, { -half.x, -half.y }, { half.x, -half.y } });
			}
			else
			{
				const auto segments{ arc_segments(s.segments, r, pixelScale, 0.25f) };
				const glm::vec2 inner{ half - glm::vec2{ r } };
				append_arc(loop, { inner.x, inner.y }, glm::vec2{ r }, 0.0f, s_pi * 0.5f, segments);
				append_arc(loop, { -inner.x, inner.y }, glm::vec2{ r }, s_pi * 0.5f, s_pi * 0.5f, segments);
				append_arc(loop, { -inner.x, -inner.y }, glm::vec2{ r }, s_pi, s_pi * 0.5f, segments);
				append_arc(loop, { inner.x, -inner.y }, glm::vec2{ r }, s_pi * 1.5f, s_pi * 0.5f, segments);
			}
			transform_loop(loop, s.position + s.size * 0.5f, s.rotation);
		}

		void operator()(const ax::Triangle& s) const
		{
			for (const auto& p : s.points)
				loop.push_back(p * s.scale);
			transform_loop(loop, s.position, s.rotation);
		}

		void operator()(const ax::Polygon& s) const
		{
			for (const auto& p : s.points)
				loop.push_back(p * s.scale);
			transform_loop(loop, s.position, s.rotation);
		}

		void operator()(const ax::Line& s) const
		{
			const float h{ std::abs(s.thickness) * 0.5f };
			if (h <= 0.0f)
				return;

			const glm::vec2 mid{ (s.start + s.end) * 0.5f };
			const glm::vec2 a{ s.start - mid };
			const glm::vec2 b{ s.end - mid };
			const float length{ glm::length(b - a) };
			const glm::vec2 d{ length > 1e-6f ? (b - a) / length : glm::vec2{ 1.0f, 0.0f } };
			const glm::vec2 n{ -d.y, d.x };

			switch (s.cap)
			{
			case ax::LineCap::Butt:
				loop.insert(loop.end(), { a + n * h, a - n * h, b - n * h, b + n * h });
				break;
			case ax::LineCap::Square:
				loop.insert(loop.end(), { a - d * h + n * h, a - d * h - n * h, b + d * h - n * h, b + d * h + n * h });
				break;
			case ax::LineCap::Round:
			{
				const auto segments{ arc_segments(s.segments, h, pixelScale, 0.5f) };
				const float base{ std::atan2(n.y, n.x) };
				// Cap around b sweeps from -n through +d to +n, cap around a from +n through -d to -n.
				append_arc(loop, b, glm::vec2{ h }, base + s_pi, s_pi, segments);
				append_arc(loop, a, glm::vec2{ h }, base, s_pi, segments);
				break;
			}
			}
			transform_loop(loop, mid, s.rotation);
		}
	};

	ShapeParams params_of(const ax::Shape& shape)
	{
		return std::visit([](const auto& s) { return ShapeParams{ s.fill, s.outline, s.z, s.screenSpace, s.clipRect }; }, shape);
	}

	void begin_element(Mesh& mesh)
	{
		mesh.elements.push_back({
			static_cast<std::uint32_t>(mesh.vertices.size()), 0,
			static_cast<std::uint32_t>(mesh.indices.size()), 0 });
	}

	void end_element(Mesh& mesh)
	{
		auto& e{ mesh.elements.back() };
		e.vertexCount = static_cast<std::uint32_t>(mesh.vertices.size()) - e.firstVertex;
		e.indexCount = static_cast<std::uint32_t>(mesh.indices.size()) - e.firstIndex;
	}

	// Where a shape's own coordinates sit: its pivot and turn (see ShapeSurface).
	struct Frame
	{
		glm::vec2 pivot{};
		float c{ 1.0f }, s{ 0.0f };
		glm::vec2 local(const glm::vec2& p) const
		{
			const auto d{ p - pivot };
			return { d.x * c + d.y * s, -d.x * s + d.y * c };
		}
	};

	Frame frame_of(const ax::Shape& shape)
	{
		const auto [pivot, rotation] = std::visit([](const auto& s) -> std::pair<glm::vec2, float>
		{
			using T = std::decay_t<decltype(s)>;
			if constexpr (std::is_same_v<T, ax::Rectangle>)
				return { s.position + s.size * 0.5f, s.rotation };
			else if constexpr (std::is_same_v<T, ax::Line>)
				return { (s.start + s.end) * 0.5f, s.rotation };
			else
				return { s.position, s.rotation };
		}, shape);
		return { pivot, std::cos(rotation), std::sin(rotation) };
	}

	// The vertices' surface: which entry, and the frame their local coordinates are in.
	struct VertexSurface
	{
		std::uint32_t index{ s_no_surface };
		Frame frame{};
	};

	void append_vertices(Mesh& mesh, const Loop& loop, const ShapeParams& p, std::uint32_t colour, const VertexSurface& surface = {})
	{
		for (const auto& pos : loop)
			mesh.vertices.push_back({ pos, p.z, p.screenSpace ? 1u : 0u, colour, p.clipRect,
				surface.index == s_no_surface ? glm::vec2{} : surface.frame.local(pos), surface.index });
	}

	void emit_fill(Mesh& mesh, const Loop& loop, const std::vector<std::uint32_t>& triangles, const ShapeParams& p, std::uint32_t colour,
		const VertexSurface& surface = {})
	{
		begin_element(mesh);
		const auto base{ static_cast<std::uint32_t>(mesh.vertices.size()) };
		append_vertices(mesh, loop, p, colour, surface);
		for (const auto idx : triangles)
			mesh.indices.push_back(base + idx);
		end_element(mesh);
	}

	// The band between two loops of as many points (an outline, unless `outline` is false: a ring's fill).
	void emit_ring(Mesh& mesh, const Loop& outer, const Loop& inner, const ShapeParams& p, std::uint32_t colour,
		const VertexSurface& surface = {}, bool outline = true)
	{
		begin_element(mesh);
		const auto base{ static_cast<std::uint32_t>(mesh.vertices.size()) };
		const auto count{ static_cast<std::uint32_t>(outer.size()) };
		auto ring{ surface };
		if (outline && ring.index != s_no_surface)
			ring.index |= s_outline_flag;
		append_vertices(mesh, outer, p, colour, ring);
		append_vertices(mesh, inner, p, colour, ring);
		for (std::uint32_t i = 0; i < count; ++i)
		{
			const auto j{ (i + 1) % count };
			const auto o0{ base + i }, o1{ base + j }, i0{ base + count + i }, i1{ base + count + j };
			mesh.indices.insert(mesh.indices.end(), { o0, o1, i1, o0, i1, i0 });
		}
		end_element(mesh);
	}

	Mesh& mesh_for(State& state, std::uint32_t colour)
	{
		return alpha_of(colour) == 255 ? state.opaque : state.translucent;
	}

	// The step of the zoom an edge band's width is worked out at (see s_fringe_zoom_steps).
	std::int32_t fringe_step(float pixelScale)
	{
		return static_cast<std::int32_t>(std::lround(std::log2(pixelScale) * s_fringe_zoom_steps));
	}

	// An edge band's width in shape units at this many pixels per unit.
	float fringe_width(float pixelScale)
	{
		return s_fringe_pixels / std::exp2(static_cast<float>(fringe_step(pixelScale)) / s_fringe_zoom_steps);
	}

	// The edge band along `loop` (positive winding): `width` wide outside it, or inside it when `inwards` (round a hole),
	// fading from s_fringe_alpha of the colour's alpha at the edge to clear.
	void emit_fringe(Mesh& mesh, Loop& outside, const Loop& loop, float width, bool inwards, const ShapeParams& p, std::uint32_t colour,
		const VertexSurface& surface)
	{
		const auto edgeAlpha{ static_cast<std::uint32_t>(static_cast<float>(alpha_of(colour)) * s_fringe_alpha + 0.5f) };
		const auto count{ loop.size() };
		if (edgeAlpha == 0 || count < 3)
			return;
		const float distance{ inwards ? width : -width };
		outside.resize(count);
		for (std::size_t i = 0; i < count; ++i)
		{
			const auto& prev{ loop[(i + count - 1) % count] };
			const auto& cur{ loop[i] };
			const auto& next{ loop[(i + 1) % count] };
			const auto d0{ glm::normalize(cur - prev) };
			const auto d1{ glm::normalize(next - cur) };
			const glm::vec2 n0{ -d0.y, d0.x };
			const glm::vec2 n1{ -d1.y, d1.x };
			auto miter{ n0 + n1 };
			const float len{ glm::length(miter) };
			miter = len > 1e-4f ? miter / len : n0;
			// Sharp corners reach at most twice as far, rather than spiking out.
			const float denom{ std::max(glm::dot(miter, n0), 0.5f) };
			outside[i] = cur + miter * (distance / denom);
		}
		begin_element(mesh);
		const auto base{ static_cast<std::uint32_t>(mesh.vertices.size()) };
		const auto rgb{ colour & 0x00FFFFFFu };
		append_vertices(mesh, loop, p, rgb | (edgeAlpha << 24), surface);
		append_vertices(mesh, outside, p, rgb, surface);
		const auto n{ static_cast<std::uint32_t>(count) };
		for (std::uint32_t i = 0; i < n; ++i)
		{
			const auto j{ (i + 1) % n };
			const auto e0{ base + i }, e1{ base + j }, f0{ base + n + i }, f1{ base + n + j };
			mesh.indices.insert(mesh.indices.end(), { e0, e1, f1, e0, f1, f0 });
		}
		end_element(mesh);
	}

	// A rectangle whose fill blends between its four corner colours: the vertices carry them and the rasteriser
	// interpolates.
	void emit_gradient(State& state, const ax::Rectangle& rectangle, const ShapeParams& params)
	{
		const auto& colours{ *rectangle.cornerColours };
		const glm::vec2 size{ glm::abs(rectangle.size) };
		if (size.x <= 0.0f || size.y <= 0.0f)
			return;
		const auto centre{ rectangle.position + rectangle.size * 0.5f };
		const float c{ std::cos(rectangle.rotation) }, s{ std::sin(rectangle.rotation) };
		bool translucent{};
		for (const auto& colour : colours)
			translucent = translucent || alpha_of(pack_colour(colour)) != 255;
		auto& mesh{ translucent ? state.translucent : state.opaque };
		begin_element(mesh);
		const auto base{ static_cast<std::uint32_t>(mesh.vertices.size()) };
		// Corners in the order of the loop (right/bottom first, then left/bottom, left/top, right/top).
		for (const glm::vec2 corner : { glm::vec2{ 0.5f, 0.5f }, glm::vec2{ -0.5f, 0.5f }, glm::vec2{ -0.5f, -0.5f }, glm::vec2{ 0.5f, -0.5f } })
		{
			const auto u{ corner.x + 0.5f }, v{ corner.y + 0.5f };
			const auto colour{ (colours[0] * (1.0f - u) + colours[1] * u) * (1.0f - v)
				+ (colours[2] * (1.0f - u) + colours[3] * u) * v };
			const auto local{ corner * size };
			const glm::vec2 position{ centre.x + local.x * c - local.y * s, centre.y + local.x * s + local.y * c };
			mesh.vertices.push_back({ position, params.z, params.screenSpace ? 1u : 0u, pack_colour(colour), params.clipRect,
				glm::vec2{}, s_no_surface });
		}
		mesh.indices.insert(mesh.indices.end(), { base, base + 1, base + 2, base, base + 2, base + 3 });
		end_element(mesh);
	}

	// Adds the shape's surface to the draw's: its paint, height and the geometry its edge distance is measured from.
	std::uint32_t add_surface(State& state, const ax::Shape& shape, const ax::ShapeSurface& surface, const Frame& frame,
		const Loop& outer)
	{
		SurfaceGpu gpu{};
		gpu.paint = static_cast<std::uint32_t>(surface.paint);
		gpu.pattern = surface.pattern;
		gpu.stopCount = std::clamp<std::uint32_t>(surface.stopCount, 1, 4);
		for (std::size_t i{}; i < 4; ++i)
			gpu.colours[i] = surface.colours[i];
		// A pattern has no stops: it keeps its ramp there.
		gpu.stops = surface.paint == ax::ShapeSurface::Paint::Pattern
			? glm::vec4{ surface.ramp, 0.0f, 0.0f }
			: glm::vec4{ surface.stops[0], surface.stops[1], surface.stops[2], surface.stops[3] };
		gpu.gradient = { surface.from, surface.to };
		gpu.patternSettings = { surface.scale, surface.rotation, surface.seed, surface.contrast };
		gpu.values = surface.values;
		gpu.relief = { surface.height, std::max(surface.bevel, 0.0f), static_cast<float>(surface.profile),
			static_cast<float>(surface.blend) };
		gpu.relief2 = { surface.bump, surface.roughness, surface.emissive, surface.radius };
		glm::vec2 low{ std::numeric_limits<float>::max() }, high{ std::numeric_limits<float>::lowest() };
		for (const auto& point : outer)
		{
			const auto local{ frame.local(point) };
			low = glm::min(low, local);
			high = glm::max(high, local);
		}
		gpu.frame = { low, high - low };
		gpu.extra = { std::max(surface.unit, 1e-6f), 0.0f, 0.0f, 0.0f };
		std::visit([&gpu, &state](const auto& s)
		{
			using T = std::decay_t<decltype(s)>;
			if constexpr (std::is_same_v<T, ax::Rectangle>)
			{
				const glm::vec2 half{ glm::abs(s.size) * 0.5f };
				gpu.geometryKind = 1;
				gpu.geometry = { half, std::clamp(s.cornerRadius, 0.0f, std::min(half.x, half.y)), 0.0f };
			}
			else if constexpr (std::is_same_v<T, ax::Circle>)
			{
				gpu.geometryKind = 2;
				gpu.geometry = { std::abs(s.radius), std::abs(s.radius), 0.0f, 0.0f };
			}
			else if constexpr (std::is_same_v<T, ax::Ellipse>)
			{
				gpu.geometryKind = 2;
				gpu.geometry = { glm::abs(s.radii), 0.0f, 0.0f };
			}
			else if constexpr (std::is_same_v<T, ax::Disk>)
			{
				const auto [inner, outer] = disk_radii(s);
				gpu.geometryKind = 5;
				gpu.geometry = { inner, outer, ax::disk_start(s), ax::disk_sweep(s) };
			}
			else if constexpr (std::is_same_v<T, ax::Line>)
			{
				const auto mid{ (s.start + s.end) * 0.5f };
				gpu.geometryKind = 3;
				gpu.geometry = { s.start - mid, s.end - mid };
				gpu.extra.w = std::abs(s.thickness) * 0.5f;
			}
			else
			{
				gpu.geometryKind = 4;
				gpu.extra.y = static_cast<float>(state.surfacePoints.size());
				gpu.extra.z = static_cast<float>(s.points.size());
				for (const auto& point : s.points)
					state.surfacePoints.push_back(point * s.scale);
			}
		}, shape);
		state.surfaces.push_back(gpu);
		return static_cast<std::uint32_t>(state.surfaces.size() - 1);
	}

	// Whether any colour the surface paints is translucent.
	bool surface_translucent(const ax::ShapeSurface& surface)
	{
		const auto count{ surface.paint == ax::ShapeSurface::Paint::Pattern ? 2u
			: std::clamp<std::uint32_t>(surface.stopCount, 1, 4) };
		for (std::uint32_t i{}; i < count; ++i)
			if (surface.colours[i].a < 1.0f)
				return true;
		return false;
	}

	void tessellate_shape(State& state, const ax::Shape& shape)
	{
		const auto params{ params_of(shape) };
		const float pixelScale{ params.screenSpace ? 1.0f : std::max(state.view.zoom, 1e-3f) };
		const auto* surface{ state.keepSurfaces ? ax::shape_surface(shape) : nullptr };
		const bool height{ state.output == Output::Height };
		if (height && (!surface || !surface->raised()))
			return;

		state.outer.clear();
		std::visit(LoopBuilder{ pixelScale, state.outer, state }, shape);
		if (!normalise_loop(state.outer))
			return;

		const auto fillColour{ pack_colour(params.fill) };
		const auto outlineColour{ pack_colour(params.outline.colour) };
		const bool hasOutline{ params.outline.thickness > 0.0f && alpha_of(outlineColour) > 0 };
		const bool convex{ is_convex(state.outer) };

		// A painted shape (or any raised one, drawing height) carries its surface; others draw as they always have.
		VertexSurface vertexSurface{};
		bool painted{};
		if (surface && (height || surface->paint != ax::ShapeSurface::Paint::Fill))
		{
			vertexSurface.frame = frame_of(shape);
			vertexSurface.index = add_surface(state, shape, *surface, vertexSurface.frame, state.outer);
			painted = !height && surface->paint != ax::ShapeSurface::Paint::Fill;
		}
		const auto meshFor = [&](std::uint32_t colour, bool fill) -> Mesh&
		{
			if (height)
				return state.height;
			if (fill && painted)
				return surface_translucent(*surface) ? state.translucent : state.opaque;
			return mesh_for(state, colour);
		};
		// A painted fill is drawn even where its own fill colour is clear (the paint gives the colour), and so is any
		// raised shape's when drawing height (its geometry gives the coverage).
		const bool fillVisible{ alpha_of(fillColour) > 0 || painted || height };
		// The edge band along a loop (set_edge_smoothing), always blended: a painted fill's fades its paint out, an
		// outline's keeps the outline colour.
		const float fringe{ s_edge_smoothing && !height ? fringe_width(pixelScale) : 0.0f };
		const auto edge = [&](const Loop& loop, bool inwards, std::uint32_t colour, bool fill)
		{
			if (fringe <= 0.0f)
				return;
			auto band{ vertexSurface };
			if (band.index != s_no_surface)
			{
				if (fill && painted)
				{
					band.index |= s_fringe_flag;
					colour = 0xFFFFFFFFu;
				}
				else
					band.index |= s_outline_flag;
			}
			emit_fringe(state.translucent, state.fringe, loop, fringe, inwards, params, colour, band);
		};

		// A ring has two edges, so it is drawn as bands: its fill between the outline's band round the outside and the
		// one round its hole.
		if (const auto* disk{ std::get_if<ax::Disk>(&shape) }; disk && ax::disk_is_ring(*disk))
		{
			const auto [inner, outer] = disk_radii(*disk);
			const auto segments{ disk->segments > 0 ? std::max(3u, disk->segments) : full_circle_segments(outer * pixelScale) };
			const float thickness{ hasOutline ? std::min(params.outline.thickness, (outer - inner) * 0.5f) : 0.0f };
			disk_circle(state.outer, *disk, outer - thickness, segments);
			disk_circle(state.inner, *disk, inner + thickness, segments);
			if (fillVisible && outer - inner > 2.0f * thickness)
				emit_ring(meshFor(fillColour, true), state.outer, state.inner, params, fillColour, vertexSurface, false);
			if (thickness > 0.0f)
			{
				disk_circle(state.innerFill, *disk, outer, segments);
				emit_ring(meshFor(outlineColour, false), state.innerFill, state.outer, params, outlineColour, vertexSurface);
				edge(state.innerFill, false, outlineColour, false);
				disk_circle(state.innerFill, *disk, inner, segments);
				emit_ring(meshFor(outlineColour, false), state.inner, state.innerFill, params, outlineColour, vertexSurface);
				edge(state.innerFill, true, outlineColour, false);
			}
			else if (fillVisible)
			{
				edge(state.outer, false, fillColour, true);
				edge(state.inner, true, fillColour, true);
			}
			return;
		}

		if (!hasOutline)
		{
			if (const auto* rectangle{ std::get_if<ax::Rectangle>(&shape) };
				!height && !painted && rectangle && rectangle->cornerColours && rectangle->cornerRadius <= 0.0f)
			{
				emit_gradient(state, *rectangle, params);
				return;
			}
			if (!fillVisible)
				return;
			triangulate(state.outer, convex, state.triangulation);
			emit_fill(meshFor(fillColour, true), state.outer, state.triangulation, params, fillColour, vertexSurface);
			edge(state.outer, false, fillColour, true);
			return;
		}

		// The fill goes inside the outline: where inset_loop puts it, or for a convex shape whose outline is thicker
		// than inset_loop can follow (its corners would cross over), what clamp_inset leaves. Only an outline that
		// covers the whole shape draws it all in the outline colour.
		const Loop* fillLoop{ &state.inner };
		if (!inset_loop(state.outer, params.outline.thickness, state.inner))
		{
			if (!convex || !clamp_inset(state.outer, params.outline.thickness, state.inner, state.innerFill))
			{
				// The outline covers it: drawn in the outline colour, but still standing up with the shape.
				auto covering{ vertexSurface };
				if (covering.index != s_no_surface)
					covering.index |= s_outline_flag;
				triangulate(state.outer, convex, state.triangulation);
				emit_fill(meshFor(outlineColour, false), state.outer, state.triangulation, params, outlineColour, covering);
				edge(state.outer, false, outlineColour, false);
				return;
			}
			fillLoop = &state.innerFill;
		}

		if (fillVisible)
		{
			triangulate(*fillLoop, convex, state.triangulation);
			emit_fill(meshFor(fillColour, true), *fillLoop, state.triangulation, params, fillColour, vertexSurface);
		}
		emit_ring(meshFor(outlineColour, false), state.outer, state.inner, params, outlineColour, vertexSurface);
		edge(state.outer, false, outlineColour, false);
	}

	// Builds a plain shape's cache key into state.key: everything its tessellation depends on but where it is, how it
	// is turned, its z and its clip. Curves keep the segment count they are drawn with, so they still match at another
	// zoom when that comes out the same.
	void build_cache_key(State& state, const ax::Shape& shape, const ShapeParams& params, float pixelScale)
	{
		auto& key{ state.key };
		key.clear();
		const auto put = [&key](float value) { key.push_back(std::bit_cast<std::uint32_t>(value)); };
		const auto put2 = [&put](glm::vec2 value) { put(value.x); put(value.y); };
		key.push_back(static_cast<std::uint32_t>(shape.index()));
		key.push_back(pack_colour(params.fill));
		key.push_back(pack_colour(params.outline.colour));
		put(params.outline.thickness);
		// The edge band's width depends on the zoom.
		key.push_back(s_edge_smoothing ? 0x80000000u ^ static_cast<std::uint32_t>(fringe_step(pixelScale)) : 0u);
		std::visit([&](const auto& s)
		{
			using T = std::decay_t<decltype(s)>;
			if constexpr (std::is_same_v<T, ax::Circle>)
			{
				put(s.radius);
				key.push_back(s.segments > 0 ? std::max(3u, s.segments) : full_circle_segments(s.radius * pixelScale));
			}
			else if constexpr (std::is_same_v<T, ax::Ellipse>)
			{
				put2(s.radii);
				const float radius{ std::max(std::abs(s.radii.x), std::abs(s.radii.y)) };
				key.push_back(s.segments > 0 ? std::max(3u, s.segments) : full_circle_segments(radius * pixelScale));
			}
			else if constexpr (std::is_same_v<T, ax::Disk>)
			{
				put(s.innerRadius); put(s.outerRadius); put(s.startAngle); put(s.endAngle);
				const auto outer{ disk_radii(s).second };
				key.push_back(s.segments > 0 ? std::max(3u, s.segments) : full_circle_segments(outer * pixelScale));
			}
			else if constexpr (std::is_same_v<T, ax::Rectangle>)
			{
				put2(s.size); put(s.cornerRadius);
				const glm::vec2 half{ glm::abs(s.size) * 0.5f };
				const float r{ std::clamp(s.cornerRadius, 0.0f, std::min(half.x, half.y)) };
				key.push_back(r > 0.0f ? arc_segments(s.segments, r, pixelScale, 0.25f) : 0u);
			}
			else if constexpr (std::is_same_v<T, ax::Triangle>)
			{
				put2(s.scale);
				for (const auto& point : s.points) put2(point);
			}
			else if constexpr (std::is_same_v<T, ax::Line>)
			{
				put2(s.end - s.start); put(s.thickness);
				key.push_back(static_cast<std::uint32_t>(s.cap));
				key.push_back(s.cap == ax::LineCap::Round ? arc_segments(s.segments, std::abs(s.thickness) * 0.5f, pixelScale, 0.5f) : 0u);
			}
			else if constexpr (std::is_same_v<T, ax::Polygon>)
			{
				put2(s.scale);
				key.push_back(static_cast<std::uint32_t>(s.points.size()));
				for (const auto& point : s.points) put2(point);
			}
		}, shape);
	}

	std::uint64_t hash_key(const std::vector<std::uint32_t>& key)
	{
		std::uint64_t hash{ 14695981039346656037ull };
		for (const auto word : key)
			hash = (hash ^ word) * 1099511628211ull;
		return hash ^ (hash >> 29);
	}

	// Where a shape's own frame sits (its pivot and turn), and the same shape moved there from the origin, unturned.
	std::pair<glm::vec2, float> placement(const ax::Shape& shape)
	{
		return std::visit([](const auto& s) -> std::pair<glm::vec2, float>
		{
			using T = std::decay_t<decltype(s)>;
			if constexpr (std::is_same_v<T, ax::Rectangle>)
				return { s.position + s.size * 0.5f, s.rotation };
			else if constexpr (std::is_same_v<T, ax::Line>)
				return { (s.start + s.end) * 0.5f, s.rotation };
			else
				return { s.position, s.rotation };
		}, shape);
	}

	ax::Shape unplaced(const ax::Shape& shape, glm::vec2 pivot)
	{
		auto local{ shape };
		std::visit([pivot](auto& s)
		{
			using T = std::decay_t<decltype(s)>;
			if constexpr (std::is_same_v<T, ax::Line>)
			{
				s.start -= pivot;
				s.end -= pivot;
			}
			else
				s.position -= pivot;
			s.rotation = 0.0f;
		}, local);
		return local;
	}

	struct MeshMark
	{
		std::size_t vertices, indices, elements;
	};

	MeshMark mark(const Mesh& mesh) { return { mesh.vertices.size(), mesh.indices.size(), mesh.elements.size() }; }

	// Copies what was added to `mesh` since `from` into `cached`, relative to its own start.
	void keep_tail(const Mesh& mesh, const MeshMark& from, Mesh& cached)
	{
		cached.clear();
		const auto baseVertex{ static_cast<std::uint32_t>(from.vertices) };
		const auto baseIndex{ static_cast<std::uint32_t>(from.indices) };
		cached.vertices.assign(mesh.vertices.begin() + static_cast<std::ptrdiff_t>(from.vertices), mesh.vertices.end());
		cached.indices.reserve(mesh.indices.size() - from.indices);
		for (std::size_t i{ from.indices }; i < mesh.indices.size(); ++i)
			cached.indices.push_back(mesh.indices[i] - baseVertex);
		for (std::size_t i{ from.elements }; i < mesh.elements.size(); ++i)
		{
			auto element{ mesh.elements[i] };
			element.firstVertex -= baseVertex;
			element.firstIndex -= baseIndex;
			cached.elements.push_back(element);
		}
	}

	struct Placer
	{
		glm::vec2 pivot;
		float rotation;
		float c{ std::cos(rotation) }, s{ std::sin(rotation) };
		// As transform_loop moves a loop.
		glm::vec2 operator()(glm::vec2 p) const { return rotation == 0.0f ? p + pivot : pivot + rotate(p, c, s); }
	};

	// Moves the vertices added to `mesh` since `from` into place.
	void place_tail(Mesh& mesh, const MeshMark& from, const Placer& placer)
	{
		for (std::size_t i{ from.vertices }; i < mesh.vertices.size(); ++i)
			mesh.vertices[i].pos = placer(mesh.vertices[i].pos);
	}

	// Appends a cached tessellation, moved into place with this shape's z and clip.
	void append_cached(Mesh& mesh, const Mesh& cached, const ShapeParams& params, const Placer& placer)
	{
		if (cached.elements.empty())
			return;
		const auto baseVertex{ static_cast<std::uint32_t>(mesh.vertices.size()) };
		const auto baseIndex{ static_cast<std::uint32_t>(mesh.indices.size()) };
		for (auto element : cached.elements)
		{
			element.firstVertex += baseVertex;
			element.firstIndex += baseIndex;
			mesh.elements.push_back(element);
		}
		const auto screenSpace{ params.screenSpace ? 1u : 0u };
		for (const auto& vertex : cached.vertices)
			mesh.vertices.push_back({ placer(vertex.pos), params.z, screenSpace, vertex.colour, params.clipRect, glm::vec2{},
				s_no_surface });
		for (const auto index : cached.indices)
			mesh.indices.push_back(index + baseVertex);
	}

	// Whether a shape takes long enough to tessellate that copying it from the cache is quicker: an outline (its band is
	// inset from the edge), many points to triangulate or a finely divided curve. Small plain shapes are quicker made
	// again than looked up.
	bool worth_caching(const ax::Shape& shape, float pixelScale)
	{
		return std::visit([pixelScale](const auto& s)
		{
			using T = std::decay_t<decltype(s)>;
			if (s.outline.thickness > 0.0f && s.outline.colour.a > 0.0f)
				return true;
			if constexpr (std::is_same_v<T, ax::Circle>)
				return (s.segments > 0 ? s.segments : full_circle_segments(s.radius * pixelScale)) >= s_cache_min_segments;
			else if constexpr (std::is_same_v<T, ax::Ellipse>)
				return (s.segments > 0 ? s.segments
					: full_circle_segments(std::max(std::abs(s.radii.x), std::abs(s.radii.y)) * pixelScale)) >= s_cache_min_segments;
			else if constexpr (std::is_same_v<T, ax::Disk>)
				return ax::disk_is_ring(s)
					|| (s.segments > 0 ? s.segments : full_circle_segments(disk_radii(s).second * pixelScale)) >= s_cache_min_segments;
			else if constexpr (std::is_same_v<T, ax::Rectangle>)
				return s.cornerRadius > 0.0f;
			else if constexpr (std::is_same_v<T, ax::Line>)
				return s.cap == ax::LineCap::Round;
			else if constexpr (std::is_same_v<T, ax::Polygon>)
				return s.points.size() >= s_cache_min_points;
			else
				return false;
		}, shape);
	}

	// Tessellates a shape, through the cache when it is a plain one (no surface, no corner colours, drawing colour):
	// the first sightings tessellate it as usual, the third into the cache, and later ones copy it from there. Only a
	// shape its seen slot marks as cached is looked up in the cache, so shapes that change every frame stay cheap.
	void tessellate(State& state, const ax::Shape& shape)
	{
		const auto* rectangle{ std::get_if<ax::Rectangle>(&shape) };
		if (state.output != Output::Colour || (state.keepSurfaces && ax::shape_surface(shape))
			|| (rectangle && rectangle->cornerColours))
		{
			tessellate_shape(state, shape);
			return;
		}
		const auto params{ params_of(shape) };
		const float pixelScale{ params.screenSpace ? 1.0f : std::max(state.view.zoom, 1e-3f) };
		if (!worth_caching(shape, pixelScale))
		{
			tessellate_shape(state, shape);
			return;
		}
		build_cache_key(state, shape, params, pixelScale);
		const auto hash{ hash_key(state.key) };
		const auto tag{ hash & ~s_seen_mask };
		auto& slot{ state.seen[hash & (s_seen_slots - 1)] };
		if (slot == (tag | s_cached_bit))
		{
			const auto found{ state.cache.find(hash) };
			if (found != state.cache.end() && found->second.key == state.key)
			{
				auto& cached{ found->second };
				cached.lastUsed = state.frame;
				++cached.hits;
				const auto [pivot, rotation] = placement(shape);
				const Placer placer{ pivot, rotation };
				append_cached(state.opaque, cached.opaque, params, placer);
				append_cached(state.translucent, cached.translucent, params, placer);
				return;
			}
			tessellate_shape(state, shape);
			return;
		}
		if ((slot & ~s_seen_mask) != tag || (slot & s_seen_mask) != s_seen_twice
			|| state.cache.size() >= s_cache_limit || state.promotions >= s_promotions_per_frame)
		{
			slot = (slot & ~s_seen_mask) == tag && (slot & s_seen_mask) == s_seen_once ? tag | s_seen_twice
				: (slot & ~s_seen_mask) == tag ? slot : tag | s_seen_once;
			tessellate_shape(state, shape);
			return;
		}
		// Seen twice before: tessellated about its pivot into the cache, then moved into place.
		++state.promotions;
		slot = tag | s_cached_bit;
		const auto [pivot, rotation] = placement(shape);
		const Placer placer{ pivot, rotation };
		auto& cached{ state.cache[hash] };
		cached.key = state.key;
		cached.lastUsed = state.frame;
		cached.hits = 0;
		const auto opaqueFrom{ mark(state.opaque) }, translucentFrom{ mark(state.translucent) };
		tessellate_shape(state, unplaced(shape, pivot));
		keep_tail(state.opaque, opaqueFrom, cached.opaque);
		keep_tail(state.translucent, translucentFrom, cached.translucent);
		place_tail(state.opaque, opaqueFrom, placer);
		place_tail(state.translucent, translucentFrom, placer);
	}

	// Returns the offset in the arena that has room for size bytes.
	std::uint64_t allocate(State& state, std::uint64_t size)
	{
		if (state.arena == nullptr || state.arenaOffset + size > state.arenaCapacity)
		{
			// The previous buffer stays alive for as long as already-recorded commands reference it.
			auto capacity{ std::max(state.arenaCapacity * 2, s_initial_arena_size) };
			while (capacity < size)
				capacity *= 2;
			capacity = std::max(std::min(capacity, state.maxChunkSize), size);

			wgpu::BufferDescriptor desc{};
			desc.label = "ShapeArena";
			desc.size = capacity;
			desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Vertex | wgpu::BufferUsage::Index;
			state.arena = ax::gpu::create_buffer(state.device, desc, "Shapes");
			state.arenaCapacity = capacity;
			state.arenaOffset = 0;
		}

		const auto offset{ state.arenaOffset };
		state.arenaOffset += size;
		return offset;
	}

	void draw_chunk(State& state, wgpu::RenderPassEncoder& pass, const Mesh& mesh, std::size_t firstElement, std::size_t endElement)
	{
		const auto& first{ mesh.elements[firstElement] };
		const auto& last{ mesh.elements[endElement - 1] };
		const auto vertexCount{ last.firstVertex + last.vertexCount - first.firstVertex };
		const auto indexCount{ last.firstIndex + last.indexCount - first.firstIndex };
		const std::uint64_t vertexBytes{ vertexCount * sizeof(ShapeVertex) };
		const std::uint64_t indexBytes{ indexCount * sizeof(std::uint32_t) };

		const auto offset{ allocate(state, vertexBytes + indexBytes) };
		state.queue.WriteBuffer(state.arena, offset, mesh.vertices.data() + first.firstVertex, vertexBytes);

		const std::uint32_t* indices{ mesh.indices.data() + first.firstIndex };
		if (first.firstVertex != 0)
		{
			state.rebased.assign(indices, indices + indexCount);
			for (auto& i : state.rebased)
				i -= first.firstVertex;
			indices = state.rebased.data();
		}
		state.queue.WriteBuffer(state.arena, offset + vertexBytes, indices, indexBytes);

		pass.SetVertexBuffer(0, state.arena, offset, vertexBytes);
		pass.SetIndexBuffer(state.arena, wgpu::IndexFormat::Uint32, offset + vertexBytes, indexBytes);
		pass.DrawIndexed(indexCount);

		state.stats.drawCalls++;
		state.stats.vertices += vertexCount;
		state.stats.indices += indexCount;
	}

	// Puts the draw's surfaces on the GPU in buffers of their own (only painted and raised shapes have them), bound as
	// group 1 for the draw.
	void upload_surfaces(State& state)
	{
		state.surfaceGroup = nullptr;
		if (state.surfaces.empty())
			return;
		if (state.surfacePoints.empty())
			state.surfacePoints.emplace_back();
		const auto make = [&state](const void* data, std::uint64_t size, const char* label)
		{
			wgpu::BufferDescriptor desc{};
			desc.label = label;
			desc.size = (size + 15) & ~std::uint64_t{ 15 };
			desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
			auto buffer{ ax::gpu::create_buffer(state.device, desc, "Shapes") };
			state.queue.WriteBuffer(buffer, 0, data, size);
			return buffer;
		};
		const auto surfaces{ make(state.surfaces.data(), state.surfaces.size() * sizeof(SurfaceGpu), "ShapeSurfaces") };
		const auto points{ make(state.surfacePoints.data(), state.surfacePoints.size() * sizeof(glm::vec2), "ShapeSurfacePoints") };
		wgpu::BindGroupEntry entries[2]{};
		entries[0].binding = 0;
		entries[0].buffer = surfaces;
		entries[0].size = state.surfaces.size() * sizeof(SurfaceGpu);
		entries[1].binding = 1;
		entries[1].buffer = points;
		entries[1].size = state.surfacePoints.size() * sizeof(glm::vec2);
		wgpu::BindGroupDescriptor desc{};
		desc.layout = state.surfaceLayout;
		desc.entryCount = 2;
		desc.entries = entries;
		state.surfaceGroup = state.device.CreateBindGroup(&desc);
	}

	void draw_mesh(State& state, wgpu::RenderPassEncoder& pass, const Mesh& mesh, const wgpu::RenderPipeline& pipeline)
	{
		if (mesh.elements.empty())
			return;

		pass.SetPipeline(pipeline);
		pass.SetBindGroup(0, state.viewBindGroup);
		pass.SetBindGroup(1, state.surfaceGroup ? state.surfaceGroup : state.emptySurfaceGroup);

		// Split at element boundaries so a single upload never exceeds the device buffer limit.
		std::size_t chunkStart{ 0 };
		std::uint64_t chunkBytes{ 0 };
		for (std::size_t i = 0; i < mesh.elements.size(); ++i)
		{
			const auto& e{ mesh.elements[i] };
			const std::uint64_t bytes{ e.vertexCount * sizeof(ShapeVertex) + e.indexCount * sizeof(std::uint32_t) };
			if (bytes > state.maxChunkSize)
			{
				spdlog::error("ShapeRenderer: shape needs {} bytes which exceeds the {} byte buffer limit, skipping", bytes, state.maxChunkSize);
				if (i > chunkStart)
					draw_chunk(state, pass, mesh, chunkStart, i);
				chunkStart = i + 1;
				chunkBytes = 0;
				continue;
			}
			if (chunkBytes + bytes > state.maxChunkSize)
			{
				draw_chunk(state, pass, mesh, chunkStart, i);
				chunkStart = i;
				chunkBytes = 0;
			}
			chunkBytes += bytes;
		}
		if (chunkStart < mesh.elements.size())
			draw_chunk(state, pass, mesh, chunkStart, mesh.elements.size());
	}

	wgpu::RenderPipeline create_pipeline(State& state, const wgpu::ShaderModule& shader, const wgpu::PipelineLayout& layout, bool translucent,
		Output output = Output::Colour)
	{
		wgpu::VertexAttribute attributes[7]{};
		attributes[0] = { .format = wgpu::VertexFormat::Float32x2, .offset = offsetof(ShapeVertex, pos), .shaderLocation = 0 };
		attributes[1] = { .format = wgpu::VertexFormat::Float32, .offset = offsetof(ShapeVertex, z), .shaderLocation = 1 };
		attributes[2] = { .format = wgpu::VertexFormat::Uint32, .offset = offsetof(ShapeVertex, screenSpace), .shaderLocation = 2 };
		attributes[3] = { .format = wgpu::VertexFormat::Unorm8x4, .offset = offsetof(ShapeVertex, colour), .shaderLocation = 3 };
		attributes[4] = { .format = wgpu::VertexFormat::Float32x4, .offset = offsetof(ShapeVertex, clipRect), .shaderLocation = 4 };
		attributes[5] = { .format = wgpu::VertexFormat::Float32x2, .offset = offsetof(ShapeVertex, local), .shaderLocation = 5 };
		attributes[6] = { .format = wgpu::VertexFormat::Uint32, .offset = offsetof(ShapeVertex, surface), .shaderLocation = 6 };

		wgpu::VertexBufferLayout vertexLayout{};
		vertexLayout.stepMode = wgpu::VertexStepMode::Vertex;
		vertexLayout.arrayStride = sizeof(ShapeVertex);
		vertexLayout.attributeCount = 7;
		vertexLayout.attributes = attributes;

		wgpu::BlendState blend{};
		blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
		blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
		blend.color.operation = wgpu::BlendOperation::Add;
		blend.alpha.srcFactor = wgpu::BlendFactor::One;
		blend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
		blend.alpha.operation = wgpu::BlendOperation::Add;

		// Height is premultiplied: a covering shape replaces what is beneath, an adding one (alpha 0) adds to it.
		wgpu::BlendState premultiplied{};
		premultiplied.color.srcFactor = wgpu::BlendFactor::One;
		premultiplied.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
		premultiplied.color.operation = wgpu::BlendOperation::Add;
		premultiplied.alpha = premultiplied.color;
		const bool height{ output == Output::Height };

		wgpu::ColorTargetState colourTarget{};
		colourTarget.format = state.config.colourFormat;
		colourTarget.blend = height ? &premultiplied : translucent ? &blend : nullptr;
		colourTarget.writeMask = wgpu::ColorWriteMask::All;

		wgpu::FragmentState fragment{};
		fragment.module = shader;
		fragment.entryPoint = height ? "fs_height" : "fs_main";
		fragment.targetCount = 1;
		fragment.targets = &colourTarget;

		// Reverse depth like the sprite pipeline; GreaterEqual lets later shapes win ties.
		wgpu::DepthStencilState depth{};
		depth.format = state.config.depthFormat;
		depth.depthWriteEnabled = translucent || height ? wgpu::OptionalBool::False : wgpu::OptionalBool::True;
		depth.depthCompare = wgpu::CompareFunction::GreaterEqual;

		wgpu::RenderPipelineDescriptor desc{};
		desc.label = height ? "ShapeHeight" : translucent ? "ShapeTranslucent" : "ShapeOpaque";
		desc.layout = layout;
		desc.vertex.module = shader;
		desc.vertex.entryPoint = "vs_main";
		desc.vertex.bufferCount = 1;
		desc.vertex.buffers = &vertexLayout;
		desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
		desc.primitive.cullMode = wgpu::CullMode::None;
		desc.depthStencil = state.config.depthFormat != wgpu::TextureFormat::Undefined ? &depth : nullptr;
		desc.multisample.count = state.config.sampleCount;
		desc.multisample.mask = ~0u;
		desc.fragment = &fragment;
		return state.device.CreateRenderPipeline(&desc);
	}
}

bool ax::ShapeRenderer::init(const wgpu::Device& device, const ShapeRendererConfig& config)
{
	if (device == nullptr || config.colourFormat == wgpu::TextureFormat::Undefined)
	{
		spdlog::error("ShapeRenderer: init requires a device and a colour format");
		return false;
	}

	if (s_state && s_state->device.Get() == device.Get())
	{
		auto& state{ *s_state };
		if (state.config == config)
			return true;
		// The buffers, bind groups and view stay: only the pipelines depend on the config.
		const auto use = [&state](const State::PipelineSet& set)
		{
			state.config = set.config;
			state.opaquePipeline = set.opaque;
			state.translucentPipeline = set.translucent;
			state.heightPipeline = set.height;
		};
		if (const auto found{ std::ranges::find(state.pipelineSets, config, &State::PipelineSet::config) };
			found != state.pipelineSets.end())
		{
			use(*found);
			return true;
		}
		ZoneScopedN("ShapeRenderer::init pipelines");
		state.config = config;
		State::PipelineSet set{
			.config = config,
			.opaque = create_pipeline(state, state.shader, state.pipelineLayout, false),
			.translucent = create_pipeline(state, state.shader, state.pipelineLayout, true),
			.height = create_pipeline(state, state.shader, state.pipelineLayout, true, Output::Height),
		};
		use(set);
		state.pipelineSets.push_back(std::move(set));
		return true;
	}

	ZoneScopedN("ShapeRenderer::init rebuild");
	auto state{ std::make_unique<State>() };
	state->device = device;
	state->queue = device.GetQueue();
	state->config = config;

	wgpu::Limits limits{};
	if (device.GetLimits(&limits) == wgpu::Status::Success && limits.maxBufferSize != wgpu::kLimitU64Undefined)
		state->maxChunkSize = std::min(s_max_chunk_size, limits.maxBufferSize) & ~std::uint64_t{ 3 };

	std::string code{ reinterpret_cast<const char*>(s_shape_shader), sizeof(s_shape_shader) };
	code += "\n";
	code += s_pattern_source;
	wgpu::ShaderSourceWGSL source{};
	source.code = { code.data(), code.size() };
	wgpu::ShaderModuleDescriptor shaderDesc{};
	shaderDesc.nextInChain = &source;
	shaderDesc.label = "ShapeShader";
	const auto shader{ device.CreateShaderModule(&shaderDesc) };

	wgpu::BindGroupLayoutEntry viewEntry{};
	viewEntry.binding = 0;
	viewEntry.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
	viewEntry.buffer.type = wgpu::BufferBindingType::Uniform;
	viewEntry.buffer.minBindingSize = 12 * sizeof(float);
	wgpu::BindGroupLayoutDescriptor groupLayoutDesc{};
	groupLayoutDesc.entryCount = 1;
	groupLayoutDesc.entries = &viewEntry;
	const auto groupLayout{ device.CreateBindGroupLayout(&groupLayoutDesc) };

	wgpu::BindGroupLayoutEntry surfaceEntries[2]{};
	for (std::uint32_t i{}; i < 2; ++i)
	{
		surfaceEntries[i].binding = i;
		surfaceEntries[i].visibility = wgpu::ShaderStage::Fragment;
		surfaceEntries[i].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
	}
	wgpu::BindGroupLayoutDescriptor surfaceLayoutDesc{};
	surfaceLayoutDesc.entryCount = 2;
	surfaceLayoutDesc.entries = surfaceEntries;
	state->surfaceLayout = device.CreateBindGroupLayout(&surfaceLayoutDesc);

	const wgpu::BindGroupLayout groupLayouts[2]{ groupLayout, state->surfaceLayout };
	wgpu::PipelineLayoutDescriptor layoutDesc{};
	layoutDesc.bindGroupLayoutCount = 2;
	layoutDesc.bindGroupLayouts = groupLayouts;
	const auto layout{ device.CreatePipelineLayout(&layoutDesc) };

	// Draws without surfaces still bind group 1: a buffer of one empty surface, which no vertex points at.
	wgpu::BufferDescriptor emptyDesc{};
	emptyDesc.label = "ShapeNoSurfaces";
	emptyDesc.size = sizeof(SurfaceGpu);
	emptyDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
	state->emptySurfaceBuffer = ax::gpu::create_buffer(device, emptyDesc, "Shapes");

	wgpu::BufferDescriptor viewDesc{};
	viewDesc.label = "ShapeView";
	viewDesc.size = 12 * sizeof(float);
	viewDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform;
	state->viewBuffer = ax::gpu::create_buffer(device, viewDesc, "Shapes");

	wgpu::BindGroupEntry viewBinding{};
	viewBinding.binding = 0;
	viewBinding.buffer = state->viewBuffer;
	viewBinding.size = viewDesc.size;
	wgpu::BindGroupDescriptor bindDesc{};
	bindDesc.layout = groupLayout;
	bindDesc.entryCount = 1;
	bindDesc.entries = &viewBinding;
	state->viewBindGroup = device.CreateBindGroup(&bindDesc);

	{
		wgpu::BindGroupEntry entries[2]{};
		for (std::uint32_t i{}; i < 2; ++i)
		{
			entries[i].binding = i;
			entries[i].buffer = state->emptySurfaceBuffer;
			entries[i].size = sizeof(SurfaceGpu);
		}
		wgpu::BindGroupDescriptor emptyGroupDesc{};
		emptyGroupDesc.layout = state->surfaceLayout;
		emptyGroupDesc.entryCount = 2;
		emptyGroupDesc.entries = entries;
		state->emptySurfaceGroup = device.CreateBindGroup(&emptyGroupDesc);
	}

	state->opaquePipeline = create_pipeline(*state, shader, layout, false);
	state->translucentPipeline = create_pipeline(*state, shader, layout, true);
	state->heightPipeline = create_pipeline(*state, shader, layout, true, Output::Height);
	state->shader = shader;
	state->pipelineLayout = layout;
	state->pipelineSets.push_back({ config, state->opaquePipeline, state->translucentPipeline, state->heightPipeline });

	// Keep the current view so re-initialising (e.g. on resize) mid-frame keeps working.
	if (s_state)
	{
		state->view = s_state->view;
		state->hasView = s_state->hasView;
	}
	s_state = std::move(state);
	if (s_state->hasView)
		begin_frame(s_state->view);
	return true;
}

void ax::ShapeRenderer::shutdown()
{
	s_state.reset();
}

bool ax::ShapeRenderer::is_initialised()
{
	return s_state != nullptr;
}

void ax::ShapeRenderer::begin_frame(const ShapeView& view)
{
	if (!s_state)
		return;

	s_state->view = view;
	s_state->hasView = true;
	s_state->promotions = 0;
	s_state->arenaOffset = 0;
	// Shapes not drawn for a while leave the tessellation cache, and their seen slots forget them.
	if ((++s_state->frame % 8) == 0)
	{
		auto& state{ *s_state };
		const auto frame{ state.frame };
		std::erase_if(state.cache, [&state, frame](const auto& entry)
			{
				const auto& cached{ entry.second };
				if (cached.lastUsed + (cached.hits == 0 ? s_unused_cache_frames : s_cache_frames) >= frame)
					return false;
				auto& slot{ state.seen[entry.first & (s_seen_slots - 1)] };
				if (slot == ((entry.first & ~s_seen_mask) | s_cached_bit))
					slot = 0;
				return true;
			});
	}

	const float data[12]{
		view.viewport.x, view.viewport.y, 0.0f, 0.0f,
		view.cameraPosition.x, view.cameraPosition.y, view.zoom, 0.0f,
		s_relief_light.x, s_relief_light.y, s_relief_light.z, s_relief_light.w,
	};
	s_state->queue.WriteBuffer(s_state->viewBuffer, 0, data, sizeof(data));
}

void ax::ShapeRenderer::draw(wgpu::RenderPassEncoder& pass, const ShapeList& shapes)
{
	draw(pass, shapes, -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity());
}

void ax::ShapeRenderer::draw(wgpu::RenderPassEncoder& pass, const ShapeList& shapes, float zMin, float zMax)
{
	ZoneScopedN("Shapes mesh build and draw");
	if (!s_state)
	{
		static bool warned{ false };
		if (!std::exchange(warned, true))
			spdlog::error("ShapeRenderer::draw called before ShapeRenderer::init");
		return;
	}

	auto& state{ *s_state };
	state.stats = {};
	if (shapes.empty())
		return;

	if (!state.hasView || state.view.viewport.x <= 0.0f || state.view.viewport.y <= 0.0f)
	{
		spdlog::error("ShapeRenderer::draw called without a valid view, call ShapeRenderer::begin_frame first");
		return;
	}

	// Back to front, so translucent shapes blend in z order; ties keep submission order.
	state.order.resize(shapes.size());
	std::iota(state.order.begin(), state.order.end(), std::size_t{ 0 });
	// Moves the shapes `wanted` picks out of the draw into their own list in `capture`.
	const auto hold{ [&](ax::UnlitShapeCapture* capture, bool (*wanted)(const Shape&))
		{
			if (!capture || !std::ranges::any_of(state.order, [&](std::size_t i) { return wanted(shapes[i]); }))
				return;
			auto& held{ capture->next_call() };
			std::size_t count{};
			std::erase_if(state.order, [&](std::size_t i)
				{
					if (!wanted(shapes[i]))
						return false;
					// Assigning over a kept shape reuses its storage (a polygon's points).
					if (count < held.size()) held[count] = shapes[i];
					else held.push_back(shapes[i]);
					++count;
					return true;
				});
			held.resize(count);
		} };
	{
		ZoneScopedN("Shapes capture");
		hold(s_screen_capture, ax::shape_screen_space);
		hold(s_unlit_capture, ax::shape_unlit);
	}
	if (zMin > -std::numeric_limits<float>::infinity() || zMax < std::numeric_limits<float>::infinity())
		std::erase_if(state.order, [&](std::size_t i)
			{
				const auto z{ std::visit([](const auto& s) { return s.z; }, shapes[i]) };
				return z < zMin || z >= zMax;
			});
	if (state.order.empty())
		return;
#ifdef TRACY_ENABLE
	TracyPlot("Shapes per draw", static_cast<std::int64_t>(state.order.size()));
#endif
	ZoneNamedN(sortZone, "Shapes sort", true);
	state.depths.clear();
	state.depths.reserve(state.order.size());
	for (const auto i : state.order)
		state.depths.emplace_back(std::visit([](const auto& s) { return s.z; }, shapes[i]), i);
	// Shapes usually arrive mostly in z order; a stable sort on (z, index) keys keeps ties in submission order.
	const auto byDepth{ [](const auto& a, const auto& b) { return a.first < b.first; } };
	if (!std::ranges::is_sorted(state.depths, byDepth))
	{
		std::ranges::stable_sort(state.depths, byDepth);
		for (std::size_t i{}; i < state.depths.size(); ++i)
			state.order[i] = state.depths[i].second;
	}

	state.opaque.clear();
	state.translucent.clear();
	state.height.clear();
	state.surfaces.clear();
	state.surfacePoints.clear();
	{
		ZoneScopedN("Shapes tessellate");
		for (const auto i : state.order)
			tessellate(state, shapes[i]);
	}

	ZoneNamedN(drawZone, "Shapes upload and draw", true);
	upload_surfaces(state);
	if (state.output == Output::Height)
		draw_mesh(state, pass, state.height, state.heightPipeline);
	else
	{
		// Opaque first so translucent geometry can blend over it regardless of submission order.
		draw_mesh(state, pass, state.opaque, state.opaquePipeline);
		draw_mesh(state, pass, state.translucent, state.translucentPipeline);
	}
	state.surfaceGroup = nullptr;
}

void ax::ShapeRenderer::draw_height(wgpu::RenderPassEncoder& pass, const ShapeList& shapes)
{
	if (!s_state)
		return;
	s_state->output = Output::Height;
	struct Restore
	{
		~Restore()
		{
			if (s_state)
				s_state->output = Output::Colour;
		}
	} restore{};
	draw(pass, shapes);
}

bool ax::ShapeRenderer::set_pattern_source(std::string source)
{
	if (source.empty())
		source = s_default_pattern_source;
	if (source == s_pattern_source)
		return true;
	s_pattern_source = std::move(source);
	// The pipelines are built again with it.
	if (!s_state)
		return true;
	const auto device{ s_state->device };
	const auto config{ s_state->config };
	s_state.reset();
	return init(device, config);
}

const std::string& ax::ShapeRenderer::pattern_source()
{
	return s_pattern_source;
}

void ax::ShapeRenderer::set_relief_light(glm::vec3 direction, float strength)
{
	s_relief_light = { direction, std::max(strength, 0.0f) };
}

void ax::ShapeRenderer::set_edge_smoothing(bool enabled)
{
	s_edge_smoothing = enabled;
}

bool ax::ShapeRenderer::edge_smoothing()
{
	return s_edge_smoothing;
}

ax::ShapeList& ax::UnlitShapeCapture::next_call()
{
	if (m_used == m_calls.size())
		m_calls.emplace_back();
	return m_calls[m_used++];
}

void ax::ShapeRenderer::set_unlit_capture(UnlitShapeCapture* capture) noexcept
{
	s_unlit_capture = capture;
}

void ax::ShapeRenderer::set_screen_capture(UnlitShapeCapture* capture) noexcept
{
	s_screen_capture = capture;
}

struct ax::StaticShapeMesh
{
	ax::gpu::TrackedBuffer buffer;
	struct Part
	{
		std::uint64_t vertexOffset{}, vertexBytes{}, indexOffset{}, indexBytes{};
		std::uint32_t indexCount{};
	};
	Part opaque{}, translucent{};
};

ax::OutlineFit ax::ShapeRenderer::outline_fit(const Shape& shape, float pixelScale)
{
	// The same steps tessellate() takes, up to the outline: its own scratch state, so it works without a device.
	thread_local auto scratch{ std::make_unique<State>() };
	auto& state{ *scratch };
	const auto params{ params_of(shape) };
	const float scale{ params.screenSpace ? 1.0f : std::max(pixelScale, 1e-3f) };
	state.outer.clear();
	std::visit(LoopBuilder{ scale, state.outer, state }, shape);
	if (!normalise_loop(state.outer))
		return OutlineFit::None;
	const bool hasOutline{ params.outline.thickness > 0.0f && alpha_of(pack_colour(params.outline.colour)) > 0 };
	if (!hasOutline)
		return OutlineFit::None;
	if (inset_loop(state.outer, params.outline.thickness, state.inner))
		return OutlineFit::Ring;
	if (is_convex(state.outer) && clamp_inset(state.outer, params.outline.thickness, state.inner, state.innerFill))
		return OutlineFit::Clamped;
	return OutlineFit::Covers;
}

std::shared_ptr<const ax::StaticShapeMesh> ax::ShapeRenderer::build_static(const ShapeList& shapes, float pixelScale)
{
	ZoneScopedN("Shapes build static mesh");
	if (!s_state || shapes.empty() || !std::isfinite(pixelScale) || pixelScale <= 0.0f)
		return nullptr;
	auto& state{ *s_state };
	// Back to front as draw() orders them; ties keep their order.
	std::vector<std::size_t> order(shapes.size());
	std::iota(order.begin(), order.end(), std::size_t{ 0 });
	std::stable_sort(order.begin(), order.end(), [&shapes](std::size_t a, std::size_t b)
		{
			return std::visit([](const auto& s) { return s.z; }, shapes[a]) < std::visit([](const auto& s) { return s.z; }, shapes[b]);
		});
	// Tessellated into the renderer's own meshes (as draw() does) at the zoom asked for, which are then put back.
	const auto view{ state.view };
	auto frameOpaque{ std::move(state.opaque) }, frameTranslucent{ std::move(state.translucent) };
	state.opaque.clear();
	state.translucent.clear();
	state.view.zoom = pixelScale;
	state.keepSurfaces = false;
	for (const auto i : order)
		if (!ax::shape_screen_space(shapes[i]))
			tessellate(state, shapes[i]);
	state.keepSurfaces = true;
	const auto opaque{ std::move(state.opaque) }, translucent{ std::move(state.translucent) };
	state.opaque = std::move(frameOpaque);
	state.translucent = std::move(frameTranslucent);
	state.view = view;

	auto mesh{ std::make_shared<StaticShapeMesh>() };
	std::uint64_t size{};
	const auto place = [&size](const Mesh& from, StaticShapeMesh::Part& part)
	{
		part.vertexOffset = size;
		part.vertexBytes = from.vertices.size() * sizeof(ShapeVertex);
		part.indexOffset = part.vertexOffset + part.vertexBytes;
		part.indexBytes = from.indices.size() * sizeof(std::uint32_t);
		part.indexCount = static_cast<std::uint32_t>(from.indices.size());
		size = part.indexOffset + part.indexBytes;
	};
	place(opaque, mesh->opaque);
	place(translucent, mesh->translucent);
	if (size == 0)
		return nullptr;
	wgpu::BufferDescriptor desc{};
	desc.label = "StaticShapes";
	desc.size = size;
	desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Vertex | wgpu::BufferUsage::Index;
	mesh->buffer = ax::gpu::create_buffer(state.device, desc, "Shapes");
	const auto upload = [&](const Mesh& from, const StaticShapeMesh::Part& part)
	{
		if (part.vertexBytes > 0)
			state.queue.WriteBuffer(mesh->buffer, part.vertexOffset, from.vertices.data(), part.vertexBytes);
		if (part.indexBytes > 0)
			state.queue.WriteBuffer(mesh->buffer, part.indexOffset, from.indices.data(), part.indexBytes);
	};
	upload(opaque, mesh->opaque);
	upload(translucent, mesh->translucent);
	return mesh;
}

void ax::ShapeRenderer::draw_static(wgpu::RenderPassEncoder& pass, const StaticShapeMesh& mesh)
{
	if (!s_state)
		return;
	auto& state{ *s_state };
	const auto drawPart = [&](const StaticShapeMesh::Part& part, const wgpu::RenderPipeline& pipeline)
	{
		if (part.indexCount == 0)
			return;
		pass.SetPipeline(pipeline);
		pass.SetBindGroup(0, state.viewBindGroup);
		pass.SetBindGroup(1, state.emptySurfaceGroup);
		pass.SetVertexBuffer(0, mesh.buffer, part.vertexOffset, part.vertexBytes);
		pass.SetIndexBuffer(mesh.buffer, wgpu::IndexFormat::Uint32, part.indexOffset, part.indexBytes);
		pass.DrawIndexed(part.indexCount);
	};
	drawPart(mesh.opaque, state.opaquePipeline);
	drawPart(mesh.translucent, state.translucentPipeline);
}

ax::ShapeDrawStats ax::ShapeRenderer::last_draw_stats()
{
	return s_state ? s_state->stats : ShapeDrawStats{};
}
