// Upsamples the temporally-resolved cloud image onto the full-resolution HDR target. Full-resolution pixels strictly
// in front of the cloud slab are skipped analytically so solid block edges and cut-out leaves never get cloud halos or
// flicker; sky pixels and geometry inside or behind the clouds use a depth-weighted bilinear blend against each cloud
// texel's recorded minimum (farthest) scene depth. The same colours are also written unblended to a layer of their own,
// for the passes after this one to tell the clouds from the scene (scene_inputs.wgsl). Follows scene_common.wgsl.

@group(1) @binding(0) var sceneDepth: texture_depth_2d;
@group(1) @binding(1) var cloudImage: texture_2d<f32>;
@group(1) @binding(2) var cloudDepth: texture_2d<f32>;
@group(1) @binding(3) var cloudSampler: sampler;

struct CloudUpsampleOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_cloud_upsample(@builtin(vertex_index) index: u32) -> CloudUpsampleOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: CloudUpsampleOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

fn depth_similarity(a: f32, b: f32) -> f32
{
	let x = max(a, 1e-6);
	let y = max(b, 1e-6);
	let ratio = min(x, y) / max(x, y);
	let squared = ratio * ratio;
	let fourth = squared * squared;
	return fourth * fourth;
}

// Interpolating Catmull-Rom cubic weights for offsets (-1, 0, +1, +2) at fractional position f in [0, 1).
// Preserves crisp cloud silhouettes without the low-pass blur of cubic B-spline; clamped to the 2x2 neighbourhood
// below so negative lobes never ring or overshoot.
fn catmull_rom_weights(f: f32) -> vec4f
{
	let f2 = f * f;
	let f3 = f2 * f;
	return vec4f(
		-0.5 * f + f2 - 0.5 * f3,
		1.0 - 2.5 * f2 + 1.5 * f3,
		0.5 * f + 2.0 * f2 - 1.5 * f3,
		-0.5 * f2 + 0.5 * f3
	);
}

struct CloudUpsampleTargets
{
	@location(0) scene: vec4f,
	@location(1) layer: vec4f,
};

@fragment
fn fs_cloud_upsample(in: CloudUpsampleOut) -> CloudUpsampleTargets
{
	let clouds = upsampled_clouds(in.position.xy);
	if (clouds.a <= 0.001) { discard; }
	return CloudUpsampleTargets(clouds, clouds);
}

// The clouds over a full-resolution pixel (premultiplied).
fn upsampled_clouds(fragCoord: vec2f) -> vec4f
{
	let fullSize = vec2i(textureDimensions(sceneDepth));
	let halfSize = vec2i(textureDimensions(cloudImage));
	let scale = vec2f(fullSize) / vec2f(halfSize);
	let pixel = vec2i(fragCoord);
	let fullDepth = textureLoad(sceneDepth, pixel, 0);

	// Analytical foreground rejection: if this full-res pixel lies strictly in front of the cloud slab, no cloud can
	// cover it, giving 1-pixel exact silhouettes around solid blocks and cut-out leaves.
	if (fullDepth > 1e-6)
	{
		let uv = fragCoord / vec2f(fullSize);
		let ndc = vec2f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
		let worldPos = frame.inverseViewProjection * vec4f(ndc, fullDepth, 1.0);
		let pos = worldPos.xyz / worldPos.w;
		let baseY = frame.cloudParams.z;
		let topY = baseY + frame.cloudParams.w;
		let curvedY = pos.y + dot(pos.xz, pos.xz) * cloud_curve();
		if ((baseY > 0.0 && curvedY <= baseY) || (topY < 0.0 && curvedY >= topY))
		{
			return vec4f(0.0);
		}
	}

	// Ground seen between gaps to the sky (or to much farther ground) has the clouds of its neighbours, not none.
	let floorNdc = fragCoord / vec2f(fullSize) * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0);
	let depthFloor = cloud_depth_floor(floorNdc);
	let ownDepth = max(fullDepth, depthFloor);
	let position = fragCoord / scale - 0.5;
	let base = vec2i(floor(position));
	let f = position - floor(position);
	let wx = catmull_rom_weights(f.x);
	let wy = catmull_rom_weights(f.y);

	var sum = vec4f(0.0);
	var total = 0.0;
	var best = vec4f(0.0);
	var bestSimilarity = 0.0;
	var lo = vec4f(1e9);
	var hi = vec4f(-1e9);
	var anyCenter = false;
	for (var dy = -1; dy <= 2; dy++)
	{
		let wyTap = wy[dy + 1];
		for (var dx = -1; dx <= 2; dx++)
		{
			let tap = clamp(base + vec2i(dx, dy), vec2i(0), halfSize - 1);
			let tapDepth = max(textureLoad(cloudDepth, tap, 0).r, depthFloor);
			let similarity = depth_similarity(tapDepth, ownDepth);
			let sample = textureLoad(cloudImage, tap, 0);
			if (dx >= 0 && dx <= 1 && dy >= 0 && dy <= 1 && similarity > 0.3)
			{
				lo = min(lo, sample);
				hi = max(hi, sample);
				anyCenter = true;
			}
			let weight = wx[dx + 1] * wyTap * similarity;
			sum += sample * weight;
			total += weight;
			if (similarity > bestSimilarity)
			{
				bestSimilarity = similarity;
				best = sample;
			}
		}
	}
	var res = best;
	if (total > 0.05) { res = sum / total; }
	else if (bestSimilarity < 0.3 && fullDepth > 1e-6) { res = vec4f(0.0); }
	if (anyCenter) { res = clamp(res, lo, hi); }
	return vec4f(max(res.rgb, vec3f(0.0)), clamp(res.a, 0.0, 1.0));
}
