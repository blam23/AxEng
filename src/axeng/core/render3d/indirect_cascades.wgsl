// Indirect light by radiance cascades (IndirectLight with `cascades` on; see docs/3d.md). Light is gathered through the
// voxel volume at probes in cascades: cascade i has a probe every 2^i voxels, looking in 6 * 4^i directions (the texels of
// a cube map 2^i texels across, so each direction's four children in the next cascade are its texel's four quarters), each
// along the interval [2^i - 1, 2^(i+1) - 1) voxels from it (to 63 voxels in all; the sky beyond). What a ray finds in its interval is merged with what the next
// cascade sees beyond, from the coarsest cascade down, so every probe ends up with the light from everywhere at the cost
// of short rays. A cascade only keeps the average of each four children (what the finer cascade reads). Finally every
// open voxel (cascade 0, six directions along the axes) gathers it into the volume's light, the same state the traced
// indirect light writes (see indirect_light.wgsl): the average light reaching the voxel and where most of it comes from.
//
// A ray ends on a solid voxel's face, which gives off its emission plus its colour times the light falling on it: the sun
// (where a per-voxel cache says the sun reaches the open voxel in front, kept up to date an eighth a frame) and the light
// gathered there the frame before (so light bounces on over frames). See-through voxels tint what passes. Rays leaving
// the volume see the sky.

struct CascadeParams
{
	origin: vec4i,	// xyz: the volume's least corner in world voxels; w: unused
	// x: frame number, y: which eighth (0..7) of the sun cache is updated, z: the cascade (1..), w: which of the cascades'
	// probes are updated (0 all, 1 or 2 the two halves of a checkerboard, a half each frame)
	frame: vec4u,
};

@group(1) @binding(0) var<storage, read_write> indirectGrid: array<vec4u>;
@group(1) @binding(1) var indirectVoxelTex: texture_3d<f32>;
@group(1) @binding(2) var emissionTex: texture_3d<u32>;
@group(1) @binding(3) var<storage, read_write> sunCache: array<vec2u>;
@group(1) @binding(4) var<storage, read_write> cascadeLight: array<u32>;	// rgb9e5
@group(1) @binding(5) var<uniform> params: CascadeParams;
// For each probe of cascades 1..rc_cascades-2, which of the next cascade's eight probes round it it can see (bits 0..7,
// in rc_probes_round's order), and bit 8 when it is buried in solid voxels (no open voxel touches it: nothing can see it,
// so it gathers nothing; cs_visibility).
@group(1) @binding(6) var<storage, read_write> probeVisibility: array<u32>;

// Cascades 0..rc_cascades-1 (keep in step with ax::IndirectLight::cascade_count); the last one's intervals end at
// 2^rc_cascades - 1 voxels, beyond which is the sky.
const rc_cascades = 6u;

fn rc_dims(i: u32) -> vec3u
{
	return vec3u(indirect_size) >> vec3u(i);
}

fn rc_probes(i: u32) -> u32
{
	let d = rc_dims(i);
	return d.x * d.y * d.z;
}

fn rc_dirs(i: u32) -> u32
{
	return 6u << (2u * i);
}

fn rc_interval_start(i: u32) -> f32
{
	return f32((1u << i) - 1u);
}

// Where cascade i (1..) keeps its light: probes(i) * dirs(i - 1) entries, direction-major.
fn rc_offset(i: u32) -> u32
{
	var offset = 0u;
	for (var k = 1u; k < i; k++)
	{
		offset += rc_probes(k) * rc_dirs(k - 1u);
	}
	return offset;
}

// Direction `index` of cascade i: cube face (+X, -X, +Y, -Y, +Z, -Z), then a texel 2^i across.
fn rc_direction(i: u32, index: u32) -> vec3f
{
	let n = 1u << i;
	let face = index / (n * n);
	let rest = index % (n * n);
	let st = (vec2f(f32(rest % n), f32(rest / n)) + 0.5) / f32(n) * 2.0 - 1.0;
	let axis = face / 2u;
	var dir = vec3f(0.0);
	dir[axis] = select(-1.0, 1.0, (face & 1u) == 0u);
	dir[(axis + 1u) % 3u] = st.x;
	dir[(axis + 2u) % 3u] = st.y;
	return normalize(dir);
}

