// Temporal anti-aliasing: the jittered frame is blended into the history, which is reprojected with the motion vectors
// (taken from the nearest surface around each pixel), clipped to the colours around the pixel in this frame (so stale
// history cannot smear) and weighted by inverse luminance (so bright flickers do not dominate).

struct Taa
{
	size: vec2f,	// the view's size in pixels
	history: f32,	// 1 when the history holds last frame, 0 to start afresh
	blend: f32,	// the share of this frame for a still pixel
	nearPlane: f32,	// in blocks: a pixel's distance is this over its (reverse) depth
	uncovering: f32,	// 1 while the camera moves (and a few frames after), when what is near uncovers what is behind it
};

@group(0) @binding(0) var current: texture_2d<f32>;
@group(0) @binding(1) var historyTexture: texture_2d<f32>;
@group(0) @binding(2) var motion: texture_2d<f32>;
@group(0) @binding(3) var depth: texture_depth_2d;
@group(0) @binding(4) var linearSampler: sampler;
@group(0) @binding(5) var<uniform> taa: Taa;

struct TaaOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_taa(@builtin(vertex_index) index: u32) -> TaaOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: TaaOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

fn to_ycocg(c: vec3f) -> vec3f
{
	return vec3f(dot(c, vec3f(0.25, 0.5, 0.25)), dot(c, vec3f(0.5, 0.0, -0.5)), dot(c, vec3f(-0.25, 0.5, -0.25)));
}

