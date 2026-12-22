// Puts the light shafts (scene_volumetric.wgsl) over the scene: a blend of the four nearest pixels they were worked out
// for, each weighted by how closely the depth there matches this pixel's, so they do not bleed across the edges of
// geometry. Reverse depth: 0 is the sky. Follows scene_common.wgsl.

@group(1) @binding(0) var sceneDepth: texture_depth_2d;
@group(1) @binding(1) var shaftImage: texture_2d<f32>;

@vertex
fn vs_shaft_upsample(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	return vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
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

@fragment
fn fs_shaft_upsample(@builtin(position) fragment: vec4f) -> @location(0) vec4f
{
	let fullSize = vec2i(textureDimensions(sceneDepth));
	let scale = vec2f(fullSize) / frame.cloudGrid.xy;
	let fullDepth = textureLoad(sceneDepth, vec2i(fragment.xy), 0);
	// Texel t of the image was worked out for pixel t * stride + turn of the shafts' grid (shaft_stride).
	let stride = shaft_stride();
	let turn = shaft_turn();
	let texels = (vec2i(frame.cloudGrid.xy) + stride - 1) / stride;
	let position = (fragment.xy / scale - 0.5 - vec2f(turn)) / f32(stride);
	let base = vec2i(floor(position));
	let f = position - floor(position);
	var sum = vec3f(0.0);
	var total = 0.0;
	var best = vec3f(0.0);
	var bestSimilarity = -1.0;
	for (var i = 0; i < 4; i++)
	{
		let offset = vec2i(i & 1, i >> 1);
		let tap = clamp(base + offset, vec2i(0), texels - 1);
		let bilinear = select(1.0 - f.x, f.x, offset.x == 1) * select(1.0 - f.y, f.y, offset.y == 1);
		let tapDepth = textureLoad(sceneDepth, min(vec2i((vec2f(tap * stride + turn) + 0.5) * scale), fullSize - 1), 0);
		let similarity = depth_similarity(tapDepth, fullDepth);
		let sample = textureLoad(shaftImage, tap, 0).rgb;
		let weight = bilinear * similarity;
		sum += sample * weight;
		total += weight;
		if (similarity > bestSimilarity)
		{
			bestSimilarity = similarity;
			best = sample;
		}
	}
	// (Where nothing near is at this depth, the closest to it: nothing at all in some frames and not in others would
	// flicker.)
	let out = select(best, sum / max(total, 1e-6), total > 0.2);
	if (out.r + out.g + out.b < 1e-4) { discard; }
	return vec4f(out, 0.0);
}