// The `child`th (0..3) of direction `index` of cascade i, among cascade i + 1's directions.
fn rc_child(i: u32, index: u32, child: u32) -> u32
{
	let n = 1u << i;
	let face = index / (n * n);
	let rest = index % (n * n);
	let u = (rest % n) * 2u + (child & 1u);
	let v = (rest / n) * 2u + (child >> 1u);
	return face * (4u * n * n) + v * (2u * n) + u;
}

fn rgb9e5_unpack(v: u32) -> vec3f
{
	let scale = exp2(f32(v >> 27u) - 24.0);
	return vec3f(f32(v & 511u), f32((v >> 9u) & 511u), f32((v >> 18u) & 511u)) * scale;
}

fn rgb9e5_pack(light: vec3f) -> u32
{
	let c = clamp(light, vec3f(0.0), vec3f(65408.0));
	let largest = max(max(c.r, c.g), c.b);
	if (largest < 1e-7) { return 0u; }
	var exponent = max(-16, i32(floor(log2(largest)))) + 16;
	var scale = exp2(f32(exponent) - 24.0);
	if (floor(largest / scale + 0.5) >= 512.0)
	{
		scale *= 2.0;
		exponent += 1;
	}
	let q = vec3u(clamp(floor(c / scale + 0.5), vec3f(0.0), vec3f(511.0)));
	return q.r | (q.g << 9u) | (q.b << 18u) | (u32(clamp(exponent, 0, 31)) << 27u);
}

fn rc_load(index: u32) -> vec3f
{
	return rgb9e5_unpack(cascadeLight[index]);
}

fn rc_store(index: u32, light: vec3f)
{
	cascadeLight[index] = rgb9e5_pack(light);
}

// Sky radiance for a ray leaving the volume (as indirect_light.wgsl's).
fn rc_sky(dir: vec3f) -> vec3f
{
	if (dir.y >= 0.0)
	{
		return frame.ambient.rgb * mix(0.95, 1.35, sqrt(clamp(dir.y, 0.0, 1.0)));
	}
	return frame.ambient.rgb * 0.35;
}

fn rc_voxel(cell: vec3i) -> vec4f
{
	return textureLoad(indirectVoxelTex, indirect_wrap(params.origin.xyz + cell), 0);
}

// Whether nothing is in the brick of 4x4x4 voxels round a voxel (IndirectLight keeps that in the texture's level 2).
fn rc_brick_empty(cell: vec3i) -> bool
{
	return textureLoad(indirectVoxelTex, indirect_wrap(params.origin.xyz + cell) >> vec3u(2u), 2).a <= 0.0;
}

fn rc_outside(cell: vec3i) -> bool
{
	return any(cell < vec3i(0)) || any(cell >= indirect_size);
}

// The light a solid voxel's face (outward normal n, the open voxel `front` before it) gives off towards a ray.
fn rc_surface(hit: vec3i, front: vec3i, n: vec3f, colour: vec3f) -> vec3f
{
	let hitWorld = params.origin.xyz + hit;
	var light = rgb9e5_unpack(textureLoad(emissionTex, indirect_wrap(hitWorld), 0).x);
	let frontWorld = params.origin.xyz + front;
	let frontIndex = indirect_index(indirect_wrap(frontWorld));
	let tag = indirect_tag(frontWorld);
	var lit = vec3f(0.0);
	let sun = frame.sunDirection.xyz;
	let nl = dot(n, sun);
	if (nl > 0.0 && sun.y > 0.02 && any(frame.sunColour.rgb > vec3f(0.001)))
	{
		let cached = sunCache[frontIndex];
		if (cached.y == tag)
		{
			lit += frame.sunColour.rgb * unpack4x8unorm(cached.x).rgb * nl;
		}
	}
	let state = indirectGrid[frontIndex];
	if (state.w == tag)
	{
		let rg = unpack2x16float(state.x);
		let bw = unpack2x16float(state.y);
		lit += indirect_eval(vec3f(rg.x, rg.y, bw.x), unpack4x8snorm(state.z).xyz, n);
	}
	return light + min(colour, vec3f(0.85)) * lit;
}

struct Segment
{
	light: vec3f,	// found along the interval
	through: vec3f,	// what passes the whole interval (0 where something stops it)
};

// What a see-through voxel gives off (glowing plants), for a ray crossing it.
fn rc_glow(cell: vec3i) -> vec3f
{
	return rgb9e5_unpack(textureLoad(emissionTex, indirect_wrap(params.origin.xyz + cell), 0).x);
}

