// Light shafts: hybrid 3D shadow-map volumetric scattering (nearby foliage, trees and buildings), long-range 3D cloud
// crepuscular rays (sunlight streaming through gaps in the cloud deck via cloudShadowMap), and screen-space radial
// crepuscular rays (distant mountains and canopy silhouettes against the sun). Added over the scene in HDR. Follows
// scene_common.wgsl.

@group(1) @binding(0) var sceneDepth: texture_depth_2d;

struct VolumeOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_volume(@builtin(vertex_index) index: u32) -> VolumeOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	let ndc = uv * 2.0 - 1.0;
	var out: VolumeOut;
	out.position = vec4f(ndc, 0.0, 1.0);
	return out;
}

// Henyey-Greenstein: most light scatters forwards, so shafts are strongest looking towards the sun.
fn phase(cosine: f32, g: f32) -> f32
{
	let g2 = g * g;
	return (1.0 - g2) / (4.0 * 3.14159265 * pow(1.0 + g2 - 2.0 * g * cosine, 1.5));
}

@fragment
fn fs_volume(in: VolumeOut) -> @location(0) vec4f
{
	// The air takes the sky's light only as far as the sky reaches it (SceneEnvironment::fogLight): deep in a cave none of
	// it is lit. The shadow map cannot say so itself: a low sun's ray from underground meets the surface far beyond the
	// casters it holds, so cave air would read as sunlit and glow round the sun at sunrise and sunset. Squared, so the dim
	// floor of light a cave's fog keeps (to stay off black) lets no sunlight in, while a cave's mouth still glows.
	let airLight = frame.starParams.w * frame.starParams.w;
	if (frame.fog.w <= 0.0 || frame.fog.x <= 0.0 || airLight <= 0.001) { return vec4f(0.0); }
	let depthDims = textureDimensions(sceneDepth);
	// (Drawn into a corner of the image where only some of the grid's pixels are worked out each frame: shaft_stride.)
	let pixel = vec2f(vec2i(in.position.xy) * shaft_stride() + shaft_turn()) + 0.5;
	let uv = pixel / frame.cloudGrid.xy;
	let ndc = vec2f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
	// Drawn smaller than the scene: the depth of the scene pixel at this pixel's top left.
	let depth = textureLoad(sceneDepth, min(vec2i(uv * vec2f(depthDims)), vec2i(depthDims) - 1), 0);
	// Reverse depth: 0 is the sky. Far points use the shadow map's reach.
	let farPoint = frame.inverseViewProjection * vec4f(ndc, max(depth, 1e-7), 1.0);
	let end = farPoint.xyz / farPoint.w;
	let endDist = length(end);
	let direction = end / max(endDist, 1e-6);
	// Temporal interleaved gradient noise: TAA smooths the grain into clean shafts.
	let noise = pixel_noise(in.position.xy);
	let reach = frame.shadowSplits.z;
	let span = min(endDist, reach);
	let cosSun = dot(direction, frame.sunDirection.xyz);
	let phase3d = min(mix(phase(cosSun, 0.50), phase(cosSun, 0.80), 0.55), 0.85);
	let skyAtten = select(1.0, 0.55, depth <= 1e-6);
	let cloudsActive = frame.cloudParams.x > 0.01 && frame.cloudStyle.x > 0.01;

	// With anti-aliasing the samples fall elsewhere every frame and are averaged over many: half as many will do.
	let averaged = frame.time.z > 0.5;

	var shafts = vec3f(0.0);

	// 1. 3D shadow-map volumetric march: true 3D light/shadow shafts through nearby trees, foliage, buildings and clouds.
	let strength = frame.shadowSplits.w;
	if (strength > 0.0 && span > 0.5)
	{
		let steps = select(28, 14, averaged);
		let blend = frame.shadowTexels.w;
		var lit = 0.0;
		for (var i = 0; i < steps; i++)
		{
			// Quadratic spacing concentrates samples near the camera to resolve tree trunks, canopies and leaf gaps.
			let t = (f32(i) + noise) / f32(steps);
			let dist = span * t * t;
			let stepLen = span * (2.0 * t / f32(steps));
			let p = direction * dist;
			var cascade = 2u;
			if (dist < frame.shadowSplits.x) { cascade = 0u; }
			else if (dist < frame.shadowSplits.y) { cascade = 1u; }
			var vis = shadow_slot(p, cascade, 1u);
			if (blend < 1.0) { vis = mix(shadow_slot(p, cascade + 3u, 1u), vis, blend); }
			let cs = select(1.0, smoothstep(0.28, 0.92, cloud_shadow(p)), cloudsActive);
			let fade = clamp((reach - dist) / (reach * 0.15), 0.0, 1.0);
			let localDensity = exp(-frame.fog.y * max(p.y - frame.fog.z, 0.0));
			lit += mix(1.0, vis, strength * fade) * cs * fog_transmittance(p) * localDensity * stepLen;
		}
		let lowSun = 1.0 + 1.1 * smoothstep(0.35, 0.0, frame.sunDirection.y);
		let density = frame.fog.x * 11.0 * frame.fog.w * lowSun * skyAtten;
		shafts += frame.sunColour.rgb * (lit * phase3d * density);
	}

	// 2. Long-range 3D cloud crepuscular rays: diagonal sunlight shafts streaming down from gaps in the cloud deck
	//    to the terrain and water, from the clouds' sun map (cloud_sunlight).
	if (cloudsActive && frame.sunDirection.y > 0.02)
	{
		// (Up to the clouds' undersides here: fair-weather clouds sit some way up the deck.)
		let baseY = frame.cloudParams.z + frame.cloudParams.w * cloud_lift(frame.cloudStyle.y);
		let sunDir = frame.sunDirection.xyz;
		const shaftReach = 2600.0;
		var cloudMax = shaftReach;
		if (depth <= 1e-6)
		{
			if (direction.y > 0.01 && baseY > 0.0)
			{
				cloudMax = min(baseY / direction.y, shaftReach);
			}
		}
		else
		{
			cloudMax = min(endDist, shaftReach);
		}
		if (cloudMax > 24.0)
		{
			let cloudSteps = select(28, 14, averaged);
			let stepLen = cloudMax / f32(cloudSteps);
			var cloudLit = 0.0;
			var weightSum = 0.0;
			for (var i = 0; i < cloudSteps; i++)
			{
				let dist = (f32(i) + noise) * stepLen;
				let p = direction * dist;
				if (p.y >= baseY + 20.0) { break; }
				let cloudVis = smoothstep(0.25, 0.75, cloud_sunlight(p));
				// Gentle atmospheric density falloff so shafts remain visible all the way up to the cloud base.
				let airDensity = exp(-0.0028 * max(p.y - frame.fog.z, 0.0));
				let distFade = 1.0 - smoothstep(shaftReach * 0.6, shaftReach, dist);
				let w = airDensity * distFade;
				cloudLit += cloudVis * w;
				weightSum += w;
			}
			if (weightSum > 0.0)
			{
				let avgLit = cloudLit / weightSum;
				// (It takes a long way through the air to see them: hardly any over the ground close by.)
				let spanScale = 1.0 - exp(-max(cloudMax - 80.0, 0.0) / 1100.0);
				// Strongest towards the sun, but still there to the side of it.
				let cloudPhase = 0.22 + 0.8 * min(phase(cosSun, 0.50), 0.38);
				// A shaft stands out against shade: air that is sunlit all the way is only haze.
				let beam = pow(avgLit, 1.3) * mix(0.10, 1.0, smoothstep(0.0, 0.60, 1.0 - avgLit));
				let lowSun = 1.0 + 0.85 * smoothstep(0.45, 0.04, sunDir.y);
				let overcastMod = smoothstep(0.08, 0.35, frame.cloudParams.x) * (1.0 - 0.5 * smoothstep(0.85, 1.0, frame.cloudParams.x));
				let cloudStrength = frame.fog.w * frame.cloudStyle.x * spanScale * cloudPhase * lowSun * overcastMod * 0.50;
				// (Less over the ground, whose colours it would wash out, than against the sky and clouds.)
				shafts += frame.sunColour.rgb * (beam * cloudStrength * select(0.55, 1.0, depth <= 1e-6));
			}
		}
	}

	// 3. Screen-space radial crepuscular rays: light/shadow beams fanning from distant mountains, ridges and foliage.
	let raySun = select(frame.sunDirection.xyz, frame.twilight.xyz, frame.twilight.w > 0.05);
	let sunUp = smoothstep(-0.08, 0.02, raySun.y);
	if (sunUp > 0.0)
	{
		let sunClip = frame.unjitteredViewProjection * vec4f(raySun, 0.0);
		if (sunClip.w > 0.0)
		{
			let sunUv = vec2f(sunClip.x / sunClip.w * 0.5 + 0.5, 0.5 - sunClip.y / sunClip.w * 0.5);
			let cosRay = max(dot(direction, raySun), 0.0);
			let viewAlign = smoothstep(0.15, 0.55, cosRay);
			if (viewAlign > 0.0)
			{
				var deltaUv = sunUv - uv;
				let deltaLen = length(deltaUv);
				if (deltaLen > 0.90) { deltaUv *= 0.90 / deltaLen; }
				let ssSteps = select(32, 16, averaged);
				let stepUv = deltaUv / f32(ssSteps);
				var sampleUv = uv + stepUv * noise;
				var accum = 0.0;
				var weightSum = 0.0;
				let maxCoord = vec2i(depthDims) - 1;
				for (var i = 0; i < ssSteps; i++)
				{
					if (any(sampleUv < vec2f(0.0)) || any(sampleUv > vec2f(1.0))) { break; }
					let tap = clamp(vec2i(sampleUv * vec2f(depthDims)), vec2i(0), maxCoord);
					let d = textureLoad(sceneDepth, tap, 0);
					// Weight samples more strongly closer to the sun/horizon silhouette so foreground water and terrain
					// receive crisp alternating light and shadow beams cast by trees and mountains in front of the sun.
					let progress = (f32(i) + 0.5) / f32(ssSteps);
					let w = 0.35 + 0.65 * progress;
					accum += select(0.0, w, d <= 1e-6);
					weightSum += w;
					sampleUv += stepUv;
				}
				if (weightSum > 0.0)
				{
					let rayVis = accum / weightSum;
					// Contrast curve: occluded shadow beams drop deeply dark while sunlit gaps glow strongly.
					let beam = rayVis * rayVis * (3.0 - 2.0 * rayVis);
					let fgAtten = select(mix(0.45, 1.0, smoothstep(4.0, 32.0, endDist)), 0.55, depth <= 1e-6);
					let cShadow = cloud_shadow(direction * (span * 0.5));
					let warmTint = max(frame.sunColour.rgb, vec3f(1.0, 0.48, 0.18) * (0.35 + frame.twilight.w * 1.3));
					let rayColour = mix(frame.sunColour.rgb, warmTint, smoothstep(0.0, 0.15, frame.twilight.w));
					let ssStrength = viewAlign * pow(cosRay, 2.4) * frame.fog.w * cShadow * sunUp
						* (0.18 + 0.24 * frame.twilight.w);
					shafts += rayColour * (beam * ssStrength * fgAtten);
				}
			}
		}
	}

	return vec4f(shafts * airLight, 0.0);
}
