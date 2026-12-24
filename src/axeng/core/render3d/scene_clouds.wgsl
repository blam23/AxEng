// Volumetric clouds: raymarched through a horizontal slab above the scene, occluded by opaque geometry. Where clouds
// stand and how tall comes from the cloud shadow map; baked 3D noise (scene_cloud_noise.wgsl) sculpts them into billowing
// tops, wispy undersides and overhangs. Lit by the sun through a long shadow march with several orders of scattering
// (bright rims against the sun, deep bellies) and by the sky and ground, with storm darkening and in-cloud lightning
// glow, and grey veils of rain below rain clouds in the distance.
// Blended premultiplied over the HDR target before reflections and translucent passes so water reflects the clouds.
// Follows scene_common.wgsl.

@group(1) @binding(0) var sceneDepth: texture_depth_2d;
@group(1) @binding(1) var cloudShapeNoise: texture_3d<f32>;
@group(1) @binding(2) var cloudDetailNoise: texture_3d<f32>;
@group(1) @binding(3) var cloudNoiseSampler: sampler;
// The clouds' sun depth (cs_cloud_sun_depth): read by the march, written before it.
@group(1) @binding(4) var cloudSunDepth: texture_3d<f32>;
@group(1) @binding(5) var cloudSunDepthOut: texture_storage_3d<rgba16float, write>;

// How much light a block of the densest fair-weather cloud takes away.
const cloud_extinction = 0.10;
// The noise volumes' sizes in blocks: both divide the clouds' 16384-block period.
const cloud_shape_span = 1024.0;
const cloud_detail_span = 128.0;

struct CloudOut
{
	@builtin(position) position: vec4f,
	@location(0) ndc: vec2f,
};

@vertex
fn vs_clouds(@builtin(vertex_index) index: u32) -> CloudOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	let ndc = uv * 2.0 - 1.0;
	var out: CloudOut;
	out.position = vec4f(ndc, 0.0, 1.0);
	out.ndc = ndc;
	return out;
}

struct CloudTargets
{
	@location(0) colour: vec4f,
	@location(1) depth: f32,
};

// The cloud standing over a camera-relative point, and where in it the point is.
struct CloudColumn
{
	base: f32,	// how much cloud: 0 none .. 1 a core
	density: f32,	// the weather's density
	darkness: f32,	// the weather's darkness
	above: f32,	// blocks above the cloud's underside (with the horizon's curve)
	height: f32,	// the same as a fraction of the cloud's height
	raw: f32,	// blocks above the deck's bottom
	storm: f32,	// how much of a thunderstorm: 0 fair or plain rain .. 1
	recess: f32,	// how far the underside is drawn up here: 0 a hanging lobe .. 1 a hollow
	shelf: f32,	// how much of a shelf cloud
};

// From the cloud shadow map inside its footprint, evaluated outside it: x base (0..1), y density, z darkness, w top.
fn cloud_cell(p: vec3f) -> vec4f
{
	let noiseXZ = p.xz + frame.cloudStyle.zw;
	let mapUv = (noiseXZ - cloud_shadow_origin()) / (cloud_shadow_cell * cloud_shadow_texels) + 0.5;
	if (all(mapUv > vec2f(0.0)) && all(mapUv < vec2f(1.0)))
	{
		let cell = textureSampleLevel(cloudShadowMap, cloudShadowSampler, mapUv, 0.0);
		let density = max(cell.g, 0.01);
		return vec4f(clamp(cell.r / density, 0.0, 1.0), density, cell.b, cell.a);
	}
	let weather = cloud_weather(p.xz);
	let base = cloud_base_density(noiseXZ, weather.x);
	return vec4f(base, max(weather.y, 0.01), weather.z, cloud_top(noiseXZ, base, weather));
}

// Storms' features are sized in blocks for a deck some 600 thick or more, and shrink with a thinner one.
fn cloud_storm_scale() -> f32
{
	return clamp(frame.cloudParams.w / 600.0, 0.0, 1.0);
}

// The shelf cloud: a low wedge along the front of the rain round a storm, where the cloud is heavy but lighter a little way
// ahead (the way the weather drifts), and the storm itself follows behind.
fn cloud_shelf(p: vec3f, darkness: f32) -> f32
{
	if (darkness < 0.30 || darkness > 0.80) { return 0.0; }
	let ahead = cloud_weather(p.xz + frame.cloudShape.yz * 150.0).z;
	if (ahead > darkness - 0.10) { return 0.0; }
	let behind = max(cloud_weather(p.xz - frame.cloudShape.yz * 420.0).z, cloud_weather(p.xz - frame.cloudShape.yz * 800.0).z);
	return smoothstep(0.10, 0.30, darkness - ahead) * smoothstep(0.30, 0.48, darkness) * smoothstep(0.70, 0.80, behind);
}

fn cloud_column(p: vec3f) -> CloudColumn
{
	return cloud_column_at(p, true);
}