// Marches from `origin` (volume voxels) along unit `dir` over [t0, t1).
fn rc_trace(origin: vec3f, dir: vec3f, t0: f32, t1: f32) -> Segment
{
	var out: Segment;
	out.light = vec3f(0.0);
	out.through = vec3f(0.0);
	let start = origin + dir * t0;
	var cell = vec3i(floor(start));
	if (rc_outside(cell))
	{
		out.light = rc_sky(dir);
		return out;
	}
	var through = vec3f(1.0);
	var glow = vec3f(0.0);
	let first = rc_voxel(cell);
	if (first.a > 0.75) { return out; }
	if (first.a > 0.25)
	{
		glow += rc_glow(cell);
		through *= first.rgb;
	}

	let step = vec3i(select(vec3i(-1), vec3i(1), dir > vec3f(0.0)));
	let inv = select(vec3f(1e9), 1.0 / abs(dir), abs(dir) > vec3f(1e-6));
	var tMax = select(start - vec3f(cell), vec3f(cell + vec3i(1)) - start, dir > vec3f(0.0)) * inv;
	let length = t1 - t0;
	// Long rays cross empty bricks of voxels in one stride (short ones would only look for them in vain).
	let leaps = length > 6.0;
	var brick = cell >> vec3u(2u);
	var clear = leaps && rc_brick_empty(cell);
	for (var i = 0; i < 160; i++)
	{
		var a = 0u;
		if (clear)
		{
			let least = brick * 4;
			let leave = select(start - vec3f(least), vec3f(least + vec3i(4)) - start, dir > vec3f(0.0)) * inv;
			if (leave.y < leave[a]) { a = 1u; }
			if (leave.z < leave[a]) { a = 2u; }
			if (leave[a] >= length) { break; }
			cell = clamp(vec3i(floor(start + dir * leave[a])), least, least + vec3i(3));
			cell[a] = select(least[a] - 1, least[a] + 4, dir[a] > 0.0);
			tMax = select(start - vec3f(cell), vec3f(cell + vec3i(1)) - start, dir > vec3f(0.0)) * inv;
		}
		else
		{
			if (tMax.y < tMax[a]) { a = 1u; }
			if (tMax.z < tMax[a]) { a = 2u; }
			if (tMax[a] >= length) { break; }
			cell[a] += step[a];
			tMax[a] += inv[a];
		}
		if (rc_outside(cell))
		{
			out.light = glow + rc_sky(dir) * through;
			return out;
		}
		if (leaps)
		{
			let within = cell >> vec3u(2u);
			if (any(within != brick))
			{
				brick = within;
				clear = rc_brick_empty(cell);
				if (clear) { continue; }
			}
		}
		let v = rc_voxel(cell);
		if (v.a > 0.75)
		{
			var front = cell;
			front[a] -= step[a];
			var n = vec3f(0.0);
			n[a] = -f32(step[a]);
			out.light = glow + rc_surface(cell, front, n, v.rgb) * through;
			return out;
		}
		if (v.a > 0.25)
		{
			glow += rc_glow(cell) * through;
			through *= v.rgb;
			if (max(max(through.r, through.g), through.b) < 0.01)
			{
				out.light = glow;
				return out;
			}
		}
	}
	out.light = glow;
	out.through = through;
	return out;
}

// The eight probes of cascade i round `p` (volume voxels) and how much each counts: trilinear, leaving out those `p`
// cannot see (light from a probe on the far side of a wall or pillar would leak round it); all of them if it sees none.
struct Probes
{
	index: array<u32, 8>,
	weight: array<f32, 8>,
};

// The eight probes of cascade i round `p`, in order (corner bits x, y, z), clamped to the cascade.
fn rc_corner_probe(i: u32, p: vec3f, c: u32) -> vec3i
{
	let q = p / f32(1u << i) - 0.5;
	let corner = vec3i(i32(c & 1u), i32((c >> 1u) & 1u), i32(c >> 2u));
	return clamp(vec3i(floor(q)) + corner, vec3i(0), vec3i(rc_dims(i)) - 1);
}

// Which of cascade i's eight probes round `p` it can see (a bit each).
fn rc_visibility(i: u32, p: vec3f) -> u32
{
	var mask = 0u;
	for (var c = 0u; c < 8u; c++)
	{
		if (rc_visible(p, (vec3f(rc_corner_probe(i, p, c)) + 0.5) * f32(1u << i))) { mask |= 1u << c; }
	}
	return mask;
}

