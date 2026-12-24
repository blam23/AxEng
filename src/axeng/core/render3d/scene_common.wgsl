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
	wrapped: vec4f,	// xyz: the camera position wrapped to +-32768, centred on zero (for world-anchored patterns); w: 1 with the camera inside a body
	lighting: vec4f,	// block light intensity, darkest sky light factor, reflections (0 off, 1 screen space, 2..4 traced, better and better), reflection roughness cut-off
	jitter: vec4f,	// xy: this frame's jitter in clip units; z: point light count; w: unused
	shadowMatrices: array<mat4x4f, 6>,	// camera-relative to clip space: each cascade, newer sun then older
	shadowSplits: vec4f,	// each cascade's far distance, then the shadow strength (0: none)
	shadowTexels: vec4f,	// each cascade's texel size in blocks; w: how far from the older sun to the newer
	wind: vec4f,	// xy: the wind's world x and z (direction times strength); z: gustiness; w: 1 with swaying vertices on
	cloudParams: vec4f,	// x: coverage (0 off), y: density, z: base Y relative to camera, w: thickness
	cloudStyle: vec4f,	// x: shadow strength, y: darkness, z: wrapped cloud origin X, w: wrapped cloud origin Z
	weather: vec4f,	// x: precipitation intensity, y: snow mix, z: inner fade radius, w: lightning intensity
	lightningPos: vec4f,	// xyz: camera-relative strike top position, w: camera-relative ground Y
	lightningExtra: vec4f,	// x: bolt seed (0 for sheet only), y: whose turn it is in the clouds' sun depth, z: 1 when all of it is drawn; w: unused
	starParams: vec4f,	// x: star brightness, y: galaxy brightness, z: shooting star rate, w: fog light (0 dark .. 1 the sky's)
	starAxis: vec4f,	// xyz: the celestial sphere's axis; w: its turn in radians
	moonDirection: vec4f,	// xyz: towards the moon; w: its disc cosine
	moonColour: vec4f,	// rgb: radiance of its lit side (0: no moon)
	moonLight: vec4f,	// xyz: towards what lights the moon (its phase)
	twilight: vec4f,	// xyz: towards the sun, even below the horizon; w: the sunrise or sunset glow's strength (0 none)
	shadowTint: vec4f,	// x: 1 when the shadow tint maps are drawn (translucent casters colour the sun's light); yzw: unused
	indirectOffset: vec4f,	// xyz: camera position relative to the indirect volume's origin; w: 1 when active (0 off)
	indirectOrigin: vec4i,	// xyz: the indirect volume's least corner in world voxels; w: 1 with radiance cascades
	cloudWeather: vec4f,	// xy: the cloud weather map's corner relative to the camera (clouds' space); z: 1 / its span; w: 1 when set
	precipitationCover: vec4f,	// xy: the precipitation cover's corner relative to the camera (world XZ); z: the camera's world Y; w: 1 when set
	precipitationSnow: vec4f,	// xy: the snow map's corner relative to the camera (world XZ); z: 1 / its span; w: 1 when set
	blockLightShape: vec4f,	// x: the block light's hotspot strength, y: the level it starts at, z: blockLightInCascades, w: softVoxelNormals (SceneEnvironment)
	cloudShape: vec4f,	// x: how far up the deck (a fraction of its thickness) fair-weather clouds' bases sit; yz: the way the weather drifts (world x and z, unit length); w: 1 when the indirect volume holds the voxels round the camera
	cloudGrid: vec4f,	// xy: the clouds' image's size in pixels; zw: which pixel of every two by two is marched this frame
};

struct PointLight
{
	position: vec4f,	// camera-relative; w: radius (no light beyond it)
	colour: vec4f,	// linear radiance at one block
	shadow: vec4f,	// x: its shadow cube (-1 for none), y: how much its shadow darkens voxel light, z: its shadow's near distance
};

@group(0) @binding(0) var<uniform> frame: Frame;
@group(0) @binding(1) var shadowMap: texture_depth_2d_array;
@group(0) @binding(2) var shadowSampler: sampler_comparison;
@group(0) @binding(3) var<storage, read> pointLights: array<PointLight>;
// How dense the cloud deck is over a grid of cells in the clouds' own space (scene_cloud_shadow.wgsl), around the camera.
@group(0) @binding(4) var cloudShadowMap: texture_2d<f32>;
@group(0) @binding(5) var cloudShadowSampler: sampler;
// Per cascade: the sun's light let through translucent casters (rgb) and the nearest one's depth (alpha).
@group(0) @binding(6) var shadowTintMap: texture_2d_array<f32>;
// Shadowed point lights' cubes: six layers each (+X, -X, +Y, -Y, +Z, -Z), and each layer's camera-relative view-projection.
@group(0) @binding(7) var pointShadowMap: texture_depth_2d_array;
@group(0) @binding(8) var<storage, read> pointShadowMatrices: array<mat4x4f>;
// Indirect light volume (IndirectLight): per-voxel gathered light and direction, and the wrapped 3D voxel material volume.
@group(0) @binding(9) var<storage, read> indirectState: array<vec4u>;
@group(0) @binding(10) var indirectVoxels: texture_3d<f32>;
// Weather over the clouds from place to place (CloudWeatherMap): coverage, density, darkness and precipitation.
@group(0) @binding(11) var cloudWeatherMap: texture_2d<f32>;
@group(0) @binding(12) var cloudWeatherSampler: sampler;
// What stops precipitation round the camera (PrecipitationCover): the world Y of the top of the highest cover per column.
@group(0) @binding(13) var precipitationCoverMap: texture_2d<f32>;
// How much of the precipitation is snow from place to place (PrecipitationSnowMap), in world XZ.
@group(0) @binding(14) var precipitationSnowMap: texture_2d<f32>;
// How much sunlight gets through the clouds, over a grid on the deck's bottom (cloud_sunlight).
@group(0) @binding(15) var cloudSunMap: texture_2d<f32>;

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

