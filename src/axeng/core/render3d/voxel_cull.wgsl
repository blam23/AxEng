// GPU culling of voxel sections: one invocation per section tests its bounds against the view and each shadow cascade,
// and appends the section's opaque quads, in batches of 64, to each pass's list, adding their vertices to the pass's
// single indirect draw (which the vertex shader maps back to batches: vs_voxel_batched). Only core WebGPU is needed: no
// multi-draw, no first instance. Follows scene_common.wgsl (group 0: the frame uniforms) and voxel_section.wgsl.

struct Cull
{
	count: u32,	// sections
	stride: u32,	// batch entries each list has room for
	reliefReach: f32,	// how far (blocks) any material's relief is marched (0: none has any)
	occlusion: u32,	// 1 to leave out what the depth pre-pass hides
};

struct DrawArgs
{
	vertexCount: atomic<u32>,
	instanceCount: u32,
	firstVertex: u32,
	firstInstance: u32,
};

struct Counters
{
	drawn: atomic<u32>,
	culled: atomic<u32>,
	quads: atomic<u32>,
	hidden: atomic<u32>,	// of those drawn, how many quads the depth pre-pass hid
};

const batch_quads = 64u;
// Cutouts within this many blocks get a depth pre-pass: close by they hide much of each other and each pixel is dear;
// further off they are many small triangles hiding little, not worth drawing twice.
const cutout_near = 48.0;

@group(1) @binding(0) var<storage, read> cullSections: array<Section>;
@group(1) @binding(1) var<uniform> cull: Cull;
// Draw lists. For the depth pre-pass and the shadows (cs_cull): 0 unit-scale solid opaque, 1 cutout opaque within
// cutout_near, 2..4 solid shadow cascades, 5..6 cutout shadow cascades 0..1, 8 unit-scale solid opaque beyond the reach of
// any relief (no pixel of it is cut away, so its depth can be drawn without a fragment shader). For shading, only what the
// pre-pass leaves in sight (cs_cull_visible): 7 scaled (coarse LoD) solid opaque, 9 cutout opaque further than cutout_near,
// 10 unit-scale solid opaque, 11 cutout opaque within cutout_near.
@group(1) @binding(2) var<storage, read_write> draws: array<DrawArgs, 12>;
// Each list's batches (section, first quad, end of its run of quads), one list after another, `stride` apart.
@group(1) @binding(3) var<storage, read_write> lists: array<vec4u>;
@group(1) @binding(4) var<storage, read_write> counters: Counters;
// The farthest depth under each part of the screen (voxel_occlusion.wgsl).
@group(2) @binding(0) var farthestDepth: texture_2d<f32>;

// True when the box is certainly outside the view: all eight corners beyond one clip plane (no far plane).
fn outside(localToClip: mat4x4f, lo: vec3f, hi: vec3f) -> bool
{
	var left = 0u;
	var right = 0u;
	var below = 0u;
	var above = 0u;
	var near = 0u;
	for (var i = 0u; i < 8u; i++)
	{
		let corner = vec3f(select(lo.x, hi.x, (i & 1u) != 0u), select(lo.y, hi.y, (i & 2u) != 0u), select(lo.z, hi.z, (i & 4u) != 0u));
		let c = localToClip * vec4f(corner, 1.0);
		left += u32(c.x < -c.w);
		right += u32(c.x > c.w);
		below += u32(c.y < -c.w);
		above += u32(c.y > c.w);
		// Reverse depth: in front of the near plane means z > w.
		near += u32(c.z > c.w);
	}
	return left == 8u || right == 8u || below == 8u || above == 8u || near == 8u;
}

// Appends the quads from `start` to `end` of a section to a list, as batches, reserving their vertices in its draw.
fn append_run(list: u32, section: u32, start: u32, end: u32)
{
	let batches = (end - start + batch_quads - 1u) / batch_quads;
	let first = atomicAdd(&draws[list].vertexCount, batches * batch_quads * 6u) / (batch_quads * 6u);
	for (var b = 0u; b < batches; b++)
	{
		lists[list * cull.stride + first + b] = vec4u(section, start + b * batch_quads, end, 0u);
	}
}