// `underside`: with the shape of the cloud's underside; without it (level, at its middle height) for what is only passed on
// the way to the sun, above it.
fn cloud_column_at(p: vec3f, underside: bool) -> CloudColumn
{
	let cell = cloud_cell(p);
	var out: CloudColumn;
	out.base = cell.x;
	out.density = cell.y;
	out.darkness = cell.z;
	out.storm = smoothstep(0.74, 0.88, out.darkness);
	out.raw = p.y + dot(p.xz, p.xz) * cloud_curve() - frame.cloudParams.z;
	out.recess = 0.5;
	let thickness = frame.cloudParams.w;
	var lift = cloud_lift(out.darkness);
	var hang = 0.0;
	let scale = cloud_storm_scale();
	let near = 1.0 - smoothstep(180.0, 340.0, out.raw);
	if (!underside)
	{
		let wet = smoothstep(0.2, 0.55, out.darkness);
		hang = (mix(14.0 * wet, 85.0, out.storm) * 0.5 + 36.0 * wet) * scale * near;
	}
	else if (out.darkness > 0.08 && near > 0.0)
	{
		// The underside: great sagging lobes with lesser ones on them, deep under a storm and slight under plain rain.
		let xz = (p.xz + frame.cloudStyle.zw) / cloud_shape_span;
		let lobes = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(xz.x, 0.31, xz.y), 0.0).r * 0.42
			+ textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(xz.y * 3.0, 0.77, xz.x * 3.0), 0.0).r * 0.36
			+ textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(xz.x * 7.0, 0.13, xz.y * 7.0), 0.0).r * 0.22;
		out.recess = 1.0 - smoothstep(0.25, 0.75, lobes);
		// Where fair weather's bases come down to a storm's, they do so raggedly, not down a smooth slope.
		lift = mix(lift, cloud_lift(out.darkness + (lobes - 0.5) * 0.35), near);
		out.shelf = cloud_shelf(p, out.darkness);
		// (Rain and storms leave room below for scraps of scud; the shelf hangs into it.)
		let wet = smoothstep(0.2, 0.55, out.darkness);
		let depth = mix(14.0 * wet, 85.0, out.storm) * out.recess + 36.0 * wet;
		hang = mix(depth, 26.0 * out.recess, out.shelf) * scale * near;
	}
	out.above = out.raw - lift * thickness - hang;
	out.height = out.above / max(thickness * (1.0 - lift) * cell.w, 1.0);
	return out;
}

// How much of a column's cloud is left at the point's height: a flat base, and a dome that narrows upwards (storm towers
// stay solid most of the way up).
fn cloud_profile(column: CloudColumn) -> f32
{
	return smoothstep(0.0, 14.0, column.above) * (1.0 - smoothstep(mix(0.25, 0.55, column.storm), 1.0, column.height));
}

// The anvil: a storm's top, spread flat under the ceiling of the sky and blown out ahead of it, thinning to its edges,
// with pouches (mammatus) hanging from its underside.
fn cloud_anvil(p: vec3f, raw: f32) -> f32
{
	let y = raw / frame.cloudParams.w;
	if (y < 0.62 || y > 0.94 || frame.cloudWeather.w < 0.5) { return 0.0; }
	// The storm that feeds it, from here back a long way upwind: so it is thick over the storm and tapers far out ahead.
	let heading = frame.cloudShape.yz;
	let source = (smoothstep(0.70, 0.90, cloud_weather(p.xz).z) + smoothstep(0.70, 0.90, cloud_weather(p.xz - heading * 260.0).z)
		+ smoothstep(0.70, 0.90, cloud_weather(p.xz - heading * 520.0).z) + smoothstep(0.70, 0.90, cloud_weather(p.xz - heading * 780.0).z)) * 0.25;
	if (source < 0.02) { return 0.0; }
	let at = vec3f(p.x + frame.cloudStyle.z, raw, p.z + frame.cloudStyle.w) / cloud_shape_span;
	let broad = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, at, 0.0).r;
	let fray = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, at.zyx * vec3f(3.0, 2.0, 3.0), 0.0).r;
	let spread = clamp(source * 1.5 + (broad - 0.55) * 0.55 + (fray - 0.55) * 0.35, 0.0, 1.0) * smoothstep(0.02, 0.18, source);
	if (spread <= 0.01) { return 0.0; }
	let pouches = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(at.x * 5.0, 0.91, at.z * 5.0), 0.0).r;
	let underside = mix(0.885, 0.745, spread) - 0.045 * pouches * spread;
	let sheet = smoothstep(0.0, 0.04, y - underside) * (1.0 - smoothstep(0.865, 0.935, y + (broad - 0.5) * 0.04));
	// Ice, thin enough at the rim for the sky to show through.
	return sheet * mix(0.02, 0.8, spread * spread);
}

