// Bakes the clouds' two tiling 3D noise volumes, once, so the clouds' march (scene_clouds.wgsl) fetches a texel where it
// would otherwise evaluate dozens of noise cells a sample.
// Shape: r billowing Perlin-Worley (0 gaps .. 1 the middle of a lobe), g a softer, broader variant.
// Detail: r fine Worley billows, g finer ones.

@group(0) @binding(0) var volume: texture_storage_3d<rgba8unorm, write>;

fn hash3(cell: vec3i, period: i32, seed: u32) -> vec3f
{
	let c = vec3u(((cell % period) + period) % period);
	var v = c * vec3u(1664525u, 1013904223u, 374761393u) + vec3u(seed * 668265263u + 1442695041u, seed + 2246822519u, seed * 31u + 3266489917u);
	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v = v ^ (v >> vec3u(16u));
	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	return vec3f(v >> vec3u(8u)) / 16777215.0;
}

// 1 at a cell's feature point, falling to 0 between them. `p` in 0..1 over the tile.
fn worley(p: vec3f, period: i32, seed: u32) -> f32
{
	let at = p * f32(period);
	let base = vec3i(floor(at));
	var nearest = 4.0;
	for (var z = -1; z <= 1; z++)
	{
		for (var y = -1; y <= 1; y++)
		{
			for (var x = -1; x <= 1; x++)
			{
				let cell = base + vec3i(x, y, z);
				let d = vec3f(cell) + hash3(cell, period, seed) - at;
				nearest = min(nearest, dot(d, d));
			}
		}
	}
	return clamp(1.0 - sqrt(nearest), 0.0, 1.0);
}

fn gradient(cell: vec3i, period: i32, seed: u32, offset: vec3f) -> f32
{
	return dot(normalize(hash3(cell, period, seed) * 2.0 - 1.0001), offset);
}

// Gradient noise, about -0.7..0.7.
fn perlin(p: vec3f, period: i32, seed: u32) -> f32
{
	let at = p * f32(period);
	let cell = vec3i(floor(at));
	let f = fract(at);
	let u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
	var corners: array<f32, 8>;
	for (var i = 0; i < 8; i++)
	{
		let o = vec3i(i & 1, (i >> 1) & 1, (i >> 2) & 1);
		corners[i] = gradient(cell + o, period, seed, f - vec3f(o));
	}
	let near = mix(mix(corners[0], corners[1], u.x), mix(corners[2], corners[3], u.x), u.y);
	let far = mix(mix(corners[4], corners[5], u.x), mix(corners[6], corners[7], u.x), u.y);
	return mix(near, far, u.z);
}

@compute @workgroup_size(4, 4, 4)
fn cs_shape(@builtin(global_invocation_id) id: vec3u)
{
	let p = (vec3f(id) + 0.5) / vec3f(textureDimensions(volume));
	let soft = perlin(p, 4, 1u) + perlin(p, 8, 2u) * 0.5 + perlin(p, 16, 3u) * 0.25;
	let smoothNoise = clamp(soft * 0.75 + 0.5, 0.0, 1.0);
	let billows = worley(p, 4, 4u) * 0.50 + worley(p, 9, 5u) * 0.27 + worley(p, 18, 6u) * 0.15 + worley(p, 32, 7u) * 0.08;
	let shape = clamp((billows * 0.68 + smoothNoise * 0.32 - 0.24) / 0.50, 0.0, 1.0);
	textureStore(volume, id, vec4f(shape, smoothNoise, 0.0, 1.0));
}

@compute @workgroup_size(4, 4, 4)
fn cs_detail(@builtin(global_invocation_id) id: vec3u)
{
	let p = (vec3f(id) + 0.5) / vec3f(textureDimensions(volume));
	let coarse = worley(p, 4, 11u);
	let medium = worley(p, 8, 12u);
	let fine = worley(p, 16, 13u);
	textureStore(volume, id, vec4f(clamp((coarse * 0.6 + medium * 0.28 + fine * 0.12 - 0.15) / 0.6, 0.0, 1.0),
		clamp((medium * 0.6 + fine * 0.4 - 0.15) / 0.6, 0.0, 1.0), 0.0, 1.0));
}
