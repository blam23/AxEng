// A sky of deep clouds, for views that show it: marched through, so that they have sides, hollows and bright rims, and stand
// still over the world as the view moves. Takes the place of mv_flat_sky.wgsl, after everything else that `compose` needs. The
// shapes and the light are those of ../render3d/scene_clouds.wgsl, for fair weather only, from the same noise
// (../render3d/scene_cloud_noise.wgsl). Lengths are in metres here.

struct DeepClouds
{
	deck: vec4f,	// how much of the sky is covered, the height of the clouds' undersides, how deep they may be; w: unused
	place: vec4f,	// xy: which part of the endless clouds is over the origin
};
@group(3) @binding(0) var<uniform> deep: DeepClouds;
@group(3) @binding(1) var deepShape: texture_3d<f32>;
@group(3) @binding(2) var deepDetail: texture_3d<f32>;
@group(3) @binding(3) var deepSampler: sampler;

const deep_extinction = 0.10;
const deep_shape_span = 1024.0;
const deep_detail_span = 128.0;
const deep_reach = 5200.0;
// They curve down with distance, to meet the horizon.
const deep_curve = 0.0000045;

fn deep_hash(cell: vec2i) -> f32
{
	let c = bitcast<vec2u>(cell);
	var h = c.x * 374761393u + c.y * 668265263u + 1442695041u;
	h = (h ^ (h >> 13u)) * 1274126177u;
	return f32((h ^ (h >> 16u)) & 0xffffu) / 65535.0;
}

fn deep_noise(p: vec2f) -> f32
{
	let cell = vec2i(floor(p));
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	return mix(mix(deep_hash(cell), deep_hash(cell + vec2i(1, 0)), u.x), mix(deep_hash(cell + vec2i(0, 1)), deep_hash(cell + vec2i(1, 1)), u.x), u.y);
}

// How much cloud stands over a place (0 none .. 1 a core), and how tall it is, as a share of how deep they may be.
fn deep_column(at: vec2f) -> vec2f
{
	// Bent by a broad swirl, so the noise's squares do not show in the outlines.
	let swirl = vec2f(deep_noise(at / 512.0 + vec2f(17.3, 5.9)), deep_noise(at / 512.0 + vec2f(2.7, 23.1))) - 0.5;
	let p = at + swirl * 380.0;
	let sum = deep_noise(p / 2048.0 + vec2f(1.9, 6.3)) * 0.25 + deep_noise(p / 1024.0 + vec2f(5.3, 1.7)) * 0.25
		+ deep_noise(p / 512.0 + vec2f(2.1, 8.9)) * 0.27 + deep_noise(p / 256.0 + vec2f(7.4, 3.2)) * 0.15 + deep_noise(p / 128.0 + vec2f(9.3, 2.7)) * 0.08;
	let base = clamp((sum - mix(0.78, 0.18, deep.deck.x)) / 0.28, 0.0, 1.0);
	if (base <= 0.0) { return vec2f(0.0); }
	let towering = deep_noise(at / 2048.0 + vec2f(3.7, 1.3)) * 0.62 + deep_noise(at / 512.0 + vec2f(13.7, 29.3)) * 0.38;
	let lumps = deep_noise(at / 256.0 + vec2f(4.1, 17.9));
	let core = smoothstep(0.0, 0.85, base);
	let low = min((60.0 + 260.0 * core * mix(0.55, 1.35, lumps)) / deep.deck.z, 1.0);
	let tower = smoothstep(0.44, 0.66, towering) * core * mix(0.62, 1.0, lumps);
	return vec2f(base, clamp(mix(low, 1.0, tower), 0.02, 1.0));
}

// How much of a column's cloud is left at a height: a flat underside, and a dome that narrows upwards.
fn deep_profile(above: f32, height: f32) -> f32 { return smoothstep(0.0, 14.0, above) * (1.0 - smoothstep(0.25, 1.0, height)); }

