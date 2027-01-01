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
@group(2) @binding(12) var tileStyledOut: texture_storage_2d<r32uint, write>;
@group(2) @binding(13) var tileStyled: texture_2d<u32>;

// One unit along the view for each unit of t, so t is the view distance.
fn pixel_ray(pixel: vec2f) -> vec3f
{
	let ndc = vec2f(pixel.x / f32(frame.size.x) * 2.0 - 1.0, 1.0 - pixel.y / f32(frame.size.y) * 2.0) - frame.jitter.xy;
	return frame.forward.xyz + frame.right.xyz * (ndc.x * frame.right.w) + frame.up.xyz * (ndc.y * frame.up.w);
}

fn see_with_mode(id: vec3u, cutMode: u32)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	var key = textureLoad(partKeys, id.xy, 0).xy;
	let depth = textureLoad(partDepth, id.xy, 0);
	var t = select(1e6, frame.camera.w / max(depth, 1e-9), key.y != 0u);
	let h = trace_volume_cut(frame.camera.xyz, pixel_ray(vec2f(id.xy) + 0.5), t, cutMode);
	if (h.hit)
	{
		key = volume_key(h.voxel, h.face);
		t = h.t;
	}
	textureStore(seenKeysOut, id.xy, vec4u(key, 0u, 0u));
	textureStore(distanceOut, id.xy, vec4f(t));
	if ((key.y & keyPart) != 0u && (parts[key.x & 0xffffffu].info.y >> 28u) != 0u)
	{
		let tCoord = vec2i(id.xy >> vec2u(3u));
		let tMax = vec2i((frame.size.xy + 7u) / 8u) - 1;
		textureStore(tileStyledOut, vec2u(tCoord), vec4u(1u));
		let lx = id.x & 7u;
		let ly = id.y & 7u;
		let left = lx < 3u && tCoord.x > 0;
		let right = lx > 4u && tCoord.x < tMax.x;
		let up = ly < 3u && tCoord.y > 0;
		let down = ly > 4u && tCoord.y < tMax.y;
		if (left) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(-1, 0)), vec4u(1u)); }
		if (right) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(1, 0)), vec4u(1u)); }
		if (up) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(0, -1)), vec4u(1u)); }
		if (down) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(0, 1)), vec4u(1u)); }
		if (left && up) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(-1, -1)), vec4u(1u)); }
		if (right && up) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(1, -1)), vec4u(1u)); }
		if (left && down) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(-1, 1)), vec4u(1u)); }
		if (right && down) { textureStore(tileStyledOut, vec2u(tCoord + vec2i(1, 1)), vec4u(1u)); }
	}
}

@compute @workgroup_size(8, 8)
fn see(@builtin(global_invocation_id) id: vec3u) { see_with_mode(id, 0u); }

@compute @workgroup_size(8, 8)
fn see_cut(@builtin(global_invocation_id) id: vec3u) { see_with_mode(id, 1u); }

@compute @workgroup_size(8, 8)
fn see_box_cut(@builtin(global_invocation_id) id: vec3u) { see_with_mode(id, 2u); }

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
	let before = atomicExchange(&keys[slot].seen, frame.size.z);
	if (before == frame.size.z) { return; }
	// Faces take turns to be lit. One that was not in the last picture does not wait for its own.
	if (before + 1u == frame.size.z)
	{
		var wait = frame.maskSize.z;
		// Ground whose light has not changed for a while waits longer. Not where a shadow's edge lies, nor where lights come and go.
		if (frame.previousTangents.w > 1.0 && (key.y & keyPart) == 0u && faces[slot].bounced.w >= 24.0)
		{
			let sun = faces[slot].shadows.w;
			if ((sun < 0.02 || sun > 0.98) && hurry_in(light_cell(vec3f(key_voxel(key)))) == 0.0) { wait *= u32(frame.previousTangents.w); }
		}
		if ((hash_u32(slot) + frame.size.z) % wait != 0u) { return; }
	}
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
	let steps = frame.maskSize.w;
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
		// Not worth a ray where there is next to nothing to light.
		if (through * (1.0 - passed) < 0.004)
		{
			light += (frame.skyHorizon.rgb * 0.5 + frame.sunColour.rgb * 0.28) * (through * (1.0 - passed));
			through *= passed;
			continue;
		}
		var here = frame.skyHorizon.rgb * 0.5;
		let h = trace_volume(p, frame.sun.xyz, 1e5, false);
		if (!h.hit) { here += frame.sunColour.rgb * (0.35 * cloud_sun(p)); }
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