// Scud: torn scraps of cloud racing along under a storm (and a few under rain), faster than the storm itself.
fn cloud_scud(p: vec3f, column: CloudColumn) -> f32
{
	let scale = cloud_storm_scale();
	let y = column.raw / max(scale, 0.01);
	let much = max(column.storm, 0.4 * smoothstep(0.5, 0.65, column.darkness)) * smoothstep(0.1, 0.4, column.base);
	if (y < 2.0 || y > 60.0 || much <= 0.01) { return 0.0; }
	// (28 tiles in the hour the clock runs before it wraps, so nothing jumps then.)
	let xz = (p.xz + frame.cloudStyle.zw) / 512.0;
	let run = fract(frame.time.x * 28.0 / 3600.0);
	let scraps = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(xz.x - run, y / 256.0, xz.y), 0.0).r;
	let torn = textureSampleLevel(cloudDetailNoise, cloudNoiseSampler, vec3f(xz.x * 6.0 - run * 6.0, y / 80.0, xz.y * 6.0), 0.0).r;
	let band = smoothstep(2.0, 18.0, y) * (1.0 - smoothstep(34.0, 60.0, y));
	return smoothstep(0.66, 0.95, scraps * 0.72 + torn * 0.36) * band * much * 0.8;
}

// The cloud's density at a camera-relative point in a column (0 outside it). `detail` (0..1) weighs the fine erosion.
fn cloud_density(p: vec3f, column: CloudColumn, detail: f32) -> f32
{
	return max(cloud_body_density(p, column, detail), max(cloud_anvil(p, column.raw), cloud_scud(p, column)));
}

// The same for the cloud's body alone, without a storm's anvil and scud.
fn cloud_body_density(p: vec3f, column: CloudColumn, detail: f32) -> f32
{
	if (column.base <= 0.001 || column.above <= 0.0 || column.height >= 1.0) { return 0.0; }
	// (Thin cover fades away rather than breaking into lone blobs.)
	let cover = sqrt(column.base) * smoothstep(0.0, 0.22, column.base) * cloud_profile(column) * 0.88;
	if (cover <= 0.01) { return 0.0; }
	// Tall clouds lean with the wind aloft.
	// (By the height in the deck, not above the uneven underside, which would smear the noise into drips.)
	let xz = p.xz + frame.cloudStyle.zw + vec2f(0.20, 0.09) * column.raw;
	let at = vec3f(xz.x, column.raw, xz.y);
	// Great lobes with smaller ones heaped on them (the great ones matter less in small clouds).
	let great = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, at / cloud_shape_span, 0.0).r;
	let heaped = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, at.zyx * (2.0 / cloud_shape_span) + vec3f(0.37, 0.61, 0.13), 0.0).r;
	let shape = clamp((mix(great, heaped, 0.55) - 0.5) * 1.35 + 0.5, 0.0, 1.0);
	var density = clamp((shape - (1.0 - cover)) / cover, 0.0, 1.0) * cover;
	// Rain and storm clouds close into a solid ceiling underneath: a layer some way up, its top and edges as lumpy as the
	// rest.
	let layer = max((60.0 + 170.0 * shape) * cloud_storm_scale(), min(frame.cloudParams.w * 0.45, 60.0));
	let heavy = max(smoothstep(1.25, 1.70, column.density) * smoothstep(0.10, 0.45, column.base + (heaped - 0.5) * 0.6 * (1.0 - column.base)), column.shelf)
		* smoothstep(0.0, 14.0, column.above) * (1.0 - smoothstep(0.55, 1.0, column.above / layer));
	density = max(density, heavy * (0.35 + 0.4 * shape));
	if (density <= 0.0) { return 0.0; }
	if (detail > 0.01 && density < 0.45)
	{
		// Only the skin shows it: billows on the sides and tops, the same turned inside out into wisps underneath.
		let fine = textureSampleLevel(cloudDetailNoise, cloudNoiseSampler, at / cloud_detail_span, 0.0).r;
		let bite = mix(fine, 1.0 - fine, smoothstep(10.0, 60.0, column.above)) * 0.38 * detail * (1.0 - density / 0.45);
		density = clamp((density - bite) / (1.0 - bite), 0.0, 1.0);
	}
	// Soft at the very edge, soon solid within.
	return smoothstep(0.0, 0.26, density) * column.density;
}

// Whole clouds only, for the far steps of the shadow march: no noise.
fn cloud_density_coarse(p: vec3f) -> f32
{
	let column = cloud_column_at(p, false);
	let anvil = cloud_anvil(p, column.raw);
	if (column.base <= 0.001 || column.above <= 0.0 || column.height >= 1.0) { return anvil; }
	return max(smoothstep(0.35, 0.85, sqrt(column.base) * cloud_profile(column)) * column.density, anvil);
}

