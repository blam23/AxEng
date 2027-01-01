// The table of visible faces and everything that lights them. Faces keep their light between frames under their key, so
// it neither smears nor starts again when the view moves.

struct Key
{
	seen: atomic<u32>,	// the frame it was last in the picture
	unused: u32,
	a: u32,
	b: u32,
};

struct Face
{
	bounced: vec4f,	// light arriving from the sky and other surfaces; w: frames gathered
	shadows: vec4f,	// share of the lights' light that arrives, by colour; w: share of the sun's
};

struct Smooth
{
	bounced: vec2u,	// after the first filter; w: sun (packed f16)
	shadows: vec2u,	// packed f16
};

struct Shade
{
	shade: vec2u,	// what the face looks like (packed f16)
	direct: vec2u,	// this frame's light from lights, unshadowed (packed f16)
};

fn pack_half4(v: vec4f) -> vec2u
{
	let c = clamp(v, vec4f(-65504.0), vec4f(65504.0));
	return vec2u(pack2x16float(c.xy), pack2x16float(c.zw));
}

fn unpack_half4(p: vec2u) -> vec4f
{
	return vec4f(unpack2x16float(p.x), unpack2x16float(p.y));
}

struct Light
{
	position: vec4f,	// w: reach
	colour: vec4f,	// w: radius
};

@group(1) @binding(0) var<storage, read> movers: array<u32>;
@group(1) @binding(1) var<storage, read> lights: array<Light>;
@group(1) @binding(2) var<storage, read> lightCells: array<u32>;	// 32 words a cell: count, then lights
@group(1) @binding(3) var<storage, read_write> keys: array<Key>;
@group(1) @binding(4) var<storage, read_write> faces: array<Face>;
@group(1) @binding(5) var<storage, read_write> visible: array<atomic<u32>>;	// count; dispatch size at 4; faces from 8

// The same table and list for passes that only look things up: plain reads are far cheaper than atomic ones.
@group(1) @binding(6) var<storage, read> knownKeys: array<vec4u>;
@group(1) @binding(7) var<storage, read> listed: array<u32>;
// A hash of each slot's key, 0 when never used: on their own, so a search reads as little as it can.
@group(1) @binding(8) var<storage, read_write> checks: array<atomic<u32>>;
@group(1) @binding(9) var<storage, read> knownChecks: array<vec4u>;
@group(1) @binding(10) var<storage, read_write> smoothFaces: array<Smooth>;
@group(1) @binding(11) var<storage, read_write> shades: array<Shade>;

const moverCells = vec3i(320, 64, 320);
const moverMacros = vec3i(40, 8, 40);
const moverBits = 12800u;
const moverColours = 217600u;
const bucketSize = 16u;

fn bucket_of(key: vec2u) -> u32 { return (hash_u32(key.x ^ hash_u32(key.y)) & frame.table.x) * bucketSize; }
fn check_of(key: vec2u) -> u32 { return hash_u32(key.y ^ hash_u32(key.x + 0x9e3779b9u)) | 1u; }

fn find_face(key: vec2u) -> u32
{
	let first = bucket_of(key);
	let check = check_of(key);
	for (var i = first; i < first + bucketSize; i++)
	{
		if (atomicLoad(&checks[i]) == check) { return i; }
	}
	return noFace;
}

// Slots fill in order and never empty again, so the first unused one ends the search.
fn known_face(key: vec2u) -> u32
{
	let first = bucket_of(key);
	let check = check_of(key);
	let want = vec4u(check);
	let base = first >> 2u;
	for (var q = 0u; q < 4u; q++)
	{
		let v = knownChecks[base + q];
		if (any(v == want))
		{
			let lane = select(select(select(3u, 2u, v.z == check), 1u, v.y == check), 0u, v.x == check);
			return first + q * 4u + lane;
		}
		if (any(v == vec4u(0u))) { break; }
	}
	return noFace;
}

