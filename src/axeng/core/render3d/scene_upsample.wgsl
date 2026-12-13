// Upsamples a smaller image (clouds, light shafts) to the scene's size. A bilinear blend of the four nearest texels,
// each weighted by how closely the depth it was drawn at matches the full-size pixel's, so it does not bleed across the
// edges of geometry. Reverse depth: 0 is the sky.

@group(0) @binding(0) var sceneDepth: texture_depth_2d;
@group(0) @binding(1) var halfImage: texture_2d<f32>;

struct UpsampleOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_upsample(@builtin(vertex_index) index: u32) -> UpsampleOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: UpsampleOut;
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

@fragment
fn fs_upsample(in: UpsampleOut) -> @location(0) vec4f
{
	let fullSize = vec2i(textureDimensions(sceneDepth));
	let halfSize = vec2i(textureDimensions(halfImage));
	let scale = vec2f(fullSize) / vec2f(halfSize);
	let pixel = vec2i(in.position.xy);
	let fullDepth = textureLoad(sceneDepth, pixel, 0);
	let position = in.position.xy / scale - 0.5;
	let base = vec2i(floor(position));
	let f = position - floor(position);
	var sum = vec4f(0.0);
	var total = 0.0;
	var best = vec4f(0.0);
	var bestSimilarity = 0.0;
	for (var i = 0; i < 4; i++)
	{
		let offset = vec2i(i & 1, i >> 1);
		let tap = clamp(base + offset, vec2i(0), halfSize - 1);
		let bilinear = select(1.0 - f.x, f.x, offset.x == 1) * select(1.0 - f.y, f.y, offset.y == 1);
		let tapDepth = textureLoad(sceneDepth, min(vec2i((vec2f(tap) + 0.5) * scale), fullSize - 1), 0);
		let similarity = depth_similarity(tapDepth, fullDepth);
		let sample = textureLoad(halfImage, tap, 0);
		let weight = bilinear * similarity;
		sum += sample * weight;
		total += weight;
		if (similarity > bestSimilarity)
		{
			bestSimilarity = similarity;
			best = sample;
		}
	}
	var out = best;
	if (total > 0.2) { out = sum / total; }
	else if (bestSimilarity < 0.3 && fullDepth > 1e-6) { discard; return vec4f(0.0); }
	if (out.r + out.g + out.b < 1e-4) { discard; return vec4f(0.0); }
	return out;
}