fn rc_probes_round(i: u32, p: vec3f, visible: u32) -> Probes
{
	var out: Probes;
	let dims = vec3i(rc_dims(i));
	let q = p / f32(1u << i) - 0.5;
	let f = q - floor(q);
	var total = 0.0;
	var plain: array<f32, 8>;
	for (var c = 0u; c < 8u; c++)
	{
		let corner = vec3i(i32(c & 1u), i32((c >> 1u) & 1u), i32(c >> 2u));
		let w3 = select(1.0 - f, f, corner == vec3i(1));
		let probe = rc_corner_probe(i, p, c);
		out.index[c] = u32(probe.x) + u32(dims.x) * (u32(probe.z) + u32(dims.z) * u32(probe.y));
		let w = w3.x * w3.y * w3.z;
		plain[c] = w;
		let seen = select(0.0, w, (visible & (1u << c)) != 0u);
		out.weight[c] = seen;
		total += seen;
	}
	if (total <= 1e-4)
	{
		out.weight = plain;
		total = 1.0;
	}
	for (var c = 0u; c < 8u; c++) { out.weight[c] /= total; }
	return out;
}

// Cascade i's kept light for direction `dir` (one of cascade i - 1's) from its probes `probes`.
fn rc_sample(i: u32, probes: Probes, dir: u32) -> vec3f
{
	let offset = rc_offset(i) + dir * rc_probes(i);
	var sum = vec3f(0.0);
	for (var c = 0u; c < 8u; c++)
	{
		if (probes.weight[c] > 0.0) { sum += rc_load(offset + probes.index[c]) * probes.weight[c]; }
	}
	return sum;
}

// Where cascade i's (1..rc_cascades-2) probes keep which of the next cascade's probes they see.
fn rc_visibility_offset(i: u32) -> u32
{
	var offset = 0u;
	for (var k = 1u; k < i; k++) { offset += rc_probes(k); }
	return offset;
}

// For each probe of cascade i (1..rc_cascades-2), which of the next cascade's eight probes round it it can see.
@compute @workgroup_size(64)
fn cs_visibility(@builtin(global_invocation_id) gid: vec3u, @builtin(num_workgroups) groups: vec3u)
{
	let i = params.frame.z;
	let dims = rc_dims(i);
	// All probes, or the half the cascades update this frame (as cs_cascade).
	let half = params.frame.w != 0u;
	let thread = gid.x + gid.y * groups.x * 64u;
	if (thread >= select(rc_probes(i), rc_probes(i) / 2u, half)) { return; }
	var id = thread;
	if (half)
	{
		let k = thread % (dims.x / 2u);
		let row = thread / (dims.x / 2u);
		id = row * dims.x + 2u * k + ((row / dims.z + row % dims.z + params.frame.w) & 1u);
	}
	let probe = vec3u(id % dims.x, id / (dims.x * dims.z), (id / dims.x) % dims.z);
	let p = (vec3f(probe) + 0.5) * f32(1u << i);
	// The probe sits on a voxel corner: buried when all eight voxels round the corner are solid.
	var buried = true;
	for (var c = 0u; c < 8u; c++)
	{
		let cell = vec3i(p) - vec3i(i32(c & 1u), i32((c >> 1u) & 1u), i32(c >> 2u));
		if (rc_outside(cell) || rc_voxel(cell).a <= 0.75)
		{
			buried = false;
			break;
		}
	}
	// Coarser probes (far apart, carrying light from far off, already soft) are all taken as seen: looking that far, a few
	// probes' long marches would hold up the whole pass.
	var mask = 255u;
	if (buried) { mask = 256u; }
	else if (i + 1u <= rc_visibility_cascades) { mask = rc_visibility(i + 1u, p); }
	probeVisibility[rc_visibility_offset(i) + id] = mask;
}

// The cascades (from 1) whose probes are looked for, past walls, from the finer cascade's.
const rc_visibility_cascades = 3u;