fn claim_face(key: vec2u) -> u32
{
	let found = find_face(key);
	if (found != noFace) { return found; }
	let first = bucket_of(key);
	let check = check_of(key);
	// The first unused slot, or else the one longest out of the picture; again if another pixel takes it first.
	for (var attempt = 0; attempt < 4; attempt++)
	{
		var best = noFace;
		var bestAge = 1u;	// never one seen this frame or last
		var old = 0u;
		for (var i = first; i < first + bucketSize; i++)
		{
			let there = atomicLoad(&checks[i]);
			if (there == check) { return i; }
			if (there == 0u) { best = i; old = 0u; break; }
			let age = frame.size.z - atomicLoad(&keys[i].seen);
			if (age > bestAge) { best = i; bestAge = age; old = there; }
		}
		if (best == noFace) { break; }
		let swapped = atomicCompareExchangeWeak(&checks[best], old, check);
		if (swapped.exchanged)
		{
			keys[best].a = key.x;
			keys[best].b = key.y;
			faces[best].bounced = vec4f(0.0);
			faces[best].shadows = vec4f(1.0);
			shades[best].shade = vec2u(0u);
			return best;
		}
		if (swapped.old_value == check) { return best; }
	}
	return noFace;
}

// How far off the first part is, or -1.
fn trace_movers(start: vec3f, direction: vec3f, tMax: f32) -> f32
{
	let scale = 1.0 / f32(frame.movers.w);
	let o = (start - vec3f(frame.movers.xyz)) * scale;
	let d = safe_direction(direction * scale);
	let inv = 1.0 / d;
	let positive = select(vec3i(0), vec3i(1), d > vec3f(0.0));
	var t = 0.0;
	var cell = vec3i(floor(o));
	var found = -1.0;
	for (var i = 0; i < 160; i++)
	{
		if (t > tMax || any(cell < vec3i(0)) || any(cell >= moverCells)) { break; }
		var size = 1;
		let m = cell >> vec3u(3u);
		let macroMask = movers[u32(m.x + moverMacros.x * (m.z + moverMacros.z * m.y))];
		if (macroMask == 0u) { size = 8; }
		else if ((macroMask & (1u << u32(((cell.x >> 2) & 1) | (((cell.z >> 2) & 1) << 1) | (((cell.y >> 2) & 1) << 2)))) == 0u) { size = 4; }
		else
		{
			let c = u32(cell.x + moverCells.x * (cell.z + moverCells.z * cell.y));
			if ((movers[moverBits + (c >> 5u)] & (1u << (c & 31u))) != 0u) { found = t; break; }
		}
		let lo = cell & vec3i(-size);
		let exits = (vec3f(lo + positive * size) - o) * inv;
		let next = min(exits.x, min(exits.y, exits.z));
		t = max(t, next);
		cell = clamp(vec3i(floor(o + d * t)), lo, lo + vec3i(size - 1));
		if (exits.x == next) { cell.x = select(lo.x - 1, lo.x + size, positive.x == 1); }
		else if (exits.y == next) { cell.y = select(lo.y - 1, lo.y + size, positive.y == 1); }
		else { cell.z = select(lo.z - 1, lo.z + size, positive.z == 1); }
	}
	return found;
}

fn mover_colour(p: vec3f) -> vec3f
{
	let cell = clamp((vec3i(floor(p)) - frame.movers.xyz) / frame.movers.w, vec3i(0), moverCells - 1);
	return unpack4x8unorm(movers[moverColours + u32(cell.x + moverCells.x * (cell.z + moverCells.z * cell.y))]).rgb;
}

fn light_at(light: Light, p: vec3f, n: vec3f) -> vec3f
{
	let to = light.position.xyz - p;
	let d2 = dot(to, to);
	let reach = light.position.w;
	let fade = max(0.0, 1.0 - d2 / (reach * reach));
	let metres = d2 / (frame.sunColour.w * frame.sunColour.w);
	let facing = clamp((dot(n, to) / sqrt(d2 + 0.01) + 0.05) / 1.05, 0.0, 1.0);
	return light.colour.rgb * (facing * fade * fade / (metres + 0.15));
}

