// Cloud temporal accumulation. The clouds are marched at a smaller size with a dither that changes every frame, so a
// single frame is noisy; this blends it with last frame's result, reprojected by the camera's rotation (clouds are far
// enough that its movement does not matter) and clamped to the colours around the pixel so changes in what the pixel
// shows (geometry passing in front) do not leave ghosts. Follows scene_common.wgsl.

@group(1) @binding(0) var currentImage: texture_2d<f32>;
@group(1) @binding(1) var historyImage: texture_2d<f32>;
@group(1) @binding(2) var historySampler: sampler;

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

@fragment
fn fs_resolve(in: ResolveOut) -> @location(0) vec4f
{
	let size = vec2i(textureDimensions(currentImage));
	let pixel = vec2i(in.position.xy);
	let current = textureLoad(currentImage, pixel, 0);
	if (frame.jitter.w < 0.5) { return current; }

	var low = current;
	var high = current;
	for (var y = -1; y <= 1; y++)
	{
		for (var x = -1; x <= 1; x++)
		{
			let sample = textureLoad(currentImage, clamp(pixel + vec2i(x, y), vec2i(0), size - 1), 0);
			low = min(low, sample);
			high = max(high, sample);
		}
	}

	// Where this pixel's direction was on last frame's screen.
	let far = frame.inverseViewProjection * vec4f(in.ndc, 1e-7, 1.0);
	let direction = normalize(far.xyz / far.w);
	let previous = frame.previousViewProjection * vec4f(direction, 0.0);
	if (previous.w <= 0.0) { return current; }
	let previousNdc = previous.xy / previous.w;
	let uv = vec2f(previousNdc.x * 0.5 + 0.5, 0.5 - previousNdc.y * 0.5);
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0))) { return current; }

	let history = clamp(textureSampleLevel(historyImage, historySampler, uv, 0.0), low, high);
	return mix(history, current, 0.1);
}
