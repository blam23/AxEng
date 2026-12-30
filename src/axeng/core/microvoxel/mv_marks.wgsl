// Marks painted on whatever surface lies in them: areas of ground to show, with an edge, a fill that grows and patterns
// that tell them apart without colour. They follow the ground, broken or not.

struct Mark
{
	centre: vec4f,	// w: radius, or length of a line
	way: vec4f,	// x, z: direction; z: inner radius of a ring, width of a line, angle of a cone (radians); w: fill, 0 to 1
	colour: vec4f,	// w: opacity
	look: vec4u,	// shape, pattern
};

@group(2) @binding(10) var<storage, read> marks: array<Mark>;
@group(2) @binding(11) var<storage, read> markCells: array<u32>;	// 24 words a cell: count, then marks

const markCellWords = 24u;

fn mark_noise(p: vec2f) -> f32
{
	let cell = floor(p);
	let f = fract(p);
	let s = f * f * (3.0 - 2.0 * f);
	let at = vec4f(cell, cell + 1.0);
	let a = unit(hash_u32((bitcast<u32>(i32(at.x)) * 73856093u) ^ (bitcast<u32>(i32(at.y)) * 19349663u)));
	let b = unit(hash_u32((bitcast<u32>(i32(at.z)) * 73856093u) ^ (bitcast<u32>(i32(at.y)) * 19349663u)));
	let c = unit(hash_u32((bitcast<u32>(i32(at.x)) * 73856093u) ^ (bitcast<u32>(i32(at.w)) * 19349663u)));
	let d = unit(hash_u32((bitcast<u32>(i32(at.z)) * 73856093u) ^ (bitcast<u32>(i32(at.w)) * 19349663u)));
	return mix(mix(a, b, s.x), mix(c, d, s.x), s.y);
}

fn mark_inside(mark: Mark, p: vec3f) -> vec2f
{
	if (abs(p.y - mark.centre.y) > 60.0) { return vec2f(-1.0, 0.0); }
	let away = p.xz - mark.centre.xz;
	let far = length(away);
	let radius = mark.centre.w;
	let along = dot(away, mark.way.xy);
	let side = abs(away.x * mark.way.y - away.y * mark.way.x);
	var inside = radius - far;	// how deep in it is
	var progress = far / radius;	// where the fill has to have got to
	switch (mark.look.x)
	{
		case 1u:
		{
			inside = min(inside, far - mark.way.z);
			progress = (far - mark.way.z) / max(radius - mark.way.z, 1.0);
		}
		case 2u: { inside = min(inside, (mark.way.z * 0.5 - atan2(side, along)) * far); }
		case 3u:
		{
			inside = min(min(along, radius - along), mark.way.z * 0.5 - side);
			progress = along / radius;
		}
		default: {}
	}
	return vec2f(inside, progress);
}

// `through` is how much of the surface is a floor: walls take marks faintly.
fn paint_marks(under: vec3f, p: vec3f, through: f32) -> vec3f
{
	var colour = under;
	let across = u32(frame.finish.w);
	if (across == 0u) { return colour; }
	let cell = vec2u(clamp(vec2i(p.xz) / i32(frame.lightGrid.z), vec2i(0), vec2i(frame.lightGrid.xy) - 1));
	let first = (cell.x + across * cell.y) * markCellWords;
	let count = min(markCells[first], markCellWords - 1u);
	let seconds = frame.finish.z;
	var glowing = 0.0;	// how much glow is here already
	var tinted = 0.0;	// how much solid mark fill has already been painted here
	for (var i = 0u; i < count; i++)
	{
		let mark = marks[markCells[first + 1u + i]];
		let hit = mark_inside(mark, p);
		let inside = hit.x;
		let progress = hit.y;
		if (inside <= 0.0) { continue; }
		let away = p.xz - mark.centre.xz;
		let radius = mark.centre.w;
		let ink = mark.colour.rgb / frame.finish.x;
		let strength = mark.colour.w * through;
		if (mark.look.y == 2u)
		{
			// A soft glow, for ground that is something rather than ground that will be.
			let drift = mark_noise(p.xz * 0.09 + vec2f(seconds * 0.5, seconds * 0.3)) * 0.6 + mark_noise(p.xz * 0.23 - vec2f(seconds * 0.7, 0.0)) * 0.4;
			let body = smoothstep(0.0, radius * 0.45, inside);
			let glow = strength * body * (0.25 + 1.1 * drift * drift);
			// Each adds less than the one before, so many together do not burn out to white.
			colour += ink * (glow / (1.0 + 2.0 * glowing));
			glowing += glow;
			continue;
		}
		var edge = 1.0 - smoothstep(1.6, 2.4, inside);
		var cover = 0.0;
		if (mark.look.y == 3u)
		{
			// A dashed line round it, turning slowly.
			let turn = atan2(away.x, away.y) * max(floor(radius / 6.0), 4.0) + seconds * 1.5;
			cover = edge * smoothstep(-0.1, 0.1, sin(turn) + 0.35);
		}
		else if (mark.look.y == 4u) { cover = edge * 0.95; }
		else
		{
			// Suppress interior crossing borders where same-colour solid marks overlap, leaving a clean union silhouette.
			var maxOther = 0.0;
			for (var j = 0u; j < count; j++)
			{
				if (j == i) { continue; }
				let other = marks[markCells[first + 1u + j]];
				if (other.look.y > 1u || other.colour.w < mark.colour.w * 0.5) { continue; }
				let diff = other.colour.rgb - mark.colour.rgb;
				if (dot(diff, diff) > 0.002) { continue; }
				maxOther = max(maxOther, mark_inside(other, p).x);
			}
			let overlap = smoothstep(0.0, 2.2, maxOther);
			edge *= 1.0 - overlap;
			let filled = mark.way.w - progress;
			let front = 1.0 - smoothstep(0.0, 1.6, abs(filled) * radius);
			let baseCover = select(0.2, 0.46, filled > 0.0);
			cover = baseCover / (1.0 + tinted * 1.6);
			if (mark.look.y == 1u)
			{
				let stripe = fract((p.x + p.z) / 13.0);
				cover += 0.2 * smoothstep(0.0, 0.08, stripe) * (1.0 - smoothstep(0.4, 0.48, stripe));
			}
			cover = max(max(cover, front * mix(0.85, 0.55, overlap)), edge * 0.95);
			// Ground too bright to show a colour over is brought down first, all of it from half strength up.
			if (tinted < 0.01)
			{
				let brightest = max(max(colour.r, colour.g), colour.b) * frame.finish.x;
				colour = mix(colour, colour / max(brightest / 0.2, 1.0), clamp(strength * 2.0, 0.0, 1.0));
			}
			tinted += baseCover * strength;
		}
		colour = mix(colour, ink, clamp(cover * strength, 0.0, 1.0));
	}
	return colour;
}