fn light_cell(p: vec3f) -> u32
{
	let c = clamp(vec2i(floor(p.xz)) / i32(frame.lightGrid.z), vec2i(0), vec2i(frame.lightGrid.xy) - 1);
	return u32(c.x + c.y * i32(frame.lightGrid.x)) * 32u;
}

// Lights in a cell, and how sudden the change in what they give is, 0 to 1.
fn lights_in(cell: u32) -> u32 { return min(lightCells[cell] & 255u, 31u); }
fn hurry_in(cell: u32) -> f32 { return f32((lightCells[cell] >> 8u) & 255u) / 255.0; }

fn brightness(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }

// Evenly spread over frames, and different from face to face.
fn random2(slot: u32, purpose: u32) -> vec2f
{
	let h = hash_u32(slot * 8u + purpose);
	return fract(vec2f(unit(h), unit(hash_u32(h))) + f32(frame.size.z & 1023u) * vec2f(0.7548777, 0.5698403));
}

fn on_sphere(r: vec2f) -> vec3f
{
	let z = r.x * 2.0 - 1.0;
	let ring = sqrt(max(0.0, 1.0 - z * z));
	return vec3f(ring * cos(r.y * 6.2831853), z, ring * sin(r.y * 6.2831853));
}

@compute @workgroup_size(1)
fn size_dispatch()
{
	let count = min(atomicLoad(&visible[0]), arrayLength(&visible) - 8u);
	atomicStore(&visible[0], count);
	atomicStore(&visible[4], (count + 63u) / 64u);
	atomicStore(&visible[5], 1u);
	atomicStore(&visible[6], 1u);
}

fn listed_face(lane: u32) -> u32
{
	if (lane >= listed[0]) { return noFace; }
	return listed[8u + lane];
}

