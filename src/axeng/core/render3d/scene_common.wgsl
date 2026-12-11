// Shared by every 3D scene pipeline (SceneRenderer::common_shader_source). Group 0 is the frame.

struct Frame
{
	viewProjection: mat4x4f,	// camera-relative world to clip, with the frame's jitter (what is rasterised)
	inverseViewProjection: mat4x4f,
	unjitteredViewProjection: mat4x4f,	// without the jitter (for motion vectors)
	previousViewProjection: mat4x4f,	// last frame's, unjittered, relative to last frame's camera position
	sunDirection: vec4f,	// xyz towards the sun; w: sun disc cosine
	sunColour: vec4f,
	skyZenith: vec4f,
	skyHorizon: vec4f,
	groundColour: vec4f,
	ambient: vec4f,
	fog: vec4f,	// density, height falloff, fog height (relative to the camera), light shaft strength
	screen: vec4f,	// width, height, 1 / width, 1 / height
	time: vec4f,	// seconds (wrapping hourly), seconds since the last frame, frame number, unused
	camera: vec4f,	// xyz: the camera's movement since last frame (now - then); w: near plane
	wrapped: vec4f,	// xyz: the camera's position modulo 1024 (for world-anchored patterns); w: 1 with the camera inside a body
	lighting: vec4f,	// block light intensity, darkest sky light factor, reflections on (1) or off, reflection roughness cut-off
	jitter: vec4f,	// xy: this frame's jitter in clip units; z: point light count; w: unused
	shadowMatrices: array<mat4x4f, 6>,	// camera-relative to clip space: each cascade, newer sun then older
	shadowSplits: vec4f,	// each cascade's far distance, then the shadow strength (0: none)
	shadowTexels: vec4f,	// each cascade's texel size in blocks; w: how far from the older sun to the newer
	wind: vec4f,	// xy: the wind's world x and z (direction times strength); z: gustiness; w: 1 with swaying vertices on
};

struct PointLight
{
	position: vec4f,	// camera-relative; w: radius (no light beyond it)
	colour: vec4f,	// linear radiance at one block
};

@group(0) @binding(0) var<uniform> frame: Frame;
@group(0) @binding(1) var shadowMap: texture_depth_2d_array;
@group(0) @binding(2) var shadowSampler: sampler_comparison;
@group(0) @binding(3) var<storage, read> pointLights: array<PointLight>;

const pi = 3.14159265;

// What opaque layers write in the scene pass: the colour, the surface (for screen-space reflections) and the motion (for
// temporal anti-aliasing).
struct SceneSurface
{
	@location(0) colour: vec4f,
	// xy: the normal (encode_normal), z: roughness, w: how much the surface reflects (0 for none)
	@location(1) surface: vec4f,
	// xy: screen motion since last frame (motion_vector), z: sky light factor, w: unused
	@location(2) motion: vec4f,
};

// Octahedral encoding of a unit vector into [0, 1]^2.
fn encode_normal(n: vec3f) -> vec2f
{
	var p = n.xy / (abs(n.x) + abs(n.y) + abs(n.z));
	if (n.z < 0.0)
	{
		p = (1.0 - abs(p.yx)) * select(vec2f(-1.0), vec2f(1.0), p >= vec2f(0.0));
	}
	return p * 0.5 + 0.5;
}

fn decode_normal(e: vec2f) -> vec3f
{
	let f = e * 2.0 - 1.0;
	var n = vec3f(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	let t = clamp(-n.z, 0.0, 1.0);
	n.x += select(t, -t, n.x >= 0.0);
	n.y += select(t, -t, n.y >= 0.0);
	return normalize(n);
}

// Screen movement between last frame's clip position and this one's (both unjittered), in texture coordinates: the
// pixel came from uv - motion.
fn motion_vector(current: vec4f, previous: vec4f) -> vec2f
{
	let a = current.xy / max(current.w, 1e-6);
	let b = previous.xy / max(previous.w, 1e-6);
	return (a - b) * vec2f(0.5, -0.5);
}

// How much of the sky's light reaches a place with this sky light (0 deep underground, 1 in the open).
fn sky_light_factor(sky: f32) -> f32
{
	return max(frame.lighting.y, sky * sky);
}

// The share of a shadow map lit round uv, under a tent filter five texels across: nine bilinear comparisons, placed and
// weighted so the result changes smoothly as the point moves within a texel (Castano's optimised PCF).
fn shadow_filter(uv: vec2f, cascade: u32, depth: f32) -> f32
{
	let size = f32(textureDimensions(shadowMap).x);
	let texels = uv * size;
	let base = floor(texels + 0.5);
	let part = texels + 0.5 - base;
	let corner = base - 0.5;
	let wx = vec3f(4.0 - 3.0 * part.x, 7.0, 1.0 + 3.0 * part.x);
	let wy = vec3f(4.0 - 3.0 * part.y, 7.0, 1.0 + 3.0 * part.y);
	let ox = vec3f((3.0 - 2.0 * part.x) / wx.x - 2.0, (3.0 + part.x) / wx.y, part.x / wx.z + 2.0);
	let oy = vec3f((3.0 - 2.0 * part.y) / wy.x - 2.0, (3.0 + part.y) / wy.y, part.y / wy.z + 2.0);
	var lit = 0.0;
	for (var y = 0; y < 3; y++)
	{
		for (var x = 0; x < 3; x++)
		{
			let at = (corner + vec2f(ox[x], oy[y])) / size;
			lit += wx[x] * wy[y] * textureSampleCompareLevel(shadowMap, shadowSampler, at, cascade, depth);
		}
	}
	return lit / 144.0;
}

// How lit a camera-relative point is in one shadow map (1 outside it).
fn shadow_slot(p: vec3f, slot: u32) -> f32
{
	let clip = frame.shadowMatrices[slot] * vec4f(p, 1.0);
	let uv = vec2f(clip.x * 0.5 + 0.5, 0.5 - clip.y * 0.5);
	let depth = clip.z - 0.0005;
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0)) || depth > 1.0) { return 1.0; }
	return shadow_filter(uv, slot, depth);
}

