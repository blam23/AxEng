// Tone maps the scene's HDR colour into the window's frame.

struct Tonemap
{
	op: u32,
	encodeSrgb: u32,	// the target is not an sRGB format, so encode here
	exposure: f32,	// linear multiplier
	white: f32,
	contrast: f32,
	saturation: f32,
	offset: vec2f,	// where the view's top left is in the target (an inset's corner)
	size: vec2f,	// the view's size in pixels
	bloom: f32,	// how much of the bloom is mixed in (0 for none)
	bloomLevels: f32,	// how many levels the bloom image sums
	outputSize: vec2f,	// the frame's size: larger than the view's when the view was drawn smaller and is scaled up
	pad: vec2f,
};

struct Exposure
{
	value: f32,	// automatic exposure (1 when off)
	average: f32,
	goal: f32,
	frames: f32,
};

@group(0) @binding(0) var hdr: texture_2d<f32>;
@group(0) @binding(1) var<uniform> settings: Tonemap;
@group(0) @binding(2) var bloomTexture: texture_2d<f32>;
@group(0) @binding(3) var linearSampler: sampler;
@group(0) @binding(4) var<storage, read> exposure: Exposure;

struct Out
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_tonemap(@builtin(vertex_index) index: u32) -> Out
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: Out;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

fn luminance(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }

fn aces_fitted(x: vec3f) -> vec3f
{
	return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), vec3f(0.0), vec3f(1.0));
}

fn agx_contrast(x: vec3f) -> vec3f
{
	let x2 = x * x;
	let x4 = x2 * x2;
	return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}

fn agx(colour: vec3f) -> vec3f
{
	let inset = mat3x3f(
		vec3f(0.842479062253094, 0.0423282422610123, 0.0423756549057051),
		vec3f(0.0784335999999992, 0.878468636469772, 0.0784336),
		vec3f(0.0792237451477643, 0.0791661274605434, 0.879142973793104));
	let outset = mat3x3f(
		vec3f(1.19687900512017, -0.0528968517574562, -0.0529716355144438),
		vec3f(-0.0980208811401368, 1.15190312990417, -0.0980434501171241),
		vec3f(-0.0990297440797205, -0.0989611768448433, 1.15107367264116));
	let minEv = -12.47393;
	let maxEv = 4.026069;
	var c = inset * max(colour, vec3f(1e-10));
	c = clamp(log2(c), vec3f(minEv), vec3f(maxEv));
	c = (c - minEv) / (maxEv - minEv);
	c = agx_contrast(c);
	c = outset * c;
	// AgX's curve gives display-encoded values; return linear for the shared encoding below.
	return pow(max(c, vec3f(0.0)), vec3f(2.2));
}

fn reinhard_extended(colour: vec3f, white: f32) -> vec3f
{
	let l = luminance(colour);
	if (l <= 0.0) { return vec3f(0.0); }
	let mapped = l * (1.0 + l / (white * white)) / (1.0 + l);
	return colour * (mapped / l);
}

fn hable(x: vec3f) -> vec3f
{
	let a = 0.15; let b = 0.50; let c = 0.10; let d = 0.20; let e = 0.02; let f = 0.30;
	return ((x * (a * x + c * b) + d * e) / (x * (a * x + b) + d * f)) - e / f;
}

fn uncharted2(colour: vec3f, white: f32) -> vec3f
{
	return hable(colour * 2.0) / hable(vec3f(white));
}

fn pbr_neutral(colour: vec3f) -> vec3f
{
	let startCompression = 0.8 - 0.04;
	let desaturation = 0.15;
	let x = min(colour.r, min(colour.g, colour.b));
	let offset = select(0.04, x - 6.25 * x * x, x < 0.08);
	var c = colour - offset;
	let peak = max(c.r, max(c.g, c.b));
	if (peak < startCompression) { return c; }
	let d = 1.0 - startCompression;
	let newPeak = 1.0 - d * d / (peak + d - startCompression);
	c *= newPeak / peak;
	let g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
	return mix(c, vec3f(newPeak), g);
}

fn linear_to_srgb(c: vec3f) -> vec3f
{
	let low = c * 12.92;
	let high = 1.055 * pow(c, vec3f(1.0 / 2.4)) - 0.055;
	return select(high, low, c <= vec3f(0.0031308));
}

@fragment
fn fs_tonemap(in: Out) -> @location(0) vec4f
{
	let local = in.position.xy - settings.offset;
	let uv = local / settings.outputSize;	// a fragment's position is its middle already
	var colour: vec3f;
	if (all(settings.outputSize == settings.size))
	{
		colour = textureLoad(hdr, vec2i(local), 0).rgb;
	}
	else
	{
		colour = textureSampleLevel(hdr, linearSampler, uv, 0.0).rgb;
	}
	colour = select(vec3f(0.0), max(colour, vec3f(0.0)), colour == colour);
	if (settings.bloom > 0.0)
	{
		let bloom = textureSampleLevel(bloomTexture, linearSampler, uv, 0.0).rgb / settings.bloomLevels;
		colour = mix(colour, bloom, settings.bloom);
	}
	colour = max(colour, vec3f(0.0)) * (settings.exposure * exposure.value);
	switch (settings.op)
	{
		case 0u: { colour = aces_fitted(colour); }
		case 1u: { colour = agx(colour); }
		case 2u: { colour = reinhard_extended(colour, settings.white); }
		case 3u: { colour = uncharted2(colour, settings.white); }
		case 4u: { colour = pbr_neutral(colour); }
		default: { }
	}
	colour = clamp(colour, vec3f(0.0), vec3f(1.0));
	// Grading in linear display space: saturation about the luminance, contrast about mid grey.
	let l = luminance(colour);
	colour = mix(vec3f(l), colour, settings.saturation);
	colour = clamp((colour - 0.18) * settings.contrast + 0.18, vec3f(0.0), vec3f(1.0));
	if (settings.encodeSrgb != 0u) { colour = linear_to_srgb(colour); }
	return vec4f(colour, 1.0);
}
