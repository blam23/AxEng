// Shared by every microvoxel pass: the frame's uniforms, the volume, parts and materials, and ray tracing. Lengths are
// in voxels unless said otherwise.

struct Frame
{
	camera: vec4f,	// w: near plane
	forward: vec4f,	// w: how far along x the lens has moved the eye from where it stands
	right: vec4f,	// w: tangent of half the horizontal field of view
	up: vec4f,	// w: tangent of half the vertical field of view
	previousCamera: vec4f,	// w: the same along z
	previousTangents: vec4f,	// xy: last frame's; z: 0 when there is no last frame; w: how many times as long a settled face waits to be lit
	jitter: vec4f,	// xy: this frame's, in clip space; for depth of field z: how far something very close is spread (pixels, times its distance), w: one over the distance that is sharp
	sun: vec4f,	// towards the sun; w: tangent of its angular radius
	sunColour: vec4f,	// light on a surface facing it, over pi; w: voxels a metre
	skyTop: vec4f,	// w: clouds
	skyHorizon: vec4f,	// w: stars
	background: vec4f,	// w: active wake count
	cut: vec4f,	// what stands between this point and the camera is left out of the picture; w: radius (0 off)
	fog: vec4f,	// density a metre, height it falls off over (metres), base height (voxels), scatter of lights
	volume: vec4u,	// size in voxels; w: where macro cells start in `grid`
	movers: vec4i,	// the coarse grid's origin; w: its cell size
	size: vec4u,	// width, height, frame, parts
	lightGrid: vec4u,	// cells along x and z, cell size, lights
	table: vec4u,	// bucket mask, rays a face (3 + lights sampled), debug view, edits
	limits: vec4f,	// history of bounced light, sun shadows and light shadows (frames); bounce distance
	edits: array<vec4f, 8>,	// recently changed balls: light there is gathered afresh
	cuts: array<vec4f, 3>,	// more of `cut`, the first with no radius ending them
	finish: vec4f,	// exposure, vignette, seconds, cells of marks along x (0 for no marks)
	styles: array<vec4f, 32>,	// how groups of parts stand out: outline colour and strength; lift, fill light
	weather: vec4f,	// how wet the ground is, how strong bounced light is, shocks, how hard it rains
	shocks: array<vec4f, 16>,	// two each: centre and radius; width, strength, and the centre's place in the picture
	openings: array<vec4f, 8>,	// two each: the low and high corners of a box left out of the picture; w of the low: 0 for no more
	tilt: vec4f,	// tilt-shift: the most blur, the middle of what is sharp, how much is, and how far the rest takes to soften; of the picture's height
	tiltDepth: vec4f,	// x: how much that goes by where a thing stands; yz: which way water drifts; w: how much its foam shines
	maskOrigin: vec4f,	// xy: origin in voxels (x, z); z: cell size; w: 1 when active, 2 when it slopes from one cell's middle to the next
	maskSize: vec4u,	// xy: cells along x and z (up to 32); z: frames from one lighting of a face to the next; w: steps through the fog
	maskHeights: array<vec4u, 128>,	// two packed u16 cut heights per u32 (0xffff = uncut)
	maskSection: vec4f,	// what a sloping mask lays bare: the height it is darkest at, and the one it is brightest at
	maskLight: vec4f,	// the light on it, as seen
	wakes: array<vec4f, 16>,	// xy: centre xz (voxels), z: radius, w: strength
	shadowTint: vec4f,	// rgb: split-tone tint for shadows; w: heat haze strength
	highlightTint: vec4f,	// rgb: split-tone tint for highlights; w: the height nothing in the volume reaches
};

struct Material
{
	colour: vec4f,	// w: how much brightness varies from voxel to voxel
	emission: vec4f,	// w: how much it mirrors
	more: vec4f,	// x: how much its surface ripples; yzw: its colour where it is shallow
	finish: vec4f,	// x: how much it mirrors in its own colour; y: how much its glow swells and fades; z: times a second; w: viscous crust flow
};

struct Part
{
	row0: vec4f,	// part voxels to world voxels: scale, rotation and translation
	row1: vec4f,
	row2: vec4f,
	info: vec4u,	// model, generation | group << 8 | style << 28, tint, flags (1: seen by light) | emission in 16ths << 8
};