@compute @workgroup_size(64)
fn light_faces(@builtin(global_invocation_id) id: vec3u)
{
	let slot = listed_face(id.x);
	if (slot == noFace) { return; }
	let s = surface_of(knownKeys[slot].zw);
	var bounced = faces[slot].bounced;
	let shadows = faces[slot].shadows;
	for (var i = 0u; i < frame.table.w; i++)
	{
		if (distance(frame.edits[i].xyz, s.point) < frame.edits[i].w) { bounced.w = min(bounced.w, 4.0); }
	}

	// Lights: the unshadowed light is summed exactly; rays only find what share of it arrives. Two are picked in
	// proportion to what they would give.
	let offset = random2(slot, 0u) - 0.5;
	let start = s.point + s.tangent * offset.x * 0.9 + s.bitangent * offset.y * 0.9;
	var direct = vec3f(0.0);
	var weights = 0.0;
	var chosen = vec2u(noFace);
	var chosenWeight = vec2f(0.0);
	var pick = random2(slot, 1u);
	let cell = light_cell(s.point);
	let count = lights_in(cell);
	// Where light comes and goes quickly, what has been gathered counts for less, so a flash is seen to bounce.
	let history = mix(frame.limits.x, min(frame.limits.x, 14.0), hurry_in(cell));
	bounced.w = min(bounced.w, history);
	for (var i = 0u; i < count; i++)
	{
		let index = lightCells[cell + 1u + i];
		let c = light_at(lights[index], s.point, s.normal);
		let w = brightness(c);
		if (w <= 0.0) { continue; }
		direct += c;
		weights += w;
		let p = w / weights;
		let take = pick < vec2f(p);
		chosen = select(chosen, vec2u(index), take);
		chosenWeight = select(chosenWeight, vec2f(w), take);
		pick = select((pick - p) / max(1.0 - p, 1e-6), pick / p, take);
	}

	let facingSun = dot(s.normal, frame.sun.xyz);
	let sunSide = normalize(cross(frame.sun.xyz, vec3f(0.0, 0.0, 1.0)));
	let sunUp = cross(frame.sun.xyz, sunSide);
	var arrived = vec3f(0.0);
	var light = vec3f(0.0);
	var sunShare = 0.0;
	var second = false;
	var secondPoint = vec3f(0.0);
	var secondColour = vec3f(0.0);	// what comes back if nothing is in the way
	var secondLight = noFace;	// or the sun
	let skip = select(0.0, 1.5 * f32(frame.movers.w), s.part);
	// 0: sun, 1: a bounce, 2: the sun or a light on what the bounce found, 3 and on: lights. One loop so the trace is compiled once.
	for (var ray = 0u; ray < frame.table.y; ray++)
	{
		var o = start;
		var d = vec3f(0.0, 1.0, 0.0);
		var tMax = 0.0;
		var ahead = skip;
		let which = select(0u, ray - 3u, ray >= 3u);
		let r = random2(slot, 2u + ray);
		if (ray == 0u || ray == 2u)
		{
			if (ray == 0u && facingSun <= 0.0) { continue; }
			if (ray == 2u && !second) { continue; }
			if (ray == 2u) { o = secondPoint; ahead = 0.0; }
			if (ray == 2u && secondLight != noFace)
			{
				let aim = lights[secondLight].position.xyz;
				tMax = max(distance(aim, o), 1e-3);
				d = (aim - o) / tMax;
				tMax -= lights[secondLight].colour.w * 0.5;
			}
			else
			{
				let spread = sqrt(r.y) * frame.sun.w;
				d = normalize(frame.sun.xyz + (sunSide * cos(r.x * 6.2831853) + sunUp * sin(r.x * 6.2831853)) * spread);
				tMax = 1e5;
			}
		}
		else if (ray == 1u)
		{
			d = normalize(s.normal * 1.001 + on_sphere(r));
			tMax = frame.limits.w;
		}
		else
		{
			if (chosen[which] == noFace) { continue; }
			let position = lights[chosen[which]].position.xyz;
			let radius = lights[chosen[which]].colour.w;
			let aim = position + on_sphere(r) * radius;
			tMax = max(distance(aim, o), 1e-3);
			d = (aim - o) / tMax;
			tMax -= radius * 0.5;
		}
		let h = trace_volume(o, d, tMax, false);
		var mover = -1.0;
		if (frame.size.w > 0u && (ray == 1u || !h.hit) && h.t > ahead) { mover = trace_movers(o + d * ahead, d, h.t - ahead); }
		let blocked = h.hit || mover >= 0.0;
		if (ray == 0u) { sunShare = select(1.0, 0.0, blocked); }
		else if (ray == 1u)
		{
			if (mover >= 0.0) { light = mover_colour(o + d * (ahead + mover + 0.5)) * (0.6 * frame.skyHorizon.rgb + direct * 0.2); }
			else if (h.hit)
			{
				let key = volume_key(h.voxel, h.face);
				let known = known_face(key);
				// One long out of the picture may have been lit by something since gone.
				var cachedBounce = false;
				if (known != noFace && frame.size.z - knownKeys[known].x < 120u)
				{
					let sh = unpack_half4(shades[known].shade);
					if (sh.w > 0.0) { light = sh.rgb; cachedBounce = true; }
				}
				if (!cachedBounce)
				{
					let other = surface_of(key);
					// One of the sun and the lights there, picked in proportion to what it would give.
					let sunThere = frame.sunColour.rgb * max(0.0, dot(other.normal, frame.sun.xyz));
					var sum = brightness(sunThere);
					var taken = sum;
					secondColour = sunThere;
					var choice = random2(slot, 7u).x;
					let cellThere = light_cell(other.point);
					let countThere = lights_in(cellThere);
					for (var i = 0u; i < countThere; i++)
					{
						let index = lightCells[cellThere + 1u + i];
						let c = light_at(lights[index], other.point, other.normal);
						let w = brightness(c);
						if (w <= 0.0) { continue; }
						sum += w;
						let p = w / sum;
						if (choice < p) { choice /= p; secondLight = index; secondColour = c; taken = w; }
						else { choice = (choice - p) / max(1.0 - p, 1e-6); }
					}
					second = taken > 1e-5;
					secondPoint = other.point;
					secondColour *= other.colour * (sum / max(taken, 1e-6));
					light = other.emission + other.colour * 0.3 * frame.skyHorizon.rgb;
				}
			}
			else { light = sky(d); }
		}
		else if (ray == 2u) { if (!blocked) { light += secondColour; } }
		else if (!blocked)
		{
			arrived += light_at(lights[chosen[which]], s.point, s.normal) * (weights / max(chosenWeight[which], 1e-6));
		}
	}

	light = min(light, vec3f(24.0));
	let frames = bounced.w + 1.0;
	let sunNow = mix(shadows.w, sunShare, 1.0 / min(frames, frame.limits.y));
	var share = shadows.rgb;
	if (weights > 1e-4 && frame.table.y > 3u)
	{
		let now = min(arrived / (f32(frame.table.y - 3u) * max(direct, vec3f(1e-5))), vec3f(3.0));
		share = mix(share, now, 1.0 / min(frames, frame.limits.z));
	}
	faces[slot].bounced = vec4f(mix(bounced.rgb, light, 1.0 / min(frames, history)), min(frames, 1000.0));
	faces[slot].shadows = vec4f(share, sunNow);
	shades[slot].direct = pack_half4(vec4f(direct, 0.0));
}