// Multi-directional wave-dragged swells: golden-angle steps and frequency separation prevent crossing diamond grids.
// xy: surface slope per voxel; z: normalised crest height in [0, 1].
fn waves(p: vec3f) -> vec3f
{
	let time = frame.finish.z;
	let storm = clamp(frame.weather.w, 0.0, 1.0);
	var q = (floor(p.xz) + 0.5 - frame.tiltDepth.yz * time) / frame.sunColour.w;
	var slope = vec2f(0.0);
	var height = 0.0;
	var total = 0.0;
	var freq = 1.15;
	var weight = 1.0;
	var angle = 0.9;
	let speed = 1.35 + 0.35 * storm;
	for (var i = 0u; i < 7u; i++)
	{
		let way = vec2f(cos(angle), sin(angle));
		let along = dot(q, way) * freq + time * sqrt(freq) * speed + f32(i) * 1.97;
		let crest = exp(sin(along) - 1.0);
		let deriv = crest * cos(along);
		// Wave-dragging: each swell gently shifts the smaller ripples riding on top of it.
		q -= way * (deriv * weight * 0.36);
		slope += way * (deriv * freq * weight);
		height += crest * weight;
		total += weight;
		angle += 2.3999632;
		freq *= 1.38;
		weight *= 0.68;
	}
	let steep = 0.062 * (1.0 + 0.25 * storm);
	return vec3f(slope * (steep / total) * 2.6, height / total);
}

// How near the edge of its water a voxel is: x within a hand, y over a wider reach, both 0 to 1. Whatever stands in it counts.
fn edges(voxel: vec3i, water: u32) -> vec2f
{
	const reaches = array<f32, 5>(2.0, 5.0, 10.0, 17.0, 26.0);
	const weights = array<f32, 5>(0.3, 0.26, 0.2, 0.14, 0.1);
	let shift = lattice(vec2f(voxel.xz)) * 0.785;
	var out = vec2f(0.0);
	for (var ring = 0u; ring < 5u; ring++)
	{
		var met = 0.0;
		for (var i = 0u; i < 8u; i++)
		{
			let turn = f32(i) * 0.7854 + shift;
			let at = voxel + vec3i(vec3f(cos(turn), 0.0, sin(turn)) * reaches[ring] + vec3f(0.5, 0.0, 0.5));
			met += select(0.0, 0.125, volume_material(at) != water);
		}
		if (ring < 2u) { out.x += met * 0.5; }
		out.y += min(met * 2.0, 1.0) * weights[ring];
	}
	return out;
}

// Light that waves gather into a net on the bed below them.
fn caustics(p: vec2f, time: f32) -> f32
{
	let q = p * 0.16;
	let a = noise(q + vec2f(time * 0.55, time * 0.3)) - noise(turned * q * 1.13 + vec2f(9.0 - time * 0.4, 4.0 + time * 0.5));
	return pow(max(1.0 - abs(a) * 3.4, 0.0), 3.0);
}

