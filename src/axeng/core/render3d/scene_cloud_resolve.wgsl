// Cloud temporal accumulation. Each frame the clouds are marched for one pixel of every two by two (frame.cloudGrid.zw says
// which; the four take turns), with a dither that changes too. This puts them together at the clouds' full size: a pixel
// marched this frame is blended into last frame's result, reprojected by the camera's rotation (clouds are far enough that
// its movement does not matter), and the others keep it, all kept to the colours marched around the pixel at a similar depth
// so changes in what the pixel shows (geometry passing in front) do not leave ghosts. Each texel's farthest scene depth is
// kept beside its colour, and history is only taken from texels drawn at a similar depth: next to geometry the clouds are
// cut short, and blending those texels into the sky beside them leaves a halo. Follows scene_common.wgsl.

@group(1) @binding(0) var marchedImage: texture_2d<f32>;
@group(1) @binding(1) var historyImage: texture_2d<f32>;
@group(1) @binding(2) var historyDepth: texture_2d<f32>;
@group(1) @binding(3) var marchedDepth: texture_2d<f32>;
@group(1) @binding(4) var sceneDepth: texture_depth_2d;

struct ResolveOut
{
	@builtin(position) position: vec4f,
	@location(0) ndc: vec2f,
};

struct ResolveTargets
{
	@location(0) colour: vec4f,
	@location(1) depth: f32,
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
fn fs_resolve(in: ResolveOut) -> ResolveTargets
{
	let size = vec2i(frame.cloudGrid.xy);
	let marchedSize = vec2i(textureDimensions(marchedImage));
	let turn = vec2i(frame.cloudGrid.zw);
	let pixel = vec2i(in.position.xy);
	let depthFloor = max(cloud_depth_floor(in.ndc), 1e-6);
	var out: ResolveTargets;
	out.depth = max(cloud_footprint_depth(sceneDepth, pixel), 1e-6);
	let ownDepth = max(out.depth, depthFloor);

	// The marched texels around the pixel at a similar depth: their mean and spread, and a blend by how near they are.
	let middle = pixel / 2;
	var sum = vec4f(0.0);
	var squares = vec4f(0.0);
	var count = 0.0;
	var near = vec4f(0.0);
	var nearWeight = 0.0;
	var best = vec4f(0.0);
	var bestSimilarity = -1.0;
	for (var y = -1; y <= 1; y++)
	{
		for (var x = -1; x <= 1; x++)
		{
			let tap = clamp(middle + vec2i(x, y), vec2i(0), marchedSize - 1);
			let similarity = depth_similarity(max(textureLoad(marchedDepth, tap, 0).r, depthFloor), ownDepth);
			let sample = textureLoad(marchedImage, tap, 0);
			if (similarity > bestSimilarity)
			{
				bestSimilarity = similarity;
				best = sample;
			}
			if (similarity < 0.5) { continue; }
			sum += sample;
			squares += sample * sample;
			count += 1.0;
			let away = abs(vec2f(tap * 2 + turn - pixel));
			let weight = max(1.0 - away.x * 0.5, 0.0) * max(1.0 - away.y * 0.5, 0.0) * similarity;
			near += sample * weight;
			nearWeight += weight;
		}
	}
	let marched = all(pixel - middle * 2 == turn) && all(middle < marchedSize);
	var current = best;
	if (marched) { current = textureLoad(marchedImage, middle, 0); }
	else if (nearWeight > 0.05) { current = near / nearWeight; }
	else if (count > 0.0) { current = sum / count; }
	out.colour = current;
	if (frame.jitter.w < 0.5) { return out; }

	// Where this pixel's unjittered direction was on last frame's screen.
	let unjitteredNdc = in.ndc - frame.jitter.xy;
	let far = frame.inverseViewProjection * vec4f(unjitteredNdc, 1e-7, 1.0);
	let direction = normalize(far.xyz / far.w);
	let previous = frame.previousViewProjection * vec4f(direction, 0.0);
	if (previous.w <= 0.0) { return out; }
	let previousNdc = previous.xy / previous.w;
	let uv = vec2f(previousNdc.x * 0.5 + 0.5, 0.5 - previousNdc.y * 0.5);
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0))) { return out; }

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
		if (bilinear < 0.001) { continue; }
		let weight = bilinear * depth_similarity(max(textureLoad(historyDepth, tap, 0).r, depthFloor), ownDepth);
		historySum += textureLoad(historyImage, tap, 0) * weight;
		historyWeight += weight;
	}
	if (historyWeight < 0.2) { return out; }
	var history = historySum / historyWeight;
	// Only clamp when enough similar-depth neighbours exist; an isolated sky texel inside foliage keeps its history. (Loosely:
	// other pixels are marched every frame, so what lies between them must not count as stale.)
	// Nor while the view is still: nothing can be stale then but the clouds' own changes, which the blend below follows.
	let motion = length((uv - (vec2f(pixel) + 0.5) / vec2f(size)) * vec2f(size));
	var deviation = vec4f(0.0);
	if (count >= 3.0)
	{
		let mean = sum / count;
		deviation = sqrt(max(squares / count - mean * mean, vec4f(0.0)));
		let spread = deviation * 4.0 + 0.02;
		if (motion > 0.05) { history = clamp(history, mean - spread, mean + spread); }
	}
	// A marched pixel counts for little where it differs by no more than its neighbours do from one another (that is the
	// dither's noise, which only averaging takes away), and for a lot where the clouds there have really changed.
	let change = abs(current - history) / (deviation + 0.015 + 0.02 * abs(history));
	let changed = smoothstep(1.2, 3.0, max(max(change.r, change.g), max(change.b, change.a)));
	// (Without anti-aliasing the frame count stands still and the dither with it: there is no noise to average.)
	let least = select(0.26, 0.60, frame.time.z < 0.5);
	let blend = select(clamp(motion * 0.02, 0.0, 0.15), clamp(mix(least, 0.60, changed) + motion * 0.03, least, 0.65), marched);
	out.colour = mix(history, current, blend);
	return out;
}
