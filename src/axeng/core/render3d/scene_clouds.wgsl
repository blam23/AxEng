// Volumetric clouds: raymarched through a horizontal slab above the scene, occluded by opaque geometry, with
// 3D Worley cauliflower sculpting, multi-octave Beer-Lambert self-shadowing, sky ambient occlusion, forward scattering
// (silver lining), storm darkening and in-cloud lightning glow, and grey veils of rain below rain clouds in the distance.
// Blended premultiplied over the HDR target before reflections and translucent passes so water reflects the clouds.
// Follows scene_common.wgsl.

@group(1) @binding(0) var sceneDepth: texture_depth_2d;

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

// Evaluate cloud density at a camera-relative 3D point, with gentle horizon curvature so distant decks meet the horizon.
// Reuses the precomputed 2D base density in cloudShadowMap (6-block cells, finer than the 32-block noise octave) inside
// its 6,144-block footprint instead of re-evaluating 4 octaves of 2D value noise on every raymarch and shadow step.
fn sample_cloud(p: vec3f, baseY: f32, thickness: f32, detailed: bool) -> f32
{
	let horizDist2 = dot(p.xz, p.xz);
	// Subtle downward curve over long distances (~60 blocks drop at 3.5 km).
	let curvedY = p.y + horizDist2 * 0.0000045;
	let hNorm = (curvedY - baseY) / thickness;
	if (hNorm <= 0.0 || hNorm >= 1.0) { return 0.0; }
	let noiseXZ = p.xz + frame.cloudStyle.zw;
	let mapUv = (noiseXZ - cloud_shadow_origin()) / (cloud_shadow_cell * cloud_shadow_texels) + 0.5;
	if (all(mapUv > vec2f(0.0)) && all(mapUv < vec2f(1.0)))
	{
		let cell = textureSampleLevel(cloudShadowMap, cloudShadowSampler, mapUv, 0.0);
		if (cell.r <= 0.001) { return 0.0; }
		let detailWeight = select(0.0, 1.0 - smoothstep(450.0, 1200.0, sqrt(horizDist2)), detailed);
		let density = max(cell.g, 0.01);
		let base = clamp(cell.r / density, 0.0, 1.0);
		return cloud_density_from_base(base, noiseXZ, hNorm, detailWeight, density, cell.a);
	}
	let detailWeight = select(0.0, 1.0 - smoothstep(450.0, 1200.0, sqrt(horizDist2)), detailed);
	return cloud_density_3d_weighted(noiseXZ, hNorm, detailWeight);
}

// Fast coarse density for distant whole-cloud self-shadowing steps (base map + vertical profile, no 3D Worley).
fn sample_cloud_coarse(p: vec3f, baseY: f32, thickness: f32) -> f32
{
	let horizDist2 = dot(p.xz, p.xz);
	let curvedY = p.y + horizDist2 * 0.0000045;
	let hNorm = (curvedY - baseY) / thickness;
	if (hNorm <= 0.0 || hNorm >= 1.0) { return 0.0; }
	let noiseXZ = p.xz + frame.cloudStyle.zw;
	let mapUv = (noiseXZ - cloud_shadow_origin()) / (cloud_shadow_cell * cloud_shadow_texels) + 0.5;
	var base = 0.0;
	var density = 1.0;
	var topScale = 1.0;
	if (all(mapUv > vec2f(0.0)) && all(mapUv < vec2f(1.0)))
	{
		let cell = textureSampleLevel(cloudShadowMap, cloudShadowSampler, mapUv, 0.0);
		density = max(cell.g, 0.01);
		base = clamp(cell.r / density, 0.0, 1.0);
		topScale = cell.a;
	}
	else
	{
		let weather = cloud_weather(p.xz);
		base = cloud_base_density(noiseXZ, weather.x);
		density = weather.y;
		topScale = cloud_top_scale(weather);
	}
	if (base <= 0.001) { return 0.0; }
	let bottomFade = smoothstep(0.0, 0.14, hNorm);
	let topHeight = mix(0.38, 1.0, sqrt(base)) * topScale;
	let topFade = 1.0 - smoothstep(topHeight * 0.55, topHeight, hNorm);
	return max(base * bottomFade * topFade - 0.12, 0.0) * 1.6 * density;
}