// The key of the face `offset` voxels along in the same plane, or 0 where there can be none.
fn neighbour(key: vec2u, offset: vec2i) -> vec2u
{
	let face = key_face(key);
	let axis = face >> 1u;
	var voxel = key_voxel(key);
	if (axis == 0u) { voxel += vec3i(0, offset.x, offset.y); }
	else if (axis == 1u) { voxel += vec3i(offset.x, 0, offset.y); }
	else { voxel += vec3i(offset.x, offset.y, 0); }
	if (any(voxel < vec3i(0))) { return vec2u(0u); }
	if ((key.y & keyPart) == 0u) { return volume_key(voxel, face); }
	let size = vec3i(model_size(parts[key.x & 0xffffffu].info.x));
	if (any(voxel >= size)) { return vec2u(0u); }
	return vec2u(key.x, u32(voxel.x + size.x * (voxel.z + size.z * voxel.y)) | (key.y & 0xfffc0000u));
}

// Four sides, then four corners.
fn around(i: u32) -> vec2i
{
	let sign_ = select(-1, 1, (i & 1u) != 0u);
	if (i < 2u) { return vec2i(sign_, 0); }
	if (i < 4u) { return vec2i(0, sign_); }
	return vec2i(sign_, select(-1, 1, i >= 6u));
}

@compute @workgroup_size(64)
fn filter_near(@builtin(global_invocation_id) id: vec3u)
{
	let slot = listed_face(id.x);
	if (slot == noFace) { return; }
	let key = knownKeys[slot].zw;
	let own = faces[slot].bounced;
	let settled = clamp(own.w / frame.limits.x, 0.0, 1.0);
	var weight = 2.0 * min(own.w, 16.0);
	var bounced = own.rgb * weight;
	var shares = faces[slot].shadows.rgb * 2.0;
	var count = 2.0;
	var sun = faces[slot].shadows.w * 2.0;
	var sunCount = 2.0;
	for (var i = 0u; i < 8u; i++)
	{
		let k = neighbour(key, around(i));
		if (k.y == 0u) { continue; }
		let other = known_face(k);
		if (other == noFace) { continue; }
		let light = faces[other].bounced;
		if (light.w <= 0.0) { continue; }
		let near = select(1.0, 0.6, i >= 4u);
		let w = min(light.w, 16.0) * mix(1.0, 0.4, settled) * near;
		bounced += light.rgb * w;
		weight += w;
		let shadows = faces[other].shadows;
		shares += shadows.rgb * near * 0.7;
		count += near * 0.7;
		// The sun's edges stay crisp.
		if (i < 4u) { sun += shadows.w * 0.3; sunCount += 0.3; }
	}
	let s3 = shares / count;
	smoothFaces[slot].bounced = pack_half4(vec4f(bounced / max(weight, 1e-3), sun / sunCount));
	smoothFaces[slot].shadows = vec2u(pack2x16float(s3.xy), (pack2x16float(vec2f(s3.z, 0.0)) & 0xffffu) | ((frame.size.z & 0xffffu) << 16u));
}

