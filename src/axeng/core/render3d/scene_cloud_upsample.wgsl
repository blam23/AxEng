// Upsamples the temporally-resolved cloud image onto the full-resolution HDR target. Full-resolution pixels strictly
// in front of the cloud slab are skipped analytically so solid block edges and cut-out leaves never get cloud halos or
// flicker; sky pixels and geometry inside or behind the clouds use a depth-weighted bilinear blend against each cloud
// texel's recorded minimum (farthest) scene depth. Follows scene_common.wgsl.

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

// Non-negative C2-continuous cubic B-spline weights for offsets (-1, 0, +1, +2) at fractional position f in [0, 1).
// Eliminates bilinear grid/diamond blockiness when upscaling quarter-resolution clouds without ringing.
fn bspline_weights(f: f32) -> vec4f
{
	let f2 = f * f;
	let f3 = f2 * f;
	let omt = 1.0 - f;
	return vec4f(
		omt * omt * omt,
		3.0 * f3 - 6.0 * f2 + 4.0,
		-3.0 * f3 + 3.0 * f2 + 3.0 * f + 1.0,
		f3
	) * (1.0 / 6.0);
}

@fragment
fn fs_cloud_upsample(in: CloudUpsampleOut) -> @location(0) vec4f
{
	let fullSize = vec2i(textureDimensions(sceneDepth));
	let halfSize = vec2i(textureDimensions(cloudImage));
	let scale = vec2f(fullSize) / vec2f(halfSize);
	let pixel = vec2i(in.position.xy);
	let fullDepth = textureLoad(sceneDepth, pixel, 0);

	// Analytical foreground rejection: if this full-res pixel lies strictly in front of the cloud slab, no cloud can
	// cover it, giving 1-pixel exact silhouettes around solid blocks and cut-out leaves.
	if (fullDepth > 1e-6)
	{
		let uv = in.position.xy / vec2f(fullSize);
		let ndc = vec2f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
		let worldPos = frame.inverseViewProjection * vec4f(ndc, fullDepth, 1.0);
		let pos = worldPos.xyz / worldPos.w;
		let baseY = frame.cloudParams.z;
		let topY = baseY + frame.cloudParams.w;
		let curvedY = pos.y + dot(pos.xz, pos.xz) * 0.0000045;
		if ((baseY > 0.0 && curvedY <= baseY) || (topY < 0.0 && curvedY >= topY))
		{
			return vec4f(0.0);
		}
	}

	let position = in.position.xy / scale - 0.5;
	let base = vec2i(floor(position));
	let f = position - floor(position);
	let wx = bspline_weights(f.x);
	let wy = bspline_weights(f.y);

	// Fast 4-tap hardware bilinear cubic B-spline for open sky pixels (away from geometry depth edges): mathematically
	// identical to the 16-tap B-spline at a fraction of the texture fetch cost.
	if (fullDepth <= 1e-6)
	{
		let c0 = textureLoad(cloudDepth, clamp(base + vec2i(-1, -1), vec2i(0), halfSize - 1), 0).r;
		let c1 = textureLoad(cloudDepth, clamp(base + vec2i(2, -1), vec2i(0), halfSize - 1), 0).r;
		let c2 = textureLoad(cloudDepth, clamp(base + vec2i(-1, 2), vec2i(0), halfSize - 1), 0).r;
		let c3 = textureLoad(cloudDepth, clamp(base + vec2i(2, 2), vec2i(0), halfSize - 1), 0).r;
		let cc = textureLoad(cloudDepth, clamp(base, vec2i(0), halfSize - 1), 0).r;
		if (max(max(max(c0, c1), max(c2, c3)), cc) <= 1e-5)
		{
			let invHalf = 1.0 / vec2f(halfSize);
			let gx0 = wx.x + wx.y;
			let gx1 = wx.z + wx.w;
			let gy0 = wy.x + wy.y;
			let gy1 = wy.z + wy.w;
			let u0 = (f32(base.x) - 0.5 + wx.y / gx0) * invHalf.x;
			let u1 = (f32(base.x) + 1.5 + wx.w / gx1) * invHalf.x;
			let v0 = (f32(base.y) - 0.5 + wy.y / gy0) * invHalf.y;
			let v1 = (f32(base.y) + 1.5 + wy.w / gy1) * invHalf.y;
			let fast = (textureSampleLevel(cloudImage, cloudSampler, vec2f(u0, v0), 0.0) * gx0
				+ textureSampleLevel(cloudImage, cloudSampler, vec2f(u1, v0), 0.0) * gx1) * gy0
				+ (textureSampleLevel(cloudImage, cloudSampler, vec2f(u0, v1), 0.0) * gx0
				+ textureSampleLevel(cloudImage, cloudSampler, vec2f(u1, v1), 0.0) * gx1) * gy1;
			return vec4f(max(fast.rgb, vec3f(0.0)), clamp(fast.a, 0.0, 1.0));
		}
	}

	var sum = vec4f(0.0);
	var total = 0.0;
	var best = vec4f(0.0);
	var bestSimilarity = 0.0;
	for (var dy = -1; dy <= 2; dy++)
	{
		let wyTap = wy[dy + 1];
		for (var dx = -1; dx <= 2; dx++)
		{
			let tap = clamp(base + vec2i(dx, dy), vec2i(0), halfSize - 1);
			let tapDepth = textureLoad(cloudDepth, tap, 0).r;
			let similarity = depth_similarity(tapDepth, fullDepth);
			let sample = textureLoad(cloudImage, tap, 0);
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
	let outColour = max(res.rgb, vec3f(0.0));
	let outAlpha = clamp(res.a, 0.0, 1.0);
	if (outAlpha <= 0.001) { discard; return vec4f(0.0); }
	return vec4f(outColour, outAlpha);
}
