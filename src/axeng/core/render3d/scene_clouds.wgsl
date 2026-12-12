// Volumetric clouds: raymarched through a horizontal slab above the scene, occluded by opaque geometry, with
// 3D Worley cauliflower sculpting, multi-octave Beer-Lambert self-shadowing, sky ambient occlusion, forward scattering
// (silver lining), storm darkening and in-cloud lightning glow.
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

// Dual-lobe Henyey-Greenstein phase function: bright forward silver-lining around the sun plus soft back-scatter.
fn cloud_phase(cosTheta: f32) -> f32
{
	let g1 = 0.78;
	let g2 = -0.25;
	let p1 = (1.0 - g1 * g1) / (4.0 * pi * pow(max(1.0 + g1 * g1 - 2.0 * g1 * cosTheta, 1e-4), 1.5));
	let p2 = (1.0 - g2 * g2) / (4.0 * pi * pow(max(1.0 + g2 * g2 - 2.0 * g2 * cosTheta, 1e-4), 1.5));
	return mix(p2, p1, 0.68);
}

// Evaluate cloud density at a camera-relative 3D point, with gentle horizon curvature so distant decks meet the horizon.
fn sample_cloud(p: vec3f, baseY: f32, thickness: f32, detailed: bool) -> f32
{
	let horizDist2 = dot(p.xz, p.xz);
	// Subtle downward curve over long distances (~60 blocks drop at 3.5 km).
	let curvedY = p.y + horizDist2 * 0.0000045;
	let hNorm = (curvedY - baseY) / thickness;
	if (hNorm <= 0.0 || hNorm >= 1.0) { return 0.0; }
	let noiseXZ = p.xz + frame.cloudStyle.zw;
	// Empty sky costs one lookup in the coarse density map instead of the noise's four octaves (a cloud smaller than a
	// cell of the map could be missed, which is nothing next to the clouds' own size).
	let mapUv = (noiseXZ - cloud_shadow_origin()) / (cloud_shadow_cell * cloud_shadow_texels) + 0.5;
	if (all(mapUv > vec2f(0.0)) && all(mapUv < vec2f(1.0)) && textureSampleLevel(cloudShadowMap, cloudShadowSampler, mapUv, 0.0).r <= 0.0)
	{
		return 0.0;
	}
	return cloud_density_3d_ex(noiseXZ, hNorm, detailed);
}

