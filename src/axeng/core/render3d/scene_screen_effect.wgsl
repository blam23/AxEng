// A screen effect (SceneRenderer::set_screen_effect): the tone-mapped frame, main view and insets, is drawn again into
// the window's frame through the effect's `fn screen_effect(pixel: vec2f, uv: vec2f) -> vec3f`, which follows this
// source. pixel is in pixels from the top left, uv 0..1 across the frame. Colours are linear on both sides.

struct ScreenEffect
{
	size: vec2f,	// the frame's size in pixels
	time: f32,	// seconds, wrapping every hour
	strength: f32,	// 0..1 (the pass is skipped at 0)
	encodeSrgb: u32,	// the target is not an sRGB format, so encode here
	pad0: u32,
	pad1: u32,
	pad2: u32,
	params: array<vec4f, 4>,	// the effect's own values (SceneScreenEffect::params)
};

@group(0) @binding(0) var<uniform> effect: ScreenEffect;
@group(0) @binding(1) var frameImage: texture_2d<f32>;
@group(0) @binding(2) var frameSampler: sampler;

// The tone-mapped frame at uv (clamped to its edges), linear.
fn frame_colour(uv: vec2f) -> vec3f
{
	return textureSampleLevel(frameImage, frameSampler, clamp(uv, vec2f(0.0), vec2f(1.0)), 0.0).rgb;
}

fn effect_encode_srgb(c: vec3f) -> vec3f
{
	let x = clamp(c, vec3f(0.0), vec3f(1.0));
	return select(1.055 * pow(x, vec3f(1.0 / 2.4)) - 0.055, x * 12.92, x <= vec3f(0.0031308));
}

struct EffectOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_screen_effect(@builtin(vertex_index) index: u32) -> EffectOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: EffectOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

@fragment
fn fs_screen_effect(in: EffectOut) -> @location(0) vec4f
{
	let uv = in.position.xy / effect.size;
	var colour = screen_effect(in.position.xy, uv);
	if (effect.encodeSrgb != 0u) { colour = effect_encode_srgb(colour); }
	return vec4f(colour, 1.0);
}