// Cascade i (1..rc_cascades-1, coarsest first): each invocation is one of its probes and one of cascade i - 1's
// directions, tracing that direction's four children, merging each with the next cascade beyond, and keeping their
// average.
@compute @workgroup_size(64)
fn cs_cascade(@builtin(global_invocation_id) gid: vec3u, @builtin(num_workgroups) groups: vec3u)
{
	let i = params.frame.z;
	let probes = rc_probes(i);
	let dims = rc_dims(i);
	// All probes, or half of them (a checkerboard: every other one along x, offset row by row).
	let half = params.frame.w != 0u;
	let updated = select(probes, probes / 2u, half);
	let thread = gid.x + gid.y * groups.x * 64u;
	if (thread >= updated * rc_dirs(i - 1u)) { return; }
	let parent = thread / updated;
	var probeIndex = thread % updated;
	if (half)
	{
		let k = probeIndex % (dims.x / 2u);
		let row = probeIndex / (dims.x / 2u);
		let y = row / dims.z;
		let z = row % dims.z;
		probeIndex = row * dims.x + 2u * k + ((y + z + params.frame.w) & 1u);
	}
	let id = parent * probes + probeIndex;
	let probe = vec3u(probeIndex % dims.x, probeIndex / (dims.x * dims.z), (probeIndex / dims.x) % dims.z);
	let p = (vec3f(probe) + 0.5) * f32(1u << i);
	let t0 = rc_interval_start(i);
	let t1 = rc_interval_start(i + 1u);
	let top = i + 1u >= rc_cascades;
	var next: Probes;
	if (!top)
	{
		let visible = probeVisibility[rc_visibility_offset(i) + probeIndex];
		if ((visible & 256u) != 0u)
		{
			rc_store(rc_offset(i) + id, vec3f(0.0));
			return;
		}
		next = rc_probes_round(i + 1u, p, visible);
	}
	var sum = vec3f(0.0);
	for (var c = 0u; c < 4u; c++)
	{
		let child = rc_child(i - 1u, parent, c);
		let dir = rc_direction(i, child);
		let seg = rc_trace(p, dir, t0, t1);
		var beyond = rc_sky(dir);
		if (!top) { beyond = rc_sample(i + 1u, next, child); }
		sum += seg.light + seg.through * beyond;
	}
	rc_store(rc_offset(i) + id, sum * 0.25);
}

// Whether the straight line from `start` to `end` (volume voxels) crosses no solid voxel before reaching it.
fn rc_visible(start: vec3f, end: vec3f) -> bool
{
	let delta = end - start;
	let dist = length(delta);
	if (dist < 1e-4) { return true; }
	let dir = delta / dist;
	var cell = vec3i(floor(start));
	let step = vec3i(select(vec3i(-1), vec3i(1), dir > vec3f(0.0)));
	let inv = select(vec3f(1e9), 1.0 / abs(dir), abs(dir) > vec3f(1e-6));
	var tMax = select(start - vec3f(cell), vec3f(cell + vec3i(1)) - start, dir > vec3f(0.0)) * inv;
	for (var k = 0; k < 200; k++)
	{
		var a = 0u;
		if (tMax.y < tMax[a]) { a = 1u; }
		if (tMax.z < tMax[a]) { a = 2u; }
		if (tMax[a] >= dist - 1e-3) { return true; }
		cell[a] += step[a];
		tMax[a] += inv[a];
		if (!rc_outside(cell) && rc_voxel(cell).a > 0.75) { return false; }
	}
	return true;
}

// Cascade 0: every open voxel looks along the six axes over [0, 1) and merges with cascade 1 beyond (from the probes it
// can see, so light does not come through a wall from a probe on its far side), writing the volume's light.
@compute @workgroup_size(4, 4, 4)
fn cs_gather(@builtin(global_invocation_id) gid: vec3u)
{
	// All voxels, or half of them (every other one along x, offset row by row; the dispatch is half as wide).
	var local = vec3i(gid);
	if (params.frame.w != 0u)
	{
		local.x = local.x * 2 + i32((u32(local.y + local.z) + params.frame.w) & 1u);
	}
	if (any(local >= indirect_size)) { return; }
	let world = params.origin.xyz + local;
	let wrapped = indirect_wrap(world);
	if (textureLoad(indirectVoxelTex, wrapped, 0).a > 0.75) { return; }
	let centre = vec3f(local) + 0.5;

	// Cascade 1's probes round this voxel (those it can see; all of them with nothing solid next to it, as the sun cache
	// says, or not yet known).
	let cached = sunCache[indirect_index(wrapped)];
	var visible = 255u;
	if (cached.y != indirect_tag(world) || unpack4x8unorm(cached.x).a > 0.5) { visible = rc_visibility(1u, centre); }
	let next = rc_probes_round(1u, centre, visible);
	var sum = vec3f(0.0);
	var sumDir = vec3f(0.0);
	var sumWeight = 0.0;
	for (var face = 0u; face < 6u; face++)
	{
		let dir = rc_direction(0u, face);
		let seg = rc_trace(centre, dir, 0.0, 1.0);
		let light = seg.light + seg.through * rc_sample(1u, next, face);
		sum += light;
		let lum = dot(light, vec3f(0.2126, 0.7152, 0.0722));
		sumDir += dir * lum;
		sumWeight += lum;
	}
	let avgLight = sum / 6.0;
	let avgDir = select(vec3f(0.0), sumDir / sumWeight, sumWeight > 1e-5);
	let c = clamp(avgLight, vec3f(0.0), vec3f(64.0));
	indirectGrid[indirect_index(wrapped)] = vec4u(pack2x16float(c.rg), pack2x16float(vec2f(c.b, 12.0)),
		pack4x8snorm(vec4f(clamp(avgDir, vec3f(-1.0), vec3f(1.0)), 0.0)), indirect_tag(world));
}

