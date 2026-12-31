// Pieces of an interface made of voxels: plates (panels, buttons, bars), vessels, models, fields (maps) and chains. Each is
// a rectangle whose pixels follow a ray through its voxels. All are seen from in front and a little above, so what stands up
// shows the side below it. Lengths are in cells unless said otherwise; y goes down the screen.

struct View
{
	size: vec4f,	// pixels; seconds; 1 when colours must be encoded as sRGB
	lamp: vec4f,	// a light that moves (the pointer): place in pixels, how far it reaches, strength
	lampColour: vec4f,
	key: vec4f,	// towards the light that stays, z out of the screen; how far up the screen a cell of height goes, of its width
};

struct Piece
{
	rect: vec4f,	// pixels: x, y, width, height
	clip: vec4f,	// pixels: left, top, right, bottom; none when right < left
	core: vec4f,
	rim: vec4f,
	fill: vec4f,
	extra: vec4f,
	a: vec4f,
	b: vec4f,
	turn: vec4f,
	look: vec4f,	// z, pixels to a cell, kind, seed
};

@group(0) @binding(0) var<uniform> view: View;
@group(0) @binding(1) var<storage, read> pieces: array<Piece>;
@group(0) @binding(2) var<storage, read> words: array<u32>;	// models and fields

const plateKind = 0u;
const vesselKind = 1u;
const modelKind = 2u;
const fieldKind = 3u;
const chainKind = 4u;
const shadowKind = 5u;
const glowKind = 6u;

struct Out
{
	@builtin(position) position: vec4f,
	@location(0) @interpolate(flat) piece: u32,
};

