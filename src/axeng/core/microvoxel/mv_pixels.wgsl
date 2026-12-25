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
	let h = trace_volume(frame.camera.xyz, pixel_ray(vec2f(id.xy) + 0.5), t, frame.cut.w > 0.0 || frame.openings[0].w > 0.0);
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
	let seen = textureLoad(seenDistance, pixel, 0).x;
	// Past the edge of the volume there is only the background: fog there would gather for ever and shine.
	if (seen >= 1e4) { textureStore(fogOut, id.xy, vec4f(0.0, 0.0, 0.0, 1.0)); return; }
	let end = seen;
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
		let count = lights_in(cell);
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

// The group a part belongs to with its style above it, or 0.
fn group_seen(key: vec2u) -> u32
{
	return select(0u, parts[key.x & 0xffffffu].info.y >> 8u, (key.y & keyPart) != 0u);
}

// Lines round whichever groups are in front, so figures stand clear of the ground and of one another.
fn outline(id: vec2u, group: u32, distance: f32) -> vec4f
{
	let reach = max(1, i32(round(f32(frame.size.y) / 840.0)));
	let last = vec2i(frame.size.xy) - 1;
	var found = vec4f(0.0);
	var nearest = distance - 1.0;
	for (var i = 0; i < 8; i++)
	{
		let turn = select(i, i + 1, i > 3);
		let pixel = clamp(vec2i(id) + vec2i(turn % 3 - 1, turn / 3 - 1) * reach, vec2i(0), last);
		let other = group_seen(textureLoad(seenKeys, pixel, 0).xy);
		if (other == group || (other >> 20u) == 0u) { continue; }
		let t = textureLoad(seenDistance, pixel, 0).x;
		if (t < nearest)
		{
			nearest = t;
			found = frame.styles[(other >> 20u) * 2u];
		}
	}
	return found;
}

fn lattice(p: vec2f) -> f32 { return unit(hash_u32((u32(i32(p.x)) * 73856093u) ^ (u32(i32(p.y)) * 19349663u))); }

fn noise(p: vec2f) -> f32
{
	let i = floor(p);
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	return mix(mix(lattice(i), lattice(i + vec2f(1.0, 0.0)), u.x), mix(lattice(i + vec2f(0.0, 1.0)), lattice(i + 1.0), u.x), u.y);
}

// The slope of a rippling surface, one for each voxel: waves that cross, rain where it is wet, and shocks going by.
fn ripples(p: vec3f, waves: f32) -> vec2f
{
	let q = floor(p.xz) + 0.5;
	let time = frame.finish.z;
	var slope = vec2f(0.0);
	if (waves > 0.0)
	{
		slope += vec2f(0.8, 0.6) * cos(dot(q, vec2f(0.8, 0.6)) * 0.21 + time * 1.9) * 0.05;
		slope += vec2f(-0.45, 0.89) * cos(dot(q, vec2f(-0.45, 0.89)) * 0.33 + time * 2.6) * 0.05;
		slope += vec2f(0.95, -0.31) * cos(dot(q, vec2f(0.95, -0.31)) * 0.62 + time * 3.7) * 0.04;
		slope += (vec2f(noise(q * 0.3 + time * 1.3), noise(q * 0.3 + 40.0 - time * 1.1)) - 0.5) * 0.16;
		slope *= waves;
	}
	if (frame.weather.x > 0.0)
	{
		// A drop at a time in each square, its ring spreading for half a second.
		let square = floor(q / 14.0);
		let beat = time * 2.0 + lattice(square + 17.0);
		let at = (square + 0.2 + 0.6 * vec2f(lattice(square + floor(beat) * 7.0), lattice(square - floor(beat) * 5.0))) * 14.0;
		let away = q - at;
		let far = length(away);
		let ring = far - fract(beat) * 7.0;
		slope += away / max(far, 0.5) * exp(-ring * ring) * (1.0 - fract(beat)) * 0.35 * frame.weather.x;
	}
	for (var i = 0u; i < u32(frame.weather.z); i++)
	{
		let away = q - frame.shocks[i * 2u].xz;
		let far = max(length(away), 0.5);
		let band = (far - frame.shocks[i * 2u].w) / frame.shocks[i * 2u + 1u].x;
		slope += away / far * exp(-band * band * 4.0) * frame.shocks[i * 2u + 1u].y * 0.5;
	}
	return slope;
}

// The parts a mirrored ray meets, looked for in the picture itself. The view always looks down, so a ray off the ground
// goes up and away from it and meets sides that face the view, which are there to be found.
fn mirrored_part(p: vec3f, r: vec3f, tMax: f32, shift: f32) -> vec4f
{
	for (var i = 0; i < 16; i++)
	{
		let along = (f32(i) + shift) * 5.0 + 1.5;
		if (along > tMax) { break; }
		let v = p + r * along - frame.camera.xyz;
		let z = dot(v, frame.forward.xyz);
		let ndc = vec2f(dot(v, frame.right.xyz) / frame.right.w, dot(v, frame.up.xyz) / frame.up.w) / z + frame.jitter.xy;
		if (any(abs(ndc) >= vec2f(1.0))) { break; }
		let pixel = vec2u((ndc * vec2f(0.5, -0.5) + 0.5) * vec2f(frame.size.xy));
		let key = textureLoad(seenKeys, pixel, 0).xy;
		if ((key.y & keyPart) == 0u) { continue; }
		let behind = z - textureLoad(seenDistance, pixel, 0).x;
		if (behind < -1.5 || behind > 16.0) { continue; }
		let slot = known_face(key);
		if (slot != noFace) { return vec4f(faces[slot].shade.rgb, 1.0); }
	}
	return vec4f(0.0);
}