// How dark and heavy the clouds are at a camera-relative point (the local weather's darkness).
fn cloud_darkness(p: vec3f) -> f32
{
	let noiseXZ = p.xz + frame.cloudStyle.zw;
	let mapUv = (noiseXZ - cloud_shadow_origin()) / (cloud_shadow_cell * cloud_shadow_texels) + 0.5;
	if (all(mapUv > vec2f(0.0)) && all(mapUv < vec2f(1.0)))
	{
		return textureSampleLevel(cloudShadowMap, cloudShadowSampler, mapUv, 0.0).b;
	}
	return cloud_weather(p.xz).z;
}

// Rain falling from clouds beyond the camera's own precipitation: grey veils from the cloud base down to the ground (or
// whatever is in the way) where the weather map says it rains, streaked and slanting with the wind. Premultiplied colour
// and alpha, for the stretch of the ray below the cloud base.
fn rain_veils(rayDir: vec3f, sceneDist: f32, baseY: f32, maxDist: f32, dither: f32) -> vec4f
{
	if (frame.cloudWeather.w < 0.5) { return vec4f(0.0); }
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
	let near = 40.0;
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
		if (rain > 0.01) { rain *= smoothstep(0.03, 0.25, cloud_base_density(p.xz + frame.cloudStyle.zw, weather.x)); }
		if (rain > 0.01)
		{
			// Streaks hang from the base and lean downwind lower down; heavier near the ground, thinning into the base.
			let below = max(baseY - p.y, 0.0);
			let streakXZ = p.xz + frame.cloudStyle.zw + wind * below * 0.35;
			let streak = cloud_noise2(streakXZ * (1.0 / 32.0) + vec2f(11.3, 4.7), 128) * 0.6 + cloud_noise2(streakXZ * (1.0 / 128.0), 32) * 0.4;
			// (Fading into the distance by where the rain is, not where the ray ends.)
			let fade = smoothstep(near * 0.5, near * 1.5, t) * (1.0 - smoothstep(maxDist * 0.6, maxDist * 0.98, t));
			let shape = mix(0.35, 1.0, smoothstep(0.3, 0.7, streak)) * smoothstep(0.0, 40.0, below) * fade;
			let sigma = rain * shape * 0.0035;
			let stepTrans = exp(-sigma * stepLen);
			// Grey, in the shadow of the cloud above, and still dark through the haze (it is what shows rain afar).
			let darkness = weather.z;
			let lit = (frame.ambient.rgb * 0.9 + frame.skyHorizon.rgb * 0.2 + frame.sunColour.rgb * 0.02) * (1.0 - darkness * 0.45);
			let fogT = fog_transmittance(p);
			colour += transmittance * mix(sky_colour(rayDir), lit, mix(0.6, 1.0, fogT)) * (1.0 - stepTrans);
			transmittance *= stepTrans;
			if (transmittance < 0.02) { break; }
		}
		t += stepLen;
	}
	return vec4f(colour, 1.0 - transmittance);
}

// 4-step exponentially-spaced sun march for local crevice self-shadowing AND deep whole-cloud shadows.
// Uses a 3-octave multi-scattering Beer-Lambert approximation (Hillaire/Wrenninge) so thick bellies turn deeply
// shadowed while sunlit ridges stay bright and luminous.
fn cloud_sun_energy(p: vec3f, sunDir: vec3f, baseY: f32, thickness: f32, extinction: f32, phaseVal: f32) -> f32
{
	const offsets = array<f32, 4>(0.07, 0.22, 0.52, 1.05);
	const weights = array<f32, 4>(0.11, 0.21, 0.36, 0.68);
	var optical = 0.0;
	for (var i = 0; i < 4; i++)
	{
		let sp = p + sunDir * (offsets[i] * thickness);
		var d = 0.0;
		if (i < 2) { d = sample_cloud(sp, baseY, thickness, i == 0); }
		else { d = sample_cloud_coarse(sp, baseY, thickness); }
		optical += d * (weights[i] * thickness * extinction);
	}
	// Multi-scattering octaves: sharp direct Beer-Lambert + softer deeper bounces.
	let direct = exp(-optical) * (0.55 + phaseVal * 2.6);
	let scatter2 = exp(-optical * 0.28) * 0.32 * (0.7 + phaseVal * 0.7);
	let scatter3 = exp(-optical * 0.07) * 0.10;
	// Powder term: darkens deep flat interiors slightly relative to puffy sunlit rims.
	let powder = 1.0 - 0.55 * exp(-optical * 2.2);
	return (direct + scatter2 + scatter3) * mix(0.65, 1.0, powder);
}