// The clouds' sun map (cloud_sunlight in scene_common.wgsl): from each cell of a grid on the deck's bottom, the light left
// after the clouds on the way to the sun. Drawn before the scene, for shadows on the ground and shafts of light.
@fragment
fn fs_cloud_sun(in: CloudOut) -> @location(0) vec4f
{
	let xz = cloud_sun_origin() + (in.position.xy - cloud_sun_texels * 0.5) * cloud_sun_cell - frame.cloudStyle.zw;
	let sun = cloud_sun_direction();
	const steps = 18;
	let start = vec3f(xz.x, frame.cloudParams.z, xz.y);
	let reach = frame.cloudParams.w / sun.y;
	var optical = 0.0;
	var before = 0.0;
	for (var i = 0; i < steps; i++)
	{
		// (Closer together low down, where fair-weather clouds are.)
		let f = f32(i + 1) / f32(steps);
		let after = reach * f * mix(0.35, 1.0, f);
		let p = start + sun * ((before + after) * 0.5);
		optical += cloud_density(p, cloud_column(p), 0.0) * (after - before);
		if (optical > 90.0) { break; }
		before = after;
	}
	// (Much of the light a cloud takes from the beam still comes out below, scattered: its shade is not black.)
	return vec4f(mix(0.07, 1.0, exp(-optical * cloud_extinction * 0.45)), 0.0, 0.0, 1.0);
}

// Rain falling from clouds beyond the camera's own precipitation: grey veils from the cloud base down to the ground (or
// whatever is in the way) where the weather map says it rains, streaked and slanting with the wind. Premultiplied colour
// and alpha, for the stretch of the ray below the cloud base.
fn rain_veils(rayDir: vec3f, sceneDist: f32, deckY: f32, maxDist: f32, dither: f32) -> vec4f
{
	if (frame.cloudWeather.w < 0.5) { return vec4f(0.0); }
	// (From up in the hollows of a storm's underside, not only the deck's bottom.)
	let baseY = deckY + 60.0 * cloud_storm_scale();
	// Below the base: from the camera (or where the ray comes down through the base) to the ground or the base.
	var tStart = 0.0;
	var tEnd = min(sceneDist, maxDist);
	if (baseY <= 0.0)
	{
		if (rayDir.y >= -1e-4) { return vec4f(0.0); }
		tStart = baseY / rayDir.y;
	}
	else if (rayDir.y > 1e-4)
	{
		tEnd = min(tEnd, baseY / rayDir.y);
	}
	// The precipitation round the camera is drawn as streaks and flakes nearby; the veils join in from a little way off
	// (so rain ahead looks like a curtain of rain, not only the streaks in it) and take over beyond them.
	// Standing in rain, they start further off, so they do not hide the clouds overhead.
	let near = mix(40.0, 260.0, smoothstep(0.1, 0.6, frame.weather.x));
	tStart = max(tStart, near * 0.5);
	if (tEnd <= tStart) { return vec4f(0.0); }

	const steps = 14;
	let stepLen = (tEnd - tStart) / f32(steps);
	let wind = frame.wind.xy;
	var transmittance = 1.0;
	var colour = vec3f(0.0);
	var t = tStart + dither * stepLen;
	for (var i = 0; i < steps; i++)
	{
		let p = rayDir * t;
		let weather = cloud_weather(p.xz);
		var rain = weather.w;
		// Only under cloud: no veil hangs from a clear gap in the deck.
		if (rain > 0.01) { rain *= smoothstep(0.03, 0.25, cloud_cell(p).x); }
		if (rain > 0.01)
		{
			// Streaks hang from the base and lean downwind lower down; heavier near the ground, thinning into the base.
			let below = max(baseY - p.y, 0.0);
			let streakXZ = p.xz + frame.cloudStyle.zw + wind * below * 0.35;
			// (From the baked noise: r lumps, g soft swells; spans dividing the clouds' period.)
			let streakAt = streakXZ / 256.0;
			let streak = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(streakAt.x, 0.43, streakAt.y), 0.0).g;
			// (Fading into the distance by where the rain is, not where the ray ends.)
			let fade = smoothstep(near * 0.5, near * 1.5, t) * (1.0 - smoothstep(maxDist * 0.6, maxDist * 0.98, t));
			let shape = mix(0.35, 1.0, smoothstep(0.3, 0.7, streak)) * smoothstep(0.0, 40.0, below) * fade;
			let darkness = weather.z;
			// A storm's rain falls in dark shafts with thinner rain between them; plain rain more evenly.
			let storm = smoothstep(0.74, 0.88, darkness);
			let shaft = smoothstep(0.48, 0.72, textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(streakAt.x * 0.125, 0.19, streakAt.y * 0.125), 0.0).g);
			let sigma = rain * shape * 0.0035 * mix(mix(0.8, 1.3, shaft), mix(0.35, 3.2, shaft), storm);
			let stepTrans = exp(-sigma * stepLen);
			// Grey, in the shadow of the cloud above, and still dark through the haze (it is what shows rain afar).
			let lit = (frame.ambient.rgb * 0.9 + frame.skyHorizon.rgb * 0.2 + frame.sunColour.rgb * 0.02)
				* (1.0 - darkness * 0.45) * (1.0 - 0.35 * shaft * storm);
			let fogT = fog_transmittance(p);
			colour += transmittance * mix(sky_colour(rayDir), lit, mix(0.6, 1.0, fogT)) * (1.0 - stepTrans);
			transmittance *= stepTrans;
			if (transmittance < 0.02) { break; }
		}
		t += stepLen;
	}
	return vec4f(colour, 1.0 - transmittance);
}