// Appends a section's opaque quads of the face groups in `mask` (bit g for group g), a run for each stretch of them.
fn append(list: u32, section: u32, s: Section, mask: u32)
{
	var runStart = 0u;
	var runEnd = 0u;
	var inRun = false;
	for (var g = 0u; g < 7u; g++)
	{
		let a = s.faceStart[g];
		let b = s.faceStart[g + 1u];
		if (b == a) { continue; }
		if (((mask >> g) & 1u) != 0u)
		{
			if (!inRun)
			{
				runStart = a;
				inRun = true;
			}
			runEnd = b;
		}
		else if (inRun)
		{
			append_run(list, section, runStart, runEnd);
			inRun = false;
		}
	}
	if (inRun) { append_run(list, section, runStart, runEnd); }
}

// The inverse of the model's rotation and scale (it is affine; the sections' transforms are rigid, or uniformly scaled).
fn inverse_linear(m: mat4x4f) -> mat3x3f
{
	let a = m[0].xyz;
	let b = m[1].xyz;
	let c = m[2].xyz;
	let r0 = cross(b, c);
	let r1 = cross(c, a);
	let r2 = cross(a, b);
	let det = dot(a, r0);
	return transpose(mat3x3f(r0, r1, r2)) * (1.0 / select(det, 1e-9, abs(det) < 1e-9));
}

// The face groups that can be seen from a point (in the section's own space) looking at the box: a face looking along +X
// is only seen from beyond the box's low X, and so on. A margin covers the vertices' sway. The crossed plants (6) always.
fn faces_seen_from(point: vec3f, lo: vec3f, hi: vec3f) -> u32
{
	let margin = 0.5;
	var mask = 64u;
	mask |= select(0u, 1u, point.x > lo.x - margin);
	mask |= select(0u, 2u, point.x < hi.x + margin);
	mask |= select(0u, 4u, point.y > lo.y - margin);
	mask |= select(0u, 8u, point.y < hi.y + margin);
	mask |= select(0u, 16u, point.z > lo.z - margin);
	mask |= select(0u, 32u, point.z < hi.z + margin);
	return mask;
}

// The face groups that look towards the sun for a shadow matrix (orthographic: depth changes along the light, so the
// depth's gradient in the section's space is the direction the light travels or its opposite; the world's sun tells which).
fn faces_towards_sun(shadow: mat4x4f, model: mat4x4f) -> u32
{
	let world = vec3f(shadow[0].z, shadow[1].z, shadow[2].z);
	let toSunSign = select(-1.0, 1.0, dot(world, frame.sunDirection.xyz) > 0.0);
	let combined = shadow * model;
	let g = vec3f(combined[0].z, combined[1].z, combined[2].z) * toSunSign;
	let slack = 0.02 * length(g);
	var mask = 64u;
	mask |= select(0u, 1u, g.x > -slack);
	mask |= select(0u, 2u, g.x < slack);
	mask |= select(0u, 4u, g.y > -slack);
	mask |= select(0u, 8u, g.y < slack);
	mask |= select(0u, 16u, g.z > -slack);
	mask |= select(0u, 32u, g.z < slack);
	return mask;
}

// True when the depth pre-pass certainly hides all of the box: everywhere on the screen it could show, even the farthest
// thing drawn is nearer than the box's nearest corner.
fn hidden(localToClip: mat4x4f, lo: vec3f, hi: vec3f) -> bool
{
	var least = vec2f(1e9);
	var most = vec2f(-1e9);
	var nearest = 0.0;
	for (var i = 0u; i < 8u; i++)
	{
		let corner = vec3f(select(lo.x, hi.x, (i & 1u) != 0u), select(lo.y, hi.y, (i & 2u) != 0u), select(lo.z, hi.z, (i & 4u) != 0u));
		let c = localToClip * vec4f(corner, 1.0);
		// Reaching the near plane or behind it: anything could show.
		if (c.w <= 0.0 || c.z >= c.w) { return false; }
		let p = c.xy / c.w * vec2f(0.5, -0.5) + 0.5;
		least = min(least, p);
		most = max(most, p);
		nearest = max(nearest, c.z / c.w);
	}
	let size = vec2f(textureDimensions(farthestDepth, 0));
	let a = clamp(least, vec2f(0.0), vec2f(1.0)) * size;
	let b = clamp(most, vec2f(0.0), vec2f(1.0)) * size;
	// The level where it is at most four texels across, so it touches at most five each way: fewer, coarser ones would more
	// often reach past the edge of what hides it.
	let extent = max(max(b.x - a.x, b.y - a.y) * 0.25, 1.0);
	let level = min(u32(ceil(log2(extent))), textureNumLevels(farthestDepth) - 1u);
	let last = vec2i(textureDimensions(farthestDepth, level)) - 1;
	let texels = vec2f(textureDimensions(farthestDepth, level)) / size;
	let first = clamp(vec2i(floor(a * texels)), vec2i(0), last);
	let end = clamp(vec2i(floor(b * texels)), vec2i(0), last);
	var farthest = 1.0;
	for (var y = first.y; y <= end.y; y++)
	{
		for (var x = first.x; x <= end.x; x++) { farthest = min(farthest, textureLoad(farthestDepth, vec2i(x, y), level).r); }
	}
	// (A little over, for rounding.)
	return nearest * 1.0001 < farthest;
}

