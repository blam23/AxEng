// Shared by every 3D scene pipeline (SceneRenderer::common_shader_source). Group 0 is the frame.

struct Frame
{
	viewProjection: mat4x4f,
	inverseViewProjection: mat4x4f,
	sunDirection: vec4f,	// xyz towards the sun; w: sun disc cosine
	sunColour: vec4f,
	skyZenith: vec4f,
	skyHorizon: vec4f,
	groundColour: vec4f,
	ambient: vec4f,
	fog: vec4f,	// density, height falloff, fog height (relative to the camera), light shaft strength
	screen: vec4f,	// width, height, 1 / width, 1 / height
	time: vec4f,	// seconds, unused...
	shadowMatrices: array<mat4x4f, 3>,	// camera-relative to each cascade's clip space
	shadowSplits: vec4f,	// each cascade's far distance, then the shadow strength (0: none)
	shadowTexels: vec4f,	// each cascade's texel size in blocks
};

@group(0) @binding(0) var<uniform> frame: Frame;
@group(0) @binding(1) var shadowMap: texture_depth_2d_array;
@group(0) @binding(2) var shadowSampler: sampler_comparison;

// How much of the sun reaches a camera-relative point with this surface normal (1 lit, 0 shadowed), from the cascaded
// shadow maps, filtered over 3x3 texels.
fn sun_visibility(relative: vec3f, normal: vec3f) -> f32
{
	let strength = frame.shadowSplits.w;
	let distance = length(relative);
	if (strength <= 0.0 || distance >= frame.shadowSplits.z) { return 1.0; }
	var cascade = 2u;
	if (distance < frame.shadowSplits.x) { cascade = 0u; }
	else if (distance < frame.shadowSplits.y) { cascade = 1u; }
	let texel = frame.shadowTexels[cascade];
	// Pushed out along the normal by a texel or two, so surfaces do not shadow themselves.
	let p = relative + normal * (texel * 1.5);
	let clip = frame.shadowMatrices[cascade] * vec4f(p, 1.0);
	let uv = vec2f(clip.x * 0.5 + 0.5, 0.5 - clip.y * 0.5);
	let depth = clip.z - 0.0005;
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0)) || depth > 1.0) { return 1.0; }
	let step = 1.0 / f32(textureDimensions(shadowMap).x);
	var lit = 0.0;
	for (var y = -1; y <= 1; y++)
	{
		for (var x = -1; x <= 1; x++)
		{
			lit += textureSampleCompareLevel(shadowMap, shadowSampler, uv + vec2f(f32(x), f32(y)) * step, cascade, depth);
		}
	}
	lit /= 9.0;
	// Fades out towards the end of the last cascade, so there is no edge.
	let fade = clamp((frame.shadowSplits.z - distance) / (frame.shadowSplits.z * 0.15), 0.0, 1.0);
	return mix(1.0, lit, strength * fade);
}

// The sky's radiance looking along a normalised direction.
fn sky_colour(direction: vec3f) -> vec3f
{
	let up = direction.y;
	let horizon = frame.skyHorizon.rgb;
	var colour: vec3f;
	if (up >= 0.0)
	{
		colour = mix(horizon, frame.skyZenith.rgb, pow(clamp(up, 0.0, 1.0), 0.45));
	}
	else
	{
		colour = mix(horizon, frame.groundColour.rgb, clamp(-up * 4.0, 0.0, 1.0));
	}
	// A glow round the sun.
	let towardsSun = max(dot(direction, frame.sunDirection.xyz), 0.0);
	colour += frame.sunColour.rgb * (pow(towardsSun, 64.0) * 0.08 + pow(towardsSun, 8.0) * 0.03);
	return colour;
}

// Height-attenuated exponential fog over a camera-relative ray: the fraction of the surface that remains visible.
fn fog_transmittance(relative: vec3f) -> f32
{
	let distance = length(relative);
	let density = frame.fog.x;
	let falloff = frame.fog.y;
	// Integrate density * exp(-falloff * (height - fogHeight)) along the ray.
	let start = -frame.fog.z;
	let rise = relative.y;
	var optical = density * distance * exp(-falloff * start);
	if (abs(rise) > 0.001 && falloff > 0.0)
	{
		optical *= (1.0 - exp(-falloff * rise)) / (falloff * rise);
	}
	return exp(-max(optical, 0.0));
}

fn apply_fog(colour: vec3f, relative: vec3f) -> vec3f
{
	let transmittance = fog_transmittance(relative);
	let direction = normalize(relative);
	return mix(sky_colour(direction), colour, transmittance);
}