// The lights themselves, seen in a shining surface.
fn glints(p: vec3f, r: vec3f, sharp: f32) -> vec3f
{
	var out = vec3f(0.0);
	let cell = light_cell(p);
	let count = lights_in(cell);
	for (var i = 0u; i < count; i++)
	{
		let light = lights[lightCells[cell + 1u + i]];
		let to = light.position.xyz - p;
		let d2 = dot(to, to);
		let fade = max(0.0, 1.0 - d2 / (light.position.w * light.position.w));
		out += light.colour.rgb * (pow(max(dot(r, to / sqrt(d2 + 0.01)), 0.0), sharp) * fade);
	}
	return out;
}

// What a shining surface mirrors: other surfaces in the picture as they look, and the sky.
fn mirrored(p: vec3f, n: vec3f, r: vec3f, shift: f32) -> vec3f
{
	let h = trace_volume(p + n * 0.02, r, 480.0, false);
	let part = mirrored_part(p, r, h.t, shift);
	if (part.a > 0.0) { return part.rgb; }
	if (!h.hit) { return sky(r) + frame.sunColour.rgb * (pow(max(dot(r, frame.sun.xyz), 0.0), 90.0) * 6.0); }
	let key = volume_key(h.voxel, h.face);
	let slot = known_face(key);
	if (slot != noFace) { return faces[slot].shade.rgb; }
	let s = surface_of(key);
	return s.colour * frame.skyHorizon.rgb + s.emission;
}

@compute @workgroup_size(8, 8)
fn compose(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	let key = textureLoad(seenKeys, id.xy, 0).xy;
	let view = frame.table.z;
	let distance = textureLoad(seenDistance, id.xy, 0).x;
	let group = group_seen(key);
	var p = vec3f(0.0);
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
		if (view == 0u)
		{
			let ray = pixel_ray(vec2f(id.xy) + 0.5);
			p = frame.camera.xyz + ray * distance;
			let normal = face_normal(key_face(key));
			if (group != 0u)
			{
				let style = group >> 20u;
				if (style != 0u)
				{
					let look = frame.styles[style * 2u + 1u];
					let s = surface_of(key);
					let facing = 0.45 + 0.35 * max(s.normal.y, 0.0) + 0.45 * max(dot(s.normal, -frame.forward.xyz), 0.0);
					colour = colour * look.x + s.colour * (look.y * facing / frame.finish.x);
				}
			}
			else if ((key.y & keyPart) == 0u && ((key.y >> 10u) & 255u) == 0u)
			{
				let material = palette[volume_material(key_voxel(key))];
				var gloss = material.emission.w;
				let level = key_face(key) == 3u;
				if (level && material.more.x <= 0.0 && frame.weather.x > 0.0)
				{
					// Rain darkens the ground, and stands in its hollows.
					let puddle = smoothstep(0.55, 0.7, noise(p.xz / 37.0) * 0.75 + noise(p.xz / 9.0) * 0.25);
					colour *= 1.0 - frame.weather.x * (0.22 + 0.25 * puddle);
					gloss = max(gloss, frame.weather.x * puddle * 0.8);
				}
				if (gloss > 0.02)
				{
					let d = normalize(ray);
					var n = normal;
					var swell = 0.0;
					if (level)
					{
						let slope = ripples(p, material.more.x);
						// The sky is much the same wherever a steep view is mirrored to, so waves are told by how they lean.
						swell = clamp(dot(slope, normalize(vec2f(0.8, 0.6) + frame.sun.xz)) * 3.4, -0.45, 0.9) * material.more.x;
						// A voxel here and there catches the light on a crest.
						let glitter = lattice(floor(p.xz) + floor(frame.finish.z * 5.0 + lattice(floor(p.xz)) * 5.0) * 31.0);
						swell += smoothstep(0.18, 0.6, swell) * step(0.86, glitter) * 1.7;
						n = normalize(vec3f(-slope.x, 1.0, -slope.y));
					}
					var r = reflect(d, n);
					r = select(r, vec3f(r.x, max(r.y, 0.02), r.z), level);
					let grazing = pow(1.0 - max(dot(n, -d), 0.0), 4.0);
					let shift = fract(f32((id.x * 5u + id.y * 3u) & 7u) * 0.125 + f32(frame.size.z & 7u) * 0.381966);
					colour = mix(colour, mirrored(p, normal, r, shift), gloss * (0.35 + 0.65 * grazing)) * (1.0 + swell);
					colour += glints(p, r, 160.0) * gloss * 0.55;
				}
			}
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
	if (view == 0u)
	{
		let aside = (vec2f(id.xy) + 0.5) / vec2f(frame.size.xy) * 2.0 - 1.0;
		colour *= 1.0 - frame.finish.y * smoothstep(0.35, 1.9, dot(aside, aside));
		// Over everything that light does, so they read the same in the dark and under a hundred flashes.
		if (key.y != 0u && (key.y & keyPart) == 0u) { colour = paint_marks(colour, p, select(0.5, 1.0, key_face(key) == 3u)); }
		let line = outline(id.xy, group, distance);
		colour = mix(colour, line.rgb / frame.finish.x, line.a);
	}
	textureStore(colourOut, id.xy, vec4f(colour, 1.0));
}