// The camera-relative place drawn at a pixel, from its fragment position (so vertices need not pass it along: with many
// small triangles, what they pass costs more than working it out here).
fn pixel_relative(position: vec4f) -> vec3f
{
	let w = 1.0 / position.w;
	let ndc = position.xy * frame.screen.zw * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0);
	return (frame.inverseViewProjection * vec4f(ndc * w, frame.camera.w, w)).xyz;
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

// The same over a tent three texels across: four bilinear comparisons, for where the texels are small.
fn shadow_filter_small(uv: vec2f, cascade: u32, depth: f32) -> f32
{
	let size = f32(textureDimensions(shadowMap).x);
	let offset = 0.5 / size;
	var lit = textureSampleCompareLevel(shadowMap, shadowSampler, uv + vec2f(-offset, -offset), cascade, depth);
	lit += textureSampleCompareLevel(shadowMap, shadowSampler, uv + vec2f(offset, -offset), cascade, depth);
	lit += textureSampleCompareLevel(shadowMap, shadowSampler, uv + vec2f(-offset, offset), cascade, depth);
	lit += textureSampleCompareLevel(shadowMap, shadowSampler, uv + vec2f(offset, offset), cascade, depth);
	return lit * 0.25;
}

// How lit a camera-relative point is in one shadow map (1 outside it). `taps` picks the filter: 1 a single bilinear
// comparison, 4 a three-texel tent, anything else the five-texel tent.
fn shadow_slot(p: vec3f, slot: u32, taps: u32) -> f32
{
	let clip = frame.shadowMatrices[slot] * vec4f(p, 1.0);
	let uv = vec2f(clip.x * 0.5 + 0.5, 0.5 - clip.y * 0.5);
	let depth = clip.z - 0.0005;
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0)) || depth > 1.0) { return 1.0; }
	if (taps == 1u) { return textureSampleCompareLevel(shadowMap, shadowSampler, uv, slot, depth); }
	if (taps == 4u) { return shadow_filter_small(uv, slot, depth); }
	return shadow_filter(uv, slot, depth);
}

// Tileable 2D value noise for clouds, periodic in `period` cells (power of two) so the 16384-block domain wraps seamlessly.
fn cloud_hash2(cell: vec2i, period: i32) -> f32
{
	let mask = u32(period - 1);
	let wx = bitcast<u32>(cell.x) & mask;
	let wy = bitcast<u32>(cell.y) & mask;
	var h = wx * 374761393u + wy * 668265263u + u32(period) * 1442695041u;
	h = (h ^ (h >> 13u)) * 1274126177u;
	return f32((h ^ (h >> 16u)) & 0xFFFFu) / 65535.0;
}

// Anisotropic tileable 2D value noise, periodic in (periodX, periodY) cells (powers of two) so 4096-block domains wrap
// seamlessly even when stretched along one axis (e.g. wispy cirrus streaks).
fn cloud_hash2_aniso(cell: vec2i, periodX: i32, periodY: i32) -> f32
{
	let wx = bitcast<u32>(cell.x) & u32(periodX - 1);
	let wy = bitcast<u32>(cell.y) & u32(periodY - 1);
	var h = wx * 374761393u + wy * 668265263u + u32(periodX + periodY * 17) * 1442695041u;
	h = (h ^ (h >> 13u)) * 1274126177u;
	return f32((h ^ (h >> 16u)) & 0xFFFFu) / 65535.0;
}