// After the depth pre-pass: the lists the shading passes draw, without what is hidden.
@compute @workgroup_size(64)
fn cs_cull_visible(@builtin(global_invocation_id) id: vec3u)
{
	let i = id.x;
	if (i >= cull.count) { return; }
	let s = cullSections[i];
	if (s.opaque == 0u) { return; }
	let lo = s.boundsMin.xyz;
	let hi = s.boundsMax.xyz;
	let localToClip = frame.viewProjection * s.model;
	if (outside(localToClip, lo, hi)) { return; }
	// (A margin for the vertices' sway.)
	if (cull.occlusion != 0u && hidden(localToClip, lo - 0.5, hi + 0.5))
	{
		atomicAdd(&counters.hidden, s.opaque);
		return;
	}
	let local = -(inverse_linear(s.model) * s.model[3].xyz);
	let scale = length(s.model[0].xyz);
	let nearest = distance(local, clamp(local, lo, hi)) * scale;
	append(select(10u, 7u, scale > 1.5), i, s, faces_seen_from(local, lo, hi) & 63u);
	let cutoutStart = s.faceStart[6u];
	let cutoutEnd = s.faceStart[7u];
	if (cutoutEnd > cutoutStart) { append_run(select(9u, 11u, nearest <= cutout_near), i, cutoutStart, cutoutEnd); }
}

@compute @workgroup_size(64)
fn cs_cull(@builtin(global_invocation_id) id: vec3u)
{
	let i = id.x;
	if (i >= cull.count) { return; }
	let s = cullSections[i];
	let lo = s.boundsMin.xyz;
	let hi = s.boundsMax.xyz;
	let visible = !outside(frame.viewProjection * s.model, lo, hi);
	if (visible)
	{
		atomicAdd(&counters.drawn, 1u);
		atomicAdd(&counters.quads, s.opaque + s.translucent);
		if (s.opaque > 0u)
		{
			// The camera is at the origin; where it is in the section's space says which faces it can see.
			// Unit-scale solid groups (0..5) go to list 0, or 8 out of relief's reach; cutouts near by to list 1. The rest only
			// has a shading pass (cs_cull_visible).
			let local = -(inverse_linear(s.model) * s.model[3].xyz);
			let scale = length(s.model[0].xyz);
			let nearest = distance(local, clamp(local, lo, hi)) * scale;
			if (scale <= 1.5)
			{
				append(select(8u, 0u, nearest <= cull.reliefReach), i, s, faces_seen_from(local, lo, hi) & 63u);
			}
			let cutoutStart = s.faceStart[6u];
			let cutoutEnd = s.faceStart[7u];
			if (cutoutEnd > cutoutStart && nearest <= cutout_near) { append_run(1u, i, cutoutStart, cutoutEnd); }
		}
	}
	else
	{
		atomicAdd(&counters.culled, 1u);
	}
	// Moving sections (flag 4) cast their shadows in passes of their own, drawn on the CPU.
	if (s.opaque == 0u || frame.shadowSplits.w <= 0.0 || (s.flags & 4u) != 0u) { return; }
	let cutoutStart = s.faceStart[6u];
	let cutoutEnd = s.faceStart[7u];
	for (var c = 0u; c < 3u; c++)
	{
		let newer = !outside(frame.shadowMatrices[c] * s.model, lo, hi);
		let older = !outside(frame.shadowMatrices[c + 3u] * s.model, lo, hi);
		if (newer || older)
		{
			var mask = 0u;
			if (newer) { mask |= faces_towards_sun(frame.shadowMatrices[c], s.model); }
			if (older) { mask |= faces_towards_sun(frame.shadowMatrices[c + 3u], s.model); }
			if (c == 2u)
			{
				// Far cascade texels are coarse enough that sub-block leaf holes vanish: render cutouts depth-only.
				append(2u + c, i, s, mask);
			}
			else
			{
				append(2u + c, i, s, mask & 63u);
				if (cutoutEnd > cutoutStart)
				{
					append_run(5u + c, i, cutoutStart, cutoutEnd);
				}
			}
		}
	}
}
