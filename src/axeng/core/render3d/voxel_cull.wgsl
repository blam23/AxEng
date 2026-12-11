// GPU culling of voxel sections: one invocation per section tests its bounds against the view and each shadow cascade,
// and appends the section's opaque quads, in batches of 64, to each pass's list, adding their vertices to the pass's
// single indirect draw (which the vertex shader maps back to batches: vs_voxel_batched). Only core WebGPU is needed: no
// multi-draw, no first instance. Follows scene_common.wgsl (group 0: the frame uniforms) and voxel_section.wgsl.

struct Cull
{
	count: u32,	// sections
	stride: u32,	// batch entries each list has room for
	pad0: u32,
	pad1: u32,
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
	pad: u32,
};

const batch_quads = 64u;

@group(1) @binding(0) var<storage, read> cullSections: array<Section>;
@group(1) @binding(1) var<uniform> cull: Cull;
// The opaque pass's draw, then each cascade's.
@group(1) @binding(2) var<storage, read_write> draws: array<DrawArgs, 4>;
// Each list's batches (section, first quad), one list after another, `stride` apart.
@group(1) @binding(3) var<storage, read_write> lists: array<vec2u>;
@group(1) @binding(4) var<storage, read_write> counters: Counters;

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

// Appends a section's batches to a list, reserving their vertices in its draw.
fn append(list: u32, section: u32, batches: u32)
{
	let first = atomicAdd(&draws[list].vertexCount, batches * batch_quads * 6u) / (batch_quads * 6u);
	for (var b = 0u; b < batches; b++)
	{
		lists[list * cull.stride + first + b] = vec2u(section, b * batch_quads);
	}
}

@compute @workgroup_size(64)
fn cs_cull(@builtin(global_invocation_id) id: vec3u)
{
	let i = id.x;
	if (i >= cull.count) { return; }
	let s = cullSections[i];
	let lo = s.boundsMin.xyz;
	let hi = s.boundsMax.xyz;
	let batches = (s.opaque + batch_quads - 1u) / batch_quads;
	let visible = !outside(frame.viewProjection * s.model, lo, hi);
	if (visible)
	{
		atomicAdd(&counters.drawn, 1u);
		atomicAdd(&counters.quads, s.opaque + s.translucent);
		if (batches > 0u) { append(0u, i, batches); }
	}
	else
	{
		atomicAdd(&counters.culled, 1u);
	}
	if (batches == 0u || frame.shadowSplits.w <= 0.0) { return; }
	for (var c = 0u; c < 3u; c++)
	{
		if (!outside(frame.shadowMatrices[c] * s.model, lo, hi) || !outside(frame.shadowMatrices[c + 3u] * s.model, lo, hi)) { append(1u + c, i, batches); }
	}
}