fn cloud_noise2_aniso(p: vec2f, periodX: i32, periodY: i32) -> f32
{
	let cell = vec2i(floor(p));
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	let a = cloud_hash2_aniso(cell, periodX, periodY);
	let b = cloud_hash2_aniso(cell + vec2i(1, 0), periodX, periodY);
	let c = cloud_hash2_aniso(cell + vec2i(0, 1), periodX, periodY);
	let d = cloud_hash2_aniso(cell + vec2i(1, 1), periodX, periodY);
	return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

fn cloud_noise2(p: vec2f, period: i32) -> f32
{
	return cloud_noise2_aniso(p, period, period);
}

// The weather over the clouds at a camera-relative XZ: x coverage, y density, z darkness, w precipitation. From the
// cloud weather map where one is set, otherwise the environment's everywhere (with no precipitation beyond the camera's).
fn cloud_weather(relativeXZ: vec2f) -> vec4f
{
	if (frame.cloudWeather.w < 0.5) { return vec4f(frame.cloudParams.x, frame.cloudParams.y, frame.cloudStyle.y, 0.0); }
	let uv = (relativeXZ - frame.cloudWeather.xy) * frame.cloudWeather.z;
	return textureSampleLevel(cloudWeatherMap, cloudWeatherSampler, uv, 0.0);
}

// Whether rain and snow reach a camera-relative point (x: 1 open, 0 under cover) and whether the precipitation cover knows
// its column (y: 1 known; 0 outside it or without one, when x is 1).
fn precipitation_open(relative: vec3f) -> vec2f
{
	if (frame.precipitationCover.w < 0.5) { return vec2f(1.0, 0.0); }
	let texel = vec2i(floor(relative.xz - frame.precipitationCover.xy));
	let size = vec2i(textureDimensions(precipitationCoverMap));
	if (any(texel < vec2i(0)) || any(texel >= size)) { return vec2f(1.0, 0.0); }
	let top = textureLoad(precipitationCoverMap, texel, 0).r;
	return vec2f(select(0.0, 1.0, relative.y + frame.precipitationCover.z >= top - 0.02), 1.0);
}

// Whether any precipitation may fall anywhere in view (so surfaces need to look for it): round the camera, or anywhere
// the cloud weather map says (not from inside a body of liquid).
fn precipitation_anywhere() -> bool
{
	return frame.weather.x > 0.001 || (frame.cloudWeather.w > 0.5 && frame.wrapped.w < 0.5);
}

// The precipitation at a camera-relative XZ: x how heavy (0 none .. 1 heavy), y how much of it is snow (0 rain .. 1
// snow). From the cloud weather and snow maps where they are set, otherwise the environment's everywhere.
fn precipitation_at(relativeXZ: vec2f) -> vec2f
{
	var amount = frame.weather.x;
	if (frame.cloudWeather.w > 0.5) { amount = select(cloud_weather(relativeXZ).w, 0.0, frame.wrapped.w > 0.5); }
	var snow = frame.weather.y;
	if (frame.precipitationSnow.w > 0.5)
	{
		let uv = (relativeXZ - frame.precipitationSnow.xy) * frame.precipitationSnow.z;
		snow = textureSampleLevel(precipitationSnowMap, cloudWeatherSampler, uv, 0.0).r;
	}
	return vec2f(clamp(amount, 0.0, 1.0), clamp(snow, 0.0, 1.0));
}

// Where the clouds' flat bases sit, as a fraction of the deck's thickness, for how dark the weather there is: fair-weather
// clouds ride above the deck's bottom (SceneEnvironment::cloudFairLift), heavy ones sink to it.
fn cloud_lift(darkness: f32) -> f32
{
	return frame.cloudShape.x * (1.0 - smoothstep(0.1, 0.6, darkness));
}

// How tall the cloud over a place stands, as a fraction of the deck above its base: puffs and low banks where the cover is
// thin, a few great towers over fair ground, layers of rain cloud, and storms that fill the deck. `base` is
// cloud_base_density there and `weather` cloud_weather.
fn cloud_top(cloudXZ: vec2f, base: f32, weather: vec4f) -> f32
{
	let towering = cloud_noise2(cloudXZ * (1.0 / 2048.0) + vec2f(3.7, 1.3), 8) * 0.62
		+ cloud_noise2(cloudXZ * (1.0 / 512.0) + vec2f(13.7, 29.3), 32) * 0.38;
	let lumps = cloud_noise2(cloudXZ * (1.0 / 256.0) + vec2f(4.1, 17.9), 64);
	let core = smoothstep(0.0, 0.85, base);
	let low = min((60.0 + 260.0 * core * mix(0.55, 1.35, lumps)) / frame.cloudParams.w, 1.0);
	let tower = smoothstep(0.44, 0.66, towering) * core * mix(0.62, 1.0, lumps);
	let storm = smoothstep(0.72, 0.90, weather.z);
	let wet = smoothstep(0.75, 0.95, weather.x);
	let layered = wet * mix(0.15, 0.40, core * lumps);
	let towers = storm * mix(0.45, 0.98, core * mix(0.40, 1.0, lumps));
	return clamp(mix(low, 1.0, max(tower * (1.0 - wet * 0.6), max(layered, towers))), 0.02, 1.0);
}

// How much the deck curves down with distance so it meets the horizon, seen from below or inside it. Seen from above there
// is none: the march only covers the flat slab, so a curved deck would drop out of it from the distance inwards.
fn cloud_curve() -> f32
{
	return 0.0000045 * smoothstep(-300.0, 0.0, frame.cloudParams.z + frame.cloudParams.w);
}

// The scene depth past which the clouds on a pixel's ray no longer change: where the ray leaves the deck downwards (0, the
// sky, where it does not). What lies behind the deck, near or far or nothing at all, has the same clouds in front of it, so
// depths are held to at least this before they are compared.
fn cloud_depth_floor(ndc: vec2f) -> f32
{
	let baseY = frame.cloudParams.z;
	if (baseY >= 0.0) { return 0.0; }
	const reference = 0.01;
	let point = frame.inverseViewProjection * vec4f(ndc, reference, 1.0);
	let y = point.y / point.w;
	if (y >= 0.0) { return 0.0; }
	return min(reference * y / baseY, 1.0);
}

// The farthest scene depth (reverse, so the least) under a pixel of the clouds' image: any sky inside a leaf canopy or
// beside a solid edge keeps it marching the full cloud, instead of flipping between sky and geometry under jitter.
fn cloud_footprint_depth(sceneDepthTexture: texture_depth_2d, pixel: vec2i) -> f32
{
	let fullSize = vec2i(textureDimensions(sceneDepthTexture));
	let scale = vec2f(fullSize) / frame.cloudGrid.xy;
	let start = clamp(vec2i(floor(vec2f(pixel) * scale + 1e-3)), vec2i(0), fullSize - 1);
	let end = clamp(vec2i(ceil(vec2f(pixel + 1) * scale - 1e-3)), start + 1, fullSize);
	var depth = 1.0;
	for (var y = start.y; y < end.y; y++)
	{
		for (var x = start.x; x < end.x; x++)
		{
			depth = min(depth, textureLoad(sceneDepthTexture, vec2i(x, y), 0));
			if (depth <= 1e-6) { return depth; }
		}
	}
	return depth;
}

// The light shafts are worked out on a grid of cloudGrid.xy pixels. Where anti-aliasing averages the frames, only for one
// pixel of each block of `shaft_stride` a side, another one (`shaft_turn`) each frame.
fn shaft_stride() -> i32
{
	return select(1, 2, frame.time.z > 0.5);
}

fn shaft_turn() -> vec2i
{
	return select(vec2i(0), vec2i(frame.cloudGrid.zw), frame.time.z > 0.5);
}

// How much cloud stands over a wrapped cloud-space XZ coordinate (0 none .. 1 a cloud's core), for a coverage (0..1).
// Periodic in 16384 blocks, every octave dividing it evenly.
fn cloud_base_density(cloudXZ: vec2f, coverage: f32) -> f32
{
	if (coverage <= 0.001) { return 0.0; }
	// Bent by a broad swirl, so the noise's grid does not show in the clouds' outlines.
	let swirl = vec2f(cloud_noise2(cloudXZ * (1.0 / 512.0) + vec2f(17.3, 5.9), 32),
		cloud_noise2(cloudXZ * (1.0 / 512.0) + vec2f(2.7, 23.1), 32)) - 0.5;
	let p = cloudXZ + swirl * 380.0;
	// Broad banks with wide clear sky between them, down to single clouds.
	let n0 = cloud_noise2(p * (1.0 / 2048.0) + vec2f(1.9, 6.3), 8);
	let n1 = cloud_noise2(p * (1.0 / 1024.0) + vec2f(5.3, 1.7), 16);
	let n2 = cloud_noise2(p * (1.0 / 512.0) + vec2f(2.1, 8.9), 32);
	let n3 = cloud_noise2(p * (1.0 / 256.0) + vec2f(7.4, 3.2), 64);
	let n4 = cloud_noise2(p * (1.0 / 128.0) + vec2f(9.3, 2.7), 128);
	let fbm = n0 * 0.25 + n1 * 0.25 + n2 * 0.27 + n3 * 0.15 + n4 * 0.08;
	let threshold = mix(0.78, 0.18, coverage);
	return clamp((fbm - threshold) / 0.28, 0.0, 1.0);
}

// How much cloud is overhead at a camera-relative XZ (0 a clear gap .. 1 solid cloud), from the deck's footprint, so
// rain and snow fall only from cloud. 1 everywhere with the clouds off.
fn cloud_overhead(relativeXZ: vec2f) -> f32
{
	if (frame.cloudParams.x <= 0.0) { return 1.0; }
	let weather = cloud_weather(relativeXZ);
	return smoothstep(0.05, 0.28, cloud_base_density(relativeXZ + frame.cloudStyle.zw, weather.x));
}

// The cloud shadow map's size in cells and each cell's size in blocks; it reaches about 6,000 blocks each way from the
// camera. Its origin is snapped to whole cells in the clouds' space, so the cells stay put as the camera moves.
const cloud_shadow_texels = 1024.0;
const cloud_shadow_cell = 12.0;
fn cloud_shadow_origin() -> vec2f
{
	return floor(frame.cloudStyle.zw / cloud_shadow_cell) * cloud_shadow_cell;
}

// The clouds' sun map (fs_cloud_sun in scene_clouds.wgsl): for each cell of a grid on the deck's bottom, how much sunlight
// gets there through the clouds, marched towards the sun. Laid out as the cloud shadow map, over the same ground.
const cloud_sun_texels = 512.0;
const cloud_sun_cell = 24.0;
fn cloud_sun_origin() -> vec2f
{
	return floor(frame.cloudStyle.zw / cloud_sun_cell) * cloud_sun_cell;
}

// Towards the sun, never so level that the map's rays run on for ever.
fn cloud_sun_direction() -> vec3f
{
	let sun = frame.sunDirection.xyz;
	return normalize(vec3f(sun.x, max(sun.y, 0.12), sun.z));
}

// How much sunlight comes through the clouds to a camera-relative point below them (1 all).
fn cloud_sunlight(relative: vec3f) -> f32
{
	let sun = cloud_sun_direction();
	let hit = relative.xz + sun.xz * (max(frame.cloudParams.z - relative.y, 0.0) / sun.y) + frame.cloudStyle.zw;
	let uv = (hit - cloud_sun_origin()) / (cloud_sun_cell * cloud_sun_texels) + 0.5;
	let edge = max(abs(uv.x - 0.5), abs(uv.y - 0.5));
	if (edge >= 0.5) { return 1.0; }
	return mix(textureSampleLevel(cloudSunMap, cloudShadowSampler, uv, 0.0).r, 1.0, smoothstep(0.44, 0.5, edge));
}

// Fraction of direct sunlight passing through the cloud deck onto a camera-relative point (1 lit, <1 shadowed).
fn cloud_shadow(relative: vec3f) -> f32
{
	let coverage = frame.cloudParams.x;
	let shadowStrength = frame.cloudStyle.x;
	if (coverage <= 0.001 || shadowStrength <= 0.001 || frame.sunDirection.y <= 0.02) { return 1.0; }
	let baseY = frame.cloudParams.z;
	let thickness = frame.cloudParams.w;
	let topY = baseY + thickness;
	if (relative.y >= topY) { return 1.0; }
	// Fade shadow smoothly if the surface rises into the cloud layer, and as the sun sets.
	let belowFactor = clamp((topY - relative.y) / max(thickness * 0.5, 1.0), 0.0, 1.0) * smoothstep(0.02, 0.10, frame.sunDirection.y);
	return mix(1.0, cloud_sunlight(relative), shadowStrength * belowFactor);
}

// Triple-lobe Henyey-Greenstein phase function: razor-bright forward silver lining around the sun, warm mid-angle
// forward scatter, and gentle back-scatter so sunlit faces stay luminous.
fn cloud_phase(cosTheta: f32) -> f32
{
	let g1 = 0.85;
	let g2 = 0.38;
	let g3 = -0.22;
	let p1 = (1.0 - g1 * g1) / (4.0 * pi * pow(max(1.0 + g1 * g1 - 2.0 * g1 * cosTheta, 1e-4), 1.5));
	let p2 = (1.0 - g2 * g2) / (4.0 * pi * pow(max(1.0 + g2 * g2 - 2.0 * g2 * cosTheta, 1e-4), 1.5));
	let p3 = (1.0 - g3 * g3) / (4.0 * pi * pow(max(1.0 + g3 * g3 - 2.0 * g3 * cosTheta, 1e-4), 1.5));
	return p1 * 0.42 + p2 * 0.36 + p3 * 0.22;
}

// Lightweight cloud reflection along a reflected ray (premultiplied rgb, alpha), sampling the cloud density map at
// three heights through the cloud slab so reflective surfaces mirror the sky's clouds with 3D parallax and lighting.
fn cloud_reflection(origin: vec3f, rayDir: vec3f) -> vec4f
{
	let coverage = frame.cloudParams.x;
	let baseY = frame.cloudParams.z;
	let thickness = frame.cloudParams.w;
	if (coverage <= 0.001 || thickness <= 0.5 || rayDir.y <= 0.01) { return vec4f(0.0); }
	let topY = baseY + thickness;
	if (origin.y >= topY) { return vec4f(0.0); }

	let sunDir = frame.sunDirection.xyz;
	let phaseVal = cloud_phase(dot(rayDir, sunDir));
	let sunLift = smoothstep(-0.14, 0.03, sunDir.y);
	let lightningGlow = frame.weather.w;
	let lightningOrigin = frame.lightningPos.xyz;
	let mapSpan = cloud_shadow_cell * cloud_shadow_texels;
	let mapOrigin = cloud_shadow_origin();
	let curveA = dot(rayDir.xz, rayDir.xz) * 0.0000045;

	// (Low in the clouds and well up them, wherever their bases sit in the deck.)
	let lift = cloud_lift(frame.cloudStyle.y);
	let body = min(thickness * (1.0 - lift), 240.0);
	let heights = array<f32, 2>(lift + 0.22 * body / thickness, lift + 0.65 * body / thickness);

	var transmittance = 1.0;
	var scattered = vec3f(0.0);
	var midDist = 0.0;

	for (var i = 0; i < 2; i++)
	{
		let h = heights[i];
		let rise = baseY + thickness * h - origin.y;
		if (rise <= 0.0) { continue; }
		let t = 2.0 * rise / (rayDir.y + sqrt(rayDir.y * rayDir.y + 4.0 * curveA * rise));
		if (i == 0 || midDist == 0.0) { midDist = t; }
		let p = origin + rayDir * t;
		let noiseXZ = p.xz + frame.cloudStyle.zw;
		let mapUv = (noiseXZ - mapOrigin) / mapSpan + 0.5;
		if (any(mapUv <= vec2f(0.01)) || any(mapUv >= vec2f(0.99))) { continue; }

		let cell = textureSampleLevel(cloudShadowMap, cloudShadowSampler, mapUv, 0.0);
		let rawD = cell.r;
		if (rawD <= 0.002) { continue; }
		let densityScale = max(cell.g, 0.01);
		let darkness = cell.b;
		let base = clamp(rawD / densityScale, 0.0, 1.0);
		let topHeight = lift + cell.a * (1.0 - lift);
		let topFade = 1.0 - smoothstep(mix(lift, topHeight, 0.45), topHeight, h);
		let d = max(base * topFade - 0.12, 0.0) * 1.55 * densityScale;
		if (d <= 0.002) { continue; }

		// Self-shadowing towards the sun from a single offset lookup in the cloud density map.
		let inBody = clamp((h - lift) * thickness / body, 0.0, 1.0);
		let sunShift = sunDir.xz * (body * (1.0 - inBody) * 0.45 / max(sunDir.y, 0.25));
		let sunUv = clamp((noiseXZ + sunShift - mapOrigin) / mapSpan + 0.5, vec2f(0.0), vec2f(1.0));
		let sunD = textureSampleLevel(cloudShadowMap, cloudShadowSampler, sunUv, 0.0).r;
		let optical = (sunD * 0.75 + rawD * 0.25) * body * 0.055;
		let direct = exp(-optical) * (0.55 + phaseVal * 2.6);
		let scatter2 = exp(-optical * 0.28) * 0.32 * (0.7 + phaseVal * 0.7);
		let scatter3 = exp(-optical * 0.07) * 0.10;
		let powder = 1.0 - 0.55 * exp(-optical * 2.2);
		let sunEnergy = (direct + scatter2 + scatter3) * mix(0.65, 1.0, powder);
		let heavier = max(darkness - frame.cloudStyle.y, 0.0);
		let directLight = frame.sunColour.rgb * (1.55 - darkness * 0.55) * (1.0 - heavier * 0.8);
		let ambientTop = (frame.skyZenith.rgb * 0.45 + frame.skyHorizon.rgb * 0.42 + frame.ambient.rgb * 0.45) * (1.0 - darkness * 0.58) * (1.0 - heavier * 0.5);
		let ambientBottom = (frame.skyZenith.rgb * 0.16 + frame.groundColour.rgb * 0.14 + frame.ambient.rgb * 0.28) * (1.0 - darkness * 0.72) * (1.0 - heavier * 0.6);
		let twilight = twilight_glow(rayDir) * (0.5 - darkness * 0.4);

		let skyAo = exp(-rawD * 0.85 * (1.0 - inBody)) * mix(0.45, 1.0, smoothstep(0.0, 0.75, inBody));
		let ambient = mix(ambientBottom, ambientTop, smoothstep(0.0, 0.85, inBody)) * mix(0.45, 1.0, skyAo)
			+ twilight * mix(0.5, 1.0, skyAo);
		var sampleLight = directLight * sunEnergy * sunLift + ambient;
		if (lightningGlow > 0.001)
		{
			let toStrike = p - lightningOrigin;
			let glow = lightningGlow * 32.0 / (1.0 + dot(toStrike, toStrike) * 0.000045);
			sampleLight += vec3f(0.55, 0.72, 1.0) * glow;
		}

		let stepLen = (body * 0.5) / max(rayDir.y, 0.12);
		let stepTrans = exp(-d * 0.11 * min(stepLen, 160.0));
		scattered += transmittance * sampleLight * (1.0 - stepTrans);
		transmittance *= stepTrans;
		if (transmittance < 0.02) { break; }
	}

	let alpha = 1.0 - transmittance;
	if (alpha <= 0.001) { return vec4f(0.0); }
	let horizonFade = 1.0 - smoothstep(1800.0, 2900.0, midDist);
	let fogT = fog_transmittance(rayDir * midDist);
	let fogged = mix(sky_colour(rayDir) * alpha, scattered, mix(0.35, 1.0, fogT));
	return vec4f(fogged * horizonFade, alpha * horizonFade);
}

// How much of the sun reaches a camera-relative point with this surface normal (1 lit, 0 shadowed), from the cascaded
// shadow maps and the cloud deck overhead.
fn sun_visibility(relative: vec3f, normal: vec3f) -> f32
{
	let cShadow = cloud_shadow(relative);
	let strength = frame.shadowSplits.w;
	let distance = length(relative);
	if (strength <= 0.0 || distance >= frame.shadowSplits.z) { return cShadow; }
	var cascade = 2u;
	if (distance < frame.shadowSplits.x) { cascade = 0u; }
	else if (distance < frame.shadowSplits.y) { cascade = 1u; }
	let texel = frame.shadowTexels[cascade];
	// Pushed out along the normal by a texel or two, so surfaces do not shadow themselves.
	let p = relative + normal * (texel * 1.5);
	// Near cascade gets a 4-tap tent filter (smoothed further by TAA); mid/far cascades and light shafts use 1-tap hardware PCF.
	let taps = select(4u, 1u, all(normal == vec3f(0.0)) || cascade > 0u);
	var lit = shadow_slot(p, cascade, taps);
	let blend = frame.shadowTexels.w;
	if (blend < 1.0) { lit = mix(shadow_slot(p, cascade + 3u, taps), lit, blend); }
	// Fades out towards the end of the last cascade, so there is no edge.
	let fade = clamp((frame.shadowSplits.z - distance) / (frame.shadowSplits.z * 0.15), 0.0, 1.0);
	return mix(1.0, lit, strength * fade) * cShadow;
}

// The colour the sun's light has taken through translucent casters (coloured glass) on its way to a camera-relative point,
// in one cascade (white with none between).
fn sun_tint(p: vec3f, cascade: u32) -> vec3f
{
	if (frame.shadowTint.x < 0.5) { return vec3f(1.0); }
	let clip = frame.shadowMatrices[cascade] * vec4f(p, 1.0);
	let uv = vec2f(clip.x * 0.5 + 0.5, 0.5 - clip.y * 0.5);
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0)) || clip.z > 1.0) { return vec3f(1.0); }
	let tint = textureSampleLevel(shadowTintMap, cloudShadowSampler, uv, cascade, 0.0);
	// Only what lies beyond the caster from the sun is tinted (not the glass itself).
	let beyond = smoothstep(0.0005, 0.0015, clip.z - tint.a);
	return mix(vec3f(1.0), tint.rgb, beyond);
}