// High-altitude cirrus streaks and dappled altocumulus/cirrocumulus patches on an analytical upper layer above the
// main cumulus deck. Cheap (single plane intersection, no raymarch) and composited behind the volumetric cumulus.
fn high_altitude_clouds(rayDir: vec3f, sceneDist: f32, highY: f32, coverage: f32, sunDir: vec3f, phaseVal: f32, sunLift: f32, twilightBase: vec3f) -> vec4f
{
	if (rayDir.y <= 0.025 || highY <= 0.0 || coverage <= 0.02) { return vec4f(0.0); }
	let t = highY / rayDir.y;
	let maxHigh = 7500.0;
	if (t >= sceneDist || t >= maxHigh) { return vec4f(0.0); }
	let p = rayDir * t;
	let localCoverage = cloud_weather(p.xz).x;
	if (localCoverage <= 0.02) { return vec4f(0.0); }
	let xz = p.xz + frame.cloudStyle.zw;
	// Along the wind aloft (diagonal) and across it. Whole numbers of tiles of the noise fit the clouds' period, so
	// nothing jumps where it wraps.
	let along = (xz.x + xz.y) / 16384.0;
	let across = (xz.y - xz.x) / 16384.0;
	let broad = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(along * 2.0, 0.21, across * 2.0), 0.0).g;
	let bend = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(along * 4.0, 0.83, across * 4.0), 0.0).g - 0.5;

	// 1. A mackerel sky: soft ripples of small puffs, in patches.
	let ripples = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(along * 44.0 + bend, 0.47, across * 22.0 + bend), 0.0).r;
	let patches = smoothstep(0.56, 0.80, 1.0 - broad);
	let alto = patches * smoothstep(0.30, 0.95, ripples) * 0.42;

	// 2. Cirrus: long combed fibres, gathered into plumes and bent by the wind.
	let combed = across + bend * 0.035;
	let plume = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(along * 3.0, 0.65, combed * 9.0), 0.0).g;
	let fibres = textureSampleLevel(cloudShapeNoise, cloudNoiseSampler, vec3f(along * 5.0 + bend * 0.3, 0.11, combed * 38.0), 0.0).g;
	let cirrus = smoothstep(0.50, 0.92, plume) * smoothstep(0.46, 0.66, broad) * (0.25 + 0.75 * smoothstep(0.2, 0.85, fibres)) * 0.50;

	let rawAlpha = clamp((alto + cirrus) * smoothstep(0.02, 0.35, localCoverage), 0.0, 0.72);
	if (rawAlpha <= 0.002) { return vec4f(0.0); }

	let horizonFade = smoothstep(0.025, 0.16, rayDir.y) * (1.0 - smoothstep(maxHigh * 0.55, maxHigh * 0.98, t));
	let alpha = rawAlpha * horizonFade;
	if (alpha <= 0.002) { return vec4f(0.0); }

	// High ice clouds catch bright direct sun, silver lining, and warm sunset glow.
	let direct = frame.sunColour.rgb * (0.85 + phaseVal * 1.45) * sunLift;
	let ambient = frame.skyZenith.rgb * 0.42 + frame.skyHorizon.rgb * 0.48 + frame.ambient.rgb * 0.35 + twilightBase * 0.55;
	let lit = direct + ambient;
	let fogT = fog_transmittance(p);
	let colour = mix(sky_colour(rayDir), lit, mix(0.45, 1.0, fogT));
	return vec4f(colour * alpha, alpha);
}

// Henyey-Greenstein, 1 for light scattered evenly.
fn cloud_lobe(cosTheta: f32, g: f32) -> f32
{
	return (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-3), 1.5);
}

// How strongly each order of scattering (1, 2, 3 and beyond) sends the sun's light along the view ray: sharply forwards
// at first (the bright rims round the sun), ever more evenly the more it bounces.
fn cloud_phases(cosTheta: f32) -> vec3f
{
	return vec3f(
		min(mix(cloud_lobe(cosTheta, 0.80), cloud_lobe(cosTheta, -0.25), 0.45), 11.0),
		mix(cloud_lobe(cosTheta, 0.42), cloud_lobe(cosTheta, -0.12), 0.5),
		1.0);
}

// The way to the sun from a point in the clouds is taken in six steps, each twice the last, so lobes shade one another and
// whole towers shade what is behind them. The first few are worked out where they are needed; the rest, long and coarse, are
// kept in a volume and looked up, as they change slowly from place to place.
const cloud_sun_steps = 6;
const cloud_sun_near_steps = 3;
const cloud_sun_first_step = 9.0;