// The sky with what is in it, for whatever mirrors it. The clouds are low, or a narrow view would only ever see one of them.
fn mirrored_sky(p: vec3f, d: vec3f) -> vec3f
{
	var out = sky(d);
	let time = frame.finish.z;
	let storm = clamp(frame.weather.w, 0.0, 1.0);
	let at = p.xz / frame.sunColour.w + d.xz / max(d.y, 0.25) * 9.0;
	var cover = 0.0;
	if (frame.skyTop.w > 0.0 || storm > 0.0)
	{
		let cc = cloud_cover(at, time, frame.skyTop.w, storm);
		cover = cc.x;
		let thick = cc.y;
		// Bright where they are thin in fair weather; heavy slate-dark underbellies during a storm.
		let fair = (frame.skyHorizon.rgb * 1.3 + frame.sunColour.rgb * 0.13) * (1.0 - 0.35 * thick);
		let dark = mix(frame.skyHorizon.rgb * 0.72, frame.skyTop.rgb * 0.22, thick);
		out = mix(out, mix(fair, dark, storm), cover);
	}
	if (frame.skyHorizon.w > 0.0)
	{
		let q = at * 7.5;
		let cell = floor(q);
		let one = lattice(cell);
		let jitter = vec2f(lattice(cell + 13.7), lattice(cell + 47.3)) - 0.5;
		let off = fract(q) - 0.5 - jitter * 0.65;
		let point = pow(max(1.0 - dot(off, off) * 48.0, 0.0), 3.0);
		let twinkle = 0.55 + 0.45 * sin(time * (1.8 + fract(one * 7.3) * 2.4) + one * 900.0);
		let glow = point * step(0.945, one) * (0.45 + 0.55 * fract(one * 19.7)) * twinkle;
		out += (frame.skyHorizon.rgb * 2.6 + 0.35) * (glow * frame.skyHorizon.w * (1.0 - cover) * (1.0 - storm));
	}
	return out;
}