@group(0) @binding(0) var<uniform> frame: Frame;
@group(0) @binding(1) var<uniform> palette: array<Material, 256>;
@group(0) @binding(2) var<storage, read> grid: array<u32>;	// a brick: 0, uniform | material, or 1 + slot
@group(0) @binding(3) var<storage, read> occupancy: array<u32>;
@group(0) @binding(4) var<storage, read> materials: array<u32>;
@group(0) @binding(5) var<storage, read> models: array<u32>;	// 4 words a model: size, occupancy, materials; then data
@group(0) @binding(6) var<storage, read> parts: array<Part>;

const uniformBrick = 0x80000000u;
const noFace = 0xffffffffu;
const keyValid = 0x40000000u;
const keyPart = 0x80000000u;

struct Hit
{
	t: f32,
	voxel: vec3i,
	face: u32,	// axis * 2, + 1 when it faces up the axis
	hit: bool,
};

fn face_normal(face: u32) -> vec3f
{
	let n = select(-1.0, 1.0, (face & 1u) != 0u);
	return vec3f(select(0.0, n, face < 2u), select(0.0, n, (face >> 1u) == 1u), select(0.0, n, face >= 4u));
}

fn inside_cut(point: vec3f, cut: vec4f) -> bool
{
	let p = point - cut.xyz;
	let along = dot(p, -frame.forward.xyz);
	let aside = p + frame.forward.xyz * along;
	return along > 0.0 && p.y > 0.0 && dot(aside, aside) < cut.w * cut.w;
}

fn cut_cylinder(voxel: vec3i) -> bool
{
	let p = vec3f(voxel) + 0.5;
	if (frame.cut.w > 0.0 && inside_cut(p, frame.cut)) { return true; }
	for (var i = 0u; i < 3u; i++)
	{
		if (frame.cuts[i].w <= 0.0) { break; }
		if (inside_cut(p, frame.cuts[i])) { return true; }
	}
	return false;
}

fn mask_height(cell: vec2i) -> u32
{
	let idx = u32(cell.y) * frame.maskSize.x + u32(cell.x);
	return (frame.maskHeights[idx >> 3u][(idx >> 1u) & 3u] >> ((idx & 1u) * 16u)) & 0xffffu;
}

// Where a sloping mask's cell middles lie round a place: the one before it in xy, and how far it is to the next in zw.
fn mask_place(at: vec2f) -> vec4f
{
	let q = (at - frame.maskOrigin.xy) / frame.maskOrigin.z - 0.5;
	return vec4f(floor(q), fract(q));
}

fn mask_holds(cell: vec2i) -> bool { return all(cell >= vec2i(0)) && all(cell + 1 < vec2i(frame.maskSize.xy)); }

// The four heights round it, in the order in which `mask_slope` takes them.
fn mask_corners(cell: vec2i) -> vec4f
{
	return vec4f(f32(mask_height(cell)), f32(mask_height(cell + vec2i(1, 0))), f32(mask_height(cell + vec2i(0, 1))), f32(mask_height(cell + vec2i(1, 1))));
}

fn mask_slope(h: vec4f, f: vec2f) -> f32 { return mix(mix(h.x, h.y, f.x), mix(h.z, h.w, f.x), f.y); }

// Whether a sloping mask cuts a voxel away.
fn slope_cuts(voxel: vec3i) -> bool
{
	let place = mask_place(vec2f(voxel.xz) + 0.5);
	let cell = vec2i(place.xy);
	return mask_holds(cell) && f32(voxel.y) + 0.5 >= mask_slope(mask_corners(cell), place.zw);
}

fn cut_away(voxel: vec3i) -> bool
{
	if (cut_cylinder(voxel)) { return true; }
	let p = vec3f(voxel) + 0.5;
	for (var i = 0u; i < 4u; i++)
	{
		let low = frame.openings[i * 2u];
		if (low.w <= 0.0) { break; }
		if (all(p >= low.xyz) && all(p < frame.openings[i * 2u + 1u].xyz)) { return true; }
	}
	if (frame.maskOrigin.w > 1.5) { return slope_cuts(voxel); }
	if (frame.maskOrigin.w > 0.0)
	{
		let cell = vec2i(floor((vec2f(f32(voxel.x), f32(voxel.z)) - frame.maskOrigin.xy) / frame.maskOrigin.z));
		if (cell.x >= 0 && cell.y >= 0 && cell.x < i32(frame.maskSize.x) && cell.y < i32(frame.maskSize.y))
		{
			let cutY = mask_height(cell);
			if (cutY < 0xffffu && voxel.y >= i32(cutY)) { return true; }
		}
	}
	return false;
}