// `at.y` is over the undersides. `detail` weighs the billows and wisps of the skin.
fn deep_density(at: vec3f, detail: f32) -> f32
{
	if (at.y <= 0.0 || at.y >= deep.deck.z) { return 0.0; }
	let column = deep_column(at.xz);
	let height = at.y / max(deep.deck.z * column.y, 1.0);
	if (column.x <= 0.001 || height >= 1.0) { return 0.0; }
	// (Thin cover fades away rather than breaking into lone blobs.)
	let cover = sqrt(column.x) * smoothstep(0.0, 0.22, column.x) * deep_profile(at.y, height) * 0.88;
	if (cover <= 0.01) { return 0.0; }
	// They lean with the wind up there. Great lobes, with smaller ones heaped on them.
	let p = vec3f(at.x + 0.20 * at.y, at.y, at.z + 0.09 * at.y);
	let great = textureSampleLevel(deepShape, deepSampler, p / deep_shape_span, 0.0).r;
	let heaped = textureSampleLevel(deepShape, deepSampler, p.zyx * (2.0 / deep_shape_span) + vec3f(0.37, 0.61, 0.13), 0.0).r;
	let shape = clamp((mix(great, heaped, 0.55) - 0.5) * 1.35 + 0.5, 0.0, 1.0);
	var density = clamp((shape - (1.0 - cover)) / cover, 0.0, 1.0) * cover;
	if (density <= 0.0) { return 0.0; }
	if (detail > 0.01 && density < 0.45)
	{
		let fine = textureSampleLevel(deepDetail, deepSampler, p / deep_detail_span, 0.0).r;
		let bite = mix(fine, 1.0 - fine, smoothstep(10.0, 60.0, at.y)) * 0.38 * detail * (1.0 - density / 0.45);
		density = clamp((density - bite) / (1.0 - bite), 0.0, 1.0);
	}
	return smoothstep(0.0, 0.26, density);
}

// Whole clouds only, for the last long steps towards the sun.
fn deep_density_coarse(at: vec3f) -> f32
{
	if (at.y <= 0.0 || at.y >= deep.deck.z) { return 0.0; }
	let column = deep_column(at.xz);
	let height = at.y / max(deep.deck.z * column.y, 1.0);
	if (column.x <= 0.001 || height >= 1.0) { return 0.0; }
	return smoothstep(0.35, 0.85, sqrt(column.x) * deep_profile(at.y, height));
}

// Henyey-Greenstein, 1 for light scattered evenly.
fn deep_lobe(towards: f32, g: f32) -> f32 { return (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * towards, 1e-3), 1.5); }

// The sun's light that gets to a point in them, in six steps, each twice the last: lobes shade one another, and whole clouds
// what is behind them. Light that has scattered more often gets through more cloud, and goes on more evenly.
fn deep_sun(at: vec3f, density: f32, phases: vec3f, detail: f32) -> f32
{
	var stretch = 9.0;
	var optical = density * stretch;
	var reached = stretch;
	for (var i = 1; i < 6; i++)
	{
		stretch *= 2.0;
		let p = at + frame.sun.xyz * (reached + stretch * 0.5);
		if (i < 4) { optical += deep_density(p, select(0.0, detail, i < 2)) * stretch; }
		else { optical += deep_density_coarse(p) * stretch; }
		reached += stretch;
	}
	return dot(phases * vec3f(1.0, 0.50, 0.26), exp(-optical * deep_extinction * vec3f(1.0, 0.28, 0.06)));
}

// How far along a ray it comes to a height, over a deck that curves down.
fn deep_reaches(height: f32, d: vec3f) -> f32
{
	return 2.0 * height / max(d.y + sqrt(d.y * d.y + 4.0 * deep_curve * dot(d.xz, d.xz) * height), 1e-5);
}