// The sun's light reaching a camera-relative point with this normal, as a colour: sun_visibility, tinted by what
// translucent casters it came through.
fn sun_light(relative: vec3f, normal: vec3f) -> vec3f
{
	let lit = sun_visibility(relative, normal);
	let distance = length(relative);
	if (lit <= 0.0 || frame.shadowTint.x < 0.5 || distance >= frame.shadowSplits.z) { return vec3f(lit); }
	var cascade = 2u;
	if (distance < frame.shadowSplits.x) { cascade = 0u; }
	else if (distance < frame.shadowSplits.y) { cascade = 1u; }
	return lit * sun_tint(relative + normal * (frame.shadowTexels[cascade] * 1.5), cascade);
}

// The glow of a sunrise or sunset (SceneEnvironment::twilight): a hot band along the horizon, strongest towards the sun,
// then pink and violet bands rising above it, a pale pink arch on the opposite side of the sky (the belt of Venus) and a
// wide warm halo round the sun. Part of the sky's colour, so the fog takes it too.
fn twilight_glow(direction: vec3f) -> vec3f
{
	let strength = frame.twilight.w;
	if (strength <= 0.0) { return vec3f(0.0); }
	let sun = frame.twilight.xyz;
	let up = max(direction.y, 0.0);
	let flatView = normalize(direction.xz + vec2f(1e-5, 0.0));
	let flatSun = normalize(sun.xz + vec2f(1e-5, 0.0));
	let facing = dot(flatView, flatSun) * 0.5 + 0.5;
	let toward = facing * facing * facing;
	let horizon = vec3f(1.0, 0.38, 0.1) * exp(-up * 7.0) * (0.15 + 2.5 * toward);
	let pink = vec3f(1.0, 0.32, 0.42) * exp(-pow((up - 0.14) / 0.14, 2.0)) * (0.08 + 0.55 * toward);
	let violet = vec3f(0.42, 0.22, 0.75) * exp(-pow((up - 0.34) / 0.26, 2.0)) * (0.04 + 0.3 * toward);
	let venus = vec3f(0.95, 0.5, 0.62) * exp(-pow((up - 0.1) / 0.09, 2.0)) * (1.0 - facing) * 0.3;
	let cosSun = max(dot(direction, sun), 0.0);
	let halo = vec3f(1.0, 0.5, 0.18) * (pow(cosSun, 4.0) * 0.22 + pow(cosSun, 30.0) * 0.9);
	// Only the sky above the horizon glows (fog rays that dip a little below it fade out).
	return (horizon + pink + violet + venus + halo) * strength * smoothstep(-0.3, 0.0, direction.y) * 1.15;
}

