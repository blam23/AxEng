// Depth of field, from one picture and how far away everything in it is: quick, for seeing it move. Frames that are gathered
// for a still picture are each drawn from another point of the lens instead (see upload_frame), which needs none of this.
// On the light itself, before tone mapping, so that what is bright spreads into discs.

@group(1) @binding(0) var colourIn: texture_2d<f32>;
@group(1) @binding(1) var linearSampler: sampler;
@group(1) @binding(2) var colourOut: texture_storage_2d<rgba16float, write>;
@group(1) @binding(3) var seenDistance: texture_2d<f32>;	// along the view

const taps = 72u;
const overTaps = 224u;	// where something nearer is spread over what is sharper: it may be as small as a spark
const fillTaps = 16u;
const probes = 24u;
const widest = 0.06;	// of the picture's height

// How far what is at a pixel is spread, in pixels: above 0 where it is nearer than what is sharp, and below where it is beyond.
fn spread(pixel: vec2f) -> f32
{
	let t = textureLoad(seenDistance, clamp(vec2i(pixel), vec2i(0), vec2i(frame.size.xy) - 1), 0).x;
	let most = widest * f32(frame.size.y);
	return clamp((1.0 / max(t, 1.0) - frame.jitter.w) * frame.jitter.z, -most, most);
}

fn spiral(i: u32, count: u32) -> vec2f
{
	let angle = f32(i) * 2.39996323;
	return sqrt((f32(i) + 0.5) / f32(count)) * vec2f(cos(angle), sin(angle));
}

// The furthest that anything near these pixels is spread over them, in 16ths of a pixel. They look for it together, each in
// other places, so that not even a spark is missed.
var<workgroup> nearby: atomic<u32>;

@compute @workgroup_size(8, 8)
fn blur(@builtin(global_invocation_id) id: vec3u, @builtin(workgroup_id) tile: vec3u, @builtin(local_invocation_index) index: u32)
{
	let size = vec2f(frame.size.xy);
	let centre = vec2f(tile.xy) * 8.0 + 4.0;
	let most = min(widest * size.y, frame.jitter.z) + 6.0;
	for (var i = 0u; i < probes; i++)
	{
		let off = spiral(i * 64u + index, probes * 64u) * most;
		let there = spread(centre + off);
		if (there > 0.5 && there + 6.0 > length(off)) { atomicMax(&nearby, u32(there * 16.0)); }
	}
	workgroupBarrier();
	if (any(id.xy >= frame.size.xy)) { return; }
	let pixel = vec2f(id.xy) + 0.5;
	let middle = textureLoad(colourIn, id.xy, 0);
	let here = spread(pixel);
	let reach = max(abs(here), f32(atomicLoad(&nearby)) / 16.0);
	if (reach < 0.5) { textureStore(colourOut, id.xy, middle); return; }
	let low = 0.5 / size;
	var sum = middle.rgb;
	var weight = 1.0;
	// What is nearer lies over the rest, as thinly as it is spread.
	var over = vec3f(0.0);
	var covered = 0.0;
	let count = select(taps, overTaps, reach > abs(here) + 1.0);
	for (var i = 0u; i < count; i++)
	{
		let off = spiral(i, count) * reach;
		let far = length(off);
		let at = pixel + off;
		let there = spread(at);
		let colour = textureSampleLevel(colourIn, linearSampler, clamp(at / size, low, 1.0 - low), 0.0).rgb;
		if (there > 0.5 && there > here + 1.0)
		{
			let share = clamp(there - far + 1.0, 0.0, 1.0);
			over += colour * share;
			covered += share;
			continue;
		}
		// Something sharp does not leak into what is blurred beyond it, but is seen through the edge of what is blurred before it.
		let limit = select(min(abs(there), abs(here)), abs(here), here > 0.0);
		let share = clamp(limit - far + 1.0, 0.0, 1.0);
		sum += colour * share;
		weight += share;
	}
	let share = min(covered / f32(count), 1.0);
	textureStore(colourOut, id.xy, vec4f(mix(sum / weight, over / max(covered, 1e-4), share), middle.a));
}

// Closes the gaps between the points above, or a spark would become a disc of dots.
@compute @workgroup_size(8, 8)
fn fill(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	let size = vec2f(frame.size.xy);
	let pixel = vec2f(id.xy) + 0.5;
	let middle = textureLoad(colourIn, id.xy, 0);
	let reach = abs(spread(pixel)) * 0.22;
	if (reach < 0.4) { textureStore(colourOut, id.xy, middle); return; }
	let low = 0.5 / size;
	var sum = middle.rgb;
	var weight = 1.0;
	for (var i = 0u; i < fillTaps; i++)
	{
		let off = spiral(i, fillTaps) * reach;
		let at = pixel + off;
		let share = clamp(abs(spread(at)) - length(off) + 1.0, 0.0, 1.0);
		sum += textureSampleLevel(colourIn, linearSampler, clamp(at / size, low, 1.0 - low), 0.0).rgb * share;
		weight += share;
	}
	textureStore(colourOut, id.xy, vec4f(sum / weight, middle.a));
}