// What is seen of them from a place in voxels: their colour, and how much of what is beyond they hide.
fn deep_clouds(eye: vec3f, d: vec3f, dither: f32) -> vec4f
{
	let here = eye / frame.sunColour.w;
	let under = deep.deck.y - here.y;
	if (deep.deck.x <= 0.001 || d.y <= -0.02 || under <= 1.0) { return vec4f(0.0); }
	let across = max(length(d.xz), 1e-4);
	let first = deep_reaches(under, vec3f(d.x, max(d.y, 0.0), d.z));
	let last = min(deep_reaches(under + deep.deck.z, vec3f(d.x, max(d.y, 0.0), d.z)), deep_reach / across);
	if (last <= first) { return vec4f(0.0); }

	let storm = clamp(frame.weather.w, 0.0, 1.0);
	let origin = here.xz + deep.place.xy + vec2f(3.5, 2.0) * (1.0 + storm * 2.4) * frame.finish.z;
	let towards = dot(d, frame.sun.xyz);
	// Sharply forwards at first, which is the bright rims round the sun, and ever more evenly.
	let phases = vec3f(min(mix(deep_lobe(towards, 0.80), deep_lobe(towards, -0.25), 0.45), 11.0), mix(deep_lobe(towards, 0.42), deep_lobe(towards, -0.12), 0.5), 1.0);
	let skyAbove = frame.skyTop.rgb * 0.80 + frame.skyHorizon.rgb * 0.55;
	let skyBelow = frame.skyTop.rgb * 0.24 + frame.skyHorizon.rgb * 0.30 + frame.sunColour.rgb * (max(frame.sun.y, 0.0) * 0.04);

	// Long strides through clear air and short steps in cloud, both growing with distance.
	let growth = max(0.045, pow(max(last / max(first, 250.0), 1.0), 1.0 / 60.0) - 1.0);
	var t = first + dither * clamp(first * growth, 14.0, 60.0);
	var through = 1.0;
	var light = vec3f(0.0);
	var far = 0.0;	// how far away what is seen is, weighed by how much of it shows
	var inside = 0;
	var sunLight = 0.0;
	var sunSteps = 0;
	for (var i = 0; i < 160; i++)
	{
		if (t >= last || through < 0.02) { break; }
		let stride = max(t * growth, 28.0);
		let fine = max(t * growth * 0.20, 5.0);
		let level = t * across;
		let at = vec3f(origin.x + d.x * t, d.y * t + level * level * deep_curve - under, origin.y + d.z * t);
		let detail = 1.0 - smoothstep(1400.0, 3600.0, t);
		let density = deep_density(at, detail);
		if (density > 0.002 && inside == 0 && t - stride + fine > first)
		{
			// Into a cloud in one stride: back to just after the last clear point, and on in short steps.
			t += fine - stride;
			inside = 6;
			continue;
		}
		if (density > 0.002) { inside = 6; }
		else
		{
			inside = max(inside - 1, 0);
			sunSteps = 0;
		}
		let run = min(select(stride, fine, inside > 0), last - t);
		if (density > 0.002)
		{
			if (sunSteps == 0)
			{
				sunLight = deep_sun(at, density, phases, detail);
				sunSteps = select(4, 2, through > 0.35);
			}
			sunSteps -= 1;
			let up = smoothstep(0.0, 0.9, at.y / deep.deck.z * 1.6);
			let open = mix(1.0, 0.62, min(density, 1.0)) * mix(0.55, 1.0, up);
			let lit = frame.sunColour.rgb * (sunLight * 1.05 * (1.0 - storm * 0.85)) + mix(skyBelow, skyAbove, up) * (open * (1.0 - storm * 0.5));
			let past = exp(-density * (1.0 + storm * 0.7) * deep_extinction * run);
			light += lit * (through * (1.0 - past));
			far += through * (1.0 - past) * t;
			through *= past;
		}
		t += run;
	}
	// (The march stops with a little still getting through, which the sun is bright enough to show in.)
	let hides = 1.0 - max(through - 0.022, 0.0) / 0.978;
	if (hides <= 0.001) { return vec4f(0.0); }
	// Those far away are lost in the air before the horizon.
	let away = far / max(1.0 - through, 1e-4);
	let fade = 1.0 - smoothstep(deep_reach * 0.60, deep_reach * 0.98, away * across);
	return vec4f(mix(sky(d) * hides, light, exp(-away * 0.00013)) * fade, hides * fade);
}

fn mirrored_sky(p: vec3f, d: vec3f) -> vec3f
{
	let bits = bitcast<vec3u>(d);
	let clouds = deep_clouds(p, d, fract(unit(hash_u32(bits.x ^ hash_u32(bits.z ^ hash_u32(bits.y)))) + 0.61803399 * f32(frame.size.z & 1023u)));
	let stars = star_light(p.xz / frame.sunColour.w + d.xz / max(d.y, 0.25) * 9.0);
	return (sky(d) + stars) * (1.0 - clouds.a) + clouds.rgb;
}

// The sky where nothing else is, and how much of what is beyond it shows.
fn seen_sky(d: vec3f, pixel: vec2u) -> vec4f
{
	let p = frame.camera.xyz;
	let spread = fract(52.9829189 * fract(dot(vec2f(pixel), vec2f(0.06711056, 0.00583715))));
	let clouds = deep_clouds(p, d, fract(spread + 0.61803399 * f32(frame.size.z & 1023u)));
	// Too far away to shift from one side of a lens to the other.
	let stars = star_light((p.xz - vec2f(frame.forward.w, frame.previousCamera.w)) / frame.sunColour.w + d.xz * (9.0 / (max(d.y, 0.0) + 0.06))) * smoothstep(0.0, 0.16, d.y);
	return vec4f((sky(d) + stars) * (1.0 - clouds.a) + clouds.rgb, 1.0 - clouds.a);
}
