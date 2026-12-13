// Automatic exposure: a histogram of the frame's log luminance, then its average (leaving out the darkest and
// brightest few percent), from which the exposure eases towards the one that brings the average to the key value (eye
// adaptation). The tone map reads the result.

struct ExposureSettings
{
	minLog: f32,	// log2 luminance of the histogram's first bin
	logRange: f32,	// log2 luminance the bins span
	key: f32,	// the average luminance that gets an exposure of 1
	minExposure: f32,	// the exposure's limits, as multipliers
	maxExposure: f32,
	brighten: f32,	// adaptation rates (per second) towards brighter and darker
	darken: f32,
	delta: f32,	// seconds since the last frame (0 to snap to the target)
	enabled: f32,	// 0: the exposure is held at 1
	pad0: f32,
	pad1: f32,
	pad2: f32,
};

struct Exposure
{
	value: f32,	// the multiplier the tone map applies
	average: f32,	// the frame's average luminance
	goal: f32,	// the exposure it is easing towards
	frames: f32,
};

@group(0) @binding(0) var frameColour: texture_2d<f32>;
@group(0) @binding(1) var<storage, read_write> histogram: array<atomic<u32>, 256>;
@group(0) @binding(2) var<storage, read_write> exposure: Exposure;
@group(0) @binding(3) var<uniform> settings: ExposureSettings;

var<workgroup> localBins: array<atomic<u32>, 256>;

fn bin_of(colour: vec3f) -> u32
{
	let l = dot(colour, vec3f(0.2126, 0.7152, 0.0722));
	if (!(l > 1e-5)) { return 0u; }
	let t = clamp((log2(l) - settings.minLog) / settings.logRange, 0.0, 1.0);
	return u32(t * 254.0 + 1.0);
}

// Every fourth pixel in each direction (one sixteenth of them) is plenty for an average.
@compute @workgroup_size(16, 16)
fn cs_histogram(@builtin(global_invocation_id) id: vec3u, @builtin(local_invocation_index) local: u32)
{
	atomicStore(&localBins[local], 0u);
	workgroupBarrier();
	let size = textureDimensions(frameColour);
	let texel = id.xy * 4u;
	if (all(texel < size))
	{
		let c = textureLoad(frameColour, texel, 0).rgb;
		// Weighted towards the middle of the screen, where the eye is.
		let uv = vec2f(texel) / vec2f(size) - 0.5;
		let weight = u32(mix(4.0, 1.0, clamp(length(uv) * 2.0, 0.0, 1.0)));
		atomicAdd(&localBins[bin_of(c)], weight);
	}
	workgroupBarrier();
	let count = atomicLoad(&localBins[local]);
	if (count > 0u) { atomicAdd(&histogram[local], count); }
}

var<workgroup> sums: array<f32, 256>;
var<workgroup> counts: array<f32, 256>;

@compute @workgroup_size(256)
fn cs_average(@builtin(local_invocation_index) local: u32)
{
	let count = f32(atomicLoad(&histogram[local]));
	counts[local] = count;
	workgroupBarrier();
	if (local != 0u) { return; }
	var total = 0.0;
	for (var i = 0u; i < 256u; i++) { total += counts[i]; }
	// Leave out the darkest 40% and the brightest 5% of the weighted pixels (the bins are sorted by luminance).
	let low = total * 0.4;
	let high = total * 0.95;
	var seen = 0.0;
	var sum = 0.0;
	var used = 0.0;
	for (var i = 0u; i < 256u; i++)
	{
		let c = counts[i];
		let start = max(seen, low);
		let finish = min(seen + c, high);
		seen += c;
		if (finish <= start) { continue; }
		let share = finish - start;
		var logLuminance = settings.minLog - 4.0;
		if (i > 0u) { logLuminance = (f32(i) - 1.0 + 0.5) / 254.0 * settings.logRange + settings.minLog; }
		sum += logLuminance * share;
		used += share;
	}
	var average = settings.key;
	if (used > 0.0) { average = exp2(sum / used); }
	let goal = clamp(settings.key / max(average, 1e-5), settings.minExposure, settings.maxExposure);
	var value = exposure.value;
	if (settings.enabled < 0.5)
	{
		value = 1.0;
	}
	else if (settings.delta <= 0.0 || exposure.frames < 0.5 || !(value > 0.0))
	{
		value = goal;
	}
	else
	{
		// Eased in log space, at different rates up and down (the eye adapts to bright light faster).
		let rate = select(settings.darken, settings.brighten, goal > value);
		let t = 1.0 - exp(-settings.delta * rate);
		value = exp2(mix(log2(value), log2(goal), t));
	}
	exposure.value = value;
	exposure.average = average;
	exposure.goal = goal;
	exposure.frames = exposure.frames + 1.0;
}
