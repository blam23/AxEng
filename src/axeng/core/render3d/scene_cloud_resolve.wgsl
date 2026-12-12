// Cloud temporal accumulation. The clouds are marched at a smaller size with a dither that changes every frame, so a
// single frame is noisy; this blends it with last frame's result, reprojected by the camera's rotation (clouds are far
// enough that its movement does not matter) and clamped to the colours around the pixel so changes in what the pixel
// shows (geometry passing in front) do not leave ghosts. Follows scene_common.wgsl.

@group(1) @binding(0) var currentImage: texture_2d<f32>;
@group(1) @binding(1) var historyImage: texture_2d<f32>;
@group(1) @binding(2) var historySampler: sampler;
@group(1) @binding(3) var sceneDepth: texture_depth_2d;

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

	// The colours around the pixel (a box of their mean and spread, kept inside their range), and whether the scene's
	// depth changes across them: at an edge of geometry (leaves, with their cutouts and sway) what the pixel shows can
	// change completely from one frame to the next, so the history is not trusted there.
	let fullSize = vec2i(textureDimensions(sceneDepth));
	let scale = vec2f(fullSize) / vec2f(size);
	var low = current;
	var high = current;
	var sum = vec4f(0.0);
	var squares = vec4f(0.0);
	var nearest = 1e9;
	var farthest = 0.0;
	for (var y = -1; y <= 1; y++)
	{
		for (var x = -1; x <= 1; x++)
		{
			let tap = clamp(pixel + vec2i(x, y), vec2i(0), size - 1);
			let sample = textureLoad(currentImage, tap, 0);
			low = min(low, sample);
			high = max(high, sample);
			sum += sample;
			squares += sample * sample;
			let depth = max(textureLoad(sceneDepth, min(vec2i((vec2f(tap) + 0.5) * scale), fullSize - 1), 0), 1e-6);
			nearest = min(nearest, depth);
			farthest = max(farthest, depth);
		}
	}
	let mean = sum / 9.0;
	let spread = sqrt(max(squares / 9.0 - mean * mean, vec4f(0.0))) * 1.5;
	low = max(low, mean - spread);
	high = min(high, mean + spread);
	let edge = smoothstep(0.9, 0.6, nearest / farthest);

	// Where this pixel's direction was on last frame's screen.
	let far = frame.inverseViewProjection * vec4f(in.ndc, 1e-7, 1.0);
	let direction = normalize(far.xyz / far.w);
	let previous = frame.previousViewProjection * vec4f(direction, 0.0);
	if (previous.w <= 0.0) { return current; }
	let previousNdc = previous.xy / previous.w;
	let uv = vec2f(previousNdc.x * 0.5 + 0.5, 0.5 - previousNdc.y * 0.5);
	if (any(uv < vec2f(0.0)) || any(uv > vec2f(1.0))) { return current; }

	let history = clamp(textureSampleLevel(historyImage, historySampler, uv, 0.0), low, high);
	return mix(history, current, mix(0.1, 1.0, edge));
}
