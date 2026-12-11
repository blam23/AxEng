// Physically based bloom (after Jorge Jimenez's "Next Generation Post Processing in Call of Duty: Advanced Warfare"):
// the frame is filtered down a chain of half-size images with a 13-tap filter (the first step averaging its four boxes
// by inverse luminance, so lone bright pixels do not flicker), then filtered back up with a 3x3 tent, each level added
// into the one above. The tone map mixes the result in. No threshold: everything blooms in proportion to its energy.

@group(0) @binding(0) var source: texture_2d<f32>;
@group(0) @binding(1) var linearSampler: sampler;

struct BloomOut
{
	@builtin(position) position: vec4f,
	@location(0) uv: vec2f,
};

@vertex
fn vs_bloom(@builtin(vertex_index) index: u32) -> BloomOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: BloomOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	out.uv = vec2f(uv.x, 1.0 - uv.y);
	return out;
}

fn tap(uv: vec2f) -> vec3f
{
	// Non-finite or negative values (from upstream translucent/HDR math) would poison bloom and karis_weight.
	let c = textureSampleLevel(source, linearSampler, uv, 0.0).rgb;
	return select(vec3f(0.0), clamp(c, vec3f(0.0), vec3f(6.0e4)), c == c);
}

fn karis_weight(c: vec3f) -> f32
{
	return 1.0 / (1.0 + dot(c, vec3f(0.2126, 0.7152, 0.0722)));
}

fn downsample(uv: vec2f, karis: bool) -> vec3f
{
	let t = 1.0 / vec2f(textureDimensions(source));
	let a = tap(uv + t * vec2f(-2.0, -2.0));
	let b = tap(uv + t * vec2f(0.0, -2.0));
	let c = tap(uv + t * vec2f(2.0, -2.0));
	let d = tap(uv + t * vec2f(-2.0, 0.0));
	let e = tap(uv);
	let f = tap(uv + t * vec2f(2.0, 0.0));
	let g = tap(uv + t * vec2f(-2.0, 2.0));
	let h = tap(uv + t * vec2f(0.0, 2.0));
	let i = tap(uv + t * vec2f(2.0, 2.0));
	let j = tap(uv + t * vec2f(-1.0, -1.0));
	let k = tap(uv + t * vec2f(1.0, -1.0));
	let l = tap(uv + t * vec2f(-1.0, 1.0));
	let m = tap(uv + t * vec2f(1.0, 1.0));
	if (!karis)
	{
		return e * 0.125 + (a + c + g + i) * 0.03125 + (b + d + f + h) * 0.0625 + (j + k + l + m) * 0.125;
	}
	// Five boxes, each averaged and weighted by its inverse luminance.
	let box0 = (j + k + l + m) * 0.25;
	let box1 = (a + b + d + e) * 0.25;
	let box2 = (b + c + e + f) * 0.25;
	let box3 = (d + e + g + h) * 0.25;
	let box4 = (e + f + h + i) * 0.25;
	let w0 = karis_weight(box0) * 0.5;
	let w1 = karis_weight(box1) * 0.125;
	let w2 = karis_weight(box2) * 0.125;
	let w3 = karis_weight(box3) * 0.125;
	let w4 = karis_weight(box4) * 0.125;
	return (box0 * w0 + box1 * w1 + box2 * w2 + box3 * w3 + box4 * w4) / max(w0 + w1 + w2 + w3 + w4, 1e-4);
}

@fragment
fn fs_downsample_first(in: BloomOut) -> @location(0) vec4f
{
	return vec4f(downsample(in.uv, true), 1.0);
}

@fragment
fn fs_downsample(in: BloomOut) -> @location(0) vec4f
{
	return vec4f(downsample(in.uv, false), 1.0);
}

// A 3x3 tent over the smaller level, added (by blending) into the larger one.
@fragment
fn fs_upsample(in: BloomOut) -> @location(0) vec4f
{
	let t = 1.0 / vec2f(textureDimensions(source));
	var sum = tap(in.uv) * 4.0;
	sum += (tap(in.uv + t * vec2f(-1.0, 0.0)) + tap(in.uv + t * vec2f(1.0, 0.0)) + tap(in.uv + t * vec2f(0.0, -1.0))
		+ tap(in.uv + t * vec2f(0.0, 1.0))) * 2.0;
	sum += tap(in.uv + t * vec2f(-1.0, -1.0)) + tap(in.uv + t * vec2f(1.0, -1.0)) + tap(in.uv + t * vec2f(-1.0, 1.0))
		+ tap(in.uv + t * vec2f(1.0, 1.0));
	return vec4f(sum / 16.0, 1.0);
}