// 6-step exponentially-spaced sun march for crisp local crevice self-shadowing AND deep whole-cloud shadows.
// Uses a 3-octave multi-scattering Beer-Lambert approximation (Hillaire/Wrenninge) so thick bellies turn deeply
// shadowed while sunlit ridges stay bright and luminous.
fn cloud_sun_energy(p: vec3f, sunDir: vec3f, baseY: f32, thickness: f32, extinction: f32, phaseVal: f32) -> f32
{
	const offsets = array<f32, 6>(0.05, 0.13, 0.26, 0.46, 0.78, 1.25);
	const weights = array<f32, 6>(0.07, 0.10, 0.16, 0.24, 0.36, 0.55);
	var optical = 0.0;
	for (var i = 0; i < 6; i++)
	{
		let sp = p + sunDir * (offsets[i] * thickness);
		let d = sample_cloud(sp, baseY, thickness, i < 2);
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
fn fs_clouds(in: CloudOut) -> @location(0) vec4f
{
	let coverage = frame.cloudParams.x;
	let baseY = frame.cloudParams.z;
	let thickness = frame.cloudParams.w;
	if (coverage <= 0.001 || thickness <= 0.5) { return vec4f(0.0); }

	// Drawn smaller than the scene: the depth of the scene pixel at this pixel's top left.
	let depth = textureLoad(sceneDepth, min(vec2i(vec2f(in.ndc.x * 0.5 + 0.5, 0.5 - in.ndc.y * 0.5) * vec2f(textureDimensions(sceneDepth))), vec2i(textureDimensions(sceneDepth)) - 1), 0);
	let farPoint = frame.inverseViewProjection * vec4f(in.ndc, max(depth, 1e-7), 1.0);
	let endPos = farPoint.xyz / farPoint.w;
	let rayDir = normalize(endPos);
	let sceneDist = select(length(endPos), 1e9, depth <= 1e-6);

	let topY = baseY + thickness;
	let maxDist = 5200.0;

	// Intersect the view ray with the horizontal cloud slab [baseY, topY].
	var tEnter = 0.0;
	var tExit = 0.0;
	if (abs(rayDir.y) < 1e-4)
	{
		if (baseY > 0.0 || topY < 0.0) { return vec4f(0.0); }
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
	if (tExit <= tEnter || tEnter >= maxDist) { return vec4f(0.0); }

	let span = tExit - tEnter;
	let steps = 32;
	let stepLen = min(span / f32(steps), 165.0);
	let dither = pixel_noise(in.position.xy);

	let sunDir = frame.sunDirection.xyz;
	let cosTheta = dot(rayDir, sunDir);
	let phaseVal = cloud_phase(cosTheta);
	let darkness = frame.cloudStyle.y;
	// Sunlit right down to the horizon (and a little past it, for high clouds), so they catch a sunset.
	let sunLift = smoothstep(-0.14, 0.03, sunDir.y);

	// High-contrast cloud lighting: bright sunlit tops, deep cool sky-shadowed undersides.
	let extinction = 0.14;
	let directLight = frame.sunColour.rgb * (1.55 - darkness * 0.55);
	let ambientTop = (frame.skyZenith.rgb * 0.45 + frame.skyHorizon.rgb * 0.42 + frame.ambient.rgb * 0.45) * (1.0 - darkness * 0.58);
	let ambientBottom = (frame.skyZenith.rgb * 0.16 + frame.groundColour.rgb * 0.14 + frame.ambient.rgb * 0.28) * (1.0 - darkness * 0.72);
	let lightningGlow = frame.weather.w;
	let lightningOrigin = frame.lightningPos.xyz;

	var transmittance = 1.0;
	var scattered = vec3f(0.0);
	var t = tEnter + dither * stepLen;

	for (var i = 0; i < steps; i++)
	{
		if (t >= tExit || transmittance < 0.01) { break; }
		let p = rayDir * t;
		let density = sample_cloud(p, baseY, thickness, true);
		if (density > 0.002)
		{
			let horizDist2 = dot(p.xz, p.xz);
			let curvedY = p.y + horizDist2 * 0.0000045;
			let hNorm = clamp((curvedY - baseY) / thickness, 0.0, 1.0);

			// 3D sun self-shadowing + multi-scattering.
			let sunEnergy = cloud_sun_energy(p, sunDir, baseY, thickness, extinction, phaseVal);
			let direct = directLight * sunEnergy * sunLift;

			// Sky ambient occlusion: sample density above to shadow deep cloud bellies from overhead sky light.
			let aboveDensity = sample_cloud(p + vec3f(0.0, thickness * 0.22, 0.0), baseY, thickness, false);
			let skyAo = exp(-aboveDensity * 1.4) * mix(0.45, 1.0, smoothstep(0.0, 0.75, hNorm));
			let ambient = mix(ambientBottom, ambientTop, smoothstep(0.0, 0.85, hNorm)) * mix(0.45, 1.0, skyAo)
				+ twilight_glow(rayDir) * (0.5 - darkness * 0.4) * mix(0.5, 1.0, skyAo);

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
		}
		t += stepLen;
	}

	let alpha = 1.0 - transmittance;
	if (alpha <= 0.001) { return vec4f(0.0); }

	// Blend distant clouds smoothly into the horizon sky colour so they vanish cleanly into distance fog.
	let midDist = min(tEnter + span * 0.35, maxDist);
	let horizonFade = 1.0 - smoothstep(maxDist * 0.45, maxDist * 0.98, midDist);
	let fogT = fog_transmittance(rayDir * midDist);
	let fogged = mix(sky_colour(rayDir) * alpha, scattered, mix(0.35, 1.0, fogT));

	return vec4f(fogged * horizonFade, alpha * horizonFade);
}