@fragment
fn fs_clouds(in: CloudOut) -> CloudTargets
{
	// Derivatives in uniform control flow to find the full-res pixel footprint covered by this cloud texel.
	let uv = vec2f(in.ndc.x * 0.5 + 0.5, 0.5 - in.ndc.y * 0.5);
	let fullSize = vec2i(textureDimensions(sceneDepth));
	let scale = vec2f(abs(dpdx(uv.x)), abs(dpdy(uv.y))) * vec2f(fullSize);
	let pixel = vec2i(in.position.xy);
	let start = clamp(vec2i(floor(vec2f(pixel) * scale)), vec2i(0), fullSize - 1);
	let end = clamp(vec2i(ceil(vec2f(pixel + 1) * scale)), start + 1, fullSize);
	// Minimum reverse-Z depth (= farthest surface) in the footprint: any sky pixel inside a leaf canopy or beside a
	// solid edge keeps the texel marching the full cloud instead of flipping between sky and geometry under jitter.
	var depth = 1.0;
	for (var y = start.y; y < end.y; y++)
	{
		for (var x = start.x; x < end.x; x++)
		{
			depth = min(depth, textureLoad(sceneDepth, vec2i(x, y), 0));
			if (depth <= 1e-6) { break; }
		}
		if (depth <= 1e-6) { break; }
	}

	var out: CloudTargets;
	out.colour = vec4f(0.0);
	out.depth = max(depth, 1e-6);

	let coverage = frame.cloudParams.x;
	let baseY = frame.cloudParams.z;
	let thickness = frame.cloudParams.w;
	if (coverage <= 0.001 || thickness <= 0.5) { return out; }

	// Unjittered ray direction so clouds stay locked to the screen grid and reproject cleanly when stationary.
	let unjitteredNdc = in.ndc - frame.jitter.xy;
	let farPoint = frame.inverseViewProjection * vec4f(unjitteredNdc, max(depth, 1e-7), 1.0);
	let endPos = farPoint.xyz / farPoint.w;
	let rayDir = normalize(endPos);
	let sceneDist = select(length(endPos), 1e9, depth <= 1e-6);

	let topY = baseY + thickness;
	let maxDist = 5200.0;
	let dither = pixel_noise(in.position.xy);
	let veils = rain_veils(rayDir, sceneDist, baseY, maxDist, dither);
	out.colour = veils;

	// Intersect the view ray with the horizontal cloud slab [baseY, topY].
	var tEnter = 0.0;
	var tExit = 0.0;
	if (abs(rayDir.y) < 1e-4)
	{
		if (baseY > 0.0 || topY < 0.0) { return out; }
		tEnter = 0.0;
		tExit = maxDist;
	}
	else
	{
		let t0 = baseY / rayDir.y;
		let t1 = topY / rayDir.y;
		tEnter = max(min(t0, t1), 0.0);
		tExit = min(max(t0, t1), maxDist);
	}

	tExit = min(tExit, sceneDist);
	if (tExit <= tEnter || tEnter >= maxDist) { return out; }

	let span = tExit - tEnter;
	let steps = clamp(i32(span / 18.0), 12, 20);
	let stepLen = min(span / f32(steps), 200.0);

	let sunDir = frame.sunDirection.xyz;
	let cosTheta = dot(rayDir, sunDir);
	let phaseVal = cloud_phase(cosTheta);
	// Sunlit right down to the horizon (and a little past it, for high clouds), so they catch a sunset.
	let sunLift = smoothstep(-0.14, 0.03, sunDir.y);

	// High-contrast cloud lighting: bright sunlit tops, deep cool sky-shadowed undersides, darker where the weather is
	// heavier.
	let extinction = 0.14;
	let twilightBase = twilight_glow(rayDir);
	let lightningGlow = frame.weather.w;
	let lightningOrigin = frame.lightningPos.xyz;

	var transmittance = 1.0;
	var scattered = vec3f(0.0);
	var t = tEnter + dither * stepLen;
	var skipped = false;

	for (var i = 0; i < steps; i++)
	{
		if (t >= tExit || transmittance < 0.01) { break; }
		var p = rayDir * t;
		var density = sample_cloud(p, baseY, thickness, true);
		if (density > 0.002)
		{
			// If we crossed into a cloud during a 2x empty-space stride, step back once to catch the near edge cleanly.
			if (skipped)
			{
				skipped = false;
				t -= stepLen;
				p = rayDir * t;
				density = sample_cloud(p, baseY, thickness, true);
			}
		}
		if (density > 0.002)
		{
			let horizDist2 = dot(p.xz, p.xz);
			let curvedY = p.y + horizDist2 * 0.0000045;
			let hNorm = clamp((curvedY - baseY) / thickness, 0.0, 1.0);

			let darkness = cloud_darkness(p);
			// Heavier than the weather the scene is lit for (the environment's darkness), a cloud is darker still: the
			// sun and sky dim under a storm overhead, but a storm afar is seen under a fair sky.
			let heavier = max(darkness - frame.cloudStyle.y, 0.0);
			let directLight = frame.sunColour.rgb * (1.55 - darkness * 0.55) * (1.0 - heavier * 0.8);
			let ambientTop = (frame.skyZenith.rgb * 0.45 + frame.skyHorizon.rgb * 0.42 + frame.ambient.rgb * 0.45) * (1.0 - darkness * 0.58) * (1.0 - heavier * 0.5);
			let ambientBottom = (frame.skyZenith.rgb * 0.16 + frame.groundColour.rgb * 0.14 + frame.ambient.rgb * 0.28) * (1.0 - darkness * 0.72) * (1.0 - heavier * 0.6);
			let twilight = twilightBase * (0.5 - darkness * 0.4);

			// 3D sun self-shadowing + multi-scattering.
			let sunEnergy = cloud_sun_energy(p, sunDir, baseY, thickness, extinction, phaseVal);
			let direct = directLight * sunEnergy * sunLift;

			// Sky ambient occlusion: coarse density above shadows deep cloud bellies from overhead sky light.
			let aboveDensity = sample_cloud_coarse(p + vec3f(0.0, thickness * 0.22, 0.0), baseY, thickness);
			let skyAo = exp(-aboveDensity * 1.4) * mix(0.45, 1.0, smoothstep(0.0, 0.75, hNorm));
			let ambient = mix(ambientBottom, ambientTop, smoothstep(0.0, 0.85, hNorm)) * mix(0.45, 1.0, skyAo)
				+ twilight * mix(0.5, 1.0, skyAo);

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
			let sigma = density * extinction;
			let stepTrans = exp(-sigma * stepLen);
			let integ = 1.0 - stepTrans;
			scattered += transmittance * sampleLight * integ;
			transmittance *= stepTrans;
			t += stepLen;
		}
		else if (transmittance > 0.999)
		{
			skipped = true;
			t += stepLen * 2.0;
		}
		else
		{
			t += stepLen;
		}
	}

	let alpha = 1.0 - transmittance;
	if (alpha <= 0.001) { return out; }

	// Blend distant clouds smoothly into the horizon sky colour so they vanish cleanly into distance fog.
	let midDist = min(tEnter + span * 0.35, maxDist);
	let horizonFade = 1.0 - smoothstep(maxDist * 0.45, maxDist * 0.98, midDist);
	let fogT = fog_transmittance(rayDir * midDist);
	let fogged = mix(sky_colour(rayDir) * alpha, scattered, mix(0.35, 1.0, fogT));
	let clouds = vec4f(fogged * horizonFade, alpha * horizonFade);

	// The rain veils hang below the base: in front of the clouds from beneath them, behind them from above.
	if (baseY > 0.0) { out.colour = veils + clouds * (1.0 - veils.a); }
	else { out.colour = clouds + veils * (1.0 - clouds.a); }
	return out;
}