// The sky's radiance looking along a normalised direction.
fn sky_colour(direction: vec3f) -> vec3f
{
	let up = direction.y;
	let horizon = frame.skyHorizon.rgb;
	var colour: vec3f;
	if (up >= 0.0)
	{
		colour = mix(horizon, frame.skyZenith.rgb, sqrt(clamp(up, 0.0, 1.0)));
	}
	else
	{
		colour = mix(horizon, frame.groundColour.rgb, clamp(-up * 4.0, 0.0, 1.0));
	}
	// A glow round the sun.
	let towardsSun = max(dot(direction, frame.sunDirection.xyz), 0.0);
	let s2 = towardsSun * towardsSun;
	let s4 = s2 * s2;
	let s8 = s4 * s4;
	let s16 = s8 * s8;
	let s32 = s16 * s16;
	let s64 = s32 * s32;
	colour += frame.sunColour.rgb * (s64 * 0.08 + s8 * 0.03);
	colour += twilight_glow(direction);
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
	// Subtle Mie forward-scattering around the sun/twilight on distant silhouettes so backlit ridges soften into haze.
	var t = transmittance;
	if (frame.fog.x > 0.0)
	{
		let dist = length(relative);
		let farFade = smoothstep(140.0, 1600.0, dist);
		let sunDir = select(frame.sunDirection.xyz, frame.twilight.xyz, frame.twilight.w > 0.01);
		let cosSun = max(dot(direction, sunDir), 0.0);
		let scatter = pow(cosSun, 5.0) * farFade * (0.14 + 0.14 * frame.twilight.w);
		t *= 1.0 - scatter;
	}
	return mix(sky_colour(direction) * frame.starParams.w, colour, t);
}