// True when every voxel in the [lo, lo + size - 1] cube is cut away by an opening box or height mask.
fn box_cut_away(lo: vec3i, size: i32) -> bool
{
	let boxMin = vec3f(lo) + 0.5;
	let boxMax = vec3f(lo + vec3i(size - 1)) + 0.5;
	for (var i = 0u; i < 4u; i++)
	{
		let low = frame.openings[i * 2u];
		if (low.w <= 0.0) { break; }
		if (all(boxMin >= low.xyz) && all(boxMax < frame.openings[i * 2u + 1u].xyz)) { return true; }
	}
	if (frame.maskOrigin.w > 1.5)
	{
		// Between four middles no height is above all of its corners. A box that spans more of them is looked at voxel by voxel.
		let low = mask_place(boxMin.xz);
		let high = mask_place(boxMax.xz);
		let cell = vec2i(low.xy);
		if (any(low.xy != high.xy) || !mask_holds(cell)) { return false; }
		let h = mask_corners(cell);
		let most = max(max(mask_slope(h, low.zw), mask_slope(h, high.zw)), max(mask_slope(h, vec2f(low.z, high.w)), mask_slope(h, vec2f(high.z, low.w))));
		return boxMin.y >= most;
	}
	if (frame.maskOrigin.w > 0.0)
	{
		let c0 = vec2i(floor((vec2f(f32(lo.x), f32(lo.z)) - frame.maskOrigin.xy) / frame.maskOrigin.z));
		let c1 = vec2i(floor((vec2f(f32(lo.x + size - 1), f32(lo.z + size - 1)) - frame.maskOrigin.xy) / frame.maskOrigin.z));
		if (all(c0 == c1) && c0.x >= 0 && c0.y >= 0 && c0.x < i32(frame.maskSize.x) && c0.y < i32(frame.maskSize.y))
		{
			let cutY = mask_height(c0);
			if (cutY < 0xffffu && lo.y >= i32(cutY)) { return true; }
		}
	}
	return false;
}

fn safe_direction(d: vec3f) -> vec3f { return select(d, vec3f(1e-6), abs(d) < vec3f(1e-6)); }