// Cloud passed through (density times blocks) in steps `from` up to `to` on the way to the sun.
fn cloud_sun_optical(p: vec3f, sunDir: vec3f, start: i32, end: i32, detail: f32) -> f32
{
	var optical = 0.0;
	var stretch = cloud_sun_first_step * f32(1u << u32(start));
	var reached = stretch - cloud_sun_first_step;
	for (var i = start; i < end; i++)
	{
		let sp = p + sunDir * (reached + stretch * 0.5);
		if (i < 4) { optical += cloud_density(sp, cloud_column_at(sp, false), select(0.0, detail, i < 2)) * stretch; }
		else { optical += cloud_density_coarse(sp) * stretch; }
		reached += stretch;
		stretch *= 2.0;
	}
	return optical;
}

// The clouds' sun depth volume: for each cell of two grids round the camera, a fine one (r) and a coarse one of cells twice
// as wide (g), the cloud passed through in the far steps from there. A cell stands for the same place in the clouds' own
// space for as long as that is within reach (the grids wrap round, and divide the clouds' period), so what it holds stays
// good as the camera moves, and only a few cells need working out again each frame. Its layers divide the deck's thickness.
const cloud_sun_depth_cells = vec3f(256.0, 32.0, 256.0);
const cloud_sun_depth_cell = 32.0;
// Every how many cells one is worked out each frame.
const cloud_sun_depth_turns = 16u;

// Camera-relative middle of a cell of the grid with cells of this size.
fn cloud_sun_depth_place(cell: vec3u, size: f32) -> vec3f
{
	let span = size * cloud_sun_depth_cells.x;
	let xz = (vec2f(cell.xz) + 0.5) * size - frame.cloudStyle.zw;
	let relative = xz - span * round(xz / span);
	let raw = (f32(cell.y) + 0.5) / cloud_sun_depth_cells.y * frame.cloudParams.w;
	return vec3f(relative.x, raw + frame.cloudParams.z - dot(relative, relative) * cloud_curve(), relative.y);
}

@compute @workgroup_size(4, 4, 4)
fn cs_cloud_sun_depth(@builtin(global_invocation_id) id: vec3u)
{
	// (Every cell at once when all are out of date; otherwise scattered ones, so no edge shows between old and new.)
	var cell = id;
	if (frame.lightningExtra.z < 0.5)
	{
		cell.x = id.x * cloud_sun_depth_turns + (u32(frame.lightningExtra.y) + id.y * 3u + id.z * 5u) % cloud_sun_depth_turns;
	}
	let sunDir = frame.sunDirection.xyz;
	let fine = cloud_sun_optical(cloud_sun_depth_place(cell, cloud_sun_depth_cell), sunDir, cloud_sun_near_steps, cloud_sun_steps, 0.0);
	let coarse = cloud_sun_optical(cloud_sun_depth_place(cell, cloud_sun_depth_cell * 2.0), sunDir, cloud_sun_near_steps, cloud_sun_steps, 0.0);
	textureStore(cloudSunDepthOut, cell, vec4f(fine, coarse, 0.0, 0.0));
}

// Cloud passed through in the far steps from a camera-relative point.
fn cloud_sun_far(p: vec3f, sunDir: vec3f) -> f32
{
	let away = max(abs(p.x), abs(p.z));
	let reach = cloud_sun_depth_cell * cloud_sun_depth_cells.x * 0.5;
	if (away > reach * 1.95) { return cloud_sun_optical(p, sunDir, cloud_sun_near_steps, cloud_sun_steps, 0.0); }
	let raw = p.y + dot(p.xz, p.xz) * cloud_curve() - frame.cloudParams.z;
	let half = 0.5 / cloud_sun_depth_cells.y;
	let xz = (p.xz + frame.cloudStyle.zw) / (cloud_sun_depth_cell * cloud_sun_depth_cells.x);
	let y = clamp(raw / frame.cloudParams.w, half, 1.0 - half);
	let fade = smoothstep(0.80, 0.95, away / reach);
	var optical = 0.0;
	if (fade < 1.0) { optical += textureSampleLevel(cloudSunDepth, cloudNoiseSampler, vec3f(xz.x, y, xz.y), 0.0).r * (1.0 - fade); }
	if (fade > 0.0) { optical += textureSampleLevel(cloudSunDepth, cloudNoiseSampler, vec3f(xz.x * 0.5, y, xz.y * 0.5), 0.0).g * fade; }
	return optical;
}

// The sun's light reaching a point in the clouds, given their density there (which stands for the first step's: it is so
// short that they hardly differ). Each order of scattering gets through more cloud than the one before.
fn cloud_sun_energy(p: vec3f, density: f32, sunDir: vec3f, phases: vec3f, detail: f32) -> f32
{
	let optical = (density * cloud_sun_first_step + cloud_sun_optical(p, sunDir, 1, cloud_sun_near_steps, detail) + cloud_sun_far(p, sunDir)) * cloud_extinction;
	return dot(phases * vec3f(1.0, 0.50, 0.26), exp(-optical * vec3f(1.0, 0.28, 0.06)));
}