// Whether the sun reaches an open voxel (its tint through see-through voxels), for an eighth of the volume a frame.
@compute @workgroup_size(4, 4, 4)
fn cs_sun(@builtin(global_invocation_id) gid: vec3u)
{
	let phase = params.frame.y;
	let sub = vec3i(i32(phase & 1u), i32((phase >> 1u) & 1u), i32((phase >> 2u) & 1u));
	let local = vec3i(gid) * 2 + sub;
	if (any(local >= indirect_size)) { return; }
	let world = params.origin.xyz + local;
	let wrapped = indirect_wrap(world);
	let here = textureLoad(indirectVoxelTex, wrapped, 0);
	if (here.a > 0.75) { return; }
	var through = vec3f(0.0);
	let sun = frame.sunDirection.xyz;
	if (sun.y > 0.02)
	{
		through = vec3f(1.0);
		if (here.a > 0.25) { through *= here.rgb; }
		// From voxel to voxel towards the sun until out of the volume (blocked by a solid voxel).
		var cell = local;
		let step = vec3i(select(vec3i(-1), vec3i(1), sun > vec3f(0.0)));
		let inv = select(vec3f(1e9), 1.0 / abs(sun), abs(sun) > vec3f(1e-6));
		var tMax = 0.5 * inv;
		let start = vec3f(local) + 0.5;
		var brick = cell >> vec3u(2u);
		var clear = rc_brick_empty(cell);
		for (var i = 0; i < 160; i++)
		{
			var a = 0u;
			if (clear)
			{
				// Across an empty brick in one stride.
				let least = brick * 4;
				let leave = select(start - vec3f(least), vec3f(least + vec3i(4)) - start, sun > vec3f(0.0)) * inv;
				if (leave.y < leave[a]) { a = 1u; }
				if (leave.z < leave[a]) { a = 2u; }
				cell = clamp(vec3i(floor(start + sun * leave[a])), least, least + vec3i(3));
				cell[a] = select(least[a] - 1, least[a] + 4, sun[a] > 0.0);
				tMax = select(start - vec3f(cell), vec3f(cell + vec3i(1)) - start, sun > vec3f(0.0)) * inv;
			}
			else
			{
				if (tMax.y < tMax[a]) { a = 1u; }
				if (tMax.z < tMax[a]) { a = 2u; }
				cell[a] += step[a];
				tMax[a] += inv[a];
			}
			if (rc_outside(cell)) { break; }
			let within = cell >> vec3u(2u);
			if (any(within != brick))
			{
				brick = within;
				clear = rc_brick_empty(cell);
				if (clear) { continue; }
			}
			let v = rc_voxel(cell);
			if (v.a > 0.75)
			{
				through = vec3f(0.0);
				break;
			}
			if (v.a > 0.25)
			{
				through *= v.rgb;
				if (max(max(through.r, through.g), through.b) < 0.01)
				{
					through = vec3f(0.0);
					break;
				}
			}
		}
	}
	// Whether any of its 26 neighbours is solid (else the gather sees every probe round it without looking).
	var nearSolid = false;
	for (var n = 0; n < 27; n++)
	{
		let cell = local + vec3i(n % 3, n / 9, (n / 3) % 3) - 1;
		if (!rc_outside(cell) && rc_voxel(cell).a > 0.75)
		{
			nearSolid = true;
			break;
		}
	}
	sunCache[indirect_index(wrapped)] = vec2u(pack4x8unorm(vec4f(through, select(0.0, 1.0, nearSolid))), indirect_tag(world));
}