// Local crevice occlusion for a world voxel face: checks the 8 neighbours in the air plane just in front of it.
fn face_ao(key: vec2u) -> f32
{
	if ((key.y & keyPart) != 0u || ((key.y >> 10u) & 255u) != 0u) { return 1.0; }
	let voxel = key_voxel(key);
	if (palette[volume_material(voxel)].more.x > 0.0) { return 1.0; }
	let face = key_face(key);
	let axis = face >> 1u;
	let step = select(-1, 1, (face & 1u) != 0u);
	var air = voxel;
	if (axis == 0u) { air.x += step; }
	else if (axis == 1u) { air.y += step; }
	else { air.z += step; }
	var occ = 0.0;
	for (var i = 0u; i < 8u; i++)
	{
		let off = around(i);
		var probe = air;
		if (axis == 0u) { probe += vec3i(0, off.x, off.y); }
		else if (axis == 1u) { probe += vec3i(off.x, 0, off.y); }
		else { probe += vec3i(off.x, off.y, 0); }
		if (volume_solid(probe)) { occ += select(1.0, 0.5, i >= 4u); }
	}
	return 1.0 - clamp(occ * 0.13, 0.0, 0.48);
}

@compute @workgroup_size(64)
fn filter_far(@builtin(global_invocation_id) id: vec3u)
{
	let slot = listed_face(id.x);
	if (slot == noFace) { return; }
	let key = knownKeys[slot].zw;
	let s = surface_of(key);
	let spread = mix(1.0, 0.3, clamp(faces[slot].bounced.w / frame.limits.x, 0.0, 1.0));
	let ownSmoothBounced = unpack_half4(smoothFaces[slot].bounced);
	let ownSmSh = smoothFaces[slot].shadows;
	var bounced = ownSmoothBounced.rgb * 1.5;
	var share = vec3f(unpack2x16float(ownSmSh.x), unpack2x16float(ownSmSh.y).x) * 1.5;
	var weight = 1.5;
	var shareWeight = 1.5;
	for (var i = 0u; i < 8u; i++)
	{
		let k = neighbour(key, around(i) * 2);
		if (k.y == 0u) { continue; }
		let other = known_face(k);
		if (other == noFace) { continue; }
		let smSh = smoothFaces[other].shadows;
		if (((frame.size.z - (smSh.y >> 16u)) & 0xffffu) > 16u) { continue; }
		let w = select(1.0, 0.6, i >= 4u);
		bounced += unpack_half4(smoothFaces[other].bounced).rgb * w * spread;
		weight += w * spread;
		share += vec3f(unpack2x16float(smSh.x), unpack2x16float(smSh.y).x) * w * 0.5;
		shareWeight += w * 0.5;
	}
	let ao = face_ao(key);
	let sunlight = frame.sunColour.rgb * (max(0.0, dot(s.normal, frame.sun.xyz)) * ownSmoothBounced.w * cloud_sun(s.point));
	let direct = unpack_half4(shades[slot].direct).rgb * share / shareWeight;
	shades[slot].shade = pack_half4(vec4f(s.colour * ((sunlight + direct) * mix(1.0, ao, 0.4) + bounced / weight * frame.weather.y * ao) + s.emission, select(1.0, 2.0, s.special)));
}