// One loop over cells of 32, 8 and 1 voxels: each step crosses the largest empty cell the ray is in.
// cutMode: 0 = no cutting, 1 = cylinder cuts only, 2 = full cutting with brick-level box/mask skip.
fn trace_volume_cut(o: vec3f, direction: vec3f, tMax: f32, cutMode: u32) -> Hit
{
	let d = safe_direction(direction);
	let inv = 1.0 / d;
	let positive = select(vec3i(0), vec3i(1), d > vec3f(0.0));
	let bricks = vec3i(frame.volume.xyz) / 8;
	let macros = bricks / 4;
	// There is nothing to find above the highest thing there is.
	let limit = vec3i(i32(frame.volume.x), i32(frame.highlightTint.w), i32(frame.volume.z));
	var out: Hit;
	out.hit = false;
	out.t = tMax;
	// Where the ray enters the volume, and through which side.
	let sides = (vec3f(select(limit, vec3i(0), positive == vec3i(1))) - o) * inv;
	let entry = max(sides.x, max(sides.y, sides.z));
	var t = max(0.0, entry);
	var axis = select(select(2u, 0u, sides.x >= sides.z), 1u, sides.y >= sides.x && sides.y >= sides.z);
	var cell = vec3i(floor(o + d * t));
	// On the side it enters by, rounding must not leave it just outside.
	if (entry > 0.0) { cell = select(cell, select(limit - 1, vec3i(0), positive == vec3i(1)), vec3u(0u, 1u, 2u) == vec3u(axis)); }
	// Analytically skip cutaway opening boxes the ray starts inside (inset by 1 voxel so boundary face normals stay exact).
	if (cutMode == 2u)
	{
		for (var k = 0u; k < 4u; k++)
		{
			let low = frame.openings[k * 2u];
			if (low.w <= 0.0) { break; }
			let sLow = low.xyz + 1.0;
			let sHigh = frame.openings[k * 2u + 1u].xyz - 1.0;
			if (any(sLow >= sHigh)) { continue; }
			let t0 = (sLow - o) * inv;
			let t1 = (sHigh - o) * inv;
			let enterBox = max(min(t0.x, t1.x), max(min(t0.y, t1.y), min(t0.z, t1.z)));
			let exitBox = min(max(t0.x, t1.x), min(max(t0.y, t1.y), max(t0.z, t1.z)));
			if (enterBox <= t && exitBox > t)
			{
				t = exitBox;
				cell = vec3i(floor(o + d * t));
			}
		}
	}
	for (var i = 0; i < 512; i++)
	{
		if (t > tMax || any(cell < vec3i(0)) || any(cell >= limit)) { break; }
		var size = 1;
		let m = cell >> vec3u(5u);
		if (grid[frame.volume.w + u32(m.x + macros.x * (m.z + macros.z * m.y))] == 0u) { size = 32; }
		else
		{
			let b = cell >> vec3u(3u);
			let brick = grid[u32(b.x + bricks.x * (b.z + bricks.z * b.y))];
			if (brick == 0u || (cutMode == 2u && box_cut_away(b * 8, 8))) { size = 8; }
			else
			{
				let isUniform = (brick & uniformBrick) != 0u;
				let oct = u32(((cell.x >> 2) & 1) | (((cell.z >> 2) & 1) << 1) | (((cell.y >> 2) & 1) << 2));
				if (!isUniform && (brick & (1u << (23u + oct))) == 0u) { size = 4; }
				else
				{
					let l = vec3u(cell & vec3i(7));
					let bit = l.x + 8u * (l.z + 8u * l.y);
					var solid = isUniform;
					if (!solid) { solid = (occupancy[((brick & 0x7fffffu) - 1u) * 16u + (bit >> 5u)] & (1u << (bit & 31u))) != 0u; }
					if (solid && cutMode == 1u) { solid = !cut_cylinder(cell); }
					else if (solid && cutMode == 2u) { solid = !cut_away(cell); }
					if (solid)
					{
						out.t = t;
						out.voxel = cell;
						out.hit = true;
						out.face = axis * 2u + select(0u, 1u, d[axis] <= 0.0);
						break;
					}
				}
			}
		}
		let lo = cell & vec3i(-size);
		let exits = (vec3f(lo + positive * size) - o) * inv;
		let next = min(exits.x, min(exits.y, exits.z));
		t = max(t, next);
		cell = clamp(vec3i(floor(o + d * t)), lo, lo + vec3i(size - 1));
		if (exits.x == next) { axis = 0u; cell.x = select(lo.x - 1, lo.x + size, positive.x == 1); }
		else if (exits.y == next) { axis = 1u; cell.y = select(lo.y - 1, lo.y + size, positive.y == 1); }
		else { axis = 2u; cell.z = select(lo.z - 1, lo.z + size, positive.z == 1); }
	}
	return out;
}

fn trace_volume(o: vec3f, direction: vec3f, tMax: f32, cutting: bool) -> Hit
{
	return trace_volume_cut(o, direction, tMax, select(0u, 2u, cutting));
}

fn volume_solid(voxel: vec3i) -> bool
{
	if (any(voxel < vec3i(0)) || any(voxel >= vec3i(frame.volume.xyz))) { return false; }
	let bricks = vec3i(frame.volume.xyz) / 8;
	let b = voxel >> vec3u(3u);
	let brick = grid[u32(b.x + bricks.x * (b.z + bricks.z * b.y))];
	if (brick == 0u) { return false; }
	if ((brick & uniformBrick) != 0u) { return true; }
	let l = vec3u(voxel & vec3i(7));
	let bit = l.x + 8u * (l.z + 8u * l.y);
	return (occupancy[((brick & 0x7fffffu) - 1u) * 16u + (bit >> 5u)] & (1u << (bit & 31u))) != 0u;
}

