// Indirect light compute pass (IndirectLight; see docs/3d.md). Updates one eighth of the volume's open voxels each
// frame: each traces stratified rays through the wrapped 3D voxel texture, gathering sky light, sunlit surface
// bounces (with voxel-traced sun shadows), multi-bounce light from already-gathered voxels and colour tinting through
// see-through blocks (glass, water, leaves).

struct IndirectParams
{
	origin: vec4i,	// xyz: volume's least corner in world voxels; w: rays per voxel
	frame: vec4u,	// x: frame number, y: which eighth (0..7) of the volume is updated
};

@group(1) @binding(0) var<storage, read_write> indirectGrid: array<vec4u>;
@group(1) @binding(1) var indirectVoxelTex: texture_3d<f32>;
@group(1) @binding(2) var<uniform> indirectParams: IndirectParams;

fn indirect_hash(seed: u32) -> u32
{
	var x = seed * 747796405u + 2891336453u;
	x = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
	return (x >> 22u) ^ x;
}

fn indirect_rand(state: ptr<function, u32>) -> f32
{
	*state = indirect_hash(*state);
	return f32(*state & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

fn indirect_pack_state(irradiance: vec3f, samples: f32, dir: vec3f, tag: u32) -> vec4u
{
	let c = clamp(irradiance, vec3f(0.0), vec3f(64.0));
	let w = clamp(samples, 0.0, 64.0);
	let d = clamp(dir, vec3f(-1.0), vec3f(1.0));
	return vec4u(
		pack2x16float(vec2f(c.r, c.g)),
		pack2x16float(vec2f(c.b, w)),
		pack4x8snorm(vec4f(d, 0.0)),
		tag
	);
}

// Sky radiance for a ray that escapes the voxel volume, calibrated to match frame.ambient on open surfaces.
fn indirect_sky_radiance(dir: vec3f) -> vec3f
{
	if (dir.y >= 0.0)
	{
		return frame.ambient.rgb * mix(0.95, 1.35, sqrt(clamp(dir.y, 0.0, 1.0)));
	}
	return frame.ambient.rgb * 0.35;
}

// Traces from an open voxel `startCell` towards the sun through the volume, returning the sun's transmittance (0 if
// blocked by a solid voxel, tinted by any see-through voxels crossed).
fn trace_sun_transmittance(startCell: vec3i, sunDir: vec3f) -> vec3f
{
	var trans = vec3f(1.0);
	let startWorld = indirectParams.origin.xyz + startCell;
	let startVoxel = textureLoad(indirectVoxelTex, indirect_wrap(startWorld), 0);
	if (startVoxel.a > 0.25 && startVoxel.a <= 0.75)
	{
		trans *= startVoxel.rgb;
	}

	var cell = startCell;
	let step = vec3i(select(-1, 1, sunDir.x >= 0.0), select(-1, 1, sunDir.y >= 0.0), select(-1, 1, sunDir.z >= 0.0));
	let safeDir = select(sunDir, vec3f(1e-6), abs(sunDir) < vec3f(1e-6));
	let tDelta = abs(1.0 / safeDir);
	var tMax = 0.5 * tDelta;

	for (var i = 0; i < 32; i++)
	{
		if (tMax.x < tMax.y && tMax.x < tMax.z)
		{
			cell.x += step.x;
			tMax.x += tDelta.x;
		}
		else if (tMax.y < tMax.z)
		{
			cell.y += step.y;
			tMax.y += tDelta.y;
		}
		else
		{
			cell.z += step.z;
			tMax.z += tDelta.z;
		}
		if (any(cell < vec3i(0)) || any(cell >= indirect_size))
		{
			return trans;
		}
		let world = indirectParams.origin.xyz + cell;
		let v = textureLoad(indirectVoxelTex, indirect_wrap(world), 0);
		if (v.a > 0.75)
		{
			return vec3f(0.0);
		}
		if (v.a > 0.25)
		{
			trans *= v.rgb;
			if (max(max(trans.r, trans.g), trans.b) < 0.01)
			{
				return vec3f(0.0);
			}
		}
	}
	return trans;
}

// Traces one indirect ray from `startCell` along unit direction `dir` and returns the incoming radiance along it.
fn trace_indirect_ray(startCell: vec3i, dir: vec3f) -> vec3f
{
	var cell = startCell;
	let step = vec3i(select(-1, 1, dir.x >= 0.0), select(-1, 1, dir.y >= 0.0), select(-1, 1, dir.z >= 0.0));
	let safeDir = select(dir, vec3f(1e-6), abs(dir) < vec3f(1e-6));
	let tDelta = abs(1.0 / safeDir);
	var tMax = 0.5 * tDelta;
	var trans = vec3f(1.0);

	for (var i = 0; i < 36; i++)
	{
		let prevCell = cell;
		var hitNormal = vec3i(0);
		if (tMax.x < tMax.y && tMax.x < tMax.z)
		{
			cell.x += step.x;
			tMax.x += tDelta.x;
			hitNormal = vec3i(-step.x, 0, 0);
		}
		else if (tMax.y < tMax.z)
		{
			cell.y += step.y;
			tMax.y += tDelta.y;
			hitNormal = vec3i(0, -step.y, 0);
		}
		else
		{
			cell.z += step.z;
			tMax.z += tDelta.z;
			hitNormal = vec3i(0, 0, -step.z);
		}
		if (any(cell < vec3i(0)) || any(cell >= indirect_size))
		{
			return indirect_sky_radiance(dir) * trans;
		}
		let world = indirectParams.origin.xyz + cell;
		let v = textureLoad(indirectVoxelTex, indirect_wrap(world), 0);
		if (v.a > 0.75)
		{
			let n = vec3f(hitNormal);
			let albedo = min(v.rgb, vec3f(0.85));
			var lit = vec3f(0.0);

			// Direct sun on the hit face, traced through the volume (so coloured glass tints the bounce).
			let sunDir = frame.sunDirection.xyz;
			let nl = dot(n, sunDir);
			if (nl > 0.0 && sunDir.y > 0.02 && any(frame.sunColour.rgb > vec3f(0.001)))
			{
				lit += frame.sunColour.rgb * trace_sun_transmittance(prevCell, sunDir) * nl;
			}

			// Multi-bounce: light already gathered in the open voxel in front of the hit face.
			let prevWorld = indirectParams.origin.xyz + prevCell;
			let prevState = indirectGrid[indirect_index(indirect_wrap(prevWorld))];
			if (prevState.w == indirect_tag(prevWorld))
			{
				let rg = unpack2x16float(prevState.x);
				let bw = unpack2x16float(prevState.y);
				let prevDir = unpack4x8snorm(prevState.z).xyz;
				lit += indirect_eval(vec3f(rg.x, rg.y, bw.x), prevDir, n);
			}
			return albedo * lit * trans;
		}
		if (v.a > 0.25)
		{
			trans *= v.rgb;
			if (max(max(trans.r, trans.g), trans.b) < 0.01)
			{
				return vec3f(0.0);
			}
		}
	}
	return indirect_sky_radiance(dir) * trans;
}

@compute @workgroup_size(4, 4, 4)
fn cs_indirect(@builtin(global_invocation_id) gid: vec3u)
{
	let phase = indirectParams.frame.y;
	let sub = vec3i(i32(phase & 1u), i32((phase >> 1u) & 1u), i32((phase >> 2u) & 1u));
	let local = vec3i(gid) * 2 + sub;
	if (any(local >= indirect_size)) { return; }

	let world = indirectParams.origin.xyz + local;
	let wrapped = indirect_wrap(world);
	let selfVoxel = textureLoad(indirectVoxelTex, wrapped, 0);
	// Solid voxels do not gather light.
	if (selfVoxel.a > 0.75) { return; }

	let rayCount = clamp(u32(indirectParams.origin.w), 1u, 16u);
	var rng = bitcast<u32>(world.x) * 374761393u + bitcast<u32>(world.y) * 668265263u + bitcast<u32>(world.z) * 2147483647u
		+ indirectParams.frame.x * 1597334677u;

	var sumLight = vec3f(0.0);
	var sumDir = vec3f(0.0);
	var sumWeight = 0.0;
	let basePhi = indirect_rand(&rng);

	for (var r = 0u; r < rayCount; r++)
	{
		// Stratified elevation across the sphere with golden-ratio azimuth progression.
		let u1 = (f32(r) + indirect_rand(&rng)) / f32(rayCount);
		let y = 1.0 - 2.0 * u1;
		let sinTheta = sqrt(max(1.0 - y * y, 0.0));
		let phi = 2.0 * pi * fract(basePhi + f32(r) * 0.61803399 + indirect_rand(&rng) * (0.5 / f32(rayCount)));
		let dir = vec3f(sinTheta * cos(phi), y, sinTheta * sin(phi));

		let sampleLight = trace_indirect_ray(local, dir);
		sumLight += sampleLight;
		let lum = dot(sampleLight, vec3f(0.2126, 0.7152, 0.0722));
		sumDir += dir * lum;
		sumWeight += lum;
	}

	let avgLight = sumLight / f32(rayCount);
	let avgDir = select(vec3f(0.0), sumDir / sumWeight, sumWeight > 1e-5);

	let index = indirect_index(wrapped);
	let tag = indirect_tag(world);
	let existing = indirectGrid[index];

	var newLight = avgLight;
	var newDir = avgDir;
	var newSamples = 1.0;
	if (existing.w == tag)
	{
		let rg = unpack2x16float(existing.x);
		let bw = unpack2x16float(existing.y);
		let oldLight = vec3f(rg.x, rg.y, bw.x);
		let oldDir = unpack4x8snorm(existing.z).xyz;
		newSamples = min(bw.y + 1.0, 12.0);
		let alpha = 1.0 / newSamples;
		newLight = mix(oldLight, avgLight, alpha);
		newDir = mix(oldDir, avgDir, alpha);
	}
	indirectGrid[index] = indirect_pack_state(newLight, newSamples, newDir, tag);
}