@vertex
fn vs_piece(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> Out
{
	let piece = pieces[instance];
	let kind = u32(piece.look.z);
	var low = piece.rect.xy;
	var high = piece.rect.xy + piece.rect.zw;
	if (kind == plateKind) { low.y -= (max(max(piece.a.y, piece.a.z), piece.b.y) + 2.0) * piece.look.y * view.key.w; }
	if (kind == chainKind) { low.y -= (piece.b.y + 1.0) * piece.look.y * view.key.w; }
	if (kind == shadowKind || kind == glowKind) { low -= piece.a.x; high += piece.a.x; }
	let corner = vec2f(f32(vertex == 1u || vertex == 2u || vertex == 4u), f32(vertex == 2u || vertex == 4u || vertex == 5u));
	let at = mix(low, high, corner);
	var out: Out;
	// The same depth as shapes and sprites have, so that all of them stack by z.
	out.position = vec4f(at.x / view.size.x * 2.0 - 1.0, 1.0 - at.y / view.size.y * 2.0, 0.5 + atan(piece.look.x) / 3.141592653589793, 1.0);
	out.piece = instance;
	return out;
}

fn hash_u32(v: u32) -> u32
{
	let state = v * 747796405u + 2891336453u;
	let word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}
fn chance(p: vec3i) -> f32 { return f32(hash_u32((u32(p.x) * 73856093u) ^ (u32(p.y) * 19349663u) ^ (u32(p.z) * 83492791u)) >> 8u) / 16777216.0; }

fn drift(p: vec3f) -> f32
{
	let i = vec3i(floor(p));
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	let near = mix(mix(chance(i), chance(i + vec3i(1, 0, 0)), u.x), mix(chance(i + vec3i(0, 1, 0)), chance(i + vec3i(1, 1, 0)), u.x), u.y);
	let far = mix(mix(chance(i + vec3i(0, 0, 1)), chance(i + vec3i(1, 0, 1)), u.x), mix(chance(i + vec3i(0, 1, 1)), chance(i + vec3i(1, 1, 1)), u.x), u.y);
	return mix(near, far, u.z);
}

fn linear(c: vec3f) -> vec3f { return pow(max(c, vec3f(0.0)), vec3f(2.2)); }

fn shown(c: vec3f) -> vec3f
{
	// Bright things turn paler rather than flat.
	let peak = max(c.r, max(c.g, c.b));
	let out = clamp(mix(c, vec3f(peak), clamp((peak - 1.0) * 0.16, 0.0, 0.5)), vec3f(0.0), vec3f(1.0));
	if (view.size.w > 0.0) { return select(1.055 * pow(out, vec3f(1.0 / 2.4)) - 0.055, out * 12.92, out <= vec3f(0.0031308)); }
	return out;
}

// What a voxel's side looks like: a light that stays, one that moves with the pointer, and what comes from everywhere.
fn lit(colour: vec3f, normal: vec3f, pixel: vec2f, height: f32, open: f32, sunny: f32, gloss: f32, glow: vec3f) -> vec3f
{
	let above = 0.5 + 0.5 * dot(normal, normalize(vec3f(0.0, -0.45, 0.9)));
	var light = vec3f(0.34, 0.37, 0.44) * (above * open);
	light += vec3f(1.12, 1.04, 0.92) * (max(dot(normal, view.key.xyz), 0.0) * sunny);
	var shine = pow(max(dot(normal, normalize(view.key.xyz + vec3f(0.0, 0.0, 1.0))), 0.0), 26.0) * sunny * gloss * 0.1;
	let to = vec3f(view.lamp.xy - pixel, max(view.lamp.z * 0.38 - height, 4.0));
	let far = length(to);
	let falls = view.lamp.w / (1.0 + far * far / (view.lamp.z * view.lamp.z * 0.16));
	light += view.lampColour.rgb * (max(dot(normal, to / far), 0.0) * falls * (0.4 + 0.6 * open));
	shine += pow(max(dot(normal, normalize(to / far + vec3f(0.0, 0.0, 1.0))), 0.0), 34.0) * falls * gloss * 0.3;
	return colour * light + vec3f(shine) * (0.25 + colour) + glow;
}

// ---- things that are a height for every cell ----

struct Column
{
	height: f32,	// below 0 for nothing there
	colour: vec3f,
	glow: vec3f,
	alpha: f32,
	calm: bool,	// nothing near it stands higher
};

fn cells_of(piece: Piece) -> vec2f { return max(round(piece.rect.zw / piece.look.y), vec2f(1.0)); }

fn plate_column(piece: Piece, cell: vec2i) -> Column
{
	var out: Column;
	out.height = -1.0;
	let count = vec2i(cells_of(piece));
	if (any(cell < vec2i(0)) || any(cell >= count)) { return out; }
	let side = min(cell, count - 1 - cell);
	let cut = i32(piece.b.w);
	if (side.x + side.y < cut) { return out; }
	var edge = min(side.x, side.y);
	if (cut > 0) { edge = min(edge, side.x + side.y - cut); }
	let grain = chance(vec3i(cell, i32(piece.look.w)));
	let rim = i32(piece.a.x);
	out.alpha = 1.0;
	if (edge < rim)
	{
		// Worn here and there, where it is broad enough to be.
		out.height = piece.a.y - select(0.0, 1.0, grain > 0.95 && rim > 1);
		out.colour = linear(piece.rim.rgb) * (0.86 + 0.28 * grain);
		out.glow = linear(piece.rim.rgb) * piece.rim.a;
		return out;
	}
	if (piece.core.a <= 0.0) { return out; }
	let inner = vec2f(count - 2 * rim);
	let at = cell - rim;
	if (piece.b.x >= 0.0 && f32(at.x) < piece.b.x * inner.x)
	{
		let last = f32(at.x + 1) >= piece.b.x * inner.x && piece.b.x < 1.0;
		let pulse = 0.78 + 0.22 * sin(f32(at.x) * 0.38 - view.size.z * 2.6 + f32(at.y) * 0.5);
		out.height = piece.b.y + select(0.0, 1.0, last);
		out.colour = linear(piece.fill.rgb) * (0.82 + 0.36 * grain);
		out.glow = out.colour * piece.b.z * pulse * select(1.0, 2.4, last);
		return out;
	}
	out.height = piece.a.z + select(0.0, 1.0, grain > 1.0 - piece.a.w);
	let worn = drift(vec3f(vec2f(cell) * 0.11, piece.look.w));
	out.colour = linear(piece.core.rgb) * (0.84 + 0.12 * grain + 0.2 * worn);
	out.alpha = piece.core.a;
	out.calm = edge > rim + 4 && piece.a.w <= 0.0;
	// A band of studs along the top, thinning out to the right.
	if (f32(at.y) < piece.turn.x)
	{
		let here = grain * 1.25 + f32(at.x) / inner.x * 0.8;
		let most = 1.0 - f32(at.y) / piece.turn.x * 0.3;
		if (here < most * 0.62)
		{
			out.height += 1.0;
			out.colour = mix(out.colour, linear(piece.extra.rgb), piece.extra.a * (1.0 - here));
		}
		out.calm = false;
	}
	return out;
}

fn chain_column(piece: Piece, cell: vec2i) -> Column
{
	var out: Column;
	out.height = -1.0;
	let p = vec2f(cell) + 0.5;
	let start = piece.a.xy / piece.look.y;
	let along = piece.a.zw / piece.look.y - start;
	let length2 = max(dot(along, along), 1e-4);
	let t = clamp(dot(p - start, along) / length2, 0.0, 1.0);
	if (distance(p, start + along * t) > piece.b.w * 0.5 + 0.08) { return out; }
	let grain = chance(vec3i(cell, i32(piece.look.w)));
	let on = t <= piece.b.x;
	out.height = piece.b.y;
	out.alpha = select(piece.core.a, 1.0, on);
	out.colour = linear(select(piece.core.rgb, piece.fill.rgb, on)) * (0.84 + 0.32 * grain);
	if (on) { out.glow = out.colour * piece.b.z * (0.55 + 0.45 * sin(t * sqrt(length2) * 0.5 - view.size.z * 4.0)); }
	return out;
}

// Eight bits each of red, green and blue, four of height, one for whether it shines. 0 for nothing there.
fn field_column(piece: Piece, cell: vec2i) -> Column
{
	var out: Column;
	out.height = -1.0;
	if (any(cell < vec2i(0)) || any(cell >= vec2i(piece.a.yz))) { return out; }
	let word = words[u32(piece.a.x) + u32(cell.x) + u32(piece.a.y) * u32(cell.y)];
	if (word == 0u) { return out; }
	let grain = chance(vec3i(cell, 3));
	out.height = f32((word >> 24u) & 15u);
	out.colour = linear(unpack4x8unorm(word).rgb) * (0.86 + 0.28 * grain);
	out.alpha = piece.core.a;
	if ((word >> 28u) != 0u) { out.glow = out.colour * (0.5 + 0.25 * sin(view.size.z * 1.7 + f32(cell.x + cell.y) * 0.6)); }
	return out;
}

fn column_at(piece: Piece, cell: vec2i) -> Column
{
	switch (u32(piece.look.z))
	{
		case 3u: { return field_column(piece, cell); }
		case 4u: { return chain_column(piece, cell); }
		default: { return plate_column(piece, cell); }
	}
}

// Down through the columns from `top`. `p` is the place on the ground under the pixel, and `lean` how far from it the ray is
// for each cell above the ground. `across` takes the screen to the ground.
fn columns(piece: Piece, p: vec2f, lean: vec2f, top: f32, pixel: vec2f, across: mat2x2f) -> vec4f
{
	var height = top;
	var at = p + lean * top;
	var cell = vec2i(floor(at));
	var normal = vec3f(0.0, 0.0, 1.0);
	var found = false;
	var column: Column;
	for (var i = 0; i < 40; i++)
	{
		column = column_at(piece, cell);
		if (column.height >= height) { found = true; break; }
		// Where the ray leaves this cell.
		let ends = select(vec2f(cell), vec2f(cell + 1), lean < vec2f(0.0));
		let lasts = select(vec2f(1e6), (at - ends) / lean, abs(lean) > vec2f(1e-5));
		let next = height - max(min(lasts.x, lasts.y), 1e-4);
		if (column.height >= 0.0 && next <= column.height)
		{
			at -= lean * (height - column.height);
			height = column.height;
			normal = vec3f(0.0, 0.0, 1.0);
			found = true;
			break;
		}
		if (next < -0.5) { break; }
		at -= lean * (height - next);
		height = next;
		if (lasts.x < lasts.y) { cell.x -= i32(sign(lean.x)); normal = vec3f(sign(lean.x), 0.0, 0.0); }
		else { cell.y -= i32(sign(lean.y)); normal = vec3f(0.0, sign(lean.y), 0.0); }
	}
	if (!found) { return vec4f(0.0); }

	let side = normal.z == 0.0;
	let within = at - vec2f(cell);
	var open = 1.0;
	var sunny = 1.0;
	if (!side && !column.calm)
	{
		// What stands higher beside it takes some of its light.
		for (var i = 0; i < 8; i++)
		{
			let turn = select(i, i + 1, i > 3);
			let step = vec2i(turn % 3 - 1, turn / 3 - 1);
			let over = column_at(piece, cell + step).height - column.height;
			if (over <= 0.0) { continue; }
			let gap = select(select(1.0 - within, within, step < vec2i(0)), vec2f(0.0), step == vec2i(0));
			open -= max(0.0, 0.85 - length(gap)) * 0.25 * min(over, 2.0);
		}
		open = max(open, 0.3);
	}
	if (!column.calm)
	{
		// The light that stays is up and to the left.
		let way = across * (view.key.xy / view.key.z);
		for (var i = 1; i <= 5; i++)
		{
			let rise = f32(i) * 0.6;
			if (column_at(piece, vec2i(floor(at + normal.xy * 0.02 + way * rise))).height > height + rise) { sunny = 0.0; break; }
		}
	}
	// Seams between voxels, once they are large enough to show.
	let pixels = piece.look.y;
	var bevel = 1.0;
	if (!side && pixels >= 4.0)
	{
		let line = 0.99 / pixels;
		if (min(within.x, within.y) < line) { bevel = 1.12; }
		if (max(within.x, within.y) > 1.0 - line) { bevel = 0.82; }
	}
	var facing = normal;
	if (side) { let turned = transpose(across) * normal.xy; facing = vec3f(turned / max(length(turned), 1e-4), 0.0); }
	return vec4f(lit(column.colour * bevel, facing, pixel, height * pixels, open, sunny, 0.5, column.glow * select(1.0, 0.6, side)), column.alpha);
}

// ---- things with a voxel for every cell: x is right, y up, z towards the viewer ----

struct Voxel
{
	solid: bool,
	colour: vec3f,
	glow: vec3f,
};

fn turned(q: vec4f, v: vec3f) -> vec3f { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }
fn turned_back(q: vec4f, v: vec3f) -> vec3f { return turned(vec4f(-q.xyz, q.w), v); }

fn model_voxel(piece: Piece, cell: vec3i) -> Voxel
{
	var out: Voxel;
	let size = vec3i(piece.a.yzw);
	if (any(cell < vec3i(0)) || any(cell >= size)) { return out; }
	let word = words[u32(piece.a.x) + u32(cell.x + size.x * (cell.y + size.y * cell.z))];
	if (word == 0u) { return out; }
	let kept = unpack4x8unorm(word);
	out.solid = true;
	// The last byte: 255 takes the piece's tint and 254 does not; below that it shines, up to 126 tinted and from 127 not.
	let last = word >> 24u;
	let tinted = last == 255u || last < 127u;
	let plain = linear(kept.rgb * select(vec3f(1.0), piece.core.rgb, tinted));
	out.colour = plain * (0.9 + 0.2 * chance(cell));
	if (last < 254u) { out.glow = plain * (f32(select(last - 127u, last, last < 127u)) / 126.0 * 2.4); }
	out.glow = out.glow * piece.b.x + out.colour * piece.b.y;
	return out;
}

// A cube with metal edges, open in front, seen corner on, holding cubes that go from the top, a row at a time. The near
// edges are left out, so that what it holds shows. The outline of it can be lit, round from the top.
fn vessel_voxel(piece: Piece, cell: vec3i, last: i32) -> Voxel
{
	var out: Voxel;
	if (any(cell < vec3i(0)) || any(cell > vec3i(last))) { return out; }
	let grain = chance(cell);
	let sides = vec3u(cell == vec3i(0)) + vec3u(cell == vec3i(last));
	let count = sides.x + sides.y + sides.z;
	if (count >= 2u)
	{
		if ((cell.x == 0 && cell.z == last && cell.y > 0) || (cell.y == last && cell.z == last && cell.x < last) || (cell.y == last && cell.x == 0 && cell.z > 0)) { return out; }
		out.solid = true;
		out.colour = linear(piece.rim.rgb) * (0.9 + 0.2 * grain);
		let behind = (cell.x == last && cell.z == 0 && cell.y < last) || (cell.y == 0 && cell.z == 0 && cell.x > 0) || (cell.y == 0 && cell.x == last && cell.z < last);
		if (!behind && piece.b.x > 0.0)
		{
			let q = turned(corner_on, vec3f(cell) - 0.5 * f32(last));
			let share = fract(atan2(q.x, q.y) / 6.2831853 + 1.0);
			if (share < piece.b.x)
			{
				out.colour = linear(piece.extra.rgb);
				out.glow = out.colour * (0.7 + 0.3 * sin(share * 40.0 - view.size.z * 3.0));
			}
		}
		return out;
	}
	if (cell.x == last || cell.z == 0 || cell.y == 0)
	{
		out.solid = true;
		out.colour = linear(piece.core.rgb) * (0.85 + 0.3 * grain);
		return out;
	}
	if (count > 0u) { return out; }
	// Which of the cubes it holds this is, counting from the bottom and then from the back.
	let wide = last - 1;
	let time = view.size.z;
	let most = f32(wide * wide * wide);
	let wave = (sin(f32(cell.x) * 0.9 + time * 9.0) + sin(f32(cell.z) * 0.8 - time * 7.0)) * 0.5 * piece.a.y * f32(wide * wide);
	let place = f32((cell.y - 1) * wide * wide + (cell.z - 1) * wide + (last - 1 - cell.x)) + 0.5 + wave;
	let own = linear(piece.fill.rgb);
	if (place < piece.a.x * most)
	{
		out.solid = true;
		// A slow swell goes up through them.
		let swell = 0.5 + 0.5 * sin(f32(cell.y) * 0.7 - time * 1.3 + f32(cell.x - cell.z) * 0.25);
		out.colour = own * (0.86 + 0.28 * grain);
		out.glow = own * (piece.a.z * (0.16 + 0.3 * swell + select(0.0, 0.7, chance(vec3i(cell.xz, cell.y + i32(floor(time * 1.5)) * 31)) > 0.985)));
	}
	else if (place < piece.a.w * most)
	{
		out.solid = true;
		out.colour = mix(own, vec3f(1.0), 0.32);
		out.glow = out.colour * 0.25;
	}
	return out;
}

// Turned an eighth and tipped by 30 degrees.
const corner_on = vec4f(0.2391176, 0.3696438, 0.0990458, 0.8923991);

fn voxel_at(piece: Piece, cell: vec3i, vessel: bool) -> Voxel
{
	if (vessel) { return vessel_voxel(piece, cell, i32(piece.b.y) - 1); }
	return model_voxel(piece, cell);
}
fn size_of(piece: Piece, vessel: bool) -> vec3f { return select(piece.a.yzw, vec3f(piece.b.y), vessel); }

struct Seen
{
	hit: bool,
	at: vec3f,	// from the first cell's corner
	cell: vec3i,
	normal: vec3f,
	voxel: Voxel,
};

// `start` is from the first cell's corner.
fn follow(piece: Piece, start: vec3f, direction: vec3f, steps: i32, vessel: bool) -> Seen
{
	var out: Seen;
	let d = select(direction, vec3f(1e-5), abs(direction) < vec3f(1e-5));
	let inv = 1.0 / d;
	let ahead = vec3i(sign(d));
	let size = size_of(piece, vessel);
	var t = 0.0;
	var axis = 2u;
	let sides = (select(size, vec3f(0.0), d > vec3f(0.0)) - start) * inv;
	let entry = max(sides.x, max(sides.y, sides.z));
	if (entry > 0.0)
	{
		t = entry;
		axis = select(select(2u, 0u, sides.x >= sides.z), 1u, sides.y >= sides.x && sides.y >= sides.z);
	}
	var cell = vec3i(floor(start + d * (t + 1e-4)));
	var next = (vec3f(cell + max(ahead, vec3i(0))) - start) * inv;
	let stride = abs(inv);
	for (var i = 0; i < steps; i++)
	{
		let voxel = voxel_at(piece, cell, vessel);
		if (voxel.solid)
		{
			out.hit = true;
			out.at = start + d * t;
			out.cell = cell;
			out.normal = select(vec3f(0.0), -sign(d), vec3u(0u, 1u, 2u) == vec3u(axis));
			out.voxel = voxel;
			return out;
		}
		if (next.x <= next.y && next.x <= next.z) { axis = 0u; t = next.x; next.x += stride.x; cell.x += ahead.x; }
		else if (next.y <= next.z) { axis = 1u; t = next.y; next.y += stride.y; cell.y += ahead.y; }
		else { axis = 2u; t = next.z; next.z += stride.z; cell.z += ahead.z; }
		if (any(cell < vec3i(-1)) || any(cell > vec3i(size))) { break; }
	}
	return out;
}

// How open the side of a voxel is at a place on it: what touches it there, and what stands further off.
fn openness(piece: Piece, seen: Seen, u: vec3f, v: vec3f, place: vec2f, vessel: bool) -> f32
{
	let beside = seen.cell + vec3i(seen.normal);
	var shut = 0.0;
	for (var i = 0; i < 8; i++)
	{
		let turn = select(i, i + 1, i > 3);
		let step = vec2i(turn % 3 - 1, turn / 3 - 1);
		let way = vec3i(u * f32(step.x) + v * f32(step.y));
		let gap = select(select(1.0 - place, place, step < vec2i(0)), vec2f(0.0), step == vec2i(0));
		if (voxel_at(piece, beside + way, vessel).solid) { shut += max(0.0, 1.0 - length(gap)) * select(0.24, 0.5, step.x == 0 || step.y == 0); }
		if (voxel_at(piece, beside + way * 2 + vec3i(seen.normal), vessel).solid) { shut += 0.07; }
		if (voxel_at(piece, beside + way * 3 + vec3i(seen.normal) * 3, vessel).solid) { shut += 0.055; }
	}
	return max(1.0 - shut, 0.12);
}

fn solids(piece: Piece, pixel: vec2f, vessel: bool) -> vec4f
{
	let pixels = piece.look.y;
	let middle = piece.rect.xy + piece.rect.zw * 0.5;
	let size = size_of(piece, vessel);
	let turn = select(piece.turn, corner_on, vessel);
	let light = turned_back(turn, vec3f(view.key.x, -view.key.y, view.key.z));
	let direction = turned_back(turn, vec3f(0.0, 0.0, -1.0));
	var colour = vec3f(0.0);
	var alpha = 0.0;
	for (var s = 0; s < 4; s++)
	{
		let nudge = vec2f(f32((s * 2 + s / 2) % 4), f32(s)) * 0.25 - 0.375;
		let p = (pixel + nudge - middle) / pixels;
		let start = turned_back(turn, vec3f(p.x, -p.y, 80.0)) + size * 0.5;
		let seen = follow(piece, start, direction, i32(size.x + size.y + size.z) + 6, vessel);
		if (!seen.hit) { continue; }
		let u = select(vec3f(1.0, 0.0, 0.0), vec3f(0.0, 1.0, 0.0), abs(seen.normal.x) > 0.5);
		let v = abs(cross(seen.normal, u));
		let place = fract(vec2f(dot(seen.at, u), dot(seen.at, v)));
		let open = openness(piece, seen, u, v, place, vessel);
		let shade = follow(piece, seen.at + seen.normal * 0.03, light, 14, vessel);
		var n = turned(turn, seen.normal);
		n.y = -n.y;
		let edge = min(min(place.x, 1.0 - place.x), min(place.y, 1.0 - place.y)) * pixels;
		let bevel = select(1.0, select(0.86, 0.5, vessel), edge < select(0.6, 0.75, vessel) && pixels >= 4.0);
		// Corners take some of the direct light too, or bright things would hide them.
		colour += lit(seen.voxel.colour * bevel * (0.5 + 0.5 * open), n, pixel, pixels * 4.0, open, select(1.0, 0.0, shade.hit), 0.8, seen.voxel.glow * bevel);
		alpha += 1.0;
	}
	if (alpha <= 0.0) { return vec4f(0.0); }
	return vec4f(colour / alpha * piece.b.w, alpha * 0.25);
}

fn clipped(piece: Piece, pixel: vec2f) -> bool
{
	return piece.clip.z >= piece.clip.x && (pixel.x < piece.clip.x || pixel.y < piece.clip.y || pixel.x >= piece.clip.z || pixel.y >= piece.clip.w);
}

@fragment
fn fs_piece(in: Out) -> @location(0) vec4f
{
	let piece = pieces[in.piece];
	let pixel = in.position.xy;
	if (clipped(piece, pixel)) { discard; }
	let kind = u32(piece.look.z);
	var seen = vec4f(0.0);
	if (kind == vesselKind || kind == modelKind) { seen = solids(piece, pixel, kind == vesselKind); }
	else if (kind == fieldKind)
	{
		// Turned an eighth: along x is up and to the left, along z up and to the right.
		const half_root = 0.70710678;
		let step = piece.b.z * half_root;
		let u = (pixel.x - (piece.rect.x + piece.rect.z * 0.5)) / step;
		let v = -(pixel.y - (piece.rect.y + piece.rect.w * 0.5)) / step;
		let p = piece.b.xy + vec2f(v - u, v + u) * 0.5;
		seen = columns(piece, p, vec2f(-view.key.w * half_root), piece.b.w, pixel, mat2x2f(vec2f(-half_root, half_root), vec2f(-half_root, -half_root)));
		if (piece.turn.x > 0.0) { seen.a *= 1.0 - smoothstep(piece.turn.x * 0.86, piece.turn.x, distance(p, piece.b.xy)); }
	}
	else if (kind == chainKind)
	{
		seen = columns(piece, (pixel - piece.rect.xy) / piece.look.y, vec2f(0.0, view.key.w), piece.b.y, pixel, mat2x2f(vec2f(1.0, 0.0), vec2f(0.0, 1.0)));
	}
	else
	{
		let top = max(max(piece.a.y, piece.a.z), piece.b.y) + 1.0;
		seen = columns(piece, (pixel - piece.rect.xy) * cells_of(piece) / piece.rect.zw, vec2f(0.0, view.key.w), top, pixel, mat2x2f(vec2f(1.0, 0.0), vec2f(0.0, 1.0)));
	}
	if (seen.a <= 0.004) { discard; }
	return vec4f(shown(seen.rgb), seen.a);
}

// Shadows and glows: soft at the edge, in steps of a cell.
@fragment
fn fs_haze(in: Out) -> @location(0) vec4f
{
	let piece = pieces[in.piece];
	let pixel = in.position.xy;
	if (clipped(piece, pixel)) { discard; }
	let at = (floor(pixel / piece.look.y) + 0.5) * piece.look.y;
	let half_ = piece.rect.zw * 0.5;
	let q = abs(at - piece.rect.xy - half_) - half_;
	let away = length(max(q, vec2f(0.0))) + min(max(q.x, q.y), 0.0);
	let share = 1.0 - smoothstep(0.0, max(piece.a.x, 1.0), away);
	let alpha = piece.core.a * share * share;
	if (alpha <= 0.002) { discard; }
	return vec4f(piece.core.rgb, alpha);
}