// Schlick's Fresnel, and its rough-surface form for light from the whole environment.
fn fresnel_schlick(cosine: f32, f0: vec3f) -> vec3f
{
	let t = 1.0 - clamp(cosine, 0.0, 1.0);
	let t2 = t * t;
	return f0 + (1.0 - f0) * (t2 * t2 * t);
}

fn fresnel_schlick_rough(cosine: f32, f0: vec3f, roughness: f32) -> vec3f
{
	let t = 1.0 - clamp(cosine, 0.0, 1.0);
	let t2 = t * t;
	return f0 + (max(vec3f(1.0 - roughness), f0) - f0) * (t2 * t2 * t);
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
	// Cap extreme grazing peaks so bright sun glints never overflow rgba16float (65504) into Inf/NaN.
	return fresnel_schlick(max(dot(h, v), 0.0), f0) * min(d * visibility * nl * pi, 128.0);
}

// How lit a camera-relative point (pushed off its surface along n) is in a shadowed point light's cube (1 lit).
fn point_shadow(light: PointLight, relative: vec3f, n: vec3f) -> f32
{
	let cube = u32(light.shadow.x);
	let distance = length(relative - light.position.xyz);
	// Pushed out by about a texel at that distance (a 90 degree face of point_shadow_resolution texels).
	let p = relative + n * (0.012 * distance + 0.02);
	let fromLight = p - light.position.xyz;
	let a = abs(fromLight);
	var face = 0u;
	if (a.x >= a.y && a.x >= a.z) { face = select(1u, 0u, fromLight.x > 0.0); }
	else if (a.y >= a.z) { face = select(3u, 2u, fromLight.y > 0.0); }
	else { face = select(5u, 4u, fromLight.z > 0.0); }
	let layer = cube * 6u + face;
	let clip = pointShadowMatrices[layer] * vec4f(p, 1.0);
	if (clip.w <= light.shadow.z) { return 1.0; }
	let ndc = clip.xyz / clip.w;
	let uv = vec2f(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	let depth = ndc.z - 0.00002;
	let size = f32(textureDimensions(pointShadowMap).x);
	let offset = 0.5 / size;
	var lit = textureSampleCompareLevel(pointShadowMap, shadowSampler, uv + vec2f(-offset, -offset), layer, depth);
	lit += textureSampleCompareLevel(pointShadowMap, shadowSampler, uv + vec2f(offset, -offset), layer, depth);
	lit += textureSampleCompareLevel(pointShadowMap, shadowSampler, uv + vec2f(-offset, offset), layer, depth);
	lit += textureSampleCompareLevel(pointShadowMap, shadowSampler, uv + vec2f(offset, offset), layer, depth);
	return lit * 0.25;
}

// Diffuse light from the frame's point lights on a camera-relative point with geometric normal `geomN` and shading
// normal `n` (rgb), and (w) how much of the voxel light there is left by the shadows of lights standing in for glowing
// blocks (PointLight shadow.y). Lights behind the geometric plane are shadowed directly without sampling the cubemap,
// avoiding grazing back-face shadow acne (e.g. a glowing block flush in a wall). `voxelGate` (0..1) gates lights that
// stand in for glowing voxel blocks (`shadow.y > 0`) by the voxel block light present, preventing shadow-map leaks
// into sealed rooms.
fn point_lighting_shaded_geom(relative: vec3f, geomN: vec3f, n: vec3f, voxelGate: f32) -> vec4f
{
	var total = vec3f(0.0);
	var voxel = 1.0;
	let count = u32(frame.jitter.z);
	for (var i = 0u; i < count; i++)
	{
		let light = pointLights[i];
		let gate = select(1.0, voxelGate, light.shadow.y > 0.0);
		if (gate <= 0.0) { continue; }
		let offset = light.position.xyz - relative;
		let distance2 = max(dot(offset, offset), 0.25);
		let radius = light.position.w;
		if (distance2 >= radius * radius) { continue; }
		let l = offset * inverseSqrt(distance2);
		let front = dot(geomN, l) > 0.0;
		// Inverse square, windowed to reach 0 at the radius.
		let window = pow(clamp(1.0 - pow(distance2 / (radius * radius), 2.0), 0.0, 1.0), 2.0);
		let facing = select(0.0, max(dot(n, l), 0.0), front);
		var lit = 1.0;
		if (light.shadow.x >= 0.0)
		{
			lit = select(0.0, point_shadow(light, relative, geomN), front);
			// Voxel light near the light is mostly its own: its shadow darkens that too, less towards its radius.
			let share = light.shadow.y * clamp(1.0 - sqrt(distance2) / radius, 0.0, 1.0);
			voxel *= mix(1.0, lit, share);
		}
		total += light.colour.rgb * (facing * window * lit * gate / distance2);
	}
	return vec4f(total, voxel);
}

fn point_lighting_shaded(relative: vec3f, n: vec3f) -> vec4f
{
	return point_lighting_shaded_geom(relative, n, n, 1.0);
}

// Diffuse light from the frame's point lights on a camera-relative point with normal n (shadowed where they cast one).
fn point_lighting(relative: vec3f, n: vec3f) -> vec3f
{
	return point_lighting_shaded(relative, n).rgb;
}

// A per-pixel value in [0, 1) that changes every frame (interleaved gradient noise), to dither ray marches.
fn pixel_noise(pixel: vec2f) -> f32
{
	let p = pixel + vec2f(5.588238, 5.588238) * (frame.time.z % 64.0);
	return fract(52.9829189 * fract(dot(p, vec2f(0.06711056, 0.00583715))));
}

// Indirect light volume helpers (keep indirect_size in step with ax::IndirectLight::size).
const indirect_size = vec3i(128, 128, 128);

fn indirect_wrap(world: vec3i) -> vec3i
{
	return vec3i(world.x & 127, world.y & 127, world.z & 127);
}

// Whether nothing at all is in the brick of 4x4x4 voxels round a world voxel (IndirectLight keeps that in level 2).
fn indirect_brick_empty(world: vec3i) -> bool
{
	return textureLoad(indirectVoxels, indirect_wrap(world) >> vec3u(2u), 2).a <= 0.0;
}

fn indirect_index(wrapped: vec3i) -> u32
{
	return u32(wrapped.x) + 128u * (u32(wrapped.z) + 128u * u32(wrapped.y));
}

fn indirect_tag(world: vec3i) -> u32
{
	let kx = u32(world.x >> 7u) & 0x3FFu;
	let ky = u32(world.y >> 7u) & 0x3FFu;
	let kz = u32(world.z >> 7u) & 0x3FFu;
	return kx | (ky << 10u) | (kz << 20u) | 0x80000000u;
}

fn indirect_eval(irradiance: vec3f, dir: vec3f, n: vec3f) -> vec3f
{
	let directional = clamp(1.0 + dot(n, dir) * 0.65, 0.25, 1.65);
	return irradiance * directional;
}

// How much the indirect volume counts at camera-relative `relative`: 1 within 42 voxels of the camera on each axis,
// fading smoothly to 0 by 47.5 voxels (safely inside the 48-voxel minimum margin of the 128^3 volume), and clamped by
// the volume's own edge for secondary views. Because it follows the camera rather than the volume's 32-voxel snapped
// origin, crossing a chunk boundary never causes a sudden jump.
fn indirect_fade(relative: vec3f) -> f32
{
	let dist = max(abs(relative.x), max(abs(relative.y), abs(relative.z)));
	let distFade = 1.0 - smoothstep(42.0, 47.5, dist);
	if (distFade <= 0.0) { return 0.0; }
	let local = relative + frame.indirectOffset.xyz;
	let margin = min(local, vec3f(indirect_size) - local);
	let boxFade = clamp(min(min(margin.x, margin.y), margin.z) / 2.0, 0.0, 1.0);
	return distFade * boxFade;
}

// How much of the block light baked into a mesh whose voxels the indirect volume gathers from its radiance cascades stand
// in for, at camera-relative `relative`: 0 outside the volume or without cascades, rising to 1 - blockLightInCascades
// in lockstep with indirect_light's fade, so the two crossfade smoothly without doubling up.
fn indirect_glow_weight(relative: vec3f) -> f32
{
	if (frame.indirectOffset.w < 0.5 || frame.indirectOrigin.w == 0) { return 0.0; }
	return indirect_fade(relative) * (1.0 - frame.blockLightShape.z);
}

// The light block light (each channel 0..1, as voxels store it) gives: its square times the block light's radiance, and
// brighter by a light's side (SceneEnvironment::blockLightHotspot), scaled by its brightest channel so it keeps its colour.
fn block_light_radiance(block: vec3f) -> vec3f
{
	let peak = max(block.r, max(block.g, block.b));
	let over = max(peak - frame.blockLightShape.y, 0.0);
	return block * block * frame.lighting.x * (1.0 + frame.blockLightShape.x * over * over);
}

// Samples indirect light for a surface at camera-relative `relative` with geometric normal `geomNormal` and shading
// normal `shadeNormal`, reading only open voxels in front of the surface so light does not leak through walls.
// Falls back smoothly to `fallback` outside the volume, while disabled, or where voxels have not gathered light yet.
fn indirect_light(relative: vec3f, geomNormal: vec3f, shadeNormal: vec3f, fallback: vec3f, occlusion: f32) -> vec3f
{
	if (frame.indirectOffset.w < 0.5) { return fallback; }
	let edgeFade = indirect_fade(relative);
	if (edgeFade <= 0.0) { return fallback; }
	let local = relative + frame.indirectOffset.xyz;

	let samplePos = local + geomNormal * 0.5;
	let p = samplePos - vec3f(0.5);
	let base = vec3i(floor(p));
	let f = fract(p);

	var sum = vec3f(0.0);
	var totalWeight = 0.0;
	for (var dy = 0; dy <= 1; dy++)
	{
		let wy = select(1.0 - f.y, f.y, dy == 1);
		for (var dz = 0; dz <= 1; dz++)
		{
			let wz = select(1.0 - f.z, f.z, dz == 1);
			for (var dx = 0; dx <= 1; dx++)
			{
				let wx = select(1.0 - f.x, f.x, dx == 1);
				let w = wx * wy * wz;
				if (w <= 1e-5) { continue; }
				let cell = base + vec3i(dx, dy, dz);
				if (any(cell < vec3i(0)) || any(cell >= indirect_size)) { continue; }
				let toCenter = (vec3f(cell) + vec3f(0.5)) - local;
				if (dot(toCenter, geomNormal) < -0.05) { continue; }
				let world = frame.indirectOrigin.xyz + cell;
				let wrapped = indirect_wrap(world);
				if (textureLoad(indirectVoxels, wrapped, 0).a > 0.75) { continue; }
				let state = indirectState[indirect_index(wrapped)];
				if (state.w != indirect_tag(world)) { continue; }
				let rg = unpack2x16float(state.x);
				let bw = unpack2x16float(state.y);
				let dir = unpack4x8snorm(state.z).xyz;
				sum += indirect_eval(vec3f(rg.x, rg.y, bw.x), dir, shadeNormal) * w;
				totalWeight += w;
			}
		}
	}
	if (totalWeight <= 1e-4) { return fallback; }
	let floorAmbient = frame.ambient.rgb * frame.lighting.y;
	let gathered = max(sum / totalWeight, floorAmbient) * occlusion;
	return mix(fallback, gathered, edgeFade);
}