fn volume_material(voxel: vec3i) -> u32
{
	if (any(voxel < vec3i(0)) || any(voxel >= vec3i(frame.volume.xyz))) { return 0u; }
	let bricks = vec3i(frame.volume.xyz) / 8;
	let b = voxel >> vec3u(3u);
	let brick = grid[u32(b.x + bricks.x * (b.z + bricks.z * b.y))];
	if (brick == 0u) { return 0u; }
	if ((brick & uniformBrick) != 0u) { return brick & 255u; }
	let l = vec3u(voxel & vec3i(7));
	let index = l.x + 8u * (l.z + 8u * l.y);
	return (materials[((brick & 0x7fffffu) - 1u) * 128u + (index >> 2u)] >> ((index & 3u) * 8u)) & 255u;
}

fn model_size(model: u32) -> vec3u
{
	let packed = models[model * 4u];
	return vec3u(packed & 255u, (packed >> 8u) & 255u, (packed >> 16u) & 255u);
}

fn model_solid(model: u32, index: u32) -> bool
{
	return (models[models[model * 4u + 1u] + (index >> 5u)] & (1u << (index & 31u))) != 0u;
}

fn model_material(model: u32, index: u32) -> u32
{
	return (models[models[model * 4u + 2u] + (index >> 2u)] >> ((index & 3u) * 8u)) & 255u;
}

fn part_point(part: Part, p: vec3f) -> vec3f
{
	let h = vec4f(p, 1.0);
	return vec3f(dot(part.row0, h), dot(part.row1, h), dot(part.row2, h));
}

fn part_vector(part: Part, v: vec3f) -> vec3f
{
	return vec3f(dot(part.row0.xyz, v), dot(part.row1.xyz, v), dot(part.row2.xyz, v));
}

// The squared scale of each of the model's axes.
fn part_scale2(part: Part) -> vec3f
{
	return max(part.row0.xyz * part.row0.xyz + part.row1.xyz * part.row1.xyz + part.row2.xyz * part.row2.xyz, vec3f(1e-6));
}

// The rotation's transpose undoes it, and the scale is divided out.
fn to_part_point(part: Part, p: vec3f) -> vec3f
{
	let v = p - vec3f(part.row0.w, part.row1.w, part.row2.w);
	return (part.row0.xyz * v.x + part.row1.xyz * v.y + part.row2.xyz * v.z) / part_scale2(part);
}

// How much a glow swells and fades just now; `phase` sets one voxel's turn against another's.
fn pulsing(material: Material, phase: f32) -> f32
{
	if (material.finish.y <= 0.0) { return 1.0; }
	return 1.0 + material.finish.y * sin(frame.finish.z * material.finish.z * 6.2831853 + phase);
}