// How much of the sun reaches a camera-relative point with this surface normal (1 lit, 0 shadowed), from the cascaded
// shadow maps.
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
	var lit = shadow_slot(p, cascade);
	let blend = frame.shadowTexels.w;
	if (blend < 1.0) { lit = mix(shadow_slot(p, cascade + 3u), lit, blend); }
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

// Schlick's Fresnel, and its rough-surface form for light from the whole environment.
fn fresnel_schlick(cosine: f32, f0: vec3f) -> vec3f
{
	return f0 + (1.0 - f0) * pow(1.0 - clamp(cosine, 0.0, 1.0), 5.0);
}

fn fresnel_schlick_rough(cosine: f32, f0: vec3f, roughness: f32) -> vec3f
{
	return f0 + (max(vec3f(1.0 - roughness), f0) - f0) * pow(1.0 - clamp(cosine, 0.0, 1.0), 5.0);
}

// Cook-Torrance specular (GGX distribution, Smith-Schlick visibility) for one light, times n.l, scaled by pi to match
// diffuse light given as albedo * radiance * n.l.
fn ggx_specular(n: vec3f, v: vec3f, l: vec3f, roughness: f32, f0: vec3f) -> vec3f
{
	let nl = max(dot(n, l), 0.0);
	if (nl <= 0.0) { return vec3f(0.0); }
	let halfVec = v + l;
	let halfLen = length(halfVec);
	if (halfLen < 1e-4) { return vec3f(0.0); }
	let h = halfVec / halfLen;
	let nv = max(dot(n, v), 1e-4);
	let nh = max(dot(n, h), 0.0);
	let a = max(roughness * roughness, 0.01);
	let a2 = a * a;
	let denom = nh * nh * (a2 - 1.0) + 1.0;
	let d = a2 / (pi * denom * denom);
	let k = a * 0.5;
	let visibility = 1.0 / ((nl * (1.0 - k) + k) * (nv * (1.0 - k) + k) * 4.0);
	return fresnel_schlick(max(dot(h, v), 0.0), f0) * (d * visibility * nl * pi);
}

// Diffuse light from the frame's point lights on a camera-relative point with normal n (no shadows).
fn point_lighting(relative: vec3f, n: vec3f) -> vec3f
{
	var total = vec3f(0.0);
	let count = u32(frame.jitter.z);
	for (var i = 0u; i < count; i++)
	{
		let light = pointLights[i];
		let offset = light.position.xyz - relative;
		let distance2 = max(dot(offset, offset), 0.25);
		let radius = light.position.w;
		if (distance2 >= radius * radius) { continue; }
		let l = offset * inverseSqrt(distance2);
		// Inverse square, windowed to reach 0 at the radius.
		let window = pow(clamp(1.0 - pow(distance2 / (radius * radius), 2.0), 0.0, 1.0), 2.0);
		total += light.colour.rgb * (max(dot(n, l), 0.0) * window / distance2);
	}
	return total;
}

// A per-pixel value in [0, 1) that changes every frame (interleaved gradient noise), to dither ray marches.
fn pixel_noise(pixel: vec2f) -> f32
{
	let p = pixel + vec2f(5.588238, 5.588238) * (frame.time.z % 64.0);
	return fract(52.9829189 * fract(dot(p, vec2f(0.06711056, 0.00583715))));
}
