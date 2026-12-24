// Per pixel passes: what each pixel sees, collecting the faces seen, fog, and the picture put together. Each has its own
// layout for group 2.

@group(2) @binding(0) var partKeys: texture_2d<u32>;
@group(2) @binding(1) var partDepth: texture_depth_2d;
@group(2) @binding(2) var seenKeysOut: texture_storage_2d<rg32uint, write>;
@group(2) @binding(3) var distanceOut: texture_storage_2d<r32float, write>;
@group(2) @binding(4) var seenKeys: texture_2d<u32>;
@group(2) @binding(5) var seenDistance: texture_2d<f32>;
@group(2) @binding(6) var fogOut: texture_storage_2d<rgba16float, write>;
@group(2) @binding(7) var fogTexture: texture_2d<f32>;
@group(2) @binding(8) var linearSampler: sampler;
@group(2) @binding(9) var colourOut: texture_storage_2d<rgba16float, write>;

// One unit along the view for each unit of t, so t is the view distance.
fn pixel_ray(pixel: vec2f) -> vec3f
{
	let ndc = vec2f(pixel.x / f32(frame.size.x) * 2.0 - 1.0, 1.0 - pixel.y / f32(frame.size.y) * 2.0) - frame.jitter.xy;
	return frame.forward.xyz + frame.right.xyz * (ndc.x * frame.right.w) + frame.up.xyz * (ndc.y * frame.up.w);
}

@compute @workgroup_size(8, 8)
fn see(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	var key = textureLoad(partKeys, id.xy, 0).xy;
	let depth = textureLoad(partDepth, id.xy, 0);
	var t = select(1e6, frame.camera.w / max(depth, 1e-9), key.y != 0u);
	let h = trace_volume(frame.camera.xyz, pixel_ray(vec2f(id.xy) + 0.5), t, frame.cut.w > 0.0);
	if (h.hit)
	{
		key = volume_key(h.voxel, h.face);
		t = h.t;
	}
	textureStore(seenKeysOut, id.xy, vec4u(key, 0u, 0u));
	textureStore(distanceOut, id.xy, vec4f(t));
}

@compute @workgroup_size(8, 8)
fn collect(@builtin(global_invocation_id) id: vec3u, @builtin(local_invocation_id) local: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	let key = textureLoad(seenKeys, id.xy, 0).xy;
	if (key.y == 0u) { return; }
	// Neighbours in the same tile that see the same face leave it to the first of them.
	if (local.x > 0u && all(textureLoad(seenKeys, id.xy - vec2u(1u, 0u), 0).xy == key)) { return; }
	if (local.y > 0u && all(textureLoad(seenKeys, id.xy - vec2u(0u, 1u), 0).xy == key)) { return; }
	let slot = claim_face(key);
	if (slot == noFace) { return; }
	if (atomicExchange(&keys[slot].seen, frame.size.z) == frame.size.z) { return; }
	let place = atomicAdd(&visible[0], 1u);
	if (place + 8u < arrayLength(&visible)) { atomicStore(&visible[8u + place], slot); }
}

// Light scattered by low fog, at a quarter of the resolution.
@compute @workgroup_size(8, 8)
fn scatter(@builtin(global_invocation_id) id: vec3u)
{
	let size = (frame.size.xy + 3u) / 4u;
	if (any(id.xy >= size)) { return; }
	let pixel = min(id.xy * 4u + 2u, frame.size.xy - 1u);
	let d = pixel_ray(vec2f(pixel) + 0.5);
	let end = min(textureLoad(seenDistance, pixel, 0).x, 1e4);
	let perMetre = frame.sunColour.w;
	let top = frame.fog.z + frame.fog.y * 3.0 * perMetre;
	let begin = clamp((top - frame.camera.y) / min(d.y, -1e-3), 0.0, end);
	const steps = 6u;
	let stretch = (end - begin) / f32(steps);
	// A 4x4 pattern the upsampling averages out.
	let shift = f32(((id.x & 3u) * 4u + (id.y & 3u) * 9u + frame.size.z * 5u) & 15u) / 16.0;
	var light = vec3f(0.0);
	var through = 1.0;
	for (var i = 0u; i < steps; i++)
	{
		let p = frame.camera.xyz + d * (begin + (f32(i) + shift) * stretch);
		let density = frame.fog.x * exp(-max(p.y - frame.fog.z, 0.0) / (frame.fog.y * perMetre));
		let passed = exp(-density * stretch / perMetre);
		var here = frame.skyHorizon.rgb * 0.5;
		let h = trace_volume(p, frame.sun.xyz, 1e5, false);
		if (!h.hit) { here += frame.sunColour.rgb * 0.35; }
		let cell = light_cell(p);
		let count = min(lightCells[cell], 31u);
		for (var l = 0u; l < count; l++)
		{
			let index = lightCells[cell + 1u + l];
			let to = lights[index].position.xyz - p;
			let reach = lights[index].position.w;
			let fade = max(0.0, 1.0 - dot(to, to) / (reach * reach));
			here += lights[index].colour.rgb * (frame.fog.w * fade * fade / (dot(to, to) / (perMetre * perMetre) + 0.4));
		}
		light += here * (through * (1.0 - passed));
		through *= passed;
	}
	textureStore(fogOut, id.xy, vec4f(light, through));
}

@compute @workgroup_size(8, 8)
fn compose(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	let key = textureLoad(seenKeys, id.xy, 0).xy;
	let view = frame.table.z;
	var colour = frame.background.rgb;
	if (key.y != 0u)
	{
		let slot = known_face(key);
		if (slot != noFace) { colour = faces[slot].shade.rgb; }
		if (slot == noFace || (view != 0u))
		{
			let s = surface_of(key);
			if (slot == noFace) { colour = s.colour * frame.skyHorizon.rgb + s.emission; }
			if (view == 1u) { colour /= max(s.colour, vec3f(0.02)); }
			if (view == 2u) { colour = s.colour; }
			if (view == 3u) { colour = vec3f(unit(hash_u32(key.x)), unit(hash_u32(key.y)), unit(hash_u32(key.x ^ key.y))); }
			if (view == 4u) { colour = select(vec3f(0.0), vec3f(1.0, 0.0, 1.0), slot == noFace); }
		}
	}
	if (frame.fog.x > 0.0 && view == 0u)
	{
		let uv = (vec2f(id.xy) + 0.5) / vec2f(frame.size.xy);
		let t = 1.0 / vec2f(textureDimensions(fogTexture));
		let fog = 0.25 * (textureSampleLevel(fogTexture, linearSampler, uv + t * vec2f(-1.0, -1.0), 0.0)
			+ textureSampleLevel(fogTexture, linearSampler, uv + t * vec2f(1.0, -1.0), 0.0)
			+ textureSampleLevel(fogTexture, linearSampler, uv + t * vec2f(-1.0, 1.0), 0.0)
			+ textureSampleLevel(fogTexture, linearSampler, uv + t * vec2f(1.0, 1.0), 0.0));
		colour = colour * fog.a + fog.rgb;
	}
	textureStore(colourOut, id.xy, vec4f(colour, 1.0));
}
