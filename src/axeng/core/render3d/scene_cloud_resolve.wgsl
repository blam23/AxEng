// Cloud temporal accumulation. The clouds are marched at a smaller size with a dither that changes every frame, so a
// single frame is noisy; this blends it with last frame's result, reprojected by the camera's rotation (clouds are far
// enough that its movement does not matter) and clamped to similar-depth neighbours around the pixel so changes in what
// the pixel shows (geometry passing in front) do not leave ghosts. Each texel's farthest scene depth is kept beside its
// colour, and history is only taken from texels drawn at a similar depth: next to geometry the clouds are cut short, and
// blending those texels into the sky beside them leaves a halo. Follows scene_common.wgsl.

@group(1) @binding(0) var currentImage: texture_2d<f32>;
@group(1) @binding(1) var historyImage: texture_2d<f32>;
@group(1) @binding(2) var historyDepth: texture_2d<f32>;
@group(1) @binding(3) var currentDepth: texture_2d<f32>;

struct ResolveOut
{
	@builtin(position) position: vec4f,
	@location(0) ndc: vec2f,
};

@vertex
fn vs_resolve(@builtin(vertex_index) index: u32) -> ResolveOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: ResolveOut;
	out.ndc = uv * 2.0 - 1.0;
	out.position = vec4f(out.ndc, 0.0, 1.0);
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
fn fs_resolve(in: ResolveOut) -> @location(0) vec4f
{
	let size = vec2i(textureDimensions(currentImage));
	let pixel = vec2i(in.position.xy);
	let current = textureLoad(currentImage, pixel, 0);
	let depthFloor = max(cloud_depth_floor(in.ndc), 1e-6);
	let ownDepth = max(textureLoad(currentDepth, pixel, 0).r, depthFloor);
	if (frame.jitter.w < 0.5) { return current; }

	// The colours of similar-depth neighbours around the pixel (a box of their mean and spread, kept inside their range),
	// excluding texels occluded by foreground geometry so solid edges and leaves do not pull sky clouds towards black.
	var low = current;
	var high = current;
	var sum = vec4f(0.0);
	var squares = vec4f(0.0);
	var count = 0.0;
	for (var y = -1; y <= 1; y++)
	{
		for (var x = -1; x <= 1; x++)
		{
			let tap = clamp(pixel + vec2i(x, y), vec2i(0), size - 1);
			let tapDepth = max(textureLoad(currentDepth, tap, 0).r, depthFloor);
			if (depth_similarity(tapDepth, ownDepth) < 0.5) { continue; }
			let sample = textureLoad(currentImage, tap, 0);
			low = min(low, sample);
			high = max(high, sample);
			sum += sample;
			squares += sample * sample;
			count += 1.0;
		}
	}
	let mean = sum / max(count, 1.0);
	let spread = sqrt(max(squares / max(count, 1.0) - mean * mean, vec4f(0.0))) * 1.75;
	low = max(low, mean - spread);
	high = min(high, mean + spread);

	// Where this pixel's unjittered direction was on last frame's screen.
	let unjitteredNdc = in.ndc - frame.jitter.xy;
	let far = frame.inverseViewProjection * vec4f(unjitteredNdc, 1e-7, 1.0);
	let direction = normalize(far.xyz / far.w);
	let previous = frame.previousViewProjection * vec4f(direction, 0.0);
	if (previous.w <= 0.0) { return current; }
	let previousNdc = previous.xy / previous.w;
	let uv = vec2f(previousNdc.x * 0.5 + 0.5, 0.5 - previousNdc.y * 0.5);
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0))) { return current; }

	// Last frame's colour there: the four nearest texels, weighted by how closely the depth each was drawn at matches.
	let position = uv * vec2f(size) - 0.5;
	let base = vec2i(floor(position));
	let f = position - floor(position);
	var historySum = vec4f(0.0);
	var historyWeight = 0.0;
	for (var i = 0; i < 4; i++)
	{
		let offset = vec2i(i & 1, i >> 1);
		let tap = clamp(base + offset, vec2i(0), size - 1);
		let bilinear = select(1.0 - f.x, f.x, offset.x == 1) * select(1.0 - f.y, f.y, offset.y == 1);
		let weight = bilinear * depth_similarity(max(textureLoad(historyDepth, tap, 0).r, depthFloor), ownDepth);
		historySum += textureLoad(historyImage, tap, 0) * weight;
		historyWeight += weight;
	}
	if (historyWeight < 0.2) { return current; }
	var history = historySum / historyWeight;
	// Only clamp when enough similar-depth neighbours exist; an isolated sky texel inside foliage keeps its history.
	if (count >= 3.0)
	{
		history = clamp(history, low, high);
	}
	let motion = length((uv - (vec2f(pixel) + 0.5) / vec2f(size)) * vec2f(size));
	let blend = clamp(0.08 + motion * 0.03, 0.08, 0.35);
	return mix(history, current, blend);
}