fn hash_u32(v: u32) -> u32
{
	let state = v * 747796405u + 2891336453u;
	let word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

fn unit(v: u32) -> f32 { return f32(v >> 8u) / 16777216.0; }

fn lattice(p: vec2f) -> f32 { return unit(hash_u32((u32(i32(p.x)) * 73856093u) ^ (u32(i32(p.y)) * 19349663u))); }

fn noise(p: vec2f) -> f32
{
	let i = floor(p);
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	return mix(mix(lattice(i), lattice(i + vec2f(1.0, 0.0)), u.x), mix(lattice(i + vec2f(0.0, 1.0)), lattice(i + 1.0), u.x), u.y);
}

// Each layer of noise is turned against the one before, or their squares line up and show.
const turned = mat2x2f(0.8, 0.6, -0.6, 0.8);

// A smooth wandering, each way from -1 to 1. Noise would do it in squares, which show in anything it bends.
fn wander(q: vec2f) -> vec2f
{
	let a = dot(q, vec2f(0.53, 0.31));
	let b = dot(q, vec2f(-0.29, 0.61));
	return vec2f(sin(a + 1.3 * sin(b * 0.71 + 1.0)), sin(b + 1.3 * sin(a * 0.83 + 4.0)));
}

// Cloud cover (x) and thickness (y) at a horizontal point in metres, both 0 to 1.
fn cloud_cover(at: vec2f, time: f32, clouds: f32, storm: f32) -> vec2f
{
	let speed = 1.0 + storm * 2.4;
	var q = turned * (at * (0.23 + 0.05 * storm) + wander(at * 0.55) * (0.3 + 0.15 * storm)) + vec2f(time * 0.035 * speed, time * 0.02 * speed);
	var cover = 0.0;
	var part = 0.52;
	for (var i = 0; i < 4; i++)
	{
		cover += noise(q) * part;
		q = turned * q * 2.07 + 11.0;
		part *= 0.5;
	}
	let edge = 0.66 - max(clouds, storm) * 0.42 - storm * 0.16;
	let thick = smoothstep(edge + 0.16, edge + 0.52, cover);
	return vec2f(smoothstep(edge, edge + 0.42, cover), thick);
}

// How much of the sun gets past the drifting clouds at a world point in voxels.
fn cloud_sun(p: vec3f) -> f32
{
	let clouds = frame.skyTop.w;
	let storm = clamp(frame.weather.w, 0.0, 1.0);
	if (clouds <= 0.0 && storm <= 0.0) { return 1.0; }
	let at = p.xz / frame.sunColour.w + frame.sun.xz / max(frame.sun.y, 0.25) * 9.0;
	let cover = cloud_cover(at, frame.finish.z, clouds, storm).x;
	return 1.0 - cover * clamp(max(clouds, storm), 0.0, 1.0) * 0.42;
}

fn sky(d: vec3f) -> vec3f
{
	return mix(frame.skyHorizon.rgb, frame.skyTop.rgb, sqrt(clamp(d.y, 0.0, 1.0)));
}

// A key names one face of one voxel, of the volume or of a part.
struct Surface
{
	point: vec3f,	// the face's middle, just off it
	normal: vec3f,
	tangent: vec3f,
	bitangent: vec3f,
	colour: vec3f,
	emission: vec3f,
	part: bool,
	special: bool,
};

fn voxel_tint(seed: u32, variation: f32) -> f32 { return 1.0 + variation * (unit(hash_u32(seed)) - 0.5) * 2.0; }

fn volume_key(voxel: vec3i, face: u32) -> vec2u
{
	return vec2u(u32(voxel.x) | (u32(voxel.z) << 16u), u32(voxel.y) | (face << 18u) | keyValid);
}

fn key_face(key: vec2u) -> u32 { return (key.y >> 18u) & 7u; }

fn key_voxel(key: vec2u) -> vec3i
{
	if ((key.y & keyPart) == 0u) { return vec3i(i32(key.x & 0xffffu), i32(key.y & 0x3ffu), i32(key.x >> 16u)); }
	let size = model_size(parts[key.x & 0xffffffu].info.x);
	let index = key.y & 0x3ffffu;
	return vec3i(i32(index % size.x), i32(index / (size.x * size.z)), i32(index / size.x % size.z));
}

fn surface_of(key: vec2u) -> Surface
{
	var s: Surface;
	let face = key_face(key);
	let voxel = key_voxel(key);
	let local = vec3f(voxel) + 0.5;
	let n = face_normal(face);
	let u = select(vec3f(1.0, 0.0, 0.0), vec3f(0.0, 1.0, 0.0), face < 2u);
	let v = abs(cross(n, u));
	s.part = (key.y & keyPart) != 0u;
	if (s.part)
	{
		let part = parts[key.x & 0xffffffu];
		let material = palette[model_material(part.info.x, key.y & 0x3ffffu)];
		s.point = part_point(part, local + n * 0.52);
		s.normal = normalize(part_vector(part, n));
		s.tangent = normalize(part_vector(part, u));
		s.bitangent = normalize(part_vector(part, v));
		s.colour = material.colour.rgb * unpack4x8unorm(part.info.z).rgb * voxel_tint(key.y & 0x3ffffu, material.colour.w);
		s.emission = material.emission.rgb * unpack4x8unorm(part.info.z).rgb * (f32(part.info.w >> 8u) / 16.0 * pulsing(material, local.y * -0.35));
		s.special = false;
	}
	else
	{
		// A loose particle's key holds its own material above the height; a voxel of the volume has none there.
		let carried = (key.y >> 10u) & 255u;
		let material = palette[select(volume_material(voxel), carried, carried != 0u)];
		s.point = local + n * 0.52;
		s.normal = n;
		s.tangent = u;
		s.bitangent = v;
		s.colour = material.colour.rgb * voxel_tint(key.x ^ ((key.y & 0x3ffffu) * 2654435761u), material.colour.w);
		s.emission = material.emission.rgb * pulsing(material, f32((voxel.x + voxel.z) & 63) * 0.3);
		s.special = material.emission.w > 0.02 || material.finish.w > 0.0 || material.more.x > 0.0;
	}
	return s;
}