fn from_ycocg(c: vec3f) -> vec3f
{
	return vec3f(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// Tone-mapped weighting: compresses bright values before they are averaged.
fn compress(c: vec3f) -> vec3f
{
	return c / (1.0 + max(c.r, max(c.g, c.b)));
}

fn uncompress(c: vec3f) -> vec3f
{
	return c / max(1.0 - max(c.r, max(c.g, c.b)), 1e-4);
}

// Catmull-Rom filtered history from nine bilinear taps reduced to five, for a sharp reprojection.
fn sample_history(uv: vec2f) -> vec3f
{
	let position = uv * taa.size;
	let centre = floor(position - 0.5) + 0.5;
	let f = position - centre;
	let w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	let w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	let w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	let w3 = f * f * (-0.5 + 0.5 * f);
	let w12 = w1 + w2;
	let tc0 = (centre - 1.0) / taa.size;
	let tc3 = (centre + 2.0) / taa.size;
	let tc12 = (centre + w2 / w12) / taa.size;
	var result = vec3f(0.0);
	result += textureSampleLevel(historyTexture, linearSampler, vec2f(tc12.x, tc0.y), 0.0).rgb * (w12.x * w0.y);
	result += textureSampleLevel(historyTexture, linearSampler, vec2f(tc0.x, tc12.y), 0.0).rgb * (w0.x * w12.y);
	result += textureSampleLevel(historyTexture, linearSampler, vec2f(tc12.x, tc12.y), 0.0).rgb * (w12.x * w12.y);
	result += textureSampleLevel(historyTexture, linearSampler, vec2f(tc3.x, tc12.y), 0.0).rgb * (w3.x * w12.y);
	result += textureSampleLevel(historyTexture, linearSampler, vec2f(tc12.x, tc3.y), 0.0).rgb * (w12.x * w3.y);
	let weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
	return max(result / weight, vec3f(0.0));
}

@fragment
fn fs_taa(in: TaaOut) -> @location(0) vec4f
{
	let texel = vec2i(in.position.xy);
	let limit = vec2i(taa.size) - 1;
	let centre = textureLoad(current, texel, 0).rgb;
	// (Alpha is how far the next frame may trust this one as distant: see `earned`.)
	if (taa.history < 0.5) { return vec4f(centre, 0.0); }

	// The neighbourhood's colour statistics (3x3), and the nearest surface's motion (5-tap X pattern, reverse depth).
	var m1 = vec3f(0.0);
	var m2 = vec3f(0.0);
	for (var y = -1; y <= 1; y++)
	{
		for (var x = -1; x <= 1; x++)
		{
			let t = clamp(texel + vec2i(x, y), vec2i(0), limit);
			let c = to_ycocg(compress(textureLoad(current, t, 0).rgb));
			m1 += c;
			m2 += c * c;
		}
	}
	var nearest = textureLoad(depth, texel, 0);
	var nearestTexel = texel;
	let t0 = clamp(texel + vec2i(-1, -1), vec2i(0), limit);
	let t1 = clamp(texel + vec2i(1, -1), vec2i(0), limit);
	let t2 = clamp(texel + vec2i(-1, 1), vec2i(0), limit);
	let t3 = clamp(texel + vec2i(1, 1), vec2i(0), limit);
	let d0 = textureLoad(depth, t0, 0);
	if (d0 > nearest) { nearest = d0; nearestTexel = t0; }
	let d1 = textureLoad(depth, t1, 0);
	if (d1 > nearest) { nearest = d1; nearestTexel = t1; }
	let d2 = textureLoad(depth, t2, 0);
	if (d2 > nearest) { nearest = d2; nearestTexel = t2; }
	let d3 = textureLoad(depth, t3, 0);
	if (d3 > nearest) { nearest = d3; nearestTexel = t3; }
	let mean = m1 / 9.0;
	let sigma = sqrt(max(m2 / 9.0 - mean * mean, vec3f(0.0)));
	let velocity = textureLoad(motion, nearestTexel, 0).xy;
	let uv = (in.position.xy) / taa.size;
	let previousUv = uv - velocity;
	if (any(previousUv < vec2f(0.0)) || any(previousUv > vec2f(1.0))) { return vec4f(centre, 0.0); }

	// Moving pixels keep a tighter box and more of this frame, so moving things do not trail; still pixels allow a
	// wider neighbourhood box so thin distant edges converge without shimmering under jitter.
	let speed = length(velocity * taa.size);
	// Far off, blocks are smaller than a pixel, and each jittered frame hits other ones: their history looks stale beside
	// every single frame, though it is just what they average to. So there it is trusted much further, unless it moves.
	// (Not the sky, whose clouds and lightning do change.)
	let far = smoothstep(120.0, 450.0, taa.nearPlane / max(nearest, 1e-9));
	let distant = select(0.0, far, nearest > 0.0);
	// The history has to have earned it, by having been the distance for some frames: what something near has just
	// uncovered (a ledge, as the camera jumps) holds that thing's colours, which would stay as a ghost of it. (The sky
	// counts as far here: it shows between distant blocks from one jittered frame to the next.)
	let earlier = textureGather(3, historyTexture, linearSampler, previousUv);
	let earned = min(min(earlier.x, earlier.y), min(earlier.z, earlier.w));
	let trust = min(distant, earned) *(1.0 - smoothstep(0.25, 1.5, speed));
	let gamma = mix(mix(1.85, 0.80, clamp(speed / 3.0, 0.0, 1.0)), 6.0, trust);
	let lo = mean - sigma * gamma;
	let hi = mean + sigma * gamma;
	var history = to_ycocg(compress(sample_history(previousUv)));
	// Clip towards the mean (not just clamp), which keeps the history's hue.
	let offset = history - mean;
	// The box is never thinner than the colour targets' rounding (RG11B10 floats keep 5 or 6 bits of mantissa, so
	// grey wanders a little in hue): otherwise a grey neighbourhood, with no spread in chroma, would clip history that
	// differs only by that rounding all the way to this frame's mean, and still edges would flicker under jitter.
	// Far off it is a good share of the brightness: a frame that happens to hit one kind of block all round a pixel has no
	// spread at all. (Still a limit, so a flash of light or something new in view shows at once.)
	let least = vec3f(max(mean.x, 0.0) / 32.0 + 1e-4) + vec3f(0.60, 0.25, 0.25) * (max(mean.x, 0.0) * trust);
	let extent = max(hi - mean, least);
	let scale = max(abs(offset.x) / extent.x, max(abs(offset.y) / extent.y, abs(offset.z) / extent.z));
	if (scale > 1.0) { history = mean + offset / scale; }

	var blend = clamp(taa.blend + speed * 0.03, taa.blend, 0.5);
	// Where all of the history sampled was something near, none of it is the distance now seen: the average starts afresh
	// (this frame alone, then half of it, a third...). Any of it far is enough to go on, as beside an edge, which jitter
	// moves to and fro. Only as the camera moves: seen from one place, jitter alone finds the distance through gaps
	// smaller than a pixel (between leaves) in some frames and not in others, and starting afresh each time would flicker.
	if (far > 0.0 && taa.uncovering > 0.5)
	{
		let known = clamp(max(max(earlier.x, earlier.y), max(earlier.z, earlier.w)) / far, 0.0, 1.0);
		blend = max(blend, (1.0 - smoothstep(0.75, 1.0, known)) / (1.0 + 8.0 * known));
	}
	let now = to_ycocg(compress(centre));
	let result = mix(history, now, blend);
	return vec4f(uncompress(from_ycocg(result)), min(far, earned + 0.125 * far));
}