@fragment
fn fs_clouds(in: CloudOut) -> CloudTargets
{
	// One pixel of the clouds' image in every two by two is marched each frame (scene_cloud_resolve.wgsl puts them together).
	let pixel = min(vec2i(in.position.xy) * 2 + vec2i(frame.cloudGrid.zw), vec2i(frame.cloudGrid.xy) - 1);
	let pixelNdc = (vec2f(pixel) + 0.5) / frame.cloudGrid.xy * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0);
	let depth = cloud_footprint_depth(sceneDepth, pixel);

	var out: CloudTargets;
	out.colour = vec4f(0.0);
	out.depth = max(depth, 1e-6);

	let coverage = frame.cloudParams.x;
	let baseY = frame.cloudParams.z;
	let thickness = frame.cloudParams.w;
	if (coverage <= 0.001 || thickness <= 0.5) { return out; }

	// Unjittered ray direction so clouds stay locked to the screen grid and reproject cleanly when stationary.
	let unjitteredNdc = pixelNdc - frame.jitter.xy;
	let farPoint = frame.inverseViewProjection * vec4f(unjitteredNdc, max(depth, 1e-7), 1.0);
	let endPos = farPoint.xyz / farPoint.w;
	let rayDir = normalize(endPos);
	let sceneDist = select(length(endPos), 1e9, depth <= 1e-6);

	let topY = baseY + thickness;
	let maxDist = 5200.0;
	// The deck's reach is across the ground, so climbing above it does not put the clouds below out of range.
	// It also grows with height above the deck, as more of the ground comes into view.
	let reach = maxDist + max(-topY, 0.0) * 4.0;
	let across = max(length(rayDir.xz), 1e-4);
	let deckDist = reach / across;
	// Low-discrepancy golden-ratio temporal dither: consecutive frames stratify opposite halves of each step so
	// temporal resolve converges in a couple of frames without flickering on small/edge clouds.
	let spatialNoise = fract(52.9829189 * fract(dot(vec2f(pixel), vec2f(0.06711056, 0.00583715))));
	// (By this pixel's own turns, one in four frames: four golden steps at once would nearly alternate between two values.)
	let dither = fract(spatialNoise + 0.61803399 * floor(frame.time.z * 0.25));
	let veils = rain_veils(rayDir, sceneDist, baseY, maxDist, dither);
	out.colour = veils;

	// Intersect the view ray with the horizontal cloud slab [baseY, topY].
	var tEnter = 0.0;
	var tExit = 0.0;
	if (abs(rayDir.y) < 1e-4)
	{
		if (baseY > 0.0 || topY < 0.0) { return out; }
		tEnter = 0.0;
		tExit = deckDist;
	}
	else
	{
		let t0 = baseY / rayDir.y;
		let t1 = topY / rayDir.y;
		tEnter = max(min(t0, t1), 0.0);
		tExit = min(max(t0, t1), deckDist);
	}

	tExit = min(tExit, sceneDist);
	if (tExit <= tEnter || tEnter >= deckDist) { return out; }

	let sunDir = frame.sunDirection.xyz;
	let cosTheta = dot(rayDir, sunDir);
	// (For the thin high clouds.)
	let phaseVal = cloud_phase(cosTheta);
	// Sunlit right down to the horizon (and a little past it, for high clouds), so they catch a sunset.
	let sunLift = smoothstep(-0.14, 0.03, sunDir.y);

	let phases = cloud_phases(cosTheta);
	let twilightBase = twilight_glow(rayDir);
	let lightningGlow = frame.weather.w;
	let lightningOrigin = frame.lightningPos.xyz;
	// What lights the shaded sides: the sky above (blue), and from below the ground the sun lights. At sunset the shaded
	// sides turn mauve against the gold of the lit ones.
	let skyAbove = frame.skyZenith.rgb * 0.75 + frame.skyHorizon.rgb * 0.30 + frame.ambient.rgb * 0.40;
	let skyBelow = frame.skyZenith.rgb * 0.24 + frame.skyHorizon.rgb * 0.14 + frame.ambient.rgb * 0.30
		+ frame.groundColour.rgb * frame.sunColour.rgb * max(sunDir.y, 0.0) * 0.10;
	let mauve = vec3f(0.46, 0.24, 0.46) * frame.twilight.w * 0.30;

	// Long strides through clear air, short steps in cloud, both growing with distance.
	var transmittance = 1.0;
	var scattered = vec3f(0.0);
	// How far away the cloud seen is, weighed by how much each stretch of it shows.
	var seenDist = 0.0;
	// A long run through the deck (near level with it) would use up the steps a short way out and lose everything
	// beyond, so its strides grow fast enough to reach the far end.
	let growth = max(0.045, pow(max(tExit / max(tEnter, 250.0), 1.0), 1.0 / 60.0) - 1.0);
	var t = tEnter + dither * clamp(tEnter * growth, 14.0, 60.0);
	var inCloud = 0;
	// The sun's light is worked out at every other step in cloud (steps are far shorter than what shades them), and every
	// fourth once most of what is seen is in front.
	var sunEnergy = 0.0;
	var sunSteps = 0;

	for (var i = 0; i < 128; i++)
	{
		if (t >= tExit || transmittance < 0.02) { break; }
		let stride = max(t * growth, 28.0);
		let fine = max(t * growth * 0.20, 5.0);
		let p = rayDir * t;
		let column = cloud_column(p);
		let detail = 1.0 - smoothstep(1400.0, 3600.0, t);
		let density = cloud_density(p, column, detail);
		if (density > 0.002 && inCloud == 0 && t - stride + fine > tEnter)
		{
			// Into a cloud in one stride: back to just after the last clear point, and on in short steps.
			t += fine - stride;
			inCloud = 6;
			continue;
		}
		if (density > 0.002) { inCloud = 6; }
		else
		{
			inCloud = max(inCloud - 1, 0);
			sunSteps = 0;
		}
		let stepLen = min(select(stride, fine, inCloud > 0), tExit - t);
		if (density > 0.002)
		{
			let darkness = column.darkness;
			// Heavier than the weather the scene is lit for (the environment's darkness), a cloud is darker still: the
			// sun and sky dim under a storm overhead, but a storm afar is seen under a fair sky.
			let heavier = max(darkness - frame.cloudStyle.y, 0.0);
			if (sunSteps == 0)
			{
				sunEnergy = cloud_sun_energy(p, density, sunDir, phases, detail);
				sunSteps = select(4, 2, transmittance > 0.35);
			}
			sunSteps -= 1;
			let direct = frame.sunColour.rgb * sunEnergy
				* ((1.45 - darkness * 0.45) * (1.0 - heavier * 0.8) * sunLift);

			// The sky lights the tops; hollows and bellies see less of it.
			let up = smoothstep(0.0, 0.9, column.height);
			let open = mix(1.0, 0.62, min(density, 1.0)) * mix(0.55, 1.0, up);
			var ambient = (mix(skyBelow, skyAbove, up) * open + mauve * mix(0.6, 1.0, up))
				* (1.0 - darkness * 0.62) * (1.0 - heavier * 0.5);
			// Under a storm, light from the horizon catches the lobes that hang down and leaves the hollows between dark.
			let ceiling = (1.0 - smoothstep(30.0, 130.0, column.above)) * smoothstep(0.35, 0.65, darkness);
			ambient *= mix(1.0, mix(mix(1.25, 0.85, column.recess), mix(2.8, 0.35, column.recess), column.storm), ceiling)
				* (1.0 - 0.45 * column.shelf * ceiling);

			var sampleLight = direct + ambient;

			// In-cloud lightning sheet illumination.
			if (lightningGlow > 0.001)
			{
				let toStrike = p - lightningOrigin;
				let dist2 = dot(toStrike, toStrike);
				let glow = lightningGlow * 32.0 / (1.0 + dist2 * 0.000045);
				sampleLight += vec3f(0.55, 0.72, 1.0) * glow;
			}

			// Exact analytical integration across this step.
			let sigma = density * cloud_extinction;
			let stepTrans = exp(-sigma * stepLen);
			let integ = 1.0 - stepTrans;
			scattered += transmittance * sampleLight * integ;
			seenDist += transmittance * integ * t;
			transmittance *= stepTrans;
		}
		t += stepLen;
	}

	// The march stops with a sliver of light left, which the sun's disc is bright enough to show through: none is left.
	let alpha = 1.0 - max(transmittance - 0.022, 0.0) / 0.978;
	var clouds = vec4f(0.0);
	if (alpha > 0.001)
	{
		// Blend distant clouds smoothly into the horizon sky colour so they vanish cleanly into distance fog.
		let midDist = seenDist / alpha;
		let horizonFade = 1.0 - smoothstep(reach * 0.60, reach * 0.98, midDist * across);
		let fogT = fog_transmittance(rayDir * midDist);
		let haze = exp(-midDist * 0.00013);
		let fogged = mix(sky_colour(rayDir) * alpha, scattered, mix(0.35, 1.0, fogT) * haze);
		clouds = vec4f(fogged * horizonFade, alpha * horizonFade);
	}

	// Composite high-altitude cirrus and altocumulus behind the volumetric cumulus deck.
	if (clouds.a < 0.995)
	{
		let high = high_altitude_clouds(rayDir, sceneDist, topY + 260.0, coverage, sunDir, phaseVal, sunLift, twilightBase);
		clouds = clouds + high * (1.0 - clouds.a);
	}
	if (clouds.a <= 0.001) { return out; }

	// The rain veils hang below the base: in front of the clouds from beneath them, behind them from above.
	if (baseY > 0.0) { out.colour = veils + clouds * (1.0 - veils.a); }
	else { out.colour = clouds + veils * (1.0 - clouds.a); }
	return out;
}
