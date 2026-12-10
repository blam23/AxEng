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
	fog: vec4f,	// density, height falloff, fog height (relative to the camera), unused
	screen: vec4f,	// width, height, 1 / width, 1 / height
	time: vec4f,	// seconds, unused...
};

@group(0) @binding(0) var<uniform> frame: Frame;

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
