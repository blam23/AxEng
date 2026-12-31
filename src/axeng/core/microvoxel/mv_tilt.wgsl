// Tilt-shift: sharp along a band across the picture and softer above and below it, as a lens close to something small sees
// it. On the light itself, before tone mapping, so that what is bright spreads into discs.

@group(1) @binding(0) var colourIn: texture_2d<f32>;
@group(1) @binding(1) var linearSampler: sampler;
@group(1) @binding(2) var colourOut: texture_storage_2d<rgba16float, write>;
@group(1) @binding(3) var seenDistance: texture_2d<f32>;	// along the view

const taps = 48u;
const fillTaps = 16u;

// How far what is at a pixel is spread, in pixels. It goes by where a thing stands rather than where it is seen, as far as
// `tiltDepth.x` says: whatever stands within the band is sharp from its foot to its top, before ground that is not.
fn spread(pixel: vec2f) -> f32
{
	let size = vec2f(frame.size.xy);
	var y = pixel.y / size.y;
	if (frame.tiltDepth.x > 0.0)
	{
		let t = textureLoad(seenDistance, clamp(vec2i(pixel), vec2i(0), vec2i(frame.size.xy) - 1), 0).x;
		let across = (pixel.x / size.x * 2.0 - 1.0) * frame.right.w;
		let along = (1.0 - y * 2.0) * frame.up.w;
		// How far it is above the ground, and the place straight below it.
		let above = max(frame.camera.y + (frame.forward.y + frame.right.y * across + frame.up.y * along) * t - frame.fog.z, 0.0);
		let deep = max(t - above * frame.forward.y, 1.0);
		let foot = 0.5 - (along * t - above * frame.up.y) / (deep * frame.up.w) * 0.5;
		y = mix(y, clamp(foot, -1.0, 2.0), frame.tiltDepth.x);
	}
	return frame.tilt.x * size.y * smoothstep(0.0, max(frame.tilt.w, 0.001), abs(y - frame.tilt.y) - frame.tilt.z * 0.5);
}

// The mean of what is about a pixel, from `count` points spread evenly over a disc.
fn gather(id: vec2u, reach: f32, count: u32) -> vec4f
{
	let size = vec2f(frame.size.xy);
	let pixel = vec2f(id) + 0.5;
	let here = textureLoad(colourIn, id, 0);
	if (spread(pixel) < 0.4) { return here; }
	let low = 0.5 / size;
	var sum = here.rgb;
	var weight = 1.0;
	for (var i = 0u; i < count; i++)
	{
		let far = sqrt((f32(i) + 0.5) / f32(count)) * reach;
		let angle = f32(i) * 2.39996323;
		let at = pixel + far * vec2f(cos(angle), sin(angle));
		// What is sharp stays where it is, and does not leak into what is not.
		let share = clamp(spread(at) - far + 1.0, 0.0, 1.0);
		sum += textureSampleLevel(colourIn, linearSampler, clamp(at / size, low, 1.0 - low), 0.0).rgb * share;
		weight += share;
	}
	return vec4f(sum / weight, here.a);
}

@compute @workgroup_size(8, 8)
fn tilt(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	textureStore(colourOut, id.xy, gather(id.xy, spread(vec2f(id.xy) + 0.5), taps));
}

// Closes the gaps between the points above, or a spark would become a disc of dots.
@compute @workgroup_size(8, 8)
fn fill(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	textureStore(colourOut, id.xy, gather(id.xy, spread(vec2f(id.xy) + 0.5) * 0.24, fillTaps));
}