// The slope rain gives a shining surface while it falls, and shocks going by, one for each voxel.
fn ripples(p: vec3f) -> vec2f
{
	let q = floor(p.xz) + 0.5;
	let time = frame.finish.z;
	var slope = vec2f(0.0);
	if (frame.weather.w > 0.0)
	{
		// A drop at a time in each square, its ring spreading for half a second.
		let square = floor(q / 14.0);
		let beat = time * 2.0 + lattice(square + 17.0);
		let at = (square + 0.2 + 0.6 * vec2f(lattice(square + floor(beat) * 7.0), lattice(square - floor(beat) * 5.0))) * 14.0;
		let away = q - at;
		let far = length(away);
		let ring = far - fract(beat) * 7.0;
		slope += away / max(far, 0.5) * exp(-ring * ring) * (1.0 - fract(beat)) * 0.35 * frame.weather.w;
	}
	for (var i = 0u; i < u32(frame.weather.z); i++)
	{
		let away = q - frame.shocks[i * 2u].xz;
		let far = max(length(away), 0.5);
		let band = (far - frame.shocks[i * 2u].w) / frame.shocks[i * 2u + 1u].x;
		slope += away / far * exp(-band * band * 4.0) * frame.shocks[i * 2u + 1u].y * 0.5;
	}
	for (var i = 0u; i < u32(frame.background.w); i++)
	{
		let w = frame.wakes[i];
		let away = q - w.xy;
		let far = max(length(away), 0.5);
		let band = (far - w.z) / 3.5;
		if (abs(band) < 2.2)
		{
			slope += away / far * sin(band * 2.4) * exp(-band * band * 1.4) * w.w * 0.45;
		}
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
		if (slot != noFace) { return vec4f(unpack_half4(shades[slot].shade).rgb, 1.0); }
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
// `up` is where the sky is looked for, which may be calmer than the ray.
fn mirrored(p: vec3f, n: vec3f, r: vec3f, up: vec3f, shift: f32) -> vec3f
{
	let h = trace_volume(p + n * 0.02, r, 480.0, false);
	let part = mirrored_part(p, r, h.t, shift);
	if (part.a > 0.0) { return part.rgb; }
	if (!h.hit)
	{
		let overcast = max(smoothstep(0.7, 1.0, frame.skyTop.w), clamp(frame.weather.w, 0.0, 1.0));
		return mirrored_sky(p, up) + frame.sunColour.rgb * (pow(max(dot(r, frame.sun.xyz), 0.0), 90.0) * 6.0 * (1.0 - overcast * 0.92));
	}
	let key = volume_key(h.voxel, h.face);
	let slot = known_face(key);
	if (slot != noFace) { return unpack_half4(shades[slot].shade).rgb; }
	let s = surface_of(key);
	return s.colour * frame.skyHorizon.rgb + s.emission;
}

// A part's voxel faces only point six ways, which would light them all alike. What is filled round a voxel says which way
// its surface really curves.
fn rounded_normal(part: Part, index: u32, face: vec3f) -> vec3f
{
	let size = vec3i(model_size(part.info.x));
	let i = i32(index);
	let voxel = vec3i(i % size.x, i / (size.x * size.z), i / size.x % size.z);
	var sum = vec3f(0.0);
	for (var z = -1; z <= 1; z++)
	{
		for (var y = -1; y <= 1; y++)
		{
			for (var x = -1; x <= 1; x++)
			{
				let at = voxel + vec3i(x, y, z);
				if (all(at >= vec3i(0)) && all(at < size) && !model_solid(part.info.x, u32(at.x + size.x * (at.z + size.z * at.y))))
				{
					sum += vec3f(f32(x), f32(y), f32(z));
				}
				else if (any(at < vec3i(0)) || any(at >= size)) { sum += vec3f(f32(x), f32(y), f32(z)); }
			}
		}
	}
	let turned = part_vector(part, sum / part_scale2(part));
	if (dot(turned, turned) < 1e-4) { return face; }
	return normalize(mix(face, normalize(turned), 0.65));
}

// Highlights and reflections on the glossy and metal voxels of a part, over the light its face has gathered.
fn shine(key: vec2u, colour: vec3f, p: vec3f, ray: vec3f) -> vec3f
{
	let part = parts[key.x & 0xffffffu];
	let index = key.y & 0x3ffffu;
	let material = palette[model_material(part.info.x, index)];
	let gloss = material.emission.w;
	let metal = material.finish.x;
	if (gloss <= 0.02 && metal <= 0.02) { return colour; }
	let face = normalize(part_vector(part, face_normal(key_face(key))));
	let n = rounded_normal(part, index, face);
	let d = normalize(ray);
	let r = reflect(d, n);
	let albedo = material.colour.rgb * unpack4x8unorm(part.info.z).rgb;
	// Roughly the light that falls on it, so that nothing shines in the dark.
	let lit = min(colour / max(albedo, vec3f(0.08)), vec3f(6.0));
	let around = brightness(lit);
	// What is mirrored: the sky above, the ground's dimmer light below, and a soft lamp over the viewer's shoulder so that
	// there is always something to catch.
	let key_way = normalize(-frame.forward.xyz + frame.up.xyz * 0.8 - frame.right.xyz * 0.6);
	let env = mix(frame.skyHorizon.rgb * 0.25, sky(r) + lit * 0.35, smoothstep(-0.3, 0.7, r.y));
	let sharp = mix(5.0, 40.0, gloss);
	let catching = pow(max(dot(r, key_way), 0.0), sharp) * around * 1.6 + pow(max(dot(r, frame.sun.xyz), 0.0), sharp * 2.0) * brightness(frame.sunColour.rgb) * 1.5;
	let tint = mix(vec3f(1.0), albedo / max(max(albedo.r, max(albedo.g, albedo.b)), 0.05), metal);
	var out = mix(colour, colour * 0.35 + albedo * (env * 0.9 + lit * 0.7), metal * 0.8);
	out += tint * (catching * max(gloss, metal * 0.55));
	out += tint * glints(p, r, sharp * 1.5) * (0.12 * max(gloss, metal * 0.5));
	// Now and then a bright line runs over what is polished.
	if (gloss > 0.5)
	{
		let along = dot(p, vec3f(0.11, 0.16, 0.07)) - frame.finish.z * 1.7;
		out += tint * (pow(max(sin(along), 0.0), 60.0) * (gloss - 0.5) * around);
	}
	return out;
}

// What has been laid bare where there is a sloping mask, as a section through the ground: layers, darker with depth, and a bright rim where it
// meets the open.
fn section(key: vec2u, voxel: vec3i) -> vec3f
{
	let s = surface_of(key);
	let at = vec3f(voxel);
	let high = clamp((at.y - frame.maskSection.x) / (frame.maskSection.y - frame.maskSection.x), 0.0, 1.0);
	// Layers rise and fall a little along the way.
	let way = at.xz / frame.sunColour.w;
	let bed = at.y / frame.sunColour.w * 5.0 + noise(way * 0.45) * 3.0 + noise(way * 1.7) * 0.7;
	let layers = 0.72 + 0.4 * noise(vec2f(bed, 7.3)) + 0.16 * noise(vec2f(bed * 3.1, 2.9));
	var rim = 0.0;
	if (!volume_solid(voxel + vec3i(0, 2, 0))) { rim = 1.0; }
	else if (!volume_solid(voxel + vec3i(0, 4, 0))) { rim = 0.5; }
	// Only what stood on the ground reaches higher than that, and it is not to outshine the rim.
	let above = 1.0 - 0.6 * smoothstep(frame.maskSection.y + 4.0, frame.maskSection.y + 28.0, at.y);
	// Each way it faces has its own share of the light, so that its shape shows.
	let facing = 0.62 + 0.38 * max(s.normal.y, 0.0) + 0.14 * abs(s.normal.x);
	let light = frame.maskLight.rgb * (mix(0.1, 1.0, high * high) * above * layers * facing * (1.0 + rim * 0.9) / frame.finish.x);
	// Dark ground still has to show its layers.
	return mix(s.colour, vec3f(brightness(s.colour)), 0.15) * light + light * 0.05 + s.emission;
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
		var special = true;
		if (slot != noFace)
		{
			let sh = unpack_half4(shades[slot].shade);
			colour = sh.rgb;
			special = sh.w > 1.5;
		}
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
			let whole = (key.y & keyPart) == 0u && ((key.y >> 10u) & 255u) == 0u;
			let before = key_voxel(key) + vec3i(normal);
			if (whole && frame.maskOrigin.w > 1.5 && volume_solid(before) && cut_away(before)) { colour = section(key, key_voxel(key)); }
			else if (group != 0u)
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
			else if (whole && (special || frame.weather.x > 0.0))
			{
				let material = palette[volume_material(key_voxel(key))];
				var gloss = material.emission.w;
				let level = key_face(key) == 3u;
				if (material.finish.w > 0.0)
				{
					// Viscous cooling crust drifting apart to reveal incandescent veins underneath.
					let time = frame.finish.z;
					let q = p.xz / frame.sunColour.w;
					let drift = wander(q * 0.6 + vec2f(time * 0.06, -time * 0.04)) * 0.65;
					let plate = noise(q * 1.1 + drift + vec2f(time * 0.045, time * 0.03)) * 0.62
						+ noise(turned * q * 2.35 - drift * 0.45 - vec2f(time * 0.07, -time * 0.035)) * 0.38;
					let crust = smoothstep(0.42, 0.72, plate);
					let vein = 1.0 - smoothstep(0.18, 0.46, plate);
					let pulse = 0.88 + 0.12 * sin(time * 2.2 + plate * 9.0);
					let hot = material.emission.rgb * (0.45 + 1.35 * vein) * pulse + vec3f(1.0, 0.72, 0.3) * (vein * vein * 1.8);
					let cooled = material.colour.rgb * 0.22 + material.emission.rgb * 0.08;
					colour = mix(colour, mix(hot, cooled, crust), material.finish.w);
				}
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
					var up = reflect(d, normal);
					var spark = vec3f(0.0);
					var foam = vec4f(0.0);
					if (level)
					{
						var slope = ripples(p);
						if (material.more.x > 0.0)
						{
							let time = frame.finish.z;
							let q = floor(p.xz) + 0.5;
							let wave = waves(p);
							let voxel = key_voxel(key);
							let near = edges(voxel, volume_material(voxel));
							// What falls on it, whatever colour it is.
							let light = colour / max(surface_of(key).colour, vec3f(1e-3));
							let shallow = smoothstep(0.02, 0.75, near.y);
							colour = light * mix(material.colour.rgb, material.more.yzw, clamp(shallow + (wave.z - 0.4) * 0.3 * material.more.x, 0.0, 1.0));
							colour *= 1.0 + caustics(q - frame.tiltDepth.yz * time * 0.4, time) * shallow * 1.1;
							// It laps at whatever it meets, and now and then a crest breaks.
							let lap = 0.5 + 0.5 * sin(time * 1.1 + noise(q * 0.03) * 9.0 - near.y * 5.0);
							let froth = noise((q - frame.tiltDepth.yz * time) * 0.21 + vec2f(time * 0.24, -time * 0.17)) * 0.6 + noise(turned * q * 0.55 - time * 0.3) * 0.4;
							var white = smoothstep(0.62, 0.8, near.x * 0.9 + near.y * lap * 0.55 + froth * 0.42);
							white = max(white, smoothstep(0.8, 0.95, wave.z + (froth - 0.5) * 0.5) * smoothstep(0.6, 1.0, material.more.x) * 0.7);
							foam = vec4f(light * vec3f(0.62, 0.68, 0.7) + material.more.yzw * (frame.tiltDepth.w * (0.7 + 0.9 * wave.z)), white);
							slope += wave.xy * material.more.x;
							// The sun is seldom where a steep view would find it, so a voxel here and there on the side towards it shines.
							let bright = clamp(dot(light, vec3f(0.33)) / max(dot(frame.sunColour.rgb, vec3f(0.33)), 0.05), 0.0, 1.0);
							let glitter = lattice(q + floor(time * 4.0 + lattice(q) * 4.0) * 31.0);
							spark = frame.sunColour.rgb * (smoothstep(0.1, 0.26, dot(wave.xy, normalize(frame.sun.xz + vec2f(1e-4)))) * step(0.9, glitter) * bright * material.more.x * (1.0 - clamp(frame.weather.w, 0.0, 1.0) * 0.85));
							// Crests stand in the light and troughs do not.
							colour *= 1.0 + clamp(dot(wave.xy, normalize(frame.sun.xz + vec2f(0.4, 0.3))) * 2.9, -0.45, 1.0) * material.more.x;
						}
						n = normalize(vec3f(-slope.x, 1.0, -slope.y));
						up = reflect(d, normalize(vec3f(-slope.x * 0.3, 1.0, -slope.y * 0.3)));
					}
					var r = reflect(d, n);
					r = select(r, vec3f(r.x, max(r.y, 0.02), r.z), level);
					let grazing = pow(1.0 - max(dot(n, -d), 0.0), 4.0);
					let shift = fract(f32((id.x * 5u + id.y * 3u) & 7u) * 0.125 + f32(frame.size.z & 7u) * 0.381966);
					colour = mix(colour, mirrored(p, normal, r, up, shift), gloss * (select(0.35, 0.52, material.more.x > 0.0) + 0.5 * grazing));
					colour = mix(colour, foam.rgb, foam.a) + spark;
					colour += glints(p, r, 160.0) * gloss * 0.55;
				}
			}
			if ((key.y & keyPart) != 0u) { colour = shine(key, colour, p, ray); }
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
		// Split-tone grading before marks and outlines so indicator colours stay exact.
		let luma = brightness(colour) * frame.finish.x;
		colour *= mix(frame.shadowTint.rgb, frame.highlightTint.rgb, smoothstep(0.05, 0.85, luma));
		// Over everything that light does, so they read the same in the dark and under a hundred flashes.
		if (key.y != 0u && (key.y & keyPart) == 0u) { colour = paint_marks(colour, p, select(0.5, 1.0, key_face(key) == 3u)); }
		if (textureLoad(tileStyled, id.xy >> vec2u(3u), 0).x != 0u)
		{
			let line = outline(id.xy, group, distance);
			colour = mix(colour, line.rgb / frame.finish.x, line.a);
		}
	}
	textureStore(colourOut, id.xy, vec4f(colour, 1.0));
}
